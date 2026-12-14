#include "board_keys.h"

#include "app.h"
#include "board_ble.h"
#include "board_pins.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

namespace {

constexpr const char *kTag = "keys";

// 中断唤醒后每 10 ms 扫描一次，连续 50 ms 电平一致才认账。外部已有 10k 上拉 + 100nF，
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
TaskHandle_t s_key_task;
bool s_irq_ready;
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
    app_sample_power_now();
    const board_key_event_t event = {key};
    if (xQueueSend(s_queue, &event, 0) != pdTRUE) {
        ESP_LOGW(kTag, "按键队列已满，丢弃 KEY%d", static_cast<int>(key) + 1);
    } else {
        app_wake_display();
    }
}

/** @brief 低电平中断只唤醒任务。先屏蔽本脚，防止按住时连续进入中断。 */
void key_isr(void *context)
{
    const auto index = reinterpret_cast<size_t>(context);
    gpio_intr_disable(kRoutes[index].pin);
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_key_task, &woken);
    if (woken) portYIELD_FROM_ISR();
}

/** @brief 与充电检测共用 GPIO 中断服务。部分安装失败时仅回收本模块的引脚。 */
esp_err_t install_key_interrupts()
{
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    size_t installed = 0;
    for (size_t i = 0; i < kKeyCount; ++i) {
        const auto pin = kRoutes[i].pin;
        err = gpio_isr_handler_add(pin, key_isr, reinterpret_cast<void *>(i));
        if (err != ESP_OK) break;
        ++installed;
        gpio_intr_disable(pin);
        err = gpio_wakeup_enable(pin, GPIO_INTR_LOW_LEVEL);
        if (err != ESP_OK) break;
    }
    if (err == ESP_OK) err = esp_sleep_enable_gpio_wakeup();
    if (err != ESP_OK) {
        for (size_t i = 0; i < installed; ++i) {
            gpio_isr_handler_remove(kRoutes[i].pin);
            gpio_wakeup_disable(kRoutes[i].pin);
        }
    }
    return err;
}

/** @brief 稳定松开后才重新布防。按键恰在布防前按下时，低电平仍会触发中断。 */
void wait_for_press()
{
    ulTaskNotifyTake(pdTRUE, 0);
    for (const auto &route : kRoutes) gpio_intr_enable(route.pin);
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    for (const auto &route : kRoutes) gpio_intr_disable(route.pin);
    app_sample_power_now();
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
        if (!tracking && s_irq_ready) {
            wait_for_press();
        } else {
            vTaskDelay(pdMS_TO_TICKS(tracking ? kScanMs : 40));
        }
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
                app_sample_power_now();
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
    const esp_err_t irq = install_key_interrupts();
    s_irq_ready = irq == ESP_OK;
    if (!s_irq_ready) {
        ESP_LOGW(kTag, "按键中断不可用，回退扫描：%s", esp_err_to_name(irq));
    }
    if (xTaskCreate(key_task, "keys", 4096, nullptr, 3, &s_key_task) != pdPASS) {
        board_keys_prepare_sleep();
        vQueueDelete(s_queue);
        s_queue = nullptr;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void board_keys_prepare_sleep()
{
    if (!s_irq_ready) return;
    for (const auto &route : kRoutes) {
        gpio_set_intr_type(route.pin, GPIO_INTR_DISABLE);
        gpio_isr_handler_remove(route.pin);
        gpio_wakeup_disable(route.pin);
    }
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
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
