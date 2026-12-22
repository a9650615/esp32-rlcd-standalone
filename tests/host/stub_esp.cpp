// Host-test fakes for the ESP-IDF surface the OTA components use.
//
// The fake semaphore models just enough of FreeRTOS semantics to catch
// the bug class the round-2 design exists to prevent: a mutex released
// by a task that does not own it. Ownership is checked against the
// "current task" the test sets, mirroring tasks.c's owner assert.
#include "fake_esp.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <csetjmp>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <new>
#include <memory>
#include <set>
#include <thread>
#include <utility>

#include <esp_app_desc.h>
#include <esp_crt_bundle.h>
#include <esp_err.h>
#include <esp_event.h>
#include <esp_flash.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_psram.h>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <mbedtls/sha256.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "connectivity.hpp"

extern "C" void reset_semaphores();
extern "C" void fake_reset_task_flags();
extern "C" void fake_reset_timers();
extern "C" void fake_reset_wifi();
extern "C" void fake_reset_event_groups();

// Live-allocation counter for leak assertions (engine binary only): every
// C++ allocation in this process routes through these replacements.
int g_live_allocations = 0;

struct esp_flash_t {};
static esp_flash_t g_fake_default_chip;
esp_flash_t* esp_flash_default_chip = &g_fake_default_chip;

