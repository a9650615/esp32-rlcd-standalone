#include "link_policy.hpp"

#include "test_support.hpp"

using connectivity::kForever;
using connectivity::Need;
using connectivity::Policy;

namespace {
constexpr connectivity::Ms kMin = 60 * 1000;
}

HOST_TEST(a_new_source_is_due_at_once_so_the_boot_batch_runs_everything) {
  Policy p;
  const int a = p.add_source("a");
  EXPECT_EQ(p.due(a), 0u);
  const auto d = p.decide(1000);
  EXPECT_TRUE(d.batch_due);
  EXPECT_TRUE(d.link_up);
}

HOST_TEST(with_nothing_due_and_nothing_held_the_radio_is_off_until_the_next_due_time) {
  Policy p;
  const int a = p.add_source("a");
  const int b = p.add_source("b");
  p.set_due(a, 30 * kMin);
  p.set_due(b, 10 * kMin);
  const auto d = p.decide(1 * kMin);
  EXPECT_TRUE(!d.link_up);
  EXPECT_TRUE(!d.batch_due);
  EXPECT_EQ(d.wake_ms, 10 * kMin);
}

HOST_TEST(a_source_that_never_needs_the_network_again_never_wakes_the_radio) {
  Policy p;
  const int a = p.add_source("a");
  p.set_due(a, kForever);
  const auto d = p.decide(5 * kMin);
  EXPECT_TRUE(!d.link_up);
  EXPECT_EQ(d.wake_ms, kForever);
}

HOST_TEST(due_times_are_rounded_up_to_the_fetch_tick_except_now) {
  Policy p;
  const int now = p.add_source("now");
  const int a = p.add_source("a");
  const int on_tick = p.add_source("on_tick");
  p.set_due(a, 10 * kMin + 1);
  p.set_due(on_tick, 20 * kMin);
  EXPECT_EQ(p.runnable_at(now), 0u);
  EXPECT_EQ(p.runnable_at(a), 20 * kMin);
  EXPECT_EQ(p.runnable_at(on_tick), 20 * kMin);
}

HOST_TEST(sources_due_between_ticks_share_one_association) {
  Policy p;
  const int a = p.add_source("a");
  const int b = p.add_source("b");
  const int far = p.add_source("far");
  const int never = p.add_source("never");
  p.set_due(a, 103 * kMin);       // 10:03 relative to a tick grid of 10 min
  p.set_due(b, 107 * kMin);
  p.set_due(far, 111 * kMin);
  p.set_due(never, kForever);
  // Before the tick nothing runs and the radio stays off, waking at the tick.
  auto d = p.decide(105 * kMin);
  EXPECT_TRUE(!d.link_up);
  EXPECT_EQ(d.wake_ms, 110 * kMin);
  // At the tick both run together; the one due after it waits for the next.
  d = p.decide(110 * kMin);
  EXPECT_TRUE(d.link_up);
  EXPECT_TRUE(d.batch_due);
  int ids[8];
  const int n = p.batch(110 * kMin, ids, 8);
  EXPECT_EQ(n, 2);
  EXPECT_EQ(ids[0], a);
  EXPECT_EQ(ids[1], b);
  (void)far;
}

HOST_TEST(a_second_request_from_a_source_replaces_the_first_instead_of_queueing) {
  Policy p;
  const int a = p.add_source("a");
  p.set_due(a, 50 * kMin);
  p.set_due(a, 70 * kMin);
  EXPECT_EQ(p.runnable_at(a), 70 * kMin);
  int ids[8];
  EXPECT_EQ(p.batch(60 * kMin, ids, 8), 0);
  EXPECT_EQ(p.batch(70 * kMin, ids, 8), 1);
  // And asking again for now is the one way to jump the grid.
  p.set_due(a, 0);
  EXPECT_EQ(p.batch(61 * kMin, ids, 8), 1);
}

HOST_TEST(reschedule_pushes_a_source_out_and_saturates_on_forever) {
  Policy p;
  const int a = p.add_source("a");
  p.reschedule(a, 1000, 5 * kMin);
  EXPECT_EQ(p.due(a), 1000 + 5 * kMin);
  EXPECT_EQ(p.runnable_at(a), connectivity::kFetchTickMs);
  p.reschedule(a, 1000, kForever);
  EXPECT_EQ(p.due(a), kForever);
}

HOST_TEST(a_hold_brings_the_radio_up_and_releasing_it_lets_it_go) {
  Policy p;
  const int h = p.add_hold("log", Need::Online);
  EXPECT_TRUE(!p.decide(0).link_up);
  p.hold(h, kForever);
  EXPECT_TRUE(p.decide(10).link_up);
  p.release(h);
  EXPECT_TRUE(!p.decide(10).link_up);
}

