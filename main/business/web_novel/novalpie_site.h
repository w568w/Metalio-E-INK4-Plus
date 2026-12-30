#pragma once
#include "web_novel_service.h"
#include <chrono>

namespace web_novel {
inline constexpr char kNovalpieUserAgent[] = "Metalio-Novalpie/1";
std::string SignNovalpieSession(const std::string& timestamp, const std::string& nonce);
// 接收同一个阅读会话的密钥和正文对象。校验失败返回空串。
std::string DecodeNovalpieChapter(const cJSON* chapter, const std::string& session_key);

class NovalpieService : public Service {
public:
    const char* SiteId() const override { return "novalpie"; }
    const char* AppName() const override { return "Novalpie"; }

    bool Login(const std::string& username, const std::string& password, const std::string& captcha);
    bool ImportSession(const std::string& token);
    bool LoginForm(const cJSON* input) override;
    bool Logout() override;
    bool TestProxy(const cJSON* input = nullptr) override;
    CatalogPage LoadFolders() override;
    CatalogPage LoadNovels(const std::string& folder, int page, int page_size,
                           bool force_refresh = false) override;
    Directory LoadDirectory(const Item& book, FetchPolicy policy = FetchPolicy::Refresh) override;
    std::string ChapterContent(const Item& chapter);

    bool PrepareChapter(const Item& novel, const Item& chapter, const std::string& mode,
                        std::string& cache_root, std::string& epub_filename,
                        std::string& out_error) const override;
    bool WriteChapterBody(const Item& novel, const Item& chapter, const std::string& mode,
                          const ChapterWriter& writer,
                          std::vector<std::string>& available_translations) override;
    std::string ImageUrl(const std::string& url) const override;
    std::string NovelAuthors(const Item& novel) override;

protected:
    void OnProxyChanged() override { reader_session = {}; }
    void AppendPortalConfig(cJSON* visible) const override;
    proxy_transport::Response Api(const std::string& method, const std::string& path,
                                  const std::string& body = {}, bool wait_for_network = true) override;
    PushStatus PushRemoteProgress(const Item& novel, const std::string& chapter_id,
                                  bool wait_for_network = false) override;

private:
    CatalogPage Bookshelf(const std::string* folder, int page, int page_size, FetchPolicy policy);
    bool OpenReaderSession();
    bool SaveSession(const std::string& token, const std::string& username);
    struct ReaderSession {
        std::string id, key;
        std::chrono::steady_clock::time_point expires;
    } reader_session; // 仅由串行 worker 使用；不保存到 SD。
};
} // namespace web_novel
