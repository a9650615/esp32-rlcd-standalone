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
#include "peer_alive.hpp"
#include "push_preamble.hpp"

#include "esp_wifi.h"  // stub: WIFI_MODE_STA for selective SDK failures

#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <thread>
#include <vector>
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

// The real peer-liveness probe behind the OTA confirm wait, over a socket
// pair: an idle or still-buffered peer is alive, an EOF (orderly shutdown
// or close) is gone, and an inconclusive socket (no fd / bad fd) counts as
// alive so the confirm deadline - not this probe - bounds the wait.
HOST_TEST(ota_peer_alive_over_socketpair) {
  int fds[2] = {-1, -1};
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  wifi_provision::OtaPeerCtx ctx{fds[0]};

  // Peer connected, nothing sent: still there.
  EXPECT_TRUE(wifi_provision::ota_peer_alive(&ctx));
  // Peer sent body bytes that sit unread in the receive buffer (the normal
  // confirm-wait state): the probe drains them into the context stash so
  // it can see past them to the stream's real end - alive, and every byte
  // survives probing in the stash for the handler to write, in order.
  EXPECT_EQ(::send(fds[1], "x", 1, 0), 1);
  EXPECT_TRUE(wifi_provision::ota_peer_alive(&ctx));
  EXPECT_EQ(ctx.drained_len, std::size_t{1});
  EXPECT_EQ(ctx.drained[0], static_cast<uint8_t>('x'));
  EXPECT_TRUE(wifi_provision::ota_peer_alive(&ctx));
  EXPECT_EQ(ctx.drained_len, std::size_t{1});
  // Orderly EOF: peer half-closed its write side and nothing is buffered.
  EXPECT_EQ(::shutdown(fds[1], SHUT_WR), 0);
  EXPECT_TRUE(!wifi_provision::ota_peer_alive(&ctx));
  ::close(fds[1]);
  ::close(fds[0]);

  // Peer fully closed without sending: EOF reads the same way.
  fds[0] = fds[1] = -1;
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  wifi_provision::OtaPeerCtx ctx2{fds[0]};
  ::close(fds[1]);
  EXPECT_TRUE(!wifi_provision::ota_peer_alive(&ctx2));
  ::close(fds[0]);

  // Inconclusive sockets are "still there": the probe must never cancel a
  // confirmation on its own confusion, only on positive proof of loss.
  wifi_provision::OtaPeerCtx no_fd{-1};
  EXPECT_TRUE(wifi_provision::ota_peer_alive(&no_fd));
  EXPECT_TRUE(wifi_provision::ota_peer_alive(nullptr));
  int gone[2] = {-1, -1};
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, gone), 0);
  wifi_provision::OtaPeerCtx bad_fd{gone[0]};
  ::close(gone[0]);
  ::close(gone[1]);
  EXPECT_TRUE(wifi_provision::ota_peer_alive(&bad_fd));
}

// Red case for the hardware disconnect gap: during the confirm wait most
// of the pushed body sits unread in the receive buffer. If the peer then
// goes away (FIN after the buffered bytes), a probe that only peeks at the
// first buffered byte reads "data" forever and never reaches the EOF
// behind it, so the handler stays parked until the confirm deadline. The
// probe must see through the buffered body to the EOF: sent bytes followed
// by an orderly shutdown, nothing read, is "gone".
HOST_TEST(ota_peer_alive_fin_behind_unread_body) {
  int fds[2] = {-1, -1};
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  wifi_provision::OtaPeerCtx ctx{fds[0]};

  const char body[] = "firmware-body-bytes-not-yet-read";
  EXPECT_EQ(::send(fds[1], body, sizeof(body) - 1, 0),
            static_cast<ssize_t>(sizeof(body) - 1));
  EXPECT_EQ(::shutdown(fds[1], SHUT_WR), 0);
  EXPECT_TRUE(!wifi_provision::ota_peer_alive(&ctx));
  // The probe drained through the buffered body to reach the EOF behind
  // it; the bytes are in the stash (the handler discards them on this
  // exit, but nothing was silently lost on the way).
  EXPECT_EQ(ctx.drained_len, std::size_t{sizeof(body) - 1});
  EXPECT_EQ(std::memcmp(ctx.drained, body, sizeof(body) - 1), 0);
  ::close(fds[1]);
  ::close(fds[0]);

  // Same unread bytes without the shutdown: the peer is mid-upload and
  // still there (the bytes themselves must survive probing, see the
  // stash assertions in ota_peer_alive_over_socketpair).
  fds[0] = fds[1] = -1;
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  wifi_provision::OtaPeerCtx ctx2{fds[0]};
  EXPECT_EQ(::send(fds[1], body, sizeof(body) - 1, 0),
            static_cast<ssize_t>(sizeof(body) - 1));
  EXPECT_TRUE(wifi_provision::ota_peer_alive(&ctx2));
  EXPECT_EQ(ctx2.drained_len, std::size_t{sizeof(body) - 1});
  EXPECT_EQ(std::memcmp(ctx2.drained, body, sizeof(body) - 1), 0);
  ::close(fds[1]);
  ::close(fds[0]);
}

