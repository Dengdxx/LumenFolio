#include "playlist.h"
#include "widget.h"
#include <ctime>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <strings.h>

#include "app.h"
#include "board_sd.h"
#include "board_sleep.h"
#include "cJSON.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "epd_frame.h"
#include "transfer_light.h"
#include "esp_log.h"
#include "esp_rtc_time.h"
#include "ota_service.h"
#include "storage_name.h"
#include "storage_reset_policy.h"

namespace {
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
constexpr size_t kLimit = 32768;
constexpr size_t kMaxPostBytes = 16384;
constexpr int kMaxOrderedFrames = 128;
constexpr uint64_t kSecond = 1000000ULL;
std::mutex config_lock;
Json config(nullptr, cJSON_Delete);
// 仅由显示任务和配置接口在锁内更新。RTC 计数不随 SNTP 校时跳变。
RTC_DATA_ATTR uint64_t deadline;
RTC_DATA_ATTR int displayed_day;
bool midnight_refresh;

RTC_DATA_ATTR char current[BOARD_SD_FRAME_NAME_BYTES];
RTC_DATA_ATTR char cursor[BOARD_SD_FRAME_NAME_BYTES];

/** @brief 当前组件跨日才触发补刷，轮播到期时优先下一张。 */
bool date_changed()
{
    if (!widget_dynamic(current)) return false;
    const int today = widget_day();
    return today && today != displayed_day;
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

bool valid_weather(const cJSON *value)
{
    auto *h = field(value, "hours");
    auto *lat = field(value, "latitude");
    auto *lon = field(value, "longitude");
    return valid_rule(value, true) && cJSON_IsNumber(h) &&
           (h->valuedouble == 6 || h->valuedouble == 12 || h->valuedouble == 24) &&
           cJSON_IsNumber(lat) && lat->valuedouble >= -90 && lat->valuedouble <= 90 &&
           cJSON_IsNumber(lon) && lon->valuedouble >= -180 && lon->valuedouble <= 180;
}

WeatherOptions weather_options()
{
    auto *w = field(config.get(), "weather");
    if (!valid_weather(w)) return {};
    return {bool(cJSON_IsTrue(field(w, "enabled"))), field(w, "minutes")->valueint,
            field(w, "hours")->valueint, field(w, "latitude")->valuedouble, field(w, "longitude")->valuedouble};
}

PhotoRule rule_for(const char *name)
{
    auto *rule = cJSON_GetObjectItem(field(config.get(), "photos"), name);
    if (!valid_rule(rule, true)) {
        if (strcasecmp(name, kWeatherFile) == 0) {
            const auto w = weather_options();
            return {w.enabled, w.minutes};
        }
        return {true, 0};
    }
    return {bool(cJSON_IsTrue(field(rule, "enabled"))), field(rule, "minutes")->valueint};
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
                         int max_count, uint32_t *mfg, uint32_t *serial, bool validate_header)
{
    if (!out_names || max_count <= 0) return -1;
    const int cap = std::min(max_count, kMaxOrderedFrames);
    auto *scanned = static_cast<char (*)[BOARD_SD_FRAME_NAME_BYTES]>(
        heap_caps_malloc(sizeof(char[BOARD_SD_FRAME_NAME_BYTES]) * cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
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

    int out_count = 0;
    const cJSON *order = field(config.get(), "order");
    if (cJSON_IsArray(order)) {
        const cJSON *item = nullptr;
        cJSON_ArrayForEach(item, order) {
            if (!cJSON_IsString(item) || !item->valuestring[0]) continue;
            for (int i = 0; i < n; ++i) {
                if (used[i]) continue;
                if (strcasecmp(scanned[i], item->valuestring) == 0) {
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

    free(scanned);
    free(scanned_revs);
    free(used);
    return out_count;
}

void schedule(bool success)
{
    deadline = 0;
    const bool photos = cJSON_IsTrue(field(config.get(), "enabled"));
    const auto weather = weather_options();
    if (!photos && !weather.enabled) {
        app_reschedule_power();
        return;
    }
    const int global_minutes = field(config.get(), "minutes")->valueint;
    const int minutes = rule_for(current).minutes;
    int duration = minutes ? minutes : global_minutes;
    if (weather.enabled && (!photos || !strcasecmp(current, kWeatherFile) || !strcmp(current, kWeatherId))) {
        duration = weather.minutes ? weather.minutes : global_minutes;
    }
    deadline = esp_rtc_get_time_us() + kSecond * (success ? duration * 60 : 60);
    app_reschedule_power();
}

bool set_photo_rule(cJSON *photos_obj, const char *name, bool enabled, int minutes)
{
    cJSON_DeleteItemFromObjectCaseSensitive(photos_obj, name);
    cJSON *entry = cJSON_AddObjectToObject(photos_obj, name);
    return entry && cJSON_AddBoolToObject(entry, "enabled", enabled) &&
           cJSON_AddNumberToObject(entry, "minutes", minutes);
}

bool sync_weather_object(cJSON *root, const WeatherOptions &w)
{
    cJSON_DeleteItemFromObject(root, "weather");
    cJSON *target = cJSON_AddObjectToObject(root, "weather");
    if (!target) return false;
    return cJSON_AddNumberToObject(target, "latitude", w.latitude) &&
           cJSON_AddNumberToObject(target, "longitude", w.longitude) &&
           cJSON_AddNumberToObject(target, "hours", w.hours) &&
           cJSON_AddBoolToObject(target, "enabled", w.enabled) &&
           cJSON_AddNumberToObject(target, "minutes", w.minutes);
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
    const bool is_weather_file = cJSON_IsString(id) && !strcasecmp(id->valuestring, kWeatherFile);
    if (is_weather_id && !valid_weather(body)) return ESP_ERR_INVALID_ARG;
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
                if (cJSON_IsString(existing) && strcasecmp(existing->valuestring, item->valuestring) == 0) {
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

    if (!order || has_rule) {
        if (is_weather_id) {
            const WeatherOptions w{
                bool(cJSON_IsTrue(field(body, "enabled"))),
                field(body, "minutes")->valueint,
                field(body, "hours")->valueint,
                field(body, "latitude")->valuedouble,
                field(body, "longitude")->valuedouble,
            };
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
                WeatherOptions w = weather_options();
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
    if (board_sd_save_system("playlist.json", data.get(), strlen(data.get())) != ESP_OK) return ESP_FAIL;
    config.swap(next);
    if (!order && (!id || is_weather_id || is_weather_file || !strcasecmp(id->valuestring, current))) schedule(true);
    app_wake_display();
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
    char reply[768];
    esp_err_t result = ESP_OK;
    {
        std::lock_guard lock(config_lock);
        if (input) {
            result = save_rule(input.get());
            if (result == ESP_OK && field(input.get(), "id") &&
                strcmp(field(input.get(), "id")->valuestring, kWeatherId) == 0) {
                weather_ensure_file(weather_options());
            }
        }
        const auto w = weather_options();
        snprintf(reply, sizeof(reply),
                 "{\"enabled\":%s,\"minutes\":%d,\"weather\":{\"enabled\":%s,\"minutes\":%d,\"hours\":%d,"
                 "\"latitude\":%.2f,\"longitude\":%.2f,\"configured\":%s,\"busy\":%s,\"status\":\"%s\"}}",
                 cJSON_IsTrue(field(config.get(), "enabled")) ? "true" : "false", field(config.get(), "minutes")->valueint,
                 w.enabled ? "true" : "false", w.minutes, w.hours, w.latitude, w.longitude,
                 weather_configured() ? "true" : "false", weather_busy() ? "true" : "false", weather_status());
    }
    if (result == ESP_ERR_INVALID_ARG) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "照片、排序或轮播时长无效");
    if (result != ESP_OK) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "无法保存轮播，请检查 SD 卡空间");
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, reply);
}

/** @brief POST 投递刷新 weather.bin，GET 返回根目录最新的天气 EPD1 快照。 */
esp_err_t handle_weather(httpd_req_t *request)
{
    const Activity activity;
    if (app_storage_maintenance_active()) {
        httpd_resp_set_status(request, "409 Conflict");
        return httpd_resp_sendstr(request, "相框正在维护存储，请稍后重试\n");
    }
    if (request->method == HTTP_POST) {
        if (request->content_len || !weather_configured() || !board_sd_mounted()) {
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
}  // namespace

WeatherOptions playlist_weather()
{
    std::lock_guard lock(config_lock);
    return weather_options();
}

esp_err_t playlist_init(bool load_saved)
{
    std::unique_ptr<char, decltype(&free)> data(static_cast<char *>(heap_caps_calloc(kLimit + 1, 1, MALLOC_CAP_SPIRAM)), free);
    if (load_saved && data && board_sd_read_system("playlist.json", data.get(), kLimit)) {
        config.reset(cJSON_ParseWithOpts(data.get(), nullptr, true));
    }
    if (!load_saved || !valid_rule(config.get(), false) || !cJSON_IsObject(field(config.get(), "photos"))) {
        config.reset(cJSON_Parse(R"({"enabled":false,"minutes":60,"photos":{}})"));
        deadline = 0;
        displayed_day = 0;
        midnight_refresh = false;
        current[0] = '\0';
        cursor[0] = '\0';
    }
    if (!config) return ESP_ERR_NO_MEM;
    if (load_saved) weather_ensure_file(weather_options());
    if (!deadline || (!weather_options().enabled && !cJSON_IsTrue(field(config.get(), "enabled")))) schedule(true);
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

void playlist_resume(const char *name, int day)
{
    std::lock_guard lock(config_lock);
    const bool retained = current[0] && !strcasecmp(current, name);
    strlcpy(current, name, sizeof(current));
    strlcpy(cursor, name, sizeof(cursor));
    if (!retained) {
        displayed_day = day;
        schedule(true);
    }
}

void playlist_current(char *name, size_t size)
{
    std::lock_guard lock(config_lock);
    strlcpy(name, current, size);
}

bool playlist_replacement(int start, const char *skip, char *name, size_t size)
{
    std::lock_guard lock(config_lock);
    auto *names = static_cast<char (*)[BOARD_SD_FRAME_NAME_BYTES]>(
        heap_caps_malloc(sizeof(char[BOARD_SD_FRAME_NAME_BYTES]) * kMaxOrderedFrames, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!names) return false;
    const int count = build_ordered_frames(names, nullptr, kMaxOrderedFrames, nullptr, nullptr, true);
    bool found = false;
    for (int i = 0; i < count; ++i) {
        const char *candidate = names[(start + i) % count];
        if (!strcasecmp(candidate, skip) || !rule_for(candidate).enabled) continue;
        strlcpy(name, candidate, size);
        found = true;
        break;
    }
    free(names);
    return found;
}

void playlist_reset_restore_state()
{
    std::lock_guard lock(config_lock);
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
    Json next(exact_same ? nullptr : cJSON_Duplicate(config.get(), true), cJSON_Delete);
    if (!exact_same && !next) return ESP_ERR_NO_MEM;

    auto find_object_ci = [](const cJSON *object, const char *name) -> cJSON * {
        if (!cJSON_IsObject(object)) return nullptr;
        for (cJSON *item = object->child; item != nullptr; item = item->next) {
            if (item->string != nullptr && lumenfolio::storage::same_name(item->string, name)) return item;
        }
        return nullptr;
    };

    bool config_changed = false;
    if (!exact_same) {
        cJSON *order = field(next.get(), "order");
        if (cJSON_IsArray(order)) {
            bool seen = false;
            for (cJSON *item = order->child; item != nullptr;) {
                cJSON *following = item->next;
                if (cJSON_IsString(item) &&
                    (lumenfolio::storage::same_name(item->valuestring, old_name) ||
                     lumenfolio::storage::same_name(item->valuestring, new_name))) {
                    if (!seen) {
                        if (strcmp(item->valuestring, new_name) != 0) {
                            cJSON *replacement = cJSON_CreateString(new_name);
                            if (replacement == nullptr) return ESP_ERR_NO_MEM;
                            if (!cJSON_ReplaceItemViaPointer(order, item, replacement)) {
                                cJSON_Delete(replacement);
                                return ESP_ERR_NO_MEM;
                            }
                            config_changed = true;
                        }
                        seen = true;
                    } else {
                        cJSON_DetachItemViaPointer(order, item);
                        cJSON_Delete(item);
                        config_changed = true;
                    }
                }
                item = following;
            }
        }

        cJSON *photos = field(next.get(), "photos");
        if (cJSON_IsObject(photos)) {
            cJSON *old_rule = find_object_ci(photos, old_name);
            cJSON *source_rule = old_rule != nullptr ? old_rule : find_object_ci(photos, new_name);
            if (source_rule != nullptr) {
                cJSON *rule = cJSON_Duplicate(source_rule, true);
                if (rule == nullptr) return ESP_ERR_NO_MEM;
                const bool exact_target = cJSON_GetObjectItemCaseSensitive(photos, new_name) != nullptr;
                if (old_rule != nullptr || !exact_target) {
                    for (;;) {
                        cJSON *match = find_object_ci(photos, old_name);
                        if (match == nullptr) match = find_object_ci(photos, new_name);
                        if (match == nullptr) break;
                        char key[BOARD_SD_FRAME_NAME_BYTES] = {};
                        strlcpy(key, match->string, sizeof(key));
                        cJSON_DeleteItemFromObjectCaseSensitive(photos, key);
                    }
                    if (!cJSON_AddItemToObject(photos, new_name, rule)) {
                        cJSON_Delete(rule);
                        return ESP_ERR_NO_MEM;
                    }
                    config_changed = true;
                } else {
                    cJSON_Delete(rule);
                }
            }
        }
    }

    std::unique_ptr<uint8_t, decltype(&free)> original_bytes(nullptr, free);
    size_t original_length = 0;
    if (config_changed) {
        original_bytes.reset(static_cast<uint8_t *>(
            heap_caps_malloc(kLimit + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
        if (!original_bytes) return ESP_ERR_NO_MEM;
        original_length = board_sd_read_system("playlist.json", original_bytes.get(), kLimit);
        if (original_length == 0) return ESP_FAIL;
    }

    bool renamed = false;
    char original_name[BOARD_SD_FRAME_NAME_BYTES] = {};
    esp_err_t err = board_sd_rename_frame(old_name, new_name, renamed,
                                          original_name, sizeof(original_name));
    if (err != ESP_OK) return err;
    result.renamed = renamed;

    auto rollback_file = [&]() {
        if (!renamed) return;
        bool reverted = false;
        const char *restore_name = original_name[0] ? original_name : old_name;
        const esp_err_t rollback_err = board_sd_rename_frame(new_name, restore_name, reverted);
        if (rollback_err != ESP_OK || !reverted) {
            ESP_LOGE("playlist", "重命名回滚失败：%s -> %s（%s）", new_name, restore_name,
                     esp_err_to_name(rollback_err));
        }
    };

    if (config_changed) {
        std::unique_ptr<char, decltype(&cJSON_free)> data(cJSON_PrintUnformatted(next.get()), cJSON_free);
        if (!data || strlen(data.get()) > kLimit) {
            rollback_file();
            return ESP_ERR_NO_MEM;
        }
        err = board_sd_save_system("playlist.json", data.get(), strlen(data.get()));
        if (err != ESP_OK) {
            rollback_file();
            return err;
        }
    }

    bool display_changed = false;
    err = app_rename_frame_reference(old_name, new_name, display_changed);
    if (err != ESP_OK) {
        bool playlist_restored = true;
        if (config_changed) {
            const esp_err_t restore_err =
                board_sd_save_system("playlist.json", original_bytes.get(), original_length);
            playlist_restored = restore_err == ESP_OK;
            if (restore_err != ESP_OK) {
                ESP_LOGE("playlist", "恢复 playlist.json 失败，保留新文件名以匹配已提交设置：%s",
                         esp_err_to_name(restore_err));
            }
        }
        if (playlist_restored) rollback_file();
        else {
            if (config_changed) config.swap(next);
            if (!exact_same && lumenfolio::storage::same_name(current, old_name)) {
                strlcpy(current, new_name, sizeof(current));
            }
            if (!exact_same && lumenfolio::storage::same_name(cursor, old_name)) {
                strlcpy(cursor, new_name, sizeof(cursor));
            }
        }
        return err;
    }

    if (config_changed) config.swap(next);
    if (!exact_same && lumenfolio::storage::same_name(current, old_name)) {
        strlcpy(current, new_name, sizeof(current));
        result.playlist_changed = true;
    }
    if (!exact_same && lumenfolio::storage::same_name(cursor, old_name)) {
        strlcpy(cursor, new_name, sizeof(cursor));
        result.playlist_changed = true;
    }
    if (config_changed) result.playlist_changed = true;
    result.display_changed = display_changed;
    return ESP_OK;
}

int playlist_frame_count()
{
    std::lock_guard lock(config_lock);
    if (!board_sd_mounted()) return 0;
    auto *names = static_cast<char (*)[BOARD_SD_FRAME_NAME_BYTES]>(
        heap_caps_malloc(sizeof(char[BOARD_SD_FRAME_NAME_BYTES]) * kMaxOrderedFrames, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!names) return board_sd_frame_count();
    const int n = build_ordered_frames(names, nullptr, kMaxOrderedFrames, nullptr, nullptr, false);
    free(names);
    return n < 0 ? 0 : n;
}

esp_err_t playlist_frame_at(int index, char *path, size_t size)
{
    if (path == nullptr || size < 64) return ESP_ERR_INVALID_ARG;
    std::lock_guard lock(config_lock);
    if (!board_sd_mounted()) return ESP_ERR_INVALID_STATE;
    auto *names = static_cast<char (*)[BOARD_SD_FRAME_NAME_BYTES]>(
        heap_caps_malloc(sizeof(char[BOARD_SD_FRAME_NAME_BYTES]) * kMaxOrderedFrames, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!names) return board_sd_frame_at(index, path, size);
    const int n = build_ordered_frames(names, nullptr, kMaxOrderedFrames, nullptr, nullptr, false);
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (index >= 0 && index < n) {
        const int written = snprintf(path, size, "%s/%s", BOARD_SD_MOUNT_POINT, names[index]);
        err = (written < 0 || static_cast<size_t>(written) >= size) ? ESP_ERR_INVALID_SIZE : ESP_OK;
    }
    free(names);
    return err;
}

int playlist_frame_index(const char *name)
{
    if (name == nullptr) return -1;
    std::lock_guard lock(config_lock);
    if (!board_sd_mounted()) return -1;
    auto *names = static_cast<char (*)[BOARD_SD_FRAME_NAME_BYTES]>(
        heap_caps_malloc(sizeof(char[BOARD_SD_FRAME_NAME_BYTES]) * kMaxOrderedFrames, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!names) return board_sd_frame_index(name);
    const int n = build_ordered_frames(names, nullptr, kMaxOrderedFrames, nullptr, nullptr, false);
    int found = -1;
    for (int i = 0; i < n; ++i) {
        if (strcasecmp(names[i], name) == 0) {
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
    const int n = build_ordered_frames(names, nullptr, BOARD_SD_MAX_FRAMES, nullptr, nullptr, true);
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
    auto *names = static_cast<char (*)[BOARD_SD_FRAME_NAME_BYTES]>(
        heap_caps_malloc(sizeof(char[BOARD_SD_FRAME_NAME_BYTES]) * kMaxOrderedFrames, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    auto *revs = static_cast<board_sd_frame_revision *>(
        heap_caps_malloc(sizeof(board_sd_frame_revision) * kMaxOrderedFrames, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!names || !revs) {
        free(names);
        free(revs);
        return ESP_ERR_NO_MEM;
    }
    const int n = build_ordered_frames(names, revs, kMaxOrderedFrames,
                                       &page.card_manufacturer, &page.card_serial, true);
    if (n < 0) {
        free(names);
        free(revs);
        return ESP_FAIL;
    }
    int start = 0;
    if (*after) {
        start = n;
        for (int i = 0; i < n; ++i) {
            if (strcasecmp(names[i], after) == 0) {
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
    free(names);
    free(revs);
    return ESP_OK;
}

PhotoRule playlist_rule(const char *name)
{
    std::lock_guard lock(config_lock);
    return rule_for(name);
}

bool playlist_due()
{
    std::lock_guard lock(config_lock);
    return (deadline != 0 && esp_rtc_get_time_us() >= deadline) || date_changed();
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
    if (date_changed()) return 1;
    if (widget_dynamic(current) && widget_day()) {
        const uint32_t midnight = 86400 - (time(nullptr) + 28800) % 86400;
        check = std::min(check, midnight);
    }
    if (!deadline) return check;
    if (now >= deadline) return 1;
    return std::min<uint32_t>(check, (deadline - now + kSecond - 1) / kSecond);
}

bool playlist_next(char *name, size_t size)
{
    std::lock_guard lock(config_lock);
    if (!deadline || esp_rtc_get_time_us() < deadline) {
        if (!date_changed()) return false;
        midnight_refresh = true;
        strlcpy(name, current, size);
        return true;
    }
    const bool photos_on = cJSON_IsTrue(field(config.get(), "enabled"));
    const bool weather_on = weather_options().enabled;
    if (!photos_on) {
        if (weather_on && weather_configured()) {
            strlcpy(name, kWeatherFile, size);
            return true;
        }
        schedule(true);
        return false;
    }

    auto *names = static_cast<char (*)[BOARD_SD_FRAME_NAME_BYTES]>(
        heap_caps_malloc(sizeof(char[BOARD_SD_FRAME_NAME_BYTES]) * kMaxOrderedFrames, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!names) {
        schedule(true);
        return false;
    }
    const int total = build_ordered_frames(names, nullptr, kMaxOrderedFrames, nullptr, nullptr, false);
    if (total <= 0) {
        free(names);
        schedule(true);
        return false;
    }
    int previous = -1;
    if (cursor[0]) {
        for (int i = 0; i < total; ++i) {
            if (strcasecmp(names[i], cursor) == 0) {
                previous = i;
                break;
            }
        }
    }
    for (int i = 1; i <= total; ++i) {
        const int index = (previous + i) % total;
        const char *id = names[index];
        if (!rule_for(id).enabled) continue;
        const bool is_weather = strcasecmp(id, kWeatherFile) == 0;
        if (!is_weather && !strcasecmp(current, id) && !date_changed()) break;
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
    if (midnight_refresh) {
        midnight_refresh = false;
        displayed_day = widget_day();
        if (!success) schedule(false);
        return;
    }
    if (success) {
        displayed_day = widget_day();
        strlcpy(current, name, sizeof(current));
        strlcpy(cursor, name, sizeof(cursor));
    }
    schedule(success);
}
