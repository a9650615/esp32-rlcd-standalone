#include "app_snapshot.hpp"

#include "test_support.hpp"

HOST_TEST(battery_percent_matches_curve_breakpoints_exactly) {
  EXPECT_EQ(app_core::battery_percent(4200), 100);
  EXPECT_EQ(app_core::battery_percent(4060), 90);
  EXPECT_EQ(app_core::battery_percent(3980), 80);
  EXPECT_EQ(app_core::battery_percent(3920), 70);
  EXPECT_EQ(app_core::battery_percent(3870), 60);
  EXPECT_EQ(app_core::battery_percent(3820), 50);
  EXPECT_EQ(app_core::battery_percent(3790), 40);
  EXPECT_EQ(app_core::battery_percent(3700), 30);
  EXPECT_EQ(app_core::battery_percent(3620), 20);
  EXPECT_EQ(app_core::battery_percent(3500), 10);
  EXPECT_EQ(app_core::battery_percent(3300), 5);
  EXPECT_EQ(app_core::battery_percent(3000), 0);
}

HOST_TEST(battery_percent_interpolates_between_breakpoints) {
  // Midpoint of the 3790-3700 segment (40% to 30%, 90 mV span) is 35%.
  EXPECT_EQ(app_core::battery_percent(3745), 35);
  // Midpoint of the 4200-4060 segment (100% to 90%, 140 mV span) is 95%.
  EXPECT_EQ(app_core::battery_percent(4130), 95);
  // Midpoint of the 3300-3000 segment (5% to 0%, 300 mV span) is ~2-3%.
  const uint8_t mid_low = app_core::battery_percent(3150);
  EXPECT_TRUE(mid_low == 2 || mid_low == 3);
}

HOST_TEST(battery_percent_clamps_outside_the_curve) {
  EXPECT_EQ(app_core::battery_percent(4500), 100);
  EXPECT_EQ(app_core::battery_percent(2900), 0);
  EXPECT_EQ(app_core::battery_percent(0), 0);
}

HOST_TEST(battery_percent_is_monotonic_across_the_full_range) {
  uint8_t previous = app_core::battery_percent(2000);
  for (int mv = 2000; mv <= 4500; mv += 10) {
    const uint8_t current = app_core::battery_percent(mv);
    EXPECT_TRUE(current >= previous);
    previous = current;
  }
}

// The charger offset, which is what lets a percentage be shown during a
// charge at all instead of being withheld for hours.
HOST_TEST(charge_offset_takes_either_cable_edge_and_clamps_a_glitch) {
  // The measured step on this board, both ways round: 4202 -> 4140 mV
  // unplugging a full cell. Sign carries which edge it was; the offset is
  // the same 62 mV either way.
  EXPECT_EQ(app_core::charge_offset_from_cable_step(62), 62);
  EXPECT_EQ(app_core::charge_offset_from_cable_step(-62), 62);
  // Not a cable: an ADC glitch or a brownout must not be able to subtract
  // an arbitrary amount from the displayed level.
  EXPECT_EQ(app_core::charge_offset_from_cable_step(900),
            app_core::kChargeOffsetMaxMillivolts);
  EXPECT_EQ(app_core::charge_offset_from_cable_step(-900),
            app_core::kChargeOffsetMaxMillivolts);
  EXPECT_EQ(app_core::charge_offset_from_cable_step(0), 0);
}

HOST_TEST(open_circuit_voltage_is_corrected_only_while_charging) {
  // Not charging: the reading is the cell's own voltage already, and
  // subtracting anything from it would invent a discharge nobody measured.
  EXPECT_EQ(app_core::battery_open_circuit_millivolts(3850, 62, false), 3850);
  // Charging: the charger's contribution comes back out.
  EXPECT_EQ(app_core::battery_open_circuit_millivolts(3850, 62, true), 3788);
  // Booted already sitting on a charger, so no cable event was ever seen:
  // nothing measured, nothing subtracted. The percentage reads a few points
  // high, which is the honest outcome, not a guessed constant.
  EXPECT_EQ(app_core::battery_open_circuit_millivolts(3850, 0, true), 3850);
  // Never negative, whatever the offset and reading are.
  EXPECT_EQ(app_core::battery_open_circuit_millivolts(40, 120, true), 0);
}