// Review red case: a peer flooding during the confirm wait must not be
// able to grow the probe stash without bound (that memory is what the
// LVGL countdown safety gate runs on). Pump 5 MiB through periodic probes;
// the stash must stay under the staged-upload limit, not track the flood.
HOST_TEST(ota_peer_stash_bounded_under_flood) {
  int fds[2] = {-1, -1};
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  wifi_provision::OtaPeerCtx ctx{fds[0]};
  const std::size_t kLimit = 1024 * 1024;
  ctx.drained_limit = kLimit;
  constexpr std::size_t kChunk = 64 * 1024;
  std::vector<uint8_t> chunk(kChunk, 0x5a);
  for (int i = 0; i < 80; ++i) {  // 80 x 64 KiB = 5 MiB
    EXPECT_EQ(::send(fds[1], chunk.data(), kChunk, 0),
              static_cast<ssize_t>(kChunk));
    EXPECT_TRUE(wifi_provision::ota_peer_alive(&ctx));
    EXPECT_TRUE(ctx.drained_len <= kLimit);
  }
  EXPECT_EQ(::shutdown(fds[1], SHUT_WR), 0);
  EXPECT_TRUE(!wifi_provision::ota_peer_alive(&ctx));
  EXPECT_EQ(ctx.drained_len, kLimit);
  EXPECT_TRUE(ctx.protocol_violation());
  ::close(fds[1]);
  ::close(fds[0]);
}

// Pure staging arithmetic (the extracted handler accounting): the limit
// is the declared body past the preamble, saturated, with the partition
// size as absolute ceiling; the remaining subtraction saturates instead
// of underflowing however much a peer sent.
HOST_TEST(ota_upload_stash_limit_and_remaining) {
  using wifi_provision::ota_remaining_after_stash;
  using wifi_provision::ota_upload_stash_limit;
  constexpr std::size_t kSlot = 3 * 1024 * 1024;
  EXPECT_EQ(ota_upload_stash_limit(1000, 112, kSlot), std::size_t{888});
  EXPECT_EQ(ota_upload_stash_limit(100, 112, kSlot), std::size_t{0});
  EXPECT_EQ(ota_upload_stash_limit(5000000, 112, kSlot), kSlot);
  EXPECT_EQ(ota_upload_stash_limit(1000, 112, 0), std::size_t{0});
  EXPECT_EQ(ota_remaining_after_stash(888, 300), std::size_t{588});
  EXPECT_EQ(ota_remaining_after_stash(88, 300), std::size_t{0});
  EXPECT_EQ(ota_remaining_after_stash(0, 300), std::size_t{0});
}

// Content-Length overflow, simulated at the model layer the handler now
// uses: declared 1000 (preamble 112, limit 888), peer sends 3000 body
// bytes and is then accepted. The probe stages 888, counts 3000, flags
// the violation for the handler's reject-before-write exit, and the
// remaining accounting saturates at 0 instead of wrapping.
HOST_TEST(ota_peer_content_length_overflow_rejected) {
  int fds[2] = {-1, -1};
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  wifi_provision::OtaPeerCtx ctx{fds[0]};
  ctx.drained_limit = wifi_provision::ota_upload_stash_limit(1000, 112,
                                                             3 * 1024 * 1024);
  std::vector<uint8_t> chunk(1000, 0x7e);
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(::send(fds[1], chunk.data(), chunk.size(), 0),
              static_cast<ssize_t>(chunk.size()));
    EXPECT_TRUE(wifi_provision::ota_peer_alive(&ctx));
  }
  EXPECT_EQ(ctx.drained_len, std::size_t{888});
  EXPECT_EQ(ctx.drained_total, std::size_t{3000});
  EXPECT_TRUE(ctx.protocol_violation());
  EXPECT_EQ(wifi_provision::ota_remaining_after_stash(888, ctx.drained_len),
            std::size_t{0});
  EXPECT_EQ(::shutdown(fds[1], SHUT_WR), 0);
  EXPECT_TRUE(!wifi_provision::ota_peer_alive(&ctx));
  ::close(fds[1]);
  ::close(fds[0]);
}

