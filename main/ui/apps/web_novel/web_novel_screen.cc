#include "web_novel_screen.h"
#include "business/web_novel/novalpie_site.h"
#include "business/web_novel/novelia_site.h"
#include "business/web_novel/web_novel_portal.h"
#include "business/web_novel/web_novel_service.h"
#include "assets/lang_web_novel.h"
#include "assets/lang_reader.h"
#include "assets/lang_screen.h"
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "font_awesome.h"
#include "infra/tasks/task_create.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "ui/apps/book/book_external.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_options.h"
#include "ui/common/widgets/screen_text.h"
#include "ui/common/widgets/ui_qrcode.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <new>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

LV_FONT_DECLARE(font_awesome_30_1);

namespace {
using namespace web_novel;
using CatalogKey = std::tuple<std::string, std::string, int>;
using Action = std::function<void()>;
using Job = std::function<void(Service&)>;

enum class View { Folders, Recent, Novels, Toc, Settings, Login, Count };
enum class SyncStatus { Synced, Syncing, Pending, Conflict };
enum class SiteIndex : size_t { Novelia = 0, Novalpie = 1, Count = 2 };

constexpr int kRows = 8;
constexpr int kRecentRows = 6;
constexpr int64_t kPortalLifetimeUs = 10LL * 60 * 1000 * 1000; // 二维码配置页 10 分钟空闲超时。
constexpr lv_coord_t kPad = UiSx(12);
constexpr lv_coord_t kGap = UiSy(8);
constexpr lv_coord_t kHeaderHeight = UiSy(44);
constexpr lv_coord_t kFooterHeight = UiSy(36);

struct SiteMeta {
    SiteIndex index;
    const char* id;
    const char* app_name;
    lv_obj_t* (*factory)();
};
struct ServiceSnapshot {
    std::string username, mode, proxy_summary;
    bool prefetch = true;
};

// 常驻串行后台任务与队列随固件进程存活，统一串行访问 SD 卡、网络与登录页服务。
struct Worker {
    struct Work {
        Job run;
        bool needs_sd = true;
        bool cancellable = true;
        unsigned generation = 0;
        SiteIndex site = SiteIndex::Novelia;
    };
    static constexpr size_t kQueueDepth = 8;
    static constexpr unsigned kStackBytes = 16384;

    std::atomic<SiteIndex> site{SiteIndex::Novelia};
    std::atomic<bool> portal_stop_requested{false};
    QueueHandle_t jobs = nullptr;
    std::atomic<unsigned> epoch{0};
    std::function<void(unsigned, std::string)> on_sd_error;
    std::array<std::unique_ptr<Service>, static_cast<size_t>(SiteIndex::Count)> services;
    std::array<SiteMeta, static_cast<size_t>(SiteIndex::Count)> metas{};

