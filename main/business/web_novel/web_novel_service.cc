#include "web_novel_service.h"
#include "assets/lang_web_novel.h"
#include "assets/lang_screen.h"
#include "infra/storage/file_write.h"
#include "infra/storage/sd_file_commit.h"
#include "infra/storage/sd_paths.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <dirent.h>
#include <mbedtls/md.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <zlib.h>
#ifdef ESP_PLATFORM
#include <esp_log.h>
#endif

namespace web_novel {
namespace {
constexpr const char* kProxyKeys[] = {"server", "port", "sni", "proxy_password", "proxy_enabled", "skip_cert_verify"};
constexpr int kMaxImageRedirects = 3;

void CopyProxyFields(const cJSON* source, cJSON* target, bool include_password) {
    if (!cJSON_IsObject(source) || !cJSON_IsObject(target))
        return;
    for (const char* key : kProxyKeys) {
        if (!include_password && std::string(key) == "proxy_password")
            continue;
        if (const auto* value = cJSON_GetObjectItemCaseSensitive(source, key)) {
            cJSON_DeleteItemFromObjectCaseSensitive(target, key);
            cJSON_AddItemToObject(target, key, cJSON_Duplicate(value, true));
        }
    }
}

bool Hex4(const char* s, uint32_t& out) {
    out = 0;
    for (int i = 0; i < 4; ++i) {
        const char c = s[i];
        out <<= 4;
        if (c >= '0' && c <= '9')
            out |= static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f')
            out |= static_cast<uint32_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            out |= static_cast<uint32_t>(c - 'A' + 10);
        else
            return false;
    }
    return true;
}
void AppendUtf8(std::string& out, uint32_t cp) {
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
bool IsTokenEnd(char c) {
    return c == ',' || c == '}' || c == ']' || c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

class Zip {
public:
    explicit Zip(const std::string& path) : file_(std::fopen(path.c_str(), "wb")) {}
    ~Zip() {
        if (file_)
            std::fclose(file_);
    }
    bool Add(const std::string& name, const std::string& data) {
        if (!file_)
            return false;
        const long offset = std::ftell(file_);
        if (offset < 0)
            return false;
        Entry entry{name, uint32_t(crc32(0, reinterpret_cast<const Bytef*>(data.data()), data.size())),
                    uint32_t(data.size()), uint32_t(offset)};
        // clang-format off
        U32(0x04034b50); U16(20); U16(0x800); U16(0); U16(0); U16(33);
        U32(entry.crc); U32(entry.size); U32(entry.size); U16(entry.name.size()); U16(0);
        // clang-format on
        Bytes(entry.name);
        Bytes(data);
        if (std::ferror(file_))
            return false;
        entries_.push_back(std::move(entry));
        return true;
    }
    bool Finish() {
        if (!file_)
            return false;
        const long start = std::ftell(file_);
        if (start < 0)
            return false;
        for (const auto& entry : entries_) {
            // clang-format off
            U32(0x02014b50); U16(20); U16(20); U16(0x800); U16(0); U16(0); U16(33);
            U32(entry.crc); U32(entry.size); U32(entry.size); U16(entry.name.size());
            U16(0); U16(0); U16(0); U16(0); U32(0); U32(entry.offset);
            // clang-format on
            Bytes(entry.name);
        }
        const long end = std::ftell(file_);
        if (end < start)
            return false;
        U32(0x06054b50);
        U16(0);
        U16(0);
        U16(entries_.size());
        U16(entries_.size());
        U32(end - start);
        U32(start);
        U16(0);
        bool ok = !std::ferror(file_) && std::fflush(file_) == 0 && fsync(fileno(file_)) == 0;
        if (std::fclose(file_) != 0)
            ok = false;
        file_ = nullptr;
        return ok;
    }

private:
    struct Entry {
        std::string name;
        uint32_t crc, size, offset;
    };
    void U16(uint16_t n) {
        std::fputc(n & 255, file_);
        std::fputc(n >> 8, file_);
    }
    void U32(uint32_t n) {
        U16(n & 65535);
        U16(n >> 16);
    }
    void Bytes(const std::string& value) { std::fwrite(value.data(), 1, value.size(), file_); }
    FILE* file_;
    std::vector<Entry> entries_;
};

proxy_transport::Response FetchImage(Service& service, proxy_transport::Dialer& dialer, const std::string& url) {
    auto image = service.Get(dialer, url);
    // CDN 跳转只跟随 HTTP(S)，不附带站点的认证信息。
    for (int redirects = 0;
         redirects < kMaxImageRedirects && !(service.cancelled && service.cancelled()) &&
         image.status >= 300 && image.status < 400;
         ++redirects) {
        auto location = image.Header("location");
        if (location.rfind("https://", 0) != 0 && location.rfind("http://", 0) != 0)
            break;
        image = service.Get(dialer, location);
    }
    return image;
}

struct DirCloser {
    void operator()(DIR* d) const { closedir(d); }
};
struct FileCloser {
    void operator()(FILE* f) const { std::fclose(f); }
};

template <typename Visitor>
void CacheEntries(const std::string& path, CacheUsage& usage, Visitor visit) {
    std::unique_ptr<DIR, DirCloser> directory(opendir(path.c_str()));
    if (!directory) {
        if (errno != ENOENT)
            usage.ok = false;
        return;
    }
    for (;;) {
        errno = 0;
        auto* entry = readdir(directory.get());
        if (!entry) {
            if (errno)
                usage.ok = false;
            break;
        }
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
            continue;
        const auto child = path + "/" + name;
        struct stat info{};
        if (stat(child.c_str(), &info) != 0)
            usage.ok = false;
        else
            visit(child, info);
    }
}
void CacheFile(const std::string& path, const struct stat& info, bool clear, CacheUsage& usage) {
    if (!S_ISREG(info.st_mode)) {
        usage.ok = false;
        return;
    }
    if (clear) {
        if (std::remove(path.c_str()) == 0 || errno == ENOENT)
            return;
        usage.ok = false;
    }
    usage.bytes += info.st_size;
    ++usage.files;
}
void CacheRemoveEmpty(const std::string& path, CacheUsage& usage) {
    if (rmdir(path.c_str()) != 0 && errno != ENOENT && errno != ENOTEMPTY)
        usage.ok = false;
}
CacheUsage VisitCache(const std::string& root, bool clear) {
    CacheUsage usage;
    CacheEntries(root + "/chapters", usage, [&](const auto& chapter, const auto& info) {
        if (!S_ISDIR(info.st_mode)) {
            CacheFile(chapter, info, clear, usage);
            return;
        }
        CacheEntries(chapter, usage, [&](const auto& path, const auto& info) {
            CacheFile(path, info, clear, usage);
        });
        if (clear)
            CacheRemoveEmpty(chapter, usage);
    });
    CacheEntries(root + "/accounts", usage, [&](const auto& account, const auto& info) {
        if (!S_ISDIR(info.st_mode))
            return;
        const auto snapshots = account + "/snapshots";
        CacheEntries(snapshots, usage, [&](const auto& path, const auto& info) {
            const auto suffix = path.rfind(".json");
            if (suffix != std::string::npos) {
                const auto ending = path.substr(suffix);
                if (ending == ".json" || ending == ".json.tmp" || ending == ".json.backup")
                    CacheFile(path, info, clear, usage);
            }
        });
        if (clear)
            CacheRemoveEmpty(snapshots, usage);
    });
    return usage;
}
} // namespace

void TouchRecent(std::vector<Item>& items, const Item& novel, const Item& chapter, size_t limit) {
    if (novel.id.empty() || limit == 0)
        return;
    Item entry{novel.id, novel.title, false, chapter.id, chapter.title, novel.author};
    auto existing = std::find_if(items.begin(), items.end(), [&](const Item& item) { return item.id == novel.id; });
    if (existing != items.end()) {
        if (entry.title.empty())
            entry.title = existing->title;
        if (entry.resume_chapter.empty())
            entry.resume_chapter = existing->resume_chapter;
        if (entry.resume_title.empty())
            entry.resume_title = existing->resume_title;
        items.erase(existing);
    }
    items.insert(items.begin(), std::move(entry));
    if (items.size() > limit)
        items.resize(limit);
}
std::string ResumeChapter(const std::vector<Item>& chapters, const std::string& local, const std::string& remote) {
    for (const auto& id : {local, remote}) {
        if (id.empty())
            continue;
        for (const auto& chapter : chapters)
            if (!chapter.volume && chapter.id == id)
                return id;
    }
    return {};
}
ProgressResolution ResolveProgress(const ProgressState& local, const std::string& remote, bool remote_fresh,
                                   const std::vector<Item>& chapters) {
    const auto L = ResumeChapter(chapters, local.chapter, {});
    const auto R = ResumeChapter(chapters, remote, {});
    if (!remote_fresh)
        return {ProgressDecision::KeepLocal, !L.empty() ? L : R, local.dirty};
    if (L == R)
        return {ProgressDecision::KeepLocal, L, false};
    if (L.empty())
        return {ProgressDecision::UseRemote, R, false};
    if (R.empty())
        return {local.dirty ? ProgressDecision::PushLocal : ProgressDecision::KeepLocal, L, local.dirty};
    if (!local.dirty)
        return {ProgressDecision::UseRemote, R, false};
    if (R == local.base)
        return {ProgressDecision::PushLocal, L, true};
    return {ProgressDecision::Conflict, L, true};
}
std::string Quote(const std::string& text) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    for (unsigned char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
            c == '_' || c == '.' || c == '~')
            result += c;
        else {
            result += '%';
            result += hex[c >> 4];
            result += hex[c & 15];
        }
    }
    return result;
}
std::string EscapeXml(const std::string& text, bool newlines_to_br) {
    std::string result;
    for (char c : text) {
        switch (c) {
        case '&': result += "&amp;"; break;
        case '<': result += "&lt;"; break;
        case '>': result += "&gt;"; break;
        case '"': result += "&quot;"; break;
        case '\r': break;
        case '\n': result += newlines_to_br ? "<br/>" : " "; break;
        default:
            if (static_cast<unsigned char>(c) >= 32 || c == '\t')
                result += c;
        }
    }
    return result;
}

void JsonScanner::SkipWs() {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
        ++p;
}
bool JsonScanner::Consume(char ch) {
    SkipWs();
    if (p < end && *p == ch) {
        ++p;
        return true;
    }
    return false;
}
bool JsonScanner::ReadString(std::string* out) {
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
        default: return false;
        }
    }
    return false;
}
bool JsonScanner::ReadStringOrSkip(std::string& out) {
    SkipWs();
    if (p < end && *p == '"')
        return ReadString(&out);
    out.clear();
    return SkipValue();
}
bool JsonScanner::ReadScalar(std::string& out) {
    SkipWs();
    if (p >= end)
        return false;
    if (*p == '"')
        return ReadString(&out);
    if (*p == '{' || *p == '[') {
        out.clear();
        return SkipValue();
    }
    const char* start = p;
    while (p < end && !IsTokenEnd(*p))
        ++p;
    if (p == start)
        return false;
    out.assign(start, static_cast<size_t>(p - start));
    return true;
}
bool JsonScanner::SkipValue() {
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
    while (p < end && !IsTokenEnd(*p))
        ++p;
    return p > start;
}