// Slow drip across probe slices, plus the pending-merge order the handler
// relies on: bytes appended through append_drained (the httpd pending
// simulation) come first, then probe-drained chunks in arrival order,
// with no byte duplicated or reordered across slices.
HOST_TEST(ota_peer_slow_drip_ordering) {
  int fds[2] = {-1, -1};
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  wifi_provision::OtaPeerCtx ctx{fds[0]};
  const uint8_t head[] = {'H', 'D', 'R'};
  EXPECT_TRUE(ctx.append_drained(head, sizeof(head)));
  const char* pieces[] = {"AAA", "BBBB", "CC", "DDDDD"};
  for (const char* piece : pieces) {
    const std::size_t len = std::strlen(piece);
    EXPECT_EQ(::send(fds[1], piece, len, 0), static_cast<ssize_t>(len));
    EXPECT_TRUE(wifi_provision::ota_peer_alive(&ctx));
  }
  EXPECT_EQ(::shutdown(fds[1], SHUT_WR), 0);
  EXPECT_TRUE(!wifi_provision::ota_peer_alive(&ctx));
  const char expected[] = "HDR" "AAA" "BBBB" "CC" "DDDDD";
  EXPECT_EQ(ctx.drained_len, std::size_t{sizeof(expected) - 1});
  EXPECT_EQ(std::memcmp(ctx.drained, expected, sizeof(expected) - 1), 0);
  EXPECT_EQ(ctx.drained_total, std::size_t{sizeof(expected) - 1});
  EXPECT_TRUE(!ctx.protocol_violation());
  ::close(fds[1]);
  ::close(fds[0]);
}

// Growth past the initial reserve: 96 KiB staged in pieces must survive
// intact (the reserve-doubling path, not just the first 8 KiB).
HOST_TEST(ota_peer_stash_grows_past_8kib) {
  int fds[2] = {-1, -1};
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  wifi_provision::OtaPeerCtx ctx{fds[0]};
  std::vector<uint8_t> chunk(8192);
  for (std::size_t base = 0; base < 96 * 1024; base += chunk.size()) {
    for (std::size_t i = 0; i < chunk.size(); ++i) {
      chunk[i] = static_cast<uint8_t>((base + i) & 0xff);
    }
    EXPECT_EQ(::send(fds[1], chunk.data(), chunk.size(), 0),
              static_cast<ssize_t>(chunk.size()));
    EXPECT_TRUE(wifi_provision::ota_peer_alive(&ctx));
  }
  EXPECT_EQ(ctx.drained_len, std::size_t{96 * 1024});
  EXPECT_EQ(ctx.drained_total, std::size_t{96 * 1024});
  EXPECT_EQ(ctx.drained[8192], static_cast<uint8_t>(8192 & 0xff));
  EXPECT_EQ(ctx.drained[96 * 1024 - 1],
            static_cast<uint8_t>((96 * 1024 - 1) & 0xff));
  ::close(fds[1]);
  ::close(fds[0]);
}

// Allocation failure must consume nothing: a reserve that cannot be
// satisfied leaves the stash empty and the wire bytes still there for
// the next probe.
HOST_TEST(ota_peer_reserve_failure_consumes_nothing) {
  int fds[2] = {-1, -1};
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  wifi_provision::OtaPeerCtx ctx{fds[0]};
  EXPECT_TRUE(!ctx.reserve_drained(std::numeric_limits<std::size_t>::max() / 2));
  EXPECT_EQ(ctx.drained_len, std::size_t{0});
  EXPECT_EQ(::send(fds[1], "z", 1, 0), 1);
  EXPECT_TRUE(wifi_provision::ota_peer_alive(&ctx));
  EXPECT_EQ(ctx.drained_len, std::size_t{1});
  EXPECT_EQ(ctx.drained[0], static_cast<uint8_t>('z'));
  ::close(fds[1]);
  ::close(fds[0]);
}

// RST with body behind it (real TCP loopback; socketpair has no RST):
// the peer sends body bytes then aborts with a zero-linger close. The
// probe must report gone - data-then-reset or reset alone, either way
// the drain loop reaches the hard error instead of parked-on-data.
HOST_TEST(ota_peer_rst_with_body) {
  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  EXPECT_TRUE(listener >= 0);
  if (listener < 0) return;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  EXPECT_EQ(::bind(listener, reinterpret_cast<sockaddr*>(&addr),
                   sizeof(addr)),
            0);
  EXPECT_EQ(::listen(listener, 1), 0);
  socklen_t len = sizeof(addr);
  EXPECT_EQ(::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len),
            0);
  const int peer = ::socket(AF_INET, SOCK_STREAM, 0);
  EXPECT_TRUE(peer >= 0);
  if (peer < 0) { ::close(listener); return; }
  EXPECT_EQ(::connect(peer, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
            0);
  const int accepted = ::accept(listener, nullptr, nullptr);
  EXPECT_TRUE(accepted >= 0);
  if (accepted < 0) { ::close(peer); ::close(listener); return; }
  wifi_provision::OtaPeerCtx ctx{accepted};
  const char body[] = "rst-body-bytes-behind-reset";
  EXPECT_EQ(::send(peer, body, sizeof(body) - 1, 0),
            static_cast<ssize_t>(sizeof(body) - 1));
  linger abortive{};
  abortive.l_onoff = 1;
  abortive.l_linger = 0;
  EXPECT_EQ(::setsockopt(peer, SOL_SOCKET, SO_LINGER, &abortive,
                         sizeof(abortive)),
            0);
  ::close(peer);
  bool gone = false;
  for (int i = 0; i < 200 && !gone; ++i) {
    gone = !wifi_provision::ota_peer_alive(&ctx);
    if (!gone) {
      ::usleep(10 * 1000);
    }
  }
  EXPECT_TRUE(gone);
  EXPECT_TRUE(!wifi_provision::ota_peer_link_lost(ctx));  // the peer reset it
  ::close(accepted);
  ::close(listener);
}

