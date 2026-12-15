#include "board_sd.h"
#include "widget.h"
#include "esp_heap_caps.h"
#include <algorithm>
#include <memory>

#include <atomic>
#include <cctype>
#include <dirent.h>
#include <errno.h>
#include <mutex>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "board_pins.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "epd_fb.h"
#include "epd_frame.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "storage_reset_policy.h"
#include "storage_name.h"

namespace {

constexpr const char *kTag = "sd";

constexpr int kMountMaxFiles = 5;
constexpr size_t kAllocationUnit = 16 * 1024;
// 4-bit 全速对走线敏感，先用 SDMMC_FREQ_DEFAULT（20 MHz），确认稳定后再提到 40 MHz。
constexpr int kMaxFreqKhz = SDMMC_FREQ_DEFAULT;
constexpr char kSystemFolder[] = BOARD_SD_MOUNT_POINT "/LumenFolio";
constexpr char kResetStaging[] = BOARD_SD_MOUNT_POINT "/LumenFolio/factory-reset-photos";
constexpr size_t kResetLogNames = 8;

std::atomic<sdmmc_card_t *> s_card = nullptr;
// 只在访问卡时持锁，避免深睡卸载与读卡交错，网络发送在锁外进行。
std::mutex s_sd_mutex;
FILE *s_browse_file = nullptr;

/** @brief 为共享解码器提供精确读取；FATFS 短读或定位失败都视为帧读取错误。 */
static esp_err_t read_frame_file(void *context, size_t offset, uint8_t *data, size_t size)
{
    FILE *file = static_cast<FILE *>(context);
    if (fseek(file, static_cast<long>(offset), SEEK_SET) != 0 ||
        fread(data, 1, size, file) != size) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

}  // namespace

bool board_sd_present()
{
    return gpio_get_level(lumenfolio::board::kSdCardDetect) == 0;
}

bool board_sd_mounted()
{
    return s_card != nullptr;
}

uint32_t board_sd_serial()
{
    std::lock_guard lock(s_sd_mutex);
    const auto *card = s_card.load();
    return card ? card->cid.serial : 0;
}

esp_err_t board_sd_storage(uint64_t &used, uint64_t &total)
{
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    uint64_t free_bytes;
    const esp_err_t err = esp_vfs_fat_info(BOARD_SD_MOUNT_POINT, &total, &free_bytes);
    if (err == ESP_OK) {
        used = total - free_bytes;
    }
    return err;
}

esp_err_t board_sd_unmount()
{
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_browse_file != nullptr) {
        fclose(s_browse_file);
        s_browse_file = nullptr;
    }
    const esp_err_t err = esp_vfs_fat_sdcard_unmount(BOARD_SD_MOUNT_POINT, s_card);
    s_card = nullptr;
    return err;
}

esp_err_t board_sd_mount()
{
    std::lock_guard lock(s_sd_mutex);
    if (s_card != nullptr) {
        return ESP_OK;
    }
    if (!board_sd_present()) {
        ESP_LOGW(kTag, "卡座里没有卡");
        return ESP_ERR_NOT_FOUND;
    }

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = kMaxFreqKhz;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk   = lumenfolio::board::kSdClk;
    slot.cmd   = lumenfolio::board::kSdCmd;
    slot.d0    = lumenfolio::board::kSdD0;
    slot.d1    = lumenfolio::board::kSdD1;
    slot.d2    = lumenfolio::board::kSdD2;
    slot.d3    = lumenfolio::board::kSdD3;
    slot.cd    = SDMMC_SLOT_NO_CD;  // 卡检测由 board_sd_present() 自己读，不交给驱动
    slot.wp    = SDMMC_SLOT_NO_WP;
    slot.flags = 0;                 // 板上已有 47k 外部上拉

    esp_vfs_fat_mount_config_t mount = {};
    // 挂载失败必须原样报错；固件没有任何格式化或自动重建文件系统的路径。
    mount.format_if_mount_failed = false;
    mount.max_files              = kMountMaxFiles;
    mount.allocation_unit_size   = kAllocationUnit;

    sdmmc_card_t *card = nullptr;
    const esp_err_t err = esp_vfs_fat_sdmmc_mount(BOARD_SD_MOUNT_POINT, &host, &slot, &mount, &card);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "挂载失败：%s", esp_err_to_name(err));
        return err;
    }

    // FAT 覆盖需两次改名。掉电时优先保留已提交的文件，否则恢复最近一份有效组件。
    DIR *root = opendir(BOARD_SD_MOUNT_POINT);
    if (root) {
        while (auto *entry = readdir(root)) {
            const char *name = entry->d_name;
            const size_t length = strlen(name);
            if (length < 12 || length >= BOARD_SD_FRAME_NAME_BYTES || strncmp(name, "LF-", 3) ||
                strcmp(name + length - 8, ".bin.bak")) continue;
            char backup[128], path[128];
            snprintf(backup, sizeof(backup), BOARD_SD_MOUNT_POINT "/%.*s", int(length), name);
            snprintf(path, sizeof(path), BOARD_SD_MOUNT_POINT "/%.*s", int(length - 4), name);
            FILE *old = fopen(backup, "rb");
            if (!old) continue;
            auto *data = static_cast<uint8_t *>(heap_caps_malloc(kWidgetLimit + 1, MALLOC_CAP_SPIRAM));
            const bool valid = data && widget_read(old, strrchr(path, '/') + 1, data);
            fclose(old);
            free(data);
            if (!valid) continue;
            struct stat st = {};
            if (stat(path, &st) != 0 && errno == ENOENT) rename(backup, path);
            else if (S_ISREG(st.st_mode)) unlink(backup);
        }
        closedir(root);
    }
    s_card = card;
    sdmmc_card_print_info(stdout, card);
    ESP_LOGI(kTag, "已挂载到 %s", BOARD_SD_MOUNT_POINT);
    return ESP_OK;
}

int board_sd_list(const char *path, int max_entries)
{
    std::lock_guard lock(s_sd_mutex);
    DIR *dir = opendir(path);
    if (dir == nullptr) {
        ESP_LOGE(kTag, "%s 打不开", path);
        return -1;
    }

    int count = 0;
    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr && count < max_entries) {
        const bool is_dir = entry->d_type == DT_DIR;
        long size = 0;
        if (!is_dir && entry->d_type == DT_REG) {
            char full[300];
            struct stat info = {};
            snprintf(full, sizeof(full), "%s/%s", path, entry->d_name);
            if (stat(full, &info) == 0) {
                size = static_cast<long>(info.st_size);
            }
        }
        ESP_LOGI(kTag, "  %s %-40s %ld", is_dir ? "DIR " : "FILE", entry->d_name, size);
        ++count;
    }
    closedir(dir);
    return count;
}

namespace {

board_sd_frame_names s_display_frames;

bool is_frame_name(const char *name)
{
    return lumenfolio::storage::valid_frame_name(name);
}

bool frame_entry(const struct dirent *entry)
{
    return entry->d_type == DT_REG && is_frame_name(entry->d_name);
}

/** @brief name 为空指针时统计全目录，否则返回该名称在翻页顺序中的序号。 */
int count_or_find_frame(const char *name)
{
    DIR *dir = opendir(BOARD_SD_MOUNT_POINT);
    if (dir == nullptr) {
        return -1;
    }
    int count = 0;
    bool found = name == nullptr;
    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        if (frame_entry(entry)) {
            const int order = name == nullptr ? -1 : strcasecmp(entry->d_name, name);
            if (order < 0) ++count;
            if (order == 0) found = true;
        }
    }
    closedir(dir);
    return found ? count : -1;
}

