#pragma once

#include <ctime>

#include <esp_err.h>

#include "clock_source.hpp"
#include "net_time_convert.hpp"

namespace net_time {

// The one owner of the current time and of where it came from.
//
// The system clock (time()) is the clock. It is seeded once at boot from the
// best candidate clock_source.hpp's choose_boot_clock() can find (RTC, else the
// time this board last wrote down, else the build stamp), corrected by SNTP when
// the scheduler brings the network up, and written back to the RTC and to flash
// so the next power cycle resumes from it. Everything that needs the time -
// the panel's clock, market-hours decisions, the scheduler - reads it here and
// nowhere else.
//
// Call after the shared I2C bus can be used (board_i2c_init()) and before
// anything reads the time. Sets the process time zone.
esp_err_t init();

struct Reading {
  app_core::RtcDateTime local;
  std::time_t epoch = 0;
  ClockSource source = ClockSource::Build;
};

// Always answers: the clock is never "absent", only more or less trustworthy.
Reading read();

// True when the source is Rtc or Network, i.e. when a decision that depends
// on the real date may use the answer.
bool trusted();

// One SNTP exchange. Blocks up to timeout_ms and needs an IP address. On
// success the source becomes Network, the time is written to the RTC, and the
// next persist_if_due() writes it to flash (flash is never touched here: this is
// called from a task whose stack may be in PSRAM). SNTP is started and torn down around the exchange, so nothing
// keeps polling - and waking the CPU - while the radio is off.
bool sync(uint32_t timeout_ms);

// Writes the running clock to flash if clock_source.hpp's persist_due() says
// the last write is old enough. Cheap when it is not due.
void persist_if_due();

}  // namespace net_time
