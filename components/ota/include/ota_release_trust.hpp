#pragma once

#include <cstdint>
#include <string>

namespace ota {

// Pure trust decisions for the release-driven pull path. Everything here is
// ESP-free and allocation-light on purpose: these are the gates that decide
// whether a downloaded image may be armed, and they must be host-testable
// without a device, a network, or a TLS stack - the same reason
// ota_image.hpp's inspector is pure.
//
// The contract they encode: a release only becomes installable when every
// gate passes. Any single failure means "do not offer install", never
// "install anyway and hope". The manual URL fetch and the browser upload
// do not use these gates (see ota_pull.hpp); they are the operator's own
// deliberate override, reached only with the board in hand or its setup
// password.
//
// Parses a GitHub asset "digest" field ("sha256:<64 hex>") into the bare
// lowercase hex. A bare 64-hex string is also accepted, since other hosts
// publish that shape. Returns false on anything else - wrong length,
// non-hex characters, a different algorithm label - and leaves `hex_out`
// untouched in that case, so a partial parse can never be mistaken for a
// usable checksum.
bool parse_sha256_digest(const std::string& digest_field, std::string& hex_out);

// True when `hex` is exactly 64 hexadecimal characters (either case).
bool valid_sha256_hex(const std::string& hex);

// Constant-time comparison of two SHA-256 hex strings. Both must be valid
// hex (see valid_sha256_hex); malformed input compares unequal rather than
// by whatever prefix happened to match.
bool sha256_hex_equal(const std::string& a, const std::string& b);

// True when an asset of `asset_size` bytes can fit the OTA slot it would be
// written into. Zero is refused: a release advertising a zero-byte firmware
// asset is malformed, not a free update.
bool size_fits_slot(uint64_t asset_size, uint64_t slot_size);

// The one asset name a release must carry to be installable:
// "layout_carousel-<version>.bin", where <version> is the tag without its
// leading "v". An exact name, not a suffix: a release that also attaches
// bootloader.bin or a merged flash image must not depend on JSON ordering
// to keep the wrong file out of the update slot. (The image header check
// in ota_image.cpp is the backstop, not the selection mechanism.)
std::string expected_asset_name(const std::string& tag);

// True when `url` is a download URL under the configured repository's
// releases: https://github.com/<repo>/releases/download/... The repository
// comes from CONFIG_OTA_RELEASE_REPO, whose default is the official
// a9650615/esp32-rlcd-standalone - so out of the box this pins the source
// to the official project, and a fork that changes the setting is
// explicitly trusting its own fork instead.
bool is_trusted_release_url(const std::string& url, const std::string& repo);

// True when `url` is an https URL on github.com or a *.githubusercontent.com
// host - the only places a GitHub release asset legitimately redirects to
// (release-assets.githubusercontent.com at the time of writing). Userinfo
// ("https://github.com@evil.example/") is rejected: the authority is not
// the host it appears to be.
bool is_trusted_redirect_target(const std::string& url);

}  // namespace ota