HOST_TEST(holding_twice_is_holding_once_and_releasing_when_not_held_is_harmless) {
  // The property that replaces save-and-restore: no sequence of requests can
  // leave the link wedged on.
  Policy p;
  const int h = p.add_hold("airplay", Need::Streaming);
  p.release(h);
  p.hold(h, kForever);
  p.hold(h, kForever);
  EXPECT_TRUE(p.decide(0).link_up);
  p.release(h);
  EXPECT_TRUE(!p.decide(0).link_up);
  EXPECT_TRUE(!p.decide(0).streaming);
}

HOST_TEST(a_timed_hold_lapses_on_its_own_which_is_what_bounds_a_missed_release) {
  Policy p;
  const int h = p.add_hold("airplay", Need::Streaming);
  p.hold(h, 30 * 1000);
  auto d = p.decide(10 * 1000);
  EXPECT_TRUE(d.link_up);
  EXPECT_TRUE(d.streaming);
  EXPECT_EQ(d.wake_ms, 30u * 1000u);
  d = p.decide(30 * 1000);
  EXPECT_TRUE(!d.link_up);
  EXPECT_TRUE(!d.streaming);
}

HOST_TEST(a_renewal_extends_and_never_shortens) {
  Policy p;
  const int h = p.add_hold("x", Need::Online);
  p.hold(h, kForever);
  p.hold(h, 5 * 1000);  // a heartbeat from the same owner
  EXPECT_TRUE(p.decide(60 * 1000).link_up);
  p.release(h);
  p.hold(h, 5 * 1000);
  p.hold(h, 20 * 1000);
  EXPECT_TRUE(p.decide(10 * 1000).link_up);
  EXPECT_TRUE(!p.decide(20 * 1000).link_up);
}

// Ending a demand without cutting it: unlike a renewal this may only shorten,
// and it never creates a demand nobody has.
HOST_TEST(a_lapse_shortens_a_hold_and_never_extends_or_creates_one) {
  Policy p;
  const int h = p.add_hold("x", Need::Online);
  p.lapse(h, 60 * 1000);
  EXPECT_TRUE(!p.held(h, 0));
  p.hold(h, 900 * 1000);
  p.lapse(h, 60 * 1000);
  EXPECT_TRUE(p.held(h, 59 * 1000));
  EXPECT_TRUE(!p.held(h, 60 * 1000));
  p.lapse(h, 120 * 1000);
  EXPECT_TRUE(!p.held(h, 60 * 1000));
}

HOST_TEST(streaming_is_only_asked_for_by_a_streaming_hold) {
  Policy p;
  const int online = p.add_hold("log", Need::Online);
  const int stream = p.add_hold("airplay", Need::Streaming);
  p.hold(online, kForever);
  EXPECT_TRUE(!p.decide(0).streaming);
  p.hold(stream, kForever);
  EXPECT_TRUE(p.decide(0).streaming);
}

HOST_TEST(an_untimed_hold_does_not_make_the_shell_wake_for_nothing) {
  Policy p;
  const int h = p.add_hold("log", Need::Online);
  p.hold(h, kForever);
  EXPECT_EQ(p.decide(0).wake_ms, kForever);
}

HOST_TEST(a_failed_association_backs_off_batches_but_never_holds) {
  Policy p;
  const int a = p.add_source("a");
  const int h = p.add_hold("operator", Need::Online);
  p.link_failed(0);
  auto d = p.decide(1 * kMin);
  EXPECT_TRUE(!d.link_up);
  EXPECT_TRUE(!d.batch_due);
  EXPECT_EQ(d.wake_ms, connectivity::kLinkBackoffMinMs);
  // Somebody standing at the board is not made to wait.
  p.hold(h, kForever);
  EXPECT_TRUE(p.decide(1 * kMin).link_up);
  p.release(h);
  // After the backoff the batch is allowed again.
  d = p.decide(connectivity::kLinkBackoffMinMs);
  EXPECT_TRUE(d.batch_due);
  EXPECT_TRUE(d.link_up);
  (void)a;
}

HOST_TEST(the_backoff_doubles_up_to_its_cap_and_a_success_clears_it) {
  Policy p;
  p.add_source("a");
  p.link_failed(0);
  p.link_failed(0);
  EXPECT_EQ(p.decide(0).wake_ms, 2 * connectivity::kLinkBackoffMinMs);
  for (int i = 0; i < 20; ++i) p.link_failed(0);
  EXPECT_EQ(p.decide(0).wake_ms, connectivity::kLinkBackoffMaxMs);
  p.link_ok();
  EXPECT_TRUE(p.decide(0).batch_due);
}

