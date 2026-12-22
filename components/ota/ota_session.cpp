#include "ota_session.hpp"

#include "connectivity.hpp"
#include "ota_device_profile.hpp"
#include "ota_quiesce.hpp"

#include <esp_log.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace ota {
namespace {

constexpr char kTag[] = "ota";

void (*g_progress_handler)(const app_core::OtaData&) = nullptr;

}  // namespace

void set_progress_handler(void (*handler)(const app_core::OtaData&)) {
  g_progress_handler = handler;
}

void publish_progress(const app_core::OtaData& data) {
  if (g_progress_handler != nullptr) g_progress_handler(data);
}

namespace {
connectivity::HoldId ota_hold_id() {
  static const connectivity::HoldId id =
      connectivity::add_hold("ota", connectivity::Need::Online);
  return id;
}
}  // namespace

void hold_link() { connectivity::hold_for(ota_hold_id(), kOtaHoldMs); }
void release_link() { connectivity::release(ota_hold_id()); }

namespace {
connectivity::HoldId push_hold_id() {
  static const connectivity::HoldId id =
      connectivity::add_hold("ota_push", connectivity::Need::Online);
  return id;
}
}  // namespace

void hold_push_link() { connectivity::hold_for(push_hold_id(), kOtaHoldMs); }

void end_push() {
  // Re-taken first: a transfer longer than kOtaHoldMs has outlived the demand
  // taken at the start, and a lapse cannot revive it.
  connectivity::hold_for(push_hold_id(), kReplyLingerMs);
  connectivity::lapse_in(push_hold_id(), kReplyLingerMs);
  release_write_lock();
}

namespace {
SemaphoreHandle_t write_permit() {
  // See claim_write_lock()'s contract in the header for why this is a
  // binary semaphore and not a mutex: the claiming and releasing tasks
  // differ by design. Function-local static creation (here: also the
  // initial give that makes the permit claimable) is what makes the
  // first claim race-free without an init call every entry point would
  // have to remember.
  static SemaphoreHandle_t permit = [] {
    SemaphoreHandle_t created = xSemaphoreCreateBinary();
    if (created != nullptr) xSemaphoreGive(created);
    return created;
  }();
  return permit;
}

void restart_timer_fired(void*) { esp_restart(); }

// The timer's fallback: a dedicated one-shot task. It runs on its own
// task so the delay never blocks the caller, and esp_restart() happens
// on this task - never synchronously in an HTTP handler, which would
// drop the response the user is waiting for.
void restart_after_delay_task(void* argument) {
  const uint32_t delay_ms = static_cast<uint32_t>(
      reinterpret_cast<uintptr_t>(argument));
  vTaskDelay(pdMS_TO_TICKS(delay_ms));
  esp_restart();
  vTaskDelete(nullptr);  // Unreachable: esp_restart does not return.
}
}  // namespace

bool claim_write_lock() {
  const SemaphoreHandle_t permit = write_permit();
  if (permit == nullptr) return false;
  return xSemaphoreTake(permit, 0) == pdTRUE;
}

void release_write_lock() {
  const SemaphoreHandle_t permit = write_permit();
  if (permit == nullptr) return;
  // Binary give: harmless when the permit is already free (giving a full
  // binary semaphore is a no-op), and legal from any task - the caller
  // has by contract already finished its Session cleanup. Silently
  // keeping the permit instead would wedge every later update until
  // reboot with no trace of why.
  xSemaphoreGive(permit);
}

bool schedule_restart_after_response(uint32_t delay_ms) {
  esp_timer_handle_t timer = nullptr;
  esp_timer_create_args_t args{};
  args.callback = &restart_timer_fired;
  args.name = "ota_restart";
  if (esp_timer_create(&args, &timer) == ESP_OK) {
    if (esp_timer_start_once(timer, static_cast<uint64_t>(delay_ms) * 1000) ==
        ESP_OK) {
      return true;
    }
    ESP_LOGE(kTag, "restart timer would not start; falling back to a task");
    esp_timer_delete(timer);
  } else {
    ESP_LOGE(kTag, "restart timer unavailable; falling back to a task");
  }
  if (xTaskCreate(&restart_after_delay_task, "ota_restart", 2048,
                  reinterpret_cast<void*>(
                      static_cast<uintptr_t>(delay_ms)),
                  tskIDLE_PRIORITY + 1, nullptr) == pdPASS) {
    return true;
  }
  // Neither mechanism exists. The write permit stays held (by design),
  // so no second write can start against an armed slot; the caller
  // tells the user to restart manually, and that reboot is also what
  // clears the permit. Recovery: power-cycle or press reset, then the
  // rollback guard verifies (or rejects) the armed image as usual.
  ESP_LOGE(kTag,
           "no restart mechanism available; a manual restart is required "
           "before the armed image can boot");
  return false;
}

Session::Session(std::size_t total_bytes) : total_(total_bytes) { hold_link(); }

Session::~Session() {
  abort();
  release_link();
}

