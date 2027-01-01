#include "ota_release.hpp"

#include <cJSON.h>
#include <esp_app_desc.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <sdkconfig.h>

#include <memory>
#include <vector>

#include "ota_notes.hpp"
#include "ota_release_trust.hpp"
#include "ota_version.hpp"

namespace ota {
namespace {

constexpr char kTag[] = "ota";
constexpr int kTimeoutMs = 15'000;
// A release payload with a few assets runs a few KiB. 16 KiB is generous
// enough for a verbose release body while still bounding what an unexpected
// response can make this allocate.
//
// Confirmed rather than assumed: the release body (extracted below,
// alongside tag_name) is exactly the "verbose release body" this was
// already sized for, so no change was needed here to carry it.
constexpr std::size_t kMaxResponseBytes = 16 * 1024;
// A plain character-count budget for the settings row's tiny status line
// (components/ui/render_settings.cpp's full-width `status` row), not a
// pixel-measured fit - see ota_notes.hpp's own comment on why. Short on
// purpose: that row has room for a few words next to the update message,
// not a changelog.
constexpr std::size_t kMaxNotesChars = 80;

const char* running_version() {
  const esp_app_desc_t* desc = esp_app_get_description();
  return desc != nullptr ? desc->version : "";
}

// One release asset's install-relevant metadata. Size stays 0 and the URL
// empty when the JSON did not carry them - check_latest_release treats
// either as "not verified", never as a default to assume.
struct FoundAsset {
  std::string url;
  uint64_t size = 0;
  std::string sha256_hex;
};

// Finds the release's one expected application asset by exact name
// (ota_release_trust.hpp's expected_asset_name), and lifts its size and
// SHA-256 digest out of the same object. Selection by exact name rather
// than by suffix: a release may also carry bootloader.bin or a merged
// flash image, and which of several ".bin" assets JSON lists first must
// never decide what gets written into an app slot.
FoundAsset find_asset(const cJSON* release, const std::string& tag) {
  FoundAsset found;
  const cJSON* assets = cJSON_GetObjectItemCaseSensitive(release, "assets");
  if (!cJSON_IsArray(assets)) return found;
  const std::string wanted = expected_asset_name(tag);
  const cJSON* asset = nullptr;
  cJSON_ArrayForEach(asset, assets) {
    const cJSON* name = cJSON_GetObjectItemCaseSensitive(asset, "name");
    if (!cJSON_IsString(name) || wanted != name->valuestring) continue;
    const cJSON* url =
        cJSON_GetObjectItemCaseSensitive(asset, "browser_download_url");
    if (cJSON_IsString(url)) found.url = url->valuestring;
    const cJSON* size = cJSON_GetObjectItemCaseSensitive(asset, "size");
    if (cJSON_IsNumber(size)) {
      // Integral or nothing: a fractional or negative size is a malformed
      // release, and truncating it would invent a size the publisher
      // never stated. Failure leaves size 0, which the verified gate
      // refuses.
      json_number_to_uint64(size->valuedouble, found.size);
    }
    const cJSON* digest = cJSON_GetObjectItemCaseSensitive(asset, "digest");
    if (cJSON_IsString(digest)) {
      // A digest that does not parse leaves sha256_hex empty, which the
      // verified gate below refuses. Parsing here rather than trusting
      // the raw field keeps one malformed value from reaching the
      // comparison in pull_from_url looking usable.
      parse_sha256_digest(digest->valuestring, found.sha256_hex);
    }
    break;
  }
  return found;
}

// Size of the slot the next update would be written into, or 0 when there
// is none to ask. The verified gate compares the published asset size
// against this, so an oversized asset is refused at check time rather
// than failing halfway through a download.
uint64_t next_update_slot_size() {
  const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
  return next != nullptr ? static_cast<uint64_t>(next->size) : 0;
}

}  // namespace

ReleaseInfo check_latest_release() {
  ReleaseInfo info;
  const std::string url = std::string("https://api.github.com/repos/") +
                          CONFIG_OTA_RELEASE_REPO + "/releases/latest";

  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.timeout_ms = kTimeoutMs;
  config.crt_bundle_attach = esp_crt_bundle_attach;

  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (client == nullptr) {
    info.message = "Could not start the update check";
    return info;
  }
  struct Closer {
    esp_http_client_handle_t client;
    ~Closer() {
      esp_http_client_close(client);
      esp_http_client_cleanup(client);
    }
  } closer{client};

  // GitHub rejects API requests without a User-Agent, and the error it returns
  // for that looks like any other 403, so it is worth setting explicitly
  // rather than debugging later.
  esp_http_client_set_header(client, "User-Agent", "esp32-rlcd-standalone");
  esp_http_client_set_header(client, "Accept", "application/vnd.github+json");

  if (esp_http_client_open(client, 0) != ESP_OK) {
    info.message = "Could not reach GitHub";
    return info;
  }
  esp_http_client_fetch_headers(client);
  const int status = esp_http_client_get_status_code(client);
  if (status == 404) {
    // Distinguished from a generic failure because it is the answer for a
    // repository that simply has no releases yet, which is not an error the
    // user can act on by retrying.
    info.message = "No releases published yet";
    ESP_LOGI(kTag, "update check: repository has no releases");
    return info;
  }
  if (status == 403) {
    info.message = "GitHub rate limit reached; try later";
    return info;
  }
  if (status != 200) {
    ESP_LOGW(kTag, "update check: GitHub answered HTTP %d", status);
    info.message = "GitHub returned an error";
    return info;
  }

  std::string body;
  std::vector<char> chunk(1024);
  while (body.size() < kMaxResponseBytes) {
    const int read = esp_http_client_read(client, chunk.data(), chunk.size());
    if (read < 0) {
      info.message = "Update check interrupted";
      return info;
    }
    if (read == 0) break;
    body.append(chunk.data(), static_cast<std::size_t>(read));
  }

  cJSON* root = cJSON_Parse(body.c_str());
  if (root == nullptr) {
    info.message = "Could not read GitHub's answer";
    return info;
  }
  std::unique_ptr<cJSON, void (*)(cJSON*)> owned(root, [](cJSON* p) {
    cJSON_Delete(p);
  });

  const cJSON* tag = cJSON_GetObjectItemCaseSensitive(root, "tag_name");
  if (!cJSON_IsString(tag)) {
    info.message = "Release has no version tag";
    return info;
  }
  info.version = tag->valuestring;

  // GitHub returns "body": null for a release with no description, so this
  // checks the type rather than assuming a string - same defensive shape as
  // every other field pulled out of this response. See ota_notes.hpp for why
  // free text from here is trustworthy at all, and why it still might not
  // survive the trip to the panel.
  const cJSON* body_field = cJSON_GetObjectItemCaseSensitive(root, "body");
  if (cJSON_IsString(body_field)) {
    const ReleaseNotesResult sanitized =
        sanitize_release_notes_diagnostic(body_field->valuestring, kMaxNotesChars);
    info.notes = sanitized.text;
    if (sanitized.withheld_non_ascii) {
      // Diagnoses the character, not the body: a codepoint and an offset,
      // never the release text itself - that would defeat the point of a
      // component that never mirrors free text into the log ring wholesale.
      // Without this, a withheld body looks identical to no body at all,
      // which turns a one-keystroke authoring mistake into a mystery no
      // amount of staring at the settings row would explain.
      ESP_LOGI(kTag,
               "release notes withheld: byte 0x%02x at offset %u is not "
               "ASCII (after typography normalisation) - see ota_notes.hpp",
               sanitized.offending_byte,
               static_cast<unsigned>(sanitized.offending_offset));
    }
  }

  // Stable only, stated strictly. "/releases/latest" already excludes
  // drafts and prereleases, so this should never fire - it is here so
  // that if the endpoint's meaning ever changes, or the repository is
  // reconfigured, an unstable build is refused by this code rather than
  // by GitHub's current routing. Both fields must be present booleans
  // reading false: a missing or mistyped field is not evidence of
  // stability, and "absent means false" is how a shaped response would
  // smuggle a prerelease in.
  const cJSON* draft = cJSON_GetObjectItemCaseSensitive(root, "draft");
  const cJSON* prerelease =
      cJSON_GetObjectItemCaseSensitive(root, "prerelease");
  if (!cJSON_IsBool(draft) || !cJSON_IsBool(prerelease) ||
      cJSON_IsTrue(draft) || cJSON_IsTrue(prerelease)) {
    info.message = "Latest release is not a stable release";
    ESP_LOGW(kTag, "update check: %s is draft=%d prerelease=%d, refusing",
             info.version.c_str(), cJSON_IsTrue(draft) ? 1 : 0,
             cJSON_IsTrue(prerelease) ? 1 : 0);
    return info;
  }

  const FoundAsset asset = find_asset(root, info.version);
  info.firmware_url = asset.url;
  info.firmware_size = asset.size;
  info.firmware_sha256 = asset.sha256_hex;
  info.ok = true;

  if (info.firmware_url.empty()) {
    // A real release that carries no firmware under the expected name.
    // Reported rather than treated as "up to date", because the
    // difference matters to whoever published it.
    info.message = "Release " + info.version + " has no firmware attached";
    ESP_LOGW(kTag, "update check: %s carries no %s asset",
             info.version.c_str(), expected_asset_name(info.version).c_str());
    return info;
  }

  // Every gate that makes this release installable, in one place:
  // published size+checksum present, size fits the slot the update would
  // land in, and the download URL belongs to the configured repository
  // (the official one by default). Missing or implausible metadata is
  // "not verified" - reported as such, never offered for install, because
  // pull_from_url's checksum gate is only as good as the value it is
  // handed.
  const uint64_t slot_size = next_update_slot_size();
  // Exact URL for this tag under the configured repository, not merely
  // the repo prefix: an asset URL naming another tag's path or another
  // asset under the same prefix is not the release being checked.
  const bool exact_url =
      info.firmware_url ==
      expected_release_download_url(CONFIG_OTA_RELEASE_REPO, info.version);
  info.verified =
      valid_sha256_hex(info.firmware_sha256) &&
      size_fits_slot(info.firmware_size, slot_size) &&
      !strict_tag_version(info.version).empty() && exact_url;
  if (!info.verified) {
    ESP_LOGW(kTag,
             "update check: %s not verified (size=%llu slot=%llu sha_ok=%d "
             "url_exact=%d)",
             info.version.c_str(),
             static_cast<unsigned long long>(info.firmware_size),
             static_cast<unsigned long long>(slot_size),
             valid_sha256_hex(info.firmware_sha256) ? 1 : 0,
             exact_url ? 1 : 0);
  }

  const std::string running = running_version();
  const bool newer = is_newer(info.version, running);
  info.update_available = newer && info.verified;
  if (info.update_available) {
    info.message = "Update " + info.version + " ready - press again to install";
  } else if (newer) {
    info.message =
        "Update " + info.version + " found but not verified - refused";
  } else {
    info.message = "Up to date (latest is " + info.version + ")";
  }
  ESP_LOGI(kTag,
           "update check: running=%s latest=%s newer=%d verified=%d size=%llu",
           running.c_str(), info.version.c_str(), newer ? 1 : 0,
           info.verified ? 1 : 0,
           static_cast<unsigned long long>(info.firmware_size));
  return info;
}

}  // namespace ota
