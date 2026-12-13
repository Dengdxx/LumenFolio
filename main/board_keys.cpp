#include "board_keys.h"

#include "board_ble.h"
#include "board_pins.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

namespace {

constexpr const char *kTag = "keys";

// 10 ms 扫描一次，连续 50 ms 电平一致才认账。外部已有 10k 上拉 + 100nF，
// 这个窗口足够滤掉触点抖动，又不会让人感觉按键迟钝。
constexpr uint32_t kScanMs = 10;
constexpr uint32_t kStableMs = 50;
constexpr uint32_t kAuxLongPressMs = 2000;
// 刷屏结束后面板电源/升压还有一段收尾，给按键一个短冷却窗，避免把这段
// 干扰当成一次新的按下。
constexpr uint32_t kUnlockCooldownMs = 500;
constexpr UBaseType_t kQueueDepth = 8;
constexpr size_t kKeyCount = 3;
constexpr size_t kAuxIndex = 2;

struct key_route {
    gpio_num_t pin;
    board_key_t key;
    const char *name;
};

constexpr key_route kRoutes[kKeyCount] = {
    {lumenfolio::board::kKey1, BOARD_KEY_NEXT, "KEY1/下一张"},
    {lumenfolio::board::kKey2, BOARD_KEY_PREV, "KEY2/上一张"},
    {lumenfolio::board::kKey3, BOARD_KEY_AUX, "KEY3/配对"},
};

QueueHandle_t s_queue;
bool s_aux_wake;
// 刷新期间置位；解锁后再保留一个短冷却窗。
volatile bool s_locked;
volatile TickType_t s_lock_until;

bool press_allowed(TickType_t now)
{
    if (s_locked) {
        return false;
    }
    // TickType_t 会回绕，用有符号差值判断“冷却窗是否已经过去”。
    return static_cast<int32_t>(now - s_lock_until) >= 0;
}

void post_event(board_key_t key)
{
    const board_key_event_t event = {key};
    if (xQueueSend(s_queue, &event, 0) != pdTRUE) {
        ESP_LOGW(kTag, "按键队列已满，丢弃 KEY%d", static_cast<int>(key) + 1);
    }
}

/**
 * @brief 三键电平状态机。
 *
 * 只有“稳定松开 -> 稳定按下”才产生一次翻页事件；按住不连发，松手回弹
 * 也不会被当成第二次按下。KEY3 在稳定按下后计长按，稳定松开时补短按。
 */
void key_task(void *)
{
    // 等外部 RC 和电源稳定；这段时间内的电平只作为初始状态，不产生事件。
    vTaskDelay(pdMS_TO_TICKS(20));

    bool stable[kKeyCount] = {};
    bool candidate[kKeyCount] = {};
    TickType_t changed_at[kKeyCount] = {};
    TickType_t pressed_at[kKeyCount] = {};
    bool long_fired[kKeyCount] = {};

    const TickType_t now0 = xTaskGetTickCount();
    for (size_t i = 0; i < kKeyCount; ++i) {
        stable[i] = candidate[i] = gpio_get_level(kRoutes[i].pin) == 0;
        changed_at[i] = now0;
        pressed_at[i] = now0;
    }

    // 深睡时 KEY3 短按只唤醒通信，持续按住仍可配对。
    bool wake_press = s_aux_wake && stable[kAuxIndex];

    constexpr TickType_t stable_ticks = pdMS_TO_TICKS(kStableMs);
    constexpr TickType_t long_ticks = pdMS_TO_TICKS(kAuxLongPressMs);

    bool tracking = true;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(tracking ? kScanMs : 40));
        tracking = false;
        const TickType_t now = xTaskGetTickCount();

        for (size_t i = 0; i < kKeyCount; ++i) {
            const bool raw = gpio_get_level(kRoutes[i].pin) == 0;
            tracking |= raw || stable[i];
            if (raw != candidate[i]) {
                candidate[i] = raw;
                changed_at[i] = now;
            }

            if (candidate[i] != stable[i] && now - changed_at[i] >= stable_ticks) {
                stable[i] = candidate[i];
                if (stable[i]) {
                    pressed_at[i] = now;
                    long_fired[i] = false;
                    if (kRoutes[i].key != BOARD_KEY_AUX) {
                        if (press_allowed(now)) {
                            ESP_LOGI(kTag, "%s 按下（GPIO%d）", kRoutes[i].name, kRoutes[i].pin);
                            post_event(kRoutes[i].key);
                        } else {
                            ESP_LOGI(kTag, "%s 按下但被%s忽略", kRoutes[i].name,
                                     s_locked ? "刷新锁" : "冷却窗");
                        }
                    }
                } else if (kRoutes[i].key == BOARD_KEY_AUX && wake_press) {
                    wake_press = false;
                } else if (kRoutes[i].key == BOARD_KEY_AUX && !long_fired[i]) {
                    ESP_LOGI(kTag, "%s 短按", kRoutes[i].name);
                    post_event(BOARD_KEY_AUX);
                }
            }

            if (kRoutes[i].key == BOARD_KEY_AUX && stable[i] && !long_fired[i] &&
                now - pressed_at[i] >= long_ticks) {
                long_fired[i] = true;
                ESP_LOGI(kTag, "%s 长按，打开蓝牙窗口", kRoutes[i].name);
                board_ble_open_window();
            }
        }
    }
}

}  // namespace

esp_err_t board_keys_init(bool aux_wake)
{
    if (s_queue != nullptr) {
        return ESP_OK;
    }

    s_queue = xQueueCreate(kQueueDepth, sizeof(board_key_event_t));
    if (s_queue == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    s_aux_wake = aux_wake;
    s_locked = false;
    s_lock_until = 0;
    if (xTaskCreate(key_task, "keys", 4096, nullptr, 3, nullptr) != pdPASS) {
        vQueueDelete(s_queue);
        s_queue = nullptr;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

QueueHandle_t board_keys_queue()
{
    return s_queue;
}

void board_keys_set_locked(bool locked)
{
    if (locked) {
        s_locked = true;
        return;
    }
    // 先写冷却截止时刻，再放开锁；按键任务看到 unlocked 时一定已经看到新截止时刻。
    s_lock_until = xTaskGetTickCount() + pdMS_TO_TICKS(kUnlockCooldownMs);
    s_locked = false;
}

esp_err_t board_keys_read(board_key_event_t *event, uint32_t timeout_ms)
{
    if (s_queue == nullptr || event == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    const TickType_t ticks = (timeout_ms == UINT32_MAX) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xQueueReceive(s_queue, event, ticks) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}
