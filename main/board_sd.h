#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/**
 * @file board_sd.h
 * @brief TF 卡：SDMMC 4-bit 加 FATFS 挂载。
 *
 * 引脚见 board_pins.h：CLK 7、CMD 15、D0–D3 6/5/17/16，卡检测 CD 4（插卡接地，
 * 内部上拉由 board_gpio_init() 打开）。数据线已有 47k 外部上拉，不再开内部上拉。
 *
 * 总线先跑 20 MHz 默认档：4-bit 全速对走线和卡的质量都敏感，确认稳定后再提频。
 *
 * 卡检测脚由 board_sd_hotplug_tick() 运行时消抖处理：确认拔卡后卸载旧句柄，
 * 确认插卡且调用方允许挂载时自动重挂；不会自动格式化。
 */

/** @brief 挂载点。 */
#ifndef BOARD_SD_MOUNT_POINT
#define BOARD_SD_MOUNT_POINT "/sdcard"
#endif

/** @brief SD 帧列表的单页上限和文件名缓冲上限。 */
inline constexpr int BOARD_SD_MAX_FRAMES = 32;
inline constexpr size_t BOARD_SD_FRAME_NAME_BYTES = 96;
inline constexpr size_t BOARD_SD_FRAME_PATH_BYTES =
    sizeof(BOARD_SD_MOUNT_POINT) + 16 + BOARD_SD_FRAME_NAME_BYTES;
using board_sd_frame_names = char[BOARD_SD_MAX_FRAMES][BOARD_SD_FRAME_NAME_BYTES];

/** @brief SD 卡 CID 稳定身份，用于绑定跨重启的恢复事务。 */
struct board_sd_card_id {
    uint32_t mfg_id;
    uint32_t oem_id;
    char name[8];
    uint32_t revision;
    uint32_t serial;
    uint32_t date;
};

/** @brief 单页帧元数据，给 App 区分同名文件的缓存版本。 */
struct board_sd_frame_revision {
    size_t bytes;
    int64_t modified;
};

/** @brief 由 HTTP 任务持有的一页目录快照，卡标识与文件元数据在同一次查询中取出。 */
struct board_sd_frame_page {
    board_sd_frame_names names;
    board_sd_frame_revision revisions[BOARD_SD_MAX_FRAMES];
    uint32_t card_manufacturer;
    uint32_t card_serial;
    int count;
    bool more;
};

/** @brief 卡座里是否插着卡（读 CD 引脚，插卡为低）。 */
bool board_sd_present();

/** @brief 文件系统是否已经挂上。 */
bool board_sd_mounted();

/** @brief 已挂载卡的 CID 序列号，未挂载返回 0。 */
uint32_t board_sd_serial();

/** @brief 同锁读取单张已保存照片的卡号与图库版本字段。 */
bool board_sd_frame_metadata(const char *name, board_sd_card_id &card, board_sd_frame_revision &revision);

/** @brief 读取当前挂载卡的完整 CID 身份；未挂载返回 ESP_ERR_INVALID_STATE。 */
esp_err_t board_sd_card_identity(board_sd_card_id &identity);

/** @brief 当前挂载卡是否与给定 CID 身份完全一致。 */
bool board_sd_card_matches(const board_sd_card_id &identity);

/** @brief 读取已挂载文件系统的已用与总字节数；未挂载返回 ESP_ERR_INVALID_STATE。 */
esp_err_t board_sd_storage(uint64_t &used, uint64_t &total);

/**
 * @brief 挂载 FATFS 并打印卡信息。
 *
 * @return ESP_OK 成功；ESP_ERR_NOT_FOUND 没插卡；其余为 SDMMC 或 FATFS 的错误。
 *
 * @note 重复调用返回 ESP_OK。
 * @note 绝不自动格式化：format_if_mount_failed 固定为 false，卡上文件系统坏了就报错，
 *       不能替用户清空一张装了照片的卡；固件不提供格式化入口。
 */
esp_err_t board_sd_mount();

/**
 * @brief 卸载文件系统并让卡回到空闲态。
 *
 * @return ESP_OK 成功；ESP_ERR_INVALID_STATE 当前没有挂载；其余为底层错误。
 *
 * @note 进入深度睡眠前调用：让 FAT 元数据落盘、卡退出传输态，睡眠期间不会留下
 *       半挂载的文件系统。调用之后 board_sd_mounted() 变为 false。
 */
esp_err_t board_sd_unmount();

