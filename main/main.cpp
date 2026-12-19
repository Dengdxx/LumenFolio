#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <utility>

#include "app.h"
#include "cJSON.h"
#include "esp_random.h"
#include "console.h"
#include "board_ble.h"
#ifdef LUMEN_BLE_POWER_TEST
#include "ble_power_test.h"
#endif
#include "board_i2c.h"
#include "board_init.h"
#include "board_keys.h"
#include "board_pins.h"
#include "board_power.h"
#include "power_policy.h"
#include "environment_filter.h"
#include "esp_rtc_time.h"
#include "board_sd.h"
#include "playlist.h"
#include "widget.h"
#include "bulletin.h"
#include "weather.h"
#include "board_sleep.h"
#include "board_wifi.h"
#include "device_name.h"
#include "device_name_http.h"
#include "device_status.h"
#include "display_reference.h"
#include "embedded_frame.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_attr.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "led_fsm.h"
#include "ota_update.h"
#include "shtc3.h"
#include "nvs.h"
#include "nvs_flash.h"

#if !CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC
#error "Select external memory for mbedTLS in sdkconfig (CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y)"
#endif
#include "ota_service.h"
#include "epd709.h"
#include "epd_fb.h"
#include "epd_frame.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "esp_private/sleep_cpu.h"
#include "factory_reset.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "status.h"
#include "storage_name.h"
#include "usb_disk.h"
#include "wifi_config.h"
#ifdef LUMEN_EPD_SELF_TEST
#include "epd_self_test.h"
#endif
#ifdef LUMEN_KEY_SELF_TEST
#include "key_self_test.h"
#endif

