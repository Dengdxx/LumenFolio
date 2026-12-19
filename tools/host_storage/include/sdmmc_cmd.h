#pragma once

#include <stdio.h>

typedef struct {
    uint8_t mfg_id;
    uint16_t oem_id;
    char name[8];
    uint8_t revision;
    uint32_t serial;
    uint16_t date;
} sdmmc_cid_t;

typedef struct {
    sdmmc_cid_t cid;
} sdmmc_card_t;

static inline void sdmmc_card_print_info(FILE *stream, const sdmmc_card_t *card)
{
    (void)stream;
    (void)card;
}
