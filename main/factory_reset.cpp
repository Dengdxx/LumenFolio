#include "factory_reset.h"

#include <cstdio>
#include <cstring>

#include "app.h"
#include "board_ble.h"
#include "board_sd.h"
#include "board_wifi.h"
#include "device_name.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "ota_service.h"
#include "ota_update.h"
#include "playlist.h"
#include "request_auth.h"
#include "reset_marker.h"
#include "storage_fault_hooks.h"
#include "storage_reset_policy.h"

#ifdef LUMEN_STORAGE_HOST_TEST
esp_err_t device_name_init()
{
    return ESP_OK;
}

esp_err_t device_name_factory_reset()
{
    return ESP_OK;
}
#endif

namespace {

constexpr const char *kTag = "factory_reset";
constexpr uint32_t kRebootDelayMs = 1500;
constexpr char kConfirmBody[] = "{\"confirm\":true}";
constexpr size_t kConfirmBytes = sizeof(kConfirmBody) - 1;
constexpr size_t kMaxBackupEntries = 96;
constexpr size_t kMaxEraseKeys = 64;

constexpr char kMarkerNamespace[] = "lf_factory";
constexpr char kMarkerKey[] = "pending_v2";
constexpr char kLegacyMarkerKey[] = "pending";
constexpr char kScreenMarkerKey[] = "screen_v1";
constexpr size_t kScreenMarkerBytes = 16;
constexpr uint32_t kScreenMarkerMagic = 0x5352464cU;
constexpr uint16_t kScreenMarkerVersion = 1;
constexpr uint8_t kMaxScreenAttempts = 3;
constexpr char kWifiNamespace[] = "wifi";
constexpr char kBleNamespace[] = "nimble_bond";
constexpr char kPowerNamespace[] = "power";
constexpr char kWifiDriverNamespace[] = "nvs.net80211";
constexpr char kDeviceNamespace[] = "device";

struct BackedEntry {
    char namespace_name[NVS_NS_NAME_MAX_SIZE];
    char key[NVS_KEY_NAME_MAX_SIZE];
    nvs_type_t type;
    uint8_t *data;
    size_t size;
};

struct Backup {
    BackedEntry entries[kMaxBackupEntries];
    size_t count;
};

struct ResetApplyResult {
    board_sd_reset_counts counts;
    bool rolled_back;
};

enum class MarkerState : uint8_t {
    none,
    valid,
    legacy,
    invalid,
};

enum class ScreenMarkerState : uint8_t {
    absent,
    valid,
    invalid,
};

void clear_backup(Backup &backup)
{
    for (size_t index = 0; index < backup.count; ++index) {
        if (backup.entries[index].data != nullptr) {
            memset(backup.entries[index].data, 0, backup.entries[index].size);
            heap_caps_free(backup.entries[index].data);
        }
    }
    memset(&backup, 0, sizeof(backup));
}

esp_err_t read_entry_value(nvs_handle_t handle, const nvs_entry_info_t &info, BackedEntry &entry)
{
    memset(&entry, 0, sizeof(entry));
    strlcpy(entry.namespace_name, info.namespace_name, sizeof(entry.namespace_name));
    strlcpy(entry.key, info.key, sizeof(entry.key));
    entry.type = info.type;

    auto allocate = [&entry](size_t size) -> bool {
        entry.data = static_cast<uint8_t *>(heap_caps_malloc(size ? size : 1, MALLOC_CAP_8BIT));
        entry.size = size;
        return entry.data != nullptr;
    };

    switch (info.type) {
    case NVS_TYPE_U8: {
        uint8_t value = 0;
        const esp_err_t err = nvs_get_u8(handle, info.key, &value);
        if (err != ESP_OK || !allocate(sizeof(value))) return err == ESP_OK ? ESP_ERR_NO_MEM : err;
        memcpy(entry.data, &value, sizeof(value));
        return ESP_OK;
    }
    case NVS_TYPE_I8: {
        int8_t value = 0;
        const esp_err_t err = nvs_get_i8(handle, info.key, &value);
        if (err != ESP_OK || !allocate(sizeof(value))) return err == ESP_OK ? ESP_ERR_NO_MEM : err;
        memcpy(entry.data, &value, sizeof(value));
        return ESP_OK;
    }
    case NVS_TYPE_U16: {
        uint16_t value = 0;
        const esp_err_t err = nvs_get_u16(handle, info.key, &value);
        if (err != ESP_OK || !allocate(sizeof(value))) return err == ESP_OK ? ESP_ERR_NO_MEM : err;
        memcpy(entry.data, &value, sizeof(value));
        return ESP_OK;
    }
    case NVS_TYPE_I16: {
        int16_t value = 0;
        const esp_err_t err = nvs_get_i16(handle, info.key, &value);
        if (err != ESP_OK || !allocate(sizeof(value))) return err == ESP_OK ? ESP_ERR_NO_MEM : err;
        memcpy(entry.data, &value, sizeof(value));
        return ESP_OK;
    }
    case NVS_TYPE_U32: {
        uint32_t value = 0;
        const esp_err_t err = nvs_get_u32(handle, info.key, &value);
        if (err != ESP_OK || !allocate(sizeof(value))) return err == ESP_OK ? ESP_ERR_NO_MEM : err;
        memcpy(entry.data, &value, sizeof(value));
        return ESP_OK;
    }
    case NVS_TYPE_I32: {
        int32_t value = 0;
        const esp_err_t err = nvs_get_i32(handle, info.key, &value);
        if (err != ESP_OK || !allocate(sizeof(value))) return err == ESP_OK ? ESP_ERR_NO_MEM : err;
        memcpy(entry.data, &value, sizeof(value));
        return ESP_OK;
    }
    case NVS_TYPE_U64: {
        uint64_t value = 0;
        const esp_err_t err = nvs_get_u64(handle, info.key, &value);
        if (err != ESP_OK || !allocate(sizeof(value))) return err == ESP_OK ? ESP_ERR_NO_MEM : err;
        memcpy(entry.data, &value, sizeof(value));
        return ESP_OK;
    }
    case NVS_TYPE_I64: {
        int64_t value = 0;
        const esp_err_t err = nvs_get_i64(handle, info.key, &value);
        if (err != ESP_OK || !allocate(sizeof(value))) return err == ESP_OK ? ESP_ERR_NO_MEM : err;
        memcpy(entry.data, &value, sizeof(value));
        return ESP_OK;
    }
    case NVS_TYPE_FLOAT: {
        float value = 0;
        const esp_err_t err = nvs_get_float(handle, info.key, &value);
        if (err != ESP_OK || !allocate(sizeof(value))) return err == ESP_OK ? ESP_ERR_NO_MEM : err;
        memcpy(entry.data, &value, sizeof(value));
        return ESP_OK;
    }
    case NVS_TYPE_DOUBLE: {
        double value = 0;
        const esp_err_t err = nvs_get_double(handle, info.key, &value);
        if (err != ESP_OK || !allocate(sizeof(value))) return err == ESP_OK ? ESP_ERR_NO_MEM : err;
        memcpy(entry.data, &value, sizeof(value));
        return ESP_OK;
    }
    case NVS_TYPE_STR: {
        size_t length = 0;
        esp_err_t err = nvs_get_str(handle, info.key, nullptr, &length);
        if (err != ESP_OK || !allocate(length)) return err == ESP_OK ? ESP_ERR_NO_MEM : err;
        err = nvs_get_str(handle, info.key, reinterpret_cast<char *>(entry.data), &length);
        if (err != ESP_OK) {
            heap_caps_free(entry.data);
            entry.data = nullptr;
            entry.size = 0;
        }
        return err;
    }
    case NVS_TYPE_BLOB: {
        size_t length = 0;
        esp_err_t err = nvs_get_blob(handle, info.key, nullptr, &length);
        if (err != ESP_OK || !allocate(length)) return err == ESP_OK ? ESP_ERR_NO_MEM : err;
        err = nvs_get_blob(handle, info.key, entry.data, &length);
        if (err != ESP_OK) {
            heap_caps_free(entry.data);
            entry.data = nullptr;
            entry.size = 0;
        }
        return err;
    }
    default:
        return ESP_ERR_NOT_SUPPORTED;
    }
}

esp_err_t capture_namespace(Backup &backup, const char *namespace_name, bool preserve_power_screen)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(namespace_name, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;

    nvs_iterator_t iterator = nullptr;
    err = nvs_entry_find_in_handle(handle, NVS_TYPE_ANY, &iterator);
    while (err == ESP_OK) {
        nvs_entry_info_t info = {};
        err = nvs_entry_info(iterator, &info);
        if (err != ESP_OK) break;
        if (lumenfolio::storage::reset_nvs_entry(namespace_name, info.key, preserve_power_screen)) {
            if (backup.count >= kMaxBackupEntries) {
                err = ESP_ERR_NO_MEM;
                break;
            }
            err = read_entry_value(handle, info, backup.entries[backup.count]);
            if (err != ESP_OK) break;
            ++backup.count;
        }
        err = nvs_entry_next(&iterator);
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    nvs_release_iterator(iterator);
    nvs_close(handle);
    return err;
}

esp_err_t capture_backup(Backup &backup, bool preserve_power_screen)
{
    memset(&backup, 0, sizeof(backup));
    esp_err_t err = capture_namespace(backup, kWifiNamespace, preserve_power_screen);
    if (err == ESP_OK) err = capture_namespace(backup, kBleNamespace, preserve_power_screen);
    if (err == ESP_OK) err = capture_namespace(backup, kPowerNamespace, preserve_power_screen);
    if (err == ESP_OK) err = capture_namespace(backup, kWifiDriverNamespace, preserve_power_screen);
    if (err == ESP_OK) err = capture_namespace(backup, kDeviceNamespace, preserve_power_screen);
    if (err != ESP_OK) clear_backup(backup);
    return err;
}

esp_err_t write_entry_value(nvs_handle_t handle, const BackedEntry &entry)
{
    switch (entry.type) {
    case NVS_TYPE_U8: {
        uint8_t value;
        memcpy(&value, entry.data, sizeof(value));
        return nvs_set_u8(handle, entry.key, value);
    }
    case NVS_TYPE_I8: {
        int8_t value;
        memcpy(&value, entry.data, sizeof(value));
        return nvs_set_i8(handle, entry.key, value);
    }
    case NVS_TYPE_U16: {
        uint16_t value;
        memcpy(&value, entry.data, sizeof(value));
        return nvs_set_u16(handle, entry.key, value);
    }
    case NVS_TYPE_I16: {
        int16_t value;
        memcpy(&value, entry.data, sizeof(value));
        return nvs_set_i16(handle, entry.key, value);
    }
    case NVS_TYPE_U32: {
        uint32_t value;
        memcpy(&value, entry.data, sizeof(value));
        return nvs_set_u32(handle, entry.key, value);
    }
    case NVS_TYPE_I32: {
        int32_t value;
        memcpy(&value, entry.data, sizeof(value));
        return nvs_set_i32(handle, entry.key, value);
    }
    case NVS_TYPE_U64: {
        uint64_t value;
        memcpy(&value, entry.data, sizeof(value));
        return nvs_set_u64(handle, entry.key, value);
    }
    case NVS_TYPE_I64: {
        int64_t value;
        memcpy(&value, entry.data, sizeof(value));
        return nvs_set_i64(handle, entry.key, value);
    }
    case NVS_TYPE_FLOAT: {
        float value;
        memcpy(&value, entry.data, sizeof(value));
        return nvs_set_float(handle, entry.key, value);
    }
    case NVS_TYPE_DOUBLE: {
        double value;
        memcpy(&value, entry.data, sizeof(value));
        return nvs_set_double(handle, entry.key, value);
    }
    case NVS_TYPE_STR:
        return nvs_set_str(handle, entry.key, reinterpret_cast<const char *>(entry.data));
    case NVS_TYPE_BLOB:
        return nvs_set_blob(handle, entry.key, entry.data, entry.size);
    default:
        return ESP_ERR_NOT_SUPPORTED;
    }
}

esp_err_t erase_key_if_present(nvs_handle_t handle, const char *key)
{
    const esp_err_t err = nvs_erase_key(handle, key);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

esp_err_t erase_known_keys(const char *namespace_name, const char *const *keys, size_t count)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(namespace_name, NVS_READWRITE, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    for (size_t index = 0; err == ESP_OK && index < count; ++index) {
        err = erase_key_if_present(handle, keys[index]);
    }
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

esp_err_t erase_power_restore_state(bool preserve_power_screen)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kPowerNamespace, NVS_READWRITE, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    err = erase_key_if_present(handle, "frame_v1");
    if (err == ESP_OK) err = erase_key_if_present(handle, "pending_frame");
    if (err == ESP_OK) err = erase_key_if_present(handle, "charge_hint");
    if (err == ESP_OK && !preserve_power_screen) err = erase_key_if_present(handle, "shut_scr");
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

esp_err_t erase_matching_namespace(const char *namespace_name, bool preserve_power_screen)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(namespace_name, NVS_READWRITE, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;

    char keys[kMaxEraseKeys][NVS_KEY_NAME_MAX_SIZE] = {};
    size_t count = 0;
    nvs_iterator_t iterator = nullptr;
    err = nvs_entry_find_in_handle(handle, NVS_TYPE_ANY, &iterator);
    while (err == ESP_OK) {
        nvs_entry_info_t info = {};
        err = nvs_entry_info(iterator, &info);
        if (err != ESP_OK) break;
        if (lumenfolio::storage::reset_nvs_entry(namespace_name, info.key, preserve_power_screen)) {
            if (count >= kMaxEraseKeys) {
                err = ESP_ERR_NO_MEM;
                break;
            }
            strlcpy(keys[count++], info.key, sizeof(keys[0]));
        }
        err = nvs_entry_next(&iterator);
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    nvs_release_iterator(iterator);
    for (size_t index = 0; err == ESP_OK && index < count; ++index) {
        err = erase_key_if_present(handle, keys[index]);
    }
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

esp_err_t erase_user_settings(bool preserve_power_screen)
{
    static constexpr const char *kWifiKeys[] = {"ssid", "password", "standby", "usb_disk"};
    esp_err_t err = erase_known_keys(kWifiNamespace, kWifiKeys, sizeof(kWifiKeys) / sizeof(kWifiKeys[0]));
    if (err == ESP_OK) err = erase_matching_namespace(kBleNamespace, false);
    if (err == ESP_OK) err = erase_power_restore_state(preserve_power_screen);
    if (err == ESP_OK) err = erase_matching_namespace(kWifiDriverNamespace, false);
    if (err == ESP_OK) err = erase_matching_namespace(kDeviceNamespace, false);
    return err;
}

esp_err_t restore_entries(const Backup &backup, const char *namespace_name)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(namespace_name, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    for (size_t index = 0; err == ESP_OK && index < backup.count; ++index) {
        const auto &entry = backup.entries[index];
        if (strcmp(entry.namespace_name, namespace_name) == 0) {
            err = write_entry_value(handle, entry);
        }
    }
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

bool restore_backup(const Backup &backup)
{
    esp_err_t err = restore_entries(backup, kWifiNamespace);
    if (err == ESP_OK) err = restore_entries(backup, kBleNamespace);
    if (err == ESP_OK) err = restore_entries(backup, kPowerNamespace);
    if (err == ESP_OK) err = restore_entries(backup, kWifiDriverNamespace);
    if (err == ESP_OK) err = restore_entries(backup, kDeviceNamespace);
    return err == ESP_OK;
}

esp_err_t read_pending_marker(bool &pending, MarkerState &state, board_sd_card_id &card);

esp_err_t write_pending_marker(const board_sd_card_id &card)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kMarkerNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    uint8_t bytes[kResetMarkerBytes] = {};
    reset_marker_encode(card, bytes);
    err = nvs_set_blob(handle, kMarkerKey, bytes, sizeof(bytes));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err == ESP_OK) {
        bool pending = false;
        MarkerState state = MarkerState::none;
        board_sd_card_id stored = {};
        err = read_pending_marker(pending, state, stored);
        if (err == ESP_OK &&
            (!pending || state != MarkerState::valid || memcmp(&stored, &card, sizeof(card)) != 0)) {
            err = ESP_ERR_INVALID_CRC;
        }
    }
    return err;
}

esp_err_t clear_failed_pending_marker()
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kMarkerNamespace, NVS_READWRITE, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    err = erase_key_if_present(handle, kMarkerKey);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

esp_err_t read_pending_marker(bool &pending, MarkerState &state, board_sd_card_id &card)
{
    pending = false;
    state = MarkerState::none;
    memset(&card, 0, sizeof(card));
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kMarkerNamespace, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;

    size_t size = 0;
    err = nvs_get_blob(handle, kMarkerKey, nullptr, &size);
    if (err == ESP_OK) {
        pending = true;
        if (size == kResetMarkerBytes) {
            uint8_t bytes[kResetMarkerBytes] = {};
            err = nvs_get_blob(handle, kMarkerKey, bytes, &size);
            if (err == ESP_OK && size == sizeof(bytes) && reset_marker_decode(bytes, size, card)) {
                state = MarkerState::valid;
            } else {
                state = MarkerState::invalid;
            }
        } else {
            state = MarkerState::invalid;
        }
        nvs_close(handle);
        return err == ESP_OK ? ESP_OK : err;
    }
    if (err != ESP_ERR_NVS_NOT_FOUND) {
        pending = true;
        state = MarkerState::invalid;
        nvs_close(handle);
        return err == ESP_ERR_NVS_TYPE_MISMATCH ? ESP_OK : err;
    }

    uint8_t legacy = 0;
    err = nvs_get_u8(handle, kLegacyMarkerKey, &legacy);
    nvs_close(handle);
    if (err == ESP_OK && legacy != 0) {
        pending = true;
        state = MarkerState::legacy;
        return ESP_OK;
    }
    return err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

esp_err_t clear_pending_marker(const board_sd_card_id &card)
{
    bool pending = false;
    MarkerState state = MarkerState::none;
    board_sd_card_id stored = {};
    const esp_err_t read_err = read_pending_marker(pending, state, stored);
    if (read_err != ESP_OK) return read_err;
    if (!pending) return ESP_OK;
    if (state != MarkerState::valid || memcmp(&stored, &card, sizeof(card)) != 0 ||
        !board_sd_card_matches(card)) {
        return ESP_ERR_NOT_ALLOWED;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(kMarkerNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = erase_key_if_present(handle, kMarkerKey);
    if (err == ESP_OK) err = erase_key_if_present(handle, kLegacyMarkerKey);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

void put_u16(uint8_t *out, uint16_t value)
{
    out[0] = static_cast<uint8_t>(value);
    out[1] = static_cast<uint8_t>(value >> 8);
}

void put_u32(uint8_t *out, uint32_t value)
{
    for (size_t index = 0; index < 4; ++index) {
        out[index] = static_cast<uint8_t>(value >> (index * 8));
    }
}

uint16_t get_u16(const uint8_t *in)
{
    return static_cast<uint16_t>(in[0]) | static_cast<uint16_t>(in[1] << 8);
}

uint32_t get_u32(const uint8_t *in)
{
    uint32_t value = 0;
    for (size_t index = 0; index < 4; ++index) {
        value |= static_cast<uint32_t>(in[index]) << (index * 8);
    }
    return value;
}

uint32_t crc32(const uint8_t *data, size_t size)
{
    uint32_t crc = 0xffffffffU;
    for (size_t index = 0; index < size; ++index) {
        crc ^= data[index];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
        }
    }
    return crc ^ 0xffffffffU;
}

void encode_screen_marker(uint8_t attempts, uint8_t (&out)[kScreenMarkerBytes])
{
    memset(out, 0, kScreenMarkerBytes);
    put_u32(out + 0, kScreenMarkerMagic);
    put_u16(out + 4, kScreenMarkerVersion);
    out[6] = attempts;
    put_u32(out + 12, crc32(out, 12));
}

bool decode_screen_marker(const uint8_t *bytes, size_t size, uint8_t &attempts)
{
    attempts = 0;
    if (bytes == nullptr || size != kScreenMarkerBytes ||
        get_u32(bytes + 0) != kScreenMarkerMagic ||
        get_u16(bytes + 4) != kScreenMarkerVersion || bytes[7] != 0 || get_u32(bytes + 8) != 0 ||
        get_u32(bytes + 12) != crc32(bytes, 12)) {
        return false;
    }
    attempts = bytes[6];
    return true;
}

esp_err_t read_screen_marker(uint8_t &attempts, ScreenMarkerState &state)
{
    attempts = 0;
    state = ScreenMarkerState::absent;
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kMarkerNamespace, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;

    size_t size = 0;
    err = nvs_get_blob(handle, kScreenMarkerKey, nullptr, &size);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        nvs_close(handle);
        return ESP_OK;
    }
    if (err == ESP_ERR_NVS_TYPE_MISMATCH) {
        state = ScreenMarkerState::invalid;
        nvs_close(handle);
        return ESP_OK;
    }
    if (err != ESP_OK) {
        nvs_close(handle);
        return err;
    }
    if (size != kScreenMarkerBytes) {
        state = ScreenMarkerState::invalid;
        nvs_close(handle);
        return ESP_OK;
    }
    uint8_t bytes[kScreenMarkerBytes] = {};
    err = nvs_get_blob(handle, kScreenMarkerKey, bytes, &size);
    nvs_close(handle);
    if (err != ESP_OK) return err;
    if (size != sizeof(bytes) || !decode_screen_marker(bytes, size, attempts)) {
        state = ScreenMarkerState::invalid;
        return ESP_OK;
    }
    state = ScreenMarkerState::valid;
    return ESP_OK;
}

esp_err_t clear_screen_marker()
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kMarkerNamespace, NVS_READWRITE, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    err = erase_key_if_present(handle, kScreenMarkerKey);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

esp_err_t write_screen_marker(uint8_t attempts)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kMarkerNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    uint8_t bytes[kScreenMarkerBytes] = {};
    encode_screen_marker(attempts, bytes);
    err = nvs_set_blob(handle, kScreenMarkerKey, bytes, sizeof(bytes));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) return err;

    uint8_t stored_attempts = 0;
    ScreenMarkerState state = ScreenMarkerState::absent;
    err = read_screen_marker(stored_attempts, state);
    if (err == ESP_OK && (state != ScreenMarkerState::valid || stored_attempts != attempts)) {
        err = ESP_ERR_INVALID_CRC;
    }
    return err;
}

esp_err_t apply_factory_reset(bool preserve_power_screen, ResetApplyResult &result)
{
    result = {};
    result.rolled_back = true;
    if (factory_reset_pending()) return ESP_ERR_NOT_ALLOWED;

    board_sd_card_id card = {};
    esp_err_t err = board_sd_reset_preflight(result.counts, card);
    if (err != ESP_OK) return err;

    PlaylistFactoryResetPlan playlist_plan = {};
    err = playlist_prepare_factory_reset(playlist_plan);
    if (err != ESP_OK) return err;

    auto *backup = static_cast<Backup *>(heap_caps_calloc(1, sizeof(Backup), MALLOC_CAP_8BIT));
    if (backup == nullptr) {
        playlist_free_factory_reset_plan(playlist_plan);
        return ESP_ERR_NO_MEM;
    }
    err = capture_backup(*backup, preserve_power_screen);
    if (err != ESP_OK) {
        heap_caps_free(backup);
        playlist_free_factory_reset_plan(playlist_plan);
        return err;
    }

    err = write_pending_marker(card);
    if (err != ESP_OK) {
        const esp_err_t cleanup = clear_failed_pending_marker();
        if (cleanup != ESP_OK) {
            ESP_LOGE(kTag, "恢复出厂标记写入失败后无法清理：%s", esp_err_to_name(cleanup));
        }
        result.rolled_back = !factory_reset_pending();
        clear_backup(*backup);
        heap_caps_free(backup);
        playlist_free_factory_reset_plan(playlist_plan);
        return err;
    }
    LUMEN_STORAGE_FAULT_POINT("factory.after_marker");

    bool nvs_touched = false;
    bool playlist_touched = false;
    err = board_sd_reset_stage_photos(card, result.counts);
    if (err == ESP_OK) {
        const board_sd_reset_counts photo_counts = result.counts;
        board_sd_reset_counts component_counts = {};
        err = board_sd_reset_stage_components(card, component_counts);
        if (err == ESP_OK) {
            result.counts.photos = photo_counts.photos;
            result.counts.deleted = photo_counts.deleted;
            result.counts.components = component_counts.components;
            result.counts.templates = component_counts.templates;
            result.counts.uncertain = component_counts.uncertain;
        }
    }
    if (err == ESP_OK) LUMEN_STORAGE_FAULT_POINT("factory.after_stage");
    if (err == ESP_OK) {
        nvs_touched = true;
        err = erase_user_settings(preserve_power_screen);
        if (err == ESP_OK) err = device_name_factory_reset();
        if (err == ESP_OK) LUMEN_STORAGE_FAULT_POINT("factory.after_settings");
    }
    if (err == ESP_OK) {
        board_wifi_load_config();
        playlist_touched = true;
        err = playlist_apply_factory_reset(playlist_plan);
        if (err == ESP_OK) LUMEN_STORAGE_FAULT_POINT("factory.after_playlist");
    }

    if (err == ESP_OK) {
        playlist_free_factory_reset_plan(playlist_plan);
        clear_backup(*backup);
        heap_caps_free(backup);
        app_factory_reset_commit(preserve_power_screen);
        result.rolled_back = false;
        return ESP_OK;
    }

    ESP_LOGE(kTag, "恢复出厂设置失败：%s，尝试回滚未提交变更", esp_err_to_name(err));
    bool rollback_ok = true;
    if (playlist_touched) {
        const esp_err_t restore = playlist_restore_factory_reset(playlist_plan);
        if (restore != ESP_OK) {
            ESP_LOGE(kTag, "回滚 playlist.json 失败：%s", esp_err_to_name(restore));
            rollback_ok = false;
        }
    }
    if (nvs_touched) {
        if (!restore_backup(*backup)) {
            ESP_LOGE(kTag, "回滚用户设置失败");
            rollback_ok = false;
        }
        const esp_err_t name_restore = device_name_init();
        if (name_restore != ESP_OK) {
            ESP_LOGE(kTag, "回滚设备名称失败：%s", esp_err_to_name(name_restore));
            rollback_ok = false;
        }
        board_wifi_load_config();
    }
    const esp_err_t component_rollback = board_sd_reset_rollback_components(card);
    if (component_rollback != ESP_OK) {
        ESP_LOGE(kTag, "回滚组件暂存失败：%s", esp_err_to_name(component_rollback));
        rollback_ok = false;
    }
    const esp_err_t stage_rollback = board_sd_reset_rollback_photos(card);
    if (stage_rollback != ESP_OK) {
        ESP_LOGE(kTag, "回滚照片暂存失败：%s", esp_err_to_name(stage_rollback));
        rollback_ok = false;
    }
    if (rollback_ok) {
        const esp_err_t clear = clear_pending_marker(card);
        if (clear != ESP_OK) {
            ESP_LOGE(kTag, "回滚完成但无法移除恢复标记：%s", esp_err_to_name(clear));
            rollback_ok = false;
        }
    } else {
        ESP_LOGE(kTag, "回滚未完成，保留恢复标记，重启后继续完成恢复出厂设置");
    }
    playlist_free_factory_reset_plan(playlist_plan);
    clear_backup(*backup);
    heap_caps_free(backup);
    result.rolled_back = rollback_ok;
    return err;
}

esp_err_t send_json(httpd_req_t *request, const char *status, const char *code, const char *message,
                    bool pending_reboot = false)
{
    char body[320];
    snprintf(body, sizeof(body),
             "{\"ok\":false,\"code\":\"%s\",\"message\":\"%s\",\"pending\":%s,\"state\":\"%s\"}",
             code, message, pending_reboot ? "true" : "false",
             pending_reboot ? "rebooting" : "idle");
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "Connection", "close");
    return httpd_resp_sendstr(request, body);
}

[[noreturn]] void reboot_after_response()
{
    vTaskDelay(pdMS_TO_TICKS(kRebootDelayMs));
    ESP_LOGI(kTag, "恢复出厂设置流程结束，正在安全重启");
    board_ble_suspend();
    board_wifi_stop();
    const esp_err_t unmount = board_sd_unmount();
    if (unmount != ESP_OK && unmount != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "重启前卸载 SD 失败：%s", esp_err_to_name(unmount));
    }
    esp_restart();
    vTaskDelete(nullptr);
    __builtin_unreachable();
}

esp_err_t handle_factory_reset(httpd_req_t *request)
{
    if (!app_request_is_trusted_ble(request)) {
        return send_json(request, "403 Forbidden", "forbidden", "恢复出厂设置只能通过蓝牙连接");
    }
    if (httpd_req_get_hdr_value_len(request, "Transfer-Encoding") > 0 ||
        request->content_len != kConfirmBytes) {
        return send_json(request, "400 Bad Request", "invalid_request", "请求体必须是严格确认 JSON");
    }

    char body[kConfirmBytes] = {};
    size_t received = 0;
    while (received < kConfirmBytes) {
        const int result = httpd_req_recv(request, body + received, kConfirmBytes - received);
        if (result == HTTPD_SOCK_ERR_TIMEOUT) {
            return send_json(request, "408 Request Timeout", "invalid_request", "读取请求超时");
        }
        if (result <= 0) {
            return send_json(request, "400 Bad Request", "invalid_request", "读取请求失败");
        }
        received += static_cast<size_t>(result);
    }
    if (memcmp(body, kConfirmBody, kConfirmBytes) != 0) {
        return send_json(request, "400 Bad Request", "invalid_request", "需要 {\"confirm\":true}");
    }

    otaStatus_t ota = {};
    otaUpdateGetStatus(&ota);
    if (ota.phase != otaIdle || otaServicePendingVerification()) {
        return send_json(request, "409 Conflict", "busy", "固件升级期间不能恢复出厂设置");
    }
    if (app_frame_worker_busy()) {
        return send_json(request, "409 Conflict", "busy", "缩略图任务尚未结束，请稍后重试");
    }

    bool preserve_power_screen = false;
    if (!app_factory_reset_begin(preserve_power_screen)) {
        return send_json(request, "409 Conflict", "busy", "相框正在执行画面或上传任务，请稍后重试");
    }

    ResetApplyResult result = {};
    const esp_err_t err = apply_factory_reset(preserve_power_screen, result);
    if (err != ESP_OK) {
        if (!result.rolled_back) {
            (void)send_json(request, "500 Internal Server Error", "reset_pending",
                            "恢复出厂设置尚未全部完成，相框将重启后继续处理，请勿操作", true);
            reboot_after_response();
        }
        app_factory_reset_cancel();
        if (err == ESP_ERR_INVALID_STATE) {
            return send_json(request, "503 Service Unavailable", "sd_unmounted",
                             "请插入并挂载 SD 卡后重试恢复出厂设置");
        }
        if (err == ESP_ERR_NOT_ALLOWED) {
            return send_json(request, "409 Conflict", "conflict",
                             "上一次恢复出厂暂存尚未清理，请重启相框或联系支持");
        }
        ESP_LOGE(kTag, "恢复出厂设置失败：%s", esp_err_to_name(err));
        return send_json(request, "500 Internal Server Error", "reset_failed",
                         "恢复出厂设置失败，未修改设置和照片，请重试");
    }

    char reply[240];
    snprintf(reply, sizeof(reply),
             "{\"ok\":true,\"state\":\"rebooting\",\"reboot_in_ms\":%u,"
             "\"photos_removed\":%u,\"components_preserved\":%u,\"uncertain_files_preserved\":%u}",
             static_cast<unsigned>(kRebootDelayMs), static_cast<unsigned>(result.counts.photos),
             static_cast<unsigned>(result.counts.templates),
             static_cast<unsigned>(result.counts.uncertain));
    httpd_resp_set_status(request, "200 OK");
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "Connection", "close");
    const esp_err_t sent = httpd_resp_sendstr(request, reply);
    if (sent != ESP_OK) ESP_LOGE(kTag, "恢复出厂响应发送失败：%s", esp_err_to_name(sent));
    reboot_after_response();
}

}  // namespace

uint32_t factory_reset_epoch()
{
    nvs_handle_t handle;
    uint32_t epoch = 0;
    if (nvs_open(kPowerNamespace, NVS_READONLY, &handle) == ESP_OK) {
        (void)nvs_get_u32(handle, "reset_epoch", &epoch);
        nvs_close(handle);
    }
    return epoch;
}

void factory_reset_bump_epoch()
{
    nvs_handle_t handle;
    if (nvs_open(kPowerNamespace, NVS_READWRITE, &handle) != ESP_OK) return;
    uint32_t epoch = 0;
    (void)nvs_get_u32(handle, "reset_epoch", &epoch);
    if (nvs_set_u32(handle, "reset_epoch", epoch + 1) == ESP_OK) {
        (void)nvs_commit(handle);
    }
    nvs_close(handle);
}

bool factory_reset_resume_pending(bool preserve_power_screen)
{
    bool pending = false;
    MarkerState state = MarkerState::none;
    board_sd_card_id card = {};
    const esp_err_t read_err = read_pending_marker(pending, state, card);
    if (read_err != ESP_OK) {
        ESP_LOGE(kTag, "读取恢复出厂标记失败：%s", esp_err_to_name(read_err));
        return false;
    }
    if (!pending) return false;
    if (state != MarkerState::valid && state != MarkerState::legacy) {
        ESP_LOGE(kTag, "恢复出厂标记缺少可校验的 SD 卡身份，拒绝清理并保留标记");
        return true;
    }
    if (state == MarkerState::legacy) {
        ESP_LOGW(kTag, "发现旧版未绑定 SD CID 的恢复出厂标记；仅清理用户设置，绝不修改当前卡");
    }
    ESP_LOGW(kTag, "检测到未完成的恢复出厂设置，启动早期再次清理用户设置");
    const esp_err_t err = erase_user_settings(preserve_power_screen);
    if (err == ESP_OK) {
        const esp_err_t name_err = device_name_factory_reset();
        if (name_err != ESP_OK) {
            ESP_LOGE(kTag, "启动早期重置设备名称失败：%s", esp_err_to_name(name_err));
        }
        board_wifi_load_config();
        ESP_LOGI(kTag, "启动早期用户设置已清理，等待挂载 SD 卡完成照片与轮播清理");
    } else {
        ESP_LOGE(kTag, "启动早期清理用户设置失败，保留标记重试：%s", esp_err_to_name(err));
    }
    return true;
}

bool factory_reset_resume_sd(bool preserve_power_screen)
{
    bool pending = false;
    MarkerState state = MarkerState::none;
    board_sd_card_id card = {};
    const esp_err_t marker = read_pending_marker(pending, state, card);
    if (marker != ESP_OK || !pending) return false;
    if (state != MarkerState::valid) {
        ESP_LOGE(kTag, "恢复出厂标记未绑定完整 SD CID，拒绝修改当前卡");
        return false;
    }
    if (!board_sd_card_matches(card)) {
        ESP_LOGW(kTag, "当前 SD 卡与恢复出厂标记绑定卡不一致，拒绝清理、保留标记");
        return false;
    }

    esp_err_t err = erase_user_settings(preserve_power_screen);
    if (err == ESP_OK) err = device_name_factory_reset();
    if (err == ESP_OK) board_wifi_load_config();
    board_sd_reset_counts counts = {};
    if (err == ESP_OK) err = board_sd_reset_finish_components(card);
    if (err == ESP_OK) err = board_sd_reset_finish_photos(card, counts);
    if (err == ESP_OK) LUMEN_STORAGE_FAULT_POINT("factory.resume_after_sd");
    PlaylistFactoryResetPlan playlist_plan = {};
    if (err == ESP_OK) err = playlist_prepare_factory_reset(playlist_plan);
    if (err == ESP_OK) err = playlist_apply_factory_reset(playlist_plan);
    playlist_free_factory_reset_plan(playlist_plan);
    if (err == ESP_OK) LUMEN_STORAGE_FAULT_POINT("factory.resume_after_playlist");
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "启动后完成恢复出厂失败，保留标记：%s", esp_err_to_name(err));
        return false;
    }
    app_factory_reset_clear_boot_restore_state(preserve_power_screen);
    const esp_err_t screen_marker = write_screen_marker(0);
    if (screen_marker != ESP_OK) {
        ESP_LOGE(kTag, "恢复出厂画面待办标记写入失败，保留恢复标记：%s",
                 esp_err_to_name(screen_marker));
        return false;
    }
    LUMEN_STORAGE_FAULT_POINT("factory.resume_after_screen_marker");
    const esp_err_t cleared = clear_pending_marker(card);
    if (cleared != ESP_OK) {
        ESP_LOGE(kTag, "恢复出厂已完成但移除标记失败：%s", esp_err_to_name(cleared));
        return false;
    }
    ESP_LOGI(kTag, "恢复出厂启动收尾完成：删除普通照片=%u，保留组件=%u，保留未确认=%u",
             static_cast<unsigned>(counts.deleted), static_cast<unsigned>(counts.components),
             static_cast<unsigned>(counts.uncertain));
    return true;
}

