#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ota {

// One verified release offer, held on the device. This is the board-side
// authority for installing a release: the settings row and the portal's
// update page both publish here (from a check_latest_release() that
// verified), and installing consumes from here - never from values a
// browser form sends back. A form can carry the generation number and
// nothing else of consequence; everything worth trusting lives in this
// store, put there by the device's own check.
//
// One offer at a time, same generation: publishing a new offer supersedes
// (invalidates) the previous one, and consuming is one-time. An offer
// also expires after kOfferTtlMs, because a check answered days ago is
// not a standing authorisation to reflash whatever it pointed at then.
// Failed, expired, superseded, or consumed offers are all the same to a
// caller: empty. Re-check rather than install on trust.

inline constexpr int64_t kOfferTtlMs = 10 * 60 * 1000;

struct Offer {
  uint64_t generation = 0;
  std::string tag;          // As published, e.g. "v0.2.0".
  std::string asset_name;   // Exact expected asset filename.
  std::string url;          // browser_download_url from the release.
  uint64_t size = 0;        // Published asset size.
  std::string sha256_hex;   // Published SHA-256, bare lowercase hex.
};

// Both entry points begin an epoch before scheduling work or making a request.
// Beginning another check retires the previous epoch and its offer together.
uint64_t begin_check();
void cancel_check(uint64_t epoch);

struct CheckSnapshot {
  std::string status;
  uint64_t offer_generation = 0;
  bool pending = false;
};

// A cancelled or superseded epoch has no snapshot. Only the current pending
// epoch can complete, publishing its status and optional offer together.
std::optional<CheckSnapshot> read_check(uint64_t epoch);
bool complete_check(uint64_t epoch, std::string status, Offer offer = {});

struct ReleaseInfo;
bool complete_release_check(uint64_t epoch, const ReleaseInfo& release,
                            bool include_notes);

// Used by the authenticated portal handlers. The response only carries an
// install token from this request, and the existing form parser supplies the
// exact token for one-time consumption.
CheckSnapshot check_portal_offer(ReleaseInfo (*query)());
Offer consume_portal_offer(std::string_view body);

// Only an exact, unexpired generation can be consumed. Zero names nothing.
Offer consume_offer(uint64_t generation);

}  // namespace ota
