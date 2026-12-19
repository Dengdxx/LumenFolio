#include "playlist.h"
#include "widget.h"
#include <ctime>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <strings.h>

#include "app.h"
#include "board_sd.h"
#include "board_sleep.h"
#include "cJSON.h"
#include "display_reference.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "epd_frame.h"
#include "transfer_light.h"
#include "esp_log.h"
#include "esp_rtc_time.h"
#include "ota_service.h"
#include "storage_fault_hooks.h"
#include "storage_name.h"
#include "storage_reset_policy.h"

namespace {
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
constexpr size_t kLimit = 32768;
constexpr size_t kMaxPostBytes = 16384;
using FrameName = char[BOARD_SD_FRAME_NAME_BYTES];

/** @brief 按根目录规模在 PSRAM 分配，额外一项用于判断扫描期间目录是否增长。 */
int scan_capacity()
{
    return board_sd_frame_count() + 1;
}

FrameName *allocate_names(int capacity)
{
    return static_cast<FrameName *>(heap_caps_calloc(capacity, sizeof(FrameName),
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
}
constexpr uint64_t kSecond = 1000000ULL;
std::mutex config_lock;
Json config(nullptr, cJSON_Delete);
// 仅由显示任务和配置接口在锁内更新。RTC 计数不随 SNTP 校时跳变。
RTC_DATA_ATTR uint64_t deadline;
RTC_DATA_ATTR int displayed_day;
RTC_DATA_ATTR uint64_t midnight_retry;
RTC_DATA_ATTR uint8_t failures;
bool midnight_refresh;
bool weather_snapshot_ready = true;

RTC_DATA_ATTR char current[BOARD_SD_FRAME_NAME_BYTES];
RTC_DATA_ATTR char cursor[BOARD_SD_FRAME_NAME_BYTES];
// 持有配置锁时更新最近一次可见顺序，状态查询不打开文件或推进轮播。
std::unique_ptr<FrameName, decltype(&free)> visible_order(nullptr, free);
int visible_count = 0;

/** @brief 当前组件跨日才触发补刷，轮播到期时优先下一张。 */
bool date_changed()
{
    if (!widget_dynamic(current)) return false;
    const int today = widget_day();
    return today && today != displayed_day && esp_rtc_get_time_us() >= midnight_retry;
}

cJSON *field(const cJSON *object, const char *name)
{
    return cJSON_GetObjectItemCaseSensitive(object, name);
}

bool valid_rule(const cJSON *obj, bool inherit)
{
    auto *minutes = field(obj, "minutes");
    return cJSON_IsBool(field(obj, "enabled")) && cJSON_IsNumber(minutes) &&
           minutes->valuedouble == minutes->valueint && minutes->valueint >= (inherit ? 0 : 1) &&
           minutes->valueint <= 1440;
}

bool valid_hours(const cJSON *value)
{
    return cJSON_IsNumber(value) && (value->valuedouble == 6 || value->valuedouble == 12 ||
                                     value->valuedouble == 24);
}

cJSON *find_key_ci(const cJSON *object, const char *name)
{
    if (!cJSON_IsObject(object) || name == nullptr) return nullptr;
    for (cJSON *item = object->child; item != nullptr; item = item->next) {
        if (item->string != nullptr && lumenfolio::storage::same_name(item->string, name)) {
            return item;
        }
    }
    return nullptr;
}

bool explicit_rule_locked(const char *name, PhotoRule &rule)
{
    const cJSON *entry = find_key_ci(field(config.get(), "photos"), name);
    if (!valid_rule(entry, true)) return false;
    rule = {bool(cJSON_IsTrue(field(entry, "enabled"))), field(entry, "minutes")->valueint};
    return true;
}

void read_weather_text(const cJSON *object, const char *key, char *out, size_t size)
{
    if (out == nullptr || size == 0) return;
    out[0] = '\0';
    const cJSON *value = field(object, key);
    if (!cJSON_IsString(value) || value->valuestring == nullptr) return;
    if (!weather_place_text_copy(out, size, value->valuestring)) out[0] = '\0';
}

uint32_t read_weather_crc(const cJSON *object)
{
    const cJSON *value = field(object, "city_bitmap_crc");
    if (!cJSON_IsNumber(value) || !std::isfinite(value->valuedouble) ||
        value->valuedouble < 0.0 || value->valuedouble > 4294967295.0 ||
        value->valuedouble != std::floor(value->valuedouble)) {
        return 0;
    }
    return static_cast<uint32_t>(value->valuedouble);
}

WeatherOptions weather_options_locked()
{
    WeatherOptions options;
    cJSON *weather = field(config.get(), "weather");
    if (!cJSON_IsObject(weather)) return options;
    options.enabled = cJSON_IsTrue(field(weather, "enabled"));
    const cJSON *minutes = field(weather, "minutes");
    if (cJSON_IsNumber(minutes) && minutes->valuedouble == minutes->valueint &&
        minutes->valueint >= 0 && minutes->valueint <= 1440) {
        options.minutes = minutes->valueint;
    }
    const cJSON *hours = field(weather, "hours");
    if (valid_hours(hours)) options.hours = hours->valueint;
    const cJSON *latitude = field(weather, "latitude");
    const cJSON *longitude = field(weather, "longitude");
    options.location_configured = cJSON_IsTrue(field(weather, "location_configured")) &&
                                  cJSON_IsNumber(latitude) && cJSON_IsNumber(longitude);
    if (options.location_configured) {
        options.latitude = latitude->valuedouble;
        options.longitude = longitude->valuedouble;
        read_weather_text(weather, "province", options.province, sizeof(options.province));
        read_weather_text(weather, "city", options.city, sizeof(options.city));
        read_weather_text(weather, "name", options.name, sizeof(options.name));
        options.city_bitmap_crc = read_weather_crc(weather);
        if (!weather_location_valid(options)) {
            options.location_configured = false;
            options.latitude = 0.0;
            options.longitude = 0.0;
            options.province[0] = '\0';
            options.city[0] = '\0';
            options.name[0] = '\0';
            options.city_bitmap_crc = 0;
        }
    }
    return options;
}

bool is_component_frame_locked(const char *name)
{
    if (name == nullptr) return false;
    if (lumenfolio::storage::same_name(name, kWeatherFile)) return true;
    if (widget_filename_kind(name) != WidgetKind::none) return true;
    return board_sd_is_component_frame(name);
}

bool weather_visible_locked()
{
    PhotoRule rule = {};
    if (!explicit_rule_locked(kWeatherFile, rule) || !rule.enabled) return false;
    const WeatherOptions options = weather_options_locked();
    return weather_snapshot_ready && options.enabled && weather_location_valid(options) && weather_configured();
}

bool weather_has_user_data_locked()
{
    const WeatherOptions options = weather_options_locked();
    return weather_location_valid(options);
}

bool weather_manageable_locked()
{
    return board_sd_is_component_frame(kWeatherFile) && weather_has_user_data_locked();
}

bool widget_has_user_data_locked(const char *name)
{
    std::unique_ptr<uint8_t, decltype(&free)> tail(
        static_cast<uint8_t *>(heap_caps_malloc(kWidgetLimit + 1, MALLOC_CAP_SPIRAM)), free);
    if (!tail) return false;
    const size_t size = board_sd_widget(name, tail.get());
    return size && widget_payload_has_user_data(tail.get(), size);
}

bool component_visible_locked(const char *name)
{
    if (name == nullptr) return false;
    if (lumenfolio::storage::same_name(name, kWeatherFile)) return weather_visible_locked();
    if (widget_filename_kind(name) == WidgetKind::none) {
        return !lumenfolio::storage::system_component_name(name) && !board_sd_is_component_frame(name);
    }
    PhotoRule rule = {};
    if (!explicit_rule_locked(name, rule) || !rule.enabled) return false;
    return widget_has_user_data_locked(name);
}

bool component_manageable_locked(const char *name)
{
    if (name == nullptr) return false;
    if (lumenfolio::storage::same_name(name, kWeatherFile)) return weather_manageable_locked();
    if (widget_filename_kind(name) == WidgetKind::none) {
        return !lumenfolio::storage::system_component_name(name) && !board_sd_is_component_frame(name);
    }
    if (!board_sd_is_component_frame(name)) return false;
    PhotoRule rule = {};
    if (!explicit_rule_locked(name, rule)) return false;
    if (!lumenfolio::storage::system_template_name(name)) return true;
    return widget_has_user_data_locked(name);
}

PhotoRule rule_for_locked(const char *name)
{
    PhotoRule rule = {};
    if (explicit_rule_locked(name, rule)) return rule;
    if (is_component_frame_locked(name)) return {false, 0};
    return {true, 0};
}

bool valid_order_name(const char *name)
{
    const size_t len = strlen(name);
    return len >= 5 && len < BOARD_SD_FRAME_NAME_BYTES && strpbrk(name, "/\\:") == nullptr;
}

/**
 * @brief 把根目录扫描到的文件按 playlist.json 的 order 排列；未登记的新文件按时间顺序附在末尾。
 * @note 调用者必须持有 config_lock。
 */
int build_ordered_frames(char (*out_names)[BOARD_SD_FRAME_NAME_BYTES], board_sd_frame_revision *out_revs,
                         int max_count, uint32_t *mfg, uint32_t *serial, bool validate_header,
                         bool manageable = false)
{
    if (!out_names || max_count <= 0) return -1;
    const int cap = max_count == BOARD_SD_MAX_FRAMES ? std::max(max_count, scan_capacity()) : max_count;
    auto *scanned = allocate_names(cap);
    auto *scanned_revs = out_revs
        ? static_cast<board_sd_frame_revision *>(
              heap_caps_malloc(sizeof(board_sd_frame_revision) * cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT))
        : nullptr;
    auto *used = static_cast<uint8_t *>(heap_caps_calloc(cap, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!scanned || (out_revs && !scanned_revs) || !used) {
        free(scanned);
        free(scanned_revs);
        free(used);
        return -1;
    }

    const int n = board_sd_scan_frames(scanned, scanned_revs, cap, mfg, serial, validate_header);
    if (n < 0) {
        free(scanned);
        free(scanned_revs);
        free(used);
        return -1;
    }

    for (int i = 0; i < n; ++i) {
        const bool include = manageable ? component_manageable_locked(scanned[i])
                                        : component_visible_locked(scanned[i]);
        if (!include) used[i] = 1;
    }

    int out_count = 0;
    const cJSON *order = field(config.get(), "order");
    if (cJSON_IsArray(order)) {
        const cJSON *item = nullptr;
        cJSON_ArrayForEach(item, order) {
            if (!cJSON_IsString(item) || !item->valuestring[0]) continue;
            for (int i = 0; i < n; ++i) {
                if (used[i]) continue;
                if (lumenfolio::storage::same_name(scanned[i], item->valuestring)) {
                    strcpy(out_names[out_count], scanned[i]);
                    if (out_revs) out_revs[out_count] = scanned_revs[i];
                    used[i] = 1;
                    ++out_count;
                    break;
                }
            }
            if (out_count >= max_count) break;
        }
    }
    for (int i = 0; i < n && out_count < max_count; ++i) {
        if (used[i]) continue;
        strcpy(out_names[out_count], scanned[i]);
        if (out_revs) out_revs[out_count] = scanned_revs[i];
        ++out_count;
    }

    if (!manageable) {
        // 复用扫描缓冲，避免为状态栏再分配整份目录。
        memcpy(scanned, out_names, out_count * sizeof(FrameName));
        visible_order.reset(scanned);
        visible_count = out_count;
    } else {
        free(scanned);
    }
    free(scanned_revs);
    free(used);
    return out_count;
}

bool any_playable_locked()
{
    const bool photos_on = cJSON_IsTrue(field(config.get(), "enabled"));
    if (!photos_on) return weather_visible_locked();
    const int capacity = scan_capacity();
    auto *names = allocate_names(capacity);
    if (!names) return false;
    const int count = build_ordered_frames(names, nullptr, capacity, nullptr, nullptr, false);
    bool found = false;
    for (int index = 0; index < count; ++index) {
        if (rule_for_locked(names[index]).enabled) {
            found = true;
            break;
        }
    }
    free(names);
    return found;
}

void schedule(bool success, bool weather_attempt = false)
{
    deadline = 0;
    const bool photos = cJSON_IsTrue(field(config.get(), "enabled"));
    const auto weather = weather_options_locked();
    if ((!photos && !weather.enabled) || !any_playable_locked()) {
        app_reschedule_power();
        return;
    }
    const int global_minutes = field(config.get(), "minutes")->valueint;
    const int minutes = rule_for_locked(current).minutes;
    int duration = minutes ? minutes : global_minutes;
    if (weather.enabled && (weather_attempt || !photos ||
                            lumenfolio::storage::same_name(current, kWeatherFile) ||
                            !strcmp(current, kWeatherId))) {
        duration = weather.minutes ? weather.minutes : global_minutes;
    }
    // 只有普通帧读取或送屏失败才退避。天气始终使用用户设置的展示间隔。
    if (!success && !weather_attempt) {
        duration = std::min(30, 5 << failures);
        if (failures < 3) ++failures;
    }
    deadline = esp_rtc_get_time_us() + kSecond * duration * 60;
    app_reschedule_power();
}

bool set_photo_rule(cJSON *photos_obj, const char *name, bool enabled, int minutes)
{
    for (;;) {
        cJSON *existing = find_key_ci(photos_obj, name);
        if (existing == nullptr) break;
        cJSON_DetachItemViaPointer(photos_obj, existing);
        cJSON_Delete(existing);
    }
    cJSON *entry = cJSON_AddObjectToObject(photos_obj, name);
    return entry && cJSON_AddBoolToObject(entry, "enabled", enabled) &&
           cJSON_AddNumberToObject(entry, "minutes", minutes);
}

void delete_all_keys(cJSON *object, const char *key)
{
    for (;;) {
        cJSON *existing = cJSON_GetObjectItemCaseSensitive(object, key);
        if (existing == nullptr) break;
        cJSON_DetachItemViaPointer(object, existing);
        cJSON_Delete(existing);
    }
}

bool sync_weather_object(cJSON *root, const WeatherOptions &w)
{
    cJSON *target = field(root, "weather");
    if (!cJSON_IsObject(target)) {
        cJSON_DeleteItemFromObject(root, "weather");
        target = cJSON_AddObjectToObject(root, "weather");
    } else {
        for (cJSON *item = target->next; item != nullptr;) {
            cJSON *following = item->next;
            if (item->string != nullptr && strcmp(item->string, "weather") == 0) {
                cJSON_DetachItemViaPointer(root, item);
                cJSON_Delete(item);
            }
            item = following;
        }
    }
    if (!target) return false;
    for (const char *key : {"latitude", "longitude", "province", "city", "name", "city_bitmap_crc",
                            "hours", "enabled", "minutes", "location_configured"}) {
        delete_all_keys(target, key);
    }
    if (w.location_configured) {
        if (!cJSON_AddNumberToObject(target, "latitude", w.latitude) ||
            !cJSON_AddNumberToObject(target, "longitude", w.longitude)) {
            return false;
        }
        if ((w.province[0] && !cJSON_AddStringToObject(target, "province", w.province)) ||
            (w.city[0] && !cJSON_AddStringToObject(target, "city", w.city)) ||
            (w.name[0] && !cJSON_AddStringToObject(target, "name", w.name)) ||
            (w.city_bitmap_crc != 0 &&
             !cJSON_AddNumberToObject(target, "city_bitmap_crc", w.city_bitmap_crc))) {
            return false;
        }
    }
    return cJSON_AddNumberToObject(target, "hours", w.hours) &&
           cJSON_AddBoolToObject(target, "enabled", w.enabled) &&
           cJSON_AddNumberToObject(target, "minutes", w.minutes) &&
           cJSON_AddBoolToObject(target, "location_configured", w.location_configured);
}

enum class CoordinateInput : uint8_t {
    absent,
    provided,
    invalid,
};

CoordinateInput parse_coordinates(const cJSON *body, double &latitude, double &longitude)
{
    const cJSON *lat = field(body, "latitude");
    const cJSON *lon = field(body, "longitude");
    const bool lat_absent = lat == nullptr || cJSON_IsNull(lat);
    const bool lon_absent = lon == nullptr || cJSON_IsNull(lon);
    if (lat_absent && lon_absent) return CoordinateInput::absent;
    if (!cJSON_IsNumber(lat) || !cJSON_IsNumber(lon)) return CoordinateInput::invalid;
    if (!std::isfinite(lat->valuedouble) || !std::isfinite(lon->valuedouble) ||
        lat->valuedouble < -90.0 || lat->valuedouble > 90.0 ||
        lon->valuedouble < -180.0 || lon->valuedouble > 180.0) {
        return CoordinateInput::invalid;
    }
    latitude = lat->valuedouble;
    longitude = lon->valuedouble;
    return CoordinateInput::provided;
}

bool parse_weather_text(const cJSON *body, const char *key, char *out, size_t size, bool &provided)
{
    provided = false;
    if (out == nullptr || size == 0) return false;
    out[0] = '\0';
    const cJSON *value = field(body, key);
    if (value == nullptr || cJSON_IsNull(value)) return true;
    provided = true;
    if (!cJSON_IsString(value) || value->valuestring == nullptr) return false;
    return weather_place_text_copy(out, size, value->valuestring);
}

/** @brief 校验输入后只拷贝支持的字段。落盘成功才切换内存快照。 */
esp_err_t save_rule(cJSON *body)
{
    auto *order = field(body, "order");
    auto *id = field(body, "id");
    const bool has_rule = field(body, "enabled") != nullptr || field(body, "minutes") != nullptr;
    if (!order && !valid_rule(body, id != nullptr)) return ESP_ERR_INVALID_ARG;
    if (order && !cJSON_IsArray(order)) return ESP_ERR_INVALID_ARG;
    if (order && has_rule && !valid_rule(body, false)) return ESP_ERR_INVALID_ARG;

    const bool is_weather_id = cJSON_IsString(id) && !strcmp(id->valuestring, kWeatherId);
    const bool is_weather_file = cJSON_IsString(id) &&
                                 lumenfolio::storage::same_name(id->valuestring, kWeatherFile);
    if ((is_weather_id || is_weather_file) && weather_busy()) return ESP_ERR_NOT_ALLOWED;
    const bool updates_rule = !order || has_rule;
    const WeatherOptions previous_weather = weather_options_locked();
    if (is_weather_id && updates_rule && !valid_hours(field(body, "hours"))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (id && !is_weather_id && (!cJSON_IsString(id) || strlen(id->valuestring) >= sizeof(current) ||
                                 board_sd_frame_index(id->valuestring) < 0)) {
        return ESP_ERR_INVALID_ARG;
    }

    Json next(cJSON_Duplicate(config.get(), true), cJSON_Delete);
    if (!next) return ESP_ERR_NO_MEM;
    if (!cJSON_IsObject(field(next.get(), "photos")) && !cJSON_AddObjectToObject(next.get(), "photos")) {
        return ESP_ERR_NO_MEM;
    }

    if (order) {
        cJSON_DeleteItemFromObject(next.get(), "order");
        cJSON *arr = cJSON_AddArrayToObject(next.get(), "order");
        if (!arr) return ESP_ERR_NO_MEM;
        const cJSON *item = nullptr;
        cJSON_ArrayForEach(item, order) {
            if (!cJSON_IsString(item) || !valid_order_name(item->valuestring)) return ESP_ERR_INVALID_ARG;
            bool dup = false;
            const cJSON *existing = nullptr;
            cJSON_ArrayForEach(existing, arr) {
                if (cJSON_IsString(existing) &&
                    lumenfolio::storage::same_name(existing->valuestring, item->valuestring)) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                cJSON *str = cJSON_CreateString(item->valuestring);
                if (!str || !cJSON_AddItemToArray(arr, str)) {
                    cJSON_Delete(str);
                    return ESP_ERR_NO_MEM;
                }
            }
        }
    }

    std::unique_ptr<uint8_t, decltype(&free)> pending_city_bitmap(nullptr, free);
    bool invalidate_snapshot = false;
    bool clear_city_bitmap = false;
    if (!order || has_rule) {
        if (is_weather_id) {
            WeatherOptions w = previous_weather;
            w.enabled = cJSON_IsTrue(field(body, "enabled"));
            w.minutes = field(body, "minutes")->valueint;
            w.hours = field(body, "hours")->valueint;
            const cJSON *location_flag = field(body, "location_configured");
            if (location_flag != nullptr && !cJSON_IsBool(location_flag)) return ESP_ERR_INVALID_ARG;
            double latitude = 0.0, longitude = 0.0;
            const CoordinateInput coords = parse_coordinates(body, latitude, longitude);
            if (coords == CoordinateInput::invalid) return ESP_ERR_INVALID_ARG;

            char province[kWeatherPlaceTextBytes] = {};
            char city[kWeatherPlaceTextBytes] = {};
            char name[kWeatherPlaceTextBytes] = {};
            bool province_given = false;
            bool city_given = false;
            bool name_given = false;
            if (!parse_weather_text(body, "province", province, sizeof(province), province_given) ||
                !parse_weather_text(body, "city", city, sizeof(city), city_given) ||
                !parse_weather_text(body, "name", name, sizeof(name), name_given)) {
                return ESP_ERR_INVALID_ARG;
            }

            bool bitmap_given = false;
            uint32_t bitmap_crc = 0;
            const cJSON *bitmap_field = field(body, "city_bitmap");
            if (bitmap_field != nullptr && !cJSON_IsNull(bitmap_field)) {
                bitmap_given = true;
                if (!cJSON_IsString(bitmap_field) || bitmap_field->valuestring == nullptr) {
                    return ESP_ERR_INVALID_ARG;
                }
                if (bitmap_field->valuestring[0] != '\0') {
                    pending_city_bitmap.reset(static_cast<uint8_t *>(heap_caps_malloc(
                        kWeatherCityBitmapBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
                    if (!pending_city_bitmap) return ESP_ERR_NO_MEM;
                    if (!weather_city_bitmap_decode(bitmap_field->valuestring,
                                                    pending_city_bitmap.get(),
                                                    kWeatherCityBitmapBytes, bitmap_crc)) {
                        pending_city_bitmap.reset();
                        return ESP_ERR_INVALID_ARG;
                    }
                }
            }

            if (location_flag != nullptr && cJSON_IsFalse(location_flag)) {
                w.location_configured = false;
            } else if (coords == CoordinateInput::provided) {
                w.location_configured = true;
                w.latitude = latitude;
                w.longitude = longitude;
            } else {
                w.location_configured = location_flag != nullptr
                                            ? cJSON_IsTrue(location_flag)
                                            : previous_weather.location_configured;
                if (w.location_configured && !previous_weather.location_configured) return ESP_ERR_INVALID_ARG;
                if (w.location_configured) {
                    w.latitude = previous_weather.latitude;
                    w.longitude = previous_weather.longitude;
                }
            }
            if (!weather_location_valid(w)) {
                if (location_flag != nullptr && cJSON_IsTrue(location_flag)) return ESP_ERR_INVALID_ARG;
                w.location_configured = false;
                w.latitude = 0.0;
                w.longitude = 0.0;
            }

            if (!w.location_configured) {
                w.province[0] = '\0';
                w.city[0] = '\0';
                w.name[0] = '\0';
                w.city_bitmap_crc = 0;
            } else {
                const bool coordinates_changed =
                    !previous_weather.location_configured ||
                    std::fabs(w.latitude - previous_weather.latitude) > 1e-9 ||
                    std::fabs(w.longitude - previous_weather.longitude) > 1e-9;
                if (coordinates_changed) {
                    w.province[0] = '\0';
                    w.city[0] = '\0';
                    w.name[0] = '\0';
                    w.city_bitmap_crc = 0;
                }
                if (province_given) snprintf(w.province, sizeof(w.province), "%s", province);
                if (city_given) snprintf(w.city, sizeof(w.city), "%s", city);
                if (name_given) snprintf(w.name, sizeof(w.name), "%s", name);
                if (bitmap_given) {
                    w.city_bitmap_crc = bitmap_crc;
                } else if ((city_given && strcmp(w.city, previous_weather.city) != 0) ||
                           (coordinates_changed && !city_given)) {
                    w.city_bitmap_crc = 0;
                }
            }
            if (!w.location_configured) pending_city_bitmap.reset();
            clear_city_bitmap = w.city_bitmap_crc == 0 && previous_weather.city_bitmap_crc != 0;
            invalidate_snapshot = weather_snapshot_options_changed(previous_weather, w);
            if (!sync_weather_object(next.get(), w) ||
                !set_photo_rule(field(next.get(), "photos"), kWeatherFile, w.enabled, w.minutes)) {
                return ESP_ERR_NO_MEM;
            }
        } else if (id) {
            const bool en = cJSON_IsTrue(field(body, "enabled"));
            const int mins = field(body, "minutes")->valueint;
            if (!set_photo_rule(field(next.get(), "photos"), id->valuestring, en, mins)) {
                return ESP_ERR_NO_MEM;
            }
            if (is_weather_file) {
                WeatherOptions w = previous_weather;
                w.enabled = en;
                w.minutes = mins;
                if (!sync_weather_object(next.get(), w)) return ESP_ERR_NO_MEM;
            }
        } else {
            cJSON_DeleteItemFromObject(next.get(), "enabled");
            cJSON_DeleteItemFromObject(next.get(), "minutes");
            if (!cJSON_AddBoolToObject(next.get(), "enabled", cJSON_IsTrue(field(body, "enabled"))) ||
                !cJSON_AddNumberToObject(next.get(), "minutes", field(body, "minutes")->valueint)) {
                return ESP_ERR_NO_MEM;
            }
        }
    }

    std::unique_ptr<char, decltype(&cJSON_free)> data(cJSON_PrintUnformatted(next.get()), cJSON_free);
    if (!data || strlen(data.get()) > kLimit) return ESP_ERR_NO_MEM;
    // 先写非活动槽。playlist.json 中的校验值是唯一提交点，失败时旧槽仍可读。
    if (pending_city_bitmap &&
        board_sd_stage_city(previous_weather.city_bitmap_crc, pending_city_bitmap.get()) != ESP_OK) {
        return ESP_FAIL;
    }
    if (board_sd_save_system("playlist.json", data.get(), strlen(data.get())) != ESP_OK) {
        return ESP_FAIL;
    }
    config.swap(next);
    bool cleanup_ok = true;
    if (clear_city_bitmap) {
        const auto primary = board_sd_remove_system("weather.city");
        const auto secondary = board_sd_remove_system("weather.city2");
        cleanup_ok = primary == ESP_OK && secondary == ESP_OK;
    }
    if (is_weather_id || is_weather_file) {
        weather_snapshot_ready = (!invalidate_snapshot || weather_invalidate_snapshot()) &&
                                 weather_ensure_file(weather_options_locked());
    }
    if (current[0] && !component_visible_locked(current)) {
        current[0] = '\0';
        cursor[0] = '\0';
        displayed_day = 0;
        midnight_refresh = false;
        deadline = 0;
    }
    if (!order) schedule(true);
    else {
        // 重新排列不重置原有轮播截止时间。
        const int capacity = scan_capacity();
        auto *names = allocate_names(capacity);
        visible_count = 0;
        if (names) {
            build_ordered_frames(names, nullptr, capacity, nullptr, nullptr, false);
            free(names);
        }
    }
    app_gallery_changed();
    app_wake_display();
    if (!cleanup_ok || ((is_weather_id || is_weather_file) && !weather_snapshot_ready)) {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

struct Activity {
    Activity() { app_frame_transfer_begin(); }
    ~Activity() { app_frame_transfer_end(); }
};

esp_err_t handle_playlist(httpd_req_t *request)
{
    const Activity activity;
    if (app_storage_maintenance_active()) {
        httpd_resp_set_status(request, "409 Conflict");
        return httpd_resp_sendstr(request, "相框正在维护存储，请稍后重试\n");
    }
    if (!board_sd_mounted()) {
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "请先装入 SD 卡");
    }
    Json input(nullptr, cJSON_Delete);
    if (request->method == HTTP_POST) {
        if (!request->content_len || request->content_len > kMaxPostBytes) {
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "轮播参数长度错误");
        }
        std::unique_ptr<char, decltype(&free)> data(
            static_cast<char *>(heap_caps_calloc(request->content_len + 1, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
            free);
        if (!data) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "内存不足");
        size_t used = 0;
        while (used < request->content_len) {
            int n = httpd_req_recv(request, data.get() + used, request->content_len - used);
            if (n <= 0) return ESP_FAIL;
            used += n;
        }
        input.reset(cJSON_ParseWithOpts(data.get(), nullptr, true));
        if (!input) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "无效 JSON");
    }
    std::unique_ptr<char, decltype(&cJSON_free)> reply(nullptr, cJSON_free);
    esp_err_t result = ESP_OK;
    {
        std::lock_guard lock(config_lock);
        if (input) {
            result = save_rule(input.get());
        }
        if (result == ESP_OK) {
            const auto w = weather_options_locked();
            const bool location_configured = weather_location_valid(w);
            const bool credential_configured = weather_configured();
            const bool configured = location_configured && credential_configured;
            Json body(cJSON_CreateObject(), cJSON_Delete);
            cJSON *weather = body ? cJSON_AddObjectToObject(body.get(), "weather") : nullptr;
            bool serialized = body && weather &&
                              cJSON_AddBoolToObject(body.get(), "enabled",
                                                    cJSON_IsTrue(field(config.get(), "enabled"))) &&
                              cJSON_AddNumberToObject(body.get(), "minutes",
                                                      field(config.get(), "minutes")->valueint) &&
                              cJSON_AddBoolToObject(weather, "enabled", w.enabled) &&
                              cJSON_AddNumberToObject(weather, "minutes", w.minutes) &&
                              cJSON_AddNumberToObject(weather, "hours", w.hours) &&
                              cJSON_AddBoolToObject(weather, "location_configured", location_configured);
            if (serialized && location_configured) {
                serialized =
                    cJSON_AddNumberToObject(weather, "latitude", w.latitude) &&
                    cJSON_AddNumberToObject(weather, "longitude", w.longitude) &&
                    cJSON_AddStringToObject(weather, "province", w.province) &&
                    cJSON_AddStringToObject(weather, "city", w.city) &&
                    cJSON_AddStringToObject(weather, "name", w.name);
            } else if (serialized) {
                serialized =
                    cJSON_AddNullToObject(weather, "latitude") &&
                    cJSON_AddNullToObject(weather, "longitude") &&
                    cJSON_AddStringToObject(weather, "province", "") &&
                    cJSON_AddStringToObject(weather, "city", "") &&
                    cJSON_AddStringToObject(weather, "name", "");
            }
            serialized = serialized &&
                         cJSON_AddBoolToObject(weather, "credential_configured", credential_configured) &&
                         cJSON_AddBoolToObject(weather, "configured", configured) &&
                         cJSON_AddBoolToObject(weather, "busy", weather_busy()) &&
                         cJSON_AddStringToObject(weather, "status", weather_status());
            if (!serialized) {
                result = ESP_ERR_NO_MEM;
            } else {
                reply.reset(cJSON_PrintUnformatted(body.get()));
                if (!reply) result = ESP_ERR_NO_MEM;
            }
        }
    }
    if (result == ESP_ERR_NOT_ALLOWED) {
        httpd_resp_set_status(request, "409 Conflict");
        return httpd_resp_sendstr(request, "天气正在更新，请稍后再保存");
    }
    if (result == ESP_ERR_INVALID_STATE) {
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "配置已保存，天气文件更新失败，请检查 SD 卡后重新保存");
    }
    if (result == ESP_ERR_INVALID_ARG) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "照片、排序或轮播时长无效");
    if (result != ESP_OK) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "无法保存轮播，请检查 SD 卡空间");
    if (!reply) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "轮播状态编码失败");
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, reply.get(), static_cast<int>(strlen(reply.get())));
}

/** @brief POST 投递刷新 weather.bin，GET 返回根目录最新的天气 EPD1 快照。 */
esp_err_t handle_weather(httpd_req_t *request)
{
    const Activity activity;
    if (app_storage_maintenance_active()) {
        httpd_resp_set_status(request, "409 Conflict");
        return httpd_resp_sendstr(request, "相框正在维护存储，请稍后重试\n");
    }
    if (!board_sd_mounted() || !playlist_frame_visible(kWeatherFile)) {
        if (request->method == HTTP_POST) {
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "请先配置地点、凭据并启用天气");
        }
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "尚无天气画面");
    }
    if (request->method == HTTP_POST) {
        if (request->content_len) {
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "请检查天气凭据及 SD 卡");
        }
        if (!weather_begin()) {
            httpd_resp_set_status(request, "409 Conflict");
            return httpd_resp_sendstr(request, "天气正在更新");
        }
        if (app_post_display(display_cmd::pick_sd, kWeatherFile) != ESP_OK) {
            weather_finish("显示队列忙");
            httpd_resp_set_status(request, "503 Service Unavailable");
            return httpd_resp_sendstr(request, "显示队列忙");
        }
        httpd_resp_set_status(request, "202 Accepted");
        return httpd_resp_sendstr(request, "queued");
    }
    constexpr size_t size = EPD_FRAME_RAW_HEADER_BYTES + EPD_FRAME_PIXEL_BYTES;
    std::unique_ptr<uint8_t, decltype(&free)> data(
        static_cast<uint8_t *>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM)), free);
    if (!data) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "内存不足");
    if (board_sd_read_root(kWeatherFile, data.get(), size) != size || memcmp(data.get(), "EPD1", 4))
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "尚无天气画面");
    const TransferLight light(request);
    httpd_resp_set_type(request, "application/octet-stream");
    return httpd_resp_send(request, reinterpret_cast<const char *>(data.get()), size);
}

