// Regression coverage for bind_i1_canvas()'s background-opacity/-colour
// parameters (components/ui/ui_theme.cpp). This is a separate binary from
// host_tests: it is the one place in the host suite that links real LVGL
// (see UI_THEME_LVGL_TESTS in CMakeLists.txt for why the rest of the suite
// deliberately does not), because the bug this file exists to catch - the
// parameter being silently ignored - can only be observed by reading a real
// lv_obj_t's own style back, not by inspecting bind_i1_canvas()'s inputs.
#include "ui_data.hpp"
#include "ui_fonts.hpp"
#include "ui_theme.hpp"
#include "test_support.hpp"

#include <lvgl.h>
#include <src/misc/lv_text_private.h>

#include <cstdint>
#include <cstdio>
#include <iostream>

namespace {

// One shared display for every test in this binary - lv_obj_class_create_obj
// refuses to create a screen without one (see lv_obj_class.c), and nothing
// here ever calls lv_timer_handler()/lv_refr_now(), so it never needs real
// draw buffers.
lv_display_t* test_display() {
  static lv_display_t* display = [] {
    lv_init();
    return lv_display_create(64, 64);
  }();
  return display;
}

lv_obj_t* fresh_parent() {
  // A fresh child object per test, not the screen itself: apply_surface()
  // touches the *object passed to bind_i1_canvas*, not its parent, but
  // keeping each test's canvas under its own throwaway parent means nothing
  // it does can leak into another test via the screen's own children list.
  lv_obj_t* parent = lv_obj_create(lv_display_get_screen_active(test_display()));
  return parent;
}

}  // namespace

// The bug: bind_i1_canvas() took `background`/`background_opa` and never
// applied either to the canvas object's own style, leaving apply_surface()'s
// unconditional opaque white. Proven here the way the bug actually manifests
// - by reading the canvas's own LV_PART_MAIN style back - rather than by
// inspecting what bind_i1_canvas() was merely passed.
HOST_TEST(bind_i1_canvas_honours_transparent_background) {
  lv_obj_t* parent = fresh_parent();
  uint8_t storage[ui::i1_canvas_pixel_offset() + 8 * 4];
  lv_obj_t* canvas = ui::bind_i1_canvas(parent, 0, 0, 4, 4, storage,
                                        lv_color_white(), LV_OPA_TRANSP,
                                        lv_color_black());
  EXPECT_TRUE(canvas != nullptr);
  EXPECT_EQ(lv_obj_get_style_bg_opa(canvas, LV_PART_MAIN),
            static_cast<lv_opa_t>(LV_OPA_TRANSP));
}

HOST_TEST(bind_i1_canvas_honours_opaque_background) {
  lv_obj_t* parent = fresh_parent();
  uint8_t storage[ui::i1_canvas_pixel_offset() + 8 * 4];
  lv_obj_t* canvas = ui::bind_i1_canvas(parent, 0, 0, 4, 4, storage,
                                        lv_color_white(), LV_OPA_COVER,
                                        lv_color_black());
  EXPECT_TRUE(canvas != nullptr);
  EXPECT_EQ(lv_obj_get_style_bg_opa(canvas, LV_PART_MAIN),
            static_cast<lv_opa_t>(LV_OPA_COVER));
}

// Not just "opa forwarded" - the colour argument too, and with a value that
// could not be confused with apply_surface()'s own white default.
HOST_TEST(bind_i1_canvas_honours_background_colour) {
  lv_obj_t* parent = fresh_parent();
  uint8_t storage[ui::i1_canvas_pixel_offset() + 8 * 4];
  const lv_color_t red = lv_color_make(0xff, 0x00, 0x00);
  lv_obj_t* canvas =
      ui::bind_i1_canvas(parent, 0, 0, 4, 4, storage, red, LV_OPA_COVER,
                          lv_color_black());
  EXPECT_TRUE(canvas != nullptr);
  const lv_color_t applied = lv_obj_get_style_bg_color(canvas, LV_PART_MAIN);
  EXPECT_TRUE(applied.red == red.red && applied.green == red.green &&
              applied.blue == red.blue);
}

// battery_icon()'s charging overlay: must stay opaque white. This is the
// regression the gaps doc warned about - honouring the parameter must not
// mean defaulting the canvas to transparent.
HOST_TEST(battery_icon_charging_overlay_stays_opaque_white) {
  lv_obj_t* parent = fresh_parent();
  ui::BatteryIconParts parts =
      ui::battery_icon(parent, {0, 0, 24, 12}, 50, true, true);
  EXPECT_TRUE(parts.charging_bolt != nullptr);
  EXPECT_EQ(lv_obj_get_style_bg_opa(parts.charging_bolt, LV_PART_MAIN),
            static_cast<lv_opa_t>(LV_OPA_COVER));
  const lv_color_t bg =
      lv_obj_get_style_bg_color(parts.charging_bolt, LV_PART_MAIN);
  const lv_color_t white = lv_color_white();
  EXPECT_TRUE(bg.red == white.red && bg.green == white.green &&
              bg.blue == white.blue);
}

