#include "epd_fb_rotate.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <vector>

namespace {

uint8_t source_pixel(size_t x, size_t y)
{
    return static_cast<uint8_t>((x * 7 + y * 3 + 1) & 0x0F);
}

uint8_t packed_pixel(const std::vector<uint8_t> &buffer, size_t width, size_t height,
                     size_t x, size_t y)
{
    const size_t plane_line = width / 4;
    const size_t plane_bytes = plane_line * height;
    const bool sub = x >= width / 2;
    const size_t local_x = sub ? x - width / 2 : x;
    const size_t offset = (sub ? plane_bytes : 0) + y * plane_line + local_x / 2;
    return (local_x & 1) ? (buffer[offset] & 0x0F) : (buffer[offset] >> 4);
}

bool test_size(size_t width, size_t height)
{
    const size_t row_bytes = width / 2;
    std::vector<uint8_t> source(row_bytes * height);
    for (size_t y = 0; y < height; ++y) {
        for (size_t x = 0; x < width; x += 2) {
            source[y * row_bytes + x / 2] =
                static_cast<uint8_t>((source_pixel(x, y) << 4) | source_pixel(x + 1, y));
        }
    }

    std::vector<uint8_t> before = source;
    std::vector<uint8_t> output(row_bytes * height, 0xA5);
    epd_fb_rotate_180(source.data(), output.data(), width, height);
    if (source != before) {
        printf("source buffer modified at %zux%zu\n", width, height);
        return false;
    }

    for (size_t y = 0; y < height; ++y) {
        for (size_t x = 0; x < width; ++x) {
            const uint8_t want = source_pixel(width - 1 - x, height - 1 - y);
            const uint8_t got = packed_pixel(output, width, height, x, y);
            if (got != want) {
                printf("mismatch at %zux%zu (%zu,%zu): got %u want %u\n",
                       width, height, x, y, got, want);
                return false;
            }
        }
    }
    return true;
}

}  // namespace

int main()
{
    if (!test_size(12, 8)) return 1;
    if (!test_size(1200, 1600)) return 1;
    printf("epd-fb-rotate ok (12x8, 1200x1600)\n");
    return 0;
}
