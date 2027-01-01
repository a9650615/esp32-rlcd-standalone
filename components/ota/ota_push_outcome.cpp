#include "ota_push_outcome.hpp"

#include <cinttypes>
#include <cstdio>

#include <esp_log.h>

namespace ota {
namespace {

constexpr char kTag[] = "ota";

PushReport g_last_push;

const char* outcome_name(PushOutcome outcome) {
  switch (outcome) {
    case PushOutcome::None: return "none";
    case PushOutcome::Accepted: return "accepted";
    case PushOutcome::Rejected: return "rejected";
    case PushOutcome::TimedOut: return "timed-out";
    case PushOutcome::PeerClosed: return "peer-closed";
    case PushOutcome::LinkLost: return "link-lost";
  }
  return "unknown";
}

}  // namespace

void record_push(const PushReport& report) { g_last_push = report; }
PushReport last_push() { return g_last_push; }

std::string push_report_text(const PushReport& report, uint64_t uptime_ms,
                             int reset_reason) {
  char text[160];
  std::snprintf(text, sizeof(text),
                "last_push=%s\nwaited_ms=%" PRIu32
                "\nreply_sent=%s\nuptime_s=%" PRIu64 "\nreset_reason=%d\n",
                outcome_name(report.outcome), report.waited_ms,
                report.reply_sent ? "yes" : "no", uptime_ms / 1000,
                reset_reason);
  return text;
}

PushOutcome push_outcome(ConfirmResult result, bool link_lost) {
  switch (result) {
    case ConfirmResult::Accepted: return PushOutcome::Accepted;
    case ConfirmResult::Rejected: return PushOutcome::Rejected;
    case ConfirmResult::TimedOut: return PushOutcome::TimedOut;
    case ConfirmResult::Disconnected: break;
  }
  return link_lost ? PushOutcome::LinkLost : PushOutcome::PeerClosed;
}

const char* push_refusal(PushOutcome outcome) {
  switch (outcome) {
    case PushOutcome::Rejected:
      return "Not confirmed on the device: rejected";
    case PushOutcome::TimedOut:
      return "Not confirmed on the device: timed out";
    default:
      return "Not confirmed on the device: connection lost";
  }
}

void log_unaccepted_push(const PushReport& report, int socket_error) {
  ESP_LOGW(kTag, "push not confirmed: %s after %" PRIu32
           " ms, socket error %d, 403 %s",
           outcome_name(report.outcome), report.waited_ms, socket_error,
           report.reply_sent ? "sent" : "NOT sent");
}

}  // namespace ota
