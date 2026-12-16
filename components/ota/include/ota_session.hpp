#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include <esp_err.h>
#include <esp_ota_ops.h>

#include "app_snapshot.hpp"
#include "ota_image.hpp"
#include "ota_prefix.hpp"

namespace ota {

// Set once at startup, to wifi_provision::set_ota. A function pointer rather
// than a direct call because wifi_provision owns the one AppSnapshot and
// depends on ui; having the ota component call into it would invert that and
// make the dependency circular. Same shape as
// ui::set_setup_gesture_handler.
void set_progress_handler(void (*handler)(const app_core::OtaData&));

// Publishes through that handler. Exposed so the feeders can report their own
// failures - a download that never reached Session still needs to say so on
// the panel. A no-op when no handler is set.
void publish_progress(const app_core::OtaData& data);

// The single write path both feeders share: a browser upload streaming a
// request body, and a URL pull streaming an HTTP response. Neither knows
// anything about partitions or validation; they only supply bytes.
//
// Not thread-safe and not meant to be: one update at a time, owned by the task
// feeding it.
// A firmware transfer keeps the radio up for exactly as long as a Session
// exists, and for a pull, the task that feeds one. Both routes share this one
// hold, so "the link stays up while firmware is moving" is a statement made in
// a single place. Bounded: a transfer that never ends lets the radio go after
// kOtaHoldMs rather than holding it for good.
inline constexpr unsigned kOtaHoldMs = 15 * 60 * 1000;
void hold_link();
void release_link();

// The one firmware-write lock, shared by every route that writes flash:
// the URL pull (manual and verified), and the browser upload. Claimed at
// operation start - before a download, before the confirmation prompt -
// so two operations can never interleave a Session each: without it, a
// push and a pull could both erase and write the same inactive slot,
// letting the bytes on the wire and the bytes in flash belong to two
// different updates.
//
// Non-blocking: a second operation is refused immediately ("device
// busy") rather than queued behind the first, because the callers are a
// phone browser and a person at the panel, neither of whom benefits from
// an invisible wait. The first claim also has no lazy-init race:
// claim_write_lock() creates the mutex under the C++ runtime's
// function-local-static guard, safe from any task.
//
// Release discipline is the caller's contract, and it is asymmetric on
// purpose: release only after the operation has failed AND its Session
// has been cleaned up (aborted/destroyed). On success the lock is never
// released - every success path reboots within moments, and holding it
// to the restart closes the window where a second request could start
// writing while the first image is armed but not yet booted.
bool claim_write_lock();
void release_write_lock();

class Session {
 public:
  // total_bytes 0 means the feeder never learned the size (no Content-Length),
  // in which case the panel shows WORKING instead of inventing a percentage.
  explicit Session(std::size_t total_bytes);
  ~Session();

  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  // Binds this Session to one expected descriptor version (the strict
  // numeric form of a release tag, see ota_release_trust.hpp). When set,
  // an image whose descriptor version differs is rejected at the same
  // moment the header verdict lands - before open_slot() erases anything.
  // Empty (the manual and browser-upload routes) imposes no version
  // requirement, deliberately: re-flashing the running version by hand
  // is a legitimate rescue.
  void expect_descriptor_version(std::string version) {
    expected_version_ = std::move(version);
  }

  // Feeds one chunk. The slot is not erased and esp_ota_begin is not called
  // until enough bytes have arrived to judge the image, so a wrong file costs
  // nothing. Returns ESP_ERR_INVALID_VERSION when the image is rejected -
  // check verdict() for which rejection. When a descriptor version was
  // expected (above) a version mismatch also returns
  // ESP_ERR_INVALID_VERSION while verdict() stays Ok: the image is a
  // valid application, just not the one that was offered.
  esp_err_t write(const uint8_t* data, std::size_t length);

  // Finalises and points the bootloader at the new slot. The caller reboots.
  // Fails if the image was never judged, i.e. the upload ended inside the
  // header.
  esp_err_t finish();

  // Safe at any point, including before the slot was ever opened. Called by
  // the destructor, so an abandoned upload cannot leave a half-open handle.
  void abort();

  ImageVerdict verdict() const { return prefix_.verdict(); }
  const ImageInfo& image() const { return prefix_.info(); }
  std::size_t written() const { return written_; }

 private:
  esp_err_t open_slot();
  esp_err_t write_to_flash(const uint8_t* data, std::size_t length);
  void publish(app_core::OtaPhase phase);

  PrefixInspector prefix_;
  std::string expected_version_;
  esp_ota_handle_t handle_ = 0;
  const esp_partition_t* partition_ = nullptr;
  std::size_t total_ = 0;
  std::size_t written_ = 0;
  // Last percentage actually published. Republishing an unchanged figure would
  // rebuild the OTA page on every chunk, and on a reflective panel a full
  // repaint is visible.
  int published_percent_ = -1;
  bool open_ = false;
  bool finished_ = false;
};

}  // namespace ota
