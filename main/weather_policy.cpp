#include "weather_policy.h"

#include <cmath>

bool weather_location_valid(const WeatherOptions &options)
{
    return options.location_configured && std::isfinite(options.latitude) &&
           std::isfinite(options.longitude) && options.latitude >= -90.0 &&
           options.latitude <= 90.0 && options.longitude >= -180.0 && options.longitude <= 180.0;
}

bool weather_cache_matches(const WeatherOptions &options, double latitude, double longitude,
                           int hours)
{
    return weather_location_valid(options) && hours == options.hours &&
           std::isfinite(latitude) && std::isfinite(longitude) &&
           std::fabs(latitude - options.latitude) <= 1e-9 &&
           std::fabs(longitude - options.longitude) <= 1e-9;
}

bool weather_location_changed(const WeatherOptions &before, const WeatherOptions &after)
{
    if (before.location_configured != after.location_configured) return true;
    if (!weather_location_valid(after)) return false;
    return std::fabs(before.latitude - after.latitude) > 1e-9 ||
           std::fabs(before.longitude - after.longitude) > 1e-9;
}

bool weather_snapshot_options_changed(const WeatherOptions &before,
                                      const WeatherOptions &after)
{
    return weather_location_changed(before, after) || before.hours != after.hours;
}
