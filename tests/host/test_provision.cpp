// Provision entry-point tests: the real wifi_provision / wifi_manager /
// nvs_store code paths (start, toggle_setup, link_up/link_down, credentials
// saved, Wi-Fi/IP events) against the fake ESP-IDF layer, with the real
// connectivity Policy behind the hold stubs and a monotonic fake clock.
// Each case is one of the independently reviewed Setup-session blocks, or a
// 0.1.57 behaviour that must survive the fix.
#include "app_snapshot.hpp"
#include "connectivity.hpp"
#include "fake_esp.hpp"
#include "test_support.hpp"
#include "ui_app.hpp"
#include "wifi_provision.hpp"

#include "internal.hpp"

#include "esp_wifi.h"  // stub: WIFI_MODE_STA for selective SDK failures

#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <iostream>
#include <string>

namespace {

app_core::AppSnapshot g_last_snapshot;
int g_publish_count = 0;
bool g_portal_started = false;

bool setup_hold_active(uint64_t now_ms) {
  const int id = fake::find_hold("setup");
  return id >= 0 && fake::hold_active_at(id, now_ms);
}

void begin_case(bool has_credentials) {
  fake::reset();
  g_publish_count = 0;
  g_portal_started = false;
  g_last_snapshot = app_core::AppSnapshot{};
  if (has_credentials) fake::set_saved_credentials("HomeNet", "password123");
  const esp_err_t err = wifi_provision::start(app_core::AppSnapshot{});
  EXPECT_EQ(err, ESP_OK);
}

constexpr uint64_t kSetupMs = 300000;

}  // namespace

// ui::publish_snapshot is the provision's only UI output; capture it.
namespace ui {
void publish_snapshot(const app_core::AppSnapshot& snapshot) {
  g_last_snapshot = snapshot;
  ++g_publish_count;
}
}  // namespace ui

// The HTTP portal itself is not linked here; provision only needs start/stop.
namespace wifi_provision {
void portal_start() { g_portal_started = true; }
void portal_stop() {}
}  // namespace wifi_provision

// Block 1: an AP-only session (no credentials, no station address ever)
// ends at its own deadline, not whenever the connectivity shell's failure
// cooldown next wakes up.
HOST_TEST(ap_only_setup_expires_at_its_deadline) {
  begin_case(false);
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::ap_up());
  fake::advance_ms(kSetupMs);
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  EXPECT_TRUE(!setup_hold_active(kSetupMs));
  EXPECT_TRUE(g_last_snapshot.setup.portal_password.empty());
}

// Block 2: at the deadline the session ends even while another demand keeps
// the radio up; that other demand's STA path stays alive afterwards.
HOST_TEST(setup_expiry_ends_ap_and_ui_while_other_hold_keeps_radio) {
  begin_case(true);
  wifi_provision::toggle_setup();
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::ap_up());
  const connectivity::HoldId other =
      connectivity::add_hold("operator", connectivity::Need::Online);
  connectivity::hold(other);
  fake::advance_ms(kSetupMs);
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  EXPECT_TRUE(!setup_hold_active(kSetupMs));
  EXPECT_TRUE(fake::hold_active_at(other, kSetupMs));
  EXPECT_EQ(fake::wifi_mode(), 1);  // STA mode: radio kept for the other hold
  const int connects_before = fake::wifi_connect_count();
  EXPECT_TRUE(!wifi_provision::link_driver().up(1000));  // no address yet
  EXPECT_TRUE(fake::wifi_connect_count() > connects_before);
}

// Block 3: exiting setup before the station has an address closes the AP
// and releases the setup hold at once; the screen and the radio agree.
HOST_TEST(toggle_exit_before_address_closes_ap_and_releases_hold) {
  begin_case(true);
  wifi_provision::toggle_setup();
  EXPECT_TRUE(fake::ap_up());
  wifi_provision::toggle_setup();
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!setup_hold_active(0));
}

// Block 4: without credentials the KEY gesture exits setup too (to Offline;
// there is no station to reconnect to).
HOST_TEST(no_credentials_key_exits_setup) {
  begin_case(false);
  EXPECT_TRUE(g_last_snapshot.setup.active);
  wifi_provision::toggle_setup();
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!setup_hold_active(0));
}

// Block 5 (failure form): a background STA disconnect inside setup is not
// user activity and must not move the deadline.
HOST_TEST(background_disconnect_does_not_renew_setup_deadline) {
  begin_case(true);
  wifi_provision::toggle_setup();
  fake::advance_ms(kSetupMs - 10000);
  fake::emit_sta_disconnected(201);  // NO_AP_FOUND, background APSTA attempt
  fake::advance_ms(10000);
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
}

