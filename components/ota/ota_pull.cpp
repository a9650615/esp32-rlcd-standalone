#include "ota_pull.hpp"
#include "connectivity.hpp"

#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <mbedtls/sha256.h>

#include <memory>

#include "ota_release_trust.hpp"
#include "ota_session.hpp"

namespace ota {
namespace {

constexpr char kTag[] = "ota";
constexpr int kTimeoutMs = 15'000;
// 4 KiB per read: one flash page's worth, and small enough to sit alongside
// the mbedTLS handshake on the calling task's stack budget.
constexpr std::size_t kChunkBytes = 4096;

void report_failure(const char* reason) {
  app_core::OtaData data;
  data.phase = app_core::OtaPhase::Failed;
  data.detail = reason;
  publish_progress(data);
}

// Opens the URL, following redirects, and leaves the client positioned to read
// the body. Returns the final status code, or a negative value if the request
// could not be made at all.
//
// esp_http_client only follows redirects inside esp_http_client_perform(); the
// open/fetch_headers/read path this file needs in order to stream into flash
// never reaches that code, so a 302 arrives as the response. Every GitHub
// release download is a 302 to release-assets.githubusercontent.com, so
// without this the one case the feature exists for is the one that fails -
// reported, confusingly, as "the host returned an error".
//
// esp_http_client_set_redirection is IDF's own function for this, the same one
// perform() calls, so the URL rewriting is not reimplemented here.
int open_following_redirects(esp_http_client_handle_t client,
                             bool restrict_to_github) {
  constexpr int kMaxRedirects = 5;
  for (int attempt = 0; attempt <= kMaxRedirects; ++attempt) {
    if (esp_http_client_open(client, 0) != ESP_OK) return -1;
    esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    const bool redirect = status == 301 || status == 302 || status == 303 ||
                          status == 307 || status == 308;
    if (!redirect) return status;
    if (restrict_to_github) {
      // A verified pull only ever follows GitHub's own asset redirect
      // (github.com -> release-assets.githubusercontent.com). Anything
      // else means the download left the publisher's infrastructure, and
      // its checksum would then be verified against bytes from a host
      // the release never named. -2 marks this refusal distinctly from a
      // transport failure so the log can say which gate fired.
      char* location = nullptr;
      const esp_err_t header_err =
          esp_http_client_get_header(client, "Location", &location);
      if (header_err != ESP_OK || location == nullptr ||
          !is_trusted_redirect_target(location)) {
        ESP_LOGE(kTag, "refusing redirect to an untrusted target");
        return -2;
      }
    }
    if (esp_http_client_set_redirection(client) != ESP_OK) return status;
    // The body of the redirect response has to be drained before the socket
    // can carry the next request.
    esp_http_client_close(client);
    ESP_LOGI(kTag, "following HTTP %d redirect", status);
  }
  ESP_LOGE(kTag, "too many redirects");
  return -1;
}

}  // namespace

PullResult pull_from_url(const std::string& url) {
  return pull_from_url(url, "", 0);
}

PullResult pull_from_url(const std::string& url,
                         const std::string& expected_sha256_hex,
                         uint64_t expected_size) {
  // Empty expectation is the manual form's marker (see the delegating
  // overload above); any expectation at all turns every gate below on.
  const bool verified_pull = !expected_sha256_hex.empty() || expected_size != 0;
  if (verified_pull) {
    // Refuse before any network traffic: a verified pull without a usable
    // published checksum and size has nothing to verify against, and
    // silently degrading to the manual form would arm a slot on the
    // strength of headers alone.
    if (!valid_sha256_hex(expected_sha256_hex) || expected_size == 0) {
      ESP_LOGE(kTag, "refusing verified pull without a valid checksum/size");
      report_failure("Release was not verified; refused");
      return PullResult::ChecksumMismatch;
    }
    if (!is_trusted_redirect_target(url)) {
      ESP_LOGE(kTag, "refusing verified pull from an untrusted host");
      report_failure("Release URL is not trusted; refused");
      return PullResult::ChecksumMismatch;
    }
  }

  if (url.rfind("https://", 0) != 0) {
    // Plain HTTP would let anything on the path substitute the firmware. The
    // image validator would still reject a non-image, but it cannot tell a
    // genuine build from an attacker's genuine-looking one.
    ESP_LOGE(kTag, "refusing a non-HTTPS firmware URL");
    report_failure("Firmware URL must be https");
    return PullResult::InsecureUrl;
  }

  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.timeout_ms = kTimeoutMs;
  config.crt_bundle_attach = esp_crt_bundle_attach;
  // Release builds of a firmware host commonly redirect to a CDN or to a
  // versioned object; without this the body would be the redirect page and
  // the validator would (correctly, but confusingly) call it not-firmware.
  config.disable_auto_redirect = false;

  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    report_failure("Could not start the download");
    return PullResult::TransportFailed;
  }

