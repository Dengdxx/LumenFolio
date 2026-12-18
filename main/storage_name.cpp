#include "storage_name.h"

#include <cctype>
#include <cstring>
#include <initializer_list>

namespace lumenfolio::storage {
namespace {

constexpr char kForbiddenChars[] = "\\/:*?\"<>|";

unsigned char ascii_lower(unsigned char value)
{
    return value >= 'A' && value <= 'Z' ? static_cast<unsigned char>(value + ('a' - 'A')) : value;
}

bool valid_utf8(const char *text, size_t length)
{
    const auto *bytes = reinterpret_cast<const unsigned char *>(text);
    for (size_t index = 0; index < length;) {
        const unsigned char lead = bytes[index];
        if (lead < 0x80) {
            if (lead < 0x20 || lead == 0x7f) return false;
            ++index;
            continue;
        }

        size_t continuation = 0;
        unsigned char second_min = 0x80;
        unsigned char second_max = 0xbf;
        if (lead >= 0xc2 && lead <= 0xdf) {
            continuation = 1;
        } else if (lead >= 0xe0 && lead <= 0xef) {
            continuation = 2;
            if (lead == 0xe0) second_min = 0xa0;
            if (lead == 0xed) second_max = 0x9f;
        } else if (lead >= 0xf0 && lead <= 0xf4) {
            continuation = 3;
            if (lead == 0xf0) second_min = 0x90;
            if (lead == 0xf4) second_max = 0x8f;
        } else {
            return false;
        }
        if (length - index <= continuation) return false;
        const unsigned char second = bytes[index + 1];
        if (second < second_min || second > second_max) return false;
        if (lead == 0xc2 && second <= 0x9f) return false;
        for (size_t offset = 2; offset <= continuation; ++offset) {
            if ((bytes[index + offset] & 0xc0) != 0x80) return false;
        }
        index += continuation + 1;
    }
    return true;
}

bool reserved_dos_name(const char *name, size_t length)
{
    const char *dot = static_cast<const char *>(memchr(name, '.', length));
    const size_t stem_length = dot == nullptr ? length : static_cast<size_t>(dot - name);
    if (stem_length == 0 || stem_length > 8) return false;
    char stem[9] = {};
    for (size_t index = 0; index < stem_length; ++index) {
        stem[index] = static_cast<char>(ascii_lower(static_cast<unsigned char>(name[index])));
    }
    for (const char *reserved : {"con", "prn", "aux", "nul", "clock$", "conin$", "conout$"}) {
        if (strcmp(stem, reserved) == 0) return true;
    }
    if (stem_length == 4 &&
        (memcmp(stem, "com", 3) == 0 || memcmp(stem, "lpt", 3) == 0) &&
        stem[3] >= '1' && stem[3] <= '9') {
        return true;
    }
    return false;
}

}  // namespace

bool valid_frame_name(const char *name)
{
    if (name == nullptr) return false;
    size_t length = 0;
    while (length <= kFrameNameMaxBytes && name[length] != '\0') ++length;
    if (length < 5 || length > kFrameNameMaxBytes) return false;
    if (!same_name(name + length - 4, ".bin")) return false;
    if (!valid_utf8(name, length)) return false;
    if (strpbrk(name, kForbiddenChars) != nullptr) return false;
    if (name[0] == ' ' || name[0] == '.') return false;
    const size_t stem_length = length - 4;
    if (name[stem_length - 1] == ' ' || name[stem_length - 1] == '.') return false;
    return !reserved_dos_name(name, stem_length);
}

int compare_name(const char *left, const char *right)
{
    if (left == nullptr || right == nullptr) {
        return left == right ? 0 : (left == nullptr ? -1 : 1);
    }
    for (;;) {
        const unsigned char a = static_cast<unsigned char>(*left);
        const unsigned char b = static_cast<unsigned char>(*right);
        const unsigned char la = ascii_lower(a);
        const unsigned char lb = ascii_lower(b);
        if (la != lb) return la < lb ? -1 : 1;
        if (a == 0) return 0;
        ++left;
        ++right;
    }
}

bool same_name(const char *left, const char *right)
{
    return left != nullptr && right != nullptr && compare_name(left, right) == 0;
}

bool system_component_name(const char *name)
{
    if (name == nullptr) return false;
    if (same_name(name, "weather.bin")) return true;
    return name[0] != '\0' && name[1] != '\0' && name[2] == '-' &&
           ascii_lower(static_cast<unsigned char>(name[0])) == 'l' &&
           ascii_lower(static_cast<unsigned char>(name[1])) == 'f';
}

bool system_template_name(const char *name)
{
    if (name == nullptr) return false;
    return same_name(name, "weather.bin") || same_name(name, "LF-calendar.bin") ||
           same_name(name, "LF-memo.bin") || same_name(name, "LF-countdown.bin");
}

}  // namespace lumenfolio::storage
