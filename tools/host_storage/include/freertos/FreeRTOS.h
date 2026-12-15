#pragma once

#include <stdint.h>

typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(ms) static_cast<TickType_t>(ms)
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
