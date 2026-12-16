#include "ota_pull.hpp"
#include "connectivity.hpp"

#include <esp_app_desc.h>
#include <esp_crt_bundle.h>
#include <esp_flash.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/sha256.h>

#include <memory>

#include "ota_release_trust.hpp"
#include "ota_session.hpp"
#include "ota_version.hpp"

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

// Redirect capture, filled by the HTTP_EVENT_ON_HEADER handler below.
// Reset before every hop; a redirect response must contribute exactly
// one Location or the hop is refused.
struct RedirectCapture {
  std::string location;
  int location_count = 0;
};

bool header_key_is(const char* key, const char* wanted) {
  // ASCII case-insensitive equality, spelled out rather than relying on
  // strcasecmp's header availability: header names are case-insensitive
  // by RFC and a host may send "location".
  while (*key != '\0' && *wanted != '\0') {
    char a = *key;
    char b = *wanted;
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
    if (a != b) return false;
    ++key;
    ++wanted;
  }
  return *key == '\0' && *wanted == '\0';
}

esp_err_t on_http_event(esp_http_client_event_t* event) {
  if (event->event_id != HTTP_EVENT_ON_HEADER || event->header_key == nullptr ||
      event->header_value == nullptr) {
    return ESP_OK;
  }
  if (!header_key_is(event->header_key, "Location")) return ESP_OK;
  auto* capture = static_cast<RedirectCapture*>(event->user_data);
  if (capture == nullptr) return ESP_OK;
  capture->location_count += 1;
  if (capture->location_count == 1) {
    // header_value is the complete value of this header line as the
    // client reassembled it; copying it wholesale is what "unique and
    // complete" means here. A second Location bumps the count and the
    // hop is refused below, first value or not.
    capture->location = event->header_value;
  }
  return ESP_OK;
}


}  // namespace

PullResult pull_from_url(const std::string& url) {
  return pull_from_url(url, "", 0, "");
}

