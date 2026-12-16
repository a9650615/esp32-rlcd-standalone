#pragma once

#include <cstdint>
#include <string>

namespace ota {

enum class PullResult : uint8_t {
  // Written and the bootloader is pointed at it. The caller reboots; the
  // rollback guard decides whether it stays.
  Armed,
  InsecureUrl,
  TransportFailed,
  ImageRejected,
  WriteFailed,
  // A verified pull whose bytes did not match the size and/or SHA-256 the
  // release metadata published. The slot was never armed: Session::finish()
  // is only reached after the checksum gate passes.
  ChecksumMismatch,
};

// Downloads firmware over HTTPS and feeds it through the same ota::Session the
// browser upload uses, so both feeders get the same header validation, the
// same erase-only-once-judged ordering, and the same on-screen progress. This
// is why it is built on esp_http_client rather than esp_https_ota: the latter
// runs its own private begin/write/end and leaves no way to interpose the
// project's own checks.
//
// Blocking, and it holds a 4 KiB buffer plus a TLS session - call it from a
// task with room for both, never from the LVGL thread.
//
// Does not reboot. The caller decides when, so a device mid-update is not
// restarted out from under whoever triggered it.
//
// The manual form. No expected checksum: whatever arrives still has to
// pass the image header checks and esp_ota_end()'s own verify, but nothing
// binds it to a publisher's published hash. This is the operator's
// deliberate fallback (someone typed the URL, or uploaded the file), not
// the release path.
PullResult pull_from_url(const std::string& url);

// The release form: the same download, additionally bound to the size and
// SHA-256 the release metadata published for this exact asset.
//
//   * An empty/invalid checksum or a zero size is refused before any
//     network traffic - "not verified" must never degrade into "verified
//     against nothing".
//   * The URL itself and every redirect hop must stay on github.com or a
//     *.githubusercontent.com host (ota_release_trust.hpp). A release
//     download that wanders to an arbitrary host is not the asset the
//     metadata describes, whatever its checksum later says.
//   * Content-Length, when present, must equal the expected size, and the
//     downloaded byte count must too.
//   * SHA-256 is computed streaming, alongside the flash write, and the
//     slot is armed (Session::finish) only after it matches. A mismatch
//     abandons the Session with the running slot untouched.
//
// Callers must only pass values that came out of a verified
// ota::ReleaseInfo (see ota_release.hpp); this function's own refusal of
// malformed expectations is a backstop, not the gate.
PullResult pull_from_url(const std::string& url,
                         const std::string& expected_sha256_hex,
                         uint64_t expected_size);

// ASCII, for the panel and any HTTP response.
const char* pull_result_message(PullResult result);

// Runs pull_from_url on its own task and restarts the board if it arms a slot.
//
// Every caller needs exactly this and none of them can do it inline: the HTTP
// handler would stall the server for the length of the download (the phone
// times out and retries, starting a second update on top of the first), and
// the settings row runs on the LVGL thread, which would freeze the panel and
// trip the watchdog. Sharing it also means the settings row and the web page
// cannot drift into two different notions of what installing is.
//
// Returns false if the task could not be created, or if a pull is already
// running - two concurrent pulls would mean two ota::Session instances
// calling esp_ota_write() against the same partition at once, so a second
// call while one is in flight is refused rather than started alongside it.
// The outcome of a started download arrives on the panel through
// ota::Session, not through this return value.
bool start_pull(const std::string& url);

// The verified form of start_pull, for a release the user chose to install
// from an offer check_latest_release() verified. Same one-at-a-time rule,
// same task; the expected size and SHA-256 ride along to pull_from_url's
// gate above.
bool start_pull(const std::string& url,
                const std::string& expected_sha256_hex,
                uint64_t expected_size);

}  // namespace ota
