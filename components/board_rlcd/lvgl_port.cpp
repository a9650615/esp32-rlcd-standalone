#include "lvgl_port.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <lvgl.h>

#include "board_pins.hpp"
#include "display_port.hpp"

namespace board {
namespace {

constexpr char kTag[] = "board_lvgl";
// An upper bound only, so a stuck timer cannot park the task forever; the
// rollback guard's liveness count still advances well inside its window. There
// is no lower bound beyond one tick: the floor of 50 ms this used to carry was
// what made the task wake twenty times a second to find nothing due.
constexpr uint32_t kTaskMaxDelayMs = 1000;
// A pass longer than this was a repaint, not a poll.
constexpr int64_t kHeavyPassUs = 15'000;
constexpr size_t kBufferBytes =
    static_cast<size_t>(kWidth) * static_cast<size_t>(kHeight) * sizeof(uint16_t);

SemaphoreHandle_t lvgl_mutex = nullptr;
lv_display_t* display_handle = nullptr;
uint8_t* buffer_1 = nullptr;
uint8_t* buffer_2 = nullptr;

// Written only by the LVGL task, read by the OTA rollback guard. Relaxed is
// enough: the reader compares two samples taken seconds apart and only cares
// that the value moved, not which pass it landed on.
std::atomic<uint32_t> lvgl_loops{0};
std::atomic<uint32_t> lvgl_busy_ms{0};
std::atomic<uint32_t> lvgl_heavy_passes{0};
std::atomic<bool> g_service_requested{false};
TaskHandle_t g_lvgl_task = nullptr;
lv_timer_t* g_service_timer = nullptr;

// LVGL reads the clock through this instead of being told the time by a
// periodic timer. The timer it replaces fired every 25 ms - 40 wakeups a
// second on a board whose panel changes about once a minute - purely to add a
// constant to LVGL's own counter, and on an idle board that was the shortest
// interval anything asked to be woken at. esp_timer_get_time() is a read of
// the 64-bit system counter, so the value is exactly as accurate on demand as
// it was when pushed, at no standing cost: the wakeup is now caused by the
// work rather than by the bookkeeping about it.
//
// Truncating to 32 bits is what LVGL's own counter did too - lv_tick_inc()
// accumulates into a uint32_t - so the wrap at 49.7 days is not new here, and
// lv_tick_elaps() is written to survive it.
uint32_t lvgl_tick_from_esp_timer() {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

#ifndef NDEBUG
// A copy of what was drawn, in plain raster order - one bit per pixel, rows
// top to bottom, MSB leftmost. The panel's own buffer is in the ST7305's
// packed layout behind two lookup tables, so reconstructing an image from it
// would mean reimplementing the controller's addressing; this is the same
// pixels one step earlier, where they are still in the order a PNG wants.
//
// 15000 bytes in PSRAM, debug builds only. It exists so layout work can be
// looked at instead of inferred from geometry logs.
uint8_t* shadow_buffer = nullptr;

// Incremented when a flush completes the bottom-right corner, i.e. when the
// shadow holds a whole frame rather than part of one. LVGL delivers a
// full-screen redraw in several flushes across several handler passes, so
// "the tick after the render" is not when the picture is finished - reading it
// then gave screenshots two page transitions stale.
std::atomic<uint32_t> frames_flushed{0};

void shadow_set_pixel(int x, int y, bool black) {
  if (shadow_buffer == nullptr) return;
  if (x < 0 || y < 0 || x >= kWidth || y >= kHeight) return;
  const size_t index = static_cast<size_t>(y) * (kWidth / 8) + (x / 8);
  const uint8_t mask = static_cast<uint8_t>(0x80U >> (x % 8));
  if (black) {
    shadow_buffer[index] |= mask;
  } else {
    shadow_buffer[index] &= static_cast<uint8_t>(~mask);
  }
}
#endif

// Accessed only by the LVGL thread while rendering.
uint32_t successful_flushes = 0;
uint32_t failed_flushes = 0;

void flush_display(lv_display_t* display_handle, const lv_area_t* area,
                   uint8_t* color_p) {
  Display& display = board::display();
  // Timing, because the cost of a refresh has never been measured and the
  // audio drops out at roughly the rate one would expect if this blocked for
  // tens of milliseconds. Split convert/transfer: an earlier experiment
  // throttled only the transfer and concluded the display was innocent,
  // which it could not have shown - the conversion below runs either way.
  const int64_t convert_start_us = esp_timer_get_time();
  const uint16_t* pixels = reinterpret_cast<const uint16_t*>(color_p);
  // Converted in horizontal bands with a yield between them, rather than in
  // one pass.
  //
  // The pass reads the whole RGB565 draw buffer - 240 KB - out of PSRAM. That
  // is far larger than the cache the two cores share, so a single sweep
  // evicts everything the other core was using, and the audio output task
  // stalls for as long as the sweep takes. Measured: with the flush running,
  // 74 of 5,632 codec writes were more than 20 ms apart against an 8 ms
  // chunk; with the flush skipped entirely, 1 of 1,152. Same total traffic
  // either way - what matters is that it stops arriving as one 26 ms block
  // the audio path cannot be scheduled inside of.
  const int band = 64;  // rows; ~4 bands for a full frame
  const int width = area->x2 - area->x1 + 1;
  for (int y = area->y1; y <= area->y2; y += band) {
    const int y_end = (y + band - 1 < area->y2) ? (y + band - 1) : area->y2;
    display.write_rgb565_area(
        pixels + static_cast<size_t>(y - area->y1) * width, area->x1, y,
        area->x2, y_end);
    if (y_end < area->y2) vTaskDelay(1);
  }

  // The result used to be dropped here, which is why a panel failing every
  // single refresh was only ever visible as esp_lcd's own one-line complaint
  // with no error code and no context. esp_lcd_panel_io_tx_color() forwards
  // whatever spi_device_queue_trans() returned, and since that call uses
  // portMAX_DELAY it cannot be reporting a full queue - so the code itself is
  // the diagnosis. The heap figures are here because the framebuffer lives in
  // PSRAM while SPI DMA descriptors come from internal RAM, and this failure
  // has so far appeared and vanished with nothing in the firmware changing.
  const int64_t transfer_start_us = esp_timer_get_time();
  const esp_err_t flush_result = display.refresh();
  {
    const int64_t done_us = esp_timer_get_time();
    static int64_t worst_convert_us = 0, worst_transfer_us = 0;
    static uint32_t flushes = 0;
    const int64_t convert_us = transfer_start_us - convert_start_us;
    const int64_t transfer_us = done_us - transfer_start_us;
    if (convert_us > worst_convert_us) worst_convert_us = convert_us;
    if (transfer_us > worst_transfer_us) worst_transfer_us = transfer_us;
    if ((++flushes % 16) == 0) {
      ESP_LOGW(kTag,
               "flush #%u: convert %lld us (worst %lld), transfer %lld us "
               "(worst %lld), area %dx%d",
               static_cast<unsigned>(flushes), convert_us, worst_convert_us,
               transfer_us, worst_transfer_us,
               static_cast<int>(area->x2 - area->x1 + 1),
               static_cast<int>(area->y2 - area->y1 + 1));
    }
  }
  if (flush_result != ESP_OK) {
    ++failed_flushes;
    // Rate limited hard: this fires once per refresh when it fires at all,
    // and 1,392 of 1,455 captured log lines were the unrated version.
    static uint32_t failures = 0;
    if ((failures++ % 64) == 0) {
      ESP_LOGE(kTag,
               "display refresh failed: %s (failure #%u) internal free=%u "
               "largest=%u, dma largest=%u, psram free=%u",
               esp_err_to_name(flush_result), static_cast<unsigned>(failures),
               static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
               static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
               static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA)),
               static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    }
  } else {
    ++successful_flushes;
  }
#ifndef NDEBUG
  if (area->x2 >= kWidth - 1 && area->y2 >= kHeight - 1) {
    frames_flushed.fetch_add(1, std::memory_order_relaxed);
  }
#endif
  lv_display_flush_ready(display_handle);
}

void lvgl_task(void*) {
  uint32_t task_delay_ms = kTaskMaxDelayMs;
  for (;;) {
    if (lvgl_lock(-1)) {
      if (g_service_requested.exchange(false) && g_service_timer != nullptr) {
        lv_timer_ready(g_service_timer);
      }
      const int64_t start_us = esp_timer_get_time();
      task_delay_ms = lv_timer_handler();
      const int64_t spent_us = esp_timer_get_time() - start_us;
      lvgl_unlock();
      lvgl_busy_ms.fetch_add(static_cast<uint32_t>(spent_us / 1000),
                             std::memory_order_relaxed);
      if (spent_us >= kHeavyPassUs) {
        lvgl_heavy_passes.fetch_add(1, std::memory_order_relaxed);
      }
      // Counted after the unlock, so it advances only on a pass that both
      // took the lock and came back out of LVGL - the two things a hung
      // render stops doing.
      lvgl_loops.fetch_add(1, std::memory_order_relaxed);
    }
    if (task_delay_ms > kTaskMaxDelayMs) task_delay_ms = kTaskMaxDelayMs;
    // The delay LVGL asked for, or an early wake from lvgl_wake().
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(task_delay_ms) + 1);
  }
}

void cleanup_lvgl() {
  if (display_handle != nullptr) {
    lv_display_delete(display_handle);
    display_handle = nullptr;
  }
  if (buffer_2 != nullptr) {
    heap_caps_free(buffer_2);
    buffer_2 = nullptr;
  }
  if (buffer_1 != nullptr) {
    heap_caps_free(buffer_1);
    buffer_1 = nullptr;
  }
  if (lvgl_mutex != nullptr) {
    vSemaphoreDelete(lvgl_mutex);
    lvgl_mutex = nullptr;
  }
}

}  // namespace

