#include "host_storage/shim.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

#include "board_sd.h"
#include "cJSON.h"
#include "display_reference.h"
#include "embedded_frame.h"
#include "epd_frame.h"
#include "factory_reset.cpp"
#include "playlist.h"
#include "reset_marker.h"
#include "storage_name.h"
#include "storage_reset_policy.h"
#include "widget.h"
#include "template_payload.h"

namespace fs = std::filesystem;

namespace {

int failures = 0;
fs::path root_path;
int checks = 0;

struct CardPair {
    board_sd_card_id first;
    board_sd_card_id second;
};

board_sd_card_id make_card(uint32_t serial, uint32_t mfg, const char *name, uint32_t date)
{
    board_sd_card_id card = {};
    card.mfg_id = mfg;
    card.oem_id = 0x534d;
    std::strncpy(card.name, name, sizeof(card.name) - 1);
    card.revision = 0x10;
    card.serial = serial;
    card.date = date;
    return card;
}

const CardPair kCards = {
    make_card(0x11223344, 0x03, "SD4GB", 0x018b),
    make_card(0x55667788, 0x03, "SD4GB", 0x018b),
};

std::wstring utf8_to_wide(const std::string &text)
{
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) return {};
    std::wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                        result.data(), length);
    return result;
}

std::string wide_to_utf8(const std::wstring &text)
{
    if (text.empty()) return {};
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (length <= 0) return {};
    std::string result(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(),
                        length, nullptr, nullptr);
    return result;
}

fs::path from_utf8(const std::string &text)
{
    return fs::path(utf8_to_wide(text));
}

void check(bool condition, const std::string &label)
{
    ++checks;
    if (condition) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", label.c_str());
}

std::string lower_ascii(std::string value)
{
    for (char &ch : value) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return value;
}

fs::path test_path(const std::string &relative)
{
    return root_path / from_utf8(relative);
}

void write_bytes(const fs::path &path, const std::vector<uint8_t> &bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!bytes.empty()) stream.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

void write_text(const fs::path &path, const std::string &text)
{
    fs::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::vector<uint8_t> read_bytes(const fs::path &path)
{
    std::ifstream stream(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
}

std::string read_text(const fs::path &path)
{
    const auto bytes = read_bytes(path);
    return std::string(bytes.begin(), bytes.end());
}

std::vector<std::string> directory_names(const fs::path &directory)
{
    std::vector<std::string> names;
    if (!fs::exists(directory)) return names;
    for (const auto &entry : fs::directory_iterator(directory)) {
        names.push_back(wide_to_utf8(entry.path().filename().wstring()));
    }
    std::sort(names.begin(), names.end());
    return names;
}

bool has_exact_name(const fs::path &directory, const std::string &name)
{
    const auto names = directory_names(directory);
    return std::find(names.begin(), names.end(), name) != names.end();
}

bool has_frame_anywhere(const std::string &name)
{
    return fs::exists(test_path("image/" + name)) || fs::exists(test_path("LumenFolio/" + name)) ||
           fs::exists(test_path(name));
}

std::vector<uint8_t> photo_frame(size_t payload_bytes = 8)
{
    std::vector<uint8_t> frame(EPD_FRAME_ZLIB_HEADER_BYTES + payload_bytes, 0);
    std::memcpy(frame.data(), "EPD2", 4);
    frame[8] = static_cast<uint8_t>(EPD_FRAME_WIDTH & 0xff);
    frame[9] = static_cast<uint8_t>(EPD_FRAME_WIDTH >> 8);
    frame[10] = static_cast<uint8_t>(EPD_FRAME_HEIGHT & 0xff);
    frame[11] = static_cast<uint8_t>(EPD_FRAME_HEIGHT >> 8);
    frame[12] = static_cast<uint8_t>(payload_bytes & 0xff);
    frame[13] = static_cast<uint8_t>((payload_bytes >> 8) & 0xff);
    frame[14] = static_cast<uint8_t>((payload_bytes >> 16) & 0xff);
    frame[15] = static_cast<uint8_t>((payload_bytes >> 24) & 0xff);
    for (size_t index = EPD_FRAME_ZLIB_HEADER_BYTES; index < frame.size(); ++index) {
        frame[index] = static_cast<uint8_t>(index);
    }
    return frame;
}

std::vector<uint8_t> component_photo_frame(
    const std::string &json = R"({"kind":"memo","title":"t","body":"b"})")
{
    auto frame = photo_frame();
    const size_t old_size = frame.size();
    frame.resize(old_size + kWidgetPrefix + json.size(), 0);
    std::memcpy(frame.data() + old_size, "LFW1", 4);
    std::memcpy(frame.data() + old_size + kWidgetPrefix, json.data(), json.size());
    return frame;
}

std::optional<std::string> persisted_display_name()
{
    const auto bytes = hostNvsGet("power", "frame_v1");
    if (!bytes || bytes->size() != sizeof(lumenfolio::storage::FrameReference)) return std::nullopt;
    lumenfolio::storage::FrameReference reference = {};
    std::memcpy(&reference, bytes->data(), sizeof(reference));
    return std::string(reference.name);
}

void set_display_reference(uint32_t card_serial, const std::string &name)
{
    lumenfolio::storage::FrameReference reference = {};
    reference.card = card_serial;
    reference.index = 3;
    strlcpy(reference.name, name.c_str(), sizeof(reference.name));
    hostNvsPutBlob("power", "frame_v1", &reference, sizeof(reference));
}

class Fixture {
public:
    explicit Fixture(const board_sd_card_id &card = kCards.first)
    {
        playlist_reset_restore_state();
        board_sd_test_clear_card();
        hostResetNvs();
        hostClearFaults();
        hostClearEvents();
        hostResetHttp();
        hostResetAppState();
        std::error_code error;
        fs::remove_all(root_path, error);
        fs::create_directories(test_path("LumenFolio"));
        board_sd_test_set_card_identity(card);
        hostNvsPutU8("power", "chg_drop_mv", 140);
    }

    ~Fixture()
    {
        board_sd_test_clear_card();
    }
};

void load_playlist(bool load_saved = true)
{
    playlist_reset_restore_state();
    check(playlist_init(load_saved) == ESP_OK, "playlist_init succeeds");
}

void write_playlist(const std::string &json)
{
    write_text(test_path("LumenFolio/playlist.json"), json);
}

cJSON *parse_playlist()
{
    const std::string text = read_text(test_path("LumenFolio/playlist.json"));
    cJSON *root = cJSON_ParseWithOpts(text.c_str(), nullptr, true);
    check(cJSON_IsObject(root), "playlist.json parses");
    return root;
}

bool order_has(const cJSON *root, const std::string &name)
{
    const cJSON *order = cJSON_GetObjectItemCaseSensitive(root, "order");
    if (!cJSON_IsArray(order)) return false;
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, order) {
        if (cJSON_IsString(item) && std::strcmp(item->valuestring, name.c_str()) == 0) return true;
    }
    return false;
}

int order_count(const cJSON *root)
{
    const cJSON *order = cJSON_GetObjectItemCaseSensitive(root, "order");
    if (!cJSON_IsArray(order)) return 0;
    int count = 0;
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, order) {
        (void)item;
        ++count;
    }
    return count;
}

bool photos_has_name(const cJSON *root, const std::string &name)
{
    const cJSON *photos = cJSON_GetObjectItemCaseSensitive(root, "photos");
    if (!cJSON_IsObject(photos)) return false;
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, photos) {
        if (item->string != nullptr && lumenfolio::storage::same_name(item->string, name.c_str())) return true;
    }
    return false;
}

int photos_matching_count(const cJSON *root, const std::string &name)
{
    const cJSON *photos = cJSON_GetObjectItemCaseSensitive(root, "photos");
    if (!cJSON_IsObject(photos)) return 0;
    int count = 0;
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, photos) {
        if (item->string != nullptr && lumenfolio::storage::same_name(item->string, name.c_str())) ++count;
    }
    return count;
}

int photos_count(const cJSON *root)
{
    const cJSON *photos = cJSON_GetObjectItemCaseSensitive(root, "photos");
    if (!cJSON_IsObject(photos)) return 0;
    int count = 0;
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, photos) {
        (void)item;
        ++count;
    }
    return count;
}

void write_rename_fixture(const std::string &name = "old.bin", bool case_variant = false)
{
    write_bytes(test_path(name), photo_frame());
    const std::string playlist =
        std::string(R"({"enabled":true,"minutes":10,"order":[")") + name +
        R"(","weather.bin"],"photos":{")" + name +
        R"(":{"enabled":false,"minutes":5},"weather.bin":{"enabled":true,"minutes":15}},"weather":{"enabled":true,"minutes":15,"hours":12,"latitude":39.12,"longitude":117.20},"custom":{"kept":7}})";
    write_playlist(playlist);
    set_display_reference(kCards.first.serial, name);
    load_playlist(true);
    if (case_variant) playlist_reset_restore_state();
}

void verify_rename_references(const std::string &old_name, const std::string &new_name,
                              int expected_minutes = 5, bool expected_enabled = false)
{
    cJSON *root = parse_playlist();
    check(order_has(root, new_name), "order uses new exact name");
    check(!order_has(root, old_name) || old_name == new_name, "order has no old exact name");
    check(order_count(root) == 2, "order keeps weather entry without duplicates");
    check(photos_has_name(root, new_name) && photos_matching_count(root, new_name) == 1,
          "photo rule has one new-name entry");
    const cJSON *photos = cJSON_GetObjectItemCaseSensitive(root, "photos");
    check(old_name == new_name || cJSON_GetObjectItemCaseSensitive(photos, old_name.c_str()) == nullptr,
          "photo rule has no old exact name");
    const cJSON *rule = photos ? cJSON_GetObjectItemCaseSensitive(photos, new_name.c_str()) : nullptr;
    const cJSON *enabled = rule ? cJSON_GetObjectItemCaseSensitive(rule, "enabled") : nullptr;
    const cJSON *minutes = rule ? cJSON_GetObjectItemCaseSensitive(rule, "minutes") : nullptr;
    check(rule && cJSON_IsBool(enabled) && cJSON_IsTrue(enabled) == expected_enabled &&
              minutes && minutes->valueint == expected_minutes,
          "photo rule content preserved");
    check(cJSON_GetObjectItemCaseSensitive(root, "custom") != nullptr, "unknown playlist field preserved");
    cJSON_Delete(root);
    check(persisted_display_name() == new_name, "display reference renamed");
}

void verify_old_state(const std::string &old_name)
{
    cJSON *root = parse_playlist();
    check(order_has(root, old_name), "playlist order restored to old name");
    check(photos_has_name(root, old_name), "photo rule restored to old name");
    cJSON_Delete(root);
    check(persisted_display_name() == old_name, "display reference restored to old name");
}

void verify_no_rename_leftovers(const std::vector<std::string> &allowed_temps = {})
{
    check(!board_sd_rename_journal_pending(), "rename journal cleared");
    check(fs::exists(test_path("LumenFolio/rename.journal.a")) == false, "journal A absent");
    check(fs::exists(test_path("LumenFolio/rename.journal.b")) == false, "journal B absent");
    check(fs::exists(test_path("LumenFolio/rename.journal.new")) == false, "journal new absent");
    for (const auto &name : directory_names(root_path)) {
        if (std::find(allowed_temps.begin(), allowed_temps.end(), name) != allowed_temps.end()) continue;
        check(name.find("LumenFolio-rename-") != 0 ||
                  name.compare(name.size() >= 4 ? name.size() - 4 : 0, 4, ".tmp") != 0,
              "no root rename temp left: " + name);
    }
}