// The point of the whole correction, stated in the units the panel shows:
// through the knee of the discharge curve, a charger's offset is worth
// double-digit percentage points, which is why the uncorrected number was
// judged not worth showing at all.
HOST_TEST(the_charge_offset_is_worth_double_digit_percentage_points) {
  const int measured_mv = 3850;   // on the charger
  const int offset_mv = 62;       // this board's measured cable step
  const uint8_t uncorrected = app_core::battery_percent(measured_mv);
  const uint8_t corrected = app_core::battery_percent(
      app_core::battery_open_circuit_millivolts(measured_mv, offset_mv, true));
  EXPECT_TRUE(corrected < uncorrected);
  EXPECT_TRUE(uncorrected - corrected >= 10);
}

HOST_TEST(battery_reading_valid_gates_implausible_readings) {
  EXPECT_TRUE(!app_core::battery_reading_valid(0));
  EXPECT_TRUE(!app_core::battery_reading_valid(2499));
  EXPECT_TRUE(app_core::battery_reading_valid(2500));
  EXPECT_TRUE(app_core::battery_reading_valid(3700));
}

HOST_TEST(battery_millivolts_applies_the_three_x_divider) {
  // No calibration trim: 1000 permille is a straight 3x.
  EXPECT_EQ(app_core::battery_millivolts_scaled(1000, 1000), 3000);
  EXPECT_EQ(app_core::battery_millivolts(1000), 3000);
}

HOST_TEST(battery_millivolts_scales_with_calibration_permille_both_ways) {
  // Divider reads low versus a multimeter: trim upward past nominal.
  EXPECT_EQ(app_core::battery_millivolts_scaled(1000, 1100), 3300);
  // Divider reads high versus a multimeter: trim downward past nominal.
  EXPECT_EQ(app_core::battery_millivolts_scaled(1000, 900), 2700);
}

HOST_TEST(battery_overvoltage_warning_is_false_below_and_true_at_and_above_threshold) {
  EXPECT_TRUE(!app_core::battery_overvoltage_warning(4249));
  EXPECT_TRUE(app_core::battery_overvoltage_warning(4250));
  EXPECT_TRUE(app_core::battery_overvoltage_warning(4300));
  EXPECT_TRUE(app_core::battery_overvoltage_warning(5000));
}

HOST_TEST(battery_overvoltage_danger_is_false_below_and_true_at_and_above_threshold) {
  EXPECT_TRUE(!app_core::battery_overvoltage_danger(4299));
  EXPECT_TRUE(app_core::battery_overvoltage_danger(4300));
  EXPECT_TRUE(app_core::battery_overvoltage_danger(5000));
}

HOST_TEST(battery_overvoltage_does_not_fire_on_a_genuinely_full_cell_or_real_hardware_readings) {
  // A full 4200 mV cell is normal, not an overvoltage condition.
  EXPECT_TRUE(!app_core::battery_overvoltage_warning(4200));
  EXPECT_TRUE(!app_core::battery_overvoltage_danger(4200));
  // Real board readings on USB plateaued at 4056-4071 mV; neither threshold
  // should ever fire on values in that range.
  EXPECT_TRUE(!app_core::battery_overvoltage_warning(4071));
  EXPECT_TRUE(!app_core::battery_overvoltage_danger(4071));
}

HOST_TEST(smoothed_battery_millivolts_averages_recent_readings) {
  // The exact jitter observed on real hardware within a couple of minutes:
  // each sample was itself legitimate, but showing every one moved the
  // displayed percent for no real reason.
  const int recent[] = {4078, 4050, 4069};
  EXPECT_EQ(app_core::smoothed_battery_millivolts(recent, 3),
            (4078 + 4050 + 4069) / 3);
}