    void InitSites() {
        if (services[0])
            return;
        services[static_cast<size_t>(SiteIndex::Novelia)] = std::make_unique<NoveliaService>();
        services[static_cast<size_t>(SiteIndex::Novalpie)] = std::make_unique<NovalpieService>();
        const std::array<lv_obj_t* (*)(), static_cast<size_t>(SiteIndex::Count)> factories = {
            WebNovelScreen::CreateNovelia,
            WebNovelScreen::CreateNovalpie,
        };
        for (size_t i = 0; i < services.size(); ++i) {
            auto& service = *services[i];
            service.network_ready = [] { return Board::GetInstance().EnsureNetworkReady(); };
            service.network_present = [] { return Board::GetInstance().IsNetworkReady(); };
            metas[i] = {static_cast<SiteIndex>(i), service.SiteId(), service.AppName(), factories[i]};
        }
    }
    bool Start(std::function<void(unsigned, std::string)> sd_error_cb, std::string& out_error) {
        InitSites();
        if (jobs)
            return true;
        on_sd_error = std::move(sd_error_cb);
        jobs = xQueueCreate(kQueueDepth, sizeof(Work*));
        if (!jobs) {
            out_error = LangString_WEB_NOVEL_QUEUE_CREATE_FAILED;
            return false;
        }
        auto created = FirmwareCreateTask(
            [](void* arg) {
                auto& self = *static_cast<Worker*>(arg);
                Work* raw;
                while (xQueueReceive(self.jobs, &raw, portMAX_DELAY) == pdTRUE) {
                    std::unique_ptr<Work> work(raw);
                    if (self.portal_stop_requested.exchange(false))
                        StopPortal();
                    auto& service = *self.services[static_cast<size_t>(work->site)];
                    const unsigned job_epoch = work->generation;
                    if (work->cancellable)
                        service.cancelled = [&self, job_epoch] { return job_epoch != self.epoch.load(); };
                    else
                        service.cancelled = {};
                    if (work->run && (!work->cancellable || !service.cancelled())) {
                        PowerNeedHold power(PowerNeed::ForegroundNetwork);
                        try {
                            if (work->needs_sd) {
                                SdAccessTransaction sd;
                                if (!sd || !service.Init()) {
                                    if (work->cancellable && self.on_sd_error)
                                        self.on_sd_error(job_epoch, sd ? service.error : LangString_WEB_NOVEL_SD_BUSY);
                                } else if (!work->cancellable || !service.cancelled()) {
                                    work->run(service);
                                }
                            } else {
                                work->run(service);
                            }
                        } catch (const std::bad_alloc&) {
                            ESP_LOGE("WebNovel", "worker out of memory");
                            if (work->cancellable && self.on_sd_error)
                                self.on_sd_error(job_epoch, LangString_COMMON_MEMORY_RETRY);
                        }
                    }
                    if (self.portal_stop_requested.exchange(false))
                        StopPortal();
                }
                vTaskDelete(nullptr);
            },
            "web_novel", kStackBytes, this, 2, nullptr, tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (created != pdPASS) {
            vQueueDelete(jobs);
            jobs = nullptr;
            out_error = LangString_WEB_NOVEL_WORKER_FAILED;
            return false;
        }
        return true;
    }
    bool Running() const { return jobs != nullptr; }
    unsigned Epoch() const { return epoch.load(); }
    unsigned BumpEpoch() { return ++epoch; }
    SiteIndex ActiveSite() const { return site.load(); }
    void SetActiveSite(SiteIndex next) { site.store(next); }
    bool TrySubmit(Job action, SiteIndex target, bool needs_sd = true, bool cancellable = true) {
        if (!jobs)
            return false;
        auto* work = new Work{std::move(action), needs_sd, cancellable, epoch.load(), target};
        if (xQueueSend(jobs, &work, 0) == pdTRUE)
            return true;
        delete work;
        return false;
    }
    static void PostToUi(Action action) {
        struct Completion : ScreenUiCompletion {
            Action action;
            explicit Completion(Action fn) : action(std::move(fn)) {
                apply = [](ScreenUiCompletion* base) {
                    std::unique_ptr<Completion> self(static_cast<Completion*>(base));
                    self->action();
                };
            }
        };
        ScreenCompleteWork(new Completion(std::move(action)));
    }
    const SiteMeta& SiteInfo(SiteIndex index) {
        InitSites();
        return metas[static_cast<size_t>(index)];
    }
    std::vector<Choice> TranslationChoices(SiteIndex index) {
        InitSites();
        return services[static_cast<size_t>(index)]->TranslationChoices();
    }
    const SiteMeta* FindSiteById(const std::string& id) {
        InitSites();
        for (const auto& meta : metas)
            if (id == meta.id)
                return &meta;
        return nullptr;
    }
};

struct ViewState {
    View view = View::Folders;
    View settings_return = View::Folders;
    View login_return = View::Settings;
    View toc_return = View::Novels;
    std::vector<Item> folders, recent, novels, chapters;
    std::shared_ptr<const ReaderToc> reader_toc;
    Item folder, novel;
    std::string message, title, username, mode, portal_url;
    std::string last_chapter, conflict_remote, proxy_summary, cache_summary;
    SyncStatus sync_status = SyncStatus::Synced;
    bool busy = false, prefetch = true, folders_loaded = false, entry_loaded = false;
    int page = 0, remote_page = 0, novel_pages = 0, folder_page = 0, recent_page = 0;
    bool novels_have_next = false;
    std::map<CatalogKey, CatalogPage> catalog_pages;
};

struct State {
    Worker worker;
    std::atomic<bool> portal_live{false};
    int64_t portal_deadline = 0;
    lv_obj_t* root = nullptr;
    lv_obj_t* content = nullptr;
    ViewState ui;
};
State state;
UiPageLifecycle s_lifecycle;

struct ViewSpec {
    std::vector<Item> ViewState::*rows;
    bool remote_paging;
    int rows_per_page;
};
const ViewSpec& CurrentView() {
    static constexpr ViewSpec views[] = {
        {&ViewState::folders, false, kRows},
        {&ViewState::recent, false, kRecentRows},
        {&ViewState::novels, true, kRows},
        {&ViewState::chapters, false, kRows},
        {nullptr, false, kRows},
        {nullptr, false, kRows},
    };
    static_assert(std::size(views) == static_cast<size_t>(View::Count));
    return views[static_cast<unsigned>(state.ui.view)];
}

ServiceSnapshot SnapshotConfig(const Service& service) {
    return {service.Username(), service.Translation(), service.ProxySummary(), service.Prefetch()};
}
void ApplyConfig(const ServiceSnapshot& snap) {
    state.ui.username = snap.username;
    state.ui.mode = snap.mode;
    state.ui.proxy_summary = snap.proxy_summary;
    state.ui.prefetch = snap.prefetch;
    state.ui.entry_loaded = true;
}

void Render();
void Refresh();
struct BootReading {
    std::string path, chapter, username;
};
void OpenChapter(int index, StartAt start = StartAt::Saved, std::string cached_path = {});
void LoadEntry();
void LoadFolders();

void Repaint() {
    s_lifecycle.RequestRebuild();
}
void Submit(Job action, bool needs_sd = true, bool cancellable = true) {
    if (!state.worker.Running()) {
        state.ui.busy = false;
        state.ui.message = LangString_WEB_NOVEL_WORKER_FAILED;
        Repaint();
        return;
    }
    if (!state.worker.TrySubmit(std::move(action), state.worker.ActiveSite(), needs_sd, cancellable)) {
        state.ui.busy = false;
        state.ui.message = LangString_WEB_NOVEL_QUEUE_FULL;
        Repaint();
    }
}
void Complete(unsigned generation, Action action) {
    Worker::PostToUi([generation, action = std::move(action)] {
        if (generation != state.worker.Epoch())
            return;
        state.ui.busy = false;
        action();
        Repaint();
    });
}
void StopLogin() {
    state.worker.portal_stop_requested.store(true);
    if (!state.portal_live.exchange(false))
        return;
    // 队列满时 worker 正忙，会在当前任务结束后检查 portal_stop_requested 并关闭服务。
    state.worker.TrySubmit(Job{}, state.worker.ActiveSite(), /*needs_sd=*/false, /*cancellable=*/false);
}
void CancelPendingWork() {
    ScreenDismissChoiceDialog();
    state.worker.BumpEpoch();
    state.ui.busy = false;
    if (state.ui.sync_status == SyncStatus::Syncing)
        state.ui.sync_status = SyncStatus::Pending;
    if (state.portal_live.load()) {
        StopLogin();
        state.ui.portal_url.clear();
        state.ui.message = LangString_WEB_NOVEL_PORTAL_CLOSED;
    } else {
        state.worker.portal_stop_requested.store(true);
        state.ui.message.clear();
    }
    Repaint();
}
void Back() {
    if (state.ui.busy) {
        state.worker.BumpEpoch();
        state.ui.busy = false;
        if (state.ui.sync_status == SyncStatus::Syncing)
            state.ui.sync_status = SyncStatus::Pending;
    }
    StopLogin();
    state.ui.portal_url.clear();
    if (state.ui.view == View::Login) {
        state.ui.view = state.ui.login_return;
    } else if (state.ui.view == View::Settings) {
        state.ui.view = state.ui.settings_return;
    } else if (state.ui.view == View::Toc) {
        if (state.ui.toc_return == View::Recent) {
            state.ui.view = View::Recent;
            state.ui.page = state.ui.recent_page;
        } else if (state.ui.toc_return == View::Novels && !state.ui.folder.id.empty()) {
            state.ui.view = View::Novels;
            state.ui.page = 0;
        } else {
            LoadEntry();
            return;
        }
    } else if (state.ui.view == View::Novels) {
        state.ui.view = View::Folders;
        state.ui.page = state.ui.folder_page;
    } else {
        ScreenRequestHome();
        return;
    }
    state.ui.message.clear();
    Repaint();
}
void LoadFolders() {
    state.ui.busy = true;
    state.ui.view = View::Folders;
    state.ui.page = state.ui.folder_page;
    state.ui.message = LangString_WEB_NOVEL_LOADING_FOLDERS;
    Repaint();
    const unsigned generation = state.worker.BumpEpoch();
    Submit([generation](Service& service) {
        auto snap = SnapshotConfig(service);
        auto data = service.LoadFolders();
        Complete(generation, [items = std::move(data.items), error = std::move(data.error), snap = std::move(snap)] {
            ESP_LOGI("WebNovel", "folders loaded: count=%u", (unsigned)items.size());
            if (error.empty())
                state.ui.catalog_pages.clear();
            state.ui.folders = items;
            state.ui.folders_loaded = true;
            ApplyConfig(snap);
            state.ui.view = View::Folders;
            state.ui.message = error;
        });
    });
}
void LoadEntry() {
    state.ui.busy = true;
    state.ui.message.clear();
    Repaint();
    const unsigned generation = state.worker.BumpEpoch();
    Submit([generation](Service& service) {
        auto snap = SnapshotConfig(service);
        auto recent = service.LoadRecent();
        if (!recent.empty()) {
            Complete(generation, [recent = std::move(recent), snap = std::move(snap)] {
                ESP_LOGI("WebNovel", "entry loaded: recent=%u", (unsigned)recent.size());
                state.ui.recent = recent;
                ApplyConfig(snap);
                state.ui.view = View::Recent;
                state.ui.page = 0;
                state.ui.recent_page = 0;
                state.ui.message.clear();
            });
            return;
        }
        auto data = service.LoadFolders();
        Complete(generation, [items = std::move(data.items), error = std::move(data.error), snap = std::move(snap)] {
            ESP_LOGI("WebNovel", "folders loaded: count=%u", (unsigned)items.size());
            if (error.empty())
                state.ui.catalog_pages.clear();
            state.ui.folders = items;
            state.ui.folders_loaded = true;
            state.ui.recent.clear();
            ApplyConfig(snap);
            state.ui.view = View::Folders;
            state.ui.message = error;
        });
    });
}
void LoadNovels(bool refresh = false) {
    const CatalogKey key{state.ui.username, state.ui.folder.id, state.ui.remote_page};
    if (!refresh) {
        auto found = state.ui.catalog_pages.find(key);
        if (found != state.ui.catalog_pages.end()) {
            const auto& saved = found->second;
            state.ui.novels = saved.items;
            state.ui.novel_pages = saved.pages;
            state.ui.novels_have_next = saved.next;
            state.ui.view = View::Novels;
            state.ui.page = 0;
            state.ui.message.clear();
            Repaint();
            return;
        }
    }
    state.ui.busy = true;
    state.ui.message = LangString_WEB_NOVEL_LOADING_NOVELS;
    Repaint();
    const unsigned generation = state.worker.BumpEpoch();
    auto id = state.ui.folder.id;
    const int requested_page = state.ui.remote_page;
    Submit([generation, id, requested_page, refresh, key](Service& service) {
        auto data = service.LoadNovels(id, requested_page, kRows, refresh);
        Complete(generation, [data = std::move(data), key, refresh] {
            if (refresh && data.error.empty())
                state.ui.catalog_pages.clear();
            if (!data.items.empty() || data.error.empty())
                state.ui.catalog_pages[key] = CatalogPage{data.items, data.pages, data.next, {}};
            state.ui.novels = data.items;
            state.ui.novel_pages = data.pages;
            state.ui.novels_have_next = data.next;
            state.ui.view = View::Novels;
            state.ui.message = data.error;
            state.ui.page = 0;
        });
    });
}
void ShowProgressConflict(const Item& book, const Item& local_item, const Item& remote_item) {
    const auto choose = [book](bool use_remote, Item chosen) {
        state.ui.sync_status = SyncStatus::Syncing;
        Repaint();
        const unsigned generation = state.worker.Epoch();
        Submit([generation, book, use_remote, chosen = std::move(chosen)](Service& service) {
            bool dirty = false;
            const bool ok = use_remote ? service.AcceptRemoteProgress(book, chosen)
                                       : service.Shown(book, chosen, true, &dirty);
            auto error = service.error;
            Worker::PostToUi([generation, ok, dirty, use_remote, id = chosen.id, error = std::move(error)] {
                if (generation != state.worker.Epoch())
                    return;
                if (!ok) {
                    state.ui.sync_status = SyncStatus::Conflict;
                    if (!error.empty())
                        ScreenShowToast(error.c_str());
                } else {
                    if (use_remote)
                        state.ui.last_chapter = id;
                    if (!dirty)
                        state.ui.conflict_remote.clear();
                    state.ui.sync_status = dirty ? SyncStatus::Pending : SyncStatus::Synced;
                }
                Repaint();
            });
        }, true, false);
    };
    const auto local_label = Format(LangString_WEB_NOVEL_CONFLICT_LOCAL_FMT, local_item.title.c_str());
    const auto remote_label = Format(LangString_WEB_NOVEL_CONFLICT_REMOTE_FMT, remote_item.title.c_str());
    ScreenDialogAction actions[] = {
        {local_label.c_str(), [choose, local_item] { choose(false, local_item); }},
        {remote_label.c_str(), [choose, remote_item] { choose(true, remote_item); }},
        {LangString_WEB_NOVEL_CONFLICT_CANCEL, nullptr},
    };
    ScreenShowChoiceDialog(state.root, LangString_WEB_NOVEL_CONFLICT_TITLE, actions, 3);
}
void LoadToc(BootReading boot = {}) {
    ScreenDismissChoiceDialog();
    state.ui.busy = true;
    state.ui.sync_status = SyncStatus::Syncing;
    state.ui.conflict_remote.clear();
    state.ui.message = LangString_WEB_NOVEL_LOADING_TOC;
    Repaint();
    const unsigned generation = state.worker.BumpEpoch();
    auto book = state.ui.novel;
    Submit([generation, book, boot = std::move(boot)](Service& service) {
        const bool restoring = !boot.path.empty();
        auto snap = SnapshotConfig(service);
        if (restoring && snap.username != boot.username) {
            Complete(generation, [] { LoadEntry(); });
            return;
        }
        auto data = service.LoadDirectory(book, restoring ? FetchPolicy::PreferCache : FetchPolicy::Refresh);
        auto reader_toc = std::make_shared<ReaderToc>();
        reader_toc->title = data.title.empty() ? book.title : data.title;
        reader_toc->entries.reserve(data.items.size());
        for (const auto& item : data.items)
            reader_toc->entries.push_back({item.title, !item.volume});
        auto resolved = service.ReconcileProgress(book, data, !restoring);
        Complete(generation, [items = std::move(data.items), reader_toc, error = std::move(data.error),
                              book_title = std::move(data.title), book_author = std::move(data.author),
                              resolved = std::move(resolved), remote_id = std::move(data.remote),
                              boot = std::move(boot), snap = std::move(snap)]() mutable {
            ESP_LOGI("WebNovel", "directory loaded: count=%u", (unsigned)items.size());
            state.ui.chapters = std::move(items);
            state.ui.reader_toc = reader_toc;
            state.ui.view = View::Toc;
            state.ui.message = error;
            state.ui.title = book_title;
            if (!book_title.empty())
                state.ui.novel.title = book_title;
            if (!book_author.empty())
                state.ui.novel.author = book_author;
            state.ui.last_chapter = resolved.chapter;
            if (resolved.decision == ProgressDecision::Conflict) {
                state.ui.sync_status = SyncStatus::Conflict;
                state.ui.conflict_remote = remote_id;
            } else {
                state.ui.sync_status = resolved.dirty ? SyncStatus::Pending : SyncStatus::Synced;
                state.ui.conflict_remote.clear();
            }
            if (!boot.path.empty()) {
                ApplyConfig(snap);
                for (int i = 0; i < static_cast<int>(state.ui.chapters.size()); ++i) {
                    if (!state.ui.chapters[i].volume && state.ui.chapters[i].id == boot.chapter) {
                        OpenChapter(i, StartAt::Saved, boot.path);
                        break;
                    }
                }
            }
        });
    });
}
void SyncProgress() {
    if (state.ui.busy || state.ui.view != View::Toc || state.ui.sync_status == SyncStatus::Syncing)
        return;
    if (state.ui.sync_status == SyncStatus::Conflict) {
        const auto find = [](const std::string& id) -> Item {
            for (const auto& item : state.ui.chapters)
                if (!item.volume && item.id == id)
                    return item;
            return {};
        };
        if (auto local_item = find(state.ui.last_chapter), remote_item = find(state.ui.conflict_remote);
            !local_item.id.empty() && !remote_item.id.empty()) {
            ShowProgressConflict(state.ui.novel, local_item, remote_item);
            return;
        }
    }
    LoadToc();
}
void Refresh() {
    if (state.ui.busy)
        return;
    if (state.ui.view == View::Folders)
        LoadFolders();
    else if (state.ui.view == View::Novels) {
        state.ui.remote_page = 0;
        LoadNovels(true);
    } else if (state.ui.view == View::Toc)
        LoadToc();
}
void OpenChapter(int index, StartAt start, std::string cached_path) {
    if (state.ui.busy || index < 0 || index >= static_cast<int>(state.ui.chapters.size()) ||
        state.ui.chapters[index].volume)
        return;
    state.ui.busy = true;
    state.ui.message = LangString_WEB_NOVEL_LOADING_CHAPTER;
    if (BookExternalIsActive())
        ScreenShowToast(state.ui.message.c_str());
    Repaint();
    const unsigned generation = state.worker.BumpEpoch();
    auto book = state.ui.novel, chapter = state.ui.chapters[index];
    auto translation = state.ui.mode;
    const auto active_site = state.worker.ActiveSite();
    Submit([generation, book, chapter, translation, index, start, active_site,
            cached_path = std::move(cached_path)](Service& service) {
        auto result = cached_path.empty() ? Download(service, book, chapter, translation) : Chapter{cached_path};
        if (!cached_path.empty() && access(cached_path.c_str(), R_OK) != 0)
            result.error = LangString_BOOK_OPEN_FAILED_IO;
        Complete(generation, [result, book, chapter, translation, index, start, active_site] {
            if ((!state.root || lv_screen_active() != state.root) && !BookExternalIsActive())
                return;
            if (!result.error.empty()) {
                state.ui.message = result.error;
                if (!result.available.empty()) {
                    std::string names;
                    for (const auto& name : result.available)
                        names += (names.empty() ? "" : ", ") + name;
                    state.ui.message = Format(LangString_NOVELIA_TRANSLATION_AVAILABLE_FMT, names.c_str());
                }
                if (BookExternalIsActive())
                    ScreenShowToast(state.ui.message.c_str());
                return;
            }
            state.ui.message.clear();
            ReaderLaunch request;
            HostToc host_toc;
            host_toc.toc = state.ui.reader_toc;
            host_toc.index = index;
            host_toc.open = [](int target, StartAt open_at) {
                if (state.ui.busy)
                    return false;
                OpenChapter(target, open_at);
                return state.ui.busy;
            };
            request.host_toc = host_toc;
            request.book.path = result.path;
            request.book.title = book.title + " · " + chapter.title;
            request.book.format = BookFormat::kEpub;
            struct stat info{};
            if (stat(result.path.c_str(), &info) == 0) {
                request.book.file_size = info.st_size;
                request.book.mtime = info.st_mtime;
            }
            request.start = start;
            auto context = Object();
            Set(context.get(), "site", state.worker.SiteInfo(active_site).id);
            Set(context.get(), "id", book.id);
            Set(context.get(), "title", book.title);
            Set(context.get(), "chapter", chapter.id);
            Set(context.get(), "username", state.ui.username);
            request.boot_context = Encode(context.get());
            request.suspending = CancelPendingWork;
            request.on_boundary = [](int direction) {
                ScreenShowToast(direction > 0 ? LangString_WEB_NOVEL_LAST_CHAPTER
                                              : LangString_WEB_NOVEL_FIRST_CHAPTER);
            };
            request.opened = [book, chapter, translation, index, host_toc] {
                state.ui.last_chapter = chapter.id;
                state.ui.conflict_remote.clear();
                state.ui.sync_status = SyncStatus::Syncing;
                state.ui.page = index / kRows;
                if (!state.ui.username.empty()) {
                    TouchRecent(state.ui.recent, book, chapter);
                    state.ui.recent_page = 0;
                }
                Submit(
                    [book, chapter](Service& service) {
                        if (!service.RecordRecent(book, chapter))
                            ESP_LOGW("WebNovel", "recent save: %s", service.error.c_str());
                        bool dirty = false;
                        const bool ok = service.Shown(book, chapter, false, &dirty);
                        if (!ok) {
                            auto error = service.error;
                            ESP_LOGW("WebNovel", "reading progress: %s", error.c_str());
                            if (error == LangString_WEB_NOVEL_LOGIN_EXPIRED)
                                Worker::PostToUi([error] {
                                    if (BookExternalIsActive())
                                        ScreenShowToast(error.c_str());
                                });
                        }
                        Worker::PostToUi([book_id = book.id, dirty] {
                            if (state.ui.novel.id != book_id)
                                return;
                            state.ui.sync_status = dirty ? SyncStatus::Pending : SyncStatus::Synced;
                            Repaint();
                        });
                    },
                    /*needs_sd=*/true, /*cancellable=*/false);
                if (state.ui.prefetch) {
                    const int next = host_toc.Adjacent(1);
                    if (next >= 0) {
                        auto following = state.ui.chapters[next];
                        Submit([book, following, translation](Service& service) {
                            Download(service, book, following, translation);
                        });
                    }
                }
            };
            BookExternalOpen(std::move(request));
        });
    });
}
void Login() {
    if (state.ui.busy)
        return;
    if (state.ui.view != View::Login)
        state.ui.login_return = state.ui.view;
    state.ui.view = View::Login;
    state.ui.busy = true;
    state.ui.message = LangString_WEB_NOVEL_STARTING_PORTAL;
    Repaint();
    state.worker.portal_stop_requested.store(false);
    const unsigned generation = state.worker.BumpEpoch();
    const auto active_site = state.worker.ActiveSite();
    state.portal_deadline = esp_timer_get_time() + kPortalLifetimeUs;
    Submit([generation, active_site](Service& service) {
        if (!service.Ready()) {
            auto error = service.error;
            Complete(generation, [error] { state.ui.message = error; });
            return;
        }
        auto url = StartPortal([generation, active_site](std::string body) {
            return state.worker.TrySubmit(
                [generation, body = std::move(body)](Service& service) {
                    if (!state.portal_live.load())
                        return;
                    auto input = Parse(body);
                    auto action = Text(input.get(), "action");
                    auto form = ApplyForm(input.get(), service);
                    ESP_LOGI("WebNovel", "phone action=%s ok=%d", action.c_str(), form.ok);
                    if (!form.ok)
                        ESP_LOGW("WebNovel", "operation failed: %s", form.message.c_str());
                    PortalStatus(form.message, service.PublicConfig());
                    auto user = service.Username();
                    auto proxy = service.ProxySummary();
                    Worker::PostToUi([generation, action, ok = form.ok, status_message = std::move(form.message), user,
                                      proxy] {
                        if (generation != state.worker.Epoch())
                            return;
                        state.ui.message = status_message;
                        state.ui.username = user;
                        state.ui.proxy_summary = proxy;
                        if (ok && action == "login") {
                            state.ui.catalog_pages.clear();
                            state.ui.folders_loaded = false;
                            StopLogin();
                            state.ui.view = View::Folders;
                            state.ui.page = 0;
                            LoadEntry();
                        }
                        Repaint();
                    });
                },
                active_site);
        }, LangString_WEB_NOVEL_PORTAL_READY, service.PublicConfig());
        state.portal_live.store(!url.empty());
        if (generation != state.worker.Epoch() || state.worker.portal_stop_requested.exchange(false)) {
            state.portal_live.store(false);
            StopPortal();
            return;
        }
        Complete(generation, [url] {
            state.ui.portal_url = url;
            state.portal_deadline = esp_timer_get_time() + kPortalLifetimeUs;
            state.ui.message = url.empty() ? LangString_WEB_NOVEL_PORTAL_FAILED : "";
        });
    });
}
const std::vector<Item>& Rows() {
    static const std::vector<Item> empty;
    auto rows = CurrentView().rows;
    return rows ? state.ui.*rows : empty;
}
int PageCount(const std::vector<Item>& items, int rows_per_page) {
    return std::max(1, (int(items.size()) + rows_per_page - 1) / rows_per_page);
}
void Turn(int direction) {
    const auto& view = CurrentView();
    if (state.ui.busy || !view.rows)
        return;
    if (view.remote_paging) {
        if ((direction < 0 && state.ui.remote_page > 0) || (direction > 0 && state.ui.novels_have_next)) {
            state.ui.remote_page += direction;
            LoadNovels();
        }
    } else {
        int pages = PageCount(Rows(), view.rows_per_page);
        state.ui.page = std::clamp(state.ui.page + direction, 0, pages - 1);
        Repaint();
    }
}
void SwitchTab(View target) {
    if (state.ui.busy || target == state.ui.view || (target != View::Folders && target != View::Recent))
        return;
    if (state.ui.view == View::Folders)
        state.ui.folder_page = state.ui.page;
    else if (state.ui.view == View::Recent)
        state.ui.recent_page = state.ui.page;
    state.ui.view = target;
    state.ui.page = target == View::Recent ? state.ui.recent_page : state.ui.folder_page;
    state.ui.message.clear();
    if (target == View::Folders && !state.ui.folders_loaded && !state.ui.username.empty()) {
        LoadFolders();
        return;
    }
    Repaint();
}
void OpenSettings() {
    if (!state.ui.busy && state.ui.view != View::Settings) {
        state.ui.settings_return = state.ui.view;
        state.ui.view = View::Settings;
        state.ui.message.clear();
        Repaint();
    }
}
void ContinueReading() {
    if (state.ui.view != View::Toc)
        return;
    for (size_t i = 0; i < state.ui.chapters.size(); ++i) {
        if (!state.ui.last_chapter.empty() && state.ui.chapters[i].id == state.ui.last_chapter) {
            OpenChapter(i);
            return;
        }
    }
    for (size_t i = 0; i < state.ui.chapters.size(); ++i) {
        if (!state.ui.chapters[i].volume) {
            OpenChapter(i);
            return;
        }
    }
}
void SetTranslation(std::string selected) {
    if (state.ui.busy || state.ui.view != View::Toc || selected == state.ui.mode)
        return;
    state.ui.busy = true;
    Repaint();
    const unsigned generation = state.worker.BumpEpoch();
    Submit([selected, generation](Service& service) {
        const bool ok = service.SetTranslation(selected);
        Complete(generation, [selected, ok] {
            if (ok)
                state.ui.mode = selected;
            else
                state.ui.message = LangString_WEB_NOVEL_SETTING_SAVE_FAILED;
        });
    });
}
void SetPrefetch(bool enabled) {
    if (state.ui.busy || enabled == state.ui.prefetch)
        return;
    state.ui.busy = true;
    Repaint();
    const unsigned generation = state.worker.BumpEpoch();
    Submit([generation, enabled](Service& service) {
        const bool ok = service.SetPrefetch(enabled);
        Complete(generation, [enabled, ok] {
            if (ok)
                state.ui.prefetch = enabled;
            else
                state.ui.message = LangString_WEB_NOVEL_SETTING_SAVE_FAILED;
        });
    });
}
std::string CacheSummary(const CacheUsage& usage) {
    if (!usage.ok)
        return LangString_WEB_NOVEL_CACHE_MEASURE_FAILED;
    if (!usage.files)
        return LangString_WEB_NOVEL_CACHE_EMPTY;
    const bool megabytes = usage.bytes >= 1024 * 1024;
    const auto* format = megabytes ? LangString_WEB_NOVEL_CACHE_MB_FMT : LangString_WEB_NOVEL_CACHE_KB_FMT;
    const double size = double(usage.bytes) / (megabytes ? 1024 * 1024 : 1024);
    return Format(format, size, usage.files);
}
void ManageCache(bool clear) {
    if (state.ui.busy)
        return;
    state.ui.busy = true;
    state.ui.message.clear();
    Repaint();
    const unsigned generation = state.worker.BumpEpoch();
    Submit([generation, clear](Service& service) {
        auto usage = clear ? ClearCache(service.Root()) : MeasureCache(service.Root());
        Complete(generation, [usage, clear] {
            if (clear) {
                state.ui.catalog_pages.clear();
                state.ui.cache_summary = usage.ok ? LangString_WEB_NOVEL_CACHE_CLEARED
                                                  : LangString_WEB_NOVEL_CACHE_CLEAR_FAILED;
            } else {
                state.ui.cache_summary = CacheSummary(usage);
            }
        });
    });
}
void Logout() {
    if (state.ui.busy)
        return;
    state.ui.busy = true;
    Repaint();
    const unsigned generation = state.worker.BumpEpoch();
    Submit([generation](Service& service) {
        const bool ok = service.Logout();
        Complete(generation, [ok] {
            if (ok) {
                state.ui.username.clear();
                state.ui.folders.clear();
                state.ui.folders_loaded = false;
                state.ui.recent.clear();
                state.ui.novels.clear();
                state.ui.chapters.clear();
                state.ui.reader_toc.reset();
                state.ui.catalog_pages.clear();
                state.ui.folder_page = 0;
                state.ui.recent_page = 0;
            }
            state.ui.message = ok ? LangString_WEB_NOVEL_LOGOUT_DONE : LangString_WEB_NOVEL_LOGOUT_FAILED;
        });
    });
}
void OpenItem(View source, int index) {
    if (state.ui.busy || state.ui.view != source)
        return;
    const auto& items = Rows();
    if (index < 0 || index >= static_cast<int>(items.size()))
        return;
    if (state.ui.view == View::Folders) {
        state.ui.folder_page = state.ui.page;
        state.ui.folder = items[index];
        state.ui.remote_page = 0;
        state.ui.page = 0;
        LoadNovels();
    } else if (state.ui.view == View::Recent) {
        state.ui.recent_page = state.ui.page;
        state.ui.toc_return = View::Recent;
        state.ui.novel = items[index];
        state.ui.page = 0;
        LoadToc();
    } else if (state.ui.view == View::Novels) {
        state.ui.toc_return = View::Novels;
        state.ui.novel = items[index];
        state.ui.page = 0;
        LoadToc();
    } else {
        OpenChapter(index);
    }
}

// --- UI 控件绘制（内联，无额外 DTO/回调层） ---
void Strip(lv_obj_t* object) {
    lv_obj_remove_style_all(object);
    lv_obj_clear_flag(object, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(object, LV_OBJ_FLAG_CLICKABLE);
}
lv_obj_t* Column(lv_obj_t* parent) {
    auto* object = lv_obj_create(parent);
    Strip(object);
    lv_obj_set_width(object, LV_PCT(100));
    lv_obj_set_height(object, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(object, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(object, kGap, 0);
    return object;
}
lv_obj_t* Row(lv_obj_t* parent, lv_coord_t height) {
    auto* object = lv_obj_create(parent);
    Strip(object);
    lv_obj_set_size(object, LV_PCT(100), height);
    lv_obj_set_flex_flow(object, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(object, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(object, UiSx(8), 0);
    return object;
}
lv_obj_t* TextLabel(lv_obj_t* parent, const std::string& text, bool title = false) {
    auto* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, title ? UiFont(UiFontRole::Title) : UiFont(), 0);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text(label, text.c_str());
    return label;
}
void FitLeft(lv_obj_t* label, int width, int height, const lv_font_t* font = nullptr) {
    ScreenFitLabel(label, width, height, font);
    lv_obj_set_height(label, height);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, 0);
}
void AttachClick(lv_obj_t* object, lv_event_cb_t cb, void* data = nullptr) {
    lv_obj_add_flag(object, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(object);
    lv_obj_add_event_cb(object, cb, LV_EVENT_CLICKED, data);
}
lv_obj_t* LinkButton(lv_obj_t* parent, const char* text, lv_event_cb_t cb, bool enabled = true) {
    auto* object = lv_obj_create(parent);
    Strip(object);
    lv_obj_set_size(object, LV_SIZE_CONTENT, LV_PCT(100));
    lv_obj_set_style_pad_hor(object, UiSx(4), 0);
    auto* label = TextLabel(object, text);
    lv_obj_set_style_border_side(label, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(label, UiSx(1), 0);
    lv_obj_set_style_border_color(label, UiColorForeground(), 0);
    lv_obj_set_style_pad_bottom(label, UiSy(2), 0);
    lv_obj_center(label);
    AttachClick(object, cb);
    if (!enabled)
        lv_obj_add_state(object, LV_STATE_DISABLED);
    return object;
}
lv_obj_t* OptionButton(lv_obj_t* parent, const char* title, lv_event_cb_t cb, intptr_t data = 0,
                       bool selected = false) {
    auto* button = ScreenCreateSelectableOption(parent, title, cb, data);
    ScreenStyleSelectable(button, lv_obj_get_child(button, 0), selected);
    return button;
}

void BuildHeader(lv_obj_t* content, const std::string& heading, const std::string& subtitle, bool secondary) {
    auto* header = Row(content, kHeaderHeight);
    auto* heading_lbl = TextLabel(header, heading, true);
    lv_obj_set_style_max_width(heading_lbl, LV_PCT(45), 0);
    lv_label_set_long_mode(heading_lbl, LV_LABEL_LONG_DOT);
    auto* status = TextLabel(header, state.ui.message);
    auto* small = UiFont(UiFontRole::Caption);
    lv_obj_set_style_text_font(status, small, 0);
    lv_obj_set_width(status, 0);
    lv_obj_set_height(status, small->line_height);
    lv_obj_set_flex_grow(status, 1);
    lv_label_set_long_mode(status, LV_LABEL_LONG_DOT);
    LinkButton(header, secondary ? LangString_WEB_NOVEL_BACK : LangString_WEB_NOVEL_SETTINGS,
               secondary ? [](lv_event_t*) { Back(); } : [](lv_event_t*) { OpenSettings(); },
               secondary || !state.ui.busy);
    if (!subtitle.empty()) {
        auto* sub = TextLabel(content, subtitle);
        lv_obj_set_width(sub, LV_PCT(100));
        FitLeft(sub, DISPLAY_CONTENT_W - 2 * kPad, UiSy(44));
    }
}
void BuildTabs(lv_obj_t* content) {
    auto* row = Row(content, kScreenOptionH);
    for (const auto& [view, label] : {
             std::pair{View::Recent, LangString_WEB_NOVEL_TAB_RECENT},
             std::pair{View::Folders, LangString_WEB_NOVEL_TAB_FAVORITES}}) {
        auto* option = OptionButton(
            row, label, [](lv_event_t* e) { SwitchTab(static_cast<View>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)))); },
            static_cast<intptr_t>(view), state.ui.view == view);
        lv_obj_set_width(option, 0);
        lv_obj_set_flex_grow(option, 1);
        if (state.ui.busy)
            lv_obj_add_state(option, LV_STATE_DISABLED);
    }
}
void BuildTranslations(lv_obj_t* content) {
    const auto choices = state.worker.TranslationChoices(state.worker.ActiveSite());
    if (choices.empty())
        return;
    auto* row = Row(content, kScreenOptionH);
    for (const auto& translation : choices) {
        auto* option = OptionButton(
            row, translation.title,
            [](lv_event_t* e) { SetTranslation(static_cast<const char*>(lv_event_get_user_data(e))); },
            reinterpret_cast<intptr_t>(translation.id), state.ui.mode == translation.id);
        lv_obj_set_width(option, 0);
        lv_obj_set_flex_grow(option, 1);
        if (state.ui.busy)
            lv_obj_add_state(option, LV_STATE_DISABLED);
    }
}
void BuildContinueCard(lv_obj_t* content) {
    constexpr lv_coord_t kSyncWidth = UiSx(84);
    std::string chapter = LangString_WEB_NOVEL_FROM_FIRST;
    for (const auto& item : state.ui.chapters)
        if (!item.volume && item.id == state.ui.last_chapter)
            chapter = item.title;
    auto* row = Row(content, UiSy(80));
    auto* card = Column(row);
    lv_obj_set_width(card, 0);
    lv_obj_set_flex_grow(card, 1);
    lv_obj_set_height(card, LV_PCT(100));
    lv_obj_set_style_bg_color(card, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(card, UiColorBackground(), 0);
    lv_obj_set_style_radius(card, UiSx(10), 0);
    lv_obj_set_style_pad_all(card, UiSx(12), 0);
    lv_obj_set_style_pad_row(card, UiSy(4), 0);
    TextLabel(card, state.ui.last_chapter.empty() ? LangString_WEB_NOVEL_START_READING
                                                  : LangString_WEB_NOVEL_CONTINUE_READING);
    auto* label = TextLabel(card, chapter, true);
    const int available = UiSy(80) - 2 * UiSx(12) - UiSy(4) - UiFont()->line_height;
    const int card_width = DISPLAY_CONTENT_W - 2 * kPad - (kSyncWidth + UiSx(8));
    FitLeft(label, card_width - 2 * UiSx(12), available, UiFont(UiFontRole::Title));
    AttachClick(card, [](lv_event_t*) { ContinueReading(); });
    if (state.ui.busy)
        lv_obj_add_state(card, LV_STATE_DISABLED);

    const char* icon = FONT_AWESOME_CIRCLE_CHECK;
    const char* status_text = LangString_WEB_NOVEL_SYNC_SYNCED;
    switch (state.ui.sync_status) {
    case SyncStatus::Synced: break;
    case SyncStatus::Syncing:
        icon = FONT_AWESOME_ARROWS_ROTATE;
        status_text = LangString_WEB_NOVEL_SYNC_SYNCING;
        break;
    case SyncStatus::Pending:
        icon = FONT_AWESOME_CLOUD_ARROW_UP;
        status_text = LangString_WEB_NOVEL_SYNC_PENDING;
        break;
    case SyncStatus::Conflict:
        icon = FONT_AWESOME_TRIANGLE_EXCLAMATION;
        status_text = LangString_WEB_NOVEL_SYNC_CONFLICT;
        break;
    }
    auto* sync = Column(row);
    lv_obj_set_size(sync, kSyncWidth, LV_PCT(100));
    lv_obj_set_flex_align(sync, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(sync, UiSy(4), 0);
    auto* glyph = TextLabel(sync, icon);
    lv_obj_set_style_text_font(glyph, &font_awesome_30_1, 0);
    auto* caption = TextLabel(sync, status_text);
    lv_obj_set_style_text_font(caption, UiFont(UiFontRole::Caption), 0);
    if (state.ui.sync_status == SyncStatus::Conflict) {
        lv_obj_set_style_border_side(caption, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(caption, UiSx(1), 0);
        lv_obj_set_style_border_color(caption, UiColorForeground(), 0);
        lv_obj_set_style_pad_bottom(caption, UiSy(2), 0);
    }
    AttachClick(sync, [](lv_event_t*) { SyncProgress(); });
    if (state.ui.busy || state.ui.sync_status == SyncStatus::Syncing)
        lv_obj_add_state(sync, LV_STATE_DISABLED);
}
void BuildList(lv_obj_t* content, const ViewSpec& spec) {
    const bool recent = state.ui.view == View::Recent;
    const bool is_toc = state.ui.view == View::Toc;
    const auto& items = Rows();
    const int page_index = spec.remote_paging ? state.ui.remote_page : state.ui.page;
    const int page_count = spec.remote_paging ? state.ui.novel_pages : PageCount(items, spec.rows_per_page);

    auto* frame = Column(content);
    lv_obj_set_height(frame, 0);
    lv_obj_set_flex_grow(frame, 1);
    lv_obj_set_style_pad_all(frame, UiSx(10), 0);
    lv_obj_set_style_pad_row(frame, 0, 0);
    lv_obj_set_style_border_width(frame, UiSx(2), 0);
    lv_obj_set_style_border_color(frame, UiColorForeground(), 0);
    lv_obj_set_style_radius(frame, UiSx(10), 0);
    auto* list = Column(frame);
    lv_obj_set_height(list, 0);
    lv_obj_set_flex_grow(list, 1);
    lv_obj_set_style_pad_row(list, 0, 0);
    if (!recent) {
        auto* toolbar = Row(frame, kScreenOptionH);
        lv_obj_set_style_border_side(toolbar, LV_BORDER_SIDE_TOP, 0);
        lv_obj_set_style_border_width(toolbar, UiSx(1), 0);
        lv_obj_set_style_border_color(toolbar, UiColorForeground(), 0);
        lv_obj_set_flex_align(toolbar, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        LinkButton(toolbar, LangString_WEB_NOVEL_REFRESH, [](lv_event_t*) { Refresh(); }, !state.ui.busy);
    }
    lv_obj_update_layout(content);

    std::vector<std::pair<lv_obj_t*, bool>> titles;
    std::vector<std::pair<lv_obj_t*, const lv_font_t*>> recent_labels;
    if (items.empty()) {
        auto* box = Column(list);
        lv_obj_set_height(box, LV_PCT(100));
        lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        if (!state.ui.busy) {
            const bool need_login = state.ui.username.empty();
            const char* empty_text = recent ? LangString_WEB_NOVEL_NO_RECENT : LangString_WEB_NOVEL_NO_ITEMS;
            TextLabel(box, need_login ? LangString_WEB_NOVEL_LOGIN_TO_VIEW : empty_text, true);
            if (need_login) {
                TextLabel(box, LangString_WEB_NOVEL_LOGIN_ON_PHONE);
                auto* button = OptionButton(box, LangString_WEB_NOVEL_SCAN_LOGIN, [](lv_event_t*) { Login(); }, 0, true);
                lv_obj_set_width(button, UiSx(220));
            }
        }
    } else {
        const int first = spec.remote_paging ? 0 : page_index * spec.rows_per_page;
        const int end = std::min<int>(items.size(), first + spec.rows_per_page);
        int chapter_number = 0;
        for (int i = 0; i < first; ++i)
            if (!items[i].volume)
                ++chapter_number;
        const View source = state.ui.view;
        auto on_row = [](lv_event_t* e) {
            const intptr_t packed = reinterpret_cast<intptr_t>(lv_event_get_user_data(e));
            OpenItem(static_cast<View>(packed >> 16), static_cast<int>(packed & 0xFFFF));
        };
        for (int i = first; i < end; ++i) {
            const auto& item = items[i];
            void* packed = reinterpret_cast<void*>((static_cast<intptr_t>(source) << 16) | i);
            if (recent) {
                auto* row = Column(list);
                lv_obj_set_height(row, 0);
                lv_obj_set_flex_grow(row, 1);
                lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
                lv_obj_set_style_pad_hor(row, UiSx(8), 0);
                lv_obj_set_style_pad_row(row, UiSy(4), 0);
                lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
                lv_obj_set_style_border_width(row, i + 1 < end ? 1 : 0, 0);
                lv_obj_set_style_border_color(row, UiColorForeground(), 0);
                auto* title = TextLabel(row, item.title.empty() ? LangString_WEB_NOVEL_UNNAMED : item.title);
                lv_obj_set_width(title, LV_PCT(100));
                recent_labels.emplace_back(title, UiFont());
                if (!item.resume_title.empty()) {
                    auto* chapter_font = UiFont(UiFontRole::Caption);
                    auto* chapter = TextLabel(row, item.resume_title);
                    lv_obj_set_style_text_font(chapter, chapter_font, 0);
                    lv_obj_set_width(chapter, LV_PCT(100));
                    recent_labels.emplace_back(chapter, chapter_font);
                }
                AttachClick(row, on_row, packed);
                if (state.ui.busy)
                    lv_obj_add_state(row, LV_STATE_DISABLED);
                continue;
            }
            auto* row = Row(list, 0);
            lv_obj_set_flex_grow(row, 1);
            lv_obj_set_style_pad_hor(row, UiSx(8), 0);
            lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
            lv_obj_set_style_border_width(row, i + 1 < end ? 1 : 0, 0);
            lv_obj_set_style_border_color(row, UiColorForeground(), 0);
            if (is_toc && !item.volume) {
                auto* number = TextLabel(row, std::to_string(++chapter_number));
                lv_obj_set_width(number, UiSx(42));
                lv_obj_set_style_text_align(number, LV_TEXT_ALIGN_CENTER, 0);
            }
            auto* title = TextLabel(row, item.title.empty() ? LangString_WEB_NOVEL_UNNAMED : item.title, item.volume);
            lv_obj_set_width(title, 0);
            lv_obj_set_flex_grow(title, 1);
            titles.emplace_back(title, item.volume);
            if (is_toc && !item.volume && item.id == state.ui.last_chapter)
                TextLabel(row, LangString_WEB_NOVEL_LAST_READ);
            if (!item.volume) {
                AttachClick(row, on_row, packed);
                if (state.ui.busy)
                    lv_obj_add_state(row, LV_STATE_DISABLED);
            }
        }
        for (int i = end - first; i < spec.rows_per_page; ++i) {
            auto* space = Column(list);
            lv_obj_set_height(space, 0);
            lv_obj_set_flex_grow(space, 1);
        }
    }
    auto* footer = Row(content, kFooterHeight);
    auto text = page_count > 0 ? std::to_string(page_index + 1) + " / " + std::to_string(page_count)
                               : Format(LangString_WEB_NOVEL_PAGE_FMT, page_index + 1);
    auto* count = TextLabel(footer, text);
    lv_obj_set_width(count, LV_PCT(100));
    lv_obj_set_style_text_align(count, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_update_layout(content);
    for (const auto& [label, font] : recent_labels)
        FitLeft(label, lv_obj_get_width(label), font->line_height, font);
    for (const auto& [label, volume] : titles) {
        auto* font = volume ? UiFont(UiFontRole::Title) : UiFont();
        const int width = lv_obj_get_width(label);
        const int available = lv_obj_get_content_height(lv_obj_get_parent(label));
        ScreenFitLabel(label, width, font->line_height, font);
        lv_point_t extent;
        lv_text_get_size(&extent, lv_label_get_text(label), lv_obj_get_style_text_font(label, LV_PART_MAIN), 0, 0,
                         width, LV_TEXT_FLAG_NONE);
        lv_obj_set_height(label, std::min<int>(extent.y, available));
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, 0);
    }
}
void BuildSettings(lv_obj_t* content) {
    auto* account = Column(content);
    TextLabel(account, LangString_WEB_NOVEL_ACCOUNT_CONNECTION, true);
    for (const auto& text :
         {Format(LangString_WEB_NOVEL_ACCOUNT_FMT,
                 state.ui.username.empty() ? LangString_WEB_NOVEL_LOGGED_OUT : state.ui.username.c_str()),
          Format(LangString_WEB_NOVEL_PROXY_FMT,
                 state.ui.proxy_summary.empty() ? LangString_WEB_NOVEL_PROXY_DIRECT : state.ui.proxy_summary.c_str())}) {
        auto* label = TextLabel(account, text);
        FitLeft(label, DISPLAY_CONTENT_W - 2 * kPad, UiFont()->line_height);
    }
    auto* login = OptionButton(account, LangString_WEB_NOVEL_PHONE_SETUP, [](lv_event_t*) { Login(); });
    lv_obj_set_style_pad_left(login, UiSx(38), 0);
    auto* icon = TextLabel(login, FONT_AWESOME_WIFI);
    lv_obj_add_flag(icon, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_style_text_font(icon, &font_awesome_30_1, 0);
    lv_obj_align(icon, LV_ALIGN_LEFT_MID, -UiSx(28), 0);
    if (state.ui.busy)
        lv_obj_add_state(login, LV_STATE_DISABLED);
    auto* logout = OptionButton(account, LangString_WEB_NOVEL_LOGOUT, [](lv_event_t*) { Logout(); });
    if (state.ui.busy || state.ui.username.empty())
        lv_obj_add_state(logout, LV_STATE_DISABLED);
    if (state.ui.username.empty())
        lv_obj_set_style_opa(logout, LV_OPA_40, 0);

    auto* reading = Column(content);
    lv_obj_set_style_pad_top(reading, UiSy(16), 0);
    TextLabel(reading, LangString_WEB_NOVEL_READING_EXPERIENCE, true);
    TextLabel(reading, LangString_WEB_NOVEL_PREFETCH);
    auto* choices = Row(reading, kScreenOptionH);
    for (bool enabled : {true, false}) {
        auto* button = OptionButton(
            choices, enabled ? LangString_WEB_NOVEL_ON : LangString_WEB_NOVEL_OFF,
            [](lv_event_t* e) { SetPrefetch(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)) != 0); },
            enabled ? 1 : 0, state.ui.prefetch == enabled);
        lv_obj_set_width(button, 0);
        lv_obj_set_flex_grow(button, 1);
        if (state.ui.busy)
            lv_obj_add_state(button, LV_STATE_DISABLED);
    }
    TextLabel(reading, LangString_WEB_NOVEL_PREFETCH_HINT);

    auto* cache = Column(content);
    lv_obj_set_style_pad_top(cache, UiSy(16), 0);
    TextLabel(cache, LangString_WEB_NOVEL_CACHE_TITLE, true);
    auto* summary = TextLabel(
        cache, state.ui.cache_summary.empty() ? LangString_WEB_NOVEL_CACHE_HINT : state.ui.cache_summary);
    FitLeft(summary, DISPLAY_CONTENT_W - 2 * kPad, UiFont()->line_height);
    auto* buttons = Row(cache, kScreenOptionH);
    for (const auto& [label, clear] : {
             std::pair{LangString_WEB_NOVEL_CACHE_MEASURE, 0},
             std::pair{LangString_WEB_NOVEL_CACHE_CLEAR, 1}}) {
        auto* button = OptionButton(
            buttons, label,
            [](lv_event_t* e) { ManageCache(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)) != 0); }, clear);
        lv_obj_set_width(button, 0);
        lv_obj_set_flex_grow(button, 1);
        if (state.ui.busy)
            lv_obj_add_state(button, LV_STATE_DISABLED);
    }
}
void BuildLogin(lv_obj_t* content) {
    auto* center = lv_obj_create(content);
    Strip(center);
    lv_obj_set_width(center, LV_PCT(100));
    lv_obj_set_height(center, 0);
    lv_obj_set_flex_grow(center, 1);
    if (!state.ui.portal_url.empty()) {
        auto* qr = UiCreateQrCode(center, UiSx(240));
        lv_obj_center(lv_obj_get_parent(qr));
        UiPaintQrCode(qr, state.ui.portal_url.c_str());
        auto* hint = TextLabel(content, LangString_WEB_NOVEL_SCAN_SETUP);
        lv_obj_set_width(hint, LV_PCT(100));
        lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    }
    auto* button = OptionButton(
        content, state.ui.portal_url.empty() ? LangString_WEB_NOVEL_OPEN_LOGIN : LangString_WEB_NOVEL_NEW_QR,
        [](lv_event_t*) { Login(); });
    if (state.ui.busy)
        lv_obj_add_state(button, LV_STATE_DISABLED);
}

void Render() {
    if (!state.root || !state.content)
        return;
    const auto& spec = CurrentView();
    if (spec.rows && !spec.remote_paging) {
        int pages = PageCount(Rows(), spec.rows_per_page);
        state.ui.page = std::clamp(state.ui.page, 0, pages - 1);
    }
    const auto& site = state.worker.SiteInfo(state.worker.ActiveSite());
    lv_obj_clean(state.content);
    lv_obj_set_style_pad_all(state.content, kPad, 0);
    lv_obj_set_style_pad_row(state.content, kGap, 0);
    lv_obj_set_flex_flow(state.content, LV_FLEX_FLOW_COLUMN);

    switch (state.ui.view) {
    case View::Folders:
    case View::Recent:
        BuildHeader(state.content, site.app_name, {}, false);
        BuildTabs(state.content);
        BuildList(state.content, spec);
        break;
    case View::Novels:
        BuildHeader(state.content, LangString_WEB_NOVEL_NOVELS_HEADING, state.ui.folder.title, false);
        BuildList(state.content, spec);
        break;
    case View::Toc:
        BuildHeader(state.content, LangString_WEB_NOVEL_TOC_HEADING,
                    state.ui.title.empty() ? state.ui.novel.title : state.ui.title, false);
        BuildTranslations(state.content);
        BuildContinueCard(state.content);
        BuildList(state.content, spec);
        break;
    case View::Settings:
        BuildHeader(state.content, Format(LangString_WEB_NOVEL_SETTINGS_HEADING_FMT, site.app_name), {}, true);
        BuildSettings(state.content);
        break;
    case View::Login:
        BuildHeader(state.content, LangString_WEB_NOVEL_LOGIN_HEADING, LangString_WEB_NOVEL_LOGIN_HINT, true);
        BuildLogin(state.content);
        break;
    case View::Count:
        break;
    }
}

void Initialize() {
    if (state.worker.Running())
        return;
    std::string error;
    if (!state.worker.Start(
            [](unsigned generation, std::string message) {
                Complete(generation, [message = std::move(message)] { state.ui.message = message; });
            },
            error)) {
        state.ui.message = std::move(error);
    }
}
void OnPortalTimeoutTick() {
    if (state.portal_live.load() && esp_timer_get_time() >= state.portal_deadline)
        CancelPendingWork();
}
void OnPowerEvent(UiPagePowerEvent event) {
    if (event == UiPagePowerEvent::StopTransfers || event == UiPagePowerEvent::PauseApplications ||
        event == UiPagePowerEvent::PauseViews) {
        if (state.ui.busy || state.portal_live.load())
            CancelPendingWork();
    }
}
void OnLeave() {
    ScreenDismissChoiceDialog();
    state.root = nullptr;
    state.content = nullptr;
    if (state.ui.busy || state.portal_live.load())
        CancelPendingWork();
}

lv_obj_t* CreateForSite(SiteIndex site_index, bool restoring = false) {
    BookExternalClear();
    if (!restoring && state.ui.busy) {
        state.worker.BumpEpoch();
        state.ui.busy = false;
        state.ui.message.clear();
    }
    Initialize();
    const auto& info = state.worker.SiteInfo(site_index);
    if (state.worker.ActiveSite() != site_index) {
        state.worker.BumpEpoch();
        StopLogin();
        state.worker.SetActiveSite(site_index);
        state.ui = {};
    }
    if (!restoring && !state.ui.entry_loaded && state.worker.Running())
        LoadEntry();
    auto* screen = lv_obj_create(nullptr);
    state.root = screen;
    lv_obj_set_style_bg_color(screen, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(screen, UiColorForeground(), 0);
    lv_obj_set_style_text_font(screen, UiFont(), 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    ScreenSetIsHome(false);
    auto status = ScreenCreateStatusBar(screen);
    state.content = lv_obj_create(screen);
    lv_obj_remove_style_all(state.content);
    lv_obj_set_size(state.content, LV_HOR_RES, LV_VER_RES - status.height);
    lv_obj_align(state.content, LV_ALIGN_TOP_MID, 0, status.height);
    lv_obj_clear_flag(state.content, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(state.content, LV_OBJ_FLAG_CLICKABLE);

    UiPageHooks hooks{};
    hooks.update = OnPortalTimeoutTick;
    hooks.power = OnPowerEvent;
    hooks.leave = OnLeave;
    hooks.update_ms = 1000;
    hooks.rebuild = Render;
    s_lifecycle.Bind(screen, hooks);
    if (!restoring)
        s_lifecycle.RequestRebuild(true);

    VkKeyScreenDesc keys{};
    keys.factory = info.factory;
    keys.on_key = [](const char* key) {
        if (std::string(key) == "vk_home")
            Back();
        else if (std::string(key) == "vk_prev")
            Turn(-1);
        else if (std::string(key) == "vk_next")
            Turn(1);
        return true;
    };
    VkKey_AttachScreen(screen, info.id, keys);
    return screen;
}
} // namespace

lv_obj_t* WebNovelScreen::CreateNovelia() {
    return CreateForSite(SiteIndex::Novelia);
}
lv_obj_t* WebNovelScreen::CreateNovalpie() {
    return CreateForSite(SiteIndex::Novalpie);
}
lv_obj_t* WebNovelScreen::RestoreReading(const std::string& path, const std::string& context) {
    auto saved = Parse(context);
    const auto* site = state.worker.FindSiteById(Text(saved.get(), "site"));
    if (!site)
        return nullptr;
    Item book{Text(saved.get(), "id"), Text(saved.get(), "title")};
    auto chapter = Text(saved.get(), "chapter");
    if (book.id.empty() || chapter.empty())
        return site->factory();
    auto* screen = CreateForSite(site->index, true);
    state.ui.novel = std::move(book);
    state.ui.toc_return = View::Folders;
    state.ui.view = View::Toc;
    if (state.worker.Running())
        LoadToc({path, std::move(chapter), Text(saved.get(), "username")});
    s_lifecycle.RequestRebuild(true);
    return screen;
}
