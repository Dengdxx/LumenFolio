#pragma once

#include <stdint.h>
#include <stdlib.h>

typedef int32_t esp_err_t;

#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM -2
#define ESP_ERR_INVALID_ARG -3
#define ESP_ERR_INVALID_STATE -4
#define ESP_ERR_INVALID_SIZE -5
#define ESP_ERR_NOT_FOUND -6
#define ESP_ERR_NOT_SUPPORTED -7
#define ESP_ERR_TIMEOUT -8
#define ESP_ERR_INVALID_RESPONSE -9
#define ESP_ERR_INVALID_CRC -10
#define ESP_ERR_NOT_ALLOWED -11
#define ESP_ERR_NVS_NOT_FOUND -20
#define ESP_ERR_NVS_TYPE_MISMATCH -21
#define ESP_ERR_NVS_INVALID_LENGTH -22

#ifdef __cplusplus
extern "C" {
#endif
const char *esp_err_to_name(esp_err_t err);
#ifdef __cplusplus
}
#endif

#define ESP_ERROR_CHECK(expr) \
    do { \
        const esp_err_t host_err = (expr); \
        if (host_err != ESP_OK) abort(); \
    } while (0)