namespace {

std::vector<std::string> g_log;
// Its own lock: device code logs from the real-thread timer callback too.
std::mutex g_device_log_mutex;
std::vector<std::string> g_device_log;
thread_local int g_current_task = 0;
int64_t g_now_us = 0;
bool g_tick_frozen = false;
TickType_t g_frozen_tick = 0;
int g_sem_violations = 0;
int64_t g_time_step_per_read_us = 0;
uint32_t g_flash_bytes = 16u << 20;
size_t g_psram_bytes = 8u << 20;
uint32_t g_physical_flash_bytes = 16u << 20;
size_t g_psram_chip_bytes = 8u << 20;
const char* g_override_next_slot = nullptr;
unsigned g_override_after_reads = 0;
unsigned g_next_slot_reads = 0;

void log_event(std::string event) { g_log.push_back(std::move(event)); }

// ---------------------------------------------------------------- SHA-256
// Straightforward FIPS 180-4 implementation; validated against known
// vectors in the harness itself before anything trusts it.

const uint32_t kK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

void sha256_block(mbedtls_sha256_context* ctx, const uint8_t* block) {
  uint32_t w[64];
  for (int i = 0; i < 16; ++i) {
    w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
           (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
           (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
           static_cast<uint32_t>(block[i * 4 + 3]);
  }
  for (int i = 16; i < 64; ++i) {
    const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2],
           d = ctx->state[3], e = ctx->state[4], f = ctx->state[5],
           g = ctx->state[6], h = ctx->state[7];
  for (int i = 0; i < 64; ++i) {
    const uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
    const uint32_t ch = (e & f) ^ (~e & g);
    const uint32_t t1 = h + s1 + ch + kK[i] + w[i];
    const uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
    const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    const uint32_t t2 = s0 + maj;
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
  ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

int g_sha_fail_at = 0;

// ------------------------------------------------------------------ OTA fake
struct PartitionDef {
  const char* label;
  uint32_t offset;
  uint32_t size;
  esp_partition_subtype_t subtype;
};
const PartitionDef kPartitions[] = {
    {"nvs", 0x9000, 0x6000, ESP_PARTITION_SUBTYPE_DATA_NVS},
    {"otadata", 0x10000, 0x2000, ESP_PARTITION_SUBTYPE_DATA_OTA},
    {"factory", 0x20000, 0x300000, ESP_PARTITION_SUBTYPE_APP_FACTORY},
    {"ota_0", 0x320000, 0x300000, ESP_PARTITION_SUBTYPE_APP_OTA_0},
    {"ota_1", 0x620000, 0x300000, ESP_PARTITION_SUBTYPE_APP_OTA_1},
    {"storage", 0x920000, 0x100000, static_cast<esp_partition_subtype_t>(0x20)},
};
esp_partition_t g_partition_storage[6];
const esp_partition_t* g_running = nullptr;
fake::BeginMode g_begin_mode = fake::BeginMode::kOk;
int g_end_result = ESP_OK;
esp_ota_handle_t g_next_handle = 100;
std::set<esp_ota_handle_t> g_live_handles;
std::vector<uint8_t> g_written;
std::string g_armed_slot;
const char* g_running_version = "0.1.56";
esp_app_desc_t g_desc = {"0.1.56", "esp32-rlcd-standalone"};

const esp_partition_t* find_partition(const std::string& label) {
  for (const auto& p : g_partition_storage) {
    if (label == p.label) return &p;
  }
  return nullptr;
}

// ---------------------------------------------------------------- HTTP fake
std::vector<fake::Hop> g_script;
size_t g_hop_index = 0;
int g_hops_consumed = 0;
std::string g_last_url;

struct FakeClient {
  esp_http_client_config_t config = {};
  std::string url;
  const fake::Hop* hop = nullptr;
  size_t body_pos = 0;
  bool opened = false;
  bool closed = false;
};

bool g_wait_online = true;
bool g_timer_create_fails = false;
bool g_timer_start_fails = false;
bool g_restart_requested = false;
int g_delayed_restart_tasks = 0;
int g_task_fails_remaining = 0;
// The connectivity holds behind the stub shell below: the real Policy over
// the fake monotonic clock, so a hold_for() lapses exactly where the device
// Policy says it does. Reset by fake::reset().
connectivity::Policy g_stub_policy;
std::map<std::string, std::string> g_nvs_store;
uint32_t g_random_state = 0x2545F491;

}  // namespace

namespace fake {

void reset() {
  g_log.clear();
  g_device_log.clear();
  g_sem_violations = 0;
  g_current_task = 0;
  g_now_us = 0;
  g_tick_frozen = false;
  g_frozen_tick = 0;
  for (auto& p : g_partition_storage) {
    const PartitionDef* def = nullptr;
    for (const auto& candidate : kPartitions) {
      if (std::string(candidate.label) == p.label) def = &candidate;
    }
    (void)def;
  }
  // Rebuild storage deterministically (labels are how tests address it).
  for (size_t i = 0; i < sizeof(kPartitions) / sizeof(kPartitions[0]); ++i) {
    auto& out = g_partition_storage[i];
    out.flash_chip = esp_flash_default_chip;
    out.readonly = false;
    out.type = (i == 0 || i == 1 || i == 5) ? ESP_PARTITION_TYPE_DATA
                                             : ESP_PARTITION_TYPE_APP;
    out.subtype = kPartitions[i].subtype;
    out.address = kPartitions[i].offset;
    out.size = kPartitions[i].size;
    std::strncpy(out.label, kPartitions[i].label, sizeof(out.label) - 1);
    out.encrypted = 0;
  }
  g_running = find_partition("ota_0");
  g_begin_mode = BeginMode::kOk;
  g_end_result = ESP_OK;
  g_next_handle = 100;
  g_live_handles.clear();
  g_written.clear();
  g_armed_slot.clear();
  g_running_version = "0.1.56";
  g_desc.version = g_running_version;
  g_desc.project_name = "esp32-rlcd-standalone";
  g_script.clear();
  g_hop_index = 0;
  g_hops_consumed = 0;
  g_last_url.clear();
  g_sha_fail_at = 0;
  g_timer_create_fails = false;
  g_timer_start_fails = false;
  g_flash_bytes = 16u << 20;
  g_psram_bytes = 8u << 20;
  g_physical_flash_bytes = 16u << 20;
  g_psram_chip_bytes = 8u << 20;
  g_override_next_slot = nullptr;
  g_override_after_reads = 0;
  g_next_slot_reads = 0;
  g_restart_requested = false;
  g_wait_online = true;
  g_delayed_restart_tasks = 0;
  g_task_fails_remaining = 0;
  g_time_step_per_read_us = 0;
  g_stub_policy = connectivity::Policy{};
  g_nvs_store.clear();
  g_random_state = 0x2545F491;
  reset_semaphores();
  fake_reset_task_flags();
  fake_reset_timers();
  fake_reset_wifi();
  fake_reset_event_groups();
}

const std::vector<std::string>& log() { return g_log; }

bool device_log_contains(const std::string& needle) {
  std::lock_guard<std::mutex> lock(g_device_log_mutex);
  for (const auto& line : g_device_log) {
    if (line.find(needle) != std::string::npos) return true;
  }
  return false;
}

int index_of(const std::string& needle) {
  for (size_t i = 0; i < g_log.size(); ++i) {
    if (g_log[i].find(needle) != std::string::npos) return static_cast<int>(i);
  }
  return -1;
}

bool log_contains(const std::string& needle) { return index_of(needle) >= 0; }

int log_count(const std::string& needle) {
  int count = 0;
  for (const auto& entry : g_log) {
    if (entry.find(needle) != std::string::npos) ++count;
  }
  return count;
}

void set_current_task(int task_id) { g_current_task = task_id; }
int live_allocations() { return g_live_allocations; }
int semaphore_violations() { return g_sem_violations; }
void set_now_us(int64_t now_us) { g_now_us = now_us; }

void set_tick_frozen(bool frozen) {
  if (frozen && !g_tick_frozen) {
    g_frozen_tick = static_cast<TickType_t>(g_now_us / 1000);
  }
  g_tick_frozen = frozen;
}

void set_running_slot(const std::string& label) { g_running = find_partition(label); }
void set_begin_mode(BeginMode mode) { g_begin_mode = mode; }
void set_end_result(int esp_err) { g_end_result = esp_err; }
std::string armed_slot() { return g_armed_slot; }
std::vector<uint8_t> written_bytes() { return g_written; }

void script_hops(std::vector<Hop> hops) {
  g_script = std::move(hops);
  g_hop_index = 0;
  g_hops_consumed = 0;
}
int hops_consumed() { return g_hops_consumed; }
std::string last_client_url() { return g_last_url; }

void set_wait_online(bool online) { g_wait_online = online; }
void set_timer_create_fails(bool fails) { g_timer_create_fails = fails; }
void set_timer_start_fails(bool fails) { g_timer_start_fails = fails; }
bool restart_requested() { return g_restart_requested; }
int delayed_restart_tasks() { return g_delayed_restart_tasks; }

void set_sha_fails_at(int stage) { g_sha_fail_at = stage; }
void set_running_version(const char* version) {
  g_running_version = version;
  g_desc.version = version;
}
void set_flash_bytes(uint32_t bytes) { g_flash_bytes = g_physical_flash_bytes = bytes; }
void set_psram_bytes(size_t bytes) { g_psram_bytes = g_psram_chip_bytes = bytes; }
void set_physical_flash_bytes(uint32_t bytes) { g_physical_flash_bytes = bytes; }
void set_psram_chip_bytes(size_t bytes) { g_psram_chip_bytes = bytes; }
void set_psram_heap_bytes(size_t bytes) { g_psram_bytes = bytes; }
void override_next_slot(const char* label, unsigned after_reads) {
  g_override_next_slot = label;
  g_override_after_reads = after_reads;
}
void corrupt_partition(const char* label, PartitionField field, uint32_t value) {
  for (auto& p : g_partition_storage) {
    if (std::string(label) != p.label) continue;
    switch (field) {
      case PartitionField::kOffset: p.address = value; break;
      case PartitionField::kSize: p.size = value; break;
      case PartitionField::kSubtype:
        p.subtype = static_cast<esp_partition_subtype_t>(value);
        break;
      case PartitionField::kType:
        p.type = static_cast<esp_partition_type_t>(value);
        break;
    }
    return;
  }
}
void remove_partition(const char* label) {
  for (auto& p : g_partition_storage) {
    if (std::string(label) == p.label) {
      p.label[0] = '\0';
      return;
    }
  }
}

}  // namespace fake

// ------------------------------------------------- allocation counting
void* operator new(std::size_t size) {
  ++g_live_allocations;
  void* p = std::malloc(size == 0 ? 1 : size);
  if (p == nullptr) throw std::bad_alloc();
  return p;
}
void* operator new[](std::size_t size) {
  ++g_live_allocations;
  void* p = std::malloc(size == 0 ? 1 : size);
  if (p == nullptr) throw std::bad_alloc();
  return p;
}
void operator delete(void* p) noexcept {
  if (p != nullptr) --g_live_allocations;
  std::free(p);
}
void operator delete[](void* p) noexcept {
  if (p != nullptr) --g_live_allocations;
  std::free(p);
}
void operator delete(void* p, std::size_t) noexcept {
  if (p != nullptr) --g_live_allocations;
  std::free(p);
}
void operator delete[](void* p, std::size_t) noexcept {
  if (p != nullptr) --g_live_allocations;
  std::free(p);
}

// --------------------------------------------------------------- esp_err/libc
extern "C" const char* esp_err_to_name(esp_err_t err) {
  (void)err;
  return "ESP_ERR";
}

// ------------------------------------------------------------- SHA-256 (fake)
extern "C" void mbedtls_sha256_init(mbedtls_sha256_context* ctx) {
  std::memset(ctx, 0, sizeof(*ctx));
}

extern "C" void mbedtls_sha256_free(mbedtls_sha256_context* ctx) {
  std::memset(ctx, 0, sizeof(*ctx));
}

extern "C" int mbedtls_sha256_starts(mbedtls_sha256_context* ctx, int is224) {
  if (g_sha_fail_at == 1) return -1;
  if (is224 != 0) return -1;  // device code only ever uses SHA-256
  ctx->state[0] = 0x6a09e667; ctx->state[1] = 0xbb67ae85;
  ctx->state[2] = 0x3c6ef372; ctx->state[3] = 0xa54ff53a;
  ctx->state[4] = 0x510e527f; ctx->state[5] = 0x9b05688c;
  ctx->state[6] = 0x1f83d9ab; ctx->state[7] = 0x5be0cd19;
  ctx->totalyness = 0;
  ctx->buffer_len = 0;
  ctx->started = 1;
  return 0;
}

extern "C" int mbedtls_sha256_update(mbedtls_sha256_context* ctx,
                                     const unsigned char* input, size_t ilen) {
  if (g_sha_fail_at == 2) return -1;
  if (!ctx->started) return -1;
  ctx->totalyness += ilen;
  while (ilen > 0) {
    const size_t room = 64 - ctx->buffer_len;
    const size_t take = ilen < room ? ilen : room;
    std::memcpy(ctx->buffer + ctx->buffer_len, input, take);
    ctx->buffer_len += take;
    input += take;
    ilen -= take;
    if (ctx->buffer_len == 64) {
      sha256_block(ctx, ctx->buffer);
      ctx->buffer_len = 0;
    }
  }
  return 0;
}

extern "C" int mbedtls_sha256_finish(mbedtls_sha256_context* ctx,
                                     unsigned char* output) {
  if (g_sha_fail_at == 3) return -1;
  if (!ctx->started) return -1;
  const uint64_t bits = ctx->totalyness * 8;
  uint8_t pad = 0x80;
  // Append padding through update-shaped buffering without recursion:
  // totalyness no longer matters once bits is captured.
  auto feed = [&](const uint8_t* p, size_t n) {
    while (n > 0) {
      const size_t room = 64 - ctx->buffer_len;
      const size_t take = n < room ? n : room;
      std::memcpy(ctx->buffer + ctx->buffer_len, p, take);
      ctx->buffer_len += take;
      p += take;
      n -= take;
      if (ctx->buffer_len == 64) {
        sha256_block(ctx, ctx->buffer);
        ctx->buffer_len = 0;
      }
    }
  };
  feed(&pad, 1);
  const uint8_t zero = 0;
  while (ctx->buffer_len != 56) feed(&zero, 1);
  uint8_t len_bytes[8];
  for (int i = 0; i < 8; ++i) {
    len_bytes[i] = static_cast<uint8_t>(bits >> (56 - i * 8));
  }
  feed(len_bytes, 8);
  for (int i = 0; i < 8; ++i) {
    output[i * 4] = static_cast<uint8_t>(ctx->state[i] >> 24);
    output[i * 4 + 1] = static_cast<uint8_t>(ctx->state[i] >> 16);
    output[i * 4 + 2] = static_cast<uint8_t>(ctx->state[i] >> 8);
    output[i * 4 + 3] = static_cast<uint8_t>(ctx->state[i]);
  }
  ctx->started = 0;
  return 0;
}

// --------------------------------------------------------------- OTA (fake)
extern "C" const esp_partition_t* esp_partition_find_first(
    esp_partition_type_t type, esp_partition_subtype_t subtype,
    const char* label) {
  for (const auto& p : g_partition_storage) {
    if (type != ESP_PARTITION_TYPE_ANY && p.type != type) continue;
    if (subtype != ESP_PARTITION_SUBTYPE_ANY &&
        p.subtype != subtype) {
      continue;
    }
    if (label != nullptr && label[0] != '\0' && std::string(label) != p.label) {
      continue;
    }
    return &p;
  }
  return nullptr;
}

extern "C" esp_err_t esp_partition_erase_range(const esp_partition_t* partition,
                                               uint32_t offset, uint32_t size) {
  (void)partition; (void)offset; (void)size;
  log_event("partition_erase");
  return ESP_OK;
}

extern "C" const esp_partition_t* esp_ota_get_next_update_partition(
    const esp_partition_t* start_from) {
  (void)start_from;
  if (++g_next_slot_reads > g_override_after_reads && g_override_next_slot != nullptr) {
    return find_partition(g_override_next_slot);
  }
  if (g_running != nullptr && g_running->subtype == ESP_PARTITION_SUBTYPE_APP_FACTORY) {
    return find_partition("ota_0");
  }
  if (g_running != nullptr && g_running->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0) {
    return find_partition("ota_1");
  }
  return find_partition("ota_0");
}

extern "C" const esp_partition_t* esp_ota_get_running_partition(void) {
  return g_running;
}

extern "C" const esp_partition_t* esp_ota_get_boot_partition(void) {
  return g_running;
}

extern "C" esp_err_t esp_ota_get_state_partition(const esp_partition_t* partition,
                                                 esp_ota_img_states_t* out_state) {
  (void)partition;
  *out_state = ESP_OTA_IMG_VALID;
  return ESP_OK;
}

extern "C" esp_err_t esp_ota_begin(const esp_partition_t* partition, size_t image_size,
                                   esp_ota_handle_t* out_handle) {
  log_event(std::string("ota_begin:") + (partition ? partition->label : "?"));
  if (g_begin_mode == fake::BeginMode::kFailAfterHandle) {
    *out_handle = g_next_handle++;
    g_live_handles.insert(*out_handle);
    log_event("ota_begin_failed_handle_leaked");
    return ESP_FAIL;
  }
  if (g_begin_mode == fake::BeginMode::kFailBeforeHandle) {
    return ESP_FAIL;
  }
  (void)image_size;
  *out_handle = g_next_handle++;
  g_live_handles.insert(*out_handle);
  return ESP_OK;
}

extern "C" esp_err_t esp_ota_write(esp_ota_handle_t handle, const void* data,
                                   size_t size) {
  if (g_live_handles.count(handle) == 0) {
    log_event("ota_write_bad_handle");
    return ESP_ERR_INVALID_STATE;
  }
  const auto* bytes = static_cast<const uint8_t*>(data);
  g_written.insert(g_written.end(), bytes, bytes + size);
  return ESP_OK;
}

extern "C" esp_err_t esp_ota_end(esp_ota_handle_t handle) {
  log_event("ota_end");
  g_live_handles.erase(handle);
  return g_end_result;
}

extern "C" esp_err_t esp_ota_abort(esp_ota_handle_t handle) {
  log_event("ota_abort");
  g_live_handles.erase(handle);
  return ESP_OK;
}

extern "C" esp_err_t esp_ota_set_boot_partition(const esp_partition_t* partition) {
  log_event(std::string("ota_set_boot:") + (partition ? partition->label : "?"));
  g_armed_slot = partition ? partition->label : "";
  return ESP_OK;
}

extern "C" const esp_app_desc_t* esp_app_get_description(void) { return &g_desc; }

// ---------------------------------------------------------------- HTTP (fake)
extern "C" esp_http_client_handle_t esp_http_client_init(
    const esp_http_client_config_t* config) {
  auto* client = new FakeClient();
  if (config != nullptr) {
    client->config = *config;
    if (config->url != nullptr) client->url = config->url;
  }
  g_last_url = client->url;
  log_event("http_init:" + client->url);
  return client;
}

extern "C" esp_err_t esp_http_client_cleanup(esp_http_client_handle_t client) {
  delete reinterpret_cast<FakeClient*>(client);
  log_event("http_cleanup");
  return ESP_OK;
}

extern "C" esp_err_t esp_http_client_open(esp_http_client_handle_t client, int write_len) {
  (void)write_len;
  auto* fake_client = reinterpret_cast<FakeClient*>(client);
  if (g_hop_index >= g_script.size()) {
    log_event("http_open_no_script");
    return ESP_FAIL;
  }
  fake_client->hop = &g_script[g_hop_index++];
  ++g_hops_consumed;
  fake_client->body_pos = 0;
  fake_client->opened = true;
  log_event("http_open:" + std::to_string(fake_client->hop->status));
  if (fake_client->config.event_handler != nullptr) {
    for (auto& header : fake_client->hop->headers) {
      esp_http_client_event_t evt = {};
      evt.event_id = HTTP_EVENT_ON_HEADER;
      evt.client = client;
      evt.user_data = fake_client->config.user_data;
      evt.header_key = const_cast<char*>(header.first.c_str());
      evt.header_value = const_cast<char*>(header.second.c_str());
      fake_client->config.event_handler(&evt);
    }
  }
  return ESP_OK;
}

extern "C" esp_err_t esp_http_client_close(esp_http_client_handle_t client) {
  auto* fake_client = reinterpret_cast<FakeClient*>(client);
  fake_client->opened = false;
  fake_client->closed = true;
  log_event("http_close");
  return ESP_OK;
}

extern "C" int esp_http_client_fetch_headers(esp_http_client_handle_t client) {
  auto* fake_client = reinterpret_cast<FakeClient*>(client);
  return fake_client->hop != nullptr ? fake_client->hop->status : -1;
}

extern "C" int esp_http_client_get_status_code(esp_http_client_handle_t client) {
  auto* fake_client = reinterpret_cast<FakeClient*>(client);
  return fake_client->hop != nullptr ? fake_client->hop->status : -1;
}

extern "C" int64_t esp_http_client_get_content_length(esp_http_client_handle_t client) {
  auto* fake_client = reinterpret_cast<FakeClient*>(client);
  return fake_client->hop != nullptr ? fake_client->hop->content_length : -1;
}

extern "C" int esp_http_client_read(esp_http_client_handle_t client, char* buffer,
                                    int len) {
  auto* fake_client = reinterpret_cast<FakeClient*>(client);
  if (fake_client->hop == nullptr) return -1;
  const auto& hop = *fake_client->hop;
  if (hop.truncate_at >= 0 &&
      static_cast<int>(fake_client->body_pos) >= hop.truncate_at) {
    return -1;
  }
  size_t limit = hop.body.size();
  if (hop.truncate_at >= 0 &&
      limit > static_cast<size_t>(hop.truncate_at)) {
    limit = static_cast<size_t>(hop.truncate_at);
  }
  if (fake_client->body_pos >= limit) return 0;
  const size_t available = limit - fake_client->body_pos;
  const size_t take = available < static_cast<size_t>(len)
                          ? available
                          : static_cast<size_t>(len);
  std::memcpy(buffer, hop.body.data() + fake_client->body_pos, take);
  fake_client->body_pos += take;
  return static_cast<int>(take);
}

extern "C" bool esp_http_client_is_complete_data_received(
    esp_http_client_handle_t client) {
  auto* fake_client = reinterpret_cast<FakeClient*>(client);
  if (fake_client->hop == nullptr) return false;
  if (fake_client->hop->truncate_at >= 0) return false;
  return fake_client->body_pos >= fake_client->hop->body.size();
}

extern "C" esp_err_t esp_http_client_set_url(esp_http_client_handle_t client,
                                             const char* url) {
  auto* fake_client = reinterpret_cast<FakeClient*>(client);
  fake_client->url = url;
  g_last_url = url;
  log_event(std::string("http_set_url:") + url);
  return ESP_OK;
}

extern "C" esp_err_t esp_http_client_set_header(esp_http_client_handle_t client,
                                                const char* key,
                                                const char* value) {
  (void)client; (void)key; (void)value;
  return ESP_OK;
}

extern "C" esp_err_t esp_http_client_perform(esp_http_client_handle_t client) {
  return esp_http_client_open(client, 0);
}

extern "C" esp_err_t esp_crt_bundle_attach(void* tls) {
  (void)tls;
  return ESP_OK;
}

extern "C" size_t heap_caps_get_free_size(uint32_t caps) {
  (void)caps;
  return 1u << 20;
}

extern "C" size_t heap_caps_get_largest_free_block(uint32_t caps) {
  (void)caps;
  return 1u << 20;
}

extern "C" size_t heap_caps_get_total_size(uint32_t caps) {
  if (caps != MALLOC_CAP_SPIRAM) return 1u << 20;
  return g_psram_bytes;
}

extern "C" esp_err_t esp_flash_get_size(esp_flash_t* chip, uint32_t* out_size) {
  (void)chip;
  if (g_flash_bytes == 0 || out_size == nullptr) return ESP_FAIL;
  *out_size = g_flash_bytes;
  return ESP_OK;
}

extern "C" esp_err_t esp_flash_get_physical_size(esp_flash_t*, uint32_t* size) {
  if (g_physical_flash_bytes == 0) return ESP_FAIL;
  *size = g_physical_flash_bytes;
  return ESP_OK;
}

extern "C" size_t esp_psram_get_size() { return g_psram_chip_bytes; }

struct RestartSignal {};
// vTaskDelete(nullptr) must skip stack destructors exactly like the real
// call (the task vanishes; nothing unwinds). A longjmp out of the task
// body reproduces that; a C++ exception would not (unwinding runs them).
sigjmp_buf g_task_exit_jump;
bool g_task_exit_armed = false;

extern "C" void esp_restart(void) {
  g_restart_requested = true;
  log_event("esp_restart");
  // Real esp_restart never returns; the fake unwinds to the test's run
  // wrapper instead of letting device code continue past the restart.
  throw RestartSignal();
}

extern "C" void fake_device_log(const char* fmt, ...) {
  char line[256];
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(line, sizeof(line), fmt, args);
  va_end(args);
  std::lock_guard<std::mutex> lock(g_device_log_mutex);
  g_device_log.push_back(line);
}

// ------------------------------------------------------------------ timers
extern "C" int64_t esp_timer_get_time(void) {
  const int64_t now = g_now_us;
  g_now_us += g_time_step_per_read_us;
  return now;
}

namespace {
// Round 5 dual-thread dispatch benchmark state (see fake_esp.hpp).
std::mutex g_sem_cv_mutex;
std::condition_variable g_sem_cv;
bool g_take_blocked = false;
std::function<void()> g_before_wait_hook;
bool g_real_thread_mode = false;
bool g_dispatch_on_arm = false;
std::thread g_arm_thread;
}  // namespace

namespace {
struct FakeTimer {
  esp_timer_cb_t callback = nullptr;
  void* arg = nullptr;
  int64_t deadline_us = 0;
  bool active = false;
  std::string name;
};
std::vector<FakeTimer*> g_timers;
}  // namespace

extern "C" void fake_reset_timers() {
  for (FakeTimer* timer : g_timers) delete timer;
  g_timers.clear();
}

extern "C" esp_err_t esp_timer_create(const esp_timer_create_args_t* args,
                                      esp_timer_handle_t* out_handle) {
  if (g_timer_create_fails) return ESP_ERR_NO_MEM;
  auto* timer = new FakeTimer();
  timer->callback = args->callback;
  timer->arg = args->arg;
  timer->name = args->name != nullptr ? args->name : "";
  g_timers.push_back(timer);
  *out_handle = timer;
  log_event("timer_create");
  return ESP_OK;
}

extern "C" esp_err_t esp_timer_start_once(esp_timer_handle_t handle,
                                          uint64_t timeout_us) {
  if (g_timer_start_fails) return ESP_FAIL;
  auto* timer = reinterpret_cast<FakeTimer*>(handle);
  timer->deadline_us = g_now_us + static_cast<int64_t>(timeout_us);
  timer->active = true;
  log_event("timer_start_once");
  if (g_dispatch_on_arm && timeout_us <= 1000) {
    // One-shot dual-thread benchmark: run the callback on a real thread
    // now, inside the arming call, and rendezvous until it has taken its
    // callback-local snapshot and blocked on the (writer-held) handler
    // mutex. Only then does the arming thread proceed past start - any
    // bookkeeping it publishes after start is invisible to the callback.
    g_dispatch_on_arm = false;
    const esp_timer_cb_t callback = timer->callback;
    void* const arg = timer->arg;
    g_arm_thread = std::thread([callback, arg]() {
      g_current_task = 7;
      callback(arg);
    });
    {
      std::unique_lock<std::mutex> lock(g_sem_cv_mutex);
      g_sem_cv.wait_for(lock, std::chrono::seconds(5),
                        []() { return g_take_blocked; });
      g_take_blocked = false;
    }
    // The arming thread was preempted across the firing point: when it
    // resumes, the monotonic clock has reached the timer's deadline.
    g_now_us = timer->deadline_us;
  }
  return ESP_OK;
}

extern "C" esp_err_t esp_timer_stop(esp_timer_handle_t handle) {
  reinterpret_cast<FakeTimer*>(handle)->active = false;
  log_event("timer_stop");
  return ESP_OK;
}

extern "C" esp_err_t esp_timer_delete(esp_timer_handle_t handle) {
  auto* timer = reinterpret_cast<FakeTimer*>(handle);
  g_timers.erase(std::remove(g_timers.begin(), g_timers.end(), timer),
                 g_timers.end());
  delete timer;
  log_event("timer_delete");
  return ESP_OK;
}

namespace fake {

void advance_clock_ms(uint64_t ms) {
  g_now_us += static_cast<int64_t>(ms) * 1000;
}

void fire_due_timers() {
  // Fire due one-shot timers earliest first. A callback may arm/stop other
  // timers (provision's apply paths do), so re-scan from scratch each time.
  for (int guard = 0; guard < 1000; ++guard) {
    FakeTimer* due = nullptr;
    for (FakeTimer* timer : g_timers) {
      if (timer->active && timer->deadline_us <= g_now_us &&
          (due == nullptr || timer->deadline_us < due->deadline_us)) {
        due = timer;
      }
    }
    if (due == nullptr) return;
    due->active = false;
    due->callback(due->arg);
  }
}

void advance_ms(uint64_t ms) {
  advance_clock_ms(ms);
  fire_due_timers();
}

void fire_timer_by_name(const char* name) {
  for (FakeTimer* timer : g_timers) {
    if (timer->name == name) {
      timer->callback(timer->arg);
      return;
    }
  }
}

void set_dispatch_callback_on_arm(bool on) {
  g_dispatch_on_arm = on;
  g_real_thread_mode = on;
  {
    std::lock_guard<std::mutex> lock(g_sem_cv_mutex);
    g_take_blocked = false;
  }
}

void set_real_thread_mode(bool on) { g_real_thread_mode = on; }

void set_before_semaphore_wait_hook(std::function<void()> hook) {
  g_before_wait_hook = std::move(hook);
}

void join_dispatched_callback() {
  if (g_arm_thread.joinable()) g_arm_thread.join();
  g_real_thread_mode = false;
  g_dispatch_on_arm = false;
}

}  // namespace fake

// --------------------------------------------------------------- FreeRTOS
struct FakeSemaphore {
  bool is_mutex;
  bool taken;
  int owner;
  int queued_takes = 0;
};

namespace {
std::map<SemaphoreHandle_t, std::unique_ptr<FakeSemaphore>> g_semaphores;
}  // namespace

extern "C" void reset_semaphores() {
  for (auto& entry : g_semaphores) {
    entry.second->taken = false;
    entry.second->owner = -1;
  }
}

extern "C" SemaphoreHandle_t xSemaphoreCreateMutex(void) {
  auto* sem = new FakeSemaphore{true, false, -1, 0};
  SemaphoreHandle_t handle = reinterpret_cast<SemaphoreHandle_t>(sem);
  g_semaphores[handle] = std::unique_ptr<FakeSemaphore>(sem);
  log_event("sem_create_mutex");
  return handle;
}

extern "C" SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t*) {
  return xSemaphoreCreateMutex();
}

extern "C" SemaphoreHandle_t xSemaphoreCreateBinary(void) {
  auto* sem = new FakeSemaphore{false, true, -1, 0};
  SemaphoreHandle_t handle = reinterpret_cast<SemaphoreHandle_t>(sem);
  g_semaphores[handle] = std::unique_ptr<FakeSemaphore>(sem);
  log_event("sem_create_binary");
  return handle;
}

extern "C" BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t ticks) {
  // One lock from the state check through to the sleep, shared with give:
  // checking outside it lets a give land in between, change the state and
  // notify nobody, after which the take sleeps forever.
  std::unique_lock<std::mutex> lock(g_sem_cv_mutex);
  auto it = g_semaphores.find(sem);
  if (it == g_semaphores.end()) {
    ++g_sem_violations;
    log_event("sem_take_unknown");
    return pdFALSE;
  }
  FakeSemaphore& state = *it->second;
  if (state.is_mutex && state.taken && state.owner == g_current_task) {
    // Recursive take: real FreeRTOS would deadlock/assert in this build.
    ++g_sem_violations;
    log_event("sem_take_recursive");
    return pdFALSE;
  }
  if (state.taken) {
    if (g_real_thread_mode && state.is_mutex &&
        state.owner != g_current_task) {
      g_take_blocked = true;
      g_sem_cv.notify_all();
      while (state.taken) {
        if (g_before_wait_hook) std::exchange(g_before_wait_hook, nullptr)();
        g_sem_cv.wait(lock);
      }
    } else {
      // A take that times out really does let its ticks pass on the fake
      // clock (as ulTaskNotifyTakeImpl already does for notify waits), so
      // tick-measured deadlines advance while a task sleeps on a semaphore.
      if (!g_real_thread_mode && ticks < 0x40000000U) {
        g_now_us += static_cast<int64_t>(ticks) * 1000;
      }
      log_event("sem_take_blocked");
      return pdFALSE;
    }
  }
  state.taken = true;
  state.owner = state.is_mutex ? g_current_task : -1;
  log_event("sem_take");
  return pdTRUE;
}

extern "C" BaseType_t xSemaphoreGive(SemaphoreHandle_t sem) {
  std::lock_guard<std::mutex> lock(g_sem_cv_mutex);
  auto it = g_semaphores.find(sem);
  if (it == g_semaphores.end()) {
    ++g_sem_violations;
    log_event("sem_give_unknown");
    return pdFALSE;
  }
  FakeSemaphore& state = *it->second;
  if (!state.taken) {
    ++g_sem_violations;
    log_event("sem_give_unheld");
    return pdFALSE;
  }
  if (state.is_mutex && state.owner != -1 && state.owner != g_current_task) {
    ++g_sem_violations;
    log_event("sem_give_wrong_task");
    return pdFALSE;
  }
  state.taken = false;
  state.owner = -1;
  log_event("sem_give");
  g_sem_cv.notify_all();
  return pdTRUE;
}

namespace {
TaskFunction_t g_last_task_fn = nullptr;
void* g_last_task_param = nullptr;
bool g_task_create_fails = false;
}  // namespace

extern "C" void fake_reset_task_flags() {
  g_last_task_fn = nullptr;
  g_last_task_param = nullptr;
  g_task_create_fails = false;
}

extern "C" BaseType_t xTaskCreate(TaskFunction_t fn, const char* name,
                                  uint32_t stack, void* param,
                                  uint32_t priority, TaskHandle_t* handle) {
  (void)name; (void)stack; (void)priority;
  if (g_task_create_fails) {
    log_event("task_create_failed");
    return pdFAIL;
  }
  if (handle != nullptr) *handle = reinterpret_cast<TaskHandle_t>(0x1);
  ++g_delayed_restart_tasks;
  g_last_task_fn = fn;
  g_last_task_param = param;
  log_event("task_create");
  return pdPASS;
}

extern "C" BaseType_t xTaskCreateWithCaps(TaskFunction_t fn, const char* name,
                                          uint32_t stack, void* param,
                                          uint32_t priority,
                                          TaskHandle_t* handle, uint32_t caps) {
  (void)fn; (void)name; (void)stack; (void)param; (void)priority; (void)caps;
  if (g_task_fails_remaining > 0) {
    --g_task_fails_remaining;
    log_event("task_create_failed");
    return pdFAIL;
  }
  if (handle != nullptr) *handle = reinterpret_cast<TaskHandle_t>(0x2);
  g_last_task_fn = fn;
  g_last_task_param = param;
  log_event("task_create_caps");
  return pdPASS;
}

namespace fake {
void set_task_create_fails(bool fails) { g_task_create_fails = fails; }
bool has_last_task() { return g_last_task_fn != nullptr; }
void run_last_task(int task_id) {
  set_current_task(task_id);
  TaskFunction_t fn = g_last_task_fn;
  void* param = g_last_task_param;
  g_last_task_fn = nullptr;
  g_last_task_param = nullptr;
  if (fn == nullptr) return;
  g_task_exit_armed = true;
  if (sigsetjmp(g_task_exit_jump, 1) == 0) {
    try {
      fn(param);
    } catch (const RestartSignal&) {
      // esp_restart unwind: the simulated reboot happened here.
    }
  }
  g_task_exit_armed = false;
}
}  // namespace fake

extern "C" void vTaskDelete(TaskHandle_t handle) {
  log_event("task_delete");
  // Self-deletion never returns on device - and therefore never runs
  // stack destructors. Longjmp out of the task body so the fake
  // matches: any cleanup the task owed had to happen explicitly
  // before this call.
  if (handle == nullptr && g_task_exit_armed) {
    siglongjmp(g_task_exit_jump, 1);
  }
}

extern "C" void vTaskDelay(TickType_t ticks) {
  (void)ticks;
  log_event("task_delay");
}

// Host ticks are fake-clock milliseconds, mirroring pdMS_TO_TICKS above,
// unless frozen (see set_tick_frozen): the esp_timer clock keeps moving.
extern "C" TickType_t xTaskGetTickCount(void) {
  if (g_tick_frozen) return g_frozen_tick;
  return static_cast<TickType_t>(g_now_us / 1000);
}

// Single-step fakes: a notify wait lets the requested ticks pass on the
// fake clock and returns nothing-notified; a give is recorded, no-op.
extern "C" uint32_t ulTaskNotifyTakeImpl(TaskHandle_t, BaseType_t,
                                         TickType_t ticks_to_wait) {
  if (ticks_to_wait < 0x40000000U) {
    g_now_us += static_cast<int64_t>(ticks_to_wait) * 1000;
  }
  log_event("task_notify_take");
  return 0;
}

extern "C" BaseType_t xTaskNotifyGive(TaskHandle_t) {
  log_event("task_notify_give");
  return pdPASS;
}

extern "C" void vTaskDeleteWithCaps(TaskHandle_t handle) {
  if (handle == nullptr && g_task_exit_armed) {
    siglongjmp(g_task_exit_jump, 1);
  }
}

// ------------------------------------------------------------ event groups
namespace {
struct FakeEventGroupImpl {
  EventBits_t bits = 0;
};
std::vector<std::unique_ptr<FakeEventGroupImpl>> g_event_groups;
}  // namespace

extern "C" void fake_reset_event_groups() { g_event_groups.clear(); }

extern "C" EventGroupHandle_t xEventGroupCreate(void) {
  auto group = std::unique_ptr<FakeEventGroupImpl>(new FakeEventGroupImpl());
  EventGroupHandle_t handle = reinterpret_cast<EventGroupHandle_t>(group.get());
  g_event_groups.push_back(std::move(group));
  log_event("event_group_create");
  return handle;
}

extern "C" EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t bits) {
  auto* impl = reinterpret_cast<FakeEventGroupImpl*>(group);
  impl->bits |= bits;
  return impl->bits;
}

extern "C" EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t bits) {
  auto* impl = reinterpret_cast<FakeEventGroupImpl*>(group);
  impl->bits &= ~bits;
  return impl->bits;
}

