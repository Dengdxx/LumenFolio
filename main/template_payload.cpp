#include "template_payload.h"

#include <cstring>

#include "storage_name.h"

namespace {

uint16_t get_u16(const uint8_t *data)
{
    return static_cast<uint16_t>(data[0]) | static_cast<uint16_t>(data[1] << 8);
}

uint32_t get_u32(const uint8_t *data)
{
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

void put_u16(uint8_t *data, uint16_t value)
{
    data[0] = static_cast<uint8_t>(value);
    data[1] = static_cast<uint8_t>(value >> 8);
}

size_t frame_bytes_from_header(const uint8_t *source, size_t source_size)
{
    if (source == nullptr || source_size < EPD_FRAME_RAW_HEADER_BYTES) return 0;
    const bool compressed = memcmp(source, "EPD2", 4) == 0;
    if (!compressed && memcmp(source, "EPD1", 4) != 0) return 0;
    if (get_u16(source + 4) != 0 || get_u16(source + 6) != 0 ||
        get_u16(source + 8) != EPD_FRAME_WIDTH || get_u16(source + 10) != EPD_FRAME_HEIGHT) {
        return 0;
    }
    if (!compressed) return EPD_FRAME_RAW_HEADER_BYTES + EPD_FRAME_PIXEL_BYTES;
    if (source_size < EPD_FRAME_ZLIB_HEADER_BYTES) return 0;
    const size_t payload = get_u32(source + 12);
    if (payload == 0 || payload > EPD_FRAME_MAX_BYTES - EPD_FRAME_ZLIB_HEADER_BYTES) return 0;
    return EPD_FRAME_ZLIB_HEADER_BYTES + payload;
}

bool starts_with_kind(const char *name, const char *kind)
{
    const size_t length = strlen(kind);
    if (name == nullptr || strlen(name) < 3 + length) return false;
    for (size_t index = 0; index < length; ++index) {
        unsigned char left = static_cast<unsigned char>(name[3 + index]);
        unsigned char right = static_cast<unsigned char>(kind[index]);
        if (left >= 'A' && left <= 'Z') left = static_cast<unsigned char>(left + ('a' - 'A'));
        if (left != right) return false;
    }
    return true;
}

WidgetKind filename_group(const char *name)
{
    if (name == nullptr) return WidgetKind::none;
    if (lumenfolio::storage::same_name(name, "LF-calendar.bin")) return WidgetKind::calendar;
    if (lumenfolio::storage::same_name(name, "LF-memo.bin")) return WidgetKind::memo;
    if (lumenfolio::storage::same_name(name, "LF-countdown.bin")) return WidgetKind::countdown;
    if (name[0] != '\0' && name[1] != '\0' && name[2] == '-' &&
        (name[0] == 'L' || name[0] == 'l') && (name[1] == 'F' || name[1] == 'f')) {
        if (starts_with_kind(name, "memo")) return WidgetKind::memo;
        if (starts_with_kind(name, "countdown")) return WidgetKind::countdown;
    }
    return WidgetKind::none;
}

const char *blank_metadata(WidgetKind kind)
{
    if (kind == WidgetKind::countdown) return R"({"kind":"countdown","title":"","body":"","target":0})";
    if (kind == WidgetKind::calendar) return R"({"kind":"calendar","title":"","body":""})";
    return R"({"kind":"memo","title":"","body":""})";
}

}  // namespace

size_t build_blank_epd1(uint8_t *out, size_t capacity)
{
    if (out == nullptr || capacity < kBlankEpdFrameBytes) return 0;
    memcpy(out, "EPD1", 4);
    put_u16(out + 4, 0);
    put_u16(out + 6, 0);
    put_u16(out + 8, EPD_FRAME_WIDTH);
    put_u16(out + 10, EPD_FRAME_HEIGHT);
    memset(out + EPD_FRAME_RAW_HEADER_BYTES, 0x11, EPD_FRAME_PIXEL_BYTES);
    return kBlankEpdFrameBytes;
}

bool is_blank_epd1(const uint8_t *data, size_t size)
{
    if (data == nullptr || size != kBlankEpdFrameBytes) return false;
    if (memcmp(data, "EPD1", 4) != 0 || get_u16(data + 4) != 0 || get_u16(data + 6) != 0 ||
        get_u16(data + 8) != EPD_FRAME_WIDTH || get_u16(data + 10) != EPD_FRAME_HEIGHT) {
        return false;
    }
    for (size_t index = EPD_FRAME_RAW_HEADER_BYTES; index < size; ++index) {
        if (data[index] != 0x11) return false;
    }
    return true;
}

bool build_blank_component(const uint8_t *source, size_t source_size, const char *filename,
                           uint8_t *out, size_t capacity, size_t &out_size)
{
    out_size = 0;
    const size_t frame_bytes = frame_bytes_from_header(source, source_size);
    if (frame_bytes == 0 || frame_bytes > source_size || filename == nullptr) return false;
    if (lumenfolio::storage::same_name(filename, "weather.bin")) {
        const size_t built = build_blank_epd1(out, capacity);
        if (built == 0) return false;
        out_size = built;
        return true;
    }

    const uint8_t *tail = source + frame_bytes;
    const size_t tail_size = source_size - frame_bytes;
    WidgetPayloadInfo existing;
    const bool has_widget = widget_payload_inspect(tail, tail_size, &existing);
    WidgetKind name_kind = filename_group(filename);
    WidgetKind output_kind = WidgetKind::none;
    uint8_t version = 0;
    if (has_widget) {
        version = existing.version;
        output_kind = existing.kind;
        if (version == 2) output_kind = WidgetKind::calendar;
        else if (version == 3) output_kind = WidgetKind::countdown;
        else if (name_kind != WidgetKind::none) output_kind = name_kind;
    } else if (name_kind != WidgetKind::none) {
        if (name_kind == WidgetKind::calendar) version = 2;
        else if (name_kind == WidgetKind::memo) version = 1;
        else version = 3;
        output_kind = name_kind;
    } else {
        return false;
    }

    const size_t tail_offset = kBlankEpdFrameBytes;
    const char *metadata = blank_metadata(output_kind);
    size_t prefix = kWidgetPrefix;
    if (version == 2) prefix = kCalHeaderBytes + kCalDayBytes;
    if (version == 3) prefix = kAnnivPrefixBytes;
    const size_t tail_bytes = prefix + strlen(metadata);
    if (tail_bytes > kWidgetLimit || tail_offset > capacity ||
        tail_bytes > capacity - tail_offset) {
        return false;
    }
    const size_t epd_bytes = build_blank_epd1(out, capacity);
    if (epd_bytes == 0 || epd_bytes != tail_offset) return false;

    uint8_t *dst = out + tail_offset;
    memset(dst, 0, tail_bytes);
    if (version == 1) memcpy(dst, "LFW1", 4);
    else if (version == 2) memcpy(dst, "LFW2", 4);
    else if (version == 3) memcpy(dst, "LFW3", 4);
    else return false;

    if (has_widget) memcpy(dst + 4, tail + 4, kWidgetPrefix - 4);
    if (version == 2) {
        const size_t assets_offset = kWidgetPrefix;
        const size_t assets_bytes = kCalAtlasBytes + kCalQuotesBytes;
        if (has_widget && existing.version == 2 && tail_size >= assets_offset + assets_bytes) {
            memcpy(dst + assets_offset, tail + assets_offset, assets_bytes);
        }
        uint8_t *header = dst + kWidgetPrefix + kCalAtlasBytes + kCalQuotesBytes;
        put_u16(header + 0, 20089);
        put_u16(header + 2, 1);
        memset(header + 4, 0, kCalDayBytes);
    }
    memcpy(dst + prefix, metadata, strlen(metadata));

    WidgetPayloadInfo verified;
    if (!widget_payload_inspect(dst, tail_bytes, &verified) || verified.kind != output_kind ||
        verified.version != version) {
        return false;
    }
    out_size = tail_offset + tail_bytes;
    return true;
}

bool build_canonical_blank_component(WidgetKind kind, uint8_t *out, size_t capacity,
                                     size_t &out_size)
{
    out_size = 0;
    if (kind == WidgetKind::none) return false;
    const uint8_t version = kind == WidgetKind::calendar ? 2 : kind == WidgetKind::countdown ? 3 : 1;
    const char *metadata = blank_metadata(kind);
    size_t prefix = kWidgetPrefix;
    if (version == 2) prefix = kCalHeaderBytes + kCalDayBytes;
    if (version == 3) prefix = kAnnivPrefixBytes;
    const size_t tail_bytes = prefix + strlen(metadata);
    if (tail_bytes > kWidgetLimit || capacity < kBlankEpdFrameBytes ||
        tail_bytes > capacity - kBlankEpdFrameBytes) {
        return false;
    }
    const size_t epd_bytes = build_blank_epd1(out, capacity);
    if (epd_bytes == 0 || epd_bytes != kBlankEpdFrameBytes) return false;

    uint8_t *dst = out + epd_bytes;
    memset(dst, 0, tail_bytes);
    if (version == 1) memcpy(dst, "LFW1", 4);
    else if (version == 2) memcpy(dst, "LFW2", 4);
    else memcpy(dst, "LFW3", 4);

    if (version == 2) {
        uint8_t *header = dst + kWidgetPrefix + kCalAtlasBytes + kCalQuotesBytes;
        put_u16(header + 0, 20089);
        put_u16(header + 2, 1);
        memset(header + 4, 0, kCalDayBytes);
    }
    memcpy(dst + prefix, metadata, strlen(metadata));

    WidgetPayloadInfo verified;
    if (!widget_payload_inspect(dst, tail_bytes, &verified) || verified.kind != kind ||
        verified.version != version) {
        return false;
    }
    out_size = epd_bytes + tail_bytes;
    return true;
}
