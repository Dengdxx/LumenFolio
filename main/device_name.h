#pragma once

#include <stddef.h>
#include <stdint.h>

#include "board_sd.h"
#include "esp_err.h"

/** @brief 设备名称 UTF-8 缓冲上限（含结尾 NUL）。 */
inline constexpr size_t kDeviceNameTextBytes = 32;
/** @brief FAT 卷标 OEM 字节上限；CP936 下通常可放 5 个汉字。 */
inline constexpr size_t kDeviceNameOemBytes = 11;

/** @brief 出厂默认名称。 */
const char *device_name_default();
/** @brief 复制当前生效的设备名称，始终以 NUL 结尾。 */
void device_name_copy(char *out, size_t size);
/** @brief 当前名称修订号，每次改名或外部卷标同步递增。 */
uint32_t device_name_revision();

/** @brief 从 NVS 加载名称与绑定卡状态；NVS 缺失时写入默认名称。 */
esp_err_t device_name_init();
/** @brief 校验并规范化用户输入：去首尾空格、ASCII 转大写、限制 11 个 OEM 字节。 */
esp_err_t device_name_validate(const char *input, char *normalized, size_t size);
/** @brief 可信蓝牙改名；SD 可访问时同步 FAT 卷标并回读核验，USB 独占时延迟同步。 */
esp_err_t device_name_rename(const char *input, char *out, size_t out_size);
/** @brief 挂载/重挂后同步绑定卡：处理未完成改名、外部卷标修改与首次绑卡。 */
esp_err_t device_name_sync_with_card(const board_sd_card_id &card);
/** @brief USB MSC 即将独占 SD 时调用，禁止固件继续访问卷标。 */
void device_name_on_usb_disk_enter();
/** @brief USB MSC 释放 SD 后调用，允许挂载流程同步卷标。 */
void device_name_on_usb_disk_exit();
/** @brief 恢复出厂：清空绑定卡与未完成记录，名称回到默认值。 */
esp_err_t device_name_factory_reset();
