#include "clock_source.hpp"

#include <cstdio>
#include <cstring>

namespace net_time {
namespace {

// Days since 1970-01-01, Howard Hinnant's civil_from_days inverse.
long long days_from_civil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const long long era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<long long>(doe) - 719468;
}

}  // namespace

const char* label(ClockSource source) {
  switch (source) {
    case ClockSource::Network: return "SNTP";
    case ClockSource::Rtc: return "PCF85063";
    case ClockSource::LastKnown: return "LAST KNOWN";
    case ClockSource::Build: return "BUILD";
  }
  return "BUILD";
}

std::time_t epoch_from_local(const app_core::RtcDateTime& local) {
  const long long days = days_from_civil(local.year, local.month, local.day);
  const long long seconds = days * 86400 + local.hour * 3600 +
                            local.minute * 60 + local.second;
  return static_cast<std::time_t>(seconds - kLocalUtcOffsetSeconds);
}

bool parse_build_stamp(const char* date, const char* time,
                       app_core::RtcDateTime& out) {
  if (date == nullptr || time == nullptr) return false;
  char month[4]{};
  unsigned day = 0, year = 0, hour = 0, minute = 0, second = 0;
  if (std::sscanf(date, "%3s %u %u", month, &day, &year) != 3) return false;
  if (std::sscanf(time, "%u:%u:%u", &hour, &minute, &second) != 3) return false;
  static constexpr const char* names[] = {"Jan", "Feb", "Mar", "Apr",
                                          "May", "Jun", "Jul", "Aug",
                                          "Sep", "Oct", "Nov", "Dec"};
  unsigned month_number = 0;
  for (unsigned index = 0; index < 12; ++index) {
    if (std::strncmp(month, names[index], 3) == 0) {
      month_number = index + 1;
      break;
    }
  }
  if (month_number == 0 || day < 1 || day > 31 || hour > 23 || minute > 59 ||
      second > 59 || year < 2000 || year > 2099) {
    return false;
  }
  out.year = static_cast<uint16_t>(year);
  out.month = static_cast<uint8_t>(month_number);
  out.day = static_cast<uint8_t>(day);
  out.hour = static_cast<uint8_t>(hour);
  out.minute = static_cast<uint8_t>(minute);
  out.second = static_cast<uint8_t>(second);
  return true;
}

BootClock choose_boot_clock(const BootCandidates& c) {
  const bool rtc_ok = c.rtc_valid && c.rtc >= c.build;
  const bool last_ok = c.last_valid && c.last_known >= c.build;
  if (rtc_ok && !(last_ok && c.rtc < c.last_known)) {
    return {c.rtc, ClockSource::Rtc};
  }
  if (last_ok) return {c.last_known, ClockSource::LastKnown};
  return {c.build, ClockSource::Build};
}

bool persist_due(std::time_t now, std::time_t last_persisted) {
  if (last_persisted == 0) return true;
  // A clock that stepped backwards (a sync correcting a stale guess) must not
  // sit out an interval measured against a time that no longer exists.
  if (now < last_persisted) return true;
  return now - last_persisted >= kPersistIntervalSeconds;
}

int next_sync_seconds(ClockSource source, bool last_attempt_ok) {
  if (!last_attempt_ok || !trusted(source)) return kUntrustedSyncRetrySeconds;
  return kTrustedSyncIntervalSeconds;
}

}  // namespace net_time
