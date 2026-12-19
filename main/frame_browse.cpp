#include "app.h"
#include "request_auth.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>

#include "board_sd.h"
#include "playlist.h"
#include "cJSON.h"
#include "epd_frame.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "miniz.h"
#include "ota_service.h"
#include "storage_name.h"
#include "transfer_light.h"
#include "weather.h"
#include "widget.h"
#include <sys/time.h>

namespace {

enum class frame_source { invalid, sd };

void escape_json(char *out, const char *value);

// 仅同步 HTTP 处理函数访问，异步缩略图任务使用独立缓冲。
struct BrowseBuffers {
    board_sd_frame_page page;
    uint8_t chunk[4096];
};
BrowseBuffers *s_browse = nullptr;
std::atomic<int> s_thumb_outstanding{0};

/** @brief 在一次有效的画面浏览请求中暂停自动深睡，所有返回路径都会恢复空闲计时。 */
class FrameTransfer {
public:
    FrameTransfer() { app_frame_transfer_begin(); }
    ~FrameTransfer() { app_frame_transfer_end(); }
};

class StorageMaintenance {
public:
    bool begin() { active = app_storage_maintenance_begin(); return active; }
    ~StorageMaintenance()
    {
        if (active) app_storage_maintenance_end();
    }

private:
    bool active = false;
};

constexpr size_t kThumbDefaultScale = 10;

// 与小程序 dither.js 实测校准后的纸白归一化六色保持一致。
constexpr uint8_t kThumbInks[16][3] = {
    {45, 43, 85}, {245, 245, 240}, {255, 201, 6}, {222, 82, 64}, {}, {96, 126, 203}, {148, 158, 90},
};
constexpr int8_t kInkOrdinal[16] = {0, 1, 2, 3, -1, 4, 5, -1, -1, -1, -1, -1, -1, -1, -1, -1};
constexpr uint8_t kOrdinalInk[6] = {0, 1, 2, 3, 5, 6};

struct ThumbPair {
    uint16_t r, g, b;
    bool valid;
};

struct ThumbTables {
    ThumbPair pair[256];
    uint16_t palette[126];
    uint8_t lut[6][6][6][6];

    constexpr ThumbTables() : pair{}, palette{}, lut{}
    {
        for (size_t byte = 0; byte < 256; ++byte) {
            const auto &hi = kThumbInks[byte >> 4];
            const auto &lo = kThumbInks[byte & 0xf];
            pair[byte] = {
                static_cast<uint16_t>(hi[0] + lo[0]),
                static_cast<uint16_t>(hi[1] + lo[1]),
                static_cast<uint16_t>(hi[2] + lo[2]),
                hi[0] != 0 && lo[0] != 0,
            };
        }
        uint8_t count = 0;
        uint8_t canon[6][6][6][6] = {};
        for (int a = 0; a < 6; ++a) {
            for (int b = a; b < 6; ++b) {
                for (int c = b; c < 6; ++c) {
                    for (int d = c; d < 6; ++d) {
                        const auto &ia = kThumbInks[kOrdinalInk[a]];
                        const auto &ib = kThumbInks[kOrdinalInk[b]];
                        const auto &ic = kThumbInks[kOrdinalInk[c]];
                        const auto &id = kThumbInks[kOrdinalInk[d]];
                        const unsigned r = (ia[0] + ib[0] + ic[0] + id[0] + 2) >> 2;
                        const unsigned g = (ia[1] + ib[1] + ic[1] + id[1] + 2) >> 2;
                        const unsigned bl = (ia[2] + ib[2] + ic[2] + id[2] + 2) >> 2;
                        palette[count] = static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (bl >> 3));
                        canon[a][b][c][d] = count++;
                    }
                }
            }
        }
        for (int a = 0; a < 6; ++a) {
            for (int b = 0; b < 6; ++b) {
                for (int c = 0; c < 6; ++c) {
                    for (int d = 0; d < 6; ++d) {
                        int s[4] = {a, b, c, d};
                        auto swap2 = [&](int i, int j) {
                            if (s[i] > s[j]) { const int t = s[i]; s[i] = s[j]; s[j] = t; }
                        };
                        swap2(0, 1); swap2(2, 3); swap2(0, 2); swap2(1, 3); swap2(1, 2);
                        lut[a][b][c][d] = canon[s[0]][s[1]][s[2]][s[3]];
                    }
                }
            }
        }
    }
};

const ThumbTables kThumbTables;

size_t packbits_row(const uint8_t *src, size_t len, uint8_t *dst)
{
    size_t i = 0, out = 0;
    while (i < len) {
        size_t run = 1;
        while (i + run < len && run < 128 && src[i + run] == src[i]) ++run;
        if (run >= 3) {
            dst[out++] = static_cast<uint8_t>(257 - run);
            dst[out++] = src[i];
            i += run;
            continue;
        }
        const size_t lit_start = i;
        size_t lit = 0;
        while (i + lit < len && lit < 128) {
            if (i + lit + 2 < len && src[i + lit] == src[i + lit + 1] && src[i + lit] == src[i + lit + 2]) {
                break;
            }
            ++lit;
        }
        if (lit == 0) lit = 1;
        dst[out++] = static_cast<uint8_t>(lit - 1);
        memcpy(dst + out, src + lit_start, lit);
        out += lit;
        i += lit;
    }
    return out;
}

enum class thumb_format : uint8_t { raw, rle, lth2, lth3 };