// tray_indicator_icon(): must stay transparent, so the tray's own background
// shows through rather than a redundant white square behind every module's
// icon.
HOST_TEST(tray_indicator_icon_stays_transparent) {
  lv_obj_t* parent = fresh_parent();
  static const uint8_t bits[2] = {0xff, 0xff};
  app_core::TrayIndicatorBitmap bitmap{bits, 8, 2, sizeof(bits)};
  ui::TrayIndicatorIcon icon =
      ui::tray_indicator_icon(parent, {0, 0, 8, 2}, 0, bitmap);
  EXPECT_TRUE(icon.canvas != nullptr);
  EXPECT_EQ(lv_obj_get_style_bg_opa(icon.canvas, LV_PART_MAIN),
            static_cast<lv_opa_t>(LV_OPA_TRANSP));
}

HOST_TEST(wifi_icon_switches_between_connected_and_disconnected_canvases_in_place) {
  lv_obj_t* parent = fresh_parent();
  ui::WifiIconParts parts = ui::wifi_icon(
      parent,
      {0, 0, app_core::kTrayIconSize, app_core::kTrayIconSize}, true);

  EXPECT_TRUE(parts.connected != nullptr);
  EXPECT_TRUE(parts.disconnected != nullptr);
  lv_obj_t* const connected_canvas = parts.connected;
  lv_obj_t* const disconnected_canvas = parts.disconnected;

  EXPECT_EQ(lv_obj_get_style_opa(parts.connected, LV_PART_MAIN),
            static_cast<lv_opa_t>(LV_OPA_COVER));
  EXPECT_EQ(lv_obj_get_style_opa(parts.disconnected, LV_PART_MAIN),
            static_cast<lv_opa_t>(LV_OPA_TRANSP));

  ui::set_wifi_icon_state(parts, false);

  EXPECT_TRUE(parts.connected == connected_canvas);
  EXPECT_TRUE(parts.disconnected == disconnected_canvas);
  EXPECT_EQ(lv_obj_get_style_opa(parts.connected, LV_PART_MAIN),
            static_cast<lv_opa_t>(LV_OPA_TRANSP));
  EXPECT_EQ(lv_obj_get_style_opa(parts.disconnected, LV_PART_MAIN),
            static_cast<lv_opa_t>(LV_OPA_COVER));
}

HOST_TEST(wifi_icon_uses_aligned_canvas_storage) {
  lv_obj_t* parent = fresh_parent();
  const ui::WifiIconParts parts = ui::wifi_icon(
      parent,
      {0, 0, app_core::kTrayIconSize, app_core::kTrayIconSize}, true);

  EXPECT_TRUE(parts.connected != nullptr);
  EXPECT_TRUE(parts.disconnected != nullptr);
  EXPECT_TRUE(reinterpret_cast<uintptr_t>(
                  lv_canvas_get_draw_buf(parts.connected)->data) %
                  LV_DRAW_BUF_ALIGN ==
              0);
  EXPECT_TRUE(reinterpret_cast<uintptr_t>(
                  lv_canvas_get_draw_buf(parts.disconnected)->data) %
                  LV_DRAW_BUF_ALIGN ==
              0);
}

// The hints stay inside the band they are given: whatever hangs out of it is
// cut off by the page, because the band is the last thing above the edge.
HOST_TEST(button_hints_stay_inside_their_band) {
  lv_obj_t* parent = fresh_parent();
  lv_obj_set_style_pad_all(parent, 0, 0);
  lv_obj_set_style_border_width(parent, 0, 0);
  lv_obj_set_size(parent, 388, 288);
  const ui::Rect band{0, 288 - ui::kSetupLineHeight, 388,
                      ui::kSetupLineHeight};
  ui::button_hints(parent, band, ui::input_hints(ui::InputContext::Menu));
  lv_obj_update_layout(parent);
  EXPECT_EQ(lv_obj_get_child_count(parent), 2u);
  for (uint32_t i = 0; i < lv_obj_get_child_count(parent); ++i) {
    const lv_obj_t* hint = lv_obj_get_child(parent, i);
    EXPECT_TRUE(lv_obj_get_y(hint) >= band.y);
    EXPECT_TRUE(lv_obj_get_y(hint) + lv_obj_get_height(hint) <= band.bottom());
  }
}

// The hints are translated, and only font_small() has the Chinese glyphs.
HOST_TEST(button_hints_have_a_glyph_for_every_character_in_chinese) {
  ui::fonts_init();
  const ui::Language before = ui::language();
  ui::set_language(ui::Language::TraditionalChinese);
  const ui::InputHints hints = ui::input_hints(ui::InputContext::Menu);
  lv_obj_t* parent = fresh_parent();
  ui::button_hints(parent, {0, 0, 388, ui::kSetupLineHeight}, hints);
  EXPECT_EQ(lv_obj_get_child_count(parent), 2u);
  for (uint32_t i = 0; i < lv_obj_get_child_count(parent); ++i) {
    // The font of the label, the characters of the string table: a label that
    // has not been laid out yet may hold an ellipsis instead of its text.
    const lv_font_t* font =
        lv_obj_get_style_text_font(lv_obj_get_child(parent, i), LV_PART_MAIN);
    for (const ui::Text id : {hints.key, hints.boot}) {
      const char* text = ui::text(id);
      for (uint32_t at = 0; text[at] != 0;) {
        const uint32_t letter = lv_text_encoded_next(text, &at);
        lv_font_glyph_dsc_t glyph;
        EXPECT_TRUE(lv_font_get_glyph_dsc(font, &glyph, letter, 0));
      }
    }
  }
  ui::set_language(before);
}
