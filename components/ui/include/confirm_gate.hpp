#pragma once

#include <cstdint>

#include "board_buttons.hpp"

namespace ui {

enum class ConfirmPress : uint8_t { Ignore, Accept, Reject };

// Decides whether a button press answers the update prompt. BOOT there is the
// only authorisation a LAN push gets, and it is also the button that turns
// pages, so a press counts only if it *began* after this request's prompt was
// on the panel. Anything older - still queued, or held down while the prompt
// appeared - was meant for whatever was on the screen before.
class ConfirmGate {
 public:
  // `at_us` is when the prompt's transfer to the panel completed, zero if it
  // failed. Only the first successful one counts: the countdown repaints every
  // second and must not disown a press already under way.
  void presented(uint32_t request, int64_t at_us) {
    if (is_presented(request)) return;
    request_ = request;
    presented_us_ = at_us;
  }

  bool is_presented(uint32_t request) const {
    return request != 0 && request == request_ && presented_us_ > 0;
  }

  // A press whose start could not be established (pressed_us 0) fails the same
  // comparison and is ignored.
  ConfirmPress judge(const board::QueuedButtonEvent& press,
                     uint32_t request) const {
    if (!is_presented(request) || press.pressed_us <= presented_us_) {
      return ConfirmPress::Ignore;
    }
    switch (press.event) {
      case board::ButtonEvent::Next: return ConfirmPress::Accept;
      case board::ButtonEvent::Previous: return ConfirmPress::Reject;
      default: return ConfirmPress::Ignore;
    }
  }

 private:
  uint32_t request_ = 0;
  int64_t presented_us_ = 0;
};

}  // namespace ui