void test_marker_and_policy()
{
    const auto &card = kCards.first;
    uint8_t encoded[kResetMarkerBytes] = {};
    reset_marker_encode(card, encoded);
    board_sd_card_id decoded = {};
    check(reset_marker_decode(encoded, sizeof(encoded), decoded), "marker decodes");
    check(std::memcmp(&decoded, &card, sizeof(card)) == 0, "marker round-trips full CID");
    encoded[17] ^= 0x01;
    check(!reset_marker_decode(encoded, sizeof(encoded), decoded), "marker rejects CRC mismatch");
    encoded[17] ^= 0x01;
    check(!reset_marker_decode(encoded, sizeof(encoded) - 1, decoded), "marker rejects short buffer");
    board_sd_card_id raw_name_card = card;
    std::memcpy(raw_name_card.name, "12345678", sizeof(raw_name_card.name));
    reset_marker_encode(raw_name_card, encoded);
    check(reset_marker_decode(encoded, sizeof(encoded), decoded) &&
              std::memcmp(decoded.name, "12345678", 8) == 0,
          "marker preserves an 8-byte non-NUL CID name");

    using lumenfolio::storage::reset_nvs_entry;
    check(!reset_nvs_entry("nimble_bond", "local_irk_0", false), "local IRK preserved");
    check(!reset_nvs_entry("nimble_bond", "local_irk_1", true), "local IRK index preserved");
    check(reset_nvs_entry("nimble_bond", "peer_sec_0", false), "peer sec cleared");
    check(reset_nvs_entry("nimble_bond", "our_sec_0", false), "our sec cleared");
    check(reset_nvs_entry("nimble_bond", "cccd_sec_0", false), "CCCD cleared");
    check(reset_nvs_entry("nimble_bond", "csfc_sec_0", false), "CSFC cleared");
    check(reset_nvs_entry("nimble_bond", "ead_sec_0", false), "encrypted adv data cleared");
    check(reset_nvs_entry("nimble_bond", "p_dev_rec_0", false), "peer dev record cleared");
    check(reset_nvs_entry("nimble_bond", "rpa_rec_0", false), "RPA record cleared");
    check(!reset_nvs_entry("nimble_bond", "peer_sec_x", false), "malformed peer key preserved");
    check(!reset_nvs_entry("nimble_bond", "vendor_future", false), "unknown BLE key preserved");
}

void test_embedded_frame_decode_buffer_order()
{
    uint8_t drawable[4] = {1, 2, 3, 4};
    uint8_t workspace[4] = {5, 6, 7, 8};
    hostResetEpdFrameProbe();
    hostSetEpdFrameDecodeResult(ESP_OK);
    check(epd_decode_and_draw_frame(nullptr, nullptr, 0, drawable, workspace) == ESP_OK,
          "embedded frame decode helper succeeds");
    check(hostEpdFrameDecodeCalled(), "embedded frame decode called");
    check(hostEpdFrameDecodePixels() == drawable, "decoded pixels target drawable buffer");
    check(hostEpdFrameDecodeCompressed() == workspace, "compressed workspace is separate");
    check(hostEpdFrameDrawCalled(), "decoded drawable is drawn");
    check(hostEpdFrameDrawRows() == drawable, "draw rows reads decoded pixels not workspace");
    check(hostEpdFrameDrawRows() != workspace, "workspace is never drawn");

    hostResetEpdFrameProbe();
    hostSetEpdFrameDecodeResult(ESP_FAIL);
    check(epd_decode_and_draw_frame(nullptr, nullptr, 0, drawable, workspace) == ESP_FAIL,
          "embedded frame decode error propagates");
    check(hostEpdFrameDecodeCalled(), "failed embedded frame still attempted decode");
    check(!hostEpdFrameDrawCalled(), "failed embedded frame does not draw partial data");

    hostResetEpdFrameProbe();
    hostSetEpdFrameDecodeResult(ESP_OK);
    check(epd_decode_and_draw_frame(nullptr, nullptr, 0, drawable, drawable) == ESP_ERR_INVALID_ARG,
          "embedded frame rejects overlapping buffers");
    check(!hostEpdFrameDecodeCalled() && !hostEpdFrameDrawCalled(),
          "overlapping buffers fail before decode or draw");
    hostResetEpdFrameProbe();
}

void test_rename_basic_and_protection()
{
    Fixture fixture;
    write_rename_fixture("old.bin");
    const auto result_ok = ESP_OK;
    PlaylistRenameResult result = {};
    const esp_err_t err = playlist_rename_frame("old.bin", "new.bin", result);
    check(err == result_ok, "basic rename succeeds");
    check(result.renamed && result.playlist_changed && result.display_changed, "basic rename reports references");
    check(has_exact_name(root_path, "new.bin") && !has_exact_name(root_path, "old.bin"), "basic names swapped");
    verify_rename_references("old.bin", "new.bin");
    verify_no_rename_leftovers();

    Fixture utf8;
    std::string long_name;
    for (int index = 0; index < 30; ++index) long_name += "照";
    long_name += "a.bin";
    check(long_name.size() == 95, "UTF-8 target is exactly 95 bytes");
    write_rename_fixture("before.bin");
    result = {};
    check(playlist_rename_frame("before.bin", long_name.c_str(), result) == ESP_OK, "95-byte UTF-8 rename succeeds");
    check(has_exact_name(root_path, long_name) && !has_exact_name(root_path, "before.bin"),
          "95-byte UTF-8 file moved");
    verify_rename_references("before.bin", long_name);
    verify_no_rename_leftovers();

    Fixture protected_fixture;
    write_rename_fixture("photo.bin");
    write_bytes(test_path("weather.bin"), photo_frame());
    write_bytes(test_path("LF-calendar.bin"), photo_frame());
    write_bytes(test_path("LF-memo-123.bin"), photo_frame());
    write_bytes(test_path("renamed-calendar.bin"), component_photo_frame());
    write_bytes(test_path("target.bin"), photo_frame());
    write_playlist(R"({"enabled":false,"minutes":60,"photos":{}})");
    load_playlist(true);
    result = {};
    check(playlist_rename_frame("weather.bin", "weather2.bin", result) == ESP_ERR_NOT_SUPPORTED,
          "weather source protected");
    check(playlist_rename_frame("photo.bin", "LF-future.bin", result) == ESP_ERR_NOT_SUPPORTED,
          "component target protected");
    check(playlist_rename_frame("LF-calendar.bin", "calendar.bin", result) == ESP_ERR_NOT_SUPPORTED,
          "calendar variant source protected");
    check(playlist_rename_frame("renamed-calendar.bin", "calendar2.bin", result) == ESP_ERR_NOT_SUPPORTED,
          "content-detected component protected");
    check(playlist_rename_frame("photo.bin", "target.bin", result) == ESP_ERR_NOT_ALLOWED,
          "case-insensitive target conflict rejected");
    check(has_exact_name(root_path, "photo.bin") && has_exact_name(root_path, "target.bin"),
          "conflict leaves both files intact");
    check(playlist_rename_frame("photo.bin", "renamed-calendar.bin", result) == ESP_ERR_NOT_SUPPORTED,
          "content-detected component target protected");
    check(playlist_rename_frame("photo.bin", "WEATHER.BIN", result) == ESP_ERR_NOT_SUPPORTED,
          "case-variant weather target protected");
    write_bytes(test_path("unknown.bin"), std::vector<uint8_t>{'b', 'a', 'd'});
    check(playlist_rename_frame("photo.bin", "unknown.bin", result) == ESP_ERR_NOT_ALLOWED,
          "unknown target file cannot be overwritten");
    check(read_text(test_path("unknown.bin")) == "bad", "unknown target content preserved");
    write_bytes(test_path("bad.bin"), std::vector<uint8_t>{'b', 'a', 'd'});
    check(playlist_rename_frame("bad.bin", "bad2.bin", result) == ESP_ERR_INVALID_RESPONSE,
          "invalid frame rename rejected");
    check(!board_sd_rename_journal_pending(), "rejected renames leave no journal");
}

void test_rename_exact_request_and_content_identity()
{
    {
        Fixture fixture;
        write_rename_fixture("Photo.bin");
        PlaylistRenameResult result = {};
        check(playlist_rename_frame("photo.bin", "photo.bin", result) == ESP_OK,
              "exact same request succeeds when disk case differs");
        check(!result.renamed && !result.playlist_changed && !result.display_changed,
              "exact same request does not recase or touch references");
        check(has_exact_name(root_path, "Photo.bin") && !has_exact_name(root_path, "photo.bin"),
              "exact same request preserves disk casing");
        verify_old_state("Photo.bin");
        verify_no_rename_leftovers();
    }
    {
        Fixture fixture;
        write_rename_fixture("Photo.bin");
        PlaylistRenameResult result = {};
        check(playlist_rename_frame("photo.bin", "Photo.bin", result) == ESP_OK,
              "request using actual disk case succeeds as no-op");
        check(!result.renamed && !result.playlist_changed && !result.display_changed,
              "actual-case request reports no rename");
        check(has_exact_name(root_path, "Photo.bin"), "actual-case request keeps file");
        verify_no_rename_leftovers();
    }
    {
        Fixture fixture;
        const std::vector<uint8_t> original = photo_frame();
        write_bytes(test_path("old.bin"), original);
        write_playlist(R"({"enabled":false,"minutes":60,"order":["old.bin"],"photos":{}})");
        load_playlist(true);
        board_sd_rename_info info = {};
        check(board_sd_rename_prepare("old.bin", "new.bin", info) == ESP_OK, "prepare succeeds");
        check(info.changed && board_sd_rename_journal_pending(), "prepare persists journal");
        std::vector<uint8_t> altered = original;
        altered.back() ^= 0x5a;
        write_bytes(test_path("old.bin"), altered);
        check(board_sd_rename_apply(info) == ESP_ERR_INVALID_CRC,
              "apply rejects same-size altered source");
        check(has_exact_name(root_path, "old.bin") && !has_exact_name(root_path, "new.bin"),
              "CRC mismatch does not move file");
        check(read_bytes(test_path("old.bin")) == altered, "CRC mismatch leaves file bytes untouched");
        write_bytes(test_path("old.bin"), original);
        check(board_sd_rename_apply(info) == ESP_OK, "restored exact source can apply");
        check(board_sd_rename_finish() == ESP_OK, "finish clears journal after direct apply");
        verify_no_rename_leftovers();
    }
    {
        Fixture fixture;
        const std::vector<uint8_t> original = photo_frame();
        write_bytes(test_path("Photo.bin"), original);
        write_playlist(
            R"({"enabled":false,"minutes":60,"order":["Photo.bin","weather.bin"],"photos":{"Photo.bin":{"enabled":true,"minutes":0},"weather.bin":{"enabled":true,"minutes":15}},"custom":{"kept":7}})");
        set_display_reference(kCards.first.serial, "Photo.bin");
        load_playlist(true);
        hostArmPowerLoss({"rename.after_first_rename"});
        PlaylistRenameResult result = {};
        try {
            playlist_rename_frame("Photo.bin", "photo.bin", result);
        } catch (const HostPowerLoss &) {
        }
        std::vector<uint8_t> altered = original;
        altered.back() ^= 0x5a;
        write_bytes(test_path("LumenFolio-rename-0.tmp"), altered);
        check(playlist_recover_rename() == ESP_ERR_INVALID_CRC,
              "recovery rejects wrong same-size photo at recorded temp name");
        check(has_exact_name(root_path, "LumenFolio-rename-0.tmp") &&
                  !has_exact_name(root_path, "photo.bin"),
              "wrong temp photo is not promoted");
        check(board_sd_rename_journal_pending(), "wrong temp photo keeps journal pending");
        write_bytes(test_path("LumenFolio-rename-0.tmp"), original);
        check(playlist_recover_rename() == ESP_OK, "restored original temp photo recovers");
        load_playlist(true);
        verify_rename_references("Photo.bin", "photo.bin", 0, true);
        verify_no_rename_leftovers();
    }
    {
        Fixture fixture;
        write_rename_fixture("old.bin");
        board_sd_rename_info info = {};
        check(board_sd_rename_prepare("old.bin", "new.bin", info) == ESP_OK, "late-conflict prepare succeeds");
        write_bytes(test_path("new.bin"), std::vector<uint8_t>{'K', 'E', 'E', 'P'});
        check(board_sd_rename_apply(info) == ESP_ERR_NOT_ALLOWED,
              "apply rechecks target and rejects late conflict");
        check(has_exact_name(root_path, "old.bin") && has_exact_name(root_path, "new.bin"),
              "late conflict preserves both files");
        check(read_text(test_path("new.bin")) == "KEEP", "late conflict target content unchanged");
        check(board_sd_rename_journal_pending(), "late conflict keeps journal for fail-closed recovery");
    }
}