bool name_before(const char *a, const char *b, bool reverse)
{
    return reverse ? strcasecmp(a, b) > 0 : strcasecmp(a, b) < 0;
}

/** @brief 全目录扫描只保留游标之后最近的一批文件名，调用者持有 SD 锁。 */
int collect_after(const char *after, int limit, bool reverse = false)
{
    DIR *dir = opendir(BOARD_SD_MOUNT_POINT);
    if (dir == nullptr) {
        return -1;
    }
    int count = 0;
    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        const char *name = entry->d_name;
        if (!frame_entry(entry) || (*after && !name_before(after, name, reverse))) {
            continue;
        }
        if (count == limit && !name_before(name, s_display_frames[count - 1], reverse)) {
            continue;
        }
        int at = count < limit ? count++ : count - 1;
        while (at > 0 && name_before(name, s_display_frames[at - 1], reverse)) {
            strcpy(s_display_frames[at], s_display_frames[at - 1]);
            --at;
        }
        strcpy(s_display_frames[at], name);
    }
    closedir(dir);
    return count;
}

/**
 * @brief 扫根目录，把 .bin 文件名按字典序插入排序，返回个数。
 *
 * 插入排序而不是收完再排：目录项本来就不多，一遍下来直接有序。
 */
int collect_frames(board_sd_frame_names &names)
{
    DIR *dir = opendir(BOARD_SD_MOUNT_POINT);
    if (dir == nullptr) {
        return -1;
    }

    int count = 0;
    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        const char *name = entry->d_name;
        if (!is_frame_name(name)) {
            continue;
        }
        if (count == BOARD_SD_MAX_FRAMES) {
            ESP_LOGW(kTag, "帧文件超过 %d 个，后面的忽略", BOARD_SD_MAX_FRAMES);
            break;
        }
        int at = count;
        while (at > 0 && strcasecmp(names[at - 1], name) > 0) {
            memcpy(names[at], names[at - 1], BOARD_SD_FRAME_NAME_BYTES);
            --at;
        }
        strcpy(names[at], name);
        ++count;
    }
    closedir(dir);
    return count;
}

/**
 * @brief 打开合法帧并定位到帧头，额外的文件尾字节不计入编码长度。
 * @note 调用者持有 SD 锁并负责关闭。只检查帧头，不解码像素。
 */
esp_err_t open_browse_path(const char *path, FILE *&file, size_t &size, board_sd_frame_revision *revision = nullptr)
{
    struct stat stat_info = {};
    if (stat(path, &stat_info) != 0) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    if (!S_ISREG(stat_info.st_mode)) {
        return ESP_ERR_NOT_FOUND;
    }
    if (stat_info.st_size < EPD_FRAME_ZLIB_HEADER_BYTES) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    FILE *opened = fopen(path, "rb");
    if (opened == nullptr) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    uint8_t header[EPD_FRAME_ZLIB_HEADER_BYTES];
    epd_frame_info_t info = {};
    esp_err_t err = ESP_OK;
    if (fread(header, 1, sizeof(header), opened) != sizeof(header)) {
        err = ferror(opened) ? ESP_FAIL : ESP_ERR_INVALID_RESPONSE;
    } else if (epd_frame_parse_header(header, sizeof(header), &info) != ESP_OK ||
               info.frame_bytes > static_cast<size_t>(stat_info.st_size)) {
        err = ESP_ERR_INVALID_RESPONSE;
    } else if (fseek(opened, 0, SEEK_SET) != 0) {
        err = ESP_FAIL;
    }
    if (err != ESP_OK) {
        fclose(opened);
        return err;
    }
    file = opened;
    size = info.frame_bytes;
    if (revision != nullptr) {
        revision->bytes = static_cast<size_t>(stat_info.st_size);
        revision->modified = stat_info.st_mtime;
    }
    return ESP_OK;
}

FILE *open_browse_frame(const char *name, size_t &size, board_sd_frame_revision *revision = nullptr)
{
    char path[sizeof(BOARD_SD_MOUNT_POINT) + BOARD_SD_FRAME_NAME_BYTES];
    snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT_POINT, name);
    FILE *file = nullptr;
    return open_browse_path(path, file, size, revision) == ESP_OK ? file : nullptr;
}

struct ResetEntryScan {
    lumenfolio::storage::ResetEntryKind kind = lumenfolio::storage::ResetEntryKind::unrelated;
    bool frame_valid = false;
    lumenfolio::storage::ResetTailKind tail_kind = lumenfolio::storage::ResetTailKind::none;
};

bool has_bin_suffix(const char *name)
{
    if (name == nullptr) return false;
    const size_t length = strlen(name);
    return length >= 4 && lumenfolio::storage::same_name(name + length - 4, ".bin");
}

/** @brief 只读判定根目录条目；无法确认的 `.bin` 一律归为 uncertain。 */
esp_err_t classify_reset_path(const char *path, const char *name, ResetEntryScan &scan)
{
    scan = {};
    if (!has_bin_suffix(name)) {
        scan.kind = lumenfolio::storage::ResetEntryKind::unrelated;
        return ESP_OK;
    }
    struct stat info = {};
    if (stat(path, &info) != 0) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    const bool regular = S_ISREG(info.st_mode);
    if (!regular || !lumenfolio::storage::valid_frame_name(name)) {
        scan.kind = lumenfolio::storage::classify_reset_entry(
            name, regular, false, lumenfolio::storage::ResetTailKind::none);
        return ESP_OK;
    }

    size_t frame_bytes = 0;
    FILE *file = nullptr;
    esp_err_t err = open_browse_path(path, file, frame_bytes);
    if (err != ESP_OK) {
        if (err == ESP_ERR_NOT_FOUND) return err;
        scan.kind = lumenfolio::storage::classify_reset_entry(
            name, true, false, lumenfolio::storage::ResetTailKind::none);
        return ESP_OK;
    }
    scan.frame_valid = true;

    const size_t total_bytes = static_cast<size_t>(info.st_size);
    if (total_bytes > frame_bytes) {
        const size_t extra_bytes = total_bytes - frame_bytes;
        constexpr size_t kMaxThumbBytes = kBoardSdThumbMaxBytes + kBoardSdThumbFooterBytes;
        constexpr size_t kMaxTailBytes = std::max(kMaxThumbBytes, kWidgetLimit + 1);
        scan.tail_kind = lumenfolio::storage::ResetTailKind::unknown;
        if (extra_bytes <= kMaxTailBytes) {
            auto *tail = static_cast<uint8_t *>(
                heap_caps_malloc(extra_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (tail == nullptr) {
                fclose(file);
                return ESP_ERR_NO_MEM;
            }
            if (fseek(file, static_cast<long>(frame_bytes), SEEK_SET) != 0 ||
                fread(tail, 1, extra_bytes, file) != extra_bytes || ferror(file)) {
                clearerr(file);
                heap_caps_free(tail);
                fclose(file);
                return ESP_FAIL;
            }
            if (board_sd_valid_thumb_trailer(tail, extra_bytes)) {
                scan.tail_kind = lumenfolio::storage::ResetTailKind::thumbnail;
            } else if (lumenfolio::storage::widget_payload_valid(tail, extra_bytes)) {
                scan.tail_kind = lumenfolio::storage::ResetTailKind::component;
            }
            heap_caps_free(tail);
        }
    }
    fclose(file);
    scan.kind = lumenfolio::storage::classify_reset_entry(
        name, true, scan.frame_valid, scan.tail_kind);
    return ESP_OK;
}

esp_err_t ensure_system_folder()
{
    struct stat info = {};
    if (stat(kSystemFolder, &info) == 0) {
        return S_ISDIR(info.st_mode) ? ESP_OK : ESP_ERR_NOT_ALLOWED;
    }
    if (errno != ENOENT) return ESP_FAIL;
    if (mkdir(kSystemFolder, 0755) == 0 || errno == EEXIST) return ESP_OK;
    return ESP_FAIL;
}

/** @brief 统计暂存目录条目；不存在时 entries=0。 */
esp_err_t reset_staging_entries(size_t &entries, bool &exists)
{
    entries = 0;
    exists = false;
    struct stat info = {};
    if (stat(kResetStaging, &info) != 0) {
        return errno == ENOENT ? ESP_OK : ESP_FAIL;
    }
    if (!S_ISDIR(info.st_mode)) return ESP_ERR_NOT_ALLOWED;
    exists = true;
    DIR *dir = opendir(kResetStaging);
    if (dir == nullptr) return ESP_FAIL;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(dir);
        if (entry == nullptr) {
            const bool failed = errno != 0;
            closedir(dir);
            return failed ? ESP_FAIL : ESP_OK;
        }
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) ++entries;
    }
}

