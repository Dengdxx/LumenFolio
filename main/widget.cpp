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

    void put_px(int px, int py, int color) const
    {
        if (px < 0 || py < 0 || px >= 1200 || py >= 1600) return;
        const int pos = py * 1200 + px;
        uint8_t &byte = pixels[pos / 2];
        byte = (pos & 1) ? static_cast<uint8_t>((byte & 240) | color)
                         : static_cast<uint8_t>((byte & 15) | (color << 4));
    }

    void box(int cx, int cy, int w, int h, int color) const
    {
        const int x0 = cx - w / 2;
        const int x1 = cx + w / 2;
        for (int y = cy - h / 2; y < cy + h / 2; ++y) {
            if (y < 0 || y >= 1600) continue;
            int x = std::max(0, x0);
            const int end = std::min(1200, x1);
            if ((x & 1) && x < end) {
                put_px(x++, y, color);
            }
            if (x + 1 < end) {
                const int pairs = (end - x) / 2;
                memset(pixels + y * 600 + x / 2, color * 17, pairs);
                x += pairs * 2;
            }
            if (x < end) {
                put_px(x, y, color);
            }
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
                    put_px(left + x, cy - height / 2 + y, color);
                }
            }
        }
    }

    static bool sprite_bounds(const uint8_t *atlas, int idx, int &min_x, int &max_x)
    {
        if (idx < 0 || idx >= int(kCalAtlasCount)) return false;
        const uint8_t *bmp = atlas + size_t(idx) * kCalSpriteBytes;
        min_x = int(kCalSpriteW);
        max_x = -1;
        for (int y = 0; y < int(kCalSpriteH); ++y) {
            const uint8_t *row = bmp + size_t(y) * (kCalSpriteW / 8);
            for (int x = 0; x < int(kCalSpriteW); ++x) {
                if (row[x / 8] & (128 >> (x % 8))) {
                    if (x < min_x) min_x = x;
                    if (x > max_x) max_x = x;
                }
            }
        }
        return max_x >= min_x;
    }

    void sprite_at(const uint8_t *atlas, int idx, int left, int cy, int trim_x, int color) const
    {
        if (idx < 0 || idx >= int(kCalAtlasCount)) return;
        const uint8_t *bmp = atlas + size_t(idx) * kCalSpriteBytes;
        const int top = cy - int(kCalSpriteH) / 2;
        for (int y = 0; y < int(kCalSpriteH); ++y) {
            const uint8_t *row = bmp + size_t(y) * (kCalSpriteW / 8);
            for (int x = trim_x; x < int(kCalSpriteW); ++x) {
                if (row[x / 8] & (128 >> (x % 8))) {
                    put_px(left + x - trim_x, top + y, color);
                }
            }
        }
    }

    void sprite(const uint8_t *atlas, int idx, int cx, int cy, int color) const
    {
        sprite_at(atlas, idx, cx - int(kCalSpriteW) / 2, cy, 0, color);
    }

    void blit_1bpp(const uint8_t *bmp, int w, int h, int cx, int cy, int color) const
    {
        const int stride = w / 8;
        const int left = cx - w / 2;
        const int top = cy - h / 2;
        for (int y = 0; y < h; ++y) {
            const uint8_t *row = bmp + size_t(y) * stride;
            for (int x = 0; x < w; ++x) {
                if (row[x / 8] & (128 >> (x % 8))) {
                    put_px(left + x, top + y, color);
                }
            }
        }
    }

    void quote_blit(const uint8_t *quotes, int month, int cx, int cy, int color) const
    {
        if (month < 0 || month >= int(kCalQuoteCount)) return;
        blit_1bpp(quotes + size_t(month) * kCalQuoteBytes, int(kCalQuoteW), int(kCalQuoteH), cx, cy, color);
    }

    void calendar(int today) const
    {
        const time_t seconds = time_t(today) * 86400;
        tm date = {};
        gmtime_r(&seconds, &date);
        box(290, 190, 460, 176, 1);
        number(date.tm_year + 1900, 290, 190, 108, 0);
        box(835, 205, 336, 224, 1);
        number(date.tm_mon + 1, 835, 205, 152, 3, 2);
        box(600, 902, 1072, 868, 1);
        for (int row = 0; row < 5; ++row) {
            box(600, 613 + row * 142, 1048, 2, 5);
        }
        const int first = (date.tm_wday + 35 - date.tm_mday) % 7;
        constexpr int lengths[] = {31,28,31,30,31,30,31,31,30,31,30,31};
        const int year = date.tm_year + 1900;
        const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
        const int days = lengths[date.tm_mon] + (date.tm_mon == 1 && leap);
        for (int day = 1; day <= days; ++day) {
            const int slot = first + day - 1;
            const int x = 150 + slot % 7 * 150;
            const int y = 542 + slot / 7 * 142;
            const bool selected = day == date.tm_mday;
            if (selected) {
                box(x, y, 134, 116, 3);
                box(x, y - 54, 134, 8, 2);
            }
            number(day, x, y, 48, selected ? 1 : (slot % 7 >= 5 ? 3 : 0));
        }
    }

    void calendar_v2(int today, const uint8_t *data, bool has_custom_body) const
    {
        const uint8_t *atlas = data + kWidgetPrefix;
        const uint8_t *quotes = atlas + kCalAtlasBytes;
        const uint8_t *hdr = quotes + kCalQuotesBytes;
        const int start_day = hdr[0] | (hdr[1] << 8);
        const int day_count = hdr[2] | (hdr[3] << 8);
        const uint8_t *records = hdr + 4;

        const time_t seconds = time_t(today) * 86400;
        tm date = {};
        gmtime_r(&seconds, &date);
        box(290, 190, 460, 176, 1);
        number(date.tm_year + 1900, 290, 190, 108, 0);
        box(835, 205, 336, 224, 1);
        number(date.tm_mon + 1, 835, 205, 152, 3, 2);
        box(600, 902, 1072, 868, 1);
        for (int row = 0; row < 5; ++row) {
            box(600, 613 + row * 142, 1048, 2, 5);
        }

        const int first = (date.tm_wday + 35 - date.tm_mday) % 7;
        constexpr int lengths[] = {31,28,31,30,31,30,31,31,30,31,30,31};
        const int year = date.tm_year + 1900;
        const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
        const int days = lengths[date.tm_mon] + (date.tm_mon == 1 && leap);
        for (int day = 1; day <= days; ++day) {
            const int slot = first + day - 1;
            const int x = 150 + slot % 7 * 150;
            const int y = 542 + slot / 7 * 142;
            const bool selected = day == date.tm_mday;
            const int uday = today - date.tm_mday + day;
            const int rec_idx = uday - start_day;
            const bool has_rec = rec_idx >= 0 && rec_idx < day_count;
            if (selected) {
                box(x, y, 134, 116, 3);
                box(x, y - 54, 134, 8, 2);
            }
            number(day, x, has_rec ? y - 16 : y, has_rec ? 38 : 48,
                   selected ? 1 : (slot % 7 >= 5 ? 3 : 0));
            if (has_rec) {
                const uint8_t *rec = records + size_t(rec_idx) * kCalDayBytes;
                const uint8_t color_type = rec[1] & 0x03;
                const int sub_color = selected ? 1 : (color_type == 1 ? 3 : (color_type == 2 ? 5 : 0));
                sprite(atlas, rec[0], x, y + 32, sub_color);
            }
        }

        const int today_idx = today - start_day;
        if (today_idx < 0 || today_idx >= day_count) return;
        const uint8_t *trec = records + size_t(today_idx) * kCalDayBytes;
        const int zodiac = (trec[1] >> 2) & 0x0f;
        const int lmonth = trec[2];
        const int lday = trec[3];
        const int next_term = trec[4];
        const int next_days = trec[5];
        const int weekday = (date.tm_wday + 6) % 7;

        enum class TokKind : uint8_t { sprite, sep, num };
        struct Tok { TokKind kind; int val; int min_x; int w; };
        Tok toks[12] = {};
        int count = 0;
        auto push_sprite = [&](int idx, int pad_right) {
            int min_x = 0, max_x = 0;
            if (!sprite_bounds(atlas, idx, min_x, max_x)) return;
            toks[count++] = {TokKind::sprite, idx, min_x, (max_x - min_x + 1) + pad_right};
        };
        auto push_sep = [&]() { toks[count++] = {TokKind::sep, 0, 0, 24}; };

        if (zodiac < 12) {
            push_sprite(96 + zodiac, 0);
            push_sep();
        }
        push_sprite(108, 4);                  // 农历
        if (lmonth < 24) push_sprite(30 + lmonth, 2);
        if (lday < 30) push_sprite(lday, 0);
        push_sep();
        push_sprite(89 + weekday, 0);         // 星期X
        if (next_term < 24) {
            push_sep();
            if (next_days == 0) {
                push_sprite(109, 4);          // 今日
            } else if (next_days == 1) {
                push_sprite(110, 4);          // 明天
            } else {
                const int dlen = next_days >= 10 ? 2 : 1;
                toks[count++] = {TokKind::num, next_days, 0, dlen * 18 + 3};
                push_sprite(111, 4);          // 天后
            }
            push_sprite(54 + next_term, 0);   // 节气名
        }

        int total_w = 0;
        for (int i = 0; i < count; ++i) total_w += toks[i].w;
        box(600, 1404, 1088, 46, 1);
        int cursor = 600 - total_w / 2;
        for (int i = 0; i < count; ++i) {
            const Tok &t = toks[i];
            if (t.kind == TokKind::sprite) {
                sprite_at(atlas, t.val, cursor, 1404, t.min_x, 0);
            } else if (t.kind == TokKind::sep) {
                box(cursor + 12, 1404, 6, 6, 0);
            } else {
                const int digits_w = t.val >= 10 ? 36 : 18;
                number(t.val, cursor + digits_w / 2, 1404, 18, 0);
            }
            cursor += t.w;
        }
        if (!has_custom_body) {
            box(600, 1492, 1040, 44, 1);
            quote_blit(quotes, date.tm_mon, 600, 1492, 5);
        }
    }

    void countdown(int delta, const uint8_t *headers = nullptr) const
    {
        if (headers) {
            box(600, 186, int(kAnnivHeaderW), int(kAnnivHeaderH), 1);
            blit_1bpp(headers + size_t(delta < 0 ? 1 : 0) * kAnnivHeaderBytes,
                      int(kAnnivHeaderW), int(kAnnivHeaderH), 600, 186, 0);
        }
        box(600, 728, 940, 440, 1);
        const int days = abs(delta);
        const int width = days > 9999 ? 164 : days > 999 ? 208 : 264;
        const bool draw_plus = !headers && delta < 0;
        const int center = draw_plus ? 670 : 600;
        if (draw_plus) {
            box(220, 728, 110, 22, 5);
            box(220, 728, 22, 110, 5);
        }
        number(days, center, 728, width, delta < 0 ? 5 : 3);
    }
};
}  // namespace

