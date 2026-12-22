#pragma once

#include <cstddef>
#include <cstdint>

// When the radio should be on. Pure - no clock, no ESP-IDF, no I/O - so the
// whole policy is host-tested; connectivity.cpp is the thin shell that feeds it
// the time and acts on its decisions.
//
// The model has two kinds of reason to be online, and nothing else:
//
//  - A *source* wants fresh data at a time it names (market, weather, the time
//    sync). When one is due the radio comes up, everything due runs in one
//    batch, and the radio goes down again.
//  - A *hold* is somebody who is using the link right now and says so: the
//    operator's log connection, a firmware upload, an AirPlay session, setup
//    mode. A hold is a statement of state, not an event: setting it twice is
//    setting it once, and releasing one that is not held does nothing. That is
//    deliberate. The previous arrangement saved "what Wi-Fi power save was" on
//    one event and restored it on another, and a second "connected" without a
//    "disconnected" between them overwrote the saved value with the unsaved
//    one - after which light sleep never happened again.
namespace connectivity {

using Ms = uint64_t;
inline constexpr Ms kForever = UINT64_MAX;

// The minimum fetch unit. The radio comes up only on a multiple of this (on the
// board's monotonic clock), so every source that falls due between two ticks
// shares one association instead of each asking for its own: a source due at
// 10:03 and another at 10:07 run together at 10:10. That bounds the number of
// associations per day to the number of ticks, whatever the sources ask for.
// Two things are exempt because a person is waiting: the boot batch, and a
// source made due now with request_run() (the AirPlay switch).
inline constexpr Ms kFetchTickMs = 10 * 60 * 1000;

// What a hold needs from the link.
enum class Need : uint8_t {
  // Reachable: associated, with an address.
  Online,
  // Reachable, and with Wi-Fi modem sleep off as well, for a stream that cannot
  // tolerate the radio dozing between packets.
  Streaming,
};

// After a failed association the next scheduled attempt waits, doubling up to
// a cap, so a router that is off does not get an association attempt - and the
// radio time it costs - every few minutes forever. Holds are never made to wait:
// somebody asked for the link and is standing there.
inline constexpr Ms kLinkBackoffMinMs = 5 * 60 * 1000;
inline constexpr Ms kLinkBackoffMaxMs = 60 * 60 * 1000;

class Policy {
 public:
  static constexpr int kMaxSources = 8;
  static constexpr int kMaxHolds = 12;

  // Registration happens once at startup. Returns an id, or -1 if the table is
  // full. A new source is due immediately: nothing has been fetched yet.
  int add_source(const char* name);
  int add_hold(const char* name, Need need);

  // due_ms is when the source wants fresh data; 0 means now, immediately, and
  // is the only value that is not rounded up to the tick grid. A source has one
  // slot, so a second request from the same source replaces the first rather
  // than queueing behind it - duplicates coalesce by construction.
  void set_due(int source, Ms due_ms);
  // Pushes a source's due time out by delay_ms from now - the common shape,
  // for a source that has just run and knows when it next matters.
  void reschedule(int source, Ms now, Ms delay_ms);
  Ms due(int source) const;
  const char* source_name(int source) const;
  const char* hold_name(int hold) const;
  int source_count() const { return source_count_; }
  int hold_count() const { return hold_count_; }

  // Holds are idempotent and may be called from any task, under the caller's
  // lock (connectivity.cpp serialises them). `until` is when the hold lapses on
  // its own; a longer existing deadline is kept, so a short renewal never
  // shortens a hold that was asked to last.
  void hold(int hold, Ms until);
  // The other way round: ends a live hold no later than `until`. Never extends
  // it and never creates one. For an owner that is finished but whose last
  // bytes still have to leave the board.
  void lapse(int hold, Ms until);
  void release(int hold);
  bool held(int hold, Ms now) const;
  // Whether any hold other than `except` is in force. For a driver ending
  // its own session while other demands may still need the radio: releasing
  // its own hold must not be read as permission to switch the radio off
  // under somebody else's work.
  bool any_held_except(int except, Ms now) const;

  struct Decision {
    // The radio should be up.
    bool link_up = false;
    // Modem sleep should be off (only meaningful while link_up).
    bool streaming = false;
    // Whether this decision is because a source is due (as opposed to holds
    // alone) - the shell uses it to decide whether to run a batch.
    bool batch_due = false;
    // When to ask again if nothing else wakes the shell sooner: the earliest
    // hold lapse or source due time in the future, or kForever.
    Ms wake_ms = kForever;
  };
  Decision decide(Ms now) const;

  // When a source will actually run: its due time rounded up to the next tick,
  // 0 for "immediately", kForever for never.
  Ms runnable_at(int source) const;

  // Sources that should run in this window: every one whose runnable time has
  // come. Returns how many were written.
  int batch(Ms now, int* out, int capacity) const;

  // Association outcome, for the backoff above.
  void link_failed(Ms now);
  void link_ok();

 private:
  struct Source {
    const char* name = nullptr;
    Ms due_ms = 0;
  };
  struct Hold {
    const char* name = nullptr;
    Need need = Need::Online;
    Ms until_ms = 0;  // 0 = not held
    bool active = false;
  };
  Source sources_[kMaxSources];
  Hold holds_[kMaxHolds];
  int source_count_ = 0;
  int hold_count_ = 0;
  Ms due_of(int source) const;
  Ms backoff_until_ms_ = 0;
  int consecutive_failures_ = 0;
};

// How long the shell pauses after a failed bring-up before re-deciding:
// the caller's default pause, capped by the time remaining to the decision's
// next wake (a hold lapse, a source due time, the backoff end). A fixed
// pause longer than that sleeps straight through the wake — a setup expiry
// was ~30 s late exactly that way — so the pause never outlasts the wake.
Ms retry_pause_ms(const Policy::Decision& decision, Ms failed_at,
                  Ms default_pause_ms);

}  // namespace connectivity
