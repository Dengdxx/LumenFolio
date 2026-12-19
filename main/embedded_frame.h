#pragma once

#include <stddef.h>
#include <stdint.h>

#include "epd_frame.h"
#include "esp_err.h"

/**
 * @brief 把内嵌帧解码到可绘制缓冲，成功后立即交给电子纸行绘制接口。
 * @param read 帧数据精确读取回调，见 epd_frame_read_fn。
 * @param context 传给 read 的上下文，只在本调用期间使用。
 * @param source_bytes 内嵌帧总字节数。
 * @param drawable 接收解码像素的可绘制缓冲，成功后传给 epd_fb_draw_rows。
 * @param workspace 供压缩载荷使用的临时工作区，不得与 drawable 重叠。
 * @return 解码成功返回 ESP_OK；参数、读取、长度或校验失败时原样返回错误且不绘制。
 * @note 参数顺序固定为 epd_frame_decode(read, context, source_bytes, drawable, workspace)，
 *       避免把压缩工作区误当作解码像素绘制到屏幕。
 */
esp_err_t epd_decode_and_draw_frame(epd_frame_read_fn read, void *context, size_t source_bytes,
                                    uint8_t *drawable, uint8_t *workspace);
