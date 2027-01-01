#include "ota_confirm.hpp"

#include <atomic>
#include <cinttypes>

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace ota {
namespace {

constexpr char kTag[] = "ota";

// The wait runs in 100 ms slices instead of one take for the whole window:
// each slice re-checks the peer probe (so a pusher that has gone away ends
// the wait at once rather than parking the HTTP handler for five minutes)
// and every tenth slice re-publishes the prompt with its countdown, so the
// panel state does not depend on a single publish surviving.
constexpr uint32_t kSliceMs = 100;
constexpr uint32_t kRepublishMs = 1000;
constexpr int64_t kStallUs = 5'000'000;

SemaphoreHandle_t g_answered = nullptr;
std::atomic<bool> g_pending{false};
std::atomic<bool> g_accepted{false};
// The request still waiting for its answer, 0 once it has one or has ended.
std::atomic<uint32_t> g_unanswered{0};
uint32_t g_last_request = 0;  // only the holder of g_pending touches it
ConfirmPromptHandler g_prompt = nullptr;

// Whole seconds of window left at `elapsed_ms`, rounded up: the first
// publish of a 300 s window reads 300, the last full second reads 1.
uint32_t remaining_s_for(uint32_t timeout_ms, uint32_t elapsed_ms) {
  if (elapsed_ms >= timeout_ms) {
    return 0;
  }
  return (timeout_ms - elapsed_ms + 999u) / 1000u;
}

}  // namespace

void set_confirm_prompt_handler(ConfirmPromptHandler handler) {
  g_prompt = handler;
}

bool confirm_pending() { return g_pending.load(std::memory_order_acquire); }

ConfirmResult request_confirm(const std::string& peer,
                              const std::string& version,
                              uint32_t timeout_ms,
                              ConfirmPeerAlive peer_alive,
                              void* peer_ctx,
                              uint32_t* waited_ms) {
  if (g_answered == nullptr) {
    // Binary rather than counting: an answer that arrives with nothing waiting
    // must not be banked and applied to the next request.
    g_answered = xSemaphoreCreateBinary();
    if (g_answered == nullptr) return ConfirmResult::Rejected;
  }
  bool expected = false;
  if (!g_pending.compare_exchange_strong(expected, true)) {
    ESP_LOGW(kTag, "a confirmation is already pending; rejecting %s",
             peer.c_str());
    return ConfirmResult::Rejected;
  }

  // Clear any stale signal before showing the prompt, so a previous timeout
  // that raced with its own answer cannot satisfy this one instantly.
  xSemaphoreTake(g_answered, 0);
  g_accepted.store(false, std::memory_order_release);
  if (++g_last_request == 0) ++g_last_request;
  const uint32_t request = g_last_request;
  g_unanswered.store(request, std::memory_order_release);
  if (g_prompt != nullptr) {
    g_prompt(true, peer, version, remaining_s_for(timeout_ms, 0), request);
  }
  ESP_LOGW(kTag, "update offered by %s (version %s); waiting for the board",
           peer.c_str(), version.empty() ? "unknown" : version.c_str());

  // Measured on esp_timer, the clock every other deadline here uses, and never
  // by counting slices: counting stretches the window by every late slice.
  ConfirmResult result = ConfirmResult::TimedOut;
  const int64_t start_us = esp_timer_get_time();
  int64_t last_us = start_us;
  uint32_t elapsed_ms = 0;
  uint32_t next_republish_ms = kRepublishMs;
  while (true) {
    const bool answered =
        xSemaphoreTake(g_answered, timeout_ms == 0
                                       ? 0
                                       : pdMS_TO_TICKS(kSliceMs)) == pdTRUE;
    const int64_t now_us = esp_timer_get_time();
    elapsed_ms = now_us <= start_us
                     ? 0
                     : static_cast<uint32_t>((now_us - start_us) / 1000);
    // Before any way out of the loop: a stall that crosses the deadline is the
    // one that matters. Covers the whole lap - prompt, probe and take.
    if (now_us - last_us > kStallUs) {
      ESP_LOGW(kTag, "confirm wait stalled for %" PRId64 " ms (elapsed %" PRIu32
               " ms)", (now_us - last_us) / 1000, elapsed_ms);
    }
    last_us = now_us;
    if (answered) {
      result = g_accepted.load(std::memory_order_acquire)
                   ? ConfirmResult::Accepted
                   : ConfirmResult::Rejected;
      break;
    }
    if (elapsed_ms >= timeout_ms) break;
    if (peer_alive != nullptr && !peer_alive(peer_ctx)) {
      result = ConfirmResult::Disconnected;
      break;
    }
    if (elapsed_ms >= next_republish_ms) {
      next_republish_ms += kRepublishMs;
      if (g_prompt != nullptr) {
        g_prompt(true, peer, version, remaining_s_for(timeout_ms, elapsed_ms),
                 request);
      }
    }
  }
  if (waited_ms != nullptr) *waited_ms = elapsed_ms;

  // Logged before the prompt is taken down, so that a publish that never
  // returns cannot hide how the wait ended.
  const char* how = "timed out unanswered";
  switch (result) {
    case ConfirmResult::Accepted: how = "accepted"; break;
    case ConfirmResult::Rejected: how = "rejected"; break;
    case ConfirmResult::Disconnected: how = "cancelled: connection ended"; break;
    case ConfirmResult::TimedOut: break;
  }
  ESP_LOGW(kTag, "update offer from %s %s after %" PRIu32 " ms", peer.c_str(),
           how, elapsed_ms);

  g_unanswered.store(0, std::memory_order_release);
  g_pending.store(false, std::memory_order_release);
  if (g_prompt != nullptr) g_prompt(false, {}, {}, 0, 0);
  return result;
}

void answer_confirm(uint32_t request, bool accepted) {
  // Claiming the request is what makes the first answer final: g_accepted has
  // exactly one writer per request, before the give that publishes it.
  if (request == 0 || !g_unanswered.compare_exchange_strong(request, 0)) return;
  g_accepted.store(accepted, std::memory_order_release);
  xSemaphoreGive(g_answered);
}

}  // namespace ota
