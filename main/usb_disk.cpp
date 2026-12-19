#include "usb_disk.h"
#include "device_name.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "app.h"
#include "board_pins.h"
#include "board_sd.h"
#include "board_power.h"
#include "hal/usb_serial_jtag_hal.h"
#include "board_wifi.h"
#include "console.h"
#include "driver/sdmmc_host.h"
#include "driver/usb_serial_jtag.h"
#include "esp_log.h"
#include "esp_private/usb_phy.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_fsm.h"
#include "sdmmc_cmd.h"
#include "tusb.h"

namespace {

constexpr const char *kTag = "usb_disk";
constexpr uint32_t kPollMs = 250;
constexpr int64_t kUnplugDebounceUs = 1500000;
constexpr uint32_t kTakeoverRetryUs = 200 * 1000;
constexpr uint32_t kStartRetryUs = 1000 * 1000;
constexpr uint32_t kXferLedHoldUs = 450 * 1000;
constexpr uint32_t kEnumerationGraceUs = 5 * 1000 * 1000;
constexpr uint32_t kSessionDoneGraceUs = 5 * 1000 * 1000;
constexpr size_t kSectorScratchBytes = 4096;
constexpr uint8_t kAscMediumNotPresent = 0x3A;
constexpr uint8_t kAscInvalidCommand = 0x20;
constexpr uint8_t kAscWriteError = 0x0C;
constexpr uint8_t kAscReadError = 0x11;

alignas(4) uint8_t s_sector_scratch[kSectorScratchBytes];

std::atomic<usb_disk_state> s_state{usb_disk_state::disabled};
std::atomic<const char *> s_error{nullptr};
std::atomic<bool> s_session_active{false};
std::atomic<bool> s_media_ready{false};
std::atomic<bool> s_host_seen{false};
std::atomic<bool> s_eject_requested{false};
std::atomic<bool> s_disconnect_requested{false};
std::atomic<bool> s_io_error{false};
std::atomic<bool> s_stopping{false};
std::atomic<bool> s_ever_mounted{false};
std::atomic<bool> s_xfer_led_on{false};

std::mutex s_task_lock;
TaskHandle_t s_task = nullptr;
usb_phy_handle_t s_phy = nullptr;
bool s_tusb_started = false;
bool s_serial_suspended = false;
bool s_maintenance_held = false;
// 安全弹出或会话级 I/O 错误后保持已结束状态，直到拔线或用户重新切换模式。
bool s_session_done = false;
bool s_written = false;
bool s_last_desired = false;
int64_t s_session_start_us = 0;
int64_t s_last_takeover_attempt_us = 0;
int64_t s_last_start_attempt_us = 0;
int64_t s_session_done_at_us = 0;
int64_t s_last_io_us = 0;
int64_t s_unpowered_since_us = 0;

sdmmc_host_t s_host = {};
sdmmc_card_t *s_card = nullptr;
bool s_host_ready = false;

extern "C" void usb_descriptors_init();

void set_state(usb_disk_state state)
{
    if (s_state.exchange(state) != state) app_status_changed();
}

void set_error(const char *error)
{
    s_error.store(error);
}

void clear_activity_led()
{
    if (s_xfer_led_on.exchange(false)) {
        (void)led_state_set(LED_STATE_USB_XFER, false);
    }
}

void clear_disk_led()
{
    clear_activity_led();
    (void)led_state_set(LED_STATE_USB_DISK, false);
}

void mark_activity()
{
    s_last_io_us = esp_timer_get_time();
    if (!s_xfer_led_on.exchange(true)) {
        (void)led_state_set(LED_STATE_USB_XFER, true);
    }
}

void service_activity_led()
{
    if (s_xfer_led_on.load() && esp_timer_get_time() - s_last_io_us > kXferLedHoldUs) {
        clear_activity_led();
    }
}

/**
 * @brief 判断是否值得维持 OTG 会话。
 *
 * 充电器没有 USB 主机枚举，因此不会启动 OTG；真正是否交接 SD 卡仍由 SCSI
 * 主机命令决定。OTG 已启动后以 TinyUSB 挂载状态为准，并给首次枚举留出宽限。
 */
bool cable_present()
{
    if (!s_session_active.load()) return usb_serial_jtag_is_connected();
    // S3 内置 PHY 在电池供电下拔线可能只报告挂起。电脑选择性挂起仍供电，继续保留介质。
    if (tud_mounted()) {
        if (!tud_suspended() || board_power_charge() != BOARD_CHARGE_IDLE) {
            s_unpowered_since_us = 0;
            return true;
        }
        const int64_t now = esp_timer_get_time();
        if (!s_unpowered_since_us) s_unpowered_since_us = now;
        return now - s_unpowered_since_us < kUnplugDebounceUs;
    }
    if (!s_ever_mounted.load() &&
        esp_timer_get_time() - s_session_start_us < kEnumerationGraceUs) {
        return true;
    }
    return false;
}

void deinit_raw_sd()
{
    if (s_host_ready) {
        if (s_host.flags & SDMMC_HOST_FLAG_DEINIT_ARG) {
            if (s_host.deinit_p != nullptr) s_host.deinit_p(s_host.slot);
        } else if (s_host.deinit != nullptr) {
            s_host.deinit();
        }
        s_host_ready = false;
    }
    if (s_card != nullptr) {
        free(s_card);
        s_card = nullptr;
    }
}

/**
 * @brief 在 FAT 卸载后重新初始化 SDMMC，直接提供原始扇区访问。
 *
 * 此路径不挂载文件系统，也不执行格式化；失败时由调用方释放维护锁并唤醒热插拔重挂。
 */
bool init_raw_sd()
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk = lumenfolio::board::kSdClk;
    slot.cmd = lumenfolio::board::kSdCmd;
    slot.d0 = lumenfolio::board::kSdD0;
    slot.d1 = lumenfolio::board::kSdD1;
    slot.d2 = lumenfolio::board::kSdD2;
    slot.d3 = lumenfolio::board::kSdD3;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.flags = 0;

