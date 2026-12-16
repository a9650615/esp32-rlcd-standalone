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
// The setup radio demand, registered in start() and taken/released with the
// setup session (setup_session_ below): taken on entry for exactly the
// session's remaining duration, released by clear_session_locked() on every
// session end (exit, timeout, Connected, Offline). It is never held past
// the session - leaving setup with the screen gone but this hold re-taken
// for a "reconnect" was one of the reviewed blocks.
connectivity::HoldId setup_hold_ = -1;
// The setup session itself: the single owner of the deadline. The expire
// timer fires it, the connectivity hold mirrors it (taken for the same
// duration from the same instant), and only genuine user activity renews
// either - portal HTTP requests via renew_setup_demand(). Background STA
// events inside setup never renew: they are not a person at the board.
wifi_config::SetupSession setup_session_;
esp_timer_handle_t setup_expire_timer_ = nullptr;
// How long a setup session lasts without user activity. Reuses the existing
// 5-minute windows (connectivity::kBootWindowMs, the operator window in
// app_main) rather than a new number: entering setup, joining the AP and
// submitting the portal form are the same "a person at the board" minute
// scale those windows already sanction.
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

// The monotonic clock every deadline here shares (connectivity's holds use
// the same source), so the session deadline and the setup hold lapse
// together instead of drifting apart by a shell wake or a cooldown.
uint64_t now_ms() {
  return static_cast<uint64_t>(esp_timer_get_time() / 1000);
}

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
  // The AP never came up: say so instead of inviting the phone to join a
  // network that does not exist. The session stays on this terminal page
  // (no hold, no deadline) until KEY retries the same entrance.
  if (setup_session_.phase() == wifi_config::SetupSession::Phase::Failed) {
    // Failed has two actual shapes, told apart by whether an AP is still
    // serving: it never started, or it would not stop and is pending
    // recovery on the next settlement. The text (and KEY's meaning) follows
    // the serving state, not just the phase.
    return ap_started_ ? "Setup AP could not stop - press KEY to try again"
                       : "Setup AP failed - press KEY to try again";
  }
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
  if (setup_session_.phase() == wifi_config::SetupSession::Phase::Failed) {
    return true;
  }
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

void stop_expire_timer_locked() {
  if (setup_expire_timer_ != nullptr) esp_timer_stop(setup_expire_timer_);
}

// (Re)arms the session deadline timer for the session's remaining time.
// Mutex must be held by the caller. A failed arm is not fatal: the setup
// hold lapses at the same deadline, and both link_down() and the apply
// funnel check due() - the timer is the prompt path, not the only path.
void arm_expire_timer_locked() {
  if (setup_expire_timer_ == nullptr) return;
  esp_timer_stop(setup_expire_timer_);
  const uint64_t now = now_ms();
  const uint64_t deadline = setup_session_.deadline_ms();
  const uint64_t remaining_us =
      (deadline > now ? deadline - now : 0) * 1000ULL;
  const esp_err_t err =
      esp_timer_start_once(setup_expire_timer_, remaining_us);
  if (err != ESP_OK) {
    ESP_LOGW(kTag, "setup expire timer arm failed: %s",
             esp_err_to_name(err));
  }
}

// Clears the session's own presence once the AP is confirmed gone:
// deadline disarmed, page password cleared, and only this session's own
// hold released. Other holds, and a STA association another demand is
// using, are untouched. Mutex must be held by the caller.
void clear_session_locked() {
  stop_expire_timer_locked();
  setup_session_.end();
  portal_password_.clear();
  if (setup_hold_ >= 0) connectivity::release(setup_hold_);
}

// Ends the setup session's radio presence. Returns true only when the AP
// is actually gone (stopped by the SDK, or never started) and the session
// fully ended. When the SDK refuses the switch back to STA the AP is
// still serving, so nothing is torn down: the session is marked Failed
// (pending recovery - the next settlement retries the stop), ap_started_
// and the page password stay, and the setup hold is retained, because all
// three still describe the serving AP. Publishing derives UI/online from
// that actual state, never from the intended one. Mutex held by caller.
bool try_end_session_locked() {
  if (ap_started_) {
    const esp_err_t err = wifi_manager_stop_ap();
    if (err != ESP_OK) {
      ESP_LOGE(kTag, "setup AP stop refused (%s); AP still serving, "
                     "session pending recovery",
               esp_err_to_name(err));
      setup_session_.fail();
      return false;
    }
    ap_started_ = false;
  }
  clear_session_locked();
  return true;
}

