#include "settings_menu.hpp"

namespace ui {
namespace {

VolumePreset g_volume_preset = VolumePreset::Medium;
void (*g_volume_preset_store)(VolumePreset) = nullptr;
bool g_airplay_enabled = false;
void (*g_airplay_store)(bool) = nullptr;

// Runtime, Battery, and Firmware are display-only: activate() returns None
// for all three (see below), so pressing select on one does nothing. That
// used to mean the row still ate a press for nothing; skipping them here
// means the cursor can never land on one in the first place. Keyed off
// activate()'s own behaviour by listing the same three rows, not off
// position in the enum, so a future reorder cannot silently make one
// focusable again without also making it do something when selected.
constexpr bool is_focusable(SettingsItem item) {
  switch (item) {
    case SettingsItem::Runtime:
    case SettingsItem::Battery:
    case SettingsItem::Firmware:
      return false;
    default:
      return true;
  }
}

}  // namespace

VolumePreset volume_preset() { return g_volume_preset; }

void set_volume_preset(VolumePreset value) {
  if (value >= VolumePreset::Count || value == g_volume_preset) return;
  g_volume_preset = value;
  if (g_volume_preset_store != nullptr) g_volume_preset_store(value);
}

void set_volume_preset_store_handler(void (*handler)(VolumePreset value)) {
  g_volume_preset_store = handler;
}

bool airplay_enabled() { return g_airplay_enabled; }

void set_airplay_enabled(bool enabled) {
  if (enabled == g_airplay_enabled) return;
  g_airplay_enabled = enabled;
  if (g_airplay_store != nullptr) g_airplay_store(enabled);
}

void set_airplay_store_handler(void (*handler)(bool enabled)) {
  g_airplay_store = handler;
}

const char* airplay_name(bool enabled) {
  return enabled ? text(Text::ValueOn) : text(Text::VolumeOff);
}

const char* volume_preset_name(VolumePreset value) {
  switch (value) {
    case VolumePreset::Off:
      return text(Text::VolumeOff);
    case VolumePreset::Low:
      return text(Text::VolumeLow);
    case VolumePreset::Medium:
      return text(Text::VolumeMedium);
    case VolumePreset::High:
      return text(Text::VolumeHigh);
    case VolumePreset::Count:
      break;
  }
  return "";
}

void SettingsMenu::focus_next() {
  // Bounded by count(): every non-focusable item skipped is one fewer than
  // count() possible stops, so this always finds the next focusable row
  // (there is always at least one - Language) without ever spinning past
  // a full lap.
  std::size_t next = focused_index();
  for (std::size_t step = 0; step < count(); ++step) {
    next = (next + 1) % count();
    if (is_focusable(static_cast<SettingsItem>(next))) break;
  }
  focused_ = static_cast<SettingsItem>(next);
}

SettingsAction SettingsMenu::activate(const board::QueuedButtonEvent& press) {
  if (press.event != board::ButtonEvent::Next) return SettingsAction::None;
  switch (focused_) {
    case SettingsItem::Language: {
      const auto next = static_cast<Language>(
          (static_cast<std::size_t>(ui::language()) + 1) %
          static_cast<std::size_t>(Language::Count));
      set_language(next);
      return SettingsAction::LanguageChanged;
    }
    case SettingsItem::Volume: {
      const auto next = static_cast<VolumePreset>(
          (static_cast<std::size_t>(ui::volume_preset()) + 1) %
          static_cast<std::size_t>(VolumePreset::Count));
      set_volume_preset(next);
      return SettingsAction::VolumeChanged;
    }
    case SettingsItem::Airplay:
      set_airplay_enabled(!airplay_enabled());
      return SettingsAction::AirplayChanged;
    case SettingsItem::WifiSetup:
      return SettingsAction::EnterWifiSetup;
    case SettingsItem::CheckUpdates: {
      // One row, two jobs: it asks until there is an answer, then it offers.
      // A separate install row would sit there inert most of the time and
      // still need the check to have run first.
      //
      // Both guards below return None for a press that raced a repaint.
      // That is deliberate - the press must not act on a frame it never
      // saw - but a silent None reads as a dead button, so the swallow
      // is recorded for the caller to surface as "press again" (see
      // update_press_swallowed()).
      if (!frame_presented() || press.sampled_us <= presented_us_) {
        update_press_swallowed_ = true;
        return SettingsAction::None;
      }
      if (update_offer_generation_ == 0) {
        update_press_swallowed_ = false;
        return SettingsAction::StartUpdateCheck;
      }
      // Match the offer painted before this gesture started. A repaint or
      // change of focus cannot give an in-flight press a different meaning.
      if (press.pressed_us <= presented_us_ ||
          press.pressed_us > press.sampled_us || focused_ != presented_focus_) {
        update_press_swallowed_ = true;
        return SettingsAction::None;
      }
      update_press_swallowed_ = false;
      return SettingsAction::StartUpdateInstall;
    }
    case SettingsItem::Runtime:
    case SettingsItem::Battery:
    case SettingsItem::Firmware:
      // Display only, and unreachable via focus_next() (see is_focusable()
      // above) - this branch is defensive/exhaustiveness only, not a path
      // the UI can actually take. Kept returning None rather than removed:
      // if a setter for focused_ is ever added, this stays correct.
      return SettingsAction::None;
    case SettingsItem::Count:
      break;
  }
  return SettingsAction::None;
}

Text settings_item_label(SettingsItem item) {
  switch (item) {
    case SettingsItem::Language:
      return Text::SettingsLanguage;
    case SettingsItem::Volume:
      return Text::SettingsVolume;
    case SettingsItem::Airplay:
      return Text::SettingsAirplay;
    case SettingsItem::WifiSetup:
      return Text::SettingsWifiSetup;
    case SettingsItem::CheckUpdates:
      return Text::SettingsCheckUpdates;
    case SettingsItem::Runtime:
      return Text::SettingsRuntime;
    case SettingsItem::Battery:
      return Text::SettingsBattery;
    case SettingsItem::Firmware:
      return Text::SettingsFirmware;
    case SettingsItem::Count:
      break;
  }
  return Text::SettingsTitle;
}

InputHints input_hints(InputContext context) {
  switch (context) {
    case InputContext::Carousel:
      return {Text::HintPrevPage, Text::HintNextPage, true};
    case InputContext::Menu:
      return {Text::HintNextItem, Text::HintSelect, true};
    case InputContext::Locked:
      // Naming buttons that are deliberately ignored would be worse than
      // silence: it invites the one interaction that must not happen while
      // flash is being written.
      return {Text::HintNextItem, Text::HintSelect, false};
  }
  return {Text::HintNextItem, Text::HintSelect, false};
}

}  // namespace ui
