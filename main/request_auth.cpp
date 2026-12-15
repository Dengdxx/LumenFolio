#include "request_auth.h"

#include <cstring>

#include "board_wifi.h"
#include "esp_log.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "transfer_light.h"

namespace {

constexpr const char *kTag = "request_auth";

}  // namespace

bool app_request_is_trusted_ble(httpd_req_t *request)
{
    if (request == nullptr) return false;
    if (transfer_light_channel(request) == TRANSFER_LIGHT_BLE) return true;

    const int fd = httpd_req_to_sockfd(request);
    if (fd < 0) {
        ESP_LOGW(kTag, "拒绝请求：无法取得套接字");
        return false;
    }
    sockaddr_in peer = {};
    socklen_t length = sizeof(peer);
    if (getpeername(fd, reinterpret_cast<sockaddr *>(&peer), &length) != 0) {
        ESP_LOGW(kTag, "拒绝请求：getpeername 失败");
        return false;
    }
    if (peer.sin_family != AF_INET) {
        ESP_LOGW(kTag, "拒绝请求：地址族 %d", peer.sin_family);
        return false;
    }
    if (peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK)) return true;

    // 某些 lwIP 配置会把本机回环连接呈现为设备自己的 STA 地址。
    lumenfolio::board_wifi::status_t status = {};
    board_wifi_get_status(&status);
    if (status.connected) board_wifi_touch();
    char peer_ip[16] = {};
    inet_ntoa_r(peer.sin_addr, peer_ip, sizeof(peer_ip));
    if (status.ip[0] != '\0' && strcmp(peer_ip, status.ip) == 0) return true;

    ESP_LOGW(kTag, "拒绝非 BLE 回环来源：%s", peer_ip);
    return false;
}
