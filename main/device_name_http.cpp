#include "device_name_http.h"

#include <cstdio>
#include <cstring>

#include "app.h"
#include "board_ble.h"
#include "cJSON.h"
#include "device_name.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "ota_service.h"
#include "request_auth.h"

namespace {

constexpr const char *kTag = "device_name";
constexpr size_t kMaxBody = 512;

esp_err_t send_text(httpd_req_t *request, const char *status, const char *message)
{
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(request, message);
}

void escape_json(char *out, size_t size, const char *value)
{
    size_t used = 0;
    if (out == nullptr || size == 0) return;
    for (const auto *cursor = reinterpret_cast<const unsigned char *>(value);
         cursor != nullptr && *cursor != '\0'; ++cursor) {
        if (*cursor == '"' || *cursor == '\\') {
            if (used + 2 >= size) break;
            out[used++] = '\\';
            out[used++] = static_cast<char>(*cursor);
        } else if (*cursor < 0x20) {
            const int written = snprintf(out + used, size - used, "\\u%04x", *cursor);
            if (written < 0 || used + static_cast<size_t>(written) >= size) break;
            used += static_cast<size_t>(written);
        } else {
            if (used + 1 >= size) break;
            out[used++] = static_cast<char>(*cursor);
        }
    }
    out[used] = '\0';
}

int hex_value(char value)
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

bool decode_value(const char *value, size_t length, char *out, size_t out_size)
{
    size_t used = 0;
    for (size_t index = 0; index < length;) {
        unsigned char c = static_cast<unsigned char>(value[index++]);
        if (c == '+') {
            c = ' ';
        } else if (c == '%') {
            if (index + 1 >= length) return false;
            const int high = hex_value(value[index]);
            const int low = hex_value(value[index + 1]);
            if (high < 0 || low < 0) return false;
            c = static_cast<unsigned char>((high << 4) | low);
            index += 2;
        }
        if (used + 1 >= out_size) return false;
        out[used++] = static_cast<char>(c);
    }
    out[used] = '\0';
    return true;
}

bool form_value(const char *body, const char *key, char *out, size_t out_size)
{
    const size_t key_length = strlen(key);
    const char *cursor = body;
    while (*cursor != '\0') {
        const char *amp = strchr(cursor, '&');
        const size_t pair_length = amp == nullptr ? strlen(cursor) : static_cast<size_t>(amp - cursor);
        const char *equal = static_cast<const char *>(memchr(cursor, '=', pair_length));
        if (equal != nullptr && static_cast<size_t>(equal - cursor) == key_length &&
            memcmp(cursor, key, key_length) == 0) {
            return decode_value(equal + 1, pair_length - key_length - 1, out, out_size);
        }
        if (amp == nullptr) break;
        cursor = amp + 1;
    }
    return false;
}

bool json_name(const char *body, char *out, size_t out_size)
{
    cJSON *root = cJSON_Parse(body);
    if (root == nullptr) return false;
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
    const bool valid = cJSON_IsString(name) && name->valuestring != nullptr &&
                       strlen(name->valuestring) < out_size;
    if (valid) strlcpy(out, name->valuestring, out_size);
    cJSON_Delete(root);
    return valid;
}

esp_err_t handle_device_name(httpd_req_t *request)
{
    if (!app_request_is_trusted_ble(request)) {
        return send_text(request, "403 Forbidden", "只能通过蓝牙修改设备名称\n");
    }
    if (app_factory_reset_in_progress()) {
        return send_text(request, "409 Conflict", "相框正在恢复出厂设置\n");
    }
    if (request->content_len == 0) {
        return send_text(request, "400 Bad Request", "请求体为空\n");
    }
    if (request->content_len > kMaxBody) {
        return send_text(request, "413 Content Too Large", "设备名称过长\n");
    }

    char body[kMaxBody + 1] = {};
    size_t received = 0;
    while (received < request->content_len) {
        const int result = httpd_req_recv(request, body + received, request->content_len - received);
        if (result == HTTPD_SOCK_ERR_TIMEOUT) {
            return send_text(request, "408 Request Timeout", "读取设备名称超时\n");
        }
        if (result <= 0) {
            return send_text(request, "500 Internal Server Error", "读取设备名称失败\n");
        }
        received += static_cast<size_t>(result);
    }
    body[received] = '\0';

    char name[kDeviceNameTextBytes] = {};
    const char *content_type = nullptr;
    const size_t content_type_length = httpd_req_get_hdr_value_len(request, "Content-Type");
    char type[64] = {};
    if (content_type_length > 0 && content_type_length < sizeof(type)) {
        if (httpd_req_get_hdr_value_str(request, "Content-Type", type, sizeof(type)) == ESP_OK) {
            content_type = type;
        }
    }
    const bool json_body = content_type != nullptr && strstr(content_type, "application/json") != nullptr;
    const bool parsed = json_body ? json_name(body, name, sizeof(name))
                                  : form_value(body, "name", name, sizeof(name));
    if (!parsed) {
        return send_text(request, "400 Bad Request", "缺少 name 参数\n");
    }

    char normalized[kDeviceNameTextBytes] = {};
    esp_err_t err = device_name_validate(name, normalized, sizeof(normalized));
    if (err == ESP_ERR_INVALID_SIZE) {
        return send_text(request, "400 Bad Request", "名称过长：最多 11 个卷标字节（约 5 个汉字）\n");
    }
    if (err != ESP_OK) {
        return send_text(request, "400 Bad Request", "名称包含不支持的字符\n");
    }

    char final_name[kDeviceNameTextBytes] = {};
    err = device_name_rename(normalized, final_name, sizeof(final_name));
    if (err == ESP_ERR_INVALID_ARG) {
        return send_text(request, "400 Bad Request", "名称无法写入 FAT 卷标，请换一个名称\n");
    }
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "保存设备名称失败：%s", esp_err_to_name(err));
        return send_text(request, "500 Internal Server Error", "保存设备名称失败\n");
    }

    app_wake_guard();
    board_ble_status_changed();
    char escaped[kDeviceNameTextBytes * 6 + 1] = {};
    escape_json(escaped, sizeof(escaped), final_name);
    char json[256] = {};
    snprintf(json, sizeof(json), "{\"ok\":true,\"device_name\":\"%s\"}", escaped);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, json);
}

}  // namespace

esp_err_t app_register_device_name()
{
    static const httpd_uri_t route = {
        .uri = "/device/name",
        .method = HTTP_POST,
        .handler = handle_device_name,
        .user_ctx = nullptr,
    };
    return otaServiceRegisterHandler(&route);
}