size_t widget_json_offset(const uint8_t *data, size_t size)
{
    if (!data || size <= kWidgetPrefix || size > kWidgetLimit) return 0;
    if (!memcmp(data, "LFW1", 4)) return kWidgetPrefix;
    if (!memcmp(data, "LFW3", 4)) {
        return (size > kAnnivPrefixBytes && size - kAnnivPrefixBytes <= 4096) ? kAnnivPrefixBytes : 0;
    }
    if (!memcmp(data, "LFW2", 4)) {
        if (size <= kCalHeaderBytes) return 0;
        const uint8_t *hdr = data + kWidgetPrefix + kCalAtlasBytes + kCalQuotesBytes;
        const size_t day_count = size_t(hdr[2]) | (size_t(hdr[3]) << 8);
        if (!day_count || day_count > kCalMaxDays) return 0;
        const size_t offset = kCalHeaderBytes + day_count * kCalDayBytes;
        return (size > offset && size - offset <= 4096) ? offset : 0;
    }
    return 0;
}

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
    const size_t offset = widget_json_offset(data, size);
    if (!type || !offset) return false;
    if (!memcmp(data, "LFW2", 4)) {
        if (strcmp(type, "calendar")) return false;
        const uint8_t *hdr = data + kWidgetPrefix + kCalAtlasBytes + kCalQuotesBytes;
        const int start_day = int(hdr[0]) | (int(hdr[1]) << 8);
        if (start_day < 20089 || start_day >= 47482) return false;
    } else if (!memcmp(data, "LFW3", 4) && strcmp(type, "countdown")) {
        return false;
    }
    const char *json = reinterpret_cast<const char *>(data + offset);
    const char *end = nullptr;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
        cJSON_ParseWithLengthOpts(json, size - offset, &end, false), cJSON_Delete);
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
    const size_t offset = widget_json_offset(data.get(), size);
    if (!offset) return;
    Sheet sheet{pixels, data.get() + 4};
    if (!strcmp(name, "LF-calendar.bin")) {
        if (!memcmp(data.get(), "LFW2", 4)) {
            char *json = reinterpret_cast<char *>(data.get() + offset);
            std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
                cJSON_ParseWithLength(json, size - offset), cJSON_Delete);
            auto *body = root ? cJSON_GetObjectItemCaseSensitive(root.get(), "body") : nullptr;
            bool has_custom_body = false;
            if (cJSON_IsString(body)) {
                for (const char *p = body->valuestring; *p; ++p) {
                    if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
                        has_custom_body = true;
                        break;
                    }
                }
            }
            sheet.calendar_v2(today, data.get(), has_custom_body);
        } else {
            sheet.calendar(today);
        }
    } else {
        char *json = reinterpret_cast<char *>(data.get() + offset);
        std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
            cJSON_ParseWithLength(json, size - offset), cJSON_Delete);
        auto *target = cJSON_GetObjectItemCaseSensitive(root.get(), "target");
        const uint8_t *headers = !memcmp(data.get(), "LFW3", 4) ? (data.get() + kWidgetPrefix) : nullptr;
        if (cJSON_IsNumber(target)) sheet.countdown(target->valueint - today, headers);
    }
}
