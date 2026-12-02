#include "web_novel_worker.h"
#include "web_novel_screen.h"
#include "novelia_site.h"
#include "novalpie_site.h"
#include "assets/lang_web_novel.h"
#include "assets/lang_screen.h"
#include "boards/common/board/board.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "ui/common/runtime/lvgl/ui_dispatch.h"
#include "boards/common/storage/sd_access.h"
#include "infra/tasks/task_create.h"

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <esp_log.h>

#include <array>
#include <atomic>
#include <memory>
#include <new>
#include <utility>

namespace web_novel {
namespace {
struct Work {
    Job run;
    bool needs_sd = true;
    bool cancellable = true;
    unsigned generation = 0;
    SiteIndex site = SiteIndex::Novelia;
};

struct WorkerState {
    std::atomic<SiteIndex> site{SiteIndex::Novelia}; // HTTP 配置页也可以向当前站点提交任务。
    QueueHandle_t jobs = nullptr;                    // worker 随固件存活，无工作时阻塞于队列。
    std::atomic<unsigned> epoch{0};
    bool started = false;
    std::function<void(unsigned, std::string)> on_sd_error;
    std::array<std::unique_ptr<Service>, static_cast<size_t>(SiteIndex::Count)> services;
    std::array<SiteMeta, static_cast<size_t>(SiteIndex::Count)> metas{};
};
WorkerState worker;

void InitSiteMetas() {
    if (worker.services[0])
        return;
    worker.services[static_cast<size_t>(SiteIndex::Novelia)] = std::make_unique<NoveliaService>();
    worker.services[static_cast<size_t>(SiteIndex::Novalpie)] = std::make_unique<NovalpieService>();
    const std::array<lv_obj_t* (*)(), static_cast<size_t>(SiteIndex::Count)> factories = {
        WebNovelScreen::CreateNovelia,
        WebNovelScreen::CreateNovalpie,
    };
    for (size_t i = 0; i < worker.services.size(); ++i) {
        auto& service = *worker.services[i];
        service.network_ready = [] { return Board::GetInstance().EnsureNetworkReady(); };
        service.network_present = [] { return Board::GetInstance().IsNetworkReady(); };
        worker.metas[i] = {static_cast<SiteIndex>(i), service.SiteId(), service.AppName(), factories[i]};
    }
}
} // namespace

bool Worker::Start(std::function<void(unsigned, std::string)> on_sd_error, std::string& out_error) {
    InitSiteMetas();
    if (worker.started)
        return worker.jobs != nullptr;
    worker.started = true;
    worker.on_sd_error = std::move(on_sd_error);
    worker.jobs = xQueueCreate(8, sizeof(Work*));
    if (!worker.jobs) {
        out_error = LangString_WEB_NOVEL_QUEUE_CREATE_FAILED;
        return false;
    }
    auto created = FirmwareCreateTask(
        [](void*) {
            Work* work;
            while (xQueueReceive(worker.jobs, &work, portMAX_DELAY) == pdTRUE) {
                {
                    PowerNeedHold power(PowerNeed::ForegroundNetwork);
                    auto& service = *worker.services[static_cast<size_t>(work->site)];
                    const unsigned job_epoch = work->generation;
                    if (work->cancellable)
                        service.cancelled = [job_epoch] { return job_epoch != worker.epoch.load(); };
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
                            } else if (work->cancellable && worker.on_sd_error) {
                                worker.on_sd_error(job_epoch, sd ? service.error : LangString_WEB_NOVEL_SD_BUSY);
                            }
                        }
                    } catch (const std::bad_alloc&) {
                        ESP_LOGE("WebNovel", "worker out of memory");
                        if (work->cancellable && worker.on_sd_error)
                            worker.on_sd_error(job_epoch, LangString_COMMON_MEMORY_RETRY);
                    }
                }
                delete work;
            }
            vTaskDelete(nullptr);
        },
        "web_novel", 16384, nullptr, 2, nullptr, tskNO_AFFINITY, 0);
    if (created != pdPASS) {
        vQueueDelete(worker.jobs);
        worker.jobs = nullptr;
        out_error = LangString_WEB_NOVEL_WORKER_FAILED;
        return false;
    }
    return true;
}

bool Worker::Running() const {
    return worker.jobs != nullptr;
}
unsigned Worker::Epoch() const {
    return worker.epoch.load();
}
unsigned Worker::BumpEpoch() {
    return ++worker.epoch;
}
SiteIndex Worker::ActiveSite() const {
    return worker.site.load();
}
void Worker::SetActiveSite(SiteIndex site) {
    worker.site.store(site);
}
bool Worker::TrySubmit(Job action, SiteIndex site, bool needs_sd, bool cancellable) {
    if (!worker.jobs)
        return false;
    auto* work = new Work{std::move(action), needs_sd, cancellable, worker.epoch.load(), site};
    if (xQueueSend(worker.jobs, &work, 0) == pdTRUE)
        return true;
    delete work;
    return false;
}
void Worker::PostToUi(Action action) {
    // worker 可能持有 SD 事务；队列满时立即放弃，不能等待 UI 而阻塞待机/USB 切换。
    auto* callback = new Action(std::move(action));
    if (!ScreenLvAsync(
            [](void* context) {
                std::unique_ptr<Action> callback(static_cast<Action*>(context));
                (*callback)();
            },
            callback)) {
        delete callback;
        ESP_LOGE("WebNovel", "UI callback dropped: adapter unavailable or queue full");
    }
}
const SiteMeta& Worker::SiteInfo(SiteIndex index) const {
    InitSiteMetas();
    return worker.metas[static_cast<size_t>(index)];
}
std::vector<Choice> Worker::TranslationChoices(SiteIndex index) const {
    InitSiteMetas();
    return worker.services[static_cast<size_t>(index)]->TranslationChoices();
}
const SiteMeta* Worker::FindSiteById(const std::string& id) const {
    InitSiteMetas();
    for (const auto& meta : worker.metas)
        if (id == meta.id)
            return &meta;
    return nullptr;
}
const SiteMeta* Worker::FindSiteByChapterPath(const std::string& path) const {
    InitSiteMetas();
    for (size_t i = 0; i < worker.services.size(); ++i) {
        const std::string prefix = worker.services[i]->Root() + "/chapters/";
        if (path.rfind(prefix, 0) == 0)
            return &worker.metas[i];
    }
    return nullptr;
}
} // namespace web_novel