std::string HashKey(const std::string& value) {
    unsigned char digest[32];
    const auto* algorithm = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!algorithm ||
        mbedtls_md(algorithm, reinterpret_cast<const unsigned char*>(value.data()), value.size(), digest)) {
        return {};
    }
    constexpr char hex[] = "0123456789abcdef";
    std::string key(64, '0');
    for (size_t i = 0; i < sizeof(digest); ++i) {
        key[2 * i] = hex[digest[i] >> 4];
        key[2 * i + 1] = hex[digest[i] & 15];
    }
    return key;
}
bool EnsureDir(const std::string& directory) {
    if (directory.empty())
        return false;
    if (SdEnsureDir(directory.c_str()))
        return true;
    for (size_t i = 1; i <= directory.size(); ++i) {
        if (i != directory.size() && directory[i] != '/')
            continue;
        if (!SdEnsureDir(directory.substr(0, i).c_str()))
            return false;
    }
    return true;
}

bool WriteEpub(const std::string& path, const std::string& title, const std::string& author,
               const std::string& xhtml, const std::vector<EpubImage>& images) {
    Zip zip(path);
    if (!zip.Add("mimetype", "application/epub+zip") ||
        !zip.Add("META-INF/container.xml",
                 "<?xml version=\"1.0\"?><container version=\"1.0\" "
                 "xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\"><rootfiles><rootfile "
                 "full-path=\"content.opf\" "
                 "media-type=\"application/oebps-package+xml\"/></rootfiles></container>"))
        return false;
    std::string manifest = "<item id=\"body\" href=\"chapter.xhtml\" media-type=\"application/xhtml+xml\"/>";
    for (size_t i = 0; i < images.size(); ++i) {
        const auto& image = images[i];
        if (!zip.Add(image.name, image.data))
            return false;
        manifest += "<item id=\"img" + std::to_string(i) + "\" href=\"" + image.name + "\" media-type=\"" +
                    image.mime + "\"/>";
    }
    const std::string opf =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><package xmlns=\"http://www.idpf.org/2007/opf\" "
        "version=\"2.0\" unique-identifier=\"id\"><metadata "
        "xmlns:dc=\"http://purl.org/dc/elements/1.1/\"><dc:identifier id=\"id\">" +
        EscapeXml(path, false) + "</dc:identifier><dc:title>" + EscapeXml(title, false) +
        "</dc:title><dc:creator>" + EscapeXml(author, false) +
        "</dc:creator><dc:language>zh</dc:language></metadata><manifest>" + manifest +
        "</manifest><spine><itemref idref=\"body\"/></spine></package>";
    return zip.Add("content.opf", opf) && zip.Add("chapter.xhtml", xhtml) && zip.Finish();
}

