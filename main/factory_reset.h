#pragma once

#include "esp_err.h"

/** @brief 注册仅限可信 BLE 回环的恢复出厂设置接口。 */
esp_err_t app_register_factory_reset();

/**
 * @brief 在 NVS 初始化后、加载用户配置和启动 BLE/Wi-Fi 前清除用户设置与天气凭据。
 * @param preserve_power_screen 是否保留低电关机/关机中安全屏幕标记。
 * @return 发现恢复出厂标记并尝试清理时返回 true；失败时标记保留。
 */
bool factory_reset_resume_pending(bool preserve_power_screen);

/**
 * @brief 在 SD 挂载后完成恢复出厂的照片删除与 playlist.json 默认设置写入。
 * @return 本次完成全部未决步骤并移除标记时返回 true；失败或未挂载时保留标记。
 */
bool factory_reset_resume_sd(bool preserve_power_screen);

/** @brief 启动流程是否仍有未完成的恢复出厂标记，决定能否加载 SD 旧设置。 */
bool factory_reset_pending();
