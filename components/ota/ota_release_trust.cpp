#include "ota_release_trust.hpp"

#include <cctype>
#include <cmath>

namespace ota {
namespace {

// Must match the CMake project() name; same literal as ota_image.cpp's
// kExpectedProject, kept beside the asset-naming rule that depends on it.
constexpr char kExpectedProject[] = "layout_carousel";

bool is_hex(const std::string& text) {
  for (const char c : text) {
    if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
  }
  return true;
}

std::string to_lower(std::string text) {
  for (char& c : text) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return text;
}

// The authority of an "https://..." URL: everything between the scheme and
// the first '/', '?' or '#'. Empty when there is no usable scheme. A
// userinfo '@' makes the real host ambiguous to a reader, so callers
// reject it rather than guess which side of the '@' is the host.
std::string url_authority(const std::string& url) {
  const std::size_t scheme_end = url.find("://");
  if (scheme_end == std::string::npos) return {};
  const std::size_t begin = scheme_end + 3;
  const std::size_t end = url.find_first_of("/?#", begin);
  return url.substr(begin, end == std::string::npos ? std::string::npos
                                                    : end - begin);
}

}  // namespace

bool valid_sha256_hex(const std::string& hex) {
  return hex.size() == 64 && is_hex(hex);
}

bool parse_sha256_digest(const std::string& digest_field, std::string& hex_out) {
  std::string candidate = digest_field;
  const std::size_t colon = candidate.find(':');
  if (colon != std::string::npos) {
    // Only sha256 is meaningful here. Naming a different algorithm is a
    // release whose checksum we cannot honour, not one to reinterpret.
    if (to_lower(candidate.substr(0, colon)) != "sha256") return false;
    candidate = candidate.substr(colon + 1);
  }
  if (!valid_sha256_hex(candidate)) return false;
  hex_out = to_lower(std::move(candidate));
  return true;
}

bool sha256_hex_equal(const std::string& a, const std::string& b) {
  if (!valid_sha256_hex(a) || !valid_sha256_hex(b)) return false;
  // Format is validated above, so both are 64 chars: fold every character
  // pair in and decide once, rather than bailing at the first mismatch.
  unsigned diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    const unsigned ca =
        static_cast<unsigned>(std::tolower(static_cast<unsigned char>(a[i])));
    const unsigned cb =
        static_cast<unsigned>(std::tolower(static_cast<unsigned char>(b[i])));
    diff |= ca ^ cb;
  }
  return diff == 0;
}

bool size_fits_slot(uint64_t asset_size, uint64_t slot_size) {
  // 112 mirrors kImagePrefixBytes (ota_image.hpp): below that the first
  // chunk cannot even be judged, so such an asset is malformed, not small.
  return asset_size >= 112 && slot_size > 0 && asset_size <= slot_size;
}

bool json_number_to_uint64(double value, uint64_t& out) {
  if (!std::isfinite(value) || value < 1.0 || std::floor(value) != value) {
    return false;
  }
  // 2^64 as a double; anything at or above cannot be represented exactly.
  if (value >= 18446744073709551616.0) return false;
  out = static_cast<uint64_t>(value);
  return out > 0;
}

std::string strict_tag_version(const std::string& tag) {
  std::size_t i = 0;
  if (i < tag.size() && (tag[i] == 'v' || tag[i] == 'V')) ++i;
  std::string version;
  for (int component = 0; component < 3; ++component) {
    const std::size_t begin = i;
    long value = 0;
    while (i < tag.size() &&
           std::isdigit(static_cast<unsigned char>(tag[i]))) {
      // A component that overflows the compare clamp is malformed for
      // this project's purposes, not a very large version.
      if (value >= 1'000'000) return {};
      value = value * 10 + (tag[i] - '0');
      ++i;
    }
    if (i == begin) return {};
    version.append(tag, begin, i - begin);
    if (component < 2) {
      if (i >= tag.size() || tag[i] != '.') return {};
      version.push_back('.');
      ++i;
    }
  }
  // Anything left over - a suffix, a fourth component, trailing space -
  // means this is not the strict X.Y.Z shape the equality gate requires.
  if (i != tag.size()) return {};
  return version;
}

