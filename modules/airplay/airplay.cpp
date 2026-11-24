#include "airplay.hpp"

#include "connectivity.hpp"
#include "ota_quiesce.hpp"

#include "artwork.hpp"

#ifdef CONFIG_AIRPLAY_ENABLE

#include "esp_raop_receiver.h"

#include "audio.hpp"
#include "media_registry.hpp"
#include "now_playing_controller.hpp"
#include "tray_registry.hpp"

#include <algorithm>
#include <mutex>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>

namespace airplay {

namespace {

const char *kTag = "airplay";
raop_handle_t *g_handle = nullptr;

// Regenerate exactly with: python3 scripts/svg-to-bitmap.py components/ui/assets/airplay-bold.svg --width 20 --height 20 --fit viewbox --threshold 0.35 --min-stroke 1 --emit-bytes kAirPlayBoldBitmap
constexpr uint8_t kAirPlayBoldBitmap[] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3f, 0xff, 0xc0,
    0x7f, 0xff, 0xe0, 0x70, 0x00, 0xe0, 0x70, 0x00, 0xe0, 0x70, 0x00, 0xe0,
    0x70, 0x00, 0xe0, 0x70, 0x00, 0xe0, 0x70, 0x00, 0xe0, 0x70, 0x00, 0xe0,
    0x70, 0x60, 0xe0, 0x70, 0xf0, 0xe0, 0x39, 0xf9, 0xc0, 0x3b, 0x9d, 0xc0,
    0x07, 0xfe, 0x00, 0x07, 0xfe, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static_assert(sizeof(kAirPlayBoldBitmap) ==
                  app_core::kTrayIconBitmapBytes,
              "airplay-bold bitmap must be 60 tight-packed bytes");
app_core::TrayIndicatorHandle g_tray_indicator;

// --- Now-playing page: this module's own copy of what it has published so
// far. Kept here rather than read back out of the registry because RAOP
// delivers this in pieces - METADATA carries no progress, PROGRESS carries
// no title - and each event must update its own fields without blanking the
// others.
app_core::MediaSourceHandle g_media_source;
app_core::NowPlaying g_now_playing;

// Derives NowPlaying::elapsed_ms between the sender's own (rare) progress
// reports - see now_playing_controller.hpp's own comment on ElapsedTracker
// for the capture that proved this was needed. Reset alongside g_now_playing
// at RAOP_EVENT_CONNECTED and RAOP_EVENT_DISCONNECTED; every other event
// below feeds it through elapsed_on_report()/_on_freeze()/_on_resume().
app_core::ElapsedTracker g_elapsed;

// Guards g_now_playing and g_elapsed. Before the periodic republish added
// below, only the RTSP thread (esp-raop-receiver's raop.c rtsp_thread(),
// which is what actually calls handle_event() for every RAOP_EVENT_*) ever
// touched this state, so nothing protected it. feed_audio()'s heartbeat
// (below) now also calls into publish(), from the audio output task
// (esp-raop-receiver's audio_buffer.c) - a second task, reading and, via
// publish()'s own volume/elapsed refresh, also *writing* g_now_playing. An
// unguarded interleaving could read one of its std::string fields
// (title/subtitle/detail/source) mid-assignment, which is a crash, not just
// a stale value - the exact hazard media_registry.cpp's own g_mutex exists
// for, one layer further out. Every touch of g_now_playing or g_elapsed
// happens with this held; see publish() vs. publish_locked() below for how
// callers that are already mutating the state avoid taking it twice.
std::mutex g_state_mutex;

// The sender's chosen name, if raop.c's mDNS search has found one yet (it
// resolves asynchronously, a few seconds after CONNECTED - see
// raop_get_remote_hostname()'s own comment) - otherwise the protocol's own
// name, same fallback the CONNECTED handler below used unconditionally
// before this existed.
//
// mDNS hostnames are already ASCII-normalised with spaces turned into
// hyphens (observed on hardware: "yuu-matosho-iPhone-16-ha" for a phone
// actually named with spaces) - turning them back is a cheap, good-enough
// undo, not an exact inverse (a name with a genuine hyphen in it loses that
// hyphen too), and it was the option chosen over the alternatives: parsing
// the DACP TXT record's CtlN field is not guaranteed present on every
// sender, and a full mDNS TXT parser for one display string was judged more
// machinery than this is worth.
std::string source_name_from_hostname(const char *hostname) {
  if (hostname == nullptr || hostname[0] == '\0') return "AIRPLAY";
  std::string name(hostname);
  std::replace(name.begin(), name.end(), '-', ' ');
  return name;
}

// The same monotonic millisecond clock ui_app.cpp's own carousel runs on
// (esp_timer_get_time() is microseconds since boot, steady across light
// sleep) - not the sender's clock, which this device cannot read
// continuously, only sample at whatever moments the sender chooses to
// report. Used everywhere below that needs "now" for the elapsed-time
// derivation, so every caller's idea of "now" comes from the same call
// site's rounding rather than drifting apart by a microsecond or two.
uint64_t now_ms() { return static_cast<uint64_t>(esp_timer_get_time() / 1000); }

// The actual work of publish() below, split out so a caller that is already
// holding g_state_mutex (every RAOP_EVENT_* case in handle_event(), which
// mutates g_now_playing/g_elapsed and then must publish the result
// atomically with that mutation - see g_state_mutex's own comment) can call
// straight in without taking a non-recursive mutex a second time on the same
// thread. publish() below is the version anyone else (feed_audio()'s
// heartbeat, which has nothing of its own to mutate first) should call.
void publish_locked() {
  // Volume is read at publish time rather than tracked: raop_get_volume()
  // returns the current level in SOFTWARE mode too (RAOP_EVENT_VOLUME is
  // HARDWARE-only), so there is nothing to subscribe to and nothing to keep
  // in sync.
  //
  // What it returns is not 0.0-1.0, though - it is handle->volume, set
  // verbatim from the RTSP SET_PARAMETER body's "volume: <dB>" field
  // (raop.c) and consumed the same raw way in audio_buffer.c's software
  // gain stage: AirPlay's wire format is dB, roughly -30.0 (quietest) to
  // 0.0 (loudest), with -144.0 as the protocol's explicit mute sentinel
  // (the exact threshold audio_buffer.c zeroes PCM at). Convert to the
  // 0.0-1.0 NowPlaying::volume expects, and leave the level untouched on
  // mute rather than reporting 0 - NowPlaying::muted is what says
  // "silenced"; the dB value that produced it is not recoverable once the
  // sender has overwritten handle->volume with -144.0, so the last known
  // level is the best available answer to "where the level was".
  if (g_handle != nullptr) {
    // Asked before the level is read, not inferred from the level itself.
    // Between SETUP and the sender's first SET_PARAMETER the library holds a
    // placeholder, and that placeholder is a perfectly ordinary dB value - it
    // was -20.0 when this was written, which this file's own conversion below
    // would have turned into a confident, wrong "33%" on the panel before any
    // sender had chosen anything. Testing the placeholder's value would also
    // make a sender that genuinely picks it read as unset. This flag is the
    // only thing that separates the two, and it re-arms on every SETUP.
    if (!raop_volume_is_known(g_handle)) {
      // Negative is NowPlaying::volume's own "nothing reported yet", which
      // the overlay already declines to open on.
      g_now_playing.volume = -1.0f;
      g_now_playing.muted = false;
    } else {
      const float vol_db = raop_get_volume(g_handle);
      if (vol_db <= -144.0f) {
        g_now_playing.muted = true;
      } else {
        constexpr float kMinDb = -30.0f;
        g_now_playing.muted = false;
        g_now_playing.volume =
            (std::clamp(vol_db, kMinDb, 0.0f) - kMinDb) / -kMinDb;
      }
    }
  }
  if (g_now_playing.session_open) {
    // Elapsed time is derived, not stored: RAOP_EVENT_PROGRESS only updates
    // g_elapsed (elapsed_on_report(), below), never g_now_playing.elapsed_ms
    // directly, so every publish - whether triggered by a real RAOP event or
    // by feed_audio()'s periodic heartbeat - recomputes it fresh from
    // whatever local time has passed since the sender last actually said
    // something. See now_playing_controller.hpp's ElapsedTracker comment for
    // why this exists at all.
    g_now_playing.elapsed_ms = app_core::elapsed_now(g_elapsed, now_ms());
    g_now_playing.total_ms = g_elapsed.total_ms;
    // Same reasoning as elapsed above: the hostname search
    // (esp-raop-receiver/src/raop.c's search_remote()) resolves
    // asynchronously, well after RAOP_EVENT_CONNECTED already published the
    // "AIRPLAY" fallback, so this is re-checked on every publish rather than
    // only once at connect time - the first publish after the name resolves
    // is what actually gets it onto the page. Cheap and idempotent once it
    // has resolved (same string in, same string out), so there is no reason
    // to special-case "already upgraded, skip it".
    g_now_playing.source = source_name_from_hostname(raop_get_remote_hostname());
  }
  // A session ran with the tray icon lit, audio playing, and the page never
  // appearing - which means this call and the UI's own read of the registry
  // disagree, and nothing in either logs enough to say which side is wrong.
  // The handle's slot is here because an invalid one is silently ignored by
  // publish_now_playing() (it logs, but only under its own tag), and
  // session_open because that single bool is what the page's availability
  // and its seize both hang off.
  ESP_LOGI(kTag,
           "publish: slot=%d open=%d state=%d title='%s' vol=%.2f "
           "elapsed=%lu/%lu source='%s'",
           static_cast<int>(g_media_source.slot),
           g_now_playing.session_open ? 1 : 0,
           static_cast<int>(g_now_playing.state), g_now_playing.title.c_str(),
           g_now_playing.volume,
           static_cast<unsigned long>(g_now_playing.elapsed_ms),
           static_cast<unsigned long>(g_now_playing.total_ms),
           g_now_playing.source.c_str());
  app_core::publish_now_playing(g_media_source, g_now_playing);
}

// Takes g_state_mutex itself - the version to call from anywhere that is not
// already holding it (feed_audio()'s heartbeat below is the only such
// caller today). See publish_locked()'s own comment for why the two exist
// separately.
void publish() {
  std::lock_guard<std::mutex> lock(g_state_mutex);
  publish_locked();
}

// --- The link, for the whole streaming session ---------------------------
//
// A session needs the radio up and Wi-Fi modem sleep off: sustained AirPlay
// audio over Wi-Fi with power save on glitches - there is no low-power "wait for
// a packet, sleep, wake" path through continuous RTP reception the way this
// board's other, bursty network activity can get away with.
//
// That is stated to connectivity as a *hold*, not done here. This used to save
// the current power-save mode on CONNECTED, switch it off, and write the saved
// value back on DISCONNECTED. Two things broke that and both were reproduced on
// hardware: a second SETUP arriving before a TEARDOWN raised CONNECTED twice
// and saved "off" over the saved "on", so the eventual restore wrote "off" back;
// and a SETUP that fails after CONNECTED has fired never produces a
// DISCONNECTED at all (raop.c only tears down a session that got as far as
// having an RTP context). Either way Wi-Fi stayed in no-power-save for good,
// the CPU could never again enter light sleep, and nothing on the panel said
// so. A hold is idempotent in both directions, and this one is also timed, so
// that a session that vanishes without a goodbye costs the lapse below and not
// the battery.
//
// The grace covers SETUP to the first audio; the heartbeat in feed_audio()
// renews it for as long as audio flows.
constexpr uint32_t kSessionGraceMs = 60'000;
constexpr uint32_t kSessionHeartbeatMs = 30'000;

connectivity::HoldId session_hold() {
  static const connectivity::HoldId id =
      connectivity::add_hold("airplay", connectivity::Need::Streaming);
  return id;
}

// Everything that has to come back to rest when a session ends, whichever
// way it ends: a sender disconnecting, or a firmware write taking the module
// away underneath one. Extracted rather than written twice, because the two
// paths drifting apart is the failure that would not show up until the day
// somebody pushes firmware mid-song and the panel keeps claiming AirPlay is
// playing with the radio still pinned awake.
//
// Safe when no session is open and safe to call twice, which the OTA contract
// requires: audio_stream_close() is a documented no-op on a closed stream,
// set_tray_indicator_active(false) on an inactive slot is idempotent, and
// restoring the saved power-save mode over itself is a write of the same
// value.
void release_session() {
  audio::audio_stream_close();
  ESP_LOGI(kTag, "tray indicator: requesting slot %d active=false",
           static_cast<int>(g_tray_indicator.slot));
  app_core::set_tray_indicator_active(g_tray_indicator, false);
  connectivity::release(session_hold());
  {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_now_playing = app_core::NowPlaying{};
    g_elapsed = app_core::ElapsedTracker{};
  }
  app_core::clear_media_session(g_media_source);
}

// Defined after airplay_deinit() so there is one teardown path rather than a
// copy; declared here because airplay_init() registers it.
void quiesce_for_ota();

// --- RAOP callbacks ---------------------------------------------------

// Real audio, straight into modules/audio's streaming sink - no format
// adaptation needed: raop_audio_output_cb_t's own contract is already
// "16-bit stereo, 44.1kHz" (esp_raop_receiver.h), exactly what
// audio_stream_open(44100) (see handle_event() below) expects.
//
// Does not track "is a stream open" itself: audio::audio_stream_write()
// already refuses cleanly - logged, ESP_ERR_INVALID_STATE, no crash, no
// corrupted state - if called with none open. That can only happen here
// if a frame arrives outside the CONNECTED/DISCONNECTED bracket below,
// which would itself mean the RAOP session's own event ordering broke -
// worth that log line existing on its own account, not worth this module
// duplicating the open/closed state to guard against a case its one
// caller (raop_core.c) is not supposed to produce.
//
// Also this module's periodic republish heartbeat - the tick source that
// keeps the now-playing page's derived elapsed time and volume current
// between RAOP events (see ElapsedTracker's comment, now_playing_
// controller.hpp, and publish_locked()'s volume comment above). Picked over
// a dedicated esp_timer for one reason: it needs no new task, no new
// lifecycle to start at CONNECTED and stop at DISCONNECTED (or leave
// running and no-op the rest of the time) - it reuses a callback that is
// already invoked continuously for exactly the case that mattered in the
// bug report (audio playing, nothing else touching the page for the rest of
// the track). The tradeoff, and why the common-case cost is a single
// integer comparison: this function runs on the audio output task
// (esp-raop-receiver/src/audio_buffer.c's audio_output_task()), and
// anything slow or blocking here shows up as an audible dropout, not a
// missed log line. The mutex taken once a second inside publish() is the
// one exception - unavoidable once two tasks touch g_now_playing at all
// (see g_state_mutex's own comment) - and bounded: its only other holder is
// the RTSP thread's own brief mutate-then-publish sections below, never a
// long hold.
//
// One real gap this leaves: while paused (or buffering, or stopped), audio
// stops flowing, so this heartbeat stops firing along with it. A volume
// change that arrives *during* a pause will not reach the page until
// playback resumes and this starts running again - accepted, because the
// value that matters most while frozen (elapsed time) is not supposed to
// move anyway, and every state *transition* (PAUSED, BUFFERING, STOPPED,
// PLAYING again) still publishes immediately from handle_event() below, on
// the RTSP thread, independent of this heartbeat.
void feed_audio(const uint8_t *data, size_t len, void * /*user_ctx*/) {
  const esp_err_t result = audio::audio_stream_write(data, len);
  if (result != ESP_OK) {
    ESP_LOGW(kTag, "audio_stream_write failed: %s", esp_err_to_name(result));
  }

  // About once a second, not "on every buffer": PCM arrives many times a
  // second (a handful of ms of audio per callback), and re-publishing at
  // that rate would turn "a cheap timestamp comparison in the common case"
  // into a mutex-and-string-copy storm on the audio path - the exact thing
  // this design was picked to avoid. A plain static microsecond timestamp,
  // not app state, so it survives independent of any session (harmless: the
  // gate below still only calls publish() while g_handle exists, i.e. a
  // session is open).
  static int64_t s_last_publish_us = 0;
  constexpr int64_t kRepublishIntervalUs = 1'000'000;
  const int64_t now_us = esp_timer_get_time();
  if (g_handle != nullptr && now_us - s_last_publish_us >= kRepublishIntervalUs) {
    s_last_publish_us = now_us;
    connectivity::hold_for(session_hold(), kSessionHeartbeatMs);
    publish();
  }
}

// Session boundaries, from the RAOP receiver's own event callback rather
// than inferred from feed_audio() going quiet - CONNECTED fires once, at
// RTSP SETUP, before any audio can arrive; DISCONNECTED fires once, at
// RTSP TEARDOWN, after which audio_buffer_deinit() means no more audio
// ever will (confirmed by reading raop_core.c's internal_cmd_cb - both are
// real, already-wired dispatch sites, not stubs).
//
// Every other event (BUFFERING/PLAYING/STOPPED/PAUSED/METADATA/ARTWORK/
// PROGRESS/STALLED) is a sub-state within one still-open session. None of
// them touches the audio path - audio_stream_write() holds the amplifier
// continuously across chunks and only drops it at close, so reacting to
// play/pause there would add close-then-reopen churn for no benefit. They
// are handled below solely to keep the now-playing page current.
void handle_event(raop_event_t event, void *event_data,
                  void * /*user_ctx*/) {
  switch (event) {
    case RAOP_EVENT_CONNECTED: {
      connectivity::hold_for(session_hold(), kSessionGraceMs);
      ESP_LOGI(kTag, "tray indicator: requesting slot %d active=true",
               static_cast<int>(g_tray_indicator.slot));
      app_core::set_tray_indicator_active(g_tray_indicator, true);
      // AirPlay 1 streams at exactly one rate; see
      // modules/audio/README.md's streaming section for why this needs
      // the codec closed and reopened rather than merely reconfigured,
      // and for what happens if a notification tone is requested while
      // this session is open (refused - the same busy guard
      // audio_play_tone_async() already checks, not anything new here).
      const esp_err_t result = audio::audio_stream_open(44100);
      if (result != ESP_OK) {
        ESP_LOGW(kTag,
                 "audio_stream_open failed: %s - this session's audio has "
                 "nowhere to go",
                 esp_err_to_name(result));
      }
      // Open the session before any title arrives: the page's own seize
      // state machine seizes the screen on the first tick session_open is
      // true, whatever the title is (an explicit was_open flag makes sure
      // an empty title still seizes) - waiting here for METADATA would just
      // delay that by however long the sender takes to send it.
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_now_playing = app_core::NowPlaying{};
        g_now_playing.session_open = true;
        g_now_playing.state = app_core::MediaState::Buffering;
        // The protocol's own name, not a device name: RAOP exposes no API
        // for what the sender calls itself, and raop.c's mDNS search for
        // one has not had time to resolve yet at this point in the session
        // - publish_locked() re-checks it on every later publish and
        // upgrades this once it has (see that function's own comment).
        g_now_playing.source = "AIRPLAY";
        // Fresh tracker for a fresh session - g_elapsed{} defaults to
        // reported_ms=0, advancing=false, exactly matching the Buffering
        // state just set above.
        g_elapsed = app_core::ElapsedTracker{};
        publish_locked();
      }
      break;
    }
    case RAOP_EVENT_DISCONNECTED:
      release_session();
      break;
    case RAOP_EVENT_METADATA: {
      const auto *meta = static_cast<const raop_metadata_t *>(event_data);
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (meta != nullptr) {
          g_now_playing.title = meta->title != nullptr ? meta->title : "";
          g_now_playing.subtitle =
              meta->artist != nullptr ? meta->artist : "";
          g_now_playing.detail = meta->album != nullptr ? meta->album : "";
        }
        // The first panel test showed a live progress bar and no title,
        // which three different faults produce identically: the sender
        // never sent metadata, the library parsed it but the event never
        // reached here, or it arrived with empty strings. raop.c already
        // logs its own "received metadata" line on the parse, so this line
        // beside it tells the three apart in one read of the log instead of
        // a guess per attempt.
        ESP_LOGI(kTag,
                 "metadata event: meta=%s title='%s' artist='%s' album='%s'",
                 meta != nullptr ? "yes" : "NULL", g_now_playing.title.c_str(),
                 g_now_playing.subtitle.c_str(), g_now_playing.detail.c_str());
        publish_locked();
      }
      break;
    }
    case RAOP_EVENT_PROGRESS: {
      const auto *progress = static_cast<const raop_progress_t *>(event_data);
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (progress != nullptr) {
          // Re-anchors the derivation at what the sender actually said -
          // see elapsed_on_report()'s own comment (now_playing_
          // controller.hpp). g_now_playing.elapsed_ms/total_ms are not
          // touched directly here; publish_locked() derives them fresh from
          // g_elapsed every time, including this one.
          g_elapsed = app_core::elapsed_on_report(
              g_elapsed, progress->current_ms, progress->total_ms, now_ms());
        }
        publish_locked();
      }
      break;
    }
    case RAOP_EVENT_PLAYING:
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_now_playing.state = app_core::MediaState::Playing;
        // Re-anchors at *now*, continuing from wherever elapsed_on_freeze()
        // last parked reported_ms (0 for a session that was never paused) -
        // see that function's own comment for why this matters for a resume
        // after a real pause.
        g_elapsed = app_core::elapsed_on_resume(g_elapsed, now_ms());
        publish_locked();
      }
      break;
    case RAOP_EVENT_PAUSED:
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_now_playing.state = app_core::MediaState::Paused;
        g_elapsed = app_core::elapsed_on_freeze(g_elapsed, now_ms());
        publish_locked();
      }
      break;
    case RAOP_EVENT_BUFFERING:
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_now_playing.state = app_core::MediaState::Buffering;
        g_elapsed = app_core::elapsed_on_freeze(g_elapsed, now_ms());
        publish_locked();
      }
      break;
    case RAOP_EVENT_STALLED:
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_now_playing.state = app_core::MediaState::Stalled;
        g_elapsed = app_core::elapsed_on_freeze(g_elapsed, now_ms());
        publish_locked();
      }
      break;
    case RAOP_EVENT_STOPPED:
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_now_playing.state = app_core::MediaState::Stopped;
        // A stopped track has no position worth resuming from, unlike a
        // pause - back to a fresh tracker entirely, not just a freeze, so a
        // later PLAYING for a new track does not inherit a stale reported_ms
        // from whatever the old track's position happened to be.
        g_elapsed = app_core::ElapsedTracker{};
        publish_locked();
      }
      break;
    case RAOP_EVENT_VOLUME:
      // HARDWARE-mode-only (esp_raop_receiver.h) - this module always
      // configures RAOP_VOLUME_SOFTWARE (see airplay_init() below), so this
      // never fires. publish() reads raop_get_volume() directly instead;
      // see its own comment for why.
      break;
    case RAOP_EVENT_ARTWORK: {
      const raop_artwork_t* art = static_cast<const raop_artwork_t*>(event_data);
      // Decoded on this task, and timed, because that decision needs a
      // measurement rather than a guess. A cover is 176 KB of JPEG (measured
      // from an iPhone) and the decode reads it out of PSRAM, which is the same
      // resource whose cache traffic makes a display flush starve the audio
      // path. If this turns out to cost tens of milliseconds it can stay here;
      // if it costs hundreds it has to move to a worker task, which also means
      // copying the JPEG because raop.c frees the body when this returns.
      //
      // Doing it inline first is deliberate: building the worker before knowing
      // the number would be machinery justified by an assumption.
      const int64_t started_us = esp_timer_get_time();
      app_core::MediaArtwork decoded;
      bool ok = false;
      if (art != nullptr && art->data != nullptr && art->len > 0) {
        ok = decode_artwork(art->data, art->len, decoded);
      } else {
        // image/none: the sender is saying this track has no art. Clearing is
        // the point - without it the panel keeps the previous track's cover.
        clear_artwork();
      }
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_now_playing.artwork = ok ? decoded : app_core::MediaArtwork{};
        publish_locked();
      }
      ESP_LOGI(kTag, "artwork event: %s in %lld ms",
               ok ? "decoded" : (art && art->len ? "decode failed" : "cleared"),
               (esp_timer_get_time() - started_us) / 1000);
      break;
    }
    default:
      break;
  }
}

