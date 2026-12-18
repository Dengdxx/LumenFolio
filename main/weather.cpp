#include "weather.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>

#include "app.h"
#include "board_sd.h"
#include "board_wifi.h"
#include "bulletin.h"
#include "cJSON.h"
#include "device_status.h"
#include "epd_frame.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_fsm.h"
#include "miniz.h"
#include "nvs.h"
#include "sodium.h"
#include "template_payload.h"
#include "transfer_light.h"

extern const uint8_t bulletin_font[] asm("_binary_bulletin_font_bin_start");

namespace {
constexpr char kTag[] = "weather";
constexpr size_t kPayload = 49152;
constexpr size_t kJson = 98304;
constexpr time_t kValidClock = 1735689600;
constexpr uint32_t kCacheVersion = 3;
constexpr char kStaleSuffix[] = "（天气已过期！）";
std::atomic<bool> updating;
std::atomic<const char *> status{"尚未更新"};
std::atomic<unsigned> network_users{0};
using Buffer = std::unique_ptr<uint8_t, decltype(&free)>;
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

struct WeatherCache {
    uint32_t crc;
    uint32_t version;
    time_t updated;
    Bulletin bulletin;
};

uint32_t cache_checksum(const WeatherCache &cache)
{
    return esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&cache.version),
                            sizeof(cache) - sizeof(cache.crc));
}

bool load_cache(WeatherCache &cache)
{
    if (board_sd_read_system("weather.cache", &cache, sizeof(cache)) != sizeof(cache)) return false;
    return weather_cache_valid(reinterpret_cast<const uint8_t *>(&cache), sizeof(cache));
}

void append_stale_mark(Bulletin &b)
{
    const size_t current_len = strnlen(b.stamp, sizeof(b.stamp));
    const size_t suffix_len = sizeof(kStaleSuffix) - 1;
    if (current_len >= suffix_len &&
        strcmp(b.stamp + current_len - suffix_len, kStaleSuffix) == 0) {
        return;
    }
    if (current_len + suffix_len < sizeof(b.stamp)) {
        memcpy(b.stamp + current_len, kStaleSuffix, suffix_len + 1);
    } else {
        snprintf(b.stamp, sizeof(b.stamp), "上次预报%s", kStaleSuffix);
    }
}

