#pragma once
// Host-test stub: log calls are discarded. Arguments have no side
// effects device code depends on (esp_err_to_name is pure).
#define ESP_LOGE(tag, fmt, ...) ((void)0)
#define ESP_LOGW(tag, fmt, ...) ((void)0)
#define ESP_LOGI(tag, fmt, ...) ((void)0)
#define ESP_LOGD(tag, fmt, ...) ((void)0)
