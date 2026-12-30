// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Bottom dash of the Activities overview: a faithful visual port of
// gnome-shell js/ui/dash.js (WINDOW_PICKER state). Shows one tile per
// running application (grouped by AppUserModelID, falling back to the
// owner process image), a white running dot per tile, and the "Show Apps"
// grid button at the end. Geometry mirrors the compiled theme:
//   #dash              padding-left/right 6px
//   .dash-background   radius 28px, padding 12px v / 10px h, margin-bottom 12
//   .overview-icon     radius 16px, padding 6px around the icon
//   .dash-item-container margin 0 2px  (4px gap between tiles)
//   .app-grid-running-dot 5px dot, centered in the tile's bottom padding
// Hover shows a .dash-label pill above the dash after 300ms (dash.js
// DASH_ITEM_HOVER_TIMEOUT).

#pragma once

#include "app-index.h"

#include <windows.h>
#include <gtk/gtk.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace winome {

// Pure helper (unit-tested): merges persisted pinned IDs first, followed by any
// unpinned running IDs in order, setting @out_pinned_count cleanly.
inline std::vector<std::string>
build_dash_item_order (const std::vector<std::string> &pinned_ids,
                       const std::vector<std::string> &running_ids,
                       int *out_pinned_count)
{
  std::vector<std::string> ordered;
  for (const std::string &raw : pinned_ids) {
    std::string norm = normalize_app_id (raw);
    if (norm.empty ())
      continue;
    if (std::find (ordered.begin (), ordered.end (), norm) == ordered.end ())
      ordered.push_back (norm);
  }
  int pinned_cnt = (int)ordered.size ();
  for (const std::string &raw : running_ids) {
    std::string norm = normalize_app_id (raw);
    if (norm.empty ())
      continue;
    if (std::find (ordered.begin (), ordered.end (), norm) == ordered.end ())
      ordered.push_back (norm);
  }
  if (out_pinned_count != nullptr)
    *out_pinned_count = pinned_cnt;
  return ordered;
}

// Pure helper (unit-tested): preserves a stable first-seen/launch order for
// unpinned running apps in the Dash so switching window focus (which permutes
// Win32 EnumWindows Z-order) never shuffles icons in the dynamic section,
// matching upstream GNOME Shell's Shell.AppSystem.get_running() / dash.js.
// - Removes any IDs now present in @pinned_ids from @stable_order.
// - When @prune_absent is true (all-workspaces mode), removes IDs no longer in
//   @current_ids (closed apps). When @prune_absent is false (workspace-isolated
//   mode), retains IDs across workspace/monitor switches (pruning only if the
//   history exceeds 128 entries) so switching back preserves exact order.
// - Appends newly discovered IDs from @current_ids to the right end of
//   @stable_order.
// - Returns ordered indices into @current_ids matching @stable_order.
inline std::vector<size_t>
stabilize_dash_running_order (std::vector<std::string> *stable_order,
                              const std::vector<std::string> &current_ids,
                              const std::unordered_set<std::string> &pinned_ids,
                              bool prune_absent)
{
  std::vector<size_t> indices;
  if (current_ids.empty ()) {
    if (stable_order != nullptr) {
      if (prune_absent) {
        stable_order->clear ();
      } else {
        stable_order->erase (
            std::remove_if (stable_order->begin (), stable_order->end (),
                            [&] (const std::string &id) {
                              return pinned_ids.count (id) > 0;
                            }),
            stable_order->end ());
      }
    }
    return indices;
  }

  std::unordered_map<std::string, size_t> id_to_idx;
  id_to_idx.reserve (current_ids.size ());
  for (size_t i = 0; i < current_ids.size (); ++i) {
    if (!current_ids[i].empty ())
      id_to_idx.emplace (current_ids[i], i);
  }

  if (stable_order == nullptr) {
    indices.reserve (current_ids.size ());
    for (size_t i = 0; i < current_ids.size (); ++i)
      indices.push_back (i);
    return indices;
  }

  const bool should_prune = prune_absent || stable_order->size () > 128;
  stable_order->erase (
      std::remove_if (stable_order->begin (), stable_order->end (),
                      [&] (const std::string &id) {
                        if (id.empty () || pinned_ids.count (id) > 0)
                          return true;
                        if (should_prune &&
                            id_to_idx.find (id) == id_to_idx.end ()) {
                          return true;
                        }
                        return false;
                      }),
      stable_order->end ());

  std::unordered_set<std::string> seen (stable_order->begin (),
                                        stable_order->end ());
  for (const std::string &id : current_ids) {
    if (id.empty () || pinned_ids.count (id) > 0)
      continue;
    if (seen.insert (id).second)
      stable_order->push_back (id);
  }

  indices.reserve (current_ids.size ());
  for (const std::string &id : *stable_order) {
    auto it = id_to_idx.find (id);
    if (it != id_to_idx.end ())
      indices.push_back (it->second);
  }
  return indices;
}

