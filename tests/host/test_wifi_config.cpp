#include "test_support.hpp"

#include "wifi_config.hpp"

#include <array>
#include <string>

using wifi_config::Credentials;
using wifi_config::CredentialError;
using wifi_config::StateMachine;

HOST_TEST(validate_rejects_empty_ssid) {
  EXPECT_EQ(wifi_config::validate(Credentials{"", ""}), CredentialError::SsidEmpty);
}

HOST_TEST(validate_accepts_thirty_two_byte_ssid) {
  const Credentials credentials{std::string(32, 'a'), ""};
  EXPECT_EQ(wifi_config::validate(credentials), CredentialError::None);
}

HOST_TEST(validate_rejects_thirty_three_byte_ssid) {
  const Credentials credentials{std::string(33, 'a'), ""};
  EXPECT_EQ(wifi_config::validate(credentials), CredentialError::SsidTooLong);
}

HOST_TEST(validate_accepts_empty_password_for_open_network) {
  EXPECT_EQ(wifi_config::validate(Credentials{"net", ""}), CredentialError::None);
}

HOST_TEST(validate_rejects_seven_byte_password) {
  const Credentials credentials{"net", std::string(7, 'p')};
  EXPECT_EQ(wifi_config::validate(credentials), CredentialError::PasswordTooShort);
}

HOST_TEST(validate_accepts_eight_byte_password) {
  const Credentials credentials{"net", std::string(8, 'p')};
  EXPECT_EQ(wifi_config::validate(credentials), CredentialError::None);
}

HOST_TEST(validate_accepts_sixty_three_byte_password) {
  const Credentials credentials{"net", std::string(63, 'p')};
  EXPECT_EQ(wifi_config::validate(credentials), CredentialError::None);
}

HOST_TEST(validate_rejects_sixty_four_byte_password) {
  const Credentials credentials{"net", std::string(64, 'p')};
  EXPECT_EQ(wifi_config::validate(credentials), CredentialError::PasswordTooLong);
}

HOST_TEST(url_decode_turns_plus_into_space) {
  EXPECT_EQ(wifi_config::url_decode("My+Net"), std::string("My Net"));
}

HOST_TEST(url_decode_handles_upper_and_lower_hex) {
  EXPECT_EQ(wifi_config::url_decode("hunter2%21"), std::string("hunter2!"));
  EXPECT_EQ(wifi_config::url_decode("%2b%2B"), std::string("++"));
}

HOST_TEST(url_decode_keeps_malformed_escape_literal) {
  EXPECT_EQ(wifi_config::url_decode("100%"), std::string("100%"));
  EXPECT_EQ(wifi_config::url_decode("100%2"), std::string("100%2"));
  EXPECT_EQ(wifi_config::url_decode("100%zz"), std::string("100%zz"));
}

HOST_TEST(parse_form_decodes_ssid_and_password) {
  Credentials credentials;
  const bool ok =
      wifi_config::parse_form("ssid=My+Net&password=hunter2%21", credentials);
  EXPECT_TRUE(ok);
  EXPECT_EQ(credentials.ssid, std::string("My Net"));
  EXPECT_EQ(credentials.password, std::string("hunter2!"));
}

HOST_TEST(parse_form_defaults_password_when_key_missing) {
  Credentials credentials;
  const bool ok = wifi_config::parse_form("ssid=OpenNet", credentials);
  EXPECT_TRUE(ok);
  EXPECT_EQ(credentials.ssid, std::string("OpenNet"));
  EXPECT_EQ(credentials.password, std::string(""));
}

HOST_TEST(parse_form_ignores_unknown_keys) {
  Credentials credentials;
  const bool ok =
      wifi_config::parse_form("foo=bar&ssid=Net&password=secret12", credentials);
  EXPECT_TRUE(ok);
  EXPECT_EQ(credentials.ssid, std::string("Net"));
  EXPECT_EQ(credentials.password, std::string("secret12"));
}

HOST_TEST(parse_form_fails_when_ssid_key_is_absent) {
  Credentials credentials;
  const bool ok = wifi_config::parse_form("password=secret12", credentials);
  EXPECT_TRUE(!ok);
}