extern "C" EventBits_t xEventGroupGetBits(EventGroupHandle_t group) {
  auto* impl = reinterpret_cast<FakeEventGroupImpl*>(group);
  return impl->bits;
}

extern "C" EventBits_t xEventGroupWaitBits(EventGroupHandle_t group,
                                           EventBits_t bits_to_wait,
                                           BaseType_t clear_on_exit,
                                           BaseType_t wait_for_all,
                                           TickType_t ticks_to_wait) {
  auto* impl = reinterpret_cast<FakeEventGroupImpl*>(group);
  const EventBits_t before = impl->bits;
  const bool satisfied = wait_for_all
                             ? ((before & bits_to_wait) == bits_to_wait)
                             : ((before & bits_to_wait) != 0);
  if (satisfied && clear_on_exit) impl->bits &= ~bits_to_wait;
  if (!satisfied && ticks_to_wait < 0x40000000U) {
    // An unsatisfied wait blocks for the full slice on device: let that
    // time pass on the fake clock (timers still fire only via advance_ms,
    // as before - tests drive interleavings explicitly).
    g_now_us += static_cast<int64_t>(ticks_to_wait) * 1000;
  }
  return before;
}

// ------------------------------------------------------------------- random
extern "C" void esp_fill_random(void* buf, size_t len) {
  auto* bytes = static_cast<uint8_t*>(buf);
  for (size_t i = 0; i < len; ++i) {
    // xorshift32: deterministic across runs, varied enough for passphrases.
    g_random_state ^= g_random_state << 13;
    g_random_state ^= g_random_state >> 17;
    g_random_state ^= g_random_state << 5;
    bytes[i] = static_cast<uint8_t>(g_random_state & 0xFF);
  }
}

