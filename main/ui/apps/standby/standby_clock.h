#pragma once
#include <lvgl.h>

/** @brief 构建极简时钟待机页面。 */
void StandbyClock_Build(lv_obj_t* root);

/** @brief 检查当前分钟是否相对上次绘制发生变化。 */
bool StandbyClock_NeedsRefresh();

/**
 * @brief 立即刷新时间、日期、电量与缓存天气文本。
 * @return 若建议本次执行全刷清残影（整点/半点）返回 true。
 */
bool StandbyClock_RefreshNow();

/** @brief 卸载时钟待机页面状态。 */
void StandbyClock_Teardown();
