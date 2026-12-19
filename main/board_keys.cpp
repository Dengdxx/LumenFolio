#include "board_keys.h"

#include <atomic>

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
constexpr uint32_t kAuxWakeWindowMs = 10000;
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
std::atomic<bool> s_aux_timed_out{false};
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
 * 深睡由 KEY3 唤醒时，首次按住/松开只用于唤醒并在松开后开启 10 秒窗口，
 * 窗口内第二次按下才进入短按/长按判定。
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

    // 深睡由 KEY3 唤醒时，首次按下只负责唤醒。若任务启动时键已松开，也仍把
    // 本次唤醒视作第一次按下，从当前时刻开启完整 10 秒窗口。
    bool aux_waiting_release = s_aux_wake && stable[kAuxIndex];
    bool aux_waiting_second = s_aux_wake && !stable[kAuxIndex];
    bool aux_second_candidate = false;
    bool aux_skip_window = false;
    TickType_t aux_deadline = now0 + pdMS_TO_TICKS(kAuxWakeWindowMs);
    s_aux_timed_out.store(false);

    constexpr TickType_t stable_ticks = pdMS_TO_TICKS(kStableMs);
    constexpr TickType_t long_ticks = pdMS_TO_TICKS(kAuxLongPressMs);

    bool tracking = true;
    for (;;) {
        const bool aux_pending = aux_waiting_release || aux_waiting_second;
        if (!tracking && !aux_pending && s_irq_ready) {
            wait_for_press();
        } else {
            vTaskDelay(pdMS_TO_TICKS(tracking || aux_pending ? kScanMs : 40));
        }
        tracking = false;
        const TickType_t now = xTaskGetTickCount();

        for (size_t i = 0; i < kKeyCount; ++i) {
            const bool raw = gpio_get_level(kRoutes[i].pin) == 0;
            const bool was_candidate = candidate[i];
            tracking |= raw || stable[i];
            if (raw != candidate[i]) {
                candidate[i] = raw;
                changed_at[i] = now;
            }

            if (kRoutes[i].key == BOARD_KEY_AUX && aux_waiting_second) {
                if (raw) {
                    // 第二次按下的起始沿落在窗口内即可，不因 50 ms 消抖把边界按压丢掉。
                    aux_second_candidate = true;
                } else if (!candidate[i] && !stable[i]) {
                    aux_second_candidate = false;
                }
            }

            if (candidate[i] != stable[i] && now - changed_at[i] >= stable_ticks) {
                stable[i] = candidate[i];
                if (stable[i]) {
                    pressed_at[i] = now;
                    long_fired[i] = false;
                    if (kRoutes[i].key != BOARD_KEY_AUX) {
                        if (s_aux_wake) {
                            aux_waiting_second = false;
                            aux_second_candidate = false;
                            if (aux_waiting_release) aux_skip_window = true;
                            s_aux_timed_out.store(false);
                        }
                        if (press_allowed(now)) {
                            ESP_LOGI(kTag, "%s 按下（GPIO%d）", kRoutes[i].name, kRoutes[i].pin);
                            post_event(kRoutes[i].key);
                        } else {
                            ESP_LOGI(kTag, "%s 按下但被%s忽略", kRoutes[i].name,
                                     s_locked ? "刷新锁" : "冷却窗");
                        }
                    } else if (aux_waiting_second) {
                        aux_waiting_second = false;
                        aux_second_candidate = false;
                        s_aux_timed_out.store(false);
                        ESP_LOGI(kTag, "%s 窗口内第二次按下", kRoutes[i].name);
                    }
                } else if (kRoutes[i].key == BOARD_KEY_AUX && aux_waiting_release) {
                    aux_waiting_release = false;
                    aux_second_candidate = false;
                    if (aux_skip_window) {
                        aux_skip_window = false;
                    } else {
                        aux_waiting_second = true;
                        aux_deadline = now + pdMS_TO_TICKS(kAuxWakeWindowMs);
                        ESP_LOGI(kTag, "%s 唤醒后松开，开启 %u ms 二次判定窗口",
                                 kRoutes[i].name, static_cast<unsigned>(kAuxWakeWindowMs));
                    }
                } else if (kRoutes[i].key == BOARD_KEY_AUX && !long_fired[i]) {
                    ESP_LOGI(kTag, "%s 短按", kRoutes[i].name);
                    post_event(BOARD_KEY_AUX);
                }
            }

            if (kRoutes[i].key == BOARD_KEY_AUX && stable[i] && !long_fired[i] &&
                !aux_waiting_release && !aux_waiting_second &&
                now - pressed_at[i] >= long_ticks) {
                long_fired[i] = true;
                ESP_LOGI(kTag, "%s 长按，打开蓝牙窗口", kRoutes[i].name);
                app_sample_power_now();
                board_ble_open_window();
            }

            if (raw && !was_candidate) {
                s_aux_timed_out.store(false);
            }
        }

        if (aux_waiting_second && !aux_second_candidate &&
            static_cast<int32_t>(now - aux_deadline) >= 0) {
            aux_waiting_second = false;
            s_aux_timed_out.store(true);
            ESP_LOGI(kTag, "%s 二次判定窗口已过期，等待其他交互或回睡", kRoutes[kAuxIndex].name);
            app_wake_guard();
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
    s_aux_timed_out.store(false);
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

bool board_keys_aux_wake_timed_out()
{
    return s_aux_timed_out.load();
}

void board_keys_clear_aux_wake_timeout()
{
    s_aux_timed_out.store(false);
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