bool compress_thumb(const uint8_t *src, size_t bytes, uint8_t *dst, size_t &capacity)
{
    auto *comp = static_cast<tdefl_compressor *>(
        heap_caps_malloc(sizeof(tdefl_compressor), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!comp) return false;
    size_t consumed = bytes;
    tdefl_init(comp, nullptr, nullptr, TDEFL_WRITE_ZLIB_HEADER | TDEFL_GREEDY_PARSING_FLAG | 8);
    const auto status = tdefl_compress(comp, src, &consumed, dst, &capacity, TDEFL_FINISH);
    heap_caps_free(comp);
    return status == TDEFL_STATUS_DONE && consumed == bytes;
}

size_t write_thumb_palette_header(uint8_t *out, char version, uint16_t width, uint16_t height)
{
    out[0] = 'L'; out[1] = 'T'; out[2] = 'H'; out[3] = version;
    out[4] = static_cast<uint8_t>(width & 0xff);
    out[5] = static_cast<uint8_t>(width >> 8);
    out[6] = static_cast<uint8_t>(height & 0xff);
    out[7] = static_cast<uint8_t>(height >> 8);
    size_t pos = 8;
    for (size_t i = 0; i < 126; ++i) {
        const uint16_t rgb = kThumbTables.palette[i];
        out[pos++] = static_cast<uint8_t>(rgb);
        out[pos++] = static_cast<uint8_t>(rgb >> 8);
    }
    return pos;
}

bool thumb_row_indices(const uint8_t *frame, size_t y, uint8_t *row_idx)
{
    constexpr size_t width = EPD_FRAME_WIDTH / 2;
    constexpr size_t row_bytes = EPD_FRAME_WIDTH / 2;
    const uint8_t *top = frame + (y * 2) * row_bytes;
    const uint8_t *bot = top + row_bytes;
    for (size_t x = 0; x < width; ++x) {
        const uint8_t b0 = top[x];
        const uint8_t b1 = bot[x];
        const int8_t k0 = kInkOrdinal[b0 >> 4];
        const int8_t k1 = kInkOrdinal[b0 & 0xf];
        const int8_t k2 = kInkOrdinal[b1 >> 4];
        const int8_t k3 = kInkOrdinal[b1 & 0xf];
        if ((k0 | k1 | k2 | k3) < 0) return false;
        row_idx[x] = kThumbTables.lut[k0][k1][k2][k3];
    }
    return true;
}

/** @brief 针对 scale=2 输出无损调色板 + PackBits 压缩流（LTH1），体积通常仅为原 RGB565 的 10%~50%。 */
bool make_thumbnail_rle(const uint8_t *frame, uint8_t *out, size_t *out_bytes)
{
    constexpr size_t width = EPD_FRAME_WIDTH / 2;
    constexpr size_t height = EPD_FRAME_HEIGHT / 2;

    size_t pos = write_thumb_palette_header(out, '1', width, height);
    uint8_t row_idx[width];
    for (size_t y = 0; y < height; ++y) {
        if (!thumb_row_indices(frame, y, row_idx)) return false;
        pos += packbits_row(row_idx, width, out + pos);
    }
    *out_bytes = pos;
    return true;
}

/** @brief 针对 scale=2 输出无损 126 色调色板 + zlib 压缩索引流（LTH2），失败或超界时回退 LTH1。 */
bool make_thumbnail_lth2(const uint8_t *frame, uint8_t *out, size_t *out_bytes)
{
    constexpr size_t width = EPD_FRAME_WIDTH / 2;
    constexpr size_t height = EPD_FRAME_HEIGHT / 2;
    constexpr size_t pixel_count = width * height;
    constexpr size_t header_bytes = 8 + 126 * 2;
    constexpr size_t max_zbytes = EPD_FRAME_PIXEL_BYTES - pixel_count - header_bytes;

    // 复用 scratch 空间（960 KB）：前 480 KB 写 LTH2 头+zlib 负载，后 480 KB 暂存索引表，互不重叠。
    uint8_t *indices = out + (EPD_FRAME_PIXEL_BYTES - pixel_count);
    for (size_t y = 0; y < height; ++y) {
        if (!thumb_row_indices(frame, y, indices + y * width)) return false;
    }

    write_thumb_palette_header(out, '2', width, height);
    size_t out_len = max_zbytes;
    if (compress_thumb(indices, pixel_count, out + header_bytes, out_len)) {
        *out_bytes = header_bytes + out_len;
        return true;
    }
    return make_thumbnail_rle(frame, out, out_bytes);
}

/** @brief 将每块 scale×scale 的墨水近似色平均，保留抖动混色，输出行优先小端 RGB565。 */
bool make_thumbnail(const uint8_t *frame, uint8_t *out, size_t scale)
{
    const size_t width = EPD_FRAME_WIDTH / scale;
    const size_t height = EPD_FRAME_HEIGHT / scale;
    if (scale == 2) {
        constexpr size_t row_bytes = EPD_FRAME_WIDTH / 2;
        for (size_t y = 0; y < height; ++y) {
            const uint8_t *top = frame + (y * 2) * row_bytes;
            const uint8_t *bot = top + row_bytes;
            for (size_t x = 0; x < width; ++x) {
                const auto &a = kThumbTables.pair[top[x]];
                const auto &b = kThumbTables.pair[bot[x]];
                if (!a.valid || !b.valid) return false;
                const unsigned r = (a.r + b.r + 2) >> 2;
                const unsigned g = (a.g + b.g + 2) >> 2;
                const unsigned c_b = (a.b + b.b + 2) >> 2;
                const uint16_t rgb = ((r >> 3) << 11) | ((g >> 2) << 5) | (c_b >> 3);
                *out++ = static_cast<uint8_t>(rgb);
                *out++ = static_cast<uint8_t>(rgb >> 8);
            }
        }
        return true;
    }
    const unsigned area = scale * scale;
    for (size_t y = 0; y < height; ++y) {
        for (size_t x = 0; x < width; ++x) {
            unsigned red = 0, green = 0, blue = 0;
            for (size_t row = 0; row < scale; ++row) {
                const uint8_t *pixels = frame + ((y * scale + row) * EPD_FRAME_WIDTH + x * scale) / 2;
                for (size_t i = 0; i < scale / 2; ++i) {
                    const auto &hi = kThumbInks[pixels[i] >> 4];
                    const auto &lo = kThumbInks[pixels[i] & 0xf];
                    if (hi[0] == 0 || lo[0] == 0) {
                        return false;
                    }
                    red += hi[0] + lo[0];
                    green += hi[1] + lo[1];
                    blue += hi[2] + lo[2];
                }
            }
            const unsigned r = (red + area / 2) / area;
            const unsigned g = (green + area / 2) / area;
            const unsigned b = (blue + area / 2) / area;
            const uint16_t rgb = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
            *out++ = static_cast<uint8_t>(rgb);
            *out++ = static_cast<uint8_t>(rgb >> 8);
        }
    }
    return true;
}

// LTH3 仅用于 60×80 封面。分离亮度相近的绿色和两个色差，再按行差分。
// 原图、差分和压缩结果分区复用解码工作区，压缩失败或无收益时保留 RGB565。
void compress_cover(uint8_t *scratch, size_t &bytes)
{
    constexpr size_t width = EPD_FRAME_WIDTH / 20;
    constexpr size_t count = width * (EPD_FRAME_HEIGHT / 20);
    constexpr size_t raw = count * 2;
    static_assert(raw * 2 + count * 3 <= EPD_FRAME_PIXEL_BYTES);
    uint8_t *delta = scratch + raw;
    uint8_t *encoded = delta + count * 3;
    int prev_green = 0, prev_red = 0, prev_blue = 0;
    for (size_t i = 0; i < count; ++i) {
        if (i % width == 0) prev_green = prev_red = prev_blue = 0;
        const int pixel = scratch[i * 2] | (scratch[i * 2 + 1] << 8);
        const int green = (pixel >> 5) & 63;
        const int red = (pixel >> 11) - (green >> 1);
        const int blue = (pixel & 31) - (green >> 1);
        delta[i] = static_cast<uint8_t>(green - prev_green);
        delta[count + i] = static_cast<uint8_t>(red - prev_red);
        delta[count * 2 + i] = static_cast<uint8_t>(blue - prev_blue);
        prev_green = green;
        prev_red = red;
        prev_blue = blue;
    }
    size_t length = raw - 5;
    if (compress_thumb(delta, count * 3, encoded, length)) {
        memcpy(scratch, "LTH3", 4);
        memcpy(scratch + 4, encoded, length);
        bytes = length + 4;
    }
}

int hex_digit(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/** @brief 解开 URL 查询参数，拒绝非法转义和会截断文件名的 NUL。 */
bool decode_id(char *id)
{
    char *out = id;
    for (const char *in = id; *in; ++in) {
        if (*in == '%') {
            if (!in[1] || !in[2]) return false;
            const int high = hex_digit(in[1]), low = hex_digit(in[2]);
            if (high < 0 || low < 0 || (high == 0 && low == 0)) return false;
            *out++ = static_cast<char>(high * 16 + low);
            in += 2;
        } else {
            *out++ = *in == '+' ? ' ' : *in;
        }
    }
    *out = '\0';
    return out != id;
}

using encoded_id = char[BOARD_SD_FRAME_NAME_BYTES * 3];

struct page_query {
    int limit;
    encoded_id after;
};

/** @brief SD 分页参数。未传 limit 时沿用原列表协议。 */
bool parse_page(const char *query, page_query &page)
{
    char limit[3];
    const esp_err_t limit_status = httpd_query_key_value(query, "limit", limit, sizeof(limit));
    const esp_err_t after_status = httpd_query_key_value(query, "after", page.after, sizeof(page.after));
    if (limit_status == ESP_ERR_NOT_FOUND) {
        return after_status == ESP_ERR_NOT_FOUND;
    }
    if (limit_status != ESP_OK || (after_status != ESP_OK && after_status != ESP_ERR_NOT_FOUND)) {
        return false;
    }
    for (const char *digit = limit; *digit; ++digit) {
        if (*digit < '0' || *digit > '9') return false;
        page.limit = page.limit * 10 + (*digit - '0');
    }
    return page.limit >= 1 && page.limit <= BOARD_SD_MAX_FRAMES &&
           (after_status == ESP_ERR_NOT_FOUND || page.after[0] == '\0' || decode_id(page.after));
}

frame_source query_source(const char *query)
{
    char source[16];
    if (httpd_query_key_value(query, "source", source, sizeof(source)) != ESP_OK) return frame_source::invalid;
    if (strcmp(source, "sd") == 0) return frame_source::sd;
    return frame_source::invalid;
}

bool query_frame_id(const char *query, encoded_id &id)
{
    return httpd_query_key_value(query, "id", id, sizeof(id)) == ESP_OK && decode_id(id);
}

frame_source parse_query(httpd_req_t *request, encoded_id *id = nullptr, page_query *page = nullptr)
{
    char query[sizeof(encoded_id) + 40];
    if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
        (id != nullptr && !query_frame_id(query, *id))) {
        return frame_source::invalid;
    }
    const auto source = query_source(query);
    if (source == frame_source::sd && page != nullptr && !parse_page(query, *page)) return frame_source::invalid;
    return source;
}

esp_err_t send_text(httpd_req_t *request, const char *status, const char *message)
{
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(request, message);
}

esp_err_t send_maintenance_busy(httpd_req_t *request)
{
    httpd_resp_set_hdr(request, "Connection", "close");
    return send_text(request, "409 Conflict", "相框正在维护存储，请稍后重试\n");
}

/** @brief 接收定长帧的一个片段，超时或断开时放弃这次上传。 */
esp_err_t receive_exact(httpd_req_t *request, uint8_t *data, size_t size, bool frame_body = false)
{
    const size_t total = size;
    const int64_t start = esp_timer_get_time();
    // Allow two additional 10 s receive windows for a stalled frame, within the client timeout.
    unsigned retries = 0;
    while (size != 0) {
        if (frame_body && esp_timer_get_time() - start >= 150000000LL) return ESP_ERR_TIMEOUT;
        const int received = httpd_req_recv(request, reinterpret_cast<char *>(data), size);
        if (received <= 0) {
            ESP_LOGW("frame-rx", "read=%d received=%zu/%zu elapsed=%lldms", received,
                     total - size, total, (esp_timer_get_time() - start) / 1000);
            if (received != HTTPD_SOCK_ERR_TIMEOUT) return ESP_ERR_INVALID_RESPONSE;
            if (!frame_body || retries >= 2) return ESP_ERR_TIMEOUT;
            ++retries;
            continue;
        }
        data += received;
        size -= static_cast<size_t>(received);
    }
    return ESP_OK;
}

bool parse_size(const char *text, size_t *value)
{
    if (text == nullptr || *text == '\0') return false;
    size_t parsed = 0;
    for (const char *digit = text; *digit != '\0'; ++digit) {
        if (*digit < '0' || *digit > '9') return false;
        const size_t next = parsed * 10 + static_cast<size_t>(*digit - '0');
        if (next < parsed) return false;
        parsed = next;
    }
    *value = parsed;
    return true;
}

/**
 * @brief 跳过 wx.uploadFile 的 multipart 头，停在第一个文件字节并保留已预读的帧前缀。
 *
 * 小程序只上传一个名为 frame 的文件，所以在首个空行前最多读 1 KiB；
 * 之后用自定义 X-Lumen-Frame-Bytes 精确读取帧体，避免逐字节接收拖慢连接。
 */
bool receive_multipart_prefix(httpd_req_t *request, size_t *consumed, uint8_t *tail, size_t tail_cap,
                              size_t *tail_bytes)
{
    char prefix[1024];
    size_t used = 0;
    *tail_bytes = 0;
    while (used < sizeof(prefix)) {
        const size_t space = sizeof(prefix) - used;
        const size_t want = space < 512 ? space : 512;
        const int received = httpd_req_recv(request, prefix + used, want);
        if (received <= 0) return false;
        const size_t scan_start = used >= 3 ? used - 3 : 0;
        used += static_cast<size_t>(received);
        for (size_t i = scan_start; i + 4 <= used; ++i) {
            if (memcmp(prefix + i, "\r\n\r\n", 4) == 0) {
                const size_t head_bytes = i + 4;
                const size_t extra = used - head_bytes;
                if (extra > tail_cap) return false;
                if (extra > 0) memcpy(tail, prefix + head_bytes, extra);
                *consumed = head_bytes;
                *tail_bytes = extra;
                return true;
            }
        }
    }
    return false;
}

void drain_request(httpd_req_t *request, size_t remaining)
{
    auto &chunk = s_browse->chunk;
    while (remaining != 0) {
        const size_t bytes = remaining < sizeof(chunk) ? remaining : sizeof(chunk);
        const int received = httpd_req_recv(request, reinterpret_cast<char *>(chunk), bytes);
        if (received <= 0) return;
        remaining -= static_cast<size_t>(received);
    }
}

esp_err_t read_uploaded_frame(void *context, size_t offset, uint8_t *data, size_t size)
{
    memcpy(data, static_cast<const uint8_t *>(context) + offset, size);
    return ESP_OK;
}

/** @brief 校验整帧、压缩校验和及六色色码后才提交到 SD，验证缓冲与显示任务隔离。 */
esp_err_t save_sd_upload(httpd_req_t *request, const char *name, const uint8_t *prefetched, size_t prefetched_bytes,
                         const epd_frame_info_t &info, size_t bytes)
{
    const size_t scratch = info.compressed ? 2 * EPD_FRAME_PIXEL_BYTES : 0;
    auto *frame = static_cast<uint8_t *>(heap_caps_malloc(bytes + scratch,
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (frame == nullptr) return ESP_ERR_NO_MEM;
    memcpy(frame, prefetched, prefetched_bytes);
    esp_err_t err = receive_exact(request, frame + prefetched_bytes, bytes - prefetched_bytes, true);
    if (err == ESP_OK) {
        uint8_t *pixels = frame + info.header_bytes;
        err = ESP_OK;
        if (info.compressed) {
            pixels = frame + bytes;
            err = epd_frame_decode(read_uploaded_frame, frame, info.frame_bytes, pixels,
                                   pixels + EPD_FRAME_PIXEL_BYTES);
        }
        if (err == ESP_OK) {
            constexpr unsigned ink = 0x6f;  // 0, 1, 2, 3, 5, 6
            for (size_t i = 0; i < EPD_FRAME_PIXEL_BYTES; ++i) {
                if (!(ink & (1u << (pixels[i] >> 4))) || !(ink & (1u << (pixels[i] & 15)))) {
                    err = ESP_ERR_INVALID_RESPONSE;
                    break;
                }
            }
        }
        if (err == ESP_OK) {
            const bool widget = bytes > info.frame_bytes && !board_sd_can_embed_thumb(name);
            if (widget) {
                if (!widget_valid(name, frame + info.frame_bytes, bytes - info.frame_bytes)) {
                    err = ESP_ERR_INVALID_RESPONSE;
                }
            } else if (bytes > info.frame_bytes &&
                       !board_sd_valid_thumb_trailer(frame + info.frame_bytes, bytes - info.frame_bytes)) {
                err = ESP_ERR_INVALID_RESPONSE;
            }
            if (err == ESP_OK) {
                err = board_sd_save_frame(name, frame, bytes, widget);
            }
            if (err == ESP_ERR_NO_MEM) err = ESP_ERR_INVALID_SIZE;  // 卡容量，不是 PSRAM。
        }
    }
    free(frame);
    return err;
}

void format_revision(char (&out)[64], uint32_t manufacturer, uint32_t serial,
                     const board_sd_frame_revision &file)
{
    snprintf(out, sizeof(out), "%" PRIx32 ":%" PRIx32 ":%zu:%" PRId64,
             manufacturer, serial, file.bytes, file.modified);
}

/** @brief 接收并校验完整帧，保存至 SD 后返回送屏回执。 */
esp_err_t upload_frame(httpd_req_t *request, const char *sd_name, bool widget = false)
{
    if (httpd_req_get_hdr_value_len(request, "Transfer-Encoding") || !request->content_len) {
        return send_text(request, "411 Length Required", "需要固定的 Content-Length，不接受分块传输\n");
    }
    // 微信开发者工具生成的 multipart 边界可让完整 Content-Type 超过 64 字节。
    char type[128] = {};
    if (httpd_req_get_hdr_value_str(request, "Content-Type", type, sizeof(type)) != ESP_OK ||
        (strcmp(type, "application/octet-stream") != 0 && strncmp(type, "multipart/form-data", 19) != 0)) {
        return send_text(request, "415 Unsupported Media Type", "需要原始字节或 multipart 上传\n");
    }
    const bool multipart = strncmp(type, "multipart/form-data", 19) == 0;
    size_t frame_bytes = request->content_len;
    if (multipart) {
        char declared[16] = {};
        if (httpd_req_get_hdr_value_str(request, "X-Lumen-Frame-Bytes", declared, sizeof(declared)) != ESP_OK ||
            !parse_size(declared, &frame_bytes) || frame_bytes >= request->content_len) {
            return send_text(request, "400 Bad Request", "multipart 上传缺少有效帧长度\n");
        }
    }
    constexpr size_t kPhotoExtraLimit = kBoardSdThumbMaxBytes + kBoardSdThumbFooterBytes;
    if (frame_bytes < EPD_FRAME_ZLIB_HEADER_BYTES ||
        frame_bytes > EPD_FRAME_MAX_BYTES + (widget ? kWidgetLimit : kPhotoExtraLimit)) {
        return send_text(request, "413 Content Too Large", "帧长度超出允许范围\n");
    }
    if (!board_sd_mounted()) {
        return send_text(request, "503 Service Unavailable", "SD 卡未挂载\n");
    }
    if (!widget && lumenfolio::storage::system_component_name(sd_name)) {
        return send_text(request, "409 Conflict", "该名称已保留给相框组件\n");
    }

    const TransferLight transfer_light(request);
    const FrameTransfer transfer;
    if (app_storage_maintenance_active()) return send_maintenance_busy(request);
    size_t prefix_bytes = 0;
    uint8_t prefetched[1024] = {};
    size_t prefetched_bytes = 0;
    size_t extra_drained = 0;
    if (multipart) {
        if (!receive_multipart_prefix(request, &prefix_bytes, prefetched, sizeof(prefetched), &prefetched_bytes) ||
            frame_bytes > request->content_len - prefix_bytes) {
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "multipart 帧体不完整");
        }
        if (prefetched_bytes > frame_bytes) {
            // 极短压缩帧的末尾边界可能已随预读进入缓冲，扣减剩余待丢弃字节避免阻塞。
            extra_drained = prefetched_bytes - frame_bytes;
            prefetched_bytes = frame_bytes;
        }
    }
    epd_frame_info_t info = {};
    if (prefetched_bytes < EPD_FRAME_ZLIB_HEADER_BYTES) {
        if (receive_exact(request, prefetched + prefetched_bytes, EPD_FRAME_ZLIB_HEADER_BYTES - prefetched_bytes) != ESP_OK) {
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "没有收到完整帧头");
        }
        prefetched_bytes = EPD_FRAME_ZLIB_HEADER_BYTES;
    }
    if (epd_frame_parse_header(prefetched, EPD_FRAME_ZLIB_HEADER_BYTES, &info) != ESP_OK ||
        (widget ? (info.compressed || frame_bytes <= info.frame_bytes)
                : (frame_bytes < info.frame_bytes ||
                   (frame_bytes > info.frame_bytes &&
                    (!board_sd_can_embed_thumb(sd_name) ||
                     frame_bytes - info.frame_bytes > kBoardSdThumbMaxBytes + kBoardSdThumbFooterBytes))))) {
        return send_text(request, "422 Unprocessable Content", "帧头或帧长度无效\n");
    }
    const int64_t upload_start = esp_timer_get_time();
    const esp_err_t err = save_sd_upload(request, sd_name, prefetched, prefetched_bytes, info, frame_bytes);
    ESP_LOGI("frame-rx", "payload=%zu multipart=%d result=%s elapsed=%lldms", frame_bytes,
             multipart, esp_err_to_name(err), (esp_timer_get_time() - upload_start) / 1000);
    switch (err) {
    case ESP_OK: break;
    case ESP_ERR_INVALID_ARG:
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "帧文件名非法");
    case ESP_ERR_NOT_ALLOWED:
        return send_text(request, "409 Conflict", "SD 卡已有同名文件或目录\n");
    case ESP_ERR_TIMEOUT:
        send_text(request, "408 Request Timeout", "画面接收超时，请检查 Wi-Fi 后重试\n");
        return ESP_FAIL;  // Close the connection with an unread request body.
    case ESP_ERR_INVALID_CRC:
    case ESP_ERR_INVALID_RESPONSE:
        return send_text(request, "422 Unprocessable Content", "帧未收完整或校验失败\n");
    case ESP_ERR_NO_MEM:
        return send_text(request, "503 Service Unavailable", "相框暂时没有足够的解码内存\n");
    case ESP_ERR_INVALID_STATE:
        return send_text(request, "503 Service Unavailable", "SD 卡未挂载\n");
    case ESP_ERR_INVALID_SIZE:
        return send_text(request, "507 Insufficient Storage", "SD 卡空间不足\n");
    default:
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "画面没有写入");
    }

    if (multipart) drain_request(request, request->content_len - prefix_bytes - frame_bytes - extra_drained);

    app_gallery_changed();
    const bool component = widget || widget_filename_kind(sd_name) != WidgetKind::none;
    if (component) {
        const esp_err_t register_err = playlist_register_widget(sd_name);
        if (register_err != ESP_OK) {
            ESP_LOGE("frame-rx", "组件已保存但登记失败：%s（%s）", sd_name,
                     esp_err_to_name(register_err));
            char escaped[BOARD_SD_FRAME_NAME_BYTES * 6] = {};
            escape_json(escaped, sd_name);
            char body[sizeof(escaped) + 160];
            snprintf(body, sizeof(body),
                     "{\"saved\":true,\"registered\":false,\"id\":\"%s\","
                     "\"message\":\"组件已保存，但轮播登记失败，请重试\"}",
                     escaped);
            httpd_resp_set_status(request, "500 Internal Server Error");
            httpd_resp_set_type(request, "application/json");
            return httpd_resp_sendstr(request, body);
        }
    }
    const bool visible = playlist_frame_visible(sd_name);
    const uint32_t id = visible ? app_post_transfer_display(display_cmd::pick_sd, sd_name) : 0;
    char body[512];
    board_sd_card_id card{};
    board_sd_frame_revision file{};
    if (component) {
        FrameState state = {};
        playlist_frame_state(sd_name, state);
        const auto rule = playlist_rule(sd_name);
        snprintf(body, sizeof(body),
                 "{\"id\":%" PRIu32 ",\"queued\":%s,\"registered\":%s,\"enabled\":%s,"
                 "\"minutes\":%d,\"carousel\":%s}",
                 id, visible ? "true" : "false", state.registered ? "true" : "false",
                 state.enabled ? "true" : "false", rule.minutes,
                 state.carousel ? "true" : "false");
    } else if (visible && board_sd_frame_metadata(sd_name, card, file)) {
        char revision[64];
        format_revision(revision, card.mfg_id, card.serial, file);
        snprintf(body, sizeof(body), "{\"id\":%" PRIu32 ",\"queued\":true,\"revision\":\"%s\","
                 "\"card_id\":%" PRIu32 ",\"usb_revision\":%" PRIu32 ",\"gallery_version\":%" PRIu32 "}",
                 id, revision, card.serial, app_usb_revision(), app_gallery_version());
    } else {
        snprintf(body, sizeof(body), "{\"id\":%" PRIu32 ",\"queued\":%s}", id,
                 visible ? "true" : "false");
    }
    httpd_resp_set_status(request, "202 Accepted");
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, body);
}