Chapter Download(Service& service, const Item& novel, const Item& chapter, const std::string& mode) {
    Chapter result;
    std::string root, epub_name;
    if (!service.PrepareChapter(novel, chapter, mode, root, epub_name, result.error))
        return result;

    result.path = root + "/" + epub_name;
    if (access(result.path.c_str(), R_OK) == 0)
        return result;

    std::string xhtml =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><html xmlns=\"http://www.w3.org/1999/xhtml\"><head><title>" +
        EscapeXml(chapter.title, false) + "</title></head><body><h1>" + EscapeXml(chapter.title, false) + "</h1>";
    std::vector<EpubImage> images;
    auto dialer = service.MakeDialer();
    auto cancelled = [&] {
        if (!service.cancelled || !service.cancelled())
            return false;
        result.error = LangString_WEB_NOVEL_CANCELLED;
        return true;
    };
    auto append = [&](const std::string& text) {
        xhtml += text;
        return true;
    };
    auto embed_image = [&](const std::string& url) {
        auto image = FetchImage(service, *dialer, service.ImageUrl(url));
        auto mime = image.Header("content-type");
        mime = mime.substr(0, mime.find(';'));
        // 部分图床 CDN 的 JPEG/PNG 对象可能以通用二进制类型返回。
        if (mime == "application/octet-stream") {
            if (image.body.rfind("\xff\xd8\xff", 0) == 0)
                mime = "image/jpeg";
            else if (image.body.rfind("\x89PNG\r\n\x1a\n", 0) == 0)
                mime = "image/png";
        }
        if (image.error_code || image.status != 200 || image.body.empty() ||
            (mime != "image/jpeg" && mime != "image/png"))
            return append("<p>" + std::string(LangString_WEB_NOVEL_IMAGE_PLACEHOLDER) + "</p>");

        auto name = "image" + std::to_string(images.size()) + (mime == "image/png" ? ".png" : ".jpg");
        images.push_back({name, std::move(mime), std::move(image.body)});
        return append("<p><img src=\"" + name + "\" alt=\"" + LangString_WEB_NOVEL_IMAGE_ALT + "\"/></p>");
    };

    ChapterWriter writer{append, embed_image, cancelled, &result.error};
    if (!service.WriteChapterBody(novel, chapter, mode, writer, result.available)) {
        if (result.error.empty())
            result.error = service.error.empty() ? LangString_WEB_NOVEL_CHAPTER_TEXT_FAILED : service.error;
        return result;
    }
    if (cancelled())
        return result;
    xhtml += "</body></html>";

    if (!EnsureDir(root)) {
        result.error = LangString_WEB_NOVEL_CHAPTER_DIR_FAILED;
        return result;
    }
    const auto temp = result.path + ".tmp";
    if (!WriteEpub(temp, novel.title + " · " + chapter.title, novel.author, xhtml, images) ||
        SdCommitFile(temp, result.path, true, result.path + ".backup") != SdCommitResult::Ok) {
        std::remove(temp.c_str());
        result.error = LangString_WEB_NOVEL_CHAPTER_SAVE_FAILED;
    }
    return result;
}

