#include "web_novel_model.h"
#include <algorithm>
#include <cstdint>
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
std::string EscapeXml(const std::string& text, bool newlines_to_br) {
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
            result += newlines_to_br ? "<br/>" : " ";
            break;
        default:
            if (static_cast<unsigned char>(c) >= 32 || c == '\t')
                result += c;
        }
    }
    return result;
}
namespace {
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
} // namespace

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
        case '"':
        case '\\':
        case '/':
            out->push_back(esc);
            break;
        case 'b':
            out->push_back('\b');
            break;
        case 'f':
            out->push_back('\f');
            break;
        case 'n':
            out->push_back('\n');
            break;
        case 'r':
            out->push_back('\r');
            break;
        case 't':
            out->push_back('\t');
            break;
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
} // namespace web_novel