/** @brief 组件复用帧上传、校验、灯语和显示回执，GET 只回传编辑数据。 */
esp_err_t handle_widget(httpd_req_t *request)
{
    encoded_id id;
    if (parse_query(request, &id) != frame_source::sd) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "组件名称无效");
    if (request->method == HTTP_POST) {
        if (widget_filename_kind(id) == WidgetKind::none) {
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "组件名称无效");
        }
        if (app_storage_transfer_pending()) return send_text(request, "409 Conflict", "上一张画面仍在上屏");
        return upload_frame(request, id, true);
    }
    const FrameTransfer transfer;
    if (app_storage_maintenance_active()) return send_maintenance_busy(request);
    if (!playlist_widget_readable(id)) {
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "组件不存在或仍是空模板");
    }
    auto *data = static_cast<uint8_t *>(heap_caps_malloc(kWidgetLimit + 1, MALLOC_CAP_SPIRAM));
    if (!data) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "内存不足");
    const size_t size = board_sd_widget(id, data);
    const size_t offset = size ? widget_json_offset(data, size) : 0;
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    const esp_err_t err = offset ? httpd_resp_send(request, reinterpret_cast<char *>(data + offset), size - offset)
                                 : httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "组件不存在");
    free(data);
    return err;
}

bool widget_kind_from_frame(const char *name, WidgetKind &kind)
{
    kind = widget_filename_kind(name);
    if (kind != WidgetKind::none) return true;
    auto *tail = static_cast<uint8_t *>(heap_caps_malloc(kWidgetLimit + 1, MALLOC_CAP_SPIRAM));
    if (!tail) return false;
    const size_t size = board_sd_widget(name, tail);
    WidgetPayloadInfo info = {};
    const bool valid = size && widget_payload_inspect(tail, size, &info);
    heap_caps_free(tail);
    if (!valid) return false;
    kind = info.kind;
    return kind != WidgetKind::none;
}

