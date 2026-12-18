#include "widget_format.h"

#include <cstring>

#include "cJSON.h"
#include "storage_name.h"

namespace {

bool ascii_prefix(const char *name, const char *prefix, size_t length)
{
    if (name == nullptr) return false;
    for (size_t index = 0; index < length; ++index) {
        unsigned char left = static_cast<unsigned char>(name[index]);
        unsigned char right = static_cast<unsigned char>(prefix[index]);
        if (left >= 'A' && left <= 'Z') left = static_cast<unsigned char>(left + ('a' - 'A'));
        if (right >= 'A' && right <= 'Z') right = static_cast<unsigned char>(right + ('a' - 'A'));
        if (left != right) return false;
    }
    return true;
}

bool widget_instance_name(const char *name, const char *kind)
{
    const size_t kind_length = strlen(kind);
    const size_t prefix_length = 3 + kind_length + 1;
    const size_t total_length = prefix_length + 13 + 4;
    if (name == nullptr || strlen(name) != total_length ||
        !ascii_prefix(name, "LF-", 3) ||
        !ascii_prefix(name + 3, kind, kind_length) ||
        name[3 + kind_length] != '-') {
        return false;
    }
    for (size_t index = 0; index < 13; ++index) {
        const char digit = name[prefix_length + index];
        if (digit < '0' || digit > '9') return false;
    }
    return lumenfolio::storage::same_name(name + prefix_length + 13, ".bin");
}

WidgetKind kind_from_text(const char *text)
{
    if (text == nullptr) return WidgetKind::none;
    if (strcmp(text, "calendar") == 0) return WidgetKind::calendar;
    if (strcmp(text, "memo") == 0) return WidgetKind::memo;
    if (strcmp(text, "countdown") == 0) return WidgetKind::countdown;
    return WidgetKind::none;
}

}  // namespace

WidgetKind widget_filename_kind(const char *name)
{
    if (name == nullptr) return WidgetKind::none;
    if (lumenfolio::storage::same_name(name, "LF-calendar.bin")) return WidgetKind::calendar;
    if (lumenfolio::storage::same_name(name, "LF-memo.bin")) return WidgetKind::memo;
    if (lumenfolio::storage::same_name(name, "LF-countdown.bin")) return WidgetKind::countdown;
    if (widget_instance_name(name, "memo")) return WidgetKind::memo;
    if (widget_instance_name(name, "countdown")) return WidgetKind::countdown;
    return WidgetKind::none;
}

const char *widget_kind_name(WidgetKind kind)
{
    switch (kind) {
    case WidgetKind::calendar: return "calendar";
    case WidgetKind::memo: return "memo";
    case WidgetKind::countdown: return "countdown";
    case WidgetKind::none: break;
    }
    return "";
}

bool widget_payload_inspect(const uint8_t *data, size_t size, WidgetPayloadInfo *info)
{
    WidgetPayloadInfo parsed = {};
    if (info != nullptr) *info = parsed;
    if (data == nullptr || size <= kWidgetPrefix || size > kWidgetLimit) return false;

    size_t offset = 0;
    if (memcmp(data, "LFW1", 4) == 0) {
        parsed.version = 1;
        offset = kWidgetPrefix;
    } else if (memcmp(data, "LFW2", 4) == 0) {
        parsed.version = 2;
        if (size <= kCalHeaderBytes) return false;
        const uint8_t *header = data + kWidgetPrefix + kCalAtlasBytes + kCalQuotesBytes;
        const int start_day = int(header[0]) | (int(header[1]) << 8);
        const size_t day_count = size_t(header[2]) | (size_t(header[3]) << 8);
        if (!day_count || day_count > kCalMaxDays || start_day < 20089 || start_day >= 47482) {
            return false;
        }
        offset = kCalHeaderBytes + day_count * kCalDayBytes;
    } else if (memcmp(data, "LFW3", 4) == 0) {
        parsed.version = 3;
        offset = kAnnivPrefixBytes;
    } else {
        return false;
    }
    if (size <= offset || size - offset > kWidgetPayloadMaxBytes) return false;

    const char *json = reinterpret_cast<const char *>(data + offset);
    const char *end = nullptr;
    cJSON *root = cJSON_ParseWithLengthOpts(json, size - offset, &end, false);
    if (root == nullptr || end != reinterpret_cast<const char *>(data + size) ||
        !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }

    auto *kind = cJSON_GetObjectItemCaseSensitive(root, "kind");
    auto *title = cJSON_GetObjectItemCaseSensitive(root, "title");
    auto *body = cJSON_GetObjectItemCaseSensitive(root, "body");
    bool valid = cJSON_IsString(kind) && cJSON_IsString(title) && cJSON_IsString(body);
    parsed.kind = valid ? kind_from_text(kind->valuestring) : WidgetKind::none;
    if (valid && parsed.kind == WidgetKind::none) valid = false;
    if (valid && parsed.version == 2 && parsed.kind != WidgetKind::calendar) valid = false;
    if (valid && parsed.version == 3 && parsed.kind != WidgetKind::countdown) valid = false;

    int target = 0;
    if (valid && parsed.kind == WidgetKind::countdown) {
        const cJSON *target_item = cJSON_GetObjectItemCaseSensitive(root, "target");
        valid = cJSON_IsNumber(target_item) &&
                target_item->valueint == target_item->valuedouble &&
                target_item->valueint >= 0 && target_item->valueint <= 47481;
        if (valid) target = target_item->valueint;
    }
    if (valid) {
        for (const cJSON *item = root->child; item != nullptr; item = item->next) {
            const char *key = item->string;
            const bool recognized = key != nullptr &&
                (strcmp(key, "kind") == 0 || strcmp(key, "title") == 0 ||
                 strcmp(key, "body") == 0 ||
                 (parsed.kind == WidgetKind::countdown && strcmp(key, "target") == 0));
            if (!recognized) {
                parsed.user_data = true;
                break;
            }
        }
        if (title->valuestring[0] != '\0' || body->valuestring[0] != '\0' || target != 0) {
            parsed.user_data = true;
        }
        parsed.json_offset = offset;
    }
    cJSON_Delete(root);
    if (!valid) return false;
    if (info != nullptr) *info = parsed;
    return true;
}

size_t widget_json_offset(const uint8_t *data, size_t size)
{
    WidgetPayloadInfo info;
    return widget_payload_inspect(data, size, &info) ? info.json_offset : 0;
}

bool widget_payload_has_user_data(const uint8_t *data, size_t size)
{
    WidgetPayloadInfo info;
    return widget_payload_inspect(data, size, &info) && info.user_data;
}
