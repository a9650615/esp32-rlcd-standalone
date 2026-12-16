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
// after a failed install - finds nothing. Every device caller passes
// the generation its own screen displayed: the portal's hidden form
// field, the panel's tracked generation from its own check. (Zero means
// "whatever is current" in the store's own terms; device callers do not
// use it - the panel binding its display is the point.)
//
// A consume naming a superseded generation returns empty and leaves the
// live offer untouched: a stale page must not be able to clear a newer
// offer it never displayed. Only an expired stored offer is dropped on
// a failed consume.
Offer consume_offer(uint64_t generation);

// The current live offer's generation, or 0 when there is none (an
// expired stored offer is dropped as a side effect of asking). For a
// surface that must cancel "the offer as of this fresh check" without
// naming one it published itself: pair with invalidate_offer().
uint64_t current_offer_generation();

// The panel surface's tracked displayed generation: which offer the
// settings screen is currently showing, set when the panel's own check
// publishes (paired with the status line under the publisher's lock),
// read for cancel-on-leave. The portal has no tracker - its page carries
// the generation in the form itself. Tracking lives here, next to the
// store, so the cancel paths (leave the flow, a fresh non-offer answer)
// are bound to exactly the generation this surface displayed and can
// never revoke another surface's newer offer.
void panel_offer_displayed(uint64_t generation);
uint64_t panel_offer_generation();
void panel_offer_cancel();  // invalidate_offer(tracked) + clear tracked

// Drops the offer of exactly `generation` without installing; any other
// generation - including a newer offer published since - is untouched.
// Generation 0 clears nothing. For leaving a flow: an offer made in one
// visit to the menu must not survive into the next as a silent standing
// install, and a newer surface's offer is not this surface's to cancel.
void invalidate_offer(uint64_t generation);

}  // namespace ota