/** @brief GET /widgets 列出组件存在、用户内容、登记与轮播四种状态。 */
esp_err_t handle_widget_list(httpd_req_t *request)
{
    const FrameTransfer transfer;
    if (app_storage_maintenance_active()) return send_maintenance_busy(request);
    const bool available = board_sd_mounted();
    constexpr size_t kListBufCap = 131072;
    constexpr size_t kEscapedBytes = (BOARD_SD_FRAME_NAME_BYTES - 1) * 6 + 1;
    auto *buf = static_cast<char *>(heap_caps_malloc(kListBufCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "内存不足");
    int written = snprintf(buf, kListBufCap, "{\"available\":%s,\"widgets\":[",
                           available ? "true" : "false");
    if (written < 0 || static_cast<size_t>(written) >= kListBufCap) {
        heap_caps_free(buf);
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "组件列表过长");
    }
    size_t used = static_cast<size_t>(written);
    if (available) {
        const int capacity = board_sd_frame_count() + 1;
        auto *names = static_cast<char (*)[BOARD_SD_FRAME_NAME_BYTES]>(
            heap_caps_calloc(capacity, BOARD_SD_FRAME_NAME_BYTES,
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!names) {
            heap_caps_free(buf);
            return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "内存不足");
        }
        const int count = board_sd_scan_frames(names, nullptr, capacity, nullptr, nullptr, false);
        if (count < 0) {
            heap_caps_free(names);
            heap_caps_free(buf);
            return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "无法读取组件目录");
        }
        bool first = true;
        auto append_widget = [&](const char *name, bool weather, WidgetKind kind,
                                 const FrameState &state, const char *revision) -> bool {
            const auto rule = playlist_rule(name);
            char escaped[kEscapedBytes] = {};
            escape_json(escaped, name);
            written = snprintf(buf + used, kListBufCap - used,
                               "%s{\"id\":\"%s\",\"name\":\"%s\",\"kind\":\"%s\","
                               "\"exists\":%s,\"has_user_content\":%s,\"registered\":%s,"
                               "\"enabled\":%s,\"carousel\":%s,\"minutes\":%d,\"revision\":\"%s\"}",
                               first ? "" : ",", escaped, escaped,
                               weather ? "weather" : widget_kind_name(kind),
                               state.exists ? "true" : "false",
                               state.has_user_content ? "true" : "false",
                               state.registered ? "true" : "false",
                               state.enabled ? "true" : "false",
                               state.carousel ? "true" : "false", rule.minutes, revision);
            if (written < 0 || static_cast<size_t>(written) >= kListBufCap - used) return false;
            used += static_cast<size_t>(written);
            first = false;
            return true;
        };
        for (int index = 0; index < count; ++index) {
            const char *name = names[index];
            const bool weather = lumenfolio::storage::same_name(name, kWeatherFile);
            WidgetKind kind = WidgetKind::none;
            if (!weather && !widget_kind_from_frame(name, kind)) continue;
            if (!weather && kind == WidgetKind::none) continue;
            FrameState state = {};
            if (!playlist_frame_state(name, state) || !state.exists) continue;
            board_sd_card_id card = {};
            board_sd_frame_revision file = {};
            char revision[64] = {};
            if (board_sd_frame_metadata(name, card, file)) {
                format_revision(revision, card.mfg_id, card.serial, file);
            }
            if (!append_widget(name, weather, kind, state, revision)) {
                heap_caps_free(names);
                heap_caps_free(buf);
                return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "组件列表过长");
            }
        }

        const int registered_capacity = std::max(capacity, 256);
        auto *registered = static_cast<char (*)[BOARD_SD_FRAME_NAME_BYTES]>(
            heap_caps_calloc(registered_capacity, BOARD_SD_FRAME_NAME_BYTES,
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (registered) {
            const int registered_count =
                playlist_registered_widgets(registered, registered_capacity);
            for (int index = 0; index < registered_count; ++index) {
                const char *name = registered[index];
                bool seen = false;
                for (int scan = 0; scan < count; ++scan) {
                    if (lumenfolio::storage::same_name(names[scan], name)) {
                        seen = true;
                        break;
                    }
                }
                if (seen) continue;
                const bool weather = lumenfolio::storage::same_name(name, kWeatherFile);
                const WidgetKind kind = widget_filename_kind(name);
                if (!weather && kind == WidgetKind::none) continue;
                FrameState state = {};
                if (!playlist_frame_state(name, state)) continue;
                if (!append_widget(name, weather, kind, state, "")) {
                    heap_caps_free(registered);
                    heap_caps_free(names);
                    heap_caps_free(buf);
                    return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "组件列表过长");
                }
            }
            heap_caps_free(registered);
        }
        heap_caps_free(names);
    }
    written = snprintf(buf + used, kListBufCap - used, "]}");
    if (written < 0 || static_cast<size_t>(written) >= kListBufCap - used) {
        heap_caps_free(buf);
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "组件列表过长");
    }
    used += static_cast<size_t>(written);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_send(request, buf, static_cast<ssize_t>(used));
    heap_caps_free(buf);
    return err;
}