// lwIP aborts every connection when the station loses its address, and the
// reset it sends cannot leave a radio with no association. That is not "the
// peer left": the pusher is still there and has been told nothing.
HOST_TEST(connection_aborted_on_the_board_side_is_not_the_peer_leaving) {
  wifi_provision::OtaPeerCtx ctx;
  EXPECT_TRUE(!wifi_provision::ota_peer_link_lost(ctx));  // still open
  ctx.ended = true;  // orderly close
  EXPECT_TRUE(!wifi_provision::ota_peer_link_lost(ctx));
  ctx.end_errno = ECONNRESET;
  EXPECT_TRUE(!wifi_provision::ota_peer_link_lost(ctx));
  for (const int error : {ECONNABORTED, ENOTCONN, EHOSTUNREACH}) {
    ctx.end_errno = error;
    EXPECT_TRUE(wifi_provision::ota_peer_link_lost(ctx));
  }
}

// Every byte used to restart the clock, so a sender dripping the first 112
// bytes held the only HTTP task and the write permit for over half an hour
// without a prompt ever appearing.
HOST_TEST(push_header_read_is_bounded_in_total_not_per_byte) {
  int64_t now_us = 0;
  uint8_t header[112];
  std::size_t got = 0;
  const auto result = wifi_provision::read_push_preamble(
      header, sizeof(header), got,
      [&](uint8_t* out, std::size_t) {
        now_us += 19'000'000;
        *out = 0xE9;
        return 1;
      },
      [&] { return now_us; });
  EXPECT_TRUE(result == wifi_provision::PreambleRead::TooSlow);
  EXPECT_TRUE(now_us <= 80'000'000);

  got = 0;
  const auto silent = wifi_provision::read_push_preamble(
      header, sizeof(header), got,
      [&](uint8_t*, std::size_t) { now_us += 20'000'000; return -3; },
      [&] { return now_us; });
  EXPECT_TRUE(silent == wifi_provision::PreambleRead::TooSlow);
  const auto closed = wifi_provision::read_push_preamble(
      header, sizeof(header), got, [](uint8_t*, std::size_t) { return 0; },
      [&] { return now_us; });
  EXPECT_TRUE(closed == wifi_provision::PreambleRead::Closed);
  const auto whole = wifi_provision::read_push_preamble(
      header, sizeof(header), got,
      [](uint8_t*, std::size_t want) { return static_cast<int>(want); },
      [&] { return now_us; });
  EXPECT_TRUE(whole == wifi_provision::PreambleRead::Complete);
  EXPECT_EQ(got, sizeof(header));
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

// Round 2 case 1: one event tries the AP->STA switch at most once. Expiry
// (timer path) and a KEY recovery attempt each sent it twice (settlement
// attempt + apply/button retry in the same entrance).
HOST_TEST(sta_switch_attempted_once_per_event_on_expiry_and_key) {
  begin_case(true);
  wifi_provision::toggle_setup();  // enter setup (APSTA)
  fake::set_wifi_set_mode_fails_to(WIFI_MODE_STA);
  int before = fake::wifi_set_mode_attempts_to(WIFI_MODE_STA);
  fake::advance_ms(kSetupMs);  // expiry via the timer entrance
  EXPECT_EQ(fake::wifi_set_mode_attempts_to(WIFI_MODE_STA), before + 1);
  EXPECT_TRUE(fake::ap_up());  // refused: still serving, pending
  before = fake::wifi_set_mode_attempts_to(WIFI_MODE_STA);
  wifi_provision::toggle_setup();  // KEY recovery attempt, still refused
  EXPECT_EQ(fake::wifi_set_mode_attempts_to(WIFI_MODE_STA), before + 1);
  EXPECT_TRUE(fake::ap_up());
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(g_last_snapshot.setup.error);
  fake::set_wifi_set_mode_fails_to(-1);
  wifi_provision::toggle_setup();  // stop succeeds, gesture re-enters
  EXPECT_TRUE(fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.error);
  wifi_provision::toggle_setup();  // clean exit, one more STA switch
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
}

// Round 2 case 2: the 15 s connect deadline is anchored to the attempt.
// Toggling setup out/in every 14 s must not re-arm a fresh 15 s each time.
HOST_TEST(connect_deadline_not_rearmed_by_key_cycles) {
  begin_case(true);  // boots Connecting, connect timer anchored at 15 s
  EXPECT_EQ(fake::timer_expiry_us("wifi_connect_timeout"), 15000000);
  fake::advance_clock_ms(14000);
  wifi_provision::toggle_setup();  // -> SetupAp (timer stopped)
  wifi_provision::toggle_setup();  // -> Connecting again at t=14 s
  EXPECT_EQ(fake::timer_expiry_us("wifi_connect_timeout"), 15000000);
  fake::advance_ms(1000);  // t=15 s: the anchored timeout fires
  EXPECT_TRUE(fake::timer_active("wifi_connect_timeout"));
  EXPECT_EQ(fake::timer_expiry_us("wifi_connect_timeout"), 30000000);
}

// Round 2 case 3: one clock sample per entrance. Two reads straddling the
// deadline made renew refuse the session yet still extend the mirror hold
// (leaking radio demand past the session deadline), here with the expire
// timer arm also failing. With one sample the renewal at 299999 ms is
// consistent (session deadline == hold) and settles at that deadline.
HOST_TEST(renew_samples_clock_once_hold_matches_deadline) {
  begin_case(false);  // AP-only session, deadline 300000
  fake::set_now_us(299999000);
  fake::set_time_step_per_read_us(2000);  // each read returns then +2 ms
  fake::set_timer_start_fails(true);
  wifi_provision::renew_setup_demand();
  fake::set_time_step_per_read_us(0);
  fake::set_timer_start_fails(false);
  fake::set_now_us(300000000);  // first sample was 299999: still serving
  wifi_provision::renew_setup_demand();
  EXPECT_TRUE(fake::ap_up());
  EXPECT_TRUE(g_last_snapshot.setup.active);
  fake::set_now_us(600000000);  // renewed-at-300000 deadline
  wifi_provision::renew_setup_demand();  // settles despite the failed arm
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  EXPECT_TRUE(!setup_hold_active(600000));
}

// Round 2 case 4: a recovery stop completed inside link_up must publish
// the cleared UI in that same entrance, not leave the stale active page.
HOST_TEST(link_up_recovery_publishes_cleared_ui) {
  begin_case(true);
  wifi_provision::toggle_setup();
  fake::set_wifi_set_mode_fails_to(WIFI_MODE_STA);
  wifi_provision::toggle_setup();  // exit refused: pending, page active
  EXPECT_TRUE(g_last_snapshot.setup.active);
  fake::set_wifi_set_mode_fails_to(-1);
  EXPECT_TRUE(!wifi_provision::link_driver().up(1000));  // no address yet
  EXPECT_TRUE(!fake::ap_up());  // AP really stopped by the retry
  EXPECT_TRUE(!g_last_snapshot.setup.active);  // ...and the UI says so now
  EXPECT_TRUE(!g_last_snapshot.setup.error);
}

// Round 2 case 4 companion: expiry settled inside link_up (timer delayed)
// publishes the post-setup UI in that same entrance, not a stale active page.
HOST_TEST(link_up_expiry_publishes_cleared_ui) {
  begin_case(true);
  wifi_provision::toggle_setup();
  fake::advance_clock_ms(kSetupMs);  // deadline due, timer delayed
  wifi_provision::link_driver().up(1000);
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
}

// Round 2 case 5 (down first): a fail-once SDK during link_down's expiry
// settlement gets exactly one attempt in that event; the pending AP and
// the other demand's radio both survive. The next entrance completes the
// stop without switching the radio off under the other hold.
HOST_TEST(link_down_settlement_once_and_keeps_other_hold_radio) {
  begin_case(true);
  wifi_provision::toggle_setup();
  const connectivity::HoldId other =
      connectivity::add_hold("operator", connectivity::Need::Online);
  connectivity::hold(other);
  fake::fail_wifi_set_mode_to_times(WIFI_MODE_STA, 1);
  fake::advance_clock_ms(kSetupMs);  // deadline due, timer delayed
  wifi_provision::link_driver().down();
  EXPECT_TRUE(fake::ap_up());  // one refusal: still serving, pending
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::wifi_started());  // other demand's radio kept
  EXPECT_TRUE(fake::hold_active_at(other, kSetupMs));
  wifi_provision::link_driver().down();  // next entrance: stop completes
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::wifi_started());  // still no radio-off under other hold
  EXPECT_TRUE(fake::hold_active_at(other, kSetupMs));
}

