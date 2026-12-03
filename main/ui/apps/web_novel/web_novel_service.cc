#include "web_novel_service.h"
#include "assets/lang_web_novel.h"
#include "assets/lang_screen.h"
#include "sd_file.h"
#include "sd_paths.h"
#include <cerrno>
#include <cstdio>
#include <utility>
#ifdef ESP_PLATFORM
#include <esp_log.h>
#endif

namespace web_novel {
namespace {
constexpr const char* kProxyKeys[] = {"server", "port", "sni", "proxy_password", "proxy_enabled", "skip_cert_verify"};
constexpr const char* kLegacyNoveliaConfig = SD_APP_ROOT "/novelia/config.json";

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
} // namespace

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
    return Root() + "/accounts/" + sd_file::Key(Username());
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
        bool duplicate = false;
        for (const auto& existing : items)
            if (existing.id == id) {
                duplicate = true;
                break;
            }
        if (duplicate)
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
    if (!sd_file::EnsurePath(Root())) {
        error = LangString_WEB_NOVEL_NO_SD;
        return false;
    }
    auto saved = Parse(Read(Root() + "/config.json"));
    config = cJSON_IsObject(saved.get()) ? std::move(saved) : Object();

    const auto previous_proxy = Encode(proxy_config.get());
    auto shared = Parse(Read(SharedProxyPath()));
    if (cJSON_IsObject(shared.get())) {
        proxy_config = std::move(shared);
    } else {
        proxy_config = Object();
        // 兼容旧版：共享代理文件尚未创建时，从 Novelia 旧配置读取已有代理字段。
        auto legacy = Parse(Read(kLegacyNoveliaConfig));
        CopyProxyFields(legacy.get(), proxy_config.get(), true);
    }
    if (Encode(proxy_config.get()) != previous_proxy)
        OnProxyChanged();
    OnInit();
    return true;
}
std::string Service::Read(const std::string& path) {
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file)
        file = std::fopen((path + ".previous").c_str(), "rb");
    if (!file)
        return {};
    std::string data;
    // 快照来自 Request，采用同一个响应体上限，避免损坏文件耗尽内存。
    char buffer[4096];
    size_t n;
    while ((n = std::fread(buffer, 1, sizeof(buffer), file))) {
        if (data.size() + n > proxy_transport::kMaxBodyBytes) {
            data.clear();
            break;
        }
        data.append(buffer, n);
    }
    if (std::ferror(file))
        data.clear();
    std::fclose(file);
    return data;
}
bool Service::Write(const std::string& path, const std::string& text) const {
    const auto backup = path + ".previous";
    const auto result = sd_file::WriteFile(path, backup, text.data(), text.size());
    if (result.Ok()) {
        if (std::remove(backup.c_str()) != 0 && errno != ENOENT) {
#ifdef ESP_PLATFORM
            ESP_LOGW("WebNovel", "saved; backup cleanup failed errno=%d", errno);
#endif
        }
        return true;
    }
#ifdef ESP_PLATFORM
    ESP_LOGE("WebNovel", "save failed: %s errno=%d restore_errno=%d",
             result.stage, result.error, result.rollback_error);
#endif
    return false;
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
    mutate(config.get());
    if (Persist())
        return true;
    config = std::move(old);
    return false;
}
bool Service::PersistProxy() {
    if (!sd_file::EnsurePath(SD_APP_ROOT "/web_novel")) {
        error = LangString_WEB_NOVEL_SAVE_FAILED;
        return false;
    }
    return Save(SharedProxyPath(), Encode(proxy_config.get()));
}
std::unique_ptr<proxy_transport::Dialer> Service::Dialer(const cJSON* cfg) {
    auto direct = proxy_transport::MakeDirectDialer();
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(cfg, "proxy_enabled")))
        return direct;
    proxy_transport::TrojanOptions options;
    options.server = {
        Text(cfg, "server"),
        static_cast<uint16_t>(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(cfg, "port")))};
    options.password = Text(cfg, "proxy_password");
    options.tls.server_name = Text(cfg, "sni");
    options.tls.verify_certificate =
        !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(cfg, "skip_cert_verify"));
    return proxy_transport::MakeTrojanDialer(std::move(options), std::move(direct));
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
std::string Service::ReadSnapshotRaw(const std::string& cache_key) {
    return Read(AccountRoot() + "/snapshots/" + sd_file::Key(cache_key) + ".json");
}
Json Service::ReadSnapshot(const std::string& cache_key) {
    return Parse(ReadSnapshotRaw(cache_key));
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
    auto cache = AccountRoot() + "/snapshots/" + sd_file::Key(cache_key) + ".json";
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
    for (const char* key : kProxyKeys)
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
    bool supported = false;
    for (const auto& choice : TranslationChoices()) {
        if (mode == choice.id) {
            supported = true;
            break;
        }
    }
    if (!supported)
        return false;
    return UpdateConfig([&](cJSON* cfg) { Set(cfg, "translation", mode); });
}
bool Service::SetPrefetch(bool enabled) {
    return UpdateConfig([&](cJSON* cfg) {
        cJSON_DeleteItemFromObjectCaseSensitive(cfg, "prefetch");
        cJSON_AddBoolToObject(cfg, "prefetch", enabled);
    });
}
std::string Service::ProgressPath(const Item& novel) const {
    return Root() + "/progress/" + sd_file::Key(novel.id) + ".json";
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
    if (base) {
        state.base = cJSON_IsString(base) ? base->valuestring : "";
        state.dirty = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(saved.get(), "dirty"));
    } else if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(saved.get(), "pending"))) {
        // 旧格式 pending=true：基准未知，联网遇到不同远端时触发询问，不静默覆盖。
        state.base.clear();
        state.dirty = true;
    } else {
        state.base = state.chapter;
        state.dirty = false;
    }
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
bool Service::Shown(const Item& novel, const Item& chapter, bool wait_for_network) {
    error.clear();
    auto state = LoadProgress(novel);
    state.chapter = chapter.id;
    state.dirty = true;
    if (!SaveProgress(novel, state))
        return false;
    return PushProgress(novel, chapter.id, state, wait_for_network);
}
ProgressResolution Service::ReconcileProgress(const Item& novel, const Directory& directory, bool allow_push) {
    auto current = LoadProgress(novel);
    auto resolved = ResolveProgress(current, directory.remote, directory.remote_fresh, directory.items);
    if (resolved.decision == ProgressDecision::UseRemote) {
        SaveProgress(novel, {resolved.chapter, resolved.chapter, false});
    } else if (resolved.decision == ProgressDecision::KeepLocal && directory.remote_fresh &&
               resolved.chapter == directory.remote) {
        ProgressState converged{resolved.chapter, resolved.chapter, false};
        if (!(converged == current))
            SaveProgress(novel, converged);
    } else if (resolved.decision == ProgressDecision::PushLocal && allow_push) {
        PushProgress(novel, resolved.chapter, current, false);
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
} // namespace web_novel
