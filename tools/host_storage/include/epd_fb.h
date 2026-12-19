#pragma once

#include <stdint.h>

uint8_t *epd_fb_back();
uint8_t *epd_fb_front();
void epd_fb_draw_rows(const uint8_t *rows);