/** @brief DELETE /widget 移除用户组件并同步清理 playlist 与显示恢复引用。 */
esp_err_t handle_widget_delete(httpd_req_t *request)
{
    encoded_id id;
    const frame_source source = parse_query(request, &id);
    if (source == frame_source::invalid || request->content_len != 0) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "需要有效的 source 和 id，且请求体须为空");
    }
    const FrameTransfer transfer;
    if (app_storage_maintenance_active()) return send_maintenance_busy(request);
    if (app_storage_transfer_pending()) {
        return send_text(request, "409 Conflict", "SD 卡有上传画面正在等待送屏\n");
    }
    const esp_err_t err = playlist_remove_widget(id);
    switch (err) {
    case ESP_OK:
        httpd_resp_set_status(request, "204 No Content");
        return httpd_resp_send(request, nullptr, 0);
    case ESP_ERR_INVALID_ARG:
        return send_text(request, "409 Conflict", "系统模板、天气或非组件不能通过组件接口删除\n");
    case ESP_ERR_NOT_FOUND:
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "组件不存在");
    case ESP_ERR_NOT_ALLOWED:
        return send_text(request, "409 Conflict", "相框正在重命名或恢复，请稍后重试\n");
    case ESP_ERR_INVALID_STATE:
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "SD 卡未挂载\n");
    default:
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "移除组件失败");
    }
}

/** @brief POST /widget/register 重试登记已保存但 playlist 写入失败的组件。 */
esp_err_t handle_widget_register(httpd_req_t *request)
{
    encoded_id id;
    const frame_source source = parse_query(request, &id);
    if (source == frame_source::invalid || request->content_len != 0) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "需要有效的 source 和 id，且请求体须为空");
    }
    const FrameTransfer transfer;
    if (app_storage_maintenance_active()) return send_maintenance_busy(request);
    if (app_storage_transfer_pending()) {
        return send_text(request, "409 Conflict", "SD 卡有上传画面正在等待送屏\n");
    }
    const esp_err_t err = playlist_register_widget(id);
    if (err == ESP_OK) {
        FrameState state = {};
        playlist_frame_state(id, state);
        if (!state.registered) {
            return send_text(request, "409 Conflict", "空模板无需登记，请先保存组件内容\n");
        }
        app_gallery_changed();
        const auto rule = playlist_rule(id);
        char body[160];
        snprintf(body, sizeof(body),
                 "{\"registered\":true,\"enabled\":%s,\"minutes\":%d,\"carousel\":%s}",
                 state.enabled ? "true" : "false", rule.minutes,
                 state.carousel ? "true" : "false");
        httpd_resp_set_type(request, "application/json");
        return httpd_resp_sendstr(request, body);
    }
    switch (err) {
    case ESP_ERR_INVALID_ARG:
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "组件名称无效");
    case ESP_ERR_NOT_FOUND:
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "组件不存在或仍是空模板");
    case ESP_ERR_INVALID_STATE:
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "SD 卡未挂载\n");
    default:
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "组件登记失败");
    }
}

/** @brief 仅在系统时间失效时采用手机时间，避免覆盖已同步的网络时钟。 */
esp_err_t handle_clock(httpd_req_t *request)
{
    char body[11] = {};
    if (request->content_len != 10 || receive_exact(request, reinterpret_cast<uint8_t *>(body), 10) != ESP_OK ||
        strspn(body, "0123456789") != 10) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "时间无效");
    const time_t now = strtoll(body, nullptr, 10);
    if (now < 1735689600 || now >= 4102444800LL) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "日期超界");
    // 无有效时钟时沿用首次校时；已有时间仅允许受信蓝牙修正明显偏差。
    if (!widget_day() || (std::abs(now - time(nullptr)) > 60 && app_request_is_trusted_ble(request))) {
        const timeval tv = {now, 0};
        if (settimeofday(&tv, nullptr)) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "校时失败");
        app_wake_display();
        app_status_changed();
    }
    return httpd_resp_sendstr(request, "{}");
}

esp_err_t handle_transfer_upload(httpd_req_t *request)
{
    char query[sizeof(encoded_id) + 40];
    if (httpd_req_get_url_query_str(request, query, sizeof(query)) == ESP_OK) {
        const auto source = query_source(query);
        encoded_id id;
        if (source == frame_source::sd && query_frame_id(query, id)) return upload_frame(request, id);
    }
    return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "需要有效的 source，上传到 SD 须提供 id");
}

/** @brief GET /frame/transfer 只读取该次上传的状态快照。 */
esp_err_t handle_transfer_status(httpd_req_t *request)
{
    char query[32], id[11];
    if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "id", id, sizeof(id)) != ESP_OK ||
        id[0] == '\0' || strspn(id, "0123456789") != strlen(id)) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "需要正整数 id");
    }
    const auto number = strtoull(id, nullptr, 10);
    if (number == 0 || number > UINT32_MAX) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "id 超出范围");
    }
    const char *stage, *message;
    if (!app_display_transfer_status(static_cast<uint32_t>(number), stage, message)) {
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "传输记录不存在");
    }
    char body[160];
    snprintf(body, sizeof(body), "{\"stage\":\"%s\",\"message\":\"%s\"}", stage, message);
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, body);
}

/** @brief 转义 JSON 字符串内容，调用方为每个输入字节预留最多 6 字节。 */
void escape_json(char *out, const char *value)
{
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(value); *p; ++p) {
        if (*p == '"' || *p == '\\') {
            *out++ = '\\';
            *out++ = *p;
        } else if (*p < 32) {
            snprintf(out, 7, "\\u%04x", static_cast<unsigned>(*p));
            out += 6;
        } else {
            *out++ = *p;
        }
    }
    *out = '\0';
}

int format_list_item(char *out, size_t cap, const char *id, const char *name, bool first, const char *revision = nullptr)
{
    constexpr size_t kEscapedBytes = (BOARD_SD_FRAME_NAME_BYTES - 1) * 6 + 1;
    char escaped_id[kEscapedBytes], escaped_name[kEscapedBytes];
    escape_json(escaped_id, id);
    escape_json(escaped_name, name);
    FrameState state = {};
    playlist_frame_state(id, state);
    const auto rule = playlist_rule(id);
    return snprintf(out, cap,
                    "%s{\"id\":\"%s\",\"name\":\"%s\",\"revision\":\"%s\",\"enabled\":%s,\"minutes\":%d,"
                    "\"registered\":%s,\"has_user_content\":%s,\"carousel\":%s}",
                    first ? "" : ",", escaped_id, escaped_name, revision ? revision : "",
                    rule.enabled ? "true" : "false", rule.minutes,
                    state.registered ? "true" : "false",
                    state.has_user_content ? "true" : "false",
                    state.carousel ? "true" : "false");
}

esp_err_t send_list_item(httpd_req_t *request, const char *id, const char *name, bool first, const char *revision = nullptr)
{
    constexpr size_t kEscapedBytes = (BOARD_SD_FRAME_NAME_BYTES - 1) * 6 + 1;
    char json[kEscapedBytes * 2 + 192];
    const int n = format_list_item(json, sizeof(json), id, name, first, revision);
    if (n < 0 || static_cast<size_t>(n) >= sizeof(json)) return ESP_FAIL;
    return httpd_resp_sendstr_chunk(request, json);
}

