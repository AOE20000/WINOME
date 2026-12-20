// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Multi-monitor Overview support (linked and unlinked simultaneous modes):
//   - Unlinked (default): each monitor can open/close Overview independently
//     and simultaneously (opening Monitor 1 does not open Monitor 2; opening
//     Monitor 2 while Monitor 1 is open keeps both open simultaneously).
//   - Linked (optional): opening/closing Overview on any monitor opens/closes
//     all monitors together in frame-locked 250ms animation.

#pragma once

#include "workspace-manager.h"

#include <gdk/gdk.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace winome {

enum class OverviewDispatchAction {
  None,
  OpenMain,
  CloseMainOnly,
  OpenSecondary,
  CloseSecondaryOnly,
  OpenLinkedAll,
  CloseAll,
};

// Pure multi-monitor Overview dispatch decision logic (unit-tested in
// winome-tests).
inline OverviewDispatchAction decide_multi_monitor_overview_action(
    bool linked,
    bool is_toggle,
    uintptr_t target_mon,
    bool main_open,
    uintptr_t main_mon,
    bool target_has_secondary,
    bool any_secondary_open) {
  if (linked) {
    const bool any_open = main_open || any_secondary_open;
    if (is_toggle)
      return any_open ? OverviewDispatchAction::CloseAll
                      : OverviewDispatchAction::OpenLinkedAll;
    return any_open ? OverviewDispatchAction::None
                    : OverviewDispatchAction::OpenLinkedAll;
  }

  // Unlinked simultaneous mode (default): each monitor toggles independently.
  const bool target_is_main =
      (main_open && target_mon != 0 && target_mon == main_mon);
  if (target_is_main)
    return is_toggle ? OverviewDispatchAction::CloseMainOnly
                     : OverviewDispatchAction::None;
  if (target_has_secondary)
    return is_toggle ? OverviewDispatchAction::CloseSecondaryOnly
                     : OverviewDispatchAction::None;
  if (!main_open)
    return OverviewDispatchAction::OpenMain;
  return OverviewDispatchAction::OpenSecondary;
}

// Whether CloseAll must explicitly close secondary Overview hosts (when unlinked
// or when main Overview is not open to drive linked close).
inline bool should_close_secondary_on_close_all(bool linked,
                                                bool main_open,
                                                bool any_secondary_open) {
  return any_secondary_open && (!linked || !main_open);
}

// Whether a Secondary Overview display should render its own bottom Dash:
// both Independent and Span workspace modes show a Dash on every open
// overview display (in both linked and unlinked simultaneous modes), while
// PrimaryOnly (GNOME default) keeps a single Dash on the active overview display.
inline bool should_secondary_overview_show_dash(
    ws::MultiMonitorWorkspaceMode mode) {
  return mode != ws::MultiMonitorWorkspaceMode::PrimaryOnly;
}

// Unified per-monitor Overview role resolved from workspace mode and whether
// the monitor is currently WINOME's Shell Primary (unit-tested in winome-tests).
// All monitors share the exact same Overview engine, with independent search
// and App Grid available in all states; Dash & multi-workspace switching follow
// the active workspace mode and dynamic Shell Primary.
struct OverviewMonitorRole {
  bool is_shell_primary = true;
  bool show_search = true;
  bool show_dash = true;
  bool allow_app_grid = true;
  bool multi_workspace = true;
};

inline OverviewMonitorRole resolve_monitor_overview_role(
    ws::MultiMonitorWorkspaceMode mode,
    bool is_shell_primary) {
  OverviewMonitorRole role{};
  role.is_shell_primary = is_shell_primary;
  role.show_search = true;
  role.allow_app_grid = true;
  if (mode == ws::MultiMonitorWorkspaceMode::PrimaryOnly) {
    role.show_dash = is_shell_primary;
    role.multi_workspace = is_shell_primary;
  } else {
    role.show_dash = true;
    role.multi_workspace = true;
  }
  return role;
}

enum class UnifiedOverviewAction {
  None,
  OpenMonitor,
  CloseMonitor,
  OpenAllLinked,
  CloseAll,
};

// Pure unified multi-monitor Overview dispatch logic (no primary/secondary
// engine split: every monitor runs the same OverviewView engine).
inline UnifiedOverviewAction decide_unified_overview_action(
    bool linked,
    bool is_toggle,
    bool target_is_open,
    bool any_open) {
  if (linked) {
    if (is_toggle)
      return any_open ? UnifiedOverviewAction::CloseAll
                      : UnifiedOverviewAction::OpenAllLinked;
    return any_open ? UnifiedOverviewAction::None
                    : UnifiedOverviewAction::OpenAllLinked;
  }
  if (target_is_open)
    return is_toggle ? UnifiedOverviewAction::CloseMonitor
                     : UnifiedOverviewAction::None;
  return UnifiedOverviewAction::OpenMonitor;
}

