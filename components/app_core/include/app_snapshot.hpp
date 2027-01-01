#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "history.hpp"

namespace app_core {

// Setup is not scheduled by PageRegistry/the carousel; it is shown only via
// the ui::publish_snapshot() seam while snapshot.setup.active is true.
// Setup and Ota are addressable pages that never enter the carousel: each is
// shown because its own state says so, not because rotation reached it.
// AssistantCard is the one entry here with several pages behind it: the
// remote cards share this id and are told apart by PageKey::slot.
enum class PageId { Home, TaiwanMarket, UsMarket, Weather, Indoor, Setup, Settings, Ota, NowPlaying, AssistantCard };
enum class DemoScenario { MorningAlert, TaiwanSession, NightSession };

struct ClockData {
  std::string hero;
  std::string date;
  std::string source;
};

// Register order is PCF85063 seconds, minutes, hours, day, weekday, month,
// year. This is deliberately a value-only type so host tests can validate the
// read path without pulling in an I2C driver.
struct RtcDateTime {
  uint16_t year = 0;
  uint8_t month = 0;
  uint8_t day = 0;
  uint8_t hour = 0;
  uint8_t minute = 0;
  uint8_t second = 0;
};

uint8_t days_in_month(uint16_t year, uint8_t month);
RtcDateTime advance_rtc_datetime(RtcDateTime start, uint64_t elapsed_seconds);
// Inverse of decode_pcf85063: seven registers starting at VL_SECONDS, ready to
// write straight to the chip.
//
// Writing the seconds register clears the oscillator-stop flag in bit 7, which
// is the whole point. A PCF85063 sets that bit when it has lost its
// timekeeping and never clears it on its own, so a chip that has never been
// written reads as invalid forever - which is what made this board fall back
// to its build timestamp on every boot despite having a working RTC on the
// bus.
//
// Returns false rather than writing nonsense if the date is out of range.
bool encode_pcf85063(const RtcDateTime& clock, uint8_t* registers,
                     std::size_t length);

bool decode_pcf85063(const uint8_t* registers, std::size_t length,
                     RtcDateTime& decoded);

// Providers set valid only once real data has landed. A false flag means the
// page still renders and keeps its slot in the carousel, but shows a NO DATA
// placeholder instead of numbers - never a fabricated value.
// Shared by MarketData::intraday_samples and market_parse.hpp's own
// IndexQuote::samples - one target resolution for both, not two constants
// that could drift apart. ~4 px/point against this project's actual market
// chart width (roughly 260 px) - see modules/market's own notes on the
// tradeoff. Large enough that Taiwan's full 09:00-13:30 session at 5-minute
// bars (54 of them) fits with no reduction at all; the US session at the
// same granularity (78 bars over 6.5 hours) still needs a mild one.
inline constexpr std::size_t kIntradaySampleCount = 64;

struct MarketData {
  bool valid = false;
  std::string display_name;
  std::string primary_label;
  int primary_value = 0;
  double primary_change_percent = 0.0;
  std::string secondary_label;
  int secondary_value = 0;
  double secondary_change_percent = 0.0;
  // A daily-close-only source has no intraday series. Repeating the close
  // across the array would draw a flat line, which reads as "the market did
  // not move" rather than "there is no intraday data" - real numbers, invented
  // shape. False means the UI must not draw a chart at all.
  bool has_intraday = false;
  std::array<int, kIntradaySampleCount> intraday_samples{};
  // How many of the leading intraday_samples slots hold a real, distinct
  // point - same reason IndoorData::temperature_history_count exists: early
  // in a session there may be fewer real bars than the array's own target
  // resolution, and the unused trailing slots must not be read as zero-
  // valued data. render_market.cpp reads only the first
  // intraday_sample_count entries (via normalize_chart_samples_n) and
  // market_intraday_range's own count parameter, never the full array
  // width, when has_intraday is true. Meaningless (left at its 0 default)
  // whenever has_intraday is false.
  uint8_t intraday_sample_count = 0;
  // The session these figures are from, as the source reported it. Zero means
  // the source did not say.
  //
  // A closed market is the normal weekend state, and a page showing Thursday's
  // close with no date invites reading it as today's. Both providers supply
  // this - TWSE as a ROC-calendar date field, Yahoo as regularMarketTime - so
  // it is reported rather than inferred from the device clock, which would be
  // a guess about a market on the other side of the world.
  uint16_t as_of_year = 0;
  uint8_t as_of_month = 0;
  uint8_t as_of_day = 0;
  // Fraction (0.0-1.0) of the session intraday_samples actually covers, for
  // scaling the chart's x-axis (render_market.cpp) so a session still in
  // progress does not stretch its real samples across the same width a
  // completed session would - every pixel of a full-width chart otherwise
  // implies a finished trading day, which mirrors why has_intraday exists:
  // a plausible-looking shape must not claim data that is not there.
  //
  // Computed by market_parse.cpp's parse_yahoo_quote() directly from the
  // response's own meta.currentTradingPeriod.regular.start/end and the
  // last timestamp in the response's own series - both epoch seconds, no
  // device clock, no timezone, no DST arithmetic, and (verified live
  // against the real endpoint before this was built) present in an
  // ordinary chart response. This is why Taiwan and US both get a genuine
  // value from the same mechanism, unlike an earlier version of this field
  // that derived Taiwan's alone from market_schedule.hpp's hardcoded
  // 09:00-13:30 constants and the board's own RTC - superseded, not kept
  // alongside this.
  //
  // Default 1.0 ("complete") on purpose: a source with no notion of this
  // (the TWSE fallback, which only ever carries a completed close) must
  // render exactly as it always has, at full width.
  float session_elapsed_fraction = 1.0f;
};

struct WeatherCurrent {
  std::string location;
  std::string condition;
  double temperature_c = 0.0;
  uint8_t rain_probability_percent = 0;
};

struct WeatherDay {
  std::string day;
  std::string condition;
  double high_c = 0.0;
  double low_c = 0.0;
  uint8_t rain_probability_percent = 0;
};

struct WeatherData {
  bool valid = false;
  // True when the last successful fetch is old enough that the reading should
  // be shown as stale rather than current.
  bool stale = false;
  WeatherCurrent current;
  std::array<WeatherDay, 7> seven_day{};
  bool alert = false;
};

struct IndoorData {
  bool valid = false;
  double temperature_c = 0.0;
  uint8_t humidity_percent = 0;
  // Deterministic mock history for this snapshot-only slice.
  std::array<double, 8> temperature_history_c{};
  // How many of the history slots hold a real reading, oldest first. Zero
  // until the first interval elapses. Without it the array's leading zeros are
  // indistinguishable from measurements of 0 C, and the chart drew a line
  // through them - a shape made of numbers nobody recorded.
  uint8_t temperature_history_count = 0;
};

struct Availability {
  bool taiwan_market = true;
  bool us_market = true;
  bool weather = true;
  bool indoor = true;
};

// Published by the provisioning task and consumed on the LVGL thread. Strings
// are pre-rendered so the UI never reaches into wifi_config or esp_wifi.
struct SetupData {
  bool active = false;
  bool connected = false;
  std::string ap_ssid;
  // Regenerated on every entry into setup mode and never persisted, so the
  // screen is the only place it exists. This is not a Wi-Fi credential - the
  // setup AP is open - it gates the setup web portal itself.
  std::string portal_password;
  std::string portal_url;
  std::string qr_payload;
  std::string status;
  // True only for a genuine failure status (wrong password, network not
  // found, generic connect failure) so the UI can render it more
  // prominently than neutral progress without sniffing the status string.
  bool error = false;
};

// Sampled from the GPIO4 / ADC1 channel 3 divider. valid stays false until a
// plausible reading lands so the tray degrades to a blank cell instead of 0%.
//
// overvoltage_warning is detection only, never prevention: this board's
// battery connection is a read-only sense divider with no charger-enable
// GPIO exposed to the app (see the pin table in
// .agents/skills/esp32-s3-rlcd-dev/references/official-development.md), so
// firmware cannot stop or limit charging. Overcharge protection is the
// charge IC's and the cell's own protection board's job; this field just
// lets the UI flag a reading that looks wrong.
struct BatteryData {
  bool valid = false;
  // Smoothed (see smoothed_battery_millivolts() below), not the raw sample -
  // consecutive raw readings moved 4078/4050/4069 mV on real hardware, which
  // alone moved the displayed percent. overvoltage_warning below is computed
  // from the raw reading instead, on purpose: a real overvoltage condition
  // must not wait out a smoothing window before it is flagged.
  int millivolts = 0;
  uint8_t percent = 0;
  bool overvoltage_warning = false;
  // True when recent voltage readings suggest external power is present -
  // see battery_is_charging() below, which is the one rule: a charger is
  // present only on positive evidence (a cable step, a rising voltage), never
  // because the voltage is merely high. The one owner of the answer, with no
  // second opinion from the history trend.
  bool charging = false;
  // No RuntimeEstimate here on purpose - see AppSnapshot::battery_runtime
  // below for where it lives and why. This struct is republished wholesale
  // every ~30 s by the battery sampler; a field belonging to a different
  // task on a different cadence must not be able to ride along with that
  // assignment and get silently overwritten with a default-constructed one.
  // charging above is fine here specifically because it is produced by that
  // same sampler, on the same cadence - not a different task's field riding
  // along.
};

// Applies the board's 3x sense divider and a calibration_permille trim
// (raw * 3 * calibration_permille / 1000) to a raw ADC-reported millivolts
// value, returning the estimated cell millivolts. Exposed with an explicit
// permille argument so host tests can exercise both scaling directions;
// battery_millivolts() below is the production entry point that always uses
// the Kconfig-configured value.
int battery_millivolts_scaled(int adc_millivolts, int calibration_permille);

// Applies CONFIG_BATTERY_CALIBRATION_PERMILLE (default 1000, i.e. no trim).
int battery_millivolts(int adc_millivolts);

// Below this, there is no battery installed or the divider path is open;
// callers should leave BatteryData::valid false rather than report a
// misleadingly plausible-looking 0%.
inline constexpr int kBatteryValidThresholdMillivolts = 2500;
bool battery_reading_valid(int millivolts);

// Maps a single-cell Li-ion millivolts reading to 0..100% using a piecewise
// discharge-curve table (a naive linear 3000-4200 mV map is badly wrong
// mid-curve). Clamped to 0..100 at both ends.
uint8_t battery_percent(int millivolts);

// The charger's own contribution to the terminal voltage, measured rather
// than assumed.
//
// While a charger is attached, what the divider sees is the cell's
// open-circuit voltage plus the charge current across the cell's internal
// resistance. That is tens of millivolts, and battery_percent()'s curve
// turns tens of millivolts into a double-digit percentage error through the
// 3.79-3.82 V knee, where 3 mV is a whole percent. It is the reason the
// percentage used to be hidden entirely while charging.
//
// It does not have to be hidden, because it does not have to be guessed:
// the cable step app_main.cpp's detector already looks for *is* this
// offset. When the plug lands the voltage steps up by it; when the plug
// leaves it steps back down by it. Either edge measures it on this cell, at
// this state of charge, with no constant to pick.
//
// Clamped, because a step larger than this is not a cable: the biggest real
// one measured on this board was 62 mV (4202 -> 4140 mV, unplugging a full
// cell), and an ADC glitch or a brownout must not be able to subtract half
// the discharge curve from the displayed level.
//
// ponytail: one scalar offset, held in RAM by the caller and re-measured at
// every cable event. It is the offset at the state of charge where the
// cable last moved, not a model of how the charge current tapers away
// through the CV phase - so it over-corrects somewhat near full, where that
// current has already dropped. Persist it (NVS) and make it charge-level
// dependent only if the panel shows that error actually matters.
inline constexpr int kChargeOffsetMaxMillivolts = 120;
constexpr int charge_offset_from_cable_step(int step_millivolts) {
  const int magnitude =
      step_millivolts < 0 ? -step_millivolts : step_millivolts;
  return magnitude > kChargeOffsetMaxMillivolts ? kChargeOffsetMaxMillivolts
                                                : magnitude;
}

// The cell's own voltage with the charger's contribution taken back out -
// what battery_percent() should be given while a charger is attached, so
// the percentage on the panel is the cell's state of charge rather than the
// charger's output voltage.
//
// A no-op when not charging, and a no-op when `charge_offset_mv` is still 0
// because no cable event has been seen this boot. That second case is the
// honest answer for a board that booted already sitting on a charger:
// nothing was measured, so nothing is subtracted, and the percentage reads
// a few points high rather than being corrected by a number nobody took.
constexpr int battery_open_circuit_millivolts(int millivolts,
                                              int charge_offset_mv,
                                              bool charging) {
  if (!charging) return millivolts;
  const int corrected = millivolts - charge_offset_mv;
  return corrected < 0 ? 0 : corrected;
}

// Plain moving average over whatever recent calibrated millivolts readings
// the caller kept - not a fuel-gauge model, just enough smoothing that the
// displayed value stops visibly jittering when consecutive ADC samples move
// by tens of millivolts on their own (observed on hardware: 4078, 4050,
// 4069 mV within a couple of minutes - each one a legitimate reading, but
// showing every one of them makes the percentage read as "wrong" even
// though the underlying voltage barely moved). `recent_millivolts` may be in
// any order - only the values are used - and `count` must be > 0.
int smoothed_battery_millivolts(const int* recent_millivolts, int count);

// Whether the cell is being charged, decided from evidence that something is
// pushing current in and from nothing else.
//
// There is no hardware signal to read. The charger (ETA6098) drives its STAT
// pin into the CHG LED and nowhere else, and VBUS is not sensed: confirmed again
// against the Waveshare schematic (ESP32-S3-RLCD-4.2-schematic.pdf), where the
// only analogue input from the power path is BAT_ADC on GPIO4. So this is
// inferred from the one thing the ADC can see, and the rule is built around what
// that inference can honestly claim.
//
// Two kinds of evidence say "charging", and only two:
//
//  - A cable step: the terminal voltage jumps by tens of millivolts in one
//    sample when a charger is attached or removed (62 mV measured on unplug),
//    the only evidence that answers within a sample. While it is fresh it is
//    believed in either direction.
//  - A rising slope: nothing but a charger makes a cell gain voltage, and a cell
//    charging below its CV setpoint gains it fast (100 mV/hour and up).
//
// Everything else is *not charging*, and in particular "the voltage is high
// and has not fallen" is not evidence. That was the previous rule
// (level >= 4150 mV and not falling), and it was calibrated against a board that
// drained at 40 mV/hour. Standby now drains a few mV/hour, so a full cell on
// battery at 4.15-4.19 V never fell by the 20 mV/hour the rule needed, and the
// panel showed a charging icon, a 120 mV charger offset taken off its percentage,
// and a "Charging" runtime for as long as the cell stayed above 4.15 V: observed
// on the board for hours, on battery, with the slope reading -13 to +9 mV/hour.
//
// The cost of the new rule is stated, not hidden: a charger holding a full cell
// at its CV setpoint is flat, so it reads "not charging". That is physically
// right - at the end of the charge the current has tapered to nothing and the
// charger's own LED is off - and the one stretch it under-reports is the CV
// taper, when the cell is nearly but not fully full and the percentage is read
// without the charger offset. A false "not charging" costs that; the old false
// "charging" cost the whole of every standby.
struct ChargingEvidence {
  // A cable step seen within the hold window: +1 plugged in, -1 unplugged,
  // 0 none (or expired).
  int fresh_cable_step = 0;
  // The fitted slope over the window, if it spans enough to be fitted at all.
  bool slope_known = false;
  float slope_mv_per_hour = 0.0f;
};
inline constexpr float kChargingRiseMillivoltsPerHour = 60.0f;
bool battery_is_charging(const ChargingEvidence& evidence);

// The slope window: 133 samples five seconds apart. 133, not 132: the span of a
// window is (count - 1) intervals, and 132 samples cover 655 s, five short of
// the minimum, which once refused every full window and left the feature absent
// while all of its code was present. The sampler asserts the relationship (see
// kBatterySlopePeriodMs in app_main.cpp).
//
// The refusal threshold is a minimum *span*, not a count: the standard error of a
// least-squares slope goes as sigma * sqrt(dt) / span^1.5, so 40 samples 30 s
// apart and 132 samples 5 s apart carry the same information (about 16 mV/hour
// of noise on +/-10 mV readings). Eleven minutes is the shortest span that
// clears the 60 mV/hour bar by nearly four sigma. Below it the answer is
// "unknown", which is not the same as "flat".
inline constexpr int kChargingSlopeWindow = 133;          // sampler's buffer
inline constexpr int kChargingSlopeMinSpanSeconds = 660;  // 11 minutes

// The least-squares fit, in millivolts per hour. `ordered_millivolts` must be
// oldest-first with even spacing. Returns false, leaving `out` untouched, when
// the window spans less than kChargingSlopeMinSpanSeconds.
bool battery_voltage_slope(const int* ordered_millivolts, int count,
                           int seconds_per_sample, float* out);

// Overvoltage thresholds for a single-cell Li-ion pack, above a normal
// 4200 mV CC/CV termination plus typical charger/ADC tolerance. These are
// meaningless before CONFIG_BATTERY_CALIBRATION_PERMILLE has been tuned per
// the calibration note on battery_millivolts() above: at the untuned
// default of 1000, the reported millivolts can be several percent off the
// true cell voltage, so calibration is a prerequisite for this warning to
// mean anything, not an optional refinement.
inline constexpr int kBatteryOvervoltageWarningMillivolts = 4250;
inline constexpr int kBatteryOvervoltageDangerMillivolts = 4300;

// True at or above kBatteryOvervoltageWarningMillivolts (and therefore also
// true in the danger range below). False for a genuinely full 4200 mV cell.
bool battery_overvoltage_warning(int millivolts);
// True at or above kBatteryOvervoltageDangerMillivolts.
bool battery_overvoltage_danger(int millivolts);

// What the firmware is doing to itself, put on the panel because every one of
// these states is one the user must not act on blindly: Receiving and Writing
// are the windows where cutting power leaves a half-written slot, and
// RolledBack is the only evidence a boot ever failed once the board is back up
// and looking normal.
//
// The compiled Montserrat font is ASCII-only, so ota_phase_label() below
// returns English. Rendering these in Chinese needs a font subset built for
// it, which is a separate change from making the states visible at all.
enum class OtaPhase : uint8_t {
  Idle,
  // A push arrived over the network and is waiting for someone at the board to
  // accept it. Nothing has been written and nothing has been erased; the
  // request is held open until an answer or a timeout.
  AwaitingConfirm,
  // Bytes arriving from a feeder (browser upload or URL pull) and going
  // straight into the inactive slot; percent is meaningful only here.
  Receiving,
  // Image received and being finalised - hash checked, boot partition set.
  Writing,
  // First boot of a freshly written image. It has not been marked valid yet,
  // so a reset in this window rolls the board back to the previous slot.
  Verifying,
  // The previous image failed its verification window and the bootloader came
  // back to this one. Sticky for the session: this is the only trace the user
  // would otherwise ever see of a failed update.
  RolledBack,
  Failed,
};

// Never fabricates progress: percent stays 0 unless a feeder actually knows
// the total size, and the UI shows the phase alone when it does not.
struct OtaData {
  OtaPhase phase = OtaPhase::Idle;
  uint8_t percent = 0;
  bool percent_known = false;
  // Short ASCII reason, only ever set alongside Failed or RolledBack.
  std::string detail;
  // Version of the image being offered or written, read out of the image's own
  // descriptor rather than declared by whoever sent it. Empty when unknown.
  //
  // It has to come from the image: this string appears on the screen where
  // someone decides whether to install, and a version supplied by the pusher
  // is a version an attacker on the LAN chooses. The 112-byte prefix carries
  // it, so it costs nothing to take the authoritative one.
  std::string version;

