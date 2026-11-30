#include "web_novel_model.h"
#include <algorithm>
namespace web_novel {
void TouchRecent(std::vector<Item>& items, const Item& novel, const Item& chapter, size_t limit) {
    if (novel.id.empty() || limit == 0)
        return;
    Item entry{novel.id, novel.title, false, chapter.id, chapter.title};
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
std::string ResumeChapter(const std::vector<Item>& chapters, const std::string& local,
                          const std::string& remote) {
    // 优先项失效或缺失时回退到次选项。
    for (const auto& id : {local, remote}) {
        if (id.empty())
            continue;
        for (const auto& chapter : chapters)
            if (!chapter.volume && chapter.id == id)
                return id;
    }
    return {};
}
ProgressResolution ResolveProgress(const ProgressState& local, const std::string& remote,
                                   bool remote_fresh, const std::vector<Item>& chapters) {
    const auto L = ResumeChapter(chapters, local.chapter, {});
    const auto R = ResumeChapter(chapters, remote, {});
    if (!remote_fresh)
        return {ProgressDecision::KeepLocal, !L.empty() ? L : R};
    if (L == R)
        return {ProgressDecision::KeepLocal, L};
    if (L.empty())
        return {ProgressDecision::UseRemote, R};
    if (R.empty())
        return {local.dirty ? ProgressDecision::PushLocal : ProgressDecision::KeepLocal, L};
    if (!local.dirty)
        return {ProgressDecision::UseRemote, R};
    if (R == local.base)
        return {ProgressDecision::PushLocal, L};
    return {ProgressDecision::Conflict, L};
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
std::string EscapeXml(const std::string& text) {
    std::string result;
    for (char c : text) {
        switch (c) {
        case '&':
            result += "&amp;";
            break;
        case '<':
            result += "&lt;";
            break;
        case '>':
            result += "&gt;";
            break;
        case '"':
            result += "&quot;";
            break;
        case '\r':
            break;
        case '\n':
            result += "<br/>";
            break;
        default:
            if (static_cast<unsigned char>(c) >= 32 || c == '\t')
                result += c;
        }
    }
    return result;
}
} // namespace web_novel
