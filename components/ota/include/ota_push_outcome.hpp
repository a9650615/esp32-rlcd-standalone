#pragma once

#include <cstdint>
#include <string>

#include "ota_confirm.hpp"
#include "ota_session.hpp"

namespace ota {

// How the last push's confirmation ended. Kept until reboot and served by
// GET /ota, because the pusher's own connection cannot always carry the
// answer: when Wi-Fi drops during the wait, lwIP aborts it and the pusher is
// left waiting on a connection that no longer exists.
enum class PushOutcome : uint8_t {
  None,
  Accepted,
  Rejected,
  TimedOut,
  // The pusher closed or reset the connection.
  PeerClosed,
  // The connection died on the board's side: Wi-Fi dropped, or the pusher
  // became unreachable.
  LinkLost,
};

struct PushReport {
  PushOutcome outcome = PushOutcome::None;
  uint32_t waited_ms = 0;
  bool reply_sent = false;
};

// Only the HTTP task touches the report, so it needs no lock.
void record_push(const PushReport& report);
PushReport last_push();

// Plain key=value lines. Uptime and the reset reason are there because a
// reboot during the wait looks exactly like silence from outside too.
std::string push_report_text(const PushReport& report, uint64_t uptime_ms,
                             int reset_reason);

PushOutcome push_outcome(ConfirmResult result, bool link_lost);
const char* push_refusal(PushOutcome outcome);
// One log line: outcome, time waited, socket error, whether the 403 went out.
void log_unaccepted_push(const PushReport& report, int socket_error);

// The one way out of the confirm wait without an install. Always attempts the
// 403, a finished connection included: a pusher that only closed its sending
// half is still listening, and on a dead one lwIP fails the send at once.
// `send_refusal` is bool(const char* reason), true when the reply was sent.
template <typename SendRefusal>
void finish_unaccepted_push(ConfirmResult result, bool link_lost,
                            uint32_t waited_ms, int socket_error,
                            SendRefusal&& send_refusal) {
  PushReport report;
  report.outcome = push_outcome(result, link_lost);
  report.waited_ms = waited_ms;
  send_then_release(
      [&] { report.reply_sent = send_refusal(push_refusal(report.outcome)); });
  record_push(report);
  log_unaccepted_push(report, socket_error);
}

}  // namespace ota