void test_rename_case_only_and_temp_collision()
{
    Fixture fixture;
    write_bytes(test_path("LumenFolio-rename-0.tmp"), std::vector<uint8_t>{'K', 'E', 'E', 'P'});
    write_bytes(test_path("Photo.bin"), photo_frame());
    write_playlist(
        R"({"enabled":true,"minutes":10,"order":["Photo.bin","weather.bin"],"photos":{"Photo.bin":{"enabled":true,"minutes":7}},"custom":"keep"})");
    set_display_reference(kCards.first.serial, "Photo.bin");
    load_playlist(true);
    PlaylistRenameResult result = {};
    check(playlist_rename_frame("Photo.bin", "photo.bin", result) == ESP_OK, "case-only rename succeeds");
    check(result.renamed && has_exact_name(root_path, "photo.bin") && !has_exact_name(root_path, "Photo.bin"),
          "case-only file name updated with exact case");
    check(has_exact_name(root_path, "LumenFolio-rename-0.tmp"), "unrelated similar temp preserved");
    check(read_text(test_path("LumenFolio-rename-0.tmp")) == "KEEP", "similar temp content unchanged");
    verify_rename_references("Photo.bin", "photo.bin", 7, true);
    verify_no_rename_leftovers({"LumenFolio-rename-0.tmp"});
}

void test_rename_power_loss_commit_recovery()
{
    for (const char *point_text : {"rename.after_journal", "rename.after_first_rename", "rename.after_second_rename"}) {
        const std::string point = point_text;
        Fixture fixture;
        write_bytes(test_path("LumenFolio-rename-9.tmp"), std::vector<uint8_t>{'S', 'I', 'D', 'E'});
        write_bytes(test_path("Photo.bin"), photo_frame());
        write_playlist(
            R"({"enabled":true,"minutes":10,"order":["Photo.bin","weather.bin"],"photos":{"Photo.bin":{"enabled":false,"minutes":5}},"custom":"keep"})");
        set_display_reference(kCards.first.serial, "Photo.bin");
        load_playlist(true);
        hostArmPowerLoss({point});
        bool crashed = false;
        PlaylistRenameResult result = {};
        try {
            playlist_rename_frame("Photo.bin", "photo.bin", result);
        } catch (const HostPowerLoss &loss) {
            crashed = loss.point == point;
        }
        check(crashed, "power loss injected at " + point);
        check(playlist_recover_rename() == ESP_OK, "restart recovery completes " + point);
        check(has_exact_name(root_path, "photo.bin") && !has_exact_name(root_path, "Photo.bin"),
              "recovered exact new name " + point);
        check(has_exact_name(root_path, "LumenFolio-rename-9.tmp"), "unrelated similar temp survives " + point);
        load_playlist(true);
        verify_rename_references("Photo.bin", "photo.bin", 5, false);
        verify_no_rename_leftovers({"LumenFolio-rename-9.tmp"});
    }
    for (const char *point_text : {"rename.after_playlist", "rename.after_display"}) {
        const std::string point = point_text;
        Fixture fixture;
        write_rename_fixture("old.bin");
        hostArmPowerLoss({point});
        bool crashed = false;
        PlaylistRenameResult result = {};
        try {
            playlist_rename_frame("old.bin", "new.bin", result);
        } catch (const HostPowerLoss &loss) {
            crashed = loss.point == point;
        }
        check(crashed, "cross-reference power loss injected at " + point);
        check(board_sd_rename_journal_pending(), "cross-reference crash retains journal " + point);
        check(has_exact_name(root_path, "new.bin") && !has_exact_name(root_path, "old.bin"),
              "file remains committed after cross-reference crash " + point);
        check(playlist_recover_rename() == ESP_OK, "restart completes cross-reference commit " + point);
        load_playlist(true);
        verify_rename_references("old.bin", "new.bin");
        verify_no_rename_leftovers();
    }
}

void test_rename_rollback_failures()
{
    Fixture second_failure;
    write_rename_fixture("Photo.bin");
    hostArmFailure("rename.before_second_rename");
    PlaylistRenameResult result = {};
    check(playlist_rename_frame("Photo.bin", "photo.bin", result) == ESP_FAIL, "second rename failure returns error");
    check(has_exact_name(root_path, "Photo.bin") && !has_exact_name(root_path, "photo.bin"),
          "second rename failure restored original case");
    verify_old_state("Photo.bin");
    verify_no_rename_leftovers();

    for (const char *point_text : {"sd.save_system_before_replace", "sd.save_system_after_replace"}) {
        const std::string point = point_text;
        Fixture fixture;
        write_rename_fixture("old.bin");
        hostArmFailure(point);
        result = {};
        check(playlist_rename_frame("old.bin", "new.bin", result) == ESP_FAIL, "playlist failure returns error " + point);
        check(has_exact_name(root_path, "old.bin") && !has_exact_name(root_path, "new.bin"), "playlist failure restores file " + point);
        verify_old_state("old.bin");
        load_playlist(true);
        check(playlist_frame_index("old.bin") == 0, "loaded old playlist after rollback " + point);
        verify_no_rename_leftovers();
    }

    Fixture nvs_failure;
    write_rename_fixture("old.bin");
    hostNvsFailNextCommits(1);
    result = {};
    check(playlist_rename_frame("old.bin", "new.bin", result) == ESP_FAIL, "NVS commit failure returns error");
    check(has_exact_name(root_path, "old.bin") && !has_exact_name(root_path, "new.bin"), "NVS failure restores file");
    verify_old_state("old.bin");
    verify_no_rename_leftovers();

    Fixture double_nvs_failure;
    write_rename_fixture("old.bin");
    hostNvsFailNextCommits(2);
    result = {};
    check(playlist_rename_frame("old.bin", "new.bin", result) == ESP_FAIL, "double NVS failure returns error");
    check(board_sd_rename_journal_pending(), "double NVS failure retains rollback journal");
    check(has_exact_name(root_path, "old.bin"), "file restored despite incomplete NVS rollback");
    hostClearFaults();
    check(playlist_recover_rename() == ESP_OK, "restart finishes pending rollback");
    load_playlist(true);
    verify_old_state("old.bin");
    verify_no_rename_leftovers();
}

void test_rename_recovery_interruptions()
{
    {
        Fixture fixture;
        write_bytes(test_path("Photo.bin"), photo_frame());
        write_playlist(
            R"({"enabled":false,"minutes":60,"order":["Photo.bin","weather.bin"],"photos":{"Photo.bin":{"enabled":true,"minutes":0}},"custom":"keep"})");
        set_display_reference(kCards.first.serial, "Photo.bin");
        load_playlist(true);
        hostArmPowerLoss({"rename.after_first_rename"});
        PlaylistRenameResult result = {};
        try {
            playlist_rename_frame("Photo.bin", "photo.bin", result);
        } catch (const HostPowerLoss &) {
        }
        hostArmPowerLoss({"rename.recovery_after_second"});
        bool interrupted = false;
        try {
            playlist_recover_rename();
        } catch (const HostPowerLoss &loss) {
            interrupted = loss.point == "rename.recovery_after_second";
        }
        check(interrupted, "recovery interruption simulated");
        check(board_sd_rename_journal_pending(), "recovery interruption retains journal");
        check(playlist_recover_rename() == ESP_OK, "second recovery attempt completes commit");
        load_playlist(true);
        verify_rename_references("Photo.bin", "photo.bin", 0, true);
        verify_no_rename_leftovers();
    }
    {
        Fixture fixture;
        write_bytes(test_path("Photo.bin"), photo_frame());
        write_playlist(
            R"({"enabled":false,"minutes":60,"order":["Photo.bin","weather.bin"],"photos":{"Photo.bin":{"enabled":true,"minutes":0}},"custom":"keep"})");
        set_display_reference(kCards.first.serial, "Photo.bin");
        load_playlist(true);
        hostArmFailure("sd.save_system_before_replace");
        hostArmPowerLoss({"rename.after_rollback_mark"});
        PlaylistRenameResult result = {};
        try {
            playlist_rename_frame("Photo.bin", "photo.bin", result);
        } catch (const HostPowerLoss &) {
        }
        hostArmPowerLoss({"rename.recovery_after_first"});
        bool interrupted = false;
        try {
            playlist_recover_rename();
        } catch (const HostPowerLoss &loss) {
            interrupted = loss.point == "rename.recovery_after_first";
        }
        check(interrupted, "rollback recovery first-step interruption simulated");
        hostClearFaults();
        check(playlist_recover_rename() == ESP_OK, "rollback recovery retry completes");
        check(has_exact_name(root_path, "Photo.bin") && !has_exact_name(root_path, "photo.bin"),
              "rollback recovery restores original case");
        load_playlist(true);
        verify_old_state("Photo.bin");
        verify_no_rename_leftovers();
    }
}

void test_rename_wrong_card_and_stale_display()
{
    Fixture fixture;
    write_bytes(test_path("Photo.bin"), photo_frame());
    write_playlist(
        R"({"enabled":false,"minutes":60,"order":["Photo.bin","weather.bin"],"photos":{"Photo.bin":{"enabled":true,"minutes":0}},"custom":"keep"})");
    set_display_reference(kCards.first.serial, "Photo.bin");
    load_playlist(true);
    hostArmPowerLoss({"rename.after_first_rename"});
    PlaylistRenameResult result = {};
    try {
        playlist_rename_frame("Photo.bin", "photo.bin", result);
    } catch (const HostPowerLoss &) {
    }
    board_sd_card_id near_card = kCards.first;
    near_card.revision ^= 1;
    board_sd_test_set_card_identity(near_card);
    check(playlist_recover_rename() == ESP_ERR_NOT_ALLOWED,
          "same-serial card with different CID refuses rename recovery");
    check(has_exact_name(root_path, "LumenFolio-rename-0.tmp"), "near-CID card leaves temp untouched");
    check(board_sd_rename_journal_pending(), "near-CID card leaves journal intact");
    verify_old_state("Photo.bin");
    board_sd_test_set_card_identity(kCards.second);
    check(playlist_recover_rename() == ESP_ERR_NOT_ALLOWED, "wrong card refuses rename recovery");
    check(has_exact_name(root_path, "LumenFolio-rename-0.tmp"), "wrong card leaves temp untouched");
    check(board_sd_rename_journal_pending(), "wrong card leaves journal intact");
    verify_old_state("Photo.bin");
    board_sd_test_set_card_identity(kCards.first);
    check(playlist_recover_rename() == ESP_OK, "original card completes recovery");
    load_playlist(true);
    verify_rename_references("Photo.bin", "photo.bin", 0, true);
    verify_no_rename_leftovers();

    Fixture other_card_ref;
    write_rename_fixture("old.bin");
    set_display_reference(kCards.second.serial, "old.bin");
    result = {};
    check(playlist_rename_frame("old.bin", "new.bin", result) == ESP_OK, "rename with other-card reference succeeds");
    check(!result.display_changed, "other-card display reference not reported changed");
    check(persisted_display_name() == "old.bin", "other-card display reference not modified");
}