bool render_and_save_weather(Bulletin &b)
{
    shtc3_sample_t room = {};
    b.indoor = deviceStatusEnv(&room);
    b.roomTemperature = room.temperature_c;
    b.roomHumidity = room.humidity_percent;
    board_power_sample_t battery = {};
    b.battery = deviceStatusPower(&battery) ? battery.percent : -1;
    auto frame = static_cast<uint8_t *>(
        heap_caps_malloc(EPD_FRAME_RAW_HEADER_BYTES + EPD_FRAME_PIXEL_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!frame) {
        status = "渲染内存不足";
        return false;
    }
    constexpr uint8_t header[] = {'E', 'P', 'D', '1', 0, 0, 0, 0, 0xb0, 4, 0x40, 6};
    static_assert(sizeof(header) == EPD_FRAME_RAW_HEADER_BYTES);
    memcpy(frame, header, sizeof(header));
    uint8_t *city_bytes = nullptr;
    CityLabelBitmap city_label = {};
    if (b.city_bitmap_crc != 0) {
        city_bytes = static_cast<uint8_t *>(
            heap_caps_malloc(kWeatherCityBitmapBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (board_sd_read_city(b.city_bitmap_crc, city_bytes)) {
            city_label = {city_bytes, kWeatherCityBitmapWidth, kWeatherCityBitmapHeight};
        }
    }
    draw_bulletin(frame + sizeof(header), b, bulletin_font, city_label.pixels ? &city_label : nullptr);
    if (city_bytes) heap_caps_free(city_bytes);
    const esp_err_t err = board_sd_save_weather(frame, sizeof(header) + EPD_FRAME_PIXEL_BYTES);
    free(frame);
    if (err != ESP_OK) {
        status = "天气文件写入失败";
        return false;
    }
    app_gallery_changed();
    ESP_LOGI(kTag, "EPD1 %s, stack free %u", b.stamp, unsigned(uxTaskGetStackHighWaterMark(nullptr)));
    return true;
}

struct Credentials {
    char host[81], issuer[11], project[11], keyId[11];
    uint8_t seed[crypto_sign_SEEDBYTES];
    ~Credentials() { sodium_memzero(seed, sizeof(seed)); }
};

Buffer buffer(size_t length)
{
    return Buffer(static_cast<uint8_t *>(heap_caps_malloc(length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)), free);
}

bool load(Credentials &c)
{
    nvs_handle_t h;
    if (nvs_open("qweather", NVS_READONLY, &h) != ESP_OK) return false;
    size_t n = sizeof(c);
    auto err = nvs_get_blob(h, "jwt", &c, &n);
    nvs_close(h);
    return err == ESP_OK && n == sizeof(c);
}

/** @brief 按和风天气要求使用 EdDSA 和无填充 Base64URL，预留 30 秒时钟偏差。 */
bool authorization(const Credentials &c, char *out, size_t size)
{
    char json[160], header[112], payload[232], message[352], signature[96];
    const auto variant = sodium_base64_VARIANT_URLSAFE_NO_PADDING;
    snprintf(json, sizeof(json), "{\"alg\":\"EdDSA\",\"kid\":\"%s\"}", c.keyId);
    sodium_bin2base64(header, sizeof(header), reinterpret_cast<uint8_t *>(json), strlen(json), variant);
    long long now = time(nullptr);
    snprintf(json, sizeof(json), "{\"iss\":\"%s\",\"sub\":\"%s\",\"iat\":%lld,\"exp\":%lld}",
             c.issuer, c.project, now - 30, now + 600);
    sodium_bin2base64(payload, sizeof(payload), reinterpret_cast<uint8_t *>(json), strlen(json), variant);
    snprintf(message, sizeof(message), "%s.%s", header, payload);
    uint8_t pub[crypto_sign_PUBLICKEYBYTES], secret[crypto_sign_SECRETKEYBYTES], sig[crypto_sign_BYTES];
    if (crypto_sign_seed_keypair(pub, secret, c.seed) != 0) return false;
    const auto result = crypto_sign_detached(sig, nullptr, reinterpret_cast<uint8_t *>(message), strlen(message), secret);
    sodium_memzero(secret, sizeof(secret));
    if (result != 0) return false;
    sodium_bin2base64(signature, sizeof(signature), sig, sizeof(sig), variant);
    return snprintf(out, size, "Bearer %s.%s", message, signature) < int(size);
}

bool connect_and_sync(bool report_status = true, int wait_attempts = 40)
{
    if (board_wifi_start_sta(true) != ESP_OK) return false;
    lumenfolio::board_wifi::status_t wifi = {};
    for (int attempt = 0; attempt < wait_attempts; ++attempt) {
        board_wifi_get_status(&wifi);
        if (wifi.connected) break;
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    if (!wifi.connected) {
        if (report_status) status = "相框 Wi-Fi 未连接";
        return false;
    }
    for (int attempt = 0; attempt < wait_attempts && time(nullptr) < kValidClock; ++attempt) {
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    if (time(nullptr) < kValidClock) {
        if (report_status) status = "网络校时失败";
        return false;
    }
    return time(nullptr) >= kValidClock;
}

/** 多次天气网络操作共享 Wi-Fi，最后一个退出的调用才释放。 */
struct NetworkLease {
    NetworkLease() { network_users.fetch_add(1); }
    ~NetworkLease()
    {
        if (network_users.fetch_sub(1) == 1) app_weather_network_done();
    }
};

uint32_t little32(const uint8_t *p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

/** @brief 解析单个 gzip 成员，跳过可选头并检查尾部 CRC32 与原始长度。 */
size_t inflate_body(const uint8_t *bytes, size_t n, uint8_t *out)
{
    if (n && bytes[0] == '{') {
        memcpy(out, bytes, n);
        return n;
    }
    if (n < 19 || bytes[0] != 31 || bytes[1] != 139 || bytes[2] != 8 || (bytes[3] & 224)) return 0;
    const auto end = n - 8;
    size_t pos = 10;
    if (bytes[3] & 4) pos += 2 + bytes[10] + 256 * bytes[11];
    for (int flag : {8, 16}) {
        if (bytes[3] & flag) {
            while (pos < end && bytes[pos]) ++pos;
            ++pos;
        }
    }
    if (bytes[3] & 2) pos += 2;
    if (pos >= end || little32(bytes + end + 4) > kJson) return 0;
    auto state = buffer(sizeof(tinfl_decompressor));
    if (!state) return 0;
    auto *stream = reinterpret_cast<tinfl_decompressor *>(state.get());
    tinfl_init(stream);
    size_t src = end - pos, dest = kJson;
    const auto result = tinfl_decompress(stream, bytes + pos, &src, out, out, &dest, TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    if (result != TINFL_STATUS_DONE || src != end - pos || dest != little32(bytes + end + 4)) return 0;
    return esp_rom_crc32_le(0, out, dest) == little32(bytes + end) ? dest : 0;
}

/** @brief 每次天气展示复用同一条 TLS 会话，限制响应体，禁止重定向带走认证头。 */
class WeatherClient {
    esp_http_client_handle_t client = nullptr;
    Buffer raw = buffer(kPayload);
    Buffer json = buffer(kJson + 1);
public:
    ~WeatherClient() { if (client) esp_http_client_cleanup(client); }
    bool open(const Credentials &c)
    {
        char auth[464], url[128];
        if (!raw || !json || !authorization(c, auth, sizeof(auth))) return false;
        snprintf(url, sizeof(url), "https://%s/", c.host);
        esp_http_client_config_t cfg = {};
        cfg.url = url;
        cfg.timeout_ms = 9000;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.disable_auto_redirect = true;
        cfg.buffer_size_tx = 1024;
        client = esp_http_client_init(&cfg);
        if (!client) return false;
        const bool ok = esp_http_client_set_header(client, "Authorization", auth) == ESP_OK &&
                        esp_http_client_set_header(client, "Accept-Encoding", "gzip") == ESP_OK;
        sodium_memzero(auth, sizeof(auth));
        return ok;
    }
    Json get_path(const Credentials &c, const char *path, const char *label, bool report_errors = true)
    {
        Json empty(nullptr, cJSON_Delete);
        char url[640];
        const int written = snprintf(url, sizeof(url), "https://%s%s", c.host, path);
        if (written < 0 || written >= int(sizeof(url))) return empty;
        if (esp_http_client_set_url(client, url) != ESP_OK || esp_http_client_open(client, 0) != ESP_OK) return empty;
        const auto length = esp_http_client_fetch_headers(client);
        const int code = esp_http_client_get_status_code(client);
        ESP_LOGI(kTag, "%s HTTP %d", label, code);
        if (code != 200 || length < 0 || length > int(kPayload)) {
            if (report_errors) {
                if (code == 401 || code == 403) status = "天气认证或权限错误";
                if (code == 429) status = "天气服务请求过于频繁";
            }
            return empty;
        }
        int used = esp_http_client_read_response(client, reinterpret_cast<char *>(raw.get()), kPayload);
        if (used <= 0 || !esp_http_client_is_complete_data_received(client)) return empty;
        size_t decoded = inflate_body(raw.get(), used, json.get());
        if (!decoded) return empty;
        json.get()[decoded] = 0;
        return Json(cJSON_ParseWithOpts(reinterpret_cast<char *>(json.get()), nullptr, true), cJSON_Delete);
    }

    Json get(const Credentials &c, const WeatherOptions &w, const char *kind, const char *args)
    {
        char path[216];
        snprintf(path, sizeof(path), "/weather/v1/%s/%.2f/%.2f?lang=zh&localTime=true%s",
                 kind, w.latitude, w.longitude, args);
        return get_path(c, path, kind);
    }
};

cJSON *field(const cJSON *obj, const char *key) { return cJSON_GetObjectItemCaseSensitive(obj, key); }

int number(const cJSON *obj, const char *key, int scale = 1)
{
    auto *v = field(obj, key);
    if (cJSON_IsObject(v)) v = field(v, "value");
    return cJSON_IsNumber(v) && fabs(v->valuedouble) < 1000 ? int(lround(v->valuedouble * scale)) : -999;
}

int condition(const cJSON *obj)
{
    auto *code = cJSON_GetStringValue(field(field(obj, "condition"), "code"));
    return code ? atoi(code) : 0;
}

bool fetch(const Credentials &c, const WeatherOptions &w, Bulletin &b)
{
    WeatherClient client;
    status = "天气请求失败";
    if (!client.open(c)) return false;
    const TransferLight light(TRANSFER_LIGHT_WIFI);
    auto current = client.get(c, w, "current", "");
    if (!current) return false;
    const char *stamp = cJSON_GetStringValue(field(current.get(), "validTime"));
    if (!stamp || strlen(stamp) < 16) return false;
    snprintf(b.stamp, sizeof(b.stamp), "%.2s/%.2s   %.5s", stamp + 5, stamp + 8, stamp + 11);
    b.temperature = number(current.get(), "temperature");
    b.feels = number(current.get(), "feelsLike");
    b.humidity = number(current.get(), "humidity", 100);
    b.wind = number(field(current.get(), "wind"), "scale");
    b.code = condition(current.get());
    if (!b.code || b.humidity < 0 || b.wind < 0 || b.temperature < -100 || b.feels < -150) return false;
    current.reset();
    char args[24];
    snprintf(args, sizeof(args), "&hours=%d", w.hours);
    auto hourly = client.get(c, w, "hourly", args);
    auto *hours = field(hourly.get(), "hours");
    if (cJSON_GetArraySize(hours) < w.hours) return false;
    b.hours = w.hours;
    for (int i = 0; i < b.hours; ++i) {
        auto *item = cJSON_GetArrayItem(hours, i);
        auto *when = cJSON_GetStringValue(field(item, "forecastTime"));
        if (!when || strlen(when) < 16) return false;
        auto &p = b.forecast[i];
        p.hour = atoi(when + 11);
        p.temperature = number(item, "temperature");
        p.code = condition(item);
        p.rain = number(field(item, "precipitation"), "probability", 100);
        if (p.temperature < -100 || !p.code) return false;
    }
    hourly.reset();
    auto daily = client.get(c, w, "daily", "&days=2");
    auto *days = field(daily.get(), "days");
    auto *today = cJSON_GetArrayItem(days, 0);
    auto *tomorrow = cJSON_GetArrayItem(days, 1);
    b.todayLow = number(today, "temperatureMin");
    b.todayHigh = number(today, "temperatureMax");
    b.tomorrowLow = number(tomorrow, "temperatureMin");
    b.tomorrowHigh = number(tomorrow, "temperatureMax");
    b.tomorrowCode = condition(field(tomorrow, "daytime"));
    return b.tomorrowCode && std::min({b.todayLow, b.todayHigh, b.tomorrowLow, b.tomorrowHigh}) > -100;
}
}  // namespace

bool weather_cache_valid(const uint8_t *data, size_t size)
{
    if (data == nullptr || size != sizeof(WeatherCache)) return false;
    WeatherCache cache = {};
    memcpy(&cache, data, sizeof(cache));
    return cache.version == kCacheVersion && cache.crc == cache_checksum(cache) &&
           cache.updated >= kValidClock &&
           cache.bulletin.stamp[sizeof(cache.bulletin.stamp) - 1] == '\0' &&
           cache.bulletin.city[sizeof(cache.bulletin.city) - 1] == '\0';
}

bool weather_provision(const char *line)
{
    if (app_factory_reset_in_progress()) return false;
    Credentials c = {};
    char seed[48] = {};
    if (sscanf(line, "%80[a-z0-9.-] %10[A-Z0-9] %10[A-Z0-9] %10[A-Z0-9] %47s",
               c.host, c.issuer, c.project, c.keyId, seed) != 5) return false;
    const char *domain = strstr(c.host, ".qweatherapi.com");
    if (!domain || strcmp(domain, ".qweatherapi.com") || strlen(c.issuer) != 10 ||
        strlen(c.project) != 10 || strlen(c.keyId) != 10 || c.issuer[0] != 'Q') return false;
    size_t length = 0;
    const auto err = sodium_base642bin(c.seed, sizeof(c.seed), seed, strlen(seed), nullptr, &length,
                                       nullptr, sodium_base64_VARIANT_ORIGINAL);
    sodium_memzero(seed, sizeof(seed));
    if (err || length != sizeof(c.seed)) return false;
    nvs_handle_t h;
    if (nvs_open("qweather", NVS_READWRITE, &h) != ESP_OK) return false;
    const bool saved = nvs_set_blob(h, "jwt", &c, sizeof(c)) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return saved;
}

bool weather_configured()
{
    Credentials c;
    return load(c);
}

const char *weather_status() { return status.load(); }

bool weather_begin()
{
    if (app_factory_reset_in_progress() || updating.exchange(true)) return false;
    status = "等待显示任务";
    app_status_changed();
    return true;
}

bool weather_busy() { return updating.load(); }

void weather_finish(const char *message)
{
    if (message) status = message;
    updating = false;
    app_status_changed();
}

bool weather_ensure_file(const WeatherOptions &w)
{
    if (!board_sd_mounted()) return false;
    board_sd_weather_state state = board_sd_weather_state::unavailable;
    if (board_sd_weather_status(state) != ESP_OK) return false;
    if (state == board_sd_weather_state::unavailable) return false;

    const bool ready = weather_configured() && weather_location_valid(w);
    WeatherCache cache = {};
    const bool cache_valid = load_cache(cache);
    const bool cache_matches =
        cache_valid && weather_cache_matches(w, cache.bulletin.latitude, cache.bulletin.longitude,
                                             cache.bulletin.hours, cache.bulletin.city,
                                             cache.bulletin.city_bitmap_crc);

    if (!ready) {
        if (state == board_sd_weather_state::valid) return weather_invalidate_snapshot();
        if (cache_valid) return board_sd_remove_weather_cache() == ESP_OK;
        return true;
    }
    if (state == board_sd_weather_state::invalid) return false;

    if (state == board_sd_weather_state::valid) {
        if (cache_matches) return true;
        if (!weather_invalidate_snapshot()) return false;
        state = board_sd_weather_state::blank;
    } else if (!cache_matches) {
        if (board_sd_remove_weather_cache() != ESP_OK) return false;
    }

    if (cache_matches) {
        append_stale_mark(cache.bulletin);
        return render_and_save_weather(cache.bulletin);
    }
    Bulletin initial = {};
    snprintf(initial.stamp, sizeof(initial.stamp), "尚未更新");
    initial.code = 100;
    initial.tomorrowCode = 100;
    initial.latitude = w.latitude;
    initial.longitude = w.longitude;
    snprintf(initial.city, sizeof(initial.city), "%s", w.city);
    initial.city_bitmap_crc = w.city_bitmap_crc;
    initial.hours = 0;
    return render_and_save_weather(initial);
}

bool weather_prepare(const WeatherOptions &w, bool force)
{
    if (!weather_location_valid(w)) {
        status = "请先配置有效的天气位置";
        led_event_post(LED_EV_ANOMALY, 0);
        return false;
    }
    Credentials c;
    if (!load(c)) {
        status = "请通过 USB 配置天气凭据";
        led_event_post(LED_EV_ANOMALY, 0);
        return false;
    }
    WeatherCache cache = {};
    auto &b = cache.bulletin;
    status = "正在更新天气";
    const auto now = time(nullptr);
    const bool hit_fresh_cache = !force && load_cache(cache) && cache.updated <= now &&
                                 now - cache.updated < 900 &&
                                 weather_cache_matches(w, b.latitude, b.longitude, b.hours,
                                                       b.city, b.city_bitmap_crc);
    bool stale_fallback = false;
    if (!hit_fresh_cache) {
        cache = {};
        cache.version = kCacheVersion;
        b.latitude = w.latitude;
        b.longitude = w.longitude;
        snprintf(b.city, sizeof(b.city), "%s", w.city);
        b.city_bitmap_crc = w.city_bitmap_crc;
        bool fetched = false;
        {
            const NetworkLease lease;
            fetched = connect_and_sync() && fetch(c, w, b);
        }
        if (fetched) {
            cache.updated = time(nullptr);
            cache.crc = cache_checksum(cache);
            board_sd_save_system("weather.cache", &cache, sizeof(cache));
        } else {
            // 联网或接口超时：如果有旧缓存则短暂亮一下红灯后回退渲染（天气已过期！），无缓存则按异常红闪报错。
            const char *err_reason = status.load();
            WeatherCache prev = {};
            if (!load_cache(prev) ||
                !weather_cache_matches(w, prev.bulletin.latitude, prev.bulletin.longitude,
                                       prev.bulletin.hours, prev.bulletin.city,
                                       prev.bulletin.city_bitmap_crc)) {
                (void)board_sd_remove_weather_cache();
                led_event_post(LED_EV_ANOMALY, 0);
                return false;
            }
            led_event_post(LED_EV_TIMEOUT, 0);
            cache = prev;
            append_stale_mark(b);
            stale_fallback = true;
            if (err_reason && strstr(err_reason, "Wi-Fi")) status = "Wi-Fi 未连接，天气已过期！";
            else if (err_reason && strstr(err_reason, "校时")) status = "校时失败，天气已过期！";
            else status = "更新失败，天气已过期！";
        }
    }
    const char *final_status = stale_fallback ? status.load()
                             : (hit_fresh_cache ? "近期预报正在刷屏" : "新预报正在刷屏");
    status = "正在绘制天气";
    if (!render_and_save_weather(b)) return false;
    status = final_status;
    return true;
}

bool weather_invalidate_snapshot()
{
    if (!board_sd_mounted()) return false;
    if (board_sd_remove_weather_cache() != ESP_OK) return false;
    board_sd_weather_state state = board_sd_weather_state::unavailable;
    if (board_sd_weather_status(state) != ESP_OK) return false;
    if (state != board_sd_weather_state::valid) return state != board_sd_weather_state::unavailable;

    auto *blank = static_cast<uint8_t *>(
        heap_caps_malloc(kBlankEpdFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (blank == nullptr) return false;
    const size_t size = build_blank_epd1(blank, kBlankEpdFrameBytes);
    const esp_err_t err = size == kBlankEpdFrameBytes
                              ? board_sd_save_weather(blank, size)
                              : ESP_ERR_INVALID_SIZE;
    heap_caps_free(blank);
    return err == ESP_OK;
}
