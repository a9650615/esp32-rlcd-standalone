#include "clock_source.hpp"

#include "test_support.hpp"

using net_time::BootCandidates;
using net_time::ClockSource;

namespace {
// 2026-11-24 12:00:00 local, as the build stamp.
constexpr std::time_t kBuild = 1'795'579'200 - 8 * 3600 + 8 * 3600;
BootCandidates base() {
  BootCandidates c;
  c.build = kBuild;
  return c;
}
}  // namespace

HOST_TEST(epoch_from_local_matches_the_known_taiwan_instant) {
  // 1970-01-01 08:00:00 local is the epoch.
  app_core::RtcDateTime t{1970, 1, 1, 8, 0, 0};
  EXPECT_EQ(net_time::epoch_from_local(t), 0);
  // 2024-06-15 20:34:56 local is 2024-06-15 12:34:56 UTC = 1718454896.
  app_core::RtcDateTime u{2024, 6, 15, 20, 34, 56};
  EXPECT_EQ(net_time::epoch_from_local(u), 1718454896);
}

HOST_TEST(build_stamp_parses_the_format_the_app_descriptor_uses) {
  app_core::RtcDateTime out{};
  EXPECT_TRUE(net_time::parse_build_stamp("Nov 24 2026", "16:13:32", out));
  EXPECT_EQ(out.year, 2026);
  EXPECT_EQ(out.month, 11);
  EXPECT_EQ(out.day, 24);
  EXPECT_EQ(out.hour, 16);
  EXPECT_EQ(out.minute, 13);
  EXPECT_EQ(out.second, 32);
  // A space-padded day, as __DATE__ writes it.
  EXPECT_TRUE(net_time::parse_build_stamp("Aug  3 2026", "00:00:01", out));
  EXPECT_EQ(out.day, 3);
  EXPECT_TRUE(!net_time::parse_build_stamp("Xyz 24 2026", "16:13:32", out));
  EXPECT_TRUE(!net_time::parse_build_stamp(nullptr, "16:13:32", out));
}

HOST_TEST(a_valid_rtc_is_believed) {
  BootCandidates c = base();
  c.rtc_valid = true;
  c.rtc = kBuild + 3 * 86400;
  const auto boot = net_time::choose_boot_clock(c);
  EXPECT_TRUE(boot.source == ClockSource::Rtc);
  EXPECT_EQ(boot.epoch, c.rtc);
}

HOST_TEST(a_lost_rtc_resumes_from_the_last_known_time_not_the_build_stamp) {
  // The reported failure: power cycled, RTC oscillator-stop flag set, and the
  // panel showing the day the firmware was compiled.
  BootCandidates c = base();
  c.last_valid = true;
  c.last_known = kBuild + 9 * 86400;
  const auto boot = net_time::choose_boot_clock(c);
  EXPECT_TRUE(boot.source == ClockSource::LastKnown);
  EXPECT_EQ(boot.epoch, c.last_known);
  EXPECT_TRUE(!net_time::trusted(boot.source));
}

HOST_TEST(the_build_stamp_is_the_last_resort) {
  const auto boot = net_time::choose_boot_clock(base());
  EXPECT_TRUE(boot.source == ClockSource::Build);
  EXPECT_EQ(boot.epoch, kBuild);
  EXPECT_TRUE(!net_time::trusted(boot.source));
}

HOST_TEST(an_rtc_behind_what_this_board_wrote_down_has_been_reset) {
  // Time does not go backwards: a chip that reads earlier than the stored time
  // lost its setting without raising the flag.
  BootCandidates c = base();
  c.rtc_valid = true;
  c.rtc = kBuild + 100;
  c.last_valid = true;
  c.last_known = kBuild + 5 * 86400;
  const auto boot = net_time::choose_boot_clock(c);
  EXPECT_TRUE(boot.source == ClockSource::LastKnown);
}

HOST_TEST(an_rtc_ahead_of_the_stored_time_wins_because_it_kept_running) {
  BootCandidates c = base();
  c.rtc_valid = true;
  c.rtc = kBuild + 6 * 86400;
  c.last_valid = true;
  c.last_known = kBuild + 5 * 86400;
  const auto boot = net_time::choose_boot_clock(c);
  EXPECT_TRUE(boot.source == ClockSource::Rtc);
  EXPECT_TRUE(net_time::trusted(boot.source));
}

HOST_TEST(a_time_earlier_than_the_firmware_is_impossible_and_ignored) {
  BootCandidates c = base();
  c.rtc_valid = true;
  c.rtc = 946'684'800;  // the year 2000, which a chip with no setting reads as
  c.last_valid = true;
  c.last_known = kBuild - 1;
  const auto boot = net_time::choose_boot_clock(c);
  EXPECT_TRUE(boot.source == ClockSource::Build);
}

HOST_TEST(persist_is_due_when_never_written_old_or_the_clock_stepped_back) {
  EXPECT_TRUE(net_time::persist_due(1000, 0));
  EXPECT_TRUE(!net_time::persist_due(1000 + 59 * 60, 1000));
  EXPECT_TRUE(net_time::persist_due(1000 + net_time::kPersistIntervalSeconds, 1000));
  EXPECT_TRUE(net_time::persist_due(500, 1000));
}

HOST_TEST(an_untrusted_clock_asks_for_a_sync_soon_and_a_trusted_one_rarely) {
  EXPECT_EQ(net_time::next_sync_seconds(ClockSource::Build, true),
            net_time::kUntrustedSyncRetrySeconds);
  EXPECT_EQ(net_time::next_sync_seconds(ClockSource::LastKnown, true),
            net_time::kUntrustedSyncRetrySeconds);
  EXPECT_EQ(net_time::next_sync_seconds(ClockSource::Network, true),
            net_time::kTrustedSyncIntervalSeconds);
  // A failed sync retries soon even when the clock is trusted.
  EXPECT_EQ(net_time::next_sync_seconds(ClockSource::Rtc, false),
            net_time::kUntrustedSyncRetrySeconds);
}

HOST_TEST(every_source_has_its_own_label) {
  EXPECT_EQ(std::string(net_time::label(ClockSource::Network)), std::string("SNTP"));
  EXPECT_EQ(std::string(net_time::label(ClockSource::Rtc)), std::string("PCF85063"));
  EXPECT_EQ(std::string(net_time::label(ClockSource::LastKnown)),
            std::string("LAST KNOWN"));
  EXPECT_EQ(std::string(net_time::label(ClockSource::Build)), std::string("BUILD"));
}
