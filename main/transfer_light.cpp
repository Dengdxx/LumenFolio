#include "transfer_light.h"

#include <cstring>
#include <mutex>

#include "esp_coexist.h"
#include "led_fsm.h"
#include "lwip/sockets.h"

namespace {

bool is_loopback(httpd_req_t *request)
{
    if (request == nullptr) {
        return false;
    }
    sockaddr_storage peer = {};
    socklen_t length = sizeof(peer);
    if (getpeername(httpd_req_to_sockfd(request), reinterpret_cast<sockaddr *>(&peer), &length) != 0) {
        return false;
    }
    if (peer.ss_family == AF_INET) {
        return reinterpret_cast<const sockaddr_in *>(&peer)->sin_addr.s_addr == htonl(INADDR_LOOPBACK);
    }
#if LWIP_IPV6
    if (peer.ss_family == AF_INET6) {
        static const unsigned char mapped_loopback[16] = {
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 127, 0, 0, 1,
        };
        return memcmp(&reinterpret_cast<const sockaddr_in6 *>(&peer)->sin6_addr,
                      mapped_loopback, sizeof(mapped_loopback)) == 0;
    }
#endif
    return false;
}

}  // namespace

extern "C" transfer_light_t transfer_light_channel(httpd_req_t *request)
{
    if (request == nullptr) {
        return TRANSFER_LIGHT_NONE;
    }
    return is_loopback(request) ? TRANSFER_LIGHT_BLE : TRANSFER_LIGHT_WIFI;
}

namespace {
// HTTP 请求和主动天气 GET 可以重叠，最后一个任务退出时才撤销本通道灯语。
std::mutex light_lock;
unsigned transfers[TRANSFER_LIGHT_BLE + 1];

void set_transfer(transfer_light_t channel, bool begin)
{
    if (channel != TRANSFER_LIGHT_WIFI && channel != TRANSFER_LIGHT_BLE) return;
    std::lock_guard lock(light_lock);
    auto &active = transfers[channel];
    if (begin) ++active;
    else if (active) --active;
    const bool on = active != 0;
    if (channel == TRANSFER_LIGHT_WIFI) {
        esp_coex_preference_set(on ? ESP_COEX_PREFER_WIFI : ESP_COEX_PREFER_BALANCE);
    }
    led_state_set(channel == TRANSFER_LIGHT_WIFI ? LED_STATE_WIFI_XFER : LED_STATE_BLE_XFER, on);
}
}  // namespace

extern "C" void transfer_light_begin(transfer_light_t channel)
{
    set_transfer(channel, true);
}

extern "C" void transfer_light_end(transfer_light_t channel)
{
    set_transfer(channel, false);
}
