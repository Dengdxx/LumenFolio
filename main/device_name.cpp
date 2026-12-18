#include "device_name.h"

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "app.h"
#include "board_ble.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "ff.h"
#include "nvs.h"
#include "storage_name.h"

namespace {

constexpr char kTag[] = "device_name";
constexpr char kNamespace[] = "device";
constexpr char kStateKey[] = "state";
constexpr uint32_t kMagic = 0x4C46444EU;
constexpr uint16_t kVersion = 1;
constexpr uint16_t kFlagDirty = 1U << 0;
constexpr uint16_t kFlagCard = 1U << 1;
constexpr uint16_t kFlagPending = 1U << 2;
constexpr char kDefaultName[] = "LumenFolio";

struct Persisted {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    uint32_t revision;
    uint32_t pending_revision;
    char name[kDeviceNameTextBytes];
    char label[kDeviceNameTextBytes];
    char pending_name[kDeviceNameTextBytes];
    char pending_old[kDeviceNameTextBytes];
    board_sd_card_id card;
    uint32_t crc;
};

std::mutex s_mutex;
Persisted s_state = {};
bool s_loaded = false;
std::atomic<bool> s_label_blocked{false};

uint32_t state_checksum(const Persisted &state)
{
    return esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&state),
                            offsetof(Persisted, crc));
}

void clear_pending(Persisted &state)
{
    state.flags &= static_cast<uint16_t>(~kFlagPending);
    state.pending_revision = 0;
    state.pending_name[0] = '\0';
    state.pending_old[0] = '\0';
}

bool valid_stored_text(const char *text, char *normalized, size_t size)
{
    if (text == nullptr || strnlen(text, kDeviceNameTextBytes) >= kDeviceNameTextBytes) return false;
    return device_name_validate(text, normalized, size) == ESP_OK;
}

esp_err_t persist_locked(const Persisted &state)
{
    Persisted copy = state;
    copy.magic = kMagic;
    copy.version = kVersion;
    copy.crc = state_checksum(copy);
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(handle, kStateKey, &copy, sizeof(copy));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err == ESP_OK) s_state = copy;
    return err;
}

esp_err_t load_locked()
{
    Persisted loaded = {};
    bool valid = false;
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READONLY, &handle);
    if (err == ESP_OK) {
        size_t size = sizeof(loaded);
        err = nvs_get_blob(handle, kStateKey, &loaded, &size);
        nvs_close(handle);
        valid = err == ESP_OK && size == sizeof(loaded) && loaded.magic == kMagic &&
                loaded.version == kVersion && loaded.crc == state_checksum(loaded);
    }

    if (valid) {
        char normalized[kDeviceNameTextBytes] = {};
        if (!valid_stored_text(loaded.name, normalized, sizeof(normalized))) {
            valid = false;
        } else {
            strlcpy(loaded.name, normalized, sizeof(loaded.name));
        }
        if (valid && loaded.label[0] != '\0') {
            if (!valid_stored_text(loaded.label, normalized, sizeof(normalized))) {
                valid = false;
            } else {
                strlcpy(loaded.label, normalized, sizeof(loaded.label));
            }
        }
        if (valid && (loaded.flags & kFlagPending)) {
            if (!valid_stored_text(loaded.pending_name, normalized, sizeof(normalized))) {
                valid = false;
            } else {
                strlcpy(loaded.pending_name, normalized, sizeof(loaded.pending_name));
            }
            if (valid && loaded.pending_old[0] != '\0') {
                if (!valid_stored_text(loaded.pending_old, normalized, sizeof(normalized))) {
                    valid = false;
                } else {
                    strlcpy(loaded.pending_old, normalized, sizeof(loaded.pending_old));
                }
            }
        }
    }

    if (!valid) {
        loaded = {};
        loaded.magic = kMagic;
        loaded.version = kVersion;
        strlcpy(loaded.name, kDefaultName, sizeof(loaded.name));
        strlcpy(loaded.label, kDefaultName, sizeof(loaded.label));
        err = persist_locked(loaded);
        if (err != ESP_OK) return err;
    } else {
        if (loaded.label[0] == '\0') strlcpy(loaded.label, loaded.name, sizeof(loaded.label));
        s_state = loaded;
    }
    s_loaded = true;
    return ESP_OK;
}

enum class LabelRead { error, empty, invalid, valid };