namespace {

constexpr const char *kTag = "LumenFolio";

// 空闲多久进深睡：取 2 分钟，既足够蓝牙/Wi-Fi 交互，也严格短于 5 分钟轮播周期，避免轮播永远抢在睡眠前重置计时。
// 定时唤醒且仅执行自动轮播/防残影补刷、未发生人工操作时，刷完后宽限 15 秒即回睡。
constexpr uint32_t kIdleSleepMs = 2 * 60 * 1000;
constexpr uint32_t kTimerAutoSleepMs = 15 * 1000;

constexpr size_t kDisplayQueueSize = 8;
constexpr size_t kTransferHistory = 16;

/** @brief 本次开机的上传结果。HTTP 与显示任务在锁内发布或读取，活动记录优先保留。 */
enum class transfer_stage { queued, spi, done, failed };
struct transfer_status {
    uint32_t id;
    transfer_stage stage;
    const char *message;
};
std::mutex s_transfer_mutex;
transfer_status s_transfers[kTransferHistory];
uint32_t s_last_transfer_id;

bool transfer_active(transfer_stage stage)
{
    return stage == transfer_stage::queued || stage == transfer_stage::spi;
}

void update_transfer(uint32_t id, transfer_stage stage, const char *message)
{
    if (id == 0) return;
    std::lock_guard lock(s_transfer_mutex);
    for (auto &record : s_transfers) {
        if (record.id == id && transfer_active(record.stage)) {
            record.stage = stage;
            record.message = message;
            return;
        }
    }
}

// 仅在 DRF 波形等待阶段允许降频。引脚保持和面板供电仍需维持到 POF 完成。
std::atomic<bool> s_panel_wait;

/** @brief 驱动已发出 DRF，此时面板波形仍在运行，上传结果可先交付。 */
void transfer_refresh_started(void *context)
{
    update_transfer(*static_cast<const uint32_t *>(context), transfer_stage::done, "画面已送达面板");
    s_panel_wait = true;
    app_wake_guard();
}

// 最近一次显示到第几张。放进 RTC 内存，深睡唤醒后接着上一张，不会跳回第一张。
RTC_DATA_ATTR int s_frame_index;

// TP4056 边沿和周期采样共同更新外部供电状态。
std::atomic<bool> s_plugged;
namespace power = lumenfolio::power;
std::atomic<power::Level> s_level{power::Level::normal};
RTC_DATA_ATTR bool s_shutdown_latched;
// 沿用 power/shut_scr 的 0、1 兼容旧版本。普通文件名同时是最后成功的轮播游标。
enum Screen : int32_t { Normal = 0, Shutdown = 1, Refreshing = 2, ShuttingDown = 3, StorageNotice = 4, Diagnostic = 5, RefreshingFrame = 6 };
using LastFrame = lumenfolio::storage::FrameReference;
RTC_DATA_ATTR Screen s_screen;
std::atomic<Screen> s_visible_screen{Normal};
LastFrame s_last_frame{}; // 启动阶段读入，随后仅显示任务更新。
std::atomic<bool> s_restore_requested{false};
std::atomic<bool> s_factory_screen_attempted{false};
bool s_nvs_ready = false;

/** @brief 显示任务发布的状态，供电源守护与命令入口读取。 */
enum class display_state { starting, idle, busy, dead };
std::atomic<display_state> s_display_state = display_state::starting;
std::atomic<unsigned> s_alloc_failures{0};
std::atomic<const char *> s_last_result{"-"};   // 最近一次刷屏的结果，指向字符串常量
lumenfolio::board_sleep::wake_info s_wake;  // 本次启动的唤醒来源，开机时填一次
int64_t s_idle_since_us;           // 上一次有命令的时刻
volatile bool s_sleep_requested;   // 控制台要求立刻睡
volatile bool s_sleep_hold;        // 本次开机不自动睡（台面调试用）
std::atomic<int> s_frame_transfer_count{0}; // 正在处理的画面请求计数（HTTP 任务与缩略图后台任务共用）
std::atomic<int> s_display_submit_count{0}; // post_display 从维护检查到入队的窗口
std::atomic<bool> s_interactive_wake{true}; // 发生按键/HTTP/BLE 交互时按完整空闲窗等待，否则定时任务完成即速睡
std::atomic<bool> s_going_to_sleep{false};
std::atomic<bool> s_factory_reset_active{false};
std::atomic<bool> s_storage_maintenance_active{false};
std::atomic<bool> s_boot_reset_pending{false};
std::atomic<uint32_t> s_storage_generation{0};
std::atomic<uint32_t> s_gallery_version{0};
std::atomic<uint32_t> s_usb_revision{0};
std::mutex s_frame_mutex;
char s_pending_name[BOARD_SD_FRAME_NAME_BYTES]{};
int64_t s_refresh_start_us = 0;
int s_refresh_seconds = 35;

/** @brief 用作用域覆盖天气、解码、送屏和失败返回，时间只统计面板刷新阶段。 */
struct PendingDisplay {
    explicit PendingDisplay(const char *name)
    {
        std::lock_guard lock(s_frame_mutex);
        strlcpy(s_pending_name, name, sizeof(s_pending_name));
        app_status_changed();
    }
    ~PendingDisplay()
    {
        std::lock_guard lock(s_frame_mutex);
        s_pending_name[0] = 0;
        s_refresh_start_us = 0;
    }
};
std::mutex s_storage_mutex;
bool s_factory_reset_wifi_active = false;
std::mutex s_sensor_mutex;
// 热惯性跨深睡保留，平滑器只在本次启动有效。两者由 s_sensor_mutex 串行保护。
RTC_DATA_ATTR lumenfolio::environment::ThermalState s_thermal;
lumenfolio::environment::Filter s_environment;
TaskHandle_t s_env_task = nullptr;
TaskHandle_t s_power_task = nullptr;
TaskHandle_t s_guard_task = nullptr;
TaskHandle_t s_hotplug_task = nullptr;
bool s_hotplug_irq_installed = false;
TaskHandle_t s_serial_task = nullptr;
SemaphoreHandle_t s_serial_console_stopped = nullptr;
std::atomic<bool> s_serial_console_stop_requested{false};
std::atomic<bool> s_serial_console_resume_pending{false};

extern "C" bool storage_write_locked_for_ota()
{
    // OTA 在状态锁内复核；显示任务持存储锁读取 OTA 状态，反向只能尝试加锁。
    std::unique_lock lock(s_storage_mutex, std::try_to_lock);
    return !lock || s_going_to_sleep || s_display_state == display_state::busy ||
           app_storage_maintenance_active() || app_factory_reset_in_progress();
}

bool ota_writing()
{
    otaStatus_t status = {};
    otaUpdateGetStatus(&status);
    return status.phase == otaReceiving || status.phase == otaRebootPending;
}

const char *display_state_name()
{
    switch (s_display_state) {
    case display_state::starting: return "starting";
    case display_state::idle:     return "idle";
    case display_state::busy:     return "busy";
    default:                      return "dead";
    }
}

/** @brief 往缓冲末尾追加一行，装不下就丢掉这一段。 */
void append(char *buf, size_t size, size_t *used, const char *fmt, ...)
{
    if (*used + 1 >= size) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    const int written = vsnprintf(buf + *used, size - *used, fmt, args);
    va_end(args);
    if (written > 0 && static_cast<size_t>(written) < size - *used) {
        *used += static_cast<size_t>(written);
    }
}

const char *charge_name(board_charge_t charge)
{
    switch (charge) {
    case BOARD_CHARGE_CHARGING: return "充电中";
    case BOARD_CHARGE_FULL:     return "已充满";
    case BOARD_CHARGE_IDLE:     return "未接充电";
    default:                    return "未知";
    }
}

constexpr uint32_t kPowerNotifyEdge = 1U << 0;
constexpr uint32_t kPowerNotifyNow  = 1U << 1;
constexpr uint32_t kPowerNotifySchedule = 1U << 2;
constexpr uint32_t kPowerNotifyAll = kPowerNotifyEdge | kPowerNotifyNow | kPowerNotifySchedule;
constexpr int kShutdownUnlockMv = 3700;
constexpr int kDefaultChargeDropMv = 140;
constexpr int kMinChargeDropMv = 60;
constexpr int kMaxChargeDropMv = 300;
// 高于 4100 mV 已接近 TP4056 4.20 V 恒压限幅，插拔压差不再反映恒流内阻压降。
constexpr int kCcLearnCeilingMv = 4100;

int32_t power_nvs_read(const char *key, int32_t fallback)
{
    if (!s_nvs_ready) return fallback;
    nvs_handle_t handle = 0;
    if (nvs_open("power", NVS_READONLY, &handle) != ESP_OK) return fallback;
    int32_t value = fallback;
    (void)nvs_get_i32(handle, key, &value);
    nvs_close(handle);
    return value;
}

bool power_nvs_write(const char *key, int32_t value)
{
    if (!s_nvs_ready) return false;
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open("power", NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        int32_t current = 0;
        if (nvs_get_i32(handle, key, &current) != ESP_OK || current != value) {
            err = nvs_set_i32(handle, key, value);
            if (err == ESP_OK) err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err != ESP_OK) ESP_LOGE(kTag, "保存 %s 失败: %s", key, esp_err_to_name(err));
    return err == ESP_OK;
}

/** @brief 写屏前先记录意图，断电后即使无法读取面板，也能识别未完成的刷新。 */
void mark_screen(Screen state)
{
    s_screen = state;
    s_visible_screen.store(state);
    if (!power_nvs_write("shut_scr", state) && !power_nvs_write("shut_scr", state)) {
        ESP_LOGE(kTag, "屏幕状态 %d 未持久化，断电后可能需要手动刷新", int(state));
        led_event_post(LED_EV_ANOMALY, 0);
    }
}

/** @brief NVS 对整个版本化 blob 做校验，避免文件名、卡号与位置分开提交。 */
void remember_frame(const char *name, int index)
{
    std::lock_guard lock(s_frame_mutex);
    LastFrame next{board_sd_serial(), widget_dynamic(name) ? widget_day() : 0,
                   static_cast<uint32_t>(std::max(index, 0)), {}};
    strlcpy(next.name, name, sizeof(next.name));
    if (memcmp(&s_last_frame, &next, sizeof(next))) {
        nvs_handle_t handle = 0;
        esp_err_t err = nvs_open("power", NVS_READWRITE, &handle);
        if (err == ESP_OK) {
            err = nvs_set_blob(handle, "frame_v1", &next, sizeof(next));
            if (err == ESP_OK) err = nvs_commit(handle);
            nvs_close(handle);
        }
        if (err != ESP_OK) {
            ESP_LOGE(kTag, "保存画面位置失败，保留待恢复标记: %s", esp_err_to_name(err));
            return;
        }
        s_last_frame = next;
    }
    mark_screen(Normal);
}

/** @brief 校验文件引用，旧固件缺少待刷记录时返回空引用。 */
LastFrame read_frame_reference(const char *key)
{
    LastFrame loaded{};
    nvs_handle_t handle = 0;
    size_t size = sizeof(loaded);
    if (nvs_open("power", NVS_READONLY, &handle) == ESP_OK) {
        const auto err = nvs_get_blob(handle, key, &loaded, &size);
        nvs_close(handle);
        if (err != ESP_OK || size != sizeof(loaded) || loaded.name[sizeof(loaded.name) - 1] ||
            loaded.index > INT32_MAX || strpbrk(loaded.name, "/\\:")) loaded = {};
    }
    return loaded;
}

/** @brief 先提交目标再发布刷新标记。只有 RefreshingFrame 能消费该记录，正常完成后旧目标自动失效。 */
void begin_frame_refresh(const char *name)
{
    LastFrame pending{board_sd_serial(), 0, 0, {}};
    strlcpy(pending.name, name, sizeof(pending.name));
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open("power", NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, "pending_frame", &pending, sizeof(pending));
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }
    if (err != ESP_OK) ESP_LOGW(kTag, "无法保存待刷目标：%s", esp_err_to_name(err));
    mark_screen(err == ESP_OK ? RefreshingFrame : Refreshing);
}

/** @brief 挂卡并加载轮播设置后按名字重定位，旧下标只用于原件丢失后的后继选择。 */
void resume_frame()
{
    const LastFrame loaded = read_frame_reference("frame_v1");
    {
        std::lock_guard lock(s_frame_mutex);
        s_last_frame = loaded;
    }
    const int frame_count = playlist_frame_count();
    const bool same_card = loaded.card == board_sd_serial();
    const int index = same_card && loaded.name[0] ? playlist_frame_index(loaded.name) : -1;
    if (index >= 0) {
        s_frame_index = index;
        playlist_resume(loaded.name, loaded.day);
        ESP_LOGI(kTag, "恢复游标 %s idx=%d screen=%d", loaded.name, index, int(s_screen));
    } else if (loaded.name[0]) {
        s_frame_index = same_card && frame_count ? loaded.index % frame_count : 0;
        playlist_resume("", 0);
    }
    const bool missing = loaded.name[0] && index < 0 && frame_count > 0;
    const bool notice = s_screen == StorageNotice && !frame_count;
    s_restore_requested.store(!notice && (s_screen != Normal || missing));
}

extern const uint8_t s_shutdown_frame_start[] asm("_binary_shutdown_frame_bin_start");
extern const uint8_t s_shutdown_frame_end[] asm("_binary_shutdown_frame_bin_end");
extern const uint8_t s_factory_reset_frame_start[] asm("_binary_factory_reset_frame_bin_start");
extern const uint8_t s_factory_reset_frame_end[] asm("_binary_factory_reset_frame_bin_end");

void IRAM_ATTR charge_edge_isr(void *context)
{
    BaseType_t woken = pdFALSE;
    xTaskNotifyFromISR(static_cast<TaskHandle_t>(context), kPowerNotifyEdge, eSetBits, &woken);
    if (woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

void install_charge_edge_watch(TaskHandle_t target)
{
    const esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "充电中断服务不可用：%s", esp_err_to_name(err));
        return;
    }
    for (gpio_num_t pin : {lumenfolio::board::kPowerChgStat, lumenfolio::board::kPowerFullStat}) {
        gpio_set_intr_type(pin, GPIO_INTR_ANYEDGE);
        gpio_isr_handler_add(pin, charge_edge_isr, target);
    }
}

void IRAM_ATTR sd_card_edge_isr(void *context)
{
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(static_cast<TaskHandle_t>(context), &woken);
    if (woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

esp_err_t install_sd_card_edge_watch(TaskHandle_t target)
{
    if (target == nullptr) return ESP_ERR_INVALID_ARG;
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    const gpio_num_t pin = lumenfolio::board::kSdCardDetect;
    err = gpio_set_intr_type(pin, GPIO_INTR_ANYEDGE);
    if (err == ESP_OK) err = gpio_isr_handler_add(pin, sd_card_edge_isr, target);
    if (err == ESP_OK) {
        err = gpio_intr_enable(pin);
        if (err != ESP_OK) gpio_isr_handler_remove(pin);
    }
    s_hotplug_irq_installed = err == ESP_OK;
    return err;
}

void remove_sd_card_edge_watch()
{
    if (!s_hotplug_irq_installed) return;
    const gpio_num_t pin = lumenfolio::board::kSdCardDetect;
    gpio_intr_disable(pin);
    gpio_isr_handler_remove(pin);
    gpio_set_intr_type(pin, GPIO_INTR_DISABLE);
    s_hotplug_irq_installed = false;
}

bool external_power()
{
    return board_power_charge() != BOARD_CHARGE_IDLE || usb_serial_jtag_is_connected() ||
           usb_disk_active();
}

/** @brief 关机、保护边界附近复测，三组中位数抑制短时跌落。 */
esp_err_t read_power(board_power_sample_t &sample)
{
    esp_err_t result = board_power_read(&sample);
    if (result != ESP_OK || sample.charge != BOARD_CHARGE_IDLE || sample.percent > 21) return result;
    board_power_sample_t second = {}, third = {};
    result = board_power_read(&second);
    if (result != ESP_OK) return result;
    result = board_power_read(&third);
    if (result != ESP_OK) return result;
    if (sample.millivolts > second.millivolts) std::swap(sample, second);
    if (second.millivolts > third.millivolts) std::swap(second, third);
    if (sample.millivolts < second.millivolts) sample = second;
    sample.charge = board_power_charge();
    return ESP_OK;
}

bool quiet_for_power()
{
    const auto display = s_display_state.load();
    if (display != display_state::idle && display != display_state::dead) return false;
    otaStatus_t ota = {};
    otaUpdateGetStatus(&ota);
    return ota.phase == otaIdle &&
           !weather_busy() &&
           !s_factory_reset_active.load() && !s_storage_maintenance_active.load() &&
           !app_frame_worker_busy() &&
           s_frame_transfer_count.load() == 0 && !app_storage_transfer_pending();
}

board_charge_t s_last_charge = BOARD_CHARGE_UNKNOWN;
int s_last_percent = -1;
power::LowBatteryCheck s_low_battery;
std::atomic<bool> s_confirm_low{false};
int s_charge_drop_mv = kDefaultChargeDropMv;
int s_pre_charge_mv = 0;
uint8_t s_pre_charge_percent = 0;
int64_t s_pre_charge_us = 0;
int s_last_charging_mv = 0;
int s_charging_floor_percent = -1;

// 由 s_sensor_mutex 串行保护。只复用最近一次空载样本，充电边沿始终重新采集。
int64_t s_quiet_sample_us = 0;
esp_pm_lock_handle_t s_sampling_lock = nullptr;

#if CONFIG_PM_ENABLE && CONFIG_BT_CTRL_MODEM_SLEEP
esp_pm_lock_handle_t s_awake_lock = nullptr;

// 浅睡的 CPU 上下文要求连续的 retention DMA 内存，须在无线和任务栈分配前预留。
// 启动阶段持有满频锁，守护任务接管后才允许自动浅睡。
esp_err_t init_auto_sleep()
{
    esp_err_t err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "frame", &s_awake_lock);
    if (err != ESP_OK) return err;
    err = esp_pm_lock_acquire(s_awake_lock);
    if (err == ESP_OK) {
        esp_pm_config_t config = {};
        config.max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
        config.min_freq_mhz = 40;
        config.light_sleep_enable = true;
        err = esp_pm_configure(&config);
        if (err == ESP_OK) return ESP_OK;
        esp_pm_lock_release(s_awake_lock);
    }
    esp_pm_lock_delete(s_awake_lock);
    s_awake_lock = nullptr;
    return err;
}
#endif

/** @brief 基于 TP4056 插拔压差自学习结果修正充电期间电量百分比，不写死电池容量。 */
void apply_charge_compensation(board_power_sample_t &sample, bool quiet)
{
    const int64_t now_us = esp_timer_get_time();
    if (sample.charge == BOARD_CHARGE_FULL) {
        sample.percent = 100;
        s_charging_floor_percent = 100;
        s_last_charging_mv = 0;
        return;
    }
    if (sample.charge == BOARD_CHARGE_CHARGING) {
        if (s_last_charge == BOARD_CHARGE_IDLE && s_pre_charge_mv > 0) {
            s_charging_floor_percent = s_pre_charge_percent;
            if (s_pre_charge_mv < kCcLearnCeilingMv &&
                now_us - s_pre_charge_us < 10LL * 60 * 1000000 &&
                sample.millivolts > s_pre_charge_mv + 40) {
                const int delta = std::clamp(sample.millivolts - s_pre_charge_mv, kMinChargeDropMv, kMaxChargeDropMv);
                s_charge_drop_mv = (s_charge_drop_mv * 2 + delta) / 3;
                power_nvs_write("chg_drop_mv", s_charge_drop_mv);
                ESP_LOGI(kTag, "TP4056 充电抬升学习：+%d mV -> 补偿 %d mV", delta, s_charge_drop_mv);
            }
        }
        const int comp_mv = std::max(0, sample.millivolts - s_charge_drop_mv);
        uint8_t est = board_power_percent(comp_mv);
        if (s_charging_floor_percent >= 0 && est < s_charging_floor_percent) {
            est = static_cast<uint8_t>(s_charging_floor_percent);
        }
        // CHRG# 仍有效时未达截止电流，最高显示 99%，仅 STDBY# 充满后才显示 100%。
        if (est >= 100) est = 99;
        s_charging_floor_percent = est;
        sample.percent = est;
        s_last_charging_mv = sample.millivolts;
        return;
    }
    if (sample.charge == BOARD_CHARGE_IDLE) {
        if (s_last_charge == BOARD_CHARGE_CHARGING && s_last_charging_mv > 0 &&
            sample.millivolts < kCcLearnCeilingMv && s_last_charging_mv > sample.millivolts + 40) {
            const int delta = std::clamp(s_last_charging_mv - sample.millivolts, kMinChargeDropMv, kMaxChargeDropMv);
            s_charge_drop_mv = (s_charge_drop_mv * 2 + delta) / 3;
            power_nvs_write("chg_drop_mv", s_charge_drop_mv);
            ESP_LOGI(kTag, "TP4056 拔电回落学习：-%d mV -> 补偿 %d mV", delta, s_charge_drop_mv);
        }
        s_charging_floor_percent = -1;
        s_last_charging_mv = 0;
        if (quiet) {
            s_pre_charge_mv = sample.millivolts;
            s_pre_charge_percent = sample.percent;
            s_pre_charge_us = now_us;
        }
    }
}

void publish_power(const board_power_sample_t &sample, bool valid)
{
    deviceStatusSetPower(sample);

    // 插着电就一直显示电量色；电量变化超过 5% 才重播一次，避免周期采样频闪。
    const bool plugged = sample.charge == BOARD_CHARGE_CHARGING ||
                         sample.charge == BOARD_CHARGE_FULL;
    const bool just_plugged = plugged && s_last_charge != BOARD_CHARGE_CHARGING &&
                              s_last_charge != BOARD_CHARGE_FULL;
    const bool moved = plugged && s_last_percent >= 0 &&
                       std::abs(static_cast<int>(sample.percent) - s_last_percent) >= 5;
    if (s_nvs_ready && plugged && (moved || just_plugged || sample.charge != s_last_charge)) {
        power_nvs_write("charge_hint", (sample.millivolts << 8) | sample.percent);
    } else if (s_nvs_ready && !plugged && s_last_charge != BOARD_CHARGE_IDLE) {
        power_nvs_write("charge_hint", 0);
    }
    if (s_last_percent < 0 || just_plugged || moved) {
        led_event_post(LED_EV_BATTERY, sample.percent);
        s_last_percent = sample.percent;
    }
    led_state_set(LED_STATE_CHARGING, plugged);
    const bool ext = plugged || usb_serial_jtag_is_connected() || usb_disk_active();
    s_low_battery.observe(sample.percent, ext, valid, esp_timer_get_time());
    const bool pending = s_low_battery.strikes == 1;
    if (!s_confirm_low.exchange(pending) && pending) {
        ESP_LOGW(kTag, "首次低电 %u%%，等待独立空载复测", static_cast<unsigned>(sample.percent));
        app_reschedule_power();
    }
    const auto level = power::classify(
        sample.percent, ext, false, power::shutdown_confirmed(s_low_battery.strikes, ext));
    const bool level_changed = s_level.exchange(level) != level;
    deviceStatusSetWifiIdleMs(ext ? 0 : (level == power::Level::protect ? 3000 : 10000));
    const bool changed = s_plugged.exchange(plugged) != plugged;
    if (changed) usb_disk_notify_config_changed();
    if (changed || level_changed || moved) app_status_changed();
    if ((level_changed || changed) && level != power::Level::shutdown) board_ble_refresh_advertising();
    if (changed && plugged && s_display_state == display_state::idle && s_visible_screen != Normal &&
        s_visible_screen != StorageNotice) {
        s_restore_requested.store(true);
        app_wake_display();
    }
    s_last_charge = sample.charge;
    if (changed || level_changed || level == power::Level::shutdown) app_wake_guard();

    ESP_LOGI(kTag, "电池 %d mV（%u%%），%s", sample.millivolts,
             static_cast<unsigned>(sample.percent), charge_name(sample.charge));
}

esp_err_t sample_power_sync(bool force = false)
{
    std::lock_guard lock(s_sensor_mutex);
    if (s_going_to_sleep.load()) return ESP_ERR_INVALID_STATE;
    if (!force && s_quiet_sample_us && esp_timer_get_time() - s_quiet_sample_us < 2000000 &&
        board_power_charge() == s_last_charge) return ESP_OK;

    board_power_sample_t sample = {};
    if (s_sampling_lock) esp_pm_lock_acquire(s_sampling_lock);
    const bool quiet = quiet_for_power() && !board_wifi_active();
    const esp_err_t result = read_power(sample);
    if (s_sampling_lock) esp_pm_lock_release(s_sampling_lock);
    if (result != ESP_OK) {
        ESP_LOGW(kTag, "电池采样失败");
        return result;
    }
    const bool valid = quiet && quiet_for_power() && !board_wifi_active();
    s_quiet_sample_us = valid ? esp_timer_get_time() : 0;
    if (!valid && sample.charge == BOARD_CHARGE_IDLE) {
        board_power_sample_t previous = {};
        if (deviceStatusPower(&previous)) sample.percent = previous.percent;
    }
    apply_charge_compensation(sample, valid);
    publish_power(sample, valid);
    return ESP_OK;
}

void power_task(void *)
{
    install_charge_edge_watch(xTaskGetCurrentTaskHandle());
    esp_err_t result = ESP_OK;
    if (s_last_charge == BOARD_CHARGE_UNKNOWN || board_power_charge() != s_last_charge) {
        result = sample_power_sync(true);
    }
    for (;;) {
        const uint32_t wait_ms = (s_confirm_low.load() && !s_plugged)
            ? power::kLowConfirmDelayMs
            : ((s_plugged || result != ESP_OK || board_wifi_active()) ? 30000 : playlist_power_wait_ms());
        uint32_t bits = 0;
        // 向上取整，避免在 RTC 截止时间前不足一个 tick 时反复零等待。
        const TickType_t ticks = pdMS_TO_TICKS(wait_ms + portTICK_PERIOD_MS - 1);
        const bool notified = xTaskNotifyWait(0, kPowerNotifyAll, &bits, ticks) == pdTRUE;
        if (notified && !(bits & (kPowerNotifyEdge | kPowerNotifyNow))) continue;
        const bool edge = (bits & kPowerNotifyEdge) != 0;
        if (edge) {
            vTaskDelay(pdMS_TO_TICKS(60));
            (void)xTaskNotifyWait(0, kPowerNotifyAll, &bits, 0);
        }
        result = sample_power_sync(edge);
    }
}

void sample_environment()
{
    if (!s_env_task || s_going_to_sleep) return;
    std::lock_guard lock(s_sensor_mutex);
    if (s_going_to_sleep) return;
    shtc3_sample_t sample = {};
    if (shtc3_read(&sample) != ESP_OK) {
        ESP_LOGW(kTag, "温湿度读取失败");
        return;
    }
    const auto now = esp_rtc_get_time_us();
    s_thermal.advance(now, s_thermal.active);
    if (!s_environment.sample(now, sample.temperature_c, sample.humidity_percent, s_thermal.heat)) {
        ESP_LOGW(kTag, "温湿度样本无效");
        return;
    }
    deviceStatusSetEnv({s_environment.temperature, s_environment.humidity});
    ESP_LOGI(kTag, "env_raw=%.2f,%.2f heat=%.3f env=%.2f,%.2f",
             sample.temperature_c, sample.humidity_percent, s_thermal.heat,
             s_environment.temperature, s_environment.humidity);
}

void env_task(void *)
{
    for (;;) {
        sample_environment();
        const bool online = s_plugged || board_ble_active() || board_wifi_active();
        const bool protect = power::current() == power::Level::protect;
        const uint32_t poll_ms = online ? 5000 : (protect ? 300000 : 60000);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(poll_ms));
    }
}

/** @brief 显示任务从读图到刷屏结束期间保持黄色慢闪。 */
class DisplayBusyLight {
public:
    DisplayBusyLight() { led_state_set(LED_STATE_EPD_BUSY, true); }
    ~DisplayBusyLight() { led_state_set(LED_STATE_EPD_BUSY, false); }
};

/** @brief 刷新期间锁住翻页键，避免抖动或面板干扰在下一轮多翻一张。 */
class DisplayKeyLock {
public:
    DisplayKeyLock()
    {
        board_keys_set_locked(true);
        app_wake_guard();
    }
    ~DisplayKeyLock()
    {
        board_keys_set_locked(false);
        app_wake_guard();
    }
};

/** @brief 把 back buffer 刷上屏；刷屏灯语由 display_task 统一管理。 */
bool present_back(const char *what, uint32_t transfer_id = 0)
{
    update_transfer(transfer_id, transfer_stage::spi, "正在向面板发送画面");
    const esp_err_t err = epd_fb_present(transfer_refresh_started, &transfer_id);
    s_panel_wait = false;
    app_wake_guard();
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "刷屏失败：%s", esp_err_to_name(err));
        led_event_post(LED_EV_ANOMALY, 0);
        return false;
    }
    ESP_LOGI(kTag, "%s已上屏", what);
    led_event_post(LED_EV_DONE, 0);
    return true;
}

