#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

/** @brief EPD1 尾部依次是 LFW1、十枚 64×96 单色数字和 UTF-8 JSON。 */
inline constexpr size_t kWidgetPrefix = 4 + 10 * 64 * 96 / 8;
inline constexpr size_t kWidgetLimit = kWidgetPrefix + 4096;

/** @brief 校验组件专用文件名及元数据，普通上传不允许覆盖组件。 */
bool widget_valid(const char *name, const uint8_t *data, size_t size);
/** @brief 仅日历和倒数日需要在跨日时重绘。 */
bool widget_dynamic(const char *name);
/** @brief 北京时间对应的 Unix 日序，未校时返回 0。 */
int widget_day();
/** @brief 将手机生成的数字字形贴到已解码的画面；调用者持有 SD 锁。 */
void widget_overlay(FILE *file, const char *name, uint8_t *pixels);
/** @brief 从同一 BIN 取回可编辑的元数据，调用者提供 kWidgetLimit + 1 字节。 */
size_t widget_read(FILE *file, const char *name, uint8_t *data);