// The one settlement every entrance shares. If the monotonic deadline has
// passed, the session ends now (AP stop attempted, own hold released only
// on confirmed stop) and the state machine moves to the post-setup target.
// Idempotent and re-enterable: the timer callback, every input handler and
// the apply funnel all call it first, so deadline-vs-input ordering can
// never change the outcome - an input at/past the deadline always acts on
// the already-settled state. A stale callback against a fresh session is
// a no-op because due() compares against the live deadline. Returns
// whether it fired. Mutex must be held by the caller.
bool expire_due_session_locked() {
  if (!setup_session_.due(now_ms())) return false;
  const wifi_config::StateMachine::State before = state_machine_->state();
  ESP_LOGW(kTag, "setup session timed out after %u ms without user activity",
           static_cast<unsigned>(kSetupDemandMs));
  if (!try_end_session_locked()) {
    ESP_LOGW(kTag, "setup timeout could not stop the AP; pending recovery");
  }
  state_machine_->on_setup_exit();
  log_transition("setup_timeout", before);
  // The settlement is an applied transition even when the caller goes on
  // to act on the settled state without an intermediate publish (KEY at
  // the deadline re-enters in the same lock): the next apply must read
  // prev as the post-exit state, or its SetupAp entry detection would
  // still see the long-expired session's SetupAp.
  last_applied_state_ = state_machine_->state();
  return true;
}