bool descriptor_matches_tag(const std::string& descriptor_version,
                            const std::string& tag) {
  const std::string strict = strict_tag_version(tag);
  return !strict.empty() && descriptor_version == strict;
}

bool offer_is_live(uint64_t published_generation, uint64_t wanted_generation,
                   int64_t issued_ms, int64_t now_ms, int64_t ttl_ms) {
  if (published_generation == 0 || published_generation != wanted_generation) {
    return false;
  }
  if (ttl_ms < 0 || now_ms < issued_ms) return false;
  return (now_ms - issued_ms) <= ttl_ms;
}

std::string expected_asset_name(const std::string& tag) {
  std::string version = tag;
  if (!version.empty() && (version[0] == 'v' || version[0] == 'V')) {
    version.erase(version.begin());
  }
  return std::string(kExpectedProject) + "-" + version + ".bin";
}

std::string expected_release_download_url(const std::string& repo,
                                          const std::string& tag) {
  if (repo.empty() || strict_tag_version(tag).empty()) return {};
  return "https://github.com/" + repo + "/releases/download/" + tag + "/" +
         expected_asset_name(tag);
}

namespace {

// Calls `visit(key, value)` for every '&'-separated pair in `body`,
// splitting each pair at its first '=' (a pair without '=' has an empty
// value). Same segmentation find_form_value uses, minus URL decoding:
// the fields judged here (legacy names, a decimal generation) are plain
// ASCII in every form this device renders, and decoding would only
// widen what counts as the field.
template <typename Visit>
void for_each_form_field(std::string_view body, Visit&& visit) {
  std::size_t start = 0;
  while (start <= body.size()) {
    const std::size_t amp = body.find('&', start);
    const std::string_view pair =
        body.substr(start, amp == std::string_view::npos ? amp : amp - start);
    const std::size_t eq = pair.find('=');
    visit(pair.substr(0, eq),
          eq == std::string_view::npos ? std::string_view{} : pair.substr(eq + 1));
    if (amp == std::string_view::npos) break;
    start = amp + 1;
  }
}

}  // namespace

bool form_field_present(std::string_view body, const char* name) {
  if (name == nullptr) return false;
  bool found = false;
  for_each_form_field(body, [&](std::string_view key, std::string_view) {
    if (key == name) found = true;
  });
  return found;
}

bool parse_single_generation_field(std::string_view body, const char* name,
                                   uint64_t& out) {
  if (name == nullptr) return false;
  int occurrences = 0;
  std::string_view value;
  for_each_form_field(body, [&](std::string_view key, std::string_view v) {
    if (key == name) {
      ++occurrences;
      value = v;
    }
  });
  if (occurrences != 1 || value.empty()) return false;
  uint64_t parsed = 0;
  for (const char c : value) {
    if (c < '0' || c > '9') return false;
    const uint64_t digit = static_cast<uint64_t>(c - '0');
    if (parsed > (UINT64_MAX - digit) / 10) return false;
    parsed = parsed * 10 + digit;
  }
  if (parsed == 0) return false;
  out = parsed;
  return true;
}

bool partition_matches(const PartitionExpectation& expected,
                       const PartitionReading& actual) {
  return actual.found && actual.type == expected.type &&
         actual.subtype == expected.subtype &&
         actual.offset == expected.offset && actual.size == expected.size;
}

bool is_trusted_release_url(const std::string& url, const std::string& repo) {
  if (repo.empty()) return false;
  const std::string prefix =
      "https://github.com/" + repo + "/releases/download/";
  return url.rfind(prefix, 0) == 0 && url.size() > prefix.size();
}

bool is_trusted_redirect_target(const std::string& url) {
  if (url.rfind("https://", 0) != 0) return false;
  std::string authority = url_authority(url);
  if (authority.empty() || authority.find('@') != std::string::npos) {
    return false;
  }
  // Strip a port if present ("github.com:443"); the host check below is on
  // the name alone.
  const std::size_t colon = authority.rfind(':');
  if (colon != std::string::npos) authority.erase(colon);
  const std::string host = to_lower(authority);
  if (host == "github.com") return true;
  const std::string suffix = ".githubusercontent.com";
  return host.size() > suffix.size() &&
         host.compare(host.size() - suffix.size(), suffix.size(), suffix) == 0;
}

}  // namespace ota
