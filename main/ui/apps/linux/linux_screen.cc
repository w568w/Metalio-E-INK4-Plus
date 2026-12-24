#include "linux_screen.h"
#include "linux_session.h"
#include "linux_ui.h"
#include "assets/lang_linux.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "sysmgmt/power/standby_presentation.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "boards/common/storage/sd_directory_page.h"
#include "infra/storage/sd_paths.h"
#include "boards/common/storage/sd_access.h"
#include "infra/storage/settings.h"
#include <cstring>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>
#include <utility>

namespace {
constexpr char kDirectory[] = SD_APP_ROOT "/linux";
SdDirectoryPage directory; // 与系统目录分页约定一致，生命周期覆盖其异步任务。
std::shared_ptr<linux_vm::Session> active_session; // 跨页面持有在途/退出中的 VM，保证 12 MiB PSRAM 单实例。
bool standby = false;
struct Page {
    lv_obj_t* content = nullptr;
    lv_timer_t* timer = nullptr;
    // SCREEN_LOADED 前均为空；加载后恰好一个视图存在，切换只在 UI 线程执行。
    std::unique_ptr<linux_ui::ListView> list;
    std::unique_ptr<linux_ui::TerminalView> terminal;
    bool busy = false, persisted = false, automatic = false, was_standby = false, retry_directory = false;
    int index = 0;
    linux_vm::Console::Cursor cursor;
    std::string pending, message, shown, remembered;
    std::vector<std::string> paths;
};
Page* foreground = nullptr; // UI 线程专用，页面删除时解除绑定。

const char* FailureText(linux_vm::Failure failure)
{
    switch (failure) {
        case linux_vm::Failure::None: return "";
        case linux_vm::Failure::Memory: return LangString_LINUX_MEMORY_ERROR;
        case linux_vm::Failure::Queue: return LangString_LINUX_QUEUE_ERROR;
        case linux_vm::Failure::Task: return LangString_LINUX_TASK_ERROR;
        case linux_vm::Failure::SdBusy: return LangString_LINUX_SD_BUSY;
        case linux_vm::Failure::Open: return LangString_LINUX_IMAGE_ERROR;
        case linux_vm::Failure::Size: return LangString_LINUX_IMAGE_SIZE_ERROR;
        case linux_vm::Failure::Read: return LangString_LINUX_IMAGE_READ_ERROR;
    }
    return "";
}
bool Filter(const char* path, bool is_directory)
{
    const char* name = std::strrchr(path, '/');
    return !is_directory && name && name[1] != '.' && SdIsValidFileName(name + 1);
}
linux_ui::Actions ActionsFor(Page& page);
void FillList(Page& page)
{
    std::vector<std::string> names;
    for (const auto& path : page.paths) names.push_back(path.substr(path.find_last_of('/') + 1));
    page.list->Items(names, page.index, directory.Pages(), page.busy, page.remembered, page.message);
}
void RequestListPage(Page& page, int index, bool refresh = false)
{
    page.index = index;
    page.retry_directory = false;
    page.busy = true;
    page.message.clear();
    page.paths.clear();
    directory.Request({kDirectory}, Filter, index, page.list->capacity, refresh);
    FillList(page);
}
void ShowList(Page& page, const char* notice = "")
{
    page.terminal.reset();
    page.list = linux_ui::List(page.content, ActionsFor(page), notice);
}
void Choose(Page& page)
{
    if (active_session) active_session->stop = true;
    page.pending.clear();
    page.message.clear();
    ShowList(page);
    RequestListPage(page, 0, true);
}
void Start(Page& page, std::string path, bool automatic)
{
    directory.Cancel();
    page.automatic = automatic;
    page.pending = std::move(path);
    page.message.clear();
    page.persisted = false;
    page.cursor = {};
    page.shown.clear();
    if (active_session) active_session->stop = true;
    page.list.reset();
    page.terminal = linux_ui::Terminal(page.content, ActionsFor(page));
    page.terminal->Status(LangString_LINUX_LOADING);
}
bool Send(Page& page, const std::string& text)
{
    if (!active_session || !page.pending.empty() || active_session->status != linux_vm::Status::Running) {
        ScreenShowToast(LangString_LINUX_NOT_RUNNING);
        return false;
    }
    if (!active_session->Send(text)) {
        ScreenShowToast(LangString_LINUX_INPUT_FULL);
        return false;
    }
    return true;
}
void Turn(Page& page, int delta)
{
    if (page.list) {
        int index = page.index + delta;
        if (!page.busy && index >= 0 && index < directory.Pages()) RequestListPage(page, index);
        return;
    }
    if (!page.terminal || !active_session || !page.pending.empty()) return;
    auto boundary = active_session->Scroll(page.terminal->Rows(), delta, page.cursor);
    if (boundary == linux_vm::Console::Boundary::Oldest) ScreenShowToast(LangString_LINUX_OLDEST);
    else if (boundary == linux_vm::Console::Boundary::Latest) ScreenShowToast(LangString_LINUX_LATEST);
    page.shown.clear();
}
linux_ui::Actions ActionsFor(Page& page)
{
    linux_ui::Actions actions;
    actions.choose = [&page] { Choose(page); };
    actions.interrupt = [&page] { Send(page, "\x03"); };
    actions.send = [&page](const std::string& text) { return Send(page, text); };
    actions.turn = [&page](int delta) { Turn(page, delta); };
    actions.select = [&page](size_t index) {
        if (!page.busy && index < page.paths.size()) Start(page, page.paths[index], false);
    };
    return actions;
}
void UpdateList(Page& page)
{
    if (SdAccessIsQuiescing()) {
        if (!page.retry_directory) {
            page.retry_directory = true;
            directory.Cancel();
            page.busy = false;
            page.paths.clear();
            page.message = LangString_LINUX_SD_BUSY;
            FillList(page);
        }
        return;
    }
    if (page.retry_directory) RequestListPage(page, page.index, true);
    SdDirectoryPage::Result result;
    if (!directory.Poll(result)) return;
    page.busy = false;
    page.index = result.page;
    page.paths.clear();
    page.message = result.ok ? "" : LangString_LINUX_LIST_ERROR;
    if (result.ok) for (const auto& entry : result.entries) page.paths.push_back(entry.path);
    FillList(page);
}
void UpdateTerminal(Page& page)
{
    // 等上一个会话退出再建新的：同一时刻只保留一个模拟器任务和它占用的虚拟内存。
    if (!page.pending.empty() && !standby && (!active_session || active_session->done)) {
        auto path = std::move(page.pending);
        page.pending.clear();
        active_session = std::make_shared<linux_vm::Session>(page.terminal->TextLayout(), std::move(path));
        active_session->paused = standby;
        linux_vm::Launch(active_session);
    }
    if (!active_session || !page.pending.empty()) return;
    auto status = active_session->status.load();
    if (status == linux_vm::Status::Failed) {
        auto failure = active_session->failure.load();
        if (active_session->done) active_session.reset();
        if (page.automatic) {
            if (failure == linux_vm::Failure::Open || failure == linux_vm::Failure::Size || failure == linux_vm::Failure::Read) {
                Settings settings("linux", true);
                settings.EraseKey("image");
                page.remembered.clear();
            }
            ScreenShowToast(LangString_LINUX_AUTO_FAILED);
        }
        page.automatic = false;
        ShowList(page, FailureText(failure));
        RequestListPage(page, 0, true);
        return;
    }
    // 成功装入即记忆，与虚拟机是否启动 getty/Shell 无关。
    if (status != linux_vm::Status::Loading && !page.persisted) {
        Settings settings("linux", true);
        const auto& path = active_session->image_path;
        page.remembered = path.substr(path.find_last_of('/') + 1);
        settings.SetString("image", page.remembered);
        page.persisted = true;
    }
    std::string message;
    switch (status) {
        case linux_vm::Status::Loading: message = LangString_LINUX_LOADING; break;
        case linux_vm::Status::Running: message = LangString_LINUX_RUNNING; break;
        case linux_vm::Status::PoweredOff: message = LangString_LINUX_POWERED_OFF; break;
        case linux_vm::Status::Restarted: message = LangString_LINUX_RESTART; break;
        case linux_vm::Status::Failed: break;
    }
    auto frame = active_session->AdvanceWindow(page.terminal->Rows(), page.cursor);
    if (frame.back) {
        char text[96];
        std::snprintf(text, sizeof(text), LangString_LINUX_HISTORY_FMT, static_cast<unsigned>(frame.back));
        message = text;
    }
    page.terminal->Status(message);
    if (page.shown != frame.text) {
        page.shown = std::move(frame.text);
        lv_label_set_text(page.terminal->terminal, page.shown.c_str());
    }
}
void Update(lv_timer_t* timer)
{
    auto& page = *static_cast<Page*>(lv_timer_get_user_data(timer));
    if (page.list && active_session && active_session->done) active_session.reset();
    if (StandbyPresentation::IsActive()) { page.was_standby = true; return; }
    if (page.was_standby) {
        page.was_standby = false;
        if (page.list) RequestListPage(page, page.index, true);
    }
    if (page.list) UpdateList(page);
    else if (page.terminal) UpdateTerminal(page);
}

}
void LinuxScreen::SetStandby(bool paused)
{
    standby = paused;
    if (active_session) active_session->paused = paused;
}
lv_obj_t* LinuxScreen::Create()
{
    auto* screen = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(screen, UiColorBackground(), 0);
    lv_obj_set_style_text_color(screen, UiColorForeground(), 0);
    lv_obj_set_style_text_font(screen, UiFont(), 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    ScreenSetIsHome(false);
    auto bar = ScreenCreateStatusBar(screen);
    auto* page = new Page{};
    foreground = page;
    page->content = lv_obj_create(screen);
    lv_obj_remove_style_all(page->content);
    lv_obj_set_size(page->content, LV_HOR_RES, LV_VER_RES - bar.height);
    lv_obj_set_y(page->content, bar.height);
    lv_obj_clear_flag(page->content, LV_OBJ_FLAG_SCROLLABLE);
    page->timer = lv_timer_create(Update, 200, page);
    lv_obj_add_event_cb(screen, [](lv_event_t* e) {
        auto* page = static_cast<Page*>(lv_event_get_user_data(e));
        if (active_session) active_session->stop = true;
        directory.Cancel();
        lv_timer_delete(page->timer);
        if (foreground == page) foreground = nullptr;
        delete page;
    }, LV_EVENT_DELETE, page);
    VkKeyScreenDesc keys{};
    keys.factory = LinuxScreen::Create;
    keys.on_key = [](const char* key) {
        if (!foreground) return false;
        if (std::strcmp(key, "vk_prev") == 0) Turn(*foreground, -1);
        else if (std::strcmp(key, "vk_next") == 0) Turn(*foreground, 1);
        else return false;
        return true;
    };
    VkKey_AttachScreen(screen, "linux", keys);
    lv_obj_add_event_cb(screen, [](lv_event_t* e) {
        auto& page = *static_cast<Page*>(lv_event_get_user_data(e));
        Settings settings("linux");
        auto name = settings.GetString("image");
        page.remembered = name;
        if (!name.empty() && SdIsValidFileName(name.c_str())) Start(page, std::string(kDirectory) + "/" + name, true);
        else { ShowList(page); RequestListPage(page, 0, true); }
    }, LV_EVENT_SCREEN_LOADED, page);
    return screen;
}
