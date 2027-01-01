#pragma once
// Host-test stub: errors and warnings are recorded (fake::device_log_contains)
// so a test can require that an exit says what happened; the rest is dropped.
#ifdef __cplusplus
extern "C" {
#endif
void fake_device_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
#ifdef __cplusplus
}
#endif
#define ESP_LOGE(tag, fmt, ...) fake_device_log(fmt, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) fake_device_log(fmt, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) ((void)0)
#define ESP_LOGD(tag, fmt, ...) ((void)0)
