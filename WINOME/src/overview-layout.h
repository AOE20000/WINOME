// SPDX-License-Identifier: GPL-2.0-only
// Origin: GNOME Shell js/ui/workspace.js (GPL-2.0-or-later)
// Ported for WINOME, 2026-08-19: exact upstream UnalignedLayoutStrategy math
// (window scale lerp(1.5,1) vs monitor height, WINDOW_PREVIEW_MAXIMUM_SCALE
// 0.95, ceil column count, single-row vertical centering, .window-picker
// spacing 6px). The overall layout scale is computed against the work area
// while the final slots are fitted into the (smaller) picker box, exactly as
// WorkspaceLayout._createBestLayout(workarea) + _getWindowSlots(containerBox).

#pragma once

#include "wallpaper-resolver.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace winome {

// A switcher window: its rect is the visible (DWM extended) frame rect,
// normalized to the overview client area before layout.
struct OvWindowInfo {
  HWND hwnd;
  RECT rect;
};

// One computed preview slot: top-left position and scale, in the coordinate
// space of the picker @box passed to overview_compute_slots.
struct OvSlot {
  double x;
  double y;
  double scale;
  OvWindowInfo window;
};

// Compute preview slots for @windows.
//   @monitor_rect: full monitor bounds (window scale uses its height).
//   @workarea:     scale-fit target (upstream _workarea).
//   @box:          the actual picker area slots must fit (upstream container
//                  box: the workspace actor's allocation, i.e. the centered
//                  aspect-preserving box, NOT the full-width container).
//   @row_spacing/@column_spacing: effective spacing in the same px space,
//                  i.e. (.window-picker spacing 6 + chrome oversize) scaled
//                  (WorkspaceLayout._adjustSpacingAndPadding adds the window
//                  chrome oversize — close button half-height / icon
//                  overhang / active-size increment — to the theme spacing).
// All rects are in the same coordinate space (overview client px).
void overview_compute_slots(const std::vector<OvWindowInfo> &windows,
                            const RECT &monitor_rect,
                            const RECT &workarea,
                            const RECT &box,
                            double row_spacing,
                            double column_spacing,
                            std::vector<OvSlot> *slots);

// Result of clipping a miniature workspace-thumbnail DWM preview against the
// active/adjacent workspace background rects so DWM thumbnails attached to the
// overview HWND never composite on top of an expanding/shrinking workspace card.
struct MiniThumbClipResult {
  bool visible = false;
  RECT dest_rect{};
  RECT src_rect{};
};

MiniThumbClipResult compute_mini_thumb_clip(
    const RECT &full_dest,
    SIZE source_size,
    const std::vector<RECT> &occluder_boxes);

// True when @target is completely contained inside at least one box in @boxes.
bool is_rect_fully_covered_by_boxes(const RECT &target,
                                    const std::vector<RECT> &boxes);

// True when @target has non-empty intersection with any box in @boxes.
bool is_rect_overlapping_any_box(const RECT &target,
                                 const std::vector<RECT> &boxes);

// Transform @rect around (@pivot_x, @pivot_y) by uniform @scale and vertical
// translation @translate_y (matching GNOME Shell ThumbnailsBox pivot (0.5, 0.5)
// scale 1.0->0.5 & translation_y 0->height/2 during WINDOW_PICKER<->APP_GRID).
RECT transform_rect_around_pivot(const RECT &rect,
                                 double pivot_x,
                                 double pivot_y,
                                 double scale,
                                 double translate_y);

struct WallpaperDrawRect {
  double x = 0.0;
  double y = 0.0;
  double w = 0.0;
  double h = 0.0;
  bool repeat_tile = false;
  bool needs_bg_fill = false;
};

// Compute the cover-fitted wallpaper draw rect inside a workarea-aspect
// workspace card (or thumbnail pill), matching upstream GNOME Shell's
// shell-workspace-background.c:96-113: the wallpaper is fitted to the FULL
// monitor (including the top panel strip) and shifted up by
// card_h * (panel_h / workarea_h) so t=0 aligns pixel-for-pixel with the
// live desktop underneath the top bar with zero twitch/jump.
WallpaperDrawRect compute_workarea_wallpaper_draw_rect(double card_x,
                                                       double card_y,
                                                       double card_w,
                                                       double card_h,
                                                       double tex_w,
                                                       double tex_h,
                                                       double panel_top_ratio);

// Extended version honoring Windows wallpaper position modes (Fill, Fit,
// Stretch, Tile, Center, Span). For Center/Tile, @mon_w_px/@mon_h_px map native
// image pixels onto the scaled card; for Span, @mon_rect & @virtual_rect map
// the monitor's slice of a multi-monitor spanned desktop wallpaper.
WallpaperDrawRect compute_workarea_wallpaper_draw_rect_for_fit(
    double card_x,
    double card_y,
    double card_w,
    double card_h,
    double tex_w,
    double tex_h,
    double panel_top_ratio,
    WallpaperFit fit,
    double mon_w_px = 0.0,
    double mon_h_px = 0.0,
    const RECT* mon_rect = nullptr,
    const RECT* virtual_rect = nullptr);

