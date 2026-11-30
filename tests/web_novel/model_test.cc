#include "novalpie_chapter.h"
#include "novelia_site.h"
#include "web_novel_model.h"
#include "web_novel_epub.h"
#include <cassert>
#include <fstream>
using namespace web_novel;

int main(int argc, char** argv) {
    assert(web_novel::SignNovalpieSession("1795291822", "a1b2c3d4") == "DFZQKSJdAn4IDK7lOdC8Xw9E2sH=");
    // 由 Node crypto 独立生成，验证会话密钥派生及 GCM 验证标签。
    const std::string session = "UVFRUVFRUVFRUVFRUVFRUVFRUVFRUVFRUVFRUVFRUVE=";
    auto encrypted = web_novel::Parse(R"({
        "encrypted": true,
        "content": "kcE0uPJYet8QEFsFlqBq2FBtUQ==",
        "iv": "IyMjIyMjIyMjIyMj",
        "tag": "Wwz6iP5dCDqccLxannF3sg=="
    })");
    assert(web_novel::DecodeNovalpieChapter(encrypted.get(), session) == "第一段\n第二段");
    web_novel::Set(encrypted.get(), "tag", "Awz6iP5dCDqccLxannF3sg==");
    assert(web_novel::DecodeNovalpieChapter(encrypted.get(), session).empty());

    assert(argc == 2);
    assert(Format("%d", -104) == "-104");
    assert(Format("%s %.1f MB / %d", "cache", 12.3, 84) == "cache 12.3 MB / 84");
    auto folders = Parse(R"({"favoredWeb":[{"id":"a","title":"收藏 & 中文"}]})");
    assert(NoveliaFolders(folders.get()).at(0).title == "收藏 & 中文");
    auto favorites = Parse(R"({"items":[{"providerId":"syosetu","novelId":"n123","titleZh":"小说"}]})");
    assert(NoveliaNovels(favorites.get()).at(0).id == "syosetu/n123");
    auto toc = Parse(R"({"toc":[{"titleZh":"第一卷"},{"chapterId":"01","titleJp":"one"},{"chapterId":2,"titleZh":"二"}]})");
    auto items = NoveliaToc(toc.get());
    assert(items.size() == 3);
    assert(items[0].volume);
    assert(items[1].id == "01");
    assert(items[2].id == "2");
    Set(toc.get(), "lastReadChapterId", "2");
    const auto remote = Text(toc.get(), "lastReadChapterId");
    assert(ResumeChapter(items, "", remote) == "2");
    assert(ResumeChapter(items, "01", remote) == "01");
    assert(ResumeChapter(items, "removed", remote) == "2");
    assert(ResumeChapter(items, "01", "") == "01");
    assert(ResumeChapter(items, "", "").empty());
    assert(ResumeChapter(items, "removed", "removed").empty());
    assert(ResumeChapter({}, "01", remote).empty());
    auto volume_toc = Parse(R"({"toc":[{"chapterId":"01"},{"titleJp":"卷二"},{"chapterId":"02"}]})");
    assert(ResumeChapter(NoveliaToc(volume_toc.get()), "", "02") == "02");
    auto snapshot = Parse(Encode(toc.get()));
    assert(ResumeChapter(NoveliaToc(snapshot.get()), "", Text(snapshot.get(), "lastReadChapterId")) == "2");
    std::string error;
    auto changed = Parse(R"({"books":[]})");
    assert(NoveliaNovels(changed.get(), &error).empty() && !error.empty());
    assert(Quote("a/b 中") == "a%2Fb%20%E4%B8%AD");
    assert(EscapeXml("<a&\n") == "&lt;a&amp;<br/>");
    std::string image = std::string(argv[1]) + ".image";
    { std::ofstream file(image); file << "image-bytes"; }
    const auto xhtml = image + ".xhtml";
    { std::ofstream file(xhtml); file << "<html xmlns=\"http://www.w3.org/1999/xhtml\"><head><title>测试</title></head><body><p>文字</p><img src=\"img.png\"/></body></html>"; }
    assert(WriteEpub(argv[1], "书 & 名", "作者", xhtml, {{"img.png", "image/png", image}}));
    std::remove(xhtml.c_str());
    std::remove(image.c_str());

    std::vector<Item> recent;
    TouchRecent(recent, {"", "ignored"}, {"1", "ch1"}, 3);
    assert(recent.empty());
    TouchRecent(recent, {"b1", "Book 1"}, {"c1", "Chapter 1"}, 3);
    TouchRecent(recent, {"b2", "Book 2"}, {"c2", "Chapter 2"}, 3);
    TouchRecent(recent, {"b1", ""}, {"c3", "Chapter 3"}, 3);
    assert(recent.size() == 2);
    assert(recent[0].id == "b1" && recent[0].title == "Book 1" && recent[0].resume_chapter == "c3" &&
           recent[0].resume_title == "Chapter 3");
    assert(recent[1].id == "b2");
    TouchRecent(recent, {"b3", "Book 3"}, {"c4", "Chapter 4"}, 3);
    TouchRecent(recent, {"b4", "Book 4"}, {"c5", "Chapter 5"}, 3);
    assert(recent.size() == 3 && recent[0].id == "b4" && recent[2].id == "b1");

    // 三方进度消解：全 4 种情形 + 离线缓存 + 巧合一致 + 失效章节
    const std::vector<Item> toc_items = {
        {"", "卷一", true}, {"c1", "第一章", false}, {"c2", "第二章", false}, {"c3", "第三章", false}};
    // 离线/非实时：绝不触发消解或冲突
    auto r = ResolveProgress({"c1", "c1", false}, "c3", false, toc_items);
    assert(r.decision == ProgressDecision::KeepLocal && r.chapter == "c1");
    r = ResolveProgress({"", "", false}, "c3", false, toc_items);
    assert(r.decision == ProgressDecision::KeepLocal && r.chapter == "c3");
    // 情形 1：都未改
    r = ResolveProgress({"c2", "c2", false}, "c2", true, toc_items);
    assert(r.decision == ProgressDecision::KeepLocal && r.chapter == "c2");
    // 情形 2：仅远端改（含前进与回看）
    r = ResolveProgress({"c1", "c1", false}, "c3", true, toc_items);
    assert(r.decision == ProgressDecision::UseRemote && r.chapter == "c3");
    r = ResolveProgress({"c3", "c3", false}, "c1", true, toc_items);
    assert(r.decision == ProgressDecision::UseRemote && r.chapter == "c1");
    // 首次无本地记录
    r = ResolveProgress({}, "c2", true, toc_items);
    assert(r.decision == ProgressDecision::UseRemote && r.chapter == "c2");
    // 情形 3：仅本地改（远端仍停在 base，含前进与回看）
    r = ResolveProgress({"c3", "c1", true}, "c1", true, toc_items);
    assert(r.decision == ProgressDecision::PushLocal && r.chapter == "c3");
    r = ResolveProgress({"c1", "c3", true}, "c3", true, toc_items);
    assert(r.decision == ProgressDecision::PushLocal && r.chapter == "c1");
    // 情形 4：两端都改（真冲突，含旧数据 base 为空）
    r = ResolveProgress({"c2", "c1", true}, "c3", true, toc_items);
    assert(r.decision == ProgressDecision::Conflict && r.chapter == "c2");
    r = ResolveProgress({"c2", "", true}, "c3", true, toc_items);
    assert(r.decision == ProgressDecision::Conflict && r.chapter == "c2");
    // 巧合一致（两端都读到 c3）：直接收敛
    r = ResolveProgress({"c3", "c1", true}, "c3", true, toc_items);
    assert(r.decision == ProgressDecision::KeepLocal && r.chapter == "c3");
    // 远端章节已从目录删除且本地未改：保留本地
    r = ResolveProgress({"c2", "c2", false}, "deleted", true, toc_items);
    assert(r.decision == ProgressDecision::KeepLocal && r.chapter == "c2");
}