// ---------------------------------------------------------------------- NVS
extern "C" esp_err_t nvs_flash_init(void) { return ESP_OK; }
extern "C" esp_err_t nvs_flash_erase(void) {
  g_nvs_store.clear();
  return ESP_OK;
}

extern "C" esp_err_t nvs_open(const char*, nvs_open_mode_t, nvs_handle_t* out_handle) {
  *out_handle = 1;
  return ESP_OK;
}

extern "C" void nvs_close(nvs_handle_t) {}

extern "C" esp_err_t nvs_get_str(nvs_handle_t, const char* key, char* out, size_t* len) {
  const auto it = g_nvs_store.find(key);
  if (it == g_nvs_store.end()) return ESP_ERR_NVS_NOT_FOUND;
  const size_t required = it->second.size() + 1;
  if (*len < required) {
    *len = required;
    return ESP_ERR_INVALID_SIZE;
  }
  std::memcpy(out, it->second.c_str(), required);
  *len = required;
  return ESP_OK;
}

extern "C" esp_err_t nvs_set_str(nvs_handle_t, const char* key, const char* value) {
  g_nvs_store[key] = value;
  return ESP_OK;
}

extern "C" esp_err_t nvs_erase_key(nvs_handle_t, const char* key) {
  return g_nvs_store.erase(key) > 0 ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}

