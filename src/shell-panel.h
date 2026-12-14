// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// GNOME-style top panel (port of gnome-shell's js/ui/panel.js).

#pragma once

#include <gtk/gtk.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace winome {

// Port of upstream gnome-shell js/ui/panel.js WorkspaceDot / WorkspaceIndicators
// continuous geometry and opacity math (unit-tested in winome-tests).
struct WorkspaceDotMetric {
  double slot_x = 0.0;
  double slot_w = 0.0;
  double draw_w = 0.0;
  double draw_h = 0.0;
  double opacity = 0.5;
  double expansion = 0.0;
};

inline double
workspace_dot_width_multiplier (int count)
{
  if (count <= 2)
    return 3.625;
  if (count <= 5)
    return 3.25;
  return 2.75;
}

inline std::vector<WorkspaceDotMetric>
compute_workspace_dot_metrics (int count, double active_pos, int dot_size,
                               int spacing, double *out_total_width = nullptr)
{
  std::vector<WorkspaceDotMetric> out;
  if (count < 1)
    count = 1;
  if (dot_size < 1)
    dot_size = 8;
  if (spacing < 0)
    spacing = 0;

  const double pos = std::clamp (active_pos, 0.0, static_cast<double> (count - 1));
  const double mult = workspace_dot_width_multiplier (count);
  constexpr double kInactiveScale = 0.75;
  constexpr double kInactiveOpacity = 0.50;

  out.reserve (static_cast<size_t> (count));
  double x = 0.0;
  for (int i = 0; i < count; ++i) {
    const double dist = std::fabs (static_cast<double> (i) - pos);
    const double exp = std::clamp (1.0 - dist, 0.0, 1.0);
    const double slot_w = static_cast<double> (dot_size) * (1.0 + (mult - 1.0) * exp);
    const double scale = kInactiveScale + (1.0 - kInactiveScale) * exp;
    const double opacity = kInactiveOpacity + (1.0 - kInactiveOpacity) * exp;

    WorkspaceDotMetric m;
    m.slot_x = x;
    m.slot_w = slot_w;
    m.draw_w = slot_w * scale;
    m.draw_h = static_cast<double> (dot_size) * scale;
    m.opacity = opacity;
    m.expansion = exp;
    out.push_back (m);

    x += slot_w;
    if (i + 1 < count)
      x += static_cast<double> (spacing);
  }
  if (out_total_width != nullptr)
    *out_total_width = x;
  return out;
}

// Compute exact interpolated top-bar backdrop color (#000000 <-> #222226) and
// #panelActivities pill highlight alpha matching upstream GNOME _panel.scss:
//   desktop rest=0.00, hover=0.17; overview rest=0.28, hover=0.32.
inline void
compute_panel_overview_colors (double overview_progress,
                               double hover_progress,
                               bool pressed,
                               double *out_bg_r,
                               double *out_bg_g,
                               double *out_bg_b,
                               double *out_activities_alpha)
{
  const double p = std::clamp (overview_progress, 0.0, 1.0);
  const double h = std::clamp (hover_progress, 0.0, 1.0);
  if (out_bg_r != nullptr)
    *out_bg_r = (34.0 / 255.0) * p;
  if (out_bg_g != nullptr)
    *out_bg_g = (34.0 / 255.0) * p;
  if (out_bg_b != nullptr)
    *out_bg_b = (38.0 / 255.0) * p;
  if (out_activities_alpha != nullptr) {
    const double rest_a = 0.28 * p;
    const double hover_a = 0.17 + (0.32 - 0.17) * p;
    double alpha = rest_a + (hover_a - rest_a) * h;
    if (pressed)
      alpha = std::max (alpha, 0.28);
    *out_activities_alpha = std::clamp (alpha, 0.0, 1.0);
  }
}

// Decide whether overview.cpp's anim_tick should push a new panel overview
// progress sample on this frame.
// - On non-blocking composition renderers (default GskCairoRenderer +
//   DirectComposition), push every frame where progress changes (> 1e-4)
//   so the top bar backdrop (#000000 <-> #222226) and #panelActivities
//   pill fade smoothly at 60fps in lockstep with the overview.
// - Only when a blocking Win32 GL swap renderer (GskGLRenderer /
//   GskNglRenderer) is explicitly active do we coarsen intermediate updates
//   to avoid serializing two wglSwapBuffers VSync waits per frame.
inline bool
should_push_panel_overview_progress (double next_progress,
                                     double current_progress,
                                     bool first_frame,
                                     double norm_t,
                                     bool blocking_gl_swap)
{
  const double delta = std::fabs (next_progress - current_progress);
  if (delta <= 1e-4)
    return norm_t >= 1.0 && next_progress != current_progress;
  if (!blocking_gl_swap)
    return true;
  const bool endpoint = (first_frame || norm_t <= 0.0 || norm_t >= 1.0);
  return endpoint || delta >= 0.45;
}

// Whether a panel popover still occupies the topmost shell band (above the
// panel and Activities overview): true while actively open OR while still
// visible during its BOXPOPOVER_ANIMATION_TIME fade-out.
inline bool
popover_occupies_top_band (bool open, bool fading_out, bool window_visible)
{
  return open || (fading_out && window_visible);
}

}  // namespace winome

// Create the full-width top panel window (Activities + clock + quick settings).
GtkWidget *winome_shell_panel_new (void);

// Create a lightweight top panel window for secondary monitors (Activities + clock).
GtkWidget *winome_shell_panel_new_secondary (void);