    esp_err_t err = host.init();
    if (err != ESP_OK) {
        set_error("sd_host_init");
        return false;
    }
    err = sdmmc_host_init_slot(host.slot, &slot);
    if (err != ESP_OK) {
        (void)sdmmc_host_deinit();
        set_error("sd_slot_init");
        return false;
    }

    auto *card = static_cast<sdmmc_card_t *>(calloc(1, sizeof(sdmmc_card_t)));
    if (card == nullptr) {
        (void)sdmmc_host_deinit();
        set_error("sd_no_mem");
        return false;
    }
    err = sdmmc_card_init(&host, card);
    if (err != ESP_OK) {
        free(card);
        (void)sdmmc_host_deinit();
        set_error("sd_card_init");
        return false;
    }
    if (card->csd.capacity == 0 || card->csd.sector_size == 0 ||
        card->csd.sector_size > kSectorScratchBytes) {
        free(card);
        (void)sdmmc_host_deinit();
        set_error("sd_geometry");
        return false;
    }

    s_host = host;
    s_card = card;
    s_host_ready = true;
    return true;
}

void release_storage();

/**
 * @brief 在主机完成握手且相框空闲后，独占并卸载 FAT，再把原始卡交给 MSC。
 */
bool try_takeover()
{
    if (!board_sd_present()) {
        set_error("no_card");
        return false;
    }
    if (!app_storage_maintenance_begin()) {
        return false;
    }
    s_maintenance_held = true;

    const esp_err_t err = board_sd_unmount();
    if (err == ESP_OK) device_name_on_usb_disk_enter();
    if (err != ESP_OK || !init_raw_sd()) {
        if (err != ESP_OK) set_error("sd_unmount");
        release_storage();
        return false;
    }

    s_written = false;
    s_media_ready.store(true);
    s_error.store(nullptr);
    set_state(usb_disk_state::connected);
    (void)led_state_set(LED_STATE_USB_DISK, true);
    ESP_LOGI(kTag, "SD 卡已交给 USB 主机");
    return true;
}

/** @brief 先关闭原始扇区访问，再在维护锁内恢复 FAT 和播放列表。 */
void release_storage()
{
    s_media_ready.store(false);
    clear_disk_led();
    deinit_raw_sd();
    if (s_maintenance_held) {
        device_name_on_usb_disk_exit();
        if (!app_restore_usb_storage()) set_error("sd_remount");
        s_maintenance_held = false;
        app_storage_maintenance_end();
    }
}