extern "C" esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }

// ------------------------------------------------------------- Wi-Fi / event
namespace {
int g_wifi_mode = WIFI_MODE_STA;
bool g_wifi_started = false;
bool g_wifi_set_mode_fails = false;
int g_wifi_set_mode_fails_to = -1;
int g_wifi_set_mode_fail_times_to = -1;
int g_wifi_set_mode_fail_times_left = 0;
int g_wifi_mode_attempts[4] = {0, 0, 0, 0};
bool g_wifi_start_fails = false;
bool g_wifi_stop_fails = false;
int g_wifi_set_config_fails_for = -1;
int g_wifi_connect_count = 0;
struct FakeHandler {
  std::string base;
  int32_t id;
  esp_event_handler_t fn;
  void* arg;
};
std::vector<FakeHandler> g_handlers;

void emit_event(const char* base, int32_t id, void* data) {
  // Copy first: a handler may register (never in practice) or throw.
  const std::vector<FakeHandler> handlers = g_handlers;
  for (const auto& handler : handlers) {
    if (handler.base == base && (handler.id == ESP_EVENT_ANY_ID || handler.id == id)) {
      handler.fn(handler.arg, base, id, data);
    }
  }
}
}  // namespace

extern "C" void fake_reset_wifi() {
  g_wifi_mode = WIFI_MODE_STA;
  g_wifi_started = false;
  g_wifi_set_mode_fails = false;
  g_wifi_set_mode_fails_to = -1;
  g_wifi_set_mode_fail_times_to = -1;
  g_wifi_set_mode_fail_times_left = 0;
  for (int& attempts : g_wifi_mode_attempts) attempts = 0;
  g_wifi_start_fails = false;
  g_wifi_stop_fails = false;
  g_wifi_set_config_fails_for = -1;
  g_wifi_connect_count = 0;
  g_handlers.clear();
}

