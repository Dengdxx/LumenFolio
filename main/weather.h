#pragma once

#include <stddef.h>
#include <stdint.h>

/** @brief 天气作为唯一的合成条目插入 SD 照片队列。位置以十进制度表示。 */
struct WeatherOptions {
    bool enabled = false;
    int minutes = 30;
    int hours = 12;
    double latitude = 39.12;
    double longitude = 117.20;
};

/** @brief 仅允许本机 USB 串口写凭据，禁止传给网络控制台或日志。 */
bool weather_provision(const char *line);
/** @brief 仅上报是否配置，凭据保存在 NVS。 */
bool weather_configured();
/** @brief 确保已配置凭据且已插卡时根目录存在可用的 weather.bin。 */
bool weather_ensure_file(const WeatherOptions &options);
/** @brief 由显示任务独占，联网、绘制并保存合法 EPD1 帧。失败时闪红灯并回退上次缓存。 */
bool weather_prepare(const WeatherOptions &options, bool force);
/** @brief 返回不含请求头或凭据的最近一次天气任务结果。 */
const char *weather_status();

/** @brief 从接收刷新请求起到屏幕返回 BUSY 为止保持占用，重复请求返回忙。 */
bool weather_begin();
bool weather_busy();
/** @brief 标记完成或报告替代/送屏失败；空指针保留请求阶段的错误。 */
void weather_finish(const char *message);