/** @brief 在同一份 JSON 中把旧名、新名引用归并到目标名，保留未知字段。 */
bool apply_rename_references(cJSON *root, const char *old_name, const char *new_name,
                             const char *target_name, bool &changed)
{
    auto find_object_ci = [](const cJSON *object, const char *name) -> cJSON * {
        if (!cJSON_IsObject(object)) return nullptr;
        for (cJSON *item = object->child; item != nullptr; item = item->next) {
            if (item->string != nullptr && lumenfolio::storage::same_name(item->string, name)) {
                return item;
            }
        }
        return nullptr;
    };
    auto matches = [old_name, new_name](const char *name) {
        return lumenfolio::storage::same_name(name, old_name) ||
               lumenfolio::storage::same_name(name, new_name);
    };

    cJSON *order = field(root, "order");
    if (cJSON_IsArray(order)) {
        bool seen = false;
        for (cJSON *item = order->child; item != nullptr;) {
            cJSON *following = item->next;
            if (cJSON_IsString(item) && matches(item->valuestring)) {
                if (!seen) {
                    if (strcmp(item->valuestring, target_name) != 0) {
                        cJSON *replacement = cJSON_CreateString(target_name);
                        if (replacement == nullptr) return false;
                        if (!cJSON_ReplaceItemViaPointer(order, item, replacement)) {
                            cJSON_Delete(replacement);
                            return false;
                        }
                        changed = true;
                    }
                    seen = true;
                } else {
                    cJSON_DetachItemViaPointer(order, item);
                    cJSON_Delete(item);
                    changed = true;
                }
            }
            item = following;
        }
    }

    cJSON *photos = field(root, "photos");
    if (cJSON_IsObject(photos)) {
        cJSON *old_rule = find_object_ci(photos, old_name);
        cJSON *new_rule = find_object_ci(photos, new_name);
        cJSON *source_rule = old_rule != nullptr ? old_rule : new_rule;
        if (source_rule != nullptr) {
            size_t matching_keys = 0;
            bool exact_target = false;
            for (const cJSON *item = photos->child; item != nullptr; item = item->next) {
                if (item->string != nullptr && matches(item->string)) {
                    ++matching_keys;
                    exact_target = strcmp(item->string, target_name) == 0;
                }
            }
            if (matching_keys == 1 && exact_target) return true;
            cJSON *rule = cJSON_Duplicate(source_rule, true);
            if (rule == nullptr) return false;
            for (;;) {
                cJSON *match = nullptr;
                for (cJSON *item = photos->child; item != nullptr; item = item->next) {
                    if (item->string != nullptr && matches(item->string)) {
                        match = item;
                        break;
                    }
                }
                if (match == nullptr) break;
                cJSON_DetachItemViaPointer(photos, match);
                cJSON_Delete(match);
            }
            if (!cJSON_AddItemToObject(photos, target_name, rule)) {
                cJSON_Delete(rule);
                return false;
            }
            changed = true;
        }
    }
    return true;
}

