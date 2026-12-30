#include "web_novel_screen.h"
#include "business/web_novel/chapter_epub.h"
#include "business/web_novel/novalpie_site.h"
#include "business/web_novel/novelia_site.h"
#include "business/web_novel/web_novel_portal.h"
#include "business/web_novel/web_novel_service.h"
#include "web_novel_ui.h"
#include "assets/lang_web_novel.h"
#include "assets/lang_reader.h"
#include "assets/lang_screen.h"
#include "boards/common/board/board.h"
#include "boards/common/storage/sd_access.h"
#include "infra/tasks/task_create.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "ui/apps/book/book_external.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"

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

namespace {
using namespace web_novel;
using View = web_novel::ui::View;
using SyncStatus = web_novel::ui::SyncStatus;
using CatalogKey = std::tuple<std::string, std::string, int>;

enum class SiteIndex : size_t { Novelia = 0, Novalpie = 1, Count = 2 };
struct SiteMeta {
    SiteIndex index;
    const char* id;
    const char* app_name;
    lv_obj_t* (*factory)();
};
using Action = std::function<void()>;
using Job = std::function<void(Service&)>;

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
                Work* work;
                while (xQueueReceive(self.jobs, &work, portMAX_DELAY) == pdTRUE) {
                    {
                        PowerNeedHold power(PowerNeed::ForegroundNetwork);
                        auto& service = *self.services[static_cast<size_t>(work->site)];
                        const unsigned job_epoch = work->generation;
                        if (work->cancellable)
                            service.cancelled = [&self, job_epoch] { return job_epoch != self.epoch.load(); };
                        else
                            service.cancelled = {};
                        try {
                            if (!work->needs_sd) {
                                if (!work->cancellable || !service.cancelled())
                                    work->run(service);
                            } else if (!work->cancellable || !service.cancelled()) {
                                SdAccessTransaction sd;
                                if (sd && service.Init()) {
                                    if (!work->cancellable || !service.cancelled())
                                        work->run(service);
                                } else if (work->cancellable && self.on_sd_error) {
                                    self.on_sd_error(job_epoch, sd ? service.error : LangString_WEB_NOVEL_SD_BUSY);
                                }
                            }
                        } catch (const std::bad_alloc&) {
                            ESP_LOGE("WebNovel", "worker out of memory");
                            if (work->cancellable && self.on_sd_error)
                                self.on_sd_error(job_epoch, LangString_COMMON_MEMORY_RETRY);
                        }
                    }
                    delete work;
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
        auto* callback = new Action(std::move(action));
        if (!ScreenLvAsync(
                [](void* context) {
                    std::unique_ptr<Action> cb(static_cast<Action*>(context));
                    (*cb)();
                },
                callback)) {
            delete callback;
            ESP_LOGE("WebNovel", "UI callback dropped: adapter unavailable or queue full");
        }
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
    const SiteMeta* FindSiteByChapterPath(const std::string& path) {
        InitSites();
        for (size_t i = 0; i < services.size(); ++i) {
            const std::string prefix = services[i]->Root() + "/chapters/";
            if (path.rfind(prefix, 0) == 0)
                return &metas[i];
        }
        return nullptr;
    }
};

struct ViewState {
    View view = View::Folders;
    View settings_return = View::Folders;
    View login_return = View::Settings;
    View toc_return = View::Novels;
    std::vector<Item> folders, recent, novels, chapters;
    std::shared_ptr<const ReaderToc> reader_toc; // 与 chapters 同序，宿主回传的目录下标对两者都适用。
    Item folder, novel;
    std::string message, title, username, mode, portal_url;
    // prefetch 和空 proxy_summary 是首次配置结果返回前的 UI 占位，由 LoadFolders 一起更新。
    std::string last_chapter, conflict_remote, proxy_summary, cache_summary;
    SyncStatus sync_status = SyncStatus::Synced;
    bool busy = false, prefetch = true, was_standby = false, folders_loaded = false;
    int page = 0, remote_page = 0, novel_pages = 0, folder_page = 0, recent_page = 0;
    bool novels_have_next = false;
    std::map<CatalogKey, CatalogPage> catalog_pages;
};

struct State {
    Worker worker;
    std::atomic<bool> portal_live{false};

