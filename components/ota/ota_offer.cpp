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
  // A zero wanted-generation means "whatever is current" (settings row).
  const uint64_t wanted = generation == 0 ? g_offer.generation : generation;
  if (!live_locked(wanted)) {
    // Fail closed: whatever is stored is expired, superseded, or not the
    // offer this caller meant. Drop it so it cannot be consumed by a
    // later, looser caller.
    clear_locked();
    xSemaphoreGive(mutex);
    return {};
  }
  Offer taken = std::move(g_offer);
  clear_locked();
  xSemaphoreGive(mutex);
  return taken;
}

void invalidate_offer() {
  const SemaphoreHandle_t mutex = offer_mutex();
  if (mutex == nullptr) return;
  xSemaphoreTake(mutex, portMAX_DELAY);
  clear_locked();
  xSemaphoreGive(mutex);
}

}  // namespace ota
