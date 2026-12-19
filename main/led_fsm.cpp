#include "led_fsm.h"

#include <algorithm>
#include <atomic>
#include <cmath>

#include "board_led.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

namespace {

constexpr const char *kTag = "led_fsm";

// 灯效时序与亮度由本模块统一控制，下列数值仍待实机标定。
constexpr uint32_t kFadeStepMs = 20;      // 50 Hz 渐变步进，避免肉眼可见阶跃
constexpr uint32_t kFastHalfMs = 160;     // 快呼吸：渐亮 160 ms，渐灭 160 ms
constexpr uint32_t kSlowHalfMs = 600;     // 慢呼吸：渐亮 600 ms，渐灭 600 ms
constexpr uint32_t kEventFadeMs = 220;    // 一次性提示渐亮/渐灭时长
constexpr uint32_t kShortHoldMs = 40;     // 短提示峰值保持
constexpr uint32_t kEventHoldMs = 200;    // 常规提示峰值保持
constexpr uint32_t kSteadyFadeMs = 280;   // 常亮切换与熄灯渐变时长
constexpr uint32_t kHoldMs = 1200;        // 电量提示总时长：约 1.2 s
constexpr uint8_t kBrightness = 32;       // 0–255，3V3 直驱单颗，先压低

constexpr uint8_t kAnomalyFlashes = 10;
constexpr uint8_t kQueueDepth = 8;

struct color { uint8_t r, g, b; };

constexpr color kOff   = {0, 0, 0};
constexpr color kWhite = {kBrightness, kBrightness, kBrightness};
constexpr color kBlue  = {0, 0, kBrightness};
constexpr color kCyan  = {0, kBrightness, kBrightness};
constexpr color kYellow = {kBrightness, kBrightness, 0};
constexpr color kGreen = {0, kBrightness, 0};
constexpr color kRed   = {kBrightness, 0, 0};
constexpr color kPurple = {kBrightness, 0, kBrightness};

// 绿（100%）到红（0%）的线性渐变。满电/低电阈值尚未标定，先按百分比直接映射。
color battery_color(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    return { static_cast<uint8_t>(kBrightness * (100 - percent) / 100),
             static_cast<uint8_t>(kBrightness * percent / 100), 0 };
}

struct event_item {
    led_event_t event;
    uint8_t percent;
};

// 出队顺序：异常 → 电量 → 其余。同档内按入队先后。
int event_rank(led_event_t event)
{
    switch (event) {
    case LED_EV_ANOMALY: return 0;
    case LED_EV_TIMEOUT: return 0;
    case LED_EV_BATTERY: return 1;
    default:             return 2;
    }
}

// 刷新与 USB 传输优先，其次无线传输、移动磁盘、Pair 等待和充电。
int state_rank(led_state_t state)
{
    switch (state) {
    case LED_STATE_EPD_BUSY:  return 0;
    case LED_STATE_USB_XFER:  return 0;
    case LED_STATE_BLE_XFER:  return 1;
    case LED_STATE_WIFI_XFER: return 1;
    case LED_STATE_USB_DISK:  return 2;
    case LED_STATE_PAIR_WAIT: return 3;
    case LED_STATE_CHARGING:  return 4;
    default:                  return 5;
    }
}

// 两级队列：s_queue 负责跨任务投递，fsm_task 每轮至多取一条放进 s_pending。
// s_pending 按优先级插入，所以后到的高优先级会排到已积压的低优先级前面。
// s_pending、s_pending_count、s_battery_percent 只由 fsm_task 读写。
// s_state_on 由调用方写、fsm_task 读，单字节不加锁。
QueueHandle_t s_queue;
TaskHandle_t s_task;
event_item s_pending[kQueueDepth];
uint8_t s_pending_count;
std::atomic<bool> s_state_on[LED_STATE_COUNT];
uint8_t s_battery_percent;
color s_current = kOff;
bool s_led_written = false;

void enqueue(const event_item &item)
{
    if (s_pending_count == kQueueDepth) {
        ESP_LOGW(kTag, "事件队列已满，丢弃 %d", item.event);
        return;
    }
    uint8_t at = s_pending_count;
    while (at > 0 && event_rank(item.event) < event_rank(s_pending[at - 1].event)) {
        s_pending[at] = s_pending[at - 1];
        --at;
    }
    s_pending[at] = item;
    ++s_pending_count;
}

bool dequeue(event_item *out)
{
    if (s_pending_count == 0) {
        return false;
    }
    *out = s_pending[0];
    --s_pending_count;
    for (uint8_t i = 0; i < s_pending_count; ++i) {
        s_pending[i] = s_pending[i + 1];
    }
    return true;
}

// 当前应显示的持续状态；都没有时返回 false。
bool active_state(led_state_t *out)
{
    bool found = false;
    led_state_t best = LED_STATE_CHARGING;
    for (int i = 0; i < LED_STATE_COUNT; ++i) {
        auto state = static_cast<led_state_t>(i);
        if (s_state_on[i] && (!found || state_rank(state) < state_rank(best))) {
            best = state;
            found = true;
        }
    }
    *out = best;
    return found;
}

color state_color(led_state_t state)
{
    switch (state) {
    case LED_STATE_PAIR_WAIT: return kWhite;
    case LED_STATE_CHARGING:  return battery_color(s_battery_percent);
    case LED_STATE_BLE_XFER:  return kBlue;
    case LED_STATE_WIFI_XFER: return kCyan;
    case LED_STATE_EPD_BUSY:  return kYellow;
    case LED_STATE_USB_DISK:  return kPurple;
    case LED_STATE_USB_XFER:  return kPurple;
    default:                  return kOff;
    }
}

bool state_is_steady(led_state_t state)
{
    return state == LED_STATE_CHARGING || state == LED_STATE_USB_DISK;
}

uint32_t state_half_ms(led_state_t state)
{
    return (state == LED_STATE_BLE_XFER || state == LED_STATE_WIFI_XFER ||
            state == LED_STATE_USB_XFER) ? kFastHalfMs : kSlowHalfMs;
}

bool same_color(color a, color b)
{
    return a.r == b.r && a.g == b.g && a.b == b.b;
}

uint8_t ease_channel(uint8_t from, uint8_t to, float t)
{
    const float v = static_cast<float>(from) + (static_cast<float>(to) - static_cast<float>(from)) * t;
    const long rounded = lroundf(v);
    if (rounded < 0) return 0;
    if (rounded > 255) return 255;
    return static_cast<uint8_t>(rounded);
}

void show(color c)
{
    if (s_led_written && same_color(s_current, c)) {
        return;
    }
    board_led_set(c.r, c.g, c.b);
    s_current = c;
    s_led_written = true;
}

/**
 * @brief 用 S 曲线在 duration_ms 内把当前灯色平滑渐变到 target。
 *
 * 持续状态或空闲熄灭期间允许被新事件或更高优先级状态在 20 ms 步界打断，
 * 后续动画直接从 s_current 继续衔接，保证全程无亮度突变。
 */
bool fade_to(color target, uint32_t duration_ms, bool interruptible = false,
             bool expect_state = false, led_state_t expected = LED_STATE_CHARGING)
{
    if (s_led_written && same_color(s_current, target)) {
        return true;
    }
    const color start = s_current;
    const uint32_t steps = std::max<uint32_t>(1, duration_ms / kFadeStepMs);
    constexpr float kPi = 3.14159265f;
    for (uint32_t step = 1; step <= steps; ++step) {
        if (interruptible) {
            if (uxQueueMessagesWaiting(s_queue) > 0) {
                return false;
            }
            led_state_t now;
            const bool has_state = active_state(&now);
            if (expect_state ? (!has_state || now != expected) : has_state) {
                return false;
            }
        }
        const float ratio = 0.5f * (1.0f - cosf(kPi * static_cast<float>(step) / static_cast<float>(steps)));
        show({ease_channel(start.r, target.r, ratio),
              ease_channel(start.g, target.g, ratio),
              ease_channel(start.b, target.b, ratio)});
        vTaskDelay(pdMS_TO_TICKS(kFadeStepMs));
    }
    return true;
}

// 播一个一次性灯语。期间新到的事件只入队，播完再出。
void play(const event_item &item)
{
    switch (item.event) {
    case LED_EV_ANOMALY:
        for (uint8_t n = 0; n < kAnomalyFlashes; ++n) {
            fade_to(kRed, kFastHalfMs);
            fade_to(kOff, kFastHalfMs);
        }
        break;
    case LED_EV_BATTERY: {
        s_battery_percent = item.percent;
        const uint32_t hold_ms = kHoldMs > 2 * kEventFadeMs ? (kHoldMs - 2 * kEventFadeMs) : kEventHoldMs;
        fade_to(battery_color(item.percent), kEventFadeMs);
        vTaskDelay(pdMS_TO_TICKS(hold_ms));
        fade_to(kOff, kEventFadeMs);
        break;
    }
    case LED_EV_NO_IMAGE:
        fade_to(kYellow, 100);
        vTaskDelay(pdMS_TO_TICKS(kShortHoldMs));
        fade_to(kOff, 140);
        break;
    case LED_EV_BLE_CONNECTED:
    case LED_EV_WIFI_CONNECTED:
    case LED_EV_DONE:
    case LED_EV_TIMEOUT: {
        const color c = (item.event == LED_EV_BLE_CONNECTED || item.event == LED_EV_WIFI_CONNECTED) ? kWhite
                      : item.event == LED_EV_DONE ? kGreen
                      : kRed;
        fade_to(c, kEventFadeMs);
        vTaskDelay(pdMS_TO_TICKS(kEventHoldMs));
        fade_to(kOff, kEventFadeMs);
        break;
    }
    }
}

// 持续状态的一个节拍：常亮平滑过渡并保持，呼吸态则渐亮渐灭。
void beat(led_state_t state)
{
    if (state_is_steady(state)) {
        if (!fade_to(state_color(state), kSteadyFadeMs, true, true, state)) {
            return;
        }
        // WS2812 锁存颜色，下一次状态变化或事件投递才需要运行。
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        return;
    }
    const uint32_t half = state_half_ms(state);
    if (!fade_to(state_color(state), half, true, true, state)) {
        return;
    }
    fade_to(kOff, half, true, true, state);
}

void fsm_task(void *)
{
    show(kOff);
    for (;;) {
        event_item item;
        if (xQueueReceive(s_queue, &item, 0) == pdTRUE) {
            enqueue(item);
        }

        if (dequeue(&item)) {
            play(item);
            continue;
        }

        led_state_t state;
        if (active_state(&state)) {
            beat(state);
        } else {
            if (fade_to(kOff, kSteadyFadeMs, true, false)) {
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            }
        }
    }
}

}  // namespace