constexpr char kWidgetRegistryKey[] = "widget_registry_version";
constexpr int kWidgetRegistryVersion = 1;

void set_bool(cJSON *object, const char *key, bool value)
{
    delete_all_keys(object, key);
    (void)cJSON_AddBoolToObject(object, key, value);
}

bool saved_widget_registry_version(const cJSON *root)
{
    const cJSON *version = field(root, kWidgetRegistryKey);
    return cJSON_IsNumber(version) && version->valueint == version->valuedouble &&
           version->valueint >= kWidgetRegistryVersion;
}

bool legacy_default_location(double latitude, double longitude)
{
    return std::fabs(latitude - 39.12) <= 1e-9 &&
           (std::fabs(longitude - 117.20) <= 1e-9 ||
            std::fabs(longitude - 117.16) <= 1e-9);
}

bool normalize_weather_config(cJSON *root)
{
    cJSON *weather = field(root, "weather");
    if (weather == nullptr) return false;
    bool changed = false;
    if (!cJSON_IsObject(weather)) {
        delete_all_keys(root, "weather");
        weather = cJSON_AddObjectToObject(root, "weather");
        if (weather == nullptr) return false;
        changed = true;
    }

    const cJSON *latitude = field(weather, "latitude");
    const cJSON *longitude = field(weather, "longitude");
    WeatherOptions candidate;
    candidate.location_configured = true;
    const bool coords_valid = cJSON_IsNumber(latitude) && cJSON_IsNumber(longitude);
    if (coords_valid) {
        candidate.latitude = latitude->valuedouble;
        candidate.longitude = longitude->valuedouble;
    }
    const bool valid_coordinates = coords_valid && weather_location_valid(candidate);
    const cJSON *flag = field(weather, "location_configured");
    bool confirmed = false;
    if (cJSON_IsBool(flag)) {
        confirmed = cJSON_IsTrue(flag) && valid_coordinates;
        if (cJSON_IsTrue(flag) && !valid_coordinates) changed = true;
    } else {
        confirmed = valid_coordinates && !legacy_default_location(
            latitude ? latitude->valuedouble : 0.0, longitude ? longitude->valuedouble : 0.0);
        changed = true;
    }

    if (confirmed) {
        if (!cJSON_IsTrue(flag)) {
            set_bool(weather, "location_configured", true);
            changed = true;
        }
        for (const char *key : {"province", "city", "name"}) {
            const cJSON *value = field(weather, key);
            if (value == nullptr) continue;
            char normalized[kWeatherPlaceTextBytes] = {};
            if (!cJSON_IsString(value) || value->valuestring == nullptr ||
                !weather_place_text_copy(normalized, sizeof(normalized), value->valuestring) ||
                normalized[0] == '\0') {
                delete_all_keys(weather, key);
                changed = true;
            }
        }
        const cJSON *city_bitmap_crc = field(weather, "city_bitmap_crc");
        if (city_bitmap_crc != nullptr) {
            const bool valid_crc = cJSON_IsNumber(city_bitmap_crc) &&
                                   std::isfinite(city_bitmap_crc->valuedouble) &&
                                   city_bitmap_crc->valuedouble > 0.0 &&
                                   city_bitmap_crc->valuedouble <= 4294967295.0 &&
                                   city_bitmap_crc->valuedouble == std::floor(city_bitmap_crc->valuedouble);
            if (!valid_crc) {
                delete_all_keys(weather, "city_bitmap_crc");
                changed = true;
            }
        }
    } else {
        if (latitude != nullptr || longitude != nullptr) {
            delete_all_keys(weather, "latitude");
            delete_all_keys(weather, "longitude");
            changed = true;
        }
        for (const char *key : {"province", "city", "name", "city_bitmap_crc"}) {
            if (field(weather, key) != nullptr) {
                delete_all_keys(weather, key);
                changed = true;
            }
        }
        if (!cJSON_IsFalse(flag)) {
            set_bool(weather, "location_configured", false);
            changed = true;
        }
        if (!cJSON_IsFalse(field(weather, "enabled"))) {
            set_bool(weather, "enabled", false);
            changed = true;
        }
    }

    cJSON *photos = field(root, "photos");
    if (cJSON_IsObject(photos)) {
        cJSON *rule = find_key_ci(photos, kWeatherFile);
        if (!confirmed) {
            if (valid_rule(rule, true) && cJSON_IsTrue(field(rule, "enabled"))) {
                set_bool(rule, "enabled", false);
                changed = true;
            }
        } else if (cJSON_IsTrue(field(weather, "enabled")) && rule == nullptr) {
            const cJSON *minutes = field(weather, "minutes");
            const int value = cJSON_IsNumber(minutes) && minutes->valuedouble == minutes->valueint &&
                                      minutes->valueint >= 0 && minutes->valueint <= 1440
                                  ? minutes->valueint
                                  : 30;
            if (!set_photo_rule(photos, kWeatherFile, true, value)) return changed;
            changed = true;
        }
    }
    return changed;
}

