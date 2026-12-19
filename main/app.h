#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/**
 * @file app.h
 * @brief 应用层动作入口。
 *
 * 控制台（串口与 HTTP 共用的那套命令）通过这几个函数驱动应用，不直接碰
 * 任务、队列和硬件。命令语义在 console.cpp 里，动作实现留在 main.cpp。
 */

/** @brief 屏幕动作。按键与控制台都投到这里，由显示任务串行执行。 */
enum class display_cmd { refresh, next, prev, pick_sd, weather };

/**
 * @brief 把一条屏幕动作投给显示任务。
 *
 * @param[in] cmd 动作。
 * @param[in] sd_name 仅 pick_sd 使用，由调用方校验为根目录帧文件名，入队时复制。
 * @return ESP_OK 已入队；ESP_ERR_INVALID_STATE 队列或显示任务不可用；ESP_ERR_NO_MEM 队列满。
 *
 * @note 只投递不等待：一次整帧刷新要几十秒，控制台不能跟着卡住。
 */
esp_err_t app_post_display(display_cmd cmd, const char *sd_name = nullptr);

/** @brief 给已保存的上传帧分配查询 ID，并投递显示。投递失败也保留该 ID 的结果。 */
uint32_t app_post_transfer_display(display_cmd cmd, const char *sd_name);

/** @brief 按本次开机内的上传 ID 查询阶段及说明；返回的字符串为常量。 */
bool app_display_transfer_status(uint32_t id, const char *&stage, const char *&message);

/** @brief 该存储来源仍有待送屏的上传帧。HTTP 修改原件前查询以保护关联 ID。 */
bool app_storage_transfer_pending();

/**
 * @brief 请求立即进入深度睡眠。
 *
 * @note 只置标志，真正的睡眠由电源守护任务下次空闲检查时执行。显式请求不看充电器、
 *       USB 枚举和 OTA 状态，也不受显示任务是否还活着影响。
 */
void app_request_sleep(void);

/**
 * @brief 本次开机不再自动睡眠，直到复位或收到 sleep。
 *
 * @note 电池供电时空闲超时会自动睡。这条命令把它钉住，方便长时间观察。
 *       接着充电器时本来就不会自动睡。
 */
void app_hold_awake(void);

/**
 * @brief 写一段运行时诊断文本，供控制台的 status 命令使用。
 *
 * @param[out] buf  输出缓冲，按行写 key=value。
 * @param[in]  size 缓冲长度。
 *
 * @note 只读缓存，不采样、不阻塞，可以从 HTTP 任务里调。
 */
void app_describe(char *buf, size_t size);

/**
 * @brief 记下画面上传、浏览或预览开始，电源守护在请求结束前不自动深睡。
 *
 * @note 只置标志。传输在 HTTP 任务里进行，睡眠由另一个任务判断，两边只读写这一个标志。
 */
void app_frame_transfer_begin(void);

/**
 * @brief 画面请求结束，恢复空闲计时。无论成功还是失败都要调用。
 */
void app_frame_transfer_end(void);

/** @brief 立即唤醒电源守护任务重新评估 PM 锁与 Wi-Fi 状态。 */
void app_wake_guard(void);

/** @brief 轻度睡眠被唤醒时立即请求采样任务现采一次 ADC 并刷新电量档位。 */
void app_sample_power_now(void);

/** @brief 查询当前是否处于充电、充满或 USB 枚举等外部供电状态。 */
bool app_external_power(void);

/** @brief HTTP 服务启动后注册设备画面上传、浏览和管理接口。 */
esp_err_t app_register_frame_browse(void);
void app_frame_precache_thumbs(void);

/** @brief 按键、命令入队或轮播截止时间变化后，通知显示任务重查队列与时钟。 */
void app_wake_display();

/** @brief 天气请求结束后检查外部供电、OTA 和并发传输，按需提前释放无线。 */
void app_weather_network_done();

/** @brief 轮播重新计时后打断旧的电池等待，仅重新排期。 */
void app_reschedule_power();

