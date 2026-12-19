#pragma once

#include <stdint.h>

typedef struct {
    uint32_t flags;
    int slot;
    int max_freq_khz;
    int speed;
} sdmmc_host_t;

typedef struct {
    int width;
    int clk;
    int cmd;
    int d0;
    int d1;
    int d2;
    int d3;
    int cd;
    int wp;
    uint32_t flags;
} sdmmc_slot_config_t;

#define SDMMC_HOST_DEFAULT() {0, 1, 20000, 0}
#define SDMMC_SLOT_CONFIG_DEFAULT() {0, 0, 0, 0, 0, 0, 0, 0, 0, 0}
#define SDMMC_SLOT_NO_CD (-1)
#define SDMMC_SLOT_NO_WP (-1)
#define SDMMC_FREQ_DEFAULT 20000
