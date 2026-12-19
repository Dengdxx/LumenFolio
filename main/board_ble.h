#pragma once

/**
 * @brief 按键开启 60 秒 BLE 可连接窗口。允许新设备配对。
 * @note 只能在 NVS 初始化之后从任务调用。
 */
void board_ble_open_window();

/**
 * @brief 启动 BLE，向已绑定设备静默广播，OTA 续接期间延长唤醒。
 * @note 每次正常开机调用一次，消费 RTC 中的续接标记。
 */
void board_ble_resume_update(bool pending);

/** @brief 广播窗口或最近有传输活动时，推迟自动深睡。 */
bool board_ble_active();

/** 当前是否存在加密的 BLE 连接。 */
bool board_ble_encrypted();

/** @brief 深睡前停止 BLE 宿主与控制器，之后不再开启连接窗口。 */
void board_ble_suspend();

/** @brief 是否有可重连的绑定记录。 */
bool board_ble_has_bonds();

/** @brief 按当前待机策略刷新广播间隔，安全可重入。 */
void board_ble_refresh_advertising();

/** @brief 向已订阅并加密的连接发送一字节状态变化提示，支持跨任务合并。 */
void board_ble_status_changed();

/** @brief BLE 数据突发后的短满频窗口，独立于 60 秒交互保活。 */
bool board_ble_needs_full_speed();
