// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shared WINOME Shell theme, light/dark mode overlay CSS, and Windows accent
// color adaptation/snapping engine extracted from shell-panel (Item #65).
// Consumed across top panel, Quick Settings, OSD, Run Dialog, Overview thumbs,
// window theming, and Settings without coupling callers to shell-panel.h.

#pragma once

#include <gtk/gtk.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

// Load base GNOME Shell GTK4 CSS, bundled symbolic icons, dynamic light/accent
// overlay CSS, and optional developer user-debug.css onto the default display.
void winome_shell_load_theme_css (void);

// Optional hooks registered by shell-panel.cpp to refresh panel-owned metrics
// and open popover arrows whenever theme state syncs or reloads.
void winome_shell_theme_set_sync_hook (void (*cb) (void));
void winome_shell_theme_set_reload_hook (void (*cb) (void));

// Reload GNOME theme stylesheet, optional developer user-debug.css, and StEngine.
bool winome_shell_reload_theme (void);

// Sync dynamic Windows accent color and light/dark shell overlay CSS with
// current WinomeConfig and Windows Personalize/DWM registry state.
// Returns true if the effective dynamic CSS or accent override changed.
bool winome_shell_sync_dynamic_theme (void);

// Query the active Windows system accent color (0x00RRGGBB). Returns true on
// success (reads HKCU\Software\Microsoft\Windows\DWM\AccentColor with
// DwmGetColorizationColor fallback).
bool winome_shell_query_windows_accent_rgb (uint32_t *out_rgb);

// Populate @out with the active accent RGBA when config.follow_windows_accent
// is enabled; returns false when default GNOME blue should be used.
bool winome_shell_active_accent_rgba (GdkRGBA *out);

// Returns true when the active WINOME shell theme is Light (either explicit
// shell_theme_mode == "light" or "auto" with Windows light shell preference).
bool winome_shell_is_light_theme (void);

// Pure helper (unit-tested): adapt a raw Windows DWM accent color (0x00RRGGBB)
// so it stays vivid and legible against dark (#2d2d30) or light (#fafafa) shell
// surfaces while preserving its hue (mirrors Windows 11 AccentLight2 behavior
// when AutoColorization picks very dark wallpaper colors like #282055).
inline uint32_t
winome_shell_adapt_accent_for_theme (uint32_t rgb, bool light_mode)
{
  const double r = static_cast<double> ((rgb >> 16) & 0xFFu) / 255.0;
  const double g = static_cast<double> ((rgb >> 8) & 0xFFu) / 255.0;
  const double b = static_cast<double> (rgb & 0xFFu) / 255.0;

  const double maxc = std::max ({r, g, b});
  const double minc = std::min ({r, g, b});
  const double d = maxc - minc;
  double l = 0.5 * (maxc + minc);
  double s = 0.0;
  double h = 0.0;
  if (d > 1e-6) {
    s = d / (1.0 - std::fabs (2.0 * l - 1.0));
    if (maxc == r)
      h = std::fmod ((g - b) / d + 6.0, 6.0);
    else if (maxc == g)
      h = (b - r) / d + 2.0;
    else
      h = (r - g) / d + 4.0;
  }

  if (!light_mode) {
    // Dark shell surface (#2d2d30): lift dark accents so toggles and sliders
    // stand out cleanly, while keeping mid-tone accents faithful.
    if (l < 0.46)
      l = 0.48;
    else if (l > 0.72)
      l = 0.72;
  } else {
    // Light shell surface (#fafafa): keep accents crisp against near-white.
    if (l > 0.54)
      l = 0.50;
    else if (l < 0.30)
      l = 0.34;
  }

  const double c = (1.0 - std::fabs (2.0 * l - 1.0)) * s;
  const double x = c * (1.0 - std::fabs (std::fmod (h, 2.0) - 1.0));
  const double m = l - 0.5 * c;
  double rr = 0.0, gg = 0.0, bb = 0.0;
  if (h < 1.0)      { rr = c; gg = x; bb = 0.0; }
  else if (h < 2.0) { rr = x; gg = c; bb = 0.0; }
  else if (h < 3.0) { rr = 0.0; gg = c; bb = x; }
  else if (h < 4.0) { rr = 0.0; gg = x; bb = c; }
  else if (h < 5.0) { rr = x; gg = 0.0; bb = c; }
  else              { rr = c; gg = 0.0; bb = x; }

  auto to_u8 = [] (double v) -> uint32_t {
    const int iv = static_cast<int> (std::lround (std::clamp (v, 0.0, 1.0) * 255.0));
    return static_cast<uint32_t> (std::clamp (iv, 0, 255));
  };
  return (to_u8 (rr + m) << 16) | (to_u8 (gg + m) << 8) | to_u8 (bb + m);
}

