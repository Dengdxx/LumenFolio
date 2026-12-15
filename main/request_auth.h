#pragma once

#include "esp_http_server.h"

/**
 * @brief 判断请求是否来自可信 BLE 回环。
 *
 * 固件回环可能呈现为 127.0.0.1 或设备自身 STA 地址；局域网其他地址不可伪造
 * 该源地址。调用方仍需把敏感路由挂到加密 GATT 隧道可到达的同一 HTTP 服务。
 */
bool app_request_is_trusted_ble(httpd_req_t *request);
