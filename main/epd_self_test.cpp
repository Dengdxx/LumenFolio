#include "epd_self_test.h"

#include "board_init.h"
#include "board_pins.h"
#include "driver/gpio.h"
#include "epd709.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "status.h"

namespace {

constexpr const char *kTag = "epd_selftest";
constexpr int kInitAttempts = 3;

void power_cycle_panel()
{
    // 先释放面板控制脚，再断 3V3_EXT，避免经 ESD 二极管倒灌。
    epdParkBus();
    gpio_set_level(lumenfolio::board::kPeriphPowerEn, 0);
    vTaskDelay(pdMS_TO_TICKS(1000));
}

bool init_panel()
{
    for (int attempt = 1; attempt <= kInitAttempts; ++attempt) {
        ESP_LOGW(kTag, "EPD 初始化，第 %d/%d 次", attempt, kInitAttempts);
        board_power_rail_on();
        if (initEPD() == DONE) {
            ESP_LOGI(kTag, "EPD 初始化成功");
            return true;
        }
        ESP_LOGE(kTag, "EPD 初始化失败");
        power_cycle_panel();
    }
    return false;
}

}  // namespace

[[noreturn]] void epd_self_test_run()
{
    ESP_LOGW(kTag, "上电 EPD 自检：全屏绿 + 六色条");
    if (!init_panel()) {
        ESP_LOGE(kTag, "EPD 连续初始化失败，停在测试模式");
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    ESP_LOGW(kTag, "刷全屏绿（0x%02X）", GREEN);
    epdDisplayColor(GREEN);
    ESP_LOGW(kTag, "全屏绿已发出，观察 15 s；随后刷六色条");
    vTaskDelay(pdMS_TO_TICKS(15000));

    const uint8_t status = epdDisplayColorBar();
    if (status == DONE) {
        ESP_LOGW(kTag, "六色条刷新完成：黑/蓝/绿/红/黄/白");
    } else {
        ESP_LOGE(kTag, "六色条刷新失败：status=%u", static_cast<unsigned>(status));
    }

    // 保持 3V3_EXT 和面板供电，方便用万用表逐点测量。
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        ESP_LOGI(kTag, "测试模式保持中，面板供电未关闭");
    }
}
