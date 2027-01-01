#include "novalpie_site.h"
#include "assets/lang_web_novel.h"
#include "business/reader/html_content.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <mbedtls/base64.h>
#include <mbedtls/md.h>
#include <psa/crypto.h>
#include <string_view>
#include <utility>
#ifdef ESP_PLATFORM
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

namespace web_novel {
namespace {
constexpr const char* kApi = "https://novalpie.cc/api";
constexpr const char* kHcaptchaSitekey = "c33cd62c-47d4-4c00-a4f6-9a4e19acabd2";

const cJSON* Field(const cJSON* object, const char* key) {
    return cJSON_GetObjectItemCaseSensitive(object, key);
}
bool IsValidToken(const std::string& token) {
    return !token.empty() &&
           token.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") ==
               std::string::npos;
}
bool IsValidNumericId(const std::string& value) {
    return !value.empty() && (value == "0" || value.front() != '0') &&
           value.find_first_not_of("0123456789") == std::string::npos;
}
// cJSON stores numbers as double. Accept only IDs it can represent exactly.
std::string Id(const cJSON* object, const char* key) {
    const auto* id = Field(object, key);
    if (cJSON_IsString(id)) {
        std::string value = id->valuestring;
        if (IsValidNumericId(value))
            return value;
    } else if (cJSON_IsNumber(id) && id->valuedouble >= 0 &&
               id->valuedouble <= 9007199254740991.0 && std::floor(id->valuedouble) == id->valuedouble) {
        return std::to_string(static_cast<uint64_t>(id->valuedouble));
    }
    return {};
}

// 流式解析 /novels/{id}/chapters 的 "data" 数组，只提取 id 与 title。
bool ParseNovalpieChapters(const std::string& json, std::vector<Item>& out) {
    JsonScanner sc(json);
    bool has_data = false;
    return sc.EachField([&](const std::string& key) {
        if (key != "data")
            return sc.SkipValue();
        has_data = true;
        return sc.EachElement([&] {
            sc.SkipWs();
            if (sc.p >= sc.end || *sc.p != '{')
                return sc.SkipValue();
            std::string id, title;
            if (!sc.EachField([&](const std::string& field) {
                    if (field == "id") {
                        std::string raw;
                        if (!sc.ReadScalar(raw))
                            return false;
                        if (IsValidNumericId(raw))
                            id = std::move(raw);
                        return true;
                    }
                    return field == "title" ? sc.ReadStringOrSkip(title) : sc.SkipValue();
                }))
                return false;
            if (!id.empty())
                out.push_back({std::move(id), std::move(title), false});
            return true;
        });
    }) && has_data;
}
} // namespace

void NovalpieService::AppendPortalConfig(cJSON* visible) const {
    Set(visible, "hcaptcha_sitekey", kHcaptchaSitekey);
    cJSON_AddBoolToObject(visible, "allow_session_import", true);
    Set(visible, "session_import_hint", LangString_NOVALPIE_SESSION_IMPORT_HINT);
}
bool NovalpieService::Login(const std::string& username, const std::string& password, const std::string& captcha) {
    if (username.empty() || password.empty()) {
        error = LangString_WEB_NOVEL_CREDENTIALS_REQUIRED;
        return false;
    }
    if (captcha.empty()) {
        error = LangString_NOVALPIE_CAPTCHA_REQUIRED;
        return false;
    }
    if (!Ready())
        return false;
    auto body = Object();
    Set(body.get(), "username", username);
    Set(body.get(), "password", password);
    // 官网的 hCaptcha、reCAPTCHA 和 Turnstile 都提交到同一字段。
    Set(body.get(), "turnstile_token", captcha);
    auto dialer = MakeDialer();
    auto response = proxy_transport::Request(*dialer, "POST", std::string(kApi) + "/sessions", Encode(body.get()),
                                             {{"Content-Type", "application/json"}});
    if (cancelled && cancelled()) {
        error = LangString_WEB_NOVEL_CANCELLED;
        return false;
    }
    auto reply = Parse(response.body);
    if (response.error_code || response.status != 200 || !cJSON_IsTrue(Field(reply.get(), "success"))) {
        error = response.error_code ? ApiError(response) : Text(reply.get(), "message");
        if (error.empty())
            error = response.status == 403 && !reply ? LangString_NOVALPIE_ROUTE_BLOCKED
                                                     : Format(LangString_WEB_NOVEL_LOGIN_FAILED_FMT, response.status);
        return false;
    }
    return SaveSession(Text(reply.get(), "token"), Text(Field(reply.get(), "user"), "username"));
}
bool NovalpieService::ImportSession(const std::string& token) {
    if (!IsValidToken(token)) {
        error = LangString_WEB_NOVEL_LOGIN_RESPONSE_INVALID;
        return false;
    }
    if (!Ready())
        return false;
    auto dialer = MakeDialer();
    auto response = proxy_transport::Request(*dialer, "GET", std::string(kApi) + "/users/me", {},
                                             {{"Authorization", "Bearer " + token}});
    if (cancelled && cancelled()) {
        error = LangString_WEB_NOVEL_CANCELLED;
        return false;
    }
    auto user = Parse(response.body);
    auto name = Text(user.get(), "username");
    if (response.error_code || response.status != 200 || name.empty()) {
        error = response.error_code || response.status != 200 ? ApiError(response)
                                                              : LangString_WEB_NOVEL_LOGIN_RESPONSE_INVALID;
        return false;
    }
    return SaveSession(token, name);
}
bool NovalpieService::LoginForm(const cJSON* input) {
    const auto token = Text(input, "token");
    if (!token.empty())
        return ImportSession(token);
    return Login(Text(input, "username"), Text(input, "password"), Text(input, "captcha"));
}
bool NovalpieService::Logout() {
    reader_session = {};
    if (!Text(config.get(), "token").empty())
        Api("DELETE", "/sessions", {}, false);
    return Service::Logout();
}
bool NovalpieService::TestProxy(const cJSON* input) {
    auto dialer = MakeTrialDialer(input);
    if (!dialer)
        return false;
    auto response = Request(*dialer, "GET", std::string(kApi) + "/sessions/current");
    if (cancelled && cancelled()) {
        error = LangString_WEB_NOVEL_CANCELLED;
        return false;
    }
    if (response.error_code || response.status != 200) {
        error = !response.error_code && response.status == 403 ? LangString_NOVALPIE_ROUTE_BLOCKED
                                                               : ApiError(response);
        return false;
    }
    auto result = Parse(response.body);
    if (!cJSON_IsTrue(Field(result.get(), "success"))) {
        error = LangString_WEB_NOVEL_HTTP_PROTOCOL_ERROR;
        return false;
    }
    return true;
}
proxy_transport::Response NovalpieService::Api(const std::string& method, const std::string& path,
                                               const std::string& body, bool wait_for_network) {
    proxy_transport::Response result;
    result.error_code = NetworkStatus(wait_for_network);
    if (result.error_code)
        return result;
    auto dialer = MakeDialer();
    auto token = Text(config.get(), "token");
    const bool can_retry = method == "GET" || path == "/reader/progress";
    const int attempts = can_retry ? 3 : 1;
    proxy_transport::Response response;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        std::vector<std::pair<std::string, std::string>> headers;
        if (!token.empty())
            headers.emplace_back("Authorization", "Bearer " + token);
        if (!body.empty())
            headers.emplace_back("Content-Type", "application/json");
        if (path == "/reader/session-key") {
            uint8_t random[4];
            if (psa_crypto_init() != PSA_SUCCESS || psa_generate_random(random, sizeof(random)) != PSA_SUCCESS) {
                result.error_code = -EIO;
                return result;
            }
            char nonce[9];
            std::snprintf(nonce, sizeof(nonce), "%02x%02x%02x%02x", unsigned(random[0]), unsigned(random[1]),
                          unsigned(random[2]), unsigned(random[3]));
            auto timestamp = std::to_string(std::time(nullptr));
            auto signature = SignNovalpieSession(timestamp, nonce);
            if (signature.empty()) {
                result.error_code = -EIO;
                return result;
            }
            headers.emplace_back("User-Agent", kNovalpieUserAgent);
            headers.emplace_back("X-Client-Signature", std::move(signature));
            headers.emplace_back("X-Client-Timestamp", std::move(timestamp));
            headers.emplace_back("X-Client-Nonce", nonce);
        }
        response = Request(*dialer, method, std::string(kApi) + path, body, headers);
        if (cancelled && cancelled()) {
            response.error_code = -ECANCELED;
            return response;
        }
        const bool transient = response.error_code == 0 &&
                               (response.status == 429 || response.status == 502 || response.status == 503 ||
                                response.status == 504);
        if (!transient || attempt + 1 >= attempts) {
#ifdef ESP_PLATFORM
            if (response.error_code != 0 || response.status >= 400)
                ESP_LOGW("Novalpie", "%s %s -> status=%d err=%d body=%.120s", method.c_str(), path.c_str(),
                         response.status, response.error_code, response.body.c_str());
#endif
            return response;
        }
#ifdef ESP_PLATFORM
        ESP_LOGW("Novalpie", "%s %s -> %d, retrying (%d/%d)", method.c_str(), path.c_str(), response.status,
                 attempt + 1, attempts - 1);
        vTaskDelay(pdMS_TO_TICKS(400 * (attempt + 1)));
#endif
        if (cancelled && cancelled()) {
            response.error_code = -ECANCELED;
            return response;
        }
    }
    return response;
}
bool NovalpieService::SaveSession(const std::string& token, const std::string& name) {
    if (!IsValidToken(token) || name.empty()) {
        error = LangString_WEB_NOVEL_LOGIN_RESPONSE_INVALID;
        return false;
    }
    if (cancelled && cancelled()) {
        error = LangString_WEB_NOVEL_CANCELLED;
        return false;
    }
    const bool ok = UpdateConfig([&](cJSON* cfg) {
        Set(cfg, "token", token);
        Set(cfg, "username", name);
    });
    if (ok)
        reader_session = {};
    return ok;
}
CatalogPage NovalpieService::Bookshelf(const std::string* folder, int page, int page_size, FetchPolicy policy) {
    CatalogPage result;
    if (folder && page_size <= 0)
        return result;
    auto data = Fetch("/v2/users/me/bookshelf", "bookshelf", policy);
    result.error = std::move(data.error);
    const auto* shelf = Field(Field(data.json.get(), "data"), "bookshelf");
    if (!cJSON_IsArray(shelf)) {
        if (data.json)
            result.error = LangString_WEB_NOVEL_FAVORITES_INVALID;
        return result;
    }
    if (!folder)
        result.items.push_back({"0", LangString_NOVALPIE_UNGROUPED, false});
    int matched = 0;
    const cJSON* row;
    cJSON_ArrayForEach(row, shelf) {
        const auto type = Text(row, "type");
        if (!folder && type == "group") {
            const auto* group = Field(Field(row, "favorite_group"), "group");
            auto id = Id(group, "id");
            if (!id.empty() && id != "0")
                result.items.push_back({std::move(id), Text(group, "name"), false});
        } else if (folder && type == "favorite_novel") {
            const auto* favorite = Field(row, "favorite_novel");
            auto group = Id(favorite, "group_id");
            if ((group.empty() ? "0" : group) != *folder)
                continue;
            const auto* novel = Field(favorite, "novel");
            auto id = Id(novel, "id");
            if (!id.empty() && matched++ / page_size == page) {
                const auto* status = Field(favorite, "reading_status");
                result.items.push_back({std::move(id), Text(novel, "title"), false,
                                        Id(Field(status, "last_chapter"), "id")});
            }
        }
    }
    if (folder) {
        result.pages = std::max(1, (matched + page_size - 1) / page_size);
        result.next = page + 1 < result.pages;
    }
    return result;
}
CatalogPage NovalpieService::LoadFolders() {
    if (Username().empty())
        return {};
    return Bookshelf(nullptr, 0, 0, FetchPolicy::Refresh);
}
CatalogPage NovalpieService::LoadNovels(const std::string& folder, int page, int page_size, bool force_refresh) {
    return Bookshelf(&folder, page, page_size, force_refresh ? FetchPolicy::Refresh : FetchPolicy::PreferCache);
}
Directory NovalpieService::LoadDirectory(const Item& book, FetchPolicy policy) {
    const auto path = "/novels/" + Quote(book.id);
    auto detail = Fetch(path + "/detail", book.id, FetchPolicy::PreferCache);
    Directory result;
    result.title = Text(detail.json.get(), "title");
    auto chapters = FetchRaw(path + "/chapters", book.id + "/toc", policy, [&](const std::string& raw) {
        result.items.clear();
        return ParseNovalpieChapters(raw, result.items);
    });
    result.error = std::move(chapters.error);
    if (!chapters.ok) {
        if (result.error.empty())
            result.error = LangString_WEB_NOVEL_TOC_INVALID;
        return result;
    }
    // 网页从收藏夹打开时用书架条目的 reading_status；实时进度有可读章节时优先。
    result.remote = ResumeChapter(result.items, book.resume_chapter, Id(detail.json.get(), "lastChapterId"));
    result.remote_fresh = false;
    if (policy == FetchPolicy::Refresh && !Username().empty()) {
        const auto response = Api("GET", "/reader/progress?novel_id=" + Quote(book.id), {}, false);
        if (!response.error_code && response.status == 200) {
            auto progress = Parse(response.body);
            if (progress) {
                const auto* data = Field(progress.get(), "data");
                result.remote = ResumeChapter(result.items, Id(data ? data : progress.get(), "last_chapter_id"), {});
                result.remote_fresh = true;
            }
        }
    }
    return result;
}
PushStatus NovalpieService::PushRemoteProgress(const Item& novel, const std::string& chapter_id, bool wait_for_network) {
    if (!IsValidNumericId(novel.id) || !IsValidNumericId(chapter_id)) {
        error = LangString_WEB_NOVEL_HTTP_INVALID_REQUEST;
        return PushStatus::Failed;
    }
    auto body = Object();
    cJSON_AddRawToObject(body.get(), "novel_id", novel.id.c_str());
    cJSON_AddRawToObject(body.get(), "chapter_id", chapter_id.c_str());
    auto response = Api("POST", "/reader/progress", Encode(body.get()), wait_for_network);
    if (response.error_code == -ENETDOWN)
        return PushStatus::Offline;
    if (response.error_code != 0 || response.status < 200 || response.status >= 300) {
        error = ApiError(response);
        return PushStatus::Failed;
    }
    auto reply = Parse(response.body);
    if (cJSON_IsFalse(Field(reply.get(), "success"))) {
        error = LangString_WEB_NOVEL_HTTP_PROTOCOL_ERROR;
        return PushStatus::Failed;
    }
    return PushStatus::Ok;
}
bool NovalpieService::OpenReaderSession() {
    const auto started = std::chrono::steady_clock::now();
    auto session = Api("GET", "/reader/session-key");
    if (session.error_code || session.status != 200) {
        error = !session.error_code && session.status == 403 ? LangString_NOVALPIE_READER_SESSION_DENIED
                                                             : ApiError(session);
        return false;
    }
    auto reply = Parse(session.body);
    auto id = Text(reply.get(), "session_id");
    auto key = Text(reply.get(), "session_key");
    if (id.empty() || key.empty()) {
        error = LangString_WEB_NOVEL_HTTP_PROTOCOL_ERROR;
        return false;
    }
    const auto* ttl = Field(reply.get(), "ttl");
    const auto seconds = cJSON_IsNumber(ttl) ? std::max(0, ttl->valueint) : 0;
    reader_session = {std::move(id), std::move(key), started + std::chrono::seconds(seconds)};
    return true;
}
std::string NovalpieService::ChapterContent(const Item& chapter) {
    error.clear();
    const bool reuse = std::chrono::steady_clock::now() < reader_session.expires;
    if (!reuse && !OpenReaderSession())
        return {};

    auto request = [&] {
        return Api("GET", "/chapters/" + Quote(chapter.id) + "/content?session=" +
                              Quote(reader_session.id) + "&replace_mode=india&show_images=1");
    };
    auto expired = [](const proxy_transport::Response& response) {
        return !response.error_code && response.status == 401 &&
               Text(Parse(response.body).get(), "message") == "会话已过期或无效，请重新获取密钥";
    };
    auto response = request();
    // 正文 API 的 401 也可能是账号过期。只有阅读会话失效才重新申请密钥。
    if (reuse && expired(response)) {
        reader_session = {};
        if (!OpenReaderSession())
            return {};
        response = request();
    }
    if (response.error_code || response.status != 200) {
        if (expired(response)) {
            reader_session = {};
            error = LangString_NOVALPIE_READER_SESSION_DENIED;
        } else {
            error = ApiError(response);
        }
        return {};
    }
    auto json = Parse(response.body);
    const auto* data = Field(json.get(), "data");
    auto html = DecodeNovalpieChapter(data ? data : json.get(), reader_session.key);
    if (html.empty())
        error = LangString_WEB_NOVEL_HTTP_PROTOCOL_ERROR;
    return html;
}
bool NovalpieService::PrepareChapter(const Item& novel, const Item& chapter, const std::string&,
                                     std::string& cache_root, std::string& epub_filename,
                                     std::string&) const {
    cache_root = Root() + "/chapters/" + HashKey(Username() + "/" + novel.id + "/" + chapter.id);
    epub_filename = "default.epub";
    return true;
}
namespace {
std::string ReadHtmlAttr(std::string_view tag, std::string_view attr) {
    for (size_t i = 0; i + attr.size() + 1 < tag.size(); ++i) {
        if (i > 0 && (std::isalnum(static_cast<unsigned char>(tag[i - 1])) || tag[i - 1] == '_' ||
                      tag[i - 1] == '-' || tag[i - 1] == ':'))
            continue;
        size_t j = 0;
        while (j < attr.size() &&
               std::tolower(static_cast<unsigned char>(tag[i + j])) == static_cast<unsigned char>(attr[j]))
            ++j;
        if (j != attr.size())
            continue;
        size_t p = i + attr.size();
        while (p < tag.size() && std::isspace(static_cast<unsigned char>(tag[p])))
            ++p;
        if (p >= tag.size() || tag[p] != '=')
            continue;
        ++p;
        while (p < tag.size() && std::isspace(static_cast<unsigned char>(tag[p])))
            ++p;
        if (p >= tag.size())
            return {};
        char quote = (tag[p] == '"' || tag[p] == '\'') ? tag[p++] : 0;
        size_t start = p;
        while (p < tag.size() &&
               (quote ? tag[p] != quote : (!std::isspace(static_cast<unsigned char>(tag[p])) && tag[p] != '/')))
            ++p;
        return std::string(tag.substr(start, p - start));
    }
    return {};
}
bool IsHtmlBlockTag(std::string_view name) {
    return name == "p" || name == "div" || name == "br" || name == "li" || name == "tr" || name == "section" ||
           name == "article" || name == "blockquote" ||
           (name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6');
}
} // namespace

bool NovalpieService::WriteChapterBody(const Item&, const Item& chapter, const std::string&,
                                       const ChapterWriter& writer, std::vector<std::string>&) {
    auto html = ChapterContent(chapter);
    if (html.empty()) {
        if (writer.error)
            *writer.error = error;
        return false;
    }
    std::string paragraph;
    bool last_space = true, in_head = false, in_script = false, in_style = false;
    auto emit = [&] {
        while (!paragraph.empty() && paragraph.back() == ' ')
            paragraph.pop_back();
        if (paragraph.empty()) {
            last_space = true;
            return true;
        }
        bool ok = !writer.cancelled() && writer.append_xml("<p>") && writer.append_xml(EscapeXml(paragraph)) &&
                  writer.append_xml("</p>");
        paragraph.clear();
        last_space = true;
        return ok;
    };
    auto push_text = [&](std::string_view text) {
        for (char c : text) {
            if (c == '\r')
                continue;
            if (c == '\n') {
                if (!emit())
                    return false;
                continue;
            }
            if (c == '\t')
                c = ' ';
            if (c == ' ' && last_space)
                continue;
            paragraph.push_back(c);
            last_space = (c == ' ');
        }
        return true;
    };
    for (size_t i = 0; i < html.size();) {
        if (writer.cancelled())
            return false;
        if (html[i] == '<') {
            if (html.compare(i, 4, "<!--") == 0) {
                size_t end = html.find("-->", i + 4);
                i = end == std::string::npos ? html.size() : end + 3;
                continue;
            }
            size_t j = i + 1;
            char quote = 0;
            while (j < html.size() && (quote || html[j] != '>')) {
                if (quote && html[j] == quote)
                    quote = 0;
                else if (!quote && (html[j] == '"' || html[j] == '\''))
                    quote = html[j];
                ++j;
            }
            if (j >= html.size())
                return false;
            std::string_view raw(html.data() + i + 1, j - i - 1);
            i = j + 1;
            bool closing = !raw.empty() && raw.front() == '/';
            if (closing)
                raw.remove_prefix(1);
            while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front())))
                raw.remove_prefix(1);
            size_t n = 0;
            while (n < raw.size() && (std::isalnum(static_cast<unsigned char>(raw[n])) || raw[n] == ':' ||
                                      raw[n] == '-' || raw[n] == '_'))
                ++n;
            std::string name(raw.substr(0, n));
            for (char& c : name)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (size_t colon = name.find(':'); colon != std::string::npos)
                name.erase(0, colon + 1);
            size_t tail = raw.find_last_not_of(" \t\r\n");
            bool self_closing = tail != std::string_view::npos && raw[tail] == '/';
            if (name == "head") {
                in_head = !closing && !self_closing;
            } else if (name == "script") {
                in_script = !closing && !self_closing;
            } else if (name == "style") {
                in_style = !closing && !self_closing;
            } else if (!in_head && !in_script && !in_style) {
                if (!closing && (name == "img" || name == "image")) {
                    if (!emit())
                        return false;
                    std::string src = ReadHtmlAttr(raw, "src");
                    if (src.empty())
                        src = ReadHtmlAttr(raw, "xlink:href");
                    if (src.empty())
                        src = ReadHtmlAttr(raw, "href");
                    src = DecodeHtmlEntities(src);
                    if (src.rfind("//", 0) == 0 && !writer.embed_image("https:" + src))
                        return false;
                    else if (src.rfind("https://", 0) == 0 && !writer.embed_image(src))
                        return false;
                } else if (IsHtmlBlockTag(name)) {
                    if (!emit())
                        return false;
                }
            }
            continue;
        }
        size_t next = html.find('<', i);
        if (next == std::string::npos)
            next = html.size();
        if (!in_head && !in_script && !in_style && !push_text(DecodeHtmlEntities(html.substr(i, next - i))))
            return false;
        i = next;
    }
    return emit();
}
std::string NovalpieService::ImageUrl(const std::string& url) const {
    // 阅读页把这些旧地址映射到同一图片 CDN。
    for (const std::string_view origin : {
             "https://photo.1695ffc38d5faf9827f7fbd055757d56.r2.cloudflarestorage.com/",
             "https://novelkit.top/images/", "https://jpg.freenovel.sbs/"}) {
        if (url.compare(0, origin.size(), origin) == 0) {
            auto file = url.substr(origin.size());
            return "https://images.novelpia.com/imagebox/" + file.substr(0, 2) + "/" + file;
        }
    }
    return url;
}
std::string NovalpieService::NovelAuthors(const Item& novel) {
    auto detail = ReadSnapshot(novel.id);
    return Text(detail.get(), "authorName");
}

