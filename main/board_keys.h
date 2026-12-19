#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

/**
 * @file board_keys.h
 * @brief 三个按键空闲等待低电平中断，按下后以 10 ms 采样、50 ms 稳定窗消抖。
 *
 * 引脚见 board_pins.h：KEY1 GPIO3、KEY2 GPIO18、KEY3 GPIO8，外部 10k 上拉、
 * 按下接地。KEY1、KEY2 必须稳定松开后才接受下一次按下，按住不连发，松手
 * 回弹不会被当成第二次按下。KEY3 由同一任务判定短按或长按，避免显示任务
 * 忙时延误蓝牙窗口。
 *
 * 扫描任务只做判定和投递，不做任何耗时动作。翻页与刷屏由显示任务串行处理，
 * 因为一次整帧刷新要几十秒，放在按键上下文里会拖垮系统。
 *
 * @note 调用前必须先执行 board_gpio_init()：它负责把这三个脚配成输入。
 */

/** @brief 按键语义，与 board_pins.h 的 KEY_1/KEY_2/KEY_3 一一对应。 */
typedef enum {
    BOARD_KEY_PREV = 0, /**< KEY2（GPIO18）：上一张。 */
    BOARD_KEY_NEXT,     /**< KEY1（GPIO3）：下一张。 */
    BOARD_KEY_AUX,      /**< KEY3（GPIO8）：短按重刷，长按开启蓝牙。 */
} board_key_t;

/** @brief 一次按下事件。 */
typedef struct {
    board_key_t key;
} board_key_event_t;

/**
 * @brief 创建中断、按键任务和事件队列。中断初始化失败时回退到轮询。重复调用返回 ESP_OK。
 *
 * @param aux_wake 是否由 KEY3 唤醒。首次按下只负责唤醒，松开后开启 10 秒二次判定窗口；
 *                 窗口内第二次按下才补判短按或长按。
 * @return ESP_OK 成功；队列或任务创建失败时返回底层错误码。
 */
esp_err_t board_keys_init(bool aux_wake);

/**
 * @brief 查询 KEY3 深睡唤醒后的 10 秒二次判定窗口是否已过期。
 *
 * 窗口内没有第二次 KEY3 按下时会置为 true，供电源守护任务及时回睡；任意其他
 * 交互调用 board_keys_clear_aux_wake_timeout() 即可取消立即回睡。
 */
bool board_keys_aux_wake_timed_out();

/** @brief 取消 KEY3 唤醒窗口过期后触发的立即回睡。 */
void board_keys_clear_aux_wake_timeout();

/** @brief 深睡前移除按键中断和浅睡唤醒源，交给 EXT1 按当前松开状态配置。 */
void board_keys_prepare_sleep();

/**
 * @brief 等待一条按下事件。
 *
 * @param[out] event      事件写入处。
 * @param[in]  timeout_ms 最多等多少毫秒；UINT32_MAX 表示一直等；0 表示只取已排队的。
 * @return ESP_OK 取到；ESP_ERR_TIMEOUT 超时；ESP_ERR_INVALID_STATE 未初始化。
 *
 * @note 队列深度 8，满了在按键任务里直接丢弃，不会阻塞也不丢已有事件。
 */
esp_err_t board_keys_read(board_key_event_t *event, uint32_t timeout_ms);

/**
 * @brief 按键事件队列的句柄，用于和别的命令队列一起放进 queue set 里等。
 *
 * @return 队列句柄；未初始化时为 NULL。
 */
QueueHandle_t board_keys_queue(void);

/**
 * @brief 刷新期间锁定或解锁上一张、下一张按键。
 *
 * 锁定后 KEY1/KEY2 的按下事件直接丢弃，不进入事件队列；解锁后还会保留
 * 500 ms 冷却窗，避免面板收尾干扰被当成新的按下。KEY3 不受影响，仍可
 * 短按重刷或长按打开蓝牙窗口。
 *
 * @param[in] locked true 锁定，false 解锁。
 */
void board_keys_set_locked(bool locked);
