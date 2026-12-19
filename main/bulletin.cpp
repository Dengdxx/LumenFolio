#include "bulletin.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {
enum Ink : uint8_t { Black = 0, White = 1, Yellow = 2, Red = 3, Blue = 5, Green = 6 };

const char *condition(int code)
{
    if (code == 100 || code == 150) return "晴";
    if (code == 102 || code == 152) return "少云";
    if (code == 104) return "阴";
    if (code < 200) return "多云";
    if (code == 302 || code == 303 || code == 304) return "雷阵雨";
    if (code == 300 || code == 301 || code == 350 || code == 351) return "阵雨";
    if (code == 305 || code == 309) return "小雨";
    if (code == 306) return "中雨";
    if (code == 307 || code == 308) return "大雨";
    if (code >= 310 && code <= 312) return "暴雨";
    if (code >= 300 && code < 400) return "雨";
    if (code >= 404 && code <= 406) return "雨夹雪";
    if (code >= 400 && code < 500) return "雪";
    if (code == 502 || (code >= 511 && code <= 513)) return "霾";
    if (code >= 503 && code <= 508) return "沙尘";
    if (code >= 500 && code < 600) return "雾";
    return "其他";
}

/** @brief 只保留半字节帧和小型点阵字库，避免分配 RGB 中间画布。 */
struct Canvas {
    uint8_t *pixels;
    const uint8_t *font;

    void dot(int x, int y, Ink ink)
    {
        if (unsigned(x) >= 1200 || unsigned(y) >= 1600) return;
        auto &v = pixels[y * 600 + x / 2];
        v = x % 2 ? (v & 0xf0) | ink : (v & 15) | (ink << 4);
    }
    void rect(int x, int y, int w, int h, Ink ink)
    {
        for (int row = y; row < y + h; ++row)
            for (int col = x; col < x + w; ++col) dot(col, row, ink);
    }
    void disk(int x, int y, int r, Ink ink)
    {
        for (int j = -r; j <= r; ++j) {
            int half = int(sqrtf(float(r * r - j * j)));
            rect(x - half, y + j, 2 * half + 1, 1, ink);
        }
    }
    void line(int x, int y, int a, int b, int r, Ink ink)
    {
        int n = std::max({abs(a - x), abs(b - y), 1});
        for (int i = 0; i <= n; ++i) disk(x + (a - x) * i / n, y + (b - y) * i / n, r, ink);
    }
    // 字库为计数加定长记录，每条为四字节 UTF-8 键、字宽、64×64 单色位图。
    int text(int x, int y, const char *str, int size, Ink ink, bool paint = true)
    {
        const int start = x;
        while (*str) {
            const auto lead = static_cast<uint8_t>(*str);
            int n = lead < 128 ? 1 : lead < 224 ? 2 : 3;
            const uint8_t *g = font + 1;
            for (int i = 0; i < font[0]; ++i, g += 517) {
                if (memcmp(g, str, n)) continue;
                const int width = g[4] * size / 64;
                if (paint) for (int j = 0; j < size; ++j) {
                    const auto *row = g + 5 + j * 64 / size * 8;
                    for (int k = 0; k < width; ++k) {
                        int col = k * 64 / size;
                        if (row[col / 8] & (128 >> (col % 8))) dot(x + k, y + j, ink);
                    }
                }
                x += width;
                break;
            }
            str += n;
        }
        return x - start;
    }
    void center(int x, int y, const char *str, int size, Ink ink = Black)
    {
        text(x - text(0, 0, str, size, ink, false) / 2, y, str, size, ink);
    }
    void bitmap(int x, int y, const CityLabelBitmap &label, Ink ink = Black)
    {
        if (label.pixels == nullptr || label.width <= 0 || label.height <= 0) return;
        const int row_bytes = (label.width + 7) / 8;
        for (int row = 0; row < label.height; ++row) {
            for (int col = 0; col < label.width; ++col) {
                const uint8_t byte = label.pixels[row * row_bytes + col / 8];
                if (byte & (0x80 >> (col % 8))) dot(x + col, y + row, ink);
            }
        }
    }
    void round_rect(int x, int y, int w, int h, int r, Ink ink)
    {
        rect(x + r, y, w - 2 * r, h, ink);
        rect(x, y + r, w, h - 2 * r, ink);
        disk(x + r, y + r, r, ink);
        disk(x + w - 1 - r, y + r, r, ink);
        disk(x + r, y + h - 1 - r, r, ink);
        disk(x + w - 1 - r, y + h - 1 - r, r, ink);
    }
    /** @brief 绘制固定在标题左侧的和风天气风格徽标（蓝底圆角方块 + 暖阳 + 白云）。 */
    void qweather_logo(int cx, int cy)
    {
        round_rect(cx - 34, cy - 34, 68, 68, 15, Blue);
        disk(cx + 10, cy - 9, 13, Yellow);
        for (int pass : {0, 1}) {
            const Ink ink = pass ? White : Blue;
            const int pad = pass ? 0 : 3;
            disk(cx - 11, cy + 9, 11 + pad, ink);
            disk(cx + 1, cy + 3, 14 + pad, ink);
            disk(cx + 13, cy + 10, 10 + pad, ink);
            rect(cx - 11, cy + 9, 24, 12 + pad, ink);
        }
    }
    void icon(int cx, int cy, int code, int r)
    {
        const bool clear = code == 100 || code == 150;
        const bool night = code >= 150 && code <= 153;
        if (code < 200 && code != 104) {
            const int x = clear ? cx : cx + r / 3;
            const int y = clear ? cy : cy - r / 3;
            const int a = clear ? r * 3 / 5 : r * 2 / 5;
            if (!night) for (int i = 0; i < 12; ++i) {
                float t = 0.5235988f * i;
                line(x + int(cosf(t) * a * 1.25f), y + int(sinf(t) * a * 1.25f),
                     x + int(cosf(t) * a * 1.56f), y + int(sinf(t) * a * 1.56f), std::max(2, r / 24), Black);
            }
            disk(x, y, a, Black);
            disk(x, y, a - std::max(3, r / 18), Yellow);
            if (night) disk(x + a / 2, y - a / 2, a * 4 / 5, White);
            if (clear) return;
        }
        const int y = cy + (code >= 300 ? -r / 8 : r / 4);
        for (int i : {0, std::max(3, r / 16)}) {
            Ink ink = i ? White : Black;
            disk(cx - r / 2, y, r * 2 / 5 - i, ink);
            disk(cx + r / 2, y, r * 2 / 5 - i, ink);
            disk(cx, y - r / 4, r * 3 / 5 - i, ink);
            rect(cx - r / 2, y, r, r * 2 / 5 - i, ink);
        }
        if (code >= 300 && code < 600) for (int j = -1; j <= 1; ++j) {
            const int x = cx + j * r / 2;
            if (code < 400) line(x, cy + r / 2, x - r / 8, cy + 4 * r / 5, std::max(2, r / 20), Blue);
            else if (code < 500) disk(x, cy + 2 * r / 3, r / 11, Blue);
            else {
                const int half = j == 0 ? r * 4 / 5 : r * 3 / 5;
                const int row = cy + r * (9 + j * 3) / 14;
                line(cx - half, row, cx + half, row, std::max(2, r / 28), Black);
            }
        }
    }
};
}  // namespace