HOST_TEST(smoothed_battery_millivolts_handles_one_reading_and_none) {
  const int one[] = {3820};
  EXPECT_EQ(app_core::smoothed_battery_millivolts(one, 1), 3820);
  EXPECT_EQ(app_core::smoothed_battery_millivolts(nullptr, 0), 0);
  EXPECT_EQ(app_core::smoothed_battery_millivolts(one, 0), 0);
}

HOST_TEST(smoothed_battery_millivolts_is_order_independent) {
  // A plain average, not a weighted or time-aware one - the caller's ring
  // buffer wraps without preserving insertion order, so the result must not
  // depend on it.
  const int forward[] = {4000, 4100, 4200};
  const int shuffled[] = {4200, 4000, 4100};
  EXPECT_EQ(app_core::smoothed_battery_millivolts(forward, 3),
            app_core::smoothed_battery_millivolts(shuffled, 3));
}

// Locks down the ownership split app_snapshot.hpp documents on
// AppSnapshot::battery_runtime: wifi_provision's set_battery() (every ~30 s,
// a different task than the ~5 min history/runtime estimator) does exactly
// this - `snapshot_.battery = battery;` - with a freshly sampled, always
// default-constructed-runtime BatteryData. Before battery_runtime moved out
// to its own AppSnapshot field, that whole-struct assignment silently wiped
// whatever set_runtime_estimate() had just published, roughly nine sample
// periods out of every ten (the settings page then read "Collecting"
// almost permanently instead of the real projection). This is the
// regression test for the fix, not for wifi_provision.cpp directly - that
// file is not part of the host build - but the hazard was always in
// whether these two fields share a struct, which is exactly what this
// checks.
HOST_TEST(publishing_a_battery_reading_does_not_erase_a_runtime_estimate) {
  app_core::AppSnapshot snapshot;
  snapshot.battery_runtime.trend = app_core::PowerTrend::Discharging;
  snapshot.battery_runtime.known = true;
  snapshot.battery_runtime.minutes_remaining = 483;
  snapshot.battery_runtime.percent_per_hour = -0.48f;
  snapshot.battery_runtime.samples_used = 129;

  // Exactly what the battery sampler does every ~30 s: build a fresh
  // BatteryData from this reading alone and assign it wholesale.
  app_core::BatteryData fresh_reading;
  fresh_reading.valid = true;
  fresh_reading.millivolts = 3820;
  fresh_reading.percent = 91;
  snapshot.battery = fresh_reading;

  EXPECT_TRUE(snapshot.battery.valid);
  EXPECT_EQ(static_cast<int>(snapshot.battery.percent), 91);
  // The estimate must have survived - there is no longer a shared struct
  // for the battery assignment above to have reached into.
  EXPECT_TRUE(snapshot.battery_runtime.trend ==
              app_core::PowerTrend::Discharging);
  EXPECT_TRUE(snapshot.battery_runtime.known);
  EXPECT_EQ(static_cast<int>(snapshot.battery_runtime.minutes_remaining), 483);
  EXPECT_EQ(static_cast<int>(snapshot.battery_runtime.samples_used), 129);
}

// The 69 readings measured on hardware over 34.5 minutes with the USB cable
// out, oldest first, 30 s apart: -0.66 mV/min = -40 mV/hour.
constexpr int kMeasuredDischarge[] = {
    4214, 4211, 4208, 4199, 4205, 4208, 4199, 4202, 4193, 4202, 4205, 4217,
    4205, 4211, 4208, 4208, 4214, 4202, 4205, 4211, 4208, 4199, 4211, 4205,
    4205, 4208, 4214, 4205, 4193, 4193, 4202, 4214, 4211, 4205, 4196, 4205,
    4193, 4196, 4196, 4193, 4190, 4196, 4193, 4202, 4196, 4190, 4183, 4196,
    4193, 4196, 4193, 4186, 4193, 4180, 4199, 4183, 4193, 4190, 4183, 4199,
    4190, 4186, 4196, 4180, 4190, 4186, 4193, 4186, 4196};