void seed_reset_settings_and_files()
{
    write_bytes(test_path("photo one.bin"), photo_frame(12));
    write_bytes(test_path("照片.bin"), photo_frame(20));
    write_bytes(test_path("weather.bin"), photo_frame());
    write_bytes(test_path("LF-calendar.bin"), photo_frame());
    write_bytes(test_path("LF-memo-123.bin"), photo_frame());
    write_bytes(test_path("LF-countdown-abc.bin"),
                component_photo_frame(R"({"kind":"countdown","title":"t","body":"b","target":1})"));
    write_bytes(test_path("renamed-component.bin"), component_photo_frame());
    write_bytes(test_path("unknown.bin"), std::vector<uint8_t>{'b', 'a', 'd'});
    write_bytes(test_path("notes.txt"), std::vector<uint8_t>{'h', 'i'});
    write_bytes(test_path("LumenFolio-rename-0.tmp"), std::vector<uint8_t>{'K', 'E', 'E', 'P'});
    write_bytes(test_path("LumenFolio/weather.cache"), std::vector<uint8_t>{1, 2, 3, 4});
    std::vector<uint8_t> city_label(kWeatherCityBitmapBytes, 0x5a);
    write_bytes(test_path("LumenFolio/weather.city"), city_label);
    const uint32_t city_label_crc = weather_city_bitmap_crc(city_label.data(), city_label.size());
    const std::string playlist =
        R"({"enabled":true,"minutes":15,"order":["照片.bin","weather.bin"],"photos":{"照片.bin":{"enabled":false,"minutes":5},"weather.bin":{"enabled":true,"minutes":15}},"weather":{"enabled":true,"minutes":45,"hours":24,"latitude":10.5,"longitude":20.25,"province":"江苏省","city":"苏州市","name":"姑苏区","city_bitmap_crc":)" +
        std::to_string(city_label_crc) + R"(,"extra":"kept"},"custom":{"value":7}})";
    write_playlist(
        playlist);

    hostNvsPutStr("wifi", "ssid", "user-net");
    hostNvsPutStr("wifi", "password", "user-password");
    hostNvsPutU8("wifi", "standby", 2);
    hostNvsPutU8("wifi", "future_setting", 9);
    hostNvsPutBlob("nimble_bond", "peer_sec_0", "peer", 4);
    hostNvsPutBlob("nimble_bond", "our_sec_0", "ours", 4);
    hostNvsPutBlob("nimble_bond", "cccd_sec_0", "cccd", 4);
    hostNvsPutBlob("nimble_bond", "csfc_sec_0", "csfc", 4);
    hostNvsPutBlob("nimble_bond", "ead_sec_0", "ead0", 4);
    hostNvsPutBlob("nimble_bond", "p_dev_rec_0", "prec", 4);
    hostNvsPutBlob("nimble_bond", "rpa_rec_0", "rpa0", 4);
    hostNvsPutBlob("nimble_bond", "local_irk_0", "irk-identity", 12);
    hostNvsPutBlob("nimble_bond", "vendor_future", "future", 6);
    hostNvsPutBlob("qweather", "jwt", "secret-jwt", 10);
    hostNvsPutBlob("qweather", "future", "keep", 4);
    set_display_reference(kCards.first.serial, "照片.bin");
    hostNvsPutU8("power", "shut_scr", 2);
    hostNvsPutU8("power", "chg_drop_mv", 183);
    hostNvsPutU8("power", "future", 7);
    hostNvsPutBlob("nvs.net80211", "sta.ssid", "driver", 6);
    hostNvsPutBlob("nvs.net80211", "sta.password", "driver-pass", 11);
    hostNvsPutBlob("nvs.net80211", "ap.ssid", "ap", 2);
    hostNvsPutBlob("device", "identity", "hardware", 8);
}

void verify_reset_nvs(bool preserve_power_screen)
{
    check(!hostNvsHas("wifi", "ssid") && !hostNvsHas("wifi", "password") && !hostNvsHas("wifi", "standby"),
          "Wi-Fi credentials and standby cleared");
    check(hostNvsGetU8("wifi", "future_setting") == 9, "unknown Wi-Fi key preserved");
    for (const char *key : {"peer_sec_0", "our_sec_0", "cccd_sec_0", "csfc_sec_0", "ead_sec_0", "p_dev_rec_0", "rpa_rec_0"}) {
        check(!hostNvsHas("nimble_bond", key), std::string("BLE peer key cleared: ") + key);
    }
    const auto irk = hostNvsGet("nimble_bond", "local_irk_0");
    check(irk && std::string(irk->begin(), irk->end()) == "irk-identity", "local IRK preserved");
    check(hostNvsGet("nimble_bond", "vendor_future").has_value(), "unknown BLE key preserved");
    const auto jwt = hostNvsGet("qweather", "jwt");
    check(jwt && std::string(jwt->begin(), jwt->end()) == "secret-jwt", "weather JWT unchanged");
    check(hostNvsGet("qweather", "future").has_value(), "unknown weather key preserved");
    check(!hostNvsHas("power", "frame_v1"), "display restore reference cleared");
    check(hostNvsHas("power", "shut_scr") == preserve_power_screen, "screen marker follows low-power policy");
    check(hostNvsGetU8("power", "chg_drop_mv") == 183, "battery calibration preserved");
    check(hostNvsGetU8("power", "future") == 7, "unknown power key preserved");
    check(!hostNvsHas("nvs.net80211", "sta.ssid") && !hostNvsHas("nvs.net80211", "sta.password"),
          "Wi-Fi driver STA copies cleared");
    check(hostNvsGet("nvs.net80211", "ap.ssid").has_value(), "driver AP key preserved");
    check(hostNvsGet("device", "identity").has_value(), "device identity key preserved");
}

void verify_reset_playlist_defaults(bool expect_extensions = true)
{
    cJSON *root = parse_playlist();
    const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(root, "enabled");
    const cJSON *minutes = cJSON_GetObjectItemCaseSensitive(root, "minutes");
    const cJSON *weather = cJSON_GetObjectItemCaseSensitive(root, "weather");
    check(cJSON_IsFalse(enabled), "reset playlist disabled");
    check(minutes && minutes->valueint == 60, "reset playlist default minutes 60");
    check(cJSON_GetObjectItemCaseSensitive(root, "order") == nullptr, "reset drops custom order");
    check(photos_count(root) == 0, "reset clears photo rules");
    check(weather && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(weather, "enabled")), "reset weather disabled");
    check(cJSON_GetObjectItemCaseSensitive(weather, "minutes")->valueint == 30, "reset weather minutes");
    check(cJSON_GetObjectItemCaseSensitive(weather, "hours")->valueint == 12, "reset weather hours");
    check(cJSON_GetObjectItemCaseSensitive(weather, "latitude") == nullptr, "reset removes latitude");
    check(cJSON_GetObjectItemCaseSensitive(weather, "longitude") == nullptr, "reset removes longitude");
    check(cJSON_GetObjectItemCaseSensitive(weather, "province") == nullptr &&
              cJSON_GetObjectItemCaseSensitive(weather, "city") == nullptr &&
              cJSON_GetObjectItemCaseSensitive(weather, "name") == nullptr &&
              cJSON_GetObjectItemCaseSensitive(weather, "city_bitmap_crc") == nullptr,
          "reset removes city display fields and bitmap reference");
    check(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(weather, "location_configured")),
          "reset weather location is unconfigured");
    if (expect_extensions) {
        const cJSON *extra = cJSON_GetObjectItemCaseSensitive(weather, "extra");
        check(cJSON_IsString(extra) && std::strcmp(extra->valuestring, "kept") == 0,
              "weather extension preserved");
        const cJSON *custom = cJSON_GetObjectItemCaseSensitive(root, "custom");
        check(custom && cJSON_GetObjectItemCaseSensitive(custom, "value")->valueint == 7,
              "custom extension preserved");
    }
    cJSON_Delete(root);
}

void verify_factory_rollback_state(const std::string &original_playlist)
{
    check(!factory_reset_pending(), "failed reset clears marker after rollback");
    check(has_frame_anywhere("photo one.bin") && has_frame_anywhere("照片.bin"),
          "failed reset restores both ordinary photos");
    check(!fs::exists(test_path("LumenFolio/factory-reset-photos")),
          "failed reset removes empty staging directory");
    check(read_text(test_path("LumenFolio/playlist.json")) == original_playlist,
          "failed reset restores exact playlist bytes");
    const auto city_label = read_bytes(test_path("LumenFolio/weather.city"));
    check(city_label.size() == kWeatherCityBitmapBytes &&
              std::all_of(city_label.begin(), city_label.end(),
                          [](uint8_t byte) { return byte == 0x5a; }),
          "failed reset restores the city label bitmap");
    check(has_frame_anywhere("weather.bin") && has_frame_anywhere("LF-calendar.bin") &&
              has_frame_anywhere("LF-memo-123.bin") && has_frame_anywhere("LF-countdown-abc.bin") &&
              has_frame_anywhere("renamed-component.bin") &&
              has_exact_name(root_path, "unknown.bin") && has_exact_name(root_path, "notes.txt"),
          "failed reset leaves components and unknown files untouched");
    check(hostNvsGetStr("wifi", "ssid") == "user-net" &&
              hostNvsGetStr("wifi", "password") == "user-password",
          "failed reset restores Wi-Fi credentials");
    check(hostNvsGetU8("wifi", "standby") == 2, "failed reset restores standby mode");
    for (const char *key : {"peer_sec_0", "our_sec_0", "cccd_sec_0", "csfc_sec_0", "ead_sec_0", "p_dev_rec_0", "rpa_rec_0"}) {
        check(hostNvsHas("nimble_bond", key), std::string("failed reset restores BLE key: ") + key);
    }
    const auto irk = hostNvsGet("nimble_bond", "local_irk_0");
    check(irk && std::string(irk->begin(), irk->end()) == "irk-identity",
          "failed reset keeps local IRK");
    const auto jwt = hostNvsGet("qweather", "jwt");
    check(jwt && std::string(jwt->begin(), jwt->end()) == "secret-jwt", "failed reset restores weather JWT");
    check(persisted_display_name() == "照片.bin", "failed reset restores display reference");
    check(hostNvsGetU8("power", "shut_scr") == 2, "failed reset restores screen marker");
    check(hostNvsGetU8("power", "chg_drop_mv") == 183, "failed reset preserves battery calibration");
    const auto sta = hostNvsGet("nvs.net80211", "sta.ssid");
    check(sta && std::string(sta->begin(), sta->end()) == "driver", "failed reset restores STA driver copy");
}