esp_err_t lvgl_init() {
  if (display_handle != nullptr) {
    return ESP_OK;
  }

  const size_t psram_bytes = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
  const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  ESP_LOGI(kTag, "PSRAM size: %u bytes, free: %u bytes",
           static_cast<unsigned>(psram_bytes),
           static_cast<unsigned>(psram_free));
  if (psram_bytes == 0) {
    ESP_LOGE(kTag, "fatal: LVGL requires PSRAM");
    return ESP_ERR_NOT_FOUND;
  }

  lvgl_mutex = xSemaphoreCreateMutex();
  if (lvgl_mutex == nullptr) {
    ESP_LOGE(kTag, "LVGL mutex allocation failed");
    return ESP_ERR_NO_MEM;
  }

  lv_init();
  display_handle = lv_display_create(kWidth, kHeight);
  if (display_handle == nullptr) {
    ESP_LOGE(kTag, "LVGL display allocation failed");
    cleanup_lvgl();
    return ESP_ERR_NO_MEM;
  }
  lv_display_set_color_format(display_handle, LV_COLOR_FORMAT_RGB565);
  lv_display_set_flush_cb(display_handle, flush_display);

  buffer_1 = static_cast<uint8_t*>(heap_caps_malloc(kBufferBytes, MALLOC_CAP_SPIRAM));
  if (buffer_1 == nullptr) {
    ESP_LOGE(kTag, "LVGL buffer 1 allocation failed (%u bytes)",
             static_cast<unsigned>(kBufferBytes));
    cleanup_lvgl();
    return ESP_ERR_NO_MEM;
  }
  buffer_2 = static_cast<uint8_t*>(heap_caps_malloc(kBufferBytes, MALLOC_CAP_SPIRAM));
  if (buffer_2 == nullptr) {
    ESP_LOGE(kTag, "LVGL buffer 2 allocation failed (%u bytes)",
             static_cast<unsigned>(kBufferBytes));
    cleanup_lvgl();
    return ESP_ERR_NO_MEM;
  }
  ESP_LOGI(kTag, "display buffer allocation: LVGL RGB565 buffers=%u bytes each",
           static_cast<unsigned>(kBufferBytes));

  lv_display_set_buffers(display_handle, buffer_1, buffer_2, kBufferBytes,
                          LV_DISPLAY_RENDER_MODE_FULL);

  // Must come before the task below takes its first lv_timer_handler() pass:
  // until this is set, lv_tick_get() reads the counter nothing increments any
  // more, so every LVGL timer would believe no time had passed.
  lv_tick_set_cb(lvgl_tick_from_esp_timer);

  const BaseType_t task_result = xTaskCreatePinnedToCore(
      lvgl_task, "LVGL", 8 * 1024, nullptr, 5, &g_lvgl_task, 0);
  if (task_result != pdPASS) {
    ESP_LOGE(kTag, "LVGL task creation failed");
    cleanup_lvgl();
    return ESP_ERR_NO_MEM;
  }
  #ifndef NDEBUG
  shadow_buffer = static_cast<uint8_t*>(
      heap_caps_calloc(1, kFramebufferSnapshotBytes, MALLOC_CAP_SPIRAM));
  if (shadow_buffer == nullptr) {
    ESP_LOGW(kTag, "screenshot buffer unavailable; snapshots disabled");
  }
#endif
ESP_LOGI(kTag, "LVGL task created on core 0");
  return ESP_OK;
}

