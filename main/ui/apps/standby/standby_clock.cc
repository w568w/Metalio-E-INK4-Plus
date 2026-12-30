#include "ui/apps/standby/standby_clock.h"

#include <atomic>
#include <cstdio>
#include <ctime>
#include <lvgl.h>
#include "assets/lang_config.h"
#include "boards/common/board/board.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"
#include "ui/common/widgets/weather_view.h"

LV_FONT_DECLARE(font_misans_regular_160_2);

namespace {
struct ClockUi {
    lv_obj_t* battery_lbl = nullptr;
    lv_obj_t* time_lbl = nullptr;
    lv_obj_t* date_lbl = nullptr;
    lv_obj_t* weather_lbl = nullptr;
};

std::atomic<bool> s_alive{false};
std::atomic<int> s_last_minute{-1};
ClockUi s_ui;

bool ReadLocalTime(struct tm& out) {
    const time_t now = time(nullptr);
    return localtime_r(&now, &out) != nullptr && out.tm_year >= (2020 - 1900);
}

void UpdateBattery() {
    if (s_ui.battery_lbl == nullptr) {
        return;
    }
    int level = 0;
    bool charging = false;
    bool discharging = false;
    if (!Board::GetInstance().GetBatteryLevel(level, charging, discharging)) {
        lv_label_set_text(s_ui.battery_lbl, "");
        return;
    }
    char buf[24];
    std::snprintf(buf, sizeof(buf), charging ? "%d%% +" : "%d%%", level);
    lv_label_set_text(s_ui.battery_lbl, buf);
}

void UpdateWeather() {
    if (s_ui.weather_lbl == nullptr) {
        return;
    }
    const WeatherSnap snap = WeatherCacheSnapshot();
    if (!snap.valid) {
        lv_obj_add_flag(s_ui.weather_lbl, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    char buf[64];
    const char* phenom = WeatherView_LocalizedPhenomText(snap);
    if (snap.has_temp) {
        std::snprintf(buf, sizeof(buf), "%s  %d℃", phenom, snap.temp);
    } else {
        std::snprintf(buf, sizeof(buf), "%s", phenom);
    }
    lv_label_set_text(s_ui.weather_lbl, buf);
    lv_obj_remove_flag(s_ui.weather_lbl, LV_OBJ_FLAG_HIDDEN);
}
lv_obj_t* CreateClockLabel(lv_obj_t* parent, const lv_font_t* font) {
    lv_obj_t* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, UiColorForeground(), 0);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return label;
}
bool RefreshClock() {
    struct tm tm_info{};
    const bool valid = ReadLocalTime(tm_info);
    if (s_ui.time_lbl != nullptr) {
        char time_buf[16];
        if (valid) {
            std::snprintf(time_buf, sizeof(time_buf), "%02d:%02d", tm_info.tm_hour, tm_info.tm_min);
        } else {
            std::snprintf(time_buf, sizeof(time_buf), "00:00");
        }
        lv_label_set_text(s_ui.time_lbl, time_buf);
    }
    if (s_ui.date_lbl != nullptr) {
        if (valid) {
            char date_part[32];
            std::snprintf(date_part, sizeof(date_part), LangString_STANDBY_DATE_FMT, tm_info.tm_mon + 1,
                          tm_info.tm_mday);
            const char* wday = WeatherView_WeekdayShortName(tm_info.tm_wday);
            char date_buf[64];
            if (wday != nullptr && wday[0] != '\0') {
                std::snprintf(date_buf, sizeof(date_buf), "%s · %s", date_part, wday);
            } else {
                std::snprintf(date_buf, sizeof(date_buf), "%s", date_part);
            }
            lv_label_set_text(s_ui.date_lbl, date_buf);
        } else {
            lv_label_set_text(s_ui.date_lbl, LangString_STANDBY_DATE_PLACEHOLDER);
        }
    }
    UpdateBattery();
    UpdateWeather();
    if (!valid) {
        return false;
    }
    const int minute = tm_info.tm_hour * 60 + tm_info.tm_min;
    const int prev_minute = s_last_minute.exchange(minute, std::memory_order_acq_rel);
    return prev_minute >= 0 && minute != prev_minute && (tm_info.tm_min == 0 || tm_info.tm_min == 30);
}
} // namespace

void StandbyClock_Build(lv_obj_t* root) {
    if (root == nullptr) {
        return;
    }
    s_ui = {};
    s_last_minute.store(-1, std::memory_order_relaxed);

    lv_obj_set_style_bg_color(root, UiColorBackground(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);

    s_ui.battery_lbl = CreateClockLabel(root, UiFont(UiFontRole::Caption));
    lv_obj_align(s_ui.battery_lbl, LV_ALIGN_TOP_RIGHT, -UiSx(24), UiSy(20));

    lv_obj_t* center = lv_obj_create(root);
    lv_obj_remove_style_all(center);
    lv_obj_set_width(center, LV_HOR_RES - 2 * UiSx(24));
    lv_obj_set_height(center, LV_SIZE_CONTENT);
    lv_obj_center(center);
    lv_obj_set_style_bg_opa(center, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(center, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(center, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(center, UiSy(18), 0);
    lv_obj_clear_flag(center, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(center, LV_OBJ_FLAG_CLICKABLE);

    s_ui.time_lbl = CreateClockLabel(center, &font_misans_regular_160_2);

    lv_obj_t* divider = lv_obj_create(center);
    lv_obj_remove_style_all(divider);
    lv_obj_set_size(divider, UiSx(120), UiSy(2));
    lv_obj_set_style_bg_color(divider, UiColorForeground(), 0);
    lv_obj_set_style_bg_opa(divider, LV_OPA_COVER, 0);
    lv_obj_clear_flag(divider, LV_OBJ_FLAG_CLICKABLE);

    s_ui.date_lbl = CreateClockLabel(center, UiFont(UiFontRole::Large));
    s_ui.weather_lbl = CreateClockLabel(center, UiFont(UiFontRole::Body));
    lv_obj_add_flag(s_ui.weather_lbl, LV_OBJ_FLAG_HIDDEN);

    RefreshClock();
    s_alive.store(true, std::memory_order_release);
}

std::optional<uint64_t> StandbyClock_NextRefreshDelayUs() {
    if (!s_alive.load(std::memory_order_acquire)) {
        return std::nullopt;
    }
    struct tm tm_info{};
    if (!ReadLocalTime(tm_info)) {
        return std::nullopt;
    }
    if ((tm_info.tm_hour * 60 + tm_info.tm_min) != s_last_minute.load(std::memory_order_acquire)) {
        return 0;
    }
    // 留出 150 ms 余量，确保唤醒后 localtime_r 已跨入下一分钟。
    return static_cast<uint64_t>(60 - tm_info.tm_sec) * 1000000ULL + 150000ULL;
}

bool StandbyClock_RefreshNow() {
    if (!s_alive.load(std::memory_order_acquire)) {
        return false;
    }
    return RefreshClock();
}

void StandbyClock_Teardown() {
    s_alive.store(false, std::memory_order_release);
    s_last_minute.store(-1, std::memory_order_release);
    s_ui = {};
}