esp_err_t prepare_reset_staging_locked(bool create, bool require_empty)
{
    bool exists = false;
    size_t entries = 0;
    esp_err_t err = reset_staging_entries(entries, exists);
    if (err != ESP_OK) return err;
    if (require_empty && entries != 0) return ESP_ERR_NOT_ALLOWED;
    if (exists || !create) return ESP_OK;
    err = ensure_system_folder();
    if (err != ESP_OK) return err;
    if (mkdir(kResetStaging, 0755) == 0) return ESP_OK;
    return errno == EEXIST ? ESP_OK : ESP_FAIL;
}

struct ResetRootList {
    char (*photos)[BOARD_SD_FRAME_NAME_BYTES] = nullptr;
    size_t photo_count = 0;
    size_t component_count = 0;
    size_t uncertain_count = 0;
};

void free_reset_root_list(ResetRootList &list)
{
    heap_caps_free(list.photos);
    list = {};
}

/**
 * @brief 只读扫描根目录并分类；需要删除或移动时先收集名称，关闭目录后再改目录项。
 * @note 调用者持有 s_sd_mutex。目录遍历期间绝不重命名或删除，避免 FATFS 迭代失效。
 */
esp_err_t scan_root_reset_locked(ResetRootList &list, bool collect_photos)
{
    free_reset_root_list(list);
    for (int pass = 0; pass < 2; ++pass) {
        DIR *root = opendir(BOARD_SD_MOUNT_POINT);
        if (root == nullptr) {
            free_reset_root_list(list);
            return ESP_FAIL;
        }
        esp_err_t err = ESP_OK;
        size_t photos = 0, components = 0, uncertain = 0;
        for (;;) {
            errno = 0;
            const struct dirent *entry = readdir(root);
            if (entry == nullptr) {
                if (errno != 0) err = ESP_FAIL;
                break;
            }
            const char *name = entry->d_name;
            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || !has_bin_suffix(name)) continue;
            char path[sizeof(BOARD_SD_MOUNT_POINT) + 256];
            snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT_POINT, name);
            ResetEntryScan scan;
            err = classify_reset_path(path, name, scan);
            if (err == ESP_ERR_NOT_FOUND) {
                err = ESP_OK;
                continue;
            }
            if (err != ESP_OK) break;
            if (scan.kind == lumenfolio::storage::ResetEntryKind::ordinary_photo) {
                if (pass == 1) {
                    if (photos >= list.photo_count) {
                        err = ESP_FAIL;
                        break;
                    }
                    strlcpy(list.photos[photos], name, BOARD_SD_FRAME_NAME_BYTES);
                }
                ++photos;
            } else if (scan.kind == lumenfolio::storage::ResetEntryKind::component) {
                ++components;
            } else if (scan.kind == lumenfolio::storage::ResetEntryKind::uncertain) {
                if (pass == 0 && uncertain < kResetLogNames) {
                    ESP_LOGW(kTag, "恢复出厂保留无法确认的文件：%s", name);
                }
                ++uncertain;
            }
        }
        closedir(root);
        if (err != ESP_OK) {
            free_reset_root_list(list);
            return err;
        }
        if (pass == 0) {
            list.photo_count = photos;
            list.component_count = components;
            list.uncertain_count = uncertain;
            if (!collect_photos || photos == 0) return ESP_OK;
            if (photos > SIZE_MAX / sizeof(list.photos[0])) return ESP_ERR_NO_MEM;
            list.photos = static_cast<char (*)[BOARD_SD_FRAME_NAME_BYTES]>(
                heap_caps_calloc(photos, sizeof(list.photos[0]), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (list.photos == nullptr) return ESP_ERR_NO_MEM;
        } else if (photos != list.photo_count || components != list.component_count ||
                   uncertain != list.uncertain_count) {
            free_reset_root_list(list);
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

esp_err_t rollback_staged_photos_locked()
{
    bool exists = false;
    size_t entries = 0;
    esp_err_t err = reset_staging_entries(entries, exists);
    if (err != ESP_OK || !exists) return err;
    if (entries == 0) {
        return rmdir(kResetStaging) == 0 || errno == ENOENT ? ESP_OK : ESP_FAIL;
    }

    for (;;) {
        char next_name[256] = {};
        DIR *dir = opendir(kResetStaging);
        if (dir == nullptr) return ESP_FAIL;
        for (;;) {
            errno = 0;
            const struct dirent *entry = readdir(dir);
            if (entry == nullptr) {
                if (errno != 0) err = ESP_FAIL;
                break;
            }
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
            if (strlen(entry->d_name) >= sizeof(next_name)) {
                err = ESP_ERR_NOT_ALLOWED;
                break;
            }
            strlcpy(next_name, entry->d_name, sizeof(next_name));
            break;
        }
        closedir(dir);
        if (err != ESP_OK || next_name[0] == '\0') break;
        const char *name = next_name;
        char source[sizeof(kResetStaging) + 256];
        char target[sizeof(BOARD_SD_MOUNT_POINT) + 256];
        snprintf(source, sizeof(source), "%s/%s", kResetStaging, name);
        snprintf(target, sizeof(target), "%s/%s", BOARD_SD_MOUNT_POINT, name);
        ResetEntryScan scan;
        err = classify_reset_path(source, name, scan);
        if (err != ESP_OK) break;
        if (scan.kind != lumenfolio::storage::ResetEntryKind::ordinary_photo) {
            ESP_LOGW(kTag, "暂存区存在无法确认的文件，保留原样：%s", name);
            err = ESP_ERR_NOT_ALLOWED;
            break;
        }
        struct stat target_info = {};
        if (stat(target, &target_info) == 0 || errno != ENOENT) {
            err = ESP_ERR_NOT_ALLOWED;
            break;
        }
        if (rename(source, target) != 0) {
            err = ESP_FAIL;
            break;
        }
    }
    if (err == ESP_OK && rmdir(kResetStaging) != 0 && errno != ENOENT) err = ESP_FAIL;
    return err;
}

}  // namespace

int board_sd_frame_count(void)
{
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) {
        return 0;
    }
    const int count = count_or_find_frame(nullptr);
    return count < 0 ? 0 : count;
}

esp_err_t board_sd_frame_at(int index, char *path, size_t size)
{
    if (path == nullptr || size < 64) {
        return ESP_ERR_INVALID_ARG;
    }
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    const int count = count_or_find_frame(nullptr);
    if (index < 0 || index >= count) {
        return ESP_ERR_NOT_FOUND;
    }
    // 从较近的一端分批找序号，内存占用与目录大小无关。
    const bool reverse = index > count / 2;
    if (reverse) index = count - 1 - index;
    char cursor[BOARD_SD_FRAME_NAME_BYTES] = {};
    for (;;) {
        const int batch = collect_after(cursor, BOARD_SD_MAX_FRAMES, reverse);
        if (batch <= 0) return ESP_ERR_NOT_FOUND;
        if (index < batch) {
            const int written = snprintf(path, size, "%s/%s", BOARD_SD_MOUNT_POINT, s_display_frames[index]);
            return written < 0 || static_cast<size_t>(written) >= size ? ESP_ERR_INVALID_SIZE : ESP_OK;
        }
        index -= batch;
        strcpy(cursor, s_display_frames[batch - 1]);
    }
}

int board_sd_frame_index(const char *name)
{
    std::lock_guard lock(s_sd_mutex);
    return s_card == nullptr ? -1 : count_or_find_frame(name);
}

esp_err_t board_sd_browse_frames(board_sd_frame_names &names, int &count)
{
    std::lock_guard lock(s_sd_mutex);
    count = 0;
    if (s_card == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    const int entries = collect_frames(names);
    if (entries < 0) {
        return ESP_FAIL;
    }
    for (int i = 0; i < entries; ++i) {
        size_t size;
        FILE *file = open_browse_frame(names[i], size);
        if (file != nullptr) {
            fclose(file);
            if (count != i) {
                strcpy(names[count], names[i]);
            }
            ++count;
        }
    }
    return ESP_OK;
}

esp_err_t board_sd_browse_page(const char *after, int limit, board_sd_frame_page &page)
{
    page.count = 0;
    page.more = false;
    if (limit < 1 || limit > BOARD_SD_MAX_FRAMES || (*after && !is_frame_name(after))) {
        return ESP_ERR_INVALID_ARG;
    }
    std::lock_guard lock(s_sd_mutex);
    const auto *card = s_card.load();
    if (card == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    page.card_manufacturer = static_cast<uint32_t>(card->cid.mfg_id);
    page.card_serial = static_cast<uint32_t>(card->cid.serial);

    char cursor[BOARD_SD_FRAME_NAME_BYTES];
    strcpy(cursor, after);
    for (;;) {
        // 批量找候选，坏帧密集时也只按批重扫目录。校验到一个后继即返回。
        const int candidates = collect_after(cursor, BOARD_SD_MAX_FRAMES);
        if (candidates < 0) return ESP_FAIL;
        for (int i = 0; i < candidates; ++i) {
            size_t size;
            board_sd_frame_revision revision;
            FILE *file = open_browse_frame(s_display_frames[i], size, &revision);
            if (file == nullptr) continue;
            fclose(file);
            if (page.count == limit) {
                page.more = true;
                return ESP_OK;
            }
            strcpy(page.names[page.count], s_display_frames[i]);
            page.revisions[page.count++] = revision;
        }
        if (candidates < BOARD_SD_MAX_FRAMES) return ESP_OK;
        strcpy(cursor, s_display_frames[candidates - 1]);
    }
}

esp_err_t board_sd_browse_open(const char *name, size_t &size)
{
    if (!is_frame_name(name)) {
        return ESP_ERR_INVALID_ARG;
    }
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) {
        return ESP_ERR_NOT_FOUND;
    }
    s_browse_file = open_browse_frame(name, size);
    return s_browse_file != nullptr ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t board_sd_delete_frame(const char *name)
{
    if (!is_frame_name(name)) {
        return ESP_ERR_INVALID_ARG;
    }
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    char path[sizeof(BOARD_SD_MOUNT_POINT) + BOARD_SD_FRAME_NAME_BYTES];
    snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT_POINT, name);
    ResetEntryScan scan;
    esp_err_t err = classify_reset_path(path, name, scan);
    if (err != ESP_OK) return err;
    if (scan.kind == lumenfolio::storage::ResetEntryKind::component ||
        (scan.kind == lumenfolio::storage::ResetEntryKind::uncertain && scan.frame_valid)) {
        return ESP_ERR_NOT_ALLOWED;
    }
    if (scan.kind != lumenfolio::storage::ResetEntryKind::ordinary_photo) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (unlink(path) != 0) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t board_sd_rename_frame(const char *old_name, const char *new_name, bool &changed,
                                char *original_name, size_t original_size)
{
    changed = false;
    if (!is_frame_name(old_name) || !is_frame_name(new_name)) return ESP_ERR_INVALID_ARG;
    if (lumenfolio::storage::system_component_name(old_name) ||
        lumenfolio::storage::system_component_name(new_name)) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;

    char source_name[BOARD_SD_FRAME_NAME_BYTES] = {};
    bool source_regular = false;
    int source_matches = 0;
    bool conflict = false;
    bool directory_error = false;
    DIR *dir = opendir(BOARD_SD_MOUNT_POINT);
    if (dir == nullptr) return ESP_FAIL;
    for (;;) {
        errno = 0;
        auto *entry = readdir(dir);
        if (entry == nullptr) {
            directory_error = errno != 0;
            break;
        }
        const char *name = entry->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        const bool matches_old = lumenfolio::storage::same_name(name, old_name);
        if (matches_old) {
            ++source_matches;
            char entry_path[sizeof(BOARD_SD_MOUNT_POINT) + 256];
            snprintf(entry_path, sizeof(entry_path), "%s/%s", BOARD_SD_MOUNT_POINT, name);
            struct stat entry_info = {};
            if (stat(entry_path, &entry_info) == 0 && S_ISREG(entry_info.st_mode)) {
                source_regular = true;
                strlcpy(source_name, name, sizeof(source_name));
            }
            if (source_matches > 1) conflict = true;
        } else if (lumenfolio::storage::same_name(name, new_name)) {
            conflict = true;
        }
    }
    closedir(dir);
    if (directory_error) return ESP_FAIL;
    if (conflict) {
        if (source_matches == 1 && !lumenfolio::storage::same_name(source_name, new_name)) {
            char target_path[sizeof(BOARD_SD_MOUNT_POINT) + BOARD_SD_FRAME_NAME_BYTES];
            snprintf(target_path, sizeof(target_path), "%s/%s", BOARD_SD_MOUNT_POINT, new_name);
            ResetEntryScan target_scan;
            const esp_err_t target_err = classify_reset_path(target_path, new_name, target_scan);
            if (target_err == ESP_OK &&
                (target_scan.kind == lumenfolio::storage::ResetEntryKind::component ||
                 target_scan.tail_kind == lumenfolio::storage::ResetTailKind::component)) {
                return ESP_ERR_NOT_SUPPORTED;
            }
        }
        return ESP_ERR_NOT_ALLOWED;
    }
    if (source_matches == 0 || !source_regular) return ESP_ERR_NOT_FOUND;

    char source_path[sizeof(BOARD_SD_MOUNT_POINT) + BOARD_SD_FRAME_NAME_BYTES];
    char target_path[sizeof(BOARD_SD_MOUNT_POINT) + BOARD_SD_FRAME_NAME_BYTES];
    snprintf(source_path, sizeof(source_path), "%s/%s", BOARD_SD_MOUNT_POINT, source_name);
    snprintf(target_path, sizeof(target_path), "%s/%s", BOARD_SD_MOUNT_POINT, new_name);

    ResetEntryScan scan;
    const esp_err_t frame_err = classify_reset_path(source_path, source_name, scan);
    if (frame_err != ESP_OK) return frame_err;
    if (scan.kind == lumenfolio::storage::ResetEntryKind::component ||
        scan.tail_kind == lumenfolio::storage::ResetTailKind::component ||
        (scan.kind == lumenfolio::storage::ResetEntryKind::uncertain && scan.frame_valid)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (scan.kind != lumenfolio::storage::ResetEntryKind::ordinary_photo) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (original_name != nullptr && original_size != 0) {
        strlcpy(original_name, source_name, original_size);
    }

    if (strcmp(old_name, new_name) == 0) return ESP_OK;
    if (strcmp(source_name, new_name) == 0) return ESP_OK;

    const bool case_only = lumenfolio::storage::same_name(source_name, new_name);
    if (case_only) {
        char temp_path[sizeof(BOARD_SD_MOUNT_POINT) + 40] = {};
        bool temp_ready = false;
        for (unsigned attempt = 0; attempt < 16; ++attempt) {
            snprintf(temp_path, sizeof(temp_path), "%s/LumenFolio-rename-%u.tmp",
                     BOARD_SD_MOUNT_POINT, attempt);
            struct stat temp_info = {};
            if (stat(temp_path, &temp_info) != 0 && errno == ENOENT) {
                temp_ready = true;
                break;
            }
        }
        if (!temp_ready) return ESP_FAIL;
        if (rename(source_path, temp_path) != 0) return ESP_FAIL;
        if (rename(temp_path, target_path) != 0) {
            const int second_errno = errno;
            if (rename(temp_path, source_path) != 0) {
                ESP_LOGE(kTag, "大小写重命名回滚失败：%s（errno %d）", source_name, errno);
            }
            return second_errno == EEXIST || second_errno == ENOTEMPTY ? ESP_ERR_NOT_ALLOWED : ESP_FAIL;
        }
    } else if (rename(source_path, target_path) != 0) {
        if (errno == ENOENT) return ESP_ERR_NOT_FOUND;
        if (errno == EEXIST || errno == ENOTEMPTY) return ESP_ERR_NOT_ALLOWED;
        return ESP_FAIL;
    }
    changed = true;
    return ESP_OK;
}

esp_err_t board_sd_save_frame(const char *name, const uint8_t *data, size_t size, bool widget)
{
    if (!is_frame_name(name)) return ESP_ERR_INVALID_ARG;
    if (!widget && lumenfolio::storage::system_component_name(name)) return ESP_ERR_NOT_ALLOWED;
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    char path[sizeof(BOARD_SD_MOUNT_POINT) + BOARD_SD_FRAME_NAME_BYTES];
    snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT_POINT, name);
    struct stat info = {};
    const bool exists = stat(path, &info) == 0;
    if (!exists && errno != ENOENT) return errno == EINVAL ? ESP_ERR_INVALID_ARG : ESP_FAIL;
    char backup[sizeof(path) + 4];
    snprintf(backup, sizeof(backup), "%s.bak", path);
    if (exists) {
        if (!widget || !S_ISREG(info.st_mode)) return ESP_ERR_NOT_ALLOWED;
        std::unique_ptr<uint8_t, decltype(&free)> previous(
            static_cast<uint8_t *>(heap_caps_malloc(kWidgetLimit + 1, MALLOC_CAP_SPIRAM)), free);
        if (!previous) return ESP_ERR_NO_MEM;
        FILE *old = fopen(path, "rb");
        if (!old) return ESP_FAIL;
        const bool owned = widget_read(old, name, previous.get()) != 0;
        fclose(old);
        if (!owned || stat(backup, &info) == 0) return ESP_ERR_NOT_ALLOWED;
    }

    // 保留给上传；重启遗留的临时文件可重用，图库和翻页只识别 .bin。
    constexpr char temp[] = BOARD_SD_MOUNT_POINT "/LumenFolio-upload.tmp";
    if (strcasecmp(name, "weather.bin") == 0) return ESP_ERR_NOT_ALLOWED;
    FILE *file = fopen(temp, "wb");
    if (file == nullptr) return errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    esp_err_t err = ESP_OK;
    if (fwrite(data, 1, size, file) != size) err = errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    if (fclose(file) != 0 && err == ESP_OK) err = errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    if (err == ESP_OK && exists && rename(path, backup)) err = ESP_FAIL;
    if (err == ESP_OK && rename(temp, path) != 0) {
        switch (errno) {
        case EINVAL: err = ESP_ERR_INVALID_ARG; break;
        case EEXIST: err = ESP_ERR_NOT_ALLOWED; break;
        case ENOSPC: err = ESP_ERR_NO_MEM; break;
        default: err = ESP_FAIL; break;
        }
        if (exists) rename(backup, path);
    } else if (exists && err == ESP_OK) {
        unlink(backup);
    }
    if (err != ESP_OK) unlink(temp);
    return err;
}

esp_err_t board_sd_browse_read(uint8_t *data, size_t size)
{
    std::lock_guard lock(s_sd_mutex);
    if (s_browse_file == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return fread(data, 1, size, s_browse_file) == size ? ESP_OK : ESP_FAIL;
}

esp_err_t board_sd_decode_frame(const char *name, uint8_t *pixels, uint8_t *compressed)
{
    if (!is_frame_name(name)) {
        return ESP_ERR_INVALID_ARG;
    }
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) {
        return ESP_ERR_NOT_FOUND;
    }
    size_t size;
    FILE *file = open_browse_frame(name, size);
    if (file == nullptr) {
        return ESP_ERR_NOT_FOUND;
    }
    const esp_err_t err = epd_frame_decode(read_frame_file, file, size, pixels, compressed);
    if (err == ESP_OK) widget_overlay(file, name, pixels);
    fclose(file);
    return err;
}

bool board_sd_can_embed_thumb(const char *name)
{
    return name != nullptr && strcasecmp(name, "weather.bin") != 0 && strncasecmp(name, "LF-", 3) != 0;
}

static uint32_t read_u32_le(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

static void write_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xff);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xff);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xff);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xff);
}