/** @brief ESP32-S3 的 OTG 与 Serial/JTAG 共用内部 PHY，卸载后显式切回串口。 */
void restore_serial_phy()
{
    if (s_phy) {
        (void)usb_del_phy(s_phy);
        s_phy = nullptr;
    }
    usb_serial_jtag_hal_phy_set_external(nullptr, false);
    app_serial_console_resume();
}

void stop_session()
{
    s_stopping.store(true);
    release_storage();
    if (s_tusb_started) {
        (void)tusb_deinit(0);
        s_tusb_started = false;
    }

    s_host_seen.store(false);
    s_eject_requested.store(false);
    s_disconnect_requested.store(false);
    s_io_error.store(false);
    s_ever_mounted.store(false);
    if (s_serial_suspended) {
        s_serial_suspended = false;
        restore_serial_phy();
    }
    s_session_active.store(false);
    if (s_error.load() != nullptr) {
        set_state(usb_disk_state::error);
    } else {
        set_state(board_wifi_usb_disk_mode() ? usb_disk_state::idle : usb_disk_state::disabled);
    }
    s_stopping.store(false);
}

/**
 * @brief 暂停串口控制台并启动 CDC+MSC 设备栈，进入等待主机握手状态。
 */
bool start_session()
{
    if (!app_serial_console_suspend()) {
        set_error("serial_busy");
        set_state(usb_disk_state::error);
        return false;
    }
    s_serial_suspended = true;
    usb_descriptors_init();

    usb_phy_config_t phy_config = {};
    phy_config.controller = USB_PHY_CTRL_OTG;
    phy_config.target = USB_PHY_TARGET_INT;
    phy_config.otg_mode = USB_OTG_MODE_DEVICE;
    phy_config.otg_speed = USB_PHY_SPEED_FULL;
    esp_err_t err = usb_new_phy(&phy_config, &s_phy);
    if (err != ESP_OK || s_phy == nullptr) {
        s_serial_suspended = false;
        restore_serial_phy();
        set_error("usb_phy");
        set_state(usb_disk_state::error);
        return false;
    }

    tusb_rhport_init_t rhport = {};
    rhport.role = TUSB_ROLE_DEVICE;
    rhport.speed = TUSB_SPEED_FULL;
    if (!tusb_rhport_init(0, &rhport)) {
        s_serial_suspended = false;
        restore_serial_phy();
        set_error("usb_init");
        set_state(usb_disk_state::error);
        return false;
    }

    s_tusb_started = true;
    s_session_active.store(true);
    s_unpowered_since_us = 0;
    s_session_start_us = esp_timer_get_time();
    s_last_takeover_attempt_us = 0;
    s_host_seen.store(false);
    s_eject_requested.store(false);
    s_disconnect_requested.store(false);
    s_io_error.store(false);
    s_ever_mounted.store(false);
    s_error.store(nullptr);
    set_state(usb_disk_state::waiting_host);
    ESP_LOGI(kTag, "USB 移动磁盘会话已启动，等待主机握手");
    return true;
}

/**
 * @brief 结束一次会话；只有主机仍连接时才抑制自动重启，拔线后允许重新枚举。
 */
void release_and_stop()
{
    const bool host_still_connected =
        !s_disconnect_requested.load() && (tud_mounted() || s_eject_requested.load());
    stop_session();
    s_session_done = host_still_connected;
    if (host_still_connected && board_wifi_usb_disk_mode() && !s_error.load()) {
        set_state(usb_disk_state::ejected);
    }
    s_session_done_at_us = host_still_connected ? esp_timer_get_time() : 0;
}

