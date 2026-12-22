// Connectivity shell single-step harness: drives the real
// connectivity_task iteration (shell_step) against a scripted fake
// LinkDriver and the fake monotonic clock from stub_esp.cpp. Each case
// runs forked with pristine shell globals.

#include <sys/wait.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <iostream>

#include "connectivity.hpp"
#include "fake_esp.hpp"
#include "internal.hpp"
#include "ota_session.hpp"
#include "test_support.hpp"

namespace {

bool g_connected = false;
int g_up_calls = 0;
int g_down_calls = 0;
// 0: up() returns the connected fact. 1: the station connects DURING
// up() (GOT_IP lands across the bring-up timeout) but up() still reports
// its timeout failure.
int g_up_mode = 0;

bool fake_up(uint32_t) {
  ++g_up_calls;
  if (g_up_mode == 1) g_connected = true;
  return g_connected && g_up_mode == 0;
}
void fake_down() { ++g_down_calls; }
// Round 4 case B interleaving hook: when armed, the next connected()
// call returns its pre-recovery snapshot (false) but first runs the real
// shell through a drop+recovery cycle - modelling the station losing and
// regaining its address, with the shell publishing a fresh online bit,
// entirely inside wait_online's check-then-clear window.
bool g_recover_armed = false;
bool g_recovering = false;
connectivity::ShellState* g_hook_state = nullptr;
bool fake_connected() {
  if (g_recover_armed && !g_recovering && g_hook_state != nullptr) {
    g_recover_armed = false;
    g_recovering = true;
    const bool snapshot = g_connected;  // false: address already lost
    connectivity::shell_step(*g_hook_state, 0);  // shell observes the drop
    g_connected = true;                           // station recovers
    connectivity::shell_step(*g_hook_state, 0);  // shell publishes anew
    g_recovering = false;
    return snapshot;
  }
  return g_connected;
}
void fake_streaming(bool) {}

connectivity::LinkDriver make_driver() {
  return connectivity::LinkDriver{&fake_up, &fake_down, &fake_connected,
                                  &fake_streaming};
}

void begin_shell() {
  fake::reset();
  g_connected = false;
  g_up_calls = 0;
  g_down_calls = 0;
  g_up_mode = 0;
  g_recover_armed = false;
  g_recovering = false;
  g_hook_state = nullptr;
  connectivity::start(make_driver());
}

}  // namespace

HOST_TEST(shell_step_sets_online_when_station_connected) {
  begin_shell();
  g_connected = true;
  connectivity::ShellState state;
  connectivity::shell_step(state, 0);
  EXPECT_TRUE(state.online);
  EXPECT_TRUE(connectivity::wait_online(0));
  EXPECT_EQ(g_up_calls, 0);
}

// Round 3 case 3 (shell half): the driver lost its address after the
// shell set the online bit and before the shell's next step. wait_online
// must not answer true from the stale bit alone.
HOST_TEST(wait_online_ignores_stale_bit_when_driver_disconnected) {
  begin_shell();
  g_connected = true;
  connectivity::ShellState state;
  connectivity::shell_step(state, 0);  // online bit set
  EXPECT_TRUE(connectivity::wait_online(0));
  g_connected = false;  // station address gone, shell has not stepped yet
  EXPECT_TRUE(!connectivity::wait_online(100));
}

// Round 3 case 1 (shell half): up() reports its timeout failure, but the
// station connected across that boundary. The shell reconciles with the
// latest driver fact before any power-off: no down(), no backoff, the
// link is treated as up.
HOST_TEST(shell_failed_up_that_connected_does_not_call_down) {
  begin_shell();
  const connectivity::HoldId hold =
      connectivity::add_hold("operator", connectivity::Need::Online);
  connectivity::hold(hold);
  g_up_mode = 1;  // connects during up(), up() still returns false
  connectivity::ShellState state;
  connectivity::shell_step(state, 0);
  EXPECT_EQ(g_down_calls, 0);
  EXPECT_TRUE(state.online);
  EXPECT_TRUE(connectivity::wait_online(0));
}

