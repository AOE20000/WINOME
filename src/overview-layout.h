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
#include <cmath>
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
// image pixels onto the scaled card; optional @source_w/@source_h carry the
// original unscaled image dimensions when the decoded texture was pre-downscaled
// (preventing Center/Tile from shrinking large images and leaving blank edges).
// For Span, @mon_rect & @virtual_rect map the monitor's slice of a
// multi-monitor spanned desktop wallpaper.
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
    const RECT* virtual_rect = nullptr,
    double source_w = 0.0,
    double source_h = 0.0);

// Validate a 32-bit BGRA DIB produced by PaintDesktop(HDC) pre-filled with
// @unpainted_sentinel (e.g. 0xA5FF00FFu). Rejects captures where any boundary
// edge (left/right/top/bottom) or interior sample was left unpainted (e.g.
// Win32k PaintDesktop clipping negative virtual-screen coordinates like
// mon_rect.left < 0 on secondary monitors) or where every sampled pixel is
// 0x000000 (locked/secure desktop), so callers cleanly fall back to file decode.
bool validate_paint_desktop_capture(const uint32_t* bgra_pixels,
                                    int width,
                                    int height,
                                    uint32_t unpainted_sentinel);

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
// maximize/frame-style/geometry changes, workspace assignments, and
// virtual-desktop cloak changes while Overview is open (especially critical in
// non-linked multi-monitor mode when Monitor 1 peeks Monitor 2 while Monitor 2
// is actively used).
struct OverviewWindowStamp {
  HWND hwnd = nullptr;
  HMONITOR monitor = nullptr;
  bool minimized = false;
  DWORD cloaked = 0;
  bool maximized = false;
  DWORD frame_style = 0;
  int workspace = -1;
  RECT frame_rect{0, 0, 0, 0};

  static bool rect_nearly_equal(const RECT &a, const RECT &b) {
    return std::abs(a.left - b.left) <= 2 &&
           std::abs(a.top - b.top) <= 2 &&
           std::abs(a.right - b.right) <= 2 &&
           std::abs(a.bottom - b.bottom) <= 2;
  }