/** @brief GET /frames 按来源列出可预览的帧，未挂载的 SD 与空目录分别表示。 */
esp_err_t handle_frame_list(httpd_req_t *request)
{
    page_query page = {};
    const frame_source source = parse_query(request, nullptr, &page);
    if (source == frame_source::invalid) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "图片来源或分页参数非法");
    }
    const FrameTransfer transfer;
    if (app_storage_maintenance_active()) return send_maintenance_busy(request);
    bool available = true;
    int count = 0;
    auto &entries = s_browse->page;
    const esp_err_t err = page.limit != 0 ? playlist_browse_page(page.after, page.limit, entries)
                                         : playlist_browse_frames(entries.names, entries.count);
    count = entries.count;
    available = err != ESP_ERR_INVALID_STATE;
    if (err == ESP_ERR_INVALID_ARG) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "SD 卡分页游标非法");
    }
    if (available && err != ESP_OK) {
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "无法读取 SD 卡目录");
    }

    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    const char *head = available ? "{\"available\":true,\"frames\":[" : "{\"available\":false,\"frames\":[";

    // 优先在 PSRAM 整包拼完后走定长发送，消除逐条 chunked 在蓝牙回环和局域网下的往返等待。
    constexpr size_t kListBufCap = 65536;
    auto *buf = static_cast<char *>(heap_caps_malloc(kListBufCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buf != nullptr) {
        size_t used = 0;
        bool fits = true;
        const int head_len = snprintf(buf, kListBufCap, "%s", head);
        if (head_len < 0 || static_cast<size_t>(head_len) >= kListBufCap) fits = false;
        else used = static_cast<size_t>(head_len);

        for (int i = 0; fits && i < count; ++i) {
            const char *name = entries.names[i];
            char revision[64];
            if (page.limit != 0) {
                const auto &file = entries.revisions[i];
                format_revision(revision, entries.card_manufacturer, entries.card_serial, file);
            }
            const int n = format_list_item(buf + used, kListBufCap - used, name, name, i == 0,
                                           page.limit != 0 ? revision : nullptr);
            if (n < 0 || static_cast<size_t>(n) >= kListBufCap - used) {
                fits = false;
                break;
            }
            used += static_cast<size_t>(n);
        }
        if (fits) {
            if (page.limit != 0) {
                char escaped[BOARD_SD_FRAME_NAME_BYTES * 6] = {};
                if (entries.more) escape_json(escaped, entries.names[count - 1]);
                const int n = snprintf(buf + used, kListBufCap - used, "],\"next\":\"%s\"}", escaped);
                if (n < 0 || static_cast<size_t>(n) >= kListBufCap - used) fits = false;
                else used += static_cast<size_t>(n);
            } else {
                const int n = snprintf(buf + used, kListBufCap - used, "]}");
                if (n < 0 || static_cast<size_t>(n) >= kListBufCap - used) fits = false;
                else used += static_cast<size_t>(n);
            }
        }
        if (fits) {
            const esp_err_t send_err = httpd_resp_send(request, buf, static_cast<ssize_t>(used));
            heap_caps_free(buf);
            return send_err;
        }
        heap_caps_free(buf);
    }

    if (httpd_resp_sendstr_chunk(request, head) != ESP_OK) {
        return ESP_FAIL;
    }
    for (int i = 0; i < count; ++i) {
        const char *name = entries.names[i];
        char revision[64];
        if (page.limit != 0) {
            const auto &file = entries.revisions[i];
            format_revision(revision, entries.card_manufacturer, entries.card_serial, file);
        }
        if (send_list_item(request, name, name, i == 0, page.limit != 0 ? revision : nullptr) != ESP_OK) {
            return ESP_FAIL;
        }
    }
    if (page.limit != 0) {
        char escaped[BOARD_SD_FRAME_NAME_BYTES * 6] = {};
        if (entries.more) escape_json(escaped, entries.names[count - 1]);
        char tail[sizeof(escaped) + 16];
        snprintf(tail, sizeof(tail), "],\"next\":\"%s\"}", escaped);
        if (httpd_resp_sendstr_chunk(request, tail) != ESP_OK) return ESP_FAIL;
    } else if (httpd_resp_sendstr_chunk(request, "]}") != ESP_OK) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(request, nullptr, 0);
}

void format_storage(char *json, size_t size, uint64_t used, uint64_t total)
{
    if (total == 0) {
        snprintf(json, size, "null");
    } else {
        snprintf(json, size, "{\"used_bytes\":%" PRIu64 ",\"total_bytes\":%" PRIu64 "}", used, total);
    }
}

esp_err_t send_storage_json(httpd_req_t *request)
{
    uint64_t sd_used = 0, sd_total = 0;
    if (board_sd_storage(sd_used, sd_total) != ESP_OK) {
        sd_total = 0;
    }
    char sd[80], json[192];
    format_storage(sd, sizeof(sd), sd_used, sd_total);
    snprintf(json, sizeof(json), "{\"artifacts\":null,\"sd\":%s}", sd);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, json);
}

/** @brief GET /frames/storage 查询两个来源，未能读取的来源返回 null。 */
esp_err_t handle_frame_storage(httpd_req_t *request)
{
    const FrameTransfer transfer;
    if (app_storage_maintenance_active()) return send_maintenance_busy(request);
    return send_storage_json(request);
}

/** @brief GET /frame 流式返回编码帧，发送中断时关闭连接，避免客户端接收半帧。 */
esp_err_t handle_frame_download(httpd_req_t *request)
{
    encoded_id id;
    const frame_source source = parse_query(request, &id);
    if (source == frame_source::invalid) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "需要有效的 source 和 id");
    }
    const FrameTransfer transfer;
    if (app_storage_maintenance_active()) return send_maintenance_busy(request);
    if (!playlist_frame_manageable(id)) {
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "画面不存在或仍是空模板");
    }
    size_t frame_bytes;
    esp_err_t err = board_sd_browse_open(id, frame_bytes);
    if (err == ESP_ERR_NOT_FOUND || err == ESP_ERR_INVALID_ARG) {
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "画面不存在");
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "无法读取画面");
    }

    const TransferLight transfer_light(request);
    httpd_resp_set_type(request, "application/octet-stream");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    auto &chunk = s_browse->chunk;
    for (size_t offset = 0; offset < frame_bytes;) {
        const size_t remaining = frame_bytes - offset;
        const size_t count = remaining < sizeof(chunk) ? remaining : sizeof(chunk);
        err = board_sd_browse_read(chunk, count);
        if (err != ESP_OK ||
            httpd_resp_send_chunk(request, reinterpret_cast<const char *>(chunk), count) != ESP_OK) {
            err = ESP_FAIL;
            break;
        }
        offset += count;
    }
    board_sd_browse_close();
    return err == ESP_OK ? httpd_resp_send_chunk(request, nullptr, 0) : ESP_FAIL;
}

/** @brief HTTP 任务复制请求，入队后把连接交给缩略图任务。 */
struct thumbnail_request {
    httpd_req_t *http;
    char id[BOARD_SD_FRAME_NAME_BYTES];
    uint8_t scale;
    thumb_format format;
    transfer_light_t light;
};

QueueHandle_t s_thumb_queue;
std::mutex s_thumb_lock;
bool s_thumb_running = false;
TaskHandle_t s_thumb_precache_task = nullptr;
std::atomic<bool> s_thumb_precache_active{false};

