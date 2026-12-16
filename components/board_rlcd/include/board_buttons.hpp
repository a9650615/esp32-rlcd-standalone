#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#ifdef ESP_PLATFORM

#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#endif  // ESP_PLATFORM

namespace board {

// EnterSetup is a KEY long press, OpenMenu a BOOT long press.
//
// Taking BOOT long presses is safe despite GPIO0 being the download strap: the
// strap is sampled at reset, not while running. The only cost is that a reset
// arriving while BOOT happens to be held lands in the ROM downloader, which a
// power cycle clears.
enum class ButtonEvent : uint8_t { Next, Previous, EnterSetup, OpenMenu };

struct QueuedButtonEvent {
  ButtonEvent event;
  int64_t sampled_us;
  // First active sample in this gesture, including its leading bounce.
  // Zero means the samples cannot establish a reliable start time.
  int64_t pressed_us;
};

// A dependency-free active-low debounce filter. Call sample() once per 10 ms.
class ButtonFilter {
 public:
  static constexpr uint32_t kSamplePeriodMs = 10;
  static constexpr uint32_t kStableThresholdMs = 30;
  static constexpr std::size_t kStableSamples =
      kStableThresholdMs / kSamplePeriodMs;
  static_assert(kStableSamples == 3, "button debounce must remain 30 ms");

  // KEY-only long press: held this long opens/closes Wi-Fi setup mode.
  static constexpr uint32_t kLongPressMs = 2000;
  static constexpr std::size_t kLongPressSamples =
      kLongPressMs / kSamplePeriodMs;
  static_assert(kLongPressSamples == 200, "long press threshold must remain 2000 ms");

  struct Events {
    std::array<QueuedButtonEvent, 2> events{};
    std::size_t count = 0;
  };

  // key_active_low and boot_active_low are true while their pins read low.
  Events sample(bool key_active_low, bool boot_active_low, int64_t sampled_us) {
    Events events;
    const bool clock_valid = sampled_us > 0 && sampled_us >= latest_sample_us_;
    if (clock_valid) latest_sample_us_ = sampled_us;
    update(key_, key_active_low, sampled_us, clock_valid, ButtonEvent::Previous,
           events, key_long_press_fired_);
    update(boot_, boot_active_low, sampled_us, clock_valid, ButtonEvent::Next,
           events, boot_long_press_fired_);

    hold(key_, key_held_samples_, key_long_press_fired_, ButtonEvent::EnterSetup,
         sampled_us, events);
    hold(boot_, boot_held_samples_, boot_long_press_fired_,
         ButtonEvent::OpenMenu, sampled_us, events);
    return events;
  }

  // True when nothing is held and nothing is mid-debounce, so that calling
  // sample() again would change nothing until a pin moves. The polling task
  // sleeps on this: while it is true there is nothing to poll for, and the next
  // sample is worth taking only once an edge says a button moved.
  bool idle() const {
    return !key_.pressed_us && !boot_.pressed_us;
  }

 private:
  struct State {
    bool stable_pressed = false;
    bool raw_pressed = false;
    std::size_t raw_samples = 0;
    std::optional<int64_t> pressed_us;
  };

  // Fires `event` once, on the sample where the hold crosses the threshold,
  // and arms the release suppression so the same press does not also emit its
  // short-press event. Shared by both buttons rather than written twice: the
  // two long presses have to behave identically or the same hold means
  // different things depending on which button it was.
  static void hold(const State& state, std::size_t& held_samples, bool& fired,
                   ButtonEvent event, int64_t sampled_us, Events& events) {
    if (!state.stable_pressed) {
      held_samples = 0;
      return;
    }
    if (held_samples >= kLongPressSamples) return;
    ++held_samples;
    if (held_samples == kLongPressSamples &&
        events.count < events.events.size()) {
      events.events[events.count++] = {event, sampled_us,
                                       state.pressed_us.value_or(0)};
      fired = true;
    }
  }

  static void update(State& state, bool pressed, int64_t sampled_us,
                     bool clock_valid, ButtonEvent event, Events& events,
                     bool& suppress_release) {
    if (pressed != state.raw_pressed) {
      state.raw_pressed = pressed;
      state.raw_samples = 0;
    }
    if (state.raw_samples < kStableSamples) ++state.raw_samples;

    // Keep the earliest low through bounce. Only a stable release ends the
    // gesture, even if the press itself never reached the debounce threshold.
    if (!clock_valid && (pressed || state.pressed_us)) {
      state.pressed_us = 0;
    } else if (pressed && !state.pressed_us) {
      state.pressed_us = sampled_us;
    }
    if (state.raw_samples < kStableSamples) return;

    if (!pressed) {
      if (state.stable_pressed && !suppress_release &&
          events.count < events.events.size()) {
        events.events[events.count++] = {event, sampled_us,
                                         state.pressed_us.value_or(0)};
      }
      suppress_release = false;
      state.pressed_us.reset();
    }
    state.stable_pressed = pressed;
  }

  State key_;
  State boot_;
  int64_t latest_sample_us_ = 0;
  std::size_t key_held_samples_ = 0;
  std::size_t boot_held_samples_ = 0;
  bool key_long_press_fired_ = false;
  bool boot_long_press_fired_ = false;
};

#ifdef ESP_PLATFORM
// Initializes the input pins and starts the task that samples them. It samples
// every 10 ms while a button is down or settling and not at all otherwise: an
// edge wakes it, including from light sleep. Call only after
// PSRAM, display, and LVGL startup has completed.
esp_err_t buttons_start();
QueueHandle_t button_event_queue();

#endif  // ESP_PLATFORM

}  // namespace board
