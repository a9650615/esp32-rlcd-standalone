#include "ota_offer.hpp"

#include "ota_release_trust.hpp"

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <utility>

namespace ota {
namespace {

SemaphoreHandle_t offer_mutex() {
  // Function-local static: created once, on first use, under the C++
  // runtime's guard - no separate init call for app_main or the portal
  // to remember, and no lazy-init race between the check task, the LVGL
  // thread, and an HTTP handler all touching the store.
  static SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
  return mutex;
}

Offer g_offer;
int64_t g_issued_ms = 0;
uint64_t g_next_generation = 0;

int64_t now_ms() { return esp_timer_get_time() / 1000; }

// Caller holds the mutex. Expiry is judged here, at the moment of use,
// never cached: an offer read as live and installed minutes later would
// outlive the TTL the check above promises.
bool live_locked(uint64_t wanted_generation) {
  return offer_is_live(g_offer.generation, wanted_generation, g_issued_ms,
                       now_ms(), kOfferTtlMs);
}

void clear_locked() {
  g_offer = Offer{};
  g_issued_ms = 0;
}

}  // namespace

uint64_t publish_offer(Offer offer) {
  const SemaphoreHandle_t mutex = offer_mutex();
  if (mutex == nullptr) return 0;
  xSemaphoreTake(mutex, portMAX_DELAY);
  // Generation 0 is reserved for "no offer" / "any current", so skip it
  // if the counter ever wraps there.
  uint64_t generation = ++g_next_generation;
  if (generation == 0) generation = ++g_next_generation;
  offer.generation = generation;
  g_offer = std::move(offer);
  g_issued_ms = now_ms();
  xSemaphoreGive(mutex);
  return generation;
}

Offer consume_offer(uint64_t generation) {
  const SemaphoreHandle_t mutex = offer_mutex();
  if (mutex == nullptr) return {};
  xSemaphoreTake(mutex, portMAX_DELAY);
  // A zero wanted-generation means "whatever is current". Device callers
  // pass the generation their own screen displayed (the portal form's
  // hidden field, the panel's tracked generation); zero is retained only
  // so the store has one unambiguous "current" spelling.
  const uint64_t wanted = generation == 0 ? g_offer.generation : generation;
  if (live_locked(wanted)) {
    Offer taken = std::move(g_offer);
    clear_locked();
    xSemaphoreGive(mutex);
    return taken;
  }
  // Not consumable by this caller. Two very different reasons, and only
  // one of them may clear the store:
  //
  //   * The stored offer is expired. It is dead whoever asks next, so
  //     drop it now rather than let a later caller resurrect it.
  //   * The stored offer is live but a different generation than the one
  //     asked for - a stale page, an old panel display, a superseded
  //     form. That offer belongs to a newer screen's sequence and must
  //     survive untouched: clearing it here would let any stale surface
  //     silently kill a live offer it never displayed.
  if (g_offer.generation != 0 && !live_locked(g_offer.generation)) {
    clear_locked();
  }
  xSemaphoreGive(mutex);
  return {};
}

uint64_t current_offer_generation() {
  const SemaphoreHandle_t mutex = offer_mutex();
  if (mutex == nullptr) return 0;
  xSemaphoreTake(mutex, portMAX_DELAY);
  uint64_t generation = 0;
  if (live_locked(g_offer.generation)) {
    generation = g_offer.generation;
  } else if (g_offer.generation != 0) {
    clear_locked();  // Expired: judged dead here, dropped here.
  }
  xSemaphoreGive(mutex);
  return generation;
}

namespace {
SemaphoreHandle_t panel_mutex() {
  static SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
  return mutex;
}
uint64_t g_panel_generation = 0;
}  // namespace

void panel_offer_displayed(uint64_t generation) {
  const SemaphoreHandle_t mutex = panel_mutex();
  if (mutex == nullptr) return;
  xSemaphoreTake(mutex, portMAX_DELAY);
  g_panel_generation = generation;
  xSemaphoreGive(mutex);
}

uint64_t panel_offer_generation() {
  const SemaphoreHandle_t mutex = panel_mutex();
  if (mutex == nullptr) return 0;
  xSemaphoreTake(mutex, portMAX_DELAY);
  const uint64_t generation = g_panel_generation;
  xSemaphoreGive(mutex);
  return generation;
}

void panel_offer_cancel() {
  uint64_t generation = 0;
  if (SemaphoreHandle_t mutex = panel_mutex()) {
    xSemaphoreTake(mutex, portMAX_DELAY);
    generation = g_panel_generation;
    g_panel_generation = 0;
    xSemaphoreGive(mutex);
  }
  // Bound by the tracked generation: if the portal (or a newer panel
  // check) has since published, this cancels nothing of theirs.
  if (generation != 0) invalidate_offer(generation);
}

void invalidate_offer(uint64_t generation) {
  // Generation-bound by design: a caller cancels only the offer its own
  // screen published/displayed. Generation 0 names nothing and clears
  // nothing - an unbound clear would let a stale surface kill a newer
  // offer it never saw. (A fresh authoritative "no offer" answer uses
  // invalidate_offer(current_offer_generation()): the bound is read
  // under the same lock discipline, so an offer published after the
  // peek survives.)
  if (generation == 0) return;
  const SemaphoreHandle_t mutex = offer_mutex();
  if (mutex == nullptr) return;
  xSemaphoreTake(mutex, portMAX_DELAY);
  if (g_offer.generation == generation) clear_locked();
  xSemaphoreGive(mutex);
}

}  // namespace ota