  bool operator==(const OverviewWindowStamp &o) const {
    if (hwnd != o.hwnd || monitor != o.monitor ||
        minimized != o.minimized || cloaked != o.cloaked ||
        maximized != o.maximized || frame_style != o.frame_style ||
        workspace != o.workspace) {
      return false;
    }
    if (minimized)
      return true;
    return rect_nearly_equal(frame_rect, o.frame_rect);
  }
  bool operator!=(const OverviewWindowStamp &o) const { return !(*this == o); }
  bool operator<(const OverviewWindowStamp &o) const {
    const auto a = reinterpret_cast<uintptr_t>(hwnd);
    const auto b = reinterpret_cast<uintptr_t>(o.hwnd);
    if (a != b) return a < b;
    const auto ma = reinterpret_cast<uintptr_t>(monitor);
    const auto mb = reinterpret_cast<uintptr_t>(o.monitor);
    if (ma != mb) return ma < mb;
    if (minimized != o.minimized) return minimized < o.minimized;
    if (maximized != o.maximized) return maximized < o.maximized;
    if (cloaked != o.cloaked) return cloaked < o.cloaked;
    if (frame_style != o.frame_style) return frame_style < o.frame_style;
    if (workspace != o.workspace) return workspace < o.workspace;
    if (minimized) return false;
    if (frame_rect.left != o.frame_rect.left) return frame_rect.left < o.frame_rect.left;
    if (frame_rect.top != o.frame_rect.top) return frame_rect.top < o.frame_rect.top;
    if (frame_rect.right != o.frame_rect.right) return frame_rect.right < o.frame_rect.right;
    return frame_rect.bottom < o.frame_rect.bottom;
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

// Compute the exact DWM thumbnail rcSource in GetWindowRect-relative coordinates
// that maps to the visible window bounds (@ext_rect = DWMWA_EXTENDED_FRAME_BOUNDS)
// instead of the full GetWindowRect (@win_rect, which includes Win11's 7-8px
// invisible resize borders and shadow margins).
// Note: On Windows 11, DwmQueryThumbnailSourceSize() may report ext_w x ext_h
// even though DWM_THUMBNAIL_PROPERTIES.rcSource is still anchored at
// GetWindowRect's top-left (0, 0)! Passing {0, 0, ext_w, ext_h} in that case
// captures 7px of transparent shadow on the left and clips 7px off the right.
// Mapping ext_rect directly relative to win_rect.topLeft fixes both cases.
inline bool compute_dwm_thumbnail_source_rect(const RECT &win_rect,
                                              const RECT &ext_rect,
                                              SIZE src_size,
                                              RECT *out_src) {
  if (out_src == nullptr || src_size.cx <= 0 || src_size.cy <= 0)
    return false;
  const LONG win_w = win_rect.right - win_rect.left;
  const LONG win_h = win_rect.bottom - win_rect.top;
  const LONG ext_w = ext_rect.right - ext_rect.left;
  const LONG ext_h = ext_rect.bottom - ext_rect.top;
  if (win_w <= 0 || win_h <= 0 || ext_w <= 0 || ext_h <= 0) {
    *out_src = RECT{0, 0, src_size.cx, src_size.cy};
    return true;
  }

  const LONG ml = std::max<LONG>(0, ext_rect.left - win_rect.left);
  const LONG mt = std::max<LONG>(0, ext_rect.top - win_rect.top);
  const LONG mr = std::max<LONG>(0, win_rect.right - ext_rect.right);
  const LONG mb = std::max<LONG>(0, win_rect.bottom - ext_rect.bottom);
  if (ml == 0 && mt == 0 && mr == 0 && mb == 0) {
    *out_src = RECT{0, 0, src_size.cx, src_size.cy};
    return true;
  }

  // Standard 1:1 case (both when src_size matches win_w x win_h and when
  // Win11's DwmQueryThumbnailSourceSize reports ext_w x ext_h): map ext_rect
  // directly into GetWindowRect-relative coordinates.
  const bool matches_win =
      (std::abs(src_size.cx - win_w) <= 2 && std::abs(src_size.cy - win_h) <= 2);
  const bool matches_ext =
      (std::abs(src_size.cx - ext_w) <= 2 && std::abs(src_size.cy - ext_h) <= 2);
  if (matches_win || matches_ext) {
    RECT cropped{ml, mt, ml + ext_w, mt + ext_h};
    if ((cropped.right - cropped.left) >= 16 &&
        (cropped.bottom - cropped.top) >= 16) {
      *out_src = cropped;
      return true;
    }
  }

  // DPI-virtualized fallback: scale win_rect-relative offsets into src_size.
  const double sx = static_cast<double>(src_size.cx) / static_cast<double>(win_w);
  const double sy = static_cast<double>(src_size.cy) / static_cast<double>(win_h);
  const LONG cl = std::clamp<LONG>(static_cast<LONG>(std::lround(ml * sx)), 0, src_size.cx);
  const LONG ct = std::clamp<LONG>(static_cast<LONG>(std::lround(mt * sy)), 0, src_size.cy);
  const LONG cr = std::clamp<LONG>(static_cast<LONG>(std::lround(mr * sx)), 0, src_size.cx);
  const LONG cb = std::clamp<LONG>(static_cast<LONG>(std::lround(mb * sy)), 0, src_size.cy);
  RECT cropped{cl, ct, src_size.cx - cr, src_size.cy - cb};
  if ((cropped.right - cropped.left) >= std::max<LONG>(16, src_size.cx / 2) &&
      (cropped.bottom - cropped.top) >= std::max<LONG>(16, src_size.cy / 2)) {
    *out_src = cropped;
  } else {
    *out_src = RECT{0, 0, src_size.cx, src_size.cy};
  }
  return true;
}

// Clip a thumbnail's destination rect to the Overview client viewport
// [0, view_w] x [0, view_h] and proportionally crop @base_src so DWM never
// receives negative coordinates (e.g. a fullscreen window extending behind the
// 32px top panel or a workspace sliding off-screen) while preserving 1:1 scale.
inline bool clip_dwm_thumbnail_to_viewport(const RECT &dest,
                                           const RECT &base_src,
                                           int view_w,
                                           int view_h,
                                           RECT *out_dest,
                                           RECT *out_src) {
  if (out_dest == nullptr || out_src == nullptr || view_w <= 0 || view_h <= 0)
    return false;
  const LONG dw = dest.right - dest.left;
  const LONG dh = dest.bottom - dest.top;
  const LONG sw = base_src.right - base_src.left;
  const LONG sh = base_src.bottom - base_src.top;
  if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0)
    return false;

  RECT vis{
      std::max<LONG>(dest.left, 0),
      std::max<LONG>(dest.top, 0),
      std::min<LONG>(dest.right, static_cast<LONG>(view_w)),
      std::min<LONG>(dest.bottom, static_cast<LONG>(view_h)),
  };
  if (vis.right <= vis.left || vis.bottom <= vis.top)
    return false;

  *out_dest = vis;
  if (vis.left == dest.left && vis.top == dest.top &&
      vis.right == dest.right && vis.bottom == dest.bottom) {
    *out_src = base_src;
    return true;
  }

  const double rx = static_cast<double>(sw) / static_cast<double>(dw);
  const double ry = static_cast<double>(sh) / static_cast<double>(dh);
  RECT src{
      base_src.left + static_cast<LONG>(std::lround((vis.left - dest.left) * rx)),
      base_src.top + static_cast<LONG>(std::lround((vis.top - dest.top) * ry)),
      base_src.right - static_cast<LONG>(std::lround((dest.right - vis.right) * rx)),
      base_src.bottom - static_cast<LONG>(std::lround((dest.bottom - vis.bottom) * ry)),
  };
  src.left = std::clamp<LONG>(src.left, base_src.left, base_src.right - 1);
  src.top = std::clamp<LONG>(src.top, base_src.top, base_src.bottom - 1);
  src.right = std::clamp<LONG>(src.right, src.left + 1, base_src.right);
  src.bottom = std::clamp<LONG>(src.bottom, src.top + 1, base_src.bottom);
  *out_src = src;
  return true;
}

// Return true when an Overview relayout/rebuild must be deferred until the
// active window-thumbnail drag finishes so background resync timers or desktop
// events can never silently reset an in-flight drag.
inline bool should_defer_overview_rebuild_for_drag(bool drag_active,
                                                   int drag_slot) {
  return drag_active || drag_slot >= 0;
}

// Return true when a mouse-initiated Overview slot drag whose GTK gesture was
// cancelled/ended early (e.g. Win32 capture/grab break across monitors or
// overlays) should continue tracking via VBlank cursor + primary-button polling
// instead of spontaneously dropping the dragged window.
inline bool should_continue_drag_via_button_poll(bool drag_active,
                                                 bool is_mouse_drag,
                                                 bool primary_button_down,
                                                 bool touch_multi_locked) {
  return drag_active && is_mouse_drag && primary_button_down &&
         !touch_multi_locked;
}

// Compute bounded aspect-preserving decode dimensions for a wallpaper image so
// extreme non-16:9 images (e.g. tall portraits or ultra-wide panoramas) cannot
// allocate 25-40MB surfaces under cover scaling while preserving exact aspect
// ratio for Fill/Fit/Stretch/Center/Span draw-rect math.
inline bool compute_wallpaper_decode_dimensions(int img_w,
                                                int img_h,
                                                int target_w,
                                                int target_h,
                                                int *out_w,
                                                int *out_h) {
  if (out_w == nullptr || out_h == nullptr || img_w <= 0 || img_h <= 0)
    return false;
  const int tw = std::max(target_w, 1);
  const int th = std::max(target_h, 1);
  double scale = 1.0;
  if (img_w > tw || img_h > th) {
    const double cover = std::max(static_cast<double>(tw) / img_w,
                                  static_cast<double>(th) / img_h);
    scale = std::min(cover, 1.0);
  }
  double sw = std::max(1.0, std::ceil(static_cast<double>(img_w) * scale));
  double sh = std::max(1.0, std::ceil(static_cast<double>(img_h) * scale));

  // Cap total decoded pixels to 1.5x the target display area (minimum 1.5x
  // 1080p) so tall/wide wallpapers stay within ~12MB in 32bpp Cairo format.
  const double max_pixels = static_cast<double>(std::max<int64_t>(
      (static_cast<int64_t>(tw) * static_cast<int64_t>(th) * 3) / 2,
      (1920LL * 1080LL * 3) / 2));
  const double cur_pixels = sw * sh;
  if (cur_pixels > max_pixels) {
    const double cap = std::sqrt(max_pixels / cur_pixels);
    sw = std::max(1.0, std::floor(sw * cap));
    sh = std::max(1.0, std::floor(sh * cap));
  }

  *out_w = static_cast<int>(sw);
  *out_h = static_cast<int>(sh);
  return true;
}

enum class OverviewTouchSwipeAction {
  None = 0,
  WorkspacePrev,
  WorkspaceNext,
  AppGridPrevPage,
  AppGridNextPage,
  OpenAppGrid,
  CloseAppGrid,
  DismissOverview,
  MonitorPeekPrev,
  MonitorPeekNext,
};

// Classify a completed touchscreen swipe vector (@dx, @dy in physical pixels)
// for either Window Picker or App Grid mode. Requires clear directional
// dominance (1.35x) and minimum travel scaled by @scale (DPI scale factor).
inline OverviewTouchSwipeAction resolve_overview_touch_swipe(
    double dx,
    double dy,
    int scale,
    bool app_grid_mode) {
  const double s = static_cast<double>(std::max(scale, 1));
  const double ax = std::fabs(dx);
  const double ay = std::fabs(dy);
  const double min_h = 48.0 * s;
  const double min_v = 52.0 * s;
  if (ax >= min_h && ax >= ay * 1.20) {
    if (app_grid_mode)
      return (dx < 0.0) ? OverviewTouchSwipeAction::AppGridNextPage
                        : OverviewTouchSwipeAction::AppGridPrevPage;
    return (dx < 0.0) ? OverviewTouchSwipeAction::WorkspaceNext
                      : OverviewTouchSwipeAction::WorkspacePrev;
  }
  if (ay >= min_v && ay >= ax * 1.20) {
    if (dy < 0.0) {
      return app_grid_mode ? OverviewTouchSwipeAction::None
                           : OverviewTouchSwipeAction::OpenAppGrid;
    }
    return app_grid_mode ? OverviewTouchSwipeAction::CloseAppGrid
                         : OverviewTouchSwipeAction::DismissOverview;
  }
  return OverviewTouchSwipeAction::None;
}

// Classify a two-finger touchscreen swipe: vertical switches temporary remote
// monitor preview (Scheme 1, zero conflict with single-finger App Grid /
// Dismiss); horizontal switches workspace or App Grid pages.
inline OverviewTouchSwipeAction resolve_overview_two_finger_swipe(
    double dx,
    double dy,
    int scale,
    bool app_grid_mode) {
  const double s = static_cast<double>(std::max(scale, 1));
  const double ax = std::fabs(dx);
  const double ay = std::fabs(dy);
  const double min_h = 44.0 * s;
  const double min_v = 48.0 * s;
  if (ay >= min_v && ay >= ax * 1.20 && !app_grid_mode) {
    return (dy < 0.0) ? OverviewTouchSwipeAction::MonitorPeekNext
                      : OverviewTouchSwipeAction::MonitorPeekPrev;
  }
  if (ax >= min_h && ax >= ay * 1.20) {
    if (app_grid_mode)
      return (dx < 0.0) ? OverviewTouchSwipeAction::AppGridNextPage
                        : OverviewTouchSwipeAction::AppGridPrevPage;
    return (dx < 0.0) ? OverviewTouchSwipeAction::WorkspaceNext
                      : OverviewTouchSwipeAction::WorkspacePrev;
  }
  return OverviewTouchSwipeAction::None;
}

// Match upstream GNOME Shell workspaceThumbnail.js (_updateShouldShow):
// dynamic workspaces always keep a trailing empty workspace, so the thumbnail
// strip stays hidden until nWorkspaces > 2 (or while actively dragging);
// fixed workspaces show thumbnails as soon as nWorkspaces > 1.
inline bool should_show_overview_workspace_thumbs(bool multi_workspace,
                                                  size_t desktop_count,
                                                  bool dynamic_workspaces,
                                                  bool drag_active) {
  if (!multi_workspace || desktop_count == 0)
    return false;
  if (drag_active)
    return true;
  const size_t threshold = dynamic_workspaces ? 2u : 1u;
  return desktop_count > threshold;
}

struct FlickMonitorCandidate {
  HMONITOR monitor = nullptr;
  RECT rect{};
};

// Compute vertical slide direction for remote monitor peek transitions:
// +1 = outgoing workspaces slide DOWN off-screen while incoming (above/left)
//      monitor's workspaces slide DOWN from above into the workspace area;
// -1 = outgoing workspaces slide UP off-screen while incoming (below/right)
//      monitor's workspaces slide UP from below into the workspace area.
inline int resolve_monitor_peek_slide_dir(const RECT& from_mon,
                                          const RECT& to_mon) {
  const double fcx = 0.5 * (from_mon.left + from_mon.right);
  const double fcy = 0.5 * (from_mon.top + from_mon.bottom);
  const double tcx = 0.5 * (to_mon.left + to_mon.right);
  const double tcy = 0.5 * (to_mon.top + to_mon.bottom);
  if (tcy < fcy - 40.0)
    return +1;
  if (tcy > fcy + 40.0)
    return -1;
  return (tcx < fcx) ? +1 : -1;
}

struct FittedAspectSize {
  int width = 0;
  int height = 0;
};

// Fit a workspace card with @aspect (width / height) strictly inside BOTH
// @max_w and @max_h while preserving @aspect so previewed workspaces never
// hug the left/right or top/bottom screen edges on wide or portrait ratios.
inline FittedAspectSize fit_aspect_size_in_bounds(double aspect,
                                                  int max_w,
                                                  int max_h,
                                                  int min_dim = 72) {
  const int safe_max_w = std::max(max_w, 1);
  const int safe_max_h = std::max(max_h, 1);
  const double safe_aspect = std::clamp(aspect, 0.25, 4.5);
  int h = safe_max_h;
  int w = static_cast<int>(std::lround(static_cast<double>(h) * safe_aspect));
  if (w > safe_max_w) {
    w = safe_max_w;
    h = static_cast<int>(std::lround(static_cast<double>(w) / safe_aspect));
  }
  const int eff_min_w = std::min(min_dim, safe_max_w);
  const int eff_min_h = std::min(min_dim, safe_max_h);
  w = std::clamp(w, eff_min_w, safe_max_w);
  h = std::clamp(h, eff_min_h, safe_max_h);
  return FittedAspectSize{w, h};
}

// Sort monitors in spatial reading order (top-to-bottom rows, left-to-right
// within each row) and step by @step (+1 = next/below/right, -1 = prev/above/
// left) strictly clamped to [0, n-1] with NO wrap-around ("不应循环滚动").
// Returns the next monitor HMONITOR, or nullptr if already at the boundary.
inline HMONITOR resolve_clamped_monitor_peek_target(
    const std::vector<FlickMonitorCandidate>& monitors,
    HMONITOR current_mon,
    int step) {
  if (step == 0 || monitors.size() <= 1 || current_mon == nullptr)
    return nullptr;
  std::vector<FlickMonitorCandidate> ordered;
  ordered.reserve(monitors.size());
  for (const auto& m : monitors) {
    if (m.monitor != nullptr)
      ordered.push_back(m);
  }
  if (ordered.size() <= 1)
    return nullptr;
  std::stable_sort(ordered.begin(), ordered.end(),
                   [](const FlickMonitorCandidate& a,
                      const FlickMonitorCandidate& b) {
                     const double acy = 0.5 * (a.rect.top + a.rect.bottom);
                     const double bcy = 0.5 * (b.rect.top + b.rect.bottom);
                     if (std::fabs(acy - bcy) > 120.0)
                       return acy < bcy;
                     const double acx = 0.5 * (a.rect.left + a.rect.right);
                     const double bcx = 0.5 * (b.rect.left + b.rect.right);
                     return acx < bcx;
                   });
  int cur_idx = -1;
  for (size_t i = 0; i < ordered.size(); ++i) {
    if (ordered[i].monitor == current_mon) {
      cur_idx = static_cast<int>(i);
      break;
    }
  }
  if (cur_idx < 0)
    return nullptr;
  const int dir = (step > 0) ? 1 : -1;
  const int next_idx =
      std::clamp(cur_idx + dir, 0, static_cast<int>(ordered.size()) - 1);
  if (next_idx == cur_idx)
    return nullptr;
  return ordered[static_cast<size_t>(next_idx)].monitor;
}

// Align previous workspace boxes to new target workspace boxes after an empty
// workspace before @prev_active was pruned (shifting active index down by
// @prev_active - @new_active) so the active workspace stays stationary at
// center instead of snapping back from the left.
inline std::vector<RECT> align_workspace_boxes_for_relayout(
    const std::vector<RECT>& prev_boxes,
    const std::vector<RECT>& target_boxes,
    int prev_active,
    int new_active) {
  std::vector<RECT> out;
  out.resize(target_boxes.size());
  const int shift =
      (prev_active >= 0 && new_active >= 0 && prev_boxes.size() > target_boxes.size() &&
       prev_active > new_active)
          ? (prev_active - new_active)
          : 0;
  for (size_t i = 0; i < target_boxes.size(); ++i) {
    const size_t src_idx = i + static_cast<size_t>(shift);
    if (src_idx < prev_boxes.size())
      out[i] = prev_boxes[src_idx];
    else
      out[i] = target_boxes[i];
  }
  return out;
}

// Resolve a 4-way inertia flick-to-monitor window drag gesture ("向另一屏幕方向
// 甩出窗口", Item 29):
// - Uses real physical monitor layout first (5-monitor cross -> exact up/down/
//   left/right neighbor).
// - When flicking vertically with no physical monitor above/below (e.g.
//   horizontally arranged monitors), maps Up -> Left monitor and Down -> Right
//   monitor.
// - If a workspace exists in the left/right flick direction (@has_ws_left /
//   @has_ws_right), disables left/right flick-to-monitor so normal workspace
//   drag semantics take precedence.
inline HMONITOR resolve_flick_target_monitor(
    const RECT& src_rect,
    const std::vector<FlickMonitorCandidate>& others,
    double vx_px_s,
    double vy_px_s,
    int scale,
    bool has_ws_left = false,
    bool has_ws_right = false) {
  const double s = static_cast<double>(std::max(scale, 1));
  const double speed = std::hypot(vx_px_s, vy_px_s);
  const double min_speed = 1600.0 * s;
  if (speed < min_speed || others.empty())
    return nullptr;

  const double ax = std::fabs(vx_px_s);
  const double ay = std::fabs(vy_px_s);
  const bool horiz = (ax >= ay);
  const double dir_x = horiz ? ((vx_px_s > 0.0) ? 1.0 : -1.0) : 0.0;
  const double dir_y = horiz ? 0.0 : ((vy_px_s > 0.0) ? 1.0 : -1.0);

  // If there is an adjacent workspace in the horizontal flick direction,
  // disable horizontal flick-to-monitor and fall back to normal workspace move.
  if (horiz) {
    if (dir_x < 0.0 && has_ws_left)
      return nullptr;
    if (dir_x > 0.0 && has_ws_right)
      return nullptr;
  }

  const double src_cx = 0.5 * (src_rect.left + src_rect.right);
  const double src_cy = 0.5 * (src_rect.top + src_rect.bottom);

  auto find_in_dir = [&](double ux, double uy) -> HMONITOR {
    HMONITOR best = nullptr;
    double best_score = -1e30;
    for (const auto& cand : others) {
      if (cand.monitor == nullptr)
        continue;
      const double dst_cx = 0.5 * (cand.rect.left + cand.rect.right);
      const double dst_cy = 0.5 * (cand.rect.top + cand.rect.bottom);
      const double dx = dst_cx - src_cx;
      const double dy = dst_cy - src_cy;
      const double dist = std::hypot(dx, dy);
      if (dist < 1.0)
        continue;
      const double cos_align = (dx * ux + dy * uy) / dist;
      if (cos_align < 0.55)
        continue;
      // Strongly prefer the nearest adjacent monitor along the flick direction.
      const double score = cos_align * 2.0 - (dist / (1500.0 * s));
      if (score > best_score) {
        best_score = score;
        best = cand.monitor;
      }
    }
    return best;
  };

  if (HMONITOR direct = find_in_dir(dir_x, dir_y))
    return direct;

  // Horizontal monitor strip mapping: when no monitor exists physically above
  // or below, Up maps to Left monitor and Down maps to Right monitor.
  if (!horiz) {
    const double mapped_x = (dir_y < 0.0) ? -1.0 : 1.0;
    return find_in_dir(mapped_x, 0.0);
  }
  return nullptr;
}

// Map a raw HID digitizer logical (X, Y) coordinate into physical screen pixels
// on the touchscreen's monitor rect, compensating for Windows display rotation
// (DMDO_DEFAULT / DMDO_90 / DMDO_180 / DMDO_270). Raw HID digitizers always
// report unrotated native panel axes, whereas WM_POINTER / GDK apply rotation.
inline POINT map_hid_touch_to_screen_pt(LONG raw_x,
                                        LONG x_min,
                                        LONG x_max,
                                        LONG raw_y,
                                        LONG y_min,
                                        LONG y_max,
                                        const RECT& mon_rect,
                                        DWORD display_orientation = DMDO_DEFAULT) {
  const double xr = static_cast<double>(std::max<LONG>(x_max - x_min, 1));
  const double yr = static_cast<double>(std::max<LONG>(y_max - y_min, 1));
  const double nx = std::clamp(static_cast<double>(raw_x - x_min) / xr, 0.0, 1.0);
  const double ny = std::clamp(static_cast<double>(raw_y - y_min) / yr, 0.0, 1.0);
  double sx = nx;
  double sy = ny;
  switch (display_orientation) {
    case DMDO_90:
      sx = 1.0 - ny;
      sy = nx;
      break;
    case DMDO_180:
      sx = 1.0 - nx;
      sy = 1.0 - ny;
      break;
    case DMDO_270:
      sx = ny;
      sy = 1.0 - nx;
      break;
    default:
      break;
  }
  const double mw = static_cast<double>(std::max<LONG>(mon_rect.right - mon_rect.left, 1));
  const double mh = static_cast<double>(std::max<LONG>(mon_rect.bottom - mon_rect.top, 1));
  POINT out{};
  out.x = mon_rect.left + static_cast<LONG>(std::lround(sx * mw));
  out.y = mon_rect.top + static_cast<LONG>(std::lround(sy * mh));
  return out;
}

struct RawTouchSample {
  uint32_t id = 0;
  POINT pt{};
};

// Pure multi-touch frame tracker shared by Win32 Raw Input HID Digitizer
// (WM_INPUT, UsagePage 0x0D / Usage 0x04) and frame-based WM_POINTER.
// Tracks concurrent contacts across parallel or hybrid HID reports, preserves
// seen-in-gesture centroids when one finger lifts slightly before another, and
// auto-prunes stale contacts.
struct RawTouchFrameTracker {
  struct Contact {
    uint32_t id = 0;
    POINT start_pt{};
    POINT cur_pt{};
    int64_t last_us = 0;
    int64_t missing_since_us = 0;
    bool active = false;
    bool missing = false;
    bool seen_in_gesture = false;
  };