/** @brief 统一从 SD 根目录加载并刷新画面；目标为 weather.bin 时先联网获取最新预报并重绘。 */
esp_err_t show_sd_file(const char *sd_name, uint32_t transfer_id, bool local_only = false, bool *sent = nullptr)
{
    if (sd_name == nullptr || sd_name[0] == '\0') return ESP_ERR_INVALID_ARG;
    if (!playlist_frame_visible(sd_name)) {
        playlist_shown(sd_name, false);
        return ESP_ERR_NOT_FOUND;
    }
    const PendingDisplay pending(sd_name);
    const bool is_weather = !local_only &&
                            lumenfolio::storage::same_name(sd_name, kWeatherFile);
    if (is_weather) {
        if (!weather_busy() && !weather_begin()) {
            playlist_shown(sd_name, false);
            return ESP_FAIL;
        }
        sample_environment();
        if (!weather_prepare(playlist_weather(), true)) {
            weather_finish(nullptr);
            playlist_shown(kWeatherFile, false);
            return ESP_FAIL;
        }
    }

    char path[BOARD_SD_FRAME_PATH_BYTES] = {};
    const esp_err_t path_err = board_sd_resolve_frame_path(sd_name, path, sizeof(path));
    if (path_err != ESP_OK) {
        if (is_weather) weather_finish(nullptr);
        playlist_shown(sd_name, false);
        return path_err;
    }
    const DisplayBusyLight busy_light;
    if (transfer_id != 0) {
        update_transfer(transfer_id, transfer_stage::spi, "正在读取并准备画面");
    }
    const esp_err_t err = board_sd_load_frame(path);
    if (err == ESP_OK) {
        begin_frame_refresh(sd_name);
        std::lock_guard lock(s_frame_mutex);
        s_refresh_start_us = esp_timer_get_time();
        app_status_changed();
        if (sent) *sent = true;
    }
    const bool shown = err == ESP_OK && present_back(is_weather ? "天气" : path, transfer_id);
    if (is_weather) {
        weather_finish(shown ? "天气已上屏" : "天气送屏失败");
    }
    playlist_shown(sd_name, shown);
    if (shown) {
        {
            std::lock_guard lock(s_frame_mutex);
            const int elapsed = (esp_timer_get_time() - s_refresh_start_us) / 1000000;
            if (elapsed >= 5 && elapsed <= 90) s_refresh_seconds = (3 * s_refresh_seconds + elapsed + 2) / 4;
        }
        const int index = playlist_frame_index(sd_name);
        if (index >= 0) s_frame_index = index;
        remember_frame(sd_name, index);
        if (factory_reset_screen_pending()) {
            const esp_err_t cleared = factory_reset_finish_screen(true);
            if (cleared == ESP_OK) {
                ESP_LOGI(kTag, "用户画面已替代恢复出厂单次画面");
            }
        }
        return ESP_OK;
    }
    return err != ESP_OK ? err : ESP_FAIL;
}

/** @brief 把卡上第 index 张读进帧缓冲并刷上屏。 */
bool show_card_frame(int index, int count)
{
    char path[BOARD_SD_FRAME_PATH_BYTES] = {};
    if (playlist_frame_at(index, path, sizeof(path)) != ESP_OK) {
        return false;
    }
    const char *name = strrchr(path, '/');
    if (name == nullptr) return false;
    ESP_LOGI(kTag, "第 %d/%d 张：%s", index + 1, count, path);
    return show_sd_file(name + 1, 0) == ESP_OK;
}

/** @brief 队列按值保存目标，显示任务不借用 HTTP 请求缓冲。 */
struct display_request {
    display_cmd cmd;
    char sd_name[BOARD_SD_FRAME_NAME_BYTES];
    uint32_t transfer_id;
};

/** @brief 只刷指定来源，读取失败时保留屏幕现有画面。 */
esp_err_t show_picked_frame(const display_request &request)
{
    return show_sd_file(request.sd_name, request.transfer_id);
}

struct embedded_frame_source {
    const uint8_t *data;
    size_t size;
};

size_t embedded_frame_size(const uint8_t *begin, const uint8_t *end)
{
    const uintptr_t first = reinterpret_cast<uintptr_t>(begin);
    const uintptr_t last = reinterpret_cast<uintptr_t>(end);
    return last > first ? static_cast<size_t>(last - first) : 0;
}

esp_err_t read_embedded_frame(void *context, size_t offset, uint8_t *data, size_t size)
{
    const auto *source = static_cast<const embedded_frame_source *>(context);
    if (source == nullptr || (data == nullptr && size != 0) || source->data == nullptr ||
        offset > source->size || size > source->size - offset) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (size != 0) memcpy(data, source->data + offset, size);
    return ESP_OK;
}

/** @brief 首次进入低电关机锁存前刷新内嵌低电提示图，不依赖 SD 卡。 */
void present_shutdown_screen()
{
    const bool manage_rail = !epd_fb_ready();
    if (manage_rail) {
        board_power_rail_on();
        if (initEPD() != DONE || epd_fb_init() != ESP_OK) {
            ESP_LOGW(kTag, "关机提示图跳过：面板初始化不可用");
            epdParkBus();
            board_power_rail_off();
            return;
        }
    } else if (s_display_state.load() == display_state::dead) {
        return;
    }

    embedded_frame_source source{
        s_shutdown_frame_start,
        embedded_frame_size(s_shutdown_frame_start, s_shutdown_frame_end),
    };
    uint8_t *back = epd_fb_back();
    uint8_t *scratch = const_cast<uint8_t *>(epd_fb_front());
    if (back != nullptr && scratch != nullptr && source.size != 0 &&
        epd_decode_and_draw_frame(read_embedded_frame, &source, source.size, scratch, back) == ESP_OK) {
        mark_screen(ShuttingDown);
        if (epd_fb_present(nullptr, nullptr) == ESP_OK) {
            mark_screen(Shutdown);
            ESP_LOGI(kTag, "已刷新低电关机提示画面");
        } else {
            ESP_LOGW(kTag, "低电关机提示画面送屏失败");
        }
    } else {
        ESP_LOGW(kTag, "低电关机提示画面解码失败");
    }

    if (manage_rail) {
        epdParkBus();
        board_power_rail_off();
    }
}

/** @brief 恢复出厂收尾后单次刷新内嵌中性样片与品牌标识，不读取 SD 卡。 */
bool present_factory_reset_screen()
{
    const DisplayBusyLight busy_light;
    embedded_frame_source source{
        s_factory_reset_frame_start,
        embedded_frame_size(s_factory_reset_frame_start, s_factory_reset_frame_end),
    };
    uint8_t *back = epd_fb_back();
    uint8_t *scratch = const_cast<uint8_t *>(epd_fb_front());
    if (back == nullptr || scratch == nullptr || source.size == 0) {
        ESP_LOGE(kTag, "恢复出厂画面缓冲或内嵌资源不可用");
        (void)factory_reset_finish_screen(false);
        return false;
    }

    const esp_err_t decoded =
        epd_decode_and_draw_frame(read_embedded_frame, &source, source.size, scratch, back);
    if (decoded != ESP_OK) {
        ESP_LOGE(kTag, "恢复出厂画面解码失败：%s", esp_err_to_name(decoded));
        (void)factory_reset_finish_screen(false);
        return false;
    }
    mark_screen(Refreshing);
    if (!present_back("恢复出厂画面")) {
        (void)factory_reset_finish_screen(false);
        return false;
    }
    mark_screen(Normal);
    const esp_err_t finished = factory_reset_finish_screen(true);
    if (finished != ESP_OK) {
        ESP_LOGW(kTag, "恢复出厂画面已显示，但清除待办标记失败：%s", esp_err_to_name(finished));
    }
    return true;
}

/**
 * @brief 睡前收尾并进入深度睡眠，不返回。
 *
 * 顺序不能换：先停止 BLE 回调，再熄灯、卸载文件系统、释放面板控制脚，最后断 3V3_EXT 并睡。
 * 面板断电时控制脚若还拉着高电平，会经 ESD 二极管倒灌进已经关断的电源轨。
 */
[[noreturn]] void enter_deep_sleep(bool shutdown = false)
{
    s_going_to_sleep.store(true);
    {
        std::lock_guard lock(s_sensor_mutex);
        gpio_intr_disable(lumenfolio::board::kPowerChgStat);
        gpio_intr_disable(lumenfolio::board::kPowerFullStat);
        if (s_env_task != nullptr) {
            vTaskSuspend(s_env_task);
        }
        if (s_power_task != nullptr) {
            vTaskSuspend(s_power_task);
        }
        s_thermal.advance(esp_rtc_get_time_us(), false);
        (void)shtc3_sleep();
    }
    board_keys_prepare_sleep();
    remove_sd_card_edge_watch();
    board_ble_suspend();
    board_wifi_stop();
    led_fsm_suspend();   // 未初始化时返回错误，灯本来就没亮过，忽略
    board_sd_unmount();  // 让 FAT 落盘、卡退出传输态
    if (shutdown && !s_shutdown_latched) {
        present_shutdown_screen();
    }
    epdParkBus();
    board_power_rail_off();
    s_shutdown_latched = shutdown;
    lumenfolio::board_sleep::enter(shutdown ? power::kChargeCheckSeconds : playlist_sleep_seconds());
}

/** @brief 与存储维护窗互斥地设置睡眠转换标志，避免清理或重命名中途进入深睡。 */
bool begin_sleep_transition()
{
    std::unique_lock<std::mutex> lock(s_storage_mutex, std::try_to_lock);
    if (!lock.owns_lock() || s_storage_maintenance_active.load() || s_factory_reset_active.load() ||
        s_going_to_sleep.load()) {
        return false;
    }
    s_going_to_sleep.store(true);
    return true;
}

