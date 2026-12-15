#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "cJSON.h"
#include "storage_name.h"
#include "storage_reset_policy.h"
#include "widget.h"

namespace {

int failures = 0;

void check(bool condition, const char *label)
{
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", label);
    ++failures;
}

void test_frame_names()
{
    using namespace lumenfolio::storage;
    check(!valid_frame_name(nullptr), "null frame name");
    check(valid_frame_name("a.bin"), "short ASCII frame name");
    check(valid_frame_name("照片.bin"), "UTF-8 frame name");
    check(valid_frame_name("Mixed.BIN"), "case-insensitive bin suffix");

    std::string max_name;
    for (int i = 0; i < 30; ++i) max_name += "照";
    max_name += "a.bin";
    check(max_name.size() == 95 && valid_frame_name(max_name.c_str()), "95-byte UTF-8 name accepted");
    const std::string too_long = max_name.substr(0, 90) + "aa.bin";
    check(too_long.size() == 96 && !valid_frame_name(too_long.c_str()), "96-byte name rejected");

    const char *invalid[] = {
        ".bin", "a.txt", " a.bin", ".a.bin", "a .bin", "a..bin", "a/b.bin", "a\\b.bin",
        "a:b.bin", "a*b.bin", "a?b.bin", "a\"b.bin", "a<b.bin", "a>b.bin", "a|b.bin",
        "CON.bin", "con.photo.bin", "NUL.bin", "COM1.bin", "lpt9.anything.bin",
    };
    for (const char *name : invalid) {
        check(!valid_frame_name(name), name);
    }
    const char control[] = {'a', '\x1f', 'b', '.', 'b', 'i', 'n', '\0'};
    const char bad_utf8[] = {'a', '\xc0', '\xaf', '.', 'b', 'i', 'n', '\0'};
    const char truncated_utf8[] = {'a', '\xe7', '\x85', '.', 'b', 'i', 'n', '\0'};
    const char c1_control_utf8[] = {'a', '\xc2', '\x85', '.', 'b', 'i', 'n', '\0'};
    check(!valid_frame_name(control), "control byte rejected");
    check(!valid_frame_name(bad_utf8), "UTF-8 overlong rejected");
    check(!valid_frame_name(truncated_utf8), "truncated UTF-8 rejected");
    check(!valid_frame_name(c1_control_utf8), "UTF-8 C1 control rejected");

    check(same_name("Photo.BIN", "photo.bin"), "ASCII case fold");
    check(!same_name("É.bin", "é.bin"), "non-ASCII bytes remain exact");
    check(system_component_name("weather.bin"), "weather protected");
    check(system_component_name("WEATHER.BIN"), "weather case variant protected");
    check(system_component_name("LF-calendar.bin"), "calendar protected");
    check(system_component_name("LF-memo-1234567890123.bin"), "memo variant protected");
    check(system_component_name("lf-countdown-1234567890123.bin"), "countdown variant protected");
    check(!system_component_name("holiday.bin"), "ordinary photo name");
}

void test_reset_classification()
{
    using namespace lumenfolio::storage;
    check(classify_reset_entry("notes.txt", true, true, ResetTailKind::none) == ResetEntryKind::unrelated,
          "non-bin remains unrelated");
    check(classify_reset_entry("photo.bin", false, true, ResetTailKind::none) == ResetEntryKind::uncertain,
          "directory named .bin preserved");
    check(classify_reset_entry("photo.bin", true, false, ResetTailKind::none) == ResetEntryKind::uncertain,
          "invalid frame preserved");
    check(classify_reset_entry("photo.bin", true, true, ResetTailKind::none) == ResetEntryKind::ordinary_photo,
          "plain valid photo removable");
    check(classify_reset_entry("photo.bin", true, true, ResetTailKind::thumbnail) ==
              ResetEntryKind::ordinary_photo,
          "photo with valid embedded thumbnail removable");
    check(classify_reset_entry("photo.bin", true, true, ResetTailKind::unknown) == ResetEntryKind::uncertain,
          "unknown trailing area preserved");
    check(classify_reset_entry("renamed.bin", true, true, ResetTailKind::component) ==
              ResetEntryKind::component,
          "content-detected component preserved");
    check(classify_reset_entry("weather.bin", true, true, ResetTailKind::none) == ResetEntryKind::component,
          "weather component preserved");
    check(classify_reset_entry("weather.bin", true, true, ResetTailKind::thumbnail) ==
              ResetEntryKind::component,
          "weather with tail preserved");
    check(classify_reset_entry("weather.bin", true, true, ResetTailKind::unknown) == ResetEntryKind::uncertain,
          "malformed weather preserved as uncertain");
    check(classify_reset_entry("weather.bin", true, false, ResetTailKind::none) == ResetEntryKind::uncertain,
          "invalid weather frame preserved");
    check(classify_reset_entry("LF-calendar.bin", true, true, ResetTailKind::none) == ResetEntryKind::component,
          "LF component name protected even without tail");
}

void test_nvs_policy()
{
    using lumenfolio::storage::reset_nvs_entry;
    check(reset_nvs_entry("nimble_bond", "peer_sec_0", false), "BLE bond cleared");
    check(reset_nvs_entry("nimble_bond", "our_sec_0", false), "BLE local security cleared");
    check(reset_nvs_entry("nimble_bond", "cccd_sec_0", false), "BLE CCCD cleared");
    check(reset_nvs_entry("nimble_bond", "csfc_sec_0", false), "BLE CSFC cleared");
    check(reset_nvs_entry("nimble_bond", "ead_sec_0", false), "BLE encrypted adv data cleared");
    check(reset_nvs_entry("nimble_bond", "p_dev_rec_0", false), "BLE peer record cleared");
    check(reset_nvs_entry("nimble_bond", "rpa_rec_0", false), "BLE RPA record cleared");
    check(!reset_nvs_entry("nimble_bond", "local_irk_0", false), "BLE local IRK preserved");
    check(!reset_nvs_entry("nimble_bond", "local_irk_1", true), "BLE local IRK preserved for low power");
    check(!reset_nvs_entry("nimble_bond", "peer_sec_x", false), "malformed BLE peer key preserved");
    check(!reset_nvs_entry("nimble_bond", "peer_sec_", false), "empty BLE suffix preserved");
    check(!reset_nvs_entry("nimble_bond", "vendor_future", false), "unknown BLE key preserved");
    check(reset_nvs_entry("qweather", "jwt", false), "weather credential cleared");
    check(!reset_nvs_entry("qweather", "unknown", false), "unknown weather key preserved");
    check(reset_nvs_entry("wifi", "ssid", false), "Wi-Fi SSID cleared");
    check(reset_nvs_entry("wifi", "password", false), "Wi-Fi password cleared");
    check(reset_nvs_entry("wifi", "standby", false), "BLE standby cleared");
    check(!reset_nvs_entry("wifi", "future_setting", false), "unknown Wi-Fi setting preserved");
    check(reset_nvs_entry("power", "frame_v1", false), "display restore reference cleared");
    check(reset_nvs_entry("power", "shut_scr", false), "normal screen marker cleared");
    check(!reset_nvs_entry("power", "shut_scr", true), "low-power screen marker preserved");
    check(!reset_nvs_entry("power", "chg_drop_mv", false), "battery calibration preserved");
    check(reset_nvs_entry("nvs.net80211", "sta.ssid", false), "Wi-Fi driver user copy cleared");
    check(!reset_nvs_entry("nvs.net80211", "ap.ssid", false), "unrelated driver key preserved");
}

void test_widget_tail()
{
    using namespace lumenfolio::storage;
    const std::string json = R"({"kind":"memo","title":"t","body":"b"})";
    std::vector<uint8_t> tail(kWidgetPrefix + json.size(), 0);
    std::memcpy(tail.data(), "LFW1", 4);
    std::memcpy(tail.data() + kWidgetPrefix, json.data(), json.size());
    check(has_component_magic(tail.data(), tail.size()), "LFW1 magic detected");
    check(widget_payload_valid(tail.data(), tail.size()), "valid widget payload accepted");

    tail[kWidgetPrefix + 1] = 'x';
    check(!widget_payload_valid(tail.data(), tail.size()), "malformed widget payload rejected");
    std::memcpy(tail.data(), "LFW9", 4);
    check(!has_component_magic(tail.data(), tail.size()), "unknown component generation rejected");
    check(!widget_payload_valid(tail.data(), tail.size()), "unknown component generation cannot classify photo");

    const std::string calendar_json = R"({"kind":"calendar","title":"t","body":"b"})";
    std::vector<uint8_t> calendar(kCalHeaderBytes + kCalDayBytes + calendar_json.size(), 0);
    std::memcpy(calendar.data(), "LFW2", 4);
    uint8_t *calendar_header = calendar.data() + kWidgetPrefix + kCalAtlasBytes + kCalQuotesBytes;
    calendar_header[0] = 0x89;
    calendar_header[1] = 0x4e;
    calendar_header[2] = 1;
    calendar_header[3] = 0;
    std::memcpy(calendar.data() + kCalHeaderBytes + kCalDayBytes, calendar_json.data(), calendar_json.size());
    check(widget_payload_valid(calendar.data(), calendar.size()), "valid LFW2 calendar payload accepted");

    const std::string countdown_json = R"({"kind":"countdown","title":"t","body":"b","target":100})";
    std::vector<uint8_t> countdown(kAnnivPrefixBytes + countdown_json.size(), 0);
    std::memcpy(countdown.data(), "LFW3", 4);
    std::memcpy(countdown.data() + kAnnivPrefixBytes, countdown_json.data(), countdown_json.size());
    check(widget_payload_valid(countdown.data(), countdown.size()), "valid LFW3 countdown payload accepted");
}

void test_playlist_reset_json()
{
    using namespace lumenfolio::storage;
    const char *input =
        R"({"enabled":true,"minutes":15,"order":["old.bin","weather.bin"],"photos":{"old.bin":{"enabled":false,"minutes":5}},"weather":{"enabled":true,"minutes":90,"hours":24,"latitude":10.5,"longitude":20.25,"extra":"kept"},"custom":{"value":7}})";
    size_t length = 0;
    char *output = build_playlist_reset_json(input, std::strlen(input), length);
    check(output != nullptr && length == std::strlen(output), "reset JSON built");
    cJSON *root = output ? cJSON_ParseWithLength(output, length + 1) : nullptr;
    check(cJSON_IsObject(root), "reset JSON parses to object");
    const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(root, "enabled");
    const cJSON *minutes = cJSON_GetObjectItemCaseSensitive(root, "minutes");
    const cJSON *order = cJSON_GetObjectItemCaseSensitive(root, "order");
    const cJSON *photos = cJSON_GetObjectItemCaseSensitive(root, "photos");
    const cJSON *weather = cJSON_GetObjectItemCaseSensitive(root, "weather");
    const cJSON *custom = cJSON_GetObjectItemCaseSensitive(root, "custom");
    const cJSON *extra = weather ? cJSON_GetObjectItemCaseSensitive(weather, "extra") : nullptr;
    check(cJSON_IsFalse(enabled), "slideshow disabled");
    check(cJSON_IsNumber(minutes) && minutes->valueint == 60, "slideshow default duration");
    check(order == nullptr, "custom order cleared");
    check(cJSON_IsObject(photos) && photos->child == nullptr, "photo rules cleared");
    check(cJSON_IsObject(weather), "weather defaults present");
    check(weather && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(weather, "enabled")),
          "weather disabled");
    const cJSON *weather_minutes = weather ? cJSON_GetObjectItemCaseSensitive(weather, "minutes") : nullptr;
    const cJSON *weather_hours = weather ? cJSON_GetObjectItemCaseSensitive(weather, "hours") : nullptr;
    const cJSON *lat = weather ? cJSON_GetObjectItemCaseSensitive(weather, "latitude") : nullptr;
    const cJSON *lon = weather ? cJSON_GetObjectItemCaseSensitive(weather, "longitude") : nullptr;
    check(cJSON_IsNumber(weather_minutes) && weather_minutes->valueint == 30, "weather default duration");
    check(cJSON_IsNumber(weather_hours) && weather_hours->valueint == 12, "weather default hours");
    check(lat && lat->valuedouble == 39.12, "weather default latitude");
    check(lon && lon->valuedouble == 117.20, "weather default longitude");
    check(cJSON_IsString(extra) && std::strcmp(extra->valuestring, "kept") == 0,
          "unknown weather extension preserved");
    check(cJSON_IsObject(custom) && cJSON_GetObjectItemCaseSensitive(custom, "value")->valueint == 7,
          "unknown playlist extension preserved");
    cJSON_Delete(root);
    free_playlist_reset_json(output);

