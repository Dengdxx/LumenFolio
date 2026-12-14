#include "wifi_config.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#include "app.h"
#include "board_wifi.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "ota_service.h"
#include "transfer_light.h"

namespace {

constexpr const char *kTag = "wifi_cfg";
constexpr size_t kMaxBody = 512;

bool from_loopback(httpd_req_t *request)
{
    if (transfer_light_channel(request) == TRANSFER_LIGHT_BLE) return true;
    const int fd = httpd_req_to_sockfd(request);
    if (fd < 0) {
        ESP_LOGW(kTag, "Wi-Fi 配置拒绝：无法取得套接字");
        return false;
    }
    sockaddr_in peer = {};
    socklen_t length = sizeof(peer);
    if (getpeername(fd, reinterpret_cast<sockaddr *>(&peer), &length) != 0) {
        ESP_LOGW(kTag, "Wi-Fi 配置拒绝：getpeername 失败");
        return false;
    }
    if (peer.sin_family != AF_INET) {
        ESP_LOGW(kTag, "Wi-Fi 配置拒绝：地址族 %d", peer.sin_family);
        return false;
    }
    if (peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK)) {
        return true;
    }
    // 某些 lwIP 配置会把本机回环连接呈现为设备自己的 STA 地址。
    lumenfolio::board_wifi::status_t status = {};
    board_wifi_get_status(&status);
    if (status.connected) {
        board_wifi_touch();
    }
    char peer_ip[16] = {};
    inet_ntoa_r(peer.sin_addr, peer_ip, sizeof(peer_ip));
    if (status.ip[0] != '\0' && strcmp(peer_ip, status.ip) == 0) {
        return true;
    }
    ESP_LOGW(kTag, "拒绝非蓝牙来源的 Wi-Fi 配置请求：%s", peer_ip);
    return false;
}

esp_err_t send_text(httpd_req_t *request, const char *status, const char *message)
{
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(request, message);
}

void escape_json(char *out, size_t size, const char *value)
{
    size_t used = 0;
    if (size == 0) {
        return;
    }
    for (; *value != '\0'; ++value) {
        const unsigned char c = static_cast<unsigned char>(*value);
        if (c == '"' || c == '\\') {
            if (used + 2 >= size) {
                break;
            }
            out[used++] = '\\';
            out[used++] = static_cast<char>(c);
        } else if (c < 0x20) {
            if (used + 6 >= size) {
                break;
            }
            const int written = snprintf(out + used, size - used, "\\u%04x", c);
            if (written <= 0) {
                break;
            }
            used += static_cast<size_t>(written);
        } else {
            if (used + 1 >= size) {
                break;
            }
            out[used++] = static_cast<char>(c);
        }
    }
    out[used] = '\0';
}

int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool decode_value(const char *source, size_t length, char *out, size_t out_size)
{
    size_t used = 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = static_cast<unsigned char>(source[i]);
        if (c == '+') {
            c = ' ';
        } else if (c == '%' && i + 2 < length) {
            const int high = hex_value(source[i + 1]);
            const int low = hex_value(source[i + 2]);
            if (high < 0 || low < 0) {
                return false;
            }
            c = static_cast<unsigned char>((high << 4) | low);
            i += 2;
        }
        if (used + 1 >= out_size) {
            return false;
        }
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
        if (amp == nullptr) {
            break;
        }
        cursor = amp + 1;
    }
    return false;
}

esp_err_t handle_status(httpd_req_t *request)
{
    if (!from_loopback(request)) {
        return send_text(request, "403 Forbidden", "只能通过蓝牙读取相框 Wi-Fi 配置\n");
    }
    lumenfolio::board_wifi::status_t status = {};
    board_wifi_get_status(&status);
    if (status.connected) {
        board_wifi_touch();
    }
    char escaped[256];
    char json[512];
    escape_json(escaped, sizeof(escaped), status.ssid);
    snprintf(json, sizeof(json),
             "{\"configured\":%s,\"connected\":%s,\"active\":%s,\"ssid\":\"%s\",\"ip\":\"%s\",\"reason\":%d,\"standby\":%s,\"standby_mode\":%u}",
             status.configured ? "true" : "false", status.connected ? "true" : "false",
             status.active ? "true" : "false", escaped, status.ip, status.reason,
             board_wifi_standby() ? "true" : "false",
             static_cast<unsigned>(board_wifi_standby_mode()));
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, json);
}