extern "C" esp_err_t esp_netif_init(void) { return ESP_OK; }
extern "C" esp_netif_t* esp_netif_create_default_wifi_sta(void) {
  static esp_netif_t dummy;
  return &dummy;
}
extern "C" esp_netif_t* esp_netif_create_default_wifi_ap(void) {
  static esp_netif_t dummy;
  return &dummy;
}
extern "C" esp_err_t esp_event_loop_create_default(void) { return ESP_OK; }
extern "C" esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id,
                                                esp_event_handler_t handler, void* arg) {
  g_handlers.push_back({base, id, handler, arg});
  return ESP_OK;
}
extern "C" esp_err_t esp_wifi_init(const wifi_init_config_t*) { return ESP_OK; }
extern "C" esp_err_t esp_wifi_set_mode(wifi_mode_t mode) {
  log_event("wifi_set_mode");
  const int target = static_cast<int>(mode);
  if (target >= 0 && target < 4) ++g_wifi_mode_attempts[target];
  if (g_wifi_set_mode_fail_times_to == target &&
      g_wifi_set_mode_fail_times_left > 0) {
    --g_wifi_set_mode_fail_times_left;
    return ESP_FAIL;
  }
  if (g_wifi_set_mode_fails || g_wifi_set_mode_fails_to == target) {
    return ESP_FAIL;
  }
  g_wifi_mode = mode;
  return ESP_OK;
}
extern "C" esp_err_t esp_wifi_get_mode(wifi_mode_t* mode) {
  if (mode == nullptr) return ESP_ERR_INVALID_ARG;
  *mode = static_cast<wifi_mode_t>(g_wifi_mode);
  return ESP_OK;
}
extern "C" esp_err_t esp_wifi_set_config(wifi_interface_t iface, const void*) {
  log_event("wifi_set_config");
  if (g_wifi_set_config_fails_for == static_cast<int>(iface)) return ESP_FAIL;
  return ESP_OK;
}
extern "C" esp_err_t esp_wifi_start(void) {
  log_event("wifi_start");
  if (g_wifi_start_fails) return ESP_FAIL;
  g_wifi_started = true;
  return ESP_OK;
}
extern "C" esp_err_t esp_wifi_stop(void) {
  log_event("wifi_stop");
  if (g_wifi_stop_fails) return ESP_FAIL;  // radio stays started, as in IDF
  g_wifi_started = false;
  return ESP_OK;
}
extern "C" esp_err_t esp_wifi_connect(void) {
  log_event("wifi_connect");
  ++g_wifi_connect_count;
  return ESP_OK;
}
extern "C" esp_err_t esp_wifi_disconnect(void) {
  log_event("wifi_disconnect");
  return ESP_OK;
}
extern "C" esp_err_t esp_wifi_set_ps(wifi_ps_type_t) { return ESP_OK; }
extern "C" esp_err_t esp_wifi_get_mac(wifi_interface_t, uint8_t* mac) {
  const uint8_t fake_mac[6] = {0xAA, 0xBB, 0xCC, 0xA1, 0xB2, 0xC3};
  std::memcpy(mac, fake_mac, sizeof(fake_mac));
  return ESP_OK;
}

