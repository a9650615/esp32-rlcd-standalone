#include "ota_confirm.hpp"

#include <atomic>

#include <esp_log.h>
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

SemaphoreHandle_t g_answered = nullptr;
std::atomic<bool> g_pending{false};
std::atomic<bool> g_accepted{false};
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
                              void* peer_ctx) {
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
  if (g_prompt != nullptr) {
    g_prompt(true, peer, version, remaining_s_for(timeout_ms, 0));
  }
  ESP_LOGW(kTag, "update offered by %s (version %s); waiting for the board",
           peer.c_str(), version.empty() ? "unknown" : version.c_str());

  ConfirmResult result = ConfirmResult::TimedOut;
  if (timeout_ms == 0) {
    // Zero-length window: one poll, as the old single take(0) did.
    if (xSemaphoreTake(g_answered, 0) == pdTRUE) {
      result = g_accepted.load(std::memory_order_acquire)
                   ? ConfirmResult::Accepted
                   : ConfirmResult::Rejected;
    }
  } else {
    // Measure the window on the tick clock, never by counting slices: a
    // take that returns late must still end the wait on time, or every
    // absorbed delay stretches the deadline (the field failure where a
    // 300 s window produced no answer at 420 s).
    const TickType_t start_ticks = xTaskGetTickCount();
    uint32_t next_republish_ms = kRepublishMs;
    while (true) {
      if (xSemaphoreTake(g_answered, pdMS_TO_TICKS(kSliceMs)) == pdTRUE) {
        result = g_accepted.load(std::memory_order_acquire)
                     ? ConfirmResult::Accepted
                     : ConfirmResult::Rejected;
        break;
      }
      const uint32_t elapsed_ms =
          pdTICKS_TO_MS(xTaskGetTickCount() - start_ticks);
      if (elapsed_ms >= timeout_ms) {
        result = ConfirmResult::TimedOut;
        break;
      }
      if (peer_alive != nullptr && !peer_alive(peer_ctx)) {
        result = ConfirmResult::Disconnected;
        break;
      }
      if (elapsed_ms >= next_republish_ms) {
        next_republish_ms += kRepublishMs;
        if (g_prompt != nullptr) {
          g_prompt(true, peer, version,
                   remaining_s_for(timeout_ms, elapsed_ms));
        }
      }
    }
  }

  g_pending.store(false, std::memory_order_release);
  if (g_prompt != nullptr) g_prompt(false, {}, {}, 0);

  switch (result) {
    case ConfirmResult::Accepted:
      ESP_LOGW(kTag, "update offer from %s accepted", peer.c_str());
      break;
    case ConfirmResult::Rejected:
      ESP_LOGW(kTag, "update offer from %s rejected", peer.c_str());
      break;
    case ConfirmResult::Disconnected:
      ESP_LOGW(kTag, "update offer from %s cancelled: peer went away",
               peer.c_str());
      break;
    case ConfirmResult::TimedOut:
      ESP_LOGW(kTag, "update offer from %s timed out unanswered",
               peer.c_str());
      break;
  }
  return result;
}

void answer_confirm(bool accepted) {
  if (!g_pending.load(std::memory_order_acquire) || g_answered == nullptr) {
    return;
  }
  g_accepted.store(accepted, std::memory_order_release);
  xSemaphoreGive(g_answered);
}

}  // namespace ota