void test_blank_widget_visibility()
{
    Fixture fixture;
    const char *name = "LF-memo-1234567890123.bin";
    auto source = component_photo_frame();
    std::vector<uint8_t> frame(kBlankComponentMaxBytes);
    size_t size = 0;
    check(build_blank_component(source.data(), source.size(), name, frame.data(), frame.size(), size),
          "generate empty memo");
    frame.resize(size);
    write_bytes(test_path(name), frame);
    write_playlist(R"({"enabled":true,"minutes":60,"photos":{}})");
    load_playlist(true);
    char path[160] = {};
    board_sd_frame_page page = {};
    check(playlist_browse_page("", 5, page) == ESP_OK && !page.count && !page.more, "empty gallery");
    check(playlist_frame_count() == 0 && playlist_frame_index(name) == -1 &&
          playlist_frame_at(0, path, sizeof(path)) == ESP_ERR_NOT_FOUND && !playlist_next(path, sizeof(path)),
          "no manual or timed switch to blank memo");
    frame.resize(kBlankEpdFrameBytes);
    frame.insert(frame.end(), source.begin() + photo_frame().size(), source.end());
    check(board_sd_save_frame(name, frame.data(), frame.size(), true) == ESP_OK, "overwrite blank template");
    check(!playlist_frame_visible(name), "unregistered memo hidden");
    check(playlist_register_widget(name) == ESP_OK && playlist_frame_count() == 1, "first save registers memo");
    load_playlist(true);
    check(playlist_frame_visible(name), "registered memo survives restart");
}

void test_weather_legacy_location_migration()
{
    Fixture fixture;
    write_playlist(
        R"({"enabled":true,"minutes":15,"photos":{"weather.bin":{"enabled":true,"minutes":15}},)"
        R"("weather":{"enabled":true,"minutes":30,"hours":12,"latitude":39.12,"longitude":117.16}})");
    load_playlist(true);
    cJSON *root = parse_playlist();
    const cJSON *weather = cJSON_GetObjectItemCaseSensitive(root, "weather");
    check(cJSON_IsObject(weather), "legacy weather config remains an object");
    check(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(weather, "location_configured")),
          "legacy 117.16 default is not treated as a confirmed location");
    check(cJSON_GetObjectItemCaseSensitive(weather, "latitude") == nullptr &&
              cJSON_GetObjectItemCaseSensitive(weather, "longitude") == nullptr,
          "legacy 117.16 default coordinates are removed");
    check(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(weather, "enabled")),
          "legacy default weather is disabled");
    const cJSON *photos = cJSON_GetObjectItemCaseSensitive(root, "photos");
    const cJSON *rule = photos ? cJSON_GetObjectItemCaseSensitive(photos, "weather.bin") : nullptr;
    check(rule && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(rule, "enabled")),
          "legacy default weather rule is disabled");
    cJSON_Delete(root);
}

void test_factory_reset_full_and_card_binding()
{
    Fixture fixture;
    seed_reset_settings_and_files();
    load_playlist(true);
    ResetApplyResult result = {};
    check(apply_factory_reset(false, result) == ESP_OK, "factory reset apply succeeds");
    check(!result.rolled_back, "factory reset not rolled back");
    check(result.counts.photos == 2, "two ordinary photos staged");
    check(result.counts.components == 5, "components counted and preserved");
    check(result.counts.uncertain == 1, "unknown trailing frame retained");
    check(!has_frame_anywhere("photo one.bin") && !has_frame_anywhere("照片.bin"),
          "ordinary photos removed from card");
    check(has_exact_name(test_path("LumenFolio"), "weather.bin") &&
              has_exact_name(test_path("LumenFolio"), "LF-calendar.bin") &&
              has_exact_name(test_path("LumenFolio"), "LF-memo.bin") &&
              has_exact_name(test_path("LumenFolio"), "LF-countdown.bin"),
          "one canonical template per component type preserved");
    check(!has_frame_anywhere("LF-memo-123.bin") && !has_frame_anywhere("LF-countdown-abc.bin") &&
              !has_frame_anywhere("renamed-component.bin"),
          "non-canonical component instances removed");
    check(has_exact_name(root_path, "unknown.bin") && has_exact_name(root_path, "notes.txt") &&
              has_exact_name(root_path, "LumenFolio-rename-0.tmp"),
          "unknown files and similar temporary names preserved");
    check(!fs::exists(test_path("LumenFolio/weather.cache")), "weather cache cleared");
    check(!fs::exists(test_path("LumenFolio/weather.city")), "weather city label cleared");
    const auto blank = read_bytes(test_path("LumenFolio/weather.bin"));
    check(is_blank_epd1(blank.data(), blank.size()), "blank weather pixels");
    for (const char *name : {"LF-calendar.bin", "LF-memo.bin", "LF-countdown.bin"}) {
        const auto bytes = read_bytes(test_path(std::string("LumenFolio/") + name));
        WidgetPayloadInfo info;
        check(bytes.size() > kBlankEpdFrameBytes && is_blank_epd1(bytes.data(), kBlankEpdFrameBytes) &&
              widget_payload_inspect(bytes.data() + kBlankEpdFrameBytes, bytes.size() - kBlankEpdFrameBytes, &info) &&
              !info.user_data && !playlist_frame_visible(name), std::string("hidden empty template ") + name);
    }
    check(factory_reset_pending(), "marker remains until reboot resume");
    verify_reset_nvs(false);
    verify_reset_playlist_defaults();

    write_bytes(test_path("LumenFolio/factory-reset-photos/unknown.tmp"), std::vector<uint8_t>{'U', 'N', 'K'});
    board_sd_card_id near_card = kCards.first;
    near_card.revision ^= 1;
    board_sd_test_set_card_identity(near_card);
    check(!factory_reset_resume_sd(false), "same-serial card with different CID cannot resume reset");
    check(factory_reset_pending(), "near-CID card retains marker");
    check(has_exact_name(test_path("LumenFolio/factory-reset-photos"), "photo one.bin") &&
              has_exact_name(test_path("LumenFolio/factory-reset-photos"), "unknown.tmp"),
          "near-CID card staging untouched");
    check(has_exact_name(test_path("LumenFolio"), "weather.bin"), "near-CID card templates untouched");
    board_sd_test_set_card_identity(kCards.second);
    check(!factory_reset_resume_sd(false), "mismatched card cannot resume reset");
    check(factory_reset_pending(), "mismatched card retains marker");
    check(has_exact_name(test_path("LumenFolio/factory-reset-photos"), "photo one.bin") &&
              has_exact_name(test_path("LumenFolio/factory-reset-photos"), "unknown.tmp"),
          "mismatched card staging untouched");
    check(has_exact_name(test_path("LumenFolio"), "weather.bin"), "mismatched card templates untouched");

    board_sd_test_set_card_identity(kCards.first);
    check(factory_reset_resume_sd(false), "original card resumes reset");
    check(!factory_reset_pending(), "marker cleared after resume");
    check(!fs::exists(test_path("LumenFolio/factory-reset-photos")), "staging directory removed");
    check(has_exact_name(root_path, "unknown.tmp"), "staging unknown moved back to root");
    check(has_exact_name(test_path("LumenFolio"), "weather.bin") &&
              has_exact_name(test_path("LumenFolio"), "LF-calendar.bin") &&
              has_exact_name(test_path("LumenFolio"), "LF-memo.bin") &&
              has_exact_name(test_path("LumenFolio"), "LF-countdown.bin") &&
              !has_frame_anywhere("LF-countdown-abc.bin"),
          "components survive resume");

    Fixture preserve;
    seed_reset_settings_and_files();
    load_playlist(true);
    hostNvsPutU8("power", "shut_scr", 3);
    result = {};
    check(apply_factory_reset(true, result) == ESP_OK, "reset with low-power screen marker succeeds");
    verify_reset_nvs(true);
    check(factory_reset_resume_sd(true), "reset resume preserves low-power marker");
    check(hostNvsGetU8("power", "shut_scr") == 3, "low-power screen marker remains 3");

    Fixture empty_card;
    check(write_pending_marker(kCards.first) == ESP_OK, "empty-card test writes bound marker");
    board_sd_test_set_card_identity(kCards.second);
    check(!factory_reset_resume_sd(false), "empty replacement card cannot finish pending reset");
    check(factory_reset_pending(), "empty replacement card retains marker");
    const auto root_entries = directory_names(root_path);
    check(root_entries == std::vector<std::string>{"LumenFolio"} &&
              directory_names(test_path("LumenFolio")).empty(),
          "empty replacement card receives no files");
    board_sd_test_set_card_identity(kCards.first);
    check(board_sd_card_matches(kCards.first), "empty-card identity restored before resume");
    check(factory_reset_resume_sd(false), "original empty card finishes pending reset");
    check(!factory_reset_pending(), "original empty card clears marker");

    Fixture full_empty;
    result = {};
    check(apply_factory_reset(false, result) == ESP_OK, "empty card full reset succeeds");
    check(!result.rolled_back && result.counts.photos == 0, "empty card reset reports no photos");
    check(factory_reset_pending(), "empty card reset retains resume marker");
    verify_reset_playlist_defaults(false);
    check(factory_reset_resume_sd(false), "empty card reboot resume succeeds");
    check(!factory_reset_pending(), "empty card reboot clears marker");
    verify_reset_playlist_defaults(false);
}

void test_factory_reset_rollback_and_resume_interruptions()
{
    {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        const std::string original_playlist = read_text(test_path("LumenFolio/playlist.json"));
        hostArmFailure("factory.stage_move", 2);
        ResetApplyResult result = {};
        check(apply_factory_reset(false, result) == ESP_FAIL, "second photo staging failure returns error");
        check(result.rolled_back, "mid-stage failure rolls back cleanly");
        verify_factory_rollback_state(original_playlist);
    }
    for (const char *point_text : {"factory.component_replace_move", "factory.cache_move", "sd.save_system_before_replace", "sd.save_system_after_replace"}) {
        const std::string point = point_text;
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        const std::string original_playlist = read_text(test_path("LumenFolio/playlist.json"));
        hostArmFailure(point);
        ResetApplyResult result = {};
        check(apply_factory_reset(false, result) == ESP_FAIL,
              "playlist write failure returns error " + point);
        check(result.rolled_back, "playlist write failure rolls back " + point);
        verify_factory_rollback_state(original_playlist);
    }
    for (const char *namespace_name : {"wifi", "nimble_bond", "power", "nvs.net80211"}) {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        const std::string original_playlist = read_text(test_path("LumenFolio/playlist.json"));
        hostNvsFailCommitsInNamespace(namespace_name, 1);
        ResetApplyResult result = {};
        check(apply_factory_reset(false, result) == ESP_FAIL,
              std::string("NVS erase commit failure returns error: ") + namespace_name);
        check(result.rolled_back,
              std::string("NVS erase commit failure rolls back: ") + namespace_name);
        verify_factory_rollback_state(original_playlist);
    }
    {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        const std::string original_playlist = read_text(test_path("LumenFolio/playlist.json"));
        hostNvsFailCommitsInNamespace("lf_factory", 1);
        ResetApplyResult result = {};
        check(apply_factory_reset(false, result) == ESP_FAIL, "pending marker write failure returns error");
        check(result.rolled_back, "pending marker write failure cleans marker");
        verify_factory_rollback_state(original_playlist);
    }
    {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        hostNvsFailCommitsInNamespace("lf_factory", 1);
        hostNvsFailEraseKey("lf_factory", "pending_v2", 1);
        ResetApplyResult result = {};
        check(apply_factory_reset(false, result) == ESP_FAIL,
              "unconfirmed marker write failure returns error");
        check(!result.rolled_back, "unconfirmed marker keeps reset pending");
        check(factory_reset_pending(), "unconfirmed marker remains bound to original card");
        check(has_exact_name(root_path, "photo one.bin") && has_exact_name(root_path, "照片.bin"),
              "unconfirmed marker failure leaves photos before reboot");
        check(factory_reset_resume_sd(false), "reboot finishes reset after unconfirmed marker");
        check(!factory_reset_pending(), "reboot clears unconfirmed marker");
        verify_reset_nvs(false);
        verify_reset_playlist_defaults();
    }
    for (const char *point_text : {"factory.resume_after_components", "factory.resume_after_sd", "factory.resume_after_playlist"}) {
        const std::string point = point_text;
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        ResetApplyResult result = {};
        check(apply_factory_reset(false, result) == ESP_OK, "reset succeeds before resume crash " + point);
        hostArmPowerLoss({point});
        bool crashed = false;
        try {
            (void)factory_reset_resume_sd(false);
        } catch (const HostPowerLoss &loss) {
            crashed = loss.point == point;
        }
        check(crashed, "resume power loss injected at " + point);
        check(factory_reset_pending(), "marker survives interrupted resume " + point);
        check(factory_reset_resume_sd(false), "retry completes interrupted resume " + point);
        check(!factory_reset_pending(), "marker clears after resumed reset " + point);
        check(!has_frame_anywhere("photo one.bin") && !has_frame_anywhere("照片.bin"),
              "photos remain removed after interrupted resume " + point);
        check(has_exact_name(test_path("LumenFolio"), "weather.bin") &&
                  has_exact_name(test_path("LumenFolio"), "LF-calendar.bin") &&
                  has_exact_name(test_path("LumenFolio"), "LF-memo.bin") &&
                  has_exact_name(test_path("LumenFolio"), "LF-countdown.bin") &&
                  has_exact_name(root_path, "unknown.bin"),
              "components survive interrupted resume " + point);
        verify_reset_nvs(false);
        verify_reset_playlist_defaults();
    }
}

