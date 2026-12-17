#include "shim.h"
#include "compat.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <windows.h>

#include "app.h"
#include "board_ble.h"
#include "board_wifi.h"
#include "display_reference.h"
#include "dirent.h"
#include "driver/gpio.h"
#include "epd_fb.h"
#include "epd_frame.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_rtc_time.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "ota_service.h"
#include "ota_update.h"
#include "transfer_light.h"
#include "weather.h"
#include "widget.h"
#include "freertos/task.h"

namespace {

struct NvsEntry {
    nvs_type_t type = NVS_TYPE_ANY;
    std::vector<uint8_t> bytes;
};

struct NvsHandle {
    std::string namespace_name;
    bool active = false;
};

std::map<std::string, std::map<std::string, NvsEntry>> g_nvs;
std::vector<NvsHandle> g_nvs_handles = {NvsHandle{}};
int g_nvs_fail_commit = 0;
std::map<std::string, int> g_nvs_fail_commit_by_namespace;
std::map<std::pair<std::string, std::string>, int> g_nvs_fail_erase_keys;
std::set<std::string> g_power_loss_points;
std::map<std::string, int> g_failure_points;

std::vector<HostEvent> g_events;
std::string g_response_body;
std::string g_response_status;
esp_err_t g_response_result = ESP_OK;
bool g_factory_reset_active = false;
bool g_factory_reset_committed = false;
bool g_boot_frozen = false;
int g_cancel_count = 0;
int g_wifi_load_count = 0;
int g_wifi_stop_count = 0;
int g_ble_suspend_count = 0;
int64_t g_fake_timer = 1000;
bool g_host_sd_present = false;
esp_err_t g_host_sd_mount_result = ESP_FAIL;
sdmmc_card_t g_host_sd_mount_card = {};
esp_err_t g_epd_decode_result = ESP_ERR_NOT_SUPPORTED;
bool g_epd_decode_called = false;
const uint8_t *g_epd_decode_pixels = nullptr;
const uint8_t *g_epd_decode_compressed = nullptr;
bool g_epd_draw_called = false;
const uint8_t *g_epd_draw_rows = nullptr;

std::map<std::string, NvsEntry> &ensure_namespace(const std::string &ns)
{
    return g_nvs[ns];
}

esp_err_t set_value(const std::string &ns, const char *key, nvs_type_t type, const void *value, size_t size)
{
    if (key == nullptr || value == nullptr || strlen(key) >= NVS_KEY_NAME_MAX_SIZE) return ESP_ERR_INVALID_ARG;
    NvsEntry entry;
    entry.type = type;
    entry.bytes.resize(size);
    if (size != 0) memcpy(entry.bytes.data(), value, size);
    ensure_namespace(ns)[key] = std::move(entry);
    return ESP_OK;
}

esp_err_t get_value(const std::string &ns, const char *key, nvs_type_t type, void *out, size_t *length)
{
    if (key == nullptr || length == nullptr) return ESP_ERR_INVALID_ARG;
    auto ns_it = g_nvs.find(ns);
    if (ns_it == g_nvs.end()) return ESP_ERR_NVS_NOT_FOUND;
    auto entry_it = ns_it->second.find(key);
    if (entry_it == ns_it->second.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (entry_it->second.type != type) return ESP_ERR_NVS_TYPE_MISMATCH;
    const auto &bytes = entry_it->second.bytes;
    const size_t required = bytes.size();
    if (out == nullptr) {
        *length = required;
        return ESP_OK;
    }
    if (*length < required) {
        *length = required;
        return ESP_ERR_NVS_INVALID_LENGTH;
    }
    if (required != 0) memcpy(out, bytes.data(), required);
    *length = required;
    return ESP_OK;
}

template <typename T>
esp_err_t set_scalar(const std::string &ns, const char *key, nvs_type_t type, T value)
{
    return set_value(ns, key, type, &value, sizeof(value));
}

template <typename T>
esp_err_t get_scalar(const std::string &ns, const char *key, nvs_type_t type, T *out)
{
    if (out == nullptr) return ESP_ERR_INVALID_ARG;
    size_t length = sizeof(T);
    return get_value(ns, key, type, out, &length);
}

std::string handle_namespace(nvs_handle_t handle)
{
    if (handle == 0 || handle >= g_nvs_handles.size() || !g_nvs_handles[handle].active) return {};
    return g_nvs_handles[handle].namespace_name;
}

}  // namespace

struct nvs_iterator {
    std::string namespace_name;
    std::vector<std::string> keys;
    size_t index = 0;
};

struct host_dir {
    HANDLE handle = INVALID_HANDLE_VALUE;
    bool first = true;
    bool done = false;
    WIN32_FIND_DATAW data = {};
    dirent entry = {};
};

namespace {

std::wstring utf8_to_wide(const char *text)
{
    if (text == nullptr) return {};
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, nullptr, 0);
    if (length <= 0) return {};
    std::wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, result.data(), length);
    result.resize(static_cast<size_t>(length - 1));
    return result;
}

