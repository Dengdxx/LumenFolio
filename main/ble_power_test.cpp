#include "ble_power_test.h"

#include <atomic>
#include <inttypes.h>

#include "board_pins.h"
#include "esp_attr.h"
#include <cstdio>
#include "esp_sleep.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"

#if CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION
#error "USB Serial/JTAG prevents the light sleep test. Set CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION=n"
#endif
#if !CONFIG_BT_CTRL_MODEM_SLEEP || !CONFIG_PM_LIGHT_SLEEP_CALLBACKS || !CONFIG_FREERTOS_USE_TICKLESS_IDLE
#error "BLE power test requires sdkconfig.blepower.defaults"
#endif

namespace {
constexpr uint32_t kRequest = 0x4c465051;
constexpr uint32_t kComplete = 0x4c465052;
constexpr char kTestName[] = "LF-Power";

struct Sample {
    int64_t elapsed_us;
    int64_t sleep_us;
    unsigned cycles;
};

RTC_NOINIT_ATTR uint32_t s_marker;
RTC_NOINIT_ATTR Sample s_idle;
RTC_NOINIT_ATTR Sample s_slow;
RTC_NOINIT_ATTR Sample s_pure;
RTC_NOINIT_ATTR Sample s_ble;
RTC_NOINIT_ATTR bool s_valid;
std::atomic<bool> s_advertising;
std::atomic<bool> s_interrupted;
TaskHandle_t s_runner;
Sample s_total;

/** @brief PM 在空闲任务临界区串行回调。剔除不足 1 ms 的短尝试，回调内禁止日志和阻塞。 */
esp_err_t IRAM_ATTR record_sleep(int64_t duration_us, void *)
{
    if (duration_us >= 1000) {
        s_total.sleep_us += duration_us;
        ++s_total.cycles;
    }
    return ESP_OK;
}

/** @brief 应用任务运行期间双核不会进入自动浅睡，采样边界只在任务上下文读取。 */
Sample measure(unsigned seconds)
{
    const Sample start = s_total;
    const int64_t begin = esp_timer_get_time();
    vTaskDelay(pdMS_TO_TICKS(seconds * 1000));
    return {esp_timer_get_time() - begin, s_total.sleep_us - start.sleep_us,
            s_total.cycles - start.cycles};
}

/** @brief 仅测试可连接广播。意外连接会污染空闲功耗，立即断开并标记该轮无效。 */
int on_gap_event(ble_gap_event *event, void *)
{
    if (event->type == BLE_GAP_EVENT_CONNECT || event->type == BLE_GAP_EVENT_ADV_COMPLETE) {
        s_interrupted.store(true);
        if (event->type == BLE_GAP_EVENT_CONNECT && event->connect.status == 0) {
            ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
    return 0;
}

void advertise(uint16_t interval)
{
    uint8_t address_type = 0;
    ble_hs_adv_fields fields = {};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = reinterpret_cast<const uint8_t *>(kTestName);
    fields.name_len = sizeof(kTestName) - 1;
    fields.name_is_complete = 1;
    ble_gap_adv_params params = {};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = params.itvl_max = interval;  // 单位 0.625 ms
    s_advertising.store(ble_hs_util_ensure_addr(0) == 0 &&
                        ble_hs_id_infer_auto(0, &address_type) == 0 &&
                        ble_gap_adv_set_fields(&fields) == 0 &&
                        ble_gap_adv_start(address_type, nullptr, BLE_HS_FOREVER, &params,
                                          on_gap_event, nullptr) == 0);
}

void start_advertising()
{
    advertise(1600);
    xTaskNotifyGive(s_runner);
}

void run_host(void *)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

}  // namespace

void ble_power_test_request()
{
    s_marker = kRequest;
    esp_restart();
}

void ble_power_test_boot()
{
    using namespace lumenfolio::board;
    esp_pm_sleep_cbs_register_config_t callbacks = {};
    callbacks.exit_cb = record_sleep;
    ESP_ERROR_CHECK(esp_pm_light_sleep_register_cbs(&callbacks));
    const auto reason = esp_reset_reason();
    if (reason == ESP_RST_POWERON) s_marker = 0;
    const bool keys = reason == ESP_RST_POWERON && !gpio_get_level(kKey1) && !gpio_get_level(kKey2);
    if (!keys && !(reason == ESP_RST_SW && s_marker == kRequest)) return;
    // 清除一次性请求，异常复位时直接恢复相框业务。
    s_marker = 0;
    s_valid = false;
    s_ble = {};
    s_idle = {};
    esp_pm_config_t config = {};
    config.max_freq_mhz = 160;
    config.min_freq_mhz = 40;
    config.light_sleep_enable = true;
    ESP_ERROR_CHECK(esp_pm_configure(&config));
    // 在初始化控制器之前测量纯浅睡，避免把 BLE 时钟开销算入基线。
    vTaskDelay(pdMS_TO_TICKS(2000));
    s_pure = measure(20);
    s_slow = {};
    ESP_ERROR_CHECK(nvs_flash_init());
    s_runner = xTaskGetCurrentTaskHandle();
    if (nimble_port_init() != ESP_OK) esp_restart();
    ble_hs_cfg.sync_cb = start_advertising;
    nimble_port_freertos_init(run_host);
    if (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000)) || !s_advertising.load()) esp_restart();
    vTaskDelay(pdMS_TO_TICKS(3000));
    s_ble = measure(40);
    s_valid = !s_interrupted.load() && ble_gap_adv_active();
    if (ble_gap_adv_stop() == 0) {
        advertise(8000);
        vTaskDelay(pdMS_TO_TICKS(2000));
        s_slow = measure(40);
        s_valid = s_valid && s_advertising.load() && !s_interrupted.load() && ble_gap_adv_active();
        if (ble_gap_adv_stop() != 0) s_valid = false;
    } else {
        s_valid = false;
    }
    if (!ble_gap_adv_active()) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        s_idle = measure(20);
    } else {
        s_valid = false;
    }
    s_marker = kComplete;
    // 通过短时深睡重新枚举 USB，RTC noinit 区保留统计，启动后恢复常规业务。
    ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup(1000000));
    esp_deep_sleep_start();
}

void ble_power_test_report(char *buf, size_t size)
{
    if (s_marker != kComplete) {
        snprintf(buf, size, "no result");
        return;
    }
    snprintf(buf, size,
             "pure elapsed_us=%" PRId64 " sleep_us=%" PRId64 " cycles=%u\n"
             "ble5000 elapsed_us=%" PRId64 " sleep_us=%" PRId64 " cycles=%u\n"
             "idle elapsed_us=%" PRId64 " sleep_us=%" PRId64 " cycles=%u\n"
             "ble1000 elapsed_us=%" PRId64 " sleep_us=%" PRId64 " cycles=%u\nadv_valid=%d\n",
             s_pure.elapsed_us, s_pure.sleep_us, s_pure.cycles,
             s_slow.elapsed_us, s_slow.sleep_us, s_slow.cycles,
             s_idle.elapsed_us, s_idle.sleep_us, s_idle.cycles,
             s_ble.elapsed_us, s_ble.sleep_us, s_ble.cycles, s_valid);
}

void ble_power_live_report(char *buf, size_t size)
{
    // 运行中的任务会阻止双核同时进入浅睡，此处读累计值不会与退出回调并发。
    const auto elapsed = esp_timer_get_time();
    snprintf(buf, size, "elapsed_us=%" PRId64 " sleep_us=%" PRId64 " cycles=%u\n",
             elapsed, s_total.sleep_us, s_total.cycles);
}
