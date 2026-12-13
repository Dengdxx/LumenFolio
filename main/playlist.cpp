#include "playlist.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>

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

namespace {
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
constexpr size_t kLimit = 32768;
constexpr uint64_t kSecond = 1000000ULL;
std::mutex config_lock;
Json config(nullptr, cJSON_Delete);
// 仅由显示任务和配置接口在锁内更新。RTC 计数不随 SNTP 校时跳变。
RTC_DATA_ATTR uint64_t deadline;
RTC_DATA_ATTR char current[BOARD_SD_FRAME_NAME_BYTES];
RTC_DATA_ATTR char cursor[BOARD_SD_FRAME_NAME_BYTES];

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

PhotoRule rule_for(const char *name)
{
    auto *rule = cJSON_GetObjectItem(field(config.get(), "photos"), name);
    if (!valid_rule(rule, true)) return {true, 0};
    return {bool(cJSON_IsTrue(field(rule, "enabled"))), field(rule, "minutes")->valueint};
}

bool valid_weather(const cJSON *value)
{
    auto *h = field(value, "hours");
    auto *lat = field(value, "latitude");
    auto *lon = field(value, "longitude");
    return valid_rule(value, false) && cJSON_IsNumber(h) &&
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

void schedule(bool success)
{
    deadline = 0;
    const bool photos = cJSON_IsTrue(field(config.get(), "enabled"));
    const auto weather = weather_options();
    if (!photos && !weather.enabled) return;
    const int minutes = rule_for(current).minutes;
    int duration = minutes ? minutes : field(config.get(), "minutes")->valueint;
    if (weather.enabled && (!photos || !strcmp(current, kWeatherId))) duration = weather.minutes;
    deadline = esp_rtc_get_time_us() + kSecond * (success ? duration * 60 : 60);
}

/** @brief 校验输入后只拷贝支持的字段。落盘成功才切换内存快照。 */
esp_err_t save_rule(cJSON *body)
{
    auto *id = field(body, "id");
    if (!valid_rule(body, id != nullptr)) return ESP_ERR_INVALID_ARG;
    const bool weather = cJSON_IsString(id) && !strcmp(id->valuestring, kWeatherId);
    if (weather && !valid_weather(body)) return ESP_ERR_INVALID_ARG;
    if (id && !weather && (!cJSON_IsString(id) || strlen(id->valuestring) >= sizeof(current) ||
               board_sd_frame_index(id->valuestring) < 0)) return ESP_ERR_INVALID_ARG;
    Json next(cJSON_Duplicate(config.get(), true), cJSON_Delete);
    if (!next) return ESP_ERR_NO_MEM;
    cJSON *target = next.get();
    if (weather) {
        cJSON_DeleteItemFromObject(target, "weather");
        target = cJSON_AddObjectToObject(target, "weather");
        if (!target) return ESP_ERR_NO_MEM;
        for (const auto *key : {"latitude", "longitude", "hours"}) {
            if (!cJSON_AddNumberToObject(target, key, field(body, key)->valuedouble)) return ESP_ERR_NO_MEM;
        }
    } else if (id) {
        auto *photos = field(target, "photos");
        cJSON_DeleteItemFromObject(photos, id->valuestring);
        target = cJSON_AddObjectToObject(photos, id->valuestring);
        if (!target) return ESP_ERR_NO_MEM;
    }
    cJSON_DeleteItemFromObject(target, "enabled");
    cJSON_DeleteItemFromObject(target, "minutes");
    if (!cJSON_AddBoolToObject(target, "enabled", cJSON_IsTrue(field(body, "enabled"))) ||
        !cJSON_AddNumberToObject(target, "minutes", field(body, "minutes")->valueint)) return ESP_ERR_NO_MEM;
    std::unique_ptr<char, decltype(&cJSON_free)> data(cJSON_PrintUnformatted(next.get()), cJSON_free);
    if (!data || strlen(data.get()) > kLimit) return ESP_ERR_NO_MEM;
    if (board_sd_save_system("playlist.json", data.get(), strlen(data.get())) != ESP_OK) return ESP_FAIL;
    config.swap(next);
    if (!id || weather || !strcasecmp(id->valuestring, current)) schedule(true);
    return ESP_OK;
}

struct Activity {
    Activity() { app_frame_transfer_begin(); }
    ~Activity() { app_frame_transfer_end(); }
};

esp_err_t handle_playlist(httpd_req_t *request)
{
    const Activity activity;
    if (!board_sd_mounted()) {
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "请先装入 SD 卡");
    }
    Json input(nullptr, cJSON_Delete);
    if (request->method == HTTP_POST) {
        char data[512] = {};
        if (!request->content_len || request->content_len >= sizeof(data))
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "轮播参数长度错误");
        size_t used = 0;
        while (used < request->content_len) {
            int n = httpd_req_recv(request, data + used, request->content_len - used);
            if (n <= 0) return ESP_FAIL;
            used += n;
        }
        input.reset(cJSON_ParseWithOpts(data, nullptr, true));
        if (!input) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "无效 JSON");
    }
    char reply[512];
    esp_err_t result = ESP_OK;
    {
        std::lock_guard lock(config_lock);
        if (input) result = save_rule(input.get());
        const auto w = weather_options();
        snprintf(reply, sizeof(reply),
                 "{\"enabled\":%s,\"minutes\":%d,\"weather\":{\"enabled\":%s,\"minutes\":%d,\"hours\":%d,"
                 "\"latitude\":%.2f,\"longitude\":%.2f,\"configured\":%s,\"busy\":%s,\"status\":\"%s\"}}",
                 cJSON_IsTrue(field(config.get(), "enabled")) ? "true" : "false", field(config.get(), "minutes")->valueint,
                 w.enabled ? "true" : "false", w.minutes, w.hours, w.latitude, w.longitude,
                 weather_configured() ? "true" : "false", weather_busy() ? "true" : "false", weather_status());
    }
    if (result == ESP_ERR_INVALID_ARG) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "照片或轮播时长无效");
    if (result != ESP_OK) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "无法保存轮播，请检查 SD 卡空间");
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, reply);
}
/** @brief POST 只投递任务，GET 返回上次成功保存的 EPD1 快照。 */
esp_err_t handle_weather(httpd_req_t *request)
{
    const Activity activity;
    if (request->method == HTTP_POST) {
        if (request->content_len || !weather_configured() || !board_sd_mounted()) {
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "请检查天气凭据及 SD 卡");
        }
        if (!weather_begin()) {
            httpd_resp_set_status(request, "409 Conflict");
            return httpd_resp_sendstr(request, "天气正在更新");
        }
        if (app_post_display(display_cmd::weather) != ESP_OK) {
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
    if (board_sd_read_system("weather.bin", data.get(), size) != size || memcmp(data.get(), "EPD1", 4))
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

esp_err_t playlist_init()
{
    std::unique_ptr<char, decltype(&free)> data(static_cast<char *>(heap_caps_calloc(kLimit + 1, 1, MALLOC_CAP_SPIRAM)), free);
    if (data && board_sd_read_system("playlist.json", data.get(), kLimit)) config.reset(cJSON_ParseWithOpts(data.get(), nullptr, true));
    if (!valid_rule(config.get(), false) || !cJSON_IsObject(field(config.get(), "photos"))) {
        config.reset(cJSON_Parse(R"({"enabled":false,"minutes":60,"photos":{}})"));
        deadline = 0;
    }
    if (!config) return ESP_ERR_NO_MEM;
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

PhotoRule playlist_rule(const char *name)
{
    std::lock_guard lock(config_lock);
    return rule_for(name);
}

bool playlist_due()
{
    std::lock_guard lock(config_lock);
    return deadline != 0 && esp_rtc_get_time_us() >= deadline;
}

uint32_t playlist_sleep_seconds()
{
    std::lock_guard lock(config_lock);
    const auto now = esp_rtc_get_time_us();
    const uint32_t check = lumenfolio::board_sleep::kTimerWakeSeconds;
    if (!deadline) return check;
    if (now >= deadline) return 1;
    return std::min<uint32_t>(check, (deadline - now + kSecond - 1) / kSecond);
}

bool playlist_next(char *name, size_t size)
{
    std::lock_guard lock(config_lock);
    if (!deadline || esp_rtc_get_time_us() < deadline) return false;
    const int count = cJSON_IsTrue(field(config.get(), "enabled")) ? board_sd_frame_count() : 0;
    const bool weather = weather_options().enabled;
    const int total = count + int(weather);
    const int previous = !strcmp(cursor, kWeatherId) ? total - 1 : board_sd_frame_index(cursor);
    for (int i = 1; i <= total; ++i) {
        int index = (previous + i) % total;
        if (index == count) {
            strlcpy(cursor, kWeatherId, sizeof(cursor));
            strlcpy(name, kWeatherId, size);
            return true;
        }
        char path[sizeof(BOARD_SD_MOUNT_POINT) + BOARD_SD_FRAME_NAME_BYTES];
        if (board_sd_frame_at(index, path, sizeof(path)) != ESP_OK) break;
        const char *id = strrchr(path, '/') + 1;
        if (!rule_for(id).enabled) continue;
        strlcpy(cursor, id, sizeof(cursor));
        if (!strcasecmp(current, id)) break;
        strlcpy(name, id, size);
        return true;
    }
    schedule(true);
    return false;
}

void playlist_shown(const char *name, bool success)
{
    std::lock_guard lock(config_lock);
    if (success) {
        strlcpy(current, name, sizeof(current));
        strlcpy(cursor, name, sizeof(cursor));
    }
    schedule(success);
}