constexpr int kMeasuredCount =
    static_cast<int>(sizeof(kMeasuredDischarge) / sizeof(int));

namespace {
using app_core::ChargingEvidence;

ChargingEvidence from_window(const int* window, int count, int seconds) {
  ChargingEvidence evidence;
  evidence.slope_known = app_core::battery_voltage_slope(
      window, count, seconds, &evidence.slope_mv_per_hour);
  return evidence;
}
}  // namespace

// --- the slope itself ------------------------------------------------------

HOST_TEST(the_slope_recognises_the_measured_discharge) {
  float slope = 0.0f;
  EXPECT_TRUE(app_core::battery_voltage_slope(kMeasuredDischarge,
                                              kMeasuredCount, 30, &slope));
  EXPECT_TRUE(slope < -30.0f && slope > -50.0f);
}

HOST_TEST(a_full_slope_window_at_the_samplers_cadence_is_measurable) {
  // The regression test for a five-second off-by-one. The window and the
  // minimum span are two constants that have to agree, and they disagreed:
  // 132 samples 5 s apart span 655 s against a 660 s minimum, so a full
  // window was refused. Nothing failed visibly, so this asserts the span itself,
  // in the units the sampler feeds.
  EXPECT_TRUE((app_core::kChargingSlopeWindow - 1) * 5 >=
              app_core::kChargingSlopeMinSpanSeconds);
  int falling[app_core::kChargingSlopeWindow];
  for (int i = 0; i < app_core::kChargingSlopeWindow; ++i) {
    falling[i] = 4205 - i / 3;
  }
  float slope = 0.0f;
  EXPECT_TRUE(app_core::battery_voltage_slope(
      falling, app_core::kChargingSlopeWindow, 5, &slope));
  EXPECT_TRUE(slope < 0.0f);
}

HOST_TEST(the_rule_is_span_not_sample_count) {
  // The same forty real samples read two ways: 1170 s apart-spanned at 30 s is
  // fitted; at 5 s it spans 195 s and is refused, even though its per-hour slope
  // would be larger. Precision comes from how long you watched, not how often.
  const int* window = kMeasuredDischarge + (kMeasuredCount - 40);
  float slope = 0.0f;
  EXPECT_TRUE(app_core::battery_voltage_slope(window, 40, 30, &slope));
  EXPECT_TRUE(!app_core::battery_voltage_slope(window, 40, 5, &slope));
}

HOST_TEST(the_slope_guards_its_arguments) {
  float slope = 0.0f;
  EXPECT_TRUE(!app_core::battery_voltage_slope(nullptr, 40, 30, &slope));
  EXPECT_TRUE(!app_core::battery_voltage_slope(kMeasuredDischarge, 40, 0, &slope));
  EXPECT_TRUE(!app_core::battery_voltage_slope(kMeasuredDischarge, 40, 30, nullptr));
  EXPECT_TRUE(!app_core::battery_voltage_slope(kMeasuredDischarge, 1, 30, &slope));
}

// --- the charging rule ------------------------------------------------------
//
// Positive evidence only. The failure these exist for was observed on the board,
// on battery: a full cell at 4150-4190 mV with a slope of -13 to +9 mV/hour read
// as charging for hours, because the old rule called "high and not falling"
// charging and standby no longer drains fast enough to fall.