void test_factory_reset_power_loss_resume()
{
    for (const char *point_text :
         {"factory.after_marker", "factory.stage_before_move", "factory.stage_after_move",
          "factory.component_stage_after_move", "factory.component_after_replace", "factory.cache_after_move",
          "factory.after_stage", "factory.after_settings", "factory.after_playlist"}) {
        const std::string point = point_text;
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        hostArmPowerLoss({point});
        ResetApplyResult result = {};
        bool crashed = false;
        try {
            apply_factory_reset(false, result);
        } catch (const HostPowerLoss &loss) {
            crashed = loss.point == point;
        }
        check(crashed, "factory power loss injected at " + point);
        check(factory_reset_pending(), "pending marker survives " + point);
        check(factory_reset_resume_sd(false), "reboot resume completes " + point);
        check(!factory_reset_pending(), "marker cleared after resume " + point);
        check(!has_frame_anywhere("photo one.bin") && !has_frame_anywhere("照片.bin"),
              "user photos removed after resume " + point);
        check(has_exact_name(test_path("LumenFolio"), "weather.bin") &&
                  has_exact_name(test_path("LumenFolio"), "LF-calendar.bin") &&
                  has_exact_name(test_path("LumenFolio"), "LF-memo.bin") &&
                  has_exact_name(test_path("LumenFolio"), "LF-countdown.bin") &&
                  has_exact_name(root_path, "unknown.bin") && has_exact_name(root_path, "notes.txt"),
              "components and unknown files preserved after resume " + point);
        verify_reset_nvs(false);
        verify_reset_playlist_defaults();
    }
}

void test_factory_reset_marker_fail_closed()
{
    {
        Fixture fixture;
        write_bytes(test_path("photo.bin"), photo_frame());
        hostNvsPutStr("wifi", "ssid", "legacy-net");
        hostNvsPutU8("lf_factory", "pending", 1);
        check(factory_reset_pending(), "legacy marker detected");
        check(factory_reset_resume_pending(false), "legacy early cleanup runs");
        check(!hostNvsHas("wifi", "ssid"), "legacy marker clears user settings");
        check(!factory_reset_resume_sd(false), "legacy unbound marker refuses SD reset");
        check(has_exact_name(root_path, "photo.bin"), "legacy marker leaves photo untouched");
        check(hostNvsGetU8("lf_factory", "pending") == 1, "legacy marker retained for explicit service");
    }
    {
        Fixture fixture;
        write_bytes(test_path("photo.bin"), photo_frame());
        hostNvsPutStr("wifi", "ssid", "corrupt-net");
        std::vector<uint8_t> corrupt(kResetMarkerBytes, 0x5a);
        hostNvsPutBlob("lf_factory", "pending_v2", corrupt.data(), corrupt.size());
        check(factory_reset_pending(), "corrupt marker detected");
        check(factory_reset_resume_pending(false), "corrupt marker reports pending");
        check(hostNvsGetStr("wifi", "ssid") == "corrupt-net", "corrupt marker does not rewrite NVS");
        check(!factory_reset_resume_sd(false), "corrupt marker refuses SD reset");
        check(has_exact_name(root_path, "photo.bin"), "corrupt marker leaves photo untouched");
        check(hostNvsHas("lf_factory", "pending_v2"), "corrupt marker retained");
    }
    {
        Fixture fixture;
        write_bytes(test_path("photo.bin"), photo_frame());
        hostNvsPutStr("wifi", "ssid", "type-mismatch");
        hostNvsPutU8("lf_factory", "pending_v2", 1);
        check(factory_reset_pending(), "type-mismatched marker detected");
        check(factory_reset_resume_pending(false), "type-mismatched marker reports pending");
        check(hostNvsGetStr("wifi", "ssid") == "type-mismatch", "type-mismatched marker leaves settings");
        check(!factory_reset_resume_sd(false), "type-mismatched marker refuses SD reset");
        check(has_exact_name(root_path, "photo.bin"), "type-mismatched marker leaves photo untouched");
        check(hostNvsGetU8("lf_factory", "pending_v2") == 1, "type-mismatched marker retained");
    }
    {
        Fixture fixture;
        write_bytes(test_path("photo.bin"), photo_frame());
        check(write_pending_marker(kCards.first) == ESP_OK, "unmounted test writes bound marker");
        board_sd_test_clear_card();
        check(!factory_reset_resume_sd(false), "unmounted card cannot finish pending reset");
        check(factory_reset_pending(), "unmounted card retains marker");
        check(has_exact_name(root_path, "photo.bin"), "unmounted card leaves photo untouched");
        board_sd_test_set_card_identity(kCards.first);
        check(board_sd_card_matches(kCards.first), "remounted card identity restored");
        check(factory_reset_resume_sd(false), "original card finishes reset after remount");
        check(!factory_reset_pending(), "remount completes marker cleanup");
        check(!has_exact_name(root_path, "photo.bin"), "remount removes ordinary photo");
    }
    {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        check(write_pending_marker(kCards.first) == ESP_OK, "existing-marker test seeds bound marker");
        ResetApplyResult result = {};
        check(apply_factory_reset(false, result) == ESP_ERR_NOT_ALLOWED,
              "apply refuses to start while a marker is pending");
        check(factory_reset_pending(), "pending marker blocks a second reset");
        check(has_exact_name(root_path, "photo one.bin") && has_exact_name(root_path, "照片.bin"),
              "pending marker leaves photos untouched before resume");
        check(hostNvsGetStr("wifi", "ssid") == "user-net", "pending marker leaves Wi-Fi untouched before resume");
    }
}

void test_http_reset_response_and_ble_cleanup()
{
    Fixture fixture;
    seed_reset_settings_and_files();
    load_playlist(true);
    hostClearEvents();
    const std::string body = R"({"confirm":true})";
    httpd_req_t request = {};
    request.method = HTTP_POST;
    request.content_len = body.size();
    request.host_body = body.data();
    request.host_body_size = body.size();
    request.host_trusted_ble = 1;
    bool rebooted = false;
    try {
        handle_factory_reset(&request);
    } catch (const HostReboot &) {
        rebooted = true;
    }
    check(rebooted, "successful reset never returns before reboot");
    check(hostResponseStatus() == "200 OK", "factory reset returns 200 OK");
    check(hostResponseBody().find("\"ok\":true") != std::string::npos, "success body confirms reset");
    check(hostResponseBody().find("\"reboot_in_ms\":1500") != std::string::npos, "response carries reboot delay");
    check(hostResponseBody().find("\"photos_removed\":2") != std::string::npos,
          "response reports staged photo count");
    check(hostFactoryResetCommitted(), "reset commit state set");
    check(hostBleSuspendCount() == 1 && hostWifiStopCount() == 1, "wireless stopped after response");
    int response_index = -1;
    int delay_index = -1;
    int ble_index = -1;
    int wifi_index = -1;
    int restart_index = -1;
    for (size_t index = 0; index < hostEvents().size(); ++index) {
        const auto &event = hostEvents()[index];
        if (event.name == "http_resp_sendstr") response_index = static_cast<int>(index);
        if (event.name == "vTaskDelay") delay_index = static_cast<int>(index);
        if (event.name == "ble_suspend") ble_index = static_cast<int>(index);
        if (event.name == "wifi_stop") wifi_index = static_cast<int>(index);
        if (event.name == "restart") restart_index = static_cast<int>(index);
    }
    check(response_index >= 0 && response_index < delay_index && delay_index < ble_index &&
              ble_index < wifi_index && wifi_index < restart_index,
          "response precedes delay, BLE suspend, Wi-Fi stop and restart");
    check(delay_index >= 0 && hostEvents()[delay_index].value == 1500, "reboot delay is 1500 ms");
    check(factory_reset_pending(), "reboot retains marker for next boot cleanup");
    hostNvsPutBlob("nimble_bond", "peer_sec_0", "late-write", 10);
    hostNvsPutStr("wifi", "ssid", "late-net");
    hostNvsPutStr("wifi", "password", "late-password");
    hostNvsPutU8("wifi", "standby", 2);
    hostNvsPutStr("qweather", "jwt", "late-jwt");
    hostNvsPutU8("power", "shut_scr", 2);
    set_display_reference(kCards.first.serial, "late.bin");
    hostNvsPutStr("nvs.net80211", "sta.ssid", "late-driver");
    board_sd_test_set_card_identity(kCards.first);
    check(factory_reset_resume_sd(false), "next boot removes late BLE bond writeback");
    check(!hostNvsHas("nimble_bond", "peer_sec_0"), "late BLE writeback cannot survive reboot resume");
    check(!hostNvsHas("wifi", "ssid") && !hostNvsHas("wifi", "password") &&
              !hostNvsHas("wifi", "standby"),
          "late Wi-Fi writeback cannot survive reboot resume");
    check(hostNvsGetStr("qweather", "jwt") == "late-jwt", "updated weather credential survives resume");
    check(!hostNvsHas("power", "frame_v1") && !hostNvsHas("power", "shut_scr"),
          "late display state cannot survive reboot resume");
    check(!hostNvsHas("nvs.net80211", "sta.ssid"),
          "late Wi-Fi driver writeback cannot survive reboot resume");
    const auto irk = hostNvsGet("nimble_bond", "local_irk_0");
    check(irk && std::string(irk->begin(), irk->end()) == "irk-identity", "late cleanup still keeps local IRK");
    check(hostNvsGetU8("power", "chg_drop_mv") == 183, "late cleanup still keeps battery calibration");

    Fixture untrusted;
    hostClearEvents();
    hostResetHttp();
    hostResetAppState();
    request = {};
    request.method = HTTP_POST;
    request.content_len = body.size();
    request.host_body = body.data();
    request.host_body_size = body.size();
    request.host_trusted_ble = 0;
    check(handle_factory_reset(&request) == ESP_OK, "untrusted reset returns HTTP error");
    check(hostResponseStatus() == "403 Forbidden", "untrusted reset forbidden");
    check(!hostFactoryResetCommitted() && hostCancelCount() == 0, "forbidden reset has no side effects");

    std::vector<std::string> invalid_bodies = {
        "",
        R"({"confirm":false})",
        R"({"confirm":1})",
        R"({"confirm":"true"})",
        R"({"confirm":true,"x":1})",
        R"({"confirm":true,"confirm":true})",
        R"({"confirm":true} )",
        R"( {"confirm":true})",
        "{\"confirm\":true}\n",
        R"({"confirm":true,"note":"\u0000"})",
        R"({"confirm":true,})",
        R"({"con\u0066irm":true})",
    };
    std::string raw_null = R"({"confirm":true})";
    raw_null[10] = '\0';
    invalid_bodies.push_back(raw_null);
    for (const auto &bad : invalid_bodies) {
        Fixture invalid;
        seed_reset_settings_and_files();
        load_playlist(true);
        hostClearEvents();
        request = {};
        request.method = HTTP_POST;
        request.content_len = bad.size();
        request.host_body = bad.data();
        request.host_body_size = bad.size();
        request.host_trusted_ble = 1;
        check(handle_factory_reset(&request) == ESP_OK, "malformed confirm returns HTTP error");
        check(hostResponseStatus() == "400 Bad Request", "malformed confirm rejected: " + bad);
        check(!hostFactoryResetCommitted() && hostCancelCount() == 0,
              "malformed confirm has no side effects: " + bad);
        check(has_exact_name(root_path, "photo one.bin") && !factory_reset_pending(),
              "malformed confirm leaves files and marker untouched: " + bad);
    }

    Fixture pending_response;
    seed_reset_settings_and_files();
    load_playlist(true);
    hostNvsFailCommitsInNamespace("lf_factory", 1);
    hostNvsFailEraseKey("lf_factory", "pending_v2", 1);
    hostClearEvents();
    hostResetHttp();
    request = {};
    request.method = HTTP_POST;
    request.content_len = body.size();
    request.host_body = body.data();
    request.host_body_size = body.size();
    request.host_trusted_ble = 1;
    rebooted = false;
    try {
        handle_factory_reset(&request);
    } catch (const HostReboot &) {
        rebooted = true;
    }
    check(rebooted, "unconfirmed reset marker still reboots after response");
    check(hostResponseStatus() == "500 Internal Server Error", "unconfirmed marker returns reset_pending");
    check(hostResponseBody().find("\"code\":\"reset_pending\"") != std::string::npos,
          "unconfirmed marker response tells caller reset is pending");
    response_index = -1;
    delay_index = -1;
    ble_index = -1;
    restart_index = -1;
    for (size_t index = 0; index < hostEvents().size(); ++index) {
        const auto &event = hostEvents()[index];
        if (event.name == "http_resp_sendstr") response_index = static_cast<int>(index);
        if (event.name == "vTaskDelay") delay_index = static_cast<int>(index);
        if (event.name == "ble_suspend") ble_index = static_cast<int>(index);
        if (event.name == "restart") restart_index = static_cast<int>(index);
    }
    check(response_index >= 0 && response_index < delay_index && delay_index < ble_index &&
              ble_index < restart_index,
          "pending reset response precedes delay: BLE suspend and restart");
    board_sd_test_set_card_identity(kCards.first);
    check(factory_reset_resume_sd(false), "pending response reboot completes reset");
    check(!factory_reset_pending(), "pending response recovery clears marker");
    verify_reset_nvs(false);
    verify_reset_playlist_defaults();
}