static bool valid_lth2_header(const uint8_t *hdr)
{
    const uint16_t w = static_cast<uint16_t>(hdr[4] | (hdr[5] << 8));
    const uint16_t h = static_cast<uint16_t>(hdr[6] | (hdr[7] << 8));
    return memcmp(hdr, "LTH2", 4) == 0 && w == EPD_FRAME_WIDTH / 2 && h == EPD_FRAME_HEIGHT / 2;
}

bool board_sd_valid_thumb_trailer(const uint8_t *trailer, size_t trailer_bytes, size_t *out_lth_bytes)
{
    if (trailer == nullptr || trailer_bytes < kBoardSdThumbHeaderBytes + 6 + kBoardSdThumbFooterBytes ||
        trailer_bytes > kBoardSdThumbMaxBytes + kBoardSdThumbFooterBytes) {
        return false;
    }
    const uint8_t *footer = trailer + trailer_bytes - kBoardSdThumbFooterBytes;
    if (memcmp(footer + 4, "LTHF", 4) != 0) return false;
    const size_t lth_bytes = read_u32_le(footer);
    if (lth_bytes + kBoardSdThumbFooterBytes != trailer_bytes || !valid_lth2_header(trailer)) return false;
    if (out_lth_bytes != nullptr) *out_lth_bytes = lth_bytes;
    return true;
}

