#pragma once
#include "proxy_transport/http.h"
#include <cJSON.h>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace web_novel {
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
inline Json Parse(const std::string& text) {
    return Json(cJSON_ParseWithLength(text.data(), text.size()), cJSON_Delete);
}
inline Json Object() {
    return Json(cJSON_CreateObject(), cJSON_Delete);
}
inline std::string Text(const cJSON* obj, const char* key) {
    const auto* value = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(value) ? value->valuestring : "";
}
inline std::string Encode(const cJSON* obj) {
    char* value = cJSON_PrintUnformatted(obj);
    if (!value)
        return {};
    std::string result(value);
    cJSON_free(value);
    return result;
}
inline void Set(cJSON* obj, const char* key, const std::string& value) {
    cJSON_DeleteItemFromObjectCaseSensitive(obj, key);
    cJSON_AddStringToObject(obj, key, value.c_str());
}
template <typename... Args>
inline std::string Format(const char* format, Args... args) {
    const int n = std::snprintf(nullptr, 0, format, args...);
    if (n <= 0)
        return {};
    std::string message(static_cast<size_t>(n), '\0');
    std::snprintf(message.data(), message.size() + 1, format, args...);
    return message;
}

constexpr size_t kMaxRecent = 32; // 最近阅读上限：4 页 × 每页 8 条。
struct Choice {
    const char* id;
    const char* title;
};
struct Item {
    std::string id, title;
    bool volume = false;
    std::string resume_chapter{}; // 收藏条目或最近阅读附带的续读章节 ID。
    std::string resume_title{};   // 最近阅读附带的上次阅读章节标题。
    std::string author{};         // 书籍作者，供章节 EPUB 元数据复用。
};
struct CatalogPage {
    std::vector<Item> items;
    int pages = 0;
    bool next = false;
    std::string error;
};
struct Directory {
    std::vector<Item> items;
    std::string title, author, remote, error;
    bool remote_fresh = false; // 本次是否拿到实时远端进度。
};
struct ProgressState {
    std::string chapter; // 本机当前阅读章节 ID。
    std::string base;    // 上次与远端达成一致的基准章节 ID。
    bool dirty = false;  // 本机是否存在尚未推送到远端的进度改动。
    bool operator==(const ProgressState& o) const {
        return chapter == o.chapter && base == o.base && dirty == o.dirty;
    }
};
enum class ProgressDecision { KeepLocal, UseRemote, PushLocal, Conflict };
struct ProgressResolution {
    ProgressDecision decision = ProgressDecision::KeepLocal;
    std::string chapter; // 当前应展示的续读章节 ID。
    bool dirty = false;  // 消解后的本地待同步状态。
};
struct EpubImage {
    std::string name, mime, data;
};
struct Chapter {
    std::string path, error;
    std::vector<std::string> available;
};

void TouchRecent(std::vector<Item>& items, const Item& novel, const Item& chapter, size_t limit = kMaxRecent);
std::string ResumeChapter(const std::vector<Item>& chapters, const std::string& local, const std::string& remote);
ProgressResolution ResolveProgress(const ProgressState& local, const std::string& remote, bool remote_fresh,
                                   const std::vector<Item>& chapters);
std::string EscapeXml(const std::string& text, bool newlines_to_br = true);
std::string Quote(const std::string& text);
std::string HashKey(const std::string& value);
bool EnsureDir(const std::string& directory);
bool WriteEpub(const std::string& path, const std::string& title, const std::string& author,
               const std::string& xhtml, const std::vector<EpubImage>& images);

// 无递归、零 DOM 的流式 JSON 扫描器：用于大目录响应，避免 cJSON 耗尽内部 SRAM。
struct JsonScanner {
    const char* p = nullptr;
    const char* end = nullptr;

    explicit JsonScanner(const std::string& text) : p(text.data()), end(text.data() + text.size()) {}
    void SkipWs();
    bool Consume(char ch);
    bool ReadString(std::string* out);
    bool ReadStringOrSkip(std::string& out);
    bool ReadScalar(std::string& out);
    bool SkipValue();

    template <typename F>
    bool EachField(F&& on_field) {
        if (!Consume('{'))
            return false;
        if (Consume('}'))
            return true;
        std::string key;
        for (;;) {
            if (!ReadString(&key) || !Consume(':') || !on_field(key))
                return false;
            if (Consume('}'))
                return true;
            if (!Consume(','))
                return false;
        }
    }
    template <typename F>
    bool EachElement(F&& on_elem) {
        if (!Consume('['))
            return false;
        if (Consume(']'))
            return true;
        for (;;) {
            if (!on_elem())
                return false;
            if (Consume(']'))
                return true;
            if (!Consume(','))
                return false;
        }
    }
};

struct CacheUsage {
    uint64_t bytes = 0;
    int files = 0;
    bool ok = true;
};
// 仅统计或删除章节缓存与目录快照，保留账号、代理和阅读进度。
CacheUsage MeasureCache(const std::string& root);
CacheUsage ClearCache(const std::string& root);

