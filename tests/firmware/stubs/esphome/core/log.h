#pragma once
// Logging is discarded, but the arguments are still type-checked and "used".
inline void stub_log(const char *, const char *, ...) {}
#define ESP_LOGE(tag, ...) stub_log(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) stub_log(tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) stub_log(tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) stub_log(tag, __VA_ARGS__)