namespace {
std::vector<uint8_t> Base64Decode(const std::string& text) {
    std::vector<uint8_t> bytes(text.size() / 4 * 3 + 3);
    size_t size = 0;
    if (mbedtls_base64_decode(bytes.data(), bytes.size(), &size,
                              reinterpret_cast<const uint8_t*>(text.data()), text.size()) != 0)
        return {};
    bytes.resize(size);
    return bytes;
}
std::string PsaHexDigest(psa_algorithm_t algorithm, const std::string& input) {
    uint8_t digest[32];
    size_t size = 0;
    if (psa_hash_compute(algorithm, reinterpret_cast<const uint8_t*>(input.data()), input.size(),
                         digest, sizeof(digest), &size) != PSA_SUCCESS)
        return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        result += hex[digest[i] >> 4];
        result += hex[digest[i] & 15];
    }
    return result;
}
} // namespace

std::string SignNovalpieSession(const std::string& timestamp, const std::string& nonce) {
    constexpr char seed[] = "X9f2m8Q5zL1p4R7t0Y3u6W2s5V8x1B4n7M0k3J6h9G2d5F8c1A4b7E0r3T6y9U2i";
    constexpr char alphabet[] = "M9N8B7V6C5X4Z3L2K1J0HGFDSAPOIUYTREWQmnbvcxzlkjhgfdsaqwertyuiop+/";
    constexpr char standard[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint64_t seconds = 0;
    const auto end = timestamp.data() + timestamp.size();
    const auto parsed = std::from_chars(timestamp.data(), end, seconds);
    if (parsed.ec != std::errc{} || parsed.ptr != end || psa_crypto_init() != PSA_SUCCESS)
        return {};
    const uint32_t value = static_cast<uint32_t>(seconds);
    char rotated[8];
    const auto hex = std::to_chars(rotated, rotated + sizeof(rotated), (value << 3) | (value >> 29), 16);

    const auto fingerprint = PsaHexDigest(PSA_ALG_MD5, std::string(kNovalpieUserAgent) + timestamp + nonce);
    const auto message = PsaHexDigest(PSA_ALG_SHA_256, fingerprint + seed + std::string(rotated, hex.ptr));
    const auto key = PsaHexDigest(PSA_ALG_MD5, seed);
    if (fingerprint.empty() || message.empty() || key.empty())
        return {};

    const auto* sha1 = mbedtls_md_info_from_type(MBEDTLS_MD_SHA1);
    uint8_t mac[20];
    if (!sha1 ||
        mbedtls_md_hmac(sha1, reinterpret_cast<const uint8_t*>(key.data()), key.size(),
                        reinterpret_cast<const uint8_t*>(message.data()), message.size(), mac) != 0)
        return {};

    uint8_t encoded[29];
    size_t length = 0;
    if (mbedtls_base64_encode(encoded, sizeof(encoded), &length, mac, sizeof(mac)) != 0)
        return {};
    std::string result(reinterpret_cast<const char*>(encoded), length);
    for (char& c : result)
        if (const char* match = std::char_traits<char>::find(standard, 64, c))
            c = alphabet[match - standard];
    return result;
}

std::string DecodeNovalpieChapter(const cJSON* chapter, const std::string& session_key) {
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(chapter, "encrypted")))
        return Text(chapter, "content");
    auto session = Base64Decode(session_key);
    auto iv = Base64Decode(Text(chapter, "iv"));
    auto tag = Base64Decode(Text(chapter, "tag"));
    auto body = Base64Decode(Text(chapter, "content"));
    if (session.size() != 32 || iv.size() != 12 || tag.size() != 16 || body.empty() ||
        psa_crypto_init() != PSA_SUCCESS)
        return {};

    uint8_t key[32];
    size_t size = 0;
    if (psa_hash_compute(PSA_ALG_SHA_256, session.data(), session.size(), key, sizeof(key), &size) != PSA_SUCCESS)
        return {};
    auto attributes = psa_key_attributes_init();
    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attributes, PSA_ALG_GCM);
    mbedtls_svc_key_id_t handle{};
    if (psa_import_key(&attributes, key, size, &handle) != PSA_SUCCESS)
        return {};

    std::string plain(body.size(), '\0');
    body.insert(body.end(), tag.begin(), tag.end());
    const auto status = psa_aead_decrypt(handle, PSA_ALG_GCM, iv.data(), iv.size(), nullptr, 0,
                                         body.data(), body.size(), reinterpret_cast<uint8_t*>(plain.data()),
                                         plain.size(), &size);
    psa_destroy_key(handle);
    if (status != PSA_SUCCESS)
        return {};
    plain.resize(size);
    return plain;
}
} // namespace web_novel
