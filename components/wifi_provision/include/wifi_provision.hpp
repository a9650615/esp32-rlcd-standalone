#pragma once

#include "app_snapshot.hpp"
#include "connectivity.hpp"

#include <esp_err.h>

namespace wifi_provision {

// Owns NVS credentials, esp_wifi, the setup AP, the DNS responder and the
// HTTP portal. Takes a copy of the current snapshot and republishes it
// through ui::publish_snapshot() whenever provisioning state changes. Call
// after LVGL and UI startup have completed.
esp_err_t start(const app_core::AppSnapshot& snapshot);

// Registered as ui::set_setup_gesture_handler; safe to call from the LVGL
// thread.
void toggle_setup();

// Callable from any task (e.g. the periodic battery-sampling loop in
// app_main). Merges battery into the shared snapshot this component already
// owns and republishes via ui::publish_snapshot() without touching
// provisioning state, keeping a single snapshot publisher.
// True while the station holds an IP. The radio is off between scheduled
// windows, so this is false most of the time by design: work that needs the
// network registers a source or a hold with connectivity instead of polling it.
bool station_has_ip();

// The radio, as connectivity::start() needs it. Implemented here because this
// component is the only one that touches esp_wifi; connectivity decides *when*.
const connectivity::LinkDriver& link_driver();

void set_battery(const app_core::BatteryData& battery);

#ifndef NDEBUG
// Forces every subsequent set_battery() to report charging=true, so the
// tray's charging bolt and the settings row's "Charging" text can be
// screenshotted (GET /shot) without an actual cable - see portal.cpp's GET
// /force-charging, same reasoning as request_dither_card (ui_app.hpp): this
// only forces a display state the operator can already reach by plugging
// in, not a fabricated reading, which is why it is legitimate where
// inventing sensor data would not be.
//
// One-way, like the dither card: there is no route back short of a reboot,
// which is enough for a one-off screenshot and not worth a second route.
// Debug builds only - does not exist in the symbol table of a release
// build, the same as every other route in this file's #ifndef NDEBUG block.
void debug_force_charging();
#endif

// Same pattern as set_battery: callable from any task, merges the one field
// into the shared snapshot and republishes. Keeps this component the single
// AppSnapshot owner/publisher rather than letting each provider task manage
// its own copy.
void set_indoor(const app_core::IndoorData& indoor);
// Merges into AppSnapshot::battery_runtime, deliberately its own top-level
// field rather than a member of BatteryData above: this runs on a
// different task, on a different (~5 min) cadence, than set_battery()'s
// ~30 s samples, and a shared struct let one task's whole-struct assignment
// silently erase the other's field - see battery_runtime's own comment in
// app_snapshot.hpp for the failure that came from getting this wrong once.
void set_runtime_estimate(const app_core::RuntimeEstimate& estimate);
void set_weather(const app_core::WeatherData& weather);
void set_taiwan_market(const app_core::MarketData& market);
void set_us_market(const app_core::MarketData& market);
void set_clock(const app_core::ClockData& clock);
void set_ota(const app_core::OtaData& ota);

// There is no set_tray_activity() here (an earlier version had one). The
// tray's indicators now go through app_core::register_tray_indicator()/
// set_tray_indicator_active() directly - see tray_registry.hpp - which
// needed no handler indirection at all, unlike set_battery/set_ota/etc
// above: that registry lives in app_core, which nothing depends on
// circularly, whereas this component depending on wifi_provision back
// would have.

// Registers what GET /shot returns: the panel's current framebuffer, 1 bit per
// pixel, 400x300. board::framebuffer_snapshot has exactly this shape, so main
// registers it directly rather than wrapping it.
//
// An indirection rather than a call into board_rlcd, for the same reason
// set_ota is one in the other direction: this component owns the network, not
// the display, and a networking component that reaches into the panel driver
// inverts the layering the rest of the file is careful about.
//
// Debug builds only - the route is not registered at all in a release build,
// so a device in the field does not serve pictures of its screen to the LAN.
void set_screenshot_provider(bool (*provider)(uint8_t* out, size_t length));

}  // namespace wifi_provision