uint32_t active_idle_timeout_ms()
{
    return s_interactive_wake.load() ? kIdleSleepMs : kTimerAutoSleepMs;
}

/**
 * @brief 电源守护任务：决定什么时候睡。
 *
 * 单独一个任务，不挂在显示任务上——显示任务初始化失败退出、或者卡在刷屏里，
 * 设备照样要能睡着，否则电池会一直耗到没电。屏幕上有没有画面是另一回事。
 */
void power_guard_task(void *)
{
    bool was_powered = board_wifi_active();
    bool was_online = false;
    bool was_standby = false;
    TickType_t wait_ticks = 0;
#if CONFIG_PM_ENABLE && CONFIG_BT_CTRL_MODEM_SLEEP
    const auto awake = s_awake_lock;
    bool speed_released = false;
    esp_pm_lock_handle_t panel_lock = nullptr;
    bool panel_locked = false;
    (void)esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "panel", &panel_lock);
#endif
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, wait_ticks);
        wait_ticks = pdMS_TO_TICKS(1000);

        otaStatus_t status = {};
        otaUpdateGetStatus(&status);
        const auto display = s_display_state.load();
        const bool busy = weather_busy() || s_frame_transfer_count.load() > 0 ||
                          display == display_state::starting || display == display_state::busy ||
                          status.phase != otaIdle || app_storage_transfer_pending() ||
                          s_factory_reset_active.load() || s_storage_maintenance_active.load() ||
                          app_frame_worker_busy() || usb_disk_busy();
        // 浅睡中可能错过充电边沿，守护任务醒来时用实际电平兜底。
        const bool charging = board_power_charge() != BOARD_CHARGE_IDLE;
        if (charging != s_plugged && s_power_task) xTaskNotify(s_power_task, kPowerNotifyEdge, eSetBits);
        const bool powered = charging || usb_serial_jtag_is_connected() || usb_disk_active();
        if (s_serial_console_resume_pending.load() && !usb_disk_active()) {
            app_serial_console_resume();
        }
        const bool online = powered || board_ble_active() || board_wifi_active();
        if (online != was_online && s_env_task) xTaskNotifyGive(s_env_task);
        was_online = online;
        if (powered != was_powered) {
            usb_disk_notify_config_changed();
            if (s_serial_task) xTaskNotifyGive(s_serial_task);
            if (powered) board_wifi_start_sta();
            if (power::current() != power::Level::shutdown) board_ble_refresh_advertising();
        }
        was_powered = powered;
        if (!powered && !busy && board_wifi_active()) board_wifi_stop(true);
        const auto level = power::current();
        deviceStatusSetWifiIdleMs(powered ? 0 : (level == power::Level::protect ? 3000 : 10000));
        if (level == power::Level::shutdown && !busy && !external_power()) {
            if (!begin_sleep_transition()) continue;
#if CONFIG_PM_ENABLE && CONFIG_BT_CTRL_MODEM_SLEEP
            if (speed_released && awake) esp_pm_lock_acquire(awake);
#endif
            enter_deep_sleep(true);
        }
        if (s_sleep_requested && !busy) {
            if (!begin_sleep_transition()) continue;
            enter_deep_sleep();
        }
        const uint8_t standby_mode = power::effective_mode(board_wifi_standby_mode(), level);
        const bool keep_ble = board_ble_has_bonds() && standby_mode != 0;
#if CONFIG_PM_ENABLE && CONFIG_BT_CTRL_MODEM_SLEEP
        // 波形期只释放满频锁，另持禁浅睡锁，避免自动浅睡改变面板控制脚。
        const bool can_slow = awake && !powered && !s_sleep_hold && !board_wifi_active() &&
                              !board_ble_needs_full_speed() && status.phase == otaIdle &&
                              s_frame_transfer_count.load() == 0;
        const bool standby = can_slow && !busy && keep_ble && standby_mode == 1;
        if (was_standby && !standby && !powered && display == display_state::idle) app_sample_power_now();
        was_standby = standby;
        const bool panel = can_slow && panel_lock && s_panel_wait;
        if (panel && !panel_locked) esp_pm_lock_acquire(panel_lock);
        const bool release = standby || panel;
        if (speed_released != release) {
            if (release) esp_pm_lock_release(awake);
            else esp_pm_lock_acquire(awake);
            speed_released = release;
            std::lock_guard lock(s_sensor_mutex);
            s_thermal.advance(esp_rtc_get_time_us(), !release);
        }
        if (!panel && panel_locked) esp_pm_lock_release(panel_lock);
        panel_locked = panel;
        if (standby) {
            wait_ticks = pdMS_TO_TICKS(5000);
            continue;
        }
#endif
        if (board_ble_active()) {
            s_interactive_wake.store(true);
        }
        if (s_sleep_hold || powered || busy || keep_ble ||
            board_ble_active() || !gpio_get_level(lumenfolio::board::kKey3)) {
            continue;
        }
        const bool aux_wake_timed_out = board_keys_aux_wake_timed_out();
        const uint32_t timeout_ms = active_idle_timeout_ms();
        if (!aux_wake_timed_out &&
            esp_timer_get_time() - s_idle_since_us < static_cast<int64_t>(timeout_ms) * 1000) {
            continue;
        }
        if (!begin_sleep_transition()) continue;
        if (aux_wake_timed_out) {
            ESP_LOGI(kTag, "KEY3 唤醒后 10 秒内无第二次操作，进入深度睡眠");
        } else {
            ESP_LOGI(kTag, "空闲 %u ms 且未接充电器，进入深度睡眠", static_cast<unsigned>(timeout_ms));
        }
        enter_deep_sleep();
    }
}

/** @brief 按键语义转成刷屏命令。KEY3 没有翻页含义，当作原地重刷。 */
display_cmd cmd_for_key(board_key_t key)
{
    switch (key) {
    case BOARD_KEY_PREV: return display_cmd::prev;
    case BOARD_KEY_NEXT: return display_cmd::next;
    default:             return display_cmd::refresh;
    }
}

QueueHandle_t s_cmds;
// 信号可以合并，实际命令始终由两条队列保存，显示任务初始化前投递也有效。
StaticSemaphore_t s_display_signal_storage;
SemaphoreHandle_t s_display_signal;

// 投递入口 app_post_display() 在文件末尾实现，控制台和按键都走它。

/**
 * @brief 调试串口控制台：按行收，回车执行。
 *
 * 命令语义全在 console.cpp，和 HTTP 的 /console 完全一致；这里只做收字节、
 * 回显、按行切分。串口是 USB-SERIAL-JTAG，和日志同一个口。
 */
void serial_cmd_task(void *)
{
    char line[192] = {};
    size_t length = 0;

    for (;;) {
        if (s_serial_console_stop_requested.load()) {
            if (s_serial_console_stopped != nullptr) {
                xSemaphoreGive(s_serial_console_stopped);
            }
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        // 电池待机时由供电边沿唤醒，无需定时轮询串口。
        if (!s_plugged && !usb_serial_jtag_is_connected()) {
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        uint8_t ch = 0;
        if (usb_serial_jtag_read_bytes(&ch, 1, pdMS_TO_TICKS(50)) != 1) {
            continue;
        }

        if (ch == '\r' || ch == '\n') {
            if (length == 0) {
                continue;
            }
            line[length] = '\0';
            char out[512] = {};
#ifdef LUMEN_BLE_POWER_TEST
            if (strcmp(line, "!blepower") == 0) {
                otaStatus_t ota = {};
                otaUpdateGetStatus(&ota);
                if (s_display_state != display_state::idle || weather_busy() || s_frame_transfer_count.load() > 0 ||
                    ota.phase != otaIdle || otaServicePendingVerification()) {
                    ESP_LOGW(kTag, "blepower busy");
                    length = 0;
                    continue;
                }
                led_fsm_suspend();
                ble_power_test_request();
            }
#endif
            // 私钥仅走 USB，凭据行从首字节开始禁止回显，HTTP 控制台无法调用此入口。
            if (strncmp(line, "!weather ", 9) == 0) {
                const bool saved = weather_provision(line + 9);
                explicit_bzero(line, sizeof(line));
                if (saved) weather_ensure_file(playlist_weather());
                snprintf(out, sizeof(out), "weather provision %s", saved ? "ok" : "failed");
            } else {
                console_execute(line, out, sizeof(out));
            }
            // 回执自带换行，去掉行尾再交给日志，免得每次多一个空行。
            for (size_t i = strlen(out); i > 0 && out[i - 1] == '\n'; --i) {
                out[i - 1] = '\0';
            }
            ESP_LOGI(kTag, "%s", out);
            length = 0;
            continue;
        }

        if (ch == 0x08 || ch == 0x7f) {  // 退格
            if (length > 0) {
                --length;
            }
            continue;
        }

        if (ch >= 0x20 && ch < 0x7f && length + 1 < sizeof(line)) {
            line[length++] = static_cast<char>(ch);
            if (line[0] != '!') usb_serial_jtag_write_bytes(&ch, 1, 0);
        }
    }
}

/**
 * @brief HTTP 控制台：GET /console?cmd=<命令>。
 *
 * 和串口共用 console_execute()，回执文本也完全一样。
 */
esp_err_t handle_http_console(httpd_req_t *request)
{
    char query[160] = {};
    char cmd[96] = {};

    httpd_resp_set_type(request, "text/plain");
    if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "cmd", cmd, sizeof(cmd)) != ESP_OK) {
        return httpd_resp_sendstr(request, "用法：/console?cmd=<命令>，命令表见 cmd=help\n");
    }

    char out[512] = {};
    console_execute(cmd, out, sizeof(out));
    return httpd_resp_sendstr(request, out);
}

// 路由结构必须活到 HTTP 服务结束，所以放静态存储，启动时填一次。
httpd_uri_t s_uri_console;

void register_console_route()
{
    s_uri_console = {};
    s_uri_console.uri = "/console";
    s_uri_console.method = HTTP_GET;
    s_uri_console.handler = handle_http_console;

    const esp_err_t err = otaServiceRegisterHandler(&s_uri_console);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "控制台接口注册失败：%s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(kTag, "控制台：串口按行输入，HTTP 用 GET /console?cmd=<命令>");
}

bool factory_reset_screen_power_safe();

struct restore_outcome {
    bool complete;
    const char *status;
};

/** @brief 恢复时直接用卡中天气快照，不等待联网。损坏或丢失的文件按原位置向后查找。 */
restore_outcome restore_display()
{
    const DisplayKeyLock key_lock;
    if (factory_reset_screen_pending()) {
        if (!factory_reset_screen_power_safe()) {
            ESP_LOGW(kTag, "恢复出厂画面延后：当前处于低电、关机或睡眠保护状态");
            return {true, "factory-reset-deferred"};
        }
        if (s_factory_screen_attempted.exchange(true)) {
            return {true, "factory-reset-deferred"};
        }
        if (!factory_reset_claim_screen(true)) {
            ESP_LOGW(kTag, "恢复出厂画面无法开始：标记耗尽、损坏或 NVS 不可用");
            return {true, "factory-reset-claim-failed"};
        }
        const bool shown = present_factory_reset_screen();
        return {true, shown ? "factory-reset-ok" : "factory-reset-failed"};
    }

    // 只重放本卡已有的画面。文件丢失或损坏时，沿用上次成功画面和后继选择。
    if (s_screen == RefreshingFrame) {
        const auto pending = read_frame_reference("pending_frame");
        if (pending.name[0] && pending.card == board_sd_serial() &&
            playlist_frame_index(pending.name) >= 0) {
            bool sent = false;
            if (show_sd_file(pending.name, 0, true, &sent) == ESP_OK) return {true, "restored-target"};
            if (sent) return {false, "restore-failed"};
        }
    }
    char name[BOARD_SD_FRAME_NAME_BYTES] = {};
    playlist_current(name, sizeof(name));
    if (name[0]) {
        bool sent = false;
        if (show_sd_file(name, 0, true, &sent) == ESP_OK) return {true, "restored"};
        if (sent) return {false, "restore-failed"};
    }
    char fallback[BOARD_SD_FRAME_NAME_BYTES] = {};
    if (playlist_replacement(s_frame_index, name, fallback, sizeof(fallback))) {
        const bool shown = show_sd_file(fallback, 0, true) == ESP_OK;
        return {shown, shown ? "restored" : "restore-failed"};
    }
    if (s_screen == StorageNotice) return {true, "restored"};
    const DisplayBusyLight busy_light;
    auto *pixels = const_cast<uint8_t *>(epd_fb_front());
    draw_storage_notice(pixels, board_sd_mounted());
    epd_fb_draw_rows(pixels);
    mark_screen(Refreshing);
    if (!present_back("SD 提示")) return {false, "restore-failed"};
    mark_screen(StorageNotice);
    return {true, "restored"};
}

/** @brief 关机后先等电压稳定，沿用已有的 3700 mV 解锁阈值。普通断电续播不额外送屏。 */
bool recovery_power_ready()
{
    board_power_sample_t sample = {};
    if (sample_power_sync(true) != ESP_OK || !deviceStatusPower(&sample)) return false;
    if (sample.charge == BOARD_CHARGE_FULL) return true;
    if (sample.charge == BOARD_CHARGE_CHARGING) return sample.millivolts >= kShutdownUnlockMv;
    return sample.percent > 5 && power::current() != power::Level::shutdown;
}

// 启动任务和显示任务各报告一次成功，后到的一方开放 OTA 确认。
void report_startup_success()
{
    static std::atomic<bool> first_ready{false};
    if (first_ready.exchange(true)) otaServiceReady();
}

