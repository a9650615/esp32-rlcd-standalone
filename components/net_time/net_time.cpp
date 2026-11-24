#include "net_time.hpp"

#include <atomic>
#include <cstdlib>
#include <sys/time.h>

#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <esp_sntp.h>
#include <nvs.h>
#include <nvs_flash.h>

#include "board_rtc.hpp"

namespace net_time {
namespace {

constexpr char kTag[] = "net_time";
constexpr char kNtpServer[] = "pool.ntp.org";
constexpr char kNvsNamespace[] = "clock";
constexpr char kNvsLastKey[] = "last";

std::atomic<uint8_t> g_source{static_cast<uint8_t>(ClockSource::Build)};
std::atomic<std::time_t> g_last_persisted{0};

ClockSource source_now() {
  return static_cast<ClockSource>(g_source.load());
}

bool nvs_read_last(std::time_t& out) {
  // Tolerant: a partition that needs erasing is wifi_provision's to repair,
  // and "no stored time" is a normal answer.
  if (nvs_flash_init() != ESP_OK) return false;
  nvs_handle_t handle;
  if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) return false;
  int64_t value = 0;
  const esp_err_t result = nvs_get_i64(handle, kNvsLastKey, &value);
  nvs_close(handle);
  if (result != ESP_OK || value <= 0) return false;
  out = static_cast<std::time_t>(value);
  return true;
}

void persist(std::time_t now) {
  nvs_handle_t handle;
  if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) return;
  const bool ok = nvs_set_i64(handle, kNvsLastKey, static_cast<int64_t>(now)) ==
                      ESP_OK &&
                  nvs_commit(handle) == ESP_OK;
  nvs_close(handle);
  if (ok) g_last_persisted.store(now);
}

}  // namespace

esp_err_t init() {
  setenv("TZ", kTimeZone, 1);
  tzset();

  BootCandidates candidates;
  const esp_app_desc_t* app = esp_app_get_description();
  app_core::RtcDateTime build{};
  if (app == nullptr || !parse_build_stamp(app->date, app->time, build)) {
    // Not reachable on a real image, but a clock must still come up.
    build = {2026, 1, 1, 0, 0, 0};
  }
  candidates.build = epoch_from_local(build);

  app_core::RtcDateTime rtc{};
  const board::RtcStatus rtc_status = board::rtc_read(rtc);
  if (rtc_status == board::RtcStatus::Ok) {
    candidates.rtc_valid = true;
    candidates.rtc = epoch_from_local(rtc);
    ESP_LOGI(kTag, "RTC PCF85063 valid %04u-%02u-%02u %02u:%02u:%02u", rtc.year,
             rtc.month, rtc.day, rtc.hour, rtc.minute, rtc.second);
  } else {
    // Invalid means the chip answered with its oscillator-stop flag set: it
    // lost power since it was last written. Absent means it did not answer.
    ESP_LOGW(kTag, "RTC %s; it has lost the time",
             rtc_status == board::RtcStatus::Invalid ? "oscillator-stop flag set"
                                                     : "did not answer");
  }
  std::time_t last = 0;
  if (nvs_read_last(last)) {
    candidates.last_valid = true;
    candidates.last_known = last;
  }

  const BootClock boot = choose_boot_clock(candidates);
  struct timeval tv{};
  tv.tv_sec = boot.epoch;
  settimeofday(&tv, nullptr);
  g_source.store(static_cast<uint8_t>(boot.source));
  // What was persisted is not necessarily what is now running (the RTC may
  // have won), so the first persist_if_due() writes the running time.
  g_last_persisted.store(0);

  app_core::RtcDateTime local{};
  epoch_to_local(boot.epoch, local);
  ESP_LOGI(kTag, "clock resumes from %s: %04u-%02u-%02u %02u:%02u:%02u local%s",
           label(boot.source), local.year, local.month, local.day, local.hour,
           local.minute, local.second,
           trusted(boot.source) ? "" : " (not trusted until a sync lands)");
  return ESP_OK;
}

Reading read() {
  Reading reading;
  reading.epoch = std::time(nullptr);
  reading.source = source_now();
  epoch_to_local(reading.epoch, reading.local);
  return reading;
}

bool trusted() { return net_time::trusted(source_now()); }

bool sync(uint32_t timeout_ms) {
  esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(kNtpServer);
  esp_err_t result = esp_netif_sntp_init(&config);
  if (result != ESP_OK) {
    ESP_LOGW(kTag, "SNTP start failed: %s", esp_err_to_name(result));
    return false;
  }
  result = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(timeout_ms));
  // Torn down either way: left running, lwIP's SNTP client keeps its own
  // timer going for as long as the board is on, which is the wakeup this
  // component exists to avoid.
  esp_netif_sntp_deinit();
  if (result != ESP_OK) {
    ESP_LOGW(kTag, "SNTP sync did not land: %s", esp_err_to_name(result));
    return false;
  }
  g_source.store(static_cast<uint8_t>(ClockSource::Network));
  const Reading now = read();
  ESP_LOGI(kTag, "NTP sync landed: %04u-%02u-%02u %02u:%02u:%02u local",
           now.local.year, now.local.month, now.local.day, now.local.hour,
           now.local.minute, now.local.second);
  const esp_err_t rtc_result = board::rtc_write(now.local);
  if (rtc_result == ESP_OK) {
    ESP_LOGI(kTag, "RTC set from network time");
  } else {
    ESP_LOGW(kTag, "RTC write failed: %s", esp_err_to_name(rtc_result));
  }
  // Not written here. This runs on the connectivity batch worker, whose stack
  // is in PSRAM and which therefore must not touch flash (the flash driver turns
  // the cache off, and that stack is behind it) - doing so aborted the first
  // image that tried. The clock task owns persistence; marking it due makes its
  // next tick, within a minute, write this time down.
  g_last_persisted.store(0);
  return true;
}

void persist_if_due() {
  const std::time_t now = std::time(nullptr);
  if (persist_due(now, g_last_persisted.load())) persist(now);
}

}  // namespace net_time
