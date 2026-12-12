#include "key_self_test.h"

#include "board_init.h"
#include "board_pins.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {

constexpr const char *kTag = "key_selftest";
constexpr uint32_t kPollMs = 10;
constexpr uint32_t kStableMs = 30;
constexpr size_t kKeyCount = 3;

struct key_probe {
    gpio_num_t pin;
    const char *name;
};

constexpr key_probe kProbes[kKeyCount] = {
    {lumenfolio::board::kKey1, "KEY1/GPIO3"},
    {lumenfolio::board::kKey2, "KEY2/GPIO18"},
    {lumenfolio::board::kKey3, "KEY3/GPIO8"},
};

}  // namespace

[[noreturn]] void key_self_test_run()
{
    board_gpio_init();
    ESP_LOGW(kTag, "按键自检：逐个按一下，串口会打印实际拉低的 GPIO");
    for (size_t i = 0; i < kKeyCount; ++i) {
        ESP_LOGI(kTag, "%s 初始电平=%d（1=松开，0=按下）",
                 kProbes[i].name, gpio_get_level(kProbes[i].pin));
    }

    bool stable[kKeyCount] = {};
    bool candidate[kKeyCount] = {};
    TickType_t changed_at[kKeyCount] = {};
    for (size_t i = 0; i < kKeyCount; ++i) {
        stable[i] = candidate[i] = gpio_get_level(kProbes[i].pin) == 0;
        changed_at[i] = xTaskGetTickCount();
    }

    for (;;) {
        const TickType_t now = xTaskGetTickCount();
        for (size_t i = 0; i < kKeyCount; ++i) {
            const bool raw = gpio_get_level(kProbes[i].pin) == 0;
            if (raw != candidate[i]) {
                candidate[i] = raw;
                changed_at[i] = now;
            }
            if (candidate[i] != stable[i] &&
                now - changed_at[i] >= pdMS_TO_TICKS(kStableMs)) {
                stable[i] = candidate[i];
                ESP_LOGW(kTag, "%s %s", kProbes[i].name, stable[i] ? "按下" : "释放");
            }
        }
        vTaskDelay(pdMS_TO_TICKS(kPollMs));
    }
}