/** @brief 只在有未完成刷新或关机画面时补刷；普通开机保留双稳态画面。 */
void display_task(void *)
{
    // 3V3_EXT 在这里才打开：定时唤醒的空转走不到本任务，面板也就不会被上电。
    board_power_rail_on();

    if (initEPD() != DONE) {
        ESP_LOGE(kTag, "EPD init 失败：BUSY 未拉高，先查 3V3_EXT(POWER_CTL) / RST / BUSY 走线");
        epdParkBus();
        board_power_rail_off();
        s_display_state = display_state::dead;
        s_last_result = "epd-init-failed";
        led_event_post(LED_EV_ANOMALY, 0);
        vTaskDelete(nullptr);
        return;
    }
    ESP_LOGI(kTag, "PSRAM 空闲 %u B", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    if (epd_fb_init() != ESP_OK) {
        mark_screen(Refreshing);
        if (epdDisplayColorBar() == DONE) {
            mark_screen(Diagnostic);
            ESP_LOGW(kTag, "PSRAM 不可用，降级为六色条纹");
            led_event_post(LED_EV_DONE, 0);
        } else {
            ESP_LOGE(kTag, "六色条纹刷新失败");
            led_event_post(LED_EV_ANOMALY, 0);
        }
        s_display_state = display_state::dead;
        s_last_result = "no-fb";
        vTaskDelete(nullptr);  // 没有帧缓冲，翻页也无从谈起
        return;
    }

    s_idle_since_us = esp_timer_get_time();
    s_display_state = display_state::idle;
    report_startup_success();

    // 按键队列可能为 NULL（按键初始化失败），照样要能刷屏，所以先取出来判空。
    QueueHandle_t keys = board_keys_queue();
    bool restoring = false;
    int retries = 0;
    int64_t retry_at = 0;

    for (;;) {
        std::unique_lock<std::mutex> storage_lock(s_storage_mutex, std::defer_lock);
        // 最早轮播、换日或维护截止时重查。已到期但业务忙时按 1 秒重试。
        if (s_restore_requested.exchange(false)) {
            restoring = true;
            retries = 0;
            retry_at = esp_timer_get_time() + 1500000;
        }
        if (restoring) {
            const int64_t remaining = retry_at - esp_timer_get_time();
            if (remaining > 0) {
                xSemaphoreTake(s_display_signal, pdMS_TO_TICKS(remaining / 1000 + portTICK_PERIOD_MS));
            }
            if (s_going_to_sleep) {
                vTaskSuspend(nullptr);
                continue;
            }
            if (esp_timer_get_time() < retry_at) continue;
            retry_at = esp_timer_get_time() + 5000000;
            // 已经排队的选图、上传和天气请求优先，否则等待上传完成会与显示队列互锁。
            const bool queued = s_cmds && uxQueueMessagesWaiting(s_cmds) > 0;
            if (!queued && !quiet_for_power()) continue;
            if (!recovery_power_ready()) {
                if (!queued) continue;
                // 排队时若供电已不足，下面的请求必须结束并释放上传占用。
                display_request rejected = {};
                while (xQueueReceive(s_cmds, &rejected, 0) == pdTRUE) {
                    update_transfer(rejected.transfer_id, transfer_stage::failed, "电量恢复中，请稍后重试");
                    if (rejected.cmd == display_cmd::weather) weather_finish("电量恢复中");
                }
                continue;
            }
            if (!queued) {
                if (app_factory_reset_in_progress()) {
                    vTaskDelay(pdMS_TO_TICKS(50));
                    continue;
                }
                storage_lock.lock();
                if (app_factory_reset_in_progress() || ota_writing()) {
                    storage_lock.unlock();
                    vTaskDelay(pdMS_TO_TICKS(50));
                    continue;
                }
                s_display_state = display_state::busy;
                const restore_outcome restored = restore_display();
                s_last_result = restored.status;
                s_display_state = display_state::idle;
                app_status_changed();
                restoring = !restored.complete && ++retries < 3;
                retry_at = esp_timer_get_time() + 10000000;
                if (restoring) continue;
            }
        } else {
            xSemaphoreTake(s_display_signal, pdMS_TO_TICKS(playlist_sleep_seconds() * 1000));
            if (s_restore_requested.load()) continue;
        }
        if (!storage_lock.owns_lock()) {
            if (app_factory_reset_in_progress()) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            storage_lock.lock();
            if (app_factory_reset_in_progress()) {
                storage_lock.unlock();
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
        }
        // 不在写 Flash 或即将重启时启动面板。失败退出 OTA 后继续处理排队的请求。
        if (ota_writing()) {
            storage_lock.unlock();
            vTaskDelay(pdMS_TO_TICKS(200));
            app_wake_display();
            continue;
        }
        // 刷新期间翻页键被锁定；HTTP/串口命令在这里合并成一个净步数，只刷一次。
        int step = 0;
        bool woke = false;

        board_key_event_t key = {};
        while (keys != nullptr && xQueueReceive(keys, &key, 0) == pdTRUE) {
            woke = true;
            s_interactive_wake.store(true);
            if (key.key == BOARD_KEY_PREV) {
                --step;
            } else if (key.key == BOARD_KEY_NEXT) {
                ++step;
            }
        }

        display_request request = {};
        display_request picked = {};
        if (s_cmds == nullptr) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        while (xQueueReceive(s_cmds, &request, pdMS_TO_TICKS(woke ? 20 : 0)) == pdTRUE) {
            woke = true;
            if (request.cmd != display_cmd::refresh || !s_wake.timer) {
                s_interactive_wake.store(true);
            }
            if (request.cmd == display_cmd::next) {
                ++step;
            } else if (request.cmd == display_cmd::prev) {
                --step;
            } else if (request.cmd != display_cmd::refresh) {
                if (picked.cmd == display_cmd::pick_sd &&
                    lumenfolio::storage::same_name(picked.sd_name, kWeatherFile)) {
                    weather_finish("已切换到其他画面");
                }
                update_transfer(picked.transfer_id, transfer_stage::failed, "显示请求被后续命令替代");
                if (request.cmd == display_cmd::weather) {
                    picked.cmd = display_cmd::pick_sd;
                    strlcpy(picked.sd_name, kWeatherFile, sizeof(picked.sd_name));
                    picked.transfer_id = request.transfer_id;
                } else {
                    picked = request;
                }
            }
        }

        // 同一轮最多翻一张。按键抖动、唤醒补投和命令叠加都不能一次跨多张。
        if (step > 1) {
            step = 1;
        } else if (step < -1) {
            step = -1;
        }

        // 设置变更和维护超时也会叫醒显示任务，仅在确实准备刷屏时复核电量。
        if (!woke) {
            if (!playlist_due() || s_frame_transfer_count.load() > 0 || weather_busy()) continue;
            otaStatus_t ota = {};
            otaUpdateGetStatus(&ota);
            if (ota.phase != otaIdle) continue;
        }
        if (!external_power()) (void)sample_power_sync();
        // 手动指令和上传优先，只有空闲的显示任务可以启动自动刷新。
        bool automatic = false;
        if (power::current() == power::Level::shutdown || s_going_to_sleep) {
            update_transfer(picked.transfer_id, transfer_stage::failed, "低电关机");
            if (picked.cmd == display_cmd::pick_sd && strcmp(picked.sd_name, kWeatherFile) == 0) {
                weather_finish("低电关机");
            }
            if (woke && !s_going_to_sleep) {
                led_event_post(LED_EV_TIMEOUT, 0);
            }
            app_wake_guard();
            continue;
        }
        if (!woke) {
            s_display_state = display_state::busy;
            if (!playlist_next(picked.sd_name, sizeof(picked.sd_name))) {
                s_display_state = display_state::idle;
                continue;
            }
            picked.cmd = display_cmd::pick_sd;
            automatic = true;
        }
        s_idle_since_us = esp_timer_get_time();

        const int count = playlist_frame_count();
        s_display_state = display_state::busy;
        const DisplayKeyLock key_lock;
        // 丢弃从本轮取键到锁定之间到达的边沿，防止刷新结束后再补翻一张。
        while (keys != nullptr && xQueueReceive(keys, &key, 0) == pdTRUE) {}

        // 以最后成功的文件名重新定位，重排后翻页仍从屏上画面出发。
        char current[BOARD_SD_FRAME_NAME_BYTES] = {};
        playlist_current(current, sizeof(current));
        if (picked.cmd != display_cmd::refresh) {
            const bool is_weather =
                lumenfolio::storage::same_name(picked.sd_name, kWeatherFile);
            const esp_err_t err = show_picked_frame(picked);
            if (automatic && s_wake.timer && s_frame_transfer_count.load() == 0) {
                s_idle_since_us = esp_timer_get_time() - int64_t(kTimerAutoSleepMs) * 1000;
            }
            if (err == ESP_OK) {
                s_last_result = is_weather ? "weather-ok" : "ok";
            } else {
                update_transfer(picked.transfer_id, transfer_stage::failed, "无法读取画面或送达面板");
                s_last_result = is_weather ? "weather-failed" : "load-failed";
                if (!is_weather) led_event_post(LED_EV_ANOMALY, 0);
            }
        } else if (count > 0) {
            const int index = current[0] ? playlist_frame_index(current) : -1;
            const int base = index >= 0 ? index : s_frame_index;
            const int target = (base + step + count) % count;
            const bool shown = show_card_frame(target, count);
            s_last_result = shown ? "ok" : "load-failed";
            if (!shown) {
                ESP_LOGE(kTag, "第 %d/%d 张载入或上屏失败", target + 1, count);
                led_event_post(LED_EV_ANOMALY, 0);
            }
        } else {
            s_last_result = "no-image";
            led_event_post(LED_EV_NO_IMAGE, 0);
        }
        if (s_screen == Normal) restoring = false;
        s_display_state = display_state::idle;
        app_status_changed();
    }
}

}  // namespace

lumenfolio::power::Level lumenfolio::power::current()
{
    return s_level.load();
}

static esp_err_t post_display(display_cmd cmd, const char *sd_name, uint32_t transfer_id)
{
    s_display_submit_count.fetch_add(1);
    const auto state = s_display_state.load();
    if (s_going_to_sleep || app_factory_reset_in_progress() || app_storage_maintenance_active() ||
        power::current() == power::Level::shutdown ||
        s_cmds == nullptr || state == display_state::dead ||
        (transfer_id != 0 && state == display_state::starting)) {
        s_display_submit_count.fetch_sub(1);
        return ESP_ERR_INVALID_STATE;
    }
    display_request request = {cmd, {}, transfer_id};
    if (cmd == display_cmd::pick_sd) {
        if (sd_name == nullptr || strlen(sd_name) >= sizeof(request.sd_name)) {
            s_display_submit_count.fetch_sub(1);
            return ESP_ERR_INVALID_ARG;
        }
        strcpy(request.sd_name, sd_name);
    }
    if (xQueueSend(s_cmds, &request, 0) != pdTRUE) {
        s_display_submit_count.fetch_sub(1);
        return ESP_ERR_NO_MEM;
    }
    s_display_submit_count.fetch_sub(1);
    app_wake_display();
    return ESP_OK;
}

esp_err_t app_post_display(display_cmd cmd, const char *sd_name)
{
    return post_display(cmd, sd_name, 0);
}

uint32_t app_post_transfer_display(display_cmd cmd, const char *sd_name)
{
    uint32_t id;
    {
        std::lock_guard lock(s_transfer_mutex);
        // 记录容量大于队列和显示任务当前取出的项目，至少有一条可用记录。
        transfer_status *oldest = nullptr;
        for (auto &record : s_transfers) {
            if ((record.id == 0 || !transfer_active(record.stage)) &&
                (oldest == nullptr || record.id < oldest->id)) {
                oldest = &record;
            }
        }
        id = ++s_last_transfer_id;
        if (id == 0) id = ++s_last_transfer_id;
        *oldest = {id, transfer_stage::queued, "已保存，等待发送到面板"};
    }
    if (post_display(cmd, sd_name, id) != ESP_OK) {
        update_transfer(id, transfer_stage::failed, "显示任务不可用或队列已满");
    }
    return id;
}

bool app_display_transfer_status(uint32_t id, const char *&stage, const char *&message)
{
    constexpr const char *names[] = {"queued", "spi", "done", "failed"};
    std::lock_guard lock(s_transfer_mutex);
    for (const auto &record : s_transfers) {
        if (id != 0 && record.id == id) {
            stage = names[static_cast<size_t>(record.stage)];
            message = record.message;
            return true;
        }
    }
    return false;
}

bool app_storage_transfer_pending()
{
    std::lock_guard lock(s_transfer_mutex);
    for (const auto &record : s_transfers) {
        if (record.id != 0 && transfer_active(record.stage)) return true;
    }
    return false;
}

namespace {

bool low_power_screen(int value)
{
    return value == Shutdown || value == ShuttingDown;
}

bool preserve_power_screen_state()
{
    const int persisted = power_nvs_read("shut_scr", static_cast<int32_t>(s_screen));
    return low_power_screen(static_cast<int>(s_screen)) ||
           low_power_screen(s_visible_screen.load()) ||
           low_power_screen(persisted) || s_shutdown_latched;
}

bool factory_reset_screen_power_safe()
{
    return factory_reset_screen_allowed(
        power::current() == power::Level::normal,
        preserve_power_screen_state(),
        s_going_to_sleep.load());
}

void clear_user_restore_state(bool preserve_power_screen)
{
    playlist_reset_restore_state();
    std::lock_guard frame_lock(s_frame_mutex);
    s_last_frame = {};
    s_frame_index = 0;
    s_restore_requested.store(false);
    if (!preserve_power_screen) {
        s_screen = Normal;
        s_visible_screen.store(Normal);
    }
}

bool storage_idle_locked()
{
    const auto display = s_display_state.load();
    otaStatus_t ota = {};
    otaUpdateGetStatus(&ota);
    return !s_factory_reset_active.load() && !s_boot_reset_pending.load() &&
           !s_going_to_sleep.load() && !s_shutdown_latched &&
           power::current() != power::Level::shutdown &&
           display != display_state::starting && display != display_state::busy &&
           ota.phase == otaIdle && !otaServicePendingVerification() &&
           !weather_busy() && !app_frame_worker_busy() &&
           s_frame_transfer_count.load() == 0 && s_display_submit_count.load() == 0 &&
           !app_storage_transfer_pending() &&
           (s_cmds == nullptr || uxQueueMessagesWaiting(s_cmds) == 0);
}

}  // namespace

bool app_storage_maintenance_begin()
{
    if (!s_storage_mutex.try_lock()) return false;
    if (s_storage_maintenance_active.load() || s_factory_reset_active.load() ||
        s_boot_reset_pending.load()) {
        s_storage_mutex.unlock();
        return false;
    }
    s_storage_maintenance_active.store(true);
    if (!storage_idle_locked()) {
        s_storage_maintenance_active.store(false);
        s_storage_mutex.unlock();
        return false;
    }
    s_interactive_wake.store(true);
    s_idle_since_us = esp_timer_get_time();
    app_wake_guard();
    return true;
}

void app_storage_maintenance_end()
{
    s_storage_maintenance_active.store(false);
    s_storage_mutex.unlock();
    s_idle_since_us = esp_timer_get_time();
    app_wake_guard();
}

bool app_storage_maintenance_active()
{
    return s_storage_maintenance_active.load() || s_boot_reset_pending.load();
}

void app_wake_storage()
{
    if (s_hotplug_task != nullptr) xTaskNotifyGive(s_hotplug_task);
}

uint32_t app_storage_generation()
{
    return s_storage_generation.load();
}

bool app_serial_console_suspend()
{
    if (s_serial_task == nullptr) {
        if (usb_serial_jtag_is_driver_installed()) {
            const esp_err_t err = usb_serial_jtag_driver_uninstall();
            if (err != ESP_OK) {
                ESP_LOGW(kTag, "USB 串口驱动卸载失败：%s", esp_err_to_name(err));
                return false;
            }
        }
        return true;
    }
    if (s_serial_console_stopped != nullptr) {
        while (xSemaphoreTake(s_serial_console_stopped, 0) == pdTRUE) {}
    }
    s_serial_console_stop_requested.store(true);
    xTaskNotifyGive(s_serial_task);
    if (s_serial_console_stopped == nullptr ||
        xSemaphoreTake(s_serial_console_stopped, pdMS_TO_TICKS(1500)) != pdTRUE) {
        s_serial_console_stop_requested.store(false);
        xTaskNotifyGive(s_serial_task);
        return false;
    }
    if (usb_serial_jtag_is_driver_installed()) {
        const esp_err_t err = usb_serial_jtag_driver_uninstall();
        if (err != ESP_OK) {
            s_serial_console_stop_requested.store(false);
            xTaskNotifyGive(s_serial_task);
            ESP_LOGW(kTag, "USB 串口驱动卸载失败：%s", esp_err_to_name(err));
            return false;
        }
    }
    return true;
}

void app_serial_console_resume()
{
    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t config = {};
        config.tx_buffer_size = 256;
        config.rx_buffer_size = 256;
        const esp_err_t err = usb_serial_jtag_driver_install(&config);
        if (err != ESP_OK) {
            if (!s_serial_console_resume_pending.exchange(true)) {
                ESP_LOGW(kTag, "USB 串口驱动恢复失败：%s", esp_err_to_name(err));
            }
            return;
        }
    }
    s_serial_console_resume_pending.store(false);
    s_serial_console_stop_requested.store(false);
    if (s_serial_task != nullptr) xTaskNotifyGive(s_serial_task);
}