/** @brief 先校验完整请求。连续整扇区批量传输，只有部分扇区写入需要读改写。 */
esp_err_t transfer_sectors(uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t remaining, bool write)
{
    if (!s_card || !board_sd_present()) return ESP_ERR_INVALID_STATE;
    const uint32_t sector = s_card->csd.sector_size;
    const uint32_t capacity = s_card->csd.capacity;
    if (offset >= sector || lba >= capacity ||
        uint64_t(offset) + remaining > uint64_t(capacity - lba) * sector) {
        return ESP_ERR_INVALID_SIZE;
    }
    while (remaining) {
        const bool partial = offset != 0 || remaining < sector;
        const uint32_t count = partial ? 1 : std::min<uint32_t>(remaining, sizeof(s_sector_scratch)) / sector;
        const uint32_t bytes = std::min(remaining, count * sector - offset);
        if (!write || partial) {
            const esp_err_t err = sdmmc_read_sectors(s_card, s_sector_scratch, lba, count);
            if (err != ESP_OK) return err;
        }
        if (write) {
            memcpy(s_sector_scratch + offset, buffer, bytes);
            const esp_err_t err = sdmmc_write_sectors(s_card, s_sector_scratch, lba, count);
            if (err != ESP_OK) return err;
        } else {
            memcpy(buffer, s_sector_scratch + offset, bytes);
        }
        buffer += bytes;
        remaining -= bytes;
        lba += count;
        offset = 0;
    }
    return ESP_OK;
}

void cdc_write(const char *data, size_t size)
{
    if (data == nullptr || size == 0 || !tud_cdc_connected()) return;
    size_t sent = 0;
    while (sent < size) {
        const uint32_t available = tud_cdc_write_available();
        if (available == 0) break;
        const uint32_t chunk = std::min<uint32_t>(available, size - sent);
        const uint32_t written = tud_cdc_write(data + sent, chunk);
        if (written == 0) break;
        sent += written;
    }
    (void)tud_cdc_write_flush();
}

void handle_cdc_line(const char *line)
{
    char out[512] = {};
    if (strncmp(line, "!weather ", 9) == 0) {
        snprintf(out, sizeof(out), "weather provision failed: USB disk mode active\n");
    } else {
        console_execute(line, out, sizeof(out));
    }
    cdc_write(out, strlen(out));
}

void poll_cdc_console()
{
    static char line[192] = {};
    static size_t length = 0;

    while (tud_cdc_available() > 0) {
        uint8_t ch = 0;
        if (tud_cdc_read(&ch, 1) != 1) break;
        if (ch == '\r' || ch == '\n') {
            if (length == 0) continue;
            line[length] = '\0';
            handle_cdc_line(line);
            length = 0;
            continue;
        }
        if (ch == 0x08 || ch == 0x7f) {
            if (length > 0) --length;
            continue;
        }
        if (ch >= 0x20 && ch < 0x7f && length + 1 < sizeof(line)) {
            line[length++] = static_cast<char>(ch);
            if (line[0] != '!') cdc_write(reinterpret_cast<const char *>(&ch), 1);
        }
    }
}

/**
 * @brief 驱动一次会话状态机：处理控制台、主机握手、安全弹出、拔线和存储交接。
 */
void service_session()
{
    service_activity_led();
    poll_cdc_console();

    if (s_eject_requested.load() || s_disconnect_requested.load() || s_io_error.load() || !cable_present() ||
        (s_media_ready.load() && !board_sd_present())) {
        if (s_io_error.load()) set_error("io_error");
        release_and_stop();
        return;
    }

    const bool desired = board_wifi_usb_disk_mode();
    const usb_disk_state state = s_state.load();
    if (!desired && state != usb_disk_state::connected && state != usb_disk_state::ejecting) {
        stop_session();
        return;
    }

    switch (state) {
    case usb_disk_state::waiting_host:
        if (tud_mounted() && !tud_suspended() && s_host_seen.load()) set_state(usb_disk_state::waiting_idle);
        break;
    case usb_disk_state::waiting_idle: {
        const int64_t now = esp_timer_get_time();
        if (tud_mounted() && !tud_suspended() && now - s_last_takeover_attempt_us >= kTakeoverRetryUs) {
            s_last_takeover_attempt_us = now;
            (void)try_takeover();
        }
        break;
    }
    case usb_disk_state::connected:
        if (!desired) {
            set_state(usb_disk_state::ejecting);
            ESP_LOGI(kTag, "已关闭移动磁盘设置，等待电脑安全弹出");
        }
        break;
    case usb_disk_state::ejecting:
        if (desired) set_state(usb_disk_state::connected);
        break;
    default:
        break;
    }
}

/**
 * @brief USB 移动磁盘管理任务；所有 TinyUSB 回调与 SD 原始访问都在此任务串行执行。
 */