// Pure helper (unit-tested): determines whether a candidate window belongs in
// the Dash under either "All Workspaces" (@isolate_workspaces == false) or
// "Current Workspace Only" (@isolate_workspaces == true).
// @cloaked_flags is the DWORD returned by DwmGetWindowAttribute(DWMWA_CLOAKED).
inline bool
should_include_dash_window (bool isolate_workspaces, bool vd_available,
                            int active_desktop, int window_desktop,
                            bool on_current, DWORD cloaked_flags)
{
  // App-cloaked (suspended/pre-launched UWP, 0x1) and inherited-cloaked (0x4)
  // windows are never real user windows in either mode.
  if ((cloaked_flags & (0x1u | 0x4u)) != 0)
    return false;
  if (!vd_available)
    return cloaked_flags == 0;
  if (isolate_workspaces) {
    if (active_desktop >= 0) {
      if (window_desktop >= 0)
        return window_desktop == active_desktop;
      return on_current && cloaked_flags == 0;
    }
    return on_current && cloaked_flags == 0;
  }
  // All Workspaces mode: include uncloaked windows on the active desktop as
  // well as DWM_CLOAKED_SHELL (0x2) windows belonging to any valid virtual
  // desktop, while still excluding suspended UWP (DWM_CLOAKED_APP = 0x1) apps.
  if (cloaked_flags == 0)
    return true;
  return window_desktop >= 0 && ((cloaked_flags & 0x2u) != 0);
}

inline bool
should_include_dash_window_on_monitor (bool isolate_workspaces,
                                       bool isolate_by_monitor,
                                       bool same_monitor,
                                       bool vd_available,
                                       int active_desktop,
                                       int window_desktop,
                                       bool on_current,
                                       DWORD cloaked_flags)
{
  if (isolate_workspaces && isolate_by_monitor && !same_monitor)
    return false;
  return should_include_dash_window (isolate_workspaces, vd_available,
                                     active_desktop, window_desktop,
                                     on_current, cloaked_flags);
}

// Pure helper (unit-tested): applies a drag-and-drop reorder or pin insertion
// of @dragged_id at insertion gap @target_pos in @pinned_ids (normalized and
// deduplicated). Matches upstream dash.js moveFavoriteToPos / addFavoriteAtPos.
inline std::vector<std::string>
apply_dash_favorite_drop (const std::vector<std::string> &pinned_ids,
                          const std::string &dragged_id, int target_pos)
{
  std::vector<std::string> next;
  next.reserve (pinned_ids.size () + 1);
  int old_idx = -1;
  const std::string norm_drag = normalize_app_id (dragged_id);
  for (const std::string &raw : pinned_ids) {
    std::string cur = normalize_app_id (raw);
    if (cur.empty ())
      continue;
    if (std::find (next.begin (), next.end (), cur) != next.end ())
      continue;
    if (cur == norm_drag)
      old_idx = static_cast<int> (next.size ());
    next.push_back (cur);
  }
  if (norm_drag.empty ())
    return next;

  int insert_pos = std::clamp (target_pos, 0, static_cast<int> (next.size ()));
  if (old_idx >= 0) {
    next.erase (next.begin () + old_idx);
    if (old_idx < insert_pos)
      --insert_pos;
    insert_pos = std::clamp (insert_pos, 0, static_cast<int> (next.size ()));
  }
  next.insert (next.begin () + insert_pos, norm_drag);
  return next;
}

