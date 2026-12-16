#include "wifi_config.hpp"

#include <cassert>
#include <cctype>
#include <cstdio>

namespace wifi_config {
namespace {

// Excludes 0/O/1/l/I so a person can retype it from the screen without
// second-guessing a character.
constexpr char kPassphraseAlphabet[] =
    "23456789abcdefghijkmnopqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ";
constexpr std::size_t kPassphraseAlphabetSize = sizeof(kPassphraseAlphabet) - 1;

bool hex_digit(char c, int& value) {
  if (c >= '0' && c <= '9') {
    value = c - '0';
    return true;
  }
  if (c >= 'a' && c <= 'f') {
    value = c - 'a' + 10;
    return true;
  }
  if (c >= 'A' && c <= 'F') {
    value = c - 'A' + 10;
    return true;
  }
  return false;
}

}  // namespace

CredentialError validate(const Credentials& credentials) {
  if (credentials.ssid.empty()) return CredentialError::SsidEmpty;
  if (credentials.ssid.size() > 32) return CredentialError::SsidTooLong;
  if (!credentials.password.empty()) {
    if (credentials.password.size() < 8) return CredentialError::PasswordTooShort;
    if (credentials.password.size() > 63) return CredentialError::PasswordTooLong;
  }
  return CredentialError::None;
}

std::string url_decode(std::string_view text) {
  std::string decoded;
  decoded.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '+') {
      decoded.push_back(' ');
    } else if (c == '%' && i + 2 < text.size()) {
      int high = 0;
      int low = 0;
      if (hex_digit(text[i + 1], high) && hex_digit(text[i + 2], low)) {
        decoded.push_back(static_cast<char>((high << 4) | low));
        i += 2;
      } else {
        decoded.push_back(c);
      }
    } else {
      decoded.push_back(c);
    }
  }
  return decoded;
}

bool parse_form(std::string_view body, Credentials& out) {
  bool found_ssid = false;
  std::size_t start = 0;
  while (start <= body.size()) {
    const std::size_t amp = body.find('&', start);
    const std::string_view pair = body.substr(
        start, amp == std::string_view::npos ? amp : amp - start);
    const std::size_t eq = pair.find('=');
    const std::string_view key = pair.substr(0, eq);
    const std::string_view value =
        eq == std::string_view::npos ? std::string_view{} : pair.substr(eq + 1);
    if (key == "ssid") {
      out.ssid = url_decode(value);
      found_ssid = true;
    } else if (key == "password") {
      out.password = url_decode(value);
    }
    if (amp == std::string_view::npos) break;
    start = amp + 1;
  }
  return found_ssid;
}

bool find_form_value(std::string_view body, std::string_view key, std::string& out) {
  std::size_t start = 0;
  while (start <= body.size()) {
    const std::size_t amp = body.find('&', start);
    const std::string_view pair = body.substr(
        start, amp == std::string_view::npos ? amp : amp - start);
    const std::size_t eq = pair.find('=');
    const std::string_view pair_key = pair.substr(0, eq);
    if (pair_key == key) {
      const std::string_view value =
          eq == std::string_view::npos ? std::string_view{} : pair.substr(eq + 1);
      out = url_decode(value);
      return true;
    }
    if (amp == std::string_view::npos) break;
    start = amp + 1;
  }
  return false;
}

std::string setup_ap_ssid(const std::array<uint8_t, 6>& mac) {
  char buffer[16];
  std::snprintf(buffer, sizeof(buffer), "RLCD-%02X%02X%02X", mac[3], mac[4],
                mac[5]);
  return std::string(buffer);
}

std::string portal_qr_payload(std::string_view portal_url, std::string_view password) {
  std::string payload(portal_url);
  if (password.empty()) return payload;
  for (const char c : password) {
    assert(std::isalnum(static_cast<unsigned char>(c)));
  }
  payload += "?pw=";
  payload += password;
  return payload;
}

std::string format_passphrase(const uint8_t* bytes, std::size_t length) {
  if (bytes == nullptr || length < kPassphraseLength) return {};
  std::string out;
  out.reserve(kPassphraseLength);
  for (std::size_t i = 0; i < kPassphraseLength; ++i) {
    out.push_back(kPassphraseAlphabet[bytes[i] % kPassphraseAlphabetSize]);
  }
  return out;
}

bool constant_time_equal(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
  }
  return diff == 0;
}

StateMachine::StateMachine(bool has_saved_credentials)
    : state_(has_saved_credentials ? State::Connecting : State::SetupAp),
      has_credentials_(has_saved_credentials) {}

void StateMachine::on_connected() {
  state_ = State::Connected;
  retries_ = 0;
}

void StateMachine::on_disconnected(bool setup_would_help) {
  switch (state_) {
    case State::Connecting:
      if (++retries_ >= kMaxRetries) {
        state_ = setup_would_help ? State::SetupAp : State::Offline;
      }
      break;
    case State::Connected:
      state_ = State::Connecting;
      retries_ = 0;
      break;
    case State::SetupAp:
    case State::Offline:
      break;
  }
}

void StateMachine::on_setup_gesture() {
  switch (state_) {
    case State::Connecting:
    case State::Connected:
    case State::Offline:
      state_ = State::SetupAp;
      break;
    case State::SetupAp:
      // The gesture toggles out either way: with credentials the station
      // lifecycle resumes, without any the board rests Offline (radio off
      // under no demand) until the gesture enters setup again. Staying in
      // SetupAp without credentials left the KEY with no way out.
      on_setup_exit();
      break;
  }
}

void StateMachine::on_setup_exit() {
  if (state_ == State::SetupAp) {
    state_ = has_credentials_ ? State::Connecting : State::Offline;
    retries_ = 0;
  }
}

void StateMachine::on_radio_down() {
  // Setup ends too: the shell only calls this when the policy says the link
  // should be off (the setup demand lapsed idle or was released), and an AP
  // exempted from that would keep the radio up forever after an abandoned
  // setup. While setup is demanded the policy keeps the link up, so this
  // never arrives mid-setup.
  if (state_ == State::Connecting || state_ == State::Connected ||
      state_ == State::SetupAp) {
    state_ = State::Offline;
    retries_ = 0;
  }
}

void StateMachine::on_radio_up() {
  if (state_ == State::Offline) {
    state_ = State::Connecting;
    retries_ = 0;
  }
}

void StateMachine::on_credentials_saved() {
  has_credentials_ = true;
  state_ = State::Connecting;
  retries_ = 0;
}

void SetupSession::enter(uint64_t now_ms, uint64_t duration_ms) {
  phase_ = Phase::Active;
  deadline_ms_ = now_ms + duration_ms;
}

bool SetupSession::renew(uint64_t now_ms, uint64_t duration_ms) {
  if (phase_ != Phase::Active || due(now_ms)) return false;
  deadline_ms_ = now_ms + duration_ms;
  return true;
}

void SetupSession::end() {
  phase_ = Phase::Idle;
  deadline_ms_ = 0;
}

void SetupSession::fail() {
  phase_ = Phase::Failed;
  deadline_ms_ = 0;
}

}  // namespace wifi_config
