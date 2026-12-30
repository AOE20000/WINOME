// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// .workspace-thumbnails row: visual port of gnome-shell
// js/ui/workspaceThumbnail.js ThumbnailsBox (WINDOW_PICKER state). One
// 4px-rounded wallpaper pill per virtual desktop (the porthole scaled down
// to the pill), the active desktop framed by the 3px accent
// .workspace-thumbnail-indicator. The per-desktop window mini-previews are
// DWM live thumbnails registered by overview.cpp at the pill rects exposed
// here (ThumbnailsBox shows clones of each workspace's windows). Clicking a
// pill activates that desktop (ThumbnailsBox click action ->
// Workspace.activate): the overview stays open and relayouts.

#pragma once

#include <windows.h>

#include <gtk/gtk.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace winome {

struct ThumbLayoutSummary {
  int desktop_pills = 0;
  bool has_add_pill = false;
  bool visible = false;
};

// Pure helper (unit-tested in winome-tests): decides pill visibility.
// Following GNOME Shell dynamic workspaces (windowManager.js WorkspaceTracker
// + workspaceThumbnail.js ThumbnailsBox), an automatic trailing empty
// workspace replaces any manual '+' button pill.
inline ThumbLayoutSummary
compute_thumbs_summary (int count, bool can_manage, bool force_show)
{
  (void)can_manage;
  ThumbLayoutSummary s;
  if (count <= 0)
    return s;
  if (count > 1 || (force_show && count >= 1)) {
    s.visible = true;
    s.desktop_pills = count;
    s.has_add_pill = false;
  }
  return s;
}

// Pure helper implementing GNOME Shell's WorkspaceTracker._checkWorkspaces()
// dynamic workspace lifecycle (upstream/gnome-shell/js/ui/windowManager.js):
// - Always keeps at least MIN_NUM_WORKSPACES (2) workspaces (so 1 workspace on
//   startup becomes 2 workspaces).
// - If the last workspace has windows, appends a new trailing empty workspace.
// - Removes any empty workspace except the single trailing empty workspace
//   (iterating from the end to avoid index shift), while never dropping below
//   2 workspaces.
struct DynamicWorkspacePlan {
  int append_count = 0;
  std::vector<int> remove_indices;  // descending order
  int final_count = 0;
};

inline DynamicWorkspacePlan
compute_dynamic_workspace_plan (const std::vector<int> &window_counts,
                                int active_index = -1)
{
  DynamicWorkspacePlan plan;
  if (window_counts.empty ())
    return plan;

  std::vector<bool> empty;
  empty.reserve (window_counts.size () + 2);
  int last_non_empty = -1;
  for (size_t i = 0; i < window_counts.size (); ++i) {
    const bool is_empty = (window_counts[i] <= 0);
    empty.push_back (is_empty);
    if (!is_empty)
      last_non_empty = static_cast<int> (i);
  }

  // 1. If we don't have an empty workspace at the end, add one.
  if (!empty.back ()) {
    empty.push_back (true);
    ++plan.append_count;
  }

  // 2. Enforce minimum number of workspaces (MIN_NUM_WORKSPACES = 2).
  while (empty.size () < 2) {
    empty.push_back (true);
    ++plan.append_count;
  }

  // 3. Delete empty workspaces except for the single trailing empty workspace
  //    and the currently active workspace (matching GNOME Shell
  //    WorkspaceTracker._checkWorkspaces(): never remove the workspace the user
  //    is currently on; it disappears naturally once the user switches away).
  //    Iterate from the end to avoid index changes.
  int keep_empty_idx = (last_non_empty >= 0) ? (last_non_empty + 1) : 1;
  if (active_index > last_non_empty &&
      active_index < static_cast<int> (empty.size ()) &&
      empty[static_cast<size_t> (active_index)]) {
    keep_empty_idx = active_index;
  }
  int current_count = static_cast<int> (empty.size ());
  for (int i = static_cast<int> (empty.size ()) - 1; i >= 0; --i) {
    if (current_count <= 2)
      break;
    if (empty[static_cast<size_t> (i)] && i != keep_empty_idx &&
        i != active_index) {
      plan.remove_indices.push_back (i);
      --current_count;
    }
  }
  plan.final_count = current_count;
  return plan;
}

// Create the empty row (invisible until repopulated with >1 desktop or
// force_show during drag).
GtkWidget *overview_thumbs_new (void);

// Rebuild for @count desktops (@active = current index). @can_manage adds the
// '+' add-desktop pill and hover close badges when count > 1 or @force_show.
void overview_thumbs_repopulate (GtkWidget *thumbs, int count, int active,
                                 double box_h, double avail_w,
                                 double porthole_w, double porthole_h,
                                 GdkTexture *wallpaper,
                                 bool can_manage = false,
                                 bool force_show = false,
                                 double panel_top_ratio = 0.0);

