#include "board_sd.h"
#include "widget.h"
#include "template_payload.h"
#include "esp_heap_caps.h"
#include <algorithm>
#include <ctime>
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
#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "epd_fb.h"
#include "epd_frame.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "storage_reset_policy.h"
#include "playlist.h"
#include "weather.h"
#include "weather_policy.h"
#include "storage_name.h"
#include "storage_fault_hooks.h"

#ifdef _WIN32
#include <io.h>
#endif
#if defined(_WIN32) && defined(LUMEN_STORAGE_HOST_TEST)
#include "host_fs.h"
#define fopen(path, mode) host_utf8_fopen((path), (mode))
#define stat(path, info) host_utf8_stat((path), (info))
#define rename(old_path, new_path) host_utf8_rename((old_path), (new_path))
#define unlink(path) host_utf8_unlink((path))
#define rmdir(path) host_utf8_rmdir((path))
#endif

namespace {

constexpr const char *kTag = "sd";

constexpr int kMountMaxFiles = 5;
constexpr size_t kAllocationUnit = 16 * 1024;
// 4-bit 全速对走线敏感，先用 SDMMC_FREQ_DEFAULT（20 MHz），确认稳定后再提到 40 MHz。
constexpr int kMaxFreqKhz = SDMMC_FREQ_DEFAULT;
constexpr char kSystemFolder[] = BOARD_SD_MOUNT_POINT "/LumenFolio";
constexpr char kImageFolder[] = BOARD_SD_MOUNT_POINT "/image";
constexpr char kWeatherName[] = "weather.bin";
constexpr char kCalendarName[] = "LF-calendar.bin";
constexpr char kMemoName[] = "LF-memo.bin";
constexpr char kCountdownName[] = "LF-countdown.bin";
constexpr char kResetStaging[] = BOARD_SD_MOUNT_POINT "/LumenFolio/factory-reset-photos";
constexpr char kResetComponents[] = BOARD_SD_MOUNT_POINT "/LumenFolio/factory-reset-components";
constexpr char kResetWorkTempName[] = "_lumen_reset_work.tmp";
constexpr char kResetKeepersName[] = "_lumen_reset_keepers";
constexpr char kRenameJournalA[] = BOARD_SD_MOUNT_POINT "/LumenFolio/rename.journal.a";
constexpr char kRenameJournalB[] = BOARD_SD_MOUNT_POINT "/LumenFolio/rename.journal.b";
constexpr char kRenameJournalNew[] = BOARD_SD_MOUNT_POINT "/LumenFolio/rename.journal.new";
constexpr size_t kResetLogNames = 8;
constexpr size_t kFramePathBytes =
    sizeof(BOARD_SD_MOUNT_POINT) + sizeof("/LumenFolio") + BOARD_SD_FRAME_NAME_BYTES + 2;
constexpr size_t kResetPathBytes = kFramePathBytes + sizeof("/factory-reset-photos") + 2;
constexpr const char *kFrameDirs[] = {kImageFolder, kSystemFolder, BOARD_SD_MOUNT_POINT};

esp_err_t component_has_user_data_locked(const char *path, bool &has_user_data);
bool canonical_blank_matches_locked(const char *name, bool weather, WidgetKind kind);
bool file_matches_canonical_blank_locked(const char *path, const char *name, bool weather, WidgetKind kind);
bool valid_frame_file_locked(const char *path, const char *name);

struct ResetCacheFile {
    const char *path;
    const char *backup_name;
    bool transient_cache;
};

constexpr ResetCacheFile kResetCacheFiles[] = {
    {BOARD_SD_MOUNT_POINT "/LumenFolio/weather.cache", "weather.cache", true},
    {BOARD_SD_MOUNT_POINT "/LumenFolio/weather.cache.tmp", "weather.cache.tmp", true},
    {BOARD_SD_MOUNT_POINT "/LumenFolio/weather.cache.bak", "weather.cache.bak", true},
    {BOARD_SD_MOUNT_POINT "/LumenFolio/weather.city2", "weather.city2", false},
    {BOARD_SD_MOUNT_POINT "/LumenFolio/weather.city2.tmp", "weather.city2.tmp", false},
    {BOARD_SD_MOUNT_POINT "/LumenFolio/weather.city2.bak", "weather.city2.bak", false},
    {BOARD_SD_MOUNT_POINT "/LumenFolio/weather.city", "weather.city", false},
    {BOARD_SD_MOUNT_POINT "/LumenFolio/weather.city.tmp", "weather.city.tmp", false},
    {BOARD_SD_MOUNT_POINT "/LumenFolio/weather.city.bak", "weather.city.bak", false},
    {BOARD_SD_MOUNT_POINT "/LumenFolio/weather.tmp", "weather.tmp", true},
    {BOARD_SD_MOUNT_POINT "/LumenFolio/weather.bak", "weather.bak", true},
    {BOARD_SD_MOUNT_POINT "/weather.tmp", "root-weather.tmp", true},
    {BOARD_SD_MOUNT_POINT "/weather.bak", "root-weather.bak", true},
    {BOARD_SD_MOUNT_POINT "/LumenFolio-weather.tmp", "LumenFolio-weather.tmp", true},
    {BOARD_SD_MOUNT_POINT "/LumenFolio-weather.bak", "LumenFolio-weather.bak", true},
};

int make_directory(const char *path)
{
#if defined(_WIN32) && defined(LUMEN_STORAGE_HOST_TEST)
    return host_utf8_mkdir(path);
#else
    return mkdir(path, 0755);
#endif
}

esp_err_t ensure_folder(const char *path)
{
    struct stat info = {};
    if (stat(path, &info) == 0) {
        return S_ISDIR(info.st_mode) ? ESP_OK : ESP_ERR_NOT_ALLOWED;
    }
    if (errno != ENOENT) return ESP_FAIL;
    if (make_directory(path) == 0 || errno == EEXIST) return ESP_OK;
    return ESP_FAIL;
}

const char *frame_folder(const char *name)
{
    return lumenfolio::storage::system_template_name(name) ? kSystemFolder : kImageFolder;
}

esp_err_t frame_path_in_folder(const char *folder, const char *name, char *out, size_t size)
{
    const int written = snprintf(out, size, "%s/%s", folder, name);
    return written < 0 || static_cast<size_t>(written) >= size ? ESP_ERR_INVALID_SIZE : ESP_OK;
}

/** @brief 新文件写入目标目录；旧根目录文件仍可由 resolve_frame_path_locked() 读取。 */
esp_err_t write_frame_path_locked(const char *name, char *out, size_t size)
{
    const char *folder = frame_folder(name);
    const esp_err_t err = ensure_folder(folder);
    if (err != ESP_OK) return err;
    return frame_path_in_folder(folder, name, out, size);
}

/** @brief 先查目标目录，再回退旧根目录；found 表示文件实际存在。 */
esp_err_t resolve_frame_path_locked(const char *name, char *out, size_t size, bool &found)
{
    found = false;
    esp_err_t err = frame_path_in_folder(frame_folder(name), name, out, size);
    if (err != ESP_OK) return err;
    struct stat info = {};
    if (stat(out, &info) == 0) {
        found = S_ISREG(info.st_mode);
        return ESP_OK;
    }
    if (errno != ENOENT) return ESP_FAIL;
    err = frame_path_in_folder(BOARD_SD_MOUNT_POINT, name, out, size);
    if (err != ESP_OK) return err;
    if (stat(out, &info) == 0) {
        found = S_ISREG(info.st_mode);
        return ESP_OK;
    }
    if (errno != ENOENT) return ESP_FAIL;
    if (strcmp(frame_folder(name), kImageFolder) == 0) {
        err = frame_path_in_folder(kSystemFolder, name, out, size);
        if (err != ESP_OK) return err;
        if (stat(out, &info) == 0) {
            found = S_ISREG(info.st_mode);
            return ESP_OK;
        }
        return errno == ENOENT ? ESP_OK : ESP_FAIL;
    }
    return ESP_OK;
}

bool frame_exists_in_folder(const char *folder, const char *name)
{
    char path[kFramePathBytes];
    if (frame_path_in_folder(folder, name, path, sizeof(path)) != ESP_OK) return false;
    struct stat info = {};
    return stat(path, &info) == 0 && S_ISREG(info.st_mode);
}

/** @brief 只把目标目录中的文件，或目标目录缺失时的旧根目录文件视为有效条目。 */
bool frame_entry_is_canonical(const char *folder, const char *name)
{
    const char *target = frame_folder(name);
    if (strcmp(folder, target) == 0) return true;
    if (strcmp(folder, BOARD_SD_MOUNT_POINT) != 0) return false;
    return !frame_exists_in_folder(target, name);
}

/** @brief 恢复出厂需要看到全部目录条目，包括旧根目录与目标目录中的同名重复文件。 */
bool reset_entry_visible(const char *folder, const char *name)
{
    (void)folder;
    (void)name;
    return true;
}

std::atomic<sdmmc_card_t *> s_card = nullptr;
std::atomic<bool> s_legacy_migration_incomplete = false;
// 只在访问卡时持锁，避免深睡卸载与读卡交错，网络发送在锁外进行。
std::mutex s_sd_mutex;
FILE *s_browse_file = nullptr;

constexpr uint32_t kHotplugRemoveDebounceMs = 80;
constexpr uint32_t kHotplugInsertDebounceMs = 120;
constexpr uint32_t kHotplugRetryMinMs = 250;
constexpr uint32_t kHotplugRetryMaxMs = 5000;
std::mutex s_hotplug_mutex;
bool s_hotplug_ready;
bool s_hotplug_candidate;
bool s_hotplug_stable;
bool s_removal_pending;
uint32_t s_hotplug_changed_at_ms;
uint32_t s_hotplug_retry_at_ms;
uint32_t s_hotplug_retry_ms = kHotplugRetryMinMs;

bool time_reached(uint32_t now_ms, uint32_t deadline_ms)
{
    return static_cast<int32_t>(now_ms - deadline_ms) >= 0;
}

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

namespace {

bool capture_card_identity_locked(const sdmmc_card_t *card, board_sd_card_id &identity)
{
    if (card == nullptr) return false;
    memset(&identity, 0, sizeof(identity));
    identity.mfg_id = static_cast<uint32_t>(card->cid.mfg_id);
    identity.oem_id = static_cast<uint32_t>(card->cid.oem_id);
    memcpy(identity.name, card->cid.name, sizeof(identity.name));
    identity.revision = static_cast<uint32_t>(card->cid.revision);
    identity.serial = static_cast<uint32_t>(card->cid.serial);
    identity.date = static_cast<uint32_t>(card->cid.date);
    return true;
}

bool card_matches_locked(const board_sd_card_id &expected)
{
    board_sd_card_id current = {};
    return capture_card_identity_locked(s_card.load(), current) &&
           memcmp(&current, &expected, sizeof(current)) == 0;
}

bool sync_file(FILE *file)
{
    if (fflush(file) != 0) return false;
#ifdef _WIN32
    return _commit(fileno(file)) == 0;
#else
    return fsync(fileno(file)) == 0;
#endif
}

bool files_equal_locked(const char *left, const char *right)
{
    struct stat a = {};
    struct stat b = {};
    if (stat(left, &a) != 0 || stat(right, &b) != 0 || !S_ISREG(a.st_mode) ||
        !S_ISREG(b.st_mode) || a.st_size != b.st_size) {
        return false;
    }
    FILE *first = fopen(left, "rb");
    FILE *second = fopen(right, "rb");
    if (first == nullptr || second == nullptr) {
        if (first) fclose(first);
        if (second) fclose(second);
        return false;
    }
    uint8_t a_chunk[512];
    uint8_t b_chunk[512];
    bool equal = true;
    for (;;) {
        const size_t a_read = fread(a_chunk, 1, sizeof(a_chunk), first);
        const size_t b_read = fread(b_chunk, 1, sizeof(b_chunk), second);
        if (a_read != b_read || (a_read && memcmp(a_chunk, b_chunk, a_read) != 0)) {
            equal = false;
            break;
        }
        if (a_read < sizeof(a_chunk)) {
            if (ferror(first) || ferror(second)) equal = false;
            break;
        }
    }
    fclose(first);
    fclose(second);
    return equal;
}

bool legacy_system_file(const char *name)
{
    if (strncmp(name, "LF-", 3) == 0) return !lumenfolio::storage::valid_frame_name(name);
    return strcmp(name, "weather.tmp") == 0 || strcmp(name, "weather.bak") == 0 ||
           strcmp(name, "LumenFolio-upload.tmp") == 0 ||
           strcmp(name, "LumenFolio-weather.tmp") == 0 ||
           strcmp(name, "LumenFolio-weather.bak") == 0;
}

bool legacy_image_file(const char *name)
{
    const size_t length = strlen(name);
    return strncmp(name, "LumenFolio-rename-", 18) == 0 && length >= 4 &&
           strcmp(name + length - 4, ".tmp") == 0;
}

bool legacy_migration_name(const char *name)
{
    if (lumenfolio::storage::valid_frame_name(name)) return true;
    const size_t length = strlen(name);
    if (length >= 8 && strcmp(name + length - 8, ".bin.bak") == 0) return true;
    return legacy_system_file(name) || legacy_image_file(name);
}

bool frame_name_exists_in_folder_locked(const char *folder, const char *name)
{
    char path[kResetPathBytes];
    if (frame_path_in_folder(folder, name, path, sizeof(path)) != ESP_OK) return true;
    struct stat info = {};
    return stat(path, &info) == 0;
}

esp_err_t unique_photo_name_locked(const char *folder, const char *name, char *out, size_t size)
{
    const size_t length = strlen(name);
    if (length < 5 || strcmp(name + length - 4, ".bin") != 0) return ESP_ERR_INVALID_ARG;
    const char *stem = name;
    size_t stem_length = length - 4;
    if (stem_length > 3 && strncasecmp(stem, "LF-", 3) == 0) {
        stem += 3;
        stem_length -= 3;
    }
    if (stem_length == 0) return ESP_ERR_INVALID_ARG;
    for (unsigned attempt = 1; attempt < 1000; ++attempt) {
        char suffix[16] = {};
        const int suffix_length = snprintf(suffix, sizeof(suffix), "-%u.bin", attempt);
        if (suffix_length <= 0 || static_cast<size_t>(suffix_length) >= sizeof(suffix)) return ESP_FAIL;
        const size_t max_stem = lumenfolio::storage::kFrameNameMaxBytes -
                                static_cast<size_t>(suffix_length);
        size_t cut = stem_length < max_stem ? stem_length : max_stem;
        while (cut > 0 && (static_cast<unsigned char>(stem[cut]) & 0xc0) == 0x80) --cut;
        while (cut > 0 && (stem[cut - 1] == ' ' || stem[cut - 1] == '.')) --cut;
        const char *base = stem;
        size_t base_length = cut;
        if (base_length == 0) {
            base = "photo";
            base_length = 5;
        }
        const int written = snprintf(out, size, "%.*s%s", static_cast<int>(base_length), base, suffix);
        if (written < 0 || static_cast<size_t>(written) >= size) return ESP_ERR_INVALID_SIZE;
        if (!lumenfolio::storage::valid_frame_name(out)) continue;
        if (lumenfolio::storage::system_component_name(out)) continue;
        if (!frame_name_exists_in_folder_locked(folder, out)) return ESP_OK;
    }
    return ESP_FAIL;
}

/** @brief 为无法归入系统模板的旧组件生成 image/ 下可见的普通照片名。 */
esp_err_t unique_legacy_component_photo_name_locked(const char *name, char *out, size_t size)
{
    const size_t length = strlen(name);
    if (length < 5 || strcmp(name + length - 4, ".bin") != 0) return ESP_ERR_INVALID_ARG;
    const char *stem = name;
    size_t stem_length = length - 4;
    if (stem_length > 3 && strncasecmp(stem, "LF-", 3) == 0) {
        stem += 3;
        stem_length -= 3;
    }
    if (stem_length == 0) return ESP_ERR_INVALID_ARG;
    uint64_t seed = static_cast<uint64_t>(time(nullptr)) * 1000ULL;
    if (seed < 1000000000000ULL) seed = 1790000000000ULL;
    for (uint64_t candidate = seed; candidate < seed + 10000; ++candidate) {
        constexpr size_t kTimestampSuffixBytes = 1 + 13 + 4;
        const size_t max_stem = lumenfolio::storage::kFrameNameMaxBytes - kTimestampSuffixBytes;
        size_t cut = stem_length < max_stem ? stem_length : max_stem;
        while (cut > 0 && (static_cast<unsigned char>(stem[cut]) & 0xc0) == 0x80) --cut;
        while (cut > 0 && (stem[cut - 1] == ' ' || stem[cut - 1] == '.')) --cut;
        const char *base = stem;
        size_t base_length = cut;
        if (base_length == 0) {
            base = "photo";
            base_length = 5;
        }
        const int written = snprintf(out, size, "%.*s-%013llu.bin",
                                     static_cast<int>(base_length), base,
                                     static_cast<unsigned long long>(candidate));
        if (written < 0 || static_cast<size_t>(written) >= size) return ESP_ERR_INVALID_SIZE;
        if (!lumenfolio::storage::valid_frame_name(out)) continue;
        if (lumenfolio::storage::system_component_name(out)) continue;
        if (!frame_name_exists_in_folder_locked(kImageFolder, out)) return ESP_OK;
    }
    return ESP_FAIL;
}

esp_err_t unique_widget_instance_name_locked(WidgetKind kind, char *out, size_t size)
{
    if (kind != WidgetKind::memo && kind != WidgetKind::countdown) return ESP_ERR_INVALID_ARG;
    uint64_t seed = static_cast<uint64_t>(time(nullptr)) * 1000ULL;
    if (seed < 1000000000000ULL) seed = 1790000000000ULL;
    for (uint64_t candidate = seed; candidate < seed + 10000; ++candidate) {
        const int written = snprintf(out, size, "LF-%s-%013llu.bin", widget_kind_name(kind),
                                     static_cast<unsigned long long>(candidate));
        if (written < 0 || static_cast<size_t>(written) >= size) return ESP_ERR_INVALID_SIZE;
        if (!lumenfolio::storage::valid_frame_name(out)) continue;
        if (!frame_name_exists_in_folder_locked(kImageFolder, out)) return ESP_OK;
    }
    return ESP_FAIL;
}

/** @brief 迁移冲突时把源文件改到仍可寻址的名字；系统模板冲突优先保留用户内容。 */
esp_err_t move_legacy_file_locked(const char *source, const char *name,
                                  const char *target_folder, bool &moved)
{
    moved = false;
    char target[kFramePathBytes];
    esp_err_t err = ensure_folder(target_folder);
    if (err != ESP_OK) return err;
    err = frame_path_in_folder(target_folder, name, target, sizeof(target));
    if (err != ESP_OK) return err;
    struct stat target_info = {};
    if (stat(target, &target_info) != 0) {
        if (errno != ENOENT) return ESP_FAIL;
        if (rename(source, target) != 0) return ESP_FAIL;
        moved = true;
        return ESP_OK;
    }
    if (S_ISREG(target_info.st_mode) && files_equal_locked(source, target)) {
        if (unlink(source) != 0 && errno != ENOENT) return ESP_FAIL;
        moved = true;
        return ESP_OK;
    }

    const WidgetKind kind = widget_filename_kind(name);
    if (kind == WidgetKind::memo || kind == WidgetKind::countdown) {
        if (lumenfolio::storage::system_template_name(name)) {
            bool source_user = false;
            const esp_err_t inspect = component_has_user_data_locked(source, source_user);
            if (inspect != ESP_OK) source_user = true;
            if (!source_user) {
                if (unlink(source) != 0 && errno != ENOENT) return ESP_FAIL;
                moved = true;
                return ESP_OK;
            }
        }
        char unique[BOARD_SD_FRAME_NAME_BYTES] = {};
        err = unique_widget_instance_name_locked(kind, unique, sizeof(unique));
        if (err != ESP_OK) return err;
        char unique_path[kFramePathBytes];
        err = frame_path_in_folder(kImageFolder, unique, unique_path, sizeof(unique_path));
        if (err != ESP_OK) return err;
        if (rename(source, unique_path) != 0) return ESP_FAIL;
        moved = true;
        ESP_LOGW(kTag, "迁移冲突，已把 %s 改名为 %s", name, unique);
        return ESP_OK;
    }
    if (lumenfolio::storage::same_name(name, kMemoName) ||
        lumenfolio::storage::same_name(name, kCountdownName)) {
        const WidgetKind template_kind = lumenfolio::storage::same_name(name, kMemoName)
                                             ? WidgetKind::memo : WidgetKind::countdown;
        char unique[BOARD_SD_FRAME_NAME_BYTES] = {};
        err = unique_widget_instance_name_locked(template_kind, unique, sizeof(unique));
        if (err != ESP_OK) return err;
        char unique_path[kFramePathBytes];
        err = frame_path_in_folder(kImageFolder, unique, unique_path, sizeof(unique_path));
        if (err != ESP_OK) return err;
        if (rename(source, unique_path) != 0) return ESP_FAIL;
        moved = true;
        ESP_LOGW(kTag, "模板名冲突，已把用户组件 %s 改名为 %s", name, unique);
        return ESP_OK;
    }
    if (lumenfolio::storage::same_name(name, kCalendarName) ||
        lumenfolio::storage::same_name(name, kWeatherName)) {
        const bool weather = lumenfolio::storage::same_name(name, kWeatherName);
        const bool target_blank = weather
                                      ? canonical_blank_matches_locked(kWeatherName, true, WidgetKind::none)
                                      : canonical_blank_matches_locked(kCalendarName, false, WidgetKind::calendar);
        bool source_user = false;
        if (weather) {
            source_user = !file_matches_canonical_blank_locked(
                source, kWeatherName, true, WidgetKind::none);
        } else {
            const esp_err_t inspect = component_has_user_data_locked(source, source_user);
            if (inspect != ESP_OK) source_user = true;
        }
        if (target_blank && source_user && !valid_frame_file_locked(source, name)) {
            char unique[BOARD_SD_FRAME_NAME_BYTES] = {};
            err = unique_legacy_component_photo_name_locked(name, unique, sizeof(unique));
            if (err != ESP_OK) return err;
            char unique_path[kFramePathBytes];
            err = frame_path_in_folder(kImageFolder, unique, unique_path, sizeof(unique_path));
            if (err != ESP_OK) return err;
            if (rename(source, unique_path) != 0) return ESP_FAIL;
            moved = true;
            ESP_LOGW(kTag, "旧文件损坏，已保留为 %s", unique);
            return ESP_OK;
        }
        if (target_blank && source_user) {
            char backup[kFramePathBytes + 8];
            snprintf(backup, sizeof(backup), "%s.bak", target);
            unlink(backup);
            if (rename(target, backup) != 0) return ESP_FAIL;
            if (rename(source, target) != 0) {
                rename(backup, target);
                return ESP_FAIL;
            }
            unlink(backup);
            moved = true;
            ESP_LOGI(kTag, "系统模板冲突，已保留用户内容：%s", name);
            return ESP_OK;
        }
        if (!source_user) {
            if (unlink(source) != 0 && errno != ENOENT) return ESP_FAIL;
            moved = true;
            return ESP_OK;
        }
        // 目标已有用户内容时，把旧根目录里的另一份用户内容保留为 image/ 下可见的普通照片。
        char unique[BOARD_SD_FRAME_NAME_BYTES] = {};
        err = unique_legacy_component_photo_name_locked(name, unique, sizeof(unique));
        if (err != ESP_OK) return err;
        char unique_path[kFramePathBytes];
        err = frame_path_in_folder(kImageFolder, unique, unique_path, sizeof(unique_path));
        if (err != ESP_OK) return err;
        if (rename(source, unique_path) != 0) return ESP_FAIL;
        moved = true;
        ESP_LOGW(kTag, "系统模板冲突，已把旧文件保留为 %s", unique);
        return ESP_OK;
    }

    char unique[BOARD_SD_FRAME_NAME_BYTES] = {};
    err = unique_photo_name_locked(target_folder, name, unique, sizeof(unique));
    if (err != ESP_OK) return err;
    char unique_path[kFramePathBytes];
    err = frame_path_in_folder(target_folder, unique, unique_path, sizeof(unique_path));
    if (err != ESP_OK) return err;
    if (rename(source, unique_path) != 0) return ESP_FAIL;
    moved = true;
    ESP_LOGW(kTag, "迁移冲突，已把 %s 改名为 %s", name, unique);
    return ESP_OK;
}

const char *migration_folder(const char *name)
{
    if (legacy_image_file(name)) return kImageFolder;
    if (legacy_system_file(name)) return kSystemFolder;
    if (lumenfolio::storage::system_template_name(name)) return kSystemFolder;
    const size_t length = strlen(name);
    if (length > 8 && strcmp(name + length - 8, ".bin.bak") == 0) {
        char base[BOARD_SD_FRAME_NAME_BYTES] = {};
        const size_t base_length = length - 4;
        if (base_length < sizeof(base)) {
            memcpy(base, name, base_length);
            return frame_folder(base);
        }
    }
    return frame_folder(name);
}

esp_err_t cleanup_system_folder_locked();
esp_err_t ensure_canonical_templates_locked();

/** @brief 移除空的恢复出厂事务目录；非空目录保留，避免打断可回滚事务。 */
esp_err_t remove_empty_reset_directories_locked()
{
    for (const char *folder : {kResetComponents, kResetStaging}) {
        if (rmdir(folder) != 0 && errno != ENOENT && errno != ENOTEMPTY) {
            ESP_LOGW(kTag, "无法移除空的恢复出厂目录：%s (%d)", folder, errno);
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

/** @brief 恢复出厂事务未完成时，挂载阶段不整理目录，避免打断可回滚状态。 */
bool reset_transaction_present_locked()
{
    for (const char *folder : {kResetComponents, kResetStaging}) {
        DIR *dir = opendir(folder);
        if (dir == nullptr) continue;
        bool nonempty = false;
        for (;;) {
            const struct dirent *entry = readdir(dir);
            if (entry == nullptr) break;
            if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
                nonempty = true;
                break;
            }
        }
        closedir(dir);
        if (nonempty) return true;
    }
    return false;
}

/** @brief 把旧根目录的帧和系统临时文件迁入 image/ 或 LumenFolio/，不覆盖不同内容。 */
esp_err_t migrate_legacy_frames_locked()
{
    if (reset_transaction_present_locked()) {
        ESP_LOGW(kTag, "恢复出厂事务尚未完成，跳过目录整理");
        return ESP_OK;
    }
    esp_err_t err = ensure_folder(kSystemFolder);
    if (err == ESP_OK) err = ensure_folder(kImageFolder);
    if (err != ESP_OK) return err;

    DIR *root = opendir(BOARD_SD_MOUNT_POINT);
    if (root == nullptr) return ESP_FAIL;
    size_t count = 0;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(root);
        if (entry == nullptr) {
            if (errno != 0) {
                closedir(root);
                return ESP_FAIL;
            }
            break;
        }
        if (entry->d_type != DT_REG || !legacy_migration_name(entry->d_name)) continue;
        ++count;
    }
    closedir(root);
    if (count == 0) {
        err = cleanup_system_folder_locked();
        if (err == ESP_OK) err = remove_empty_reset_directories_locked();
        return err;
    }
    auto *names = static_cast<char (*)[BOARD_SD_FRAME_NAME_BYTES]>(
        heap_caps_calloc(count, BOARD_SD_FRAME_NAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (names == nullptr) return ESP_ERR_NO_MEM;

    root = opendir(BOARD_SD_MOUNT_POINT);
    if (root == nullptr) {
        heap_caps_free(names);
        return ESP_FAIL;
    }
    size_t used = 0;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(root);
        if (entry == nullptr) {
            if (errno != 0) err = ESP_FAIL;
            break;
        }
        if (entry->d_type != DT_REG || !legacy_migration_name(entry->d_name)) continue;
        if (used >= count) {
            err = ESP_FAIL;
            break;
        }
        strlcpy(names[used++], entry->d_name, BOARD_SD_FRAME_NAME_BYTES);
    }
    closedir(root);
    if (err != ESP_OK) {
        heap_caps_free(names);
        return err;
    }

    bool incomplete = false;
    for (size_t index = 0; index < used; ++index) {
        const char *name = names[index];
        const char *folder = migration_folder(name);
        char source[kFramePathBytes];
        err = frame_path_in_folder(BOARD_SD_MOUNT_POINT, name, source, sizeof(source));
        if (err != ESP_OK) break;
        struct stat source_info = {};
        if (stat(source, &source_info) != 0) continue;
        bool moved = false;
        err = move_legacy_file_locked(source, name, folder, moved);
        if (err != ESP_OK) {
            ESP_LOGW(kTag, "旧根目录文件迁移失败，保留原文件：%s", name);
            incomplete = true;
            err = ESP_OK;
        }
    }
    heap_caps_free(names);
    if (err == ESP_OK) err = cleanup_system_folder_locked();
    if (err == ESP_OK) err = remove_empty_reset_directories_locked();
    if (err == ESP_OK && incomplete) err = ESP_FAIL;
    return err;
}

esp_err_t open_browse_path(const char *path, FILE *&file, size_t &size,
                           board_sd_frame_revision *revision);

bool valid_frame_file_locked(const char *path, const char *name)
{
    FILE *file = nullptr;
    size_t frame_bytes = 0;
    if (open_browse_path(path, file, frame_bytes, nullptr) != ESP_OK) return false;
    struct stat info = {};
    const bool stat_ok = stat(path, &info) == 0 && S_ISREG(info.st_mode);
    const size_t total = stat_ok ? static_cast<size_t>(info.st_size) : 0;
    if (lumenfolio::storage::same_name(name, kWeatherName)) {
        fclose(file);
        return stat_ok && total >= frame_bytes;
    }
    const bool component = lumenfolio::storage::system_component_name(name) ||
                           widget_filename_kind(name) != WidgetKind::none;
    if (!component) {
        fclose(file);
        return true;
    }
    auto *data = static_cast<uint8_t *>(heap_caps_malloc(kWidgetLimit + 1, MALLOC_CAP_SPIRAM));
    const size_t tail = data ? widget_read(file, name, data) : 0;
    heap_caps_free(data);
    fclose(file);
    if (tail != 0) return true;
    return stat_ok && total == frame_bytes && lumenfolio::storage::system_template_name(name);
}

/** @brief 挂载后恢复组件原子替换遗留的 .bin.bak 与 .upload.tmp；只采用通过结构校验的文件。 */
void recover_component_backups_locked()
{
    for (const char *folder : kFrameDirs) {
        DIR *dir = opendir(folder);
        if (dir == nullptr) continue;
        for (;;) {
            errno = 0;
            const struct dirent *entry = readdir(dir);
            if (entry == nullptr) break;
            const char *name = entry->d_name;
            const size_t length = strlen(name);
            if (strcmp(name, "weather.bak") == 0 || strcmp(name, "weather.tmp") == 0) {
                char source[kFramePathBytes];
                char target[kFramePathBytes];
                const char *target_folder = frame_folder(kWeatherName);
                if (frame_path_in_folder(folder, name, source, sizeof(source)) != ESP_OK ||
                    ensure_folder(target_folder) != ESP_OK ||
                    frame_path_in_folder(target_folder, kWeatherName, target, sizeof(target)) != ESP_OK) {
                    continue;
                }
                if (!valid_frame_file_locked(source, kWeatherName)) continue;
                struct stat info = {};
                if (stat(target, &info) != 0 && errno == ENOENT) {
                    rename(source, target);
                } else if (S_ISREG(info.st_mode)) {
                    bool keep_target = valid_frame_file_locked(target, kWeatherName);
                    if (keep_target &&
                        file_matches_canonical_blank_locked(target, kWeatherName, true, WidgetKind::none) &&
                        !file_matches_canonical_blank_locked(source, kWeatherName, true, WidgetKind::none)) {
                        keep_target = false;
                    }
                    if (keep_target) {
                        unlink(source);
                    } else {
                        unlink(target);
                        rename(source, target);
                    }
                }
                continue;
            }
            const bool backup_suffix = length > 8 && strcmp(name + length - 8, ".bin.bak") == 0;
            const bool temp_suffix = length > 11 && strcmp(name + length - 11, ".upload.tmp") == 0;
            if (!backup_suffix && !temp_suffix) continue;
            char target_name[BOARD_SD_FRAME_NAME_BYTES] = {};
            const size_t target_length = length - (backup_suffix ? 4 : 11);
            if (target_length == 0 || target_length >= sizeof(target_name)) continue;
            memcpy(target_name, name, target_length);
            target_name[target_length] = '\0';
            if (!lumenfolio::storage::valid_frame_name(target_name)) continue;
            char source[kFramePathBytes];
            char target[kFramePathBytes];
            if (frame_path_in_folder(folder, name, source, sizeof(source)) != ESP_OK) continue;
            const char *target_folder = frame_folder(target_name);
            if (ensure_folder(target_folder) != ESP_OK) continue;
            if (frame_path_in_folder(target_folder, target_name, target, sizeof(target)) != ESP_OK) continue;
            if (!valid_frame_file_locked(source, target_name)) continue;
            struct stat info = {};
            if (stat(target, &info) != 0 && errno == ENOENT) {
                rename(source, target);
            } else if (S_ISREG(info.st_mode)) {
                bool keep_target = valid_frame_file_locked(target, target_name);
                if (keep_target && lumenfolio::storage::system_template_name(target_name)) {
                    bool target_blank = false;
                    bool source_blank = false;
                    if (lumenfolio::storage::same_name(target_name, kWeatherName)) {
                        target_blank = file_matches_canonical_blank_locked(
                            target, target_name, true, WidgetKind::none);
                        source_blank = file_matches_canonical_blank_locked(
                            source, target_name, true, WidgetKind::none);
                    } else {
                        const WidgetKind kind = widget_filename_kind(target_name);
                        target_blank = file_matches_canonical_blank_locked(
                            target, target_name, false, kind);
                        source_blank = file_matches_canonical_blank_locked(
                            source, target_name, false, kind);
                    }
                    if (target_blank && !source_blank) keep_target = false;
                }
                if (keep_target) {
                    unlink(source);
                } else {
                    unlink(target);
                    rename(source, target);
                }
            }
        }
        closedir(dir);
    }
}

bool system_config_name(const char *name)
{
    return strcmp(name, "playlist.json") == 0 || strcmp(name, "weather.cache") == 0 ||
           strcmp(name, "weather.city") == 0 || strcmp(name, "weather.city2") == 0;
}

bool valid_system_file_locked(const char *path, const char *name)
{
    struct stat info = {};
    if (stat(path, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0) return false;
    const size_t expected = static_cast<size_t>(info.st_size);
    if (strcmp(name, "weather.city") == 0 || strcmp(name, "weather.city2") == 0) {
        if (expected != kWeatherCityBitmapBytes) return false;
        auto *bytes = static_cast<uint8_t *>(
            heap_caps_malloc(kWeatherCityBitmapBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!bytes) return false;
        FILE *file = fopen(path, "rb");
        if (!file) {
            heap_caps_free(bytes);
            return false;
        }
        const size_t size = fread(bytes, 1, kWeatherCityBitmapBytes, file);
        const bool complete = fgetc(file) == EOF && !ferror(file);
        fclose(file);
        const bool valid = size == kWeatherCityBitmapBytes && complete &&
                           weather_city_bitmap_crc(bytes, kWeatherCityBitmapBytes) != 0;
        heap_caps_free(bytes);
        return valid;
    }
    if (strcmp(name, "playlist.json") == 0) {
        if (expected > 32768) return false;
        auto *buf = static_cast<char *>(
            heap_caps_malloc(expected + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!buf) return false;
        FILE *file = fopen(path, "rb");
        if (!file) {
            heap_caps_free(buf);
            return false;
        }
        const size_t size = fread(buf, 1, expected, file);
        const bool complete = fgetc(file) == EOF && !ferror(file);
        fclose(file);
        if (size != expected || !complete) {
            heap_caps_free(buf);
            return false;
        }
        buf[size] = '\0';
        const bool valid = playlist_json_valid(buf, size);
        heap_caps_free(buf);
        return valid;
    }
    if (strcmp(name, "weather.cache") == 0) {
        if (expected > 4096) return false;
        auto *buf = static_cast<uint8_t *>(
            heap_caps_malloc(expected, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!buf) return false;
        FILE *file = fopen(path, "rb");
        if (!file) {
            heap_caps_free(buf);
            return false;
        }
        const size_t size = fread(buf, 1, expected, file);
        const bool complete = fgetc(file) == EOF && !ferror(file);
        fclose(file);
#ifdef LUMEN_STORAGE_HOST_TEST
        const uint32_t version = size >= 8
                                     ? static_cast<uint32_t>(buf[4]) |
                                           (static_cast<uint32_t>(buf[5]) << 8) |
                                           (static_cast<uint32_t>(buf[6]) << 16) |
                                           (static_cast<uint32_t>(buf[7]) << 24)
                                     : 0;
        const bool valid = size == expected && complete && version == 3;
#else
        const bool valid = size == expected && complete && weather_cache_valid(buf, size);
#endif
        heap_caps_free(buf);
        return valid;
    }
    return true;
}

/** @brief 挂载后处理系统配置的 .bak：目标有效则删除备份，目标缺失或损坏则恢复。 */
void recover_system_backups_locked()
{
    DIR *dir = opendir(kSystemFolder);
    if (dir == nullptr) return;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(dir);
        if (entry == nullptr) break;
        const char *name = entry->d_name;
        const size_t length = strlen(name);
        if (length <= 4 || strcmp(name + length - 4, ".bak") != 0) continue;
        char target_name[BOARD_SD_FRAME_NAME_BYTES] = {};
        if (length - 4 >= sizeof(target_name)) continue;
        memcpy(target_name, name, length - 4);
        target_name[length - 4] = '\0';
        if (!system_config_name(target_name)) continue;
        char backup[kFramePathBytes];
        char target[kFramePathBytes];
        if (frame_path_in_folder(kSystemFolder, name, backup, sizeof(backup)) != ESP_OK) continue;
        if (frame_path_in_folder(kSystemFolder, target_name, target, sizeof(target)) != ESP_OK) continue;
        const bool backup_valid = valid_system_file_locked(backup, target_name);
        struct stat info = {};
        if (stat(target, &info) != 0 && errno == ENOENT) {
            if (backup_valid) rename(backup, target);
        } else if (S_ISREG(info.st_mode)) {
            if (valid_system_file_locked(target, target_name)) {
                unlink(backup);
            } else if (backup_valid) {
                unlink(target);
                rename(backup, target);
            }
        }
    }
    closedir(dir);
}

}  // namespace

esp_err_t board_sd_card_identity(board_sd_card_id &identity)
{
    std::lock_guard lock(s_sd_mutex);
    return capture_card_identity_locked(s_card.load(), identity)
               ? ESP_OK
               : ESP_ERR_INVALID_STATE;
}

bool board_sd_card_matches(const board_sd_card_id &identity)
{
    std::lock_guard lock(s_sd_mutex);
    return card_matches_locked(identity);
}

#ifdef LUMEN_STORAGE_HOST_TEST
namespace {
sdmmc_card_t s_host_card = {};
}

void board_sd_test_set_card_identity(const board_sd_card_id &identity)
{
    std::lock_guard lock(s_sd_mutex);
    memset(&s_host_card, 0, sizeof(s_host_card));
    s_host_card.cid.mfg_id = static_cast<int>(identity.mfg_id);
    s_host_card.cid.oem_id = static_cast<int>(identity.oem_id);
    memcpy(s_host_card.cid.name, identity.name, sizeof(identity.name));
    s_host_card.cid.revision = static_cast<int>(identity.revision);
    s_host_card.cid.serial = static_cast<int>(identity.serial);
    s_host_card.cid.date = static_cast<int>(identity.date);
    s_card = &s_host_card;
}

void board_sd_test_clear_card()
{
    std::lock_guard lock(s_sd_mutex);
    s_card = nullptr;
}
#endif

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
    s_legacy_migration_incomplete = false;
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

    const esp_err_t migrate_err = migrate_legacy_frames_locked();
    s_legacy_migration_incomplete = migrate_err != ESP_OK;
    if (migrate_err != ESP_OK) {
        ESP_LOGW(kTag, "旧根目录文件迁移未完成：%s，继续兼容根目录读取",
                 esp_err_to_name(migrate_err));
    }
    // FAT 覆盖需两次改名。掉电时优先保留已提交的文件，否则恢复最近一份有效组件。
    recover_component_backups_locked();
    recover_system_backups_locked();
    if (!reset_transaction_present_locked() && migrate_err == ESP_OK) {
        const esp_err_t template_err = ensure_canonical_templates_locked();
        if (template_err != ESP_OK) {
            ESP_LOGW(kTag, "系统模板补齐未完成：%s", esp_err_to_name(template_err));
        }
    }
    s_card = card;
    sdmmc_card_print_info(stdout, card);
    ESP_LOGI(kTag, "已挂载到 %s", BOARD_SD_MOUNT_POINT);
    return ESP_OK;
}

void board_sd_hotplug_init(uint32_t now_ms)
{
    std::lock_guard lock(s_hotplug_mutex);
    s_hotplug_ready = true;
    s_removal_pending = false;
    s_hotplug_candidate = board_sd_present();
    s_hotplug_stable = s_hotplug_candidate;
    s_hotplug_changed_at_ms = now_ms;
    s_hotplug_retry_at_ms = now_ms;
    s_hotplug_retry_ms = kHotplugRetryMinMs;
}

board_sd_hotplug_result board_sd_hotplug_tick(uint32_t now_ms, bool allow_storage)
{
    board_sd_hotplug_result result = {board_sd_hotplug_event::none, {}, ESP_OK};
    std::lock_guard lock(s_hotplug_mutex);
    if (!s_hotplug_ready) {
        s_hotplug_ready = true;
        s_hotplug_candidate = board_sd_present();
        s_hotplug_stable = s_hotplug_candidate;
        s_hotplug_changed_at_ms = now_ms;
        s_hotplug_retry_at_ms = now_ms;
        s_hotplug_retry_ms = kHotplugRetryMinMs;
        return result;
    }

    const bool raw = board_sd_present();
    if (raw != s_hotplug_candidate) {
        s_hotplug_candidate = raw;
        s_hotplug_changed_at_ms = now_ms;
        if (raw) {
            s_hotplug_retry_at_ms = now_ms;
            s_hotplug_retry_ms = kHotplugRetryMinMs;
        }
    }
    const uint32_t debounce_ms =
        s_hotplug_candidate ? kHotplugInsertDebounceMs : kHotplugRemoveDebounceMs;
    if (s_hotplug_candidate != s_hotplug_stable &&
        now_ms - s_hotplug_changed_at_ms >= debounce_ms) {
        s_hotplug_stable = s_hotplug_candidate;
        s_hotplug_changed_at_ms = now_ms;
        s_hotplug_retry_at_ms = now_ms;
        s_hotplug_retry_ms = kHotplugRetryMinMs;
    }

    // 忙期即使又插入了卡，也必须先释放旧 FAT 句柄。
    if (!s_hotplug_stable && s_card.load()) s_removal_pending = true;
    if (s_removal_pending && allow_storage) {
        s_removal_pending = false;
        if (board_sd_card_identity(result.card) != ESP_OK) result.card = {};
        result.error = board_sd_unmount();
        if (result.error == ESP_ERR_INVALID_STATE) result.error = ESP_OK;
        result.event = board_sd_hotplug_event::removed;
        ESP_LOGI(kTag, "检测到拔卡，已卸载文件系统；等待重新插入");
        return result;
    }

    if (!s_hotplug_stable || !s_hotplug_candidate || s_card.load() != nullptr || !allow_storage ||
        !time_reached(now_ms, s_hotplug_retry_at_ms)) {
        return result;
    }

    result.error = board_sd_mount();
    if (result.error == ESP_OK) {
        result.event = board_sd_hotplug_event::mounted;
        (void)board_sd_card_identity(result.card);
        s_hotplug_retry_ms = kHotplugRetryMinMs;
        s_hotplug_retry_at_ms = now_ms;
        ESP_LOGI(kTag, "检测到插卡，已自动重新挂载");
    } else {
        result.event = board_sd_hotplug_event::mount_failed;
        s_hotplug_retry_at_ms = now_ms + s_hotplug_retry_ms;
        s_hotplug_retry_ms = std::min<uint32_t>(kHotplugRetryMaxMs, s_hotplug_retry_ms * 2);
        ESP_LOGW(kTag, "插卡后自动挂载失败：%s，将在 %u ms 后重试",
                 esp_err_to_name(result.error), static_cast<unsigned>(s_hotplug_retry_at_ms - now_ms));
    }
    return result;
}

uint32_t board_sd_hotplug_wait_ms(uint32_t now_ms)
{
    std::lock_guard lock(s_hotplug_mutex);
    if (s_hotplug_candidate != s_hotplug_stable) {
        const uint32_t debounce = s_hotplug_candidate ? kHotplugInsertDebounceMs : kHotplugRemoveDebounceMs;
        const uint32_t elapsed = now_ms - s_hotplug_changed_at_ms;
        return elapsed < debounce ? debounce - elapsed : 1;
    }
    if (s_removal_pending) return 50;
    if (s_hotplug_stable && !s_card.load()) {
        return time_reached(now_ms, s_hotplug_retry_at_ms) ? 50 : s_hotplug_retry_at_ms - now_ms;
    }
    // 浅睡时错过 GPIO 边沿仍有低频兜底。
    return 5000;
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

bool path_in_folder(const char *path, const char *folder)
{
    const size_t length = strlen(folder);
    return strncmp(path, folder, length) == 0 && path[length] == '/';
}

const char *folder_for_path(const char *path)
{
    if (path_in_folder(path, kImageFolder)) return kImageFolder;
    if (path_in_folder(path, kSystemFolder)) return kSystemFolder;
    return BOARD_SD_MOUNT_POINT;
}

/** @brief 普通照片只允许位于 image/ 或迁移前的根目录。 */
esp_err_t photo_entry_path_locked(const char *name, char *path, size_t size, bool &found)
{
    found = false;
    esp_err_t err = frame_path_in_folder(kImageFolder, name, path, size);
    if (err != ESP_OK) return err;
    struct stat info = {};
    if (stat(path, &info) == 0) {
        found = S_ISREG(info.st_mode);
        return ESP_OK;
    }
    if (errno != ENOENT) return ESP_FAIL;
    err = frame_path_in_folder(BOARD_SD_MOUNT_POINT, name, path, size);
    if (err != ESP_OK) return err;
    if (stat(path, &info) == 0) {
        found = S_ISREG(info.st_mode);
        return ESP_OK;
    }
    return errno == ENOENT ? ESP_OK : ESP_FAIL;
}

/** @brief 在 image/ 与旧根目录中按 FAT 规则查找普通照片，并返回实际大小写。 */
esp_err_t find_photo_entry_locked(const char *name, char *actual_name, size_t actual_size,
                                  char *path, size_t path_size, bool &found)
{
    found = false;
    for (const char *folder : {kImageFolder, BOARD_SD_MOUNT_POINT}) {
        DIR *dir = opendir(folder);
        if (dir == nullptr) continue;
        for (;;) {
            errno = 0;
            const struct dirent *entry = readdir(dir);
            if (entry == nullptr) {
                const bool failed = errno != 0;
                closedir(dir);
                if (failed) return ESP_FAIL;
                break;
            }
            if (!frame_entry(entry) || !frame_entry_is_canonical(folder, entry->d_name) ||
                !lumenfolio::storage::same_name(entry->d_name, name)) {
                continue;
            }
            if (strlen(entry->d_name) >= actual_size) {
                closedir(dir);
                return ESP_ERR_INVALID_SIZE;
            }
            strlcpy(actual_name, entry->d_name, actual_size);
            const esp_err_t err = frame_path_in_folder(folder, entry->d_name, path, path_size);
            closedir(dir);
            if (err != ESP_OK) return err;
            found = true;
            return ESP_OK;
        }
    }
    return ESP_OK;
}

/** @brief name 为空指针时统计全目录，否则返回该名称在翻页顺序中的序号。 */
int count_or_find_frame(const char *name)
{
    int count = 0;
    bool found = name == nullptr;
    for (const char *folder : kFrameDirs) {
        DIR *dir = opendir(folder);
        if (dir == nullptr) continue;
        struct dirent *entry = nullptr;
        while ((entry = readdir(dir)) != nullptr) {
            if (!frame_entry(entry) || !frame_entry_is_canonical(folder, entry->d_name)) continue;
            const int order = name == nullptr ? -1
                                              : lumenfolio::storage::compare_name(entry->d_name, name);
            if (order < 0) ++count;
            if (order == 0) found = true;
        }
        closedir(dir);
    }
    return found ? count : -1;
}

bool name_before(const char *a, const char *b, bool reverse)
{
    const int order = lumenfolio::storage::compare_name(a, b);
    return reverse ? order > 0 : order < 0;
}

/** @brief 全目录扫描只保留游标之后最近的一批文件名，调用者持有 SD 锁。 */
int collect_after(const char *after, int limit, bool reverse = false)
{
    int count = 0;
    for (const char *folder : kFrameDirs) {
        DIR *dir = opendir(folder);
        if (dir == nullptr) continue;
        struct dirent *entry = nullptr;
        while ((entry = readdir(dir)) != nullptr) {
            const char *name = entry->d_name;
            if (!frame_entry(entry) || !frame_entry_is_canonical(folder, name) ||
                (*after && !name_before(after, name, reverse))) {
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
    }
    return count;
}

/**
 * @brief 扫图库与系统目录，把 .bin 文件名按字典序插入排序，返回个数。
 *
 * 插入排序而不是收完再排：目录项本来就不多，一遍下来直接有序。
 */
int collect_frames(board_sd_frame_names &names)
{
    int count = 0;
    for (const char *folder : kFrameDirs) {
        DIR *dir = opendir(folder);
        if (dir == nullptr) continue;
        struct dirent *entry = nullptr;
        while ((entry = readdir(dir)) != nullptr) {
            const char *name = entry->d_name;
            if (!frame_entry(entry) || !frame_entry_is_canonical(folder, name)) {
                continue;
            }
            if (count == BOARD_SD_MAX_FRAMES) {
                ESP_LOGW(kTag, "帧文件超过 %d 个，后面的忽略", BOARD_SD_MAX_FRAMES);
                break;
            }
            bool duplicate = false;
            for (int index = 0; index < count; ++index) {
                if (lumenfolio::storage::compare_name(names[index], name) == 0) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) continue;
            int at = count;
            while (at > 0 && lumenfolio::storage::compare_name(names[at - 1], name) > 0) {
                memcpy(names[at], names[at - 1], BOARD_SD_FRAME_NAME_BYTES);
                --at;
            }
            strcpy(names[at], name);
            ++count;
        }
        closedir(dir);
        if (count == BOARD_SD_MAX_FRAMES) break;
    }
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
    if (stat_info.st_size < static_cast<off_t>(EPD_FRAME_ZLIB_HEADER_BYTES)) {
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

/** @brief 读取组件尾部 JSON，判断是否包含用户内容；结构不合法时不删除。 */
esp_err_t component_has_user_data_locked(const char *path, bool &has_user_data)
{
    has_user_data = false;
    FILE *file = nullptr;
    size_t frame_bytes = 0;
    esp_err_t err = open_browse_path(path, file, frame_bytes);
    if (err != ESP_OK) return err;
    struct stat info = {};
    if (stat(path, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size < static_cast<off_t>(frame_bytes)) {
        fclose(file);
        return ESP_ERR_INVALID_RESPONSE;
    }
    const size_t total = static_cast<size_t>(info.st_size);
    const size_t tail_bytes = total - frame_bytes;
    if (tail_bytes == 0 || tail_bytes > kWidgetLimit) {
        fclose(file);
        return ESP_OK;
    }
    auto *tail = static_cast<uint8_t *>(
        heap_caps_malloc(tail_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (tail == nullptr) {
        fclose(file);
        return ESP_ERR_NO_MEM;
    }
    const bool read = fseek(file, static_cast<long>(frame_bytes), SEEK_SET) == 0 &&
                      fread(tail, 1, tail_bytes, file) == tail_bytes;
    fclose(file);
    if (!read) {
        heap_caps_free(tail);
        return ESP_FAIL;
    }
    WidgetPayloadInfo payload;
    if (!widget_payload_inspect(tail, tail_bytes, &payload)) {
        heap_caps_free(tail);
        return ESP_ERR_INVALID_RESPONSE;
    }
    has_user_data = payload.user_data;
    heap_caps_free(tail);
    return ESP_OK;
}

FILE *open_browse_frame(const char *name, size_t &size, board_sd_frame_revision *revision = nullptr)
{
    char path[kFramePathBytes];
    bool found = false;
    if (resolve_frame_path_locked(name, path, sizeof(path), found) != ESP_OK || !found) {
        return nullptr;
    }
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
    return ensure_folder(kSystemFolder);
}

esp_err_t ensure_image_folder()
{
    return ensure_folder(kImageFolder);
}

/** @brief 统计指定恢复事务目录条目；不存在时 entries=0。 */
esp_err_t reset_directory_entries(const char *directory, size_t &entries, bool &exists)
{
    entries = 0;
    exists = false;
    struct stat info = {};
    if (stat(directory, &info) != 0) {
        return errno == ENOENT ? ESP_OK : ESP_FAIL;
    }
    if (!S_ISDIR(info.st_mode)) return ESP_ERR_NOT_ALLOWED;
    exists = true;
    DIR *dir = opendir(directory);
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

esp_err_t reset_staging_entries(size_t &entries, bool &exists)
{
    return reset_directory_entries(kResetStaging, entries, exists);
}

esp_err_t prepare_reset_directory_locked(const char *directory, bool create, bool require_empty)
{
    bool exists = false;
    size_t entries = 0;
    esp_err_t err = reset_directory_entries(directory, entries, exists);
    if (err != ESP_OK) return err;
    if (require_empty && entries != 0) return ESP_ERR_NOT_ALLOWED;
    if (exists || !create) return ESP_OK;
    err = ensure_system_folder();
    if (err != ESP_OK) return err;
    if (make_directory(directory) == 0) return ESP_OK;
    return errno == EEXIST ? ESP_OK : ESP_FAIL;
}

esp_err_t prepare_reset_staging_locked(bool create, bool require_empty)
{
    return prepare_reset_directory_locked(kResetStaging, create, require_empty);
}

esp_err_t reset_component_path(const char *name, char *out, size_t size)
{
    const int written = snprintf(out, size, "%s/%s", kResetComponents, name);
    return written < 0 || static_cast<size_t>(written) >= size ? ESP_ERR_INVALID_SIZE : ESP_OK;
}

esp_err_t component_frame_path(const char *name, char *out, size_t size)
{
    bool found = false;
    const esp_err_t err = resolve_frame_path_locked(name, out, size, found);
    if (err != ESP_OK) return err;
    return found ? ESP_OK : write_frame_path_locked(name, out, size);
}

esp_err_t frame_write_path_locked(const char *name, char *out, size_t size)
{
    bool found = false;
    const esp_err_t err = resolve_frame_path_locked(name, out, size, found);
    if (err != ESP_OK) return err;
    return found ? ESP_OK : write_frame_path_locked(name, out, size);
}

esp_err_t reset_work_path(char *out, size_t size)
{
    const int written = snprintf(out, size, "%s/%s", kResetComponents, kResetWorkTempName);
    return written < 0 || static_cast<size_t>(written) >= size ? ESP_ERR_INVALID_SIZE : ESP_OK;
}

esp_err_t read_file_regular(const char *path, uint8_t *&bytes, size_t &size, size_t limit)
{
    bytes = nullptr;
    size = 0;
    struct stat info = {};
    if (stat(path, &info) != 0) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    if (!S_ISREG(info.st_mode) || info.st_size < 0) return ESP_ERR_NOT_ALLOWED;
    if (static_cast<uint64_t>(info.st_size) > limit || info.st_size == 0) {
        return ESP_ERR_INVALID_SIZE;
    }
    const size_t expected = static_cast<size_t>(info.st_size);
    bytes = static_cast<uint8_t *>(heap_caps_malloc(expected, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (bytes == nullptr) return ESP_ERR_NO_MEM;
    FILE *file = fopen(path, "rb");
    if (file == nullptr) {
        heap_caps_free(bytes);
        bytes = nullptr;
        return ESP_FAIL;
    }
    const bool read = fread(bytes, 1, expected, file) == expected;
    const bool complete = fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if (!read || !complete) {
        heap_caps_free(bytes);
        bytes = nullptr;
        return ESP_FAIL;
    }
    size = expected;
    return ESP_OK;
}

esp_err_t write_file_synced(const char *path, const uint8_t *bytes, size_t size)
{
    FILE *file = fopen(path, "wb");
    if (file == nullptr) return errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    const bool written = size == 0 || fwrite(bytes, 1, size, file) == size;
    const bool synced = written && sync_file(file);
    const bool closed = fclose(file) == 0;
    if (!written || !synced || !closed) {
        unlink(path);
        return errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t root_file_matches(const char *path, const uint8_t *bytes, size_t size, bool &matches)
{
    matches = false;
    struct stat info = {};
    if (stat(path, &info) != 0) return errno == ENOENT ? ESP_OK : ESP_FAIL;
    if (!S_ISREG(info.st_mode) || info.st_size < 0 ||
        static_cast<size_t>(info.st_size) != size) {
        return ESP_OK;
    }
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return errno == ENOENT ? ESP_OK : ESP_FAIL;
    uint8_t chunk[512];
    size_t offset = 0;
    bool equal = true;
    while (offset < size) {
        const size_t want = std::min(sizeof(chunk), size - offset);
        if (fread(chunk, 1, want, file) != want || memcmp(chunk, bytes + offset, want) != 0) {
            equal = false;
            break;
        }
        offset += want;
    }
    if (equal && fgetc(file) != EOF) equal = false;
    if (ferror(file)) equal = false;
    fclose(file);
    matches = equal;
    return ESP_OK;
}

/**
 * @brief 在 SD 锁内将组件文件原子替换为指定字节。
 * @note 先完整写入事务目录内的临时文件并同步；替换窗口依赖恢复标记在重启后重做。
 */
esp_err_t replace_root_file_locked(const char *name, const uint8_t *bytes, size_t size,
                                   const char *before_replace_point,
                                   const char *after_replace_point)
{
    char work[sizeof(kResetComponents) + sizeof(kResetWorkTempName) + 2];
    esp_err_t err = reset_work_path(work, sizeof(work));
    if (err != ESP_OK) return err;
    err = write_file_synced(work, bytes, size);
    if (err != ESP_OK) return err;

    char root[kFramePathBytes];
    err = write_frame_path_locked(name, root, sizeof(root));
    if (err != ESP_OK) {
        unlink(work);
        return err;
    }
    struct stat info = {};
    if (stat(root, &info) == 0) {
        if (!S_ISREG(info.st_mode)) {
            unlink(work);
            return ESP_ERR_NOT_ALLOWED;
        }
        if (LUMEN_STORAGE_FAIL_POINT("factory.component_replace_unlink")) {
            unlink(work);
            return ESP_FAIL;
        }
        if (unlink(root) != 0) {
            const int unlink_errno = errno;
            unlink(work);
            if (unlink_errno != ENOENT) return ESP_FAIL;
        }
        LUMEN_STORAGE_FAULT_POINT("factory.component_after_unlink_root");
    } else if (errno != ENOENT) {
        unlink(work);
        return ESP_FAIL;
    }
    LUMEN_STORAGE_FAULT_POINT(before_replace_point);
    if (LUMEN_STORAGE_FAIL_POINT("factory.component_replace_move")) {
        unlink(work);
        return ESP_FAIL;
    }
    if (rename(work, root) != 0) {
        unlink(work);
        return errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    }
    LUMEN_STORAGE_FAULT_POINT(after_replace_point);
    return ESP_OK;
}

struct ResetRootList {
    char (*photos)[kFramePathBytes] = nullptr;
    char (*components)[kFramePathBytes] = nullptr;
    size_t photo_count = 0;
    size_t component_count = 0;
    size_t uncertain_count = 0;
};

const char *path_basename(const char *path)
{
    if (path == nullptr) return "";
    const char *slash = strrchr(path, '/');
    return slash == nullptr ? path : slash + 1;
}

void free_reset_root_list(ResetRootList &list)
{
    heap_caps_free(list.photos);
    heap_caps_free(list.components);
    list = {};
}

/**
 * @brief 只读扫描 image/、LumenFolio/ 与旧根目录并分类。
 * @note 调用者持有 s_sd_mutex。目录遍历期间绝不重命名或删除，避免 FATFS 迭代失效。
 */
esp_err_t scan_root_reset_locked(ResetRootList &list, bool collect_entries)
{
    free_reset_root_list(list);
    for (int pass = 0; pass < 2; ++pass) {
        esp_err_t err = ESP_OK;
        size_t photos = 0, components = 0, uncertain = 0;
        for (const char *folder : kFrameDirs) {
            DIR *dir = opendir(folder);
            if (dir == nullptr) continue;
            for (;;) {
                errno = 0;
                const struct dirent *entry = readdir(dir);
                if (entry == nullptr) {
                    if (errno != 0) err = ESP_FAIL;
                    break;
                }
                const char *name = entry->d_name;
                if (!frame_entry(entry) || !reset_entry_visible(folder, name)) continue;
                char path[kFramePathBytes];
                err = frame_path_in_folder(folder, name, path, sizeof(path));
                if (err != ESP_OK) break;
                ResetEntryScan scan;
                err = classify_reset_path(path, name, scan);
                if (err == ESP_ERR_NOT_FOUND) {
                    err = ESP_OK;
                    continue;
                }
                if (err != ESP_OK) break;
                if (strcmp(folder, kImageFolder) == 0 &&
                    scan.kind == lumenfolio::storage::ResetEntryKind::component) {
                    scan.kind = lumenfolio::storage::ResetEntryKind::ordinary_photo;
                } else if (strcmp(folder, kSystemFolder) == 0 &&
                           scan.kind == lumenfolio::storage::ResetEntryKind::component &&
                           !lumenfolio::storage::system_template_name(name)) {
                    scan.kind = lumenfolio::storage::ResetEntryKind::ordinary_photo;
                }
                if (strcmp(folder, BOARD_SD_MOUNT_POINT) == 0 &&
                    scan.kind == lumenfolio::storage::ResetEntryKind::component &&
                    frame_exists_in_folder(frame_folder(name), name)) {
                    // 目标目录已有同名组件时，旧根目录这份属于重复用户文件；
                    // 恢复出厂应删除它，而不是再次按组件名暂存造成冲突。
                    scan.kind = lumenfolio::storage::ResetEntryKind::ordinary_photo;
                }
                if (scan.kind == lumenfolio::storage::ResetEntryKind::ordinary_photo) {
                    if (pass == 1) {
                        if (photos >= list.photo_count) {
                            err = ESP_FAIL;
                            break;
                        }
                        strlcpy(list.photos[photos], path, kFramePathBytes);
                    }
                    ++photos;
                } else if (scan.kind == lumenfolio::storage::ResetEntryKind::component) {
                    if (pass == 1) {
                        if (components >= list.component_count) {
                            err = ESP_FAIL;
                            break;
                        }
                        strlcpy(list.components[components], path, kFramePathBytes);
                    }
                    ++components;
                } else if (scan.kind == lumenfolio::storage::ResetEntryKind::uncertain) {
                    if (pass == 0 && uncertain < kResetLogNames) {
                        ESP_LOGW(kTag, "恢复出厂保留无法确认的文件：%s", name);
                    }
                    ++uncertain;
                }
            }
            closedir(dir);
            if (err != ESP_OK) break;
        }
        if (err != ESP_OK) {
            free_reset_root_list(list);
            return err;
        }
        if (pass == 0) {
            list.photo_count = photos;
            list.component_count = components;
            list.uncertain_count = uncertain;
            if (!collect_entries || (photos == 0 && components == 0)) return ESP_OK;
            if (photos > SIZE_MAX / sizeof(list.photos[0]) ||
                components > SIZE_MAX / sizeof(list.components[0])) {
                return ESP_ERR_NO_MEM;
            }
            if (photos != 0) {
                list.photos = static_cast<char (*)[kFramePathBytes]>(
                    heap_caps_calloc(photos, sizeof(list.photos[0]),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (list.photos == nullptr) return ESP_ERR_NO_MEM;
            }
            if (components != 0) {
                list.components = static_cast<char (*)[kFramePathBytes]>(
                    heap_caps_calloc(components, sizeof(list.components[0]),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (list.components == nullptr) {
                    free_reset_root_list(list);
                    return ESP_ERR_NO_MEM;
                }
            }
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
        char target[kFramePathBytes];
        snprintf(source, sizeof(source), "%s/%s", kResetStaging, name);
        err = ensure_image_folder();
        if (err == ESP_OK) err = frame_path_in_folder(kImageFolder, name, target, sizeof(target));
        if (err != ESP_OK) break;
        ResetEntryScan scan;
        err = classify_reset_path(source, name, scan);
        if (err != ESP_OK) break;
        if (scan.kind != lumenfolio::storage::ResetEntryKind::ordinary_photo) {
            ESP_LOGW(kTag, "暂存区存在无法确认的文件，保留原样：%s", name);
            err = ESP_ERR_NOT_ALLOWED;
            break;
        }
        struct stat target_info = {};
        if (stat(target, &target_info) == 0) {
            char unique[BOARD_SD_FRAME_NAME_BYTES] = {};
            err = unique_photo_name_locked(kImageFolder, name, unique, sizeof(unique));
            if (err != ESP_OK) break;
            err = frame_path_in_folder(kImageFolder, unique, target, sizeof(target));
            if (err != ESP_OK) break;
        } else if (errno != ENOENT) {
            err = ESP_FAIL;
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

const ResetCacheFile *reset_cache_by_backup_name(const char *name)
{
    if (name == nullptr) return nullptr;
    for (const auto &entry : kResetCacheFiles) {
        if (strcmp(entry.backup_name, name) == 0) return &entry;
    }
    return nullptr;
}

esp_err_t remove_weather_cache_locked()
{
    esp_err_t err = ESP_OK;
    for (const auto &entry : kResetCacheFiles) {
        if (!entry.transient_cache) continue;
        if (unlink(entry.path) != 0 && errno != ENOENT) err = ESP_FAIL;
    }
    return err;
}

esp_err_t first_reset_directory_entry(const char *directory, char *name, size_t size, bool &found)
{
    found = false;
    DIR *dir = opendir(directory);
    if (dir == nullptr) return errno == ENOENT ? ESP_OK : ESP_FAIL;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(dir);
        if (entry == nullptr) {
            const bool failed = errno != 0;
            closedir(dir);
            return failed ? ESP_FAIL : ESP_OK;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        if (strlen(entry->d_name) >= size) {
            closedir(dir);
            return ESP_ERR_INVALID_SIZE;
        }
        strlcpy(name, entry->d_name, size);
        found = true;
        closedir(dir);
        return ESP_OK;
    }
}

esp_err_t build_component_blank_from_path(const char *path, const char *name, uint8_t *&blank,
                                          size_t &blank_size)
{
    blank = nullptr;
    blank_size = 0;
    uint8_t *source = nullptr;
    size_t source_size = 0;
    esp_err_t err = read_file_regular(path, source, source_size, kBlankComponentMaxBytes);
    if (err != ESP_OK) return err;
    auto *desired = static_cast<uint8_t *>(
        heap_caps_malloc(kBlankComponentMaxBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (desired == nullptr) {
        heap_caps_free(source);
        return ESP_ERR_NO_MEM;
    }
    const bool built = build_blank_component(source, source_size, name, desired,
                                             kBlankComponentMaxBytes, blank_size);
    heap_caps_free(source);
    if (!built || blank_size == 0) {
        heap_caps_free(desired);
        return ESP_ERR_INVALID_RESPONSE;
    }
    blank = desired;
    return ESP_OK;
}

esp_err_t stage_component_locked(const char *name, bool keep_backup)
{
    char root[kFramePathBytes];
    char backup[sizeof(kResetComponents) + BOARD_SD_FRAME_NAME_BYTES];
    esp_err_t err = component_frame_path(name, root, sizeof(root));
    if (err != ESP_OK) return err;
    err = reset_component_path(name, backup, sizeof(backup));
    if (err != ESP_OK) return err;

    uint8_t *blank = nullptr;
    size_t blank_size = 0;
    err = build_component_blank_from_path(root, name, blank, blank_size);
    if (err != ESP_OK) return err;
    bool canonical = false;
    err = root_file_matches(root, blank, blank_size, canonical);
    if (err != ESP_OK) {
        heap_caps_free(blank);
        return err;
    }
    if (canonical) {
        heap_caps_free(blank);
        return ESP_OK;
    }

    err = prepare_reset_directory_locked(kResetComponents, true, false);
    struct stat backup_info = {};
    if (err == ESP_OK && (stat(backup, &backup_info) == 0 || errno != ENOENT)) {
        err = ESP_ERR_NOT_ALLOWED;
    }
    char work[sizeof(kResetComponents) + sizeof(kResetWorkTempName) + 2];
    if (err == ESP_OK) err = reset_work_path(work, sizeof(work));
    if (err == ESP_OK) err = write_file_synced(work, blank, blank_size);
    heap_caps_free(blank);
    if (err != ESP_OK) return err;

    LUMEN_STORAGE_FAULT_POINT("factory.component_stage_before_move");
    if (LUMEN_STORAGE_FAIL_POINT("factory.component_stage_move")) {
        unlink(work);
        return ESP_FAIL;
    }
    if (rename(root, backup) != 0) {
        const int rename_errno = errno;
        unlink(work);
        return rename_errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    LUMEN_STORAGE_FAULT_POINT("factory.component_stage_after_move");

    LUMEN_STORAGE_FAULT_POINT("factory.component_before_replace");
    if (LUMEN_STORAGE_FAIL_POINT("factory.component_replace_move")) {
        unlink(work);
        return ESP_FAIL;
    }
    if (rename(work, root) != 0) {
        unlink(work);
        return ESP_FAIL;
    }
    LUMEN_STORAGE_FAULT_POINT("factory.component_after_replace");

    bool verified = false;
    uint8_t *expected = nullptr;
    size_t expected_size = 0;
    err = build_component_blank_from_path(backup, name, expected, expected_size);
    if (err == ESP_OK) err = root_file_matches(root, expected, expected_size, verified);
    heap_caps_free(expected);
    if (err != ESP_OK || !verified) return err == ESP_OK ? ESP_ERR_INVALID_CRC : err;
    if (!keep_backup) {
        if (unlink(backup) != 0) return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t normalize_component_backup_locked(const char *name)
{
    char backup[sizeof(kResetComponents) + BOARD_SD_FRAME_NAME_BYTES];
    esp_err_t err = reset_component_path(name, backup, sizeof(backup));
    if (err != ESP_OK) return err;

    uint8_t *blank = nullptr;
    size_t blank_size = 0;
    err = build_component_blank_from_path(backup, name, blank, blank_size);
    if (err != ESP_OK) return err;
    char root[kFramePathBytes];
    err = component_frame_path(name, root, sizeof(root));
    bool matches = false;
    if (err == ESP_OK) err = root_file_matches(root, blank, blank_size, matches);
    if (err == ESP_OK && !matches) {
        err = replace_root_file_locked(name, blank, blank_size,
                                       "factory.resume_component_before_replace",
                                       "factory.resume_component_after_replace");
    }
    if (err == ESP_OK) {
        matches = false;
        err = root_file_matches(root, blank, blank_size, matches);
        if (err == ESP_OK && !matches) err = ESP_ERR_INVALID_CRC;
    }
    heap_caps_free(blank);
    if (err != ESP_OK) return err;
    LUMEN_STORAGE_FAULT_POINT("factory.resume_component_before_backup_remove");
    if (unlink(backup) != 0) return errno == ENOENT ? ESP_OK : ESP_FAIL;
    LUMEN_STORAGE_FAULT_POINT("factory.resume_component_after_backup_remove");
    return ESP_OK;
}

esp_err_t restore_component_backup_locked(const char *name)
{
    char backup[sizeof(kResetComponents) + BOARD_SD_FRAME_NAME_BYTES];
    esp_err_t err = reset_component_path(name, backup, sizeof(backup));
    if (err != ESP_OK) return err;
    uint8_t *original = nullptr;
    size_t original_size = 0;
    err = read_file_regular(backup, original, original_size, kBlankComponentMaxBytes);
    if (err != ESP_OK) return err;
    char root[kFramePathBytes];
    err = component_frame_path(name, root, sizeof(root));
    bool matches = false;
    if (err == ESP_OK) err = root_file_matches(root, original, original_size, matches);
    if (err == ESP_OK && !matches) {
        err = replace_root_file_locked(name, original, original_size,
                                       "factory.rollback_component_before_replace",
                                       "factory.rollback_component_after_replace");
    }
    if (err == ESP_OK) {
        matches = false;
        err = root_file_matches(root, original, original_size, matches);
        if (err == ESP_OK && !matches) err = ESP_ERR_INVALID_CRC;
    }
    heap_caps_free(original);
    if (err != ESP_OK) return err;
    if (unlink(backup) != 0 && errno != ENOENT) return ESP_FAIL;
    return ESP_OK;
}

esp_err_t restore_cache_backup_locked(const ResetCacheFile &cache)
{
    char backup[sizeof(kResetComponents) + 64];
    const int written = snprintf(backup, sizeof(backup), "%s/%s", kResetComponents, cache.backup_name);
    if (written < 0 || static_cast<size_t>(written) >= sizeof(backup)) return ESP_ERR_INVALID_SIZE;
    struct stat info = {};
    if (stat(cache.path, &info) == 0) {
        if (!S_ISREG(info.st_mode)) return ESP_ERR_NOT_ALLOWED;
        if (unlink(cache.path) != 0) return ESP_FAIL;
    } else if (errno != ENOENT) {
        return ESP_FAIL;
    }
    if (rename(backup, cache.path) != 0) return ESP_FAIL;
    return ESP_OK;
}

[[maybe_unused]] esp_err_t rollback_component_transaction_locked()
{
    bool exists = false;
    size_t entries = 0;
    esp_err_t err = reset_directory_entries(kResetComponents, entries, exists);
    if (err != ESP_OK || !exists) return err;
    while (err == ESP_OK) {
        char name[256] = {};
        bool found = false;
        err = first_reset_directory_entry(kResetComponents, name, sizeof(name), found);
        if (err != ESP_OK || !found) break;
        if (strcmp(name, kResetWorkTempName) == 0) {
            char work[sizeof(kResetComponents) + sizeof(kResetWorkTempName) + 2];
            err = reset_work_path(work, sizeof(work));
            if (err == ESP_OK && unlink(work) != 0 && errno != ENOENT) err = ESP_FAIL;
            continue;
        }
        if (const auto *cache = reset_cache_by_backup_name(name)) {
            err = restore_cache_backup_locked(*cache);
            continue;
        }
        if (has_bin_suffix(name)) {
            char backup[sizeof(kResetComponents) + 256];
            snprintf(backup, sizeof(backup), "%s/%s", kResetComponents, name);
            ResetEntryScan scan;
            err = classify_reset_path(backup, name, scan);
            if (err == ESP_OK && scan.kind == lumenfolio::storage::ResetEntryKind::component) {
                err = restore_component_backup_locked(name);
                continue;
            }
        }
        err = ESP_ERR_NOT_ALLOWED;
    }
    if (err == ESP_OK && rmdir(kResetComponents) != 0 && errno != ENOENT) err = ESP_FAIL;
    return err;
}

[[maybe_unused]] esp_err_t finish_component_transaction_locked()
{
    bool exists = false;
    size_t entries = 0;
    esp_err_t err = reset_directory_entries(kResetComponents, entries, exists);
    if (err != ESP_OK) return err;
    while (err == ESP_OK && exists) {
        char name[256] = {};
        bool found = false;
        err = first_reset_directory_entry(kResetComponents, name, sizeof(name), found);
        if (err != ESP_OK || !found) break;
        if (strcmp(name, kResetWorkTempName) == 0) {
            char work[sizeof(kResetComponents) + sizeof(kResetWorkTempName) + 2];
            err = reset_work_path(work, sizeof(work));
            if (err == ESP_OK && unlink(work) != 0 && errno != ENOENT) err = ESP_FAIL;
            continue;
        }
        if (reset_cache_by_backup_name(name) != nullptr) {
            char backup[sizeof(kResetComponents) + 256];
            snprintf(backup, sizeof(backup), "%s/%s", kResetComponents, name);
            if (unlink(backup) != 0 && errno != ENOENT) err = ESP_FAIL;
            continue;
        }
        if (has_bin_suffix(name)) {
            char backup[sizeof(kResetComponents) + 256];
            snprintf(backup, sizeof(backup), "%s/%s", kResetComponents, name);
            ResetEntryScan scan;
            err = classify_reset_path(backup, name, scan);
            if (err == ESP_OK && scan.kind == lumenfolio::storage::ResetEntryKind::component) {
                err = normalize_component_backup_locked(name);
                continue;
            }
        }
        err = ESP_ERR_NOT_ALLOWED;
    }
    if (err == ESP_OK && exists && rmdir(kResetComponents) != 0 && errno != ENOENT) err = ESP_FAIL;
    if (err != ESP_OK) return err;

    ResetRootList list;
    err = scan_root_reset_locked(list, true);
    if (err != ESP_OK) {
        free_reset_root_list(list);
        return err;
    }
    for (size_t index = 0; err == ESP_OK && index < list.component_count; ++index) {
        if (!list.components || list.components[index][0] == '\0') {
            err = ESP_FAIL;
            break;
        }
        err = stage_component_locked(path_basename(list.components[index]), false);
    }
    free_reset_root_list(list);
    if (err != ESP_OK) return err;
    err = remove_weather_cache_locked();
    if (err != ESP_OK) return err;
    if (rmdir(kResetComponents) != 0 && errno != ENOENT) return ESP_FAIL;
    LUMEN_STORAGE_FAULT_POINT("factory.resume_after_components");
    return ESP_OK;
}

esp_err_t stage_reset_cache_locked()
{
    bool any = false;
    for (const auto &entry : kResetCacheFiles) {
        struct stat info = {};
        if (stat(entry.path, &info) == 0) {
            if (!S_ISREG(info.st_mode)) return ESP_ERR_NOT_ALLOWED;
            any = true;
        } else if (errno != ENOENT) {
            return ESP_FAIL;
        }
    }
    if (!any) return ESP_OK;
    esp_err_t err = prepare_reset_directory_locked(kResetComponents, true, false);
    if (err != ESP_OK) return err;
    for (const auto &entry : kResetCacheFiles) {
        struct stat info = {};
        if (stat(entry.path, &info) != 0) {
            if (errno == ENOENT) continue;
            return ESP_FAIL;
        }
        char backup[sizeof(kResetComponents) + 64];
        const int written = snprintf(backup, sizeof(backup), "%s/%s", kResetComponents,
                                     entry.backup_name);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(backup)) return ESP_ERR_INVALID_SIZE;
        struct stat backup_info = {};
        if (stat(backup, &backup_info) == 0 || errno != ENOENT) return ESP_ERR_NOT_ALLOWED;
        LUMEN_STORAGE_FAULT_POINT("factory.cache_before_move");
        if (LUMEN_STORAGE_FAIL_POINT("factory.cache_move")) return ESP_FAIL;
        if (rename(entry.path, backup) != 0) return ESP_FAIL;
        LUMEN_STORAGE_FAULT_POINT("factory.cache_after_move");
    }
    return remove_weather_cache_locked();
}

struct ResetComponentPresence {
    bool weather = false;
    bool calendar = false;
    bool memo = false;
    bool countdown = false;
};

WidgetKind legacy_widget_name_kind(const char *name)
{
    if (name == nullptr) return WidgetKind::none;
    if (lumenfolio::storage::same_name(name, kCalendarName)) return WidgetKind::calendar;
    if (lumenfolio::storage::same_name(name, kMemoName)) return WidgetKind::memo;
    if (lumenfolio::storage::same_name(name, kCountdownName)) return WidgetKind::countdown;
    if (strncasecmp(name, "LF-memo", 7) == 0) return WidgetKind::memo;
    if (strncasecmp(name, "LF-countdown", 12) == 0) return WidgetKind::countdown;
    return WidgetKind::none;
}

esp_err_t component_kind_from_path_locked(const char *path, const char *name, bool &weather,
                                          WidgetKind &kind)
{
    weather = lumenfolio::storage::same_name(name, kWeatherName);
    kind = WidgetKind::none;
    if (weather) return ESP_OK;
    kind = widget_filename_kind(name);
    if (kind != WidgetKind::none) return ESP_OK;

    FILE *file = nullptr;
    size_t frame_bytes = 0;
    esp_err_t err = open_browse_path(path, file, frame_bytes);
    if (err != ESP_OK) return err;
    struct stat info = {};
    if (stat(path, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size < static_cast<off_t>(frame_bytes)) {
        fclose(file);
        return ESP_ERR_INVALID_RESPONSE;
    }
    const size_t total = static_cast<size_t>(info.st_size);
    const size_t tail_bytes = total - frame_bytes;
    if (tail_bytes == 0 || tail_bytes > kWidgetLimit) {
        fclose(file);
        if (tail_bytes == 0) kind = legacy_widget_name_kind(name);
        return ESP_OK;
    }
    auto *tail = static_cast<uint8_t *>(
        heap_caps_malloc(tail_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (tail == nullptr) {
        fclose(file);
        return ESP_ERR_NO_MEM;
    }
    const bool read = fseek(file, static_cast<long>(frame_bytes), SEEK_SET) == 0 &&
                      fread(tail, 1, tail_bytes, file) == tail_bytes;
    fclose(file);
    if (!read) {
        heap_caps_free(tail);
        return ESP_FAIL;
    }
    WidgetPayloadInfo payload;
    if (widget_payload_inspect(tail, tail_bytes, &payload)) kind = payload.kind;
    else kind = legacy_widget_name_kind(name);
    heap_caps_free(tail);
    return ESP_OK;
}

esp_err_t build_canonical_blank_for_kind(bool weather, WidgetKind kind, uint8_t *&bytes,
                                         size_t &size)
{
    bytes = nullptr;
    size = 0;
    if (weather) {
        bytes = static_cast<uint8_t *>(
            heap_caps_malloc(kBlankEpdFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (bytes == nullptr) return ESP_ERR_NO_MEM;
        size = build_blank_epd1(bytes, kBlankEpdFrameBytes);
        if (size == 0) {
            heap_caps_free(bytes);
            bytes = nullptr;
            return ESP_ERR_INVALID_RESPONSE;
        }
        return ESP_OK;
    }
    if (kind == WidgetKind::none) return ESP_ERR_NOT_SUPPORTED;
    bytes = static_cast<uint8_t *>(
        heap_caps_malloc(kBlankComponentMaxBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (bytes == nullptr) return ESP_ERR_NO_MEM;
    if (!build_canonical_blank_component(kind, bytes, kBlankComponentMaxBytes, size) || size == 0) {
        heap_caps_free(bytes);
        bytes = nullptr;
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

bool canonical_component_name(bool weather, WidgetKind kind, const char *name)
{
    if (name == nullptr) return false;
    if (weather) return lumenfolio::storage::same_name(name, kWeatherName);
    if (kind == WidgetKind::calendar) return lumenfolio::storage::same_name(name, kCalendarName);
    if (kind == WidgetKind::memo) return lumenfolio::storage::same_name(name, kMemoName);
    if (kind == WidgetKind::countdown) return lumenfolio::storage::same_name(name, kCountdownName);
    return false;
}

bool file_matches_canonical_blank_locked(const char *path, const char *name, bool weather, WidgetKind kind)
{
    if (!canonical_component_name(weather, kind, name)) return false;
    uint8_t *bytes = nullptr;
    size_t size = 0;
    if (build_canonical_blank_for_kind(weather, kind, bytes, size) != ESP_OK) return false;
    bool matches = false;
    root_file_matches(path, bytes, size, matches);
    heap_caps_free(bytes);
    return matches;
}

bool canonical_blank_matches_locked(const char *name, bool weather, WidgetKind kind)
{
    char target[kFramePathBytes];
    if (frame_path_in_folder(kSystemFolder, name, target, sizeof(target)) != ESP_OK) return false;
    return file_matches_canonical_blank_locked(target, name, weather, kind);
}

esp_err_t delete_canonical_blank_locked(const char *name, bool weather, WidgetKind kind)
{
    if (!canonical_component_name(weather, kind, name)) return ESP_ERR_INVALID_ARG;
    uint8_t *bytes = nullptr;
    size_t size = 0;
    esp_err_t err = build_canonical_blank_for_kind(weather, kind, bytes, size);
    if (err != ESP_OK) return err;
    char target[kFramePathBytes];
    err = frame_path_in_folder(kSystemFolder, name, target, sizeof(target));
    if (err != ESP_OK) {
        heap_caps_free(bytes);
        return err;
    }
    struct stat info = {};
    if (stat(target, &info) != 0) {
        heap_caps_free(bytes);
        return errno == ENOENT ? ESP_OK : ESP_FAIL;
    }
    if (!S_ISREG(info.st_mode)) {
        heap_caps_free(bytes);
        return ESP_ERR_NOT_ALLOWED;
    }
    bool matches = false;
    err = root_file_matches(target, bytes, size, matches);
    heap_caps_free(bytes);
    if (err != ESP_OK) return err;
    if (matches && unlink(target) != 0 && errno != ENOENT) return ESP_FAIL;
    return ESP_OK;
}

esp_err_t write_canonical_blank_locked(const char *name, bool weather, WidgetKind kind)
{
    if (!canonical_component_name(weather, kind, name)) return ESP_ERR_INVALID_ARG;
    uint8_t *bytes = nullptr;
    size_t size = 0;
    esp_err_t err = build_canonical_blank_for_kind(weather, kind, bytes, size);
    if (err != ESP_OK) return err;
    err = ensure_system_folder();
    if (err != ESP_OK) {
        heap_caps_free(bytes);
        return err;
    }
    char target[kFramePathBytes];
    err = frame_path_in_folder(kSystemFolder, name, target, sizeof(target));
    if (err != ESP_OK) {
        heap_caps_free(bytes);
        return err;
    }
    struct stat info = {};
    if (stat(target, &info) == 0) {
        bool matches = false;
        err = root_file_matches(target, bytes, size, matches);
        heap_caps_free(bytes);
        return err == ESP_OK && matches ? ESP_OK : ESP_ERR_NOT_ALLOWED;
    }
    if (errno != ENOENT) {
        heap_caps_free(bytes);
        return ESP_FAIL;
    }
    err = prepare_reset_directory_locked(kResetComponents, true, false);
    char work[sizeof(kResetComponents) + sizeof(kResetWorkTempName) + 2];
    if (err == ESP_OK) err = reset_work_path(work, sizeof(work));
    if (err == ESP_OK) err = write_file_synced(work, bytes, size);
    heap_caps_free(bytes);
    if (err != ESP_OK) return err;
    LUMEN_STORAGE_FAULT_POINT("factory.component_before_replace");
    if (LUMEN_STORAGE_FAIL_POINT("factory.component_replace_move")) {
        unlink(work);
        return ESP_FAIL;
    }
    if (rename(work, target) != 0) {
        unlink(work);
        return errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    }
    LUMEN_STORAGE_FAULT_POINT("factory.component_after_replace");
    return canonical_blank_matches_locked(name, weather, kind) ? ESP_OK : ESP_ERR_INVALID_CRC;
}

esp_err_t ensure_canonical_template_locked(const char *name, bool weather, WidgetKind kind)
{
    char target[kFramePathBytes];
    esp_err_t err = frame_path_in_folder(kSystemFolder, name, target, sizeof(target));
    if (err != ESP_OK) return err;
    struct stat info = {};
    if (stat(target, &info) == 0) {
        return S_ISREG(info.st_mode) ? ESP_OK : ESP_ERR_NOT_ALLOWED;
    }
    if (errno != ENOENT) return ESP_FAIL;
    return write_canonical_blank_locked(name, weather, kind);
}

esp_err_t ensure_canonical_templates_locked()
{
    esp_err_t err = ensure_canonical_template_locked(kWeatherName, true, WidgetKind::none);
    if (err == ESP_OK) {
        err = ensure_canonical_template_locked(kCalendarName, false, WidgetKind::calendar);
    }
    if (err == ESP_OK) {
        err = ensure_canonical_template_locked(kMemoName, false, WidgetKind::memo);
    }
    if (err == ESP_OK) {
        err = ensure_canonical_template_locked(kCountdownName, false, WidgetKind::countdown);
    }
    return err;
}

/** @brief 清理 LumenFolio/ 中旧版本留下的重复空白模板，并把用户组件迁入 image/。 */
esp_err_t cleanup_system_folder_locked()
{
    DIR *dir = opendir(kSystemFolder);
    if (dir == nullptr) return errno == ENOENT ? ESP_OK : ESP_FAIL;
    size_t count = 0;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(dir);
        if (entry == nullptr) {
            if (errno != 0) {
                closedir(dir);
                return ESP_FAIL;
            }
            break;
        }
        if (entry->d_type != DT_REG || !has_bin_suffix(entry->d_name) ||
            !lumenfolio::storage::valid_frame_name(entry->d_name) ||
            lumenfolio::storage::system_template_name(entry->d_name)) {
            continue;
        }
        ++count;
    }
    closedir(dir);
    if (count == 0) return ESP_OK;

    auto *names = static_cast<char (*)[BOARD_SD_FRAME_NAME_BYTES]>(
        heap_caps_calloc(count, BOARD_SD_FRAME_NAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (names == nullptr) return ESP_ERR_NO_MEM;
    esp_err_t err = ESP_OK;
    dir = opendir(kSystemFolder);
    if (dir == nullptr) {
        heap_caps_free(names);
        return ESP_FAIL;
    }
    size_t used = 0;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(dir);
        if (entry == nullptr) {
            if (errno != 0) err = ESP_FAIL;
            break;
        }
        if (entry->d_type != DT_REG || !has_bin_suffix(entry->d_name) ||
            !lumenfolio::storage::valid_frame_name(entry->d_name) ||
            lumenfolio::storage::system_template_name(entry->d_name)) {
            continue;
        }
        if (used >= count) {
            err = ESP_FAIL;
            break;
        }
        strlcpy(names[used++], entry->d_name, BOARD_SD_FRAME_NAME_BYTES);
    }
    closedir(dir);
    if (err != ESP_OK) {
        heap_caps_free(names);
        return err;
    }

    for (size_t index = 0; index < used && err == ESP_OK; ++index) {
        const char *name = names[index];
        char source[kFramePathBytes];
        err = frame_path_in_folder(kSystemFolder, name, source, sizeof(source));
        if (err != ESP_OK) break;
        if (widget_filename_kind(name) != WidgetKind::none) {
            bool has_user_data = false;
            const esp_err_t inspect = component_has_user_data_locked(source, has_user_data);
            if (inspect != ESP_OK) {
                ESP_LOGW(kTag, "无法确认组件内容，保留原文件：%s", name);
                continue;
            }
            if (!has_user_data) {
                if (unlink(source) != 0 && errno != ENOENT) {
                    err = ESP_FAIL;
                    break;
                }
                ESP_LOGI(kTag, "已清理重复空白模板：%s", name);
                continue;
            }
        }
        bool moved = false;
        err = move_legacy_file_locked(source, name, kImageFolder, moved);
        if (err != ESP_OK) break;
        if (moved) ESP_LOGI(kTag, "已把用户内容迁入 image/：%s", name);
    }
    heap_caps_free(names);
    return err;
}

esp_err_t move_component_to_backup_locked(const char *name, const char *path)
{
    char backup[sizeof(kResetComponents) + BOARD_SD_FRAME_NAME_BYTES];
    esp_err_t err = reset_component_path(name, backup, sizeof(backup));
    if (err != ESP_OK) return err;
    err = prepare_reset_directory_locked(kResetComponents, true, false);
    if (err != ESP_OK) return err;
    struct stat info = {};
    if (stat(backup, &info) == 0 || errno != ENOENT) return ESP_ERR_NOT_ALLOWED;
    LUMEN_STORAGE_FAULT_POINT("factory.component_stage_before_move");
    if (LUMEN_STORAGE_FAIL_POINT("factory.component_stage_move")) return ESP_FAIL;
    if (rename(path, backup) != 0) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    LUMEN_STORAGE_FAULT_POINT("factory.component_stage_after_move");
    return ESP_OK;
}

esp_err_t restore_component_backup_new_locked(const char *name)
{
    char backup[sizeof(kResetComponents) + BOARD_SD_FRAME_NAME_BYTES];
    esp_err_t err = reset_component_path(name, backup, sizeof(backup));
    if (err != ESP_OK) return err;
    uint8_t *original = nullptr;
    size_t original_size = 0;
    err = read_file_regular(backup, original, original_size, kBlankComponentMaxBytes);
    if (err != ESP_OK) return err;
    char target[kFramePathBytes];
    err = write_frame_path_locked(name, target, sizeof(target));
    if (err == ESP_OK) {
        struct stat info = {};
        if (stat(target, &info) == 0) {
            bool matches = false;
            err = root_file_matches(target, original, original_size, matches);
            if (err == ESP_OK && matches) {
                heap_caps_free(original);
                if (unlink(backup) != 0 && errno != ENOENT) return ESP_FAIL;
                return ESP_OK;
            }
            err = ESP_ERR_NOT_ALLOWED;
        } else if (errno != ENOENT) {
            err = ESP_FAIL;
        }
    }
    heap_caps_free(original);
    if (err != ESP_OK) return err;
    if (rename(backup, target) != 0) return ESP_FAIL;
    return ESP_OK;
}

esp_err_t restore_unknown_component_backup_locked(const char *name)
{
    char backup[sizeof(kResetComponents) + BOARD_SD_FRAME_NAME_BYTES];
    esp_err_t err = reset_component_path(name, backup, sizeof(backup));
    if (err != ESP_OK) return err;
    char target[kFramePathBytes];
    err = write_frame_path_locked(name, target, sizeof(target));
    if (err != ESP_OK) return err;
    struct stat info = {};
    if (stat(target, &info) == 0 || errno != ENOENT) return ESP_ERR_NOT_ALLOWED;
    if (rename(backup, target) != 0) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    return ESP_OK;
}

esp_err_t remove_all_weather_cache_locked()
{
    esp_err_t err = ESP_OK;
    for (const auto &entry : kResetCacheFiles) {
        if (unlink(entry.path) != 0 && errno != ENOENT) err = ESP_FAIL;
    }
    return err;
}

bool reset_backup_has_kind_locked(bool weather, WidgetKind kind)
{
    DIR *dir = opendir(kResetComponents);
    if (dir == nullptr) return false;
    bool found = false;
    for (;;) {
        const struct dirent *entry = readdir(dir);
        if (entry == nullptr) break;
        const char *name = entry->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
            strcmp(name, kResetWorkTempName) == 0 || reset_cache_by_backup_name(name) != nullptr ||
            !has_bin_suffix(name)) {
            continue;
        }
        char backup[sizeof(kResetComponents) + 256];
        snprintf(backup, sizeof(backup), "%s/%s", kResetComponents, name);
        ResetEntryScan scan;
        if (classify_reset_path(backup, name, scan) != ESP_OK ||
            scan.kind != lumenfolio::storage::ResetEntryKind::component) {
            continue;
        }
        bool backup_weather = false;
        WidgetKind backup_kind = WidgetKind::none;
        if (component_kind_from_path_locked(backup, name, backup_weather, backup_kind) != ESP_OK) {
            continue;
        }
        if (backup_weather == weather && (weather || backup_kind == kind)) {
            found = true;
            break;
        }
    }
    closedir(dir);
    return found;
}

esp_err_t rollback_component_transaction_new_locked()
{
    esp_err_t err = ESP_OK;
    if (reset_backup_has_kind_locked(true, WidgetKind::none)) {
        err = delete_canonical_blank_locked(kWeatherName, true, WidgetKind::none);
    }
    if (err == ESP_OK && reset_backup_has_kind_locked(false, WidgetKind::calendar)) {
        err = delete_canonical_blank_locked(kCalendarName, false, WidgetKind::calendar);
    }
    if (err == ESP_OK && reset_backup_has_kind_locked(false, WidgetKind::memo)) {
        err = delete_canonical_blank_locked(kMemoName, false, WidgetKind::memo);
    }
    if (err == ESP_OK && reset_backup_has_kind_locked(false, WidgetKind::countdown)) {
        err = delete_canonical_blank_locked(kCountdownName, false, WidgetKind::countdown);
    }
    if (err != ESP_OK) return err;

    bool exists = false;
    size_t entries = 0;
    err = reset_directory_entries(kResetComponents, entries, exists);
    if (err != ESP_OK || !exists) return err;
    while (err == ESP_OK) {
        char name[256] = {};
        bool found = false;
        err = first_reset_directory_entry(kResetComponents, name, sizeof(name), found);
        if (err != ESP_OK || !found) break;
        if (strcmp(name, kResetWorkTempName) == 0) {
            char work[sizeof(kResetComponents) + sizeof(kResetWorkTempName) + 2];
            err = reset_work_path(work, sizeof(work));
            if (err == ESP_OK && unlink(work) != 0 && errno != ENOENT) err = ESP_FAIL;
            continue;
        }
        if (const auto *cache = reset_cache_by_backup_name(name)) {
            err = restore_cache_backup_locked(*cache);
            continue;
        }
        if (has_bin_suffix(name)) {
            char backup[sizeof(kResetComponents) + 256];
            snprintf(backup, sizeof(backup), "%s/%s", kResetComponents, name);
            ResetEntryScan scan;
            err = classify_reset_path(backup, name, scan);
            if (err == ESP_OK && scan.kind == lumenfolio::storage::ResetEntryKind::component) {
                err = restore_component_backup_new_locked(name);
                continue;
            }
        }
        err = ESP_ERR_NOT_ALLOWED;
    }
    if (err == ESP_OK && rmdir(kResetComponents) != 0 && errno != ENOENT) err = ESP_FAIL;
    return err;
}

esp_err_t finish_component_transaction_new_locked()
{
    esp_err_t err = prepare_reset_directory_locked(kResetComponents, true, false);
    if (err != ESP_OK) return err;

    ResetComponentPresence present;
    ResetRootList list;
    err = scan_root_reset_locked(list, true);
    for (size_t index = 0; err == ESP_OK && index < list.component_count; ++index) {
        const char *path = list.components[index];
        const char *name = path_basename(path);
        bool weather = false;
        WidgetKind kind = WidgetKind::none;
        err = component_kind_from_path_locked(path, name, weather, kind);
        if (err != ESP_OK) break;
        if (!weather && kind == WidgetKind::none) {
            ESP_LOGW(kTag, "无法识别组件类型，保留原文件：%s", name);
            continue;
        }
        if (canonical_blank_matches_locked(name, weather, kind)) {
            if (weather) present.weather = true;
            else if (kind == WidgetKind::calendar) present.calendar = true;
            else if (kind == WidgetKind::memo) present.memo = true;
            else if (kind == WidgetKind::countdown) present.countdown = true;
            continue;
        }
        char backup[sizeof(kResetComponents) + BOARD_SD_FRAME_NAME_BYTES];
        err = reset_component_path(name, backup, sizeof(backup));
        if (err != ESP_OK) break;
        struct stat info = {};
        if (stat(backup, &info) == 0) {
            if (!canonical_blank_matches_locked(name, weather, kind)) {
                err = ESP_ERR_NOT_ALLOWED;
                break;
            }
        } else if (errno == ENOENT) {
            err = move_component_to_backup_locked(name, path);
            if (err != ESP_OK) break;
        } else {
            err = ESP_FAIL;
            break;
        }
        if (weather) present.weather = true;
        else if (kind == WidgetKind::calendar) present.calendar = true;
        else if (kind == WidgetKind::memo) present.memo = true;
        else if (kind == WidgetKind::countdown) present.countdown = true;
    }
    free_reset_root_list(list);
    if (err != ESP_OK) return err;

    DIR *backups = opendir(kResetComponents);
    if (backups == nullptr) return ESP_FAIL;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(backups);
        if (entry == nullptr) {
            if (errno != 0) err = ESP_FAIL;
            break;
        }
        const char *name = entry->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
            strcmp(name, kResetWorkTempName) == 0 || reset_cache_by_backup_name(name) != nullptr) {
            continue;
        }
        if (!has_bin_suffix(name)) {
            err = ESP_ERR_NOT_ALLOWED;
            break;
        }
        char backup[sizeof(kResetComponents) + 256];
        snprintf(backup, sizeof(backup), "%s/%s", kResetComponents, name);
        ResetEntryScan scan;
        err = classify_reset_path(backup, name, scan);
        if (err != ESP_OK) break;
        if (scan.kind != lumenfolio::storage::ResetEntryKind::component) {
            err = ESP_ERR_NOT_ALLOWED;
            break;
        }
        bool weather = false;
        WidgetKind kind = WidgetKind::none;
        err = component_kind_from_path_locked(backup, name, weather, kind);
        if (err != ESP_OK) break;
        if (!weather && kind == WidgetKind::none) {
            ESP_LOGW(kTag, "无法识别组件类型，移回原目录：%s", name);
            err = restore_unknown_component_backup_locked(name);
            if (err != ESP_OK) break;
            continue;
        }
        if (weather) present.weather = true;
        else if (kind == WidgetKind::calendar) present.calendar = true;
        else if (kind == WidgetKind::memo) present.memo = true;
        else if (kind == WidgetKind::countdown) present.countdown = true;
    }
    closedir(backups);
    if (err != ESP_OK) return err;

    if (present.weather) err = write_canonical_blank_locked(kWeatherName, true, WidgetKind::none);
    if (err == ESP_OK && present.calendar) {
        err = write_canonical_blank_locked(kCalendarName, false, WidgetKind::calendar);
    }
    if (err == ESP_OK && present.memo) {
        err = write_canonical_blank_locked(kMemoName, false, WidgetKind::memo);
    }
    if (err == ESP_OK && present.countdown) {
        err = write_canonical_blank_locked(kCountdownName, false, WidgetKind::countdown);
    }
    if (err != ESP_OK) return err;

    for (;;) {
        char name[256] = {};
        bool found = false;
        err = first_reset_directory_entry(kResetComponents, name, sizeof(name), found);
        if (err != ESP_OK || !found) break;
        char path[sizeof(kResetComponents) + 256];
        snprintf(path, sizeof(path), "%s/%s", kResetComponents, name);
        if (unlink(path) != 0 && errno != ENOENT) {
            err = ESP_FAIL;
            break;
        }
    }
    if (err == ESP_OK && rmdir(kResetComponents) != 0 && errno != ENOENT) err = ESP_FAIL;
    if (err == ESP_OK) err = remove_all_weather_cache_locked();
    if (err == ESP_OK) LUMEN_STORAGE_FAULT_POINT("factory.resume_after_components");
    return err;
}

esp_err_t stage_components_new_locked(const board_sd_card_id &card, board_sd_reset_counts &counts)
{
    (void)card;
    counts = {};
    esp_err_t err = prepare_reset_directory_locked(kResetComponents, false, true);
    if (err != ESP_OK) return err;
    ResetRootList list;
    err = scan_root_reset_locked(list, true);
    counts.photos = list.photo_count;
    counts.components = list.component_count;
    counts.uncertain = list.uncertain_count;
    ResetComponentPresence present;
    for (size_t index = 0; err == ESP_OK && index < list.component_count; ++index) {
        const char *path = list.components[index];
        const char *name = path_basename(path);
        bool weather = false;
        WidgetKind kind = WidgetKind::none;
        err = component_kind_from_path_locked(path, name, weather, kind);
        if (err != ESP_OK) break;
        if (!weather && kind == WidgetKind::none) {
            ESP_LOGW(kTag, "无法识别组件类型，保留原文件：%s", name);
            continue;
        }
        err = move_component_to_backup_locked(name, path);
        if (err != ESP_OK) break;
        if (weather) present.weather = true;
        else if (kind == WidgetKind::calendar) present.calendar = true;
        else if (kind == WidgetKind::memo) present.memo = true;
        else if (kind == WidgetKind::countdown) present.countdown = true;
    }
    free_reset_root_list(list);
    if (err != ESP_OK) return err;
    if (present.weather) err = write_canonical_blank_locked(kWeatherName, true, WidgetKind::none);
    if (err == ESP_OK && present.calendar) {
        err = write_canonical_blank_locked(kCalendarName, false, WidgetKind::calendar);
    }
    if (err == ESP_OK && present.memo) {
        err = write_canonical_blank_locked(kMemoName, false, WidgetKind::memo);
    }
    if (err == ESP_OK && present.countdown) {
        err = write_canonical_blank_locked(kCountdownName, false, WidgetKind::countdown);
    }
    counts.templates = (present.weather ? 1U : 0U) + (present.calendar ? 1U : 0U) +
                       (present.memo ? 1U : 0U) + (present.countdown ? 1U : 0U);
    if (err != ESP_OK) return err;
    return stage_reset_cache_locked();
}

esp_err_t delete_frame_locked(const char *name, bool allow_user_widget)
{
    if (!is_frame_name(name)) return ESP_ERR_INVALID_ARG;
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    char path[kFramePathBytes];
    bool found = false;
    esp_err_t err = resolve_frame_path_locked(name, path, sizeof(path), found);
    if (err != ESP_OK) return err;
    if (!found) return ESP_ERR_NOT_FOUND;
    ResetEntryScan scan;
    err = classify_reset_path(path, name, scan);
    if (err != ESP_OK) return err;
    const bool user_widget =
        allow_user_widget &&
        scan.kind == lumenfolio::storage::ResetEntryKind::component &&
        widget_filename_kind(name) != WidgetKind::none &&
        !lumenfolio::storage::system_template_name(name);
    if (scan.kind == lumenfolio::storage::ResetEntryKind::component ||
        (scan.kind == lumenfolio::storage::ResetEntryKind::uncertain && scan.frame_valid)) {
        if (!user_widget) return ESP_ERR_NOT_ALLOWED;
    }
    if (scan.kind != lumenfolio::storage::ResetEntryKind::ordinary_photo && !user_widget) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (unlink(path) != 0) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    return ESP_OK;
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
            bool found = false;
            const esp_err_t err =
                resolve_frame_path_locked(s_display_frames[index], path, size, found);
            return err != ESP_OK ? err : found ? ESP_OK : ESP_ERR_NOT_FOUND;
        }
        index -= batch;
        strcpy(cursor, s_display_frames[batch - 1]);
    }
}

esp_err_t board_sd_resolve_frame_path(const char *name, char *path, size_t size)
{
    if (!is_frame_name(name) || path == nullptr || size < 64) return ESP_ERR_INVALID_ARG;
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    bool found = false;
    const esp_err_t err = resolve_frame_path_locked(name, path, size, found);
    if (err != ESP_OK) return err;
    return found ? ESP_OK : ESP_ERR_NOT_FOUND;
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

bool board_sd_frame_metadata(const char *name, board_sd_card_id &card, board_sd_frame_revision &revision)
{
    std::lock_guard lock(s_sd_mutex);
    if (!is_frame_name(name) || !capture_card_identity_locked(s_card.load(), card)) return false;
    size_t size = 0;
    FILE *file = open_browse_frame(name, size, &revision);
    if (!file) return false;
    fclose(file);
    return true;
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

namespace {

constexpr size_t kRenameJournalBytes = 512;
constexpr uint32_t kRenameJournalMagic = 0x4a52464cU;
constexpr uint16_t kRenameJournalVersion = 2;
constexpr uint8_t kRenameFlagRollback = 1;
constexpr uint8_t kRenameFlagCaseOnly = 2;

struct RenameJournalRecord {
    board_sd_rename_mode mode;
    bool case_only;
    uint32_t sequence;
    char old_name[BOARD_SD_FRAME_NAME_BYTES];
    char new_name[BOARD_SD_FRAME_NAME_BYTES];
    char temp_name[64];
    board_sd_card_id card;
    uint64_t file_size;
    uint32_t content_crc;
};

void put_u16(uint8_t *out, uint16_t value)
{
    out[0] = static_cast<uint8_t>(value);
    out[1] = static_cast<uint8_t>(value >> 8);
}

void put_u32(uint8_t *out, uint32_t value)
{
    for (size_t index = 0; index < 4; ++index) {
        out[index] = static_cast<uint8_t>(value >> (index * 8));
    }
}

uint16_t get_u16(const uint8_t *in)
{
    return static_cast<uint16_t>(in[0]) | static_cast<uint16_t>(in[1] << 8);
}

uint32_t get_u32(const uint8_t *in)
{
    uint32_t value = 0;
    for (size_t index = 0; index < 4; ++index) {
        value |= static_cast<uint32_t>(in[index]) << (index * 8);
    }
    return value;
}

uint64_t get_u64(const uint8_t *in)
{
    uint64_t value = 0;
    for (size_t index = 0; index < 8; ++index) {
        value |= static_cast<uint64_t>(in[index]) << (index * 8);
    }
    return value;
}

uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t size)
{
    for (size_t index = 0; index < size; ++index) {
        crc ^= data[index];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
        }
    }
    return crc;
}

uint32_t rename_crc32(const uint8_t *data, size_t size)
{
    return crc32_update(0xffffffffU, data, size) ^ 0xffffffffU;
}

void serialize_rename_record(const RenameJournalRecord &record, uint8_t *out)
{
    memset(out, 0, kRenameJournalBytes);
    put_u32(out + 0, kRenameJournalMagic);
    put_u16(out + 4, kRenameJournalVersion);
    out[6] = static_cast<uint8_t>((record.mode == board_sd_rename_mode::rollback ? kRenameFlagRollback : 0) |
                                  (record.case_only ? kRenameFlagCaseOnly : 0));
    put_u32(out + 8, record.sequence);
    memcpy(out + 12, record.old_name, sizeof(record.old_name));
    memcpy(out + 108, record.new_name, sizeof(record.new_name));
    memcpy(out + 204, record.temp_name, sizeof(record.temp_name));
    put_u32(out + 268, record.card.mfg_id);
    put_u32(out + 272, record.card.oem_id);
    memcpy(out + 276, record.card.name, sizeof(record.card.name));
    put_u32(out + 284, record.card.revision);
    put_u32(out + 288, record.card.serial);
    put_u32(out + 292, record.card.date);
    for (size_t index = 0; index < 8; ++index) {
        out[296 + index] = static_cast<uint8_t>(record.file_size >> (index * 8));
    }
    put_u32(out + 304, record.content_crc);
    put_u32(out + kRenameJournalBytes - 4, rename_crc32(out, kRenameJournalBytes - 4));
}

bool deserialize_rename_record(const uint8_t *in, RenameJournalRecord &record)
{
    if (get_u32(in + 0) != kRenameJournalMagic ||
        get_u16(in + 4) != kRenameJournalVersion ||
        get_u32(in + kRenameJournalBytes - 4) != rename_crc32(in, kRenameJournalBytes - 4)) {
        return false;
    }
    memset(&record, 0, sizeof(record));
    record.mode = (in[6] & kRenameFlagRollback) ? board_sd_rename_mode::rollback
                                                : board_sd_rename_mode::commit;
    record.case_only = (in[6] & kRenameFlagCaseOnly) != 0;
    record.sequence = get_u32(in + 8);
    memcpy(record.old_name, in + 12, sizeof(record.old_name));
    memcpy(record.new_name, in + 108, sizeof(record.new_name));
    memcpy(record.temp_name, in + 204, sizeof(record.temp_name));
    record.card.mfg_id = get_u32(in + 268);
    record.card.oem_id = get_u32(in + 272);
    memcpy(record.card.name, in + 276, sizeof(record.card.name));
    record.card.revision = get_u32(in + 284);
    record.card.serial = get_u32(in + 288);
    record.card.date = get_u32(in + 292);
    record.file_size = get_u64(in + 296);
    record.content_crc = get_u32(in + 304);
    if (record.old_name[sizeof(record.old_name) - 1] != '\0' ||
        record.new_name[sizeof(record.new_name) - 1] != '\0' ||
        record.temp_name[sizeof(record.temp_name) - 1] != '\0' || !is_frame_name(record.old_name) ||
        !is_frame_name(record.new_name) ||
        lumenfolio::storage::system_component_name(record.old_name) ||
        lumenfolio::storage::system_component_name(record.new_name) || record.file_size == 0) {
        return false;
    }
    if ((in[6] & static_cast<uint8_t>(~(kRenameFlagRollback | kRenameFlagCaseOnly))) != 0) {
        return false;
    }
    for (size_t index = 308; index < kRenameJournalBytes - 4; ++index) {
        if (in[index] != 0) return false;
    }
    if (record.case_only) {
        constexpr char kPrefix[] = "LumenFolio-rename-";
        constexpr char kSuffix[] = ".tmp";
        const size_t length = strlen(record.temp_name);
        if (!lumenfolio::storage::same_name(record.old_name, record.new_name) ||
            strcmp(record.old_name, record.new_name) == 0 ||
            strncmp(record.temp_name, kPrefix, sizeof(kPrefix) - 1) != 0 ||
            length <= sizeof(kSuffix) - 1 ||
            strcmp(record.temp_name + length - (sizeof(kSuffix) - 1), kSuffix) != 0 ||
            strpbrk(record.temp_name, "/\\:") != nullptr) {
            return false;
        }
    } else {
        if (lumenfolio::storage::same_name(record.old_name, record.new_name) ||
            record.temp_name[0] != '\0') {
            return false;
        }
    }
    return true;
}

esp_err_t read_rename_journal_slot(const char *path, RenameJournalRecord &record)
{
    struct stat info = {};
    if (stat(path, &info) != 0) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    if (!S_ISREG(info.st_mode) || info.st_size != static_cast<off_t>(kRenameJournalBytes)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return ESP_FAIL;
    uint8_t bytes[kRenameJournalBytes] = {};
    const bool read = fread(bytes, 1, sizeof(bytes), file) == sizeof(bytes);
    const bool complete = fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if (!read || !complete || !deserialize_rename_record(bytes, record)) {
        return ESP_ERR_INVALID_CRC;
    }
    return ESP_OK;
}

esp_err_t read_latest_rename_journal(RenameJournalRecord &record, int &slot)
{
    slot = -1;
    RenameJournalRecord first = {};
    RenameJournalRecord second = {};
    const esp_err_t first_err = read_rename_journal_slot(kRenameJournalA, first);
    const esp_err_t second_err = read_rename_journal_slot(kRenameJournalB, second);
    if (first_err != ESP_OK && second_err != ESP_OK) {
        if (first_err == ESP_ERR_NOT_FOUND && second_err == ESP_ERR_NOT_FOUND) {
            return ESP_ERR_NOT_FOUND;
        }
        return first_err != ESP_ERR_NOT_FOUND ? first_err : second_err;
    }
    if (first_err == ESP_OK && second_err == ESP_OK) {
        if (first.sequence == second.sequence) return ESP_ERR_INVALID_RESPONSE;
        if (first.sequence > second.sequence) {
            record = first;
            slot = 0;
        } else {
            record = second;
            slot = 1;
        }
        return ESP_OK;
    }
    if (first_err == ESP_OK) {
        record = first;
        slot = 0;
        return ESP_OK;
    }
    record = second;
    slot = 1;
    return ESP_OK;
}

bool rename_journal_slots_present_locked()
{
    for (const char *path : {kRenameJournalA, kRenameJournalB}) {
        struct stat info = {};
        if (stat(path, &info) == 0 || errno != ENOENT) return true;
    }
    return false;
}

esp_err_t write_rename_journal_slot_locked(const RenameJournalRecord &record, const char *slot_path)
{
    struct stat target = {};
    if (stat(slot_path, &target) == 0 || errno != ENOENT) return ESP_ERR_NOT_ALLOWED;
    uint8_t bytes[kRenameJournalBytes] = {};
    serialize_rename_record(record, bytes);
    FILE *file = fopen(kRenameJournalNew, "wb");
    if (file == nullptr) return ESP_FAIL;
    const bool written = fwrite(bytes, 1, sizeof(bytes), file) == sizeof(bytes);
    const bool synced = written && sync_file(file);
    const bool closed = fclose(file) == 0;
    if (!written || !synced || !closed) {
        unlink(kRenameJournalNew);
        return ESP_FAIL;
    }
    if (rename(kRenameJournalNew, slot_path) != 0) {
        unlink(kRenameJournalNew);
        return ESP_FAIL;
    }
    RenameJournalRecord verified = {};
    if (read_rename_journal_slot(slot_path, verified) != ESP_OK) {
        unlink(slot_path);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t clear_rename_journal_slots_locked()
{
    for (const char *path : {kRenameJournalA, kRenameJournalB, kRenameJournalNew}) {
        if (unlink(path) != 0 && errno != ENOENT) return ESP_FAIL;
    }
    return ESP_OK;
}

RenameJournalRecord make_rename_record(const board_sd_rename_info &info,
                                       const board_sd_card_id &card, uint64_t file_size,
                                       uint32_t content_crc, uint32_t sequence,
                                       board_sd_rename_mode mode)
{
    RenameJournalRecord record = {};
    record.mode = mode;
    record.case_only = info.case_only;
    record.sequence = sequence;
    strlcpy(record.old_name, info.old_name, sizeof(record.old_name));
    strlcpy(record.new_name, info.new_name, sizeof(record.new_name));
    strlcpy(record.temp_name, info.temp_name, sizeof(record.temp_name));
    record.card = card;
    record.file_size = file_size;
    record.content_crc = content_crc;
    return record;
}

enum class ExactEntryKind : uint8_t {
    absent,
    regular,
    other,
};

esp_err_t root_exact_entry_locked(const char *name, ExactEntryKind &kind, size_t *bytes = nullptr)
{
    kind = ExactEntryKind::absent;
    if (bytes != nullptr) *bytes = 0;
    for (const char *folder : {kImageFolder, BOARD_SD_MOUNT_POINT}) {
        DIR *dir = opendir(folder);
        if (dir == nullptr) continue;
        bool found = false;
        bool failed = false;
        for (;;) {
            errno = 0;
            const struct dirent *entry = readdir(dir);
            if (entry == nullptr) {
                failed = errno != 0;
                break;
            }
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
            if (strcmp(entry->d_name, name) != 0) continue;
            found = true;
            break;
        }
        closedir(dir);
        if (failed) return ESP_FAIL;
        if (!found) continue;
        char path[kFramePathBytes];
        const esp_err_t err = frame_path_in_folder(folder, name, path, sizeof(path));
        if (err != ESP_OK) return err;
        struct stat info = {};
        if (stat(path, &info) != 0) return errno == ENOENT ? ESP_OK : ESP_FAIL;
        kind = S_ISREG(info.st_mode) ? ExactEntryKind::regular : ExactEntryKind::other;
        if (bytes != nullptr && S_ISREG(info.st_mode)) *bytes = static_cast<size_t>(info.st_size);
        return ESP_OK;
    }
    return ESP_OK;
}

esp_err_t root_conflicting_entry_locked(const char *target_name, const char *allowed_exact_a,
                                        const char *allowed_exact_b, bool &conflict)
{
    conflict = false;
    for (const char *folder : {kImageFolder, BOARD_SD_MOUNT_POINT}) {
        DIR *dir = opendir(folder);
        if (dir == nullptr) continue;
        for (;;) {
            errno = 0;
            const struct dirent *entry = readdir(dir);
            if (entry == nullptr) {
                const bool failed = errno != 0;
                closedir(dir);
                if (failed) return ESP_FAIL;
                break;
            }
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
            if (!lumenfolio::storage::same_name(entry->d_name, target_name)) continue;
            if (allowed_exact_a != nullptr && strcmp(entry->d_name, allowed_exact_a) == 0) continue;
            if (allowed_exact_b != nullptr && strcmp(entry->d_name, allowed_exact_b) == 0) continue;
            conflict = true;
            closedir(dir);
            return ESP_OK;
        }
    }
    return ESP_OK;
}

esp_err_t rename_photo_crc_locked(const char *path, uint64_t expected_size, uint32_t &crc)
{
    crc = 0;
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    uint8_t buffer[512];
    uint32_t running = 0xffffffffU;
    uint64_t total = 0;
    esp_err_t err = ESP_OK;
    for (;;) {
        const size_t read = fread(buffer, 1, sizeof(buffer), file);
        if (read != 0) {
            running = crc32_update(running, buffer, read);
            total += read;
        }
        if (read < sizeof(buffer)) {
            if (ferror(file)) err = ESP_FAIL;
            break;
        }
    }
    fclose(file);
    if (err != ESP_OK) return err;
    if (total != expected_size) return ESP_ERR_INVALID_RESPONSE;
    crc = running ^ 0xffffffffU;
    return ESP_OK;
}

esp_err_t validate_rename_photo_locked(const char *path, const char *name, uint64_t expected_size,
                                       uint32_t expected_crc)
{
    const bool journal_temp = name != nullptr && !has_bin_suffix(name);
    const char *classify_name = journal_temp ? "LumenFolio-photo.bin" : name;
    ResetEntryScan scan;
    const esp_err_t err = classify_reset_path(path, classify_name, scan);
    if (err != ESP_OK) return err;
    if (scan.kind != lumenfolio::storage::ResetEntryKind::ordinary_photo) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    struct stat info = {};
    if (stat(path, &info) != 0) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    if (!S_ISREG(info.st_mode) || info.st_size < 0 ||
        static_cast<uint64_t>(info.st_size) != expected_size) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    uint32_t crc = 0;
    const esp_err_t crc_err = rename_photo_crc_locked(path, expected_size, crc);
    if (crc_err != ESP_OK) return crc_err;
    if (crc != expected_crc) return ESP_ERR_INVALID_CRC;
    return ESP_OK;
}

}  // namespace

esp_err_t board_sd_delete_frame(const char *name)
{
    return delete_frame_locked(name, false);
}

esp_err_t board_sd_delete_widget_frame(const char *name)
{
    return delete_frame_locked(name, true);
}

esp_err_t board_sd_rename_prepare(const char *old_name, const char *new_name,
                                  board_sd_rename_info &info)
{
    info = {};
    if (!is_frame_name(old_name) || !is_frame_name(new_name)) return ESP_ERR_INVALID_ARG;
    if (lumenfolio::storage::system_component_name(old_name) ||
        lumenfolio::storage::system_component_name(new_name)) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    if (rename_journal_slots_present_locked()) return ESP_ERR_NOT_ALLOWED;

    char source_name[BOARD_SD_FRAME_NAME_BYTES] = {};
    char source_path[kFramePathBytes] = {};
    bool source_found = false;
    esp_err_t err = find_photo_entry_locked(old_name, source_name, sizeof(source_name),
                                            source_path, sizeof(source_path), source_found);
    if (err != ESP_OK) return err;
    if (!source_found) return ESP_ERR_NOT_FOUND;
    struct stat source_info = {};
    if (stat(source_path, &source_info) != 0 || !S_ISREG(source_info.st_mode)) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }

    char conflict_name[BOARD_SD_FRAME_NAME_BYTES] = {};
    char conflict_path[kFramePathBytes] = {};
    bool target_found = false;
    err = find_photo_entry_locked(new_name, conflict_name, sizeof(conflict_name),
                                  conflict_path, sizeof(conflict_path), target_found);
    if (err != ESP_OK) return err;
    if (target_found && strcmp(conflict_name, source_name) != 0) {
        ResetEntryScan target_scan;
        err = classify_reset_path(conflict_path, conflict_name, target_scan);
        if (err == ESP_OK &&
            (target_scan.kind == lumenfolio::storage::ResetEntryKind::component ||
             target_scan.tail_kind == lumenfolio::storage::ResetTailKind::component)) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        return ESP_ERR_NOT_ALLOWED;
    }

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

    strlcpy(info.old_name, source_name, sizeof(info.old_name));
    strlcpy(info.new_name, new_name, sizeof(info.new_name));
    if (strcmp(old_name, new_name) == 0 || strcmp(source_name, new_name) == 0) {
        info.changed = false;
        return ESP_OK;
    }
    info.case_only = lumenfolio::storage::same_name(source_name, new_name);
    const char *folder = folder_for_path(source_path);
    if (info.case_only) {
        bool temp_ready = false;
        for (unsigned attempt = 0; attempt < 16; ++attempt) {
            char candidate[64] = {};
            snprintf(candidate, sizeof(candidate), "LumenFolio-rename-%u.tmp", attempt);
            char temp_path[kFramePathBytes] = {};
            const esp_err_t path_err =
                frame_path_in_folder(folder, candidate, temp_path, sizeof(temp_path));
            if (path_err != ESP_OK) return path_err;
            struct stat temp_info = {};
            if (stat(temp_path, &temp_info) != 0 && errno == ENOENT) {
                strlcpy(info.temp_name, candidate, sizeof(info.temp_name));
                temp_ready = true;
                break;
            }
        }
        if (!temp_ready) return ESP_FAIL;
    }

    const esp_err_t folder_err =
        strcmp(folder, kImageFolder) == 0 ? ensure_image_folder() : ESP_OK;
    if (folder_err != ESP_OK) return folder_err;
    uint32_t content_crc = 0;
    const esp_err_t crc_err =
        rename_photo_crc_locked(source_path, static_cast<uint64_t>(source_info.st_size), content_crc);
    if (crc_err != ESP_OK) return crc_err;
    board_sd_card_id card = {};
    if (!capture_card_identity_locked(s_card.load(), card)) return ESP_ERR_INVALID_STATE;
    const RenameJournalRecord record =
        make_rename_record(info, card, static_cast<uint64_t>(source_info.st_size), content_crc, 1,
                           board_sd_rename_mode::commit);
    const esp_err_t journal_err = write_rename_journal_slot_locked(record, kRenameJournalA);
    if (journal_err != ESP_OK) return journal_err;
    info.changed = true;
    LUMEN_STORAGE_FAULT_POINT("rename.after_journal");
    return ESP_OK;
}

esp_err_t board_sd_rename_apply(const board_sd_rename_info &info)
{
    if (!info.changed) return ESP_OK;
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    RenameJournalRecord record = {};
    int slot = -1;
    const esp_err_t journal_err = read_latest_rename_journal(record, slot);
    if (journal_err != ESP_OK) return journal_err;
    if (record.mode != board_sd_rename_mode::commit || !card_matches_locked(record.card) ||
        record.case_only != info.case_only || strcmp(record.old_name, info.old_name) != 0 ||
        strcmp(record.new_name, info.new_name) != 0 ||
        strcmp(record.temp_name, info.temp_name) != 0) {
        return ESP_ERR_INVALID_STATE;
    }

    char source_path[kFramePathBytes] = {};
    bool source_found = false;
    esp_err_t err = photo_entry_path_locked(info.old_name, source_path, sizeof(source_path),
                                            source_found);
    if (err != ESP_OK) return err;
    if (!source_found) return ESP_ERR_NOT_FOUND;
    const char *folder = folder_for_path(source_path);
    char target_path[kFramePathBytes] = {};
    err = frame_path_in_folder(folder, info.new_name, target_path, sizeof(target_path));
    if (err != ESP_OK) return err;
    char temp_path[kFramePathBytes] = {};
    if (info.case_only) {
        err = frame_path_in_folder(folder, info.temp_name, temp_path, sizeof(temp_path));
        if (err != ESP_OK) return err;
    }
    struct stat source_info = {};
    if (stat(source_path, &source_info) != 0 || !S_ISREG(source_info.st_mode)) {
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    const esp_err_t source_validate =
        validate_rename_photo_locked(source_path, info.old_name, record.file_size, record.content_crc);
    if (source_validate != ESP_OK) return source_validate;
    bool target_conflict = false;
    const esp_err_t conflict_err = root_conflicting_entry_locked(
        info.new_name, info.case_only ? info.old_name : nullptr, nullptr, target_conflict);
    if (conflict_err != ESP_OK) return conflict_err;
    if (target_conflict) return ESP_ERR_NOT_ALLOWED;

    if (info.case_only) {
        struct stat temp_info = {};
        if (stat(temp_path, &temp_info) == 0 || errno != ENOENT) return ESP_ERR_NOT_ALLOWED;
        if (rename(source_path, temp_path) != 0) return ESP_FAIL;
        LUMEN_STORAGE_FAULT_POINT("rename.after_first_rename");
        const esp_err_t temp_validate =
            validate_rename_photo_locked(temp_path, info.temp_name, record.file_size, record.content_crc);
        if (temp_validate != ESP_OK) return temp_validate;
        if (LUMEN_STORAGE_FAIL_POINT("rename.before_second_rename")) return ESP_FAIL;
        const esp_err_t second_conflict =
            root_conflicting_entry_locked(info.new_name, nullptr, nullptr, target_conflict);
        if (second_conflict != ESP_OK) return second_conflict;
        if (target_conflict) return ESP_ERR_NOT_ALLOWED;
        if (rename(temp_path, target_path) != 0) {
            const int second_errno = errno;
            return second_errno == EEXIST || second_errno == ENOTEMPTY ? ESP_ERR_NOT_ALLOWED : ESP_FAIL;
        }
    } else {
        if (LUMEN_STORAGE_FAIL_POINT("rename.before_rename")) return ESP_FAIL;
        if (rename(source_path, target_path) != 0) {
            if (errno == ENOENT) return ESP_ERR_NOT_FOUND;
            if (errno == EEXIST || errno == ENOTEMPTY) return ESP_ERR_NOT_ALLOWED;
            return ESP_FAIL;
        }
    }
    LUMEN_STORAGE_FAULT_POINT("rename.after_second_rename");
    return ESP_OK;
}

esp_err_t board_sd_rename_mark_rollback()
{
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    RenameJournalRecord current = {};
    int slot = -1;
    const esp_err_t read_err = read_latest_rename_journal(current, slot);
    if (read_err != ESP_OK) return read_err;
    if (!card_matches_locked(current.card)) return ESP_ERR_NOT_ALLOWED;
    if (current.mode == board_sd_rename_mode::rollback) return ESP_OK;
    RenameJournalRecord rollback = current;
    rollback.mode = board_sd_rename_mode::rollback;
    rollback.sequence = current.sequence + 1;
    const char *target_slot = slot == 0 ? kRenameJournalB : kRenameJournalA;
    const esp_err_t write_err = write_rename_journal_slot_locked(rollback, target_slot);
    if (write_err == ESP_OK) LUMEN_STORAGE_FAULT_POINT("rename.after_rollback_mark");
    return write_err;
}

esp_err_t board_sd_rename_recover_files(board_sd_rename_recovery &recovery)
{
    recovery = {};
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    RenameJournalRecord record = {};
    int slot = -1;
    const esp_err_t read_err = read_latest_rename_journal(record, slot);
    if (read_err != ESP_OK) return read_err;
    recovery.mode = record.mode;
    strlcpy(recovery.old_name, record.old_name, sizeof(recovery.old_name));
    strlcpy(recovery.new_name, record.new_name, sizeof(recovery.new_name));
    if (!card_matches_locked(record.card)) {
        ESP_LOGE(kTag, "重命名日志与当前 SD 卡 CID 不一致，拒绝移动文件");
        return ESP_ERR_NOT_ALLOWED;
    }

    const bool rollback = record.mode == board_sd_rename_mode::rollback;
    const char *desired_name = rollback ? record.old_name : record.new_name;
    const char *other_name = rollback ? record.new_name : record.old_name;
    char desired_path[kFramePathBytes] = {};
    char other_path[kFramePathBytes] = {};
    char temp_path[kFramePathBytes] = {};
    bool desired_found = false;
    bool other_found = false;
    bool temp_found = false;
    esp_err_t err = photo_entry_path_locked(desired_name, desired_path, sizeof(desired_path),
                                            desired_found);
    if (err != ESP_OK) return err;
    err = photo_entry_path_locked(other_name, other_path, sizeof(other_path), other_found);
    if (err != ESP_OK) return err;
    if (record.temp_name[0] != '\0') {
        err = photo_entry_path_locked(record.temp_name, temp_path, sizeof(temp_path), temp_found);
        if (err != ESP_OK) return err;
    }

    ExactEntryKind desired_kind = ExactEntryKind::absent;
    ExactEntryKind other_kind = ExactEntryKind::absent;
    ExactEntryKind temp_kind = ExactEntryKind::absent;
    err = root_exact_entry_locked(desired_name, desired_kind);
    if (err == ESP_OK) err = root_exact_entry_locked(other_name, other_kind);
    if (err == ESP_OK && record.temp_name[0] != '\0') {
        err = root_exact_entry_locked(record.temp_name, temp_kind);
    }
    if (err != ESP_OK) return err;
    bool variant_conflict = false;
    err = root_conflicting_entry_locked(desired_name, desired_name,
                                        record.case_only ? other_name : nullptr, variant_conflict);
    if (err != ESP_OK) return err;
    if (variant_conflict) return ESP_ERR_NOT_ALLOWED;

    if (!record.case_only) {
        if (desired_kind == ExactEntryKind::other || other_kind == ExactEntryKind::other) {
            return ESP_ERR_NOT_ALLOWED;
        }
        if (desired_kind == ExactEntryKind::regular) {
            if (other_kind != ExactEntryKind::absent) return ESP_ERR_NOT_ALLOWED;
            return validate_rename_photo_locked(desired_path, desired_name, record.file_size,
                                                record.content_crc);
        }
        if (other_kind != ExactEntryKind::regular) return ESP_ERR_NOT_FOUND;
        err = validate_rename_photo_locked(other_path, other_name, record.file_size, record.content_crc);
        if (err != ESP_OK) return err;
        const char *folder = folder_for_path(other_path);
        char target_path[kFramePathBytes] = {};
        err = frame_path_in_folder(folder, desired_name, target_path, sizeof(target_path));
        if (err != ESP_OK) return err;
        if (rename(other_path, target_path) != 0) {
            if (errno == EEXIST || errno == ENOTEMPTY) return ESP_ERR_NOT_ALLOWED;
            return ESP_FAIL;
        }
        LUMEN_STORAGE_FAULT_POINT("rename.recovery_after_second");
        return validate_rename_photo_locked(target_path, desired_name, record.file_size,
                                            record.content_crc);
    }

    if (record.temp_name[0] == '\0' || temp_kind == ExactEntryKind::other) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (desired_kind == ExactEntryKind::other || other_kind == ExactEntryKind::other) {
        return ESP_ERR_NOT_ALLOWED;
    }
    if (desired_kind == ExactEntryKind::regular) {
        if (other_kind != ExactEntryKind::absent || temp_kind != ExactEntryKind::absent) {
            return ESP_ERR_NOT_ALLOWED;
        }
        return validate_rename_photo_locked(desired_path, desired_name, record.file_size,
                                            record.content_crc);
    }
    if (other_kind == ExactEntryKind::regular) {
        if (temp_kind != ExactEntryKind::absent) return ESP_ERR_NOT_ALLOWED;
        err = validate_rename_photo_locked(other_path, other_name, record.file_size, record.content_crc);
        if (err != ESP_OK) return err;
        const char *folder = folder_for_path(other_path);
        err = frame_path_in_folder(folder, record.temp_name, temp_path, sizeof(temp_path));
        if (err != ESP_OK) return err;
        char target_path[kFramePathBytes] = {};
        err = frame_path_in_folder(folder, desired_name, target_path, sizeof(target_path));
        if (err != ESP_OK) return err;
        if (rename(other_path, temp_path) != 0) return ESP_FAIL;
        LUMEN_STORAGE_FAULT_POINT("rename.recovery_after_first");
        if (rename(temp_path, target_path) != 0) {
            if (errno == EEXIST || errno == ENOTEMPTY) return ESP_ERR_NOT_ALLOWED;
            return ESP_FAIL;
        }
        LUMEN_STORAGE_FAULT_POINT("rename.recovery_after_second");
        return validate_rename_photo_locked(target_path, desired_name, record.file_size,
                                            record.content_crc);
    }
    if (temp_kind != ExactEntryKind::regular) return ESP_ERR_NOT_FOUND;
    err = validate_rename_photo_locked(temp_path, record.temp_name, record.file_size, record.content_crc);
    if (err != ESP_OK) return err;
    const char *temp_folder = folder_for_path(temp_path);
    char target_path[kFramePathBytes] = {};
    err = frame_path_in_folder(temp_folder, desired_name, target_path, sizeof(target_path));
    if (err != ESP_OK) return err;
    if (rename(temp_path, target_path) != 0) {
        if (errno == EEXIST || errno == ENOTEMPTY) return ESP_ERR_NOT_ALLOWED;
        return ESP_FAIL;
    }
    LUMEN_STORAGE_FAULT_POINT("rename.recovery_after_second");
    return validate_rename_photo_locked(target_path, desired_name, record.file_size, record.content_crc);
}

esp_err_t board_sd_rename_finish()
{
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    RenameJournalRecord record = {};
    int slot = -1;
    const esp_err_t read_err = read_latest_rename_journal(record, slot);
    if (read_err == ESP_OK) {
        if (!card_matches_locked(record.card)) return ESP_ERR_NOT_ALLOWED;
    } else if (read_err != ESP_ERR_NOT_FOUND) {
        return read_err;
    }
    return clear_rename_journal_slots_locked();
}

bool board_sd_rename_journal_pending()
{
    std::lock_guard lock(s_sd_mutex);
    return s_card != nullptr && rename_journal_slots_present_locked();
}

esp_err_t board_sd_save_frame(const char *name, const uint8_t *data, size_t size, bool widget)
{
    if (!is_frame_name(name)) return ESP_ERR_INVALID_ARG;
    if (!widget && lumenfolio::storage::system_component_name(name)) return ESP_ERR_NOT_ALLOWED;
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    if (lumenfolio::storage::same_name(name, kWeatherName)) return ESP_ERR_NOT_ALLOWED;
    char path[kFramePathBytes];
    esp_err_t err = frame_write_path_locked(name, path, sizeof(path));
    if (err != ESP_OK) return err;
    struct stat info = {};
    const bool exists = stat(path, &info) == 0;
    if (!exists && errno != ENOENT) return errno == EINVAL ? ESP_ERR_INVALID_ARG : ESP_FAIL;
    char backup[kFramePathBytes + 8];
    snprintf(backup, sizeof(backup), "%s.bak", path);
    if (exists) {
        if (!widget || !S_ISREG(info.st_mode)) return ESP_ERR_NOT_ALLOWED;
        if (stat(backup, &info) == 0) {
            if (valid_frame_file_locked(path, name)) {
                unlink(backup);
            } else if (valid_frame_file_locked(backup, name)) {
                unlink(path);
                if (rename(backup, path) != 0) return ESP_FAIL;
                if (stat(path, &info) != 0 || !S_ISREG(info.st_mode)) return ESP_FAIL;
            } else {
                return ESP_ERR_INVALID_CRC;
            }
        }
        std::unique_ptr<uint8_t, decltype(&free)> previous(
            static_cast<uint8_t *>(heap_caps_malloc(kWidgetLimit + 1, MALLOC_CAP_SPIRAM)), free);
        if (!previous) return ESP_ERR_NO_MEM;
        FILE *old = fopen(path, "rb");
        if (!old) return ESP_FAIL;
        const bool owned = widget_read(old, name, previous.get()) != 0;
        fclose(old);
        if (!owned) return ESP_ERR_NOT_ALLOWED;
    }

    // 临时文件与目标同目录，写完后再替换，避免跨目录改名破坏原子性。
    char temp[kFramePathBytes + 24];
    snprintf(temp, sizeof(temp), "%s.upload.tmp", path);
    FILE *file = fopen(temp, "wb");
    if (file == nullptr) return errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    err = ESP_OK;
    if (fwrite(data, 1, size, file) != size) err = errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    if (err == ESP_OK && !sync_file(file)) err = ESP_FAIL;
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
    } else if (err == ESP_OK) {
        if (!valid_frame_file_locked(path, name)) {
            unlink(path);
            if (exists) rename(backup, path);
            err = ESP_ERR_INVALID_CRC;
        } else if (exists) {
            unlink(backup);
        }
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
    return name != nullptr && !lumenfolio::storage::same_name(name, "weather.bin") &&
           strncasecmp(name, "LF-", 3) != 0;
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

    char path[kFramePathBytes];
    bool found = false;
    esp_err_t path_err = resolve_frame_path_locked(name, path, sizeof(path), found);
    if (path_err != ESP_OK || !found) return ESP_ERR_NOT_FOUND;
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

    char path[kFramePathBytes];
    bool found = false;
    esp_err_t path_err = resolve_frame_path_locked(name, path, sizeof(path), found);
    if (path_err != ESP_OK || !found) return ESP_ERR_NOT_FOUND;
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

bool board_sd_is_component_frame(const char *name)
{
    if (!is_frame_name(name)) return false;
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return false;
    char path[kFramePathBytes];
    bool found = false;
    if (resolve_frame_path_locked(name, path, sizeof(path), found) != ESP_OK || !found) return false;
    ResetEntryScan scan;
    return classify_reset_path(path, name, scan) == ESP_OK &&
           scan.kind == lumenfolio::storage::ResetEntryKind::component;
}

esp_err_t board_sd_weather_status(board_sd_weather_state &state)
{
    state = board_sd_weather_state::unavailable;
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    char path[kFramePathBytes];
    bool found = false;
    esp_err_t path_err = resolve_frame_path_locked(kWeatherName, path, sizeof(path), found);
    if (path_err != ESP_OK) {
        state = board_sd_weather_state::invalid;
        return ESP_OK;
    }
    if (!found) {
        state = board_sd_weather_state::absent;
        return ESP_OK;
    }
    struct stat info = {};
    if (stat(path, &info) != 0) {
        if (errno == ENOENT) {
            state = board_sd_weather_state::absent;
            return ESP_OK;
        }
        state = board_sd_weather_state::invalid;
        return ESP_OK;
    }
    if (!S_ISREG(info.st_mode) || info.st_size < static_cast<off_t>(EPD_FRAME_RAW_HEADER_BYTES)) {
        state = board_sd_weather_state::invalid;
        return ESP_OK;
    }
    size_t frame_bytes = 0;
    FILE *file = open_browse_frame(kWeatherName, frame_bytes);
    if (file == nullptr) {
        state = board_sd_weather_state::invalid;
        return ESP_OK;
    }
    bool blank = frame_bytes == kBlankEpdFrameBytes &&
                 static_cast<size_t>(info.st_size) == frame_bytes;
    if (blank) {
        uint8_t header[EPD_FRAME_RAW_HEADER_BYTES] = {};
        blank = fread(header, 1, sizeof(header), file) == sizeof(header);
        epd_frame_info_t parsed = {};
        blank = blank && epd_frame_parse_header(header, sizeof(header), &parsed) == ESP_OK &&
                !parsed.compressed && parsed.frame_bytes == frame_bytes;
        uint8_t chunk[512];
        while (blank) {
            const size_t read = fread(chunk, 1, sizeof(chunk), file);
            if (read == 0) break;
            for (size_t index = 0; index < read; ++index) {
                if (chunk[index] != 0x11) {
                    blank = false;
                    break;
                }
            }
        }
        if (ferror(file)) blank = false;
    }
    fclose(file);
    state = blank ? board_sd_weather_state::blank : board_sd_weather_state::valid;
    return ESP_OK;
}

esp_err_t board_sd_remove_weather_cache()
{
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    return remove_weather_cache_locked();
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
    if (make_directory(folder) && errno != EEXIST) return ESP_FAIL;
    char path[96], temp[104], backup[104];
    snprintf(path, sizeof(path), "%s/%s", folder, name);
    snprintf(temp, sizeof(temp), "%s.tmp", path);
    snprintf(backup, sizeof(backup), "%s.bak", path);
    FILE *out = fopen(temp, "wb");
    if (!out) return ESP_FAIL;
    const bool written = size == 0 || fwrite(bytes, 1, size, out) == size;
    const bool synced = written && sync_file(out);
    if (fclose(out) || !written || !synced) {
        unlink(temp);
        return ESP_FAIL;
    }
    struct stat info;
    if (stat(path, &info) == 0) {
        unlink(backup);
        if (rename(path, backup)) return ESP_FAIL;
    }
    if (LUMEN_STORAGE_FAIL_POINT("sd.save_system_before_replace")) {
        if (stat(backup, &info) == 0) rename(backup, path);
        unlink(temp);
        return ESP_FAIL;
    }
    if (rename(temp, path)) {
        rename(backup, path);
        return ESP_FAIL;
    }
    if (LUMEN_STORAGE_FAIL_POINT("sd.save_system_after_replace")) return ESP_FAIL;
    bool matches = false;
    const esp_err_t verify = root_file_matches(
        path, static_cast<const uint8_t *>(bytes), size, matches);
    if (verify != ESP_OK || !matches) {
        if (stat(backup, &info) == 0) {
            unlink(path);
            rename(backup, path);
        } else {
            unlink(path);
        }
        return verify != ESP_OK ? verify : ESP_ERR_INVALID_CRC;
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

static bool city_matches(const char *slot, uint32_t crc, uint8_t *bytes)
{
    return crc && board_sd_read_system(slot, bytes, kWeatherCityBitmapBytes) == kWeatherCityBitmapBytes &&
           weather_city_bitmap_crc(bytes, kWeatherCityBitmapBytes) == crc;
}

bool board_sd_read_city(uint32_t crc, uint8_t *bytes)
{
    return bytes && (city_matches("weather.city", crc, bytes) || city_matches("weather.city2", crc, bytes));
}

esp_err_t board_sd_stage_city(uint32_t active_crc, const uint8_t *bytes)
{
    if (!bytes) return ESP_ERR_INVALID_ARG;
    const uint32_t crc = weather_city_bitmap_crc(bytes, kWeatherCityBitmapBytes);
    if (!crc) return ESP_ERR_INVALID_ARG;
    std::unique_ptr<uint8_t, decltype(&free)> scratch(
        static_cast<uint8_t *>(heap_caps_malloc(kWeatherCityBitmapBytes, MALLOC_CAP_SPIRAM)), free);
    if (!scratch) return ESP_ERR_NO_MEM;
    if (board_sd_read_city(crc, scratch.get())) return ESP_OK;
    const char *slot = city_matches("weather.city", active_crc, scratch.get()) ? "weather.city2" : "weather.city";
    const auto err = board_sd_save_system(slot, bytes, kWeatherCityBitmapBytes);
    if (err != ESP_OK) return err;
    return city_matches(slot, crc, scratch.get()) ? ESP_OK : ESP_ERR_INVALID_CRC;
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
    char path[kFramePathBytes];
    esp_err_t err = frame_write_path_locked(kWeatherName, path, sizeof(path));
    if (err != ESP_OK) return err;
    char temp[kFramePathBytes + 16];
    char backup[kFramePathBytes + 16];
    const char *folder =
        strncmp(path, kSystemFolder, sizeof(kSystemFolder) - 1) == 0 ? kSystemFolder
                                                                     : BOARD_SD_MOUNT_POINT;
    snprintf(temp, sizeof(temp), "%s/weather.tmp", folder);
    snprintf(backup, sizeof(backup), "%s/weather.bak", folder);
    FILE *out = fopen(temp, "wb");
    if (!out) return errno == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
    const bool written = fwrite(bytes, 1, size, out) == size && sync_file(out);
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
    } else if (errno != ENOENT) {
        unlink(temp);
        return ESP_FAIL;
    }
    if (rename(temp, path) != 0) {
        rename(backup, path);
        unlink(temp);
        return ESP_FAIL;
    }
    if (!valid_frame_file_locked(path, kWeatherName)) {
        unlink(path);
        rename(backup, path);
        return ESP_ERR_INVALID_CRC;
    }
    unlink(backup);
    return ESP_OK;
}

size_t board_sd_read_root(const char *name, void *bytes, size_t limit)
{
    if (!is_frame_name(name) || !bytes || !limit) return 0;
    std::lock_guard lock(s_sd_mutex);
    if (!s_card) return 0;
    char path[kFramePathBytes];
    bool found = false;
    if (resolve_frame_path_locked(name, path, sizeof(path), found) != ESP_OK || !found) return 0;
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
        const auto ascii_lower = [](unsigned char value) {
            return value >= 'A' && value <= 'Z'
                       ? static_cast<unsigned char>(value + ('a' - 'A'))
                       : value;
        };
        const unsigned char ca = ascii_lower(ua);
        const unsigned char cb = ascii_lower(ub);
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

    int count = 0;
    for (const char *folder : kFrameDirs) {
        DIR *dir = opendir(folder);
        if (dir == nullptr) continue;
        struct dirent *entry = nullptr;
        while ((entry = readdir(dir)) != nullptr) {
            const char *name = entry->d_name;
            if (!frame_entry(entry) || !frame_entry_is_canonical(folder, name)) continue;

            board_sd_frame_revision rev = {};
            if (validate_header) {
                size_t sz = 0;
                FILE *file = open_browse_frame(name, sz, &rev);
                if (file == nullptr) continue;
                fclose(file);
            } else {
                char path[kFramePathBytes];
                bool found = false;
                if (resolve_frame_path_locked(name, path, sizeof(path), found) != ESP_OK ||
                    !found) {
                    continue;
                }
                struct stat st = {};
                if (stat(path, &st) == 0) {
                    rev.bytes = static_cast<size_t>(st.st_size);
                    rev.modified = st.st_mtime;
                }
            }
            if (count == max_count &&
                !frame_before(rev, name, revs[count - 1], names[count - 1])) {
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
    }
    return count;
}

esp_err_t board_sd_reset_preflight(board_sd_reset_counts &counts, board_sd_card_id &card)
{
    counts = {};
    card = {};
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    if (s_legacy_migration_incomplete) {
        ESP_LOGW(kTag, "旧根目录迁移未完成，拒绝开始恢复出厂");
        return ESP_ERR_NOT_ALLOWED;
    }
    if (rename_journal_slots_present_locked()) {
        ESP_LOGW(kTag, "重命名日志尚未恢复，拒绝开始恢复出厂");
        return ESP_ERR_NOT_ALLOWED;
    }

    bool staging_exists = false;
    size_t staging_entries = 0;
    esp_err_t err = reset_staging_entries(staging_entries, staging_exists);
    if (err != ESP_OK) return err;
    if (staging_exists && staging_entries != 0) {
        ESP_LOGW(kTag, "恢复出厂暂存目录非空，先不删除任何文件");
        return ESP_ERR_NOT_ALLOWED;
    }
    bool components_exists = false;
    size_t component_entries = 0;
    err = reset_directory_entries(kResetComponents, component_entries, components_exists);
    if (err != ESP_OK) return err;
    if (components_exists && component_entries != 0) {
        ESP_LOGW(kTag, "恢复出厂组件暂存目录非空，先不修改任何文件");
        return ESP_ERR_NOT_ALLOWED;
    }
    ResetRootList list;
    err = scan_root_reset_locked(list, false);
    counts.photos = list.photo_count;
    counts.components = list.component_count;
    counts.uncertain = list.uncertain_count;
    if (err == ESP_OK) {
        if (!capture_card_identity_locked(s_card.load(), card)) return ESP_FAIL;
        ESP_LOGI(kTag, "恢复出厂预检：普通照片=%u，组件=%u，无法确认=%u",
                 static_cast<unsigned>(counts.photos), static_cast<unsigned>(counts.components),
                 static_cast<unsigned>(counts.uncertain));
    }
    return err;
}

esp_err_t board_sd_reset_stage_photos(const board_sd_card_id &card, board_sd_reset_counts &counts)
{
    counts = {};
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    if (!card_matches_locked(card)) {
        ESP_LOGE(kTag, "恢复出厂暂存时 SD 卡身份已变化，拒绝修改");
        return ESP_ERR_INVALID_STATE;
    }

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
        const char *path = list.photos[index];
        const char *name = path_basename(path);
        char target[sizeof(kResetStaging) + BOARD_SD_FRAME_NAME_BYTES + 2];
        int written = snprintf(target, sizeof(target), "%s/%s", kResetStaging, name);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(target)) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        struct stat target_info = {};
        if (stat(target, &target_info) == 0) {
            char staged_name[BOARD_SD_FRAME_NAME_BYTES] = {};
            err = unique_photo_name_locked(kResetStaging, name, staged_name, sizeof(staged_name));
            if (err != ESP_OK) break;
            written = snprintf(target, sizeof(target), "%s/%s", kResetStaging, staged_name);
            if (written < 0 || static_cast<size_t>(written) >= sizeof(target)) {
                err = ESP_ERR_INVALID_SIZE;
                break;
            }
        } else if (errno != ENOENT) {
            err = ESP_FAIL;
            break;
        }
        LUMEN_STORAGE_FAULT_POINT("factory.stage_before_move");
        if (LUMEN_STORAGE_FAIL_POINT("factory.stage_move")) {
            err = ESP_FAIL;
            break;
        }
        if (rename(path, target) != 0) {
            err = errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
        } else {
            LUMEN_STORAGE_FAULT_POINT("factory.stage_after_move");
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

esp_err_t board_sd_reset_rollback_photos(const board_sd_card_id &card)
{
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    if (!card_matches_locked(card)) return ESP_ERR_INVALID_STATE;
    return rollback_staged_photos_locked();
}

esp_err_t board_sd_reset_stage_components(const board_sd_card_id &card, board_sd_reset_counts &counts)
{
    counts = {};
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    if (!card_matches_locked(card)) {
        ESP_LOGE(kTag, "恢复出厂组件暂存时 SD 卡身份已变化，拒绝修改");
        return ESP_ERR_INVALID_STATE;
    }
    return stage_components_new_locked(card, counts);
}

esp_err_t board_sd_reset_rollback_components(const board_sd_card_id &card)
{
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    if (!card_matches_locked(card)) return ESP_ERR_INVALID_STATE;
    return rollback_component_transaction_new_locked();
}

esp_err_t board_sd_reset_finish_components(const board_sd_card_id &card)
{
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    if (!card_matches_locked(card)) {
        ESP_LOGW(kTag, "恢复出厂组件事务属于另一张 SD 卡，拒绝清理当前卡");
        return ESP_ERR_INVALID_STATE;
    }
    if (rename_journal_slots_present_locked()) {
        ESP_LOGW(kTag, "重命名日志尚未恢复，拒绝继续恢复出厂组件");
        return ESP_ERR_NOT_ALLOWED;
    }
    return finish_component_transaction_new_locked();
}

esp_err_t board_sd_reset_finish_photos(const board_sd_card_id &card, board_sd_reset_counts &counts)
{
    counts = {};
    std::lock_guard lock(s_sd_mutex);
    if (s_card == nullptr) return ESP_ERR_INVALID_STATE;
    if (!card_matches_locked(card)) {
        ESP_LOGW(kTag, "恢复出厂残留暂存属于另一张 SD 卡，拒绝清理当前卡");
        return ESP_ERR_INVALID_STATE;
    }
    if (rename_journal_slots_present_locked()) {
        ESP_LOGW(kTag, "重命名日志尚未恢复，拒绝继续恢复出厂");
        return ESP_ERR_NOT_ALLOWED;
    }

    ResetRootList list;
    esp_err_t err = scan_root_reset_locked(list, true);
    counts.photos = list.photo_count;
    counts.components = list.component_count;
    counts.uncertain = list.uncertain_count;
    for (size_t index = 0; err == ESP_OK && index < list.photo_count; ++index) {
        const char *path = list.photos[index];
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
