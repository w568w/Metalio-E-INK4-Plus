#include "boards/common/storage/sd_access.h"
#include "sd_data_layout.h"
#include "sd_paths.h"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <mbedtls/md.h>
#include <string>

SdAccessTransaction::SdAccessTransaction() : admitted_(true) {}
SdAccessTransaction::~SdAccessTransaction() {}

namespace {
std::string Sha256Hex(const std::string& value) {
    unsigned char digest[32];
    const auto* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    assert(md && mbedtls_md(md, reinterpret_cast<const unsigned char*>(value.data()), value.size(), digest) == 0);
    constexpr char hex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (size_t i = 0; i < sizeof(digest); ++i) {
        out[2 * i] = hex[digest[i] >> 4];
        out[2 * i + 1] = hex[digest[i] & 15];
    }
    return out;
}
} // namespace

int main() {
    std::filesystem::create_directories(SD_PATH_BOOKS);
    std::filesystem::create_directories(SD_PATH_BOOK_STATE);
    std::filesystem::create_directories(SD_PATH_BOOK_CACHE);

    const std::string local = SD_PATH_BOOKS "/local.epub";
    auto pos = SdDataBookPath(local.c_str(), ".pos");
    assert(!pos.empty() && pos.find("/external/") == std::string::npos);
    { std::ofstream file(local + ".pos"); file << "existing progress"; }
    assert(SdDataBookPath(local.c_str(), ".pos") == local + ".pos");

    const std::string external = SD_APP_ROOT "/novelia/chapters/book/chapter.epub";
    auto external_pos = SdDataBookPath(external.c_str(), ".pos");
    auto external_cache = SdDataBookPath(external.c_str(), ".cpg");
    assert(external_pos.find(SD_PATH_BOOK_STATE "/external/") == 0);
    assert(external_cache.find(SD_PATH_BOOK_CACHE "/external/") == 0);
    assert(SdDataBookPath(external.c_str(), ".pos") == external_pos);
    assert(SdDataBookPath((external + ".other").c_str(), ".pos") != external_pos);
    assert(SdDataBookPath(SD_MOUNT_POINT "/../bad.epub", ".pos").empty());
    assert(SdDataBookPath(SD_MOUNT_POINT "-other/book.epub", ".pos").empty());
    assert(SdDataBookPath(nullptr, ".pos").empty());
    assert(SdDataBookPath(SD_MOUNT_POINT "/Download/user.epub", ".pos").empty());
    assert(SdDataBookPath(SD_APP_ROOT "-other/book.epub", ".pos").empty());

    const auto relative = external.substr(std::string(SD_MOUNT_POINT).size() + 1);
    const auto key = Sha256Hex(relative);
    assert(external_pos == SD_PATH_BOOK_STATE "/external/" + key.substr(0, 1) + "/" + key + ".pos");

    bool matched_fingerprint = true;
    assert(SdDataPrepareBookRecord(external.c_str(), 123, true, true, matched_fingerprint));
    assert(!matched_fingerprint);
    // 外部章节重新下载导致文件身份变化时，import_progress=false 须清掉过期进度及其恢复副本。
    std::filesystem::create_directories(std::filesystem::path(external_pos).parent_path());
    { std::ofstream file(external_pos); file << "stale"; }
    { std::ofstream file(external_pos + ".backup"); file << "stale-backup"; }
    assert(SdDataPrepareBookRecord(external.c_str(), 456, false, true, matched_fingerprint));
    assert(!std::filesystem::exists(external_pos) && !std::filesystem::exists(external_pos + ".backup"));
    assert(!SdDataPrepareBookRecord(SD_MOUNT_POINT "/Download/user.epub", 123, true, true, matched_fingerprint));
}
