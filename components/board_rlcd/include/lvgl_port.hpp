#pragma once

#include <cstdint>

#include <esp_err.h>

struct _lv_timer_t;

namespace board {

esp_err_t lvgl_init();
bool lvgl_lock(int timeout_ms = -1);
void lvgl_unlock();

// LVGL thread only. Flush the pending drawing to the panel and return its
// completion time in esp_timer microseconds, or zero on an incomplete refresh.
int64_t lvgl_present_now();

// Monotonic count of completed lv_timer_handler() passes. Sampled twice over
// an interval, this is proof the LVGL task is genuinely turning rather than
// merely existing: it only advances when the task both acquires the lock and
// returns from LVGL, which is exactly the pair that a hung render breaks.
//
// The OTA rollback guard needs this because the task watchdog on this board is
// configured without panic, so a hang produces log noise forever instead of
// the reset that would otherwise trigger a rollback.
uint32_t lvgl_loop_count();

// The LVGL task sleeps for as long as LVGL says nothing is due, and wakes early
// only for this. Anything that changes what the panel should show from outside
// the LVGL thread - a published snapshot, a button event - calls it, from any
// task but not from an interrupt, and the task then runs the UI timer at once
// instead of at its next period. That is what lets the UI timer be slow: the
// period bounds the polling of things that cannot announce themselves (the
// clock minute, a dwell running out), not the latency of things that can.
void lvgl_wake();

// Registers the timer lvgl_wake() makes ready. Called once, from the LVGL
// thread (ui::start holds the lock).
void lvgl_set_service_timer(_lv_timer_t* timer);

// Time the LVGL task has spent inside lv_timer_handler(), and how many passes
// took long enough to be a repaint rather than a poll. The cost of the
// carousel, measured rather than estimated.
struct LvglBusy {
  uint32_t busy_ms;
  uint32_t heavy_passes;
  uint32_t total_passes;
};
LvglBusy lvgl_busy();

#ifndef NDEBUG
// 400x300 at one bit per pixel, rows top to bottom, MSB leftmost, 1 = black.
inline constexpr size_t kFramebufferSnapshotBytes = 400 * 300 / 8;

// Copies the last frame drawn. Debug builds only - this exists so panel layout
// can be looked at rather than inferred from geometry logs, which cannot say
// whether something is ugly, only whether it is out of bounds.
//
// False before the first frame, or if `length` is short.
bool framebuffer_snapshot(uint8_t* out, size_t length);

// Completed whole frames since boot. A full-screen redraw arrives as several
// partial flushes, so this counts only the one that finishes the bottom-right
// corner - wait for it to advance before trusting a snapshot.
uint32_t lvgl_frame_count();
#endif

}  // namespace board