// The Setup demand lifecycle, at the policy level with a fake clock: from
// sleep (nothing due, nothing held) entering setup takes a timed hold that
// brings the radio up and wakes the shell at its lapse; at the lapse the
// radio goes back to sleep and the next wake is the next scheduled source.
HOST_TEST(setup_demand_wakes_radio_from_sleep_and_lapses_back_to_sleep) {
  Policy p;
  const int weather = p.add_source("weather");
  p.set_due(weather, 60 * kMin);
  const int setup = p.add_hold("setup", Need::Online);
  // Sleeping: radio off, next wake is the scheduled batch.
  auto d = p.decide(10 * kMin);
  EXPECT_TRUE(!d.link_up);
  // KEY long-press enters setup: the demand comes up at once.
  const connectivity::Ms entered = 10 * kMin;
  const connectivity::Ms lapse = entered + 5 * kMin;
  p.hold(setup, lapse);
  d = p.decide(entered);
  EXPECT_TRUE(d.link_up);
  EXPECT_EQ(d.wake_ms, lapse);
  EXPECT_TRUE(p.decide(lapse - 1).link_up);
  // Idle past the lapse with no renewal: back to the original schedule.
  d = p.decide(lapse);
  EXPECT_TRUE(!d.link_up);
  EXPECT_EQ(d.wake_ms, 60 * kMin);
}

// Portal activity and transfer progress renew the same demand; a renewal
// extends the lapse instead of moving it earlier, so active work is never
// cut by a timer set when the operation merely started.
HOST_TEST(demand_renewal_extends_past_the_original_lapse) {
  Policy p;
  const int setup = p.add_hold("setup", Need::Online);
  p.hold(setup, 100 * 1000);
  // Activity at t=90s renews for another 100s.
  p.hold(setup, 90 * 1000 + 100 * 1000);
  EXPECT_TRUE(p.decide(150 * 1000).link_up);
  EXPECT_TRUE(!p.decide(190 * 1000).link_up);
}

// Two explicit operations at once: leaving one (releasing its demand) must
// not drop the link under the other.
HOST_TEST(releasing_one_operations_demand_keeps_the_other) {
  Policy p;
  const int setup = p.add_hold("setup", Need::Online);
  const int ota = p.add_hold("ota", Need::Online);
  p.hold(setup, kForever);
  p.hold(ota, kForever);
  p.release(setup);
  EXPECT_TRUE(p.decide(1000).link_up);
  p.release(ota);
  EXPECT_TRUE(!p.decide(1000).link_up);
}

HOST_TEST(any_held_except_sees_other_demands_only) {
  Policy p;
  const int setup = p.add_hold("setup", Need::Online);
  const int ota = p.add_hold("ota", Need::Online);
  EXPECT_TRUE(!p.any_held_except(setup, 0));
  p.hold(setup, 1000);
  EXPECT_TRUE(!p.any_held_except(setup, 500));  // only itself
  EXPECT_TRUE(p.any_held_except(ota, 500));
  p.hold(ota, kForever);
  EXPECT_TRUE(p.any_held_except(setup, 500));
  // Setup's own lapse at 1000 does not affect the other hold's presence.
  EXPECT_TRUE(p.any_held_except(setup, 2000));
  p.release(ota);
  EXPECT_TRUE(!p.any_held_except(setup, 500));
}

HOST_TEST(retry_pause_never_sleeps_through_the_next_policy_wake) {
  Policy::Decision d;
  // No future wake: the caller's default pause stands.
  d.wake_ms = kForever;
  EXPECT_EQ(connectivity::retry_pause_ms(d, 10000, 30000), 30000u);
  // Wake sooner than the default: pause only until the wake (a hold lapse
  // must be acted on at its deadline, not a fixed cooldown later).
  d.wake_ms = 25000;
  EXPECT_EQ(connectivity::retry_pause_ms(d, 10000, 30000), 15000u);
  // Wake later than the default: the default stands.
  d.wake_ms = 100000;
  EXPECT_EQ(connectivity::retry_pause_ms(d, 10000, 30000), 30000u);
  // Wake already passed: re-decide now.
  d.wake_ms = 9000;
  EXPECT_EQ(connectivity::retry_pause_ms(d, 10000, 30000), 0u);
  d.wake_ms = 10000;
  EXPECT_EQ(connectivity::retry_pause_ms(d, 10000, 30000), 0u);
}

HOST_TEST(tables_refuse_a_ninth_source_rather_than_overrun) {
  Policy p;
  for (int i = 0; i < Policy::kMaxSources; ++i) EXPECT_TRUE(p.add_source("s") >= 0);
  EXPECT_EQ(p.add_source("one too many"), -1);
  for (int i = 0; i < Policy::kMaxHolds; ++i) {
    EXPECT_TRUE(p.add_hold("h", Need::Online) >= 0);
  }
  EXPECT_EQ(p.add_hold("one too many", Need::Online), -1);
  // And a bad id is ignored, not trusted.
  p.hold(-1, kForever);
  p.release(99);
  p.set_due(-1, 0);
  EXPECT_TRUE(!p.held(-1, 0));
}
