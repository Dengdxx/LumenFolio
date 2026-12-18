#pragma once

#include <stddef.h>
#include <stdint.h>

#include "weather_policy.h"

/** @brief 仅允许本机 USB 串口写凭据，禁止传给网络控制台或日志。 */
bool weather_provision(const char *line);
/** @brief 仅上报是否配置，凭据保存在 NVS。 */
bool weather_configured();
/** @brief 确保根目录存在可用的 weather.bin；地点确认后初始化空白模板。 */
bool weather_ensure_file(const WeatherOptions &options);
/** @brief 提交地点或小时数变更后清缓存并把有效旧快照替换为空白模板。 */
bool weather_invalidate_snapshot();
/** @brief 由显示任务独占，联网、绘制并保存合法 EPD1 帧。失败时闪红灯并回退上次缓存。 */
bool weather_prepare(const WeatherOptions &options, bool force);
/** @brief 返回不含请求头或凭据的最近一次天气任务结果。 */
const char *weather_status();
/** @brief 校验 weather.cache 原始字节的版本、CRC 与时间字段。 */
bool weather_cache_valid(const uint8_t *data, size_t size);

/** @brief 从接收刷新请求起到屏幕返回 BUSY 为止保持占用，重复请求返回忙。 */
bool weather_begin();
bool weather_busy();
/** @brief 标记完成或报告替代/送屏失败；空指针保留请求阶段的错误。 */
void weather_finish(const char *message);