    size_t default_length = 0;
    char *defaults = build_playlist_reset_json(nullptr, 0, default_length);
    check(defaults != nullptr && default_length > 0, "default JSON works without existing file");
    free_playlist_reset_json(defaults);

    const char *duplicates =
        R"({"enabled":true,"enabled":true,"minutes":15,"minutes":5,"order":["old.bin"],"order":["new.bin"],"photos":{"old.bin":{"enabled":false}},"photos":{},"weather":{"enabled":true,"enabled":true,"minutes":90,"hours":24,"latitude":1,"longitude":2,"extra":"kept"},"weather":{"enabled":false}})";
    size_t duplicate_length = 0;
    char *deduplicated =
        build_playlist_reset_json(duplicates, std::strlen(duplicates), duplicate_length);
    cJSON *duplicate_root =
        deduplicated ? cJSON_ParseWithLength(deduplicated, duplicate_length + 1) : nullptr;
    auto count_key = [](const cJSON *object, const char *key) {
        int count = 0;
        for (const cJSON *item = object ? object->child : nullptr; item != nullptr; item = item->next) {
            if (item->string != nullptr && std::strcmp(item->string, key) == 0) ++count;
        }
        return count;
    };
    check(count_key(duplicate_root, "enabled") == 1, "duplicate slideshow switch normalized");
    check(count_key(duplicate_root, "minutes") == 1, "duplicate slideshow duration normalized");
    check(count_key(duplicate_root, "order") == 0, "duplicate order arrays removed");
    check(count_key(duplicate_root, "photos") == 1, "duplicate photo tables normalized");
    check(count_key(duplicate_root, "weather") == 1, "duplicate weather objects normalized");
    const cJSON *duplicate_weather =
        duplicate_root ? cJSON_GetObjectItemCaseSensitive(duplicate_root, "weather") : nullptr;
    check(count_key(duplicate_weather, "enabled") == 1, "duplicate weather switch normalized");
    const cJSON *duplicate_extra =
        duplicate_weather ? cJSON_GetObjectItemCaseSensitive(duplicate_weather, "extra") : nullptr;
    check(cJSON_IsString(duplicate_extra) && std::strcmp(duplicate_extra->valuestring, "kept") == 0,
          "duplicate weather keeps unknown extension");
    cJSON_Delete(duplicate_root);
    free_playlist_reset_json(deduplicated);
}

}  // namespace

int main()
{
    test_frame_names();
    test_reset_classification();
    test_nvs_policy();
    test_widget_tail();
    test_playlist_reset_json();
    if (failures != 0) {
        std::fprintf(stderr, "%d storage policy test(s) failed\n", failures);
        return 1;
    }
    std::puts("storage policy tests passed");
    return 0;
}