/** @brief 运行时卡检测状态变化。 */
enum class board_sd_hotplug_event : uint8_t {
    none,          ///< 无稳定状态变化
    removed,       ///< 已确认拔卡并卸载，card 为被移除卡的 CID
    mounted,       ///< 已重新挂载，card 为新挂载卡的 CID
    mount_failed,  ///< 已确认插卡但本次挂载失败，等待退避重试
};

/** @brief 一次卡检测轮询结果。 */
struct board_sd_hotplug_result {
    board_sd_hotplug_event event;
    board_sd_card_id card;
    esp_err_t error;
};

/**
 * @brief 以当前卡座电平初始化运行时热插拔状态机。
 * @note 应在启动挂载尝试之后调用；运行期间由单一任务周期调用 tick。
 */
void board_sd_hotplug_init(uint32_t now_ms);

/** @brief 返回下次消抖、重挂或保底检查前可等待的毫秒数，卡槽中断可提前结束等待。 */
uint32_t board_sd_hotplug_wait_ms(uint32_t now_ms);

/**
 * @brief 消抖并处理一次卡拔插；调用方持存储事务锁时才卸载或重挂，不格式化。
 * @param now_ms       调用方单调毫秒计数，允许 32 位回绕。
 * @param allow_storage 调用方已取得存储事务锁并确认存储空闲、未准备深睡时为 true。
 *                      false 时只更新消抖状态，拔卡卸载会保留到后续允许的 tick，
 *                      避免与刷屏、上传或恢复出厂交错。
 */
board_sd_hotplug_result board_sd_hotplug_tick(uint32_t now_ms, bool allow_storage);

/**
 * @brief 打印目录内容，用于上板确认挂载结果。
 *
 * @param path        目录，通常是 BOARD_SD_MOUNT_POINT。
 * @param max_entries 最多打印多少条。
 * @return 实际条目数；目录打不开返回 -1。
 *
 * @note 只读，不修改卡上任何内容。
 */
int board_sd_list(const char *path, int max_entries);

/**
 * @brief image/、LumenFolio/ 与旧根目录里 .bin 帧文件的个数（按文件名排序，不区分大小写）。
 *
 * @return 个数；未挂载或卡上没有帧文件返回 0。
 *
 * @note 每次调用都重新扫目录，卡上增删文件后不需要额外通知。
 * @note 只统计这两个业务目录和迁移前根目录中的文件，不递归其他子目录。
 */
int board_sd_frame_count(void);

/**
 * @brief 取排序后第 index 个帧文件的完整路径。
 *
 * @param[in]  index 从 0 开始，序号来自 board_sd_frame_count() 的同一套排序。
 * @param[out] path  输出完整路径，形如 `/sdcard/image/frame1.bin` 或
 *                   `/sdcard/LumenFolio/LF-memo.bin`。
 * @param[in]  size  缓冲长度，至少 64 字节。
 * @return ESP_OK 找到；ESP_ERR_NOT_FOUND 序号越界；ESP_ERR_INVALID_STATE 未挂载。
 *
 * @note 文件名超过 95 字节的会被跳过（FATFS 最长 255，但这里按 96 截）。
 */
esp_err_t board_sd_frame_at(int index, char *path, size_t size);

/**
 * @brief 把帧文件名解析为当前实际路径。
 * @note 新布局优先返回 image/ 或 LumenFolio/ 下的路径；迁移前的根目录文件仍可解析。
 *       文件不存在时返回 ESP_ERR_NOT_FOUND，调用方不要自行拼接目录。
 */
esp_err_t board_sd_resolve_frame_path(const char *name, char *path, size_t size);

/** @brief 查找指定文件在翻页顺序中的序号，未找到返回 -1。 */
int board_sd_frame_index(const char *name);

/**
 * @brief 查询 image/、LumenFolio/ 与旧根目录帧文件名，按翻页顺序跳过坏帧头或截断的文件。
 * @return ESP_OK 查询成功；ESP_ERR_INVALID_STATE 未挂载；ESP_FAIL 目录读取失败。
 * @note 只检查帧头和声明长度，压缩流由预览端解码时验证。
 */
esp_err_t board_sd_browse_frames(board_sd_frame_names &names, int &count);

/**
 * @brief 按文件名顺序查询一页合法帧，跳过坏帧头或截断文件。
 * @param after 排他游标，空字符串表示从头查询。
 * @param limit 返回条数上限，为 1 至 BOARD_SD_MAX_FRAMES。
 * @param[out] page 查询结果，more 为真时用最后一个文件名作为下一页游标。
 * @return ESP_OK 成功；ESP_ERR_INVALID_STATE 未挂载；ESP_ERR_INVALID_ARG 游标或条数非法。
 */
