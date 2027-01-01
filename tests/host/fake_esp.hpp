#pragma once
// Control surface for the stub ESP-IDF layer (stub_esp.cpp). Tests script
// fake transport/OTA/timer behaviour here and assert on the recorded
// call log — the device code under test is always the real .cpp.
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace fake {

void reset();  // Clears script, log, counters, failure injection. Semaphores reset to initial state.

const std::vector<std::string>& log();
bool log_contains(const std::string& needle);
// ESP_LOGE/ESP_LOGW lines the device code printed since reset().
bool device_log_contains(const std::string& needle);
int log_count(const std::string& needle);
int index_of(const std::string& needle);  // -1 when absent

void set_current_task(int task_id);
int live_allocations();  // C++ allocations currently live (leak assertions)
int semaphore_violations();  // cross-task mutex gives, double-gives, etc.

void set_now_us(int64_t now_us);
// Freezes xTaskGetTickCount() at its current value while the esp_timer
// clock keeps advancing: models tickless light sleep suspending kernel
// tick bookkeeping underneath a task whose deadlines must not depend on
// it. Cleared by reset().
void set_tick_frozen(bool frozen);
// Advances the monotonic clock and fires every timer whose deadline passed,
// earliest first. Timer callbacks run on the calling (test) task.
void advance_ms(uint64_t ms);
// Advances only the clock, firing nothing: models an esp_timer task delayed
// past a deadline while other tasks keep running on the same monotonic clock.
void advance_clock_ms(uint64_t ms);
// Fires every active timer whose deadline has passed, earliest first.
void fire_due_timers();
// Invokes the named timer's callback even when inactive: models a callback
// already dispatched by esp_timer but delayed until after its timer was
// stopped/re-armed (a stale callback must settle by deadline, not by firing).
void fire_timer_by_name(const char* name);
// Round 5 dual-thread benchmark: the next esp_timer_start_once with a
// timeout of at most 1 ms runs the timer callback on a real thread
// inside the start call, rendezvousing until that thread has snapshot
// its callback-local state and blocked on the handler lock - the exact
// dispatch window between arming a 1 ms timer and the arming thread
// publishing its post-start bookkeeping. One-shot; enables real-thread
// blocking in the fake mutex until join_dispatched_callback().
void set_dispatch_callback_on_arm(bool on);
void join_dispatched_callback();
// Real-thread blocking in the fake mutex without the timer dispatch above.
void set_real_thread_mode(bool on);
// One-shot: runs in a blocked take after it has seen the mutex held and
// before it sleeps - the window in which an unsynchronised give is lost.
void set_before_semaphore_wait_hook(std::function<void()> hook);

// --- Fake Wi-Fi / provisioning --------------------------------------------
// Mode and start outcomes are observable/scriptable; STA/IP events reach the
// handlers wifi_manager.cpp registered, exactly as the IDF event loop would
// deliver them. AP is "up" only while the mode is AP or APSTA and the radio
// start succeeded.
int wifi_mode();               // enum value from esp_wifi.h (STA=1, AP=2, APSTA=3)
bool wifi_started();
bool ap_up();                  // started && (AP or APSTA)
void set_wifi_set_mode_fails(bool fails);
// Fails esp_wifi_set_mode only when switching TO `mode` (a wifi_mode_t
// value); -1 clears. Models an SDK that can enter APSTA but refuses the
// switch back to STA when leaving setup.
void set_wifi_set_mode_fails_to(int mode);
// Fails only the next `count` esp_wifi_set_mode calls switching TO `mode`,
// then succeeds: models an SDK that refuses once and recovers on retry.
void fail_wifi_set_mode_to_times(int mode, int count);
// Attempts (successful or not) to switch TO `mode` so far.
int wifi_set_mode_attempts_to(int mode);
void set_wifi_start_fails(bool fails);
void set_wifi_stop_fails(bool fails);
// Fails esp_wifi_set_config only for `iface` (a wifi_interface_t value);
// -1 clears. The mode switch before it has already happened, exactly as
// in IDF: a partial start.
void set_wifi_set_config_fails_for(int iface);
// Timer introspection by esp_timer name: expiry in us, or -1 when the
// timer is inactive/absent.
int64_t timer_expiry_us(const char* name);
bool timer_active(const char* name);
// Every esp_timer_get_time() read returns the current fake time and then
// advances it by this step: scripts a clock crossing a deadline between
// two reads inside one entrance.
void set_time_step_per_read_us(int64_t step_us);
int wifi_connect_count();
void emit_sta_connected();
void emit_sta_disconnected(uint8_t reason);
void emit_got_ip();

// --- Fake NVS -------------------------------------------------------------
void set_saved_credentials(const std::string& ssid, const std::string& password);
void clear_saved_credentials();
std::string saved_ssid();
std::string saved_password();

// --- Fake connectivity holds (real Policy over the fake clock) ------------
int find_hold(const char* name);              // -1 when absent
bool hold_active_at(int hold_id, uint64_t now_ms);

// --- Fake OTA -------------------------------------------------------------
void set_running_slot(const std::string& label);  // "factory" | "ota_0" | "ota_1"
enum class BeginMode { kOk, kFailAfterHandle, kFailBeforeHandle };
void set_begin_mode(BeginMode mode);
void set_end_result(int esp_err);
std::string armed_slot();                 // label passed to set_boot, "" if none
std::vector<uint8_t> written_bytes();     // bytes accepted by fake esp_ota_write

// --- Fake HTTP --------------------------------------------------------------
struct Hop {
  int status = 200;
  std::vector<std::pair<std::string, std::string>> headers;
  std::vector<uint8_t> body;
  int64_t content_length = -1;  // -1 = chunked/unknown
  int truncate_at = -1;         // body bytes delivered before read fails
};
void script_hops(std::vector<Hop> hops);
int hops_consumed();
std::string last_client_url();

// --- Fake timer / tasks ------------------------------------------------------
void set_timer_create_fails(bool fails);
void set_timer_start_fails(bool fails);
bool restart_requested();
int delayed_restart_tasks();  // fallback tasks created via xTaskCreate

// --- SHA-256 fault injection --------------------------------------------------
void set_sha_fails_at(int stage);  // 0 none, 1 starts, 2 update, 3 finish

void set_wait_online(bool online);  // connectivity::wait_online() result (default true)
void set_task_create_fails(bool fails);
bool has_last_task();
void run_last_task(int task_id);  // Runs the last xTaskCreate'd fn as `task_id`; catches fake esp_restart.

void set_running_version(const char* version);
void set_flash_bytes(uint32_t bytes);  // Set both configured and physical size.
void set_psram_bytes(size_t bytes);
void set_physical_flash_bytes(uint32_t bytes);
void set_psram_chip_bytes(size_t bytes);
void set_psram_heap_bytes(size_t bytes);
void override_next_slot(const char* label, unsigned after_reads = 0);
// Mutate one entry of the fake partition table (restored by reset()).
enum class PartitionField { kOffset, kSize, kSubtype, kType };
void corrupt_partition(const char* label, PartitionField field, uint32_t value);
void remove_partition(const char* label);

}  // namespace fake