struct SecondaryOverviewGeometry {
  RECT full_box{};
  RECT picker_box{};
  std::vector<RECT> pill_rects;  // workspace selector pills at top (when ws_count > 1)
  int ws_spacing = 36;
};

// Pure geometry computation for a secondary monitor's Overview display
// (unit-tested in winome-tests). All coordinates are in physical px relative
// to the secondary monitor's top-left corner (0, 0).
inline SecondaryOverviewGeometry compute_secondary_overview_geometry(
    int mon_w,
    int mon_h,
    int panel_h,
    int scale,
    int ws_count,
    int dash_reserved_h = 0) {
  SecondaryOverviewGeometry g{};
  const int safe_w = std::max(mon_w, 320);
  const int safe_h = std::max(mon_h, 240);
  const int safe_scale = std::max(scale, 1);
  const int safe_panel = std::clamp(panel_h, 0, safe_h / 4);
  const int wa_h = std::max(safe_h - safe_panel, 120);
  const bool show_pills = (ws_count > 1);
  const int safe_dash = std::clamp(dash_reserved_h, 0, wa_h / 3);

  g.full_box = RECT{0, safe_panel, safe_w, safe_h};

  const int pill_band_h = show_pills
                              ? std::clamp(static_cast<int>(std::lround(wa_h * 0.08)),
                                           44 * safe_scale, 96 * safe_scale)
                              : 0;
  const int top_pad = show_pills
                          ? (pill_band_h + 24 * safe_scale)
                          : std::max(static_cast<int>(std::lround(wa_h * 0.06)),
                                     24 * safe_scale);
  const int bot_pad =
      (safe_dash > 0)
          ? (safe_dash + 14 * safe_scale)
          : std::max(static_cast<int>(std::lround(wa_h * 0.06)),
                     24 * safe_scale);
  const int side_pad = std::max(static_cast<int>(std::lround(safe_w * 0.05)),
                                28 * safe_scale);

  const int avail_w = std::max(safe_w - 2 * side_pad, 160);
  const int avail_h = std::max(wa_h - top_pad - bot_pad, 120);
  const double aspect = static_cast<double>(safe_w) / static_cast<double>(wa_h);

  int card_h = avail_h;
  int card_w = static_cast<int>(std::lround(card_h * aspect));
  if (card_w > avail_w) {
    card_w = avail_w;
    card_h = std::max(static_cast<int>(std::lround(card_w / aspect)), 100);
  }
  const int card_x = (safe_w - card_w) / 2;
  const int card_y = safe_panel + top_pad + (avail_h - card_h) / 2;
  g.picker_box = RECT{card_x, card_y, card_x + card_w, card_y + card_h};
  g.ws_spacing = std::clamp(static_cast<int>(std::lround(safe_w * 0.03)),
                            24 * safe_scale, 72 * safe_scale);

  if (show_pills) {
    const int pill_h = std::max(pill_band_h - 8 * safe_scale, 32 * safe_scale);
    const int pill_w = std::max(static_cast<int>(std::lround(pill_h * aspect)),
                                56 * safe_scale);
    const int gap = 10 * safe_scale;
    const int total_w = ws_count * pill_w + (ws_count - 1) * gap;
    int px = (safe_w - total_w) / 2;
    const int py = safe_panel + 12 * safe_scale;
    g.pill_rects.reserve(static_cast<size_t>(ws_count));
    for (int i = 0; i < ws_count; ++i) {
      g.pill_rects.push_back(RECT{px, py, px + pill_w, py + pill_h});
      px += pill_w + gap;
    }
  }
  return g;
}

// Compute the bounding rect of neighboring workspace @ws_index relative to
// @active_ws inside a secondary monitor display.
inline RECT compute_secondary_workspace_box(const SecondaryOverviewGeometry& g,
                                            int ws_index,
                                            int active_ws) {
  const int card_w = g.picker_box.right - g.picker_box.left;
  const int delta = ws_index - active_ws;
  if (delta == 0)
    return g.picker_box;
  const int dx = delta * (card_w + g.ws_spacing);
  return RECT{g.picker_box.left + dx, g.picker_box.top,
              g.picker_box.right + dx, g.picker_box.bottom};
}