// Block 5 (success form): a background STA address inside setup is not
// user activity either; the session still ends at its deadline (and the
// already-held address then completes the Connecting that follows).
HOST_TEST(background_connect_does_not_renew_setup_deadline) {
  begin_case(true);
  wifi_provision::toggle_setup();
  fake::advance_ms(kSetupMs - 10000);
  fake::emit_sta_connected();
  fake::emit_got_ip();
  EXPECT_TRUE(g_last_snapshot.setup.active);  // APSTA: staying in setup
  fake::advance_ms(10000);
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  EXPECT_TRUE(g_last_snapshot.setup.connected);
}

// Block 6: a failed first AP start is a clear terminal state (error
// published, no hold, no pretending AP), and the same KEY entrance retries.
HOST_TEST(ap_start_failure_is_terminal_and_key_retries) {
  begin_case(true);
  fake::set_wifi_set_mode_fails(true);
  wifi_provision::toggle_setup();
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(g_last_snapshot.setup.error);
  EXPECT_TRUE(g_last_snapshot.setup.status.find("failed") != std::string::npos);
  EXPECT_TRUE(!setup_hold_active(0));
  fake::set_wifi_set_mode_fails(false);
  wifi_provision::toggle_setup();
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.error);
}

// Preservation: genuine portal activity renews the deadline.
HOST_TEST(portal_activity_renews_setup_deadline) {
  begin_case(false);
  fake::advance_ms(kSetupMs - 10000);
  wifi_provision::renew_setup_demand();  // portal HTTP activity entry point
  fake::advance_ms(kSetupMs - 10000);
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::ap_up());
  fake::advance_ms(20000);  // past the renewed deadline
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
}

// Preservation (0.1.57): station address arrives in background, KEY exit
// lands Connected with the AP gone.
HOST_TEST(sta_online_in_setup_then_key_exit_is_connected) {
  begin_case(true);
  wifi_provision::toggle_setup();
  fake::emit_sta_connected();
  fake::emit_got_ip();
  wifi_provision::toggle_setup();
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(g_last_snapshot.setup.connected);
}

// Block 3 cousin: saving credentials is an exit from setup; AP closes and
// the setup hold drops immediately, not at Connected.
HOST_TEST(credentials_saved_closes_ap_immediately) {
  begin_case(false);
  EXPECT_TRUE(fake::ap_up());
  wifi_provision::handle_credentials_saved({"HomeNet", "password123"});
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  EXPECT_TRUE(!setup_hold_active(0));
  EXPECT_EQ(fake::saved_ssid(), std::string("HomeNet"));
}

// Preservation: first setup without credentials boots straight into a
// serving AP with a per-session page password.
HOST_TEST(first_setup_without_credentials_serves_ap) {
  begin_case(false);
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::ap_up());
  EXPECT_EQ(g_last_snapshot.setup.ap_ssid, std::string("RLCD-A1B2C3"));
  EXPECT_TRUE(!g_last_snapshot.setup.portal_password.empty());
  EXPECT_TRUE(g_portal_started);
  EXPECT_TRUE(g_last_snapshot.setup.qr_payload.find(
                  g_last_snapshot.setup.portal_password) != std::string::npos);
}

// Each case runs in a forked child: wifi_provision's globals (and
// wifi_manager's) are boot-time state with no reset entry point, exactly as
// on device where start() runs once. Forking gives every case a pristine
// boot without inventing a test-only reset in device code.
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

// After a timeout the shell's policy radio-off still stops the radio.
HOST_TEST(setup_timeout_then_shell_radio_off_stops_radio) {
  begin_case(true);
  wifi_provision::toggle_setup();
  fake::advance_ms(kSetupMs);
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  wifi_provision::link_driver().down();
  EXPECT_TRUE(!fake::wifi_started());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
}

// Review case 1: the expire timer task is delayed past the deadline, then
// portal activity arrives. The monotonic deadline wins: the activity must
// not renew an already-expired session for another full window, and the
// late timer callback afterwards is a no-op (one settlement, by deadline).
HOST_TEST(delayed_timer_portal_activity_cannot_renew_expired_setup) {
  begin_case(false);  // AP-only first setup, deadline at kSetupMs
  EXPECT_TRUE(fake::ap_up());
  fake::advance_clock_ms(kSetupMs + 1);  // clock past deadline, timer delayed
  wifi_provision::renew_setup_demand();  // portal activity entry point
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  EXPECT_TRUE(g_last_snapshot.setup.portal_password.empty());
  EXPECT_TRUE(!setup_hold_active(kSetupMs + 1));
  fake::fire_due_timers();  // the delayed callback finally lands
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  fake::advance_ms(kSetupMs);  // a wrongful renewal would still be serving
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
}

