#include "connectivity.hpp"

#include "internal.hpp"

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
// Generation of the online bit, bumped under Lock on every shell publish
// or clear - the shell is the bit's only writer. wait_online snapshots it
// and may clear a stale bit only while the generation is unchanged: a
// bit republished since (the station dropped and recovered and the shell
// stepped meanwhile) is a fresh notification, and clearing it would
// answer false for a live link.
uint64_t g_online_generation = 0;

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

void set_online_bit() {
  Lock lock;
  ++g_online_generation;
  xEventGroupSetBits(g_events, kOnlineBit);
}

void clear_online_bit() {
  Lock lock;
  ++g_online_generation;
  xEventGroupClearBits(g_events, kOnlineBit);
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

}  // namespace

TickType_t shell_step(ShellState& state, uint64_t now_value) {
  const Ms now = now_value;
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
    // (The driver reconciles latest demand/address facts inside down()
    // itself, so a demand that landed after this decide is not switched off.)
    const bool was_up = state.online || g_driver.connected();
    g_driver.down();
    clear_online_bit();
    state.online = false;
    g_streaming_applied = false;
    if (was_up) ESP_LOGI(kTag, "radio off");
    return wait_ticks(d.wake_ms, now);
  }

  if (!g_driver.connected()) {
    state.online = false;
    clear_online_bit();
    ESP_LOGI(kTag, "radio on (%s)", reasons);
    if (!g_driver.up(kLinkUpTimeoutMs) && !g_driver.connected()) {
      // Reconciled before any power-off: up() timed out, but the station
      // may have connected across that boundary in the meantime (a GOT_IP
      // landing just after the wait gave up). The latest driver fact
      // wins over the stale timeout result - no down(), no backoff.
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
      return pdMS_TO_TICKS(static_cast<uint32_t>(pause_ms)) + 1;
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
      return wait_ticks(d.wake_ms, now);
    }
  }
  state.online = true;
  set_online_bit();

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
    return 0;  // re-decide immediately after a batch, as before
  }
  return wait_ticks(d.wake_ms, now);
}

void connectivity_task(void*) {
  ShellState state;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, shell_step(state, now_ms()));
  }
}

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

void hold_until(HoldId id, uint64_t until_ms) {
  {
    Lock lock;
    g_policy.hold(id, until_ms);
  }
  wake_task();
}

void lapse_in(HoldId id, uint32_t ms) {
  {
    Lock lock;
    g_policy.lapse(id, now_ms() + ms);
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
  // The online bit is the shell's belief; the driver's connected() fact is
  // the truth. A bit set for an address the station has since lost (the
  // shell has not stepped since) must never answer true - but the bit may
  // only be cleared while the shell has not republished it since: if the
  // station dropped and recovered and the shell set a fresh bit between
  // the wait returning and this clear, erasing it would answer false for
  // a live link. The generation (shell-only writer, bumped under the same
  // Lock) is the arbiter; the driver fact is sampled outside the Lock so
  // no lock-order inversion arises. Bounded by the one absolute deadline.
  const Ms deadline = now_ms() + static_cast<Ms>(timeout_ms);
  uint64_t seen_generation;
  {
    Lock lock;
    seen_generation = g_online_generation;
  }
  for (;;) {
    const Ms now = now_ms();
    const uint32_t remaining =
        now < deadline ? static_cast<uint32_t>(deadline - now) : 0;
    const EventBits_t bits =
        xEventGroupWaitBits(g_events, kOnlineBit, pdFALSE, pdTRUE,
                            pdMS_TO_TICKS(remaining));
    const bool live =
        g_driver.connected != nullptr && g_driver.connected();
    if ((bits & kOnlineBit) != 0 && live) return true;
    if ((bits & kOnlineBit) != 0) {
      Lock lock;
      if (g_online_generation == seen_generation &&
          (xEventGroupGetBits(g_events) & kOnlineBit) != 0) {
        xEventGroupClearBits(g_events, kOnlineBit);  // stale, not republished
        ++g_online_generation;
      }
      seen_generation = g_online_generation;
    }
    if (now_ms() >= deadline) return false;
  }
}

}  // namespace connectivity
