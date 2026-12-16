#include "ota_release_trust.hpp"

#include <cctype>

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
  return asset_size > 0 && slot_size > 0 && asset_size <= slot_size;
}

std::string expected_asset_name(const std::string& tag) {
  std::string version = tag;
  if (!version.empty() && (version[0] == 'v' || version[0] == 'V')) {
    version.erase(version.begin());
  }
  return std::string(kExpectedProject) + "-" + version + ".bin";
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
