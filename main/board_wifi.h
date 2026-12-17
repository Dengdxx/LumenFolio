/**
 * @file board_wifi.h
 * @brief 把设备作为 STA 接入外部热点，供画面、天气和 OTA 共用。
 *
 * 设备不发射热点：上电后连接固定 SSID 的热点，申请 DHCP 租约时上报主机名 LumenFolio。
 * 地址由对端 DHCP 分配，因此每次开机都可能不同，串口日志会打印拿到的 IP。电脑接在同一个热点上，
 * 用这个 IP 访问设备的 8080 端口即可。
 *
 * 热点只支持 2.4 GHz。电脑热点若被系统放在 5 GHz，射频层根本看不见，
 * 日志里会表现为扫不到、连不上。
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

namespace lumenfolio::board_wifi {

/** @brief 当前 Wi-Fi 配置与连接状态。密码永远不会出现在这里。 */
struct status_t {
    bool configured; /**< NVS 中是否保存过用户配网，不代表当前射频已启动。 */
    bool connected;  /**< 是否已拿到 DHCP 地址。 */
    bool active;     /**< STA 射频是否正在运行；空闲休眠时为 false。 */
    char ssid[33];
    char ip[16];
    int reason;
};

}  // namespace lumenfolio::board_wifi

/** @brief NVS 就绪后读取配网和待机设置，无需启动射频。 */
void board_wifi_load_config();

/**
 * @brief 已配网时拉起 STA 并开始连接。未配网时保持关闭并返回 ESP_ERR_INVALID_STATE。
 *
 * @return ESP_OK 表示射频已启动、连接流程已开始，不代表已经连上；
 *         否则返回底层错误码。
 *
 * @note 连接是异步的，成功与否看日志（拿到 IP 会打印 IP_EVENT_STA_GOT_IP 一行）。
 * @note 调用方先初始化 esp_netif 与默认事件循环，BLE 的回环服务也使用同一套网络栈。
 * @note 失败时调用方应继续运行：屏幕仍要能显示，不能因为连不上就停机。
 */
esp_err_t board_wifi_start_sta(bool for_weather = false);

/**
 * @brief 保存新热点并立即重连。
 *
 * SSID 为 1–32 字节；密码为 0（开放网络）或 8–63 字节。配置写入 NVS，
 * 重启后继续生效。该函数不等待 DHCP，连接结果用 board_wifi_get_status() 查询。
 */
esp_err_t board_wifi_configure(const char *ssid, const char *password);

/** @brief 复制当前配置与连接状态；密码不会返回。 */
void board_wifi_get_status(lumenfolio::board_wifi::status_t *out);

/** @brief 深睡前停用 Wi-Fi 射频与重连逻辑，安全可重入。 */
void board_wifi_stop(bool idle_only = false);
/** @brief 仅回收本次天气独占启动的 STA，其他会话接管后保留空闲期。 */
void board_wifi_release_weather();
/** @brief 高速通道使用时刷新空闲截止时间并接管天气网络。 */
void board_wifi_touch();
/** @brief Wi-Fi STA 已启动且尚未空闲停止。 */
bool board_wifi_active();
/** @brief 读取当前 Wi-Fi RSSI、信道与 modem 省电模式（0=NONE, 1=MIN, 2=MAX），未连上返回 false。 */
bool board_wifi_rf_info(int *rssi, int *channel, int *ps);
/** @brief 电池待机模式：0=关闭（2分钟深睡），1=间歇（1s广播+浅睡），2=持续（高频广播常醒）。 */
uint8_t board_wifi_standby_mode();
/** @brief 持久化电池待机模式（0/1/2）并刷新 BLE 广播间隔。 */
esp_err_t board_wifi_set_standby_mode(uint8_t mode);
/** @brief 电池待机时是否保持 BLE 可连接（兼容旧接口：mode != 0）。 */
bool board_wifi_standby();
/** @brief 持久化电池待机策略（兼容旧接口）。 */
esp_err_t board_wifi_set_standby(bool enabled);

/** @brief USB 连接模式：false=仅供电与正常运行，true=连接电脑作为移动磁盘。 */
bool board_wifi_usb_disk_mode();
/** @brief 持久化 USB 连接模式；默认关闭。 */
esp_err_t board_wifi_set_usb_disk_mode(bool enabled);
