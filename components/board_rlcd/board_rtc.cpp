#include "board_rtc.hpp"

#ifdef ESP_PLATFORM

#include <cstring>

#include <esp_log.h>

#include "board_i2c.hpp"

namespace board {
namespace {

constexpr char kTag[] = "board_rtc";
constexpr uint8_t kAddress = 0x51;
constexpr uint8_t kSecondsRegister = 0x04;

// One device handle for the life of the app. The shared bus never releases a
// handle it gave out, so adding one per call would grow by one a read.
i2c_master_dev_handle_t device() {
  static i2c_master_dev_handle_t handle = nullptr;
  if (handle != nullptr) return handle;
  if (board_i2c_init() != ESP_OK) return nullptr;
  if (board_i2c_add_device(kAddress, 100'000, handle) != ESP_OK) {
    handle = nullptr;
  }
  return handle;
}

}  // namespace

RtcStatus rtc_read(app_core::RtcDateTime& out) {
  i2c_master_dev_handle_t dev = device();
  if (dev == nullptr) return RtcStatus::Absent;
  uint8_t pointer = kSecondsRegister;
  uint8_t registers[7]{};
  const esp_err_t result =
      i2c_master_transmit_receive(dev, &pointer, 1, registers, 7, 100);
  if (result != ESP_OK) {
    ESP_LOGW(kTag, "RTC read failed: %s", esp_err_to_name(result));
    return RtcStatus::Absent;
  }
  // Bit 7 of the seconds register is the oscillator-stop flag: set whenever
  // the chip has lost timekeeping, cleared only by a write.
  if ((registers[0] & 0x80U) != 0 ||
      !app_core::decode_pcf85063(registers, sizeof(registers), out)) {
    return RtcStatus::Invalid;
  }
  return RtcStatus::Ok;
}

esp_err_t rtc_write(const app_core::RtcDateTime& local) {
  uint8_t registers[7]{};
  if (!app_core::encode_pcf85063(local, registers, sizeof(registers))) {
    return ESP_ERR_INVALID_ARG;
  }
  i2c_master_dev_handle_t dev = device();
  if (dev == nullptr) return ESP_ERR_NOT_FOUND;
  // Pointer then seven values in one transaction: the chip auto-increments,
  // and splitting it would let the seconds roll over between writes.
  uint8_t payload[8];
  payload[0] = kSecondsRegister;
  std::memcpy(payload + 1, registers, sizeof(registers));
  return i2c_master_transmit(dev, payload, sizeof(payload), 100);
}

}  // namespace board

#endif  // ESP_PLATFORM
