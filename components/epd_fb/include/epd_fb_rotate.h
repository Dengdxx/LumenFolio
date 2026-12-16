#pragma once

#include <stddef.h>
#include <stdint.h>

/**
 * @brief 把行优先 4bpp 整帧旋转 180° 后写入双 IC 平面。
 *
 * 输入每行 width/2 字节，偶数 x 在高半字节。输出前半为 IC0 平面、后半为 IC1 平面，
 * 每个平面 height 行、每行 width/4 字节。src 与 dst 不得重叠，width 必须能被 4 整除。
 */
static inline void epd_fb_rotate_180(const uint8_t *src, uint8_t *dst, size_t width, size_t height)
{
    if (src == NULL || dst == NULL || width == 0 || height == 0 || (width & 3u) != 0) {
        return;
    }

    const size_t source_line = width / 2;
    const size_t plane_line = width / 4;
    const size_t plane_bytes = plane_line * height;

    for (size_t row = 0; row < height; ++row) {
        const uint8_t *in = src + row * source_line;
        const size_t out_row = height - 1 - row;
        uint8_t *out_main = dst + out_row * plane_line;
        uint8_t *out_sub = dst + plane_bytes + out_row * plane_line;

        // 180° 后原右半幅接到 IC0 左侧，原左半幅接到 IC1；行内倒序并交换高低半字节。
        for (size_t column = 0; column < plane_line; ++column) {
            const uint8_t main = in[source_line - 1 - column];
            const uint8_t sub = in[plane_line - 1 - column];
            out_main[column] = (uint8_t)((main << 4) | (main >> 4));
            out_sub[column] = (uint8_t)((sub << 4) | (sub >> 4));
        }
    }
}
