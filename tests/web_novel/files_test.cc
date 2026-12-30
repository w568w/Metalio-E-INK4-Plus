#include "novelia_site.h"
#include "novalpie_site.h"
#include "chapter_epub.h"
#include "assets/lang_web_novel.h"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <cerrno>
#include <cstdlib>
#include <strings.h>
#include <string>
#include <unistd.h>

extern const char* g_test_lang;

static int http_error = 0;
static int http_status = 200;
static int http_requests = 0;
static std::string last_method, last_url, last_body, last_authorization, last_content_type;
static bool renew_token = false;
static std::string chapter_body;
static bool novalpie_session_allowed = false;
static bool reject_novalpie_chapter_once = false;
static int novalpie_session_requests = 0;
static int novalpie_progress_status = 200;
static std::string novalpie_progress_chapter = "93";
static bool fail_novalpie_progress = false;
static int novalpie_chapters_503 = 0;
static std::string novalpie_chapters_override;
static int novalpie_connection_status = 200;
static std::string image_body = "image-bytes";
static int scratch_commits = 0;
namespace proxy_transport {
std::string Response::Header(const std::string& name) const {
    for (const auto& header : headers)
        if (strcasecmp(header.first.c_str(), name.c_str()) == 0)
            return header.second;
    return {};
}
Response Request(proxy_transport::Dialer&, const std::string& method, const std::string& url,
                 const std::string& body,
                 const std::vector<std::pair<std::string, std::string>>& headers, size_t, int) {
    ++http_requests;
    last_method = method;
    last_url = url;
    last_body = body;
    last_authorization.clear();
    last_content_type.clear();
    for (const auto& header : headers) {
        if (header.first == "Authorization")
            last_authorization = header.second;
        if (header.first == "Content-Type")
            last_content_type = header.second;
    }
    if (renew_token && url.find("/auth/refresh?") != std::string::npos)
        return {200, {}, "renewed-token", 0};
    if (renew_token && last_authorization == "Bearer renewed-token")
        return {204, {}, {}, 0};
    if (url == "https://novalpie.cc/api/sessions/current")
        return novalpie_connection_status == 200 ?
            Response{200, {}, R"({"success":true,"authenticated":false})", 0} :
            Response{403, {}, "<html>blocked</html>", 0};
    if (url == "https://novalpie.cc/api/sessions" && method == "POST") {
        if (body == R"({"username":"reader1","password":"fixture-password","turnstile_token":"fixture-challenge"})")
            return {200, {}, R"({"success":true,"token":"reader-one","user":{"username":"reader1"}})", 0};
        return {400, {}, R"({"success":false,"message":"人机验证失败"})", 0};
    }
    if (url == "https://novalpie.cc/api/users/me") {
        if (last_authorization == "Bearer reader-one")
            return {200, {}, R"({"username":"reader1"})", 0};
        if (last_authorization == "Bearer reader-two")
            return {200, {}, R"({"username":"reader2"})", 0};
        return {401, {}, "{}", 0};
    }
    if (url == "https://novalpie.cc/api/v2/users/me/bookshelf")
        return {200, {}, R"({"success":true,"data":{"bookshelf":[
            {"type":"group","favorite_group":{"group":{"id":23,"name":"Favorites"}}},
            {"type":"favorite_novel","favorite_novel":{"group_id":23,"novel":{"id":90,"title":"Book"},
             "reading_status":{"last_chapter":{"id":93,"chapter_number":2}}}},
            {"type":"favorite_novel","favorite_novel":{"group_id":23,"novel":{"id":92,"title":"Second"}}},
            {"type":"favorite_novel","favorite_novel":{"novel":{"id":99,"title":"Ungrouped book"}}}
        ]}})", 0};
    if (url == "https://novalpie.cc/api/novels/90/detail")
        return {200, {}, R"({"title":"Book","authorName":"Author"})", 0};
    if (url == "https://novalpie.cc/api/novels/90/chapters") {
        if (novalpie_chapters_503 > 0) {
            --novalpie_chapters_503;
            return {503, {}, {}, 0};
        }
        if (!novalpie_chapters_override.empty())
            return {200, {}, novalpie_chapters_override, 0};
        return {200, {}, R"({"success":true,"data":[{"id":91,"title":"Chapter"},{"id":93,"title":"Next"}]})", 0};
    }
    if (url == "https://novalpie.cc/api/reader/progress?novel_id=90")
        return {novalpie_progress_status, {}, R"({"data":{"last_chapter_id":)" + novalpie_progress_chapter +
               R"(,"reading_percentage":20}})", 0};
    if (url == "https://novalpie.cc/api/reader/progress") {
        if (fail_novalpie_progress)
            return {200, {}, R"({"success":false})", 0};
        return {204, {}, {}, 0};
    }
    if (url == "https://novalpie.cc/api/reader/session-key") {
        ++novalpie_session_requests;
        if (!novalpie_session_allowed)
            return {403, {}, R"({"success":false,"message":"Invalid Signature"})", 0};
        return {200, {}, R"({"session_id":"test-session","ttl":300,"session_key":"UVFRUVFRUVFRUVFRUVFRUVFRUVFRUVFRUVFRUVFRUVE="})", 0};
    }
    if (url == "https://novalpie.cc/api/chapters/91/content?session=test-session&replace_mode=india&show_images=1") {
        if (reject_novalpie_chapter_once) {
            reject_novalpie_chapter_once = false;
            return {401, {}, R"({"message":"会话已过期或无效，请重新获取密钥"})", 0};
        }
        return {200, {}, R"({"encrypted":true,"iv":"JCQkJCQkJCQkJCQk","tag":"ZK2togaSzjtBE903H37XXw==",
          "content":"EZwNSpDAbi9y+XiH3nSdVTuxmh+1DRMTxIFeYHO2jwC3zGw/QBrZJe+BLKIG+V/I4jyR0QRs+ieQjBwj7EK7XngSuLLc1XjNCAZnaZ342B+llo1zDlMcQ8SgBNpN/OIWqo/5"})", 0};
    }
    if (url == "https://images.example/np.png")
        return {200, {{"content-type", "application/octet-stream"}}, "\xff\xd8\xfftest-jpeg", 0};
    if (url.rfind("https://images.example/", 0) == 0)
        return {200, {{"content-type", "image/png"}}, image_body, http_error};
    return {http_status, {}, chapter_body, http_error};
}
}
static bool fail_install = false;
static std::string blocked_remove;
extern "C" int __real_remove(const char*);
extern "C" int __wrap_remove(const char* path) {
    if (path == blocked_remove) {
        errno = EACCES;
        return -1;
    }
    return __real_remove(path);
}
extern "C" int __real_rename(const char*, const char*);
extern "C" int __wrap_rename(const char* source, const char* destination) {
    // Reproduce FatFS's refusal to overwrite an existing destination.
    if (access(destination, F_OK) == 0) { errno = EEXIST; return -1; }
    const std::string path = source;
    if (path.find("/work/") != std::string::npos)
        ++scratch_commits;
    if (fail_install && path.size() >= 4 && path.substr(path.size() - 4) == ".tmp") {
        errno = EIO; return -1;
    }
    return __real_rename(source, destination);
}
int main(int argc, char** argv) {
    assert(argc == 3);
    const std::string path = argv[1];
    web_novel::NoveliaService service;
    assert(service.Save(path, "one"));
    assert(service.Save(path, "two"));
    assert(service.Read(path) == "two");
    fail_install = true;
    assert(!service.Save(path, "broken"));
    assert(service.Read(path) == "two");
    fail_install = false;
    assert(rename(path.c_str(), (path + ".backup").c_str()) == 0);
    assert(service.Read(path) == "two");
    assert(service.Save(path, "three"));
    assert(service.Read(path) == "three");
    assert(access((path + ".backup").c_str(), F_OK) != 0);
    int network_attempts = 0;
    service.network_ready = [&] { ++network_attempts; return false; };
    const auto snapshot = service.AccountRoot() + "/snapshots/" + web_novel::HashKey("favorites-page") + ".json";
    assert(service.Save(snapshot, R"({"items":[{"title":"cached page"}]})"));
    service.error = "previous command error";
    auto cached = service.Fetch("/unused", "favorites-page", web_novel::FetchPolicy::PreferCache);
    assert(cached.json && cached.error.empty() && network_attempts == 0);
    assert(service.error == "previous command error");
    auto refreshed = service.Fetch("/unused", "favorites-page", web_novel::FetchPolicy::Refresh);
    assert(refreshed.json && !refreshed.error.empty() && network_attempts == 1);
    assert(refreshed.error.find(LangString_WEB_NOVEL_OFFLINE_CACHE) != std::string::npos);
    assert(service.error == "previous command error");
    service.network_ready = [] { return true; };
    chapter_body = R"({"items":[{"title":"fresh page"}]})";
    fail_install = true;
    auto fresh = service.Fetch("/unused", "favorites-page");
    assert(fresh.json && web_novel::Encode(fresh.json.get()) == chapter_body);
    assert(fresh.error.empty());
    assert(service.error == "previous command error");
    assert(service.Read(snapshot) == R"({"items":[{"title":"cached page"}]})");
    fail_install = false;
    chapter_body.clear();
    auto node = web_novel::Parse(R"({"server":"saved.example","port":443,"proxy_password":"saved","proxy_enabled":true})");
    web_novel::Set(node.get(), "action", "configure");
    auto configured = web_novel::ApplyForm(node.get(), service);
    assert(configured.ok && configured.message == LangString_WEB_NOVEL_PROXY_SAVED);
    auto missing = web_novel::Parse(R"({"action":"login"})");
    auto login = web_novel::ApplyForm(missing.get(), service);
    assert(!login.ok && !login.message.empty());
    auto unknown = web_novel::Parse(R"({"action":"unknown"})");
    auto invalid = web_novel::ApplyForm(unknown.get(), service);
    assert(!invalid.ok && invalid.message == LangString_WEB_NOVEL_FORM_INVALID);
    invalid = web_novel::ApplyForm(nullptr, service);
    assert(!invalid.ok && invalid.message == LangString_WEB_NOVEL_FORM_INVALID);
    auto visible = web_novel::Parse(service.PublicConfig());
    assert(web_novel::Text(visible.get(), "app_name") == "Novelia");
    assert(!cJSON_GetObjectItemCaseSensitive(visible.get(), "proxy_password"));
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(visible.get(), "has_proxy_password")));
    assert(service.Init());
    assert(service.Translation() == service.TranslationChoices().at(0).id);
    assert(service.Prefetch());
    assert(service.SetTranslation("gpt"));
    assert(!service.SetTranslation("unknown"));
    assert(service.SetPrefetch(false));
    assert(service.Init());
    assert(service.Translation() == "gpt" && !service.Prefetch());
    const auto saved_config = service.Read(service.Root() + "/config.json");
    const auto saved_proxy = service.Read(web_novel::Service::SharedProxyPath());
    auto trial = web_novel::Parse(R"({"server":"trial.example","port":8443,"proxy_password":"trial","proxy_enabled":true})");
    const auto active_config = service.PublicConfig();
    service.network_ready = [&] {
        assert(service.PublicConfig() == active_config);
        ++network_attempts;
        return false;
    };
    web_novel::Set(trial.get(), "action", "test");
    auto tested = web_novel::ApplyForm(trial.get(), service);
    assert(!tested.ok); // Network is deliberately unavailable.
    assert(web_novel::Text(web_novel::Parse(service.PublicConfig()).get(), "server") == "saved.example");
    assert(service.Read(service.Root() + "/config.json") == saved_config);
    assert(service.Read(web_novel::Service::SharedProxyPath()) == saved_proxy);

    service.network_ready = [] { return true; };
    http_error = -EMSGSIZE;
    assert(!service.TestProxy() && service.error == "Response too large");
    g_test_lang = "zh-CN";
    assert(!service.TestProxy() && service.error == "响应过大");
    g_test_lang = "en-US";
    http_error = -ECONNRESET;
    assert(!service.TestProxy() && service.error == "Connection failed: " + std::to_string(-ECONNRESET));
    http_error = 0;
    tested = web_novel::ApplyForm(trial.get(), service);
    assert(tested.ok && tested.message == LangString_WEB_NOVEL_PROXY_TEST_OK);
    assert(service.PublicConfig() == active_config);
    assert(service.Read(service.Root() + "/config.json") == saved_config);
    service.network_ready = [&] { ++network_attempts; return false; };

    web_novel::Item book{"syosetu/n1", "cached book", false};
    web_novel::Item chapter{"1", "chapter", false};
    const auto directory = service.Root() + "/chapters/" + web_novel::HashKey(book.id + "/" + chapter.id);
    const auto epub = service.Read(argv[2]);
    assert(!epub.empty() && service.Save(directory + "/sakura.epub", epub));
    assert(service.Save(directory + "/work/image0.png.previous", "interrupted image"));
    assert(service.Save(directory + "/work/chapter.xhtml.tmp", "interrupted body"));
    const int attempts = network_attempts;
    auto downloaded = web_novel::Download(service, book, chapter, "sakura");
    assert(downloaded.error.empty() && network_attempts == attempts);
    assert(service.Read(downloaded.path) == epub);
    assert(access((directory + "/work").c_str(), F_OK) != 0);

    service.network_ready = [] { return true; };
    chapter_body = "{\"sakuraParagraphs\":[";
    for (int i = 0; i < 65; ++i) {
        if (i) chapter_body += ',';
        chapter_body += "\"<图片>https://images.example/" + std::to_string(i) + "\"";
    }
    chapter_body += "]}";
    const auto illustrated_body = chapter_body;
    web_novel::Item illustrated{"2", "illustrated chapter", false};
    scratch_commits = 0;
    auto illustrated_result = web_novel::Download(service, book, illustrated, "sakura");
    assert(illustrated_result.error.empty());
    assert(scratch_commits == 0);
    const auto illustrated_epub = service.Read(illustrated_result.path);
    assert(illustrated_epub.find("image64.png") != std::string::npos);
    assert(access((service.Root() + "/chapters/" + web_novel::HashKey(book.id + "/2") + "/work").c_str(), F_OK) != 0);
    image_body.clear();
    chapter_body = R"({"sakuraParagraphs":["<图片>https://images.example/empty"]})";
    auto empty_image = web_novel::Download(service, book, {"3", "empty image", false}, "sakura");
    assert(empty_image.error.empty());
    const auto content = service.Read(empty_image.path);
    assert(content.find("image0.png") == std::string::npos);
    assert(content.find(LangString_WEB_NOVEL_IMAGE_PLACEHOLDER) != std::string::npos);

    // 共享代理：Novalpie 初始化后直接读取已保存的共享代理配置。
    web_novel::NovalpieService novalpie;
    assert(novalpie.Init());
    auto novalpie_visible = web_novel::Parse(novalpie.PublicConfig());
    assert(web_novel::Text(novalpie_visible.get(), "app_name") == "Novalpie");
    assert(!web_novel::Text(novalpie_visible.get(), "hcaptcha_sitekey").empty());
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(novalpie_visible.get(), "allow_session_import")));
    assert(web_novel::Text(novalpie_visible.get(), "server") == "saved.example");
    assert(web_novel::Text(novalpie_visible.get(), "proxy_password").empty());
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(novalpie_visible.get(), "has_proxy_password")));
    novalpie.network_ready = [] { return true; };
    novalpie.network_present = [] { return true; };
    novalpie_connection_status = 403;
    assert(!novalpie.TestProxy() && novalpie.error == LangString_NOVALPIE_ROUTE_BLOCKED);
    novalpie_connection_status = 200;
    assert(novalpie.TestProxy());
    const int before_password_login = http_requests;
    assert(!novalpie.Login("reader1", "fixture-password", ""));
    assert(http_requests == before_password_login);
    auto form = web_novel::Parse(R"({"action":"login","username":"reader1","password":"fixture-password","captcha":"fixture-challenge"})");
    assert(web_novel::ApplyForm(form.get(), novalpie).ok);
    assert(last_method == "POST" && last_authorization.empty() && last_content_type == "application/json");
    assert(!novalpie.Login("reader1", "fixture-password", "wrong-challenge"));
    assert(novalpie.error == "人机验证失败" && novalpie.Username() == "reader1");
    assert(novalpie.ImportSession("reader-one"));
    assert(novalpie.Username() == "reader1");
    assert(novalpie.PublicConfig().find("reader-one") == std::string::npos);
    assert(!novalpie.ImportSession("bad token\n") && novalpie.error == LangString_WEB_NOVEL_LOGIN_RESPONSE_INVALID);
    assert(!novalpie.ImportSession("bad-token") && novalpie.Username() == "reader1");
    const auto folders = novalpie.LoadFolders();
    assert(last_authorization == "Bearer reader-one");
    assert(folders.error.empty() && folders.items.size() == 2 && folders.items[1].id == "23");
    const int requests_after_folders = http_requests;
    const auto first = novalpie.LoadNovels("23", 0, 1, false);
    const auto second = novalpie.LoadNovels("23", 1, 1, false);
    const auto ungrouped = novalpie.LoadNovels("0", 0, 1, false);
    assert(http_requests == requests_after_folders);
    assert(first.pages == 2 && first.next && first.items.at(0).id == "90");
    assert(second.pages == 2 && !second.next && second.items.at(0).id == "92");
    assert(ungrouped.items.at(0).id == "99");
    const auto& web_book = first.items.at(0);
    novalpie_chapters_503 = 2; // 模拟 Cloudflare / 源站瞬态 503，重试后应成功。
    const auto web_dir = novalpie.LoadDirectory(web_book);
    assert(novalpie_chapters_503 == 0);
    assert(web_dir.error.empty() && web_dir.items.size() == 2 && web_dir.remote == "93" && web_dir.remote_fresh);
    auto rec = novalpie.ReconcileProgress(web_book, web_dir);
    assert(rec.decision == web_novel::ProgressDecision::UseRemote && rec.chapter == "93");
    assert(novalpie.LoadProgress(web_book) == (web_novel::ProgressState{"93", "93", false}));
    novalpie_progress_status = 503;
    auto offline_dir = novalpie.LoadDirectory(web_book);
    assert(!offline_dir.remote_fresh);
    rec = novalpie.ReconcileProgress(web_book, offline_dir);
    assert(rec.decision == web_novel::ProgressDecision::KeepLocal && rec.chapter == "93");
    novalpie_progress_status = 200;
    novalpie_progress_chapter = "99999"; // 服务器记录的章节已经从目录删除。
    rec = novalpie.ReconcileProgress(web_book, novalpie.LoadDirectory(web_book));
    assert(rec.decision == web_novel::ProgressDecision::KeepLocal && rec.chapter == "93");
    novalpie_progress_chapter = "91";
    rec = novalpie.ReconcileProgress(web_book, novalpie.LoadDirectory(web_book));
    assert(rec.decision == web_novel::ProgressDecision::UseRemote && rec.chapter == "91");
    assert(novalpie.LoadProgress(web_book) == (web_novel::ProgressState{"91", "91", false}));
    novalpie_progress_chapter = "93";
    rec = novalpie.ReconcileProgress(web_book, novalpie.LoadDirectory(web_book));
    assert(rec.decision == web_novel::ProgressDecision::UseRemote && rec.chapter == "93");
    const auto& web_chapter = web_dir.items.at(0);
    const auto rejected = web_novel::Download(novalpie, web_book, web_chapter, "");
    assert(rejected.error == LangString_NOVALPIE_READER_SESSION_DENIED);
    assert(novalpie.Read(rejected.path).empty());
    novalpie_session_allowed = true;
    image_body = "image-bytes";
    const auto web = web_novel::Download(novalpie, web_book, web_chapter, "");
    const auto web_epub = novalpie.Read(web.path);
    assert(web.error.empty() && web_epub.find("<p>第一行 &amp; 正文</p><p>第二行</p>") != std::string::npos);
    assert(web_epub.find("<img src=\"image0.jpg\"") != std::string::npos);
    assert(web_epub.find("ignore_me") == std::string::npos);
    const int before_cached = http_requests;
    assert(web_novel::Download(novalpie, web_book, web_chapter, "").error.empty());
    assert(http_requests == before_cached);

    const int warmed_session = novalpie_session_requests;
    assert(!novalpie.ChapterContent(web_chapter).empty());
    assert(novalpie_session_requests == warmed_session);
    reject_novalpie_chapter_once = true;
    assert(!novalpie.ChapterContent(web_chapter).empty());
    assert(novalpie_session_requests == warmed_session + 1);

    // 跨站点修改共享代理后，Novalpie 重新 Init 时应清掉旧阅读会话。
    const int session_before_cross_site_proxy = novalpie_session_requests;
    auto cross_site_node = web_novel::Parse(R"({"action":"configure","server":"cross-site.example","port":443,"proxy_enabled":true})");
    assert(web_novel::ApplyForm(cross_site_node.get(), service).ok);
    assert(novalpie.Init());
    assert(!novalpie.ChapterContent(web_chapter).empty());
    assert(novalpie_session_requests == session_before_cross_site_proxy + 1);

    novalpie.network_present = [] { return false; };
    const int requests_before_offline = http_requests;
    assert(novalpie.Shown(web_book, web_chapter));
    assert(http_requests == requests_before_offline);
    // 离线读了 91（base=93, dirty=true），此时远端仍是 93：联网后属于情形 3（PushLocal），不冲突。
    assert(novalpie.LoadProgress(web_book) == (web_novel::ProgressState{"91", "93", true}));
    rec = novalpie.ReconcileProgress(web_book, web_dir, false);
    assert(rec.decision == web_novel::ProgressDecision::PushLocal && rec.chapter == "91");
    novalpie.network_present = [] { return true; };
    fail_novalpie_progress = true;
    assert(!novalpie.Shown(web_book, web_chapter));
    assert(novalpie.LoadProgress(web_book) == (web_novel::ProgressState{"91", "93", true}));
    fail_novalpie_progress = false;
    // 情形 3 自动补推成功后清 dirty 且推进 base=91。
    rec = novalpie.ReconcileProgress(web_book, web_dir, true);
    assert(rec.decision == web_novel::ProgressDecision::PushLocal && rec.chapter == "91");
    assert(last_method == "POST" && last_url == "https://novalpie.cc/api/reader/progress");
    assert(last_content_type == "application/json" && last_body == R"({"novel_id":90,"chapter_id":91})");
    assert(novalpie.LoadProgress(web_book) == (web_novel::ProgressState{"91", "91", false}));
    // 情形 4（真冲突）：旧格式 pending=true 迁移后 base=""，与远端 93 冲突；用户选云端或本机均能收敛。
    assert(novalpie.Save(novalpie.ProgressPath(web_book), R"({"chapter":"91","pending":true})"));
    assert(novalpie.LoadProgress(web_book) == (web_novel::ProgressState{"91", "", true}));
    rec = novalpie.ReconcileProgress(web_book, web_dir, true);
    assert(rec.decision == web_novel::ProgressDecision::Conflict && rec.chapter == "91");
    assert(novalpie.AcceptRemoteProgress(web_book, web_dir.items.at(1)));
    assert(novalpie.LoadProgress(web_book) == (web_novel::ProgressState{"93", "93", false}));
    assert(novalpie.SaveProgress(web_book, {"91", "90", true}));
    assert(novalpie.Shown(web_book, web_chapter, true));
    assert(novalpie.LoadProgress(web_book) == (web_novel::ProgressState{"91", "91", false}));
    const int before_bad_id = http_requests;
    assert(!novalpie.Shown(web_book, {"not-a-number", "bad", false}));
    assert(novalpie.error == LangString_WEB_NOVEL_HTTP_INVALID_REQUEST && http_requests == before_bad_id);
    // 恢复为干净状态 91，验证下一轮同步到远端 93。
    assert(novalpie.SaveProgress(web_book, {"91", "91", false}));
    web_novel::NovalpieService restored;
    assert(restored.Init() && restored.Username() == "reader1");
    restored.network_ready = [] { return false; };
    const int before_restore = http_requests;
    auto restored_dir = restored.LoadDirectory(web_book, web_novel::FetchPolicy::PreferCache);
    assert(restored_dir.error.empty() && restored_dir.items.size() == 2 && !restored_dir.remote_fresh);
    assert(restored_dir.items[1].id == "93" && http_requests == before_restore);
    // 在 Novalpie 修改共享代理后，Novelia 重新 Init 即可看到新代理。
    auto updated_node = web_novel::Parse(R"({"action":"configure","server":"shared-v2.example","port":8443,"proxy_enabled":true})");
    assert(web_novel::ApplyForm(updated_node.get(), novalpie).ok);
    assert(service.Init());
    assert(web_novel::Text(web_novel::Parse(service.PublicConfig()).get(), "server") == "shared-v2.example");
    assert(service.Read(service.Root() + "/config.json") == saved_config);
    rec = novalpie.ReconcileProgress(web_book, web_dir);
    assert(rec.decision == web_novel::ProgressDecision::UseRemote && rec.chapter == "93");
    assert(novalpie.ImportSession("reader-two"));
    assert(novalpie.Last(web_book).empty());
    // 长篇小说目录流式解析：2500 章、嵌套字段与 Unicode 转义均正确提取；非法 JSON 返回 TOC_INVALID。
    {
        std::string big = R"({"success":true,"meta":{"nested":[1,{"k":"\"v\""}]},"data":[)";
        for (int i = 1; i <= 2500; ++i) {
            if (i > 1)
                big.push_back(',');
            big += R"({"novel_id":90,"chapter_number":)" + std::to_string(i) +
                   R"(,"id":)" + std::to_string(10000 + i) +
                   R"(,"title":"\u7b2c)" + std::to_string(i) + R"(\u7ae0 \"test\"","extra":{"a":[1,2],"b":null},"is_free":true})";
        }
        big += "]}";
        novalpie_chapters_override = std::move(big);
        const auto long_dir = novalpie.LoadDirectory(web_book);
        assert(long_dir.error.empty() && long_dir.items.size() == 2500);
        assert(long_dir.items.front().id == "10001" && long_dir.items.front().title == "第1章 \"test\"");
        assert(long_dir.items.back().id == "12500" && long_dir.items.back().title == "第2500章 \"test\"");
        novalpie_chapters_override = R"({"success":true,"data":"not-an-array"})";
        const auto bad_dir = novalpie.LoadDirectory(web_book);
        assert(bad_dir.items.empty() && bad_dir.error == LangString_WEB_NOVEL_TOC_INVALID);
        novalpie_chapters_override.clear();
    }
    novalpie_session_allowed = false;
    assert(!web_novel::Download(novalpie, web_book, web_chapter, "").error.empty());

    const int before_shown = http_requests;
    assert(service.Shown(book, illustrated));
    assert(http_requests == before_shown); // 未登录时只保存本地进度。
    const auto reading_record = service.Last(book);
    auto actual_usage = web_novel::MeasureCache(service.Root());
    assert(actual_usage.ok && actual_usage.bytes > 0 && actual_usage.files > 0);
    actual_usage = web_novel::ClearCache(service.Root());
    assert(actual_usage.ok && actual_usage.bytes == 0 && actual_usage.files == 0);
    assert(service.Read(service.Root() + "/config.json") == saved_config);
    assert(service.Last(book) == reading_record);
    assert(access(illustrated_result.path.c_str(), F_OK) != 0);
    image_body = "image-bytes";
    chapter_body = illustrated_body;
    auto resumed = web_novel::Download(service, book, illustrated, "sakura");
    assert(resumed.error.empty() && resumed.path == illustrated_result.path);
    assert(service.Read(resumed.path) == illustrated_epub);
    assert(service.Last(book) == reading_record);

    // 缓存覆盖所有账号及提交残留；配置、阅读位置与非快照文件保留。
    const auto cache_root = std::filesystem::path(path).parent_path().string() + "/cache-fixture";
    auto usage = web_novel::MeasureCache(cache_root);
    assert(usage.ok && usage.bytes == 0 && usage.files == 0);
    usage = web_novel::ClearCache(cache_root);
    assert(usage.ok && usage.bytes == 0 && usage.files == 0);
    auto write = [&](const std::string& name, const std::string& content) {
        const auto file = std::filesystem::path(cache_root) / name;
        std::filesystem::create_directories(file.parent_path());
        std::ofstream output(file, std::ios::binary);
        output << content;
        assert(output.good());
    };
    write("config.json", "secret");
    write("progress/x.json", "reading position");
    write("accounts/a/preferences.json", "preferences");
    write("accounts/a/snapshots/note.txt", "keep");
    const std::pair<const char*, const char*> cache_files[] = {
        {"accounts/a/snapshots/s1.json", "one"},
        {"accounts/a/snapshots/s2.json", "two"},
        {"accounts/a/snapshots/s3.json.previous", "old"},
        {"accounts/a/snapshots/s3.json.tmp", "temp"},
        {"accounts/b/snapshots/b.json", "second account"},
        {"chapters/k/chapter.epub", "epub"},
        {"chapters/k/chapter.epub.previous", "previous"},
        {"chapters/k/work/junk.tmp", "junk"},
    };
    uint64_t expected = 0;
    for (const auto& file : cache_files) {
        write(file.first, file.second);
        expected += std::string(file.second).size();
    }
    usage = web_novel::MeasureCache(cache_root);
    assert(usage.ok && usage.bytes == expected && usage.files == 8);
    blocked_remove = cache_root + "/chapters/k/chapter.epub";
    usage = web_novel::ClearCache(cache_root);
    assert(!usage.ok && usage.bytes == 4 && usage.files == 1);
    assert(service.Read(blocked_remove) == "epub");
    blocked_remove.clear();
    usage = web_novel::ClearCache(cache_root);
    assert(usage.ok && usage.bytes == 0 && usage.files == 0);
    usage = web_novel::MeasureCache(cache_root);
    assert(usage.ok && usage.bytes == 0 && usage.files == 0);
    assert(service.Read(cache_root + "/config.json") == "secret");
    assert(service.Read(cache_root + "/progress/x.json") == "reading position");
    assert(service.Read(cache_root + "/accounts/a/preferences.json") == "preferences");
    assert(service.Read(cache_root + "/accounts/a/snapshots/note.txt") == "keep");

    assert(service.Save(service.Root() + "/config.json", R"({"username":"reader","token":"test-token"})"));
    assert(service.Init());
    assert(service.LoadRecent().empty());
    assert(service.RecordRecent({"syosetu/n1", "First Book"}, {"1", "Chapter 1"}));
    assert(service.RecordRecent({"syosetu/n2", "Second Book"}, {"5", "Chapter 5"}));
    assert(service.RecordRecent({"syosetu/n1", "First Book"}, {"2", "Chapter 2"}));
    auto recent_list = service.LoadRecent();
    assert(recent_list.size() == 2);
    assert(recent_list[0].id == "syosetu/n1" && recent_list[0].resume_chapter == "2" &&
           recent_list[0].resume_title == "Chapter 2");
    assert(recent_list[1].id == "syosetu/n2" && recent_list[1].resume_chapter == "5" &&
           recent_list[1].resume_title == "Chapter 5");
    // 清空缓存不影响最近阅读记录。
    assert(web_novel::ClearCache(service.Root()).ok);
    assert(service.LoadRecent().size() == 2);
    // 切换账号后最近阅读按账号隔离。
    assert(service.Save(service.Root() + "/config.json", R"({"username":"other","token":"other-token"})"));
    assert(service.Init());
    assert(service.LoadRecent().empty());
    assert(service.Save(service.Root() + "/config.json", R"({"username":"reader","token":"test-token"})"));
    assert(service.Init());
    assert(service.LoadRecent().size() == 2);
    http_status = 204;
    service.network_ready = []() -> bool { assert(false && "background sync must not wait for Wi-Fi"); return false; };
    service.network_present = [] { return true; };
    assert(service.Shown(book, illustrated));
    assert(service.error.empty());
    assert(last_method == "PUT");
    assert(last_url == "https://n.novelia.cc/api/user/read-history/syosetu/n1");
    assert(last_body == illustrated.id && last_authorization == "Bearer test-token");
    assert(last_content_type == "text/plain;charset=UTF-8");
    assert(web_novel::Text(web_novel::Parse(service.Last(book)).get(), "chapter") == illustrated.id);

    http_error = -ECONNRESET;
    const web_novel::Item next_chapter{"3", "next chapter", false};
    assert(!service.Shown(book, next_chapter));
    assert(!service.error.empty());
    assert(web_novel::Text(web_novel::Parse(service.Last(book)).get(), "chapter") == next_chapter.id);
    http_error = 0;
    http_status = 401;
    assert(!service.Shown(book, illustrated));
    assert(service.error == LangString_WEB_NOVEL_LOGIN_EXPIRED);
    assert(service.Save(service.Root() + "/config.json",
                        R"({"username":"reader","token":"test-token","refresh_token":"refresh"})"));
    assert(service.Init());
    renew_token = true;
    assert(service.Shown(book, illustrated));
    assert(last_method == "PUT" && last_body == illustrated.id);
    assert(last_authorization == "Bearer renewed-token");
    assert(last_content_type == "text/plain;charset=UTF-8");
    renew_token = false;
    service.network_present = [] { return false; };
    const int before_offline = http_requests;
    assert(service.Shown(book, next_chapter));
    assert(service.error.empty());
    assert(http_requests == before_offline);
    assert(service.LoadProgress(book) == (web_novel::ProgressState{next_chapter.id, illustrated.id, true}));
    // Novelia 旧格式（无 base/dirty）加载为已同步状态，遇到远端前进时采用远端而不倒退覆盖。
    const web_novel::Directory novelia_dir{{illustrated, next_chapter}, "n1", next_chapter.id, {}, true};
    assert(service.Save(service.ProgressPath(book), R"({"chapter":")" + illustrated.id + R"("})"));
    auto nrec = service.ReconcileProgress(book, novelia_dir, true);
    assert(nrec.decision == web_novel::ProgressDecision::UseRemote && nrec.chapter == next_chapter.id);
    assert(service.LoadProgress(book) == (web_novel::ProgressState{next_chapter.id, next_chapter.id, false}));

    // Novelia 长篇目录与作者流式解析（无 cJSON DOM）。
    {
        service.network_ready = [] { return true; };
        http_status = 200;
        std::string big = R"({"titleJp":"JP","titleZh":"长篇测试","lastReadChapterId":"2500","authors":[{"name":"作者甲"},{"name":"作者乙"}],"toc":[{"titleJp":"第一卷"},)";
        for (int i = 1; i <= 2500; ++i) {
            if (i > 1)
                big.push_back(',');
            big += R"({"chapterId":")" + std::to_string(i) + R"(","titleJp":"JP)" + std::to_string(i) +
                   R"(","titleZh":"第)" + std::to_string(i) + R"(章","createAt":1700000000})";
        }
        big += "]}";
        chapter_body = std::move(big);
        const auto ndir = service.LoadDirectory(book);
        assert(ndir.error.empty() && ndir.remote_fresh && ndir.title == "长篇测试" && ndir.remote == "2500");
        assert(ndir.items.size() == 2501 && ndir.items[0].volume && ndir.items[0].title == "第一卷");
        assert(!ndir.items[1].volume && ndir.items[1].id == "1" && ndir.items[1].title == "第1章");
        assert(ndir.items.back().id == "2500" && ndir.items.back().title == "第2500章");
        assert(service.NovelAuthors(book) == "作者甲、作者乙");
        chapter_body = R"({"titleZh":"坏目录","toc":null})";
        const auto nbad = service.LoadDirectory(book);
        assert(nbad.items.empty() && nbad.error == LangString_WEB_NOVEL_TOC_INVALID);
    }

    // 兼容旧版：共享代理文件不存在时，从 Novelia 旧配置回退读取代理字段。
    assert(std::remove(web_novel::Service::SharedProxyPath().c_str()) == 0);
    assert(service.Save(service.Root() + "/config.json",
                        R"({"username":"reader","server":"legacy.example","port":443,"proxy_password":"pw","proxy_enabled":true})"));
    web_novel::NovalpieService migrated;
    assert(migrated.Init());
    auto migrated_visible = web_novel::Parse(migrated.PublicConfig());
    assert(web_novel::Text(migrated_visible.get(), "server") == "legacy.example");
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(migrated_visible.get(), "has_proxy_password")));
}