LabelRead read_label_locked(char *out, size_t size)
{
    if (s_label_blocked.load()) return LabelRead::error;
#if CONFIG_FATFS_USE_LABEL
    char raw[kDeviceNameTextBytes] = {};
    if (f_getlabel("0:", raw, nullptr) != FR_OK) return LabelRead::error;
    if (raw[0] == '\0') return LabelRead::empty;
    char normalized[kDeviceNameTextBytes] = {};
    if (device_name_validate(raw, normalized, sizeof(normalized)) != ESP_OK) {
        return LabelRead::invalid;
    }
    strlcpy(out, normalized, size);
    return LabelRead::valid;
#else
    (void)out;
    (void)size;
    return LabelRead::error;
#endif
}

esp_err_t write_label_locked(const char *name, char *readback, size_t size)
{
    if (s_label_blocked.load()) return ESP_ERR_INVALID_STATE;
#if CONFIG_FATFS_USE_LABEL
    char label[kDeviceNameTextBytes + 4] = {};
    const int written = snprintf(label, sizeof(label), "0:%s", name);
    if (written < 0 || static_cast<size_t>(written) >= sizeof(label)) return ESP_ERR_INVALID_SIZE;
    const FRESULT set = f_setlabel(label);
    if (set == FR_INVALID_NAME) return ESP_ERR_INVALID_ARG;
    if (set != FR_OK) return ESP_FAIL;
    char raw[kDeviceNameTextBytes] = {};
    if (f_getlabel("0:", raw, nullptr) != FR_OK) return ESP_FAIL;
    char normalized[kDeviceNameTextBytes] = {};
    if (device_name_validate(raw, normalized, sizeof(normalized)) != ESP_OK) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    strlcpy(readback, normalized, size);
    return ESP_OK;
#else
    (void)name;
    (void)readback;
    (void)size;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t sync_with_card_locked(const board_sd_card_id &card, bool &notify)
{
    notify = false;
    if (s_label_blocked.load()) return ESP_ERR_INVALID_STATE;
    Persisted next = s_state;
    char label[kDeviceNameTextBytes] = {};
    const LabelRead read = read_label_locked(label, sizeof(label));
    if (read == LabelRead::error) return ESP_FAIL;

    if (next.flags & kFlagPending) {
        if (read == LabelRead::valid &&
            lumenfolio::storage::same_name(label, next.pending_name)) {
            strlcpy(next.name, next.pending_name, sizeof(next.name));
            strlcpy(next.label, next.pending_name, sizeof(next.label));
            next.revision = next.pending_revision;
            next.flags &= static_cast<uint16_t>(~kFlagDirty);
            clear_pending(next);
            const esp_err_t err = persist_locked(next);
            if (err == ESP_OK) notify = true;
            return err;
        }
        clear_pending(next);
        const esp_err_t err = persist_locked(next);
        if (err != ESP_OK) return err;
    }

    if (next.flags & kFlagDirty) {
        char readback[kDeviceNameTextBytes] = {};
        esp_err_t err = write_label_locked(next.name, readback, sizeof(readback));
        if (err != ESP_OK) return err;
        strlcpy(next.name, readback, sizeof(next.name));
        strlcpy(next.label, readback, sizeof(next.label));
        next.flags &= static_cast<uint16_t>(~kFlagDirty);
        err = persist_locked(next);
        if (err == ESP_OK) notify = true;
        return err;
    }

    const bool bound = (next.flags & kFlagCard) != 0 &&
                       memcmp(&next.card, &card, sizeof(card)) == 0;
    if (!bound) {
        next.card = card;
        next.flags |= kFlagCard;
        if (read == LabelRead::valid && lumenfolio::storage::same_name(label, next.name)) {
            strlcpy(next.label, label, sizeof(next.label));
            next.flags &= static_cast<uint16_t>(~kFlagDirty);
            return persist_locked(next);
        }
        char readback[kDeviceNameTextBytes] = {};
        esp_err_t err = write_label_locked(next.name, readback, sizeof(readback));
        if (err != ESP_OK) {
            next.flags |= kFlagDirty;
            (void)persist_locked(next);
            return err;
        }
        strlcpy(next.name, readback, sizeof(next.name));
        strlcpy(next.label, readback, sizeof(next.label));
        next.flags &= static_cast<uint16_t>(~kFlagDirty);
        err = persist_locked(next);
        if (err == ESP_OK) notify = true;
        return err;
    }

    if (read == LabelRead::valid && !lumenfolio::storage::same_name(label, next.label)) {
        strlcpy(next.name, label, sizeof(next.name));
        strlcpy(next.label, label, sizeof(next.label));
        ++next.revision;
        next.flags &= static_cast<uint16_t>(~kFlagDirty);
        const esp_err_t err = persist_locked(next);
        if (err == ESP_OK) notify = true;
        return err;
    }
    if (read != LabelRead::valid || !lumenfolio::storage::same_name(label, next.name)) {
        char readback[kDeviceNameTextBytes] = {};
        esp_err_t err = write_label_locked(next.name, readback, sizeof(readback));
        if (err != ESP_OK) return err;
        strlcpy(next.name, readback, sizeof(next.name));
        strlcpy(next.label, readback, sizeof(next.label));
        next.flags &= static_cast<uint16_t>(~kFlagDirty);
        err = persist_locked(next);
        if (err == ESP_OK) notify = true;
        return err;
    }
    if (!lumenfolio::storage::same_name(next.label, next.name)) {
        strlcpy(next.label, next.name, sizeof(next.label));
        return persist_locked(next);
    }
    return ESP_OK;
}

struct MaintenanceGuard {
    bool held = false;
    ~MaintenanceGuard()
    {
        if (held) app_storage_maintenance_end();
    }
};

}  // namespace