esp_err_t board_sd_browse_page(const char *after, int limit, board_sd_frame_page &page);

/**
 * @brief 打开用于 HTTP 预览的单个帧，返回应发送的编码长度。
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG 文件名非法；ESP_ERR_NOT_FOUND 帧不可读取。
 * @note 浏览接口由 HTTP 任务独占，未读完或断开连接也要调用 close。
 *       若设备开始卸载，卸载方会关闭该文件，此后 read 返回错误。
 */
esp_err_t board_sd_browse_open(const char *name, size_t &size);

/**
 * @brief 在 SD 锁内校验普通照片并删除原文件，不触发刷屏。
 * @return ESP_OK 成功；ESP_ERR_INVALID_ARG 名称非法；ESP_ERR_INVALID_STATE 未挂载；
 *         ESP_ERR_NOT_FOUND 文件不存在；ESP_ERR_INVALID_RESPONSE 帧头非法；ESP_FAIL 存储错误。
 */
esp_err_t board_sd_delete_frame(const char *name);

/**
 * @brief 删除 image/ 中已登记的用户组件文件；系统模板、天气和普通照片仍受保护。
 * @note 调用方须先同步清理 playlist.json 与显示恢复引用。
 */
esp_err_t board_sd_delete_widget_frame(const char *name);

/** @brief 一次普通照片重命名所需的两阶段事务信息。 */
struct board_sd_rename_info {
    bool changed;
    bool case_only;
    char old_name[BOARD_SD_FRAME_NAME_BYTES];
    char new_name[BOARD_SD_FRAME_NAME_BYTES];
    char temp_name[64];
};

/** @brief 掉电日志期望恢复到的方向。 */
enum class board_sd_rename_mode : uint8_t {
    commit,
    rollback,
};

/** @brief 从 SD 掉电日志恢复出的重命名事务。 */
struct board_sd_rename_recovery {
    board_sd_rename_mode mode;
    char old_name[BOARD_SD_FRAME_NAME_BYTES];
    char new_name[BOARD_SD_FRAME_NAME_BYTES];
};

/**
 * @brief 校验普通照片并落盘重命名意图，不移动文件。
 * @note 目标按 FAT 规则不区分 ASCII 大小写查重；组件、未知附加区和无效帧均拒绝。
 *       同名完全一致时 changed=false 且不创建日志；调用方应及时提交或清理日志。
 */
esp_err_t board_sd_rename_prepare(const char *old_name, const char *new_name,
                                  board_sd_rename_info &info);

/** @brief 执行 prepare 计划好的文件移动；仅大小写变化时经已登记的临时名两步完成。 */
esp_err_t board_sd_rename_apply(const board_sd_rename_info &info);

/** @brief 在开始回滚文件或引用前，将日志原子切换为 rollback 意图。 */
esp_err_t board_sd_rename_mark_rollback();

/**
 * @brief 读取最新有效日志并把文件恢复到日志指定的名字。
 * @note 只处理当前 CID 匹配且内容仍为普通照片的条目，绝不覆盖未知文件；成功后保留日志，
 *       待 playlist/NVS 引用也同步后再调用 board_sd_rename_finish()。
 */
esp_err_t board_sd_rename_recover_files(board_sd_rename_recovery &recovery);

/** @brief 提交或回滚完成后删除重命名日志槽。 */
esp_err_t board_sd_rename_finish();

/** @brief 是否存在尚未清理的重命名日志槽。 */
bool board_sd_rename_journal_pending();

/**
 * @brief 保存已完整校验的编码帧，临时文件写完并关闭后才改名为目标帧。
 * @note 普通照片写入 image/，天气与 LF-* 组件写入 LumenFolio/；迁移前根目录同名文件仍优先原位替换。
 * @return ESP_ERR_INVALID_ARG 文件名非法，ESP_ERR_INVALID_STATE 卡未挂载，
 *         ESP_ERR_NOT_ALLOWED 已有同名条目，ESP_ERR_NO_MEM 卡空间不足，ESP_FAIL 其他 I/O 错误。
 */
esp_err_t board_sd_save_frame(const char *name, const uint8_t *data, size_t size, bool widget = false);

/** @brief 从当前浏览文件顺序读取一块。调用方按 open 返回的总长分块读取。 */
esp_err_t board_sd_browse_read(uint8_t *data, size_t size);

/** @brief 释放浏览文件，已由卸载方关闭时可安全调用。 */
void board_sd_browse_close();

