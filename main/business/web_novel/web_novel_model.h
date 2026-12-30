#pragma once
#include <cJSON.h>
#include <cstdio>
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
constexpr size_t kMaxRecent = 32;
struct Choice {
    const char* id;
    const char* title;
};
struct Item {
    std::string id, title;
    bool volume = false;
    std::string resume_chapter{}; // 收藏条目或最近阅读附带的续读章节 ID。
    std::string resume_title{};   // 最近阅读附带的上次阅读章节标题。
};
struct CatalogPage {
    std::vector<Item> items;
    int pages = 0;
    bool next = false;
    std::string error;
};
struct Directory {
    std::vector<Item> items;
    std::string title, remote, error;
    bool remote_fresh = false; // true 仅当本次从实时网络拿到远端进度。
};
struct ProgressState {
    std::string chapter; // L：本机当前进度
    std::string base;    // B：上次与远端达成一致的基准进度
    bool dirty = false;  // d：本机是否有未成功推送到远端的改动
    bool operator==(const ProgressState& o) const {
        return chapter == o.chapter && base == o.base && dirty == o.dirty;
    }
};
enum class ProgressDecision { KeepLocal, UseRemote, PushLocal, Conflict };
struct ProgressResolution {
    ProgressDecision decision = ProgressDecision::KeepLocal;
    std::string chapter; // 当前应展示的续读章节 ID
};
void TouchRecent(std::vector<Item>& items, const Item& novel, const Item& chapter,
                 size_t limit = kMaxRecent);
std::string ResumeChapter(const std::vector<Item>& chapters, const std::string& local,
                          const std::string& remote);
ProgressResolution ResolveProgress(const ProgressState& local, const std::string& remote,
                                   bool remote_fresh, const std::vector<Item>& chapters);
std::string EscapeXml(const std::string& text, bool newlines_to_br = true);
std::string Quote(const std::string& text);

// 无递归、零 DOM 的流式 JSON 扫描器：用于大目录响应，避免 cJSON 为短键名耗尽内部 SRAM。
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
} // namespace web_novel
