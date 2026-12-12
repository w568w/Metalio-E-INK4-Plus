#include "boards/common/storage/sd_access.h"
#include "file_write.h"
#include "sd_data_layout.h"
#include "sd_file_commit.h"
#include "sd_paths.h"
#include "sd_file.h"
#include <cassert>
#include <fstream>
#include <string>

SdAccessTransaction::SdAccessTransaction() : admitted_(true) {}
SdAccessTransaction::~SdAccessTransaction() {}
SdCommitResult SdCommitFile(const std::string& temp, const std::string& dest, bool, const std::string&, StorageError*) {
    return std::rename(temp.c_str(), dest.c_str()) == 0 ? SdCommitResult::Ok : SdCommitResult::IoError;
}
bool WriteFileAtomic(const char* path, const uint8_t* data, size_t len, StorageError*) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    return out.good() && out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(len)).good();
}

int main() {
    assert(SdEnsureAppLayout());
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
    const auto key = sd_file::Key(relative);
    assert(external_pos == SD_PATH_BOOK_STATE "/external/" + key.substr(0, 1) + "/" + key + ".pos");
    bool matched_fingerprint = true;
    assert(SdDataPrepareBookRecord(external.c_str(), 123, true, true, matched_fingerprint));
    assert(!matched_fingerprint);
    assert(!SdDataPrepareBookRecord(SD_MOUNT_POINT "/Download/user.epub", 123, true, true, matched_fingerprint));
    assert(mkdir(SD_PATH_BOOKS "/sub", 0755) == 0);
    const std::string moved = SD_PATH_BOOKS "/sub/local.epub";
    { std::ofstream file(moved); file << "book"; }
    { std::ofstream file(moved + ".pos"); file << "old target"; }
    // v2.0.90 禁止覆盖目标已有阅读记录或恢复备份，且仅在同名移动时迁移阅读记录。
    assert(!SdDataRelocate(local.c_str(), moved.c_str()));
    std::remove((moved + ".pos").c_str());
    { std::ofstream file(moved + ".pos.previous"); file << "stale backup"; }
    assert(!SdDataRelocate(local.c_str(), moved.c_str()));
    std::remove((moved + ".pos.previous").c_str());
    assert(SdDataRelocate(local.c_str(), moved.c_str()));
    const auto moved_pos = SdDataBookPath(moved.c_str(), ".pos");
    { std::ifstream file(moved_pos); std::string text; std::getline(file, text);
      assert(text == "existing progress"); }
    assert(access((local + ".pos").c_str(), F_OK) != 0);
    assert(mkdir(SD_PATH_BOOKS "/sub2", 0755) == 0);
    const std::string recovered = SD_PATH_BOOKS "/sub2/local.epub";
    { std::ofstream file(recovered); file << "book"; }
    assert(SdDataRelocate(moved.c_str(), recovered.c_str()));
    { std::ifstream file(SdDataBookPath(recovered.c_str(), ".pos")); std::string text; std::getline(file, text);
      assert(text == "existing progress"); }
    assert(access(moved_pos.c_str(), F_OK) != 0);

}