// Update only the wallpaper texture for live wallpaper frames without
// rebuilding pill geometry or triggering resize churn.
void overview_thumbs_set_wallpaper (GtkWidget *thumbs, GdkTexture *wallpaper);

// Notify the thumbnails row whether native DWM live-wallpaper thumbnails fill
// the pill interiors directly (suppresses static-wallpaper paint underneath and
// frames the 1px pill border cleanly outside the pill rect).
void overview_thumbs_set_live_dwm_active (GtkWidget *thumbs, bool active);

// Update per-desktop wallpaper textures and solid fallback colors (0x00RRGGBB)
// for each pill without rebuilding pill geometry. Passing an empty vector
// clears per-desktop overrides and falls back to the shared wallpaper.
void overview_thumbs_set_per_desktop_wallpapers (
    GtkWidget *thumbs,
    const std::vector<GdkTexture *> &wallpapers,
    const std::vector<uint32_t> &fallback_colors_rgb = {});

// Natural size in LOGICAL px; height 0 when there is nothing to show.
int overview_thumbs_get_width (GtkWidget *thumbs);
int overview_thumbs_get_height (GtkWidget *thumbs);
double overview_thumbs_get_radius (GtkWidget *thumbs);
double overview_thumbs_get_indicator_inner_radius (GtkWidget *thumbs);
int overview_thumbs_get_drop_target (GtkWidget *thumbs);

struct ThumbCornerMaskStyle {
  uint32_t rgb = 0x222226u;
  double radius_px = 6.0;
};

// Pure helper (unit-tested): choose corner-mask color & radius for a live-DWM
// workspace thumbnail pill. Active / drop-target pills mask their 4 sharp DWM
// corners using the focus ring's accent color at its inner arc radius
// (indicator_radius - indicator_width) so the ring's rounded inner corners are
// never clipped by sharp DWM corners or dark #222226 spandrels.
inline ThumbCornerMaskStyle
resolve_thumb_pill_corner_mask (bool is_active_or_drop,
                                uint32_t accent_rgb,
                                uint32_t backdrop_rgb,
                                double pill_radius_px,
                                double inner_indicator_radius_px,
                                uint8_t opacity = 255)
{
  ThumbCornerMaskStyle out{};
  if (is_active_or_drop) {
    const double a = std::clamp (static_cast<double> (opacity) / 255.0, 0.0, 1.0);
    auto blend_ch = [a] (uint32_t fg, uint32_t bg, int shift) -> uint32_t {
      const double f = static_cast<double> ((fg >> shift) & 0xFFu);
      const double b = static_cast<double> ((bg >> shift) & 0xFFu);
      const int v = std::clamp<int> (static_cast<int> (std::lround (b + (f - b) * a)),
                                     0, 255);
      return static_cast<uint32_t> (v) << shift;
    };
    out.rgb = blend_ch (accent_rgb, backdrop_rgb, 16) |
              blend_ch (accent_rgb, backdrop_rgb, 8) |
              blend_ch (accent_rgb, backdrop_rgb, 0);
    out.radius_px = std::max (inner_indicator_radius_px, 1.0);
  } else {
    out.rgb = backdrop_rgb;
    out.radius_px = std::max (pill_radius_px, 1.0);
  }
  return out;
}

// Pill @index bounds in widget coordinates (LOGICAL px), for hit tests and
// the DWM mini-thumbnail layout.
gboolean overview_thumbs_get_rect (GtkWidget *thumbs, int index,
                                   GdkRectangle *out);

// Pill-local scale (pill px per porthole px): a window at porthole
// coordinate (x, y) lands at pill-local (x * scale, y * scale).
double overview_thumbs_get_scale (GtkWidget *thumbs);

// Continuous indicator position while a workspace switch animates. Negative
// snaps back to `active`.
void overview_thumbs_set_indicator_value (GtkWidget *thumbs, double value);

// Update only the active pill index without rebuilding pills, theme, or
// wallpaper textures (0ms hot path during rapid workspace switching).
void overview_thumbs_set_active (GtkWidget *thumbs, int active);

// GPU snapshot transform matching GNOME Shell overviewControls.js
// _getThumbnailsBoxParams() (pivot 0.5, 0.5: scale 1.0->0.5, translate_y
// 0->height/2 when transitioning between WINDOW_PICKER and APP_GRID).
void overview_thumbs_set_transform (GtkWidget *thumbs, double scale,
                                    double translate_y);

// Highlight target index during window drag (-1 = none, 0..count-1 = pill,
// count = '+' new-desktop pill).
void overview_thumbs_set_drop_target (GtkWidget *thumbs, int target_index);

// Highlight a between-pill insertion slot during window drag (-1 = none,
// 0..count = insert a new workspace before pill @slot_index).
void overview_thumbs_set_insert_drop_slot (GtkWidget *thumbs, int slot_index);