    // 以下状态仅由 UI 任务访问。
    int64_t portal_deadline = 0;
    lv_obj_t* root = nullptr;
    lv_obj_t* content = nullptr;
    ScreenPaintCoalesce paint;
    bool initialized = false;
    ViewState ui;
};
State state;
constexpr int kRows = web_novel::ui::kRows;
constexpr int kRecentRows = web_novel::ui::kRecentRows;
constexpr int64_t kPortalLifetimeUs = 10LL * 60 * 1000 * 1000;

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
        {nullptr, false, kRows}, // Settings
        {nullptr, false, kRows}, // Login
    };
    static_assert(std::size(views) == static_cast<size_t>(View::Count));
    return views[static_cast<unsigned>(state.ui.view)];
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
    ScreenPaintCoalesceRequest(&state.paint);
}
// 仅由 UI 任务调用；worker / 手机请求回调使用不访问 UI 状态的 TrySubmit。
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
    if (!state.portal_live.exchange(false))
        return;
    Submit([](Service&) { StopPortal(); }, /*needs_sd=*/false, /*cancellable=*/false);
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
        // 在途任务已丢弃，没有结果可等，不要把加载提示留在页面上。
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
        auto user = service.Username();
        auto translation = service.Translation();
        auto data = service.LoadFolders();
        auto proxy = service.ProxySummary();
        const bool fetch_next = service.Prefetch();
        Complete(generation, [items = std::move(data.items), error = std::move(data.error), user, translation,
                              fetch_next, proxy] {
            ESP_LOGI("WebNovel", "folders loaded: count=%u", (unsigned)items.size());
            if (error.empty())
                state.ui.catalog_pages.clear(); // 书架会一次替换所有分组共用的快照。
            state.ui.folders = items;
            state.ui.folders_loaded = true;
            state.ui.username = user;
            state.ui.proxy_summary = proxy;
            state.ui.mode = translation;
            state.ui.prefetch = fetch_next;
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
        auto user = service.Username();
        auto translation = service.Translation();
        auto recent = service.LoadRecent();
        auto proxy = service.ProxySummary();
        const bool fetch_next = service.Prefetch();
        if (!recent.empty()) {
            Complete(generation, [recent = std::move(recent), user, translation, fetch_next, proxy] {
                ESP_LOGI("WebNovel", "entry loaded: recent=%u", (unsigned)recent.size());
                state.ui.recent = recent;
                state.ui.username = user;
                state.ui.proxy_summary = proxy;
                state.ui.mode = translation;
                state.ui.prefetch = fetch_next;
                state.ui.view = View::Recent;
                state.ui.page = 0;
                state.ui.recent_page = 0;
                state.ui.message.clear();
            });
            return;
        }
        auto data = service.LoadFolders();
        Complete(generation, [items = std::move(data.items), error = std::move(data.error), user, translation,
                              fetch_next, proxy] {
            ESP_LOGI("WebNovel", "folders loaded: count=%u", (unsigned)items.size());
            if (error.empty())
                state.ui.catalog_pages.clear();
            state.ui.folders = items;
            state.ui.folders_loaded = true;
            state.ui.recent.clear();
            state.ui.username = user;
            state.ui.proxy_summary = proxy;
            state.ui.mode = translation;
            state.ui.prefetch = fetch_next;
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
            ESP_LOGI("WebNovel", "catalog page cache hit: page=%d", state.ui.remote_page + 1);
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
    if (!state.root || !lv_obj_is_valid(state.root))
        return;
    const auto choose = [book](bool use_remote, Item chosen) {
        state.ui.sync_status = SyncStatus::Syncing;
        Repaint();
        const unsigned generation = state.worker.Epoch();
        Submit([generation, book, use_remote, chosen = std::move(chosen)](Service& service) {
            const bool ok = use_remote ? service.AcceptRemoteProgress(book, chosen)
                                       : service.Shown(book, chosen, true);
            const bool dirty = service.LoadProgress(book).dirty;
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
        const auto user = service.Username();
        if (restoring && user != boot.username) {
            Complete(generation, [] { LoadEntry(); });
            return;
        }
        auto data = service.LoadDirectory(book, restoring ? FetchPolicy::PreferCache : FetchPolicy::Refresh);
        auto& items = data.items;
        const auto& book_title = data.title;
        auto reader_toc = std::make_shared<ReaderToc>();
        reader_toc->title = book_title.empty() ? book.title : book_title;
        reader_toc->entries.reserve(items.size());
        for (const auto& item : items)
            reader_toc->entries.push_back({item.title, !item.volume});
        auto resolved = service.ReconcileProgress(book, data, !restoring);
        const bool dirty = service.LoadProgress(book).dirty;
        const char* resume_source = resolved.chapter.empty()
                                        ? "first"
                                        : resolved.decision == ProgressDecision::Conflict
                                              ? "conflict"
                                              : resolved.decision == ProgressDecision::UseRemote ? "cloud" : "local";
        auto mode = service.Translation();
        auto proxy = service.ProxySummary();
        const bool prefetch = service.Prefetch();
        Complete(generation, [items = std::move(items), reader_toc, error = std::move(data.error), book_title,
                              resolved = std::move(resolved), dirty, remote_id = std::move(data.remote), resume_source,
                              boot, user, mode, proxy, prefetch]() mutable {
            ESP_LOGI("WebNovel", "directory loaded: count=%u resume=%s", (unsigned)items.size(), resume_source);
            state.ui.chapters = std::move(items);
            state.ui.reader_toc = reader_toc;
            state.ui.view = View::Toc;
            state.ui.message = error;
            state.ui.title = book_title;
            if (!book_title.empty())
                state.ui.novel.title = book_title;
            state.ui.last_chapter = resolved.chapter;
            if (resolved.decision == ProgressDecision::Conflict) {
                state.ui.sync_status = SyncStatus::Conflict;
                state.ui.conflict_remote = remote_id;
            } else {
                state.ui.sync_status = dirty ? SyncStatus::Pending : SyncStatus::Synced;
                state.ui.conflict_remote.clear();
            }
            if (!boot.path.empty()) {
                state.ui.username = user;
                state.ui.mode = mode;
                state.ui.proxy_summary = proxy;
                state.ui.prefetch = prefetch;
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
                const auto& available = result.available;
                if (!available.empty()) {
                    std::string names;
                    for (const auto& name : available)
                        names += (names.empty() ? "" : ", ") + name;
                    state.ui.message =
                        Format(LangString_NOVELIA_TRANSLATION_AVAILABLE_FMT, names.c_str());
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
                        const bool ok = service.Shown(book, chapter);
                        const bool dirty = service.LoadProgress(book).dirty;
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
    const unsigned generation = state.worker.BumpEpoch();
    const auto active_site = state.worker.ActiveSite();
    state.portal_deadline = esp_timer_get_time() + kPortalLifetimeUs;
    Submit([generation, active_site](Service& service) {
        if (!service.Ready()) {
            auto error = service.error;
            Complete(generation, [error] { state.ui.message = error; });
            return;
        }
        PortalStatus(LangString_WEB_NOVEL_PORTAL_READY, service.PublicConfig());
        auto url = StartPortal([generation, active_site](std::string body) {
            return state.worker.TrySubmit(
                [generation, body = std::move(body)](Service& service) {
                    if (generation != state.worker.Epoch() || !state.portal_live.load())
                        return;
                    auto input = Parse(body);
                    auto action = Text(input.get(), "action");
                    auto form = ApplyForm(input.get(), service);
                    const bool ok = form.ok;
                    const auto& status_message = form.message;
                    ESP_LOGI("WebNovel", "phone action=%s ok=%d", action.c_str(), ok);
                    if (!ok)
                        ESP_LOGW("WebNovel", "operation failed: %s", status_message.c_str());
                    PortalStatus(status_message, service.PublicConfig());
                    auto user = service.Username();
                    auto proxy = service.ProxySummary();
                    Worker::PostToUi([generation, action, ok, status_message, user, proxy] {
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
        });
        if (generation != state.worker.Epoch()) {
            StopPortal();
            return;
        }
        state.portal_live.store(!url.empty());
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
void OpenItem(View source, const Item& item, int index) {
    if (state.ui.busy || state.ui.view != source)
        return;
    if (state.ui.view == View::Folders) {
        state.ui.folder_page = state.ui.page;
        state.ui.folder = item;
        state.ui.remote_page = 0;
        state.ui.page = 0;
        LoadNovels();
    } else if (state.ui.view == View::Recent) {
        state.ui.recent_page = state.ui.page;
        state.ui.toc_return = View::Recent;
        state.ui.novel = item;
        state.ui.page = 0;
        LoadToc();
    } else if (state.ui.view == View::Novels) {
        state.ui.toc_return = View::Novels;
        state.ui.novel = item;
        state.ui.page = 0;
        LoadToc();
    } else {
        OpenChapter(index);
    }
}
void Render() {
    if (!state.root || !state.content || lv_screen_active() != state.root)
        return;
    const auto& view = CurrentView();
    if (view.rows && !view.remote_paging) {
        int pages = PageCount(Rows(), view.rows_per_page);
        state.ui.page = std::clamp(state.ui.page, 0, pages - 1);
    }
    const auto& site = state.worker.SiteInfo(state.worker.ActiveSite());
    web_novel::ui::Page data{Rows()};
    data.view = state.ui.view;
    switch (state.ui.view) {
    case View::Folders:
    case View::Recent:
        data.heading = site.app_name;
        break;
    case View::Novels:
        data.heading = LangString_WEB_NOVEL_NOVELS_HEADING;
        data.subtitle = state.ui.folder.title;
        break;
    case View::Toc:
        data.heading = LangString_WEB_NOVEL_TOC_HEADING;
        data.subtitle = state.ui.title.empty() ? state.ui.novel.title : state.ui.title;
        break;
    case View::Settings:
        data.heading = Format(LangString_WEB_NOVEL_SETTINGS_HEADING_FMT, site.app_name);
        break;
    case View::Login:
        data.heading = LangString_WEB_NOVEL_LOGIN_HEADING;
        data.subtitle = LangString_WEB_NOVEL_LOGIN_HINT;
        break;
    case View::Count:
        return;
    }
    data.message = state.ui.message;
    data.username = state.ui.username;
    data.proxy_summary = state.ui.proxy_summary;
    data.translation = state.ui.mode;
    data.translations = state.worker.TranslationChoices(state.worker.ActiveSite());
    data.last_chapter = state.ui.last_chapter;
    data.sync_status = state.ui.sync_status;
    data.qr_url = state.ui.portal_url;
    data.busy = state.ui.busy;
    data.prefetch = state.ui.prefetch;
    data.cache_summary = state.ui.cache_summary;
    data.index = view.remote_paging ? state.ui.remote_page : state.ui.page;
    data.count = view.remote_paging ? state.ui.novel_pages : PageCount(Rows(), view.rows_per_page);

    web_novel::ui::Actions actions;
    actions.back = Back;
    actions.settings = OpenSettings;
    actions.login = Login;
    actions.refresh = Refresh;
    actions.switch_tab = SwitchTab;
    actions.open = [source = state.ui.view](const Item& item, int index) { OpenItem(source, item, index); };
    actions.continue_reading = ContinueReading;
    actions.sync = SyncProgress;
    if (!data.translations.empty())
        actions.set_translation = SetTranslation;
    actions.set_prefetch = SetPrefetch;
    actions.logout = Logout;
    actions.measure_cache = [] { ManageCache(false); };
    actions.clear_cache = [] { ManageCache(true); };
    web_novel::ui::Render(state.content, data, actions);
}
void Initialize() {
    state.paint.paint = Render;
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
lv_obj_t* CreateForSite(SiteIndex site_index, bool restoring = false) {
    BookExternalClear();
    if (!restoring && state.ui.busy) {
        state.worker.BumpEpoch();
        state.ui.busy = false;
        state.ui.message.clear();
    }
    const bool first = !state.initialized;
    Initialize();
    if (state.worker.Running())
        state.initialized = true;
    const auto& info = state.worker.SiteInfo(site_index);
    if (state.worker.ActiveSite() != site_index) {
        state.worker.BumpEpoch();
        StopLogin();
        state.worker.SetActiveSite(site_index);
        state.ui = {};
        if (!restoring && state.worker.Running())
            LoadEntry();
    } else if (!restoring && first && state.worker.Running()) {
        LoadEntry();
    }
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
    auto* timer = lv_timer_create(
        [](lv_timer_t* timer) {
            if (lv_timer_get_user_data(timer) != state.root)
                return;
            const bool standby = StandbyPresentation::IsActive();
            if ((standby && !state.ui.was_standby) ||
                (state.portal_live.load() && esp_timer_get_time() >= state.portal_deadline)) {
                CancelPendingWork();
            }
            state.ui.was_standby = standby;
        },
        100, screen);
    lv_obj_add_event_cb(
        screen,
        [](lv_event_t* event) {
            if (auto* timer = static_cast<lv_timer_t*>(lv_event_get_user_data(event)))
                lv_timer_delete(timer);
            if (lv_event_get_target(event) == state.root) {
                ScreenDismissChoiceDialog();
                state.root = nullptr;
                state.content = nullptr;
                if (state.ui.busy || state.portal_live.load())
                    CancelPendingWork();
            }
        },
        LV_EVENT_DELETE, timer);
    lv_obj_add_event_cb(screen, [](lv_event_t*) { Repaint(); }, LV_EVENT_SCREEN_LOADED, nullptr);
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
        site = state.worker.FindSiteByChapterPath(path);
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
    return screen;
}