  static constexpr size_t kMaxContacts = 16;
  // Brief capacitive micro-dropout hold while sibling contacts remain active
  // (absorbs 1-3 dropped HID frames on 2/3-finger swipes without breaking count).
  static constexpr int64_t kPartialDropoutHoldUs = 55000;
  Contact contacts[kMaxContacts]{};
  int max_fingers = 0;
  int active_fingers = 0;
  int64_t gesture_start_us = 0;
  bool dispatched = false;

  void reset() {
    for (auto& c : contacts)
      c = {};
    max_fingers = 0;
    active_fingers = 0;
    gesture_start_us = 0;
    dispatched = false;
  }

  // Apply a complete simultaneous touch frame (all currently touching contacts).
  // Returns the number of currently active contacts after applying the frame.
  int apply_frame(const std::vector<RawTouchSample>& frame_active,
                  int64_t now_us) {
    // Prune abandoned contacts if no reports arrived for > 2.5s.
    for (auto& c : contacts) {
      if (c.active && c.last_us > 0 && (now_us - c.last_us) > 2500000)
        c = {};
    }

    if (frame_active.empty()) {
      for (auto& c : contacts) {
        c.active = false;
        c.missing = false;
        c.missing_since_us = 0;
      }
      active_fingers = 0;
      return 0;
    }

    bool had_active = false;
    for (const auto& c : contacts) {
      if (c.active) {
        had_active = true;
        break;
      }
    }
    if (!had_active) {
      reset();
      gesture_start_us = now_us;
    }

    bool present[kMaxContacts]{};
    for (const auto& s : frame_active) {
      int match = -1;
      for (size_t i = 0; i < kMaxContacts; ++i) {
        if ((contacts[i].active || contacts[i].seen_in_gesture) &&
            contacts[i].id == s.id) {
          match = static_cast<int>(i);
          break;
        }
      }
      if (match < 0) {
        for (size_t i = 0; i < kMaxContacts; ++i) {
          if (!contacts[i].active && !contacts[i].seen_in_gesture) {
            match = static_cast<int>(i);
            break;
          }
        }
      }
      if (match < 0) {
        for (size_t i = 0; i < kMaxContacts; ++i) {
          if (!contacts[i].active) {
            match = static_cast<int>(i);
            break;
          }
        }
      }
      if (match < 0)
        continue;
      auto& c = contacts[static_cast<size_t>(match)];
      if (!c.seen_in_gesture) {
        c.id = s.id;
        c.start_pt = s.pt;
        c.cur_pt = s.pt;
        c.seen_in_gesture = true;
      } else {
        c.cur_pt = s.pt;
      }
      c.active = true;
      c.missing = false;
      c.missing_since_us = 0;
      c.last_us = now_us;
      present[static_cast<size_t>(match)] = true;
    }

    int act = 0;
    for (size_t i = 0; i < kMaxContacts; ++i) {
      auto& c = contacts[i];
      if (!present[i] && c.active) {
        if (!c.missing) {
          c.missing = true;
          c.missing_since_us = now_us;
        }
        if ((now_us - c.missing_since_us) >= kPartialDropoutHoldUs) {
          c.active = false;
          c.missing = false;
          c.missing_since_us = 0;
        }
      }
      if (c.active)
        ++act;
    }
    active_fingers = act;
    if (act > max_fingers)
      max_fingers = act;
    return act;
  }