// Hit test between-pill insertion gaps in widget-local LOGICAL coords:
// returns 0..count-1 when pointer is inside the narrow gap before pill @i,
// or -1 if pointer is over a pill body or outside the strip.
int overview_thumbs_insert_drop_slot_at (GtkWidget *thumbs, double x, double y);

// Hit test in widget-local LOGICAL coords for drag-and-drop: returns
// 0..count-1 for an existing desktop, @count for the '+' new-desktop pill,
// or -1 on miss.
int overview_thumbs_drop_target_at (GtkWidget *thumbs, double x, double y);

// Remote-monitor workspace thumbnail dynamically appended during a window drag
// so touch/mouse users can drop a window directly onto another screen's
// workspace without moving the pointer across displays (Item 29).
// Compute uniform-aspect pill width for a given thumbnail height so thumbnails
// always scale by max height and preserve each monitor's true aspect ratio
// (allowing different horizontal widths instead of non-uniform stretching).
inline double
compute_aspect_pill_width (double pill_h, double porthole_w, double porthole_h,
                           double fallback_w, double max_w = 0.0)
{
  double w = std::max (fallback_w, 1.0);
  if (pill_h > 0.0 && porthole_w > 0.0 && porthole_h > 0.0) {
    const double aspect = std::clamp (porthole_w / porthole_h, 0.35, 4.0);
    w = std::max (std::round (pill_h * aspect), 16.0);
  }
  if (max_w > 0.0)
    w = std::min (w, std::max (max_w, 16.0));
  return w;
}

struct RemoteMonitorThumbTarget {
  HMONITOR monitor = nullptr;
  int workspace_index = 0;
  std::string badge_label;  // e.g. "2·1" or "在原屏幕激活"
  GdkTexture *wallpaper = nullptr;
  bool is_activate_original = false;
  double porthole_w = 0.0;  // remote monitor workarea width (physical px)
  double porthole_h = 0.0;  // remote monitor workarea height (physical px)
};

struct CenteredThumbsShift {
  int new_x_logical = 0;
  int new_x_phys = 0;
  int delta_x_phys = 0;
};

// Pure helper (unit-tested in winome-tests): compute logical-aligned centered
// thumbnail strip position and exact physical X delta so DWM mini-window
// previews shift pixel-for-pixel in lockstep whenever remote-monitor pills
// expand or collapse during window dragging.
inline CenteredThumbsShift
compute_centered_thumbs_shift (int monitor_w_phys, int thumbs_w_logical,
                               int scale, int prev_x_phys, bool had_prev)
{
  const int safe_scale = (scale > 0) ? scale : 1;
  const int mw_logical =
      (monitor_w_phys > 0) ? (monitor_w_phys / safe_scale) : 0;
  const int new_x_log =
      (mw_logical > thumbs_w_logical) ? (mw_logical - thumbs_w_logical) / 2 : 0;
  const int new_x_px = new_x_log * safe_scale;
  CenteredThumbsShift out;
  out.new_x_logical = new_x_log;
  out.new_x_phys = new_x_px;
  out.delta_x_phys = had_prev ? (new_x_px - prev_x_phys) : 0;
  return out;
}

void overview_thumbs_set_remote_targets (
    GtkWidget *thumbs,
    const std::vector<RemoteMonitorThumbTarget> &targets);
void overview_thumbs_update_remote_wallpapers (
    GtkWidget *thumbs,
    const std::vector<GdkTexture *> &wallpapers);
std::string overview_thumbs_get_remote_badge (GtkWidget *thumbs,
                                              int remote_index,
                                              bool *out_is_activate_orig = nullptr);
void overview_thumbs_clear_remote_targets_immediate (GtkWidget *thumbs);
void overview_thumbs_set_size_changed_cb (GtkWidget *thumbs,
                                          void (*cb) (void *data),
                                          void *data);
void overview_thumbs_set_remote_drop_target (GtkWidget *thumbs,
                                             int remote_index);
int overview_thumbs_remote_drop_target_at (GtkWidget *thumbs,
                                           double x,
                                           double y,
                                           HMONITOR *out_mon = nullptr,
                                           int *out_ws = nullptr,
                                           bool *out_is_activate_original = nullptr);
gboolean overview_thumbs_get_remote_rect (GtkWidget *thumbs,
                                          int remote_index,
                                          GdkRectangle *out);
int overview_thumbs_get_remote_count (GtkWidget *thumbs);
double overview_thumbs_get_remote_expand (GtkWidget *thumbs);
bool overview_thumbs_has_remote_targets (GtkWidget *thumbs);

// Click callback: fired with the pill index.
void overview_thumbs_set_click_cb (GtkWidget *thumbs,
                                   void (*cb) (int index, void *data),
                                   void *data);

// Desktop management callbacks: add ('+') and remove ('x' / middle-click).
void overview_thumbs_set_manage_cbs (GtkWidget *thumbs,
                                     void (*on_add) (void *data),
                                     void (*on_remove) (int index, void *data),
                                     void *data);

}  // namespace winome