bool migrate_widget_registry(cJSON *root, bool had_saved_config, bool &registered)
{
    registered = false;
    if (saved_widget_registry_version(root) || !board_sd_mounted()) return false;
    cJSON *photos = field(root, "photos");
    if (!cJSON_IsObject(photos)) {
        photos = cJSON_AddObjectToObject(root, "photos");
        if (photos == nullptr) return false;
    }

    const int capacity = scan_capacity();
    auto *names = allocate_names(capacity);
    auto *data = static_cast<uint8_t *>(heap_caps_malloc(kWidgetLimit + 1, MALLOC_CAP_SPIRAM));
    const int count = names ? board_sd_scan_frames(names, nullptr, capacity,
                                                   nullptr, nullptr, false)
                            : -1;
    bool complete = data && count >= 0 && count < capacity;
    for (int index = 0; data && index < count; ++index) {
        const char *name = names[index];
        if (widget_filename_kind(name) == WidgetKind::none || find_key_ci(photos, name) != nullptr) {
            continue;
        }
        const size_t size = board_sd_widget(name, data);
        WidgetPayloadInfo info;
        if (size == 0 || !widget_payload_inspect(data, size, &info) || !info.user_data) continue;
        if (!set_photo_rule(photos, name, true, 0)) {
            complete = false;
            break;
        }
        registered = true;
    }
    free(data);
    free(names);
    if (!complete || (!had_saved_config && !registered)) return false;
    delete_all_keys(root, kWidgetRegistryKey);
    return cJSON_AddNumberToObject(root, kWidgetRegistryKey, kWidgetRegistryVersion) != nullptr;
}