namespace {

bool same_card_id(const board_sd_card_id &left, const board_sd_card_id &right)
{
    return memcmp(&left, &right, sizeof(left)) == 0;
}

// 两条重挂路径在同一存储锁下共享上次成功挂载的卡身份。
board_sd_card_id mounted_card = {};
bool has_mounted_card = false;

/** @brief 在释放存储所有权之前恢复播放列表和图库代次。调用方持有 s_storage_mutex。 */
bool finish_remount(const board_sd_card_id &card)
{
    device_name_on_usb_disk_exit();
    const bool same_card = has_mounted_card && same_card_id(card, mounted_card);
    const esp_err_t recovered = playlist_recover_rename();
    const esp_err_t reloaded = recovered == ESP_OK ? playlist_reload_after_remount(same_card) : recovered;
    if (reloaded != ESP_OK) {
        // 当前持有存储锁，直接冻结后续写入，重启后沿用启动恢复路径。
        s_boot_reset_pending.store(true);
        ESP_LOGE(kTag, "SD 重挂恢复失败，冻结写入，请重启：%s", esp_err_to_name(reloaded));
        (void)led_event_post(LED_EV_ANOMALY, 0);
        return false;
    }
    if (!same_card) {
        std::lock_guard frame_lock(s_frame_mutex);
        s_last_frame = {};
        s_frame_index = 0;
    }
    const esp_err_t name_sync = device_name_sync_with_card(card);
    if (name_sync != ESP_OK) {
        ESP_LOGW(kTag, "设备名称与卷标同步未完成：%s", esp_err_to_name(name_sync));
    }
    if (s_visible_screen.load() == StorageNotice && playlist_frame_count() > 0) {
        s_restore_requested.store(true);
    }
    mounted_card = card;
    has_mounted_card = true;
    s_storage_generation.fetch_add(1);
    app_gallery_changed();
    app_frame_precache_thumbs();
    s_idle_since_us = esp_timer_get_time();
    app_wake_guard();
    app_wake_display();
    (void)led_event_post(LED_EV_DONE, 0);
    ESP_LOGI(kTag, "SD 卡自动重挂完成（%s）", same_card ? "同一张卡" : "检测到换卡");
    return true;
}

}  // namespace

bool app_restore_usb_storage()
{
    board_sd_card_id card = {};
    if (board_sd_mount() != ESP_OK || board_sd_card_identity(card) != ESP_OK) {
        app_wake_storage();
        return false;
    }
    return finish_remount(card);
}

namespace {

void storage_hotplug_task(void *)
{
    uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    board_sd_hotplug_init(now_ms);
    {
        std::lock_guard lock(s_storage_mutex);
        has_mounted_card = board_sd_card_identity(mounted_card) == ESP_OK;
    }
    s_hotplug_task = xTaskGetCurrentTaskHandle();
    const esp_err_t irq = install_sd_card_edge_watch(s_hotplug_task);
    if (irq != ESP_OK) {
        ESP_LOGW(kTag, "SD 卡检测中断不可用，回退 50 ms 轮询：%s", esp_err_to_name(irq));
    }

    TickType_t wait = 0;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, wait);
        now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
        std::unique_lock<std::mutex> storage_lock(s_storage_mutex, std::defer_lock);
        bool allow_storage = false;
        if (!s_going_to_sleep.load() && storage_lock.try_lock()) {
            allow_storage = !s_going_to_sleep.load() && !s_storage_maintenance_active.load() &&
                            !s_factory_reset_active.load() && !s_boot_reset_pending.load() &&
                            s_display_state.load() == display_state::idle &&
                            s_frame_transfer_count.load() == 0 && !weather_busy() &&
                            !app_frame_worker_busy() && !app_storage_transfer_pending();
        }

        const board_sd_hotplug_result result = board_sd_hotplug_tick(now_ms, allow_storage);
        const uint32_t delay_ms = irq == ESP_OK ? board_sd_hotplug_wait_ms(now_ms) : 50;
        wait = pdMS_TO_TICKS(delay_ms + portTICK_PERIOD_MS - 1);
        if (result.event == board_sd_hotplug_event::removed) {
            device_name_on_usb_disk_enter();
            mounted_card = result.card;
            has_mounted_card = true;
            app_gallery_changed();
            ESP_LOGW(kTag, "SD 卡已意外拔出：%s", esp_err_to_name(result.error));
            (void)led_event_post(LED_EV_ANOMALY, 0);
        } else if (result.event == board_sd_hotplug_event::mounted) {
            (void)finish_remount(result.card);
        } else if (result.event == board_sd_hotplug_event::mount_failed) {
            ESP_LOGW(kTag, "SD 卡重挂失败：%s", esp_err_to_name(result.error));
        }
        if (storage_lock.owns_lock()) storage_lock.unlock();
    }
}

}  // namespace

esp_err_t app_rename_frame_reference(const char *old_name, const char *new_name, bool &changed)
{
    changed = false;
    if (old_name == nullptr || new_name == nullptr ||
        strlen(old_name) >= BOARD_SD_FRAME_NAME_BYTES ||
        strlen(new_name) >= BOARD_SD_FRAME_NAME_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strcmp(old_name, new_name) == 0) return ESP_OK;
    if (!s_nvs_ready) return ESP_OK;
    std::lock_guard lock(s_frame_mutex);
    const esp_err_t err = lumenfolio::storage::rename_power_frame_reference(old_name, new_name, changed);
    if (err != ESP_OK) return err;
    if (s_last_frame.card == board_sd_serial() &&
        lumenfolio::storage::same_name(s_last_frame.name, old_name)) {
        memset(s_last_frame.name, 0, sizeof(s_last_frame.name));
        strlcpy(s_last_frame.name, new_name, sizeof(s_last_frame.name));
    }
    return ESP_OK;
}

esp_err_t app_clear_frame_reference(const char *name, bool &changed)
{
    changed = false;
    if (name == nullptr || strlen(name) >= BOARD_SD_FRAME_NAME_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_nvs_ready) return ESP_OK;
    std::lock_guard lock(s_frame_mutex);
    const esp_err_t err = lumenfolio::storage::clear_power_frame_reference(name, changed);
    if (err != ESP_OK) return err;
    if (s_last_frame.card == board_sd_serial() &&
        lumenfolio::storage::same_name(s_last_frame.name, name)) {
        memset(s_last_frame.name, 0, sizeof(s_last_frame.name));
    }
    return ESP_OK;
}

bool app_factory_reset_begin(bool &preserve_power_screen)
{
    preserve_power_screen = false;
    {
        std::unique_lock<std::mutex> lock(s_storage_mutex, std::try_to_lock);
        if (!lock.owns_lock() || s_storage_maintenance_active.load() ||
            s_factory_reset_active.load() || s_boot_reset_pending.load() ||
            usb_disk_busy()) {
            return false;
        }
        s_storage_maintenance_active.store(true);
        if (!storage_idle_locked()) {
            s_storage_maintenance_active.store(false);
            return false;
        }
        s_factory_reset_active.store(true);
        preserve_power_screen = preserve_power_screen_state();
        s_factory_reset_wifi_active = board_wifi_active();
    }
    board_wifi_stop();
    s_interactive_wake.store(true);
    s_idle_since_us = esp_timer_get_time();
    app_wake_guard();
    return true;
}

void app_factory_reset_cancel()
{
    std::lock_guard lock(s_storage_mutex);
    s_factory_reset_active.store(false);
    if (s_factory_reset_wifi_active) (void)board_wifi_start_sta();
    s_storage_maintenance_active.store(false);
    s_factory_reset_wifi_active = false;
    s_idle_since_us = esp_timer_get_time();
    app_wake_guard();
}

void app_factory_reset_commit(bool preserve_power_screen)
{
    std::lock_guard lock(s_storage_mutex);
    clear_user_restore_state(preserve_power_screen);
    factory_reset_bump_epoch();
    s_factory_reset_wifi_active = false;
}

bool app_factory_reset_in_progress()
{
    return s_factory_reset_active.load() || s_boot_reset_pending.load();
}

void app_factory_reset_hold_boot_pending(bool preserve_power_screen)
{
    app_storage_hold_boot_pending(preserve_power_screen);
}

void app_storage_hold_boot_pending(bool preserve_power_screen)
{
    std::lock_guard lock(s_storage_mutex);
    clear_user_restore_state(preserve_power_screen);
    s_boot_reset_pending.store(true);
}

void app_factory_reset_clear_boot_restore_state(bool preserve_power_screen)
{
    clear_user_restore_state(preserve_power_screen);
    factory_reset_bump_epoch();
}

void app_request_sleep()
{
    s_sleep_requested = true;
}

void app_hold_awake()
{
    s_sleep_hold = true;
    app_wake_guard();
}

void app_wake_display()
{
    board_keys_clear_aux_wake_timeout();
    if (s_display_signal) xSemaphoreGive(s_display_signal);
}

void app_wake_guard()
{
    if (s_guard_task != nullptr) {
        xTaskNotifyGive(s_guard_task);
    }
}

void app_reschedule_power()
{
    if (s_power_task && !s_going_to_sleep) xTaskNotify(s_power_task, kPowerNotifySchedule, eSetBits);
}

void app_sample_power_now()
{
    if (s_power_task != nullptr && !s_going_to_sleep.load()) {
        xTaskNotify(s_power_task, kPowerNotifyNow, eSetBits);
    }
}

bool app_external_power()
{
    return external_power();
}

void app_weather_network_done()
{
    otaStatus_t ota = {};
    otaUpdateGetStatus(&ota);
    if (!external_power() && ota.phase == otaIdle && s_frame_transfer_count.load() == 0) {
        board_wifi_release_weather();
    }
}