  struct Closer {
    esp_http_client_handle_t client;
    ~Closer() {
      esp_http_client_close(client);
      esp_http_client_cleanup(client);
    }
  } closer{client};

  const int status = open_following_redirects(client, verified_pull);
  if (status == -2) {
    report_failure("Firmware redirect was not trusted");
    return PullResult::ChecksumMismatch;
  }
  if (status < 0) {
    report_failure("Could not reach the firmware host");
    return PullResult::TransportFailed;
  }
  if (status != 200) {
    ESP_LOGE(kTag, "firmware host answered HTTP %d", status);
    report_failure("Firmware host returned an error");
    return PullResult::TransportFailed;
  }
  const int64_t content_length = esp_http_client_get_content_length(client);

  if (verified_pull && content_length > 0 &&
      static_cast<uint64_t>(content_length) != expected_size) {
    // The host is already describing different bytes than the release
    // published. Fail here, before a slot is erased, rather than after
    // writing them.
    ESP_LOGE(kTag, "firmware size %lld does not match release size %llu",
             static_cast<long long>(content_length),
             static_cast<unsigned long long>(expected_size));
    report_failure("Firmware size mismatch; nothing installed");
    return PullResult::ChecksumMismatch;
  }

  // A chunked response reports -1. That is workable - Session simply shows
  // WORKING instead of a percentage - so it is not treated as a failure.
  // A verified pull knows its size regardless, so the panel gets a real
  // percentage either way.
  const std::size_t total =
      content_length > 0 ? static_cast<std::size_t>(content_length)
                         : (verified_pull
                                ? static_cast<std::size_t>(expected_size)
                                : 0);
  ESP_LOGW(kTag, "pulling firmware, %s",
           total > 0 ? "size known" : "size unknown (chunked)");