void Session::publish(app_core::OtaPhase phase) {
  if (g_progress_handler == nullptr) return;
  app_core::OtaData data;
  data.phase = phase;
  if (total_ > 0) {
    data.percent_known = true;
    const std::size_t percent = written_ * 100 / total_;
    data.percent = static_cast<uint8_t>(percent > 100 ? 100 : percent);
  }
  g_progress_handler(data);
}

esp_err_t Session::open_slot() {
  partition_ = esp_ota_get_next_update_partition(nullptr);
  if (partition_ == nullptr) {
    ESP_LOGE(kTag, "no OTA slot available to write into");
    return ESP_ERR_NOT_FOUND;
  }
  // Check the destination actually handed to esp_ota_begin after the download
  // starts, against the same profile checked before connecting.
  if (require_release_profile_ && !matches_release_device_profile(partition_)) {
    return ESP_ERR_INVALID_STATE;
  }

  // Asked before the quiesce, not left to esp_ota_begin() below.
  //
  // With rollback enabled, esp_ota_begin() refuses while the running image is
  // still pending verification - and it refuses *after* run_quiesce_hooks()
  // has already torn modules down, spending the quiesce on a write that never
  // starts. Observed: a push sent within the verification window returned
  // ESP_ERR_OTA_ROLLBACK_INVALID_STATE, and airplay's hook had already freed
  // the receiver, which does not come back until a reboot. A refusal this
  // routine must not cost a working AirPlay.
  //
  // Same error code as esp_ota_begin() would have returned, deliberately: the
  // caller and scripts/remote.sh see no difference, the difference is only
  // that nothing was dismantled first.
  if (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE) {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t running_state = ESP_OTA_IMG_UNDEFINED;
    if (running != nullptr &&
        esp_ota_get_state_partition(running, &running_state) == ESP_OK &&
        running_state == ESP_OTA_IMG_PENDING_VERIFY) {
      ESP_LOGW(kTag,
               "refusing to write: the running image is still pending "
               "verification, so esp_ota_begin() would reject this anyway. "
               "Nothing was quiesced. Retry once the guard has confirmed it.");
      return ESP_ERR_OTA_ROLLBACK_INVALID_STATE;
    }
  }

  // A declared size larger than the slot itself can never succeed, and
  // esp_ota_begin() would only say so after the quiesce below has already
  // torn modules down (and, with OTA_SIZE_UNKNOWN semantics, after
  // starting an erase). Refuse here, against the partition we actually
  // resolved, before anything is dismantled. The verified pull checks the
  // same bound earlier against the metadata; this is the backstop that
  // also covers the manual and browser-upload routes.
  if (total_ > 0 && total_ > partition_->size) {
    ESP_LOGE(kTag,
             "refusing to write: %u bytes do not fit slot %s (%u bytes)",
             static_cast<unsigned>(total_), partition_->label,
             static_cast<unsigned>(partition_->size));
    return ESP_ERR_INVALID_SIZE;
  }

  // Before the first erase, and on this task, so a module can put its
  // hardware somewhere safe. A push sent during playback produced loud noise
  // from the speaker and then failed; the amplifier was left enabled with an
  // undriven input. See ota_quiesce.hpp and
  // docs/design/2026-08-20-quiescing-modules-before-an-ota-write.md.
  //
  // Here rather than in the HTTP handler: every path that writes firmware
  // goes through open_slot(), so putting it at the point of the erase means a
  // future feeder cannot forget to call it.
  run_quiesce_hooks();

  // OTA_SIZE_UNKNOWN erases the whole partition, which is the only correct
  // choice when the feeder had no Content-Length to pass on.
  const std::size_t erase_size =
      total_ > 0 ? total_ : static_cast<std::size_t>(OTA_SIZE_UNKNOWN);
  handle_ = 0;
  const esp_err_t result = esp_ota_begin(partition_, erase_size, &handle_);
  if (result != ESP_OK) {
    ESP_LOGE(kTag, "esp_ota_begin failed: %s", esp_err_to_name(result));
    // esp_ota_begin() assigns the handle before it erases, so a failure
    // part-way (erase error) can leave a live handle behind in a local
    // nobody else owns. Abort it here: storing it in handle_ would leak
    // it into a later write attempt against an erased-or-not slot, and
    // dropping it silently leaves the SDK's erase state dangling.
    if (handle_ != 0) {
      (void)esp_ota_abort(handle_);
      handle_ = 0;
    }
    return result;
  }
  open_ = true;
  ESP_LOGI(kTag, "writing %s image into slot %s (%u bytes expected)",
           prefix_.info().version.c_str(), partition_->label,
           static_cast<unsigned>(total_));
  return ESP_OK;
}

esp_err_t Session::write_to_flash(const uint8_t* data, std::size_t length) {
  if (length == 0) return ESP_OK;
  const esp_err_t result = esp_ota_write(handle_, data, length);
  if (result != ESP_OK) {
    ESP_LOGE(kTag, "esp_ota_write failed at %u bytes: %s",
             static_cast<unsigned>(written_), esp_err_to_name(result));
    return result;
  }
  written_ += length;
  return ESP_OK;
}