// Panel height in pixels, resolved from the GNOME theme (#panel { height:
// 2.2em }) using the St theme context font. Matches gnome-shell's 32px bar at
// scale 1.
int winome_shell_panel_height (void);

// HWND of the topmost open or fading-out visible popover (quick settings /
// calendar / tray), or NULL when none occupies the topmost band. Used to
// enforce the layering contract popover > panel > overview from
// overview_restack().
void *winome_shell_panel_top_popover_hwnd (void);

// Per-monitor variant: returns the topmost open or fading-out visible popover
// anchored on @hmonitor (or any matching popover when @hmonitor == nullptr).
void *winome_shell_panel_top_popover_hwnd_for_monitor (void *hmonitor);

// TRUE for a short window after a popover was dismissed by a click outside
// itself while the Activities overview was open. In GNOME that click is
// consumed by the menu grab: it closes the menu only, so the overview must
// ignore it instead of closing too (windowPreview/overview click handling).
int winome_shell_panel_popover_just_closed (void);

// Close all open panel popovers, or only popovers on @hmonitor (nullptr = all).
void winome_shell_panel_close_popovers (void);
void winome_shell_panel_close_popovers_for_monitor (void *hmonitor);
void winome_shell_panel_close_popovers_immediate (void);
void winome_shell_panel_sync_popover_size (GtkWidget *widget);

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
  const char *sep = (luma > 0.62) ? "rgba(28, 28, 31, 0.25)"
                                  : "rgba(255, 255, 255, 0.30)";

  char css[4096];
  std::snprintf (
      css, sizeof (css),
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
      ".icon-button:focus,\n"
      ".quick-toggle:focus,\n"
      ".quick-toggle:checked:focus,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:focus,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:checked:focus,\n"
      ".quick-slider .slider-bin:focus,\n"
      ".modal-dialog .modal-dialog-button-box .modal-dialog-button:focus {\n"
      "  box-shadow: inset 0 0 0 2px rgba(%d, %d, %d, 0.80) !important;\n"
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

// Lockstep panel overview backdrop (#000000 <-> #222226) and #panelActivities
// highlight transition driven directly by overview.cpp's anim_tick [0..1].
void winome_shell_panel_set_overview_progress (double progress);

// Per-monitor variant: updates only the panel hosted on @hmonitor (or all
// panels when @hmonitor == nullptr).
void winome_shell_panel_set_overview_progress_for_monitor (void *hmonitor,
                                                           double progress);

// Real-time continuous workspace indicator scroll position for #panelActivities
// (matching upstream panel.js WorkspaceIndicators). Pass position < 0 to release
// back to virtual-desktop observer sync.
void winome_shell_panel_set_workspace_scroll (int count, double position);
void winome_shell_panel_set_workspace_scroll_for_monitor (void *hmonitor,
                                                          int count,
                                                          double position);

// Declarative TopBar plugin UI slots (host updates only on GTK main thread).
typedef void (*WinomePluginTopBarClickCb) (const char *plugin_id,
                                           const char *slot);
void winome_shell_panel_set_plugin_click_cb (WinomePluginTopBarClickCb cb);
void winome_shell_panel_plugin_upsert (const char *key,
                                       const char *plugin_id,
                                       const char *slot,
                                       const char *icon_name,
                                       const char *text,
                                       const char *tooltip);
void winome_shell_panel_plugin_remove (const char *key);
void winome_shell_panel_refresh_ui_slots (void);

// Request an asynchronous GTK redraw on all realized shell panels (e.g. after
// fullscreen unhide or session unlock so DComp swapchains present fresh frames).
void winome_shell_panel_queue_redraw_all (void);

// Track a newly-unhidden panel until its next GTK/DComp after-paint completes
// (with a short fallback timer) so callers like Overview uncloak can wait for
// the panel frame to commit instead of briefly flashing the fullscreen app.
typedef void (*WinomePanelUnhidePaintedCb) (void *hmonitor);
void winome_shell_panel_set_unhide_painted_cb (WinomePanelUnhidePaintedCb cb);
void winome_shell_panel_mark_unhide_redraw (void *hwnd);
bool winome_shell_panel_has_pending_unhide_paint (void *hmonitor);

// Inspect registered panel HWNDs, Win32/DWM visibility state, and open popovers.
std::string winome_shell_panel_inspect_json (void);

// Format a compact GNOME-style top-bar input method indicator label (#10)
// from a Win32 LANGID and IME open status (unit-tested in winome-tests).
namespace winome {
inline std::string
format_ime_short_label (uint16_t lang_id, bool ime_open)
{
  const uint16_t primary = lang_id & 0x03FFu;
  if (primary == 0x04u)  // Chinese (Simplified / Traditional)
    return ime_open ? "\xE4\xB8\xAD" : "\xE8\x8B\xB1";  // "中" / "英"
  if (primary == 0x11u)  // Japanese
    return ime_open ? "\xE3\x81\x82" : "A";             // "あ" / "A"
  if (primary == 0x12u)  // Korean
    return ime_open ? "\xED\x95\x9C" : "A";             // "한" / "A"
  if (primary == 0x09u) return "EN";
  if (primary == 0x07u) return "DE";
  if (primary == 0x0Cu) return "FR";
  if (primary == 0x0Au) return "ES";
  if (primary == 0x19u) return "RU";
  if (primary == 0x10u) return "IT";
  if (primary == 0x16u) return "PT";
  return "KB";
}
}  // namespace winome

// Toggle the opt-in GNOME-styled Win+X power user menu (when custom_win_x_menu=true).
void winome_shell_panel_toggle_win_x_menu (void);
