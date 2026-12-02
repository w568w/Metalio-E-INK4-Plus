#include "novalpie_site.h"
#include "novalpie_chapter.h"
#include "assets/lang_web_novel.h"
#include "business/reader/html_content.h"
#include "sd_file.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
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
// 避免 cJSON 为上千章节的短键名（<=16B）在内部 SRAM 中分配数万个小块导致 OOM 重启。
struct JsonScanner {
    const char* p;
    const char* end;

    void SkipWs() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
            ++p;
    }
    bool Consume(char ch) {
        SkipWs();
        if (p < end && *p == ch) {
            ++p;
            return true;
        }
        return false;
    }
    static bool Hex4(const char* s, uint32_t& out) {
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s[i];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') out |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') out |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }
    static void AppendUtf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    bool ReadString(std::string* out) {
        if (!Consume('"'))
            return false;
        if (out)
            out->clear();
        while (p < end) {
            const char c = *p++;
            if (c == '"')
                return true;
            if (c != '\\') {
                if (out)
                    out->push_back(c);
                continue;
            }
            if (p >= end)
                return false;
            const char esc = *p++;
            if (!out) {
                if (esc == 'u') {
                    if (end - p < 4)
                        return false;
                    p += 4;
                }
                continue;
            }
            switch (esc) {
            case '"': case '\\': case '/': out->push_back(esc); break;
            case 'b': out->push_back('\b'); break;
            case 'f': out->push_back('\f'); break;
            case 'n': out->push_back('\n'); break;
            case 'r': out->push_back('\r'); break;
            case 't': out->push_back('\t'); break;
            case 'u': {
                uint32_t cp = 0;
                if (end - p < 4 || !Hex4(p, cp))
                    return false;
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                    uint32_t low = 0;
                    if (Hex4(p + 2, low) && low >= 0xDC00 && low <= 0xDFFF) {
                        p += 6;
                        cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                    }
                }
                AppendUtf8(*out, cp);
                break;
            }
            default:
                return false;
            }
        }
        return false;
    }
    bool SkipValue() {
        SkipWs();
        if (p >= end)
            return false;
        if (*p == '"')
            return ReadString(nullptr);
        if (*p == '{' || *p == '[') {
            int depth = 0;
            while (p < end) {
                const char c = *p;
                if (c == '"') {
                    if (!ReadString(nullptr))
                        return false;
                    continue;
                }
                if (c == '{' || c == '[')
                    ++depth;
                else if (c == '}' || c == ']') {
                    if (--depth == 0) {
                        ++p;
                        return true;
                    }
                }
                ++p;
            }
            return false;
        }
        const char* start = p;
        while (p < end && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
            ++p;
        return p > start;
    }
    bool ReadNumericId(std::string& out) {
        SkipWs();
        if (p >= end)
            return false;
        if (*p == '"') {
            std::string raw;
            if (!ReadString(&raw))
                return false;
            if (IsValidNumericId(raw))
                out = std::move(raw);
            return true;
        }
        const char* start = p;
        while (p < end && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
            ++p;
        if (p == start)
            return false;
        std::string raw(start, static_cast<size_t>(p - start));
        if (IsValidNumericId(raw))
            out = std::move(raw);
        return true;
    }
};

bool ParseNovalpieChapters(const std::string& json, std::vector<Item>& out) {
    JsonScanner sc{json.data(), json.data() + json.size()};
    if (!sc.Consume('{'))
        return false;
    std::string key;
    if (sc.Consume('}'))
        return false;
    for (;;) {
        if (!sc.ReadString(&key) || !sc.Consume(':'))
            return false;
        if (key == "data") {
            if (!sc.Consume('['))
                return false;
            if (sc.Consume(']'))
                return true;
            for (;;) {
                sc.SkipWs();
                if (sc.p < sc.end && *sc.p == '{') {
                    ++sc.p;
                    std::string id, title;
                    if (!sc.Consume('}')) {
                        for (;;) {
                            if (!sc.ReadString(&key) || !sc.Consume(':'))
                                return false;
                            if (key == "id") {
                                if (!sc.ReadNumericId(id))
                                    return false;
                            } else if (key == "title") {
                                sc.SkipWs();
                                if (sc.p < sc.end && *sc.p == '"') {
                                    if (!sc.ReadString(&title))
                                        return false;
                                } else if (!sc.SkipValue()) {
                                    return false;
                                }
                            } else if (!sc.SkipValue()) {
                                return false;
                            }
                            if (sc.Consume('}'))
                                break;
                            if (!sc.Consume(','))
                                return false;
                        }
                    }
                    if (!id.empty())
                        out.push_back({std::move(id), std::move(title), false});
                } else if (!sc.SkipValue()) {
                    return false;
                }
                if (sc.Consume(']'))
                    return true;
                if (!sc.Consume(','))
                    return false;
            }
        }
        if (!sc.SkipValue())
            return false;
        if (sc.Consume('}'))
            return false;
        if (!sc.Consume(','))
            return false;
    }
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
    if (cancelled && cancelled())
        return false;
    const bool ok = UpdateConfig([&](cJSON* cfg) {
        Set(cfg, "token", token);
        Set(cfg, "username", name);
    });
    if (ok)
        reader_session = {};
    return ok;
}
CatalogPage NovalpieService::Bookshelf(const std::string* folder, int page, int page_size, FetchPolicy policy) {
    auto data = Fetch("/v2/users/me/bookshelf", "bookshelf", policy);
    CatalogPage result;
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
std::string NovalpieService::ProgressPath(const Item& novel) const {
    return AccountRoot() + "/progress/" + sd_file::Key(novel.id) + ".json";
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
    cache_root = Root() + "/chapters/" + sd_file::Key(Username() + "/" + novel.id + "/" + chapter.id);
    epub_filename = "default.epub";
    return true;
}
bool NovalpieService::WriteChapterBody(const Item&, const Item& chapter, const std::string&,
                                       const ChapterWriter& writer, std::vector<std::string>&) {
    auto html = ChapterContent(chapter);
    if (html.empty()) {
        if (writer.error)
            *writer.error = error;
        return false;
    }
    HtmlBlockParser parser("", [&](ContentBlock&& block) {
        if (writer.cancelled())
            return false;
        if (block.kind == ContentKind::kImage)
            return writer.embed_image(block.image_href);
        return (block.continuation || writer.append_xml("<p>")) && writer.append_xml(EscapeXml(block.text)) &&
               (block.continues || writer.append_xml("</p>"));
    });
    parser.SetWebFragment();
    return parser.Feed(reinterpret_cast<const uint8_t*>(html.data()), html.size()) && parser.Finish();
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
} // namespace web_novel
