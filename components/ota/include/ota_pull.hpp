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
// SHA-256 the release metadata published for this exact asset, and to the
// release tag those values came from.
//
//   * An empty/invalid checksum, a zero size, or a tag that is not a
//     strict X.Y.Z version is refused before any network traffic -
//     "not verified" must never degrade into "verified against nothing".
//     A tag that is not strictly newer than the running image is refused
//     here too: the offer check already required it, and this is the
//     backstop that keeps a stale or forged call from downgrading.
//   * The tag and the size are also bound to the device: the size must
//     fit the actual next update slot, checked before connecting.
//   * Redirects are followed by hand: each response's Location is
//     captured from the HTTP header event, must appear exactly once,
//     and must be validated (https, and for a verified pull a GitHub
//     host) before the next hop is connected. Hops are capped.
//   * Content-Length, when present, must equal the expected size. The
//     received byte count is tracked independently of how much reached
//     flash, capped at the expected size during the transfer and
//     required to equal it at the end - a complete chunked body with no
//     Content-Length is fine, a short or over-long one is not.
//   * SHA-256 is explicitly started (mbedtls_sha256_starts) and every
//     return value checked, computed streaming alongside the flash
//     write; the context is freed on every path. The slot is armed
//     (Session::finish) only after size and digest match. A mismatch
//     abandons the Session with the running slot untouched (the spare
//     slot may already have been erased by the attempt - see
//     docs/design/2026-12-16-github-ota-verified-pull.md).
//   * Before the slot is erased, the image descriptor's version must
//     equal the tag's strict version (Session's expected-version gate):
//     a same-project older build re-attached under a newer tag fails
//     here even with a recomputed checksum.
//
// Callers must only pass values from a consumed ota::Offer (see
// ota_offer.hpp), which in turn came from a verified ReleaseInfo; this
// function's own refusals are backstops, not the gate.
PullResult pull_from_url(const std::string& url,
                         const std::string& expected_sha256_hex,
                         uint64_t expected_size,
                         const std::string& expected_tag);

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

// The verified form of start_pull, for a release the user chose to
// install from a consumed ota::Offer. Same shared write lock as every
// other route (ota_session.hpp): claimed here synchronously so a busy
// device refuses immediately, released by the pull task only after a
// failure and its cleanup, held to reboot on success; the expected
// size, SHA-256, and tag ride along to pull_from_url's gates above.
bool start_pull(const std::string& url,
                const std::string& expected_sha256_hex,
                uint64_t expected_size,
                const std::string& expected_tag);

}  // namespace ota