void usb_disk_task(void *)
{
    for (;;) {
        const bool desired = board_wifi_usb_disk_mode();
        if (desired && !s_last_desired) {
            s_session_done = false;
            s_session_done_at_us = 0;
            s_last_start_attempt_us = 0;
            set_error(nullptr);
        }
        s_last_desired = desired;

        if (s_session_active.load()) {
            tud_task_ext(10, false);
            service_session();
            continue;
        }

        if (!desired) {
            s_session_done = false;
            s_session_done_at_us = 0;
            s_last_start_attempt_us = 0;
            set_error(nullptr);
            set_state(usb_disk_state::disabled);
            // 关闭时交还内部栈。与通知方串行复核开关，避免漏掉同时发生的重新启用。
            {
                std::lock_guard lock(s_task_lock);
                if (board_wifi_usb_disk_mode()) continue;
                s_task = nullptr;
            }
            vTaskDelete(nullptr);
            return;
        } else if (s_session_done) {
            const int64_t now = esp_timer_get_time();
            if (now - s_session_done_at_us >= kSessionDoneGraceUs &&
                !usb_serial_jtag_is_connected()) {
                s_session_done = false;
                s_session_done_at_us = 0;
                s_last_start_attempt_us = 0;
                set_error(nullptr);
                if (s_state.load() != usb_disk_state::idle) set_state(usb_disk_state::idle);
            }
        } else if (!cable_present()) {
            s_session_done = false;
            s_session_done_at_us = 0;
            s_last_start_attempt_us = 0;
            set_error(nullptr);
            if (s_state.load() != usb_disk_state::idle) set_state(usb_disk_state::idle);
        } else {
            const int64_t now = esp_timer_get_time();
            if (s_last_start_attempt_us == 0 ||
                now - s_last_start_attempt_us >= kStartRetryUs) {
                s_last_start_attempt_us = now;
                if (start_session()) {
                    s_last_start_attempt_us = 0;
                    s_session_done_at_us = 0;
                    continue;
                }
            }
        }

        // 电池待机时只等配置和供电通知。供电期间允许主机延迟枚举。
        const bool poll = desired && (s_session_done || board_power_charge() != BOARD_CHARGE_IDLE ||
                                     usb_serial_jtag_is_connected());
        (void)ulTaskNotifyTake(pdTRUE, poll ? pdMS_TO_TICKS(kPollMs) : portMAX_DELAY);
    }
}

}  // namespace

extern "C" void tud_mount_cb(void)
{
    s_ever_mounted.store(true);
}

extern "C" void tud_umount_cb(void)
{
    if (!s_stopping.load()) s_disconnect_requested.store(true);
}

extern "C" void tud_suspend_cb(bool remote_wakeup_en)
{
    (void)remote_wakeup_en;
}

extern "C" void tud_resume_cb(void)
{
}

extern "C" void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8],
                                   uint8_t product_id[16], uint8_t product_rev[4])
{
    (void)lun;
    s_host_seen.store(true);
    memcpy(vendor_id, "LumenFol", 8);
    memset(product_id, 0, 16);
    memcpy(product_id, "LumenFolio SD", 13);
    memset(product_rev, 0, 4);
    memcpy(product_rev, "1.0", 3);
}

extern "C" bool tud_msc_test_unit_ready_cb(uint8_t lun)
{
    s_host_seen.store(true);
    if (s_media_ready.load() && !s_eject_requested.load()) return true;
    tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, kAscMediumNotPresent, 0);
    return false;
}

extern "C" void tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size)
{
    (void)lun;
    s_host_seen.store(true);
    if (s_media_ready.load() && s_card != nullptr) {
        *block_count = static_cast<uint32_t>(s_card->csd.capacity);
        *block_size = static_cast<uint16_t>(s_card->csd.sector_size);
    } else {
        *block_count = 0;
        *block_size = 0;
    }
}

extern "C" bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition,
                                      bool start, bool load_eject)
{
    (void)lun;
    (void)power_condition;
    s_host_seen.store(true);
    (void)start;
    (void)load_eject;
    return true;
}