// Resolve discrete mouse-wheel detents vs smooth touchpad scroll events
// (fractional accumulation + post-step cooldown) into a workspace/page step
// (-1, 0, +1). Callers can pass custom cooldowns (e.g. 150ms for top panel
// and App Grid pagination to prevent overshooting multiple pages per flick).
inline int resolve_workspace_scroll_step(double delta,
                                         int64_t elapsed_us,
                                         double* io_accum,
                                         int64_t discrete_cooldown_us = 35000,
                                         int64_t smooth_cooldown_us = 90000) {
  constexpr int64_t kSmoothAccumResetUs = 250000;
  if (std::fabs(delta) < 1e-4)
    return 0;
  const bool discrete = (std::fabs(delta) >= 0.99);
  if (discrete) {
    if (io_accum != nullptr)
      *io_accum = 0.0;
    if (elapsed_us >= 0 && elapsed_us < discrete_cooldown_us)
      return 0;
    return (delta > 0.0) ? 1 : -1;
  }
  if (elapsed_us >= 0 && elapsed_us < smooth_cooldown_us)
    return 0;
  double accum = (io_accum != nullptr) ? *io_accum : 0.0;
  if (elapsed_us < 0 || elapsed_us > kSmoothAccumResetUs ||
      (accum != 0.0 && ((accum > 0.0) != (delta > 0.0)))) {
    accum = 0.0;
  }
  accum += delta;
  int step = 0;
  if (accum >= 1.0) {
    step = 1;
    accum = 0.0;
  } else if (accum <= -1.0) {
    step = -1;
    accum = 0.0;
  }
  if (io_accum != nullptr)
    *io_accum = accum;
  return step;
}

// Guard against a delayed pre-switch Virtual Desktop poll echoing the previous
// desktop index right after an Overview-initiated switch (e.g. rapid 0 -> 1 -> 2
// where an async poll for hop 1 reports active=1 right after moving to 2).
// Never suppresses genuine switches to another desktop or after the 350ms grace.
inline bool should_ignore_stale_desktop_echo(int incoming_active,
                                             int last_internal_from,
                                             int last_internal_to,
                                             int64_t elapsed_us) {
  constexpr int64_t kStaleEchoGraceUs = 350000;
  return last_internal_from >= 0 && last_internal_from != last_internal_to &&
         incoming_active == last_internal_from && elapsed_us >= 0 &&
         elapsed_us < kStaleEchoGraceUs;
}

// Resolve which native Windows virtual desktop Overview HWNDs must live on if
// Explorer shell-cloaked them onto another desktop. In Independent workspace
// mode all monitors remain on native desktop 0 (desktop 1 is the parking
// desktop); in Span/PrimaryOnly we follow the reported or cached active VD.
inline int resolve_native_desktop_for_overview_rescue(
    ws::MultiMonitorWorkspaceMode mode,
    int reported_active_index,
    int cached_vd_active_index) {
  if (mode == ws::MultiMonitorWorkspaceMode::Independent)
    return 0;
  return (reported_active_index >= 0) ? reported_active_index
                                      : cached_vd_active_index;
}

// True only when Overview is visibly open and Explorer has applied
// DWM_CLOAKED_SHELL (0x2), ignoring WINOME's own DWM_CLOAKED_APP (0x1)
// pre-paint open cloak.
inline bool should_rescue_overview_vd_cloak(DWORD dwm_cloaked_flags,
                                            bool window_visible,
                                            bool target_is_open) {
  constexpr DWORD kDwmCloakedShell = 0x2u;
  return window_visible && target_is_open &&
         ((dwm_cloaked_flags & kDwmCloakedShell) != 0u);
}

// Under GskCairoRenderer + GSK_DEBUG=full-redraw, two full-screen Overview
// surfaces (e.g. 1920x1080 + 2048x1536) repainting concurrently on the single
// GTK main thread exceed the 16.67ms VBlank budget and drag BOTH monitors to
// ~20-30fps. Pace the non-focused secondary view's Cairo repaints using an
// explicit skipped-tick stride plus a time floor (so slow >33ms frames cannot
// defeat pacing via positive feedback), while always painting first_frame and
// t >= 1.0 and keeping DWM live thumbnails updating at full refresh rate.
inline bool should_pace_secondary_overview_cairo_frame(
    bool is_focused_view,
    int concurrent_anim_views,
    bool first_frame,
    double t,
    int64_t now_us,
    int64_t last_cairo_paint_us,
    int skipped_ticks_since_last_cairo = 0,
    int64_t secondary_pixel_count = 0) {
  if (is_focused_view || concurrent_anim_views < 2 || first_frame || t >= 1.0)
    return false;
  if (last_cairo_paint_us <= 0 || now_us < last_cairo_paint_us)
    return false;
  // Pace the non-focused secondary view to ~30Hz (skipping 1 tick / >=30ms
  // between intermediate Cairo repaints, ~8-9 smooth frames across 250ms) so
  // it stays visually fluid while giving the focused monitor 60Hz headroom.
  const int min_skip_ticks = 1;
  const int64_t min_interval_us = 30000;
  (void)secondary_pixel_count;
  if (skipped_ticks_since_last_cairo < min_skip_ticks)
    return true;
  return (now_us - last_cairo_paint_us) < min_interval_us;
}

}  // namespace winome