// Round 2 case 5 (timer first): expiry through the timer entrance settles
// identically - one refused attempt, AP still serving and published, radio
// kept for the other demand.
HOST_TEST(timer_expiry_settlement_once_keeps_other_hold_radio) {
  begin_case(true);
  wifi_provision::toggle_setup();
  const connectivity::HoldId other =
      connectivity::add_hold("operator", connectivity::Need::Online);
  connectivity::hold(other);
  fake::fail_wifi_set_mode_to_times(WIFI_MODE_STA, 1);
  const int before = fake::wifi_set_mode_attempts_to(WIFI_MODE_STA);
  fake::advance_ms(kSetupMs);  // timer entrance settles the expiry
  EXPECT_EQ(fake::wifi_set_mode_attempts_to(WIFI_MODE_STA), before + 1);
  EXPECT_TRUE(fake::ap_up());
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(fake::wifi_started());
  EXPECT_TRUE(fake::hold_active_at(other, kSetupMs));
}

// Round 2 case 6a (disconnect races the deadline, handler first): the
// disconnect fact clears the address even when settlement moved the state
// machine out of SetupAp first; no stale-IP promotion to Connected.
HOST_TEST(deadline_disconnect_clears_stale_ip_handler_first) {
  begin_case(true);
  wifi_provision::toggle_setup();
  fake::emit_sta_connected();
  fake::emit_got_ip();  // background APSTA address held
  EXPECT_TRUE(g_last_snapshot.setup.connected);
  fake::advance_clock_ms(kSetupMs + 1);  // deadline passed, timer delayed
  fake::emit_sta_disconnected(201);
  EXPECT_TRUE(!g_last_snapshot.setup.connected);
  EXPECT_TRUE(!fake::ap_up());
}