/** @brief 等弹出命令的状态包送达主机再切回串口，避免 Windows 将安全弹出判为异常拔出。 */
extern "C" void tud_msc_scsi_complete_cb(uint8_t lun, uint8_t const cmd[16])
{
    if (lun == 0 && cmd[0] == SCSI_CMD_START_STOP_UNIT && (cmd[4] & 3) == 2) {
        s_eject_requested.store(true);
    }
}

extern "C" bool tud_msc_prevent_allow_medium_removal_cb(uint8_t lun,
                                                        uint8_t prohibit_removal,
                                                        uint8_t control)
{
    (void)lun;
    (void)prohibit_removal;
    (void)control;
    return true;
}

extern "C" bool tud_msc_is_writable_cb(uint8_t lun)
{
    (void)lun;
    return s_media_ready.load() && !s_eject_requested.load();
}

extern "C" int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset,
                                     void *buffer, uint32_t bufsize)
{
    if (lun != 0 || !s_media_ready.load() || s_eject_requested.load() ||
        buffer == nullptr || bufsize == 0) {
        tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, kAscMediumNotPresent, 0);
        return -1;
    }
    const esp_err_t err = transfer_sectors(lba, offset, static_cast<uint8_t *>(buffer), bufsize, false);
    if (err != ESP_OK) {
        s_io_error.store(true);
        tud_msc_set_sense(lun, SCSI_SENSE_MEDIUM_ERROR, kAscReadError, 0);
        return -1;
    }
    mark_activity();
    return static_cast<int32_t>(bufsize);
}

extern "C" int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset,
                                      uint8_t *buffer, uint32_t bufsize)
{
    if (lun != 0 || !s_media_ready.load() || s_eject_requested.load() ||
        buffer == nullptr || bufsize == 0) {
        tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, kAscMediumNotPresent, 0);
        return -1;
    }
    if (!s_written) {
        app_usb_written();
        s_written = true;
    }
    const esp_err_t err = transfer_sectors(lba, offset, buffer, bufsize, true);
    if (err != ESP_OK) {
        s_io_error.store(true);
        tud_msc_set_sense(lun, SCSI_SENSE_MEDIUM_ERROR, kAscWriteError, 0);
        return -1;
    }
    mark_activity();
    return static_cast<int32_t>(bufsize);
}

extern "C" int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16],
                                   void *buffer, uint16_t bufsize)
{
    (void)buffer;
    (void)bufsize;
    s_host_seen.store(true);
    if (scsi_cmd[0] == 0x35) return 0;  // SYNCHRONIZE CACHE：写入已同步完成
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, kAscInvalidCommand, 0);
    return -1;
}

esp_err_t usb_disk_init()
{
    std::lock_guard lock(s_task_lock);
    if (s_task != nullptr) {
        xTaskNotifyGive(s_task);
        return ESP_OK;
    }
    if (!board_wifi_usb_disk_mode()) {
        set_error(nullptr);
        set_state(usb_disk_state::disabled);
        return ESP_OK;
    }
    if (xTaskCreatePinnedToCore(usb_disk_task, "usb_disk", 12288, nullptr, 4, &s_task, 0) != pdPASS) {
        s_task = nullptr;
        set_error("no-memory");
        set_state(usb_disk_state::error);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void usb_disk_notify_config_changed()
{
    (void)usb_disk_init();
}

bool usb_disk_active()
{
    return s_session_active.load();
}

bool usb_disk_busy()
{
    return s_session_active.load();
}

bool usb_disk_media_ready()
{
    return s_media_ready.load();
}

usb_disk_state usb_disk_current_state()
{
    return s_state.load();
}

const char *usb_disk_state_name()
{
    switch (s_state.load()) {
    case usb_disk_state::disabled: return "disabled";
    case usb_disk_state::idle: return "idle";
    case usb_disk_state::ejected: return "ejected";
    case usb_disk_state::waiting_host: return "waiting_host";
    case usb_disk_state::waiting_idle: return "waiting_idle";
    case usb_disk_state::connected: return "connected";
    case usb_disk_state::ejecting: return "ejecting";
    case usb_disk_state::error: return "error";
    default: return "unknown";
    }
}

const char *usb_disk_error_name()
{
    const char *error = s_error.load();
    return error != nullptr ? error : "";
}