// Compute the Overview toplevel HWND screen rect strictly below the top
// panel band so Overview and Panel are spatially disjoint (zero overlap)
// and Windows DWM never promotes Overview as a fullscreen topmost window
// over the top bar on focus changes.
inline RECT compute_overview_hwnd_rect(const RECT &monitor_rect,
                                       int panel_height) {
  const int mw = monitor_rect.right - monitor_rect.left;
  const int mh = monitor_rect.bottom - monitor_rect.top;
  if (mw <= 0 || mh <= 0)
    return RECT{};
  const int inset = std::clamp(panel_height, 0, std::max(0, mh - 1));
  return RECT{
      monitor_rect.left,
      monitor_rect.top + inset,
      monitor_rect.right,
      monitor_rect.bottom,
  };
}

// Lightweight snapshot entry for an eligible overview window used to detect
// real-time additions, removals, monitor moves, minimize/restore transitions,
// and virtual-desktop cloak changes while Overview is open (ignoring pure
// Z-order changes or routine title updates of already-tracked windows).
struct OverviewWindowStamp {
  HWND hwnd = nullptr;
  HMONITOR monitor = nullptr;
  bool minimized = false;
  DWORD cloaked = 0;

  bool operator==(const OverviewWindowStamp &o) const {
    return hwnd == o.hwnd && monitor == o.monitor &&
           minimized == o.minimized && cloaked == o.cloaked;
  }
  bool operator<(const OverviewWindowStamp &o) const {
    const auto a = reinterpret_cast<uintptr_t>(hwnd);
    const auto b = reinterpret_cast<uintptr_t>(o.hwnd);
    if (a != b) return a < b;
    const auto ma = reinterpret_cast<uintptr_t>(monitor);
    const auto mb = reinterpret_cast<uintptr_t>(o.monitor);
    if (ma != mb) return ma < mb;
    if (minimized != o.minimized) return minimized < o.minimized;
    return cloaked < o.cloaked;
  }
};

// Order-independent comparison of two overview window stamp snapshots.
inline bool overview_window_stamps_changed(
    const std::vector<OverviewWindowStamp> &prev,
    const std::vector<OverviewWindowStamp> &curr) {
  if (prev.size() != curr.size())
    return true;
  if (prev.empty())
    return false;
  std::vector<OverviewWindowStamp> a = prev;
  std::vector<OverviewWindowStamp> b = curr;
  std::sort(a.begin(), a.end());
  std::sort(b.begin(), b.end());
  return a != b;
}

// Same comparison while ignoring DWM_CLOAKED_SHELL (0x2) transitions caused by
// switching virtual desktops inside Overview (still detects window add/remove,
// monitor moves, minimize/restore, and app/inherited cloaks 0x1/0x4).
inline bool overview_window_stamps_changed_ignoring_shell_cloak(
    const std::vector<OverviewWindowStamp> &prev,
    const std::vector<OverviewWindowStamp> &curr) {
  if (prev.size() != curr.size())
    return true;
  if (prev.empty())
    return false;
  constexpr DWORD kNonShellCloakMask = ~static_cast<DWORD>(0x2u);
  std::vector<OverviewWindowStamp> a = prev;
  std::vector<OverviewWindowStamp> b = curr;
  for (auto &s : a)
    s.cloaked &= kNonShellCloakMask;
  for (auto &s : b)
    s.cloaked &= kNonShellCloakMask;
  std::sort(a.begin(), a.end());
  std::sort(b.begin(), b.end());
  return a != b;
}

// Top-left 1x1 origin inside @workspace_full_box matching GNOME Shell's
// minimize/unminimize enter/exit corner animation.
inline RECT compute_minimized_corner_rect(const RECT &workspace_full_box) {
  return RECT{
      workspace_full_box.left,
      workspace_full_box.top,
      workspace_full_box.left + 1,
      workspace_full_box.top + 1,
  };
}

// Convert GetWindowPlacement::rcNormalPosition (workspace coordinates) to
// virtual screen coordinates, or return @work_rect when maximized-before-minimize.
inline RECT compute_restored_window_rect(const RECT &normal_pos,
                                         UINT wp_flags,
                                         const RECT &monitor_rect,
                                         const RECT &work_rect) {
  if ((wp_flags & WPF_RESTORETOMAXIMIZED) != 0 &&
      work_rect.right > work_rect.left &&
      work_rect.bottom > work_rect.top) {
    return work_rect;
  }
  RECT r = normal_pos;
  const LONG dx = work_rect.left - monitor_rect.left;
  const LONG dy = work_rect.top - monitor_rect.top;
  if (dx != 0 || dy != 0)
    OffsetRect(&r, dx, dy);
  return r;
}

// Require meaningful pointer travel (12 logical px by default) before turning
// a slot press into a window drag, preventing micro-jitter on fast clicks.
inline bool should_start_overview_slot_drag(double dx,
                                            double dy,
                                            double threshold_px = 12.0) {
  return (dx * dx + dy * dy) >= (threshold_px * threshold_px);
}

// Suppress GtkGestureClick::released only immediately after an actual drag
// sequence ended, so a stale flag can never swallow the next regular click.
inline bool should_suppress_post_drag_click(int64_t now_us,
                                            int64_t drag_end_us,
                                            int64_t window_us = 30000) {
  return drag_end_us > 0 && now_us >= drag_end_us &&
         (now_us - drag_end_us) < window_us;
}

}  // namespace winome
