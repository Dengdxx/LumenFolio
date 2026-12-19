#pragma once

#include <cstddef>
#include <cstdint>

#include "epd_frame.h"
#include "widget_format.h"

inline constexpr size_t kBlankEpdFrameBytes =
    EPD_FRAME_RAW_HEADER_BYTES + EPD_FRAME_PIXEL_BYTES;
inline constexpr size_t kBlankComponentMaxBytes = kBlankEpdFrameBytes + kWidgetLimit;

/** @brief 生成 1200×1600 EPD1 纸白空白帧，返回完整帧长度；容量不足返回 0。 */
size_t build_blank_epd1(uint8_t *out, size_t capacity);

/** @brief 判断缓冲区是否恰为 build_blank_epd1() 生成的规范空白帧。 */
bool is_blank_epd1(const uint8_t *data, size_t size);

/**
 * @brief 从有效组件或保留的 LF-* 文件生成同 LFW 主版本的有效空白模板。
 * @param source         根目录或暂存区里的原始组件完整文件。
 * @param filename       保留的原文件名，用于绑定日历/备忘/纪念日模板类型。
 * @param[out] out_size  生成后的完整 EPD1 + LFW 尾部长度。
 * @return 输入可安全识别且输出未超出容量时返回 true。
 * @note EPD1 快照与用户 JSON/纪念日标题位图全部清空；LFW 固定数字与月历素材在原始
 *       有效载荷存在时逐字节保留，否则采用全零固定素材，保证模板仍可通过结构校验。
 */
bool build_blank_component(const uint8_t *source, size_t source_size, const char *filename,
                           uint8_t *out, size_t capacity, size_t &out_size);

/**
 * @brief 不依赖 SD 原稿，直接生成指定组件类型的规范空白模板。
 * @param kind       calendar、memo 或 countdown。
 * @param[out] out_size 生成后的完整 EPD1 + LFW 尾部长度。
 * @return 类型有效且输出未超出容量时返回 true。
 * @note 固定素材区按规范补零，用户 JSON 与动态数据全部清空；用于恢复出厂后只保留一个
 *       模板，不再从旧组件文件复制。
 */
bool build_canonical_blank_component(WidgetKind kind, uint8_t *out, size_t capacity,
                                     size_t &out_size);
