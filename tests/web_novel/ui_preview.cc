#include "web_novel_ui.h"
#include "assets/lang_web_novel.h"
#include "harness.h"
#include "ui_scale.h"
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

static void SetEnglishStrings() {
    LangString_WEB_NOVEL_BACK = "Back";
    LangString_WEB_NOVEL_SETTINGS = "Settings";
    LangString_WEB_NOVEL_FROM_FIRST = "Start from chapter one";
    LangString_WEB_NOVEL_START_READING = "Start reading";
    LangString_WEB_NOVEL_CONTINUE_READING = "Continue reading";
    LangString_WEB_NOVEL_LOGIN_TO_VIEW = "Log in to view favorites";
    LangString_WEB_NOVEL_NO_ITEMS = "No items";
    LangString_WEB_NOVEL_LOGIN_ON_PHONE = "Complete sign-in on your phone";
    LangString_WEB_NOVEL_SCAN_LOGIN = "Scan to log in";
    LangString_WEB_NOVEL_REFRESH = "Refresh";
    LangString_WEB_NOVEL_UNNAMED = "Untitled";
    LangString_WEB_NOVEL_LAST_READ = "Last read";
    LangString_WEB_NOVEL_PAGE_FMT = "Page %d";
    LangString_WEB_NOVEL_ACCOUNT_CONNECTION = "Account & connection";
    LangString_WEB_NOVEL_ACCOUNT_FMT = "Logged in: %s";
    LangString_WEB_NOVEL_LOGGED_OUT = "Not logged in";
    LangString_WEB_NOVEL_PROXY_FMT = "Proxy: %s";
    LangString_WEB_NOVEL_PROXY_DIRECT = "Disabled (direct)";
    LangString_WEB_NOVEL_PROXY_UNCONFIGURED = "Trojan (not configured)";
    LangString_WEB_NOVEL_PHONE_SETUP = "Set up account & proxy via Wi-Fi";
    LangString_WEB_NOVEL_LOGOUT = "Log out";
    LangString_WEB_NOVEL_READING_EXPERIENCE = "Reading experience";
    LangString_WEB_NOVEL_PREFETCH = "Prefetch next chapter";
    LangString_WEB_NOVEL_ON = "On";
    LangString_WEB_NOVEL_OFF = "Off";
    LangString_WEB_NOVEL_PREFETCH_HINT = "Cache the next chapter for faster reading";
    LangString_WEB_NOVEL_SCAN_SETUP = "Scan to set up your proxy and sign in";
    LangString_WEB_NOVEL_OPEN_LOGIN = "Open sign-in page";
    LangString_WEB_NOVEL_NEW_QR = "Generate a new QR code";
    LangString_WEB_NOVEL_CACHE_TITLE = "Local cache";
    LangString_WEB_NOVEL_CACHE_MEASURE = "Measure cache";
    LangString_WEB_NOVEL_CACHE_CLEAR = "Clear cache";
    LangString_WEB_NOVEL_TAB_FAVORITES = "Favorites";
    LangString_WEB_NOVEL_TAB_RECENT = "Recent";
    LangString_WEB_NOVEL_NO_RECENT = "No recent novels";
}