/** @brief 读取完整帧并发送小图，文件和 PSRAM 工作区不与其他请求共享。 */
void send_thumbnail(const thumbnail_request &job)
{
    const FrameTransfer transfer;
    const TransferLight transfer_light(job.light);
    const int64_t t0 = esp_timer_get_time();
    if (!playlist_frame_manageable(job.id)) {
        httpd_resp_send_err(job.http, HTTPD_404_NOT_FOUND, "画面不存在或仍是空模板");
        return;
    }

    if (job.scale == 2 && job.format == thumb_format::lth2 && board_sd_can_embed_thumb(job.id)) {
        auto *cached = static_cast<uint8_t *>(heap_caps_malloc(kBoardSdThumbMaxBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (cached != nullptr) {
            size_t cached_bytes = 0;
            const esp_err_t hit = board_sd_read_thumb(job.id, cached, kBoardSdThumbMaxBytes, &cached_bytes);
            if (hit == ESP_OK) {
                const int64_t t1 = esp_timer_get_time();
                httpd_resp_set_type(job.http, "application/octet-stream");
                httpd_resp_set_hdr(job.http, "Cache-Control", "no-store");
                const esp_err_t send_err = httpd_resp_send(job.http, reinterpret_cast<const char *>(cached), cached_bytes);
                const int64_t t2 = esp_timer_get_time();
                if (send_err != ESP_OK) {
                    ESP_LOGW("thumb", "%s 缓存发送失败(%s) bytes=%zu heap=%u", job.id, esp_err_to_name(send_err),
                             cached_bytes,
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
                    httpd_sess_trigger_close(job.http->handle, httpd_req_to_sockfd(job.http));
                } else {
                    ESP_LOGI("thumb", "%s fmt=2 hit=1 bytes=%zu read=%lldms send=%lldms heap=%u",
                             job.id, cached_bytes, static_cast<long long>((t1 - t0) / 1000),
                             static_cast<long long>((t2 - t1) / 1000),
                             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
                }
                heap_caps_free(cached);
                return;
            }
            heap_caps_free(cached);
        }
    }

    auto *pixels = static_cast<uint8_t *>(heap_caps_malloc(2 * EPD_FRAME_PIXEL_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (pixels == nullptr) {
        httpd_resp_set_status(job.http, "503 Service Unavailable");
        httpd_resp_sendstr(job.http, "缩略图工作区不足\n");
        return;
    }
    uint8_t *scratch = pixels + EPD_FRAME_PIXEL_BYTES;
    const esp_err_t err = board_sd_decode_frame(job.id, pixels, scratch);
    const int64_t t1 = esp_timer_get_time();

    size_t bytes = (EPD_FRAME_WIDTH / job.scale) * (EPD_FRAME_HEIGHT / job.scale) * 2;
    bool built = false;
    if (err == ESP_OK) {
        if (job.scale == 2 && job.format == thumb_format::lth2) {
            built = make_thumbnail_lth2(pixels, scratch, &bytes);
        } else if (job.scale == 2 && job.format == thumb_format::rle) {
            built = make_thumbnail_rle(pixels, scratch, &bytes);
        } else {
            built = make_thumbnail(pixels, scratch, job.scale);
            if (built && job.scale == 20 && job.format == thumb_format::lth3) compress_cover(scratch, bytes);
        }
    }
    const int64_t t2 = esp_timer_get_time();
    // 解压完成后压缩输入已用完，将工作区复用为缩略图响应。
    if (err == ESP_ERR_NO_MEM) {
        httpd_resp_set_status(job.http, "503 Service Unavailable");
        httpd_resp_sendstr(job.http, "缩略图工作区不足\n");
    } else if (err == ESP_ERR_NOT_FOUND || err == ESP_ERR_INVALID_ARG) {
        httpd_resp_send_err(job.http, HTTPD_404_NOT_FOUND, "画面不存在");
    } else if (!built) {
        httpd_resp_send_err(job.http, HTTPD_500_INTERNAL_SERVER_ERROR, "无法生成缩略图");
    } else {
        httpd_resp_set_type(job.http, "application/octet-stream");
        httpd_resp_set_hdr(job.http, "Cache-Control", "no-store");
        const esp_err_t send_err = httpd_resp_send(job.http, reinterpret_cast<const char *>(scratch), bytes);
        const int64_t t3 = esp_timer_get_time();
        if (send_err != ESP_OK) {
            ESP_LOGW("thumb", "%s 发送失败(%s) bytes=%zu heap=%u", job.id, esp_err_to_name(send_err), bytes,
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
            httpd_sess_trigger_close(job.http->handle, httpd_req_to_sockfd(job.http));
        } else {
            ESP_LOGI("thumb", "%s fmt=%u hit=0 bytes=%zu decode=%lldms pack=%lldms send=%lldms heap=%u",
                     job.id, static_cast<unsigned>(job.format), bytes, static_cast<long long>((t1 - t0) / 1000),
                     static_cast<long long>((t2 - t1) / 1000), static_cast<long long>((t3 - t2) / 1000),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
            if (job.scale == 2 && job.format == thumb_format::lth2 &&
                bytes >= kBoardSdThumbHeaderBytes + 6 && memcmp(scratch, "LTH2", 4) == 0 &&
                board_sd_can_embed_thumb(job.id)) {
                board_sd_append_thumb(job.id, scratch, bytes);
            }
        }
    }
    heap_caps_free(pixels);
}

/** @brief 为缺少缩略图尾包的外部导入帧补生成 LTH2，不占用 HTTP 缩略图队列。 */
bool build_and_store_thumbnail(const char *name)
{
    if (!board_sd_can_embed_thumb(name) || !playlist_frame_manageable(name)) return false;
    auto *cached = static_cast<uint8_t *>(
        heap_caps_malloc(kBoardSdThumbMaxBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (cached == nullptr) return false;
    size_t cached_bytes = 0;
    const bool hit = board_sd_read_thumb(name, cached, kBoardSdThumbMaxBytes, &cached_bytes) == ESP_OK;
    heap_caps_free(cached);
    if (hit) return true;

    auto *pixels = static_cast<uint8_t *>(
        heap_caps_malloc(2 * EPD_FRAME_PIXEL_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (pixels == nullptr) return false;
    uint8_t *scratch = pixels + EPD_FRAME_PIXEL_BYTES;
    const esp_err_t err = board_sd_decode_frame(name, pixels, scratch);
    size_t bytes = (EPD_FRAME_WIDTH / 2) * (EPD_FRAME_HEIGHT / 2) * 2;
    const bool built = err == ESP_OK && make_thumbnail_lth2(pixels, scratch, &bytes);
    if (built) (void)board_sd_append_thumb(name, scratch, bytes);
    heap_caps_free(pixels);
    return built;
}

void thumbnail_precache_task(void *)
{
    static board_sd_frame_names names;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        s_thumb_precache_active.store(true);
        if (!app_storage_maintenance_active()) {
            int count = 0;
            if (playlist_browse_frames(names, count) == ESP_OK) {
                for (int index = 0; index < count; ++index) {
                    if (app_storage_maintenance_active() || s_thumb_outstanding.load() > 0) break;
                    if (!board_sd_can_embed_thumb(names[index])) continue;
                    (void)build_and_store_thumbnail(names[index]);
                    vTaskDelay(pdMS_TO_TICKS(80));
                }
            }
        }
        s_thumb_precache_active.store(false);
    }
}

void request_thumb_precache(void)
{
    if (s_thumb_precache_task == nullptr) {
        if (xTaskCreatePinnedToCore(thumbnail_precache_task, "thumb_precache", 8192, nullptr, 1,
                                    &s_thumb_precache_task, 1) != pdPASS) {
            s_thumb_precache_task = nullptr;
            return;
        }
    }
    xTaskNotifyGive(s_thumb_precache_task);
}

/** @brief 串行处理缩略图；响应成功或失败都必须归还 HTTP 连接。 */
void thumbnail_task(void *arg)
{
    auto queue = static_cast<QueueHandle_t>(arg);
    for (;;) {
        thumbnail_request job;
        if (xQueueReceive(queue, &job, pdMS_TO_TICKS(10000)) != pdTRUE) {
            // 与生产者在同一把锁下复查，确保退出后没有无人处理的异步请求。
            {
                std::lock_guard lock(s_thumb_lock);
                if (uxQueueMessagesWaiting(queue)) continue;
                s_thumb_running = false;
            }
            vTaskDelete(nullptr);
            return;
        }
        send_thumbnail(job);
        httpd_req_async_handler_complete(job.http);
        s_thumb_outstanding.fetch_sub(1);
    }
}

/** @brief 由 HTTP 任务按需启动。放在 Core 1 避免抢占 Core 0 的 Wi-Fi 射频与协议栈收发。 */
bool start_thumbnail_task()
{
    if (s_thumb_running) return true;
    if (!s_thumb_queue) s_thumb_queue = xQueueCreate(1, sizeof(thumbnail_request));
    if (s_thumb_queue == nullptr) return false;
    if (xTaskCreatePinnedToCore(thumbnail_task, "frame_thumb", 8192, s_thumb_queue, 3, nullptr, 1) != pdPASS) {
        return false;
    }
    s_thumb_running = true;
    return true;
}

/** @brief GET /frame/thumb 移交连接并立即返回 HTTP 任务，最多等待一项。 */
esp_err_t handle_frame_thumbnail(httpd_req_t *request)
{
    encoded_id id;
    const frame_source source = parse_query(request, &id);
    if (source == frame_source::invalid) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "需要有效的 source 和 id");
    }
    uint8_t scale = kThumbDefaultScale;
    thumb_format format = thumb_format::raw;
    char query[sizeof(encoded_id) + 64];
    char scale_text[3] = {};
    char format_text[8] = {};
    if (httpd_req_get_url_query_str(request, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "scale", scale_text, sizeof(scale_text)) == ESP_OK) {
            if (strcmp(scale_text, "2") == 0) scale = 2;
            else if (strcmp(scale_text, "4") == 0) scale = 4;
            else if (strcmp(scale_text, "10") == 0) scale = 10;
            else if (strcmp(scale_text, "20") == 0) scale = 20;
            else return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "缩略图 scale 必须是 2、4、10 或 20");
        }
        if (httpd_query_key_value(query, "format", format_text, sizeof(format_text)) == ESP_OK) {
            if (strcmp(format_text, "lth3") == 0) format = thumb_format::lth3;
            else if (strcmp(format_text, "lth2") == 0) format = thumb_format::lth2;
            else if (strcmp(format_text, "rle") == 0) format = thumb_format::rle;
        }
    }
    thumbnail_request job{nullptr, {}, scale, format, transfer_light_channel(request)};
    if (strlen(id) >= sizeof(job.id)) {
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "画面不存在");
    }
    strcpy(job.id, id);
    const FrameTransfer transfer;
    if (app_storage_maintenance_active()) return send_maintenance_busy(request);
    if (!playlist_frame_manageable(id)) {
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "画面不存在或仍是空模板");
    }
    std::lock_guard lock(s_thumb_lock);
    if (!start_thumbnail_task()) {
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "缩略图任务暂不可用\n");
    }
    if (uxQueueSpacesAvailable(s_thumb_queue) == 0) {
        httpd_resp_set_status(request, "429 Too Many Requests");
        return httpd_resp_sendstr(request, "缩略图队列已满\n");
    }
    if (httpd_req_async_handler_begin(request, &job.http) != ESP_OK) {
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "缩略图请求暂不可用\n");
    }
    // HTTP 任务是唯一生产者，检查到的空位在入队前只会增加。
    s_thumb_outstanding.fetch_add(1);
    xQueueSend(s_thumb_queue, &job, 0);
    return ESP_OK;
}

/** @brief POST /frame/display 验证选中来源并排队，由显示任务读取原件和刷屏。 */
esp_err_t handle_frame_display(httpd_req_t *request)
{
    encoded_id id;
    const frame_source source = parse_query(request, &id);
    if (source == frame_source::invalid || request->content_len != 0) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "需要有效的 source 和 id，且请求体须为空");
    }
    const FrameTransfer transfer;
    if (app_storage_maintenance_active()) return send_maintenance_busy(request);
    if (!playlist_frame_manageable(id)) {
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "画面不存在或仍是空模板");
    }
    size_t bytes;
    const esp_err_t err = board_sd_browse_open(id, bytes);
    if (err == ESP_OK) board_sd_browse_close();
    if (err == ESP_ERR_INVALID_ARG) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "帧文件名非法");
    }
    if (err == ESP_ERR_NOT_FOUND) {
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "画面不存在");
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "无法读取画面");
    }
    const display_cmd cmd = display_cmd::pick_sd;
    httpd_resp_set_type(request, "text/plain; charset=utf-8");
    if (app_post_display(cmd, id) != ESP_OK) {
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "显示任务暂不可用或队列已满\n");
    }
    httpd_resp_set_status(request, "202 Accepted");
    return httpd_resp_sendstr(request, "画面刷新已排队\n");
}