  // Compute average displacement (physical pixels) across all fingers seen in
  // the current gesture. Returns the number of contributing fingers.
  int compute_centroid(double* out_dx, double* out_dy) const {
    double sdx = 0.0;
    double sdy = 0.0;
    int cnt = 0;
    for (const auto& c : contacts) {
      if (c.seen_in_gesture) {
        sdx += static_cast<double>(c.cur_pt.x - c.start_pt.x);
        sdy += static_cast<double>(c.cur_pt.y - c.start_pt.y);
        ++cnt;
      }
    }
    if (cnt > 0) {
      if (out_dx != nullptr)
        *out_dx = sdx / static_cast<double>(cnt);
      if (out_dy != nullptr)
        *out_dy = sdy / static_cast<double>(cnt);
    }
    return cnt;
  }

  bool first_start_point(POINT* out_pt) const {
    for (const auto& c : contacts) {
      if (c.seen_in_gesture) {
        if (out_pt != nullptr)
          *out_pt = c.start_pt;
        return true;
      }
    }
    return false;
  }
};

// Screen bezel / edge zones for full-screen single-finger touch gestures.
enum class ScreenEdgeZone {
  None = 0,
  Top,
  Bottom,
  Left,
  Right,
};

inline int compute_bottom_edge_zone_px(const RECT& mon_rect) {
  const int mon_w = std::max<int>(mon_rect.right - mon_rect.left, 1);
  const int mon_h = std::max<int>(mon_rect.bottom - mon_rect.top, 1);
  const int min_dim = std::min(mon_w, mon_h);
  return std::clamp(static_cast<int>(std::lround(min_dim * 0.036)), 28, 48);
}

inline int compute_side_edge_zone_px(const RECT& mon_rect) {
  const int mon_w = std::max<int>(mon_rect.right - mon_rect.left, 1);
  const int mon_h = std::max<int>(mon_rect.bottom - mon_rect.top, 1);
  const int min_dim = std::min(mon_w, mon_h);
  return std::clamp(static_cast<int>(std::lround(min_dim * 0.028)), 20, 40);
}

inline int compute_top_left_corner_zone_px(const RECT& mon_rect,
                                           int panel_h_px) {
  const int mon_w = std::max<int>(mon_rect.right - mon_rect.left, 1);
  const int mon_h = std::max<int>(mon_rect.bottom - mon_rect.top, 1);
  const int min_dim = std::min(mon_w, mon_h);
  return std::max(panel_h_px + 28,
                  std::clamp(static_cast<int>(std::lround(min_dim * 0.065)),
                             56, 112));
}

inline bool is_in_top_left_corner_zone(POINT pt,
                                       const RECT& mon_rect,
                                       int panel_h_px) {
  const int corner_px = compute_top_left_corner_zone_px(mon_rect, panel_h_px);
  return pt.x >= mon_rect.left && pt.x <= mon_rect.left + corner_px &&
         pt.y >= mon_rect.top && pt.y <= mon_rect.top + corner_px;
}

inline ScreenEdgeZone classify_screen_edge_zone(POINT pt,
                                                const RECT& mon_rect,
                                                int panel_h_px) {
  const int top_zone = std::max(panel_h_px + 12, 44);
  const int bottom_zone = compute_bottom_edge_zone_px(mon_rect);
  const int side_zone = compute_side_edge_zone_px(mon_rect);
  if (pt.y >= mon_rect.bottom - bottom_zone)
    return ScreenEdgeZone::Bottom;
  if (pt.y <= mon_rect.top + top_zone)
    return ScreenEdgeZone::Top;
  if (pt.x <= mon_rect.left + side_zone)
    return ScreenEdgeZone::Left;
  if (pt.x >= mon_rect.right - side_zone)
    return ScreenEdgeZone::Right;
  return ScreenEdgeZone::None;
}

// Desktop-level global touchscreen gestures recognized via Raw HID Digitizer
// (UsagePage 0x0D / Usage 0x04) while Overview is closed (#26).
enum class DesktopTouchGestureAction {
  None = 0,
  OpenOverview,       // 3-finger up, bottom-edge up, or top-left corner inward
  ShowDesktop,        // 3-finger swipe down on desktop
  WorkspaceNext,      // 3/4-finger swipe left or bottom-edge swipe left
  WorkspacePrev,      // 3/4-finger swipe right or bottom-edge swipe right
};

// Pure host-testable classifier for global desktop touchscreen gestures.
inline DesktopTouchGestureAction resolve_desktop_touchscreen_gesture(
    int max_fingers,
    int active_fingers,
    double avg_dx,
    double avg_dy,
    POINT first_start_pt,
    const RECT& mon_rect,
    int panel_h_px,
    int64_t elapsed_us,
    bool is_gesture_end) {
  const int mon_w = std::max<int>(mon_rect.right - mon_rect.left, 1);
  const int mon_h = std::max<int>(mon_rect.bottom - mon_rect.top, 1);
  const int min_dim = std::min(mon_w, mon_h);
  const double adx = std::fabs(avg_dx);
  const double ady = std::fabs(avg_dy);

  // 3-finger & 4-finger gestures: trigger live as soon as fingers cross the
  // displacement threshold (or on lift within 1.8s).
  if (max_fingers == 3 || max_fingers == 4) {
    if (!is_gesture_end && active_fingers < 3)
      return DesktopTouchGestureAction::None;
    if (is_gesture_end && elapsed_us > 1800000)
      return DesktopTouchGestureAction::None;

    const double thresh =
        std::clamp(static_cast<double>(min_dim) * 0.055, 56.0, 120.0);
    if (max_fingers == 3 && ady >= thresh && ady > adx * 1.15) {
      return (avg_dy < 0.0) ? DesktopTouchGestureAction::OpenOverview
                            : DesktopTouchGestureAction::ShowDesktop;
    }
    if (adx >= thresh && adx > ady * 1.15) {
      return (avg_dx < 0.0) ? DesktopTouchGestureAction::WorkspaceNext
                            : DesktopTouchGestureAction::WorkspacePrev;
    }
    return DesktopTouchGestureAction::None;
  }

  // Full-screen 1-finger edge/corner gestures (never fire if 2+ fingers ever
  // touched during the gesture).
  if (max_fingers == 1 && elapsed_us <= 1200000) {
    // Top-left corner inward diagonal swipe -> Open Overview (triggers live
    // as soon as threshold is crossed, or on lift for quick flicks).
    if (is_in_top_left_corner_zone(first_start_pt, mon_rect, panel_h_px)) {
      if (is_gesture_end || active_fingers == 1) {
        const double corner_thresh =
            std::clamp(static_cast<double>(min_dim) * 0.055, 56.0, 120.0);
        const double min_axis = corner_thresh * 0.30;
        if (avg_dx >= min_axis && avg_dy >= min_axis &&
            std::hypot(avg_dx, avg_dy) >= corner_thresh) {
          return DesktopTouchGestureAction::OpenOverview;
        }
      }
    }

    // Bottom-edge discrete swipes fire on finger lift (continuous bottom-edge
    // upward scrub is handled directly in Branch B).
    if (is_gesture_end) {
      const double edge_thresh =
          std::clamp(static_cast<double>(min_dim) * 0.045, 48.0, 96.0);
      const ScreenEdgeZone zone =
          classify_screen_edge_zone(first_start_pt, mon_rect, panel_h_px);
      if (zone == ScreenEdgeZone::Bottom) {
        if (avg_dy <= -edge_thresh && ady > adx * 1.35)
          return DesktopTouchGestureAction::OpenOverview;
        if (adx >= edge_thresh && adx > ady * 1.40) {
          return (avg_dx < 0.0) ? DesktopTouchGestureAction::WorkspaceNext
                                : DesktopTouchGestureAction::WorkspacePrev;
        }
      }
    }
  }

  return DesktopTouchGestureAction::None;
}

// Single-finger full-screen bezel/edge gestures while Overview is open.
enum class OverviewEdgeSwipeAction {
  None = 0,
  BackOrDismiss,      // left-edge right or right-edge left (Overview "Back")
};

inline OverviewEdgeSwipeAction resolve_overview_edge_swipe(
    POINT first_start_pt,
    double dx,
    double dy,
    const RECT& mon_rect,
    int panel_h_px,
    int64_t elapsed_us) {
  if (elapsed_us > 1200000)
    return OverviewEdgeSwipeAction::None;
  const int mon_w = std::max<int>(mon_rect.right - mon_rect.left, 1);
  const int mon_h = std::max<int>(mon_rect.bottom - mon_rect.top, 1);
  const int min_dim = std::min(mon_w, mon_h);
  const double edge_thresh =
      std::clamp(static_cast<double>(min_dim) * 0.045, 48.0, 96.0);
  const double adx = std::fabs(dx);
  const double ady = std::fabs(dy);
  const ScreenEdgeZone zone =
      classify_screen_edge_zone(first_start_pt, mon_rect, panel_h_px);

  switch (zone) {
    case ScreenEdgeZone::Left:
      if (dx >= edge_thresh && adx > ady * 1.45)
        return OverviewEdgeSwipeAction::BackOrDismiss;
      break;
    case ScreenEdgeZone::Right:
      if (dx <= -edge_thresh && adx > ady * 1.45)
        return OverviewEdgeSwipeAction::BackOrDismiss;
      break;
    case ScreenEdgeZone::Top:
    case ScreenEdgeZone::Bottom:
    case ScreenEdgeZone::None:
      break;
  }
  return OverviewEdgeSwipeAction::None;
}

// Pure host-testable classifier for 3-finger swipes while Overview is open.
inline OverviewTouchSwipeAction resolve_overview_three_finger_swipe(
    double avg_dx,
    double avg_dy,
    int scale,
    bool app_grid_mode) {
  const double s = static_cast<double>(std::max(scale, 1));
  const double thresh = 54.0 * s;
  const double adx = std::fabs(avg_dx);
  const double ady = std::fabs(avg_dy);
  if (ady >= thresh && ady > adx * 1.15) {
    if (avg_dy < 0.0) {
      return app_grid_mode ? OverviewTouchSwipeAction::None
                           : OverviewTouchSwipeAction::OpenAppGrid;
    }
    return app_grid_mode ? OverviewTouchSwipeAction::CloseAppGrid
                         : OverviewTouchSwipeAction::DismissOverview;
  }
  if (adx >= thresh && adx > ady * 1.15) {
    if (app_grid_mode) {
      return (avg_dx < 0.0) ? OverviewTouchSwipeAction::AppGridNextPage
                            : OverviewTouchSwipeAction::AppGridPrevPage;
    }
    return (avg_dx < 0.0) ? OverviewTouchSwipeAction::WorkspaceNext
                          : OverviewTouchSwipeAction::WorkspacePrev;
  }
  return OverviewTouchSwipeAction::None;
}

// Pure host-testable evaluator for Windows 11's system 3/4-finger touchscreen
// gesture registry toggle (HKCU\Control Panel\Desktop\TouchGestureSetting):
//   missing or non-zero => system 3/4-finger touch gestures are ENABLED (may conflict)
//   0                   => system 3/4-finger touch gestures are DISABLED (conflict-free)
inline bool evaluate_windows_touch_gesture_setting(bool has_value,
                                                   uint32_t value) {
  return !has_value || (value != 0u);
}

inline bool query_windows_touch_gesture_setting_enabled() {
  DWORD val = 1u;
  DWORD sz = sizeof(val);
  DWORD type = 0;
  const LSTATUS st = RegGetValueW(HKEY_CURRENT_USER,
                                  L"Control Panel\\Desktop",
                                  L"TouchGestureSetting",
                                  RRF_RT_REG_DWORD, &type, &val, &sz);
  return evaluate_windows_touch_gesture_setting(st == ERROR_SUCCESS, val);
}

// Pure lockstep multi-monitor tick dedup helper: when the master (foreground /
// highest-Hz) OverviewView drives peer OverviewViews in lockstep on its own
// VBlank, each peer's fallback GdkFrameClock callback skips duplicate ticks
// arriving within 55% of one frame budget of the last driven timestamp.
inline bool should_skip_duplicate_synced_tick(int64_t now_us,
                                              int64_t last_step_us,
                                              int64_t frame_budget_us) {
  if (last_step_us <= 0 || frame_budget_us <= 0)
    return false;
  const int64_t dt = now_us - last_step_us;
  return dt >= 0 && dt < (frame_budget_us * 55) / 100;
}

// Pure lockstep peer deferral helper: when a master OverviewView is actively
// animating, peer views should yield to master's VBlank cadence instead of
// firing ahead on their own out-of-phase GdkFrameClock (which causes 12ms/21ms
// clock-beat jitter), falling back to self-drive only if master has not driven
// the peer for > 1.5 frame budgets (or > 40ms from animation start).
inline bool should_defer_peer_tick_to_master(bool has_active_master,
                                             int64_t now_us,
                                             int64_t last_step_us,
                                             int64_t anim_start_us,
                                             int64_t frame_budget_us) {
  if (!has_active_master || frame_budget_us <= 0)
    return false;
  if (last_step_us <= 0) {
    const int64_t since_start = now_us - anim_start_us;
    return since_start < 40000;
  }
  const int64_t since_last = now_us - last_step_us;
  return since_last < (frame_budget_us * 3) / 2;
}

// Pure multi-monitor close coordination helper: when one OverviewView finishes
// its closing animation (t >= 1.0 -> HIDDEN) while a sibling monitor is still
// animating its closing frames, defer heavy synchronous teardown (focus
// transfer, DXGI swapchain hide, DWM thumbnail unregister, fullscreen re-eval,
// live-watch unhook) until the last closing sibling reaches t >= 1.0 so the
// sibling's final frames never suffer a 30-46ms main-thread stall.
inline bool should_defer_finish_hide_for_closing_sibling(
    bool any_sibling_closing_anim) {
  return any_sibling_closing_anim;
}

// Pure multi-monitor open pre-paint barrier helper: when linked OverviewViews
// are cloaked while performing their initial full-screen GTK4 Cairo paint0,
// hold uncloak + animation start until every cloaked view has painted (or the
// fallback timeout expires) so Frame 0 -> Frame 1 never collides with a second
// monitor's full-screen CPU Cairo rasterization.
inline bool should_complete_linked_open_uncloak(bool all_cloaked_views_painted,
                                                bool fallback_timed_out) {
  return all_cloaked_views_painted || fallback_timed_out;
}

// Pure DComp App Grid overlay Z-order guard: DCompWallpaperLayer::hwnd() sits
// above m_hwnd (where live GTK m_thumbs + m_mini_slots live) and above
// live_wp_hwnd (where live-wallpaper DWM cards live). Only allow the GPU App
// Grid quad on dcomp_hwnd() when it cannot paint on top of live GTK workspace
// thumbnails or live-wallpaper cards.
inline bool should_use_dcomp_app_grid_overlay(
    bool dcomp_wallpaper_active,
    bool has_live_dwm_wallpaper,
    bool live_thumbs_visible_on_gtk_hwnd) {
  return dcomp_wallpaper_active && !has_live_dwm_wallpaper &&
         !live_thumbs_visible_on_gtk_hwnd;
}

// Pure mid-animation GTK thumbs visibility guard: when DCompWallpaperLayer is
// active on dcomp_hwnd() (opaque layer above m_hwnd) and workspace thumbnails
// are stationary (OPEN / CLOSE transitions), toggling gtk_widget_set_visible on
// m_thumbs mid-animation is visually redundant (the opaque DComp workspace card
// already covers/reveals m_thumbs on GPU) and would trigger full-screen CPU
// Cairo redraws across every monitor under GSK_DEBUG=full-redraw.
inline bool should_toggle_gtk_thumbs_visibility_mid_anim(
    bool dcomp_wallpaper_active,
    bool thumbs_animating) {
  return !dcomp_wallpaper_active || thumbs_animating;
}

// Pure zero-latency multi-monitor co-step predicate: when two OverviewViews
// are animating simultaneously on displays with matching refresh rates, the
// first GdkFrameClock to fire steps both views and commits both monitors in a
// single atomic DirectComposition transaction (zero wait_tick0 deferral, zero
// secondary-clock timer-quantization drops, and independent native rates for
// mixed-Hz setups like 120Hz + 60Hz).
inline bool should_costep_peer_overview_view(double self_refresh_hz,
                                             double peer_refresh_hz,
                                             int64_t now_us,
                                             int64_t peer_last_step_us,
                                             int64_t peer_frame_budget_us) {
  if (self_refresh_hz <= 0.0 || peer_refresh_hz <= 0.0)
    return false;
  if (std::fabs(self_refresh_hz - peer_refresh_hz) >= 2.0)
    return false;
  if (peer_last_step_us > 0 && now_us <= peer_last_step_us)
    return false;
  return !should_skip_duplicate_synced_tick(now_us, peer_last_step_us,
                                            peer_frame_budget_us);
}

// Pure multi-monitor Overview close activation rule: determine whether a
// closing OverviewView should claim & transfer Win32 foreground to the pending
// target window right now (BEFORE hiding its own m_hwnd).
// Crucially, if the closing view currently owns GetForegroundWindow(), it MUST
// transfer foreground to @g_pending_activate_hwnd immediately — even when the
// target window lives on another monitor — so hiding the foreground Overview
// HWND never hands Win32 foreground back to the previously active window and
// strips our process of foreground lock before the sibling view closes.
inline bool should_take_pending_activate_on_hide(bool has_pending,
                                                 bool same_monitor,
                                                 bool was_overview_fg,
                                                 bool other_view_open,
                                                 bool other_view_visible) {
  if (!has_pending)
    return false;
  return same_monitor || was_overview_fg ||
         (!other_view_open && !other_view_visible);
}

// Pure brief touch-dropout grace policy for active continuous swipes:
// capacitive digitizers frequently drop 1-3 HID packets (8-35ms) on dry
// fingertips or light edge pressure. Holding active swipe state across these
// brief dropouts prevents premature snapbacks, double-triggered workspace
// switches, and broken multi-finger peek gestures while still feeling snappy
// on genuine lifts.
inline constexpr int64_t kSwipePartialDropoutGraceUs = 55000;  // 55 ms
inline constexpr int64_t kSwipeFullDropoutGraceUs = 36000;     // 36 ms
inline constexpr double kSwipeDropoutRecoveryMaxJumpPx = 220.0;

inline bool should_defer_swipe_lift_for_dropout(bool has_remaining_contacts,
                                                int64_t elapsed_us) {
  const int64_t grace_us = has_remaining_contacts ? kSwipePartialDropoutGraceUs
                                                  : kSwipeFullDropoutGraceUs;
  return elapsed_us >= 0 && elapsed_us < grace_us;
}

inline bool is_swipe_dropout_recovery_coherent(double prev_x, double prev_y,
                                               double cur_x, double cur_y) {
  return std::hypot(cur_x - prev_x, cur_y - prev_y) <=
         kSwipeDropoutRecoveryMaxJumpPx;
}

// Pure swipe-open uncloak safety policy: when an opening vertical swipe ends
// (quick flick up from bottom edge / 3-finger swipe) while Overview is still
// DWM-cloaked awaiting GTK4 Frame 0 paint, NEVER force an early uncloak (which
// exposes an unpainted solid-black GTK4 surface). If the swipe cancelled back
// to HIDDEN, hide immediately while still cloaked; otherwise defer starting
// the spring settle until after Frame 0 paint completes.
enum class SwipeEndCloakAction {
  NormalUncloaked = 0,     // Already visible; run settle transition immediately
  HideWhileCloaked,        // Cancelled to HIDDEN before Frame 0; hide without uncloaking
  DeferUntilAfterPaint,    // Opening to Picker/AppGrid; wait for Frame 0 paint then settle
};

inline SwipeEndCloakAction resolve_swipe_end_cloak_action(
    bool cloaked_for_open,
    bool target_is_hidden) {
  if (!cloaked_for_open)
    return SwipeEndCloakAction::NormalUncloaked;
  return target_is_hidden ? SwipeEndCloakAction::HideWhileCloaked
                          : SwipeEndCloakAction::DeferUntilAfterPaint;
}

}  // namespace winome