// Round 2 case 6a (timer first): expiry promotes the held address, then
// the disconnect event must still clear it instead of re-promoting.
HOST_TEST(deadline_disconnect_clears_stale_ip_timer_first) {
  begin_case(true);
  wifi_provision::toggle_setup();
  fake::emit_sta_connected();
  fake::emit_got_ip();
  fake::advance_ms(kSetupMs);  // expiry: address completes Connecting
  EXPECT_TRUE(g_last_snapshot.setup.connected);
  fake::emit_sta_disconnected(201);
  EXPECT_TRUE(!g_last_snapshot.setup.connected);
}

// Round 2 case 6b (semantics pin): in AP-only setup link_up reports the
// demanded AP mode serving (shell failure accounting), while station
// online facts (connected snapshot, wait_for_sta_ip, station_has_ip)
// stay false. connectivity::wait_online is defined by its callers (OTA
// pull / update check / rollback reachability) as station-address-ready,
// never AP-serving.
HOST_TEST(ap_only_up_is_serving_not_station_online) {
  begin_case(false);
  EXPECT_TRUE(wifi_provision::link_driver().up(1000));  // AP serving
  EXPECT_TRUE(!g_last_snapshot.setup.connected);
  EXPECT_TRUE(!wifi_provision::station_has_ip());
  EXPECT_TRUE(!wifi_provision::wait_for_sta_ip(0));
}

// Round 2 case 7a: esp_wifi_stop refused during link_down recovery - the
// radio (and AP) are still up, so the UI must stay on the serving page.
HOST_TEST(stop_refusal_keeps_ui_on_serving_ap) {
  begin_case(true);
  wifi_provision::toggle_setup();
  fake::set_wifi_set_mode_fails_to(WIFI_MODE_STA);
  wifi_provision::toggle_setup();  // pending stop, AP serving
  fake::set_wifi_stop_fails(true);
  wifi_provision::link_driver().down();  // retry fails; radio-off refused
  EXPECT_TRUE(fake::ap_up());
  EXPECT_TRUE(fake::wifi_started());
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(g_last_snapshot.setup.error);
  fake::set_wifi_set_mode_fails_to(-1);
  fake::set_wifi_stop_fails(false);
  wifi_provision::link_driver().down();  // now both succeed
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(!fake::wifi_started());
  EXPECT_TRUE(!g_last_snapshot.setup.active);
}

// Round 2 case 7b: set_config(AP) fails after the mode switch already
// happened (IDF partial start). The mode must be rolled back so the
// published Failed page matches the actual (non-serving) interface.
HOST_TEST(set_config_ap_failure_rolls_back_mode) {
  begin_case(true);  // radio started in STA at boot
  fake::set_wifi_set_config_fails_for(WIFI_IF_AP);
  wifi_provision::toggle_setup();  // AP start: set_mode ok, set_config fails
  EXPECT_TRUE(!fake::ap_up());
  EXPECT_TRUE(fake::wifi_started());  // STA radio itself untouched
  EXPECT_EQ(fake::wifi_mode(), WIFI_MODE_STA);
  EXPECT_TRUE(g_last_snapshot.setup.error);
  EXPECT_TRUE(!g_last_snapshot.setup.connected);
  fake::set_wifi_set_config_fails_for(-1);
  wifi_provision::toggle_setup();  // KEY retries through the same entrance
  EXPECT_TRUE(fake::ap_up());
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(!g_last_snapshot.setup.error);
}