bool factory_reset_pending()
{
    bool pending = false;
    MarkerState state = MarkerState::none;
    board_sd_card_id card = {};
    if (read_pending_marker(pending, state, card) != ESP_OK) return true;
    return pending;
}

bool factory_reset_screen_pending()
{
    uint8_t attempts = 0;
    ScreenMarkerState state = ScreenMarkerState::absent;
    const esp_err_t err = read_screen_marker(attempts, state);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "读取恢复出厂画面标记失败：%s", esp_err_to_name(err));
        return false;
    }
    if (state == ScreenMarkerState::invalid) {
        ESP_LOGW(kTag, "恢复出厂画面标记无效，忽略并清理");
        (void)clear_screen_marker();
        return false;
    }
    return state == ScreenMarkerState::valid;
}

bool factory_reset_screen_allowed(bool power_normal, bool preserve_power_screen,
                                  bool going_to_sleep)
{
    return power_normal && !preserve_power_screen && !going_to_sleep;
}

bool factory_reset_claim_screen(bool power_safe)
{
    if (!power_safe) return false;

    uint8_t attempts = 0;
    ScreenMarkerState state = ScreenMarkerState::absent;
    esp_err_t err = read_screen_marker(attempts, state);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "读取恢复出厂画面标记失败：%s", esp_err_to_name(err));
        return false;
    }
    if (state == ScreenMarkerState::absent) return false;
    if (state == ScreenMarkerState::invalid) {
        ESP_LOGW(kTag, "恢复出厂画面标记无效，忽略并清理");
        (void)clear_screen_marker();
        return false;
    }
    if (attempts >= kMaxScreenAttempts) {
        ESP_LOGW(kTag, "恢复出厂画面已尝试 %u 次，停止重试并清理标记",
                 static_cast<unsigned>(attempts));
        (void)clear_screen_marker();
        return false;
    }

    const uint8_t next = static_cast<uint8_t>(attempts + 1);
    err = write_screen_marker(next);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "恢复出厂画面尝试计数写入失败：%s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(kTag, "准备显示恢复出厂画面（第 %u/%u 次）", static_cast<unsigned>(next),
             static_cast<unsigned>(kMaxScreenAttempts));
    return true;
}

esp_err_t factory_reset_finish_screen(bool complete)
{
    if (!complete) return ESP_OK;
    const esp_err_t err = clear_screen_marker();
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "清除恢复出厂画面标记失败：%s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t app_register_factory_reset()
{
    static const httpd_uri_t route = {
        .uri = "/factory-reset",
        .method = HTTP_POST,
        .handler = handle_factory_reset,
        .user_ctx = nullptr,
    };
    return otaServiceRegisterHandler(&route);
}
