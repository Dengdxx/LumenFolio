#include "widget.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <memory>

#include "cJSON.h"
#include "epd_frame.h"
#include "esp_heap_caps.h"

namespace {
/** @brief 文件名与内容类型绑定，实例标识使用小程序创建时的毫秒时间戳。 */
const char *kind(const char *name)
{
    if (!strcmp(name, "LF-calendar.bin")) return "calendar";
    for (const char *type : {"memo", "countdown"}) {
        const size_t length = strlen(type);
        if (strncmp(name, "LF-", 3) || strncmp(name + 3, type, length)) continue;
        const char *id = name + 3 + length;
        if (*id == '-' && strspn(id + 1, "0123456789") == 13 && !strcmp(id + 14, ".bin")) return type;
    }
    return nullptr;
}

/** @brief 坐标与小程序模板保持一致。所有区域按偶数像素对齐，每字节存两个墨水色码。 */
struct Sheet {
    uint8_t *pixels;
    const uint8_t *digits;

    void box(int cx, int cy, int w, int h, int color) const
    {
        for (int y = cy - h / 2; y < cy + h / 2; ++y) {
            memset(pixels + y * 600 + (cx - w / 2) / 2, color * 17, w / 2);
        }
    }

    void number(int value, int cx, int cy, int width, int color, int min_chars = 1) const
    {
        char text[16];
        snprintf(text, sizeof(text), "%0*d", min_chars, value);
        const int height = width * 3 / 2;
        int left = cx - int(strlen(text)) * width / 2;
        for (const char *p = text; *p; ++p, left += width) {
            const uint8_t *glyph = digits + (*p - '0') * 768;
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    const int bit = y * 96 / height * 64 + x * 64 / width;
                    if (!(glyph[bit / 8] & (128 >> (bit % 8)))) continue;
                    const int pos = (cy - height / 2 + y) * 1200 + left + x;
                    uint8_t &byte = pixels[pos / 2];
                    byte = pos % 2 ? (byte & 240) | color : (byte & 15) | (color << 4);
                }
            }
        }
    }

    void calendar(int today) const
    {
        const time_t seconds = time_t(today) * 86400;
        tm date = {};
        gmtime_r(&seconds, &date);
        box(600, 320, 1080, 220, 1);
        number(date.tm_year + 1900, 320, 320, 96, 0);
        number(date.tm_mon + 1, 920, 320, 124, 3, 2);
        box(600, 990, 1080, 840, 1);
        const int first = (date.tm_wday + 35 - date.tm_mday) % 7;
        constexpr int lengths[] = {31,28,31,30,31,30,31,31,30,31,30,31};
        const int year = date.tm_year + 1900;
        const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
        const int days = lengths[date.tm_mon] + (date.tm_mon == 1 && leap);
        for (int day = 1; day <= days; ++day) {
            const int slot = first + day - 1;
            const int x = 150 + slot % 7 * 150;
            const int y = 640 + slot / 7 * 140;
            const bool selected = day == date.tm_mday;
            if (selected) box(x, y, 130, 120, 3);
            number(day, x, y, 48, selected ? 1 : (slot % 7 >= 5 ? 3 : 0));
        }
    }

    void countdown(int delta) const
    {
        box(600, 798, 1120, 480, 1);
        const int days = abs(delta);
        const int width = days > 9999 ? 164 : days > 999 ? 208 : 264;
        const int center = delta < 0 ? 670 : 600;
        if (delta < 0) {
            box(152, 798, 120, 24, 5);
            box(152, 798, 24, 120, 5);
        }
        number(days, center, 798, width, delta < 0 ? 5 : 3);
    }
};
}  // namespace

int widget_day()
{
    const time_t now = time(nullptr);
    return now >= 1735689600 && now < 4102444800LL ? int((now + 28800) / 86400) : 0;
}

bool widget_dynamic(const char *name)
{
    const char *type = kind(name);
    return type && strcmp(type, "memo");
}

bool widget_valid(const char *name, const uint8_t *data, size_t size)
{
    const char *type = kind(name);
    if (!type || size <= kWidgetPrefix || size > kWidgetLimit || memcmp(data, "LFW1", 4)) return false;
    const char *json = reinterpret_cast<const char *>(data + kWidgetPrefix);
    const char *end = nullptr;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
        cJSON_ParseWithLengthOpts(json, size - kWidgetPrefix, &end, false), cJSON_Delete);
    if (!root || end != reinterpret_cast<const char *>(data + size)) return false;
    auto get = [&](const char *key) { return cJSON_GetObjectItemCaseSensitive(root.get(), key); };
    if (!cJSON_IsString(get("kind")) || strcmp(get("kind")->valuestring, type) ||
        !cJSON_IsString(get("title")) || !cJSON_IsString(get("body"))) return false;
    if (strcmp(type, "countdown")) return true;
    const auto *target = get("target");
    return cJSON_IsNumber(target) && target->valueint == target->valuedouble &&
           target->valueint >= 0 && target->valueint <= 47481;
}

size_t widget_read(FILE *file, const char *name, uint8_t *data)
{
    if (!kind(name) || fseek(file, EPD_FRAME_MAX_BYTES, SEEK_SET)) return 0;
    const size_t size = fread(data, 1, kWidgetLimit + 1, file);
    return !ferror(file) && widget_valid(name, data, size) ? size : 0;
}

void widget_overlay(FILE *file, const char *name, uint8_t *pixels)
{
    if (!widget_dynamic(name)) return;
    const int today = widget_day();
    if (!today) return; // 时间失效时保留小程序上传的完整快照。
    std::unique_ptr<uint8_t, decltype(&free)> data(
        static_cast<uint8_t *>(heap_caps_malloc(kWidgetLimit + 1, MALLOC_CAP_SPIRAM)), free);
    if (!data) return;
    const size_t size = widget_read(file, name, data.get());
    if (!size) return;
    Sheet sheet{pixels, data.get() + 4};
    if (!strcmp(name, "LF-calendar.bin")) {
        sheet.calendar(today);
    } else {
        char *json = reinterpret_cast<char *>(data.get() + kWidgetPrefix);
        std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
            cJSON_ParseWithLength(json, size - kWidgetPrefix), cJSON_Delete);
        auto *target = cJSON_GetObjectItemCaseSensitive(root.get(), "target");
        if (cJSON_IsNumber(target)) sheet.countdown(target->valueint - today);
    }
}