esp_err_t handle_update(httpd_req_t *request)
{
    if (!from_loopback(request)) {
        return send_text(request, "403 Forbidden", "只能通过蓝牙修改相框 Wi-Fi\n");
    }
    if (request->content_len == 0) {
        return send_text(request, "400 Bad Request", "请求体为空\n");
    }
    if (request->content_len > kMaxBody) {
        return send_text(request, "413 Content Too Large", "Wi-Fi 配置过长\n");
    }

    char body[kMaxBody + 1] = {};
    size_t received = 0;
    while (received < request->content_len) {
        const int result = httpd_req_recv(request, body + received, request->content_len - received);
        if (result == HTTPD_SOCK_ERR_TIMEOUT) {
            return send_text(request, "408 Request Timeout", "读取 Wi-Fi 配置超时\n");
        }
        if (result <= 0) {
            return send_text(request, "500 Internal Server Error", "读取 Wi-Fi 配置失败\n");
        }
        received += static_cast<size_t>(result);
    }
    body[received] = '\0';

    // 复用加密 BLE 配网入口，唤醒高速通道与修改热点互不覆盖。
    if (strcmp(body, "action=wake") == 0) {
        if (board_wifi_start_sta() != ESP_OK) return send_text(request, "503 Service Unavailable", "Wi-Fi 启动失败");
        board_wifi_touch();
        app_wake_guard();
        return handle_status(request);
    }
    if (!strcmp(body, "standby=0") || !strcmp(body, "standby=1") || !strcmp(body, "standby=2")) {
        if (board_wifi_set_standby_mode(static_cast<uint8_t>(body[8] - '0')) != ESP_OK) {
            return send_text(request, "500 Internal Server Error", "保存失败");
        }
        return handle_status(request);
    }
    char ssid[33] = {};
    char password[64] = {};
    if (!form_value(body, "ssid", ssid, sizeof(ssid)) ||
        !form_value(body, "password", password, sizeof(password))) {
        return send_text(request, "400 Bad Request", "缺少 ssid 或 password\n");
    }
    const size_t ssid_length = strlen(ssid);
    const size_t password_length = strlen(password);
    if (ssid_length == 0 || ssid_length > 32) {
        return send_text(request, "400 Bad Request", "Wi-Fi 名称必须为 1–32 字节\n");
    }
    if (password_length != 0 && (password_length < 8 || password_length > 63)) {
        return send_text(request, "400 Bad Request", "Wi-Fi 密码必须为空或 8–63 字节\n");
    }

    esp_err_t err = board_wifi_configure(ssid, password);
    if (err == ESP_OK) err = board_wifi_start_sta();
    if (err == ESP_ERR_INVALID_ARG) {
        return send_text(request, "400 Bad Request", "Wi-Fi 配置无效\n");
    }
    if (err != ESP_OK) {
        return send_text(request, "500 Internal Server Error", "保存 Wi-Fi 配置失败\n");
    }

    ESP_LOGI(kTag, "已通过蓝牙更新 Wi-Fi：%s", ssid);
    char escaped[256];
    char json[384];
    escape_json(escaped, sizeof(escaped), ssid);
    snprintf(json, sizeof(json), "{\"ok\":true,\"ssid\":\"%s\"}", escaped);
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, json);
}

}  // namespace

esp_err_t app_register_wifi_config()
{
    static const httpd_uri_t routes[] = {
        {.uri = "/wifi", .method = HTTP_GET, .handler = handle_status, .user_ctx = nullptr},
        {.uri = "/wifi", .method = HTTP_POST, .handler = handle_update, .user_ctx = nullptr},
    };
    for (const auto &route : routes) {
        const esp_err_t err = otaServiceRegisterHandler(&route);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}