void test_factory_reset_screen_marker_and_power_boundary()
{
    check(factory_reset_screen_allowed(true, false, false), "normal power allows factory screen");
    check(!factory_reset_screen_allowed(false, false, false),
          "protect or shutdown power defers factory screen");
    check(!factory_reset_screen_allowed(true, true, false),
          "preserved low-power screen has priority");
    check(!factory_reset_screen_allowed(true, false, true),
          "sleep transition defers factory screen");

    {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        ResetApplyResult result = {};
        check(apply_factory_reset(false, result) == ESP_OK, "screen marker reset apply succeeds");
        check(!hostNvsHas("lf_factory", "screen_v1"),
              "screen marker waits until reboot resume completes");
        check(factory_reset_resume_pending(false), "early pending cleanup runs before SD");
        check(!hostNvsHas("lf_factory", "screen_v1"),
              "early pending cleanup does not create screen marker");
        check(factory_reset_resume_sd(false), "screen marker reboot resume succeeds");
        check(!factory_reset_pending(), "screen marker resume clears reset pending");
        check(factory_reset_screen_pending(), "screen marker exists after successful resume");
        const auto initial = hostNvsGet("lf_factory", "screen_v1");
        check(initial && initial->size() == 16, "screen marker stores versioned 16-byte payload");

        check(!factory_reset_claim_screen(false), "unsafe power does not claim screen marker");
        check(hostNvsGet("lf_factory", "screen_v1") == initial,
              "unsafe power leaves screen marker bytes unchanged");
        check(factory_reset_claim_screen(true), "safe power claims first screen attempt");
        const auto claimed = hostNvsGet("lf_factory", "screen_v1");
        check(claimed && initial && *claimed != *initial, "claim increments attempt counter");
        check(factory_reset_screen_pending(), "claimed marker remains until finish");
        check(factory_reset_finish_screen(false) == ESP_OK, "incomplete screen keeps marker");
        check(hostNvsGet("lf_factory", "screen_v1") == claimed,
              "incomplete screen preserves attempt count");
        check(factory_reset_finish_screen(true) == ESP_OK, "completed screen clears marker");
        check(!factory_reset_screen_pending() && !hostNvsHas("lf_factory", "screen_v1"),
              "completed screen marker removed");
        check(!factory_reset_claim_screen(true), "missing marker cannot be claimed");
    }
    {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        ResetApplyResult result = {};
        check(apply_factory_reset(false, result) == ESP_OK, "attempt-bound reset succeeds");
        check(factory_reset_resume_sd(false), "attempt-bound resume succeeds");
        for (int attempt = 1; attempt <= 3; ++attempt) {
            check(factory_reset_claim_screen(true),
                  "bounded screen attempt " + std::to_string(attempt));
            check(factory_reset_screen_pending(),
                  "bounded screen marker retained " + std::to_string(attempt));
        }
        check(!factory_reset_claim_screen(true), "fourth screen attempt is refused");
        check(!factory_reset_screen_pending() && !hostNvsHas("lf_factory", "screen_v1"),
              "exhausted screen marker is cleared");
    }
    {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        hostNvsPutBlob("lf_factory", "screen_v1", "bad-marker", 10);
        check(!factory_reset_screen_pending(), "malformed screen marker is not pending");
        check(!factory_reset_claim_screen(true), "malformed screen marker cannot be claimed");
        check(!hostNvsHas("lf_factory", "screen_v1"), "malformed screen marker is cleaned");
    }
    {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        hostNvsPutU8("lf_factory", "screen_v1", 1);
        check(!factory_reset_screen_pending(), "type-mismatched screen marker is not pending");
        check(!factory_reset_claim_screen(true), "type-mismatched screen marker cannot be claimed");
        check(!hostNvsHas("lf_factory", "screen_v1"), "type-mismatched screen marker is cleaned");
    }
    {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        hostArmFailure("factory.stage_move", 2);
        ResetApplyResult result = {};
        check(apply_factory_reset(false, result) == ESP_FAIL, "failed reset returns error");
        check(result.rolled_back, "failed reset rolls back");
        check(!hostNvsHas("lf_factory", "screen_v1"), "failed reset creates no screen marker");
        check(!factory_reset_resume_sd(false), "failed reset has nothing to resume");
        check(!hostNvsHas("lf_factory", "screen_v1"), "failed resume creates no screen marker");
    }
    {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        ResetApplyResult result = {};
        check(apply_factory_reset(false, result) == ESP_OK, "marker failure reset succeeds");
        hostNvsFailCommitsInNamespace("lf_factory", 1);
        check(!factory_reset_resume_sd(false), "screen marker write failure keeps reset pending");
        check(factory_reset_pending(), "reset pending survives screen marker write failure");
        check(factory_reset_resume_sd(false), "retry resume writes screen marker and completes");
        check(!factory_reset_pending() && factory_reset_screen_pending(),
              "retry leaves screen marker after pending clears");
    }
    {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        ResetApplyResult result = {};
        check(apply_factory_reset(false, result) == ESP_OK, "resume fault reset succeeds");
        hostArmPowerLoss({"factory.resume_after_screen_marker"});
        bool crashed = false;
        try {
            (void)factory_reset_resume_sd(false);
        } catch (const HostPowerLoss &loss) {
            crashed = loss.point == "factory.resume_after_screen_marker";
        }
        check(crashed, "power loss after screen marker is injected");
        check(factory_reset_pending(), "pending reset survives power loss after screen marker");
        check(factory_reset_screen_pending(), "screen marker survives power loss after marker write");
        check(factory_reset_resume_sd(false), "retry completes reset after screen marker power loss");
        check(!factory_reset_pending() && factory_reset_screen_pending(),
              "screen marker remains after recovery completes");
    }
    {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        hostNvsPutU8("power", "shut_scr", 3);
        ResetApplyResult result = {};
        check(apply_factory_reset(true, result) == ESP_OK, "low-power reset succeeds");
        check(factory_reset_resume_sd(true), "low-power resume succeeds");
        check(hostNvsGetU8("power", "shut_scr") == 3, "low-power screen state preserved");
        check(factory_reset_screen_pending(), "low-power reset records deferred screen");
        check(!factory_reset_claim_screen(false), "low-power boot does not claim deferred screen");
        check(factory_reset_screen_pending(), "low-power boot preserves deferred screen");
    }
    {
        Fixture fixture;
        seed_reset_settings_and_files();
        load_playlist(true);
        ResetApplyResult result = {};
        check(apply_factory_reset(false, result) == ESP_OK, "finish failure reset succeeds");
        check(factory_reset_resume_sd(false), "finish failure resume succeeds");
        check(factory_reset_claim_screen(true), "finish failure claim succeeds");
        hostNvsFailEraseKey("lf_factory", "screen_v1", 1);
        check(factory_reset_finish_screen(true) == ESP_FAIL,
              "screen marker clear failure is reported");
        check(factory_reset_screen_pending(), "screen marker retained after clear failure");
        check(factory_reset_finish_screen(true) == ESP_OK, "screen marker clear retry succeeds");
        check(!factory_reset_screen_pending(), "screen marker cleared after retry");
    }
}

void test_city_slots()
{
    Fixture fixture;
    std::vector<uint8_t> first(kWeatherCityBitmapBytes, 0x55);
    std::vector<uint8_t> second(kWeatherCityBitmapBytes, 0xaa);
    std::vector<uint8_t> buffer(kWeatherCityBitmapBytes);
    const auto old_crc = weather_city_bitmap_crc(first.data(), first.size());
    const auto new_crc = weather_city_bitmap_crc(second.data(), second.size());
    write_bytes(test_path("LumenFolio/weather.city"), first);
    check(board_sd_stage_city(old_crc, second.data()) == ESP_OK, "stage second city");
    check(board_sd_read_city(old_crc, buffer.data()) && buffer == first, "before config commit old city survives");
    check(board_sd_read_city(new_crc, buffer.data()) && buffer == second, "after commit new city selected");
    first[0] = 0;
    check(board_sd_stage_city(new_crc, first.data()) == ESP_OK, "alternate city slot");
    check(board_sd_read_city(new_crc, buffer.data()) && buffer == second, "second slot protected");
}

