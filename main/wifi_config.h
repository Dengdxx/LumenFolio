#pragma once

#include "esp_err.h"

/** @brief 注册仅允许蓝牙回环访问的 Wi-Fi 配置接口。 */
esp_err_t app_register_wifi_config();