HOST_TEST(setup_ap_ssid_uses_last_three_mac_bytes_uppercase) {
  const std::array<uint8_t, 6> mac{0xDE, 0xAD, 0xBE, 0xA1, 0xB2, 0xC3};
  EXPECT_EQ(wifi_config::setup_ap_ssid(mac), std::string("RLCD-A1B2C3"));
}

HOST_TEST(portal_qr_payload_appends_password_as_query_param) {
  EXPECT_EQ(wifi_config::portal_qr_payload("http://192.168.4.1/", "aB3dEfGh"),
            std::string("http://192.168.4.1/?pw=aB3dEfGh"));
}

HOST_TEST(portal_qr_payload_returns_bare_url_when_password_empty) {
  EXPECT_EQ(wifi_config::portal_qr_payload("http://192.168.4.1/", ""),
            std::string("http://192.168.4.1/"));
}

HOST_TEST(find_form_value_extracts_named_key_from_query_or_body_syntax) {
  std::string value;
  EXPECT_TRUE(wifi_config::find_form_value("pw=aB3dEfGh", "pw", value));
  EXPECT_EQ(value, std::string("aB3dEfGh"));
  EXPECT_TRUE(wifi_config::find_form_value("ssid=My+Net&pw=hunter2%21", "pw", value));
  EXPECT_EQ(value, std::string("hunter2!"));
}

HOST_TEST(find_form_value_returns_false_when_key_is_absent) {
  std::string value;
  EXPECT_TRUE(!wifi_config::find_form_value("ssid=Net", "pw", value));
}

HOST_TEST(constant_time_equal_matches_identical_strings) {
  EXPECT_TRUE(wifi_config::constant_time_equal("aB3dEfGh", "aB3dEfGh"));
}

HOST_TEST(constant_time_equal_rejects_different_strings_same_length) {
  EXPECT_TRUE(!wifi_config::constant_time_equal("aB3dEfGh", "aB3dEfGx"));
}

HOST_TEST(constant_time_equal_rejects_different_lengths) {
  EXPECT_TRUE(!wifi_config::constant_time_equal("short", "muchlonger"));
  EXPECT_TRUE(!wifi_config::constant_time_equal("", "aB3dEfGh"));
}

HOST_TEST(format_passphrase_has_pinned_length) {
  EXPECT_EQ(wifi_config::kPassphraseLength, static_cast<std::size_t>(8));
  const std::array<uint8_t, wifi_config::kPassphraseLength> bytes{
      0, 1, 2, 3, 4, 5, 6, 7};
  EXPECT_EQ(wifi_config::format_passphrase(bytes.data(), bytes.size()).size(),
            wifi_config::kPassphraseLength);
}

HOST_TEST(format_passphrase_uses_only_unambiguous_alphabet) {
  const std::string alphabet =
      "23456789abcdefghijkmnopqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ";
  std::array<uint8_t, wifi_config::kPassphraseLength> bytes{};
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    bytes[i] = static_cast<uint8_t>(i * 37 + 5);
  }
  const std::string passphrase =
      wifi_config::format_passphrase(bytes.data(), bytes.size());
  for (const char c : passphrase) {
    EXPECT_TRUE(alphabet.find(c) != std::string::npos);
    EXPECT_TRUE(c != '0' && c != 'O' && c != '1' && c != 'l' && c != 'I');
  }
}

HOST_TEST(format_passphrase_is_deterministic_for_identical_input) {
  const std::array<uint8_t, wifi_config::kPassphraseLength> bytes{
      9, 8, 7, 6, 5, 4, 3, 2};
  EXPECT_EQ(wifi_config::format_passphrase(bytes.data(), bytes.size()),
            wifi_config::format_passphrase(bytes.data(), bytes.size()));
}