void test_large_playlist()
{
    Fixture fixture;
    for (int i = 0; i < 129; ++i) {
        write_bytes(test_path("photo" + std::to_string(i) + ".bin"), photo_frame());
    }
    write_playlist(R"({"enabled":true,"minutes":5,"order":["photo128.bin"],"photos":{}})");
    load_playlist();
    check(playlist_frame_count() == 129, "count includes the 129th frame");
    check(playlist_frame_index("photo128.bin") == 0, "custom order includes newest file");
    char path[256] = {};
    check(playlist_frame_at(128, path, sizeof(path)) == ESP_OK, "last index is accessible");
}

void test_weather_interval()
{
    Fixture fixture;
    hostNvsPutBlob("qweather", "jwt", "test", 4);
    write_bytes(test_path("weather.bin"), photo_frame());
    write_playlist(R"({"enabled":false,"minutes":30,"photos":{"weather.bin":{"enabled":true,"minutes":15}},"weather":{"enabled":true,"minutes":15,"hours":12,"latitude":31.23,"longitude":121.47,"location_configured":true}})");
    load_playlist();
    for (int i = 0; i < 4; ++i) {
        playlist_shown("weather.bin", false);
        check(playlist_sleep_seconds() == 600, "weather uses normal maintenance wake");
        hostAdvanceSeconds(899);
        check(!playlist_due(), "weather must not retry before configured interval");
        hostAdvanceSeconds(2);
        check(playlist_due(), "weather must not back off after repeated failures");
    }
}

void test_failed_rotation()
{
    Fixture fixture;
    for (const char *name : {"a.bin", "bad.bin", "b.bin"}) write_bytes(test_path(name), photo_frame());
    write_playlist(R"({"enabled":true,"minutes":5,"order":["a.bin","bad.bin","b.bin"],"photos":{}})");
    load_playlist();
    playlist_resume("a.bin", 0);
    hostAdvanceSeconds(301);
    char name[BOARD_SD_FRAME_NAME_BYTES] = {};
    check(playlist_next(name, sizeof(name)) && !strcmp(name, "bad.bin"), "first rotation target");
    playlist_shown(name, false);
    playlist_current(name, sizeof(name));
    check(!strcmp(name, "a.bin"), "failed frame is not the visible frame");
    playlist_resume("a.bin", 0);
    hostAdvanceSeconds(61);
    check(!playlist_due(), "failure does not retry each minute");
    hostAdvanceSeconds(240);
    check(playlist_next(name, sizeof(name)) && !strcmp(name, "b.bin"), "skip failed target after sleep");
    playlist_shown(name, true);
}

void test_sd_hotplug_state_machine()
{
    {
        Fixture fixture;
        hostSetSdSlotPresent(true);
        hostSetSdMountResult(ESP_OK);
        hostSetSdCardSerial(kCards.first.serial);
        check(board_sd_mount() == ESP_OK, "mount before busy card swap");
        board_sd_hotplug_init(1000);
        check(board_sd_hotplug_wait_ms(1000) == 5000, "stable slot avoids fast polling");
        hostSetSdSlotPresent(false);
        board_sd_hotplug_tick(1400, false);
        check(board_sd_hotplug_wait_ms(1400) == 80, "removal debounce deadline");
        board_sd_hotplug_tick(1500, false);
        hostSetSdCardSerial(kCards.second.serial);
        hostSetSdSlotPresent(true);
        board_sd_hotplug_tick(1600, false);
        board_sd_hotplug_tick(1900, false);
        check(board_sd_hotplug_tick(2000, true).event == board_sd_hotplug_event::removed,
              "confirmed removal survives insertion while busy");
        check(board_sd_hotplug_tick(2050, true).event == board_sd_hotplug_event::mounted &&
              board_sd_serial() == kCards.second.serial, "new card gets fresh mount");
        board_sd_unmount();
    }
    {
        Fixture fixture;
        hostSetSdSlotPresent(true);
        hostSetSdMountResult(ESP_OK);
        hostSetSdCardSerial(kCards.first.serial);
        check(board_sd_mount() == ESP_OK, "hotplug fixture mounts first card");
        check(board_sd_mounted(), "hotplug fixture card is mounted");

        board_sd_hotplug_init(1000);
        hostSetSdSlotPresent(false);
        board_sd_hotplug_result result = board_sd_hotplug_tick(1050, true);
        check(result.event == board_sd_hotplug_event::none && board_sd_mounted(),
              "short removal bounce is debounced");
        hostSetSdSlotPresent(true);
        result = board_sd_hotplug_tick(1070, true);
        result = board_sd_hotplug_tick(1300, true);
        check(result.event == board_sd_hotplug_event::none && board_sd_mounted(),
              "reinserted bounce leaves mounted card untouched");

        hostSetSdSlotPresent(false);
        result = board_sd_hotplug_tick(1400, false);
        result = board_sd_hotplug_tick(1500, false);
        check(result.event == board_sd_hotplug_event::none && board_sd_mounted(),
              "removal waits without storage transaction lock");
        result = board_sd_hotplug_tick(1510, true);
        check(result.event == board_sd_hotplug_event::removed, "deferred removal reports once lock is available");
        check(result.card.serial == kCards.first.serial, "removed event carries old card identity");
        check(!board_sd_mounted(), "confirmed removal unmounts file system");

        hostSetSdCardSerial(kCards.second.serial);
        hostSetSdMountResult(ESP_FAIL);
        hostSetSdSlotPresent(true);
        result = board_sd_hotplug_tick(1600, true);
        result = board_sd_hotplug_tick(1720, true);
        check(result.event == board_sd_hotplug_event::mount_failed && result.error == ESP_FAIL &&
                  !board_sd_mounted(),
              "insertion mount failure is reported without formatting");
        result = board_sd_hotplug_tick(1800, true);
        check(result.event == board_sd_hotplug_event::none, "mount retry waits for backoff deadline");
        result = board_sd_hotplug_tick(1970, true);
        check(result.event == board_sd_hotplug_event::mount_failed, "second mount attempt uses doubled backoff");
        result = board_sd_hotplug_tick(2469, true);
        check(result.event == board_sd_hotplug_event::none, "doubled backoff deadline is enforced");
        hostSetSdMountResult(ESP_OK);
        result = board_sd_hotplug_tick(2470, true);
        check(result.event == board_sd_hotplug_event::mounted && result.error == ESP_OK,
              "automatic remount succeeds without changing slot state");
        check(result.card.serial == kCards.second.serial, "remount reports replacement card identity");
        check(board_sd_mounted(), "replacement card is mounted");
        board_sd_card_id mounted = {};
        check(board_sd_card_identity(mounted) == ESP_OK && mounted.serial == kCards.second.serial,
              "mounted identity matches the replacement card");

        int mount_events = 0;
        int unmount_events = 0;
        bool never_formats = true;
        for (const auto &event : hostEvents()) {
            if (event.name == "sd_mount") {
                ++mount_events;
                if (event.text != "keep") never_formats = false;
            } else if (event.name == "sd_unmount") {
                ++unmount_events;
            }
        }
        check(mount_events >= 3, "hotplug exercised failed retries and successful remount");
        check(unmount_events >= 1, "hotplug exercised unmount");
        check(never_formats, "hotplug mount always keeps format_if_mount_failed disabled");

        write_bytes(test_path("photo.bin"), photo_frame());
        write_playlist(R"({"enabled":false,"minutes":60,"order":["photo.bin"],"photos":{}})");
        load_playlist(true);
        playlist_resume("photo.bin", 12);
        char current[BOARD_SD_FRAME_NAME_BYTES] = {};
        playlist_current(current, sizeof(current));
        check(std::strcmp(current, "photo.bin") == 0, "playlist resume state established before remount");
        check(playlist_reload_after_remount(true) == ESP_OK, "same-card remount reloads playlist");
        playlist_current(current, sizeof(current));
        check(std::strcmp(current, "photo.bin") == 0, "same-card remount retains restore cursor");
        check(playlist_reload_after_remount(false) == ESP_OK, "different-card remount reloads playlist");
        playlist_current(current, sizeof(current));
        check(current[0] == '\0', "different-card remount clears old restore cursor");
    }
}

}  // namespace

int main(int argc, char **argv)
{
    static_assert(std::string_view(BOARD_SD_MOUNT_POINT) != "/sdcard",
                  "host tests must override the real SD mount point");
    if (argc < 2 || argc > 3) {
        std::fprintf(stderr, "usage: test_storage_host <isolated-test-root> [test-name-filter]\n");
        return 2;
    }
    if (std::strlen(BOARD_SD_MOUNT_POINT) > 64) {
        std::fprintf(stderr, "host mount path is too long for product path buffers\n");
        return 4;
    }
    root_path = fs::path(argv[1]);
    std::error_code error;
    fs::create_directories(root_path, error);
    const fs::path declared = from_utf8(BOARD_SD_MOUNT_POINT);
    const std::string actual_key = lower_ascii(wide_to_utf8(fs::weakly_canonical(root_path).generic_wstring()));
    const std::string declared_key = lower_ascii(wide_to_utf8(fs::weakly_canonical(declared).generic_wstring()));
    if (actual_key != declared_key) {
        std::fprintf(stderr, "test root mismatch: argv=%s compiled=%s\n", actual_key.c_str(), declared_key.c_str());
        return 3;
    }

    const std::string_view filter = argc == 3 ? std::string_view(argv[2]) : std::string_view();
    const struct {
        const char *name;
        void (*run)();
    } tests[] = {
        {"marker_and_policy", test_marker_and_policy},
        {"embedded_frame_decode_buffer_order", test_embedded_frame_decode_buffer_order},
        {"rename_basic_and_protection", test_rename_basic_and_protection},
        {"rename_exact_request_and_content_identity", test_rename_exact_request_and_content_identity},
        {"rename_case_only_and_temp_collision", test_rename_case_only_and_temp_collision},
        {"rename_power_loss_commit_recovery", test_rename_power_loss_commit_recovery},
        {"rename_rollback_failures", test_rename_rollback_failures},
        {"rename_recovery_interruptions", test_rename_recovery_interruptions},
        {"rename_wrong_card_and_stale_display", test_rename_wrong_card_and_stale_display},
        {"blank_widget_visibility", test_blank_widget_visibility},
        {"weather_legacy_location_migration", test_weather_legacy_location_migration},
        {"factory_reset_full_and_card_binding", test_factory_reset_full_and_card_binding},
        {"factory_reset_rollback_and_resume_interruptions", test_factory_reset_rollback_and_resume_interruptions},
        {"factory_reset_power_loss_resume", test_factory_reset_power_loss_resume},
        {"factory_reset_marker_fail_closed", test_factory_reset_marker_fail_closed},
        {"http_reset_response_and_ble_cleanup", test_http_reset_response_and_ble_cleanup},
        {"factory_reset_screen_marker_and_power_boundary",
         test_factory_reset_screen_marker_and_power_boundary},
        {"city_slots", test_city_slots},
        {"large_playlist", test_large_playlist},
        {"weather_interval", test_weather_interval},
        {"failed_rotation", test_failed_rotation},
        {"sd_hotplug_state_machine", test_sd_hotplug_state_machine},
    };
    for (const auto &test : tests) {
        if (!filter.empty() && std::string_view(test.name).find(filter) == std::string_view::npos) continue;
        std::fprintf(stderr, "RUN %s\n", test.name);
        test.run();
    }

    if (failures != 0) {
        std::fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("storage host fault-injection tests passed: %d checks\n", checks);
    return 0;
}