esp_err_t Session::write(const uint8_t* data, std::size_t length) {
  if (finished_) return ESP_ERR_INVALID_STATE;
  if (data == nullptr || length == 0) return ESP_OK;

  // Bytes arriving are activity: renew the bounded link hold on every
  // chunk, so the lapse that bounds a stalled transfer can never cut one
  // that is still moving, however long the whole transfer takes.
  hold_link();

  if (!prefix_.ready()) {
    prefix_.feed(data, length);
    if (!prefix_.ready()) {
      // Still short of a verdict. Nothing has been erased, and the bytes are
      // held in the inspector rather than dropped.
      return ESP_OK;
    }
    if (prefix_.verdict() != ImageVerdict::Ok) {
      ESP_LOGE(kTag, "rejecting upload: %s (project=%s version=%s)",
               image_verdict_message(prefix_.verdict()),
               prefix_.info().project_name.c_str(),
               prefix_.info().version.c_str());
      return ESP_ERR_INVALID_VERSION;
    }
    if (require_release_profile_ &&
        prefix_.info().flash_size_mib != kVerifiedFlashMib) {
      // Right project/chip/descriptor, built for a different flash size
      // than this device measured. Booting such an image risks exactly
      // the failures the rollback guard exists for, so refuse before
      // open_slot() erases the spare slot.
      ESP_LOGE(kTag,
               "rejecting upload: image flash class %u MiB is not this "
               "device's %u MiB",
               static_cast<unsigned>(prefix_.info().flash_size_mib),
               static_cast<unsigned>(kVerifiedFlashMib));
      return ESP_ERR_INVALID_VERSION;
    }
    if (!expected_version_.empty() &&
        prefix_.info().version != expected_version_) {
      // The right project, the right chip - asserting in the descriptor
      // that it is not the release that was offered. Same-project wrong
      // versions are exactly what a re-attached old asset looks like, so
      // this refuses before open_slot() erases the spare slot.
      ESP_LOGE(kTag,
               "rejecting upload: descriptor version %s is not the "
               "offered release version %s",
               prefix_.info().version.c_str(), expected_version_.c_str());
      return ESP_ERR_INVALID_VERSION;
    }

    const esp_err_t opened = open_slot();
    if (opened != ESP_OK) return opened;

    // The inspected bytes are image bytes too. Write the held-back prefix
    // first, then only the part of this chunk that was not absorbed into it -
    // writing the whole chunk here would duplicate the overlap and corrupt
    // an image that would then pass every later check.
    const esp_err_t prefix_written =
        write_to_flash(prefix_.buffer(), kImagePrefixBytes);
    if (prefix_written != ESP_OK) return prefix_written;

    const std::size_t consumed = prefix_.consumed_from_last_chunk();
    data += consumed;
    length -= consumed;
  }

  if (!open_) return ESP_ERR_INVALID_STATE;
  const esp_err_t result = write_to_flash(data, length);
  if (result != ESP_OK) return result;

  if (total_ > 0) {
    const int percent = static_cast<int>(written_ * 100 / total_);
    if (percent != published_percent_) {
      published_percent_ = percent;
      publish(app_core::OtaPhase::Receiving);
    }
  } else if (published_percent_ < 0) {
    // Unknown size: one publish to get the page up, then nothing further to
    // say until the phase changes.
    published_percent_ = 0;
    publish(app_core::OtaPhase::Receiving);
  }
  return ESP_OK;
}

esp_err_t Session::finish() {
  if (finished_) return ESP_ERR_INVALID_STATE;
  if (!open_) {
    // The upload ended before the image could even be judged.
    ESP_LOGE(kTag, "upload ended after %u bytes, before a full header",
             static_cast<unsigned>(prefix_.buffered()));
    return ESP_ERR_INVALID_SIZE;
  }

  publish(app_core::OtaPhase::Writing);
  finished_ = true;
  open_ = false;

  esp_err_t result = esp_ota_end(handle_);
  handle_ = 0;
  if (result != ESP_OK) {
    // ESP_ERR_OTA_VALIDATE_FAILED here means the image's own hash did not
    // check out - a truncated or corrupted transfer that the header could not
    // have caught.
    ESP_LOGE(kTag, "esp_ota_end rejected the image: %s",
             esp_err_to_name(result));
    return result;
  }

  result = esp_ota_set_boot_partition(partition_);
  if (result != ESP_OK) {
    ESP_LOGE(kTag, "esp_ota_set_boot_partition failed: %s",
             esp_err_to_name(result));
    return result;
  }
  ESP_LOGW(kTag, "slot %s armed with %u bytes; reboot to verify",
           partition_->label, static_cast<unsigned>(written_));
  return ESP_OK;
}

void Session::abort() {
  if (!open_) return;
  open_ = false;
  ESP_LOGW(kTag, "update aborted after %u bytes",
           static_cast<unsigned>(written_));
  // esp_ota_abort releases the handle without arming the slot. The partition
  // is left partially erased, which is harmless: it is not the running slot,
  // and the next update erases it again before writing.
  (void)esp_ota_abort(handle_);
  handle_ = 0;
}

}  // namespace ota