HOST_TEST(format_passphrase_differs_for_different_input) {
  const std::array<uint8_t, wifi_config::kPassphraseLength> a{
      1, 2, 3, 4, 5, 6, 7, 8};
  const std::array<uint8_t, wifi_config::kPassphraseLength> b{
      8, 7, 6, 5, 4, 3, 2, 1};
  EXPECT_TRUE(wifi_config::format_passphrase(a.data(), a.size()) !=
              wifi_config::format_passphrase(b.data(), b.size()));
}

HOST_TEST(format_passphrase_rejects_short_buffer) {
  const std::array<uint8_t, wifi_config::kPassphraseLength - 1> bytes{
      1, 2, 3, 4, 5, 6, 7};
  EXPECT_EQ(wifi_config::format_passphrase(bytes.data(), bytes.size()),
            std::string(""));
  EXPECT_EQ(wifi_config::format_passphrase(nullptr, 0), std::string(""));
}

HOST_TEST(state_machine_starts_connecting_when_credentials_saved) {
  StateMachine machine(true);
  EXPECT_TRUE(machine.state() == StateMachine::State::Connecting);
}

HOST_TEST(state_machine_starts_setup_ap_without_saved_credentials) {
  StateMachine machine(false);
  EXPECT_TRUE(machine.state() == StateMachine::State::SetupAp);
}

HOST_TEST(state_machine_moves_to_setup_ap_after_max_retries) {
  StateMachine machine(true);
  for (int i = 0; i < StateMachine::kMaxRetries - 1; ++i) {
    machine.on_disconnected();
    EXPECT_TRUE(machine.state() == StateMachine::State::Connecting);
  }
  EXPECT_EQ(machine.retries(), StateMachine::kMaxRetries - 1);
  machine.on_disconnected();
  EXPECT_TRUE(machine.state() == StateMachine::State::SetupAp);
  EXPECT_EQ(machine.retries(), StateMachine::kMaxRetries);
}

HOST_TEST(state_machine_connected_resets_retry_counter) {
  StateMachine machine(true);
  machine.on_disconnected();
  machine.on_disconnected();
  machine.on_connected();
  EXPECT_TRUE(machine.state() == StateMachine::State::Connected);
  EXPECT_EQ(machine.retries(), 0);
}

HOST_TEST(state_machine_disconnect_from_connected_returns_to_connecting) {
  StateMachine machine(true);
  machine.on_connected();
  machine.on_disconnected();
  EXPECT_TRUE(machine.state() == StateMachine::State::Connecting);
  EXPECT_EQ(machine.retries(), 0);
}

HOST_TEST(state_machine_ignores_disconnect_while_in_setup_ap) {
  StateMachine machine(false);
  machine.on_disconnected();
  EXPECT_TRUE(machine.state() == StateMachine::State::SetupAp);
  EXPECT_EQ(machine.retries(), 0);
}

HOST_TEST(state_machine_gesture_toggles_to_setup_ap_from_connecting_and_connected) {
  StateMachine connecting_machine(true);
  connecting_machine.on_setup_gesture();
  EXPECT_TRUE(connecting_machine.state() == StateMachine::State::SetupAp);

  StateMachine connected_machine(true);
  connected_machine.on_connected();
  connected_machine.on_setup_gesture();
  EXPECT_TRUE(connected_machine.state() == StateMachine::State::SetupAp);
}

HOST_TEST(state_machine_gesture_from_setup_ap_returns_to_connecting_with_credentials) {
  StateMachine machine(true);
  machine.on_setup_gesture();
  EXPECT_TRUE(machine.state() == StateMachine::State::SetupAp);
  machine.on_setup_gesture();
  EXPECT_TRUE(machine.state() == StateMachine::State::Connecting);
}

HOST_TEST(state_machine_gesture_from_setup_ap_goes_offline_without_credentials) {
  // The KEY gesture exits setup either way; without credentials there is
  // no station lifecycle to resume, so the board rests Offline until the
  // next setup entry or scheduled window. (Staying in SetupAp left KEY
  // with no way out of first setup.)
  StateMachine machine(false);
  machine.on_setup_gesture();
  EXPECT_TRUE(machine.state() == StateMachine::State::Offline);
}

