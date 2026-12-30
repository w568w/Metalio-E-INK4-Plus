#pragma once
#include "web_novel_model.h"
#include <string>
#include <vector>

namespace web_novel {
class Service;

struct EpubImage {
    std::string name, mime, path;
};
struct Chapter {
    std::string path, error;
    std::vector<std::string> available;
};

bool WriteEpub(const std::string& path, const std::string& title, const std::string& author,
               const std::string& xhtml_path, const std::vector<EpubImage>& images);
Chapter Download(Service& service, const Item& novel, const Item& chapter, const std::string& mode);
} // namespace web_novel
