#pragma once

#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif
void vTaskDelay(TickType_t ticks);
void vTaskDelete(void *task);
#ifdef __cplusplus
}
#endif
