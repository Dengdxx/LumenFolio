#pragma once

#include <stddef.h>
#include <stdint.h>

#include "board_sd.h"

/** @brief 恢复出厂 NVS 标记长度；记录完整 SD CID 与 CRC，避免换卡后误删。 */
inline constexpr size_t kResetMarkerBytes = 64;

/**
 * @brief 序列化绑定原卡的恢复出厂标记。
 * @note 字段按小端显式编码，CRC 覆盖前 60 字节；不依赖编译器结构体填充布局。
 */
void reset_marker_encode(const board_sd_card_id &card, uint8_t (&out)[kResetMarkerBytes]);

/**
 * @brief 校验并解码恢复出厂标记。
 * @return 长度、魔数、版本与 CRC 全通过时返回 true；CID 名称按 8 字节定长保留，
 *         不假设其末尾带 NUL。绝不猜测缺字段的旧标记。
 */
bool reset_marker_decode(const uint8_t *bytes, size_t size, board_sd_card_id &card);