/**
 * @brief 进入画面存储维护窗，独占显示任务、待送屏记录与天气任务。
 *
 * 成功时调用线程持有维护锁并置维护标志，其他存储请求应立即拒绝；
 * 必须由同一线程调用 app_storage_maintenance_end() 释放。
 * 显示、上传、天气、OTA 或排队命令未空闲时立即返回 false。
 */
bool app_storage_maintenance_begin();
void app_storage_maintenance_end();
/** @brief 重命名或恢复出厂维护期间，其他存储读写必须拒绝。 */
bool app_storage_maintenance_active();

/** @brief 唤醒 SD 热插拔任务，重新检查挂载与播放列表恢复。 */
void app_wake_storage();

/** @brief USB 释放原始卡后，持有维护锁的任务同步重挂并恢复播放列表。 */
bool app_restore_usb_storage();

/** @brief 当前 SD 挂载代次；每次重新挂载成功后递增，供客户端失效图库缓存。 */
uint32_t app_storage_generation();

/** @brief 控制面状态变化只发失效通知，实际内容由加密会话读回。 */
#ifdef ESP_PLATFORM
void app_status_changed();
void app_gallery_changed();
uint32_t app_gallery_version();
#else
inline void app_status_changed() {}
inline void app_gallery_changed() {}
inline uint32_t app_gallery_version() { return 0; }
#endif

/** @brief 追加完整的运行状态 JSON 字段，缓冲不足时返回原长度。 */
int app_append_status(char *buf, size_t size, int used);
/** @brief 首次电脑写入前更新持久化版本，覆盖同名同大小的文件也会使旧预览失效。 */
void app_usb_written();
uint32_t app_usb_revision();

/**
 * @brief 暂停 USB-SERIAL-JTAG 控制台并卸载驱动，为 OTG 让出共享 PHY。
 * @return 控制台任务已停止并卸载驱动返回 true；超时返回 false。
 */
bool app_serial_console_suspend();

/** @brief OTG 退出后重新安装 USB-SERIAL-JTAG 驱动并恢复控制台任务；失败时由守护任务重试。 */
void app_serial_console_resume();

/** @brief 缩略图后台任务仍有排队或运行中的画面读取。 */
bool app_frame_worker_busy();

/** @brief 重命名后同步内存与 NVS 的最后画面恢复引用；未匹配时 changed 为 false。 */
esp_err_t app_rename_frame_reference(const char *old_name, const char *new_name, bool &changed);
/** @brief 删除组件后同步清理内存与 NVS 的最后画面恢复引用。 */
esp_err_t app_clear_frame_reference(const char *name, bool &changed);

/**
 * @brief 冻结画面、上传、天气和显示写入，开始恢复出厂设置。
 * @param[out] preserve_power_screen 当前是否处于低电关机安全画面，须保留该状态。
 * @return 已冻结返回 true；任务忙或缩略图未结束时返回 false。
 * @note 成功后广播冻结标志并停止 STA；调用方无需持有存储锁。
 */
bool app_factory_reset_begin(bool &preserve_power_screen);
/** @brief NVS 清理失败时撤销冻结并恢复此前的 STA 运行状态，不修改 RTC 恢复状态。 */
void app_factory_reset_cancel();
/** @brief 清理成功后清除用户画面恢复状态，并在重启前保持业务冻结。 */
void app_factory_reset_commit(bool preserve_power_screen);
/** @brief 恢复出厂已开始，其他画面读写必须拒绝或等待重启。 */
bool app_factory_reset_in_progress();
/** @brief 启动恢复未完成时冻结业务入口，同时保留低功耗睡眠能力。 */
void app_factory_reset_hold_boot_pending(bool preserve_power_screen);
/** @brief 启动存储恢复失败时冻结业务写入；不写 SD、NVS，仍允许低功耗睡眠。 */
void app_storage_hold_boot_pending(bool preserve_power_screen);
/** @brief 启动恢复阶段清除 RTC 恢复镜像和轮播游标，不写 SD。 */
void app_factory_reset_clear_boot_restore_state(bool preserve_power_screen);