std::string Service::Root() const {
    return std::string(SD_APP_ROOT) + "/" + SiteId();
}
std::string Service::SharedProxyPath() {
    return SD_APP_ROOT "/web_novel/proxy.json";
}
std::string Service::HttpError(int code) {
    switch (code) {
    case 0: return {};
    case -EINVAL: return LangString_WEB_NOVEL_HTTP_INVALID_REQUEST;
    case -ENOTSUP: return LangString_WEB_NOVEL_HTTP_UNSUPPORTED_METHOD;
    case -EMSGSIZE: return LangString_WEB_NOVEL_HTTP_RESPONSE_TOO_LARGE;
    case -ENOMEM: return LangString_COMMON_MEMORY_RETRY;
    case -EPROTO: return LangString_WEB_NOVEL_HTTP_PROTOCOL_ERROR;
    case -ECANCELED: return LangString_WEB_NOVEL_CANCELLED;
    case -ENETDOWN: return LangString_WEB_NOVEL_NETWORK_NOT_READY;
    default: return Format(LangString_WEB_NOVEL_CONNECTION_FAILED_FMT, code);
    }
}
std::string Service::ApiError(const proxy_transport::Response& response) {
    if (response.error_code)
        return HttpError(response.error_code);
    if (response.status == 401)
        return LangString_WEB_NOVEL_LOGIN_EXPIRED;
    return Format(LangString_WEB_NOVEL_REQUEST_FAILED_FMT, response.status);
}
std::string Service::AccountRoot() const {
    return Root() + "/accounts/" + HashKey(Username());
}
std::string Service::RecentPath() const {
    return AccountRoot() + "/recent.json";
}
std::vector<Item> Service::LoadRecent() {
    std::vector<Item> items;
    if (Username().empty())
        return items;
    auto saved = Parse(Read(RecentPath()));
    if (!cJSON_IsArray(saved.get()))
        return items;
    const cJSON* entry;
    cJSON_ArrayForEach(entry, saved.get()) {
        if (items.size() >= kMaxRecent)
            break;
        auto id = Text(entry, "id");
        if (id.empty())
            continue;
        items.push_back({std::move(id), Text(entry, "title"), false, Text(entry, "chapter_id"),
                         Text(entry, "chapter_title")});
    }
    return items;
}
bool Service::RecordRecent(const Item& novel, const Item& chapter) {
    if (Username().empty() || novel.id.empty())
        return false;
    auto items = LoadRecent();
    TouchRecent(items, novel, chapter);
    Json array(cJSON_CreateArray(), cJSON_Delete);
    for (const auto& item : items) {
        auto obj = Object();
        Set(obj.get(), "id", item.id);
        Set(obj.get(), "title", item.title);
        Set(obj.get(), "chapter_id", item.resume_chapter);
        Set(obj.get(), "chapter_title", item.resume_title);
        cJSON_AddItemToArray(array.get(), obj.release());
    }
    return Save(RecentPath(), Encode(array.get()));
}
bool Service::Init() {
    if (!EnsureDir(Root())) {
        error = LangString_WEB_NOVEL_NO_SD;
        return false;
    }
    auto saved = Parse(Read(Root() + "/config.json"));
    config = cJSON_IsObject(saved.get()) ? std::move(saved) : Object();

    const auto previous_proxy = Encode(proxy_config.get());
    auto shared = Parse(Read(SharedProxyPath()));
    proxy_config = cJSON_IsObject(shared.get()) ? std::move(shared) : Object();
    if (Encode(proxy_config.get()) != previous_proxy)
        OnProxyChanged();
    OnInit();
    return true;
}
std::string Service::Read(const std::string& path) {
    std::unique_ptr<FILE, FileCloser> file(std::fopen(path.c_str(), "rb"));
    if (!file)
        file.reset(std::fopen((path + ".backup").c_str(), "rb"));
    if (!file)
        return {};
    std::string data;
    char buffer[4096];
    size_t n;
    while ((n = std::fread(buffer, 1, sizeof(buffer), file.get()))) {
        if (data.size() + n > proxy_transport::kMaxBodyBytes) {
            data.clear();
            break;
        }
        data.append(buffer, n);
    }
    if (std::ferror(file.get()))
        data.clear();
    return data;
}
bool Service::Write(const std::string& path, const std::string& text) const {
    const auto slash = path.find_last_of('/');
    if (slash == std::string::npos || slash == 0 || !EnsureDir(path.substr(0, slash)))
        return false;
    return WriteFileAtomic(path.c_str(), reinterpret_cast<const uint8_t*>(text.data()), text.size());
}
bool Service::Save(const std::string& path, const std::string& text) {
    if (Write(path, text))
        return true;
    error = LangString_WEB_NOVEL_SAVE_FAILED;
    return false;
}
bool Service::Persist() {
    return Save(Root() + "/config.json", Encode(config.get()));
}
bool Service::UpdateConfig(const std::function<void(cJSON*)>& mutate) {
    auto old = Json(cJSON_Duplicate(config.get(), true), cJSON_Delete);
    if (!old)
        return false;
    mutate(config.get());
    if (Persist())
        return true;
    config = std::move(old);
    return false;
}
bool Service::PersistProxy() {
    if (!EnsureDir(SD_APP_ROOT "/web_novel")) {
        error = LangString_WEB_NOVEL_SAVE_FAILED;
        return false;
    }
    return Save(SharedProxyPath(), Encode(proxy_config.get()));
}
std::unique_ptr<proxy_transport::Dialer> Service::Dialer(const cJSON* cfg) {
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(cfg, "proxy_enabled")))
        return proxy_transport::MakeDirectDialer();
    proxy_transport::TrojanOptions options;
    const double raw_port = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(cfg, "port"));
    const uint16_t port = (std::isfinite(raw_port) && raw_port >= 1.0 && raw_port <= 65535.0)
                              ? static_cast<uint16_t>(raw_port)
                              : 0;
    options.server = {Text(cfg, "server"), port};
    options.password = Text(cfg, "proxy_password");
    options.tls.server_name = Text(cfg, "sni");
    options.tls.verify_certificate =
        !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(cfg, "skip_cert_verify"));
    return proxy_transport::MakeTrojanDialer(std::move(options));
}
Json Service::ProxyConfig(const cJSON* input) {
    auto replacement = Json(cJSON_Duplicate(proxy_config.get(), true), cJSON_Delete);
    for (const char* key : {"server", "sni", "proxy_password"}) {
        auto* value = cJSON_GetObjectItemCaseSensitive(input, key);
        if (cJSON_IsString(value) && (std::string(key) != "proxy_password" || value->valuestring[0]))
            Set(replacement.get(), key, value->valuestring);
    }
    for (const char* key : {"proxy_enabled", "skip_cert_verify", "port"}) {
        auto* value = cJSON_GetObjectItemCaseSensitive(input, key);
        if (value) {
            cJSON_DeleteItemFromObjectCaseSensitive(replacement.get(), key);
            cJSON_AddItemToObject(replacement.get(), key, cJSON_Duplicate(value, true));
        }
    }
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(replacement.get(), "proxy_enabled"))) {
        double port = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(replacement.get(), "port"));
        if (!(port >= 1 && port <= 65535 && port == static_cast<int>(port)) ||
            Text(replacement.get(), "server").empty() || Text(replacement.get(), "proxy_password").empty()) {
            error = LangString_WEB_NOVEL_PROXY_INCOMPLETE;
            return Json(nullptr, cJSON_Delete);
        }
    }
    return replacement;
}
std::unique_ptr<proxy_transport::Dialer> Service::MakeTrialDialer(const cJSON* input) {
    auto trial = ProxyConfig(input);
    if (!trial || !Ready())
        return nullptr;
    return Dialer(trial.get());
}
bool Service::Configure(const cJSON* input) {
    auto replacement = ProxyConfig(input);
    if (!replacement)
        return false;
    auto old = std::move(proxy_config);
    proxy_config = std::move(replacement);
    if (!PersistProxy()) {
        proxy_config = std::move(old);
        return false;
    }
    OnProxyChanged();
    return true;
}
int Service::NetworkStatus(bool wait_for_network) const {
    if (cancelled && cancelled())
        return -ECANCELED;
    const auto& check = wait_for_network ? network_ready : network_present;
    const bool ready = !check || check();
    if (cancelled && cancelled())
        return -ECANCELED;
    return ready ? 0 : -ENETDOWN;
}
bool Service::Ready() {
    const int status = NetworkStatus();
    if (status)
        error = HttpError(status);
    return status == 0;
}
std::unique_ptr<proxy_transport::Dialer> Service::MakeDialer() const {
    return Dialer(proxy_config.get());
}
proxy_transport::Response Service::Get(proxy_transport::Dialer& dialer, const std::string& url, size_t limit) {
    proxy_transport::Response response;
    response.error_code = NetworkStatus();
    if (response.error_code)
        return response;
    response = Request(dialer, "GET", url, {}, {}, limit);
    if (cancelled && cancelled())
        response.error_code = -ECANCELED;
    return response;
}
bool Service::Logout() {
    return UpdateConfig([](cJSON* cfg) {
        Set(cfg, "username", "");
        Set(cfg, "token", "");
        Set(cfg, "refresh_token", "");
    });
}
Fetched Service::Fetch(const std::string& path, const std::string& cache_key, FetchPolicy policy) {
    Json result{nullptr, cJSON_Delete};
    auto status = FetchRaw(path, cache_key, policy, [&](const std::string& body) {
        result = Parse(body);
        return result != nullptr;
    });
    if (!status.ok && status.error.empty())
        status.error = LangString_WEB_NOVEL_HTTP_PROTOCOL_ERROR;
    return {std::move(result), std::move(status.error), status.fresh};
}
FetchedStream Service::FetchRaw(const std::string& path, const std::string& cache_key, FetchPolicy policy,
                                const std::function<bool(const std::string&)>& accept) {
    auto cache = AccountRoot() + "/snapshots/" + HashKey(cache_key) + ".json";
    if (policy == FetchPolicy::PreferCache) {
        auto saved = Read(cache);
        if (!saved.empty() && accept(saved)) {
#ifdef ESP_PLATFORM
            ESP_LOGI("WebNovel", "snapshot cache hit");
#endif
            return {true, false, {}};
        }
    }
    auto response = Api("GET", path);
    if (response.error_code == 0 && response.status == 200) {
        if (accept(response.body)) {
            Write(cache, response.body);
            return {true, true, {}};
        }
        return {false, true, {}};
    }
    auto failure = ApiError(response);
    auto saved = Read(cache);
    if (!saved.empty() && accept(saved)) {
        failure += LangString_WEB_NOVEL_OFFLINE_CACHE;
        return {true, false, std::move(failure)};
    }
    return {false, false, std::move(failure)};
}
std::string Service::Username() const {
    return Text(config.get(), "username");
}
std::string Service::Translation() const {
    return Text(config.get(), "translation");
}
bool Service::Prefetch() const {
    return !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(config.get(), "prefetch"));
}
std::string Service::PublicConfig() const {
    auto visible = Json(cJSON_Duplicate(config.get(), true), cJSON_Delete);
    for (const char* key : {"password", "token", "refresh_token"})
        cJSON_DeleteItemFromObjectCaseSensitive(visible.get(), key);
    CopyProxyFields(proxy_config.get(), visible.get(), false);
    cJSON_AddBoolToObject(visible.get(), "has_proxy_password", !Text(proxy_config.get(), "proxy_password").empty());
    Set(visible.get(), "app_name", AppName());
    AppendPortalConfig(visible.get());
    return Encode(visible.get());
}
std::string Service::ProxySummary() const {
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(proxy_config.get(), "proxy_enabled")))
        return LangString_WEB_NOVEL_PROXY_DIRECT;
    auto server = Text(proxy_config.get(), "server");
    if (server.empty())
        return LangString_WEB_NOVEL_PROXY_UNCONFIGURED;
    auto* port = cJSON_GetObjectItemCaseSensitive(proxy_config.get(), "port");
    return "Trojan · " + server + (cJSON_IsNumber(port) ? ":" + std::to_string(port->valueint) : "");
}
bool Service::SetTranslation(const std::string& mode) {
    for (const auto& choice : TranslationChoices()) {
        if (mode == choice.id)
            return UpdateConfig([&](cJSON* cfg) { Set(cfg, "translation", mode); });
    }
    return false;
}
bool Service::SetPrefetch(bool enabled) {
    return UpdateConfig([&](cJSON* cfg) {
        cJSON_DeleteItemFromObjectCaseSensitive(cfg, "prefetch");
        cJSON_AddBoolToObject(cfg, "prefetch", enabled);
    });
}
std::string Service::ProgressPath(const Item& novel) const {
    return AccountRoot() + "/progress/" + HashKey(novel.id) + ".json";
}
std::string Service::Last(const Item& novel) {
    return Read(ProgressPath(novel));
}
ProgressState Service::LoadProgress(const Item& novel) {
    auto saved = Parse(Last(novel));
    ProgressState state;
    if (!saved)
        return state;
    state.chapter = Text(saved.get(), "chapter");
    const auto* base = cJSON_GetObjectItemCaseSensitive(saved.get(), "base");
    state.base = cJSON_IsString(base) ? base->valuestring : state.chapter;
    state.dirty = base ? cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(saved.get(), "dirty")) : false;
    return state;
}
bool Service::SaveProgress(const Item& novel, const ProgressState& state) {
    auto value = Object();
    Set(value.get(), "chapter", state.chapter);
    Set(value.get(), "base", state.base);
    cJSON_AddBoolToObject(value.get(), "dirty", state.dirty);
    return Save(ProgressPath(novel), Encode(value.get()));
}
bool Service::PushProgress(const Item& novel, const std::string& chapter_id, ProgressState& state,
                           bool wait_for_network) {
    error.clear();
    if (Text(config.get(), "token").empty())
        return true;
    const auto status = PushRemoteProgress(novel, chapter_id, wait_for_network);
    if (status == PushStatus::Offline)
        return true; // 离线时保留本地 dirty 状态，等待下次重连补推。
    if (status != PushStatus::Ok)
        return false;
    state.base = chapter_id;
    state.dirty = false;
    return SaveProgress(novel, state);
}
bool Service::Shown(const Item& novel, const Item& chapter, bool wait_for_network, bool* out_dirty) {
    error.clear();
    auto state = LoadProgress(novel);
    state.chapter = chapter.id;
    state.dirty = true;
    if (!SaveProgress(novel, state)) {
        if (out_dirty)
            *out_dirty = state.dirty;
        return false;
    }
    const bool ok = PushProgress(novel, chapter.id, state, wait_for_network);
    if (out_dirty)
        *out_dirty = state.dirty;
    return ok;
}
ProgressResolution Service::ReconcileProgress(const Item& novel, const Directory& directory, bool allow_push) {
    auto current = LoadProgress(novel);
    auto resolved = ResolveProgress(current, directory.remote, directory.remote_fresh, directory.items);
    if (resolved.decision == ProgressDecision::UseRemote) {
        SaveProgress(novel, {resolved.chapter, resolved.chapter, false});
        resolved.dirty = false;
    } else if (resolved.decision == ProgressDecision::KeepLocal && !resolved.dirty && current.dirty) {
        SaveProgress(novel, {resolved.chapter, resolved.chapter, false});
    } else if (resolved.decision == ProgressDecision::PushLocal && allow_push) {
        PushProgress(novel, resolved.chapter, current, false);
        resolved.dirty = current.dirty;
    }
    return resolved;
}
bool Service::AcceptRemoteProgress(const Item& novel, const Item& chapter) {
    error.clear();
    if (!SaveProgress(novel, {chapter.id, chapter.id, false}))
        return false;
    RecordRecent(novel, chapter);
    return true;
}
FormResult ApplyForm(const cJSON* input, Service& service) {
    const auto action = Text(input, "action");
    FormResult result;
    service.error.clear();
    if (action == "configure") {
        result.ok = service.Configure(input);
        result.message = LangString_WEB_NOVEL_PROXY_SAVED;
    } else if (action == "test") {
        result.ok = service.TestProxy(input);
        result.message = LangString_WEB_NOVEL_PROXY_TEST_OK;
    } else if (action == "login") {
        result.ok = service.LoginForm(input);
        result.message = LangString_WEB_NOVEL_FORM_LOGIN_OK;
    }
    if (!result.ok)
        result.message = service.error.empty() ? LangString_WEB_NOVEL_FORM_INVALID : service.error;
    return result;
}

CacheUsage MeasureCache(const std::string& root) { return VisitCache(root, false); }
CacheUsage ClearCache(const std::string& root) { return VisitCache(root, true); }
} // namespace web_novel
