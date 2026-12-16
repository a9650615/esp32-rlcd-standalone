#include "connectivity.hpp"

#include <cstddef>
#include <cstdio>

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace connectivity {
namespace {

constexpr char kTag[] = "connectivity";
constexpr EventBits_t kOnlineBit = 1U << 0;
constexpr uint32_t kBatchTimeoutMs = 3 * 60 * 1000;

Policy g_policy;
SourceFn g_source_fn[Policy::kMaxSources] = {};
LinkDriver g_driver{};
SemaphoreHandle_t g_mutex = nullptr;
EventGroupHandle_t g_events = nullptr;
TaskHandle_t g_task = nullptr;
HoldId g_boot_hold = -1;
HoldId g_linger_hold = -1;
bool g_streaming_applied = false;

SemaphoreHandle_t mutex() {
  // Created on first use rather than in start(): holds are registered by
  // components that initialise before this one is started.
  static StaticSemaphore_t storage;
  if (g_mutex == nullptr) g_mutex = xSemaphoreCreateMutexStatic(&storage);
  return g_mutex;
}

struct Lock {
  Lock() { xSemaphoreTake(mutex(), portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(mutex()); }
};

Ms now_ms() { return static_cast<Ms>(esp_timer_get_time() / 1000); }

void wake_task() {
  if (g_task != nullptr) xTaskNotifyGive(g_task);
}

// Describes why the link is up, for the log: the reason a radio came on is the
// first thing anybody asks when the battery is short.
void describe_reasons(Ms now, char* out, size_t size) {
  size_t used = 0;
  out[0] = 0;
  auto add = [&](const char* kind, const char* name) {
    if (used + 2 >= size) return;
    used += std::snprintf(out + used, size - used, "%s%s:%s", used ? " " : "",
                          kind, name);
  };
  for (int i = 0; i < g_policy.hold_count(); ++i) {
    if (g_policy.held(i, now)) add("hold", g_policy.hold_name(i));
  }
  for (int i = 0; i < g_policy.source_count(); ++i) {
    if (g_policy.due(i) <= now) add("due", g_policy.source_name(i));
  }
}

uint32_t wait_ticks(Ms wake, Ms now) {
  if (wake == kForever) return portMAX_DELAY;
  const Ms delta = wake > now ? wake - now : 0;
  // Capped well below the tick counter's range; the loop re-decides on wake.
  const Ms capped = delta > 6ULL * 3600 * 1000 ? 6ULL * 3600 * 1000 : delta;
  return pdMS_TO_TICKS(capped) + 1;
}

struct Batch {
  int ids[Policy::kMaxSources];
  int count = 0;
};
// Its own signal, not this task's notification: holds notify the task to wake
// it, and a hold taken mid-batch must not be mistaken for the batch finishing.
SemaphoreHandle_t g_batch_done = nullptr;

void run_sources(const Batch& batch) {
  for (int k = 0; k < batch.count; ++k) {
    const int id = batch.ids[k];
    const int64_t start = esp_timer_get_time();
    const uint32_t next_s = g_source_fn[id] != nullptr ? g_source_fn[id]() : kNever;
    const Ms finished = now_ms();
    {
      Lock lock;
      g_policy.reschedule(id, finished,
                          next_s == kNever ? kForever
                                           : static_cast<Ms>(next_s) * 1000);
    }
    ESP_LOGI(kTag, "source %s ran %lld ms, next in %s%u s",
             g_policy.source_name(id),
             static_cast<long long>((esp_timer_get_time() - start) / 1000),
             next_s == kNever ? "never/" : "", next_s == kNever ? 0u : next_s);
  }
}

// The sources run on a task of their own, created for the batch and gone when
// it is done, because they need a stack the radio task cannot afford: the
// weather source puts an 8 KiB buffer on it and the TLS handshake and JSON parse
// sit on top, which only fits in PSRAM. A task with its stack in PSRAM may not
// touch flash (the flash driver turns the cache off, and that stack is behind
// it), so nothing a source does may write NVS or the like - and the radio, whose
// start can store PHY calibration in NVS, must not run there either. That
// division is why there are two tasks: this one stays in internal RAM and owns
// the radio; the sources get the big, flash-free stack.
void batch_worker(void* argument) {
  Batch* batch = static_cast<Batch*>(argument);
  run_sources(*batch);
  xSemaphoreGive(g_batch_done);
  vTaskDeleteWithCaps(nullptr);
}

void run_batch(Ms now) {
  static Batch batch;  // one batch at a time, and this task waits for it
  {
    Lock lock;
    batch.count = g_policy.batch(now, batch.ids, Policy::kMaxSources);
  }
  xSemaphoreTake(g_batch_done, 0);  // drop a stale signal from an abandoned batch
  TaskHandle_t worker = nullptr;
  if (xTaskCreateWithCaps(&batch_worker, "net_batch", 16384, &batch,
                          tskIDLE_PRIORITY + 1, &worker,
                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
    ESP_LOGE(kTag, "could not start the batch worker; trying again later");
    Lock lock;
    for (int k = 0; k < batch.count; ++k) {
      g_policy.reschedule(batch.ids[k], now_ms(), 60'000);
    }
    return;
  }
  // Bounded: a source that hangs would otherwise keep the radio up for good.
  if (xSemaphoreTake(g_batch_done, pdMS_TO_TICKS(kBatchTimeoutMs)) != pdTRUE) {
    ESP_LOGE(kTag, "batch did not finish in %u s; abandoning it",
             static_cast<unsigned>(kBatchTimeoutMs / 1000));
    vTaskDeleteWithCaps(worker);
    Lock lock;
    for (int k = 0; k < batch.count; ++k) {
      g_policy.reschedule(batch.ids[k], now_ms(), 5 * 60'000);
    }
  }
}

void connectivity_task(void*) {
  bool online = false;
  for (;;) {
    const Ms now = now_ms();
    Policy::Decision d;
    char reasons[96];
    {
      Lock lock;
      d = g_policy.decide(now);
      describe_reasons(now, reasons, sizeof(reasons));
    }

    if (!d.link_up) {
      // Always asked, whatever this task believes: down() is idempotent, and a
      // link that was left half-up by a failed attempt has to be put away too.
      const bool was_up = online || g_driver.connected();
      g_driver.down();
      xEventGroupClearBits(g_events, kOnlineBit);
      online = false;
      g_streaming_applied = false;
      if (was_up) ESP_LOGI(kTag, "radio off");
      ulTaskNotifyTake(pdTRUE, wait_ticks(d.wake_ms, now));
      continue;
    }

    if (!g_driver.connected()) {
      online = false;
      xEventGroupClearBits(g_events, kOnlineBit);
      ESP_LOGI(kTag, "radio on (%s)", reasons);
      if (!g_driver.up(kLinkUpTimeoutMs)) {
        const Ms failed_at = now_ms();
        {
          Lock lock;
          g_policy.link_failed(failed_at);
        }
        // A batch due when the link would not come up has nothing to run; try
        // again after the backoff. Holds are retried after a short pause —
        // but never past the next policy wake: a fixed pause slept through
        // a hold lapse and made a setup expiry ~30 s late.
        ESP_LOGW(kTag, "link did not come up; backing off");
        g_driver.down();
        const Ms pause_ms =
            retry_pause_ms(d, failed_at, d.batch_due ? 1000 : 30'000);
        ulTaskNotifyTake(pdTRUE,
                         pdMS_TO_TICKS(static_cast<uint32_t>(pause_ms)) + 1);
        continue;
      }
      {
        Lock lock;
        g_policy.link_ok();
      }
      if (!g_driver.connected()) {
        // The demanded mode is serving but the station holds no address
        // (AP-only setup): up() cleared the failure accounting, yet
        // "online" for wait_online callers and source batches means
        // station-reachable. Stay off the online bit and off batches
        // until a policy wake (hold lapse/renewal) re-decides.
        ulTaskNotifyTake(pdTRUE, wait_ticks(d.wake_ms, now_ms()));
        continue;
      }
    }
    online = true;
    xEventGroupSetBits(g_events, kOnlineBit);

    if (d.streaming != g_streaming_applied && g_driver.set_streaming != nullptr) {
      g_driver.set_streaming(d.streaming);
      g_streaming_applied = d.streaming;
      ESP_LOGI(kTag, "modem sleep %s", d.streaming ? "off (streaming)" : "on");
    }

    if (d.batch_due) {
      run_batch(now);
      {
        Lock lock;
        g_policy.hold(g_linger_hold, now_ms() + kLingerMs);
      }
      continue;
    }
    ulTaskNotifyTake(pdTRUE, wait_ticks(d.wake_ms, now));
  }
}

}  // namespace

int add_source(const char* name, SourceFn fn) {
  Lock lock;
  const int id = g_policy.add_source(name);
  if (id >= 0) g_source_fn[id] = fn;
  wake_task();
  return id;
}

HoldId add_hold(const char* name, Need need) {
  Lock lock;
  return g_policy.add_hold(name, need);
}

void request_run(int source) {
  {
    Lock lock;
    g_policy.set_due(source, 0);
  }
  wake_task();
}

esp_err_t start(const LinkDriver& driver) {
  if (g_task != nullptr) return ESP_OK;
  g_driver = driver;
  g_events = xEventGroupCreate();
  g_batch_done = xSemaphoreCreateBinary();
  if (g_events == nullptr || g_batch_done == nullptr) return ESP_ERR_NO_MEM;
  {
    Lock lock;
    g_boot_hold = g_policy.add_hold("boot", Need::Online);
    g_linger_hold = g_policy.add_hold("linger", Need::Online);
    g_policy.hold(g_boot_hold, now_ms() + kBootWindowMs);
  }
  // Internal RAM: this task owns the radio, and starting it can store PHY
  // calibration in NVS, which a task with its stack in PSRAM may not do. The
  // sources get a PSRAM stack of their own per batch - see run_batch().
  if (xTaskCreate(&connectivity_task, "connectivity", 6144, nullptr,
                  tskIDLE_PRIORITY + 1, &g_task) != pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}

void hold(HoldId id) {
  {
    Lock lock;
    g_policy.hold(id, kForever);
  }
  wake_task();
}

void hold_for(HoldId id, uint32_t ms) {
  {
    Lock lock;
    g_policy.hold(id, now_ms() + ms);
  }
  wake_task();
}

void release(HoldId id) {
  {
    Lock lock;
    g_policy.release(id);
  }
  wake_task();
}

bool hold_active(HoldId id) {
  Lock lock;
  return g_policy.held(id, now_ms());
}

bool any_other_hold_active(HoldId except) {
  Lock lock;
  return g_policy.any_held_except(except, now_ms());
}

bool wait_online(uint32_t timeout_ms) {
  if (g_events == nullptr) return false;
  return (xEventGroupWaitBits(g_events, kOnlineBit, pdFALSE, pdTRUE,
                              pdMS_TO_TICKS(timeout_ms)) &
          kOnlineBit) != 0;
}

}  // namespace connectivity