// Round 2 case 7a companion: esp_wifi_stop refused on the generic
// policy-off path - no transition, address fact kept, page stays actual.
HOST_TEST(stop_refusal_generic_down_keeps_connected_state) {
  begin_case(true);
  fake::emit_sta_connected();
  fake::emit_got_ip();
  EXPECT_TRUE(g_last_snapshot.setup.connected);
  fake::set_wifi_stop_fails(true);
  wifi_provision::link_driver().down();
  EXPECT_TRUE(fake::wifi_started());
  EXPECT_TRUE(g_last_snapshot.setup.connected);
  fake::set_wifi_stop_fails(false);
  wifi_provision::link_driver().down();
  EXPECT_TRUE(!fake::wifi_started());
  EXPECT_TRUE(!g_last_snapshot.setup.connected);
}

// Round 3 case 1 (down executes after expiry + GOT_IP): a down() scheduled
// at bring-up timeout lands after the setup expiry settled and the station
// got its address, with another hold still in force. Power-off must
// reconcile with the latest demand/address facts at execution time.
HOST_TEST(scheduled_down_reconciles_after_expiry_and_got_ip) {
  begin_case(true);
  wifi_provision::toggle_setup();
  const connectivity::HoldId other =
      connectivity::add_hold("operator", connectivity::Need::Online);
  connectivity::hold(other);
  fake::advance_clock_ms(kSetupMs + 1);  // expiry due, timer delayed
  fake::emit_sta_connected();
  fake::emit_got_ip();  // settlement + promotion: AP down, station online
  EXPECT_TRUE(g_last_snapshot.setup.connected);
  EXPECT_TRUE(!fake::ap_up());
  wifi_provision::link_driver().down();  // the scheduled down lands now
  EXPECT_TRUE(fake::wifi_started());     // radio kept for the other demand
  EXPECT_TRUE(g_last_snapshot.setup.connected);
  EXPECT_TRUE(fake::hold_active_at(other, kSetupMs + 1));
}

// Round 3 case 1 (timer settled first): expiry already landed via the
// timer; a following down() still must not switch off the other demand.
HOST_TEST(down_after_timer_expiry_keeps_other_hold_radio) {
  begin_case(true);
  wifi_provision::toggle_setup();
  const connectivity::HoldId other =
      connectivity::add_hold("operator", connectivity::Need::Online);
  connectivity::hold(other);
  fake::advance_ms(kSetupMs);  // timer expiry settles, other hold keeps radio
  EXPECT_TRUE(fake::wifi_started());
  EXPECT_TRUE(!fake::ap_up());
  wifi_provision::link_driver().down();
  EXPECT_TRUE(fake::wifi_started());
  EXPECT_TRUE(fake::hold_active_at(other, kSetupMs));
}

// Round 3 case 2: the setup mirror hold expires at the session's single
// absolute deadline - never at sample-time + relative TTL recomputed by
// a second clock read (299999 activity, reads crossing the boundary,
// timer arm refused).
HOST_TEST(setup_hold_expires_at_absolute_session_deadline) {
  begin_case(false);  // deadline 300000
  fake::set_now_us(299999000);
  fake::set_time_step_per_read_us(2000);
  fake::set_timer_start_fails(true);
  wifi_provision::renew_setup_demand();  // accepted at sample 299999
  fake::set_time_step_per_read_us(0);
  fake::set_timer_start_fails(false);
  EXPECT_TRUE(setup_hold_active(599998));
  EXPECT_TRUE(!setup_hold_active(599999));  // the absolute deadline itself
}

// Round 3 case 3: the 15 s connect-timeout callback was already
// dispatched when GOT_IP landed first. The stale callback must not clear
// the valid address or regress Connected to Connecting.
HOST_TEST(stale_connect_timeout_after_got_ip_is_ignored) {
  begin_case(true);  // Connecting, attempt deadline 15000
  fake::advance_clock_ms(15000);  // deadline reached, callback dispatched
  fake::emit_sta_connected();
  fake::emit_got_ip();  // GOT_IP handled first -> Connected
  EXPECT_TRUE(g_last_snapshot.setup.connected);
  const int kicks = fake::wifi_connect_count();
  fake::fire_timer_by_name("wifi_connect_timeout");  // stale callback lands
  EXPECT_TRUE(g_last_snapshot.setup.connected);
  EXPECT_TRUE(!g_last_snapshot.setup.error);
  EXPECT_EQ(fake::wifi_connect_count(), kicks);
}