namespace fake {

int wifi_mode() { return g_wifi_mode; }
bool wifi_started() { return g_wifi_started; }
bool ap_up() {
  return g_wifi_started &&
         (g_wifi_mode == WIFI_MODE_AP || g_wifi_mode == WIFI_MODE_APSTA);
}
void set_wifi_set_mode_fails(bool fails) { g_wifi_set_mode_fails = fails; }
void set_wifi_set_mode_fails_to(int mode) { g_wifi_set_mode_fails_to = mode; }
void fail_wifi_set_mode_to_times(int mode, int count) {
  g_wifi_set_mode_fail_times_to = mode;
  g_wifi_set_mode_fail_times_left = count;
}
int wifi_set_mode_attempts_to(int mode) {
  return (mode >= 0 && mode < 4) ? g_wifi_mode_attempts[mode] : 0;
}
void set_wifi_start_fails(bool fails) { g_wifi_start_fails = fails; }
void set_wifi_stop_fails(bool fails) { g_wifi_stop_fails = fails; }
void set_wifi_set_config_fails_for(int iface) { g_wifi_set_config_fails_for = iface; }
int64_t timer_expiry_us(const char* name) {
  for (const FakeTimer* timer : g_timers) {
    if (timer->name == name) return timer->active ? timer->deadline_us : -1;
  }
  return -1;
}
bool timer_active(const char* name) { return timer_expiry_us(name) >= 0; }
void set_time_step_per_read_us(int64_t step_us) { g_time_step_per_read_us = step_us; }
int wifi_connect_count() { return g_wifi_connect_count; }

void emit_sta_connected() { emit_event(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, nullptr); }
void emit_sta_disconnected(uint8_t reason) {
  wifi_event_sta_disconnected_t event{reason};
  emit_event(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &event);
}
void emit_got_ip() {
  ip_event_got_ip_t event{};
  emit_event(IP_EVENT, IP_EVENT_STA_GOT_IP, &event);
}

void set_saved_credentials(const std::string& ssid, const std::string& password) {
  g_nvs_store["ssid"] = ssid;
  if (!password.empty()) g_nvs_store["pass"] = password;
}
void clear_saved_credentials() { g_nvs_store.clear(); }
std::string saved_ssid() {
  const auto it = g_nvs_store.find("ssid");
  return it == g_nvs_store.end() ? std::string{} : it->second;
}
std::string saved_password() {
  const auto it = g_nvs_store.find("pass");
  return it == g_nvs_store.end() ? std::string{} : it->second;
}

int find_hold(const char* name) {
  for (int i = 0; i < g_stub_policy.hold_count(); ++i) {
    if (std::string(g_stub_policy.hold_name(i)) == name) return i;
  }
  return -1;
}
bool hold_active_at(int hold_id, uint64_t now_ms) {
  return g_stub_policy.held(hold_id, now_ms);
}

}  // namespace fake

