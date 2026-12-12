#include "transfer_light.h"

#include <cstring>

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

extern "C" void transfer_light_begin(transfer_light_t channel)
{
    if (channel == TRANSFER_LIGHT_BLE) {
        led_state_set(LED_STATE_BLE_XFER, true);
    } else if (channel == TRANSFER_LIGHT_WIFI) {
        led_state_set(LED_STATE_WIFI_XFER, true);
    }
}

extern "C" void transfer_light_end(transfer_light_t channel)
{
    if (channel == TRANSFER_LIGHT_BLE) {
        led_state_set(LED_STATE_BLE_XFER, false);
    } else if (channel == TRANSFER_LIGHT_WIFI) {
        led_state_set(LED_STATE_WIFI_XFER, false);
    }
}