/**
 * @brief 独立打开帧并解码到调用方工作区，避免与浏览文件共享读位置。
 * @note 两块工作区均至少为 EPD_FRAME_PIXEL_BYTES 字节；读取期间持有 SD 锁。
 */
esp_err_t board_sd_decode_frame(const char *name, uint8_t *pixels, uint8_t *compressed);

/**
 * @brief 读取 EPD1 原始帧或 EPD2 压缩帧，完整验证后画进 back buffer。
 *
 * @param path board_sd_frame_at() 给出的完整路径。
 * @return ESP_OK 成功；ESP_ERR_INVALID_SIZE 尺寸不是 1200x1600 或文件不足一帧；
 *         ESP_ERR_NOT_FOUND 文件不存在或魔数不对；其余为读取、解压、校验或缓冲错误。
 *
 * @note 只画不刷：调用方拿到 ESP_OK 后再 epd_fb_present()。
 * @note 需要 epd_fb_init() 已完成，且中途不要有别的任务碰帧缓冲。
 * @note 借用另一块帧缓冲暂存行优先数据，画完它的内容就不再是上一次上屏的画面。
 */
esp_err_t board_sd_load_frame(const char *path);

/** @brief 在系统子目录暂写并替换，旧副本用于恢复中途掉电的更新。文件名仅由固件指定。 */
esp_err_t board_sd_save_system(const char *name, const void *bytes, size_t size);
/** @brief 读取不超过 limit 的完整系统文件，成功时返回实际长度。 */
size_t board_sd_read_system(const char *name, void *bytes, size_t limit);

/** @brief 读取已提交配置引用的城市点阵，调用者提供 kWeatherCityBitmapBytes 字节。 */
bool board_sd_read_city(uint32_t crc, uint8_t *bytes);
/** @brief 在配置锁内写入并回读非活动槽，调用者随后提交对应的播放配置。 */
esp_err_t board_sd_stage_city(uint32_t active_crc, const uint8_t *bytes);
/**
 * @brief 快照系统文件原始字节，并区分不存在、空文件和超出 limit。
 * @return ESP_OK 成功；ESP_ERR_INVALID_STATE 未挂载；ESP_ERR_INVALID_SIZE 文件超限；
 *         ESP_FAIL 读取或文件类型异常。
 */
esp_err_t board_sd_snapshot_system(const char *name, uint8_t *bytes, size_t limit,
                                   size_t &length, bool &exists);
/** @brief 删除固件自带的系统设置文件及其原子写入残留；文件本就不存在时返回 ESP_OK。 */
esp_err_t board_sd_remove_system(const char *name);

/** @brief 原子写入 LumenFolio/weather.bin，供轮播、手动翻页与图库统一访问。 */
esp_err_t board_sd_save_weather(const void *bytes, size_t size);
/** @brief 读取帧文件至多 limit 字节，成功返回实际长度，失败返回 0。 */
size_t board_sd_read_root(const char *name, void *bytes, size_t limit);

/**
 * @brief 扫描 image/、LumenFolio/ 与旧根目录 .bin 帧并按默认字典序返回，供轮播自定义排序与浏览复用。
 * @param[out] names           输出文件名数组（至少 max_count 项）。
 * @param[out] revisions       可选的文件版本数组（可传 nullptr）。
 * @param[in]  max_count       数组容量。
 * @param[out] mfg             可选的卡制造商 ID。
 * @param[out] serial          可选的卡序列号。
 * @param[in]  validate_header 为 true 时跳过坏帧头或截断的文件。
 * @return 扫描到的数量；未挂载或读目录失败返回 -1。
 */
int board_sd_scan_frames(char (*names)[BOARD_SD_FRAME_NAME_BYTES], board_sd_frame_revision *revisions,
                         int max_count, uint32_t *mfg, uint32_t *serial, bool validate_header);

/** @brief 读出组件单文件尾部，调用者提供 kWidgetLimit + 1 字节，失败返回零。 */
size_t board_sd_widget(const char *name, uint8_t *data);
/** @brief 判断帧文件是否按内容或保留名称属于天气/LFW 组件。 */
bool board_sd_is_component_frame(const char *name);

/** @brief weather.bin 的只读运行状态。 */
enum class board_sd_weather_state : uint8_t {
    unavailable,
    absent,
    valid,
    blank,
    invalid,
};
/** @brief 只读识别缺失、合法非空、规范空白或损坏的 weather.bin。 */
esp_err_t board_sd_weather_status(board_sd_weather_state &state);
/** @brief 清除 weather.cache 与其 .tmp/.bak、根目录天气临时/备份文件。 */
esp_err_t board_sd_remove_weather_cache();

