#include "app.h"

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "board_sd.h"
#include "playlist.h"
#include "epd_frame.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "ota_service.h"
#include "transfer_light.h"
#include "weather.h"

namespace {

enum class frame_source { invalid, sd };

// 同步 HTTP handler 独占，复用缓冲而不占显示任务的 PSRAM 或 httpd 的栈。
board_sd_frame_page s_sd_page;
uint8_t s_chunk[16384];

/** @brief 在一次有效的画面浏览请求中暂停自动深睡，所有返回路径都会恢复空闲计时。 */
class FrameTransfer {
public:
    FrameTransfer() { app_frame_transfer_begin(); }
    ~FrameTransfer() { app_frame_transfer_end(); }
};

constexpr size_t kThumbDefaultScale = 10;

/** @brief 将每块 scale×scale 的墨水近似色平均，保留抖动混色，输出行优先小端 RGB565。 */
bool make_thumbnail(const uint8_t *frame, uint8_t *out, size_t scale)
{
    // 与 app/pc/panel/panel.go 的 Preview 颜色一致，未使用的色码留零。
    constexpr uint8_t inks[16][3] = {
        {20, 20, 20}, {245, 245, 240}, {240, 200, 30}, {190, 30, 40}, {}, {25, 70, 170}, {30, 140, 60},
    };
    const size_t width = EPD_FRAME_WIDTH / scale;
    const size_t height = EPD_FRAME_HEIGHT / scale;
    if (scale == 2) {
        // 高清预览常用 2×2 采样：按字节预建双像素分量和与合法性掩码，减少 PSRAM 随机读与除法开销。
        struct Pair { uint16_t r, g, b; bool valid; };
        Pair pair[256];
        for (size_t byte = 0; byte < 256; ++byte) {
            const auto &hi = inks[byte >> 4];
            const auto &lo = inks[byte & 0xf];
            pair[byte] = {
                static_cast<uint16_t>(hi[0] + lo[0]),
                static_cast<uint16_t>(hi[1] + lo[1]),
                static_cast<uint16_t>(hi[2] + lo[2]),
                hi[0] != 0 && lo[0] != 0,
            };
        }
        constexpr size_t row_bytes = EPD_FRAME_WIDTH / 2;
        for (size_t y = 0; y < height; ++y) {
            const uint8_t *top = frame + (y * 2) * row_bytes;
            const uint8_t *bot = top + row_bytes;
            for (size_t x = 0; x < width; ++x) {
                const auto &a = pair[top[x]];
                const auto &b = pair[bot[x]];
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
                    const auto &hi = inks[pixels[i] >> 4];
                    const auto &lo = inks[pixels[i] & 0xf];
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

/** @brief 接收定长帧的一个片段，超时或断开时放弃这次上传。 */
bool receive_exact(httpd_req_t *request, uint8_t *data, size_t size)
{
    while (size != 0) {
        const int received = httpd_req_recv(request, reinterpret_cast<char *>(data), size);
        if (received <= 0) return false;
        data += received;
        size -= static_cast<size_t>(received);
    }
    return true;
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
    while (remaining != 0) {
        const size_t bytes = remaining < sizeof(s_chunk) ? remaining : sizeof(s_chunk);
        const int received = httpd_req_recv(request, reinterpret_cast<char *>(s_chunk), bytes);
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
                         const epd_frame_info_t &info)
{
    const size_t scratch = info.compressed ? 2 * EPD_FRAME_PIXEL_BYTES : 0;
    auto *frame = static_cast<uint8_t *>(heap_caps_malloc(info.frame_bytes + scratch,
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (frame == nullptr) return ESP_ERR_NO_MEM;
    memcpy(frame, prefetched, prefetched_bytes);
    esp_err_t err = ESP_ERR_INVALID_RESPONSE;
    if (receive_exact(request, frame + prefetched_bytes, info.frame_bytes - prefetched_bytes)) {
        uint8_t *pixels = frame + info.header_bytes;
        err = ESP_OK;
        if (info.compressed) {
            pixels = frame + info.frame_bytes;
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
            err = board_sd_save_frame(name, frame, info.frame_bytes);
            if (err == ESP_ERR_NO_MEM) err = ESP_ERR_INVALID_SIZE;  // 卡容量，不是 PSRAM。
        }
    }
    free(frame);
    return err;
}

/** @brief 接收并校验完整帧，保存至 SD 后返回送屏回执。 */
esp_err_t upload_frame(httpd_req_t *request, const char *sd_name)
{
    if (httpd_req_get_hdr_value_len(request, "Transfer-Encoding") || !request->content_len) {
        return send_text(request, "411 Length Required", "需要固定的 Content-Length，不接受分块传输\n");
    }
    char type[64] = {};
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
    if (frame_bytes < EPD_FRAME_ZLIB_HEADER_BYTES || frame_bytes > EPD_FRAME_MAX_BYTES) {
        return send_text(request, "413 Content Too Large", "帧长度必须在 16 到 960012 字节之间\n");
    }
    if (!board_sd_mounted()) {
        return send_text(request, "503 Service Unavailable", "SD 卡未挂载\n");
    }

    const TransferLight transfer_light(request);
    const FrameTransfer transfer;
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
        if (!receive_exact(request, prefetched + prefetched_bytes, EPD_FRAME_ZLIB_HEADER_BYTES - prefetched_bytes)) {
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "没有收到完整帧头");
        }
        prefetched_bytes = EPD_FRAME_ZLIB_HEADER_BYTES;
    }
    if (epd_frame_parse_header(prefetched, EPD_FRAME_ZLIB_HEADER_BYTES, &info) != ESP_OK ||
        info.frame_bytes != frame_bytes) {
        return send_text(request, "422 Unprocessable Content", "帧头或帧长度无效\n");
    }
    const esp_err_t err = save_sd_upload(request, sd_name, prefetched, prefetched_bytes, info);
    switch (err) {
    case ESP_OK: break;
    case ESP_ERR_INVALID_ARG:
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "帧文件名非法");
    case ESP_ERR_NOT_ALLOWED:
        return send_text(request, "409 Conflict", "SD 卡已有同名文件或目录\n");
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

    const uint32_t id = app_post_transfer_display(display_cmd::pick_sd, sd_name);
    char body[32];
    snprintf(body, sizeof(body), "{\"id\":%" PRIu32 "}", id);
    httpd_resp_set_status(request, "202 Accepted");
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, body);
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

esp_err_t send_list_item(httpd_req_t *request, const char *id, const char *name, bool first, const char *revision = nullptr)
{
    constexpr size_t kEscapedBytes = (BOARD_SD_FRAME_NAME_BYTES - 1) * 6 + 1;
    char escaped_id[kEscapedBytes], escaped_name[kEscapedBytes];
    escape_json(escaped_id, id);
    escape_json(escaped_name, name);
    char json[kEscapedBytes * 2 + 192];
    const auto rule = playlist_rule(id);
    snprintf(json, sizeof(json), "%s{\"id\":\"%s\",\"name\":\"%s\",\"revision\":\"%s\",\"enabled\":%s,\"minutes\":%d}",
             first ? "" : ",", escaped_id, escaped_name, revision ? revision : "",
             rule.enabled ? "true" : "false", rule.minutes);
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
    bool available = true;
    int count = 0;
    const esp_err_t err = page.limit != 0 ? playlist_browse_page(page.after, page.limit, s_sd_page)
                                         : playlist_browse_frames(s_sd_page.names, s_sd_page.count);
    count = s_sd_page.count;
    available = err != ESP_ERR_INVALID_STATE;
    if (err == ESP_ERR_INVALID_ARG) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "SD 卡分页游标非法");
    }
    if (available && err != ESP_OK) {
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "无法读取 SD 卡目录");
    }

    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    if (httpd_resp_sendstr_chunk(request, available ? "{\"available\":true,\"frames\":["
                                                   : "{\"available\":false,\"frames\":[") != ESP_OK) {
        return ESP_FAIL;
    }
    for (int i = 0; i < count; ++i) {
        const char *name = s_sd_page.names[i];
        char revision[64];
        if (page.limit != 0) {
            const auto &file = s_sd_page.revisions[i];
            snprintf(revision, sizeof(revision), "%" PRIx32 ":%" PRIx32 ":%zu:%" PRId64,
                     s_sd_page.card_manufacturer, s_sd_page.card_serial, file.bytes, file.modified);
        }
        if (send_list_item(request, name, name, i == 0, page.limit != 0 ? revision : nullptr) != ESP_OK) {
            return ESP_FAIL;
        }
    }
    if (page.limit != 0) {
        char escaped[BOARD_SD_FRAME_NAME_BYTES * 6] = {};
        if (s_sd_page.more) escape_json(escaped, s_sd_page.names[count - 1]);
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

/** @brief GET /frames/storage 查询两个来源，未能读取的来源返回 null。 */
esp_err_t handle_frame_storage(httpd_req_t *request)
{
    const FrameTransfer transfer;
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

/** @brief GET /frame 流式返回编码帧，发送中断时关闭连接，避免客户端接收半帧。 */
esp_err_t handle_frame_download(httpd_req_t *request)
{
    encoded_id id;
    const frame_source source = parse_query(request, &id);
    if (source == frame_source::invalid) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "需要有效的 source 和 id");
    }
    const FrameTransfer transfer;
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
    for (size_t offset = 0; offset < frame_bytes;) {
        const size_t remaining = frame_bytes - offset;
        const size_t count = remaining < sizeof(s_chunk) ? remaining : sizeof(s_chunk);
        err = board_sd_browse_read(s_chunk, count);
        if (err != ESP_OK ||
            httpd_resp_send_chunk(request, reinterpret_cast<const char *>(s_chunk), count) != ESP_OK) {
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
    transfer_light_t light;
};

QueueHandle_t s_thumb_queue;

/** @brief 读取完整帧并发送小图，文件和 PSRAM 工作区不与其他请求共享。 */
void send_thumbnail(const thumbnail_request &job)
{
    const TransferLight transfer_light(job.light);
    auto *pixels = static_cast<uint8_t *>(heap_caps_malloc(2 * EPD_FRAME_PIXEL_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (pixels == nullptr) {
        httpd_resp_set_status(job.http, "503 Service Unavailable");
        httpd_resp_sendstr(job.http, "缩略图工作区不足\n");
        return;
    }
    uint8_t *scratch = pixels + EPD_FRAME_PIXEL_BYTES;
    const esp_err_t err = board_sd_decode_frame(job.id, pixels, scratch);

    // 解压完成后压缩输入已用完，将工作区复用为 RGB565 响应。
    if (err == ESP_ERR_NO_MEM) {
        httpd_resp_set_status(job.http, "503 Service Unavailable");
        httpd_resp_sendstr(job.http, "缩略图工作区不足\n");
    } else if (err == ESP_ERR_NOT_FOUND || err == ESP_ERR_INVALID_ARG) {
        httpd_resp_send_err(job.http, HTTPD_404_NOT_FOUND, "画面不存在");
    } else if (err != ESP_OK || !make_thumbnail(pixels, scratch, job.scale)) {
        httpd_resp_send_err(job.http, HTTPD_500_INTERNAL_SERVER_ERROR, "无法生成缩略图");
    } else {
        const size_t bytes = (EPD_FRAME_WIDTH / job.scale) * (EPD_FRAME_HEIGHT / job.scale) * 2;
        httpd_resp_set_type(job.http, "application/octet-stream");
        httpd_resp_set_hdr(job.http, "Cache-Control", "no-store");
        httpd_resp_send(job.http, reinterpret_cast<const char *>(scratch), bytes);
    }
    heap_caps_free(pixels);
}

/** @brief 串行处理缩略图；响应成功或失败都必须归还 HTTP 连接。 */
void thumbnail_task(void *arg)
{
    auto queue = static_cast<QueueHandle_t>(arg);
    for (;;) {
        thumbnail_request job;
        xQueueReceive(queue, &job, portMAX_DELAY);
        send_thumbnail(job);
        httpd_req_async_handler_complete(job.http);
    }
}

/** @brief 由 HTTP 任务按需启动。放在 Core 1 避免抢占 Core 0 的 Wi-Fi 射频与协议栈收发。 */
bool start_thumbnail_task()
{
    if (s_thumb_queue != nullptr) return true;
    s_thumb_queue = xQueueCreate(1, sizeof(thumbnail_request));
    if (s_thumb_queue == nullptr) return false;
    if (xTaskCreatePinnedToCore(thumbnail_task, "frame_thumb", 4096, s_thumb_queue, 3, nullptr, 1) != pdPASS) {
        vQueueDelete(s_thumb_queue);
        s_thumb_queue = nullptr;
        return false;
    }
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
    char query[sizeof(encoded_id) + 64];
    char scale_text[3] = {};
    if (httpd_req_get_url_query_str(request, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "scale", scale_text, sizeof(scale_text)) == ESP_OK) {
        if (strcmp(scale_text, "2") == 0) scale = 2;
        else if (strcmp(scale_text, "4") == 0) scale = 4;
        else if (strcmp(scale_text, "10") == 0) scale = 10;
        else return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "缩略图 scale 必须是 2、4 或 10");
    }
    thumbnail_request job{nullptr, {}, scale, transfer_light_channel(request)};
    if (strlen(id) >= sizeof(job.id)) {
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "画面不存在");
    }
    strcpy(job.id, id);
    const FrameTransfer transfer;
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
    if (strcasecmp(id, kWeatherFile) == 0 && weather_configured()) {
        return send_text(request, "409 Conflict", "天气画面受保护\n");
    }
    if (app_storage_transfer_pending()) {
        return send_text(request, "409 Conflict", "SD 卡有上传画面正在等待送屏\n");
    }
    const esp_err_t err = board_sd_delete_frame(id);

    switch (err) {
    case ESP_OK:
        httpd_resp_set_status(request, "204 No Content");
        return httpd_resp_send(request, nullptr, 0);
    case ESP_ERR_INVALID_ARG:
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "帧文件名非法");
    case ESP_ERR_NOT_FOUND:
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "画面不存在");
    case ESP_ERR_INVALID_STATE:
        httpd_resp_set_status(request, "503 Service Unavailable");
        return httpd_resp_sendstr(request, "SD 卡未挂载\n");
    case ESP_ERR_INVALID_RESPONSE:
        httpd_resp_set_status(request, "422 Unprocessable Content");
        return httpd_resp_sendstr(request, "文件不是有效帧\n");
    default:
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "存储错误，无法删除画面");
    }
}

}  // namespace

esp_err_t app_register_frame_browse()
{
    static const httpd_uri_t routes[] = {
        {.uri = "/frames", .method = HTTP_GET, .handler = handle_frame_list, .user_ctx = nullptr},
        {.uri = "/frames/storage", .method = HTTP_GET, .handler = handle_frame_storage, .user_ctx = nullptr},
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