void app_frame_transfer_begin()
{
    s_interactive_wake.store(true);
    s_frame_transfer_count.fetch_add(1);
    app_wake_guard();
}

void app_frame_transfer_end()
{
    s_idle_since_us = esp_timer_get_time();
    board_wifi_touch();
    s_frame_transfer_count.fetch_sub(1);
    app_wake_guard();
}

void app_status_changed()
{
    board_ble_status_changed();
}

void app_gallery_changed()
{
    ++s_gallery_version;
    app_status_changed();
}

uint32_t app_gallery_version()
{
    return s_gallery_version.load();
}

void app_usb_written()
{
    const uint32_t version = ++s_usb_revision;
    power_nvs_write("usb_rev", static_cast<int32_t>(version));
}

uint32_t app_usb_revision()
{
    return s_usb_revision.load();
}

int app_append_status(char *buf, size_t size, int used)
{
    char shown[BOARD_SD_FRAME_NAME_BYTES]{};
    char next[BOARD_SD_FRAME_NAME_BYTES]{};
    const int remaining = playlist_snapshot(shown, next, sizeof(shown));
    const bool mounted = board_sd_mounted() && !usb_disk_media_ready();
    cJSON *live = cJSON_CreateObject();
    if (!live) return used;
    cJSON_AddNumberToObject(live, "gallery_version", s_gallery_version.load());
    cJSON_AddNumberToObject(live, "usb_revision", app_usb_revision());
    cJSON_AddNumberToObject(live, "card_id", mounted ? board_sd_serial() : 0);
    cJSON_AddBoolToObject(live, "mounted", mounted);
    cJSON_AddStringToObject(live, "display_state", display_state_name());
    cJSON_AddStringToObject(live, "display_result", s_last_result.load());
    const auto level = power::current();
    cJSON_AddStringToObject(live, "power_mode", level == power::Level::normal ? "normal" :
                            level == power::Level::protect ? "protect" : "shutdown");
    cJSON_AddBoolToObject(live, "weather_busy", weather_busy());
    cJSON_AddNumberToObject(live, "rtc", widget_day() ? time(nullptr) : 0);
    cJSON_AddNumberToObject(live, "reset_reason", esp_reset_reason());
    cJSON_AddNumberToObject(live, "factory_reset_epoch", factory_reset_epoch());
    cJSON_AddNumberToObject(live, "remaining", remaining);
    cJSON_AddStringToObject(live, "current_frame", shown);
    {
        std::lock_guard lock(s_frame_mutex);
        const int elapsed = s_refresh_start_us ? (esp_timer_get_time() - s_refresh_start_us) / 1000000 : 0;
        cJSON_AddNumberToObject(live, "refresh_left", s_refresh_start_us ? std::max(0, s_refresh_seconds - elapsed) : -1);
        cJSON_AddStringToObject(live, "pending_frame", s_pending_name);
    }
    cJSON_AddStringToObject(live, "next_frame", next);
    // 超长转义文件名优先保留当前画面及基本状态，旧客户端忽略扩展字段。
    for (const char *drop : {"next_frame", "pending_frame", "current_frame", ""}) {
        if (cJSON_PrintPreallocated(live, buf + used, size - used, false)) {
            const int bytes = strlen(buf + used);
            if (bytes > 2) {
                buf[used] = ',';
                used += bytes - 1;
            }
            break;
        }
        cJSON_DeleteItemFromObject(live, drop);
    }
    cJSON_Delete(live);
    buf[used] = 0;
    return used;
}

void app_describe(char *buf, size_t size)
{
    if (buf == nullptr || size == 0) {
        return;
    }
    size_t used = 0;
    buf[0] = '\0';

    const char *wake = "cold";
    if (s_wake.timer) {
        wake = "timer";
    } else if (s_wake.key) {
        wake = s_wake.which == BOARD_KEY_PREV ? "key2"
             : s_wake.which == BOARD_KEY_NEXT ? "key1" : "key3";
    }

    const int64_t idle_ms = (esp_timer_get_time() - s_idle_since_us) / 1000;
    const bool usb = usb_serial_jtag_is_connected() || usb_disk_active();
    const char *sleep_state = s_sleep_hold ? "hold"
                            : (s_plugged || usb) ? "off-powered"
                            : (idle_ms < static_cast<int64_t>(active_idle_timeout_ms()) ? "waiting" : "due");

    append(buf, size, &used,
           "wake=%s rst=%d causes=0x%lx display=%s last=%s frames=%d idx=%d plugged=%d usb=%d idle=%lldms sleep=%s\n",
           wake, static_cast<int>(esp_reset_reason()), static_cast<unsigned long>(esp_sleep_get_wakeup_causes()),
           display_state_name(), s_last_result.load(), playlist_frame_count(), s_frame_index,
           s_plugged ? 1 : 0, usb ? 1 : 0, static_cast<long long>(idle_ms), sleep_state);

    board_power_sample_t power = {};
    if (deviceStatusPower(&power)) {
        const auto level = lumenfolio::power::current();
        const char *name = level == lumenfolio::power::Level::normal ? "normal"
                         : level == lumenfolio::power::Level::protect ? "protect" : "shutdown";
        append(buf, size, &used, "battery=%dmV %u%% %s level=%s standby=%u\n", power.millivolts,
               static_cast<unsigned>(power.percent), charge_name(power.charge), name,
               static_cast<unsigned>(lumenfolio::power::effective_mode(board_wifi_standby_mode(), level)));
    }
    shtc3_sample_t env = {};
    if (deviceStatusEnv(&env)) {
        append(buf, size, &used, "env=%.1fC %.1f%%RH\n", env.temperature_c, env.humidity_percent);
    }
    char current[BOARD_SD_FRAME_NAME_BYTES] = {};
    playlist_current(current, sizeof(current));
    append(buf, size, &used, "sd=%s screen=%d current=%s\n", board_sd_mounted() ? "mounted" : "none",
           int(s_visible_screen.load()), current[0] ? current : "-");
    append(buf, size, &used, "usb_disk=%d usb_state=%s usb_error=%s storage_generation=%u\n",
           board_wifi_usb_disk_mode() ? 1 : 0, usb_disk_state_name(), usb_disk_error_name(),
           static_cast<unsigned>(s_storage_generation.load()));
    int rssi = 0, ch = 0, ps = -1;
    append(buf, size, &used, "ble_encrypted=%d ble_awake=%d\n", board_ble_encrypted(), board_ble_active());
    if (board_wifi_rf_info(&rssi, &ch, &ps)) {
        append(buf, size, &used, "wifi rssi=%ddBm ch=%d ps=%d ble=%d\n",
               rssi, ch, ps, board_ble_active() ? 1 : 0);
    }
#if CONFIG_PM_ENABLE && CONFIG_BT_CTRL_MODEM_SLEEP
    append(buf, size, &used, "auto_sleep=%d ", s_awake_lock != nullptr);
#if CONFIG_PM_ESP_SLEEP_POWER_DOWN_CPU
    append(buf, size, &used, "cpu_pd=%d ", cpu_domain_pd_allowed());
#endif
#endif
    append(buf, size, &used, "heap=%u/%u psram=%u largest=%u psram_min=%u alloc_fail=%u\n",
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
           static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
           static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
           static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM)),
           s_alloc_failures.load());
}

/** @brief OTA 组件不依赖灯语模块，通过这个回调点亮对应通道的传输灯。 */
extern "C" void ota_transfer_light(bool on, bool bluetooth)
{
    led_state_set(bluetooth ? LED_STATE_BLE_XFER : LED_STATE_WIFI_XFER, on);
}