// Starts/stops the AP + portal to match the current state, opens/ends the
// setup session on the transitions that bracket SetupAp, and republishes
// the snapshot. Mutex must be held by the caller.
//
// This is the single funnel every state change passes through (gestures,
// wifi/ip events, credentials saved, radio up/down, session timeout), which
// is what makes it the right place for the session: entering SetupAp from
// sleep wakes the radio through connectivity like every other explicit
// operation, and every exit from SetupAp - gesture, credentials saved,
// timeout, Connected - closes the AP and drops the setup hold in the same
// apply that hides the setup page, so screen, AP and hold never disagree.
void apply_state_and_publish() {
  using State = wifi_config::StateMachine::State;
  // Deadline backstop: the expire timer is the prompt path, but any apply
  // arriving after the deadline (timer task delayed, a shell call carrying
  // the clock past it) ends the session here too - one funnel, one outcome,
  // never dependent on the shell's failure cooldown having elapsed.
  expire_due_session_locked();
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
    if (setup_session_.phase() == wifi_config::SetupSession::Phase::Failed) {
      // Terminal failure page: the AP attempt failed (nothing serving, no
      // hold, no deadline), or a stop is pending recovery (still serving;
      // toggle_setup()/link_down() retry it). Nothing retries on its own;
      // toggle_setup() (KEY) is the one way back in.
      stop_expire_timer_locked();
    } else if (!setup_session_.active() && prev != State::SetupAp) {
      // Entering setup (gesture, boot without credentials, or the
      // retry-budget fallback): fresh page password every entry, AP
      // (re)started even if an earlier idle lapse stopped the radio, and
      // the session opened with its deadline and matching radio demand so
      // the connectivity shell holds the radio up for exactly as long as
      // the session is active - no longer.
      if (ap_ssid_.empty()) {
        ap_ssid_ = wifi_config::setup_ap_ssid(wifi_manager_ap_mac());
      }
      uint8_t random_bytes[wifi_config::kPassphraseLength];
      esp_fill_random(random_bytes, sizeof(random_bytes));
      portal_password_ =
          wifi_config::format_passphrase(random_bytes, sizeof(random_bytes));
      const esp_err_t err = wifi_manager_start_ap(ap_ssid_);
      if (err != ESP_OK) {
        // No serving AP to publish: fail the session terminally instead of
        // showing a QR/SSID for a network that never came up (the old code
        // set ap_started_ unconditionally and swallowed every error).
        setup_session_.fail();
        portal_password_.clear();
        ap_started_ = false;
        ESP_LOGE(kTag, "setup AP failed to start: %s (KEY retries)",
                 esp_err_to_name(err));
      } else {
        ap_started_ = true;
        if (!portal_active_) {
          portal_start();
          portal_active_ = true;
        }
        setup_sta_retries_ = 0;
        setup_session_.enter(now_ms(), kSetupDemandMs);
        arm_expire_timer_locked();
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
      }
    }
    // Active inside setup: deliberately nothing to renew here. Background
    // STA progress (connected/lost) reaches this same apply, and it is not
    // user activity - renewing on it held an abandoned setup open forever.
    // Only renew_setup_demand() (portal requests) extends the deadline.
  } else if (state == State::Connected) {
    // The AP goes away; the HTTP server stays. It is what a firmware push
    // from a machine on the same network arrives at, and leaving it up is
    // what makes that need no button to enable. Clearing the password (in
    // clear_session_locked, once the AP is confirmed gone) is what keeps
    // the setup form shut: with none set,
    // portal_password_ok() refuses everything, so the only route that still
    // answers is the upload - and that one asks the board.
    // try_end_session_locked publishes a still-serving AP (Failed, pending
    // recovery) if the SDK refused the mode switch; this apply retries it
    // on every entry until the AP is actually gone.
    try_end_session_locked();
    if (!portal_active_) {
      portal_start();
      portal_active_ = true;
    }
    sta_has_ip_ = true;
  } else if (state == State::Offline) {
    // Radio off (link_down stopped it before this apply, a session timeout
    // with no credentials landed here, or it never started): no AP can be
    // serving and no station holds an address. try_end's stop is a no-op
    // when the radio already went off first.
    try_end_session_locked();
    sta_has_ip_ = false;
  } else if (state == State::Connecting) {
    // Leaving setup (KEY toggle-out, credentials just saved, or a timeout
    // whose target is Connecting): the session ends in this same apply -
    // AP closed, only the setup hold released, page hidden. The station
    // lifecycle continues under whatever other demand exists (boot window,
    // linger, scheduled sources) via the shell's link_up, never under a
    // leftover setup hold behind a hidden page, and never via a direct
    // kick here racing the shell.
    try_end_session_locked();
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
  // The page is shown while setup is the state OR an AP is still actually
  // serving (a stop the SDK refused leaves it pending recovery outside
  // SetupAp). Derived from the serving facts, so the UI can never claim
  // the AP closed while it is up, nor hide a failed start's retry page.
  snapshot_.setup.active = (state == State::SetupAp) || ap_started_;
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
  // A QR for an AP that is not serving (ended, or never started) would
  // point the phone at nothing: publish one only while an AP is actually
  // up - including a stop-pending one, whose password is still valid.
  snapshot_.setup.qr_payload =
      (ap_started_ && !ap_ssid_.empty() && !portal_password_.empty())
          ? wifi_config::portal_qr_payload(kPortalUrl, portal_password_)
          : std::string{};
  snapshot_.setup.status = status_for_state();
  snapshot_.setup.error = error_for_state();
  ui::publish_snapshot(snapshot_);
}

