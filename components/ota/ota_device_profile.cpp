#include "ota_device_profile.hpp"

#include <esp_flash.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_psram.h>
#include <string_view>

#include "ota_release_trust.hpp"

namespace ota {

bool matches_release_device_profile(const esp_partition_t* destination) {
  constexpr char kTag[] = "ota";
  uint32_t flash_bytes = 0;
  const esp_err_t flash_status =
      esp_flash_get_physical_size(esp_flash_default_chip, &flash_bytes);
  // On this board ECC is disabled, so IDF's attached-chip capacity is the
  // physical capacity. IDF returns zero when the chip was not initialized.
#if CONFIG_SPIRAM
  const size_t psram_bytes = esp_psram_get_size();
#else
  const size_t psram_bytes = 0;
#endif
  if (flash_status != ESP_OK || flash_bytes != (kVerifiedFlashMib << 20) ||
      psram_bytes != (8u << 20)) {
    ESP_LOGE(kTag, "unsupported capacity: flash_status=%s flash=%u PSRAM=%u",
             esp_err_to_name(flash_status), static_cast<unsigned>(flash_bytes),
             static_cast<unsigned>(psram_bytes));
    return false;
  }

  const esp_partition_t* running = esp_ota_get_running_partition();
  bool running_verified = false;
  bool destination_verified = false;
  for (const PartitionExpectation& expected : kDevicePartitionExpectations) {
    const auto type = static_cast<esp_partition_type_t>(expected.type);
    const auto subtype = static_cast<esp_partition_subtype_t>(expected.subtype);
    const esp_partition_t* entry =
        esp_partition_find_first(type, subtype, nullptr);
    // Use the same canonical entries that IDF's update/boot APIs resolve.
    // In particular the boot selection code finds otadata by type/subtype.
    if (entry == nullptr || entry->flash_chip != esp_flash_default_chip ||
        std::string_view(entry->label) != expected.label ||
        !partition_matches(expected,
                           {true, static_cast<uint8_t>(entry->type),
                            static_cast<uint8_t>(entry->subtype),
                            entry->address, entry->size}) ||
        entry->encrypted || entry->readonly) {
      ESP_LOGE(kTag, "partition %s does not match supported layout",
               expected.label);
      return false;
    }
    if (type == ESP_PARTITION_TYPE_APP && entry == running) {
      running_verified = true;
    }
    if (type == ESP_PARTITION_TYPE_APP &&
        subtype != ESP_PARTITION_SUBTYPE_APP_FACTORY && entry == destination) {
      destination_verified = true;
    }
  }
  if (!running_verified || !destination_verified || destination == running) {
    ESP_LOGE(kTag, "running or destination partition incompatible with OTA");
    return false;
  }
  return true;
}

}  // namespace ota
