#include "linux_screen.h"
#include "business/linux_vm/linux_console.h"
#include "business/linux_vm/linux_vm.h"
#include "assets/lang_linux.h"
#include "boards/common/storage/sd_access.h"
#include "boards/common/storage/sd_directory_page.h"
#include "infra/storage/sd_paths.h"
#include "infra/storage/settings.h"
#include "infra/tasks/task_create.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/runtime/input/screen_gesture.h"
#include "ui/common/runtime/input/vk_key_handler.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/common/runtime/screen_common_nav.h"
#include "ui/common/widgets/screen_common.h"
#include "ui/common/widgets/screen_keyboard.h"
#include "ui/common/widgets/screen_options.h"
#include "ui/common/widgets/screen_text.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

namespace {
constexpr char kDirectory[] = SD_APP_ROOT "/linux";
constexpr size_t kInputBytes = 256;
// S31 真机启动、uname 与退出峰值 1916 B；加 1 KiB 后向上取整为 3072 B。
constexpr unsigned kWorkerStackBytes = 3072;

enum class Status { Loading, Running, Failed, PoweredOff, Restarted };
enum class Failure { None, Memory, Queue, Task, SdBusy, Open, Size, Read };

struct Session {
    struct Command { char bytes[kInputBytes + 1]; uint16_t length; };
    struct Frame { std::string text; size_t back; };

