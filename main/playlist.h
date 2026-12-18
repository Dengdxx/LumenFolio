#pragma once

#include <stdint.h>
#include <stddef.h>
#include "board_sd.h"
#include "esp_err.h"
#include "weather.h"

/** @brief 合成画面旧标识与根目录标准天气文件名。 */
inline constexpr char kWeatherId[] = "@weather";
inline constexpr char kWeatherFile[] = "weather.bin";
/** @brief 复制配置后释放锁，HTTPS 请求不占用轮播锁。 */
WeatherOptions playlist_weather();

/** @brief SD 卡上的轮播设置。minutes 为 0 的照片继承全局时长。 */
struct PhotoRule {
    bool enabled;
    int minutes;
};

/** @brief 单个画面在存储、配置与轮播中的四种独立状态。 */
struct FrameState {
    bool exists;
    bool has_user_content;
    bool registered;
    bool enabled;
    bool carousel;
};

/**
 * @brief 挂卡后加载设置。自动任务沿用深睡前的剩余时间。
 * @param load_saved 恢复出厂尚未完成时传 false，只用内存默认值，禁止加载旧 playlist.json。
 * @param load_error 接收原始读取结果。提供此参数时可降级到内存默认值，调用方须冻结写入。
 */
esp_err_t playlist_init(bool load_saved = true, esp_err_t *load_error = nullptr);
/**
 * @brief SD 卡自动重挂后重新读取 playlist.json；不同卡时先清除旧卡恢复游标。
 * @param same_card 是否仍为拔卡前的同一张 CID 卡。
 */
esp_err_t playlist_reload_after_remount(bool same_card);
/** @brief 挂卡后按文件名恢复成功画面；深睡保留原截止时间，冷启动重新计时。 */
void playlist_resume(const char *name, int day);
/** @brief 以旧位置为起点环形查找可恢复的画面，跳过停用项和无法解码的原件。 */
bool playlist_replacement(int start, const char *skip, char *name, size_t size);
/** @brief 复制最后一次成功上屏的文件名，供重刷和手动翻页定位。 */
void playlist_current(char *name, size_t size);
/** @brief 清除 RTC 中的恢复游标与计时，不修改 SD 上的 playlist.json 或内存配置。 */
void playlist_reset_restore_state();
/** @brief 按自定义顺序查询图库可管理帧数量；空模板与未登记组件不计入。 */
int playlist_frame_count();
/** @brief 按自定义顺序读取第 index 个帧完整路径。 */
esp_err_t playlist_frame_at(int index, char *path, size_t size);
/** @brief 查找文件名在自定义顺序中的索引，未找到返回 -1。 */
int playlist_frame_index(const char *name);
/** @brief 按自定义顺序列出根目录有效帧（兼容不带分页的 /frames）。 */
esp_err_t playlist_browse_frames(board_sd_frame_names &names, int &count);
/** @brief 按自定义顺序分页列出根目录有效帧（/frames?source=sd&limit=...）。 */
esp_err_t playlist_browse_page(const char *after, int limit, board_sd_frame_page &page);
/** @brief 文件是否允许进入 /frames、缩略图、显示任务与恢复游标。 */
bool playlist_frame_visible(const char *name);
/** @brief 文件是否允许在图库中管理；停用但已登记的组件仍返回 true。 */
bool playlist_frame_manageable(const char *name);
/** @brief 读取组件存在、用户内容、登记、启用与轮播状态。 */
bool playlist_frame_state(const char *name, FrameState &state);
/** @brief 列出 playlist.json 中已登记的组件名（含文件缺失项），返回数量。 */
int playlist_registered_widgets(char (*names)[BOARD_SD_FRAME_NAME_BYTES], int max_count);
/** @brief 组件编辑读取：允许停用或未登记的用户组件，隐藏空模板。 */
bool playlist_widget_readable(const char *name);
/** @brief 快照供图库和显示任务查询，文件名遵循 SD 卡排序规则。 */
PhotoRule playlist_rule(const char *name);
/** @brief RTC 计时，早期唤醒路径可在挂卡和建立网络前调用。 */
bool playlist_due();

/** @brief 从已扫描的顺序读取下一张及剩余秒数，不推进游标、不扫描 SD。 */
int playlist_snapshot(char *shown, char *next, size_t size);
/** @brief 在下一次轮播和电源检查中取最近的唤醒时间。 */
uint32_t playlist_sleep_seconds();
/** @brief 在显示任务空闲时选取下一张启用的照片。 */
bool playlist_next(char *name, size_t size);
/** @brief 物理刷新结束后重新起算，失败时延迟重试。 */
void playlist_shown(const char *name, bool success);
/** @brief 首次保存组件用户数据后登记显式轮播规则；已有规则不被覆盖。 */
esp_err_t playlist_register_widget(const char *name);
/** @brief 从配置、显示引用与 SD 卡移除一个用户组件；系统模板和天气受保护。 */
esp_err_t playlist_remove_widget(const char *name);
/** @brief 校验 playlist.json 原始文本是否满足当前配置结构。 */
bool playlist_json_valid(const char *data, size_t length);

/** @brief 根目录帧重命名对轮播设置与显示恢复引用的影响。 */
struct PlaylistRenameResult {
    bool renamed;
    bool playlist_changed;
    bool display_changed;
};

/**
 * @brief 重命名根目录帧并事务性更新 playlist.json、当前游标与 NVS 显示引用。
 * @note 调用者需持有画面存储维护窗；失败时恢复原文件名及原设置文件。
 */
esp_err_t playlist_rename_frame(const char *old_name, const char *new_name, PlaylistRenameResult &result);

/**
 * @brief 挂载 SD 后、加载轮播配置前，恢复被断电打断的照片重命名。
 * @return ESP_OK 已恢复或无日志；其余错误表示日志仍在，调用方必须冻结写入并等待重启重试。
 * @note 使用 SD 上的双槽 CRC 日志和原卡 CID；文件恢复后同步 playlist.json 与 NVS 显示引用，
 *       任一步失败都不删除日志，也不清空未知文件。
 */
esp_err_t playlist_recover_rename();

/** @brief 恢复出厂所需的 playlist.json 原样备份、重置计划与运行时快照。 */
struct PlaylistFactoryResetPlan {
    uint8_t *original;
    size_t original_length;
    bool had_file;
    bool original_exact;
    char *reset_json;
    size_t reset_length;
    uint64_t deadline;
    int displayed_day;
    bool midnight_refresh;
    char current[BOARD_SD_FRAME_NAME_BYTES];
    char cursor[BOARD_SD_FRAME_NAME_BYTES];
};

/** @brief 备份现有 playlist.json，生成保留未知字段的设置重置 JSON 并快照 RTC。 */
esp_err_t playlist_prepare_factory_reset(PlaylistFactoryResetPlan &plan);
/** @brief 原子写入默认设置、复位内存配置与 RTC；失败时磁盘和内存保持原样。 */
esp_err_t playlist_apply_factory_reset(const PlaylistFactoryResetPlan &plan);
/** @brief 失败回滚：恢复原 playlist.json（或删除新建文件）、内存配置和 RTC 快照。 */
esp_err_t playlist_restore_factory_reset(const PlaylistFactoryResetPlan &plan);
void playlist_free_factory_reset_plan(PlaylistFactoryResetPlan &plan);

/** @brief 以轮播 RTC 截止时间倒推下一个五分钟采样点，单位毫秒。 */
uint32_t playlist_power_wait_ms();