esp_err_t board_sd_read_thumb(const char *name, uint8_t *out, size_t max_bytes, size_t *out_bytes)
{
    if (!is_frame_name(name) || !board_sd_can_embed_thumb(name) || out == nullptr || out_bytes == nullptr) {
        return ESP_ERR_NOT_FOUND;
    }
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_NOT_FOUND;

    char path[sizeof(BOARD_SD_MOUNT_POINT) + BOARD_SD_FRAME_NAME_BYTES];
    snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT_POINT, name);
    struct stat stat_info = {};
    if (stat(path, &stat_info) != 0 || !S_ISREG(stat_info.st_mode)) return ESP_ERR_NOT_FOUND;

    FILE *file = fopen(path, "rb");
    if (file == nullptr) return ESP_ERR_NOT_FOUND;

    uint8_t header[EPD_FRAME_ZLIB_HEADER_BYTES] = {};
    epd_frame_info_t info = {};
    uint8_t footer[kBoardSdThumbFooterBytes] = {};
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (stat_info.st_size >= static_cast<off_t>(EPD_FRAME_ZLIB_HEADER_BYTES) &&
        fread(header, 1, sizeof(header), file) == sizeof(header) &&
        epd_frame_parse_header(header, sizeof(header), &info) == ESP_OK) {
        const size_t total_bytes = static_cast<size_t>(stat_info.st_size);
        if (total_bytes >= info.frame_bytes + kBoardSdThumbHeaderBytes + 6 + kBoardSdThumbFooterBytes) {
            if (fseek(file, static_cast<long>(total_bytes - kBoardSdThumbFooterBytes), SEEK_SET) == 0 &&
                fread(footer, 1, sizeof(footer), file) == sizeof(footer) &&
                memcmp(footer + 4, "LTHF", 4) == 0) {
                const size_t lth_bytes = read_u32_le(footer);
                if (info.frame_bytes + lth_bytes + kBoardSdThumbFooterBytes == total_bytes &&
                    lth_bytes <= max_bytes &&
                    fseek(file, static_cast<long>(info.frame_bytes), SEEK_SET) == 0 &&
                    fread(out, 1, lth_bytes, file) == lth_bytes &&
                    valid_lth2_header(out)) {
                    *out_bytes = lth_bytes;
                    err = ESP_OK;
                }
            }
        }
    }
    fclose(file);
    return err;
}