// Pure helper (unit-tested): computes the favorite insertion slot [0..pinned_count]
// for pointer x coordinate @local_x given the horizontal centers of the pinned
// tiles in @pinned_centers.
inline int
dash_drop_slot_for_x (double local_x, int pinned_count,
                      const std::vector<double> &pinned_centers)
{
  const int n = std::min (pinned_count, static_cast<int> (pinned_centers.size ()));
  for (int i = 0; i < n; ++i) {
    if (local_x < pinned_centers[i])
      return i;
  }
  return std::max (0, n);
}

// Pure helper (unit-tested): computes the target horizontal shift (in CSS px)
// for Dash tile @tile_idx during internal or external drag-and-drop so sibling
// tiles slide aside smoothly to open the drop slot (matching App Grid / GNOME
// dash.js without a vertical insertion bar).
inline double
compute_dash_drag_tile_target_dx (int tile_idx,
                                  int pinned_count,
                                  double stride,
                                  bool internal_drag,
                                  int drag_src_index,
                                  bool drag_src_pinned,
                                  int drop_slot,
                                  double ext_gap_cur,
                                  int ext_drop_slot)
{
  if (stride <= 0.0)
    return 0.0;
  if (internal_drag && drop_slot >= 0 && drag_src_index >= 0) {
    if (tile_idx == drag_src_index)
      return 0.0;
    if (drag_src_pinned) {
      if (tile_idx < 0 || tile_idx >= pinned_count)
        return 0.0;
      const int eff_dst = std::clamp (
          (drop_slot > drag_src_index) ? (drop_slot - 1) : drop_slot, 0,
          std::max (pinned_count - 1, 0));
      if (eff_dst > drag_src_index) {
        if (tile_idx > drag_src_index && tile_idx <= eff_dst)
          return -stride;
      } else if (eff_dst < drag_src_index) {
        if (tile_idx >= eff_dst && tile_idx < drag_src_index)
          return stride;
      }
      return 0.0;
    }
    if (tile_idx >= drop_slot && tile_idx < drag_src_index)
      return stride;
    return 0.0;
  }
  if (ext_gap_cur > 0.01 && ext_drop_slot >= 0) {
    return (tile_idx < ext_drop_slot) ? (-ext_gap_cur * 0.5)
                                      : (ext_gap_cur * 0.5);
  }
  return 0.0;
}

// Callback invoked when dragging a Dash app icon above/outside the Dash pill so
// Overview can highlight workspace drop targets (@commit == false) or launch
// a new instance of the app on the dropped workspace (@commit == true).
using DashWorkspaceDropCb = bool (*) (const std::string &app_id,
                                      const std::wstring &exe_path,
                                      double root_x, double root_y, bool commit,
                                      void *user_data);

// Optional floating topmost overlay host for `.dash-label` so the hover pill
// is never occluded by DCompWallpaperLayer or DWM thumbnails (#52).
using DashLabelShowCb = void (*) (const char *text, double root_cx,
                                  double root_tile_top, void *user_data);
using DashLabelHideCb = void (*) (void *user_data);

void overview_dash_set_label_host_cb (GtkWidget *dash, DashLabelShowCb show_cb,
                                      DashLabelHideCb hide_cb, void *user_data);

// Track HSHELL_FLASH (0x8006) window attention state so non-Toast Win32 apps
// (e.g. WeChat, WeCom, QQ) display an attention badge on the Dash (#22).
void note_window_flash (HWND hwnd, bool flashing);
bool is_window_flashing (HWND hwnd);

// Create the dash. @root_fixed is the overview root GtkFixed; the floating
// hover label is added there so it can extend above the dash allocation.
GtkWidget *overview_dash_new (GtkWidget *root_fixed);

