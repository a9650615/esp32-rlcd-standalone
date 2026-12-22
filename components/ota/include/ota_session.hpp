#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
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
// a single place. Bounded idle, not bounded total: Session::write() renews
// the hold on every chunk, so a transfer still moving is never cut, while
// one that stalls lets the radio go kOtaHoldMs after its last byte rather
// than holding it for good.
inline constexpr unsigned kOtaHoldMs = 15 * 60 * 1000;
void hold_link();
void release_link();

// A push has a second demand of its own, from the first byte of the request to
// the reply, because it still owes somebody an answer when the transfer (or the
// wait for a button) is over.
//
// It ends by lapsing, never by being dropped: httpd's send returns when the
// reply is in the TCP buffer, not when the pusher has it. The boot window and
// the setup session both last exactly as long as the confirm window, so at the
// 300 s timeout nothing else holds the link, and a release there made the shell
// stop the radio with the 403 still queued - after 300 idle seconds the board
// even has to ask for the pusher's MAC address again before it can transmit.
// The pusher got no bytes and no close, and the board vanished from the network.
//
// A minute also covers a Wi-Fi drop during the wait: the board re-associates
// instead of switching off, so the pusher can ask GET /ota what happened.
inline constexpr unsigned kReplyLingerMs = 60 * 1000;
void hold_push_link();
// The push is over: link lapses after kReplyLingerMs, write permit is back.
void end_push();

// The one firmware-write permit, shared by every route that writes flash:
// the URL pull (manual and verified), and the browser upload. Claimed at
// operation start - before a download, before the confirmation prompt -
// so two operations can never interleave a Session each: without it, a
// push and a pull could both erase and write the same inactive slot,
// letting the bytes on the wire and the bytes in flash belong to two
// different updates.
//
// It is a counting-free binary semaphore, deliberately NOT a mutex.
// Claims happen on one task (the HTTP handler or the LVGL thread via
// start_pull) while the matching release happens on another (the pull
// task, after its own cleanup). A mutex released by a non-owner task is
// an assertion failure in this FreeRTOS build - the release path is
// exactly the failure path, so the assert would fire precisely when the
// device is already in trouble. A binary semaphore has no owner; the
// discipline below is by contract instead of by enforcement:
//
//   * Claim non-blocking at operation start. A second claim is refused
//     immediately ("device busy") rather than queued: the callers are a
//     phone browser and a person at the panel, neither of whom benefits
//     from an invisible wait.
//   * Release ONLY after the operation has failed AND its Session has
//     been cleaned up (aborted/destroyed). Whoever releases follows the
//     cleanup, on whichever task that is. On a route that still owes the
//     peer an HTTP response, the response goes out BEFORE the permit is
//     released, and the link stays up for a while after it
//     (send_then_release below).
//   * On success the permit is never released: every success path
//     reboots, and holding it to the restart closes the window where a
//     second request could start writing while the first image is armed
//     but not yet booted. If the restart itself cannot be scheduled
//     (see below), the permit staying held is also the guarantee that
//     no second write starts against the armed slot; the user is told
//     to restart manually, which clears it by rebooting.
//
// The first claim also has no lazy-init race: creation (plus the initial
// give that makes it claimable) happens under the C++ runtime's
// function-local-static guard, safe from any task.
bool claim_write_lock();
void release_write_lock();

// Sends a failure response to the peer, THEN ends the push (end_push above).
// The caller destroys/aborts its Session first (the permit contract above);
// this helper owns only the ordering from there.
template <typename SendResponse>
void send_then_release(SendResponse&& send_response) {
  send_response();
  end_push();
}

// Schedules a reboot `delay_ms` from now, for callers that must answer an
// HTTP request before the board goes away. Primary mechanism is a
// one-shot esp_timer; if the timer cannot be created or started, a
// dedicated one-shot task waits and restarts instead - deliberately
// never a synchronous esp_restart() inside the caller's context, which
// would drop the response it just sent. Returns false only when neither
// mechanism could be created; the caller must then tell the user a
// manual restart is required. The write permit stays held either way
// until the reboot, so a failed schedule cannot admit a second write.
bool schedule_restart_after_response(uint32_t delay_ms);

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

  // The verified release path checks the image flash class and the device
  // configuration at the erase boundary.
  void require_release_profile() { require_release_profile_ = true; }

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
  bool require_release_profile_ = false;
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

// A Session with an explicit destruction point, for callers that hold the
// write permit across the Session's life (the browser-upload handler).
// The permit contract orders cleanup as: transport stopped, Session
// fully gone (abort *and* destructor, which drops the Session's link
// hold), operation heap released, own link hold dropped, then - and
// only then - the permit given back. A stack Session cannot promise
// that: its destructor runs during the caller's return, after any
// release statement before it, so a second operation could claim the
// permit while the first Session's link hold is still being dropped.
// ScopedSession makes the destruction a statement the caller places:
// destroy() runs the destructor exactly there. Failure paths destroy
// then release; the success path destroys (no-op abort after finish())
// and keeps the permit held to the reboot.
class ScopedSession {
 public:
  explicit ScopedSession(std::size_t total_bytes)
      : session_(std::make_unique<Session>(total_bytes)) {}
  ScopedSession(const ScopedSession&) = delete;
  ScopedSession& operator=(const ScopedSession&) = delete;

  Session& operator*() { return *session_; }
  Session* operator->() { return session_.get(); }
  void destroy() { session_.reset(); }

 private:
  std::unique_ptr<Session> session_;
};

}  // namespace ota