// esp_raop_receiver.h anchors ESP_ERR_RAOP_BASE at 0x7000; esp_http_client.h
// anchors ESP_ERR_HTTP_BASE at the same 0x7000 (confirmed by reading both
// headers side by side - this is not a guess). esp_err_to_name() walks a
// table of ranges registered by each component and returns the first name
// that matches a given number, so ESP_ERR_RAOP_NETWORK_FAILED (0x7003) and
// ESP_ERR_HTTP_WRITE_DATA (0x7000 + 3) are the same integer and
// esp_err_to_name() reports whichever one it finds - which is why a
// raop_init() failure has been logged as "ESP_ERR_HTTP_WRITE_DATA", a name
// from a component this module never calls. This does not affect any
// comparison against a specific named constant (== ESP_ERR_NOT_SUPPORTED
// still means exactly what it says) - only the printable name is wrong.
const char *raop_err_to_name(esp_err_t err) {
  switch (err) {
    case ESP_ERR_RAOP_NO_MEMORY: return "ESP_ERR_RAOP_NO_MEMORY";
    case ESP_ERR_RAOP_INVALID_CONFIG: return "ESP_ERR_RAOP_INVALID_CONFIG";
    case ESP_ERR_RAOP_NETWORK_FAILED: return "ESP_ERR_RAOP_NETWORK_FAILED";
    case ESP_ERR_RAOP_CODEC_FAILED: return "ESP_ERR_RAOP_CODEC_FAILED";
    case ESP_ERR_RAOP_MDNS_FAILED: return "ESP_ERR_RAOP_MDNS_FAILED";
    case ESP_ERR_RAOP_ALREADY_INIT: return "ESP_ERR_RAOP_ALREADY_INIT";
    case ESP_ERR_RAOP_NOT_INIT: return "ESP_ERR_RAOP_NOT_INIT";
    default: return esp_err_to_name(err);  // none of raop_init()'s other
                                            // possible codes collide
  }
}

}  // namespace

