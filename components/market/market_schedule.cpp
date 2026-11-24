#include "market_schedule.hpp"

#include "market.hpp"

namespace market {
namespace {

// Days since 1970-01-01 for a proleptic Gregorian date - Howard Hinnant's
// well-known closed-form algorithm, the exact inverse direction of
// market_parse.cpp's civil_from_unix (epoch -> date instead of date ->
// epoch). Local to this file: it is a different calculation for a
// different purpose, not worth sharing across a component boundary for a
// few lines.
long long days_from_civil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const long long era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<long long>(doe) - 719468;
}

// 0 = Sunday .. 6 = Saturday. 1970-01-01 (day 0) was a Thursday (4).
int weekday(const app_core::RtcDateTime& date) {
  const long long days =
      days_from_civil(date.year, date.month, date.day);
  return static_cast<int>(((days + 4) % 7 + 7) % 7);
}

constexpr int kSessionOpenMinute = 9 * 60;          // 09:00
constexpr int kSessionCloseMinute = 13 * 60 + 30;  // 13:30

// Floor on any result. A refresh seconds from now buys nothing the next one
// would not, and two association-plus-TLS cycles a minute apart are a battery
// drain and a way to get rate-limited.
constexpr int kMinSleepSeconds = 60;

int clamp_schedule(long long seconds) {
  if (seconds < kMinSleepSeconds) return kMinSleepSeconds;
  if (seconds > kMaxQuietSeconds) return kMaxQuietSeconds;
  return static_cast<int>(seconds);
}

}  // namespace

bool taiwan_market_hours(const app_core::RtcDateTime& local_time) {
  const int day = weekday(local_time);
  if (day == 0 || day == 6) return false;  // Sunday, Saturday.
  const int minute_of_day = local_time.hour * 60 + local_time.minute;
  return minute_of_day >= kSessionOpenMinute &&
         minute_of_day <= kSessionCloseMinute;
}

int taiwan_next_refresh_seconds(const app_core::RtcDateTime& local_time,
                                bool primary_active) {
  const int day = weekday(local_time);
  const int minute_of_day = local_time.hour * 60 + local_time.minute;
  const long long second_of_day = minute_of_day * 60LL + local_time.second;
  auto until_minute = [&](int minute) -> long long {
    return minute * 60LL - second_of_day;
  };
  const bool trading_day = day != 0 && day != 6;

  if (trading_day) {
    if (minute_of_day < kSessionOpenMinute) {
      return clamp_schedule(until_minute(kSessionOpenMinute) +
                            kOpenWarmupSeconds);
    }
    if (taiwan_market_hours(local_time)) {
      if (!primary_active) return clamp_schedule(until_minute(kTwseSettledMinute));
      const long long to_close_settle =
          until_minute(kSessionCloseMinute) + kCloseSettleSeconds;
      const long long fast = kTaiwanFastRefreshIntervalSeconds;
      return clamp_schedule(fast < to_close_settle ? fast : to_close_settle);
    }
    // After the close.
    const long long to_close_settle =
        until_minute(kSessionCloseMinute) + kCloseSettleSeconds;
    if (to_close_settle >= kMinSleepSeconds) {
      return clamp_schedule(to_close_settle);
    }
    if (!primary_active && minute_of_day < kTwseSettledMinute) {
      return clamp_schedule(until_minute(kTwseSettledMinute));
    }
  }
  // The next trading day's open: tomorrow, or Monday from Friday night and
  // the weekend.
  int days_ahead = 1;
  while (days_ahead < 7) {
    const int next = (day + days_ahead) % 7;
    if (next != 0 && next != 6) break;
    ++days_ahead;
  }
  const long long seconds = days_ahead * 86400LL - second_of_day +
                            kSessionOpenMinute * 60LL + kOpenWarmupSeconds;
  return clamp_schedule(seconds);
}

int us_next_refresh_seconds(long long now_epoch, long long session_start) {
  // No clock, or a response that did not date its session.
  if (now_epoch <= 0 || session_start <= 0) return kRefreshIntervalSeconds;
  const long long warm = session_start + kOpenWarmupSeconds;
  const long long end = session_start + kUsSessionSeconds;
  if (now_epoch < warm) return clamp_schedule(warm - now_epoch);
  if (now_epoch < end) {
    const long long to_close_settle = end + kCloseSettleSeconds - now_epoch;
    return clamp_schedule(kRefreshIntervalSeconds < to_close_settle
                              ? kRefreshIntervalSeconds
                              : to_close_settle);
  }
  if (now_epoch < end + kCloseSettleSeconds) {
    return clamp_schedule(end + kCloseSettleSeconds - now_epoch);
  }
  // Closed: the next weekday open in Taipei's calendar, a whole number of days
  // after the reported start.
  for (long long day = 1; day <= 14; ++day) {
    const long long candidate = session_start + day * 86400 + kOpenWarmupSeconds;
    if (candidate <= now_epoch) continue;
    const long long taipei_days = (candidate + 8 * 3600) / 86400;
    const int taipei_weekday = static_cast<int>((taipei_days + 4) % 7);
    if (taipei_weekday == 0 || taipei_weekday == 6) continue;
    return clamp_schedule(candidate - now_epoch);
  }
  return kMaxQuietSeconds;
}

}  // namespace market