esp_err_t board_sd_append_thumb(const char *name, const uint8_t *lth2, size_t lth2_bytes)
{
    if (!is_frame_name(name) || !board_sd_can_embed_thumb(name) || lth2 == nullptr ||
        lth2_bytes < kBoardSdThumbHeaderBytes + 6 || lth2_bytes > kBoardSdThumbMaxBytes || !valid_lth2_header(lth2)) {
        return ESP_ERR_INVALID_ARG;
    }
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;

    char path[sizeof(BOARD_SD_MOUNT_POINT) + BOARD_SD_FRAME_NAME_BYTES];
    snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT_POINT, name);
    struct stat stat_info = {};
    if (stat(path, &stat_info) != 0 || !S_ISREG(stat_info.st_mode)) return ESP_ERR_NOT_FOUND;

    FILE *file = fopen(path, "r+b");
    if (file == nullptr) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;

    uint8_t header[EPD_FRAME_ZLIB_HEADER_BYTES] = {};
    epd_frame_info_t info = {};
    esp_err_t err = ESP_OK;
    if (fread(header, 1, sizeof(header), file) != sizeof(header) ||
        epd_frame_parse_header(header, sizeof(header), &info) != ESP_OK ||
        static_cast<size_t>(stat_info.st_size) < info.frame_bytes) {
        fclose(file);
        return ESP_ERR_INVALID_RESPONSE;
    }
    const size_t total_bytes = static_cast<size_t>(stat_info.st_size);
    if (total_bytes > info.frame_bytes) {
        uint8_t footer[kBoardSdThumbFooterBytes] = {};
        uint8_t thumb_header[8] = {};
        if (total_bytes >= info.frame_bytes + kBoardSdThumbHeaderBytes + 6 + kBoardSdThumbFooterBytes &&
            fseek(file, static_cast<long>(info.frame_bytes), SEEK_SET) == 0 &&
            fread(thumb_header, 1, sizeof(thumb_header), file) == sizeof(thumb_header) &&
            fseek(file, static_cast<long>(total_bytes - kBoardSdThumbFooterBytes), SEEK_SET) == 0 &&
            fread(footer, 1, sizeof(footer), file) == sizeof(footer) &&
            valid_lth2_header(thumb_header) &&
            memcmp(footer + 4, "LTHF", 4) == 0 &&
            read_u32_le(footer) <= kBoardSdThumbMaxBytes &&
            info.frame_bytes + read_u32_le(footer) + kBoardSdThumbFooterBytes == total_bytes) {
            fclose(file);
            return ESP_OK;
        }
        fclose(file);
        return ESP_ERR_NOT_ALLOWED;
    }
    uint8_t footer[kBoardSdThumbFooterBytes] = {};
    write_u32_le(footer, static_cast<uint32_t>(lth2_bytes));
    memcpy(footer + 4, "LTHF", 4);
    if (fseek(file, static_cast<long>(info.frame_bytes), SEEK_SET) != 0 ||
        fwrite(lth2, 1, lth2_bytes, file) != lth2_bytes ||
        fwrite(footer, 1, sizeof(footer), file) != sizeof(footer) ||
        fflush(file) != 0) {
        err = errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
        ftruncate(fileno(file), static_cast<off_t>(info.frame_bytes));
    } else {
        ESP_LOGI(kTag, "%s 尾部写入 LTH2 缩略图 (%zu B)", name, lth2_bytes);
    }
    fclose(file);
    return err;
}

size_t board_sd_widget(const char *name, uint8_t *data)
{
    if (!is_frame_name(name)) return 0;
    std::lock_guard lock(s_sd_mutex);
    size_t bytes = 0;
    FILE *file = s_card ? open_browse_frame(name, bytes) : nullptr;
    if (!file) return 0;
    const size_t size = widget_read(file, name, data);
    fclose(file);
    return size;
}

void board_sd_browse_close()
{
    std::lock_guard lock(s_sd_mutex);
    if (s_browse_file != nullptr) {
        fclose(s_browse_file);
        s_browse_file = nullptr;
    }
}

