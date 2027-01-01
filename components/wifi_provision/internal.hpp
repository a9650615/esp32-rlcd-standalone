#pragma once

// Private wiring between this component's translation units. Not part of
// the public API in include/.

#include "wifi_config.hpp"

#include <esp_err.h>

#include <array>
#include <cstdint>
#include <string>

namespace wifi_provision {

// Why the STA link dropped, so the status text can be specific. Timeout is
// locally-synthesised (no real 802.11 reason code exists for it) - see
// wifi_provision.cpp's connect-timeout timer - so it stays a distinct value
// rather than folding into Other, keeping the raw-reason log honest about
// which kind of failure actually happened.
enum class DisconnectReason { None, AuthFailure, NotFound, Timeout, Other };

// Log-friendly name; shared by wifi_manager.cpp (raw event) and
// wifi_provision.cpp (state-machine trail) so both sides agree on wording.
inline const char* to_string(DisconnectReason reason) {
  switch (reason) {
    case DisconnectReason::None: return "None";
    case DisconnectReason::AuthFailure: return "AuthFailure";
    case DisconnectReason::NotFound: return "NotFound";
    case DisconnectReason::Timeout: return "Timeout";
    case DisconnectReason::Other: return "Other";
  }
  return "Unknown";
}

// --- nvs_store.cpp ---
// Handles nvs_flash_init() once, tolerating a full/stale partition by
// erasing and re-initializing only the NVS partition. Call before load/save.
esp_err_t nvs_store_init();
// false means no saved ssid (namespace empty or absent).
bool nvs_load(wifi_config::Credentials& out);
// Erases both keys then writes the new ones and commits.
esp_err_t nvs_save(const wifi_config::Credentials& creds);

// --- wifi_manager.cpp ---
// esp_netif/esp_event/esp_wifi init plus the Wi-Fi/IP event handlers, which
// call handle_wifi_connected()/handle_wifi_disconnected() below.
esp_err_t wifi_manager_init();
// Open (unauthenticated) AP named ssid; leaves STA alone if it is already
// connecting. Joining is a single tap - the setup portal itself is what's
// password-gated, see current_portal_password() below. Returns the first
// failure (mode/config/start): the caller must not publish a serving AP
// the radio never brought up.
esp_err_t wifi_manager_start_ap(const std::string& ssid);
// Drops the AP interface; STA (already connected) is unaffected. No-op
// (ESP_OK) when the actual mode is not AP/APSTA, and when the radio is
// already off (nothing is serving). Returns the esp_wifi_set_mode(STA)
// failure when the SDK refuses the switch back: the AP is then still
// serving, and the caller must not publish it as stopped.
esp_err_t wifi_manager_stop_ap();
// Whether an AP-mode interface is actually up right now (radio started
// and esp_wifi_get_mode reporting AP/APSTA) - the serving fact the
// provision layer mirrors into ap_started_, including after a partial
// start failure whose mode rollback was refused.
bool wifi_manager_ap_serving();
// Configures and (re)starts the STA connection attempt.
void wifi_manager_connect_sta(const wifi_config::Credentials& creds);
// Retries the STA connection with the already-configured credentials, starting
// the radio first if it is off.
void wifi_manager_reconnect_sta();
// Switches the radio off on purpose. The disconnect events this causes are
// swallowed here rather than reaching the retry counter, which would otherwise
// answer a deliberate stop by reconnecting. Returns the esp_wifi_stop
// result: on refusal the radio is still started and callers must not
// publish interfaces as down.
esp_err_t wifi_manager_radio_off();
// Modem sleep off while a stream needs the radio awake, on (the idle policy,
// kIdlePowerSave in wifi_manager.cpp) otherwise. The only place power save is
// decided: remembering "what it was" somewhere else and restoring it is how a
// second request once left it off for good.
void wifi_manager_set_streaming(bool streaming);
std::array<uint8_t, 6> wifi_manager_ap_mac();

// --- wifi_provision.cpp, called from wifi_manager.cpp's event handlers ---
void handle_wifi_connected();
void handle_wifi_disconnected(DisconnectReason reason,
                              uint64_t timeout_token = 0);

// --- wifi_provision.cpp, read/called by portal.cpp ---
std::string current_ap_ssid();
std::string current_status_text();
// Per-session page password gating the setup portal; empty only when setup
// mode isn't active. Never logged.
std::string current_portal_password();
// Called from the POST handler on a valid submission.
void handle_credentials_saved(const wifi_config::Credentials& creds);
// Renews the bounded setup radio demand while SetupAp: called on portal
// activity so only genuine idleness (no candidate between the phone and
// the board) lets the demand lapse and the radio go back to sleep.
void renew_setup_demand();
// Blocks until the station holds an address (the background APSTA connect
// in SetupAp included) or the timeout passes. For portal operations that
// need the LAN/internet from inside setup, where connectivity's
// wait_online() alone cannot distinguish "AP serving" from "station up".
bool wait_for_sta_ip(uint32_t timeout_ms);

// --- portal.cpp ---
// HTTP server + wildcard DNS responder; only while SetupAp is active.
void portal_start();
void portal_stop();

}  // namespace wifi_provision