bool persist_config_locked(const char *reason)
{
    std::unique_ptr<char, decltype(&cJSON_free)> data(cJSON_PrintUnformatted(config.get()), cJSON_free);
    if (!data || strlen(data.get()) > kLimit) {
        ESP_LOGE("playlist", "%s配置序列化失败", reason);
        return false;
    }
    const esp_err_t err = board_sd_save_system("playlist.json", data.get(), strlen(data.get()));
    if (err != ESP_OK) {
        ESP_LOGW("playlist", "%s配置持久化失败：%s", reason, esp_err_to_name(err));
        return false;
    }
    return true;
}

bool remove_frame_references(cJSON *root, const char *name, bool &changed)
{
    changed = false;
    cJSON *order = field(root, "order");
    if (cJSON_IsArray(order)) {
        for (cJSON *item = order->child; item != nullptr;) {
            cJSON *following = item->next;
            if (cJSON_IsString(item) &&
                lumenfolio::storage::same_name(item->valuestring, name)) {
                cJSON_DetachItemViaPointer(order, item);
                cJSON_Delete(item);
                changed = true;
            }
            item = following;
        }
    }
    cJSON *photos = field(root, "photos");
    if (cJSON_IsObject(photos)) {
        for (;;) {
            cJSON *match = nullptr;
            for (cJSON *item = photos->child; item != nullptr; item = item->next) {
                if (item->string != nullptr &&
                    lumenfolio::storage::same_name(item->string, name)) {
                    match = item;
                    break;
                }
            }
            if (match == nullptr) break;
            cJSON_DetachItemViaPointer(photos, match);
            cJSON_Delete(match);
            changed = true;
        }
    }
    return true;
}
}  // namespace

bool playlist_json_valid(const char *data, size_t length)
{
    if (data == nullptr || length == 0) return false;
    const char *end = nullptr;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
        cJSON_ParseWithLengthOpts(data, length + 1, &end, true), cJSON_Delete);
    if (!root || end != data + length || !cJSON_IsObject(root.get()) ||
        !valid_rule(root.get(), false) || !cJSON_IsObject(field(root.get(), "photos"))) {
        return false;
    }
    const cJSON *order = field(root.get(), "order");
    if (order != nullptr) {
        if (!cJSON_IsArray(order)) return false;
        const cJSON *item = nullptr;
        cJSON_ArrayForEach(item, order) {
            if (!cJSON_IsString(item) || !valid_order_name(item->valuestring)) return false;
        }
    }
    const cJSON *weather = field(root.get(), "weather");
    if (weather != nullptr && !cJSON_IsObject(weather)) return false;
    return true;
}

WeatherOptions playlist_weather()
{
    std::lock_guard lock(config_lock);
    return weather_options_locked();
}