// esp_timer callback (esp_timer task) at the session deadline. Ends the
// session through the same funnel as every other transition, so the AP
// closes at the deadline itself - not when the connectivity shell next
// wakes from a failure cooldown, and not only when no other demand is
// keeping the radio up.
void setup_expire_cb(void*) {
  lock();
  if (expire_due_session_locked()) {
    apply_state_and_publish();
  }
  unlock();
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

  esp_timer_create_args_t expire_args{};
  expire_args.callback = &setup_expire_cb;
  expire_args.dispatch_method = ESP_TIMER_TASK;
  expire_args.name = "wifi_setup_expire";
  result = esp_timer_create(&expire_args, &setup_expire_timer_);
  if (result != ESP_OK) {
    // The session deadline is still enforced by the matching hold lapse
    // (link_down due-check) and the apply funnel's due-check; only the
    // prompt timer path is lost.
    ESP_LOGE(kTag, "setup expire timer create failed: %s",
             esp_err_to_name(result));
    setup_expire_timer_ = nullptr;
  }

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
  // Deadline settlement first, shared with the timer callback: a KEY at or
  // past the deadline always acts on the already-settled post-setup state,
  // so KEY-first and timer-first at the same instant end identically (the
  // expired session settles, then this gesture is a fresh entry).
  expire_due_session_locked();
  const auto old_state = state_machine_->state();
  if (setup_session_.phase() == wifi_config::SetupSession::Phase::Failed &&
      ap_started_) {
    // A stop the SDK refused is still pending and the AP still serving:
    // KEY first retries that stop. Only once the AP is actually gone does
    // the gesture apply (from the post-setup state it settled into).
    if (!try_end_session_locked()) {
      apply_state_and_publish();
      unlock();
      return;
    }
  } else if (setup_session_.phase() ==
             wifi_config::SetupSession::Phase::Failed) {
    // The failed-AP page: KEY is the retry. Same entrance as every other
    // setup entry - clear Failed and let apply re-enter from a non-SetupAp
    // previous state (the state machine itself never left SetupAp).
    setup_session_.end();
    last_applied_state_ = wifi_config::StateMachine::State::Offline;
    last_disconnect_reason_ = DisconnectReason::None;
    log_transition("setup_retry", old_state);
    apply_state_and_publish();
    unlock();
    return;
  }
  last_disconnect_reason_ = DisconnectReason::None;
  state_machine_->on_setup_gesture();
  log_transition("setup_gesture", old_state);
  // No direct radio kick in either direction: entering SetupAp opens the
  // session (AP + demand) in apply_state_and_publish(), and leaving it
  // ends the session there too (AP closed, own hold released), so the
  // connectivity shell owns every association under whatever demand
  // remains. Kicking reconnect_sta() here raced the shell, which could
  // radio_off() a Connecting state it saw no demand for.
  apply_state_and_publish();
  unlock();
}

