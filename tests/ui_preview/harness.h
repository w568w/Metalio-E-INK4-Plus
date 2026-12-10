#pragma once
#include "config.h"
#include "fontpack_lvgl.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/runtime/modal.h"
#include <lvgl.h>
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

extern "C" void fontpack_emulator_set_path(const char*);
extern "C" void HapticAttachClick(lv_obj_t*) {}
const char* LangCode = "zh-CN";
const char* LangString_BT_HID_SPACE = "空格";
extern "C" bool UiThemeIsDark(void) { return false; }
void ScreenScrollbarAttach(lv_obj_t*) {}
void ScreenScrollbarShow(lv_obj_t*) {}
bool ScreenScrollbarVisible(lv_obj_t*) { return true; }
struct ScreenScrollbarRangeStyle;
void ScreenScrollbarDrawRange(lv_event_t*, int64_t, int64_t, int, const ScreenScrollbarRangeStyle&) {}
void ScreenConfigurePagedViewport(lv_obj_t*, bool, lv_event_cb_t, lv_obj_t*, lv_obj_t*) {}
void ScreenHandlePagedGesture(lv_event_t*, bool (*)(void*, int), void*) {}
void UiModal::Bind(lv_obj_t*, void (*)(void*), void*, UiModalPolicy, void (*)(void*)) {}
UiModal::~UiModal() {}
const lv_font_t* UiFont(UiFontRole role) {
    switch (role) {
        case UiFontRole::Title:
        case UiFontRole::TitleEmphasis:
        case UiFontRole::LargeEmphasis:
            if (auto* f = fontpack_lv_font_get(30, 4)) return f;
            break;
        case UiFontRole::Caption:
        case UiFontRole::CaptionEmphasis:
            if (auto* f = fontpack_lv_font_get(25, 2)) return f;
            break;
        default:
            break;
    }
    return fontpack_lv_font_ui();
}
const lv_font_t* UiFontCompact(const lv_font_t*) {
    auto* f = fontpack_lv_font_get(25, 2);
    return f ? f : fontpack_lv_font_ui();
}

namespace ui_preview {

struct Host {
    lv_display_t* display = nullptr;
    lv_obj_t* screen = nullptr;
    std::vector<uint8_t> pixels;

    ~Host() {
        if (display)
            lv_display_delete(display);
    }
};

inline Host InitHost(const char* fontpack_path) {
    lv_init();
    fontpack_emulator_set_path(fontpack_path);
    auto* font = fontpack_lv_font_ui();
    assert(font);
    Host host;
    host.pixels.resize(DISPLAY_CONTENT_W * DISPLAY_CONTENT_H * 4);
    host.display = lv_display_create(DISPLAY_CONTENT_W, DISPLAY_CONTENT_H);
    lv_display_set_color_format(host.display, LV_COLOR_FORMAT_ARGB8888);
    lv_display_set_buffers(host.display, host.pixels.data(), nullptr, host.pixels.size(),
                           LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(host.display, [](lv_display_t* d, const lv_area_t*, uint8_t*) {
        lv_display_flush_ready(d);
    });
    host.screen = lv_screen_active();
    lv_obj_set_style_pad_all(host.screen, 0, 0);
    lv_obj_set_style_bg_color(host.screen, lv_color_white(), 0);
    lv_obj_set_style_text_color(host.screen, lv_color_black(), 0);
    lv_obj_set_style_text_font(host.screen, font, 0);
    return host;
}

inline void CheckBounds(lv_obj_t* object) {
    lv_area_t parent;
    lv_obj_get_coords(object, &parent);
    for (uint32_t i = 0; i < lv_obj_get_child_count(object); ++i) {
        auto* child = lv_obj_get_child(object, i);
        // 输入框光标、文本内容可在控件内部裁剪；检查控件本身的边界。
        if (lv_obj_check_type(object, &lv_textarea_class))
            continue;
        lv_area_t area;
        lv_obj_get_coords(child, &area);
        if (!(area.x1 >= parent.x1 && area.y1 >= parent.y1 && area.x2 <= parent.x2 && area.y2 <= parent.y2)) {
            std::fprintf(stderr, "Out of bounds: parent %d,%d..%d,%d child %d,%d..%d,%d\n",
                         parent.x1, parent.y1, parent.x2, parent.y2, area.x1, area.y1, area.x2, area.y2);
            assert(false);
        }
        CheckBounds(child);
    }
}

inline void DumpLayout(lv_obj_t* object, FILE* file, int depth = 0) {
    for (int i = 0; i < depth; ++i)
        std::fputs("  ", file);
    lv_area_t area;
    lv_obj_get_coords(object, &area);
    std::fprintf(file, "%d,%d %dx%d", int(area.x1), int(area.y1), int(lv_obj_get_width(object)),
                 int(lv_obj_get_height(object)));
    if (lv_obj_check_type(object, &lv_label_class))
        std::fprintf(file, " %s", lv_label_get_text(object));
    std::fputc('\n', file);
    for (uint32_t i = 0; i < lv_obj_get_child_count(object); ++i)
        DumpLayout(lv_obj_get_child(object, i), file, depth + 1);
}

inline void Snapshot(lv_obj_t* screen, const std::string& path, bool write_layout = false) {
    lv_obj_update_layout(screen);
    CheckBounds(screen);
    if (write_layout) {
        FILE* layout = std::fopen((path + ".layout").c_str(), "w");
        assert(layout);
        DumpLayout(screen, layout);
        std::fclose(layout);
    }
    auto* draw = lv_snapshot_take(screen, LV_COLOR_FORMAT_ARGB8888);
    assert(draw);
    FILE* file = std::fopen(path.c_str(), "wb");
    assert(file);
    std::fprintf(file, "P6\n%u %u\n255\n", draw->header.w, draw->header.h);
    for (unsigned y = 0; y < draw->header.h; ++y) {
        const uint8_t* row = draw->data + y * draw->header.stride;
        for (unsigned x = 0; x < draw->header.w; ++x) {
            const uint8_t rgb[] = {row[4 * x + 2], row[4 * x + 1], row[4 * x]};
            std::fwrite(rgb, 1, 3, file);
        }
    }
    std::fclose(file);
    lv_draw_buf_destroy(draw);
}

} // namespace ui_preview