PullResult pull_from_url(const std::string& url,
                         const std::string& expected_sha256_hex,
                         uint64_t expected_size,
                         const std::string& expected_tag) {
  // Empty expectations are the manual form's marker (see the delegating
  // overload above); any expectation at all turns every gate below on.
  const bool verified_pull = !expected_sha256_hex.empty() || expected_size != 0 ||
                             !expected_tag.empty();
  std::string expected_descriptor_version;
  uint32_t device_flash_mib = 0;
  if (verified_pull) {
    // Refuse before any network traffic: a verified pull without a usable
    // published checksum, size, and strict tag has nothing to verify
    // against, and silently degrading to the manual form would arm a
    // slot on the strength of headers alone.
    expected_descriptor_version = strict_tag_version(expected_tag);
    if (!valid_sha256_hex(expected_sha256_hex) ||
        !size_fits_slot(expected_size, UINT64_MAX) ||
        expected_descriptor_version.empty()) {
      ESP_LOGE(kTag,
               "refusing verified pull without a valid checksum/size/tag");
      report_failure("Release was not verified; refused");
      return PullResult::ChecksumMismatch;
    }
    // Bound to this device before connecting: strictly newer than what
    // is running (no downgrade through a stale offer), and the published
    // size must fit the slot this update would actually land in.
    const esp_app_desc_t* running_desc = esp_app_get_description();
    const std::string running =
        running_desc != nullptr ? running_desc->version : "";
    const esp_partition_t* next_slot =
        esp_ota_get_next_update_partition(nullptr);
    const uint64_t slot_size =
        next_slot != nullptr ? static_cast<uint64_t>(next_slot->size) : 0;
    if (!is_newer(expected_tag, running) ||
        !size_fits_slot(expected_size, slot_size)) {
      ESP_LOGE(kTag,
               "refusing verified pull: tag=%s running=%s newer=%d "
               "size=%llu slot=%llu",
               expected_tag.c_str(), running.c_str(),
               is_newer(expected_tag, running) ? 1 : 0,
               static_cast<unsigned long long>(expected_size),
               static_cast<unsigned long long>(slot_size));
      report_failure("Release is not newer or does not fit; refused");
      return PullResult::ChecksumMismatch;
    }
    // Exact URL, not merely a trusted host: the one URL this tag and its
    // asset imply under the configured repository. A same-host look-alike
    // (wrong asset, another repo, an older tag's path) never connects.
    if (url != expected_release_download_url(CONFIG_OTA_RELEASE_REPO,
                                             expected_tag)) {
      ESP_LOGE(kTag, "refusing verified pull from a non-exact release URL");
      report_failure("Release URL is not trusted; refused");
      return PullResult::ChecksumMismatch;
    }
    // C-1 device profile, measured on this device before connecting -
    // and therefore before any erase: flash capacity and PSRAM total
    // from the IDF capacity APIs, and factory / ota_0 / ota_1 / otadata
    // each compared field by field (type/subtype/offset/size) against
    // this repo's fixed partition table (kDevicePartitionExpectations).
    // The image side (16 MiB flash class) is judged in Session against
    // the measured flash before open_slot() erases. This proves the
    // supported configuration only: there is no model/serial readout
    // on this hardware, and none is pretended here. Manual rescue
    // routes carry no profile requirement.
    //
    // PSRAM is judged as a range, not an equality: heap_caps reports
    // the usable heap total, which sits up to a bootloader reserve
    // below the module's 8 MiB - an exact-equality gate would refuse
    // genuine target boards. 256 KiB of slack separates "8 MiB module
    // minus reserve" from a smaller-PSRAM variant.
    constexpr uint32_t kTargetFlashBytes = 16u << 20;
    constexpr std::size_t kTargetPsramBytes = 8u << 20;
    constexpr std::size_t kPsramReserveSlack = 256u << 10;
    uint32_t flash_bytes = 0;
    const bool flash_read_ok =
        esp_flash_get_size(nullptr, &flash_bytes) == ESP_OK;
    const std::size_t psram_bytes =
        heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    bool profile_ok = flash_read_ok && flash_bytes == kTargetFlashBytes &&
                      psram_bytes + kPsramReserveSlack >= kTargetPsramBytes &&
                      psram_bytes <= kTargetPsramBytes;
    const char* mismatch_label = nullptr;
    if (profile_ok) {
      for (const PartitionExpectation& expected :
           kDevicePartitionExpectations) {
        const esp_partition_t* partition = esp_partition_find_first(
            ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, expected.label);
        PartitionReading reading;
        if (partition != nullptr) {
          reading.found = true;
          reading.type = static_cast<uint8_t>(partition->type);
          reading.subtype = static_cast<uint8_t>(partition->subtype);
          reading.offset = partition->address;
          reading.size = partition->size;
        }
        if (!partition_matches(expected, reading)) {
          profile_ok = false;
          mismatch_label = expected.label;
          ESP_LOGE(kTag,
                   "refusing verified pull: partition %s does not match "
                   "the supported layout (found=%d type=%u subtype=%u "
                   "offset=0x%x size=0x%x)",
                   expected.label, reading.found ? 1 : 0,
                   static_cast<unsigned>(reading.type),
                   static_cast<unsigned>(reading.subtype),
                   static_cast<unsigned>(reading.offset),
                   static_cast<unsigned>(reading.size));
          break;
        }
      }
    }
    if (!profile_ok) {
      ESP_LOGE(kTag,
               "refusing verified pull: unsupported device configuration "
               "(flash_ok=%d flash=%u psram=%u partition=%s)",
               flash_read_ok ? 1 : 0, static_cast<unsigned>(flash_bytes),
               static_cast<unsigned>(psram_bytes),
               mismatch_label != nullptr ? mismatch_label : "-");
      report_failure("Device configuration not supported; refused");
      return PullResult::ChecksumMismatch;
    }
    device_flash_mib = flash_bytes / (1024u * 1024u);
  }

  if (url.rfind("https://", 0) != 0) {
    // Plain HTTP would let anything on the path substitute the firmware. The
    // image validator would still reject a non-image, but it cannot tell a
    // genuine build from an attacker's genuine-looking one.
    ESP_LOGE(kTag, "refusing a non-HTTPS firmware URL");
    report_failure("Firmware URL must be https");
    return PullResult::InsecureUrl;
  }

  // Redirects are followed by hand, one fresh client per hop. The
  // open/fetch_headers/read path never reaches esp_http_client's own
  // redirect handling inside perform(), so a GitHub release download
  // arrives as a 302 to release-assets.githubusercontent.com that this
  // loop must follow itself. Each hop validates its Location (from the
  // response-header event - the request-header getter reads what this
  // client sent, not what the server answered) before the next hop is
  // connected, and each hop gets a brand-new client: a TLS session
  // established for one host is never retargeted at another via
  // set_url, and no state (cookies, auth, partial buffering) crosses
  // hosts. The redirecting hop's client is closed and cleaned up before
  // the next is created.
  RedirectCapture capture;
  esp_http_client_handle_t client = nullptr;
  int status = -1;
  bool redirect_refused = false;
  std::string current_url = url;
  constexpr int kMaxRedirects = 5;
  for (int attempt = 0; attempt <= kMaxRedirects; ++attempt) {
    capture = RedirectCapture{};
    esp_http_client_config_t config = {};
    config.url = current_url.c_str();
    config.timeout_ms = kTimeoutMs;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = on_http_event;
    config.user_data = &capture;
    // Manual following, as above: disable_auto_redirect stays false so
    // perform()-style handling never engages on paths that reach it.
    config.disable_auto_redirect = false;

    client = esp_http_client_init(&config);
    if (client == nullptr) {
      report_failure("Could not start the download");
      return PullResult::TransportFailed;
    }
    if (esp_http_client_open(client, 0) != ESP_OK) {
      esp_http_client_cleanup(client);
      report_failure("Could not reach the firmware host");
      return PullResult::TransportFailed;
    }
    esp_http_client_fetch_headers(client);
    status = esp_http_client_get_status_code(client);
    const bool redirect = status == 301 || status == 302 || status == 303 ||
                          status == 307 || status == 308;
    if (!redirect) break;
    const bool location_ok =
        capture.location_count == 1 && !capture.location.empty() &&
        capture.location.rfind("https://", 0) == 0 &&
        (!verified_pull || is_trusted_redirect_target(capture.location));
    if (!location_ok) {
      ESP_LOGE(kTag,
               "refusing redirect (count=%d): target not validated",
               capture.location_count);
      redirect_refused = true;
      break;
    }
    current_url = capture.location;
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    client = nullptr;
    ESP_LOGI(kTag, "following HTTP %d redirect", status);
  }
  if (redirect_refused) {
    esp_http_client_cleanup(client);
    report_failure("Firmware redirect was not trusted");
    return PullResult::ChecksumMismatch;
  }
  if (client == nullptr) {
    // Every attempt was a validated redirect and the hop budget ran out.
    ESP_LOGE(kTag, "too many redirects");
    report_failure("Firmware host redirected too many times");
    return PullResult::TransportFailed;
  }

  struct Closer {
    esp_http_client_handle_t client;
    ~Closer() {
      esp_http_client_close(client);
      esp_http_client_cleanup(client);
    }
  } closer{client};

  if (status != 200) {
    ESP_LOGE(kTag, "firmware host answered HTTP %d", status);
    report_failure("Firmware host returned an error");
    return PullResult::TransportFailed;
  }
  const int64_t content_length = esp_http_client_get_content_length(client);

  if (verified_pull && content_length == 0) {
    // An explicitly empty body can never become the published asset
    // (size_fits_slot already refused a zero expected size). Refuse here,
    // before a Session exists, rather than streaming zero bytes into a
    // mismatch discovered only at the end.
    ESP_LOGE(kTag, "firmware host sent an empty body; refusing");
    report_failure("Firmware host sent an empty body; refused");
    return PullResult::ChecksumMismatch;
  }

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
  if (verified_pull) {
    // Pre-erase identity gate: the descriptor version inside the bytes
    // must be the offered release's strict version. Set before the first
    // byte is fed, judged inside Session before any erase.
    session.expect_descriptor_version(expected_descriptor_version);
    session.expect_flash_class_mib(device_flash_mib);
  }
  auto buffer = std::make_unique<uint8_t[]>(kChunkBytes);
  // Streaming SHA-256 over exactly the bytes that arrive, fed in the same
  // loop that writes them. The context lives on this task's stack (the
  // pull task has 16 KiB of internal RAM) and costs no heap. The guard
  // frees it on every exit path - there are several returns below and
  // each one used to be a chance to leak or, worse, to skip starts().
  struct ShaGuard {
    mbedtls_sha256_context ctx;
    bool live = false;
    ~ShaGuard() {
      if (live) mbedtls_sha256_free(&ctx);
    }
  } sha;
  if (verified_pull) {
    mbedtls_sha256_init(&sha.ctx);
    sha.live = true;
    // starts() is not optional on this target: init alone leaves the
    // context's mode at whatever the hardware accelerator defaults to,
    // and only starts(ctx, 0) selects SHA-256 proper. Every return is
    // checked - a failed step means the digest cannot be trusted, and
    // an untrusted digest must fail the pull, not pass unverified.
    if (mbedtls_sha256_starts(&sha.ctx, 0) != 0) {
      ESP_LOGE(kTag, "SHA-256 start failed; refusing verified pull");
      report_failure("Firmware verification unavailable; refused");
      return PullResult::ChecksumMismatch;
    }
  }
  // Bytes off the wire, counted here and nowhere else. Session's written
  // count lags during the prefix hold-back and counts flash acceptance,
  // not arrival; the size gate belongs on arrival.
  uint64_t received = 0;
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
    received += static_cast<uint64_t>(read);
    if (verified_pull) {
      if (mbedtls_sha256_update(&sha.ctx, buffer.get(),
                                static_cast<size_t>(read)) != 0) {
        ESP_LOGE(kTag, "SHA-256 update failed after %llu bytes",
                 static_cast<unsigned long long>(received));
        report_failure("Firmware verification failed; refused");
        return PullResult::ChecksumMismatch;
      }
      if (received > expected_size) {
        // More bytes than the release published: stop before writing past
        // the described image. (esp_ota_write would refuse at the slot
        // boundary eventually, but "eventually" is after a full wrong
        // download.)
        ESP_LOGE(kTag, "firmware larger than release size %llu",
                 static_cast<unsigned long long>(expected_size));
        report_failure("Firmware size mismatch; nothing installed");
        return PullResult::ChecksumMismatch;
      }
    }
    const esp_err_t written =
        session.write(buffer.get(), static_cast<std::size_t>(read));
    if (written == ESP_ERR_INVALID_VERSION) {
      if (session.verdict() == ImageVerdict::Ok) {
        // Valid ESP32-S3 application, wrong release identity: the one
        // rejection that is not about the file's shape.
        ESP_LOGE(kTag,
                 "downloaded image version %s is not the offered "
                 "release %s",
                 session.image().version.c_str(),
                 expected_descriptor_version.c_str());
        report_failure("Firmware is not the offered release");
        return PullResult::ImageRejected;
      }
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
    if (received != expected_size) {
      ESP_LOGE(kTag, "firmware byte count %llu does not match release size %llu",
               static_cast<unsigned long long>(received),
               static_cast<unsigned long long>(expected_size));
      report_failure("Firmware size mismatch; nothing installed");
      return PullResult::ChecksumMismatch;
    }
    uint8_t digest[32];
    if (mbedtls_sha256_finish(&sha.ctx, digest) != 0) {
      ESP_LOGE(kTag, "SHA-256 finish failed");
      report_failure("Firmware verification failed; refused");
      return PullResult::ChecksumMismatch;
    }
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
// One at a time, refused rather than allowed to race - and not just
// against another pull. The write lock is the shared ota::claim_write_lock()
// (ota_session.hpp): the settings row, a POST /ota-url, a verified
// /update-install, and a browser POST /ota upload all claim the same
// mutex, held from operation start until failure cleanup or reboot.
// (This file used to keep a private binary semaphore whose lazy creation
// was itself racy, and the browser upload had no lock at all - two
// writers could erase the same slot concurrently. Both defects are gone
// by construction now: one lock, created under the runtime's static-init
// guard, claimed synchronously in start_pull below.)

// Everything one pull needs, handed over by value: the URL plus, for a
// verified pull, the size, SHA-256, and tag to hold it to. All-empty
// expectations are the manual form and turn verified_pull off inside
// pull_from_url.
struct PullRequest {
  std::string url;
  std::string sha256_hex;
  uint64_t size = 0;
  std::string tag;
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
  const PullResult result = pull_from_url(request->url, request->sha256_hex,
                                          request->size, request->tag);
  if (result == PullResult::Armed) {
    ESP_LOGW(kTag, "pulled firmware armed; restarting");
    esp_restart();  // Does not return; the write lock stays held to reset.
  }
  // pull_from_url already put the reason on the panel, and its Session
  // has been destroyed by now - the erase/write handle is cleaned up, so
  // releasing the write lock here is the "failure cleanup, then release"
  // ordering the lock contract requires. Nothing to reboot for; the
  // running image is untouched and the carousel simply carries on.
  ESP_LOGE(kTag, "firmware pull failed: %s", pull_result_message(result));
  // Explicitly free the request before self-deleting: vTaskDelete never
  // returns and never runs this stack's destructors, so without the
  // reset the PullRequest (and its strings) leak on every pull. Order:
  // transport already stopped and Session destroyed inside
  // pull_from_url, then the request, then the link hold, then the
  // write permit - the same cleanup sequence every route follows.
  request.reset();
  release_link();
  release_write_lock();
  vTaskDelete(nullptr);
}

}  // namespace

bool start_pull(const std::string& url) {
  return start_pull(url, "", 0, "");
}

bool start_pull(const std::string& url,
                const std::string& expected_sha256_hex,
                uint64_t expected_size,
                const std::string& expected_tag) {
  // Claimed synchronously, before any task exists: a busy device refuses
  // the caller (LVGL thread or HTTP handler) immediately instead of
  // queueing a second writer behind the first.
  if (!claim_write_lock()) {
    ESP_LOGW(kTag, "firmware pull refused: a write is already in progress");
    return false;
  }
  auto owned = std::make_unique<PullRequest>(
      PullRequest{url, expected_sha256_hex, expected_size, expected_tag});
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
    release_write_lock();
    return false;
  }
  // The task owns it now.
  (void)owned.release();
  return true;
}

}  // namespace ota
