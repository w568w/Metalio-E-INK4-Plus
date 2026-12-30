#pragma once
#include "web_novel_model.h"
#include "proxy_transport/http.h"
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace web_novel {
std::string HashKey(const std::string& value);
bool EnsureDir(const std::string& directory);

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
    std::string error; // 离线回退时可同时有数据和错误提示。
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

    // 站点标识与能力描述。
    virtual const char* SiteId() const = 0;
    virtual const char* AppName() const = 0;
    std::string Root() const;
    virtual std::vector<Choice> TranslationChoices() const { return {}; }

    // 生命周期与网络回调。
    bool Init();
    bool Ready();
    std::function<bool()> network_ready;
    std::function<bool()> network_present; // 只查询当前连接，不触发联网或提示。
    std::function<bool()> cancelled;
    std::string error;

    // 共享代理配置（跨站点共用同一份配置）。
    static std::string SharedProxyPath();
    bool Configure(const cJSON* input);
    virtual bool TestProxy(const cJSON* input = nullptr) = 0;
    std::string ProxySummary() const;
    std::unique_ptr<proxy_transport::Dialer> MakeDialer() const;

    // 账号与站点内容。
    virtual bool LoginForm(const cJSON* input) = 0;
    virtual bool Logout();
    virtual CatalogPage LoadFolders() = 0;
    virtual CatalogPage LoadNovels(const std::string& folder, int page, int page_size,
                                   bool force_refresh = false) = 0;
    virtual Directory LoadDirectory(const Item& book, FetchPolicy policy = FetchPolicy::Refresh) = 0;

    // 章节下载适配点。
    virtual bool PrepareChapter(const Item& novel, const Item& chapter, const std::string& mode,
                                std::string& cache_root, std::string& epub_filename,
                                std::string& out_error) const = 0;
    virtual bool WriteChapterBody(const Item& novel, const Item& chapter, const std::string& mode,
                                  const ChapterWriter& writer,
                                  std::vector<std::string>& available_translations) = 0;
    virtual std::string ImageUrl(const std::string& url) const { return url; }
    virtual std::string NovelAuthors(const Item& novel) = 0;

    // 通用读写、缓存、设置与进度。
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
    bool Shown(const Item& novel, const Item& chapter, bool wait_for_network = false);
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
    Json ReadSnapshot(const std::string& cache_key);
    std::string ReadSnapshotRaw(const std::string& cache_key);
    int NetworkStatus(bool wait_for_network = true) const;
    bool Write(const std::string& path, const std::string& text) const;
    bool Persist();
    bool UpdateConfig(const std::function<void(cJSON*)>& mutate);
    bool PersistProxy();
};

struct FormResult {
    bool ok = false;
    std::string message;
};
FormResult ApplyForm(const cJSON* input, Service& service);
} // namespace web_novel
