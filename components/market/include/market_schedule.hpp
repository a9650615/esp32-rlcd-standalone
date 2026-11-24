#pragma once

#include "app_snapshot.hpp"

// Pure "when to refresh Taiwan" policy - no I/O, no ESP-IDF, host-testable
// like market_parse.hpp. Kept separate from it: that file is about what a
// response means, this one is about how often to ask for one.
namespace market {

// True during Taiwan's regular cash session: weekdays, 09:00 through 13:30
// local time inclusive of both the open and the close minute. `local_time`
// is assumed to already be Asia/Taipei wall-clock time - this device's one
// fixed timezone (CST-8, no DST - see net_time_convert.hpp's kTimeZone),
// which is what net_time::now() already returns.
//
// No trading-holiday calendar: see taiwan_refresh_interval_seconds()'s own
// comment for why that gap is accepted rather than solved here.
bool taiwan_market_hours(const app_core::RtcDateTime& local_time);

// Seconds until Taiwan's data is next worth fetching.
//
// This is a *schedule*, not a sleep: the radio is off between refreshes, so
// every refresh the policy asks for costs an association, and the question is
// when the number on the panel will next have changed. Outside the session it
// does not change at all, so the answer is "at the next time it can":
//
//  - In the session (weekdays 09:00-13:30), kTaiwanFastRefreshIntervalSeconds
//    while the primary (Yahoo ^TWII) source is serving. The fallback (TWSE
//    MI_INDEX) cannot change until after the close, so while it is the source
//    the next useful look is kTwseSettledMinute.
//  - Before the open on a weekday: the open plus kOpenWarmupSeconds, so a fetch
//    at 08:55 does not leave yesterday's close on the panel until 09:25.
//  - Just after the close: once, at the close plus kCloseSettleSeconds, so the
//    panel ends the day on the real close and not on whatever the last
//    five-minute poll caught.
//  - Evenings, weekends: the next weekday's open plus the warm-up. A holiday
//    reads as a trading day and costs a handful of requests re-confirming an
//    unchanged close - never a wrong number - the same accepted gap the flat
//    interval always had.
//
// Never longer than kMaxQuietSeconds, so that one wrong assumption (a clock
// that was off, a calendar this file does not have) heals in half a day rather
// than lasting a weekend.
int taiwan_next_refresh_seconds(const app_core::RtcDateTime& local_time,
                                bool primary_active);

inline constexpr int kCloseSettleSeconds = 5 * 60;
// 14:30: MI_INDEX is published after the close; this is comfortably past it.
inline constexpr int kTwseSettledMinute = 14 * 60 + 30;
inline constexpr int kMaxQuietSeconds = 12 * 60 * 60;

// How long after an open the first in-session refresh should land. Both
// markets wait it out: the Taiwan path shortens a pre-open sleep by the
// wall clock and the US path by epoch arithmetic, but the reason for not
// landing on the open itself is the same feed behaviour in both.
//
// Not zero, for a reason visible in a real response taken 12 minutes into
// a session: the intraday series is the session's completed 5-minute bars
// plus one partial bar at the current time. At the open itself that is a
// single point, fewer than market_parse.hpp's kMinIntradayPoints, so the
// page would draw no chart and print "CLOSE <today>" over "NO INTRADAY
// DATA" - a market that just opened, rendered as a closed one, which is
// the exact failure this whole path exists to stop. Five minutes in there
// are at least two points, which is a line.
inline constexpr int kOpenWarmupSeconds = 5 * 60;

// Seconds until the US data is next worth fetching.
//
// `now_epoch` is the device's current time in epoch seconds (0 when it has no
// trustworthy clock - the caller must not guess one), and `session_start` is
// market.hpp's us_session_start(), the exchange's own regular-session start
// from the last response, on that same scale. Both being epoch seconds is what
// makes this possible with no US timezone and no DST rules: two absolute
// instants compare directly.
//
//  - Before the open: the open plus kOpenWarmupSeconds.
//  - In the session (kUsSessionSeconds long): kRefreshIntervalSeconds, but not
//    stepping past the close.
//  - Just after the close: once, kCloseSettleSeconds after it.
//  - After that: the next session's open plus the warm-up, predicted as the
//    reported start plus whole days, skipping the days that are a Saturday or
//    Sunday in Taipei - where the US session starts in the evening, so Taipei's
//    weekday is the exchange's. A DST change moves the real open by an hour
//    against that prediction; the fetch lands an hour late or early and the
//    response corrects the next prediction.
//  - No clock, or no reported start: kRefreshIntervalSeconds, which is what
//    this page did before any of this existed.
//
// Capped at kMaxQuietSeconds, for the same reason as Taiwan's.
inline constexpr int kUsSessionSeconds = 6 * 3600 + 30 * 60;
int us_next_refresh_seconds(long long now_epoch, long long session_start);

// No taiwan_session_elapsed_fraction() here (an earlier version had one,
// deriving it from these same session bounds and the board's own RTC).
// app_core::MarketData::session_elapsed_fraction is computed instead in
// market_parse.cpp's parse_yahoo_quote(), from Yahoo's own
// meta.currentTradingPeriod.regular.start/end and the response's own last
// timestamp - both epoch seconds, verified present in a real response
// before this was built. That needs no device clock, no timezone, and no
// DST arithmetic, which is why it now covers the US market too (a genuine
// device-clock version of this would need US Eastern time's DST rules,
// which this component still deliberately has no data for) - and it is
// more honest for Taiwan as well, since it reflects what the fetched
// series actually covers rather than what the wall clock says "should"
// have been fetched by now.
//
// This file keeps taiwan_market_hours()/taiwan_refresh_interval_seconds()
// above because they answer a different question the Yahoo metadata
// cannot: how soon to poll *again*, decided before that next response
// exists at all.

}  // namespace market