const char *device_name_default()
{
    return kDefaultName;
}

void device_name_copy(char *out, size_t size)
{
    if (out == nullptr || size == 0) return;
    std::lock_guard lock(s_mutex);
    strlcpy(out, s_loaded ? s_state.name : kDefaultName, size);
}

uint32_t device_name_revision()
{
    std::lock_guard lock(s_mutex);
    return s_loaded ? s_state.revision : 0;
}

esp_err_t device_name_init()
{
    esp_err_t err;
    {
        std::lock_guard lock(s_mutex);
        err = load_locked();
    }
    board_ble_refresh_advertising();
    return err;
}

esp_err_t device_name_validate(const char *input, char *normalized, size_t size)
{
    if (input == nullptr || normalized == nullptr || size == 0) return ESP_ERR_INVALID_ARG;
    const char *begin = input;
    while (*begin == ' ') ++begin;
    const char *end = begin + strlen(begin);
    while (end > begin && end[-1] == ' ') --end;
    if (end == begin) return ESP_ERR_INVALID_ARG;

    size_t oem_bytes = 0;
    size_t out = 0;
    const auto *cursor = reinterpret_cast<const unsigned char *>(begin);
    const auto *limit = reinterpret_cast<const unsigned char *>(end);
    while (cursor < limit) {
        const unsigned char lead = *cursor;
        size_t width = 0;
        uint32_t codepoint = 0;
        if (lead < 0x80) {
            if (lead < 0x20 || lead == 0x7F) return ESP_ERR_INVALID_ARG;
            if (strchr("\\/:*?\"<>|+.,;=[]", static_cast<char>(lead)) != nullptr) {
                return ESP_ERR_INVALID_ARG;
            }
            width = 1;
            codepoint = lead;
        } else if ((lead & 0xE0) == 0xC0) {
            if (cursor + 1 >= limit || (cursor[1] & 0xC0) != 0x80) return ESP_ERR_INVALID_ARG;
            width = 2;
            codepoint = (static_cast<uint32_t>(lead & 0x1F) << 6) |
                        static_cast<uint32_t>(cursor[1] & 0x3F);
            if (codepoint < 0x80) return ESP_ERR_INVALID_ARG;
        } else if ((lead & 0xF0) == 0xE0) {
            if (cursor + 2 >= limit || (cursor[1] & 0xC0) != 0x80 ||
                (cursor[2] & 0xC0) != 0x80) {
                return ESP_ERR_INVALID_ARG;
            }
            width = 3;
            codepoint = (static_cast<uint32_t>(lead & 0x0F) << 12) |
                        (static_cast<uint32_t>(cursor[1] & 0x3F) << 6) |
                        static_cast<uint32_t>(cursor[2] & 0x3F);
            if (codepoint < 0x800 || (codepoint >= 0xD800 && codepoint <= 0xDFFF)) {
                return ESP_ERR_INVALID_ARG;
            }
        } else if ((lead & 0xF8) == 0xF0) {
            if (cursor + 3 >= limit || (cursor[1] & 0xC0) != 0x80 ||
                (cursor[2] & 0xC0) != 0x80 || (cursor[3] & 0xC0) != 0x80) {
                return ESP_ERR_INVALID_ARG;
            }
            width = 4;
            codepoint = (static_cast<uint32_t>(lead & 0x07) << 18) |
                        (static_cast<uint32_t>(cursor[1] & 0x3F) << 12) |
                        (static_cast<uint32_t>(cursor[2] & 0x3F) << 6) |
                        static_cast<uint32_t>(cursor[3] & 0x3F);
            if (codepoint < 0x10000 || codepoint > 0x10FFFF) return ESP_ERR_INVALID_ARG;
        } else {
            return ESP_ERR_INVALID_ARG;
        }

        size_t oem_width = 1;
        if (codepoint >= 0x80) {
            const bool cjk = (codepoint >= 0x4E00 && codepoint <= 0x9FFF) ||
                             (codepoint >= 0x3000 && codepoint <= 0x303F) ||
                             (codepoint >= 0xFF00 && codepoint <= 0xFFEF);
            if (!cjk) return ESP_ERR_INVALID_ARG;
            oem_width = 2;
        }
        if (oem_bytes + oem_width > kDeviceNameOemBytes) return ESP_ERR_INVALID_SIZE;
        if (oem_width == 2 && oem_bytes >= 10) return ESP_ERR_INVALID_SIZE;
        if (out + width + 1 > size) return ESP_ERR_INVALID_SIZE;
        if (width == 1) {
            char c = static_cast<char>(codepoint);
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
            normalized[out++] = c;
        } else {
            memcpy(normalized + out, cursor, width);
            out += width;
        }
        oem_bytes += oem_width;
        cursor += width;
    }
    normalized[out] = '\0';
    return ESP_OK;
}

