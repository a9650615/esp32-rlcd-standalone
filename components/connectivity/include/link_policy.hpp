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

// A source that comes due within this much of a batch rides along rather than
// forcing the radio up again a few minutes later. Bounds the number of
// associations per day, which is what each one costs.
inline constexpr Ms kBatchSlackMs = 10 * 60 * 1000;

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
  void release(int hold);
  bool held(int hold, Ms now) const;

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

  // Sources that should run in this window: those due now, plus those due
  // within kBatchSlackMs. Returns how many were written.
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
  Ms backoff_until_ms_ = 0;
  int consecutive_failures_ = 0;
};

}  // namespace connectivity