inline constexpr size_t kBoardSdThumbHeaderBytes = 260;
inline constexpr size_t kBoardSdThumbFooterBytes = 8;
inline constexpr size_t kBoardSdThumbMaxBytes = 480u * 1024u;

/** @brief 静态画面支持在 .bin 尾部内嵌 LTH2 缩略图；动态组件和天气仍走实时绘制。 */
bool board_sd_can_embed_thumb(const char *name);

/** @brief 校验 .bin 主帧之后的尾部块是否为合法 LTH2 + LTHF 结构。 */
bool board_sd_valid_thumb_trailer(const uint8_t *trailer, size_t trailer_bytes, size_t *out_lth_bytes = nullptr);

/** @brief 从 .bin 尾部读取已内嵌的 LTH2 缩略图，不存在或不匹配返回 ESP_ERR_NOT_FOUND。 */
esp_err_t board_sd_read_thumb(const char *name, uint8_t *out, size_t max_bytes, size_t *out_bytes);

/** @brief 将生成好的 LTH2 缩略图安全追加写入静态画面 .bin 尾部，断电不破坏主帧。 */
esp_err_t board_sd_append_thumb(const char *name, const uint8_t *lth2, size_t lth2_bytes);

/** @brief 恢复出厂设置扫描、暂存与删除计数，用于接口报告和日志。 */
struct board_sd_reset_counts {
    size_t photos;
    size_t components;
    size_t templates;
    size_t uncertain;
    size_t deleted;
};

/**
 * @brief 只读预检 image/、LumenFolio/ 与旧根目录，确认哪些条目是普通照片、组件或无法识别的文件。
 * @note 只把帧长完整且无附加区或仅含合法内嵌缩略图的普通文件归为照片；组件、未知附加区、
 *       损坏帧和非帧文件均保留。不修改卡内容；若恢复出厂暂存目录已有内容或重命名日志
 *       尚未恢复则拒绝。同时返回当前卡的完整 CID 身份，供持久标记绑定原卡。
 */
esp_err_t board_sd_reset_preflight(board_sd_reset_counts &counts, board_sd_card_id &card);

/**
 * @brief 将预检确认的普通照片原子移入 LumenFolio 内部暂存目录。
 * @note 整个过程持有 SD 锁并核对 card 与当前挂载卡一致；任一步失败会尽量移回原名并返回错误。
 *       成功后 image/ 与旧根目录不再出现普通照片，重启后由 board_sd_reset_finish_photos() 删除暂存文件。
 */
esp_err_t board_sd_reset_stage_photos(const board_sd_card_id &card, board_sd_reset_counts &counts);

/** @brief 在 card 仍匹配时回滚尚未提交的普通照片暂存移动；无法确认的文件保持原样。 */
esp_err_t board_sd_reset_rollback_photos(const board_sd_card_id &card);

/**
 * @brief 暂存组件与天气缓存原稿，并按组件类型各生成一个规范空白模板。
 * @note 原稿保留在内部组件事务目录直到重启收尾或普通失败回滚完成；天气、日历、备忘、
 *       倒数日分别收敛为 weather.bin、LF-calendar.bin、LF-memo.bin、LF-countdown.bin。
 *       未知、损坏或无法重建的文件不移动。
 */
esp_err_t board_sd_reset_stage_components(const board_sd_card_id &card, board_sd_reset_counts &counts);
/** @brief 普通失败时精确恢复已暂存的组件与缓存原稿。 */
esp_err_t board_sd_reset_rollback_components(const board_sd_card_id &card);
/** @brief 重启后完成组件单模板收敛、清理原稿与天气缓存；可重复执行。 */
esp_err_t board_sd_reset_finish_components(const board_sd_card_id &card);

/**
 * @brief 重启后完成恢复出厂：删除 image/、旧根目录和暂存区的普通照片，保留单模板与未知文件。
 * @note 仅删除 card 匹配且可确认的普通照片；暂存区未知文件会尽量移回根目录并报告。可重复执行。
 */
esp_err_t board_sd_reset_finish_photos(const board_sd_card_id &card, board_sd_reset_counts &counts);

#ifdef LUMEN_STORAGE_HOST_TEST
/** @brief 主机故障注入构建注入当前挂载卡身份；固件构建不提供。 */
void board_sd_test_set_card_identity(const board_sd_card_id &identity);
/** @brief 主机故障注入构建模拟未挂载状态；固件构建不提供。 */
void board_sd_test_clear_card();
#endif