    const std::string image_path;
    std::atomic<bool> stop{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> done{false};
    std::atomic<Status> status{Status::Loading};
    std::atomic<Failure> failure{Failure::None};
    QueueHandle_t commands = nullptr;
    Command current{}; // 只由执行任务读取。
    size_t cursor = 0;
    std::mutex output_mutex;
    linux_vm::Console console;

    Session(const linux_vm::Console::Layout& layout, std::string path)
        : image_path(std::move(path)), console(layout) {
        commands = xQueueCreate(4, sizeof(Command));
    }
    ~Session() {
        if (commands) vQueueDelete(commands);
    }
    void Fail(Failure reason) {
        failure = reason;
        status = Status::Failed;
    }
    bool Send(const std::string& text) {
        if (!commands || text.empty() || text.size() > kInputBytes + 1) return false;
        Command command{};
        command.length = static_cast<uint16_t>(text.size());
        std::memcpy(command.bytes, text.data(), text.size());
        return xQueueSend(commands, &command, 0) == pdTRUE;
    }
    int Read(bool consume) {
        while (cursor >= current.length) {
            if (xQueueReceive(commands, &current, 0) != pdTRUE) return -1;
            cursor = 0;
        }
        const int value = static_cast<unsigned char>(current.bytes[cursor]);
        if (consume) ++cursor;
        return value;
    }
    void Publish(const std::string& bytes) {
        if (bytes.empty()) return;
        std::lock_guard<std::mutex> lock(output_mutex);
        console.Append(bytes);
    }
    Frame AdvanceWindow(size_t rows, linux_vm::Console::Cursor& cur) {
        std::lock_guard<std::mutex> lock(output_mutex);
        cur = console.Advance(rows, cur);
        return {console.Window(rows, cur), cur.back};
    }
    linux_vm::Console::Boundary Scroll(size_t rows, int direction, linux_vm::Console::Cursor& cur) {
        std::lock_guard<std::mutex> lock(output_mutex);
        return console.Scroll(rows, direction, cur);
    }
};

// 同一时刻仅允许一个模拟器持有 12 MiB PSRAM，离页后不保留 Session 队列与历史缓冲。
std::atomic<bool> s_vm_busy{false};
SdDirectoryPage s_directory;
UiPageLifecycle s_lifecycle;
bool s_standby = false;

using Ram = std::unique_ptr<uint8_t, decltype(&heap_caps_free)>;

size_t ReadImage(Session& s, const std::string& path, uint8_t* ram)
{
    SdAccessTransaction transaction;
    if (!transaction) { s.Fail(Failure::SdBusy); return 0; }
    std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(path.c_str(), "rb"), &std::fclose);
    if (!file) { s.Fail(Failure::Open); return 0; }
    if (std::fseek(file.get(), 0, SEEK_END) != 0) { s.Fail(Failure::Read); return 0; }
    const long size = std::ftell(file.get());
    if (size <= 0 || static_cast<size_t>(size) > linux_vm::kDtbOffset) { s.Fail(Failure::Size); return 0; }
    if (std::fseek(file.get(), 0, SEEK_SET) != 0) { s.Fail(Failure::Read); return 0; }
    size_t length = 0;
    while (length < static_cast<size_t>(size) && !s.stop) {
        const size_t chunk = std::min<size_t>(16384, static_cast<size_t>(size) - length);
        if (std::fread(ram + length, 1, chunk, file.get()) != chunk) { s.Fail(Failure::Read); return 0; }
        length += chunk;
    }
    return s.stop ? 0 : length;
}

void RunVm(Session& s)
{
    Ram ram(static_cast<uint8_t*>(heap_caps_malloc(linux_vm::kRamBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
            &heap_caps_free);
    if (!ram) { s.Fail(Failure::Memory); return; }
    const size_t length = ReadImage(s, s.image_path, ram.get());
    if (!length) return;
    struct Io { Session& session; std::string output; } io{s, {}};
    linux_vm::Machine vm(ram.get(), {
        &io,
        [](void* p, char c) { static_cast<Io*>(p)->output += c; },
        [](void* p, bool consume) { return static_cast<Io*>(p)->session.Read(consume); },
    });
    if (!vm.Boot(length)) { s.Fail(Failure::Size); return; }
    s.status = Status::Running;
    int64_t previous = esp_timer_get_time(), slice = previous, report = previous;
    uint64_t last_cycles = vm.Cycles();
    unsigned samples = 0;
    while (!s.stop) {
        if (s.paused) {
            vTaskDelay(pdMS_TO_TICKS(20));
            previous = slice = report = esp_timer_get_time();
            last_cycles = vm.Cycles();
            continue;
        }
        int64_t now = esp_timer_get_time();
        const int result = vm.Step(static_cast<uint32_t>(now - previous), 4096);
        previous = now;
        s.Publish(io.output);
        io.output.clear();
        if (result == linux_vm::kPowerOff || result == linux_vm::kRestart) {
            s.status = result == linux_vm::kRestart ? Status::Restarted : Status::PoweredOff;
            return;
        }
        now = esp_timer_get_time();
        if (samples < 3 && now - report >= 1000000) {
            const uint64_t cycles = vm.Cycles();
            ESP_LOGI("Linux", "instructions/s=%llu guest_cycles=%llu",
                     static_cast<unsigned long long>((cycles - last_cycles) * 1000000 / (now - report)),
                     static_cast<unsigned long long>(cycles));
            report = now;
            last_cycles = cycles;
            ++samples;
        }
        // 以实际运行时间分配 CPU：连续运行至多 20 ms 再让出一个 tick；WFI 立即阻塞避免空转。
        if (result == linux_vm::kWaitForInterrupt || now - slice >= 20000) {
            vTaskDelay(1);
            slice = esp_timer_get_time();
        }
    }
}

void VmWorker(void* argument)
{
    {
        std::unique_ptr<std::shared_ptr<Session>> owner(static_cast<std::shared_ptr<Session>*>(argument));
        auto session = std::move(*owner);
        owner.reset();
        RunVm(*session); // Machine 与 12 MiB PSRAM 在此作用域结束前释放。
        const unsigned free_stack = uxTaskGetStackHighWaterMark(nullptr);
        ESP_LOGI("Linux", "task_end stack_peak=%u stack_free=%u stack_budget=%u",
                 kWorkerStackBytes - free_stack, free_stack, kWorkerStackBytes);
        session->done = true;
    }
    s_vm_busy.store(false, std::memory_order_release);
    vTaskDelete(nullptr);
}

void LaunchSession(const std::shared_ptr<Session>& session)
{
    if (!session->commands) {
        session->Fail(Failure::Queue);
        session->done = true;
        return;
    }
    s_vm_busy.store(true, std::memory_order_release);
    auto* request = new std::shared_ptr<Session>(session);
    if (FirmwareCreateTask(VmWorker, "linux_vm", kWorkerStackBytes, request, 1, nullptr, tskNO_AFFINITY, 0) != pdPASS) {
        delete request;
        s_vm_busy.store(false, std::memory_order_release);
        session->Fail(Failure::Task);
        session->done = true;
    }
}

const lv_font_t* TitleFont()
{
    auto* font = UiFont(UiFontRole::Title);
    return font ? font : UiFont();
}

const lv_font_t* BodyFont()
{
    auto* font = UiFont(UiFontRole::Caption);
    return font ? font : UiFont();
}

void Strip(lv_obj_t* object)
{
    lv_obj_remove_style_all(object);
    lv_obj_clear_flag(object, LV_OBJ_FLAG_SCROLLABLE);
}

lv_obj_t* CreateLabel(lv_obj_t* parent, const char* text, bool title = false)
{
    auto* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, title ? TitleFont() : BodyFont(), 0);
    lv_label_set_text(label, text);
    return label;
}

void SetMiddleEllipsis(lv_obj_t* label, const char* filename, const char* ellipsis)
{
    lv_obj_update_layout(label);
    const auto* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    const int width = lv_obj_get_content_width(label);
    std::string text = filename ? filename : "";
    if (width > 0 && ScreenMeasureTextWidth(font, text.c_str()) > width) {
        size_t mid = text.size() / 2;
        while (mid > 0 && (static_cast<unsigned char>(text[mid]) & 0xC0) == 0x80) --mid;
        std::string head = text.substr(0, mid);
        std::string tail = text.substr(mid);
        while (!head.empty() || !tail.empty()) {
            if (head.size() >= tail.size()) {
                size_t end = head.size() - 1;
                while (end > 0 && (static_cast<unsigned char>(head[end]) & 0xC0) == 0x80) --end;
                head.resize(end);
            } else {
                size_t next = 1;
                while (next < tail.size() && (static_cast<unsigned char>(tail[next]) & 0xC0) == 0x80) ++next;
                tail.erase(0, next);
            }
            text = head + ellipsis + tail;
            if (ScreenMeasureTextWidth(font, text.c_str()) <= width) break;
        }
        if (ScreenMeasureTextWidth(font, text.c_str()) > width) text.clear();
    }
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    lv_label_set_text(label, text.c_str());
}

enum class Mode : uint8_t { None, List, Terminal };

struct Page {
    lv_obj_t* content = nullptr;
    lv_obj_t* view_root = nullptr;
    lv_obj_t* status = nullptr;
    // List 模式控件
    lv_obj_t* list = nullptr;
    lv_obj_t* number = nullptr;
    int capacity = 0;
    // Terminal 模式控件
    lv_obj_t* terminal = nullptr;
    lv_obj_t* input = nullptr;
    lv_obj_t* keyboard = nullptr;

    Mode mode = Mode::None;
    std::shared_ptr<Session> session;
    bool busy = false, persisted = false, automatic = false, retry_directory = false, terminal_settled = false;
    int index = 0;
    linux_vm::Console::Cursor cursor;
    std::string pending, message, shown, remembered;
    std::vector<std::string> paths;
};

Page* s_foreground = nullptr; // UI 线程专用，页面删除时解除绑定。

const char* FailureText(Failure failure)
{
    switch (failure) {
        case Failure::None: return "";
        case Failure::Memory: return LangString_LINUX_MEMORY_ERROR;
        case Failure::Queue: return LangString_LINUX_QUEUE_ERROR;
        case Failure::Task: return LangString_LINUX_TASK_ERROR;
        case Failure::SdBusy: return LangString_LINUX_SD_BUSY;
        case Failure::Open: return LangString_LINUX_IMAGE_ERROR;
        case Failure::Size: return LangString_LINUX_IMAGE_SIZE_ERROR;
        case Failure::Read: return LangString_LINUX_IMAGE_READ_ERROR;
    }
    return "";
}

bool FilterImage(const char* path, bool is_directory)
{
    const char* name = std::strrchr(path, '/');
    return !is_directory && name && name[1] != '.' && SdIsValidFileName(name + 1);
}

void SetStatus(Page& page, const std::string& text)
{
    if (!page.status || text == lv_label_get_text(page.status)) return;
    lv_label_set_text(page.status, text.c_str());
}

size_t TerminalRows(const Page& page)
{
    const auto* font = lv_obj_get_style_text_font(page.terminal, LV_PART_MAIN);
    const int line = font->line_height + lv_obj_get_style_text_line_space(page.terminal, LV_PART_MAIN);
    return std::max<int>(1, lv_obj_get_content_height(page.terminal) / std::max(1, line));
}

linux_vm::Console::Layout TerminalLayout(const Page& page)
{
    const auto* font = lv_obj_get_style_text_font(page.terminal, LV_PART_MAIN);
    linux_vm::Console::Layout layout{};
    layout.width = lv_obj_get_content_width(page.terminal);
    const int spacing = lv_obj_get_style_text_letter_space(page.terminal, LV_PART_MAIN);
    lv_font_glyph_dsc_t fallback{};
    lv_font_get_glyph_dsc(font, &fallback, '?', 0);
    for (uint32_t code = 0; code < layout.advance.size(); ++code) {
        lv_font_glyph_dsc_t glyph{};
        const int advance = lv_font_get_glyph_dsc(font, &glyph, code, 0) ? glyph.adv_w : fallback.adv_w;
        layout.advance[code] = static_cast<uint16_t>(std::max(1, advance + spacing));
    }
    return layout;
}

void Choose(Page& page);
bool Send(Page& page, const std::string& text);
void Start(Page& page, std::string path, bool automatic);
bool Turn(Page& page, int delta);
void RenderTerminal(Page& page);

void ClearView(Page& page)
{
    if (page.view_root) {
        lv_obj_delete(page.view_root);
        page.view_root = nullptr;
    }
    page.status = page.list = page.number = page.terminal = page.input = page.keyboard = nullptr;
    page.mode = Mode::None;
    page.capacity = 0;
}

lv_obj_t* BuildBase(Page& page, bool terminal)
{
    ClearView(page);
    page.mode = terminal ? Mode::Terminal : Mode::List;
    page.view_root = lv_obj_create(page.content);
    Strip(page.view_root);
    lv_obj_set_size(page.view_root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_pad_hor(page.view_root, UiSx(12), 0);
    lv_obj_set_style_pad_ver(page.view_root, UiSy(12), 0);
    lv_obj_set_style_pad_row(page.view_root, UiSy(8), 0);
    lv_obj_set_flex_flow(page.view_root, LV_FLEX_FLOW_COLUMN);

    auto* header = lv_obj_create(page.view_root);
    Strip(header);
    lv_obj_set_size(header, LV_PCT(100), UiSy(44));
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(header, UiSx(8), 0);

    CreateLabel(header, LangString_LINUX_TITLE, true);
    page.status = CreateLabel(header, "");
    lv_obj_set_width(page.status, 0);
    lv_obj_set_flex_grow(page.status, 1);
    lv_obj_set_height(page.status, UiSy(24));
    lv_label_set_long_mode(page.status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(page.status, LV_TEXT_ALIGN_LEFT, 0);

    if (terminal) {
        ScreenCreateFooterTextAction(header, LangString_LINUX_IMAGE_LINK, UiSy(44), BodyFont(),
                                     [](lv_event_t*) { if (s_foreground) Choose(*s_foreground); }, UiSx(4));
        ScreenCreateFooterTextAction(header, LangString_LINUX_INTERRUPT, UiSy(44), BodyFont(),
                                     [](lv_event_t*) { if (s_foreground) Send(*s_foreground, "\x03"); }, UiSx(4));
    }
    return page.view_root;
}

void OnGesture(lv_event_t* event)
{
    ScreenHandlePagedGesture(event, [](void* ctx, int dir) {
        return Turn(*static_cast<Page*>(ctx), dir);
    }, lv_event_get_user_data(event));
}

void OnRowClicked(lv_event_t* event)
{
    if (!s_foreground || s_foreground->busy) return;
    const size_t index = reinterpret_cast<uintptr_t>(lv_event_get_user_data(event));
    if (index < s_foreground->paths.size()) Start(*s_foreground, s_foreground->paths[index], false);
}

void OnKeyboard(ScreenKeyboardEvent event, const char* text, void* context)
{
    auto& page = *static_cast<Page*>(context);
    if (!page.input) return;
    if (event == ScreenKeyboardEvent::kInsert) {
        std::string current = lv_textarea_get_text(page.input);
        if (current.size() + std::strlen(text) <= kInputBytes) lv_textarea_add_text(page.input, text);
    } else if (event == ScreenKeyboardEvent::kBackspace) {
        lv_textarea_delete_char(page.input);
    } else if (event == ScreenKeyboardEvent::kClear) {
        lv_textarea_set_text(page.input, "");
    } else if (event == ScreenKeyboardEvent::kConfirm && Send(page, std::string(lv_textarea_get_text(page.input)) + "\n")) {
        lv_textarea_set_text(page.input, "");
    }
}

void FillList(Page& page)
{
    assert(page.paths.size() <= static_cast<size_t>(page.capacity));
    SetStatus(page, page.busy ? LangString_LINUX_LIST_LOADING : LangString_LINUX_CHOOSE);
    lv_obj_clean(page.list);
    if (page.paths.empty()) {
        auto* empty = CreateLabel(page.list, !page.message.empty() ? page.message.c_str()
                                             : page.busy ? LangString_LINUX_LIST_LOADING : LangString_LINUX_NO_IMAGES);
        lv_obj_set_width(empty, LV_PCT(100));
        lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
        lv_obj_add_flag(page.number, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    const auto* font = BodyFont();
    const char* ellipsis = ScreenFontHasText(font, "…") ? "…" : "...";
    for (size_t i = 0; i < page.paths.size(); ++i) {
        const std::string name = page.paths[i].substr(page.paths[i].find_last_of('/') + 1);
        const bool selected = (name == page.remembered);
        auto* button = ScreenCreateSelectableOption(page.list, "", OnRowClicked, static_cast<intptr_t>(i));
        auto* label = lv_obj_get_child(button, 0);
        lv_obj_set_style_bg_color(button, UiColorForeground(), LV_STATE_PRESSED);
        lv_obj_update_layout(button);
        lv_obj_set_width(label, lv_obj_get_content_width(button));
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, 0);
        // 先应用选中字重，再按真实字体宽度做中间省略，避免选中行加粗后被裁切。
        ScreenStyleSelectable(button, label, selected);
        SetMiddleEllipsis(label, name.c_str(), ellipsis);
        lv_obj_remove_local_style_prop(label, LV_STYLE_TEXT_COLOR, LV_PART_MAIN);
        lv_obj_set_style_text_color(button, selected ? UiColorBackground() : UiColorForeground(), 0);
        lv_obj_set_style_text_color(button, UiColorBackground(), LV_STATE_PRESSED);
        if (page.busy) lv_obj_add_state(button, LV_STATE_DISABLED);
    }
    lv_obj_clear_flag(page.number, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text_fmt(page.number, "%d / %d", page.index + 1, s_directory.Pages());
}

void RequestListPage(Page& page, int index, bool refresh = false)
{
    page.index = index;
    page.retry_directory = false;
    page.busy = true;
    page.message.clear();
    page.paths.clear();
    s_directory.Request({kDirectory}, FilterImage, index, page.capacity, refresh, nullptr, true);
    FillList(page);
}

void ShowList(Page& page, const char* notice = "")
{
    auto* root = BuildBase(page, false);
    SetStatus(page, LangString_LINUX_LIST_LOADING);
    if (notice && *notice) {
        auto* msg = CreateLabel(root, notice);
        lv_obj_set_width(msg, LV_PCT(100));
        lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    }
    page.list = lv_obj_create(root);
    Strip(page.list);
    lv_obj_set_width(page.list, LV_PCT(100));
    lv_obj_set_flex_grow(page.list, 1);
    lv_obj_add_flag(page.list, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(page.list, kTouchUiPagedVerticalDrag);
    lv_obj_clear_flag(page.list, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(page.list, OnGesture, LV_EVENT_GESTURE, &page);
    lv_obj_set_flex_flow(page.list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(page.list, UiSy(8), 0);

    page.number = CreateLabel(root, "");
    lv_obj_set_size(page.number, LV_PCT(100), UiSy(36));
    lv_obj_set_style_text_align(page.number, LV_TEXT_ALIGN_CENTER, 0);

    auto* sample = ScreenCreateSelectableOption(page.list, "", OnRowClicked, 0);
    lv_obj_update_layout(root);
    const int gap = lv_obj_get_style_pad_row(page.list, LV_PART_MAIN);
    page.capacity = std::max<int>(1, (lv_obj_get_content_height(page.list) + gap) / (lv_obj_get_height(sample) + gap));
    lv_obj_delete(sample);
    lv_obj_set_flex_grow(page.list, 0);
    lv_obj_set_height(page.list, LV_SIZE_CONTENT);
}

void ShowTerminal(Page& page)
{
    auto* root = BuildBase(page, true);
    // 键盘和输入行锚定页底，终端高度由剩余空间计算；日志增长不参与布局。
    page.keyboard = ScreenKeyboardCreate(root, nullptr, OnKeyboard, &page, true);
    lv_obj_add_flag(page.keyboard, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_add_flag(page.keyboard, kTouchUiOwnsHorizontalDrag);
    lv_obj_align(page.keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
    ScreenKeyboardReset(page.keyboard);

    page.input = lv_textarea_create(root);
    lv_obj_add_flag(page.input, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_size(page.input, LV_PCT(100), UiSy(48));
    lv_textarea_set_one_line(page.input, true);
    lv_textarea_set_max_length(page.input, kInputBytes);
    lv_textarea_set_text(page.input, "");
    ScreenStyleOutlineButton(page.input);
    lv_obj_set_style_pad_hor(page.input, UiSx(12), 0);
    lv_obj_set_style_pad_ver(page.input, UiSy(8), 0);
    ScreenKeyboardPrepareInput(page.input);
    HapticAttachClick(page.input);

    lv_obj_update_layout(root);
    lv_obj_align_to(page.input, page.keyboard, LV_ALIGN_OUT_TOP_MID, 0, -UiSy(8));

    page.terminal = CreateLabel(root, "");
    lv_obj_set_style_text_font(page.terminal, &lv_font_montserrat_14, 0);
    lv_obj_set_width(page.terminal, LV_PCT(100));
    lv_label_set_long_mode(page.terminal, LV_LABEL_LONG_CLIP);
    lv_obj_update_layout(root);
    const int height = lv_obj_get_y(page.input) - lv_obj_get_y(page.terminal) - UiSy(8);
    lv_obj_set_height(page.terminal, std::max<int>(height, lv_font_montserrat_14.line_height));
    lv_obj_add_flag(page.terminal, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(page.terminal, kTouchUiPagedVerticalDrag);
    lv_obj_clear_flag(page.terminal, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(page.terminal, OnGesture, LV_EVENT_GESTURE, &page);
}

void Choose(Page& page)
{
    if (page.session) {
        page.session->stop = true;
        page.session.reset();
    }
    page.pending.clear();
    page.message.clear();
    ShowList(page);
    RequestListPage(page, 0, true);
}

void Start(Page& page, std::string path, bool automatic)
{
    s_directory.Cancel();
    page.automatic = automatic;
    page.pending = std::move(path);
    page.message.clear();
    page.persisted = false;
    page.terminal_settled = false;
    page.cursor = {};
    page.shown.clear();
    if (page.session) {
        page.session->stop = true;
        page.session.reset();
    }
    ShowTerminal(page);
    SetStatus(page, LangString_LINUX_LOADING);
}

bool Send(Page& page, const std::string& text)
{
    if (!page.session || !page.pending.empty() || page.session->status != Status::Running) {
        ScreenShowToast(LangString_LINUX_NOT_RUNNING);
        return false;
    }
    if (!page.session->Send(text)) {
        ScreenShowToast(LangString_LINUX_INPUT_FULL);
        return false;
    }
    return true;
}

void RenderTerminal(Page& page)
{
    if (!page.session || !page.terminal) return;
    std::string message;
    switch (page.session->status.load()) {
        case Status::Loading: message = LangString_LINUX_LOADING; break;
        case Status::Running: message = LangString_LINUX_RUNNING; break;
        case Status::PoweredOff: message = LangString_LINUX_POWERED_OFF; break;
        case Status::Restarted: message = LangString_LINUX_RESTART; break;
        case Status::Failed: break;
    }
    auto frame = page.session->AdvanceWindow(TerminalRows(page), page.cursor);
    if (frame.back) {
        char text[96];
        std::snprintf(text, sizeof(text), LangString_LINUX_HISTORY_FMT, static_cast<unsigned>(frame.back));
        message = text;
    }
    SetStatus(page, message);
    if (page.shown != frame.text) {
        page.shown = std::move(frame.text);
        lv_label_set_text(page.terminal, page.shown.c_str());
    }
}

bool Turn(Page& page, int delta)
{
    if (page.mode == Mode::List) {
        const int target = page.index + delta;
        if (page.busy || target < 0 || target >= s_directory.Pages()) return false;
        RequestListPage(page, target);
        return true;
    }
    if (page.mode != Mode::Terminal || !page.session || !page.pending.empty()) return false;
    const auto boundary = page.session->Scroll(TerminalRows(page), delta, page.cursor);
    if (boundary == linux_vm::Console::Boundary::Oldest) ScreenShowToast(LangString_LINUX_OLDEST);
    else if (boundary == linux_vm::Console::Boundary::Latest) ScreenShowToast(LangString_LINUX_LATEST);
    page.shown.clear();
    RenderTerminal(page);
    return true;
}

void UpdateList(Page& page)
{
    if (SdAccessIsQuiescing()) {
        if (!page.retry_directory) {
            page.retry_directory = true;
            s_directory.Cancel();
            page.busy = false;
            page.paths.clear();
            page.message = LangString_LINUX_SD_BUSY;
            FillList(page);
        }
        return;
    }
    if (page.retry_directory) RequestListPage(page, page.index, true);
    SdDirectoryPage::Result result;
    if (!s_directory.Poll(result)) return;
    page.busy = false;
    page.index = result.page;
    page.paths.clear();
    page.message = result.ok ? "" : LangString_LINUX_LIST_ERROR;
    if (result.ok) {
        for (const auto& entry : result.entries) page.paths.push_back(entry.path);
    }
    FillList(page);
}

void UpdateTerminal(Page& page)
{
    // 等上一个会话释放 12 MiB PSRAM 再建新的。
    if (!page.pending.empty() && !s_standby && !s_vm_busy.load(std::memory_order_acquire)) {
        auto path = std::move(page.pending);
        page.pending.clear();
        page.session = std::make_shared<Session>(TerminalLayout(page), std::move(path));
        page.session->paused = s_standby;
        LaunchSession(page.session);
    }
    if (!page.session || !page.pending.empty()) return;
    const auto status = page.session->status.load();
    if (status == Status::Failed) {
        const auto failure = page.session->failure.load();
        page.session.reset();
        if (page.automatic) {
            if (failure == Failure::Open || failure == Failure::Size || failure == Failure::Read) {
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
    if (status != Status::Loading && !page.persisted) {
        Settings settings("linux", true);
        const auto& path = page.session->image_path;
        page.remembered = path.substr(path.find_last_of('/') + 1);
        settings.SetString("image", page.remembered);
        page.persisted = true;
    }
    if (page.terminal_settled) return;
    RenderTerminal(page);
    if (page.session->done && status != Status::Running) page.terminal_settled = true;
}

void Update(Page& page)
{
    if (page.mode == Mode::List) UpdateList(page);
    else if (page.mode == Mode::Terminal) UpdateTerminal(page);
}

void OnPowerEvent(UiPagePowerEvent event)
{
    if (event == UiPagePowerEvent::PauseApplications) {
        s_standby = true;
        if (s_foreground && s_foreground->session) s_foreground->session->paused = true;
    } else if (event == UiPagePowerEvent::ResumeApplications) {
        s_standby = false;
        if (s_foreground && s_foreground->session) s_foreground->session->paused = false;
    } else if (event == UiPagePowerEvent::ResumeViews) {
        if (s_foreground && s_foreground->mode == Mode::List) {
            RequestListPage(*s_foreground, s_foreground->index, true);
        }
    }
}

void OnLeave()
{
    s_standby = false;
    if (s_foreground && s_foreground->session) {
        s_foreground->session->stop = true;
        s_foreground->session.reset();
    }
    s_directory.Cancel();
}

bool HandlePageTurn(const char* key)
{
    if (!s_foreground) return false;
    if (std::strcmp(key, "vk_prev") == 0) Turn(*s_foreground, -1);
    else if (std::strcmp(key, "vk_next") == 0) Turn(*s_foreground, 1);
    else return false;
    return true;
}
} // namespace

lv_obj_t* LinuxScreen::Create()
{
    auto* screen = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(screen, UiColorBackground(), 0);
    lv_obj_set_style_text_color(screen, UiColorForeground(), 0);
    lv_obj_set_style_text_font(screen, UiFont(), 0);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    ScreenSetIsHome(false);
    const auto bar = ScreenCreateStatusBar(screen);
    auto* page = new Page{};
    s_foreground = page;
    page->content = lv_obj_create(screen);
    Strip(page->content);
    lv_obj_set_size(page->content, LV_HOR_RES, LV_VER_RES - bar.height);
    lv_obj_set_y(page->content, bar.height);
    s_lifecycle.Bind(screen, {[] {
        if (s_foreground) Update(*s_foreground);
    }, OnPowerEvent, OnLeave, 200});
    lv_obj_add_event_cb(screen, [](lv_event_t* e) {
        auto* p = static_cast<Page*>(lv_event_get_user_data(e));
        if (s_foreground == p) s_foreground = nullptr;
        delete p;
    }, LV_EVENT_DELETE, page);
    VkKeyScreenDesc keys{};
    keys.factory = LinuxScreen::Create;
    keys.on_key = HandlePageTurn;
    keys.on_page_key = [](const char* key, bool long_press) {
        return !long_press && HandlePageTurn(key);
    };
    VkKey_AttachScreen(screen, "linux", keys);
    lv_obj_add_event_cb(screen, [](lv_event_t* e) {
        auto& p = *static_cast<Page*>(lv_event_get_user_data(e));
        Settings settings("linux");
        const auto name = settings.GetString("image");
        p.remembered = name;
        if (!name.empty() && SdIsValidFileName(name.c_str())) Start(p, std::string(kDirectory) + "/" + name, true);
        else { ShowList(p); RequestListPage(p, 0, true); }
    }, LV_EVENT_SCREEN_LOADED, page);
    return screen;
}
