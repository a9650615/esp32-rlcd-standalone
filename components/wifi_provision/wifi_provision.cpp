#include "wifi_provision.hpp"

#include "internal.hpp"
#include "ui_app.hpp"

#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/semphr.h>

#include <cstdio>
#include <optional>

namespace wifi_provision {
namespace {

constexpr char kTag[] = "wifi_provision";
constexpr char kPortalUrl[] = "http://192.168.4.1/";

// Bounds how long "Connecting" can sit without any Wi-Fi event before it's
// treated as a failed attempt. Association plus a DHCP lease normally
// finishes in a couple of seconds; 15s gives a slow/congested AP headroom
// without letting a silent hang (no event ever arriving - the exact way this
// bug was originally triggered) stall the 5-retry budget forever.
constexpr uint64_t kConnectTimeoutUs = 15 * 1000 * 1000ULL;

app_core::AppSnapshot snapshot_;
std::optional<wifi_config::StateMachine> state_machine_;
std::string ap_ssid_;
#ifndef NDEBUG
// See debug_force_charging()'s own comment (wifi_provision.hpp).
bool g_debug_force_charging = false;
#endif
// Regenerated fresh on every entry into SetupAp; never written to NVS or
// logged. Gates the setup HTTP portal - the AP itself is open.
std::string portal_password_;
// Set only when retries are exhausted and SetupAp is (re-)entered because of
// a real failure; cleared on every other transition. Drives both the status
// text and SetupData::error.
DisconnectReason last_disconnect_reason_ = DisconnectReason::None;
bool portal_active_ = false;
SemaphoreHandle_t mutex_ = nullptr;
esp_timer_handle_t connect_timeout_timer_ = nullptr;
// The setup radio demand, registered in start() and taken/released by
// apply_state_and_publish() as the state machine enters/leaves SetupAp (and
// for the reconnect that follows leaving setup). Bounded by kSetupDemandMs
// so an abandoned setup lapses back to the scheduled-sleep behaviour
// instead of holding the AP open forever.
connectivity::HoldId setup_hold_ = -1;
// How long one setup demand lasts without renewal. Reuses the existing
// 5-minute windows (connectivity::kBootWindowMs, the operator window in
// app_main) rather than a new number: entering setup, joining the AP and
// submitting the portal form are the same "a person at the board" minute
// scale those windows already sanction. Portal activity renews it (see
// renew_setup_demand()), so only genuine idleness lapses it.
constexpr uint32_t kSetupDemandMs = connectivity::kBootWindowMs;
bool has_credentials_ = false;
// STA has an address, tracked separately from the state machine because in
// SetupAp the station connects in the background (APSTA) without leaving
// setup: the AP is what the phone is joined to, the LAN address is what
// makes the board reachable at its home-network address while it is up.
bool sta_has_ip_ = false;
// Background STA attempts while in SetupAp, bounded by the same retry
// budget the Connecting state uses.
int setup_sta_retries_ = 0;
// The state the last apply_state_and_publish() acted on, so entering and
// leaving SetupAp are recognised as transitions (AP start, password
// regeneration, demand take/release) rather than re-detected from flags
// that were never reset. Seeded Offline: a boot that starts in SetupAp
// (no saved credentials) reads as entering it on the first apply.
wifi_config::StateMachine::State last_applied_state_ =
    wifi_config::StateMachine::State::Offline;
// True between wifi_manager_start_ap() and the AP going away (Connected
// transition via stop_ap, or radio_off via link_down). Distinct from
// portal_active_ (the HTTP server, started once and left running): the AP
// must be restartable on every setup entry, including after an idle lapse
// stopped the radio.
bool ap_started_ = false;
// What link_up() waits on, set by apply_state_and_publish() so that the state
// machine stays the one source of truth: kLinkUp while the station holds an
// address, kLinkGaveUp while the board has stopped trying (Offline).
EventGroupHandle_t link_events_ = nullptr;
constexpr EventBits_t kLinkUp = 1U << 0;
constexpr EventBits_t kLinkGaveUp = 1U << 1;

void lock() { xSemaphoreTake(mutex_, portMAX_DELAY); }
void unlock() { xSemaphoreGive(mutex_); }

const char* state_name(wifi_config::StateMachine::State state) {
  using State = wifi_config::StateMachine::State;
  switch (state) {
    case State::Connecting: return "Connecting";
    case State::Connected: return "Connected";
    case State::SetupAp: return "SetupAp";
    case State::Offline: return "Offline";
  }
  return "?";
}

// Mutex must be held by the caller. Logs every call site so a serial
// capture shows the full state trail, including retry-count-only changes
// that don't cross a state boundary (e.g. a mid-budget reconnect attempt).
void log_transition(const char* trigger,
                    wifi_config::StateMachine::State old_state) {
  ESP_LOGI(kTag, "%s: state %s -> %s (retry %d/%d)", trigger,
          state_name(old_state), state_name(state_machine_->state()),
          state_machine_->retries(), wifi_config::StateMachine::kMaxRetries);
}

std::string status_for_state() {
  using State = wifi_config::StateMachine::State;
  switch (state_machine_->state()) {
    case State::Connecting: {
      char buffer[40];
      std::snprintf(buffer, sizeof(buffer), "Connecting - attempt %d of %d",
                    state_machine_->retries() + 1,
                    wifi_config::StateMachine::kMaxRetries);
      return buffer;
    }
    case State::Connected:
      return "Connected";
    case State::Offline:
      return "Offline";
    case State::SetupAp:
      if (sta_has_ip_) return "Connected";
      switch (last_disconnect_reason_) {
        case DisconnectReason::AuthFailure:
          return "Wrong password - try again";
        case DisconnectReason::NotFound:
          return "Network not found - out of range";
        case DisconnectReason::Timeout:
          return "Connection timed out - try again";
        case DisconnectReason::Other:
          return "Could not connect - try again";
        case DisconnectReason::None:
          return "Waiting for phone";
      }
  }
  return {};
}

// True only for a genuine failure state, per SetupData::error's contract.
bool error_for_state() {
  return state_machine_->state() == wifi_config::StateMachine::State::SetupAp &&
        last_disconnect_reason_ != DisconnectReason::None;
}

// esp_timer callback (runs on the esp_timer task, not the LVGL thread) for a
// Connecting attempt that never produced a wifi/ip event. Routes through the
// same handle_wifi_disconnected() path as a real disconnect so the existing
// retry bound and SetupAp fallback apply unchanged; DisconnectReason::Timeout
// keeps it distinguishable from an actual 802.11 disconnect in the log and
// status text.
void connect_timeout_cb(void*) {
  ESP_LOGW(kTag, "connect attempt timed out with no wifi event");
  handle_wifi_disconnected(DisconnectReason::Timeout);
}

// Starts/stops the AP + portal to match the current state, takes/releases
// the setup radio demand on the transitions that bracket setup, and
// republishes the snapshot. Mutex must be held by the caller.
//
// This is the single funnel every state change passes through (gestures,
// wifi/ip events, credentials saved, radio up/down), which is what makes
// it the right place for the demand: entering SetupAp from sleep wakes the
// radio through connectivity like every other explicit operation, instead
// of relying on esp_wifi_start() side effects that the connectivity shell
// then races or exempts.
void apply_state_and_publish() {
  using State = wifi_config::StateMachine::State;
  // A station address obtained while in SetupAp (background APSTA connect)
  // completes a Connecting state reached by leaving setup: the gesture
  // toggled out administratively, but the link the toggle asked for is
  // already up, so Connecting would otherwise wait for an event that
  // already fired.
  if (state_machine_->state() == State::Connecting && sta_has_ip_) {
    const State before_promotion = state_machine_->state();
    state_machine_->on_connected();
    log_transition("sta_ip_already_held", before_promotion);
  }
  const State state = state_machine_->state();
  const State prev = last_applied_state_;

  if (state == State::Connecting) {
    // (Re-)arm the bound on this attempt; stop first since starting an
    // already-running one-shot timer is an error. Any transition out of
    // Connecting (below) stops it instead.
    esp_timer_stop(connect_timeout_timer_);
    const esp_err_t err =
        esp_timer_start_once(connect_timeout_timer_, kConnectTimeoutUs);
    if (err != ESP_OK) {
      ESP_LOGW(kTag, "esp_timer_start_once failed: %s", esp_err_to_name(err));
    }
  } else {
    esp_timer_stop(connect_timeout_timer_);
  }

  if (state == State::SetupAp) {
    if (prev != State::SetupAp) {
      // Entering setup (gesture, boot without credentials, or the
      // retry-budget fallback): fresh page password every entry, AP
      // (re)started even if an earlier idle lapse stopped the radio, and
      // the bounded setup demand taken so the connectivity shell holds
      // the radio up for exactly as long as setup is active.
      if (ap_ssid_.empty()) {
        ap_ssid_ = wifi_config::setup_ap_ssid(wifi_manager_ap_mac());
      }
      uint8_t random_bytes[wifi_config::kPassphraseLength];
      esp_fill_random(random_bytes, sizeof(random_bytes));
      portal_password_ =
          wifi_config::format_passphrase(random_bytes, sizeof(random_bytes));
      wifi_manager_start_ap(ap_ssid_);
      ap_started_ = true;
      if (!portal_active_) {
        portal_start();
        portal_active_ = true;
      }
      setup_sta_retries_ = 0;
      if (setup_hold_ >= 0) {
        connectivity::hold_for(setup_hold_, kSetupDemandMs);
      }
      // With saved credentials the station connects in the background
      // (APSTA): the board stays the AP the phone joined, and also
      // reachable at its LAN address. Without credentials there is no
      // station to bring up and the AP alone is the useful radio mode.
      if (has_credentials_ && !sta_has_ip_) {
        wifi_manager_reconnect_sta();
      }
    } else if (setup_hold_ >= 0) {
      // Progress inside setup (station connected/lost) is activity: renew
      // the idle bound rather than letting it fire mid-provisioning.
      connectivity::hold_for(setup_hold_, kSetupDemandMs);
    }
  } else if (state == State::Connected) {
    if (ap_started_) {
      // The AP goes away; the HTTP server stays. It is what a firmware push
      // from a machine on the same network arrives at, and leaving it up is
      // what makes that need no button to enable.
      //
      // Clearing the password is what keeps the setup form shut: with none
      // set, portal_password_ok() refuses everything, so the only route that
      // still answers is the upload - and that one asks the board.
      wifi_manager_stop_ap();
      ap_started_ = false;
    }
    if (!portal_active_) {
      portal_start();
      portal_active_ = true;
    }
    portal_password_.clear();
    sta_has_ip_ = true;
    if (setup_hold_ >= 0) connectivity::release(setup_hold_);
  } else if (state == State::Offline) {
    // Radio is off (link_down stopped it before this apply, or it never
    // started): no AP can be serving and no station holds an address.
    ap_started_ = false;
    sta_has_ip_ = false;
    if (setup_hold_ >= 0) connectivity::release(setup_hold_);
  } else if (state == State::Connecting && prev == State::SetupAp) {
    // Leaving setup (gesture toggle-out or credentials just saved) asks
    // for the station link now: take the same bounded demand for the
    // reconnect. Connected/Offline transitions above release it; the
    // lapse is the backstop if neither arrives. The shell drives the
    // association from here (link_up), never a direct kick racing it.
    if (setup_hold_ >= 0) {
      connectivity::hold_for(setup_hold_, kSetupDemandMs);
    }
  }
  last_applied_state_ = state;

  if (link_events_ != nullptr) {
    xEventGroupClearBits(link_events_, kLinkUp | kLinkGaveUp);
    if (sta_has_ip_ || state == State::Connected) {
      xEventGroupSetBits(link_events_, kLinkUp);
    } else if (state == State::Offline) {
      xEventGroupSetBits(link_events_, kLinkGaveUp);
    }
    // Connecting and SetupAp-without-station-IP set neither: an attempt is
    // in flight (or, with no credentials, no station attempt exists) and
    // link_up()'s wait is bounded by its own timeout.
  }
  snapshot_.setup.active = (state == State::SetupAp);
  snapshot_.setup.connected = sta_has_ip_ || state == State::Connected;
  snapshot_.setup.ap_ssid = ap_ssid_;
  snapshot_.setup.portal_password = portal_password_;
  snapshot_.setup.portal_url = ap_ssid_.empty() ? std::string{} : kPortalUrl;
  // The password rides in the query string, so it lands in the phone's
  // browser history and any on-path log for the LAN hop between the phone
  // and the board. Acceptable here only because it is per-session, never
  // persisted, and dead the moment setup mode exits; the page password (not
  // network isolation - the AP is open and the portal is LAN-reachable by
  // design) is the only thing protecting the portal.
  snapshot_.setup.qr_payload =
      ap_ssid_.empty()
          ? std::string{}
          : wifi_config::portal_qr_payload(kPortalUrl, portal_password_);
  snapshot_.setup.status = status_for_state();
  snapshot_.setup.error = error_for_state();
  ui::publish_snapshot(snapshot_);
}

}  // namespace

esp_err_t start(const app_core::AppSnapshot& snapshot) {
  snapshot_ = snapshot;
  mutex_ = xSemaphoreCreateMutex();
  if (mutex_ == nullptr) return ESP_ERR_NO_MEM;
  link_events_ = xEventGroupCreate();
  if (link_events_ == nullptr) return ESP_ERR_NO_MEM;

  esp_timer_create_args_t timer_args{};
  timer_args.callback = &connect_timeout_cb;
  timer_args.dispatch_method = ESP_TIMER_TASK;
  timer_args.name = "wifi_connect_timeout";
  esp_err_t result = esp_timer_create(&timer_args, &connect_timeout_timer_);
  if (result != ESP_OK) return result;

  result = nvs_store_init();
  if (result != ESP_OK) return result;

  wifi_config::Credentials creds;
  const bool has_creds = nvs_load(creds);
  has_credentials_ = has_creds;
  // Registered before the first apply_state_and_publish() below, which is
  // what takes the demand when the board boots straight into SetupAp (no
  // saved credentials). Registration only records the slot in the policy;
  // the connectivity task started after this component picks it up.
  setup_hold_ = connectivity::add_hold("setup", connectivity::Need::Online);
  if (setup_hold_ < 0) {
    ESP_LOGE(kTag, "setup radio demand registration failed; setup will "
                   "rely on direct AP start without arbitration");
  }
  state_machine_.emplace(has_creds);
  ESP_LOGI(kTag, "start: has_creds=%d initial_state=%s", has_creds,
          state_name(state_machine_->state()));

  result = wifi_manager_init();
  if (result != ESP_OK) return result;

  lock();
  if (has_creds) wifi_manager_connect_sta(creds);
  apply_state_and_publish();
  unlock();
  return ESP_OK;
}

void toggle_setup() {
  lock();
  const auto old_state = state_machine_->state();
  last_disconnect_reason_ = DisconnectReason::None;
  state_machine_->on_setup_gesture();
  log_transition("setup_gesture", old_state);
  // No direct radio kick in either direction: entering SetupAp takes the
  // setup demand in apply_state_and_publish() and leaving it takes the
  // bounded reconnect demand, so the connectivity shell owns every
  // association. Kicking reconnect_sta() here raced the shell, which
  // could radio_off() a Connecting state it saw no demand for.
  apply_state_and_publish();
  unlock();
}

void handle_wifi_connected() {
  lock();
  const auto old_state = state_machine_->state();
  last_disconnect_reason_ = DisconnectReason::None;
  if (old_state == wifi_config::StateMachine::State::SetupAp) {
    // Background station address in APSTA: record it (the LAN address is
    // live) but stay in setup - the AP and its page are what the phone is
    // using, and leaving setup here would tear the AP down mid-provision.
    sta_has_ip_ = true;
    setup_sta_retries_ = 0;
    ESP_LOGI(kTag, "sta got ip in setup (APSTA); staying in SetupAp");
    apply_state_and_publish();
    unlock();
    return;
  }
  state_machine_->on_connected();
  log_transition("connected", old_state);
  apply_state_and_publish();
  unlock();
}

void handle_wifi_disconnected(DisconnectReason reason) {
  lock();
  const auto old_state = state_machine_->state();
  if (old_state == wifi_config::StateMachine::State::SetupAp) {
    // The background station dropped: forget the address and re-attempt
    // within the setup retry budget. The AP, portal and setup state are
    // untouched - a station failure while provisioning is not a reason to
    // leave setup, and the retry cap plus the setup demand lapse bound
    // how long background attempts can drain the battery.
    sta_has_ip_ = false;
    if (has_credentials_ &&
        setup_sta_retries_ < wifi_config::StateMachine::kMaxRetries) {
      ++setup_sta_retries_;
      wifi_manager_reconnect_sta();
    }
    apply_state_and_publish();
    unlock();
    return;
  }
  // Only a refused password is cured by setup. Anything else - out of range,
  // router off - ends the attempt Offline, and the next scheduled window tries
  // again; see StateMachine::on_disconnected().
  state_machine_->on_disconnected(reason == DisconnectReason::AuthFailure);
  log_transition("disconnected", old_state);
  if (state_machine_->state() == wifi_config::StateMachine::State::Connecting) {
    wifi_manager_reconnect_sta();
  } else if (state_machine_->state() ==
             wifi_config::StateMachine::State::SetupAp) {
    // Retry budget just got exhausted; surface why.
    last_disconnect_reason_ = reason;
    ESP_LOGW(kTag, "retry budget exhausted, entering setup AP: %s",
            to_string(reason));
  } else if (state_machine_->state() ==
             wifi_config::StateMachine::State::Offline) {
    ESP_LOGW(kTag, "retry budget exhausted (%s); giving up this window",
             to_string(reason));
  }
  apply_state_and_publish();
  unlock();
}

// Provider tasks start about 1.7 s before DHCP completes, so a fetch issued at
// task start hits a stack with no route and fails with ESP_ERR_HTTP_CONNECT.
// They wait on this instead of guessing a startup delay.
bool station_has_ip() {
  lock();
  const bool connected = snapshot_.setup.connected;
  unlock();
  return connected;
}

void set_battery(const app_core::BatteryData& battery) {
  lock();
  snapshot_.battery = battery;
#ifndef NDEBUG
  if (g_debug_force_charging && snapshot_.battery.valid) {
    // Logged only on the false->true transition, not on every ~30s sample
    // while it stays forced - enough to answer "did the flag even take
    // effect" without spamming the log for the rest of the test. Without
    // this, GET /force-charging having reached this function at all was
    // only visible by inference from a screenshot.
    if (!snapshot_.battery.charging) {
      ESP_LOGI(kTag,
              "debug_force_charging: overriding charging=false to true "
              "(mV=%d percent=%u)",
              snapshot_.battery.millivolts, snapshot_.battery.percent);
    }
    snapshot_.battery.charging = true;
  }
#endif
  ui::publish_snapshot(snapshot_);
  unlock();
}

#ifndef NDEBUG
void debug_force_charging() {
  lock();
  g_debug_force_charging = true;
  unlock();
}
#endif

void set_ota(const app_core::OtaData& ota) {
  lock();
  snapshot_.ota = ota;
  ui::publish_snapshot(snapshot_);
  unlock();
}

void set_indoor(const app_core::IndoorData& indoor) {
  lock();
  snapshot_.indoor = indoor;
  ui::publish_snapshot(snapshot_);
  unlock();
}

void set_runtime_estimate(const app_core::RuntimeEstimate& estimate) {
  lock();
  // Its own AppSnapshot field, not part of BatteryData - see that field's
  // own comment in app_snapshot.hpp for why: this runs on a different task,
  // at a different cadence, than set_battery() below, and the two must not
  // share a struct either one of them assigns to wholesale.
  snapshot_.battery_runtime = estimate;
  ui::publish_snapshot(snapshot_);
  unlock();
}

void set_weather(const app_core::WeatherData& weather) {
  lock();
  snapshot_.weather = weather;
  ui::publish_snapshot(snapshot_);
  unlock();
}

void set_taiwan_market(const app_core::MarketData& market) {
  lock();
  snapshot_.taiwan_market = market;
  ui::publish_snapshot(snapshot_);
  unlock();
}

void set_us_market(const app_core::MarketData& market) {
  lock();
  snapshot_.us_market = market;
  ui::publish_snapshot(snapshot_);
  unlock();
}

void set_clock(const app_core::ClockData& clock) {
  lock();
  snapshot_.clock = clock;
  ui::publish_snapshot(snapshot_);
  unlock();
}

std::string current_ap_ssid() {
  lock();
  std::string result = ap_ssid_;
  unlock();
  return result;
}

std::string current_status_text() {
  lock();
  std::string result = status_for_state();
  unlock();
  return result;
}

std::string current_portal_password() {
  lock();
  std::string result = portal_password_;
  unlock();
  return result;
}

void handle_credentials_saved(const wifi_config::Credentials& creds) {
  lock();
  esp_err_t result = nvs_save(creds);
  if (result != ESP_OK) {
    ESP_LOGW(kTag, "NVS save failed: %s", esp_err_to_name(result));
  }
  const auto old_state = state_machine_->state();
  last_disconnect_reason_ = DisconnectReason::None;
  has_credentials_ = true;
  state_machine_->on_credentials_saved();
  log_transition("credentials_saved", old_state);
  // Applies the new station configuration (the driver's job); the
  // association itself is then owned by the shell via the reconnect
  // demand apply_state_and_publish() takes for Connecting-from-SetupAp.
  wifi_manager_connect_sta(creds);
  apply_state_and_publish();
  unlock();
}

// --- link control, for connectivity::LinkDriver ---------------------------

bool link_up(uint32_t timeout_ms) {
  using State = wifi_config::StateMachine::State;
  lock();
  const State before = state_machine_->state();
  switch (before) {
    case State::Connected:
      unlock();
      return true;
    case State::SetupAp:
      if (!has_credentials_) {
        // The AP is serving (started on setup entry) and no station
        // exists to wait for: report not-up so wait_online() correctly
        // never fires, and let the shell pace its retries. The setup
        // demand, not this return value, is what keeps the AP's radio on.
        unlock();
        return false;
      }
      if (!sta_has_ip_) wifi_manager_reconnect_sta();
      break;
    case State::Connecting:
      // Kick the attempt only while no address is held: after a radio
      // stop nothing else re-associates (the event-driven kicks assume a
      // running radio), and an associated-but-DHCP-pending station is
      // re-kicked at most once per shell timeout, which connect_or_defer
      // turns into one clean re-association.
      if (!sta_has_ip_) wifi_manager_reconnect_sta();
      break;
    case State::Offline:
      state_machine_->on_radio_up();
      log_transition("radio_up", before);
      wifi_manager_reconnect_sta();
      apply_state_and_publish();
      break;
  }
  unlock();
  xEventGroupWaitBits(link_events_, kLinkUp | kLinkGaveUp, pdFALSE, pdFALSE,
                      pdMS_TO_TICKS(timeout_ms));
  return station_has_ip();
}

void link_down() {
  using State = wifi_config::StateMachine::State;
  lock();
  const State before = state_machine_->state();
  if (before == State::SetupAp && setup_hold_ >= 0 &&
      connectivity::hold_active(setup_hold_)) {
    // The shell abandons a failed bring-up by calling down() while the
    // setup demand is still in force (e.g. no station address to wait
    // for). That is cleanup, not a radio-off decision: drop only the
    // station attempt and keep the demanded AP. A policy-decided off
    // arrives here only after the demand lapsed/was released, and takes
    // the full path below.
    wifi_manager_disconnect_sta();
    unlock();
    return;
  }
  // No SetupAp exemption: a policy-decided off ends setup with the radio,
  // which is what returns an abandoned setup to the scheduled-sleep
  // behaviour instead of exempting its AP from arbitration forever.
  state_machine_->on_radio_down();
  wifi_manager_radio_off();
  if (before != State::Offline) log_transition("radio_down", before);
  apply_state_and_publish();
  unlock();
}

void renew_setup_demand() {
  lock();
  if (state_machine_->state() == wifi_config::StateMachine::State::SetupAp &&
      setup_hold_ >= 0) {
    connectivity::hold_for(setup_hold_, kSetupDemandMs);
  }
  unlock();
}

bool wait_for_sta_ip(uint32_t timeout_ms) {
  if (link_events_ == nullptr) return false;
  return (xEventGroupWaitBits(link_events_, kLinkUp, pdFALSE, pdTRUE,
                              pdMS_TO_TICKS(timeout_ms)) &
          kLinkUp) != 0;
}

void link_set_streaming(bool streaming) { wifi_manager_set_streaming(streaming); }

const connectivity::LinkDriver& link_driver() {
  static const connectivity::LinkDriver driver = {
      &link_up, &link_down, &station_has_ip, &link_set_streaming};
  return driver;
}

}  // namespace wifi_provision