void wide_to_utf8(const wchar_t *text, char *out, size_t size)
{
    if (out == nullptr || size == 0) return;
    out[0] = '\0';
    if (text == nullptr) return;
    const int written = WideCharToMultiByte(CP_UTF8, 0, text, -1, out, static_cast<int>(size), nullptr, nullptr);
    if (written <= 0) out[0] = '\0';
    out[size - 1] = '\0';
}

}  // namespace

extern "C" {

const char *esp_err_to_name(esp_err_t err)
{
    switch (err) {
    case ESP_OK: return "ESP_OK";
    case ESP_FAIL: return "ESP_FAIL";
    case ESP_ERR_NO_MEM: return "ESP_ERR_NO_MEM";
    case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG";
    case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
    case ESP_ERR_INVALID_SIZE: return "ESP_ERR_INVALID_SIZE";
    case ESP_ERR_NOT_FOUND: return "ESP_ERR_NOT_FOUND";
    case ESP_ERR_NOT_SUPPORTED: return "ESP_ERR_NOT_SUPPORTED";
    case ESP_ERR_TIMEOUT: return "ESP_ERR_TIMEOUT";
    case ESP_ERR_INVALID_RESPONSE: return "ESP_ERR_INVALID_RESPONSE";
    case ESP_ERR_INVALID_CRC: return "ESP_ERR_INVALID_CRC";
    case ESP_ERR_NOT_ALLOWED: return "ESP_ERR_NOT_ALLOWED";
    case ESP_ERR_NVS_NOT_FOUND: return "ESP_ERR_NVS_NOT_FOUND";
    case ESP_ERR_NVS_TYPE_MISMATCH: return "ESP_ERR_NVS_TYPE_MISMATCH";
    case ESP_ERR_NVS_INVALID_LENGTH: return "ESP_ERR_NVS_INVALID_LENGTH";
    default: return "ESP_ERR_UNKNOWN";
    }
}

void host_storage_log(char level, const char *tag, const char *format, ...)
{
    std::fprintf(stderr, "[%c][%s] ", level, tag ? tag : "?");
    va_list args;
    va_start(args, format);
    std::vfprintf(stderr, format, args);
    va_end(args);
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

void hostStorageFaultPoint(const char *point)
{
    if (point == nullptr) return;
    if (g_power_loss_points.erase(point) != 0) throw HostPowerLoss(point);
}

bool hostStorageFailPoint(const char *point)
{
    if (point == nullptr) return false;
    auto it = g_failure_points.find(point);
    if (it == g_failure_points.end() || it->second <= 0) return false;
    if (--it->second == 0) g_failure_points.erase(it);
    return true;
}

uint64_t esp_rtc_get_time_us(void)
{
    g_fake_timer += 1000;
    return static_cast<uint64_t>(g_fake_timer);
}

void esp_restart(void)
{
    hostRecordEvent("restart");
    throw HostReboot();
}

void vTaskDelay(TickType_t ticks)
{
    hostRecordEvent("vTaskDelay", static_cast<long long>(ticks));
}

void vTaskDelete(void *task)
{
    (void)task;
}

void nvs_close(nvs_handle_t handle)
{
    if (handle != 0 && handle < g_nvs_handles.size()) g_nvs_handles[handle].active = false;
}

void nvs_release_iterator(nvs_iterator_t iterator)
{
    delete iterator;
}

}  // extern "C"

esp_err_t nvs_open(const char *namespace_name, nvs_open_mode_t open_mode, nvs_handle_t *out_handle)
{
    if (namespace_name == nullptr || out_handle == nullptr ||
        strlen(namespace_name) >= NVS_NS_NAME_MAX_SIZE) {
        return ESP_ERR_INVALID_ARG;
    }
    if (open_mode == NVS_READONLY && g_nvs.find(namespace_name) == g_nvs.end()) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (open_mode == NVS_READWRITE) ensure_namespace(namespace_name);
    NvsHandle opened;
    opened.namespace_name = namespace_name;
    opened.active = true;
    g_nvs_handles.push_back(std::move(opened));
    *out_handle = static_cast<nvs_handle_t>(g_nvs_handles.size() - 1);
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    const std::string ns = handle_namespace(handle);
    if (ns.empty()) return ESP_ERR_INVALID_ARG;
    auto namespace_it = g_nvs_fail_commit_by_namespace.find(ns);
    if (namespace_it != g_nvs_fail_commit_by_namespace.end() && namespace_it->second > 0) {
        --namespace_it->second;
        return ESP_FAIL;
    }
    if (g_nvs_fail_commit > 0) {
        --g_nvs_fail_commit;
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key)
{
    const std::string ns = handle_namespace(handle);
    if (ns.empty() || key == nullptr) return ESP_ERR_INVALID_ARG;
    auto failure = g_nvs_fail_erase_keys.find({ns, key});
    if (failure != g_nvs_fail_erase_keys.end() && failure->second > 0) {
        --failure->second;
        return ESP_FAIL;
    }
    auto it = g_nvs.find(ns);
    if (it == g_nvs.end() || it->second.erase(key) == 0) return ESP_ERR_NVS_NOT_FOUND;
    return ESP_OK;
}

esp_err_t nvs_erase_all(nvs_handle_t handle)
{
    const std::string ns = handle_namespace(handle);
    if (ns.empty()) return ESP_ERR_INVALID_ARG;
    g_nvs[ns].clear();
    return ESP_OK;
}

#define DEFINE_NVS_ACCESSORS(name, type, tag) \
    esp_err_t nvs_get_##name(nvs_handle_t handle, const char *key, type *out_value) \
    { \
        const std::string ns = handle_namespace(handle); \
        return ns.empty() ? ESP_ERR_INVALID_ARG : get_scalar(ns, key, tag, out_value); \
    } \
    esp_err_t nvs_set_##name(nvs_handle_t handle, const char *key, type value) \
    { \
        const std::string ns = handle_namespace(handle); \
        return ns.empty() ? ESP_ERR_INVALID_ARG : set_scalar(ns, key, tag, value); \
    }

DEFINE_NVS_ACCESSORS(u8, uint8_t, NVS_TYPE_U8)
DEFINE_NVS_ACCESSORS(i8, int8_t, NVS_TYPE_I8)
DEFINE_NVS_ACCESSORS(u16, uint16_t, NVS_TYPE_U16)
DEFINE_NVS_ACCESSORS(i16, int16_t, NVS_TYPE_I16)
DEFINE_NVS_ACCESSORS(u32, uint32_t, NVS_TYPE_U32)
DEFINE_NVS_ACCESSORS(i32, int32_t, NVS_TYPE_I32)
DEFINE_NVS_ACCESSORS(u64, uint64_t, NVS_TYPE_U64)
DEFINE_NVS_ACCESSORS(i64, int64_t, NVS_TYPE_I64)
DEFINE_NVS_ACCESSORS(float, float, NVS_TYPE_FLOAT)
DEFINE_NVS_ACCESSORS(double, double, NVS_TYPE_DOUBLE)

esp_err_t nvs_get_str(nvs_handle_t handle, const char *key, char *out_value, size_t *length)
{
    const std::string ns = handle_namespace(handle);
    return ns.empty() ? ESP_ERR_INVALID_ARG : get_value(ns, key, NVS_TYPE_STR, out_value, length);
}

esp_err_t nvs_set_str(nvs_handle_t handle, const char *key, const char *value)
{
    const std::string ns = handle_namespace(handle);
    if (ns.empty() || value == nullptr) return ESP_ERR_INVALID_ARG;
    return set_value(ns, key, NVS_TYPE_STR, value, strlen(value) + 1);
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out_value, size_t *length)
{
    const std::string ns = handle_namespace(handle);
    return ns.empty() ? ESP_ERR_INVALID_ARG : get_value(ns, key, NVS_TYPE_BLOB, out_value, length);
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length)
{
    const std::string ns = handle_namespace(handle);
    if (ns.empty()) return ESP_ERR_INVALID_ARG;
    return set_value(ns, key, NVS_TYPE_BLOB, value, length);
}

esp_err_t nvs_entry_find_in_handle(nvs_handle_t handle, nvs_type_t type, nvs_iterator_t *output_iterator)
{
    if (output_iterator == nullptr) return ESP_ERR_INVALID_ARG;
    *output_iterator = nullptr;
    const std::string ns = handle_namespace(handle);
    if (ns.empty()) return ESP_ERR_INVALID_ARG;
    auto iterator = new nvs_iterator;
    iterator->namespace_name = ns;
    auto ns_it = g_nvs.find(ns);
    if (ns_it != g_nvs.end()) {
        for (const auto &entry : ns_it->second) {
            if (type == NVS_TYPE_ANY || type == entry.second.type) iterator->keys.push_back(entry.first);
        }
    }
    if (iterator->keys.empty()) {
        delete iterator;
        return ESP_ERR_NVS_NOT_FOUND;
    }
    *output_iterator = iterator;
    return ESP_OK;
}

esp_err_t nvs_entry_next(nvs_iterator_t *iterator)
{
    if (iterator == nullptr || *iterator == nullptr) return ESP_ERR_INVALID_ARG;
    ++(*iterator)->index;
    if ((*iterator)->index >= (*iterator)->keys.size()) {
        delete *iterator;
        *iterator = nullptr;
        return ESP_ERR_NVS_NOT_FOUND;
    }
    return ESP_OK;
}

esp_err_t nvs_entry_info(nvs_iterator_t iterator, nvs_entry_info_t *out_info)
{
    if (iterator == nullptr || out_info == nullptr || iterator->index >= iterator->keys.size()) {
        return ESP_ERR_INVALID_ARG;
    }
    std::memset(out_info, 0, sizeof(*out_info));
    strlcpy(out_info->namespace_name, iterator->namespace_name.c_str(), sizeof(out_info->namespace_name));
    strlcpy(out_info->key, iterator->keys[iterator->index].c_str(), sizeof(out_info->key));
    out_info->type = g_nvs[iterator->namespace_name][iterator->keys[iterator->index]].type;
    return ESP_OK;
}

esp_err_t nvs_flash_init(void)
{
    return ESP_OK;
}

esp_err_t nvs_flash_erase(void)
{
    g_nvs.clear();
    return ESP_OK;
}

int httpd_req_get_hdr_value_len(httpd_req_t *request, const char *field)
{
    (void)request;
    (void)field;
    return 0;
}

int httpd_req_recv(httpd_req_t *request, char *buffer, size_t length)
{
    if (request == nullptr || buffer == nullptr || request->host_body == nullptr) return -1;
    const size_t remaining = request->host_body_size - request->host_body_offset;
    size_t copy = std::min(length, std::min(request->content_len - request->host_body_offset, remaining));
    if (request->host_body_offset >= request->content_len) copy = 0;
    if (copy == 0) return 0;
    memcpy(buffer, request->host_body + request->host_body_offset, copy);
    request->host_body_offset += copy;
    return static_cast<int>(copy);
}

esp_err_t httpd_resp_set_status(httpd_req_t *request, const char *status)
{
    (void)request;
    g_response_status = status ? status : "";
    return ESP_OK;
}

esp_err_t httpd_resp_set_type(httpd_req_t *request, const char *type)
{
    (void)request;
    (void)type;
    return ESP_OK;
}

esp_err_t httpd_resp_set_hdr(httpd_req_t *request, const char *field, const char *value)
{
    (void)request;
    (void)field;
    (void)value;
    return ESP_OK;
}

esp_err_t httpd_resp_send(httpd_req_t *request, const char *buffer, int length)
{
    (void)request;
    g_response_body.assign(buffer ? buffer : "", length < 0 ? strlen(buffer ? buffer : "") : static_cast<size_t>(length));
    hostRecordEvent("http_send", length, g_response_status);
    return g_response_result;
}

esp_err_t httpd_resp_sendstr(httpd_req_t *request, const char *buffer)
{
    (void)request;
    g_response_body = buffer ? buffer : "";
    hostRecordEvent("http_resp_sendstr", static_cast<long long>(g_response_body.size()), g_response_status);
    return g_response_result;
}

esp_err_t httpd_resp_send_err(httpd_req_t *request, httpd_err_code_t error, const char *message)
{
    (void)request;
    g_response_status = std::to_string(static_cast<int>(error));
    g_response_body = message ? message : "";
    hostRecordEvent("http_resp_err", static_cast<int>(error), g_response_body);
    return ESP_OK;
}

esp_err_t httpd_req_get_url_query_str(httpd_req_t *request, char *buffer, size_t length)
{
    if (request == nullptr || buffer == nullptr || length == 0 || request->host_query == nullptr) {
        return ESP_FAIL;
    }
    if (strlen(request->host_query) >= length) return ESP_ERR_INVALID_SIZE;
    strcpy(buffer, request->host_query);
    return ESP_OK;
}

esp_err_t httpd_query_key_value(const char *query, const char *key, char *value, size_t length)
{
    if (query == nullptr || key == nullptr || value == nullptr || length == 0) return ESP_ERR_INVALID_ARG;
    const size_t key_length = strlen(key);
    const char *item = query;
    while (item != nullptr && *item != '\0') {
        const char *end = strchr(item, '&');
        const size_t span = end != nullptr ? static_cast<size_t>(end - item) : strlen(item);
        if (span > key_length && strncmp(item, key, key_length) == 0 && item[key_length] == '=') {
            const size_t value_length = span - key_length - 1;
            if (value_length >= length) return ESP_ERR_INVALID_SIZE;
            memcpy(value, item + key_length + 1, value_length);
            value[value_length] = '\0';
            return ESP_OK;
        }
        if (end == nullptr) break;
        item = end + 1;
    }
    return ESP_ERR_NOT_FOUND;
}

int gpio_get_level(gpio_num_t pin)
{
    if (pin == GPIO_NUM_4) return g_host_sd_present ? 0 : 1;
    return 1;
}

esp_err_t esp_vfs_fat_sdmmc_mount(const char *, const sdmmc_host_t *, const sdmmc_slot_config_t *,
                                  const esp_vfs_fat_mount_config_t *mount, sdmmc_card_t **out_card)
{
    hostRecordEvent("sd_mount", static_cast<long long>(g_host_sd_mount_result),
                    mount && mount->format_if_mount_failed ? "format" : "keep");
    if (mount == nullptr || mount->format_if_mount_failed) return ESP_ERR_INVALID_ARG;
    if (g_host_sd_mount_result != ESP_OK || !g_host_sd_present || out_card == nullptr) {
        return g_host_sd_mount_result;
    }
    *out_card = &g_host_sd_mount_card;
    return ESP_OK;
}

esp_err_t esp_vfs_fat_sdcard_unmount(const char *, sdmmc_card_t *)
{
    hostRecordEvent("sd_unmount");
    return ESP_OK;
}

esp_err_t esp_vfs_fat_info(const char *, uint64_t *total_bytes, uint64_t *free_bytes)
{
    if (total_bytes) *total_bytes = 1024 * 1024;
    if (free_bytes) *free_bytes = 512 * 1024;
    return ESP_OK;
}

extern "C" esp_err_t epd_frame_parse_header(const uint8_t *header, size_t size, epd_frame_info_t *info)
{
    if (header == nullptr || info == nullptr) return ESP_ERR_INVALID_ARG;
    if (size < EPD_FRAME_RAW_HEADER_BYTES) return ESP_ERR_INVALID_SIZE;
    const bool compressed = memcmp(header, "EPD2", 4) == 0;
    if (!compressed && memcmp(header, "EPD1", 4) != 0) return ESP_ERR_NOT_FOUND;
    auto u16 = [](const uint8_t *p) { return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(p[1] << 8); };
    auto u32 = [](const uint8_t *p) {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    };
    if (u16(header + 4) != 0 || u16(header + 6) != 0 || u16(header + 8) != EPD_FRAME_WIDTH ||
        u16(header + 10) != EPD_FRAME_HEIGHT) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t header_bytes = EPD_FRAME_RAW_HEADER_BYTES;
    size_t payload_bytes = EPD_FRAME_PIXEL_BYTES;
    if (compressed) {
        if (size < EPD_FRAME_ZLIB_HEADER_BYTES) return ESP_ERR_INVALID_SIZE;
        header_bytes = EPD_FRAME_ZLIB_HEADER_BYTES;
        payload_bytes = u32(header + 12);
        if (payload_bytes == 0 || payload_bytes > EPD_FRAME_MAX_BYTES - header_bytes) {
            return ESP_ERR_INVALID_SIZE;
        }
    }
    *info = {header_bytes, header_bytes + payload_bytes, compressed};
    return ESP_OK;
}

extern "C" esp_err_t epd_frame_decode(epd_frame_read_fn, void *, size_t, uint8_t *pixels,
                                      uint8_t *compressed)
{
    g_epd_decode_called = true;
    g_epd_decode_pixels = pixels;
    g_epd_decode_compressed = compressed;
    return g_epd_decode_result;
}

uint8_t *epd_fb_back()
{
    return nullptr;
}

uint8_t *epd_fb_front()
{
    return nullptr;
}

void epd_fb_draw_rows(const uint8_t *rows)
{
    g_epd_draw_called = true;
    g_epd_draw_rows = rows;
}

bool weather_configured()
{
    const auto namespace_it = g_nvs.find("qweather");
    if (namespace_it == g_nvs.end()) return false;
    const auto entry_it = namespace_it->second.find("jwt");
    return entry_it != namespace_it->second.end() && entry_it->second.type == NVS_TYPE_BLOB &&
           !entry_it->second.bytes.empty();
}

bool weather_ensure_file(const WeatherOptions &)
{
    return false;
}

bool weather_prepare(const WeatherOptions &, bool)
{
    return false;
}

bool weather_invalidate_snapshot()
{
    return true;
}

const char *weather_status()
{
    return "idle";
}

bool weather_begin()
{
    return false;
}

bool weather_busy()
{
    return false;
}

void weather_finish(const char *)
{
}

transfer_light_t transfer_light_channel(httpd_req_t *request)
{
    return request ? TRANSFER_LIGHT_WIFI : TRANSFER_LIGHT_NONE;
}

void transfer_light_begin(transfer_light_t)
{
}

void transfer_light_end(transfer_light_t)
{
}

esp_err_t app_post_display(display_cmd, const char *)
{
    return ESP_OK;
}

uint32_t app_post_transfer_display(display_cmd, const char *)
{
    return 0;
}

bool app_display_transfer_status(uint32_t, const char *&, const char *&)
{
    return false;
}

bool app_storage_transfer_pending()
{
    return false;
}

void app_request_sleep()
{
}

void app_hold_awake()
{
}

void app_describe(char *buf, size_t size)
{
    if (buf && size) buf[0] = '\0';
}

void app_frame_transfer_begin()
{
}

void app_frame_transfer_end()
{
}

void app_wake_guard()
{
}

void app_sample_power_now()
{
}

bool app_external_power()
{
    return false;
}

esp_err_t app_register_frame_browse()
{
    return ESP_OK;
}

void app_wake_display()
{
}

void app_weather_network_done()
{
}

void app_reschedule_power()
{
}

bool app_storage_maintenance_begin()
{
    return true;
}

void app_storage_maintenance_end()
{
}

bool app_storage_maintenance_active()
{
    return false;
}

bool app_frame_worker_busy()
{
    return false;
}

esp_err_t app_rename_frame_reference(const char *old_name, const char *new_name, bool &changed)
{
    return lumenfolio::storage::rename_power_frame_reference(old_name, new_name, changed);
}

bool app_factory_reset_begin(bool &preserve_power_screen)
{
    if (g_factory_reset_active) return false;
    g_factory_reset_active = true;
    preserve_power_screen = false;
    hostRecordEvent("factory_begin");
    return true;
}

void app_factory_reset_cancel()
{
    g_factory_reset_active = false;
    ++g_cancel_count;
    hostRecordEvent("factory_cancel");
}

void app_factory_reset_commit(bool)
{
    g_factory_reset_committed = true;
    hostRecordEvent("factory_commit");
}

bool app_factory_reset_in_progress()
{
    return g_factory_reset_active;
}

void app_factory_reset_hold_boot_pending(bool)
{
    g_boot_frozen = true;
}

void app_storage_hold_boot_pending(bool)
{
    g_boot_frozen = true;
}

void app_factory_reset_clear_boot_restore_state(bool)
{
    hostRecordEvent("factory_clear_restore");
}

void board_ble_open_window()
{
}

void board_ble_resume_update(bool)
{
}

bool board_ble_active()
{
    return false;
}

void board_ble_suspend()
{
    ++g_ble_suspend_count;
    hostRecordEvent("ble_suspend");
}

bool board_ble_has_bonds()
{
    return false;
}

void board_ble_refresh_advertising()
{
}

bool board_ble_needs_full_speed()
{
    return false;
}

void board_wifi_load_config()
{
    ++g_wifi_load_count;
}

esp_err_t board_wifi_start_sta(bool)
{
    return ESP_OK;
}

esp_err_t board_wifi_configure(const char *, const char *)
{
    return ESP_OK;
}

void board_wifi_get_status(lumenfolio::board_wifi::status_t *out)
{
    if (out) *out = {};
}

void board_wifi_stop(bool)
{
    ++g_wifi_stop_count;
    hostRecordEvent("wifi_stop");
}

void board_wifi_release_weather()
{
}

void board_wifi_touch()
{
}

bool board_wifi_active()
{
    return false;
}

bool board_wifi_rf_info(int *, int *, int *)
{
    return false;
}

uint8_t board_wifi_standby_mode()
{
    return 0;
}

esp_err_t board_wifi_set_standby_mode(uint8_t)
{
    return ESP_OK;
}

bool board_wifi_standby()
{
    return false;
}

esp_err_t board_wifi_set_standby(bool)
{
    return ESP_OK;
}

bool app_request_is_trusted_ble(httpd_req_t *request)
{
    return request != nullptr && request->host_trusted_ble != 0;
}

esp_err_t otaServiceRegisterHandler(const httpd_uri_t *)
{
    return ESP_OK;
}

bool otaServicePendingVerification()
{
    return false;
}

void otaUpdateGetStatus(otaStatus_t *status)
{
    if (status) *status = {};
}

DIR *opendir(const char *path)
{
    if (path == nullptr) return nullptr;
    std::wstring pattern = utf8_to_wide(path);
    if (pattern.empty()) return nullptr;
    if (pattern.back() != L'/' && pattern.back() != L'\\') pattern += L'\\';
    pattern += L'*';
    auto *directory = new host_dir;
    directory->handle = FindFirstFileW(pattern.c_str(), &directory->data);
    if (directory->handle == INVALID_HANDLE_VALUE) {
        delete directory;
        return nullptr;
    }
    directory->first = true;
    directory->done = false;
    return directory;
}

struct dirent *readdir(DIR *directory)
{
    if (directory == nullptr || directory->done) return nullptr;
    if (!directory->first && !FindNextFileW(directory->handle, &directory->data)) {
        directory->done = true;
        return nullptr;
    }
    directory->first = false;
    wide_to_utf8(directory->data.cFileName, directory->entry.d_name, sizeof(directory->entry.d_name));
    directory->entry.d_type = (directory->data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? DT_DIR : DT_REG;
    return &directory->entry;
}

int closedir(DIR *directory)
{
    if (directory == nullptr) return -1;
    if (directory->handle != INVALID_HANDLE_VALUE) FindClose(directory->handle);
    delete directory;
    return 0;
}

void hostArmPowerLoss(const std::vector<std::string> &points)
{
    for (const auto &point : points) g_power_loss_points.insert(point);
}

void hostArmFailure(const std::string &point, int count)
{
    g_failure_points[point] = count;
}

void hostClearFaults()
{
    g_power_loss_points.clear();
    g_failure_points.clear();
    g_nvs_fail_commit = 0;
    g_nvs_fail_commit_by_namespace.clear();
    g_nvs_fail_erase_keys.clear();
}

void hostResetNvs()
{
    g_nvs.clear();
    g_nvs_handles.resize(1);
    g_nvs_fail_commit = 0;
    g_nvs_fail_commit_by_namespace.clear();
    g_nvs_fail_erase_keys.clear();
}

void hostNvsPutU8(const char *ns, const char *key, uint8_t value)
{
    set_scalar(ns, key, NVS_TYPE_U8, value);
}

void hostNvsPutStr(const char *ns, const char *key, const char *value)
{
    set_value(ns, key, NVS_TYPE_STR, value, strlen(value) + 1);
}

void hostNvsPutBlob(const char *ns, const char *key, const void *data, size_t size)
{
    set_value(ns, key, NVS_TYPE_BLOB, data, size);
}

void hostNvsFailNextCommits(int count)
{
    g_nvs_fail_commit = count;
}

void hostNvsFailCommitsInNamespace(const char *ns, int count)
{
    if (ns == nullptr || ns[0] == '\0') return;
    g_nvs_fail_commit_by_namespace[ns] = count;
}

void hostNvsFailEraseKey(const char *ns, const char *key, int count)
{
    if (ns == nullptr || key == nullptr || ns[0] == '\0' || key[0] == '\0') return;
    g_nvs_fail_erase_keys[{ns, key}] = count;
}

bool hostNvsHas(const char *ns, const char *key)
{
    auto ns_it = g_nvs.find(ns);
    return ns_it != g_nvs.end() && ns_it->second.find(key) != ns_it->second.end();
}

std::optional<std::vector<uint8_t>> hostNvsGet(const char *ns, const char *key)
{
    auto ns_it = g_nvs.find(ns);
    if (ns_it == g_nvs.end()) return std::nullopt;
    auto entry = ns_it->second.find(key);
    if (entry == ns_it->second.end()) return std::nullopt;
    return entry->second.bytes;
}

std::optional<uint8_t> hostNvsGetU8(const char *ns, const char *key)
{
    auto ns_it = g_nvs.find(ns);
    if (ns_it == g_nvs.end()) return std::nullopt;
    auto entry = ns_it->second.find(key);
    if (entry == ns_it->second.end() || entry->second.type != NVS_TYPE_U8 || entry->second.bytes.size() != 1) {
        return std::nullopt;
    }
    return entry->second.bytes[0];
}

std::optional<std::string> hostNvsGetStr(const char *ns, const char *key)
{
    auto ns_it = g_nvs.find(ns);
    if (ns_it == g_nvs.end()) return std::nullopt;
    auto entry = ns_it->second.find(key);
    if (entry == ns_it->second.end() || entry->second.type != NVS_TYPE_STR) return std::nullopt;
    return std::string(reinterpret_cast<const char *>(entry->second.bytes.data()));
}

std::vector<std::string> hostNvsKeys(const char *ns)
{
    std::vector<std::string> keys;
    auto ns_it = g_nvs.find(ns);
    if (ns_it != g_nvs.end()) {
        for (const auto &entry : ns_it->second) keys.push_back(entry.first);
    }
    return keys;
}

void hostResetHttp()
{
    g_response_body.clear();
    g_response_status.clear();
    g_response_result = ESP_OK;
}

void hostSetHttpResponseResult(esp_err_t result)
{
    g_response_result = result;
}

const std::vector<HostEvent> &hostEvents()
{
    return g_events;
}

void hostClearEvents()
{
    g_events.clear();
}

std::string hostResponseBody()
{
    return g_response_body;
}

std::string hostResponseStatus()
{
    return g_response_status;
}

void hostAdvanceSeconds(uint32_t seconds)
{
    g_fake_timer += int64_t(seconds) * 1000000;
}

void hostResetAppState()
{
    g_factory_reset_active = false;
    g_factory_reset_committed = false;
    g_boot_frozen = false;
    g_cancel_count = 0;
    g_wifi_load_count = 0;
    g_wifi_stop_count = 0;
    g_ble_suspend_count = 0;
    g_fake_timer = 1000;
    g_host_sd_present = false;
    g_host_sd_mount_result = ESP_FAIL;
    g_host_sd_mount_card = {};
}

void hostSetSdSlotPresent(bool present)
{
    g_host_sd_present = present;
}

void hostSetSdMountResult(esp_err_t result)
{
    g_host_sd_mount_result = result;
}

void hostSetSdCardSerial(uint32_t serial)
{
    g_host_sd_mount_card = {};
    g_host_sd_mount_card.cid.mfg_id = 0x03;
    g_host_sd_mount_card.cid.oem_id = 0x534d;
    std::memcpy(g_host_sd_mount_card.cid.name, "SD4GB", 5);
    g_host_sd_mount_card.cid.revision = 0x10;
    g_host_sd_mount_card.cid.serial = serial;
    g_host_sd_mount_card.cid.date = 0x018b;
}

bool hostFactoryResetCommitted()
{
    return g_factory_reset_committed;
}

int hostFactoryResetCancelCount()
{
    return g_cancel_count;
}

int hostCancelCount()
{
    return g_cancel_count;
}

int hostWifiLoadConfigCount()
{
    return g_wifi_load_count;
}

int hostWifiStopCount()
{
    return g_wifi_stop_count;
}

int hostBleSuspendCount()
{
    return g_ble_suspend_count;
}

bool hostBootFrozen()
{
    return g_boot_frozen;
}

void hostResetEpdFrameProbe()
{
    g_epd_decode_result = ESP_ERR_NOT_SUPPORTED;
    g_epd_decode_called = false;
    g_epd_decode_pixels = nullptr;
    g_epd_decode_compressed = nullptr;
    g_epd_draw_called = false;
    g_epd_draw_rows = nullptr;
}

void hostSetEpdFrameDecodeResult(esp_err_t result)
{
    g_epd_decode_result = result;
}

bool hostEpdFrameDecodeCalled()
{
    return g_epd_decode_called;
}

const uint8_t *hostEpdFrameDecodePixels()
{
    return g_epd_decode_pixels;
}

const uint8_t *hostEpdFrameDecodeCompressed()
{
    return g_epd_decode_compressed;
}

bool hostEpdFrameDrawCalled()
{
    return g_epd_draw_called;
}

const uint8_t *hostEpdFrameDrawRows()
{
    return g_epd_draw_rows;
}

void hostSetHttpResponseStatus(std::string status)
{
    g_response_status = std::move(status);
}

void hostRecordEvent(const std::string &name, long long value, const std::string &text)
{
    g_events.push_back({name, value, text});
}