enum class FetchPolicy { Refresh, PreferCache };
struct Fetched {
    Json json{nullptr, cJSON_Delete};
    std::string error;  // 离线回退时可同时包含缓存数据与错误提示。
    bool fresh = false; // 本次是否来自实时网络响应。
};
struct FetchedStream {
    bool ok = false;
    bool fresh = false;
    std::string error;
};
enum class PushStatus { Ok, Offline, Failed };
struct ChapterWriter {
    std::function<bool(const std::string&)> append_xml;
    std::function<bool(const std::string&)> embed_image;
    std::function<bool()> cancelled;
    std::string* error = nullptr;
};

class Service {
public:
    virtual ~Service() = default;

    virtual const char* SiteId() const = 0;
    virtual const char* AppName() const = 0;
    std::string Root() const;
    virtual std::vector<Choice> TranslationChoices() const { return {}; }

    bool Init();
    bool Ready();
    std::function<bool()> network_ready;
    std::function<bool()> network_present; // 仅查询当前连接状态，不触发联网或提示。
    std::function<bool()> cancelled;
    std::string error;

    static std::string SharedProxyPath();
    bool Configure(const cJSON* input);
    virtual bool TestProxy(const cJSON* input = nullptr) = 0;
    std::string ProxySummary() const;
    std::unique_ptr<proxy_transport::Dialer> MakeDialer() const;

    virtual bool LoginForm(const cJSON* input) = 0;
    virtual bool Logout();
    virtual CatalogPage LoadFolders() = 0;
    virtual CatalogPage LoadNovels(const std::string& folder, int page, int page_size,
                                   bool force_refresh = false) = 0;
    virtual Directory LoadDirectory(const Item& book, FetchPolicy policy = FetchPolicy::Refresh) = 0;

    virtual bool PrepareChapter(const Item& novel, const Item& chapter, const std::string& mode,
                                std::string& cache_root, std::string& epub_filename,
                                std::string& out_error) const = 0;
    virtual bool WriteChapterBody(const Item& novel, const Item& chapter, const std::string& mode,
                                  const ChapterWriter& writer,
                                  std::vector<std::string>& available_translations) = 0;
    virtual std::string ImageUrl(const std::string& url) const { return url; }

    Fetched Fetch(const std::string& path, const std::string& cache_key,
                  FetchPolicy policy = FetchPolicy::Refresh);
    FetchedStream FetchRaw(const std::string& path, const std::string& cache_key, FetchPolicy policy,
                           const std::function<bool(const std::string&)>& accept);
    std::string Read(const std::string& path);
    bool Save(const std::string& path, const std::string& text);
    std::string AccountRoot() const;
    std::string RecentPath() const;
    std::vector<Item> LoadRecent();
    bool RecordRecent(const Item& novel, const Item& chapter);
    std::string ProgressPath(const Item& novel) const;
    std::string Last(const Item& novel);
    ProgressState LoadProgress(const Item& novel);
    bool SaveProgress(const Item& novel, const ProgressState& state);
    ProgressResolution ReconcileProgress(const Item& novel, const Directory& directory, bool allow_push = true);
    bool AcceptRemoteProgress(const Item& novel, const Item& chapter);
    bool Shown(const Item& novel, const Item& chapter, bool wait_for_network = false, bool* out_dirty = nullptr);
    bool SetTranslation(const std::string& mode);
    bool SetPrefetch(bool enabled);
    std::string Username() const;
    std::string Translation() const;
    bool Prefetch() const;
    std::string PublicConfig() const;
    proxy_transport::Response Get(proxy_transport::Dialer& dialer, const std::string& url,
                                  size_t limit = proxy_transport::kMaxBodyBytes);

protected:
    Json config = Object();       // 站点私有配置，仅串行 worker 访问。
    Json proxy_config = Object(); // 共享代理配置，仅串行 worker 访问。

    virtual void OnInit() {}
    virtual void OnProxyChanged() {}
    virtual void AppendPortalConfig(cJSON*) const {}
    virtual proxy_transport::Response Api(const std::string& method, const std::string& path,
                                          const std::string& body = {}, bool wait_for_network = true) = 0;
    virtual PushStatus PushRemoteProgress(const Item& novel, const std::string& chapter_id,
                                          bool wait_for_network = false) = 0;
    bool PushProgress(const Item& novel, const std::string& chapter_id, ProgressState& state,
                      bool wait_for_network = false);

    static std::unique_ptr<proxy_transport::Dialer> Dialer(const cJSON* cfg);
    static std::string HttpError(int code);
    static std::string ApiError(const proxy_transport::Response& response);
    Json ProxyConfig(const cJSON* input);
    std::unique_ptr<proxy_transport::Dialer> MakeTrialDialer(const cJSON* input);
    int NetworkStatus(bool wait_for_network = true) const;
    bool Write(const std::string& path, const std::string& text) const;
    bool Persist();
    bool UpdateConfig(const std::function<void(cJSON*)>& mutate);
    bool PersistProxy();
};

Chapter Download(Service& service, const Item& novel, const Item& chapter, const std::string& mode);

struct FormResult {
    bool ok = false;
    std::string message;
};
FormResult ApplyForm(const cJSON* input, Service& service);
} // namespace web_novel
