#include "ota_offer.hpp"

#include "ota_release_trust.hpp"
#include "ota_release.hpp"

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

enum class CheckState { Cancelled, Pending, Complete };

uint64_t g_epoch = 0;
CheckState g_state = CheckState::Cancelled;
std::string g_status;
Offer g_offer;
int64_t g_issued_ms = 0;

int64_t now_ms() { return esp_timer_get_time() / 1000; }

class OfferLock {
 public:
  OfferLock() : mutex_(offer_mutex()) {
    if (mutex_ != nullptr) xSemaphoreTake(mutex_, portMAX_DELAY);
  }
  ~OfferLock() {
    if (mutex_ != nullptr) xSemaphoreGive(mutex_);
  }
  explicit operator bool() const { return mutex_ != nullptr; }
  OfferLock(const OfferLock&) = delete;
  OfferLock& operator=(const OfferLock&) = delete;

 private:
  SemaphoreHandle_t mutex_;
};

bool live_locked(uint64_t generation) {
  return offer_is_live(g_offer.generation, generation, g_issued_ms,
                       now_ms(), kOfferTtlMs);
}

}  // namespace

uint64_t begin_check() {
  const OfferLock lock;
  if (!lock) return 0;
  if (++g_epoch == 0) ++g_epoch;
  g_state = CheckState::Pending;
  g_status.clear();
  g_offer = {};
  return g_epoch;
}

void cancel_check(uint64_t epoch) {
  const OfferLock lock;
  if (!lock || epoch == 0 || epoch != g_epoch) return;
  g_state = CheckState::Cancelled;
  g_status.clear();
  g_offer = {};
}

std::optional<CheckSnapshot> read_check(uint64_t epoch) {
  const OfferLock lock;
  if (!lock || epoch == 0 || epoch != g_epoch ||
      g_state == CheckState::Cancelled) {
    return std::nullopt;
  }
  const bool live = live_locked(epoch);
  if (!live && g_offer.generation == epoch) {
    return CheckSnapshot{"Offer expired; check again."};
  }
  return CheckSnapshot{g_status, live ? epoch : 0,
                       g_state == CheckState::Pending};
}

bool complete_check(uint64_t epoch, std::string status, Offer offer) {
  const OfferLock lock;
  if (!lock || epoch == 0 || epoch != g_epoch ||
      g_state != CheckState::Pending) {
    return false;
  }
  g_state = CheckState::Complete;
  g_status = std::move(status);
  if (!offer.url.empty()) {
    offer.generation = epoch;
    g_offer = std::move(offer);
    g_issued_ms = now_ms();
  }
  return true;
}

bool complete_release_check(uint64_t epoch, const ReleaseInfo& release,
                            bool include_notes) {
  Offer offer;
  std::string status = release.message;
  if (release.ok && release.update_available && release.verified &&
      !release.firmware_url.empty()) {
    offer.tag = release.version;
    offer.asset_name = expected_asset_name(release.version);
    offer.url = release.firmware_url;
    offer.size = release.firmware_size;
    offer.sha256_hex = release.firmware_sha256;
    if (include_notes && !release.notes.empty()) {
      status += " - " + release.notes;
    }
  }
  return complete_check(epoch, std::move(status), std::move(offer));
}

CheckSnapshot check_portal_offer(ReleaseInfo (*query)()) {
  const uint64_t epoch = begin_check();
  if (epoch == 0) return {"Device busy; try again."};
  complete_release_check(epoch, query(), false);
  return read_check(epoch).value_or(CheckSnapshot{"Check superseded; try again."});
}

Offer consume_portal_offer(std::string_view body) {
  uint64_t generation = 0;
  if (!parse_single_generation_field(body, "gen", generation)) return {};
  return consume_offer(generation);
}

Offer consume_offer(uint64_t generation) {
  const OfferLock lock;
  if (!lock || generation == 0 || !live_locked(generation)) return {};
  return std::exchange(g_offer, Offer{});
}

}  // namespace ota