  Session session(total);
  auto buffer = std::make_unique<uint8_t[]>(kChunkBytes);
  // Streaming SHA-256 over exactly the bytes that arrive, fed in the same
  // loop that writes them. The context lives on this task's stack (the
  // pull task has 16 KiB of internal RAM) and costs no heap.
  mbedtls_sha256_context sha;
  if (verified_pull) mbedtls_sha256_init(&sha);
  for (;;) {
    const int read = esp_http_client_read(
        client, reinterpret_cast<char*>(buffer.get()), kChunkBytes);
    if (read < 0) {
      ESP_LOGE(kTag, "firmware download broke off after %u bytes",
               static_cast<unsigned>(session.written()));
      report_failure("Download interrupted");
      return PullResult::TransportFailed;
    }
    if (read == 0) {
      // esp_http_client_read returns 0 at end of body, and also on a closed
      // connection mid-transfer. is_complete_data_received distinguishes the
      // two; without it a truncated download would be finalised as if whole
      // and only caught later by the image's own hash - if at all.
      if (!esp_http_client_is_complete_data_received(client)) {
        ESP_LOGE(kTag, "firmware download truncated at %u bytes",
                 static_cast<unsigned>(session.written()));
        report_failure("Download truncated");
        return PullResult::TransportFailed;
      }
      break;
    }
    if (verified_pull) {
      mbedtls_sha256_update(&sha, buffer.get(),
                            static_cast<size_t>(read));
      if (static_cast<uint64_t>(session.written()) +
              static_cast<uint64_t>(read) >
          expected_size) {
        // More bytes than the release published: stop before writing past
        // the described image. (esp_ota_write would refuse at the slot
        // boundary eventually, but "eventually" is after a full wrong
        // download.)
        ESP_LOGE(kTag, "firmware larger than release size %llu",
                 static_cast<unsigned long long>(expected_size));
        mbedtls_sha256_free(&sha);
        report_failure("Firmware size mismatch; nothing installed");
        return PullResult::ChecksumMismatch;
      }
    }
    const esp_err_t written =
        session.write(buffer.get(), static_cast<std::size_t>(read));
    if (written == ESP_ERR_INVALID_VERSION) {
      ESP_LOGE(kTag, "downloaded file rejected: %s",
               image_verdict_message(session.verdict()));
      report_failure(image_verdict_message(session.verdict()));
      return PullResult::ImageRejected;
    }
    if (written != ESP_OK) {
      report_failure("Could not write to flash");
      return PullResult::WriteFailed;
    }
  }

  if (verified_pull) {
    // The gate Session::finish() must not precede: size and SHA-256 of
    // what actually arrived, against what the release published. Only
    // past this point may the slot be armed; on mismatch the Session's
    // destructor aborts the handle and the running image is untouched.
    if (static_cast<uint64_t>(session.written()) != expected_size) {
      ESP_LOGE(kTag, "firmware byte count %u does not match release size %llu",
               static_cast<unsigned>(session.written()),
               static_cast<unsigned long long>(expected_size));
      report_failure("Firmware size mismatch; nothing installed");
      return PullResult::ChecksumMismatch;
    }
    uint8_t digest[32];
    mbedtls_sha256_finish(&sha, digest);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string actual;
    actual.reserve(64);
    for (const uint8_t byte : digest) {
      actual.push_back(kHex[byte >> 4]);
      actual.push_back(kHex[byte & 0x0F]);
    }
    if (!sha256_hex_equal(actual, expected_sha256_hex)) {
      ESP_LOGE(kTag, "firmware SHA-256 mismatch (got %s)", actual.c_str());
      report_failure("Firmware checksum mismatch; nothing installed");
      return PullResult::ChecksumMismatch;
    }
    ESP_LOGI(kTag, "firmware SHA-256 verified against release metadata");
  }

  const esp_err_t finished = session.finish();
  if (finished != ESP_OK) {
    ESP_LOGE(kTag, "downloaded image failed finalisation: %s",
             esp_err_to_name(finished));
    report_failure(finished == ESP_ERR_INVALID_SIZE
                       ? "Download ended before a complete header"
                       : "Image failed its own integrity check");
    return PullResult::ImageRejected;
  }
  return PullResult::Armed;
}

const char* pull_result_message(PullResult result) {
  switch (result) {
    case PullResult::Armed:
      return "Firmware armed; restart to verify";
    case PullResult::InsecureUrl:
      return "Firmware URL must be https";
    case PullResult::TransportFailed:
      return "Could not download the firmware";
    case PullResult::ImageRejected:
      return "Downloaded file is not valid firmware";
    case PullResult::WriteFailed:
      return "Could not write the firmware to flash";
    case PullResult::ChecksumMismatch:
      return "Firmware did not match the release checksum";
  }
  return "Update failed";
}