/** @brief 删除 SD 根目录帧，保留屏幕当前画面。 */
esp_err_t handle_frame_delete(httpd_req_t *request)
{
    encoded_id id;
    const frame_source source = parse_query(request, &id);
    if (source == frame_source::invalid || request->content_len != 0) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "需要有效的 source 和 id，且请求体须为空");
    }
    const FrameTransfer transfer;
    if (app_storage_maintenance_active()) return send_maintenance_busy(request);
    if (lumenfolio::storage::same_name(id, kWeatherFile) && weather_configured()) {
        return send_text(request, "409 Conflict", "天气画面受保护\n");
    }
    if (app_storage_transfer_pending()) {
        return send_text(request, "409 Conflict", "SD 卡有上传画面正在等待送屏\n");
    }
    const esp_err_t err = board_sd_delete_frame(id);

    switch (err) {
    case ESP_OK:
        app_gallery_changed();
        httpd_resp_set_status(request, "204 No Content");
        return httpd_resp_send(request, nullptr, 0);
    case ESP_ERR_INVALID_ARG:
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "帧文件名非法");
    case ESP_ERR_NOT_FOUND:
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "画面不存在");
    case ESP_ERR_INVALID_STATE:
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "SD 卡未挂载\n");
    case ESP_ERR_NOT_ALLOWED:
        return send_text(request, "409 Conflict", "天气画面、系统组件或未知文件受保护\n");
    case ESP_ERR_INVALID_RESPONSE:
        httpd_resp_set_status(request, "422 Unprocessable Content");
        return httpd_resp_sendstr(request, "文件不是有效帧\n");
    default:
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "存储错误，无法删除画面");
    }
}

esp_err_t send_rename_error(httpd_req_t *request, const char *status, const char *code, const char *message)
{
    char body[256];
    snprintf(body, sizeof(body), "{\"ok\":false,\"code\":\"%s\",\"message\":\"%s\"}", code, message);
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, body);
}

/** @brief 重命名 SD 根目录普通帧并同步轮播与显示恢复引用。 */
esp_err_t handle_frame_rename(httpd_req_t *request)
{
    constexpr size_t kMaxRenameBody = 2048;
    char query[64] = {};
    if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
        query_source(query) != frame_source::sd) {
        return send_rename_error(request, "400 Bad Request", "invalid_name", "需要 source=sd");
    }
    if (httpd_req_get_hdr_value_len(request, "Transfer-Encoding") > 0 ||
        request->content_len == 0 || request->content_len > kMaxRenameBody) {
        return send_rename_error(request, "400 Bad Request", "invalid_name", "重命名请求须为定长 JSON");
    }

    char body[kMaxRenameBody + 1] = {};
    size_t received = 0;
    while (received < request->content_len) {
        const int result = httpd_req_recv(request, body + received, request->content_len - received);
        if (result == HTTPD_SOCK_ERR_TIMEOUT) {
            return send_rename_error(request, "408 Request Timeout", "invalid_name", "读取重命名请求超时");
        }
        if (result <= 0) {
            return send_rename_error(request, "400 Bad Request", "invalid_name", "读取重命名请求失败");
        }
        received += static_cast<size_t>(result);
    }
    if (memchr(body, '\0', received) != nullptr) {
        return send_rename_error(request, "400 Bad Request", "invalid_name", "请求体含非法空字节");
    }
    body[received] = '\0';
    if (strstr(body, "\\u0000") != nullptr) {
        return send_rename_error(request, "400 Bad Request", "invalid_name", "请求体含非法空字符转义");
    }

    cJSON *root = cJSON_ParseWithOpts(body, nullptr, true);
    const cJSON *id = cJSON_IsObject(root) ? cJSON_GetObjectItemCaseSensitive(root, "id") : nullptr;
    const cJSON *name = cJSON_IsObject(root) ? cJSON_GetObjectItemCaseSensitive(root, "name") : nullptr;
    const bool valid_fields = cJSON_IsString(id) && cJSON_IsString(name) &&
                              lumenfolio::storage::valid_frame_name(id->valuestring) &&
                              lumenfolio::storage::valid_frame_name(name->valuestring);
    if (!valid_fields) {
        cJSON_Delete(root);
        return send_rename_error(request, "400 Bad Request", "invalid_name", "旧名或新名不是合法的根目录帧名");
    }
    char old_name[BOARD_SD_FRAME_NAME_BYTES] = {};
    char new_name[BOARD_SD_FRAME_NAME_BYTES] = {};
    strlcpy(old_name, id->valuestring, sizeof(old_name));
    strlcpy(new_name, name->valuestring, sizeof(new_name));
    cJSON_Delete(root);

    if (lumenfolio::storage::system_component_name(old_name) ||
        lumenfolio::storage::system_component_name(new_name)) {
        return send_rename_error(request, "409 Conflict", "protected", "天气画面和系统组件受保护");
    }
    if (app_factory_reset_in_progress()) {
        return send_rename_error(request, "409 Conflict", "busy", "相框正在恢复出厂设置");
    }
    StorageMaintenance maintenance;
    if (!maintenance.begin()) {
        return send_rename_error(request, "409 Conflict", "busy", "相框正在显示、上传或读取画面，请稍后重试");
    }
    const FrameTransfer transfer;

    PlaylistRenameResult result = {};
    const esp_err_t err = playlist_rename_frame(old_name, new_name, result);
    if (err == ESP_OK && result.renamed) app_gallery_changed();
    switch (err) {
    case ESP_OK:
        break;
    case ESP_ERR_INVALID_ARG:
        return send_rename_error(request, "400 Bad Request", "invalid_name", "旧名或新名不是合法的根目录帧名");
    case ESP_ERR_NOT_FOUND:
        return send_rename_error(request, "404 Not Found", "not_found", "画面不存在");
    case ESP_ERR_NOT_SUPPORTED:
        return send_rename_error(request, "409 Conflict", "protected", "天气画面、系统组件或未知文件受保护");
    case ESP_ERR_NOT_ALLOWED:
        return send_rename_error(request, "409 Conflict", "conflict", "目标名称与现有文件冲突");
    case ESP_ERR_INVALID_STATE:
        return send_rename_error(request, "503 Service Unavailable", "sd_unmounted", "SD 卡未挂载");
    case ESP_ERR_INVALID_RESPONSE:
        return send_rename_error(request, "422 Unprocessable Content", "invalid_frame", "原文件不是有效画面");
    default:
        return send_rename_error(request, "500 Internal Server Error", "io_error", "重命名失败，请重试并核对文件列表");
    }

    char escaped[BOARD_SD_FRAME_NAME_BYTES * 6] = {};
    escape_json(escaped, new_name);
    char references[32] = {};
    if (result.playlist_changed) strlcpy(references, "\"playlist\"", sizeof(references));
    if (result.display_changed) {
        if (references[0]) strlcat(references, ",", sizeof(references));
        strlcat(references, "\"display\"", sizeof(references));
    }
    char reply[sizeof(escaped) * 2 + 160];
    snprintf(reply, sizeof(reply),
             "{\"ok\":true,\"id\":\"%s\",\"name\":\"%s\",\"renamed\":%s,\"references\":[%s]}",
             escaped, escaped, result.renamed ? "true" : "false", references);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, reply);
}

}  // namespace

void app_frame_precache_thumbs(void)
{
    request_thumb_precache();
}

bool app_frame_worker_busy()
{
    return s_thumb_outstanding.load() > 0 || s_thumb_precache_active.load();
}

esp_err_t app_register_frame_browse()
{
    if (!s_browse) {
        void *buffer = heap_caps_malloc(sizeof(BrowseBuffers), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!buffer) return ESP_ERR_NO_MEM;
        s_browse = new (buffer) BrowseBuffers{};
    }
    static const httpd_uri_t routes[] = {
        {.uri = "/widgets", .method = HTTP_GET, .handler = handle_widget_list, .user_ctx = nullptr},
        {.uri = "/widget", .method = HTTP_GET, .handler = handle_widget, .user_ctx = nullptr},
        {.uri = "/widget", .method = HTTP_POST, .handler = handle_widget, .user_ctx = nullptr},
        {.uri = "/widget", .method = HTTP_DELETE, .handler = handle_widget_delete, .user_ctx = nullptr},
        {.uri = "/widget/register", .method = HTTP_POST, .handler = handle_widget_register, .user_ctx = nullptr},
        {.uri = "/clock", .method = HTTP_POST, .handler = handle_clock, .user_ctx = nullptr},
        {.uri = "/frames", .method = HTTP_GET, .handler = handle_frame_list, .user_ctx = nullptr},
        {.uri = "/frames/storage", .method = HTTP_GET, .handler = handle_frame_storage, .user_ctx = nullptr},
        {.uri = "/frames/rename", .method = HTTP_POST, .handler = handle_frame_rename, .user_ctx = nullptr},
        {.uri = "/frame", .method = HTTP_GET, .handler = handle_frame_download, .user_ctx = nullptr},
        {.uri = "/frame", .method = HTTP_DELETE, .handler = handle_frame_delete, .user_ctx = nullptr},
        {.uri = "/frame/transfer", .method = HTTP_POST, .handler = handle_transfer_upload, .user_ctx = nullptr},
        {.uri = "/frame/transfer", .method = HTTP_GET, .handler = handle_transfer_status, .user_ctx = nullptr},
        {.uri = "/frame/thumb", .method = HTTP_GET, .handler = handle_frame_thumbnail, .user_ctx = nullptr},
        {.uri = "/frame/display", .method = HTTP_POST, .handler = handle_frame_display, .user_ctx = nullptr},
    };
    for (const auto &route : routes) {
        const esp_err_t err = otaServiceRegisterHandler(&route);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}
