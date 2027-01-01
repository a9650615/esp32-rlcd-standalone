#pragma once

#include <cstdint>
#include <string>

namespace ota {

struct ReleaseInfo {
  bool ok = false;
  // Tag as published, e.g. "v0.2.0". Empty when the query failed.
  std::string version;
  // Download URL of the release's firmware asset.
  std::string firmware_url;
  // Size in bytes of that asset as published in the release metadata, and
  // its SHA-256 hex (bare, lowercase) from the asset's "digest" field.
  // Both stay empty/zero when the metadata did not carry them - which is
  // exactly the case `verified` exists to refuse.
  uint64_t firmware_size = 0;
  std::string firmware_sha256;
  // True only when every trust gate passed (ota_release_trust.hpp): stable
  // (not draft, not prerelease), the exact expected app asset name, a
  // download URL under the configured repository, and a size + SHA-256
  // from the release metadata that are present and plausible. An
  // unverified release is reported, never offered for install.
  bool verified = false;
  // True only when `version` parsed, is strictly newer than the running
  // image, and `verified` holds. Never inferred from "the tag differs" -
  // see ota_version.hpp. Downgrades and same-version offers are false.
  bool update_available = false;
  // ASCII, safe for the panel and the settings page.
  std::string message;
  // Excerpt of the release's own body text, already run through
  // ota_notes.hpp's sanitize_release_notes() - ASCII-safe for this panel's
  // fixed font set and truncated to a short excerpt, never the raw
  // markdown. Empty whenever the release has no body, the field did not
  // parse, or the raw text was not renderable (see ota_notes.hpp for why
  // that is a real, expected case and not a bug) - which reads on screen as
  // no notes, not as a failed request.
  std::string notes;
};

// Asks a GitHub repository for its latest release and reports whether it
// carries firmware newer than what is running.
//
// Read-only: it never installs anything. Handing the returned firmware_url to
// pull_from_url is a separate, deliberate step, so a check cannot turn into an
// unattended reflash by accident.
//
// Blocking, holds a TLS session and a response buffer; call from a task with
// room for both, never from the LVGL thread.
ReleaseInfo check_latest_release();

}  // namespace ota
