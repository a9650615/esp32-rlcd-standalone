#include "confirm_gate.hpp"

#include "test_support.hpp"

using board::ButtonEvent;
using board::ButtonFilter;
using board::QueuedButtonEvent;
using ui::ConfirmGate;
using ui::ConfirmPress;

namespace {
// A real gesture through the real debounce filter: BOOT down at `down_us`,
// released at `up_us`.
QueuedButtonEvent press_boot(int64_t down_us, int64_t up_us) {
  ButtonFilter filter;
  for (int64_t t = down_us;; t += 10'000) {
    const auto events = filter.sample(false, t < up_us, t);
    if (events.count != 0) return events.events[0];
  }
}
constexpr uint32_t kRequest = 7;
constexpr int64_t kPresented = 5'000'000;
}  // namespace

// Someone turning a page with BOOT when a push arrives. The press is dequeued
// after the prompt's state is, so it used to authorise the flash.
HOST_TEST(boot_pressed_before_the_prompt_is_not_consent) {
  ConfirmGate gate;
  // Pressed and released before anything was on the panel, still queued.
  EXPECT_TRUE(gate.judge(press_boot(4'000'000, 4'200'000), kRequest) ==
              ConfirmPress::Ignore);
  gate.presented(kRequest, kPresented);
  EXPECT_TRUE(gate.judge(press_boot(4'000'000, 4'200'000), kRequest) ==
              ConfirmPress::Ignore);
  // Held down across the moment the prompt appeared.
  EXPECT_TRUE(gate.judge(press_boot(4'900'000, 5'400'000), kRequest) ==
              ConfirmPress::Ignore);
}

HOST_TEST(a_press_begun_after_the_prompt_answers_it) {
  ConfirmGate gate;
  gate.presented(kRequest, kPresented);
  EXPECT_TRUE(gate.judge(press_boot(5'100'000, 5'300'000), kRequest) ==
              ConfirmPress::Accept);
  EXPECT_TRUE(gate.judge({ButtonEvent::Previous, 5'300'000, 5'100'000},
                         kRequest) == ConfirmPress::Reject);
}

// The prompt repaints every second for its countdown. A press spanning a
// repaint is still a press on a prompt that was there when it began.
HOST_TEST(countdown_repaints_do_not_swallow_a_press) {
  ConfirmGate gate;
  gate.presented(kRequest, kPresented);
  gate.presented(kRequest, kPresented + 1'000'000);
  EXPECT_TRUE(gate.judge(press_boot(5'900'000, 6'100'000), kRequest) ==
              ConfirmPress::Accept);
}

HOST_TEST(a_new_request_needs_its_own_prompt_on_the_panel) {
  ConfirmGate gate;
  gate.presented(kRequest, kPresented);
  const auto press = press_boot(5'100'000, 5'300'000);
  EXPECT_TRUE(gate.judge(press, kRequest + 1) == ConfirmPress::Ignore);
  gate.presented(kRequest + 1, 5'200'000);
  EXPECT_TRUE(gate.judge(press, kRequest + 1) == ConfirmPress::Ignore);
}

HOST_TEST(an_undrawn_prompt_or_an_undated_press_authorises_nothing) {
  ConfirmGate gate;
  gate.presented(kRequest, 0);  // render or flush failed
  EXPECT_TRUE(!gate.is_presented(kRequest));
  const auto press = press_boot(5'100'000, 5'300'000);
  EXPECT_TRUE(gate.judge(press, kRequest) == ConfirmPress::Ignore);
  gate.presented(kRequest, kPresented);  // a later tick draws it
  EXPECT_TRUE(gate.is_presented(kRequest));
  EXPECT_TRUE(gate.judge(press, kRequest) == ConfirmPress::Accept);
  EXPECT_TRUE(gate.judge({ButtonEvent::Next, 5'300'000, 0}, kRequest) ==
              ConfirmPress::Ignore);
  EXPECT_TRUE(gate.judge(press, 0) == ConfirmPress::Ignore);
}

HOST_TEST(long_presses_do_not_answer_the_prompt) {
  ConfirmGate gate;
  gate.presented(kRequest, kPresented);
  for (const auto event : {ButtonEvent::OpenMenu, ButtonEvent::EnterSetup}) {
    EXPECT_TRUE(gate.judge({event, 8'000'000, 6'000'000}, kRequest) ==
                ConfirmPress::Ignore);
  }
}
