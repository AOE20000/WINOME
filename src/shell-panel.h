// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// GNOME-style top panel (port of gnome-shell's js/ui/panel.js).

#pragma once


#include "shell-theme.h"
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

// Self-contained, deterministic state machine for the top panel's Overview
// color transition (#000000 <-> #222226) and #panelActivities pill fade.
// Owned directly by WinomePanelLayout so overview.cpp only declares target
// state at transition boundaries — eliminating per-frame push coupling,
// secondary-monitor cadence skips, and mid-flight reversal jumps forever.
struct PanelOverviewTransition {
  double current = 0.0;
  double from = 0.0;
  double target = 0.0;
  int64_t start_us = 0;
  int64_t duration_us = 0;
  bool animating = false;
  bool needs_anchor = false;

  // Declare a new target progress [0..1] over @duration_ms (0 = immediate snap).
  // Idempotent if already settled at or smoothly animating toward @next_target.
  // Reversals mid-flight start seamlessly from @current with proportionally
  // scaled duration so rapid Win-key toggling never jumps or feels sluggish.
  bool set_target (double next_target, unsigned int duration_ms, int64_t now_us) {
    const double t = std::clamp (next_target, 0.0, 1.0);
    if (duration_ms == 0) {
      const bool changed = animating || std::fabs (current - t) > 1e-4 ||
                           std::fabs (target - t) > 1e-4;
      current = t;
      from = t;
      target = t;
      start_us = now_us;
      duration_us = 0;
      animating = false;
      needs_anchor = false;
      return changed;
    }
    if (animating && std::fabs (target - t) <= 1e-4)
      return false;
    if (!animating && std::fabs (current - t) <= 1e-4) {
      target = t;
      from = t;
      return false;
    }
    const double dist = std::fabs (t - current);
    const double scaled_ms = std::clamp (
        static_cast<double> (duration_ms) * dist, 16.0,
        static_cast<double> (duration_ms));
    from = current;
    target = t;
    start_us = now_us;
    duration_us = static_cast<int64_t> (std::llround (scaled_ms * 1000.0));
    animating = true;
    needs_anchor = true;
    return true;
  }

  // Advance to @frame_time_us (with optional @half_frame_us anchor lead on the
  // first frame so cold setup latency never eats the start of the fade).
  // Matches overview.cpp's easing curves: ease_out_sine on open, ease_out_quad
  // on close. Returns true while more frames are needed.
  bool advance (int64_t frame_time_us, int64_t half_frame_us = 8000) {
    if (!animating)
      return false;
    if (needs_anchor) {
      needs_anchor = false;
      start_us = frame_time_us - std::clamp<int64_t> (half_frame_us, 1000, 8000);
    }
    if (duration_us <= 0) {
      current = target;
      from = target;
      animating = false;
      return false;
    }
    const double raw_t = static_cast<double> (frame_time_us - start_us) /
                         static_cast<double> (duration_us);
    if (raw_t >= 1.0) {
      current = target;
      from = target;
      animating = false;
      return false;
    }
    const double cl = std::clamp (raw_t, 0.0, 1.0);
    double eased = cl;
    if (target > from) {
      // ease_out_sine: sin(t * pi/2) — matches Overview HIDDEN -> WINDOW_PICKER
      eased = std::sin (cl * 1.5707963267948966);
    } else {
      // ease_out_quad: 1 - (1-t)^2 — matches Overview -> HIDDEN
      const double inv = 1.0 - cl;
      eased = 1.0 - inv * inv;
    }
    current = std::clamp (from + (target - from) * eased, 0.0, 1.0);
    return true;
  }
};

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


// Declaratively transition a monitor's top panel (#000000 <-> #222226 and
// #panelActivities pill highlight) toward @target_progress [0..1] over
// @duration_ms on the panel's own GdkFrameClock (0 = immediate snap).
// Pass hmonitor == nullptr to target all monitors.
void winome_shell_panel_animate_overview_for_monitor (void *hmonitor,
                                                      double target_progress,
                                                      unsigned int duration_ms);

// Immediate-snap compatibility helpers (equivalent to duration_ms = 0).
void winome_shell_panel_set_overview_progress (double progress);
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