bool lvgl_lock(int timeout_ms) {
  if (lvgl_mutex == nullptr) {
    return false;
  }
  const TickType_t timeout_ticks =
      timeout_ms == -1 ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
  return xSemaphoreTake(lvgl_mutex, timeout_ticks) == pdTRUE;
}

void lvgl_unlock() {
  if (lvgl_mutex != nullptr) {
    (void)xSemaphoreGive(lvgl_mutex);
  }
}

int64_t lvgl_present_now() {
  const uint32_t successes_before = successful_flushes;
  const uint32_t failures_before = failed_flushes;
  lv_refr_now(lv_display_get_default());
  if (successful_flushes == successes_before || failed_flushes != failures_before) {
    return 0;
  }
  return esp_timer_get_time();
}

#ifndef NDEBUG
uint32_t lvgl_frame_count() {
  return frames_flushed.load(std::memory_order_relaxed);
}

bool framebuffer_snapshot(uint8_t* out, size_t length) {
  // Derived from the panel buffer when asked, rather than shadowed on every
  // flush - see Display::read_row_major().
  return board::display().read_row_major(out, length);
}
#endif

void lvgl_wake() {
  g_service_requested.store(true, std::memory_order_relaxed);
  if (g_lvgl_task != nullptr) xTaskNotifyGive(g_lvgl_task);
}

void lvgl_set_service_timer(_lv_timer_t* timer) { g_service_timer = timer; }

LvglBusy lvgl_busy() {
  return {lvgl_busy_ms.load(std::memory_order_relaxed),
          lvgl_heavy_passes.load(std::memory_order_relaxed),
          lvgl_loops.load(std::memory_order_relaxed)};
}

uint32_t lvgl_loop_count() {
  return lvgl_loops.load(std::memory_order_relaxed);
}

}  // namespace board