esp_err_t led_fsm_init(void)
{
    if (s_queue != nullptr) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(board_led_init(), kTag, "LED");

    s_queue = xQueueCreate(kQueueDepth, sizeof(event_item));
    if (s_queue == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    /* 优先级高于 display_task(5)：每次仅算 1 帧颜色并通过 RMT 硬件发送（~0.33 ms），避免刷屏解压时 50 Hz 渐变卡暗。 */
    if (xTaskCreate(fsm_task, "led_fsm", 3072, nullptr, 6, &s_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t led_fsm_suspend(void)
{
    if (s_task == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    vTaskSuspend(s_task);
    // 任务停住时可能刚写完一帧颜色，这里补一帧黑，保证睡着时灯是灭的。
    s_current = kOff;
    s_led_written = false;
    return board_led_set(0, 0, 0);
}

esp_err_t led_event_post(led_event_t event, uint8_t percent)
{
    if (s_queue == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    const event_item item = { event, percent };
    if (!s_task || xQueueSend(s_queue, &item, 0) != pdTRUE) return ESP_ERR_NO_MEM;
    xTaskNotifyGive(s_task);
    return ESP_OK;
}

esp_err_t led_state_set(led_state_t state, bool on)
{
    if (s_queue == nullptr || state >= LED_STATE_COUNT) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_state_on[state].exchange(on) != on && s_task) xTaskNotifyGive(s_task);
    return ESP_OK;
}