// ------------------------------------------------------------ connectivity
// The provision/OTA harnesses stub the connectivity API over the real
// Policy; the shell harness links the real connectivity.cpp instead and
// defines HOST_NO_STUB_CONNECTIVITY to drop these definitions.
#ifndef HOST_NO_STUB_CONNECTIVITY
namespace connectivity {
namespace {
Ms stub_now_ms() { return static_cast<Ms>(g_now_us / 1000); }
}  // namespace

int add_hold(const char* name, Need need) {
  log_event("link_add_hold");
  return g_stub_policy.add_hold(name, need);
}

int add_source(const char* name, SourceFn) {
  return g_stub_policy.add_source(name);
}

void request_run(int source) { g_stub_policy.set_due(source, 0); }

esp_err_t start(const LinkDriver&) { return ESP_OK; }

void hold_for(HoldId id, uint32_t ms) {
  g_stub_policy.hold(id, stub_now_ms() + ms);
  log_event("link_hold");
}

void hold_until(HoldId id, uint64_t until_ms) {
  g_stub_policy.hold(id, until_ms);
  log_event("link_hold");
}

void lapse_in(HoldId id, uint32_t ms) {
  g_stub_policy.lapse(id, stub_now_ms() + ms);
  log_event("link_lapse");
}

void release(HoldId id) {
  g_stub_policy.release(id);
  log_event("link_release");
}

bool hold_active(HoldId id) { return g_stub_policy.held(id, stub_now_ms()); }

bool any_other_hold_active(HoldId except) {
  const Ms now = stub_now_ms();
  for (int i = 0; i < g_stub_policy.hold_count(); ++i) {
    if (i != except && g_stub_policy.held(i, now)) return true;
  }
  return false;
}

void hold(HoldId id) {
  g_stub_policy.hold(id, kForever);
  log_event("link_hold");
}

bool wait_online(uint32_t timeout_ms) {
  (void)timeout_ms;
  log_event("wait_online");
  return g_wait_online;
}

}  // namespace connectivity
#endif  // HOST_NO_STUB_CONNECTIVITY
