#pragma once

#include <stddef.h>
#include <stdint.h>

/** @brief 城市中文名的最大 UTF-8 字节数（含结尾 NUL）。 */
constexpr size_t kWeatherPlaceTextBytes = 48;
/** @brief 小程序随地点配置下发的当前城市标签点阵尺寸，固件不内置城市字库。 */
constexpr int kWeatherCityBitmapWidth = 480;
constexpr int kWeatherCityBitmapHeight = 40;
constexpr size_t kWeatherCityBitmapBytes =
    static_cast<size_t>(kWeatherCityBitmapWidth) * kWeatherCityBitmapHeight / 8;
constexpr size_t kWeatherCityBitmapHexBytes = kWeatherCityBitmapBytes * 2;

/** @brief 天气展示配置；location_configured 是地点是否由用户确认的唯一依据。 */
struct WeatherOptions {
    bool enabled = false;
    int minutes = 30;
    int hours = 12;
    bool location_configured = false;
    double latitude = 0.0;
    double longitude = 0.0;
    char province[kWeatherPlaceTextBytes] = {};
    char city[kWeatherPlaceTextBytes] = {};
    char name[kWeatherPlaceTextBytes] = {};
    uint32_t city_bitmap_crc = 0;
};

/** @brief 校验并复制可选的中文地点字段；空串表示清除，拒绝控制字符和非法 UTF-8。 */
bool weather_place_text_copy(char *out, size_t size, const char *text);
/** @brief 解码小程序生成的 480×40 单色城市标签，返回 FNV-1a 校验值。 */
bool weather_city_bitmap_decode(const char *hex, uint8_t *out, size_t size, uint32_t &crc);
/** @brief 计算已存城市标签点阵的校验值。 */
uint32_t weather_city_bitmap_crc(const uint8_t *bytes, size_t size);

/** @brief 已确认地点且经纬度有限并在合法范围内。 */
bool weather_location_valid(const WeatherOptions &options);

/** @brief 缓存是否绑定到当前已确认地点、城市标签、预报小时数。 */
bool weather_cache_matches(const WeatherOptions &options, double latitude, double longitude, int hours,
                           const char *city = nullptr, uint32_t city_bitmap_crc = 0);

/** @brief 两次配置的确认状态、地点、中文城市字段或标签是否不同。 */
bool weather_location_changed(const WeatherOptions &before, const WeatherOptions &after);

/** @brief 地点、城市标签或展示小时数变化时，旧 weather.bin 与缓存不可继续复用。 */
bool weather_snapshot_options_changed(const WeatherOptions &before, const WeatherOptions &after);
