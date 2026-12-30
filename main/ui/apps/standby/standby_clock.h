#pragma once
#include <cstdint>
#include <optional>
#include <lvgl.h>

/** @brief 构建极简时钟待机页面。 */
void StandbyClock_Build(lv_obj_t* root);

/** @brief 查询距离下次整分刷新的微秒数；0 表示当前分钟已变化，未启用或时间无效返回空。 */
std::optional<uint64_t> StandbyClock_NextRefreshDelayUs();

/**
 * @brief 立即刷新时间、日期、电量与缓存天气文本。
 * @return 若建议本次执行全刷清残影（整点/半点）返回 true。
 */
bool StandbyClock_RefreshNow();

/** @brief 卸载时钟待机页面状态。 */
void StandbyClock_Teardown();
