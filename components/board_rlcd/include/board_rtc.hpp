#pragma once

#ifdef ESP_PLATFORM

#include <esp_err.h>

#include "app_snapshot.hpp"

namespace board {

// The PCF85063 (0x51) on the shared I2C bus. Holds Taiwan local time as the
// firmware wrote it; nothing here knows about time zones or about which clock
// to believe - that is net_time's job.
enum class RtcStatus {
  Ok,
  // Answered, but its oscillator-stop flag is set (it lost timekeeping and has
  // not been written since) or the registers do not decode.
  Invalid,
  // The bus or the chip did not answer.
  Absent,
};

// Read-only: no register is written by a read.
RtcStatus rtc_read(app_core::RtcDateTime& out);

// Writes all seven time registers in one transaction, which also clears the
// oscillator-stop flag, so a chip that has never been written reads as invalid
// until this runs once.
esp_err_t rtc_write(const app_core::RtcDateTime& local);

}  // namespace board

#endif  // ESP_PLATFORM
