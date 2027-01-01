#pragma once
// Host-test stub for nvs_flash init/erase plus the NVS error codes
// nvs_store.cpp checks. Values only need to be distinct.
#include "esp_err.h"
#define ESP_ERR_NVS_NO_FREE_PAGES 0x1101
#define ESP_ERR_NVS_NEW_VERSION_FOUND 0x1102
#define ESP_ERR_NVS_NOT_FOUND 0x1103
#ifdef __cplusplus
extern "C" {
#endif
esp_err_t nvs_flash_init(void);
esp_err_t nvs_flash_erase(void);
#ifdef __cplusplus
}
#endif