const char *airplay_err_to_name(esp_err_t err) { return raop_err_to_name(err); }

void airplay_register_tray() {
  // Registered unconditionally, before anything that could fail - same
  // reasoning as modules/audio/audio.cpp's own tray registration: the tray
  // reserves this module's slot the moment it is registered, not once
  // raop_init() actually succeeds, so the tray's layout does not shift
  // depending on it. See this function's declaration (airplay.hpp) for why
  // it is called separately from, and before, airplay_init().
  if (!g_tray_indicator.valid()) {
    g_tray_indicator = app_core::register_tray_indicator(
        {kAirPlayBoldBitmap, app_core::kTrayIconSize,
         app_core::kTrayIconSize, sizeof(kAirPlayBoldBitmap)});
    if (!g_tray_indicator.valid()) {
      ESP_LOGW(kTag,
               "tray indicator registration failed: invalid bitmap or registry full");
    }
  }
}

esp_err_t airplay_init() {
  if (g_handle != nullptr) {
    return ESP_ERR_INVALID_STATE;
  }

  // Claimed here, not from airplay_register_tray(): unlike the tray cell,
  // whose width is fixed at the next full page rebuild after registration
  // (see that function's own comment), the now-playing page's availability
  // is polled fresh every carousel cycle from session_open
  // (page_registry.cpp's now_playing_available()), so nothing breaks if
  // this registers later than the tray does. It has no network dependency
  // either, but it belongs with the session machinery it feeds - claimed
  // unconditionally, before anything below that can fail, same reasoning
  // as the tray's own registration.
  if (!g_media_source.valid()) {
    g_media_source = app_core::register_media_source();
    if (!g_media_source.valid()) {
      ESP_LOGW(kTag, "media source registration failed: already taken");
    }
  }

#ifndef NDEBUG
  // The RTSP exchange is the only place a failed session says anything about
  // itself, and upstream logs it at ESP_LOGD - which means at this project's
  // default level it is not merely hidden but compiled out. Raising it for
  // this one tag is the difference between "the sender connected and left"
  // and knowing which method it got to.
  //
  // Only this tag: raising CONFIG_LOG_DEFAULT_LEVEL instead was tried, and
  // spi_master's per-transaction debug lines alone starved the portal's
  // socket until port 80 stopped answering - on a board whose firmware
  // upload shares that port.
  //
  // No effect unless CONFIG_LOG_MAXIMUM_LEVEL is DEBUG or higher, because
  // that is what decides whether ESP_LOGD exists in the binary at all.
  // Deliberately not asserted here: the useful build is the verbose one, and
  // a board that cannot say why a session failed is still better than one
  // that refuses to boot over a logging preference.
  esp_log_level_set("raop", ESP_LOG_DEBUG);
#endif

  raop_config_t config = {};
  config.audio_output_cb = feed_audio;
  config.event_cb = handle_event;
  config.mdns_mode = RAOP_MDNS_MANAGED;
  config.volume_mode = RAOP_VOLUME_SOFTWARE;

  esp_err_t err = raop_init(&config, &g_handle);
  if (err != ESP_OK) {
    // raop_ctx_s (esp-raop-receiver/src/raop.c) is one heap_caps_malloc(...,
    // MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) block - it embeds the RTSP and
    // "search remote" task stacks as member arrays, so it needs one
    // contiguous ~27KB internal-DRAM block to succeed, not just that much
    // free in total. A failure here is indistinguishable from mDNS/network
    // setup failing - raop_core.c's raop_init() returns the same
    // ESP_ERR_RAOP_NETWORK_FAILED whether IP resolution, raop_create()'s
    // socket bind, or this allocation is what actually failed - so these
    // figures are logged as context for that possibility, not asserted as
    // the cause. Same fields as app_main.cpp's boot-time
    // "startup diagnostics" log, largest_free_block (not just free) because
    // this allocation needs one contiguous block.
    ESP_LOGE(kTag,
             "raop_init failed: %s (internal RAM free=%u "
             "largest_free_block=%u)",
             raop_err_to_name(err),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
             static_cast<unsigned>(
                 heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
    g_handle = nullptr;
    return err;
  }

  // Only once a receiver actually exists: a hook whose whole job is to free
  // the receiver's memory has nothing to do when raop_init() is what failed,
  // and registering it anyway would spend one of four fixed slots on a no-op.
  // Logged on failure for the same reason audio's is - a module whose quiesce
  // never runs is precisely the state components/ota exists to prevent, and
  // here it would mean a firmware write competing with 13.5 KB of internal
  // RAM it cannot see.
  if (!ota::register_quiesce_hook(&quiesce_for_ota)) {
    ESP_LOGW(kTag, "OTA quiesce hook registration failed: registry full");
  }
  return err;
}

esp_err_t airplay_deinit() {
  if (g_handle == nullptr) {
    return ESP_ERR_INVALID_STATE;
  }
  esp_err_t err = raop_deinit(g_handle);
  g_handle = nullptr;
  return err;
}

namespace {

// Registered with components/ota and called on the writer's task immediately
// before esp_ota_begin(). See ota_quiesce.hpp for the contract.
//
// Unlike audio's hook, which exists to stop a noise, this one exists to give
// back memory. raop_create() takes 13,468 bytes of *contiguous internal* RAM
// for its context, and on this board that is most of what is left: with
// automatic light sleep compiled in, the receiver starts with about 14 KB free
// and a 7.7 KB largest block behind it. A firmware write needs internal RAM of
// its own, and the write is the recovery path for broken firmware - it is the
// one thing that must not fail for want of a few kilobytes. So AirPlay gets
// out of the way first: raop_deinit() frees the context, the RTSP task and the
// mDNS responder.
//
// It does not come back afterwards. That is deliberate and costs nothing real:
// a successful write reboots, and a failed one is already a situation where
// somebody is looking at the log rather than at a speaker.
//
// release_session() first, so a write that arrives mid-song leaves the panel,
// the amplifier and Wi-Fi power save where a normal disconnect would - not
// showing a track that stopped playing, with the radio still pinned awake.
// audio's own hook has already closed the stream by then (it registers first,
// during audio_init), which is the order the amplifier needs: GPIO46 drops
// before anything stops feeding the codec.
//
// The hazard worth naming: raop_deinit() stops the RTSP task, and that task is
// what calls handle_event() -> release_session(), which briefly takes
// g_state_mutex. Killed at exactly the wrong instant it would leave that mutex
// held and any later publish() blocked. Bounded in practice by a reboot
// following within seconds; making it airtight means task-shutdown handshaking
// inside vendored upstream code, which is a bigger change than this hazard is
// worth.
void quiesce_for_ota() {
  if (g_handle == nullptr) {
    return;  // never started, or a retried push calling every hook again
  }
  release_session();
  const esp_err_t err = airplay_deinit();
  ESP_LOGW(kTag,
           "quiesced for OTA: receiver torn down (%s); internal RAM free=%u "
           "largest_free_block=%u",
           airplay_err_to_name(err),
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
           static_cast<unsigned>(
               heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
}

}  // namespace

}  // namespace airplay

#endif  // CONFIG_AIRPLAY_ENABLE
