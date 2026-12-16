#pragma once

#include <cstdint>
#include <string>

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

// Atomically replaces any current offer and returns the new generation
// (non-zero, strictly increasing). The caller hands this generation to
// the UI/portal page so a later install request can prove it answers the
// current offer and not a stale page.
uint64_t publish_offer(Offer offer);

// Consumes the current offer if it is still live (and, when `generation`
// is non-zero, is exactly that generation). One-time: a returned offer
// is cleared before this returns, so a second consume - or a consume
// after a failed install - finds nothing. A portal install passes its
// form's generation; the settings row passes 0 ("whatever is current",
// which is itself gated by having just run a check on this device).
Offer consume_offer(uint64_t generation);

// Drops the current offer without installing. For leaving the settings
// flow: an offer made in one visit to the menu must not survive into the
// next as a silent standing install.
void invalidate_offer();

}  // namespace ota