HOST_TEST(a_full_cell_on_battery_with_a_tiny_drain_is_not_charging) {
  // The board's own capture, 0.1.51 and 0.1.53: level 4156 mV, slope between
  // -13 and +9 mV/hour. None of it is evidence of a charger.
  const float observed[] = {-13.8f, -19.0f, -13.1f, -12.9f, -4.8f, -5.9f, -1.3f,
                            -4.6f,  -6.6f,  -5.2f,  -0.9f,  -8.7f, -3.8f, -3.1f,
                            -5.0f,  -3.0f,  0.9f,   9.3f};
  for (const float slope : observed) {
    ChargingEvidence evidence;
    evidence.slope_known = true;
    evidence.slope_mv_per_hour = slope;
    EXPECT_TRUE(!app_core::battery_is_charging(evidence));
  }
}

HOST_TEST(a_real_standby_drain_and_the_old_measured_discharge_are_not_charging) {
  EXPECT_TRUE(!app_core::battery_is_charging(
      from_window(kMeasuredDischarge, kMeasuredCount, 30)));
}

HOST_TEST(a_charger_holding_a_full_cell_flat_reads_not_charging_by_design) {
  // At its CV setpoint with the current tapered to nothing, which is also when
  // the charger's own LED goes off. Flat is "full", not "charging".
  int held[app_core::kChargingSlopeWindow];
  for (int i = 0; i < app_core::kChargingSlopeWindow; ++i) {
    held[i] = 4195 + ((i % 3) - 1) * 9;
  }
  EXPECT_TRUE(!app_core::battery_is_charging(
      from_window(held, app_core::kChargingSlopeWindow, 5)));
}

HOST_TEST(a_climbing_cell_is_charging_at_any_state_of_charge) {
  // A cell at half charge on a charger: 3.85 V climbing 120 mV/hour. The level
  // never mattered; the direction does.
  int climbing[app_core::kChargingSlopeWindow];
  for (int i = 0; i < app_core::kChargingSlopeWindow; ++i) {
    climbing[i] = 3850 + (i * 120) / 720;  // 120 mV/hour at 5 s per sample
  }
  EXPECT_TRUE(app_core::battery_is_charging(
      from_window(climbing, app_core::kChargingSlopeWindow, 5)));
}

HOST_TEST(an_unknown_slope_is_not_evidence_either_way) {
  ChargingEvidence evidence;  // the first eleven minutes of a boot
  EXPECT_TRUE(!app_core::battery_is_charging(evidence));
  evidence.slope_mv_per_hour = 500.0f;  // a number nobody measured
  EXPECT_TRUE(!app_core::battery_is_charging(evidence));
}

HOST_TEST(the_slope_threshold_is_a_clean_boundary_well_clear_of_noise) {
  ChargingEvidence evidence;
  evidence.slope_known = true;
  evidence.slope_mv_per_hour = app_core::kChargingRiseMillivoltsPerHour;
  EXPECT_TRUE(!app_core::battery_is_charging(evidence));  // strictly above
  evidence.slope_mv_per_hour = app_core::kChargingRiseMillivoltsPerHour + 1.0f;
  EXPECT_TRUE(app_core::battery_is_charging(evidence));
  // Noise alone (one sigma is about 16 mV/hour) must stay under it by a margin.
  EXPECT_TRUE(app_core::kChargingRiseMillivoltsPerHour > 3 * 16.0f);
}

HOST_TEST(a_fresh_cable_step_outranks_the_slope_in_both_directions) {
  ChargingEvidence evidence;
  evidence.slope_known = true;
  evidence.slope_mv_per_hour = -40.0f;
  evidence.fresh_cable_step = +1;  // just plugged in; the window is pre-event
  EXPECT_TRUE(app_core::battery_is_charging(evidence));
  evidence.slope_mv_per_hour = +200.0f;  // still climbing from before
  evidence.fresh_cable_step = -1;        // just unplugged
  EXPECT_TRUE(!app_core::battery_is_charging(evidence));
  // And once the hold has expired the slope decides again.
  evidence.fresh_cable_step = 0;
  EXPECT_TRUE(app_core::battery_is_charging(evidence));
}
