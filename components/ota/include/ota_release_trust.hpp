#pragma once

#include <cstdint>
#include <string>
#include <string_view>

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
// written into. Below 112 bytes (kImagePrefixBytes in ota_image.hpp) there
// is not even a judgeable header, and zero is refused outright: a release
// advertising a zero-byte firmware asset is malformed, not a free update.
bool size_fits_slot(uint64_t asset_size, uint64_t slot_size);

// True when a JSON number is a whole, positive, unsigned value that fits a
// uint64_t - the only shape an asset "size" may take. 123.5, -1, 0 and an
// infinity produced by an overflowing literal are all refused, because
// silently truncating any of them invents a size the publisher did not
// state.
bool json_number_to_uint64(double value, uint64_t& out);

// Strictly parses a release tag of the form "vX.Y.Z" or "X.Y.Z" (missing
// components and suffixes such as "-rc1" are NOT accepted) into its bare
// "X.Y.Z" form. Empty return means the tag is not a strict version at all.
// Strictness is the point: the descriptor-version equality gate compares
// against this string exactly, so a fuzzy parse would let "0.2.0-rc1"
// tags slip a different image past a check written for "0.2.0".
std::string strict_tag_version(const std::string& tag);

// True when an image descriptor's version string is exactly the strict
// version of `tag`. This is the pre-erase binding between the published
// release identity and the bytes actually downloaded: a same-project older
// build re-attached to a newer tag fails here even if its size and
// published digest were recomputed for it.
bool descriptor_matches_tag(const std::string& descriptor_version,
                            const std::string& tag);

// Offer currency, pure: an offer published at `issued_ms` under
// `generation` is live only while it is still the published generation
// (a newer check supersedes it), not expired (`now_ms - issued_ms` within
// `ttl_ms`), and time has not run backwards past issuance.
bool offer_is_live(uint64_t published_generation, uint64_t wanted_generation,
                   int64_t issued_ms, int64_t now_ms, int64_t ttl_ms);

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

// The one exact download URL a release tag implies under `repo`:
// https://github.com/<repo>/releases/download/<tag>/<asset>, with <asset>
// from expected_asset_name(tag). Empty when the repo is empty or the tag
// is not a strict version. The verified gates require this exact string:
// publishing a look-alike asset under the same repo prefix, or reusing an
// older tag's path under a newer tag, must not become installable by
// prefix alone.
std::string expected_release_download_url(const std::string& repo,
                                          const std::string& tag);

// One row of this repository's fixed partition table (partitions.csv),
// and a device-side reading of the same-named partition. The verified
// route compares factory / ota_0 / ota_1 / otadata field by field
// (type, subtype, offset, size) against these expectations before it
// connects, let alone erases: an image built for this layout booted on
// a different layout is the failure the rollback guard would otherwise
// have to catch after the fact. Configuration compatibility only -
// there is no board model/serial readout on this hardware, and matching
// a partition table proves the layout, not the physical board.
struct PartitionExpectation {
  const char* label;
  uint8_t type;     // esp_partition_type_t value (0=app, 1=data)
  uint8_t subtype;  // esp_partition_subtype_t value for that type
  uint32_t offset;
  uint32_t size;
};
struct PartitionReading {
  bool found = false;
  uint8_t type = 0;
  uint8_t subtype = 0;
  uint32_t offset = 0;
  uint32_t size = 0;
};
bool partition_matches(const PartitionExpectation& expected,
                       const PartitionReading& actual);

// partitions.csv as shipped: otadata data/ota 0x10000/0x2000, factory
// app/factory 0x20000/0x300000, ota_0 app/ota_0 0x320000/0x300000,
// ota_1 app/ota_1 0x620000/0x300000. Subtype values are the IDF enums
// (data ota = 0x00, app factory = 0x00, app ota_0 = 0x10, ota_1 = 0x11).
inline constexpr PartitionExpectation kDevicePartitionExpectations[] = {
    {"otadata", 1, 0x00, 0x10000, 0x2000},
    {"factory", 0, 0x00, 0x20000, 0x300000},
    {"ota_0", 0, 0x10, 0x320000, 0x300000},
    {"ota_1", 0, 0x11, 0x620000, 0x300000},
};

// True when an application/x-www-form-urlencoded body carries field
// `name` at any position, with any value - including empty or valueless
// (`sha256`, `sha256=`). Field NAME is the signal for stale-page legacy
// fields: a value check (`!value.empty()`) lets `sha256=` slip through
// to a route that must refuse its presence outright. Name matching is
// on the raw segment before the first '=' of each '&'-separated pair,
// the same segmentation wifi_config::find_form_value uses.
bool form_field_present(std::string_view body, const char* name);

// Parses the single field `name` from a form body as one complete
// decimal generation: exactly one occurrence, a non-empty all-digits
// value that fits uint64_t and is non-zero. Duplicates, missing/empty
// values, signs, spaces, trailing junk and overflow are all refusals
// (false, `out` untouched in spirit - callers must not read it on
// false). Leading zeros are still one complete decimal ("007" == 7).
bool parse_single_generation_field(std::string_view body, const char* name,
                                   uint64_t& out);

// True when `url` is an https URL on github.com or a *.githubusercontent.com
// host - the only places a GitHub release asset legitimately redirects to
// (release-assets.githubusercontent.com at the time of writing). Userinfo
// ("https://github.com@evil.example/") is rejected: the authority is not
// the host it appears to be.
bool is_trusted_redirect_target(const std::string& url);

}  // namespace ota
