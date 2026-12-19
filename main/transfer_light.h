#pragma once

#include <stdbool.h>

#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 大包传输使用的物理通道。
 *
 * 蓝牙请求经本机回环进入同一个 HTTP 服务，因此不能用 URI 区分通道，只能看对端地址。
 */
typedef enum {
    TRANSFER_LIGHT_NONE = 0,
    TRANSFER_LIGHT_WIFI,
    TRANSFER_LIGHT_BLE,
} transfer_light_t;

/**
 * @brief 根据 HTTP 请求的对端地址判断传输通道。
 *
 * @param[in] request HTTP 请求；为空时返回 TRANSFER_LIGHT_NONE。
 * @return 回环地址视为 BLE，其余地址视为 Wi-Fi。
 */
transfer_light_t transfer_light_channel(httpd_req_t *request);

/** @brief 点亮指定通道的持续传输灯语；NONE 不操作。 */
void transfer_light_begin(transfer_light_t channel);

/** @brief 熄灭指定通道的持续传输灯语；NONE 不操作。 */
void transfer_light_end(transfer_light_t channel);

#ifdef __cplusplus
}

/**
 * @brief 用作用域管理一次大包传输的灯语。
 *
 * 同步 handler 直接传请求；异步 handler 先保存 transfer_light_channel() 的结果，
 * 再在真正发送响应的任务里用通道值构造。
 */
class TransferLight {
public:
    explicit TransferLight(transfer_light_t channel) : channel_(channel)
    {
        transfer_light_begin(channel_);
    }

    explicit TransferLight(httpd_req_t *request) : TransferLight(transfer_light_channel(request)) {}

    ~TransferLight()
    {
        transfer_light_end(channel_);
    }

    TransferLight(const TransferLight &) = delete;
    TransferLight &operator=(const TransferLight &) = delete;

private:
    transfer_light_t channel_;
};
#endif