// Boundary companion: one millisecond before the deadline portal activity
// still renews (crossing the original deadline serving), and activity
// exactly at the renewed deadline is refused the same way.
HOST_TEST(portal_activity_before_deadline_renews_at_deadline_refused) {
  begin_case(false);
  fake::advance_clock_ms(kSetupMs - 1);
  wifi_provision::renew_setup_demand();
  fake::advance_clock_ms(2);  // 1 ms past the ORIGINAL deadline
  fake::fire_due_timers();    // rearmed timer is not due yet
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::ap_up());
  fake::advance_clock_ms(kSetupMs - 2);  // exactly the renewed deadline
  wifi_provision::renew_setup_demand();
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
}

// Review case 2 (KEY first): at the exact deadline the KEY gesture settles
// expiry first, then applies to the settled state - a fresh entry, exactly
// as when the timer ran first. A stale, already-dispatched expire callback
// landing inside the fresh session must not end it early.
HOST_TEST(key_at_deadline_settles_expiry_first_then_reenters) {
  begin_case(true);
  wifi_provision::toggle_setup();  // enter setup at t=0
  fake::advance_clock_ms(kSetupMs);  // exactly the deadline, timer delayed
  wifi_provision::toggle_setup();    // KEY at the deadline moment
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::ap_up());
  fake::fire_timer_by_name("wifi_setup_expire");  // stale callback
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::ap_up());
  fake::advance_ms(kSetupMs);  // the fresh session's own deadline
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
}

// Review case 2 (timer first): expiry settles and publishes, then KEY
// enters a fresh session - the same final state as KEY-first ordering.
HOST_TEST(timer_at_deadline_then_key_reenters_setup) {
  begin_case(true);
  wifi_provision::toggle_setup();
  fake::advance_ms(kSetupMs);  // expire timer fires first
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  EXPECT_TRUE(!fake::ap_up());
  wifi_provision::toggle_setup();
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::ap_up());
}

// Review case 3: leaving setup asks the SDK to switch APSTA -> STA and the
// SDK refuses. The AP is therefore still serving: the UI must not publish
// "setup closed", the failure must be visible, no online signal may be
// claimed without a station address, and another demand's hold is kept.
// Once the SDK recovers, the same KEY entrance completes the stop retry
// and a further KEY exits cleanly.
HOST_TEST(stop_ap_mode_failure_stays_visible_and_recovers_via_key) {
  begin_case(true);
  wifi_provision::toggle_setup();  // APSTA serving
  const connectivity::HoldId other =
      connectivity::add_hold("operator", connectivity::Need::Online);
  connectivity::hold(other);
  fake::set_wifi_set_mode_fails_to(WIFI_MODE_STA);
  wifi_provision::toggle_setup();  // exit intent; SDK refuses STA switch
  EXPECT_TRUE(fake::ap_up());      // AP really still serving
  EXPECT_TRUE(g_last_snapshot.setup.active);  // UI must not claim it closed
  EXPECT_TRUE(g_last_snapshot.setup.error);
  EXPECT_TRUE(fake::hold_active_at(other, 0));  // other demand untouched
  EXPECT_TRUE(!wifi_provision::link_driver().up(1000));  // no address, no online
  EXPECT_TRUE(!g_last_snapshot.setup.connected);
  fake::set_wifi_set_mode_fails_to(-1);  // SDK recovers
  wifi_provision::toggle_setup();        // retries the pending stop, re-enters
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.error);
  wifi_provision::toggle_setup();  // now exits for real
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::hold_active_at(other, 0));
}

// Review case 4: the first AP start fails - no AP, no station address - so
// link_up must not report up (that put the connectivity shell "online"
// with no interface at all). The Failed page stays terminal until KEY.
HOST_TEST(failed_first_ap_start_link_up_is_not_online) {
  begin_case(true);
  fake::set_wifi_set_mode_fails(true);
  wifi_provision::toggle_setup();  // AP start fails terminally
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(g_last_snapshot.setup.error);
  EXPECT_TRUE(!g_last_snapshot.setup.connected);
  EXPECT_TRUE(!wifi_provision::link_driver().up(1000));
  wifi_provision::link_driver().down();  // shell cleanup after the failed up
  EXPECT_TRUE(g_last_snapshot.setup.error);  // same terminal page
  EXPECT_TRUE(!fake::ap_up());
  fake::set_wifi_set_mode_fails(false);
  wifi_provision::toggle_setup();  // KEY retries through the same entrance
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.error);
}