HOST_TEST(state_machine_setup_exit_targets_connecting_or_offline) {
  StateMachine with_creds(true);
  with_creds.on_setup_gesture();
  EXPECT_TRUE(with_creds.state() == StateMachine::State::SetupAp);
  with_creds.on_setup_exit();
  EXPECT_TRUE(with_creds.state() == StateMachine::State::Connecting);

  StateMachine without_creds(false);
  without_creds.on_setup_exit();
  EXPECT_TRUE(without_creds.state() == StateMachine::State::Offline);
  // Outside SetupAp a setup exit is not a transition.
  without_creds.on_connected();
  without_creds.on_setup_exit();
  EXPECT_TRUE(without_creds.state() == StateMachine::State::Connected);
}

HOST_TEST(setup_session_deadline_renew_and_due_boundary) {
  wifi_config::SetupSession session;
  EXPECT_TRUE(session.phase() == wifi_config::SetupSession::Phase::Idle);
  EXPECT_TRUE(!session.due(0));
  session.enter(1000, 300000);
  EXPECT_TRUE(session.active());
  EXPECT_EQ(session.deadline_ms(), 301000u);
  EXPECT_TRUE(!session.due(300999));
  EXPECT_TRUE(session.due(301000));
  // User activity moves the deadline; idleness before it does not.
  session.renew(200000, 300000);
  EXPECT_EQ(session.deadline_ms(), 500000u);
  EXPECT_TRUE(!session.due(301000));
  EXPECT_TRUE(session.due(500000));
  session.end();
  EXPECT_TRUE(session.phase() == wifi_config::SetupSession::Phase::Idle);
  EXPECT_TRUE(!session.due(999999999));
  // Renewal after the end cannot resurrect a deadline.
  session.renew(600000, 300000);
  EXPECT_TRUE(!session.active());
  EXPECT_TRUE(!session.due(600000));
}

HOST_TEST(setup_session_renew_at_or_after_deadline_is_refused) {
  // Validity comes from the monotonic deadline alone: activity at the exact
  // deadline or later cannot move it (a delayed timer callback must not be
  // able to resurrect the session through renew()).
  wifi_config::SetupSession session;
  session.enter(1000, 300000);  // deadline 301000
  session.renew(300999, 300000);  // 1 ms before: accepted
  EXPECT_EQ(session.deadline_ms(), 600999u);
  wifi_config::SetupSession at_deadline;
  at_deadline.enter(1000, 300000);
  at_deadline.renew(301000, 300000);  // exactly at: refused
  EXPECT_EQ(at_deadline.deadline_ms(), 301000u);
  EXPECT_TRUE(at_deadline.due(301000));
  at_deadline.renew(301001, 300000);  // after: still refused
  EXPECT_EQ(at_deadline.deadline_ms(), 301000u);
}

HOST_TEST(setup_session_failure_is_terminal_until_reentry) {
  wifi_config::SetupSession session;
  session.enter(0, 300000);
  session.fail();
  EXPECT_TRUE(session.phase() == wifi_config::SetupSession::Phase::Failed);
  EXPECT_TRUE(!session.active());
  EXPECT_TRUE(!session.due(999999999));
  session.renew(1000, 300000);  // no-op while Failed
  EXPECT_TRUE(!session.active());
  // The normal entrance again: enter() re-arms from Failed.
  session.enter(2000, 300000);
  EXPECT_TRUE(session.active());
  EXPECT_EQ(session.deadline_ms(), 302000u);
}

HOST_TEST(state_machine_credentials_saved_moves_to_connecting_with_fresh_retries) {
  StateMachine machine(false);
  machine.on_setup_gesture();
  // Without credentials the gesture exits setup to Offline (see the
  // gesture test above); saving credentials from there still lands in
  // Connecting with a fresh retry budget.
  EXPECT_TRUE(machine.state() == StateMachine::State::Offline);
  machine.on_credentials_saved();
  EXPECT_TRUE(machine.state() == StateMachine::State::Connecting);
  EXPECT_EQ(machine.retries(), 0);

  machine.on_disconnected();
  machine.on_disconnected();
  machine.on_credentials_saved();
  EXPECT_EQ(machine.retries(), 0);
  EXPECT_TRUE(machine.state() == StateMachine::State::Connecting);
}

