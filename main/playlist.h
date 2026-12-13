#pragma once

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
#include "weather.h"

/** @brief 合成画面标识，不与 SD 根目录 .bin 文件重名。 */
inline constexpr char kWeatherId[] = "@weather";
/** @brief 复制配置后释放锁，HTTPS 请求不占用轮播锁。 */
WeatherOptions playlist_weather();

/** @brief SD 卡上的轮播设置。minutes 为 0 的照片继承全局时长。 */
struct PhotoRule {
    bool enabled;
    int minutes;
};

/** @brief 挂卡后加载设置。自动任务沿用深睡前的剩余时间。 */
esp_err_t playlist_init();
/** @brief 快照供图库和显示任务查询，文件名遵循 SD 卡排序规则。 */
PhotoRule playlist_rule(const char *name);
/** @brief RTC 计时，早期唤醒路径可在挂卡和建立网络前调用。 */
bool playlist_due();
/** @brief 在下一次轮播和电源检查中取最近的唤醒时间。 */
uint32_t playlist_sleep_seconds();
/** @brief 在显示任务空闲时选取下一张启用的照片。 */
bool playlist_next(char *name, size_t size);
/** @brief 物理刷新结束后重新起算，失败时延迟重试。 */
void playlist_shown(const char *name, bool success);