esp_err_t playlist_recover_rename()
{
    if (!board_sd_rename_journal_pending()) return ESP_OK;

    board_sd_rename_recovery recovery = {};
    esp_err_t err = board_sd_rename_recover_files(recovery);
    if (err != ESP_OK) {
        ESP_LOGE("playlist", "恢复重命名文件失败：%s", esp_err_to_name(err));
        return err;
    }
    const char *source_name =
        recovery.mode == board_sd_rename_mode::commit ? recovery.old_name : recovery.new_name;
    const char *target_name =
        recovery.mode == board_sd_rename_mode::commit ? recovery.new_name : recovery.old_name;

    std::unique_ptr<uint8_t, decltype(&free)> bytes(static_cast<uint8_t *>(
        heap_caps_calloc(kLimit + 1, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)), free);
    if (!bytes) return ESP_ERR_NO_MEM;
    size_t length = 0;
    bool exists = false;
    err = board_sd_snapshot_system("playlist.json", bytes.get(), kLimit, length, exists);
    if (err != ESP_OK) {
        ESP_LOGE("playlist", "读取待恢复 playlist.json 失败：%s", esp_err_to_name(err));
        return err;
    }
    if (exists && length != 0) {
        const char *end = nullptr;
        Json root(cJSON_ParseWithLengthOpts(reinterpret_cast<const char *>(bytes.get()), length + 1, &end, true),
                  cJSON_Delete);
        if (!root || end != reinterpret_cast<const char *>(bytes.get()) + length ||
            !cJSON_IsObject(root.get())) {
            ESP_LOGE("playlist", "待恢复 playlist.json 无法解析，保留重命名日志");
            return ESP_ERR_INVALID_RESPONSE;
        }
        bool changed = false;
        if (!apply_rename_references(root.get(), recovery.old_name, recovery.new_name,
                                     target_name, changed)) {
            return ESP_ERR_NO_MEM;
        }
        if (changed) {
            std::unique_ptr<char, decltype(&cJSON_free)> data(
                cJSON_PrintUnformatted(root.get()), cJSON_free);
            if (!data || strlen(data.get()) > kLimit) return ESP_ERR_NO_MEM;
            err = board_sd_save_system("playlist.json", data.get(), strlen(data.get()));
            if (err != ESP_OK) {
                ESP_LOGE("playlist", "恢复 playlist.json 引用失败：%s", esp_err_to_name(err));
                return err;
            }
        }
    }

    bool display_changed = false;
    err = app_rename_frame_reference(source_name, target_name, display_changed);
    if (err != ESP_OK) {
        ESP_LOGE("playlist", "恢复显示引用失败：%s", esp_err_to_name(err));
        return err;
    }
    err = board_sd_rename_finish();
    if (err != ESP_OK) {
        ESP_LOGE("playlist", "重命名事务已完成，但清除日志失败：%s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI("playlist", "已恢复重命名事务：%s -> %s（%s）", recovery.old_name, recovery.new_name,
             recovery.mode == board_sd_rename_mode::commit ? "提交" : "回滚");
    return ESP_OK;
}

namespace {

esp_err_t load_playlist_settings(bool load_saved)
{
    {
        std::lock_guard lock(config_lock);
        bool had_saved_config = false;
        Json next(nullptr, cJSON_Delete);
        if (load_saved && board_sd_mounted()) {
            std::unique_ptr<uint8_t, decltype(&free)> data(
                static_cast<uint8_t *>(heap_caps_malloc(kLimit + 1, MALLOC_CAP_SPIRAM)), free);
            if (!data) return ESP_ERR_NO_MEM;
            size_t length = 0;
            const esp_err_t read = board_sd_snapshot_system("playlist.json", data.get(), kLimit,
                                                            length, had_saved_config);
            if (read != ESP_OK) return read;
            if (had_saved_config) {
                data.get()[length] = 0;
                const char *text = reinterpret_cast<const char *>(data.get());
                const char *end = nullptr;
                next.reset(cJSON_ParseWithLengthOpts(text, length + 1, &end, true));
                if (!next || end != text + length || !cJSON_IsObject(next.get()) ||
                    !valid_rule(next.get(), false) || !cJSON_IsObject(field(next.get(), "photos"))) {
                    return ESP_ERR_INVALID_RESPONSE;
                }
            }
        }
        if (!had_saved_config) {
            next.reset(cJSON_Parse(R"({"enabled":false,"minutes":60,"photos":{}})"));
            if (!next) return ESP_ERR_NO_MEM;
            deadline = 0;
            displayed_day = 0;
            midnight_refresh = false;
            current[0] = '\0';
            cursor[0] = '\0';
        }
        config.swap(next);
        if (load_saved && board_sd_mounted()) {
            const bool weather_changed = normalize_weather_config(config.get());
            weather_snapshot_ready = weather_ensure_file(weather_options_locked());
            bool registered = false;
            const bool registry_changed =
                migrate_widget_registry(config.get(), had_saved_config, registered);
            const bool persist_migration =
                weather_changed || registered || (had_saved_config && registry_changed);
            if (current[0] && !component_visible_locked(current)) {
                current[0] = '\0';
                cursor[0] = '\0';
                displayed_day = 0;
                midnight_refresh = false;
                deadline = 0;
            }
            if (persist_migration) (void)persist_config_locked("恢复旧版");
            const auto weather = weather_options_locked();
            if (!deadline || (!weather.enabled && !cJSON_IsTrue(field(config.get(), "enabled")))) {
                schedule(true);
            }
        } else {
            schedule(true);
        }
    }
    return ESP_OK;
}

}  // namespace

esp_err_t playlist_init(bool load_saved, esp_err_t *load_error)
{
    esp_err_t load = load_playlist_settings(load_saved);
    if (load_error) *load_error = load;
    // 仅在启动方能冻结写入时提供内存默认值，绝不对损坏的清单执行迁移。
    if (load != ESP_OK && load_saved && load_error) load = load_playlist_settings(false);
    if (load != ESP_OK) return load;
    for (auto method : {HTTP_GET, HTTP_POST}) {
        httpd_uri_t route = {.uri = "/playlist", .method = method, .handler = handle_playlist, .user_ctx = nullptr};
        esp_err_t err = otaServiceRegisterHandler(&route);
        if (err != ESP_OK) return err;
        route.uri = "/weather";
        route.handler = handle_weather;
        err = otaServiceRegisterHandler(&route);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

esp_err_t playlist_reload_after_remount(bool same_card)
{
    if (!same_card) playlist_reset_restore_state();
    const esp_err_t err = load_playlist_settings(true);
    if (err == ESP_OK) {
        std::lock_guard lock(config_lock);
        schedule(true);
        app_wake_display();
    }
    return err;
}

void playlist_resume(const char *name, int day)
{
    std::lock_guard lock(config_lock);
    if (name == nullptr || name[0] == '\0' || !component_visible_locked(name)) {
        if (name == nullptr || name[0] == '\0' ||
            (current[0] && lumenfolio::storage::same_name(current, name))) {
            current[0] = '\0';
            cursor[0] = '\0';
            displayed_day = 0;
            midnight_refresh = false;
            deadline = 0;
        }
        return;
    }
    const bool retained = current[0] && lumenfolio::storage::same_name(current, name);
    strlcpy(current, name, sizeof(current));
    if (!retained) {
        midnight_retry = 0;
        failures = 0;
        strlcpy(cursor, name, sizeof(cursor));
        displayed_day = day;
        schedule(true);
    }
}

void playlist_current(char *name, size_t size)
{
    std::lock_guard lock(config_lock);
    if (size == 0) return;
    if (current[0] && component_visible_locked(current)) {
        strlcpy(name, current, size);
    } else {
        name[0] = '\0';
    }
}

bool playlist_replacement(int start, const char *skip, char *name, size_t size)
{
    std::lock_guard lock(config_lock);
    const int capacity = scan_capacity();
    auto *names = allocate_names(capacity);
    if (!names) return false;
    const int count = build_ordered_frames(names, nullptr, capacity, nullptr, nullptr, true);
    bool found = false;
    if (count > 0) {
        const int first = ((start % count) + count) % count;
        for (int i = 0; i < count; ++i) {
            const char *candidate = names[(first + i) % count];
            if (skip != nullptr && lumenfolio::storage::same_name(candidate, skip)) continue;
            if (!rule_for_locked(candidate).enabled) continue;
            strlcpy(name, candidate, size);
            found = true;
            break;
        }
    }
    free(names);
    return found;
}

void playlist_reset_restore_state()
{
    std::lock_guard lock(config_lock);
    midnight_retry = 0;
    failures = 0;
    deadline = 0;
    displayed_day = 0;
    midnight_refresh = false;
    current[0] = '\0';
    cursor[0] = '\0';
}

esp_err_t playlist_prepare_factory_reset(PlaylistFactoryResetPlan &plan)
{
    plan = {};
    auto *original = static_cast<uint8_t *>(
        heap_caps_calloc(kLimit + 1, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (original == nullptr) return ESP_ERR_NO_MEM;
    size_t original_length = 0;
    bool exists = false;
    const esp_err_t snapshot =
        board_sd_snapshot_system("playlist.json", original, kLimit, original_length, exists);
    if (snapshot == ESP_OK && exists) {
        plan.original = original;
        plan.original_length = original_length;
        plan.had_file = true;
        plan.original_exact = true;
    } else if (snapshot == ESP_ERR_INVALID_SIZE && exists) {
        // 解析会拒绝超限文件；允许恢复出厂替换它，但运行期失败时绝不伪造回滚内容。
        plan.had_file = true;
        plan.original_exact = false;
        heap_caps_free(original);
    } else if (snapshot == ESP_OK) {
        plan.original_exact = true;
        heap_caps_free(original);
    } else {
        heap_caps_free(original);
        return snapshot;
    }
    plan.reset_json = lumenfolio::storage::build_playlist_reset_json(
        reinterpret_cast<const char *>(plan.original), plan.original_length, plan.reset_length);
    if (plan.reset_json == nullptr || plan.reset_length == 0 || plan.reset_length > kLimit) {
        const bool out_of_memory = plan.reset_json == nullptr;
        playlist_free_factory_reset_plan(plan);
        return out_of_memory ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_SIZE;
    }
    {
        std::lock_guard lock(config_lock);
        plan.deadline = deadline;
        plan.displayed_day = displayed_day;
        plan.midnight_refresh = midnight_refresh;
        strlcpy(plan.current, current, sizeof(plan.current));
        strlcpy(plan.cursor, cursor, sizeof(plan.cursor));
    }
    return ESP_OK;
}

esp_err_t playlist_apply_factory_reset(const PlaylistFactoryResetPlan &plan)
{
    if (plan.reset_json == nullptr || plan.reset_length == 0 || plan.reset_length > kLimit) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *end = nullptr;
    Json next(cJSON_ParseWithLengthOpts(plan.reset_json, plan.reset_length + 1, &end, true), cJSON_Delete);
    if (!next || end != plan.reset_json + plan.reset_length || !cJSON_IsObject(next.get()) ||
        !valid_rule(next.get(), false) || !cJSON_IsObject(field(next.get(), "photos"))) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    std::lock_guard lock(config_lock);
    const esp_err_t err = board_sd_save_system("playlist.json", plan.reset_json, plan.reset_length);
    if (err != ESP_OK) return err;
    config.swap(next);
    deadline = 0;
    displayed_day = 0;
    midnight_refresh = false;
    current[0] = '\0';
    cursor[0] = '\0';
    app_reschedule_power();
    app_wake_display();
    return ESP_OK;
}

esp_err_t playlist_restore_factory_reset(const PlaylistFactoryResetPlan &plan)
{
    if (!plan.original_exact) return ESP_FAIL;
    static constexpr uint8_t kEmpty = 0;
    const void *original = plan.original != nullptr ? static_cast<const void *>(plan.original)
                                                    : static_cast<const void *>(&kEmpty);
    esp_err_t err = plan.had_file
                        ? board_sd_save_system("playlist.json", original, plan.original_length)
                        : board_sd_remove_system("playlist.json");
    if (err != ESP_OK) return err;

    std::lock_guard lock(config_lock);
    Json restored(nullptr, cJSON_Delete);
    if (plan.had_file && plan.original != nullptr && plan.original_length != 0) {
        restored.reset(cJSON_ParseWithOpts(reinterpret_cast<const char *>(plan.original), nullptr, true));
    }
    if (!valid_rule(restored.get(), false) || !cJSON_IsObject(field(restored.get(), "photos"))) {
        restored.reset(cJSON_Parse(R"({"enabled":false,"minutes":60,"photos":{}})"));
    }
    if (!restored) return ESP_ERR_NO_MEM;
    config.swap(restored);
    deadline = plan.deadline;
    displayed_day = plan.displayed_day;
    midnight_refresh = plan.midnight_refresh;
    strlcpy(current, plan.current, sizeof(current));
    strlcpy(cursor, plan.cursor, sizeof(cursor));
    app_reschedule_power();
    app_wake_display();
    return ESP_OK;
}

void playlist_free_factory_reset_plan(PlaylistFactoryResetPlan &plan)
{
    if (plan.original != nullptr) {
        heap_caps_free(plan.original);
    }
    if (plan.reset_json != nullptr) lumenfolio::storage::free_playlist_reset_json(plan.reset_json);
    plan = {};
}

esp_err_t playlist_rename_frame(const char *old_name, const char *new_name, PlaylistRenameResult &result)
{
    result = {};
    if (old_name == nullptr || new_name == nullptr ||
        !lumenfolio::storage::valid_frame_name(old_name) ||
        !lumenfolio::storage::valid_frame_name(new_name)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (lumenfolio::storage::system_component_name(old_name) ||
        lumenfolio::storage::system_component_name(new_name)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    const bool exact_same = strcmp(old_name, new_name) == 0;

    std::lock_guard lock(config_lock);
    if (board_sd_rename_journal_pending()) return ESP_ERR_NOT_ALLOWED;
    Json next(exact_same ? nullptr : cJSON_Duplicate(config.get(), true), cJSON_Delete);
    if (!exact_same && !next) return ESP_ERR_NO_MEM;

    bool config_changed = false;
    if (!exact_same &&
        !apply_rename_references(next.get(), old_name, new_name, new_name, config_changed)) {
        return ESP_ERR_NO_MEM;
    }

    std::unique_ptr<uint8_t, decltype(&free)> original_bytes(nullptr, free);
    size_t original_length = 0;
    bool had_playlist = false;
    if (config_changed) {
        original_bytes.reset(static_cast<uint8_t *>(
            heap_caps_calloc(kLimit + 1, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
        if (!original_bytes) return ESP_ERR_NO_MEM;
        const esp_err_t snapshot = board_sd_snapshot_system(
            "playlist.json", original_bytes.get(), kLimit, original_length, had_playlist);
        if (snapshot != ESP_OK) return snapshot;
    }

    board_sd_rename_info info = {};
    esp_err_t err = board_sd_rename_prepare(old_name, new_name, info);
    if (err != ESP_OK) return err;

    const bool journal_active = info.changed;
    bool playlist_attempted = false;
    bool display_attempted = false;
    bool display_changed = false;
    auto rollback = [&](esp_err_t cause) -> esp_err_t {
        bool may_rollback = true;
        if (journal_active) {
            const esp_err_t mark_err = board_sd_rename_mark_rollback();
            if (mark_err != ESP_OK) {
                ESP_LOGE("playlist", "无法持久化回滚意图，保留提交日志等待重启恢复：%s",
                         esp_err_to_name(mark_err));
                may_rollback = false;
            }
        }
        bool rollback_ok = may_rollback;
        if (may_rollback && playlist_attempted) {
            const esp_err_t restore_err =
                had_playlist ? board_sd_save_system("playlist.json", original_bytes.get(), original_length)
                             : board_sd_remove_system("playlist.json");
            if (restore_err != ESP_OK) {
                ESP_LOGE("playlist", "回滚 playlist.json 失败：%s", esp_err_to_name(restore_err));
                rollback_ok = false;
            }
        }
        if (may_rollback && display_attempted) {
            bool reverted = false;
            const esp_err_t restore_err = app_rename_frame_reference(new_name, old_name, reverted);
            if (restore_err != ESP_OK) {
                ESP_LOGE("playlist", "回滚显示引用失败：%s", esp_err_to_name(restore_err));
                rollback_ok = false;
            }
        }
        if (may_rollback && journal_active) {
            board_sd_rename_recovery recovery = {};
            const esp_err_t restore_err = board_sd_rename_recover_files(recovery);
            if (restore_err != ESP_OK || recovery.mode != board_sd_rename_mode::rollback) {
                ESP_LOGE("playlist", "回滚文件失败：%s", esp_err_to_name(restore_err));
                rollback_ok = false;
            }
        }
        if (may_rollback && rollback_ok && journal_active) {
            const esp_err_t finish_err = board_sd_rename_finish();
            if (finish_err != ESP_OK) {
                ESP_LOGE("playlist", "回滚完成但清除日志失败：%s", esp_err_to_name(finish_err));
                rollback_ok = false;
            }
        }
        if (!rollback_ok) {
            ESP_LOGE("playlist", "重命名失败且回滚未完整完成，保留日志等待重启恢复：%s",
                     esp_err_to_name(cause));
        }
        return rollback_ok ? cause : ESP_FAIL;
    };

    if (info.changed) {
        err = board_sd_rename_apply(info);
        if (err != ESP_OK) return rollback(err);
    }

    if (config_changed) {
        std::unique_ptr<char, decltype(&cJSON_free)> data(cJSON_PrintUnformatted(next.get()), cJSON_free);
        if (!data || strlen(data.get()) > kLimit) {
            return rollback(ESP_ERR_NO_MEM);
        }
        playlist_attempted = true;
        err = board_sd_save_system("playlist.json", data.get(), strlen(data.get()));
        if (err != ESP_OK) {
            return rollback(err);
        }
        LUMEN_STORAGE_FAULT_POINT("rename.after_playlist");
    }

    display_attempted = true;
    err = app_rename_frame_reference(old_name, new_name, display_changed);
    if (err != ESP_OK) return rollback(err);
    LUMEN_STORAGE_FAULT_POINT("rename.after_display");

    if (config_changed) config.swap(next);
    if (!exact_same && lumenfolio::storage::same_name(current, old_name) &&
        strcmp(current, new_name) != 0) {
        strlcpy(current, new_name, sizeof(current));
        result.playlist_changed = true;
    }
    if (!exact_same && lumenfolio::storage::same_name(cursor, old_name) &&
        strcmp(cursor, new_name) != 0) {
        strlcpy(cursor, new_name, sizeof(cursor));
        result.playlist_changed = true;
    }
    if (config_changed) result.playlist_changed = true;
    result.display_changed = display_changed;
    result.renamed = info.changed;
    if (journal_active) {
        const esp_err_t finish_err = board_sd_rename_finish();
        if (finish_err != ESP_OK) {
            ESP_LOGW("playlist", "重命名已提交但日志清除失败，重启时将继续幂等收尾：%s",
                     esp_err_to_name(finish_err));
        }
    }
    return ESP_OK;
}

int playlist_frame_count()
{
    std::lock_guard lock(config_lock);
    if (!board_sd_mounted()) return 0;
    const int capacity = scan_capacity();
    auto *names = allocate_names(capacity);
    if (!names) return 0;
    const int n = build_ordered_frames(names, nullptr, capacity, nullptr, nullptr, false);
    free(names);
    return n < 0 ? 0 : n;
}

esp_err_t playlist_frame_at(int index, char *path, size_t size)
{
    if (path == nullptr || size < 64) return ESP_ERR_INVALID_ARG;
    std::lock_guard lock(config_lock);
    if (!board_sd_mounted()) return ESP_ERR_INVALID_STATE;
    const int capacity = scan_capacity();
    auto *names = allocate_names(capacity);
    if (!names) return ESP_ERR_NO_MEM;
    const int n = build_ordered_frames(names, nullptr, capacity, nullptr, nullptr, false);
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (index >= 0 && index < n) {
        err = board_sd_resolve_frame_path(names[index], path, size);
    }
    free(names);
    return err;
}

int playlist_frame_index(const char *name)
{
    if (name == nullptr) return -1;
    std::lock_guard lock(config_lock);
    if (!board_sd_mounted()) return -1;
    const int capacity = scan_capacity();
    auto *names = allocate_names(capacity);
    if (!names) return -1;
    const int n = build_ordered_frames(names, nullptr, capacity, nullptr, nullptr, false);
    int found = -1;
    for (int i = 0; i < n; ++i) {
        if (lumenfolio::storage::same_name(names[i], name)) {
            found = i;
            break;
        }
    }
    free(names);
    return found;
}

esp_err_t playlist_browse_frames(board_sd_frame_names &names, int &count)
{
    std::lock_guard lock(config_lock);
    count = 0;
    if (!board_sd_mounted()) return ESP_ERR_INVALID_STATE;
    const int n = build_ordered_frames(names, nullptr, BOARD_SD_MAX_FRAMES, nullptr, nullptr, true, true);
    if (n < 0) return ESP_FAIL;
    count = n;
    return ESP_OK;
}

esp_err_t playlist_browse_page(const char *after, int limit, board_sd_frame_page &page)
{
    page.count = 0;
    page.more = false;
    if (limit < 1 || limit > BOARD_SD_MAX_FRAMES || (*after && !valid_order_name(after))) {
        return ESP_ERR_INVALID_ARG;
    }
    std::lock_guard lock(config_lock);
    if (!board_sd_mounted()) return ESP_ERR_INVALID_STATE;
    // 首次读取重新验头。后续分页复用同一代的 PSRAM 清单，避免逐页重开每个文件。
    static std::unique_ptr<FrameName, decltype(&free)> cached_names(nullptr, free);
    static std::unique_ptr<board_sd_frame_revision, decltype(&free)> cached_revs(nullptr, free);
    static uint32_t version, serial, manufacturer;
    static int count;
    const uint32_t requested = app_gallery_version();
    if (!*after || !cached_names || requested != version || serial != board_sd_serial()) {
        const int capacity = scan_capacity();
        cached_names.reset(allocate_names(capacity));
        cached_revs.reset(static_cast<board_sd_frame_revision *>(
            heap_caps_calloc(capacity, sizeof(board_sd_frame_revision), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
        if (!cached_names || !cached_revs) {
            cached_names.reset();
            cached_revs.reset();
            return ESP_ERR_NO_MEM;
        }
        count = build_ordered_frames(cached_names.get(), cached_revs.get(), capacity,
                                     &manufacturer, &serial, true, true);
        if (count < 0) {
            cached_names.reset();
            cached_revs.reset();
            return ESP_FAIL;
        }
        version = requested;
    }
    page.card_manufacturer = manufacturer;
    page.card_serial = serial;
    const int n = count;
    const auto *names = cached_names.get();
    const auto *revs = cached_revs.get();
    int start = 0;
    if (*after) {
        start = n;
        for (int i = 0; i < n; ++i) {
            if (lumenfolio::storage::same_name(names[i], after)) {
                start = i + 1;
                break;
            }
        }
    }
    for (int i = start; i < n; ++i) {
        if (page.count == limit) {
            page.more = true;
            break;
        }
        strcpy(page.names[page.count], names[i]);
        page.revisions[page.count++] = revs[i];
    }
    if (!page.more) {
        cached_names.reset();
        cached_revs.reset();
    }
    return ESP_OK;
}

bool playlist_frame_visible(const char *name)
{
    if (name == nullptr) return false;
    std::lock_guard lock(config_lock);
    return component_visible_locked(name);
}

bool playlist_frame_manageable(const char *name)
{
    if (name == nullptr) return false;
    std::lock_guard lock(config_lock);
    return component_manageable_locked(name);
}

bool playlist_frame_state(const char *name, FrameState &state)
{
    state = {};
    if (name == nullptr) return false;
    std::lock_guard lock(config_lock);
    if (lumenfolio::storage::same_name(name, kWeatherFile)) {
        PhotoRule rule = {};
        state.exists = board_sd_is_component_frame(kWeatherFile);
        state.has_user_content = state.exists && weather_has_user_data_locked();
        state.registered = explicit_rule_locked(kWeatherFile, rule);
        state.enabled = state.registered && rule.enabled;
        state.carousel = weather_visible_locked();
        return true;
    }
    if (widget_filename_kind(name) != WidgetKind::none ||
        board_sd_is_component_frame(name)) {
        PhotoRule rule = {};
        state.exists = board_sd_is_component_frame(name);
        state.has_user_content = state.exists && widget_has_user_data_locked(name);
        state.registered = explicit_rule_locked(name, rule);
        state.enabled = state.registered && rule.enabled;
        state.carousel = cJSON_IsTrue(field(config.get(), "enabled")) &&
                         state.enabled && state.has_user_content;
        return true;
    }
    board_sd_card_id card = {};
    board_sd_frame_revision revision = {};
    state.exists = board_sd_frame_metadata(name, card, revision);
    state.has_user_content = state.exists;
    state.registered = state.exists;
    const PhotoRule rule = rule_for_locked(name);
    state.enabled = rule.enabled;
    state.carousel = state.exists && cJSON_IsTrue(field(config.get(), "enabled")) && rule.enabled;
    return true;
}

int playlist_registered_widgets(char (*names)[BOARD_SD_FRAME_NAME_BYTES], int max_count)
{
    if (names == nullptr || max_count <= 0) return 0;
    std::lock_guard lock(config_lock);
    const cJSON *photos = field(config.get(), "photos");
    if (!cJSON_IsObject(photos)) return 0;
    int count = 0;
    for (const cJSON *item = photos->child; item != nullptr && count < max_count; item = item->next) {
        if (item->string == nullptr || !cJSON_IsObject(item)) continue;
        const char *name = item->string;
        if (!lumenfolio::storage::same_name(name, kWeatherFile) &&
            widget_filename_kind(name) == WidgetKind::none &&
            !board_sd_is_component_frame(name)) {
            continue;
        }
        strlcpy(names[count], name, BOARD_SD_FRAME_NAME_BYTES);
        ++count;
    }
    return count;
}

bool playlist_widget_readable(const char *name)
{
    if (name == nullptr || lumenfolio::storage::same_name(name, kWeatherFile)) return false;
    std::lock_guard lock(config_lock);
    if (!board_sd_is_component_frame(name)) return false;
    if (!lumenfolio::storage::system_template_name(name)) return true;
    return widget_has_user_data_locked(name);
}

PhotoRule playlist_rule(const char *name)
{
    std::lock_guard lock(config_lock);
    return rule_for_locked(name);
}

int playlist_snapshot(char *shown, char *next, size_t size)
{
    std::lock_guard lock(config_lock);
    strlcpy(shown, current, size);
    next[0] = 0;
    if (!deadline || !board_sd_mounted()) return -1;
    if (!cJSON_IsTrue(field(config.get(), "enabled"))) {
        if (weather_visible_locked()) strlcpy(next, kWeatherFile, size);
    } else {
        int previous = -1;
        for (int i = 0; i < visible_count; ++i) {
            if (lumenfolio::storage::same_name(visible_order.get()[i], cursor)) {
                previous = i;
                break;
            }
        }
        for (int i = 1; i <= visible_count; ++i) {
            const char *id = visible_order.get()[(previous + i) % visible_count];
            PhotoRule rule{};
            if (explicit_rule_locked(id, rule) && !rule.enabled) continue;
            if (!lumenfolio::storage::same_name(id, current) ||
                !lumenfolio::storage::same_name(id, kWeatherFile) || date_changed()) {
                strlcpy(next, id, size);
            }
            break;
        }
    }
    const auto now = esp_rtc_get_time_us();
    return deadline <= now ? 0 : static_cast<int>((deadline - now + kSecond - 1) / kSecond);
}

bool playlist_due()
{
    std::lock_guard lock(config_lock);
    const bool visible_current = current[0] && component_visible_locked(current);
    return (deadline != 0 && esp_rtc_get_time_us() >= deadline) ||
           (visible_current && date_changed());
}

uint32_t playlist_power_wait_ms()
{
    std::lock_guard lock(config_lock);
    constexpr uint64_t period = 300 * kSecond;
    const uint64_t now = esp_rtc_get_time_us();
    if (deadline <= now) return period / 1000;
    // 时间轴以本张上屏完成后的截止时刻为准，临时唤醒、旧版非整五分钟配置都不改变终点。
    const uint64_t remaining = deadline - now;
    const uint64_t offset = (remaining - 1) % period + 1;
    return (offset + 999) / 1000;
}

uint32_t playlist_sleep_seconds()
{
    std::lock_guard lock(config_lock);
    const auto now = esp_rtc_get_time_us();
    uint32_t check = lumenfolio::board_sleep::kTimerWakeSeconds;
    const bool visible_current = current[0] && component_visible_locked(current);
    if (visible_current && date_changed()) return 1;
    if (visible_current && widget_dynamic(current) && widget_day()) {
        const uint32_t midnight = 86400 - (time(nullptr) + 28800) % 86400;
        check = std::min(check, midnight);
        if (midnight_retry > now) {
            check = std::min<uint64_t>(check, (midnight_retry - now + kSecond - 1) / kSecond);
        }
    }
    if (!deadline) return check;
    if (now >= deadline) return 1;
    return std::min<uint32_t>(check, (deadline - now + kSecond - 1) / kSecond);
}

bool playlist_next(char *name, size_t size)
{
    std::lock_guard lock(config_lock);
    if (name == nullptr || size == 0) return false;
    const bool visible_current = current[0] && component_visible_locked(current);
    if (!deadline || esp_rtc_get_time_us() < deadline) {
        if (!visible_current || !date_changed()) return false;
        midnight_refresh = true;
        strlcpy(name, current, size);
        return true;
    }
    const bool photos_on = cJSON_IsTrue(field(config.get(), "enabled"));
    if (!photos_on) {
        if (weather_visible_locked()) {
            strlcpy(name, kWeatherFile, size);
            return true;
        }
        schedule(true);
        return false;
    }

    const int capacity = scan_capacity();
    auto *names = allocate_names(capacity);
    if (!names) {
        schedule(true);
        return false;
    }
    const int total = build_ordered_frames(names, nullptr, capacity, nullptr, nullptr, false);
    if (total <= 0) {
        free(names);
        schedule(true);
        return false;
    }
    int previous = -1;
    if (cursor[0]) {
        for (int i = 0; i < total; ++i) {
            if (lumenfolio::storage::same_name(names[i], cursor)) {
                previous = i;
                break;
            }
        }
    }
    for (int i = 1; i <= total; ++i) {
        const int index = (previous + i) % total;
        const char *id = names[index];
        if (!component_visible_locked(id) || !rule_for_locked(id).enabled) continue;
        const bool is_weather = lumenfolio::storage::same_name(id, kWeatherFile);
        if (!is_weather && lumenfolio::storage::same_name(current, id) && !date_changed()) {
            // 仅剩当前一张可播时，下一轮仍要重新尝试之前跳过的项目。
            strlcpy(cursor, current, sizeof(cursor));
            break;
        }
        // 尝试位置与实际屏幕分开保存，坏帧和离线天气不会一直挡住后续项目。
        strlcpy(cursor, id, sizeof(cursor));
        strlcpy(name, id, size);
        free(names);
        return true;
    }
    free(names);
    schedule(true);
    return false;
}

void playlist_shown(const char *name, bool success)
{
    std::lock_guard lock(config_lock);
    if (success) {
        failures = 0;
        midnight_retry = 0;
    }
    if (midnight_refresh) {
        midnight_refresh = false;
        if (success) displayed_day = widget_day();
        else midnight_retry = esp_rtc_get_time_us() + 300 * kSecond;
        return;
    }
    if (success) {
        displayed_day = widget_day();
        if (name != nullptr && component_visible_locked(name)) {
            strlcpy(current, name, sizeof(current));
            strlcpy(cursor, name, sizeof(cursor));
        }
    }
    schedule(success, name && lumenfolio::storage::same_name(name, kWeatherFile));
}

esp_err_t playlist_register_widget(const char *name)
{
    if (widget_filename_kind(name) == WidgetKind::none) return ESP_ERR_INVALID_ARG;
    std::lock_guard lock(config_lock);
    if (!board_sd_mounted()) return ESP_ERR_INVALID_STATE;
    auto *tail = static_cast<uint8_t *>(heap_caps_malloc(kWidgetLimit + 1, MALLOC_CAP_SPIRAM));
    if (tail == nullptr) return ESP_ERR_NO_MEM;
    const size_t size = board_sd_widget(name, tail);
    WidgetPayloadInfo info;
    const bool valid = size != 0 && widget_payload_inspect(tail, size, &info);
    free(tail);
    if (!valid) return ESP_ERR_NOT_FOUND;
    if (!info.user_data) return ESP_OK;
    if (find_key_ci(field(config.get(), "photos"), name) != nullptr) return ESP_OK;

    Json next(cJSON_Duplicate(config.get(), true), cJSON_Delete);
    if (!next) return ESP_ERR_NO_MEM;
    cJSON *photos = field(next.get(), "photos");
    if (!cJSON_IsObject(photos)) photos = cJSON_AddObjectToObject(next.get(), "photos");
    if (photos == nullptr || !set_photo_rule(photos, name, true, 0)) return ESP_ERR_NO_MEM;
    std::unique_ptr<char, decltype(&cJSON_free)> data(cJSON_PrintUnformatted(next.get()), cJSON_free);
    if (!data || strlen(data.get()) > kLimit) return ESP_ERR_NO_MEM;
    if (board_sd_save_system("playlist.json", data.get(), strlen(data.get())) != ESP_OK) return ESP_FAIL;
    config.swap(next);
    visible_order.reset();
    visible_count = 0;
    app_wake_display();
    return ESP_OK;
}

esp_err_t playlist_remove_widget(const char *name)
{
    if (name == nullptr) return ESP_ERR_INVALID_ARG;
    std::lock_guard lock(config_lock);
    if (!board_sd_mounted()) return ESP_ERR_INVALID_STATE;
    if (board_sd_rename_journal_pending()) return ESP_ERR_NOT_ALLOWED;
    const bool exists = board_sd_is_component_frame(name);
    if (exists && (lumenfolio::storage::system_template_name(name) ||
                   lumenfolio::storage::same_name(name, kWeatherFile))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!exists && widget_filename_kind(name) == WidgetKind::none &&
        !lumenfolio::storage::system_template_name(name) &&
        !lumenfolio::storage::same_name(name, kWeatherFile)) {
        return ESP_ERR_INVALID_ARG;
    }

    auto *original = static_cast<uint8_t *>(
        heap_caps_malloc(kLimit + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!original) return ESP_ERR_NO_MEM;
    size_t original_length = 0;
    bool had_original = false;
    esp_err_t err = board_sd_snapshot_system("playlist.json", original, kLimit + 1,
                                             original_length, had_original);
    if (err != ESP_OK) {
        heap_caps_free(original);
        return err;
    }

    Json next(cJSON_Duplicate(config.get(), true), cJSON_Delete);
    if (!next) {
        heap_caps_free(original);
        return ESP_ERR_NO_MEM;
    }
    bool changed = false;
    remove_frame_references(next.get(), name, changed);
    if (changed) {
        std::unique_ptr<char, decltype(&cJSON_free)> data(cJSON_PrintUnformatted(next.get()), cJSON_free);
        if (!data || strlen(data.get()) > kLimit) {
            heap_caps_free(original);
            return ESP_ERR_NO_MEM;
        }
        err = board_sd_save_system("playlist.json", data.get(), strlen(data.get()));
        if (err != ESP_OK) {
            heap_caps_free(original);
            return err;
        }
    }

    err = board_sd_delete_widget_frame(name);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        if (changed) {
            if (had_original) {
                (void)board_sd_save_system("playlist.json", original, original_length);
            } else {
                (void)board_sd_remove_system("playlist.json");
            }
        }
        heap_caps_free(original);
        return err;
    }
    heap_caps_free(original);
    if (changed) config.swap(next);
    if (lumenfolio::storage::same_name(current, name)) current[0] = '\0';
    if (lumenfolio::storage::same_name(cursor, name)) cursor[0] = '\0';
    visible_order.reset();
    visible_count = 0;
    bool display_changed = false;
#ifdef LUMEN_STORAGE_HOST_TEST
    const esp_err_t display_err =
        lumenfolio::storage::clear_power_frame_reference(name, display_changed);
#else
    const esp_err_t display_err = app_clear_frame_reference(name, display_changed);
#endif
    if (display_err != ESP_OK) {
        ESP_LOGW("playlist", "组件已移除，但显示恢复引用清理失败：%s", esp_err_to_name(display_err));
    }
    app_gallery_changed();
    app_wake_display();
    if (!changed && !exists) return ESP_ERR_NOT_FOUND;
    return ESP_OK;
}