esp_err_t device_name_rename(const char *input, char *out, size_t out_size)
{
    if (out == nullptr || out_size == 0) return ESP_ERR_INVALID_ARG;
    char normalized[kDeviceNameTextBytes] = {};
    esp_err_t err = device_name_validate(input, normalized, sizeof(normalized));
    if (err != ESP_OK) return err;

    MaintenanceGuard guard;
    if (!s_label_blocked.load() && board_sd_mounted()) {
        guard.held = app_storage_maintenance_begin();
    }

    bool notify = false;
    {
        std::lock_guard lock(s_mutex);
        if (!s_loaded) {
            err = load_locked();
            if (err != ESP_OK) return err;
        }
        if (lumenfolio::storage::same_name(normalized, s_state.name) &&
            !(s_state.flags & kFlagDirty)) {
            strlcpy(out, s_state.name, out_size);
            return ESP_OK;
        }

        if (!guard.held) {
            Persisted next = s_state;
            strlcpy(next.name, normalized, sizeof(next.name));
            ++next.revision;
            next.flags |= kFlagDirty;
            clear_pending(next);
            err = persist_locked(next);
            if (err != ESP_OK) return err;
            strlcpy(out, s_state.name, out_size);
            notify = true;
        } else {
            const Persisted old = s_state;
            Persisted next = s_state;
            strlcpy(next.pending_name, normalized, sizeof(next.pending_name));
            strlcpy(next.pending_old, s_state.name, sizeof(next.pending_old));
            next.pending_revision = s_state.revision + 1;
            next.flags |= kFlagPending;
            err = persist_locked(next);
            if (err != ESP_OK) return err;

            char readback[kDeviceNameTextBytes] = {};
            err = write_label_locked(normalized, readback, sizeof(readback));
            if (err != ESP_OK) {
                Persisted restored = old;
                clear_pending(restored);
                (void)persist_locked(restored);
                return err;
            }

            next = old;
            strlcpy(next.name, readback, sizeof(next.name));
            strlcpy(next.label, readback, sizeof(next.label));
            next.revision = old.revision + 1;
            next.flags &= static_cast<uint16_t>(~kFlagDirty);
            clear_pending(next);
            err = persist_locked(next);
            if (err != ESP_OK) {
                char ignored[kDeviceNameTextBytes] = {};
                (void)write_label_locked(old.name, ignored, sizeof(ignored));
                return err;
            }
            strlcpy(out, s_state.name, out_size);
            notify = true;
        }
    }
    if (notify) board_ble_refresh_advertising();
    return ESP_OK;
}

esp_err_t device_name_sync_with_card(const board_sd_card_id &card)
{
    bool notify = false;
    esp_err_t err;
    {
        std::lock_guard lock(s_mutex);
        if (!s_loaded) {
            err = load_locked();
            if (err != ESP_OK) return err;
        }
        err = sync_with_card_locked(card, notify);
    }
    if (notify) board_ble_refresh_advertising();
    return err;
}

void device_name_on_usb_disk_enter()
{
    s_label_blocked.store(true);
}

void device_name_on_usb_disk_exit()
{
    s_label_blocked.store(false);
}

esp_err_t device_name_factory_reset()
{
    bool notify = false;
    esp_err_t err;
    {
        std::lock_guard lock(s_mutex);
        Persisted next = {};
        next.magic = kMagic;
        next.version = kVersion;
        strlcpy(next.name, kDefaultName, sizeof(next.name));
        strlcpy(next.label, kDefaultName, sizeof(next.label));
        err = persist_locked(next);
        notify = err == ESP_OK;
    }
    if (notify) board_ble_refresh_advertising();
    return err;
}
