#include "reset_marker.h"

#include <cstring>

namespace {

constexpr uint32_t kMagic = 0x4d52464cU;
constexpr uint16_t kVersion = 2;
constexpr size_t kCardOffset = 8;
constexpr size_t kCrcOffset = kResetMarkerBytes - 4;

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

uint32_t crc32(const uint8_t *data, size_t size)
{
    uint32_t crc = 0xffffffffU;
    for (size_t index = 0; index < size; ++index) {
        crc ^= data[index];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
        }
    }
    return crc ^ 0xffffffffU;
}

}  // namespace

void reset_marker_encode(const board_sd_card_id &card, uint8_t (&out)[kResetMarkerBytes])
{
    memset(out, 0, kResetMarkerBytes);
    put_u32(out + 0, kMagic);
    put_u16(out + 4, kVersion);
    put_u32(out + kCardOffset + 0, card.mfg_id);
    put_u32(out + kCardOffset + 4, card.oem_id);
    memcpy(out + kCardOffset + 8, card.name, sizeof(card.name));
    put_u32(out + kCardOffset + 16, card.revision);
    put_u32(out + kCardOffset + 20, card.serial);
    put_u32(out + kCardOffset + 24, card.date);
    put_u32(out + kCrcOffset, crc32(out, kCrcOffset));
}

bool reset_marker_decode(const uint8_t *bytes, size_t size, board_sd_card_id &card)
{
    memset(&card, 0, sizeof(card));
    if (bytes == nullptr || size != kResetMarkerBytes ||
        get_u32(bytes + 0) != kMagic || get_u16(bytes + 4) != kVersion ||
        get_u32(bytes + kCrcOffset) != crc32(bytes, kCrcOffset)) {
        return false;
    }
    const uint8_t *identity = bytes + kCardOffset;
    card.mfg_id = get_u32(identity + 0);
    card.oem_id = get_u32(identity + 4);
    memcpy(card.name, identity + 8, sizeof(card.name));
    card.revision = get_u32(identity + 16);
    card.serial = get_u32(identity + 20);
    card.date = get_u32(identity + 24);
    return true;
}
