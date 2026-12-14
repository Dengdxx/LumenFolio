#pragma once

#include <stdint.h>
#include <stddef.h>
#include "board_sd.h"
#include "esp_err.h"
#include "weather.h"

/** @brief 合成画面旧标识与根目录标准天气文件名。 */
inline constexpr char kWeatherId[] = "@weather";
inline constexpr char kWeatherFile[] = "weather.bin";
/** @brief 复制配置后释放锁，HTTPS 请求不占用轮播锁。 */
WeatherOptions playlist_weather();

/** @brief SD 卡上的轮播设置。minutes 为 0 的照片继承全局时长。 */
struct PhotoRule {
    bool enabled;
    int minutes;
};

/** @brief 挂卡后加载设置。自动任务沿用深睡前的剩余时间。 */
esp_err_t playlist_init();
/** @brief 挂卡后按文件名恢复成功画面；深睡保留原截止时间，冷启动重新计时。 */
void playlist_resume(const char *name, int day);
/** @brief 以旧位置为起点环形查找可恢复的画面，跳过停用项和无法解码的原件。 */
bool playlist_replacement(int start, const char *skip, char *name, size_t size);
/** @brief 复制最后一次成功上屏的文件名，供重刷和手动翻页定位。 */
void playlist_current(char *name, size_t size);
/** @brief SD 卡清空或格式化后将内存中的轮播与状态复位为默认空配置。 */
void playlist_reset();
/** @brief 按自定义顺序查询根目录帧数量（含 weather.bin）。 */
int playlist_frame_count();
/** @brief 按自定义顺序读取第 index 个帧完整路径。 */
esp_err_t playlist_frame_at(int index, char *path, size_t size);
/** @brief 查找文件名在自定义顺序中的索引，未找到返回 -1。 */
int playlist_frame_index(const char *name);
/** @brief 按自定义顺序列出根目录有效帧（兼容不带分页的 /frames）。 */
esp_err_t playlist_browse_frames(board_sd_frame_names &names, int &count);
/** @brief 按自定义顺序分页列出根目录有效帧（/frames?source=sd&limit=...）。 */
esp_err_t playlist_browse_page(const char *after, int limit, board_sd_frame_page &page);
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

/** @brief 以轮播 RTC 截止时间倒推下一个五分钟采样点，单位毫秒。 */
uint32_t playlist_power_wait_ms();