void draw_storage_notice(uint8_t *pixels, bool mounted)
{
    extern const uint8_t font[] asm("_binary_bulletin_font_bin_start");
    memset(pixels, 0x11, 1200 * 1600 / 2);
    Canvas c{pixels, font};
    c.round_rect(480, 490, 240, 280, 28, Black);
    c.round_rect(492, 502, 216, 256, 16, White);
    for (int x = 520; x <= 660; x += 35) c.rect(x, 530, 20, 60, Yellow);
    c.center(600, 620, "SD", 90);
    c.center(600, 850, mounted ? "No photos available" : "SD card unavailable", 72);
    c.center(600, 970, mounted ? "Add a photo in LumenFolio" : "Reinsert the card and restart", 46, Blue);
}

void draw_bulletin(uint8_t *pixels, const Bulletin &b, const uint8_t *font,
                   const CityLabelBitmap *city_label)
{
    memset(pixels, 0x11, 960000);
    Canvas c{pixels, font};
    // 内置点阵字库在 35px 时的实心高度为 29px，与 30px 城市位图一致。
    constexpr int kFooterTextSize = 35;
    constexpr int kFooterSourceY = 1531;
    constexpr int kFooterRight = 1144;
    constexpr int kCityBitmapRightPadding = 6;
    char s[128];
    c.qweather_logo(90, 78);
    c.text(146, 44, "天气播报", 68, Black);
    snprintf(s, sizeof(s), "更新时间 %s", b.stamp[0] ? b.stamp : "尚未更新");
    const int stamp_size = c.text(0, 0, s, 42, Black, false) > 720 ? 34 : 42;
    const int stamp_w = c.text(0, 0, s, stamp_size, Black, false);
    c.text(1144 - stamp_w, 58 + (42 - stamp_size) / 2, s, stamp_size, Black);
    // 标题、室内、趋势和明日共用同一组版心与细分隔线。
    for (int y : {136, 657, 807, 1320, 1504}) c.rect(56, y, 1088, 4, Black);
    c.icon(317, 361, b.code, 188);
    snprintf(s, sizeof(s), "%d°", b.temperature);
    c.center(844, 150, s, b.temperature <= -10 ? 218 : 258);
    c.center(837, 424, condition(b.code), 82, Blue);
    snprintf(s, sizeof(s), "今日  %d° / %d°     体感  %d°     湿度  %d%%     风力  %d 级", b.todayLow, b.todayHigh, b.feels, b.humidity, b.wind);
    c.center(600, 576, s, c.text(0, 0, s, 43, Black, false) > 1088 ? 38 : 43);
    c.text(56, 704, "室内", 58, Black);
    if (b.indoor) snprintf(s, sizeof(s), "%.1f°C   /   %.0f%%", b.roomTemperature, b.roomHumidity);
    else strcpy(s, "--°C   /   --%");
    c.center(496, 692, s, 76);
    c.text(825, 708, "电量", 48, Black);
    if (b.battery >= 0) snprintf(s, sizeof(s), "%d%%", b.battery); else strcpy(s, "--");
    c.center(1044, 700, s, 64, Green);
    snprintf(s, sizeof(s), "未来 %d 小时", b.hours);
    c.text(56, 847, s, 58, Black);
    c.text(924, 860, "降水概率", 40, Blue);
    int low = 100, high = -100;
    for (int i = 0; i < b.hours; ++i) {
        low = std::min(low, b.forecast[i].temperature);
        high = std::max(high, b.forecast[i].temperature);
    }
    if (b.hours > 0) {
        int px[24] = {}, py[24] = {};
        // 六个等宽时间列显示实际小时，其余小时参与绘制区间内折线。
        auto sample = [&](int index) { return (index * (b.hours - 1) + 2) / 5; };
        int mark = 0;
        for (int i = 0; i < b.hours && i < 24; ++i) {
            const auto &h = b.forecast[i];
            const int left = std::max(mark - 1, 0);
            int x = 136 + left * 928 / 5;
            if (mark) x += (i - sample(left)) * 928 / (5 * (sample(mark) - sample(left)));
            int y = 1018 - (2 * h.temperature - high - low) * 58 / std::max(4, high - low);
            px[i] = x;
            py[i] = y;
            if (i != sample(mark)) continue;
            ++mark;
        }
        // 折线统一放在底层，再绘圆点与温度标注，防止后段折线遮挡前一个圆点。
        for (int i = 1; i < b.hours && i < 24; ++i) {
            c.line(px[i - 1], py[i - 1], px[i], py[i], 4, Green);
        }
        mark = 0;
        for (int i = 0; i < b.hours && i < 24; ++i) {
            c.disk(px[i], py[i], 9, Black);
            if (i != sample(mark)) continue;
            ++mark;
            snprintf(s, sizeof(s), "%d°", b.forecast[i].temperature);
            c.center(px[i], py[i] - 54, s, 42);
        }
        for (int i = 0; i < 6; ++i) {
            const auto &h = b.forecast[sample(i)];
            int x = 136 + i * 928 / 5;
            snprintf(s, sizeof(s), "%02d:00", h.hour);
            c.center(x, 1101, s, 38);
            c.icon(x, 1194, h.code, 44);
            if (h.rain < 0) strcpy(s, "--"); else snprintf(s, sizeof(s), "%d%%", h.rain);
            c.center(x, 1250, s, 38, Blue);
        }
    }
    c.text(56, 1383, "明日", 58, Black);
    c.icon(309, 1412, b.tomorrowCode, 64);
    c.text(418, 1383, condition(b.tomorrowCode), 60, Blue);
    snprintf(s, sizeof(s), "%d° / %d°", b.tomorrowLow, b.tomorrowHigh);
    c.center(919, 1371, s, c.text(0, 0, s, 80, Black, false) > 456 ? 66 : 80, Black);
    const char *src = "数据来源：和风天气";
    c.text(56, kFooterSourceY, src, kFooterTextSize, Black);
    if (city_label != nullptr && city_label->pixels != nullptr) {
        c.bitmap(kFooterRight + kCityBitmapRightPadding - city_label->width, 1528, *city_label, Black);
    }
}
