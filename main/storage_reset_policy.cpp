#include "storage_reset_policy.h"

#include <cstdlib>
#include <cstring>

#include "cJSON.h"
#include "storage_name.h"
#include "widget.h"

namespace lumenfolio::storage {
namespace {

bool has_bin_suffix(const char *name)
{
    if (name == nullptr) return false;
    const size_t length = strlen(name);
    return length >= 4 && same_name(name + length - 4, ".bin");
}

size_t widget_json_offset(const uint8_t *tail, size_t size, const char *&kind)
{
    kind = nullptr;
    if (tail == nullptr || size <= kWidgetPrefix || size > kWidgetLimit) return 0;
    if (memcmp(tail, "LFW1", 4) == 0) return kWidgetPrefix;
    if (memcmp(tail, "LFW3", 4) == 0) {
        if (size <= kAnnivPrefixBytes || size - kAnnivPrefixBytes > 4096) return 0;
        kind = "countdown";
        return kAnnivPrefixBytes;
    }
    if (memcmp(tail, "LFW2", 4) == 0) {
        if (size <= kCalHeaderBytes) return 0;
        const uint8_t *header = tail + kWidgetPrefix + kCalAtlasBytes + kCalQuotesBytes;
        const int start_day = int(header[0]) | (int(header[1]) << 8);
        const size_t day_count = size_t(header[2]) | (size_t(header[3]) << 8);
        if (!day_count || day_count > kCalMaxDays || start_day < 20089 || start_day >= 47482) return 0;
        const size_t offset = kCalHeaderBytes + day_count * kCalDayBytes;
        if (size <= offset || size - offset > 4096) return 0;
        kind = "calendar";
        return offset;
    }
    return 0;
}

bool replace_bool(cJSON *object, const char *key, bool value)
{
    for (;;) {
        cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
        if (item == nullptr) break;
        cJSON_DeleteItemFromObjectCaseSensitive(object, key);
    }
    return cJSON_AddBoolToObject(object, key, value) != nullptr;
}

bool replace_number(cJSON *object, const char *key, double value)
{
    for (;;) {
        cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
        if (item == nullptr) break;
        cJSON_DeleteItemFromObjectCaseSensitive(object, key);
    }
    return cJSON_AddNumberToObject(object, key, value) != nullptr;
}

void delete_all(cJSON *object, const char *key)
{
    for (;;) {
        cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
        if (item == nullptr) break;
        cJSON_DeleteItemFromObjectCaseSensitive(object, key);
    }
}

bool indexed_key(const char *key, const char *prefix)
{
    const size_t prefix_length = strlen(prefix);
    if (strncmp(key, prefix, prefix_length) != 0 || key[prefix_length] == '\0') return false;
    for (const char *cursor = key + prefix_length; *cursor != '\0'; ++cursor) {
        if (*cursor < '0' || *cursor > '9') return false;
    }
    return true;
}

bool nimble_peer_key(const char *key)
{
    // NimBLE 的 ble_store_nvs.c 为每个配对对象保存带数字下标的独立键；local_irk_* 是
    // 本机隐私地址身份，必须跨恢复出厂保留，其余未知键也不在清理白名单内。
    static constexpr const char *kPeerPrefixes[] = {
        "peer_sec_", "our_sec_", "cccd_sec_", "csfc_sec_", "ead_sec_", "p_dev_rec_", "rpa_rec_",
    };
    for (const char *prefix : kPeerPrefixes) {
        if (indexed_key(key, prefix)) return true;
    }
    return false;
}

}  // namespace

bool has_component_magic(const uint8_t *tail, size_t size)
{
    return tail != nullptr && size >= 4 &&
           (memcmp(tail, "LFW1", 4) == 0 || memcmp(tail, "LFW2", 4) == 0 ||
            memcmp(tail, "LFW3", 4) == 0);
}

bool widget_payload_valid(const uint8_t *tail, size_t size)
{
    const char *required_kind = nullptr;
    const size_t offset = widget_json_offset(tail, size, required_kind);
    if (offset == 0) return false;
    const char *json = reinterpret_cast<const char *>(tail + offset);
    const char *end = nullptr;
    cJSON *root = cJSON_ParseWithLengthOpts(json, size - offset, &end, false);
    if (root == nullptr || end != reinterpret_cast<const char *>(tail + size)) {
        cJSON_Delete(root);
        return false;
    }
    const cJSON *kind = cJSON_GetObjectItemCaseSensitive(root, "kind");
    const cJSON *title = cJSON_GetObjectItemCaseSensitive(root, "title");
    const cJSON *body = cJSON_GetObjectItemCaseSensitive(root, "body");
    bool valid = cJSON_IsObject(root) && cJSON_IsString(kind) && cJSON_IsString(title) &&
                 cJSON_IsString(body);
    if (valid) {
        const char *kind_value = kind->valuestring;
        valid = strcmp(kind_value, "calendar") == 0 || strcmp(kind_value, "memo") == 0 ||
                strcmp(kind_value, "countdown") == 0;
        if (valid && required_kind != nullptr) valid = strcmp(kind_value, required_kind) == 0;
        if (valid && strcmp(kind_value, "countdown") == 0) {
            const cJSON *target = cJSON_GetObjectItemCaseSensitive(root, "target");
            valid = cJSON_IsNumber(target) && target->valueint == target->valuedouble &&
                    target->valueint >= 0 && target->valueint <= 47481;
        }
    }
    cJSON_Delete(root);
    return valid;
}

ResetEntryKind classify_reset_entry(const char *name, bool regular, bool frame_valid,
                                    ResetTailKind tail_kind)
{
    if (!has_bin_suffix(name)) return ResetEntryKind::unrelated;
    if (!regular || !valid_frame_name(name)) return ResetEntryKind::uncertain;
    if (system_component_name(name)) {
        return frame_valid && tail_kind != ResetTailKind::unknown ? ResetEntryKind::component
                                                                 : ResetEntryKind::uncertain;
    }
    if (!frame_valid) return ResetEntryKind::uncertain;
    if (tail_kind == ResetTailKind::component) return ResetEntryKind::component;
    if (tail_kind == ResetTailKind::unknown) return ResetEntryKind::uncertain;
    return ResetEntryKind::ordinary_photo;
}

bool reset_nvs_entry(const char *namespace_name, const char *key, bool preserve_power_screen)
{
    if (namespace_name == nullptr || key == nullptr) return false;
    if (strcmp(namespace_name, "nimble_bond") == 0) return nimble_peer_key(key);
    if (strcmp(namespace_name, "qweather") == 0) return strcmp(key, "jwt") == 0;
    if (strcmp(namespace_name, "wifi") == 0) {
        return strcmp(key, "ssid") == 0 || strcmp(key, "password") == 0 ||
               strcmp(key, "standby") == 0;
    }
    if (strcmp(namespace_name, "power") == 0) {
        return strcmp(key, "frame_v1") == 0 ||
               (!preserve_power_screen && strcmp(key, "shut_scr") == 0);
    }
    if (strcmp(namespace_name, "nvs.net80211") == 0) {
        return strncmp(key, "sta.", 4) == 0;
    }
    return false;
}

char *build_playlist_reset_json(const char *existing, size_t existing_size, size_t &output_size)
{
    output_size = 0;
    cJSON *root = nullptr;
    if (existing != nullptr && existing_size != 0) {
        const char *end = nullptr;
        root = cJSON_ParseWithLengthOpts(existing, existing_size, &end, false);
        while (end != nullptr && end < existing + existing_size &&
               (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')) {
            ++end;
        }
        if (root != nullptr && end != existing + existing_size) {
            cJSON_Delete(root);
            root = nullptr;
        }
    }
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        root = cJSON_CreateObject();
    }
    if (root == nullptr) return nullptr;

    bool ok = replace_bool(root, "enabled", false) && replace_number(root, "minutes", 60);
    delete_all(root, "order");
    delete_all(root, "photos");
    cJSON *photos = cJSON_AddObjectToObject(root, "photos");
    ok = ok && photos != nullptr;

    cJSON *weather = cJSON_GetObjectItemCaseSensitive(root, "weather");
    if (!cJSON_IsObject(weather)) {
        delete_all(root, "weather");
        weather = cJSON_AddObjectToObject(root, "weather");
    } else {
        for (cJSON *item = weather->next; item != nullptr;) {
            cJSON *following = item->next;
            if (item->string != nullptr && strcmp(item->string, "weather") == 0) {
                cJSON_DetachItemViaPointer(root, item);
                cJSON_Delete(item);
            }
            item = following;
        }
    }
    ok = ok && weather != nullptr &&
         replace_bool(weather, "enabled", false) &&
         replace_number(weather, "minutes", 30) &&
         replace_number(weather, "hours", 12) &&
         replace_number(weather, "latitude", 39.12) &&
         replace_number(weather, "longitude", 117.20);
    if (!ok) {
        cJSON_Delete(root);
        return nullptr;
    }

    char *printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (printed == nullptr) return nullptr;
    output_size = strlen(printed);
    return printed;
}

void free_playlist_reset_json(char *json)
{
    cJSON_free(json);
}

}  // namespace lumenfolio::storage
