#pragma once
#include "web_novel_service.h"
#include <lvgl.h>
#include <functional>
#include <string>
#include <vector>

namespace web_novel {
enum class SiteIndex : size_t { Novelia = 0, Novalpie = 1, Count = 2 };

struct SiteMeta {
    SiteIndex index;
    const char* id;
    const char* app_name;
    lv_obj_t* (*factory)();
};

using Action = std::function<void()>;
using Job = std::function<void(Service&)>;

class Worker {
public:
    bool Start(std::function<void(unsigned, std::string)> on_sd_error, std::string& out_error);
    bool Running() const;

    unsigned Epoch() const;
    unsigned BumpEpoch();
    SiteIndex ActiveSite() const;
    void SetActiveSite(SiteIndex site);

    bool TrySubmit(Job action, SiteIndex site, bool needs_sd = true, bool cancellable = true);
    static void PostToUi(Action action);

    const SiteMeta& SiteInfo(SiteIndex index) const;
    std::vector<Choice> TranslationChoices(SiteIndex index) const;
    const SiteMeta* FindSiteById(const std::string& id) const;
    const SiteMeta* FindSiteByChapterPath(const std::string& path) const;
};
} // namespace web_novel