// The field failure behind "300 s and no answer". httpd's send returns once
// the reply is in the TCP buffer, not once the pusher has it. The boot window
// and the setup session are both exactly as long as the confirm window, so
// when a prompt times out nothing else is holding the link; letting go of it
// right after the send made the shell stop the radio with the 403 still
// queued. The pusher got no bytes and no close, and the board left the network.
HOST_TEST(radio_stays_up_long_enough_to_deliver_a_push_refusal) {
  begin_shell();
  g_connected = true;
  connectivity::ShellState state;
  fake::advance_clock_ms(1000);
  EXPECT_TRUE(ota::claim_write_lock());
  ota::hold_push_link();
  connectivity::shell_step(state, 1000);
  EXPECT_EQ(g_down_calls, 0);

  const uint64_t timed_out_ms = 1000 + 300'000;
  fake::advance_clock_ms(300'000);  // boot window lapsed, nobody pressed
  bool reply_queued = false;
  ota::send_then_release([&] { reply_queued = true; });
  EXPECT_TRUE(reply_queued);
  connectivity::shell_step(state, timed_out_ms);  // the release wakes the shell
  EXPECT_EQ(g_down_calls, 0);
  // Bounded: the push is over, so the radio does go once the reply has had
  // its time. 15 minutes of the upload's own demand must not outlive it.
  connectivity::shell_step(state, timed_out_ms + ota::kReplyLingerMs);
  EXPECT_EQ(g_down_calls, 1);
}

// A refusal after the Session was already destroyed (its destructor drops the
// transfer's own demand) must not leave a moment with nobody holding the link.
HOST_TEST(push_demand_survives_its_session) {
  begin_shell();
  g_connected = true;
  connectivity::ShellState state;
  EXPECT_TRUE(ota::claim_write_lock());
  ota::hold_push_link();
  { ota::Session session(1000); }
  fake::advance_clock_ms(300'000);
  connectivity::shell_step(state, 300'000);
  EXPECT_EQ(g_down_calls, 0);
}

// Fork-per-case runner (same pattern as test_provision): shell globals
// (policy, event group, driver) must be pristine for every case.
int main() {
  int failures = 0;
  for (const auto& [name, test] : host_tests::all_tests()) {
    const pid_t pid = fork();
    if (pid == 0) {
      try {
        test();
      } catch (const std::exception& error) {
        std::printf("FAIL %s: %s\n", name, error.what());
        std::fflush(stdout);
        _exit(1);
      }
      std::printf("PASS %s\n", name);
      std::fflush(stdout);
      _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) ++failures;
  }
  std::cout << host_tests::all_tests().size() << " cases, " << failures
            << " failures\n";
  return failures == 0 ? 0 : 1;
}

// Preservation: with no demand left, a step powers down and clears online.
HOST_TEST(shell_no_demand_calls_down_and_clears_online) {
  begin_shell();
  g_connected = true;
  connectivity::ShellState state;
  connectivity::shell_step(state, 0);
  EXPECT_TRUE(state.online);
  fake::set_now_us(300001000);  // boot window lapsed, no other hold taken
  connectivity::shell_step(state, 300001);
  EXPECT_TRUE(!state.online);
  EXPECT_TRUE(g_down_calls >= 1);
  EXPECT_TRUE(!connectivity::wait_online(0));
}

// Round 4 case B: wait_online wakes on the stale bit, samples the driver
// fact (address lost), and meanwhile the station recovers and the real
// shell publishes a fresh online notification. Clearing the bit on the
// stale observation would erase the fresh notification and answer false
// for a live link. The waiter may only clear a bit the shell has not
// republished since.
HOST_TEST(wait_online_clear_keeps_fresh_shell_notification) {
  begin_shell();
  g_connected = true;
  connectivity::ShellState state;
  connectivity::shell_step(state, 0);  // online bit set for the first address
  EXPECT_TRUE(state.online);
  g_connected = false;  // address lost; shell has not stepped yet
  g_hook_state = &state;
  g_recover_armed = true;  // fires inside wait_online's connected() sample
  EXPECT_TRUE(connectivity::wait_online(60000));
  EXPECT_TRUE(g_connected);
  EXPECT_TRUE(state.online);
}