void handle_wifi_connected() {
  lock();
  expire_due_session_locked();
  const auto old_state = state_machine_->state();
  last_disconnect_reason_ = DisconnectReason::None;
  if (old_state == wifi_config::StateMachine::State::SetupAp) {
    // Background station address in APSTA: record it (the LAN address is
    // live) but stay in setup - the AP and its page are what the phone is
    // using, and leaving setup here would tear the AP down mid-provision.
    // Not user activity: the session deadline does not move for this.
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
  expire_due_session_locked();
  const auto old_state = state_machine_->state();
  if (old_state == wifi_config::StateMachine::State::SetupAp) {
    // The background station dropped: forget the address and re-attempt
    // within the setup retry budget. The AP, portal and setup state are
    // untouched - a station failure while provisioning is not a reason to
    // leave setup, and the retry cap plus the session deadline bound how
    // long background attempts can drain the battery. The retry kick is
    // the existing event-driven lifecycle (one kick per disconnect, capped);
    // like the connect it follows, it is not user activity and does not
    // renew the deadline.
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
  expire_due_session_locked();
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
  // association itself is then owned by the shell under whatever demand
  // remains once apply ends the session (AP closed, setup hold released).
  wifi_manager_connect_sta(creds);
  apply_state_and_publish();
  unlock();
}

// --- link control, for connectivity::LinkDriver ---------------------------

bool link_up(uint32_t timeout_ms) {
  using State = wifi_config::StateMachine::State;
  lock();
  expire_due_session_locked();
  const State before = state_machine_->state();
  switch (before) {
    case State::Connected:
      unlock();
      return true;
    case State::SetupAp:
      if (setup_session_.phase() ==
          wifi_config::SetupSession::Phase::Failed) {
        // Terminal failure page. Online is reported only from an actual
        // station address: a failed first AP start has neither radio nor
        // address, and claiming up put the shell "online" with no
        // interface at all (providers then ran against nothing). The
        // shell's bounded backoff drives link_down's cleanup below, and
        // KEY - never a silent retry - restarts the AP. (A stop pending
        // recovery never sits in SetupAp; expiry settles it out first.)
        const bool held = sta_has_ip_;
        unlock();
        return held;
      }
      if (!setup_session_.active() || !ap_started_) {
        // Unreachable by construction (apply opens the session and starts
        // the AP synchronously on entering SetupAp); fail closed rather
        // than claim a serving AP there is not.
        const bool held = sta_has_ip_;
        unlock();
        return held;
      }
      if (!has_credentials_ || sta_has_ip_) {
        // The demanded radio mode is the AP, and it is serving (started on
        // session entry): up. The station address is tracked separately
        // (sta_has_ip_ / wait_for_sta_ip) - reporting not-up here made the
        // shell loop failed bring-ups against a healthy AP, each cycle
        // counting a link failure and delaying the session deadline by a
        // full failure pause.
        unlock();
        return true;
      }
      // Credentials saved, background APSTA attempt in flight, no address
      // yet: wait bounded for the address below, but do not kick. The
      // attempt is already running (entry kick, then one kick per
      // disconnect event); a kick per shell cycle is a silent retry loop
      // with no user action behind it.
      break;
    case State::Connecting:
      // A stop pending recovery (Failed with the AP still serving) gets
      // its retry here too: the shell's bring-up is a settlement entrance,
      // and once the SDK switches to STA the kick below owns the station.
      if (setup_session_.phase() ==
              wifi_config::SetupSession::Phase::Failed &&
          ap_started_) {
        try_end_session_locked();
      }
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
  // Same settlement as every other entrance: a deadline the delayed timer
  // task has not landed yet ends here, whoever carried the clock here.
  const bool expired = expire_due_session_locked();
  const State before = state_machine_->state();

  if (before == State::SetupAp &&
      setup_session_.phase() == wifi_config::SetupSession::Phase::Failed &&
      !ap_started_) {
    // Policy radio-off while the failed-start page is showing: the radio
    // goes off, the page and its KEY-retry state stay. No state
    // transition - apply republishes the same terminal page with the
    // address gone.
    wifi_manager_radio_off();
    sta_has_ip_ = false;
    apply_state_and_publish();
    unlock();
    return;
  }

  if (before == State::SetupAp && setup_session_.active()) {
    // Live and not due (settlement above just ran): the shell abandoning
    // a failed bring-up is not a radio-off decision and not a session
    // end. The AP and the background STA attempt belong to the session,
    // so leave them exactly as they are. (The old code disconnected the
    // station here, killing the session's own attempt on every cycle.)
    unlock();
    return;
  }

  // Post-setup states (including just-expired): a stop pending recovery
  // retries here. If the SDK still refuses and another demand keeps the
  // radio, leave the radio (and that demand) alone - the still-serving
  // AP stays published as pending. With no other demand, the radio-off
  // below is itself the recovery: stopping the radio takes the AP down
  // for real, so the session then ends truthfully.
  if (setup_session_.phase() == wifi_config::SetupSession::Phase::Failed &&
      ap_started_) {
    if (!try_end_session_locked() &&
        connectivity::any_other_hold_active(setup_hold_)) {
      apply_state_and_publish();
      unlock();
      return;
    }
    if (setup_session_.phase() ==
        wifi_config::SetupSession::Phase::Failed) {
      wifi_manager_radio_off();
      ap_started_ = false;
      clear_session_locked();
    }
  } else if (expired &&
             connectivity::any_other_hold_active(setup_hold_)) {
    // Another demand keeps the radio: the STA lifecycle continues under
    // it (shell link_up from Connecting/Offline). Switching the radio
    // off here would tear down work that is not this session's.
    apply_state_and_publish();
    unlock();
    return;
  }

  // Policy-decided off (or a timed-out session with no other demand):
  // setup ends with the radio, which is what returns an abandoned setup
  // to the scheduled-sleep behaviour instead of exempting its AP from
  // arbitration forever.
  state_machine_->on_radio_down();
  wifi_manager_radio_off();
  if (before != State::Offline) log_transition("radio_down", before);
  apply_state_and_publish();
  unlock();
}

void renew_setup_demand() {
  lock();
  // Deadline first: portal activity arriving at/past the deadline (timer
  // callback delayed) settles the expired session instead of renewing it,
  // and the settlement publishes in this same step. SetupSession::renew
  // refuses a due session itself as the second line of the same rule.
  if (expire_due_session_locked()) {
    apply_state_and_publish();
    unlock();
    return;
  }
  if (setup_session_.active()) {
    // Genuine user activity (a portal request): move the one deadline and
    // its mirror hold together, from the same instant.
    setup_session_.renew(now_ms(), kSetupDemandMs);
    arm_expire_timer_locked();
    if (setup_hold_ >= 0) {
      connectivity::hold_for(setup_hold_, kSetupDemandMs);
    }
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