// Pure helper (unit-tested): snap any raw Windows DWM AccentColor (0x00RRGGBB)
// to the nearest of GNOME / libadwaita 1.6+'s 9 curated Adwaita accent colors
// in OKLab perceptual space (matching libadwaita's built-in Win32 accent
// mapping so WINOME Shell and Settings share the exact harmonious GNOME palette).
inline uint32_t
winome_shell_snap_accent_to_gnome_palette (uint32_t rgb)
{
  static constexpr uint32_t kGnomeAccents[9] = {
      0x3584E4u,  // Blue   (ADW_ACCENT_COLOR_BLUE)
      0x2190A4u,  // Teal   (ADW_ACCENT_COLOR_TEAL)
      0x3A944Au,  // Green  (ADW_ACCENT_COLOR_GREEN)
      0xC88800u,  // Yellow (ADW_ACCENT_COLOR_YELLOW)
      0xED5B00u,  // Orange (ADW_ACCENT_COLOR_ORANGE)
      0xE62D42u,  // Red    (ADW_ACCENT_COLOR_RED)
      0xD56199u,  // Pink   (ADW_ACCENT_COLOR_PINK)
      0x9141ACu,  // Purple (ADW_ACCENT_COLOR_PURPLE)
      0x6F8396u,  // Slate  (ADW_ACCENT_COLOR_SLATE)
  };
  auto srgb_to_lin = [] (double c) -> double {
    return (c <= 0.04045) ? (c / 12.92)
                          : std::pow ((c + 0.055) / 1.055, 2.4);
  };
  struct OkLab {
    double L, a, b;
  };
  auto to_oklab = [&] (uint32_t hex) -> OkLab {
    const double r = srgb_to_lin (static_cast<double> ((hex >> 16) & 0xFFu) / 255.0);
    const double g = srgb_to_lin (static_cast<double> ((hex >> 8) & 0xFFu) / 255.0);
    const double b = srgb_to_lin (static_cast<double> (hex & 0xFFu) / 255.0);
    const double l = std::cbrt (0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
    const double m = std::cbrt (0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
    const double s = std::cbrt (0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
    return OkLab{
        0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
        1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
        0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s,
    };
  };

  const OkLab src = to_oklab (rgb);
  const double src_chroma = std::hypot (src.a, src.b);
  if (src_chroma < 0.042)
    return kGnomeAccents[8];  // Slate for neutral/gray accents

  // Compare primarily by hue angle + normalized chroma in OKLab so even dark
  // or very bright Windows AutoColorization shades snap to the matching GNOME
  // hue family instead of drifting into Slate.
  const double src_na = src.a / src_chroma;
  const double src_nb = src.b / src_chroma;
  uint32_t best = kGnomeAccents[0];
  double best_dist = 1e30;
  for (int i = 0; i < 8; ++i) {
    const OkLab pal = to_oklab (kGnomeAccents[i]);
    const double pal_chroma = std::max (std::hypot (pal.a, pal.b), 1e-6);
    const double pal_na = pal.a / pal_chroma;
    const double pal_nb = pal.b / pal_chroma;
    const double dna = src_na - pal_na;
    const double dnb = src_nb - pal_nb;
    const double dL = src.L - pal.L;
    const double dist = (dna * dna + dnb * dnb) + 0.12 * dL * dL;
    if (dist < best_dist) {
      best_dist = dist;
      best = kGnomeAccents[i];
    }
  }
  return best;
}

// Pure helper (unit-tested): generate GTK4 accent override CSS for @rgb.
inline std::string
winome_shell_build_accent_override_css (uint32_t rgb)
{
  const int r = static_cast<int> ((rgb >> 16) & 0xFFu);
  const int g = static_cast<int> ((rgb >> 8) & 0xFFu);
  const int b = static_cast<int> (rgb & 0xFFu);
  auto shift = [] (int c, int delta) -> int {
    return std::clamp (c + delta, 0, 255);
  };
  auto mix_white = [] (int c, int pct_accent) -> int {
    return std::clamp ((c * pct_accent + 255 * (100 - pct_accent) + 50) / 100,
                       0, 255);
  };
  const int hr = shift (r, 18), hg = shift (g, 18), hb = shift (b, 18);
  const int ar = shift (r, -16), ag = shift (g, -16), ab = shift (b, -16);
  // Upstream gnome-shell-dark.css styles the right split-button chevron at
  // st-mix(-st-accent-color, #ffffff, 85%) so both halves share one hue with a
  // subtle visual separation.
  const int mr = mix_white (r, 85), mg = mix_white (g, 85), mb = mix_white (b, 85);
  const int mhr = shift (mr, 14), mhg = shift (mg, 14), mhb = shift (mb, 14);
  const int mar = shift (mr, 26), mag = shift (mg, 26), mab = shift (mb, 26);
  // Focus ring tint matching upstream st-mix(-st-accent-color, #ffffff, 60%).
  const int fr = mix_white (r, 60), fg_c = mix_white (g, 60), fb = mix_white (b, 60);
  // WCAG relative luminance to guarantee legible label contrast on accent pills.
  const double luma = (0.2126 * r + 0.7152 * g + 0.0722 * b) / 255.0;
  const char *fg = (luma > 0.62) ? "#1c1c1f" : "#ffffff";
  // Match upstream GNOME Shell `.quick-toggle-has-menu:checked .quick-toggle-separator`:
  //   background-color: st-mix(-st-accent-fg-color, -st-accent-color, 30%);
  // Must be an OPAQUE accent-mixed RGB (never translucent rgba(...)) because
  // .quick-toggle-has-menu has background-color: transparent over the dark
  // popover surface, so a translucent separator bleeds dark gray through as an
  // unthemed seam between the toggle and the chevron menu button.
  const int fg_r = (luma > 0.62) ? 28 : 255;
  const int fg_g = (luma > 0.62) ? 28 : 255;
  const int fg_b = (luma > 0.62) ? 31 : 255;
  const int sep_r = std::clamp ((fg_r * 30 + r * 70 + 50) / 100, 0, 255);
  const int sep_g = std::clamp ((fg_g * 30 + g * 70 + 50) / 100, 0, 255);
  const int sep_b = std::clamp ((fg_b * 30 + b * 70 + 50) / 100, 0, 255);
  char sep[32];
  std::snprintf (sep, sizeof (sep), "rgb(%d, %d, %d)", sep_r, sep_g, sep_b);

  char css[5120];
  std::snprintf (
      css, sizeof (css),
      "@define-color winome_accent_color rgb(%d, %d, %d);\n"
      "@define-color winome_focus_ring rgba(%d, %d, %d, 0.800);\n"
      "@define-color winome_focus_ring_strong rgba(%d, %d, %d, 0.850);\n"
      "@define-color winome_focus_ring_subtle rgba(%d, %d, %d, 0.350);\n"
      ".quick-toggle:checked,\n"
      ".icon-button:checked,\n"
      "switch.toggle-switch:checked,\n"
      ".quick-toggle-menu .header .icon.active,\n"
      ".calendar .calendar-today,\n"
      ".calendar .calendar-day.calendar-today,\n"
      ".calendar .calendar-day.calendar-today:selected,\n"
      ".calendar .calendar-day.calendar-today.selected {\n"
      "  background-color: rgb(%d, %d, %d);\n"
      "  color: %s;\n"
      "}\n"
      ".quick-toggle:checked:hover,\n"
      ".icon-button:checked:hover,\n"
      "switch.toggle-switch:checked:hover,\n"
      ".calendar .calendar-day.calendar-today:hover,\n"
      ".calendar .calendar-day.calendar-today:selected:hover {\n"
      "  background-color: rgb(%d, %d, %d);\n"
      "  color: %s;\n"
      "}\n"
      ".quick-toggle:checked:active,\n"
      ".icon-button:checked:active,\n"
      ".calendar .calendar-day.calendar-today:active {\n"
      "  background-color: rgb(%d, %d, %d);\n"
      "  color: %s;\n"
      "}\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:checked,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:checked:focus {\n"
      "  background-color: rgb(%d, %d, %d);\n"
      "  color: %s;\n"
      "}\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:checked:hover,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:checked:focus:hover {\n"
      "  background-color: rgb(%d, %d, %d);\n"
      "  color: %s;\n"
      "}\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:checked:active,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:checked:active:hover,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:checked:active:focus {\n"
      "  background-color: rgb(%d, %d, %d);\n"
      "  color: %s;\n"
      "}\n"
      ".quick-toggle-has-menu:checked .quick-toggle-separator {\n"
      "  background-color: %s;\n"
      "}\n"
      ".icon-button:focus-visible,\n"
      ".quick-toggle:focus-visible,\n"
      ".quick-toggle:checked:focus-visible,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:focus-visible,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:checked:focus-visible,\n"
      ".quick-slider .slider-bin:focus-visible,\n"
      ".calendar .calendar-day:focus-visible,\n"
      ".modal-dialog .modal-dialog-button-box .modal-dialog-button:focus-visible {\n"
      "  box-shadow: inset 0 0 0 2px rgba(%d, %d, %d, 0.80);\n"
      "}\n"
      ".winome-menu-row.active {\n"
      "  background-color: rgba(%d, %d, %d, 0.22);\n"
      "}\n"
      ".workspace-thumbnail-indicator {\n"
      "  border-color: rgb(%d, %d, %d);\n"
      "}\n"
      ".app-grid-drop-indicator {\n"
      "  background-color: rgb(%d, %d, %d);\n"
      "  box-shadow: 0 0 10px rgba(%d, %d, %d, 0.75);\n"
      "}\n"
      ".overview-tile.drop-target,\n"
      ".overview-tile.app-folder.drop-target,\n"
      ".app-folder-dialog .overview-tile.drop-target {\n"
      "  background-color: rgba(%d, %d, %d, 0.24);\n"
      "  box-shadow: inset 0 0 0 2px rgba(%d, %d, %d, 0.85);\n"
      "}\n",
      r, g, b,
      fr, fg_c, fb,
      r, g, b,
      r, g, b,
      r, g, b, fg,
      hr, hg, hb, fg,
      ar, ag, ab, fg,
      mr, mg, mb, fg,
      mhr, mhg, mhb, fg,
      mar, mag, mab, fg,
      sep,
      fr, fg_c, fb,
      r, g, b,
      r, g, b,
      r, g, b, r, g, b,
      r, g, b, r, g, b);
  return css;
}