namespace {

void *cjson_psram_malloc(size_t size)
{
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void cjson_psram_free(void *ptr)
{
    heap_caps_free(ptr);
}

}  // namespace

extern "C" void app_main(void)
{
    heap_caps_register_failed_alloc_callback([](size_t, uint32_t, const char *) {
        s_alloc_failures.fetch_add(1, std::memory_order_relaxed);
    });
    cJSON_Hooks hooks = {cjson_psram_malloc, cjson_psram_free};
    cJSON_InitHooks(&hooks);

    // 深睡会锁住一部分脚的保持位，开机第一件事先解开，否则 LED / ADC_CTL 可能一直是死的。
    lumenfolio::board_sleep::release_holds();

    board_gpio_init();
    s_idle_since_us = esp_timer_get_time();

#ifdef LUMEN_BLE_POWER_TEST
    ble_power_test_boot();
#endif
#ifdef LUMEN_EPD_SELF_TEST
    epd_self_test_run();
#endif
#ifdef LUMEN_KEY_SELF_TEST
    key_self_test_run();
#endif

    s_wake = lumenfolio::board_sleep::wakeup();
    s_interactive_wake.store(!s_wake.timer);
    bool refresh_on_start = false;
    bool preserve_power_screen = false;
    const bool was_shutdown_latched = s_shutdown_latched;
    // 关机只轮询 TP4056。USB 驱动启动时默认已连接，不能用它解除关机锁存。
    if (s_shutdown_latched && board_power_charge() != BOARD_CHARGE_IDLE) {
        vTaskDelay(pdMS_TO_TICKS(60));
        s_shutdown_latched = board_power_charge() == BOARD_CHARGE_IDLE;
    }
    // 无线和面板尚未上电，先拦截低电冷启动、按键翻页和定时轮播；
    // 锁存后按按键唤醒时复核一次 ADC，只有电压明显恢复到高阈值才解锁，否则仍忽略回弹。
    board_power_sample_t initial = {};
    const bool check_adc = !s_shutdown_latched || s_wake.key;
    const bool sampled = check_adc && board_power_init() == ESP_OK && read_power(initial) == ESP_OK;
    if (s_shutdown_latched && sampled && initial.millivolts >= kShutdownUnlockMv) {
        s_shutdown_latched = false;
    }
    bool plugged = !s_shutdown_latched && external_power();
    // 防止冷启动或插拔瞬变单次毛刺误触发关机刷屏：首次 <= 5% 时等 1.5 秒二次确认。
    if (!s_shutdown_latched && sampled && !plugged && initial.percent <= 5) {
        ESP_LOGW(kTag, "开机首次测得电量 %u%%（%d mV），等待 1.5 秒二次确认",
                 static_cast<unsigned>(initial.percent), initial.millivolts);
        vTaskDelay(pdMS_TO_TICKS(1500));
        board_power_sample_t confirm = {};
        if (read_power(confirm) == ESP_OK) {
            initial = confirm;
        } else {
            // 无有效复测时保持低负载，稍后再测，不能把首个样本算两次。
            lumenfolio::board_sleep::enter(power::kChargeCheckSeconds);
        }
        plugged = external_power();
    }
    if (sampled || s_shutdown_latched) {
        s_level.store(power::classify(initial.percent, plugged, s_shutdown_latched));
    }
    if (power::current() == power::Level::shutdown) {
        const bool first_shutdown = !s_shutdown_latched;
        s_shutdown_latched = true;
        if (first_shutdown) {
            // 早期低电路径不启动无线和 SD；仅存在恢复标记时按白名单清理用户配置。
            s_nvs_ready = nvs_flash_init() == ESP_OK;
            const Screen runtime_screen = s_screen;
            const auto saved = static_cast<Screen>(power_nvs_read("shut_scr", s_screen));
            preserve_power_screen = low_power_screen(runtime_screen) || low_power_screen(saved) ||
                                    s_shutdown_latched;
            if (s_nvs_ready) (void)factory_reset_resume_pending(preserve_power_screen);
            s_screen = static_cast<Screen>(power_nvs_read("shut_scr", s_screen));
            if (s_screen != Shutdown && s_screen != ShuttingDown) present_shutdown_screen();
        }
        if (s_wake.key && led_fsm_init() == ESP_OK) {
            led_event_post(LED_EV_TIMEOUT, 0);
            vTaskDelay(pdMS_TO_TICKS(700));
            led_fsm_suspend();
        }
        lumenfolio::board_sleep::enter(power::kChargeCheckSeconds);
    }
    if (was_shutdown_latched && !s_shutdown_latched && s_screen == Normal) s_screen = ShuttingDown;
    if (s_wake.timer) {
        // 到期轮播优先于维护补刷，其余唤醒只检查供电。
        if (plugged) {
            ESP_LOGI(kTag, "定时唤醒：检测到充电器，按正常开机处理");
            s_interactive_wake.store(true);
        } else if (playlist_due()) {
            ESP_LOGI(kTag, "定时唤醒：准备轮播");
        } else if (!lumenfolio::board_sleep::take_refresh_slot()) {
            ESP_LOGI(kTag, "定时唤醒：没有接充电器，继续睡");
            lumenfolio::board_sleep::enter(playlist_sleep_seconds());
        } else {
            ESP_LOGI(kTag, "定时唤醒：到了补刷时间，本次开机刷一张防残影");
            refresh_on_start = true;
        }
    }

    bool sleep_ready = true;
#if CONFIG_PM_ENABLE && CONFIG_BT_CTRL_MODEM_SLEEP
    const esp_err_t sleep_init = init_auto_sleep();
    sleep_ready = sleep_init == ESP_OK;
    if (!sleep_ready) ESP_LOGE(kTag, "自动浅睡初始化失败：%s", esp_err_to_name(sleep_init));
#if CONFIG_PM_ESP_SLEEP_POWER_DOWN_CPU
    // IDF 6.1 的 esp_pm_configure 未向上传递 CPU 保持内存分配失败。
    if (!cpu_domain_pd_allowed()) {
        sleep_ready = false;
        ESP_LOGE(kTag, "浅睡 CPU 断电所需的保持内存不可用");
    }
#endif
#endif
    const esp_err_t led = led_fsm_init();
    if (led != ESP_OK) {
        ESP_LOGW(kTag, "LED 不可用：%s，继续运行", esp_err_to_name(led));
    }
    otaServiceSetTransferLight(ota_transfer_light);

    // 必须先于 nvs_flash_init()：待确认镜像遇到 NVS 错误时不能擦除，
    // 否则回滚回去的旧镜像会丢数据。
    ESP_ERROR_CHECK(otaServiceInit());
    // 身份在任何网络初始化之前定下来；状态里再带上电池与温湿度。
    deviceStatusInit();
    otaServiceSetStatusExtra(deviceStatusJson);
    const esp_err_t nvs = nvs_flash_init();
    if (nvs != ESP_OK) {
        ESP_LOGE(kTag, "NVS 初始化失败，保留分区并停止启动：%s", esp_err_to_name(nvs));
        (void)led_event_post(LED_EV_ANOMALY, 0);
        // 待确认镜像交给引导程序回滚，正常镜像停留在诊断状态。
        if (otaServicePendingVerification()) esp_restart();
        return;
    }
    s_nvs_ready = true;
    const esp_err_t name_init = device_name_init();
    if (name_init != ESP_OK) {
        ESP_LOGW(kTag, "设备名称初始化失败：%s", esp_err_to_name(name_init));
    }
    s_gallery_version.store(esp_random());
    s_usb_revision.store(static_cast<uint32_t>(power_nvs_read("usb_rev", 0)));
    const Screen runtime_screen = s_screen;
    const auto saved_screen = static_cast<Screen>(power_nvs_read("shut_scr", s_screen));
    preserve_power_screen = low_power_screen(runtime_screen) || low_power_screen(saved_screen) ||
                            s_shutdown_latched;
    (void)factory_reset_resume_pending(preserve_power_screen);
    s_charge_drop_mv = std::clamp<int>(power_nvs_read("chg_drop_mv", kDefaultChargeDropMv),
                                       kMinChargeDropMv, kMaxChargeDropMv);
    if (s_screen == Normal) s_screen = saved_screen;
    s_visible_screen.store(s_screen);
    // 耗尽后刚接电时先让电池恢复，避免启动无线和电子纸升压造成复位循环。
    if (s_screen != Normal && sampled && initial.charge == BOARD_CHARGE_CHARGING &&
        initial.millivolts < kShutdownUnlockMv && !otaServicePendingVerification()) {
        s_shutdown_latched = true;
        lumenfolio::board_sleep::enter(power::kChargeCheckSeconds);
    }
    if (sampled) {
        // 仅 USB/软件复位且仍在充电、端电压连续时继承显示下限。冷上电换电池重新估算。
        const auto reason = esp_reset_reason();
        if (initial.charge == BOARD_CHARGE_CHARGING && (reason == ESP_RST_USB || reason == ESP_RST_SW)) {
            const int hint = power_nvs_read("charge_hint", 0);
            if (hint > 0 && (hint & 255) <= 100 && std::abs(initial.millivolts - (hint >> 8)) <= 65) {
                s_charging_floor_percent = hint & 255;
            }
        }
        apply_charge_compensation(initial, true);
        publish_power(initial, true);
        s_quiet_sample_us = esp_timer_get_time();
    }
    board_wifi_load_config();
    s_display_signal = xSemaphoreCreateBinaryStatic(&s_display_signal_storage);
    // KEY3 独立判定长按，启动时尽早接管唤醒键，免得 SD 和 Wi-Fi 初始化吞掉长按。
    if (board_keys_init(s_wake.key && s_wake.which == BOARD_KEY_AUX) != ESP_OK) {
        ESP_LOGE(kTag, "按键不可用");
    }

    s_thermal.advance(esp_rtc_get_time_us(), true);
    // 温湿度挂在 3V3_MCU 常电上，不依赖 3V3_EXT，可以先于屏幕起来。
    if (board_i2c_init() == ESP_OK && shtc3_init(board_i2c_bus()) == ESP_OK) {
        if (xTaskCreate(env_task, "env", 4096, nullptr, 3, &s_env_task) != pdPASS) {
            ESP_LOGE(kTag, "温湿度任务创建失败");
        }
    }


    // TF 卡：插着就挂上并把根目录打出来；挂载失败绝不格式化。
    bool reset_pending = factory_reset_pending();
    bool rename_recovery_pending = false;
    if (board_sd_mount() == ESP_OK) {
        board_sd_card_id card = {};
        if (board_sd_card_identity(card) == ESP_OK) {
            const esp_err_t name_sync = device_name_sync_with_card(card);
            if (name_sync != ESP_OK) {
                ESP_LOGW(kTag, "设备名称与卷标同步未完成：%s", esp_err_to_name(name_sync));
            }
        }
        if (reset_pending) {
            (void)factory_reset_resume_sd(preserve_power_screen);
            reset_pending = factory_reset_pending();
        }
        if (!reset_pending) {
            const esp_err_t rename_recovery = playlist_recover_rename();
            if (rename_recovery != ESP_OK) {
                ESP_LOGE(kTag, "重命名恢复尚未完成：%s", esp_err_to_name(rename_recovery));
                rename_recovery_pending = true;
            }
        }
        const int entries = board_sd_list(BOARD_SD_MOUNT_POINT, 20);
        ESP_LOGI(kTag, "根目录共 %d 个条目", entries);
    }
    bool storage_recovery_pending = reset_pending || rename_recovery_pending;
    if (storage_recovery_pending) {
        ESP_LOGE(kTag, "启动存储恢复尚未完成，冻结写入并保留恢复日志；重启后继续");
        app_storage_hold_boot_pending(preserve_power_screen);
    }

    // HTTP 服务绑定所有接口，先启动回环和路由，BLE 不依赖 Wi-Fi 拿到 IP。
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    otaServiceSetMaintenanceCheck(storage_write_locked_for_ota);
    ESP_ERROR_CHECK(otaServiceStart());
    esp_err_t load_error = ESP_OK;
    const esp_err_t playlist = playlist_init(!storage_recovery_pending, &load_error);
    if (load_error != ESP_OK || playlist != ESP_OK) {
        ESP_LOGE(kTag, "播放列表初始化异常，冻结写入：%s",
                 esp_err_to_name(load_error != ESP_OK ? load_error : playlist));
        storage_recovery_pending = true;
        s_boot_reset_pending.store(true);
        (void)led_event_post(LED_EV_ANOMALY, 0);
        if (playlist != ESP_OK) return;
    }
    if (!storage_recovery_pending) resume_frame();
    const bool factory_screen_pending =
        !storage_recovery_pending && factory_reset_screen_pending();
    if (!storage_recovery_pending && !factory_screen_pending) app_frame_precache_thumbs();
    if (factory_screen_pending) s_restore_requested.store(true);
    if (board_power_init() == ESP_OK) {
#if CONFIG_PM_ENABLE
        (void)esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "adc", &s_sampling_lock);
#endif
        if (xTaskCreate(power_task, "power", 3072, nullptr, 3, &s_power_task) != pdPASS) {
            ESP_LOGE(kTag, "电池采样任务创建失败");
        }
    }
    register_console_route();
    const esp_err_t browse = app_register_frame_browse();
    if (browse != ESP_OK) {
        ESP_LOGE(kTag, "画面浏览接口注册失败：%s", esp_err_to_name(browse));
    }
    const esp_err_t wifi_config = app_register_wifi_config();
    if (wifi_config != ESP_OK) {
        ESP_LOGE(kTag, "Wi-Fi 配置接口注册失败：%s", esp_err_to_name(wifi_config));
    }
    const esp_err_t device_name = app_register_device_name();
    if (device_name != ESP_OK) {
        ESP_LOGE(kTag, "设备改名接口注册失败：%s", esp_err_to_name(device_name));
    }
    const esp_err_t factory_reset = app_register_factory_reset();
    if (factory_reset != ESP_OK) {
        ESP_LOGE(kTag, "恢复出厂设置接口注册失败：%s", esp_err_to_name(factory_reset));
    }
    board_ble_resume_update(otaServicePendingVerification());

    // 普通定时轮播复用 RTC 时间，只有天气等联网业务按需拉起 STA。
    lumenfolio::board_wifi::status_t boot_wifi = {};
    board_wifi_get_status(&boot_wifi);
    if (boot_wifi.configured && (!s_wake.timer || plugged || otaServicePendingVerification())) {
        const esp_err_t wifi = board_wifi_start_sta();
        if (wifi != ESP_OK) ESP_LOGW(kTag, "Wi-Fi 未启动：%s", esp_err_to_name(wifi));
    }

    ESP_LOGI(kTag, "board ready");
    ESP_LOGI(kTag, "epd   sclk=%d mosi=%d miso=%d cs0=%d cs1=%d dc=%d rst=%d busy=%d",
             lumenfolio::board::kEpdSclk, lumenfolio::board::kEpdMosi, lumenfolio::board::kEpdMiso,
             lumenfolio::board::kEpdCs0, lumenfolio::board::kEpdCs1, lumenfolio::board::kEpdDc,
             lumenfolio::board::kEpdRst, lumenfolio::board::kEpdBusy);
    ESP_LOGI(kTag, "sd    clk=%d cmd=%d d0=%d d1=%d d2=%d d3=%d cd=%d",
             lumenfolio::board::kSdClk, lumenfolio::board::kSdCmd, lumenfolio::board::kSdD0,
             lumenfolio::board::kSdD1, lumenfolio::board::kSdD2, lumenfolio::board::kSdD3,
             lumenfolio::board::kSdCardDetect);
    ESP_LOGI(kTag, "keys  %d %d %d | led=%d | i2c sda=%d scl=%d",
             lumenfolio::board::kKey1, lumenfolio::board::kKey2, lumenfolio::board::kKey3,
             lumenfolio::board::kLedWs2812, lumenfolio::board::kI2cSda, lumenfolio::board::kI2cScl);
    ESP_LOGI(kTag, "pwr   en=%d adc=%d ctl=%d chg=%d full=%d",
             lumenfolio::board::kPeriphPowerEn, lumenfolio::board::kBatteryAdc, lumenfolio::board::kBatteryAdcCtl,
             lumenfolio::board::kPowerChgStat, lumenfolio::board::kPowerFullStat);

    // 刷屏命令共用一条队列：按键、串口控制台、HTTP 控制台。
    s_cmds = xQueueCreate(kDisplayQueueSize, sizeof(display_request));
    if (s_cmds == nullptr) {
        ESP_LOGE(kTag, "命令队列创建失败");
    }

    // 唤醒的那一下按键本身就是一次操作，补投成命令，否则用户得按第二次才看得到画面。
    if (s_restore_requested.load()) {
        s_interactive_wake.store(true);
        ESP_LOGI(kTag, "%s", factory_screen_pending
                     ? "恢复出厂画面待显示，检查供电后单次刷新"
                     : "上次画面待恢复，检查供电后从 SD 读取");
    } else if (s_wake.key && s_wake.which != BOARD_KEY_AUX) {
        ESP_LOGI(kTag, "按键唤醒，按 KEY%d 处理", (int)s_wake.which + 1);
        app_post_display(cmd_for_key(s_wake.which));
    } else if (refresh_on_start) {
        app_post_display(display_cmd::refresh);
    }

    // 调试串口：USB-SERIAL-JTAG 的输入方向，和日志同一个口。
    s_serial_console_stopped = xSemaphoreCreateBinary();
    usb_serial_jtag_driver_config_t serial_cfg = {};
    serial_cfg.tx_buffer_size = 256;
    serial_cfg.rx_buffer_size = 256;
    if (usb_serial_jtag_driver_install(&serial_cfg) == ESP_OK) {
        if (xTaskCreate(serial_cmd_task, "serial_cmd", 5120, nullptr, 3, &s_serial_task) != pdPASS) {
            s_serial_task = nullptr;
            ESP_LOGE(kTag, "串口命令任务创建失败");
        }
    } else {
        ESP_LOGW(kTag, "USB 串口驱动安装失败，串口命令不可用");
    }

    if (!s_cmds || !s_display_signal ||
        xTaskCreate(display_task, "display", 20480, nullptr, 5, nullptr) != pdPASS) {
        s_display_state = display_state::dead;
        s_last_result = "display-start-failed";
        ESP_LOGE(kTag, "显示任务创建失败");
    }

    // 睡眠由独立任务看管：显示任务挂了也不能让设备一直醒着耗电。
    if (xTaskCreate(power_guard_task, "power_guard", 3072, nullptr, 4, &s_guard_task) != pdPASS) {
        ESP_LOGE(kTag, "电源守护任务创建失败");
    }
    if (xTaskCreate(storage_hotplug_task, "sd_hotplug", 4096, nullptr, 3, &s_hotplug_task) != pdPASS) {
        ESP_LOGE(kTag, "SD 热插拔检测任务创建失败");
        s_hotplug_task = nullptr;
    }
    if (usb_disk_init() != ESP_OK) {
        ESP_LOGE(kTag, "USB 移动磁盘任务创建失败");
    }

    // 未通过自检时仍提供维修接口，待验证镜像由 OTA 超时回滚。
    if (sleep_ready && s_power_task && s_guard_task && s_hotplug_task && !storage_recovery_pending &&
        browse == ESP_OK && wifi_config == ESP_OK && factory_reset == ESP_OK) {
        report_startup_success();
    } else {
        ESP_LOGE(kTag, "启动自检未通过，暂停 OTA 确认");
    }
}