// Re-enumerate the running applications on @monitor + persisted favorites and
// rebuild the tiles. @max_height is the available dash height in LOGICAL px.
// @active_desktop optionally supplies the overview's current desktop index
// (>= 0) so workspace-isolated mode updates immediately on workspace switches.
// @pre_window_desktops optionally supplies an already-resolved HWND -> desktop
// index map from the Overview snapshot to avoid redundant COM roundtrips.
void overview_dash_repopulate (
    GtkWidget *dash, HMONITOR monitor, int max_height, int active_desktop = -1,
    const std::unordered_map<HWND, int> *pre_window_desktops = nullptr,
    bool allow_animate = true);

void overview_dash_set_show_apps_cb (GtkWidget *dash, void (*cb) (void *),
                                     void *user_data);
void overview_dash_set_apps_active (GtkWidget *dash, bool active);
void overview_dash_set_changed_cb (GtkWidget *dash, void (*cb) (void *),
                                   void *user_data);
void overview_dash_set_workspace_drop_cb (GtkWidget *dash,
                                          DashWorkspaceDropCb cb,
                                          void *user_data);
void overview_dash_close_menu (GtkWidget *dash);
bool overview_dash_has_open_menu (GtkWidget *dash);
// Clear transient hover/pressed highlights and floating hover label (e.g. on
// Overview state transitions, hide, display rotation, or touch taps).
void overview_dash_clear_transient_states (GtkWidget *dash);
// Immediately snap and stop any in-flight Dash transition animations so
// Overview open/close GPU transitions never compete with per-frame Cairo paints.
void overview_dash_snap_animations (GtkWidget *dash);

// Trigger long-press context menu at (@coord_x, @coord_y) in @coord_widget's
// coordinate space when a stationary Win32 WM_POINTERDOWN hold fires before
// DefWindowProcW synthesizes WM_LBUTTONDOWN. Returns true if handled/already armed.
bool overview_dash_trigger_long_press_menu_at (GtkWidget *dash,
                                               GtkWidget *coord_widget,
                                               double coord_x, double coord_y);
bool overview_dash_is_drag_pressed_or_active (GtkWidget *dash);
bool overview_dash_is_drag_active (GtkWidget *dash);
bool overview_dash_contains_root_point (GtkWidget *dash,
                                        GtkWidget *coord_widget,
                                        double coord_x, double coord_y);
// Direct C++ touch-drag handoff driven from OverviewView Raw HID / WM_POINTER
// after long-press menu opens (zero fake WM_LBUTTONDOWN or GetKeyState issues).
bool overview_dash_touch_drag_begin (GtkWidget *dash, GtkWidget *coord_widget,
                                     double start_x, double start_y,
                                     double cur_x, double cur_y);
void overview_dash_touch_drag_update (GtkWidget *dash, GtkWidget *coord_widget,
                                      double cur_x, double cur_y);
void overview_dash_touch_drag_end (GtkWidget *dash, GtkWidget *coord_widget,
                                   double cur_x, double cur_y, bool cancel);
void overview_dash_reset_stalled_drag_gesture (GtkWidget *dash);
void overview_dash_refresh_long_press_suppress_us (GtkWidget *dash);

// External drag-and-drop hooks (used by AppGrid when dragging an app tile down
// onto the Dash pill to pin at a specific slot or unpin over Show Apps).
bool overview_dash_external_drag_motion (GtkWidget *dash,
                                         const std::string &app_id,
                                         double root_x, double root_y);
bool overview_dash_external_drag_drop (GtkWidget *dash,
                                       const std::string &app_id,
                                       double root_x, double root_y);
void overview_dash_external_drag_cancel (GtkWidget *dash);

// Natural size in LOGICAL px, valid after repopulate(). Width includes the
// #dash side padding; height includes the 12px bottom margin.
int overview_dash_get_width (GtkWidget *dash);
int overview_dash_get_height (GtkWidget *dash);

// Application icon for a window at (at least) @size PHYSICAL px (WM_GETICON /
// class icon / IShellItemImageFactory on the exe, backed by LRU cache).
GdkTexture *winome_window_app_icon (HWND hwnd, int size);

}  // namespace winome