// Round 2 case 7b companion: set_config(AP) fails AND the rollback switch
// is refused - the AP-mode interface really is up, so the Failed page
// publishes active with no QR; KEY first stops it, then retries the start.
HOST_TEST(set_config_failure_and_rollback_refusal_stays_truthful) {
  begin_case(true);  // radio started in STA at boot
  fake::set_wifi_set_config_fails_for(WIFI_IF_AP);
  fake::set_wifi_set_mode_fails_to(WIFI_MODE_STA);
  wifi_provision::toggle_setup();  // set_mode APSTA ok, config fails, rollback refused
  EXPECT_TRUE(fake::ap_up());  // actually serving (AP-mode interface up)
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(g_last_snapshot.setup.error);
  EXPECT_TRUE(g_last_snapshot.setup.qr_payload.empty());
  fake::set_wifi_set_config_fails_for(-1);
  fake::set_wifi_set_mode_fails_to(-1);
  wifi_provision::toggle_setup();  // stops the leftover interface, retries start
  EXPECT_TRUE(fake::ap_up());
  EXPECT_TRUE(g_last_snapshot.setup.active);
  EXPECT_TRUE(!g_last_snapshot.setup.error);
  EXPECT_TRUE(!g_last_snapshot.setup.qr_payload.empty());
}

// Round 4 case A: the 15 s connect-timeout timer fired and its callback
// was dispatched, but KEY entered Setup and the APSTA station got its
// address before the dispatched callback ran. That callback belongs to
// the superseded Connecting attempt: it must not clear the valid APSTA
// address or kick an extra reconnect.
HOST_TEST(dispatched_timeout_after_setup_entry_and_got_ip_is_ignored) {
  begin_case(true);  // Connecting, attempt deadline 15000 armed
  fake::advance_clock_ms(15000);  // timer fires, callback dispatched
  wifi_provision::toggle_setup();  // KEY first: SetupAp
  fake::emit_sta_connected();
  fake::emit_got_ip();  // APSTA address held in setup
  EXPECT_TRUE(g_last_snapshot.setup.connected);
  const int kicks = fake::wifi_connect_count();
  fake::fire_timer_by_name("wifi_connect_timeout");  // stale callback lands
  EXPECT_TRUE(g_last_snapshot.setup.connected);
  EXPECT_EQ(fake::wifi_connect_count(), kicks);
}

// Round 5: KEY returns to Connecting with 1 ms of the anchored attempt
// left. Arming the 1 ms timer makes it dispatchable immediately; the
// IDF timer task snapshots the armed attempt identity and waits for the
// provision lock while the arming thread is still inside/start-adjacent
// to esp_timer_start_once. That callback is this attempt's genuine
// expiry: it must be counted exactly once (one retry kick), not dropped
// for carrying the pre-arm identity, and not counted twice.
HOST_TEST(genuine_timeout_dispatched_during_arm_is_counted_once) {
  begin_case(true);  // Connecting, attempt deadline 15000 armed
  fake::advance_clock_ms(14999);
  wifi_provision::toggle_setup();  // KEY into SetupAp (timer stopped)
  const int kicks = fake::wifi_connect_count();
  fake::set_dispatch_callback_on_arm(true);
  wifi_provision::toggle_setup();  // KEY back: Connecting, re-arm 1 ms
  fake::join_dispatched_callback();
  EXPECT_EQ(fake::wifi_connect_count(), kicks + 1);  // genuine expiry counted
  EXPECT_TRUE(!g_last_snapshot.setup.connected);
  fake::fire_timer_by_name("wifi_connect_timeout");  // late duplicate fire
  EXPECT_EQ(fake::wifi_connect_count(), kicks + 1);  // still exactly once
}

// The occasional permanent hang of this binary was the fake's, not the
// device code's: a give landing after a blocked take had seen the mutex held
// but before it slept changed the state and notified nobody. The hook puts a
// give exactly there; a give and a take's check-then-sleep must exclude each
// other, so it cannot complete until the taker is really asleep.
HOST_TEST(fake_semaphore_give_cannot_slip_between_check_and_wait) {
  fake::reset();
  fake::set_real_thread_mode(true);
  const SemaphoreHandle_t contended = xSemaphoreCreateMutex();
  const SemaphoreHandle_t other = xSemaphoreCreateMutex();
  EXPECT_EQ(xSemaphoreTake(contended, portMAX_DELAY), pdTRUE);
  EXPECT_EQ(xSemaphoreTake(other, portMAX_DELAY), pdTRUE);

  std::atomic<bool> in_window{false};
  std::atomic<bool> given{false};
  bool slipped = false;
  fake::set_before_semaphore_wait_hook([&] {
    in_window = true;
    for (int i = 0; i < 50 && !given; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    slipped = given;
  });

  std::atomic<bool> taken{false};
  std::thread taker([&] {
    fake::set_current_task(7);
    taken = xSemaphoreTake(contended, portMAX_DELAY) == pdTRUE;
  });
  while (!in_window) std::this_thread::yield();
  xSemaphoreGive(contended);
  given = true;
  // Every give notifies the one shared condition variable, so this second one
  // ends the taker even when the first was lost: a regression reports a
  // failure here instead of hanging the suite.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  xSemaphoreGive(other);
  taker.join();
  fake::set_real_thread_mode(false);
  EXPECT_TRUE(taken);
  EXPECT_TRUE(!slipped);
}
