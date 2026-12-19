#pragma once

#ifdef __cplusplus
extern "C" {
#endif
void host_storage_log(char level, const char *tag, const char *format, ...);
#ifdef __cplusplus
}
#endif

#define ESP_LOGE(tag, format, ...) host_storage_log('E', tag, format, ##__VA_ARGS__)
#define ESP_LOGW(tag, format, ...) host_storage_log('W', tag, format, ##__VA_ARGS__)
#define ESP_LOGI(tag, format, ...) host_storage_log('I', tag, format, ##__VA_ARGS__)
#define ESP_LOGD(tag, format, ...) host_storage_log('D', tag, format, ##__VA_ARGS__)