namespace winome {

struct PanelMirrorRect {
  long left = 0;
  long top = 0;
  long right = 0;
  long bottom = 0;
};

// Pure helper computing whether a top panel's GDI-redirected presentation
// mirror window needs to show, hide, or reposition/restack relative to its
// underlying GTK4 panel HWND (unit-tested in winome-tests).
struct PanelMirrorSyncPlan {
  bool should_show = false;
  bool should_hide = false;
  bool needs_set_window_pos = false;
};

inline PanelMirrorSyncPlan
compute_panel_mirror_sync_plan (bool panel_visible,
                                bool panel_cloaked,
                                const PanelMirrorRect &panel_rect,
                                bool mirror_visible,
                                bool mirror_topmost,
                                const PanelMirrorRect &mirror_rect,
                                bool mirror_directly_above_panel,
                                bool has_painted_frame)
{
  PanelMirrorSyncPlan plan {};
  const bool valid_rect =
      panel_rect.right > panel_rect.left && panel_rect.bottom > panel_rect.top;
  const bool want_visible =
      panel_visible && !panel_cloaked && valid_rect && has_painted_frame;
  if (!want_visible) {
    plan.should_hide = mirror_visible;
    return plan;
  }
  const bool rect_changed =
      mirror_rect.left != panel_rect.left ||
      mirror_rect.top != panel_rect.top ||
      mirror_rect.right != panel_rect.right ||
      mirror_rect.bottom != panel_rect.bottom;
  plan.should_show = !mirror_visible;
  plan.needs_set_window_pos =
      !mirror_visible || !mirror_topmost || !mirror_directly_above_panel ||
      rect_changed;
  return plan;
}

}  // namespace winome

// Inspect registered panel HWNDs, Win32/DWM visibility state, and open popovers.
std::string winome_shell_panel_inspect_json (void);

// GDI-redirected (non-WS_EX_NOREDIRECTIONBITMAP) presentation mirror helpers
// paired with each GTK4 panel HWND so Intel/DWM MPO plane dropouts on
// secondary monitors can never vanish or flicker the top bar while preserving
// 100% pass-through GTK4 input, hover, popovers, and Overview color fades.
void *winome_shell_panel_mirror_hwnd_for_panel (void *panel_hwnd);
bool winome_shell_panel_is_mirror_hwnd (void *hwnd);
void winome_shell_panel_sync_mirror_for_hwnd (void *panel_hwnd);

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

// Pure policy for clearing stuck GTK4 :hover/:active highlights on top-bar
// popover launcher buttons (Quick Settings, Clock, Tray, IME) after closing:
// always clear when the real Win32 cursor is outside the button, when closed
// by touch (synthetic cursor stays parked on the button), or when dismissed
// via outside-click / Escape / Overview / menu switch.
inline bool
should_clear_panel_button_hover (bool cursor_inside_anchor,
                                 bool closed_by_touch,
                                 bool closed_by_outside_or_key)
{
  return !cursor_inside_anchor || closed_by_touch || closed_by_outside_or_key;
}

// Compute the vertical translation (in logical px) inside the top-bar clock's
// content box (@container_h) so the clock digits' painted ink box
// [@ink_y, @ink_y + @ink_h] is optically centered in the bar. Eliminates both
// GTK4's integer-floor bias on odd line heights (e.g. floor((26-19)/2)=3) and
// font ascent/descent asymmetry across Microsoft YaHei UI, Segoe UI, Adwaita
// Sans, and Cantarell, snapped to the physical pixel grid (@dpi_scale) so
// hinted glyphs stay razor-sharp at 100%/125%/150%/200% DPI.
inline float
compute_clock_optical_y_offset (float container_h,
                                float logical_h,
                                float ink_y,
                                float ink_h,
                                float dpi_scale)
{
  if (container_h <= 0.0f)
    return 0.0f;
  const float scale =
      (dpi_scale >= 0.5f && dpi_scale <= 4.0f) ? dpi_scale : 1.0f;
  const float fallback_y = (container_h - std::max (0.0f, logical_h)) * 0.5f;
  if (ink_h <= 0.5f || logical_h <= 0.5f)
    return std::floor (fallback_y * scale + 0.5f) / scale;
  const float ideal_y = (container_h - ink_h) * 0.5f - ink_y;
  const float clamped_y =
      std::clamp (ideal_y, fallback_y - 3.0f, fallback_y + 3.0f);
  return std::floor (clamped_y * scale + 0.5f) / scale;
}
}  // namespace winome

// Toggle the opt-in GNOME-styled Win+X power user menu (when custom_win_x_menu=true).
void winome_shell_panel_toggle_win_x_menu (void);

// Show or hide a non-invasive "Explorer stopped · Restart" pill on the primary
// top bar when explorer.exe unexpectedly exits (#20).
void winome_shell_panel_set_explorer_offline (bool offline);

// Open a top-bar popover ("calendar" or "quick_settings") on the panel covering
// @hmonitor (or primary panel when nullptr), used by desktop top-edge touch swipe.
void winome_shell_panel_open_popover_for_monitor (void *hmonitor,
                                                  const char *kind);

// Re-sync whole-UI fractional DPI & tablet mode scale bins on all live top
// panels (called after WM_DISPLAYCHANGE / WM_DPICHANGED / ConvertibleSlateMode).
void winome_shell_panel_sync_scale_all (void);
