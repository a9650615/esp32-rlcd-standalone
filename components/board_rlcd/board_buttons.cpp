#include "board_buttons.hpp"

#ifdef ESP_PLATFORM

#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <esp_timer.h>
#include <freertos/task.h>

#include "board_pins.hpp"
#include "lvgl_port.hpp"

namespace board {
namespace {

constexpr char kTag[] = "board_buttons";
constexpr UBaseType_t kQueueLength = 8;
constexpr TickType_t kPollPeriod = pdMS_TO_TICKS(ButtonFilter::kSamplePeriodMs);

StaticQueue_t g_queue_storage;
uint8_t g_queue_buffer[kQueueLength * sizeof(QueuedButtonEvent)];
QueueHandle_t g_queue = nullptr;
ButtonFilter g_filter;
TaskHandle_t g_task = nullptr;

// A button is active-low with a pull-up, so "a button moved" is the pin going
// low, and a level interrupt on low is both what the CPU can be woken by from
// light sleep and what fires again if the pin is already low when it is armed.
// The handler only silences its own pin and wakes the task: the task owns the
// debounce, and a level interrupt left enabled while the button is held would
// fire for as long as it was held.
void IRAM_ATTR button_isr(void* argument) {
  gpio_intr_disable(static_cast<gpio_num_t>(reinterpret_cast<intptr_t>(argument)));
  BaseType_t woken = pdFALSE;
  vTaskNotifyGiveFromISR(g_task, &woken);
  if (woken == pdTRUE) portYIELD_FROM_ISR();
}

void arm_edges() {
  gpio_intr_enable(kKey);
  gpio_intr_enable(kBoot);
}

// Polling every 10 ms for the life of the board woke the CPU a hundred times a
// second to look at two pins nobody was touching, which against a light-sleep
// idle that is otherwise a few wakeups a second was the dominant cost. Now the
// task is asleep until a pin goes low, samples at the same 10 ms while a press
// is being debounced or held (so every timing the filter encodes - the 30 ms
// debounce, the 2 s long press - is unchanged), and goes back to sleep the
// moment the filter says there is nothing left to watch.
void button_poll_task(void*) {
  for (;;) {
    arm_edges();
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    bool delivered = false;
    do {
      const int64_t sampled_us = esp_timer_get_time();
      const ButtonFilter::Events events = g_filter.sample(
          gpio_get_level(kKey) == 0, gpio_get_level(kBoot) == 0, sampled_us);
      for (std::size_t index = 0; index < events.count; ++index) {
        const QueuedButtonEvent& event = events.events[index];
        if (xQueueSend(g_queue, &event, 0) != pdTRUE) {
          ESP_LOGW(kTag, "button event queue full; dropping newest event");
        }
        delivered = true;
      }
      vTaskDelay(kPollPeriod);
    } while (!g_filter.idle());
    // The UI reads the queue from an LVGL timer that no longer ticks fast
    // enough to find the event by luck.
    if (delivered) lvgl_wake();
  }
}

}  // namespace

esp_err_t buttons_start() {
  if (g_queue != nullptr) {
    return ESP_OK;
  }

  g_queue = xQueueCreateStatic(kQueueLength, sizeof(QueuedButtonEvent),
                               g_queue_buffer, &g_queue_storage);
  if (g_queue == nullptr) {
    ESP_LOGE(kTag, "failed to create button event queue");
    return ESP_ERR_NO_MEM;
  }

  gpio_config_t input_config{};
  input_config.intr_type = GPIO_INTR_DISABLE;
  input_config.mode = GPIO_MODE_INPUT;
  // ROM download strap; short-release only; never add pulldown or long-press ownership.
  input_config.pin_bit_mask = (1ULL << kKey) | (1ULL << kBoot);
  input_config.pull_down_en = GPIO_PULLDOWN_DISABLE;
  input_config.pull_up_en = GPIO_PULLUP_ENABLE;
  const esp_err_t gpio_result = gpio_config(&input_config);
  if (gpio_result != ESP_OK) {
    ESP_LOGE(kTag, "button GPIO configuration failed: %s",
             esp_err_to_name(gpio_result));
    g_queue = nullptr;
    return gpio_result;
  }
  if (gpio_set_pull_mode(kKey, GPIO_PULLUP_ONLY) != ESP_OK ||
      gpio_set_pull_mode(kBoot, GPIO_PULLUP_ONLY) != ESP_OK) {
    ESP_LOGE(kTag, "button pull-up configuration failed");
    g_queue = nullptr;
    return ESP_FAIL;
  }

  const BaseType_t task_result =
      xTaskCreate(button_poll_task, "button_poll", 2048, nullptr, 5, &g_task);
  if (task_result != pdPASS) {
    ESP_LOGE(kTag, "failed to start button polling task");
    g_queue = nullptr;
    return ESP_ERR_NO_MEM;
  }
  // Level interrupts on both pins, and light-sleep wakeup on the same level.
  // Installed after the task exists so the first interrupt has someone to wake;
  // the ISR service may already be installed by another component, which is
  // not an error.
  const esp_err_t service = gpio_install_isr_service(0);
  if (service != ESP_OK && service != ESP_ERR_INVALID_STATE) {
    ESP_LOGE(kTag, "gpio ISR service failed: %s", esp_err_to_name(service));
    return service;
  }
  for (const gpio_num_t pin : {kKey, kBoot}) {
    gpio_set_intr_type(pin, GPIO_INTR_LOW_LEVEL);
    gpio_isr_handler_add(pin, &button_isr,
                         reinterpret_cast<void*>(static_cast<intptr_t>(pin)));
    gpio_wakeup_enable(pin, GPIO_INTR_LOW_LEVEL);
  }
  esp_sleep_enable_gpio_wakeup();
  return ESP_OK;
}

QueueHandle_t button_event_queue() { return g_queue; }

}  // namespace board

#endif  // ESP_PLATFORM