  // Seconds left to answer while phase == AwaitingConfirm, re-published by
  // the confirm wait once a second together with the prompt itself. Zero in
  // every other phase. The prompt shows it as a countdown and the UI treats
  // its change as a reason to re-render, so the prompt re-flushes every
  // second instead of relying on one publish surviving an hour of ticks.
  uint32_t confirm_remaining_s = 0;

  // Which request the prompt is for, nonzero while phase == AwaitingConfirm.
  // The UI hands it back with the answer, so a press can only ever answer the
  // prompt it was made on.
  uint32_t confirm_request = 0;

  // Deliberately no `notes` field here. This struct is what a LAN push's
  // confirm prompt renders (ota_confirm.cpp's request_confirm(), driven from
  // components/wifi_provision/portal.cpp, via main/app_main.cpp's
  // show_update_prompt()) - the one path where the text on offer is chosen
  // by whoever is pushing, not by GitHub. A GitHub release's body earns a
  // different amount of trust (see components/ota/include/ota_notes.hpp) and
  // is shown from a different place entirely: the settings row that reports
  // an update check (main/app_main.cpp's update_check_task(), through
  // the OTA check snapshot), which never touches OtaData at all. Adding a
  // notes field here would make it one call site's mistake away from
  // showing a pusher's free text on the one screen where that text has
  // never been trustworthy.
};

// True while the update state must own the screen outright. Deliberately
// excludes Verifying: that window is a normal boot the user should not be
// locked out of, and it ends on its own.
constexpr bool ota_owns_screen(const OtaData& ota) {
  return ota.phase == OtaPhase::Receiving || ota.phase == OtaPhase::Writing;
}

// The confirm prompt owns the screen too, but unlike a write in progress it
// wants the buttons - they are the answer. Kept separate so the input layer
// can tell "ignore everything" from "these two keys mean yes and no".
constexpr bool ota_awaits_confirm(const OtaData& ota) {
  return ota.phase == OtaPhase::AwaitingConfirm;
}

// Whether the UI should (re-)render the OTA page this tick. Entry and any
// snapshot change render at once. While the confirm prompt is up it also
// re-renders at least once a second even when no new snapshot arrives: the
// prompt was published exactly once in the field and never seen, because
// nothing re-asserted it after that single publish. The unsigned-tick
// subtraction is wrap-safe at any tick rate.
constexpr bool ota_prompt_needs_render(bool showing_ota, bool ota_changed,
                                       const OtaData& ota,
                                       uint32_t last_render_ms,
                                       uint32_t now_ms) {
  if (!showing_ota || ota_changed) {
    return true;
  }
  return ota_awaits_confirm(ota) && (now_ms - last_render_ms) >= 1000u;
}

// Whether two OTA snapshots differ on anything the panel renders - phase,
// progress, failure detail, the offered version, or the confirm countdown.
// The countdown is load-bearing: it is the only field that changes while
// the prompt merely waits, and a re-publish that drops it by one second
// must re-render or the panel keeps showing a stale number.
constexpr bool ota_snapshot_changed(const OtaData& a, const OtaData& b) {
  return a.phase != b.phase || a.percent != b.percent ||
         a.percent_known != b.percent_known || a.detail != b.detail ||
         a.version != b.version ||
         a.confirm_remaining_s != b.confirm_remaining_s ||
         a.confirm_request != b.confirm_request;
}

// ASCII only - see the OtaPhase comment above.
const char* ota_phase_label(OtaPhase phase);

// The tray's transient indicators are not a snapshot field: see
// tray_registry.hpp. A module registers its own icon and toggles it
// directly through that registry, rather than through this struct and the
// wifi_provision publish/consume pipeline every other field here goes
// through - there is no per-module state to carry here, and no enum to
// extend when a second module (audio today, AirPlay someday) needs a tray
// icon. This is deliberate: an earlier version of this file had exactly
// such an enum (app_core::TrayActivity) naming "Speaker", and it was
// removed because naming a specific module's concept in core is precisely
// the coupling the module contract exists to prevent.

struct AppSnapshot {
  OtaData ota;
  ClockData clock;
  MarketData taiwan_market;
  MarketData us_market;
  WeatherData weather;
  WeatherData new_york_weather;
  IndoorData indoor;
  Availability availability;
  SetupData setup;
  BatteryData battery;
  // Deliberately its own top-level field, not a member of BatteryData above:
  // the battery sampler (every ~30 s) and the history/runtime estimator
  // (every ~5 min) are two different tasks, on two different cadences,
  // each publishing its own struct wholesale through wifi_provision's
  // set_battery()/set_runtime_estimate(). When this lived inside
  // BatteryData, set_battery()'s `snapshot_.battery = battery;` - a whole-
  // struct assignment from a freshly-built, always-default-constructed-
  // runtime BatteryData - silently overwrote whatever the estimator had
  // just published, roughly nine ticks out of every ten. A comment on the
  // setter explaining not to do that was already in place and did not
  // prevent it; disjoint fields do, because there is no longer a shared
  // struct for either writer's wholesale assignment to reach across into.
  RuntimeEstimate battery_runtime;
  DemoScenario scenario = DemoScenario::TaiwanSession;
};

AppSnapshot make_mock_snapshot(DemoScenario scenario);

}  // namespace app_core
