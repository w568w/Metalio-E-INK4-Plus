#include "chapter_epub.h"
#include "web_novel_service.h"
#include "assets/lang_web_novel.h"
#include "infra/storage/sd_file_commit.h"
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <dirent.h>
#include <memory>
#include <unistd.h>
#include <zlib.h>

namespace web_novel {
namespace {
constexpr size_t kMaxImageBytes = 2 * 1024 * 1024;

class Zip {
public:
    explicit Zip(const std::string& path) : file_(std::fopen(path.c_str(), "wb")) {}
    ~Zip() {
        if (file_)
            std::fclose(file_);
    }
    bool Add(const std::string& name, const std::string& data) {
        if (!file_ || entries_.size() >= 65535 || name.size() > 65535 || data.size() > UINT32_MAX)
            return false;
        const long offset = std::ftell(file_);
        if (offset < 0)
            return false;
        Entry entry{name, uint32_t(crc32(0, reinterpret_cast<const Bytef*>(data.data()), data.size())),
                    uint32_t(data.size()), uint32_t(offset)};
        LocalHeader(entry);
        Bytes(data);
        if (std::ferror(file_))
            return false;
        entries_.push_back(std::move(entry));
        return true;
    }
    bool AddFile(const std::string& name, const std::string& path) {
        if (!file_ || entries_.size() >= 65535 || name.size() > 65535)
            return false;
        FILE* source = std::fopen(path.c_str(), "rb");
        if (!source)
            return false;
        char buffer[4096];
        size_t n;
        uint32_t crc = crc32(0, nullptr, 0);
        uint64_t size = 0;
        while ((n = std::fread(buffer, 1, sizeof(buffer), source))) {
            size += n;
            crc = crc32(crc, reinterpret_cast<const Bytef*>(buffer), n);
        }
        const long offset = std::ftell(file_);
        bool ok = !std::ferror(source) && size <= UINT32_MAX && offset >= 0;
        if (ok) {
            Entry entry{name, crc, uint32_t(size), uint32_t(offset)};
            LocalHeader(entry);
            std::rewind(source);
            while ((n = std::fread(buffer, 1, sizeof(buffer), source)))
                std::fwrite(buffer, 1, n, file_);
            ok = !std::ferror(source) && !std::ferror(file_);
            if (ok)
                entries_.push_back(std::move(entry));
        }
        std::fclose(source);
        return ok;
    }
    bool Finish() {
        if (!file_)
            return false;
        const long start = std::ftell(file_);
        if (start < 0)
            return false;
        for (const auto& entry : entries_) {
            // clang-format off
            U32(0x02014b50); U16(20); U16(20);
            U16(0x800); U16(0); U16(0); U16(33);
            U32(entry.crc); U32(entry.size); U32(entry.size);
            U16(entry.name.size()); U16(0); U16(0);
            U16(0); U16(0); U32(0); U32(entry.offset);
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
    void LocalHeader(const Entry& entry) {
        // clang-format off
        U32(0x04034b50);
        U16(20); U16(0x800); U16(0);
        U16(0); U16(33);
        U32(entry.crc); U32(entry.size); U32(entry.size);
        U16(entry.name.size()); U16(0);
        // clang-format on
        Bytes(entry.name);
    }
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

// directory 必须是 Download 独占的 root/work；析构会删除其中所有文件，不能指向章节缓存目录。
struct ChapterScratch {
    std::string directory;
    std::vector<EpubImage> images{};
    ~ChapterScratch() {
        if (auto* entries = opendir(directory.c_str())) {
            while (auto* entry = readdir(entries)) {
                const std::string name = entry->d_name;
                if (name != "." && name != "..")
                    std::remove((directory + "/" + name).c_str());
            }
            closedir(entries);
            rmdir(directory.c_str());
        }
    }
};

proxy_transport::Response FetchImage(Service& service, proxy_transport::Dialer& dialer, const std::string& url) {
    auto image = service.Get(dialer, url, kMaxImageBytes);
    // CDN 跳转只跟随 HTTP(S)，不附带站点的认证信息。
    for (int redirects = 0;
         redirects < 3 && !(service.cancelled && service.cancelled()) && image.status >= 300 && image.status < 400;
         ++redirects) {
        auto location = image.Header("location");
        if (location.rfind("https://", 0) != 0 && location.rfind("http://", 0) != 0)
            break;
        image = service.Get(dialer, location, kMaxImageBytes);
    }
    return image;
}
} // namespace

bool WriteEpub(const std::string& path, const std::string& title, const std::string& author,
               const std::string& xhtml_path, const std::vector<EpubImage>& images) {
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
        if (!zip.AddFile(image.name, image.path))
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
    return zip.Add("content.opf", opf) && zip.AddFile("chapter.xhtml", xhtml_path) && zip.Finish();
}

Chapter Download(Service& service, const Item& novel, const Item& chapter, const std::string& mode) {
    Chapter result;
    std::string root, epub_name;
    if (!service.PrepareChapter(novel, chapter, mode, root, epub_name, result.error))
        return result;

    ChapterScratch scratch{root + "/work"}; // 也回收上次断电留下的私有暂存文件。
    result.path = root + "/" + epub_name;
    if (access(result.path.c_str(), R_OK) == 0)
        return result;

    if (!EnsureDir(scratch.directory)) {
        result.error = LangString_WEB_NOVEL_CHAPTER_DIR_FAILED;
        return result;
    }
    auto& images = scratch.images;
    const auto xhtml_path = scratch.directory + "/chapter.xhtml";
    auto close_file = [](FILE* file) { std::fclose(file); };
    std::unique_ptr<FILE, decltype(close_file)> xhtml(std::fopen(xhtml_path.c_str(), "wb"), close_file);
    if (!xhtml) {
        result.error = LangString_WEB_NOVEL_CHAPTER_TEXT_FAILED;
        return result;
    }
    auto append = [&](const std::string& text) {
        if (std::fwrite(text.data(), 1, text.size(), xhtml.get()) == text.size())
            return true;
        result.error = LangString_WEB_NOVEL_CHAPTER_TEXT_FAILED;
        return false;
    };
    if (!append("<?xml version=\"1.0\" encoding=\"UTF-8\"?><html "
                "xmlns=\"http://www.w3.org/1999/xhtml\"><head><title>" +
                EscapeXml(chapter.title, false) + "</title></head><body><h1>" + EscapeXml(chapter.title, false) +
                "</h1>"))
        return result;

    auto dialer = service.MakeDialer();
    auto cancelled = [&] {
        if (!service.cancelled || !service.cancelled())
            return false;
        result.error = LangString_WEB_NOVEL_CANCELLED;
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
        auto image_path = scratch.directory + "/" + name;
        FILE* file = std::fopen(image_path.c_str(), "wb");
        bool written = file && std::fwrite(image.body.data(), 1, image.body.size(), file) == image.body.size();
        if (file && std::fclose(file) != 0)
            written = false;
        if (!written) {
            result.error = LangString_WEB_NOVEL_IMAGE_WRITE_FAILED;
            return false;
        }
        images.push_back({name, mime, image_path});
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
    if (!append("</body></html>"))
        return result;
    if (std::fclose(xhtml.release()) != 0) {
        result.error = LangString_WEB_NOVEL_CHAPTER_TEXT_FAILED;
        return result;
    }
    const std::string authors = service.NovelAuthors(novel);
    if (!WriteEpub(result.path + ".tmp", novel.title + " · " + chapter.title, authors, xhtml_path, images) ||
        SdCommitFile(result.path + ".tmp", result.path, true, result.path + ".backup") != SdCommitResult::Ok) {
        std::remove((result.path + ".tmp").c_str());
        result.error = LangString_WEB_NOVEL_CHAPTER_SAVE_FAILED;
    }
    return result;
}
} // namespace web_novel
