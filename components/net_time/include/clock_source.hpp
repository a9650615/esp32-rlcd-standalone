#pragma once

#include <cstdint>
#include <ctime>

#include "app_snapshot.hpp"

// What the clock is currently built from, and the rules for choosing it. Pure:
// no ESP-IDF, host-tested, so the decision that matters here - which of four
// possible times to believe after a boot - is not buried in startup code.
//
// There is exactly one owner of "the current time and where it came from":
// net_time (net_time.hpp). Before this existed the answer lived in three
// places - the build stamp and RTC read in app_main, a second clock the UI
// advanced from that seed, and net_time's SNTP flag - and they disagreed
// precisely when it mattered, after a power cycle.
namespace net_time {

// In increasing order of how far the time can be trusted.
enum class ClockSource : uint8_t {
  // The firmware's own build timestamp. Right only on the day it was flashed;
  // the last resort, and labelled as what it is.
  Build,
  // The last time this board wrote down before it lost power. Wrong by exactly
  // the time it was off, so it must not drive anything that depends on the
  // date being right, but it is a far better guess than the build stamp.
  LastKnown,
  // The PCF85063. Keeps time through a software restart; loses it when the
  // board loses power, because this board fits no backup cell by default.
  Rtc,
  // SNTP, this boot.
  Network,
};

// The strings the snapshot's ClockData::source carries and ui_data.hpp maps.
// Kept in one place so a label cannot be renamed on one side only.
const char* label(ClockSource source);

// Whether decisions that depend on the real date (market hours, session
// bounds) may use this clock. LastKnown and Build are display-only.
inline bool trusted(ClockSource source) {
  return source == ClockSource::Rtc || source == ClockSource::Network;
}

// Local (Taiwan, fixed UTC+8, no DST) wall clock <-> epoch, without touching
// the TZ database so that it is the same on the host and the board. The +8 is
// the one in kTimeZone ("CST-8", net_time_convert.hpp).
inline constexpr int kLocalUtcOffsetSeconds = 8 * 3600;
std::time_t epoch_from_local(const app_core::RtcDateTime& local);

// Parses the pair ESP-IDF's app descriptor carries ("Nov 24 2026",
// "16:13:32"), which is the format __DATE__ and __TIME__ use. False if it
// does not parse.
bool parse_build_stamp(const char* date, const char* time,
                       app_core::RtcDateTime& out);

struct BootClock {
  std::time_t epoch = 0;
  ClockSource source = ClockSource::Build;
};

// What to believe at boot. Every candidate arrives with whether it exists at
// all (valid=false when the chip is absent, lost its oscillator, or holds
// nothing), so that "no value" can never be confused with a value of 0.
//
//  - A candidate earlier than the build stamp is impossible for a real clock
//    (the firmware did not exist yet) and is ignored, not trusted.
//  - The RTC outranks the stored last-known time, unless it reads earlier than
//    it: time does not go backwards, so a chip that is behind what this board
//    itself wrote down has been reset, and the stored time is the better guess.
//  - Failing both, the stored time; failing that, the build stamp.
struct BootCandidates {
  bool rtc_valid = false;
  std::time_t rtc = 0;
  bool last_valid = false;
  std::time_t last_known = 0;
  std::time_t build = 0;
};
BootClock choose_boot_clock(const BootCandidates& candidates);

// How often the running clock is written down for the next power loss. An
// hour bounds how stale a resumed time can be to about an hour plus however
// long the board was off, against one flash write an hour, which the NVS
// wear-levelling absorbs for the life of the device.
inline constexpr std::time_t kPersistIntervalSeconds = 60 * 60;
bool persist_due(std::time_t now, std::time_t last_persisted);

// When to ask the network for the time again. An untrusted clock asks soon and
// keeps asking until it succeeds, because every other schedule depends on it;
// a trusted one needs a correction only to cancel the RTC's drift, a couple of
// seconds a day at worst, so a few times a day is plenty.
inline constexpr int kUntrustedSyncRetrySeconds = 5 * 60;
inline constexpr int kTrustedSyncIntervalSeconds = 8 * 60 * 60;
int next_sync_seconds(ClockSource source, bool last_attempt_ok);

}  // namespace net_time