namespace {

// Genuinely writes flash (pull_from_url() feeds ota::Session, which calls
// esp_ota_write()), so unlike modules/audio's tone/sweep tasks and
// main/app_main.cpp's update_check_task, this one's stack must stay in
// internal RAM - a task whose stack lives in PSRAM must never run while the
// flash cache is disabled, which is exactly the window a flash write opens
// (see freertos/Kconfig's FREERTOS_TASK_CREATE_ALLOW_EXT_MEM help text).
// Nothing here moves to PSRAM.
//
// One at a time, refused rather than allowed to race: without this, the
// settings row's install action and a POST /ota-url arriving over the LAN
// at the same moment could each start a pull_task, and two ota::Session
// instances would then call esp_ota_begin()/esp_ota_write() against the
// same partition concurrently - a genuine latent defect, found while this
// module was being changed for an unrelated reason, not something the two
// concurrent-pull case had ever been exercised against. Same non-blocking
// try-lock shape as modules/audio's g_playback_busy, for the same reason:
// refuse cleanly and immediately rather than block the caller (the LVGL
// thread, or an HTTP handler) until a slot frees up.
SemaphoreHandle_t g_pull_busy = nullptr;

// Lazily created on first use, same reasoning as modules/audio's
// claim_playback_slot(): nothing needs this before the first pull request.
bool claim_pull_slot() {
  if (g_pull_busy == nullptr) {
    g_pull_busy = xSemaphoreCreateBinary();
    if (g_pull_busy == nullptr) return false;
    xSemaphoreGive(g_pull_busy);  // seed with one token: "available"
  }
  return xSemaphoreTake(g_pull_busy, 0) == pdTRUE;
}

// Everything one pull needs, handed over by value: the URL plus, for a
// verified pull, the size and SHA-256 to hold it to. An empty checksum and
// zero size are the manual form and turn verified_pull off inside
// pull_from_url.
struct PullRequest {
  std::string url;
  std::string sha256_hex;
  uint64_t size = 0;
};

void pull_task(void* argument) {
  // Owns the copy the caller handed over, so the URL cannot go out of scope
  // while the download is still running.
  std::unique_ptr<PullRequest> request(static_cast<PullRequest*>(argument));
  // Started by a person, possibly long after the last scheduled window closed:
  // bring the link up before the download needs it, and let go of it when it
  // is over - a Session takes the same hold once the image starts arriving.
  hold_link();
  if (!connectivity::wait_online(30'000)) {
    ESP_LOGW(kTag, "no network for the pull");
  }
  const PullResult result =
      pull_from_url(request->url, request->sha256_hex, request->size);
  if (result == PullResult::Armed) {
    ESP_LOGW(kTag, "pulled firmware armed; restarting");
    esp_restart();  // Does not return; nothing left to release.
  }
  // pull_from_url already put the reason on the panel. Nothing to reboot for;
  // the running image is untouched and the carousel simply carries on.
  ESP_LOGE(kTag, "firmware pull failed: %s", pull_result_message(result));
  release_link();
  xSemaphoreGive(g_pull_busy);
  vTaskDelete(nullptr);
}

}  // namespace

bool start_pull(const std::string& url) {
  return start_pull(url, "", 0);
}

bool start_pull(const std::string& url,
                const std::string& expected_sha256_hex,
                uint64_t expected_size) {
  if (!claim_pull_slot()) {
    ESP_LOGW(kTag, "firmware pull refused: a pull is already in progress");
    return false;
  }
  auto owned = std::make_unique<PullRequest>(
      PullRequest{url, expected_sha256_hex, expected_size});
  // 16384 B: 4096 would not survive the TLS handshake. weather_monitor_task
  // needed this much for the handshake alone, and this additionally holds a
  // 4 KiB read buffer. Internal RAM - see pull_task's own comment for why
  // this one cannot move to PSRAM the way the other two on-demand tasks in
  // this same pass did.
  if (xTaskCreate(&pull_task, "ota_pull", 16384, owned.get(),
                  tskIDLE_PRIORITY + 1, nullptr) != pdPASS) {
    ESP_LOGE(kTag,
             "firmware pull task creation failed: free internal=%u largest "
             "block=%u",
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(
                 heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
    xSemaphoreGive(g_pull_busy);
    return false;
  }
  // The task owns it now.
  (void)owned.release();
  return true;
}

}  // namespace ota