HOST_TEST(state_machine_reconnect_after_saving_credentials_then_disconnect) {
  StateMachine machine(false);
  machine.on_credentials_saved();
  EXPECT_TRUE(machine.state() == StateMachine::State::Connecting);
  for (int i = 0; i < StateMachine::kMaxRetries; ++i) {
    machine.on_disconnected();
  }
  EXPECT_TRUE(machine.state() == StateMachine::State::SetupAp);
}

// wifi_provision.cpp's connect-timeout esp_timer (armed whenever this state
// machine is Connecting; see apply_state_and_publish()) fires
// handle_wifi_disconnected(DisconnectReason::Timeout) on expiry, which calls
// this exact on_disconnected() - the state machine takes no reason
// parameter, so a timed-out attempt counts against the retry budget exactly
// like a real WIFI_EVENT_STA_DISCONNECTED does, and five of them (real or
// timed-out) land in SetupAp the same way.
HOST_TEST(state_machine_on_disconnected_is_reason_agnostic_five_reach_setup_ap) {
  StateMachine machine(true);
  for (int i = 0; i < StateMachine::kMaxRetries; ++i) {
    EXPECT_TRUE(machine.state() == StateMachine::State::Connecting);
    machine.on_disconnected();
  }
  EXPECT_TRUE(machine.state() == StateMachine::State::SetupAp);
  EXPECT_EQ(machine.retries(), StateMachine::kMaxRetries);
}

// --- the radio is off on purpose: Offline -----------------------------------

HOST_TEST(state_machine_an_unreachable_network_ends_offline_not_in_setup) {
  // Out of range or switched off: opening an access point of its own would not
  // help, and would leave the radio running after a scheduled window.
  StateMachine machine(true);
  for (int i = 0; i < StateMachine::kMaxRetries; ++i) {
    machine.on_disconnected(/*setup_would_help=*/false);
  }
  EXPECT_TRUE(machine.state() == StateMachine::State::Offline);
}

HOST_TEST(state_machine_a_refused_password_still_ends_in_setup) {
  StateMachine machine(true);
  for (int i = 0; i < StateMachine::kMaxRetries; ++i) {
    machine.on_disconnected(/*setup_would_help=*/true);
  }
  EXPECT_TRUE(machine.state() == StateMachine::State::SetupAp);
}

HOST_TEST(state_machine_radio_down_and_up_round_trip_through_offline) {
  StateMachine machine(true);
  machine.on_connected();
  machine.on_radio_down();
  EXPECT_TRUE(machine.state() == StateMachine::State::Offline);
  // A late disconnect event from the stop itself must change nothing.
  machine.on_disconnected();
  EXPECT_TRUE(machine.state() == StateMachine::State::Offline);
  machine.on_radio_up();
  EXPECT_TRUE(machine.state() == StateMachine::State::Connecting);
  EXPECT_EQ(machine.retries(), 0);
}

// Radio-down ends setup: connectivity only calls down() when the policy
// says the link should be off (the setup demand lapsed idle, or every
// demand was released), and the AP must go away with the radio instead of
// being exempted from arbitration forever. While the setup demand is held
// the policy keeps the link up, so down() never arrives mid-setup.
HOST_TEST(state_machine_radio_down_ends_setup_when_the_radio_goes_off) {
  StateMachine machine(true);
  machine.on_setup_gesture();
  EXPECT_TRUE(machine.state() == StateMachine::State::SetupAp);
  machine.on_radio_down();
  EXPECT_TRUE(machine.state() == StateMachine::State::Offline);
  machine.on_radio_up();
  EXPECT_TRUE(machine.state() == StateMachine::State::Connecting);
}

HOST_TEST(state_machine_gesture_from_offline_enters_setup) {
  StateMachine machine(true);
  machine.on_radio_down();
  machine.on_setup_gesture();
  EXPECT_TRUE(machine.state() == StateMachine::State::SetupAp);
}
