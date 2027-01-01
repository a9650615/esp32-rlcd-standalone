#pragma once

#include <cstdint>

#include <esp_err.h>

#include "link_policy.hpp"

// The one owner of whether the radio is on.
//
// The board is a battery clock that needs the network for a handful of things a
// day. Wi-Fi is therefore off, and this component is what turns it on: when a
// source declares that it has data due, or when somebody holds the link because
// they are using it. Everything that used to loop on its own timer and wait
// for an address - the weather, market and time providers - is now a source
// registered here, and everything that needs the link while it is working - the
// log stream, a firmware upload, an AirPlay session - is a hold. Nothing else
// brings Wi-Fi up or down.
//
// The policy itself is link_policy.hpp. This file is the shell around it: a
// task, a clock, and the driver that actually touches the radio.
namespace connectivity {

// What the radio layer has to offer. Implemented by wifi_provision and handed
// in at start(), so that every component that needs a hold can depend on this
// one without depending on Wi-Fi.
struct LinkDriver {
  // Brings up the radio mode the current demand needs and waits, bounded,
  // for readiness. True means that demanded mode is serving (failure-
  // accounting for the shell) - NOT necessarily that the station holds an
  // address: AP-only setup serving is up() true with connected() false.
  // Station-online is always the separate connected() fact.
  bool (*up)(uint32_t timeout_ms);
  void (*down)();
  bool (*connected)();
  // Modem sleep off for a stream (true) or back to the idle policy (false).
  // Called only on a change, with the state the policy has decided.
  void (*set_streaming)(bool streaming);
};

// Does one source's work, blocking, and returns how many seconds until the
// source next needs the network (kNever if it never does). The source - the
// owner of the data - knows its own cadence; this component only schedules.
using SourceFn = uint32_t (*)();
inline constexpr uint32_t kNever = UINT32_MAX;

using HoldId = int;

// How long the radio stays up after a batch, with nothing running, so that a
// person with a log client or a firmware push can reach a board that is
// otherwise offline: the board announces itself on schedule and waits briefly
// for whoever is looking. Costs one beacon-listening idle association, about
// the length of a TLS handshake, per batch.
inline constexpr uint32_t kLingerMs = 30'000;
// The window after boot. A reboot is the thing an operator does right before
// pushing firmware or reading a log, and it is also when the rollback guard
// needs the network to prove the new image can reach it.
inline constexpr uint32_t kBootWindowMs = 5 * 60 * 1000;
// Association plus DHCP, with room for a slow access point.
inline constexpr uint32_t kLinkUpTimeoutMs = 25'000;

// Registration: call before start() or from the startup task; thread-safe
// either way. Return -1 if the table is full.
int add_source(const char* name, SourceFn fn);
HoldId add_hold(const char* name, Need need);

// Makes a source due now, for a source whose work depends on something a person
// just changed (the AirPlay switch). The radio comes up for it like any other.
void request_run(int source);

// Takes the task that runs the batches. Call once, with Wi-Fi initialised.
esp_err_t start(const LinkDriver& driver);

// A hold is a statement of state, so every one of these is safe to repeat:
//   hold()      - I need the link until I say otherwise.
//   hold_for()  - I need it for this long; renewing extends, never shortens.
//   release()   - I no longer need it; harmless if I never did.
//   lapse_in()  - I am done, but let it go only after this long.
// hold_for() is what a holder uses when "I no longer need it" might never be
// said, so that a missed release costs a lapse and not a dead battery.
void hold(HoldId id);
void hold_for(HoldId id, uint32_t ms);
// Holds until an absolute monotonic deadline (the caller's own, already
// sampled): the expiry is stored as given, never recomputed as
// now + TTL, so one deadline has exactly one expiry everywhere it is
// mirrored. Policy semantics still apply: renewing never shortens.
void hold_until(HoldId id, uint64_t until_ms);
void lapse_in(HoldId id, uint32_t ms);
void release(HoldId id);
// Whether a hold is currently in force (taken and not yet lapsed/released).
bool hold_active(HoldId id);
// Whether any hold other than `except` is in force. For the link driver
// ending its own session (setup expiry): its hold lapsing must not switch
// the radio off under another operation's demand.
bool any_other_hold_active(HoldId except);

// Blocks until the station holds an address (the driver connected() fact)
// or the timeout passes. Does not bring the link up itself: take a hold
// first. Every caller means network-reachable by the station - an OTA
// pull, an update check, the rollback guard's reachability probe - never
// "an AP is serving", so an AP-only setup must not satisfy this.
bool wait_online(uint32_t timeout_ms);

}  // namespace connectivity