esp_err_t board_sd_load_frame(const char *path)
{
    if (path == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t *back = epd_fb_back();
    if (back == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    std::unique_lock lock(s_sd_mutex);
    if (s_card == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }

    struct stat info = {};
    if (stat(path, &info) != 0) {
        ESP_LOGE(kTag, "%s 不存在", path);
        return ESP_ERR_NOT_FOUND;
    }

    FILE *file = fopen(path, "rb");
    if (file == nullptr) {
        ESP_LOGE(kTag, "%s 打不开", path);
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t *scratch = const_cast<uint8_t *>(epd_fb_front());
    const esp_err_t result = epd_frame_decode(read_frame_file, file,
                                             static_cast<size_t>(info.st_size), scratch, back);
    if (result == ESP_OK) widget_overlay(file, strrchr(path, '/') ? strrchr(path, '/') + 1 : path, scratch);
    fclose(file);
    lock.unlock();
    if (result == ESP_OK) {
        epd_fb_draw_rows(scratch);
    } else {
        ESP_LOGE(kTag, "%s 帧解码失败：%s", path, esp_err_to_name(result));
    }
    return result;
}

esp_err_t board_sd_save_system(const char *name, const void *bytes, size_t size)
{
    std::lock_guard lock(s_sd_mutex);
    if (!s_card) return ESP_ERR_INVALID_STATE;
    constexpr char folder[] = BOARD_SD_MOUNT_POINT "/LumenFolio";
    if (mkdir(folder, 0755) && errno != EEXIST) return ESP_FAIL;
    char path[96], temp[104], backup[104];
    snprintf(path, sizeof(path), "%s/%s", folder, name);
    snprintf(temp, sizeof(temp), "%s.tmp", path);
    snprintf(backup, sizeof(backup), "%s.bak", path);
    FILE *out = fopen(temp, "wb");
    if (!out) return ESP_FAIL;
    const bool written = size == 0 || fwrite(bytes, 1, size, out) == size;
    if (fclose(out) || !written) {
        unlink(temp);
        return ESP_FAIL;
    }
    struct stat info;
    if (stat(path, &info) == 0) {
        unlink(backup);
        if (rename(path, backup)) return ESP_FAIL;
    }
    if (rename(temp, path)) {
        rename(backup, path);
        return ESP_FAIL;
    }
    unlink(backup);
    return ESP_OK;
}

size_t board_sd_read_system(const char *name, void *bytes, size_t limit)
{
    std::lock_guard lock(s_sd_mutex);
    if (!s_card) return 0;
    char path[96];
    snprintf(path, sizeof(path), BOARD_SD_MOUNT_POINT "/LumenFolio/%s", name);
    FILE *file = fopen(path, "rb");
    if (!file && errno == ENOENT) {
        char backup[104];
        snprintf(backup, sizeof(backup), "%s.bak", path);
        file = fopen(backup, "rb");
    }
    if (!file) return 0;
    const size_t size = fread(bytes, 1, limit, file);
    const bool complete = fgetc(file) == EOF && !ferror(file);
    fclose(file);
    return complete ? size : 0;
}

esp_err_t board_sd_snapshot_system(const char *name, uint8_t *bytes, size_t limit,
                                   size_t &length, bool &exists)
{
    length = 0;
    exists = false;
    std::lock_guard lock(s_sd_mutex);
    if (!s_card) return ESP_ERR_INVALID_STATE;
    char path[96], backup[104];
    snprintf(path, sizeof(path), BOARD_SD_MOUNT_POINT "/LumenFolio/%s", name);
    snprintf(backup, sizeof(backup), "%s.bak", path);
    const char *chosen = path;
    struct stat info = {};
    if (stat(path, &info) != 0) {
        if (errno != ENOENT) return ESP_FAIL;
        chosen = backup;
        if (stat(backup, &info) != 0) {
            return errno == ENOENT ? ESP_OK : ESP_FAIL;
        }
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0) return ESP_FAIL;
    exists = true;
    if (static_cast<uint64_t>(info.st_size) > limit) return ESP_ERR_INVALID_SIZE;
    const size_t expected = static_cast<size_t>(info.st_size);
    if (expected != 0 && bytes == nullptr) return ESP_FAIL;
    FILE *file = fopen(chosen, "rb");
    if (file == nullptr) return ESP_FAIL;
    const bool read = expected == 0 || fread(bytes, 1, expected, file) == expected;
    const bool complete = fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if (!read || !complete) return ESP_FAIL;
    length = expected;
    return ESP_OK;
}

esp_err_t board_sd_remove_system(const char *name)
{
    if (name == nullptr || name[0] == '\0' || strchr(name, '/') != nullptr ||
        strchr(name, '\\') != nullptr || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    std::lock_guard lock(s_sd_mutex);
    if (!s_card) return ESP_ERR_INVALID_STATE;
    char path[96], backup[104], temp[104];
    snprintf(path, sizeof(path), "%s/%s", kSystemFolder, name);
    snprintf(backup, sizeof(backup), "%s.bak", path);
    snprintf(temp, sizeof(temp), "%s.tmp", path);
    for (const char *candidate : {path, backup, temp}) {
        if (unlink(candidate) != 0 && errno != ENOENT) return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t board_sd_save_weather(const void *bytes, size_t size)
{
    std::lock_guard lock(s_sd_mutex);
    if (!s_card || !bytes || !size) return ESP_ERR_INVALID_STATE;
    constexpr char path[] = BOARD_SD_MOUNT_POINT "/weather.bin";
    constexpr char temp[] = BOARD_SD_MOUNT_POINT "/LumenFolio-weather.tmp";
    constexpr char backup[] = BOARD_SD_MOUNT_POINT "/LumenFolio-weather.bak";
    FILE *out = fopen(temp, "wb");
    if (!out) return errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    const bool written = fwrite(bytes, 1, size, out) == size;
    if (fclose(out) || !written) {
        unlink(temp);
        return errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    }
    struct stat info = {};
    if (stat(path, &info) == 0) {
        unlink(backup);
        if (rename(path, backup) != 0) {
            unlink(temp);
            return ESP_FAIL;
        }
    }
    if (rename(temp, path) != 0) {
        rename(backup, path);
        unlink(temp);
        return ESP_FAIL;
    }
    unlink(backup);
    return ESP_OK;
}

size_t board_sd_read_root(const char *name, void *bytes, size_t limit)
{
    if (!is_frame_name(name) || !bytes || !limit) return 0;
    std::lock_guard lock(s_sd_mutex);
    if (!s_card) return 0;
    char path[sizeof(BOARD_SD_MOUNT_POINT) + BOARD_SD_FRAME_NAME_BYTES];
    snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT_POINT, name);
    FILE *file = fopen(path, "rb");
    if (!file) return 0;
    const size_t size = fread(bytes, 1, limit, file);
    const bool complete = fgetc(file) == EOF && !ferror(file);
    fclose(file);
    return complete ? size : 0;
}

/** @brief 自然排序比较：数字段按数值比较（如 Film 2 < Film 10），其余忽略大小写。 */
int compare_natural(const char *a, const char *b)
{
    while (*a && *b) {
        const auto ua = static_cast<unsigned char>(*a);
        const auto ub = static_cast<unsigned char>(*b);
        if (std::isdigit(ua) && std::isdigit(ub)) {
            while (*a == '0') ++a;
            while (*b == '0') ++b;
            const char *da = a;
            const char *db = b;
            while (std::isdigit(static_cast<unsigned char>(*da))) ++da;
            while (std::isdigit(static_cast<unsigned char>(*db))) ++db;
            if ((da - a) != (db - b)) return (da - a) < (db - b) ? -1 : 1;
            while (a < da) {
                if (*a != *b) return *a < *b ? -1 : 1;
                ++a;
                ++b;
            }
            continue;
        }
        const int ca = std::tolower(ua);
        const int cb = std::tolower(ub);
        if (ca != cb) return ca < cb ? -1 : 1;
        ++a;
        ++b;
    }
    if (*a == *b) return 0;
    return *a ? 1 : -1;
}

bool frame_before(const board_sd_frame_revision &ra, const char *na,
                  const board_sd_frame_revision &rb, const char *nb)
{
    if (ra.modified != rb.modified) return ra.modified < rb.modified;
    return compare_natural(na, nb) < 0;
}

int board_sd_scan_frames(char (*names)[BOARD_SD_FRAME_NAME_BYTES], board_sd_frame_revision *revisions,
                         int max_count, uint32_t *mfg, uint32_t *serial, bool validate_header)
{
    if (names == nullptr || max_count <= 0) return -1;
    std::lock_guard lock(s_sd_mutex);
    const auto *card = s_card.load();
    if (card == nullptr) return -1;
    if (mfg != nullptr) *mfg = static_cast<uint32_t>(card->cid.mfg_id);
    if (serial != nullptr) *serial = static_cast<uint32_t>(card->cid.serial);

    std::unique_ptr<board_sd_frame_revision, decltype(&free)> local_revs(nullptr, free);
    board_sd_frame_revision *revs = revisions;
    if (revs == nullptr) {
        local_revs.reset(static_cast<board_sd_frame_revision *>(
            heap_caps_calloc(max_count, sizeof(board_sd_frame_revision), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
        if (!local_revs) return -1;
        revs = local_revs.get();
    }

    DIR *dir = opendir(BOARD_SD_MOUNT_POINT);
    if (dir == nullptr) return -1;

    int count = 0;
    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        const char *name = entry->d_name;
        if (!frame_entry(entry)) continue;

        board_sd_frame_revision rev = {};
        if (validate_header) {
            size_t sz = 0;
            FILE *file = open_browse_frame(name, sz, &rev);
            if (file == nullptr) continue;
            fclose(file);
        } else {
            char path[sizeof(BOARD_SD_MOUNT_POINT) + 256];
            snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT_POINT, name);
            struct stat st = {};
            if (stat(path, &st) == 0) {
                rev.bytes = static_cast<size_t>(st.st_size);
                rev.modified = st.st_mtime;
            }
        }
        if (count == max_count && !frame_before(rev, name, revs[count - 1], names[count - 1])) {
            continue;
        }
        int at = count < max_count ? count++ : count - 1;
        while (at > 0 && frame_before(rev, name, revs[at - 1], names[at - 1])) {
            memcpy(names[at], names[at - 1], BOARD_SD_FRAME_NAME_BYTES);
            revs[at] = revs[at - 1];
            --at;
        }
        strcpy(names[at], name);
        revs[at] = rev;
    }
    closedir(dir);
    return count;
}

esp_err_t board_sd_reset_preflight(board_sd_reset_counts &counts)
{
    counts = {};
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;

    bool staging_exists = false;
    size_t staging_entries = 0;
    esp_err_t err = reset_staging_entries(staging_entries, staging_exists);
    if (err != ESP_OK) return err;
    if (staging_exists && staging_entries != 0) {
        ESP_LOGW(kTag, "恢复出厂暂存目录非空，先不删除任何文件");
        return ESP_ERR_NOT_ALLOWED;
    }
    ResetRootList list;
    err = scan_root_reset_locked(list, false);
    counts.photos = list.photo_count;
    counts.components = list.component_count;
    counts.uncertain = list.uncertain_count;
    if (err == ESP_OK) {
        ESP_LOGI(kTag, "恢复出厂预检：普通照片=%u，组件=%u，无法确认=%u",
                 static_cast<unsigned>(counts.photos), static_cast<unsigned>(counts.components),
                 static_cast<unsigned>(counts.uncertain));
    }
    return err;
}

esp_err_t board_sd_reset_stage_photos(board_sd_reset_counts &counts)
{
    counts = {};
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;

    esp_err_t err = prepare_reset_staging_locked(false, true);
    if (err != ESP_OK) return err;
    ResetRootList list;
    err = scan_root_reset_locked(list, true);
    counts.photos = list.photo_count;
    counts.components = list.component_count;
    counts.uncertain = list.uncertain_count;
    if (err != ESP_OK) {
        free_reset_root_list(list);
        return err;
    }
    if (list.photo_count != 0) {
        err = prepare_reset_staging_locked(true, true);
    }
    for (size_t index = 0; err == ESP_OK && index < list.photo_count; ++index) {
        const char *name = list.photos[index];
        char path[sizeof(BOARD_SD_MOUNT_POINT) + 256];
        snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT_POINT, name);
        char target[sizeof(kResetStaging) + 256];
        snprintf(target, sizeof(target), "%s/%s", kResetStaging, name);
        if (rename(path, target) != 0) {
            err = errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        }
    }
    free_reset_root_list(list);
    if (err != ESP_OK) {
        const esp_err_t rollback = rollback_staged_photos_locked();
        if (rollback != ESP_OK) {
            ESP_LOGE(kTag, "恢复出厂暂存回滚未完成：%s", esp_err_to_name(rollback));
        }
        counts.deleted = 0;
        if (rollback == ESP_OK) counts.photos = 0;
    }
    return err;
}

esp_err_t board_sd_reset_rollback_photos()
{
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    return rollback_staged_photos_locked();
}

esp_err_t board_sd_reset_finish_photos(board_sd_reset_counts &counts)
{
    counts = {};
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;

    ResetRootList list;
    esp_err_t err = scan_root_reset_locked(list, true);
    counts.photos = list.photo_count;
    counts.components = list.component_count;
    counts.uncertain = list.uncertain_count;
    for (size_t index = 0; err == ESP_OK && index < list.photo_count; ++index) {
        const char *name = list.photos[index];
        char path[sizeof(BOARD_SD_MOUNT_POINT) + 256];
        snprintf(path, sizeof(path), "%s/%s", BOARD_SD_MOUNT_POINT, name);
        if (unlink(path) != 0 && errno != ENOENT) {
            err = ESP_FAIL;
        } else {
            ++counts.deleted;
        }
    }
    free_reset_root_list(list);
    if (err != ESP_OK) return err;

    bool staging_exists = false;
    size_t staging_entries = 0;
    err = reset_staging_entries(staging_entries, staging_exists);
    if (err != ESP_OK || !staging_exists) return err;
    for (;;) {
        char next_name[256] = {};
        DIR *staging = opendir(kResetStaging);
        if (staging == nullptr) return ESP_FAIL;
        for (;;) {
            errno = 0;
            const struct dirent *entry = readdir(staging);
            if (entry == nullptr) {
                if (errno != 0) err = ESP_FAIL;
                break;
            }
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
            strlcpy(next_name, entry->d_name, sizeof(next_name));
            break;
        }
        closedir(staging);
        if (err != ESP_OK || next_name[0] == '\0') break;
        const char *name = next_name;
        char source[sizeof(kResetStaging) + 256];
        snprintf(source, sizeof(source), "%s/%s", kResetStaging, name);
        ResetEntryScan scan;
        err = classify_reset_path(source, name, scan);
        if (err != ESP_OK) break;
        if (scan.kind == lumenfolio::storage::ResetEntryKind::ordinary_photo) {
            ++counts.photos;
            if (unlink(source) != 0) {
                err = errno == ENOENT ? ESP_OK : ESP_FAIL;
                if (err != ESP_OK) break;
            } else {
                ++counts.deleted;
            }
            continue;
        }
        // 只可能是异常中断留下的组件或未知文件；尽量原样移回根目录，不删除。
        char target[sizeof(BOARD_SD_MOUNT_POINT) + 256];
        snprintf(target, sizeof(target), "%s/%s", BOARD_SD_MOUNT_POINT, name);
        struct stat target_info = {};
        if (stat(target, &target_info) == 0 || errno != ENOENT) {
            err = ESP_ERR_NOT_ALLOWED;
            break;
        }
        if (rename(source, target) != 0) {
            err = ESP_FAIL;
            break;
        }
        ESP_LOGW(kTag, "恢复出厂暂存区保留并移回未确认文件：%s", name);
        ++counts.uncertain;
    }
    if (err == ESP_OK && rmdir(kResetStaging) != 0 && errno != ENOENT) err = ESP_FAIL;
    return err;
}
