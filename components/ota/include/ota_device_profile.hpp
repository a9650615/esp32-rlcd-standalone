#pragma once

#include <esp_partition.h>
#include <cstdint>

namespace ota {

inline constexpr uint32_t kVerifiedFlashMib = 16;

// Checks C-1 configuration compatibility for this exact write destination.
bool matches_release_device_profile(const esp_partition_t* destination);

}  // namespace ota
