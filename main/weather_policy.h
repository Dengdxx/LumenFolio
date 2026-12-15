#pragma once

/** @brief 天气展示配置；location_configured 是地点是否由用户确认的唯一依据。 */
struct WeatherOptions {
    bool enabled = false;
    int minutes = 30;
    int hours = 12;
    bool location_configured = false;
    double latitude = 0.0;
    double longitude = 0.0;
};

/** @brief 已确认地点且经纬度有限并在合法范围内。 */
bool weather_location_valid(const WeatherOptions &options);

/** @brief 缓存是否绑定到当前已确认地点与预报小时数，不依赖哨兵坐标比较。 */
bool weather_cache_matches(const WeatherOptions &options, double latitude, double longitude,
                           int hours);

/** @brief 两次配置的确认状态或地点是否不同；显式确认的旧默认坐标仍是有效地点。 */
bool weather_location_changed(const WeatherOptions &before, const WeatherOptions &after);

/** @brief 地点或展示小时数变化时，旧 weather.bin 与缓存不可继续复用。 */
bool weather_snapshot_options_changed(const WeatherOptions &before,
                                      const WeatherOptions &after);
