#include "link_policy.hpp"

#include <algorithm>

namespace connectivity {

int Policy::add_source(const char* name) {
  if (source_count_ >= kMaxSources) return -1;
  sources_[source_count_].name = name;
  sources_[source_count_].due_ms = 0;
  return source_count_++;
}

int Policy::add_hold(const char* name, Need need) {
  if (hold_count_ >= kMaxHolds) return -1;
  holds_[hold_count_].name = name;
  holds_[hold_count_].need = need;
  return hold_count_++;
}

void Policy::set_due(int source, Ms due_ms) {
  if (source >= 0 && source < source_count_) sources_[source].due_ms = due_ms;
}

void Policy::reschedule(int source, Ms now, Ms delay_ms) {
  // Saturating: a source that never needs the network again says kForever.
  const Ms due = delay_ms >= kForever - now ? kForever : now + delay_ms;
  set_due(source, due);
}

Ms Policy::runnable_at(int source) const {
  const Ms due = due_of(source);
  if (due == kForever || due == 0) return due;
  const Ms rounded = (due + kFetchTickMs - 1) / kFetchTickMs * kFetchTickMs;
  return rounded < due ? kForever : rounded;  // overflow guard
}

Ms Policy::due_of(int source) const {
  return source >= 0 && source < source_count_ ? sources_[source].due_ms
                                               : kForever;
}

Ms Policy::due(int source) const {
  return source >= 0 && source < source_count_ ? sources_[source].due_ms
                                               : kForever;
}

const char* Policy::source_name(int source) const {
  return source >= 0 && source < source_count_ ? sources_[source].name : "?";
}

const char* Policy::hold_name(int hold) const {
  return hold >= 0 && hold < hold_count_ ? holds_[hold].name : "?";
}

void Policy::hold(int hold, Ms until) {
  if (hold < 0 || hold >= hold_count_) return;
  Hold& h = holds_[hold];
  // A renewal never shortens: a hold taken "until released" survives a timed
  // heartbeat from the same owner.
  h.until_ms = h.active ? std::max(h.until_ms, until) : until;
  h.active = true;
}

void Policy::lapse(int hold, Ms until) {
  if (hold < 0 || hold >= hold_count_ || !holds_[hold].active) return;
  holds_[hold].until_ms = std::min(holds_[hold].until_ms, until);
}

void Policy::release(int hold) {
  if (hold < 0 || hold >= hold_count_) return;
  holds_[hold].active = false;
  holds_[hold].until_ms = 0;
}

bool Policy::held(int hold, Ms now) const {
  if (hold < 0 || hold >= hold_count_) return false;
  const Hold& h = holds_[hold];
  return h.active && h.until_ms > now;
}

bool Policy::any_held_except(int except, Ms now) const {
  for (int i = 0; i < hold_count_; ++i) {
    if (i != except && held(i, now)) return true;
  }
  return false;
}

Policy::Decision Policy::decide(Ms now) const {
  Decision d;
  Ms wake = kForever;
  bool any_hold = false;
  for (int i = 0; i < hold_count_; ++i) {
    if (!held(i, now)) continue;
    any_hold = true;
    if (holds_[i].need == Need::Streaming) d.streaming = true;
    // Only timed holds wake us; "until released" ones wake us by being
    // released.
    if (holds_[i].until_ms != kForever) wake = std::min(wake, holds_[i].until_ms);
  }
  bool any_due = false;
  for (int i = 0; i < source_count_; ++i) {
    const Ms due = runnable_at(i);
    if (due == kForever) continue;
    if (due <= now) {
      any_due = true;
    } else {
      wake = std::min(wake, due);
    }
  }
  // A batch is held back by the association backoff; a hold never is.
  const bool backed_off = now < backoff_until_ms_;
  d.batch_due = any_due && !backed_off;
  d.link_up = any_hold || d.batch_due;
  if (any_due && backed_off) wake = std::min(wake, backoff_until_ms_);
  d.wake_ms = wake;
  return d;
}

int Policy::batch(Ms now, int* out, int capacity) const {
  int n = 0;
  for (int i = 0; i < source_count_ && n < capacity; ++i) {
    const Ms at = runnable_at(i);
    if (at != kForever && at <= now) out[n++] = i;
  }
  return n;
}

void Policy::link_failed(Ms now) {
  ++consecutive_failures_;
  Ms backoff = kLinkBackoffMinMs;
  for (int i = 1; i < consecutive_failures_ && backoff < kLinkBackoffMaxMs; ++i) {
    backoff *= 2;
  }
  backoff_until_ms_ = now + std::min(backoff, kLinkBackoffMaxMs);
}

void Policy::link_ok() {
  consecutive_failures_ = 0;
  backoff_until_ms_ = 0;
}

Ms retry_pause_ms(const Policy::Decision& decision, Ms failed_at,
                  Ms default_pause_ms) {
  if (decision.wake_ms == kForever || decision.wake_ms <= failed_at) {
    return decision.wake_ms == kForever ? default_pause_ms : 0;
  }
  return std::min(default_pause_ms, decision.wake_ms - failed_at);
}

}  // namespace connectivity
