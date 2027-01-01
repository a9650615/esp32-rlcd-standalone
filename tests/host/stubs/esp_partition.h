#pragma once
#include <stdint.h>
#include "esp_err.h"
#include "esp_flash.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef enum {
  ESP_PARTITION_TYPE_APP = 0,
  ESP_PARTITION_TYPE_DATA = 1,
  ESP_PARTITION_TYPE_ANY = 0xff,
} esp_partition_type_t;
typedef enum {
  ESP_PARTITION_SUBTYPE_APP_FACTORY = 0x00,
  ESP_PARTITION_SUBTYPE_APP_OTA_0 = 0x10,
  ESP_PARTITION_SUBTYPE_APP_OTA_1 = 0x11,
  ESP_PARTITION_SUBTYPE_DATA_OTA = 0x00,
  ESP_PARTITION_SUBTYPE_DATA_NVS = 0x02,
  ESP_PARTITION_SUBTYPE_ANY = 0xff,
} esp_partition_subtype_t;
typedef struct esp_partition_t {
  esp_flash_t* flash_chip;
  esp_partition_type_t type;
  esp_partition_subtype_t subtype;
  uint32_t address;  // real IDF field name
  uint32_t size;
  char label[17];
  uint8_t encrypted;
  uint8_t readonly;
} esp_partition_t;
const esp_partition_t* esp_partition_find_first(
    esp_partition_type_t type, esp_partition_subtype_t subtype,
    const char* label);
esp_err_t esp_partition_erase_range(const esp_partition_t* partition,
                                    uint32_t offset, uint32_t size);
#ifdef __cplusplus
}
#endif
