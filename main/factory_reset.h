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

/** @brief 已成功完成的恢复出厂次数，用于小程序只清理一次旧缓存。 */
uint32_t factory_reset_epoch();

/** @brief 恢复出厂提交成功后递增持久化次数。 */
void factory_reset_bump_epoch();

/** @brief 是否仍有等待显示的恢复出厂单次画面标记。 */
bool factory_reset_screen_pending();

/**
 * @brief 判断当前供电与屏幕状态是否允许显示恢复出厂画面。
 * @param power_normal 当前电量档位是否为 normal；protect 与 shutdown 均不允许。
 * @param preserve_power_screen 是否保留了低电关机或关机中的安全画面状态。
 * @param going_to_sleep 是否已开始进入深睡流程。
 * @note 只做策略判断，不读写 NVS；调用方仍须持有画面存储互斥并确认未处于刷新中。
 */
bool factory_reset_screen_allowed(bool power_normal, bool preserve_power_screen,
                                  bool going_to_sleep);

/**
 * @brief 在供电安全时认领一次恢复出厂画面显示机会。
 * @param power_safe 调用方确认当前供电安全且未处于低电、关机或睡眠保护状态。
 * @return 成功递增持久化尝试计数并允许本次冷启动刷新时返回 true；无标记、标记损坏、
 *         尝试次数已耗尽或 NVS 失败时返回 false。
 * @note false 的 power_safe 不读取也不消耗标记。每个开机最多调用一次，累计最多 3 次尝试，
 *       防止面板或供电永久故障造成无界刷屏。
 */
bool factory_reset_claim_screen(bool power_safe);

/**
 * @brief 结束恢复出厂画面待办。
 * @param complete true 表示画面已显示或被用户新画面取代，清除标记；false 保留标记供下次冷启动重试。
 */
esp_err_t factory_reset_finish_screen(bool complete);