int main(int argc, char** argv) {
    assert(argc == 3);
    auto host = ui_preview::InitHost(argv[1]);
    auto* font = fontpack_lv_font_ui();
    auto* screen = host.screen;
    auto* status = lv_label_create(screen);
    lv_label_set_text(status, "Wi-Fi                         12:30                         95%");
    lv_obj_align(status, LV_ALIGN_TOP_MID, 0, UiSy(8));
    const int top = font->line_height + 2 * UiSy(8);
    auto* content = lv_obj_create(screen);
    lv_obj_remove_style_all(content);
    lv_obj_set_size(content, DISPLAY_CONTENT_W, DISPLAY_CONTENT_H - top);
    lv_obj_set_y(content, top);
    lv_obj_clear_flag(content, LV_OBJ_FLAG_SCROLLABLE);
    std::filesystem::create_directories(argv[2]);

    web_novel::ui::Actions actions;
    actions.back = actions.settings = actions.login = actions.logout = actions.refresh =
        actions.continue_reading = actions.sync = actions.measure_cache = actions.clear_cache = [] {};
    actions.set_prefetch = [](bool) {};
    actions.set_translation = [](std::string) {};
    actions.switch_tab = [](web_novel::ui::View) {};
    actions.open = [](const web_novel::Item&, int) {};
    std::vector<web_novel::Item> items;
    web_novel::ui::Page page{items};
    page.translations = {{"sakura", "Sakura"}, {"gpt", "GPT"}, {"youdao", "有道"}, {"source", "原文"}};
    page.heading = "Novelia"; page.username = "读者";
    items = {{"1", "正在阅读", false}, {"2", "想读的故事", false}};
    web_novel::ui::Render(content, page, actions);
    ui_preview::Snapshot(screen, std::string(argv[2]) + "/folders.ppm", true);

    page.view = web_novel::ui::View::Recent;
    items = {
        {"syosetu/1", "在异世界的图书馆寻找那些被时间遗忘的故事与尚未写下结局的旅人们", false, "42",
         "第四十二章　雨后初晴的钟楼与尚未送出的那封旧信件"},
        {"syosetu/2", "雨后的旅人", false, "7", "第七章　车站月台"},
        {"syosetu/3", "星尘编年史", false, "15", "第十五章　夜航船"},
    };
    web_novel::ui::Render(content, page, actions);
    ui_preview::Snapshot(screen, std::string(argv[2]) + "/recent.ppm", true);

    items.clear();
    web_novel::ui::Render(content, page, actions);
    ui_preview::Snapshot(screen, std::string(argv[2]) + "/recent-empty.ppm", true);

    page.view = web_novel::ui::View::Novels; page.heading = "正在阅读"; page.subtitle = "在线收藏";
    items.clear();
    for (int i = 0; i < 8; ++i)
        items.push_back({std::to_string(i), i % 2 ? "在异世界的图书馆寻找那些被时间遗忘的故事与尚未写下结局的旅人们" : "雨后的旅人", false});
    page.count = 3;
    web_novel::ui::Render(content, page, actions);
    ui_preview::Snapshot(screen, std::string(argv[2]) + "/novels.ppm", true);
    lv_area_t before; lv_obj_get_coords(lv_obj_get_child(content, 2), &before);
    page.message = "正在读取下一页…"; page.busy = true;
    web_novel::ui::Render(content, page, actions);
    ui_preview::Snapshot(screen, std::string(argv[2]) + "/novels-loading.ppm", true);
    lv_area_t after; lv_obj_get_coords(lv_obj_get_child(content, 2), &after);
    assert(before.x1 == after.x1 && before.y1 == after.y1 && before.x2 == after.x2 && before.y2 == after.y2);

    page.message.clear(); page.busy = false;
    page.view = web_novel::ui::View::Toc; page.heading = "小说目录"; page.subtitle = "在异世界的图书馆寻找失落的故事";
    page.translation = "sakura"; page.last_chapter = "3"; page.count = 42;
    items.clear(); items.push_back({{}, "第一卷　雨与书页", true});
    for (int i = 1; i < 8; ++i)
        items.push_back({std::to_string(i), i == 3 ? "雨后的图书馆" : "在旅途中遇见的人们与故事", false});
    web_novel::ui::Render(content, page, actions);
    ui_preview::Snapshot(screen, std::string(argv[2]) + "/directory.ppm", true);

    page.view = web_novel::ui::View::Settings; page.heading = "Novelia 设置"; page.subtitle.clear();
    page.proxy_summary = "Trojan · proxy.example:443";
    web_novel::ui::Render(content, page, actions);
    ui_preview::Snapshot(screen, std::string(argv[2]) + "/settings.ppm", true);
    page.cache_summary = "已使用 12.3 MB，共 84 个文件";
    web_novel::ui::Render(content, page, actions);
    ui_preview::Snapshot(screen, std::string(argv[2]) + "/settings-cache.ppm", true);
    page.busy = true;
    web_novel::ui::Render(content, page, actions);
    ui_preview::Snapshot(screen, std::string(argv[2]) + "/settings-cache-busy.ppm", true);

    page.busy = false;
    page.heading = "Novelia settings";
    SetEnglishStrings();
    page.cache_summary = "Used 12.3 MB in 84 files";
    web_novel::ui::Render(content, page, actions);
    ui_preview::Snapshot(screen, std::string(argv[2]) + "/settings-cache-en.ppm", true);

    page.view = web_novel::ui::View::Login; page.heading = "手机登录"; page.subtitle = "手机与设备连接同一 Wi-Fi";
    page.qr_url = "http://192.168.1.179:8081/0123456789abcdef0123456789abcdef/";
    web_novel::ui::Render(content, page, actions);
    ui_preview::Snapshot(screen, std::string(argv[2]) + "/login.ppm", true);

    page.view = web_novel::ui::View::Folders; page.heading = "Novelia"; page.subtitle.clear();
    page.username.clear(); items.clear(); page.count = 1;
    web_novel::ui::Render(content, page, actions);
    ui_preview::Snapshot(screen, std::string(argv[2]) + "/empty.ppm", true);
    std::puts("UI snapshots rendered without a window");
}
