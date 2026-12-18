#pragma once

#include <stdint.h>

#include "esp_err.h"

/**
 * @file usb_disk.h
 * @brief 运行态 USB 移动磁盘模式：CDC 控制台与 MSC 独占 SD 卡。
 *
 * 只有用户选择移动磁盘且检测到 USB 主机枚举时才启动 OTG；充电器不会启动 OTG。
 * 主机完成 SCSI 握手后，本模块等待相框空闲，取得存储维护锁并卸载 FAT，再把
 * 原始 SD 扇区交给 MSC。主机安全弹出或拔线后先重新挂载 FAT 并刷新播放列表，
 * 再释放维护锁。重挂失败时由热插拔任务重试。
 */

/** @brief 移动磁盘对外状态。 */
enum class usb_disk_state : uint8_t {
    disabled,      ///< 用户选择仅供电与正常运行
    idle,          ///< 已启用但当前没有外部供电
    ejected,       ///< 已弹出，重新插线或切换开关后可再次连接
    waiting_host,  ///< OTG 已启动，等待电脑完成 SCSI 握手
    waiting_idle,  ///< 已识别电脑，等待相框空闲并交接 SD 卡
    connected,     ///< SD 卡已交给电脑，可读写
    ejecting,      ///< 设置已关闭，等待电脑安全弹出或拔线
    error,         ///< USB PHY、SD 初始化或读写失败
};

/** @brief 按配置创建或唤醒 USB 磁盘管理任务，关闭且会话结束后释放任务栈。 */
esp_err_t usb_disk_init();

/** @brief 设置变化后唤醒管理任务，使其立即重新评估启动、等待弹出或退出。 */
void usb_disk_notify_config_changed();

/** @brief OTG 会话是否正在运行（包括等待握手和等待空闲）。 */
bool usb_disk_active();

/** @brief OTG 会话或存储维护是否占用设备，供电源守护避免休眠。 */
bool usb_disk_busy();

/** @brief SD 卡是否已经以原始扇区方式交给 USB 主机。 */
bool usb_disk_media_ready();

/** @brief 当前状态，供状态接口和小程序展示。 */
usb_disk_state usb_disk_current_state();

/** @brief 状态机机器可读名称，返回常量字符串。 */
const char *usb_disk_state_name();

/** @brief 最近一次失败原因代码；没有失败返回空字符串。 */
const char *usb_disk_error_name();
