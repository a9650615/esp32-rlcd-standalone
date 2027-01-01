#pragma once

#include <cstdint>

#include <freertos/FreeRTOS.h>

namespace connectivity {

// The connectivity shell's cross-step state. Exactly the facts the task
// loop itself carried between iterations; everything else already lives
// in Policy (failure backoff) or the globals below.
struct ShellState {
  bool online = false;
};

// One iteration of the connectivity task, without its blocking wait:
// decide from the policy at `now`, bring the link up/down as decided
// (reconciling driver facts before any power-off), run a due batch, and
// return how long the caller should block before the next iteration.
// Extracted so the shell can be stepped deterministically from tests
// with a fake driver and clock; connectivity_task is a thin wait loop
// around it.
TickType_t shell_step(ShellState& state, uint64_t now);

}  // namespace connectivity
