#include "weather_policy.h"

#include <cmath>
#include <cstring>

namespace {

bool valid_utf8_text(const char *text, size_t length)
{
    if (text == nullptr || length == 0) return false;
    size_t index = 0;
    while (index < length) {
        const unsigned char lead = static_cast<unsigned char>(text[index]);
        if (lead < 0x20 || lead == 0x7F) return false;
        if (lead < 0x80) {
            ++index;
            continue;
        }

        int extra = 0;
        unsigned char second_min = 0x80;
        unsigned char second_max = 0xBF;
        if (lead >= 0xC2 && lead <= 0xDF) {
            extra = 1;
        } else if (lead == 0xE0) {
            extra = 2;
            second_min = 0xA0;
        } else if (lead >= 0xE1 && lead <= 0xEC) {
            extra = 2;
        } else if (lead == 0xED) {
            extra = 2;
            second_max = 0x9F;
        } else if (lead >= 0xEE && lead <= 0xEF) {
            extra = 2;
        } else if (lead == 0xF0) {
            extra = 3;
            second_min = 0x90;
        } else if (lead >= 0xF1 && lead <= 0xF3) {
            extra = 3;
        } else if (lead == 0xF4) {
            extra = 3;
            second_max = 0x8F;
        } else {
            return false;
        }
        if (index + static_cast<size_t>(extra) >= length) return false;
        const unsigned char second = static_cast<unsigned char>(text[index + 1]);
        if (second < second_min || second > second_max) return false;
        for (int offset = 2; offset <= extra; ++offset) {
            const unsigned char next = static_cast<unsigned char>(text[index + offset]);
            if (next < 0x80 || next > 0xBF) return false;
        }
        index += static_cast<size_t>(extra) + 1;
    }
    return true;
}

int hex_digit(char value)
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

void trim_ascii_space(const char *input, size_t length, const char *&start, size_t &trimmed)
{
    size_t begin = 0;
    size_t end = length;
    while (begin < end && input[begin] == ' ') ++begin;
    while (end > begin && input[end - 1] == ' ') --end;
    start = input + begin;
    trimmed = end - begin;
}

bool same_place_text(const char *left, const char *right)
{
    return strcmp(left != nullptr ? left : "", right != nullptr ? right : "") == 0;
}

}  // namespace

bool weather_place_text_copy(char *out, size_t size, const char *text)
{
    if (out == nullptr || size == 0) return false;
    out[0] = '\0';
    if (text == nullptr) return true;
    const char *start = nullptr;
    size_t trimmed = 0;
    trim_ascii_space(text, strlen(text), start, trimmed);
    if (trimmed == 0) return true;
    if (trimmed >= size || !valid_utf8_text(start, trimmed)) return false;
    memcpy(out, start, trimmed);
    out[trimmed] = '\0';
    return true;
}

uint32_t weather_city_bitmap_crc(const uint8_t *bytes, size_t size)
{
    uint32_t hash = 2166136261u;
    if (bytes == nullptr) return 0;
    for (size_t index = 0; index < size; ++index) {
        hash ^= bytes[index];
        hash *= 16777619u;
    }
    return hash;
}

bool weather_city_bitmap_decode(const char *hex, uint8_t *out, size_t size, uint32_t &crc)
{
    crc = 0;
    if (hex == nullptr || out == nullptr || size != kWeatherCityBitmapBytes) return false;
    if (strlen(hex) != kWeatherCityBitmapHexBytes) return false;
    for (size_t index = 0; index < size; ++index) {
        const int high = hex_digit(hex[index * 2]);
        const int low = hex_digit(hex[index * 2 + 1]);
        if (high < 0 || low < 0) return false;
        out[index] = static_cast<uint8_t>((high << 4) | low);
    }
    crc = weather_city_bitmap_crc(out, size);
    return crc != 0;
}

bool weather_location_valid(const WeatherOptions &options)
{
    return options.location_configured && std::isfinite(options.latitude) &&
           std::isfinite(options.longitude) && options.latitude >= -90.0 &&
           options.latitude <= 90.0 && options.longitude >= -180.0 && options.longitude <= 180.0;
}

bool weather_cache_matches(const WeatherOptions &options, double latitude, double longitude, int hours,
                           const char *city, uint32_t city_bitmap_crc)
{
    const char *expected_city = city != nullptr ? city : "";
    return weather_location_valid(options) && hours == options.hours &&
           std::isfinite(latitude) && std::isfinite(longitude) &&
           std::fabs(latitude - options.latitude) <= 1e-9 &&
           std::fabs(longitude - options.longitude) <= 1e-9 &&
           same_place_text(options.city, expected_city) &&
           options.city_bitmap_crc == city_bitmap_crc;
}

bool weather_location_changed(const WeatherOptions &before, const WeatherOptions &after)
{
    if (before.location_configured != after.location_configured) return true;
    if (!weather_location_valid(after)) return false;
    return std::fabs(before.latitude - after.latitude) > 1e-9 ||
           std::fabs(before.longitude - after.longitude) > 1e-9 ||
           !same_place_text(before.province, after.province) ||
           !same_place_text(before.city, after.city) ||
           !same_place_text(before.name, after.name) ||
           before.city_bitmap_crc != after.city_bitmap_crc;
}

bool weather_snapshot_options_changed(const WeatherOptions &before,
                                      const WeatherOptions &after)
{
    return weather_location_changed(before, after) || before.hours != after.hours;
}
