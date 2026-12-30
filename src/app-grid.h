// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// In-host GNOME-style paginated App Grid overlay rendered inside the Overview
// when "Show Apps" is activated or searched.

#pragma once

#include <gtk/gtk.h>

#include <cstdint>
#include <string>

namespace winome {

struct AppGridSlice {
  int page = 0;
  int total_pages = 1;
  int begin = 0;
  int end = 0;
};

struct AppGridDimensions {
  int cols = 6;
  int rows = 4;
  int page_size = 24;
  int icon_size = 64;
};

// Pure layout & pagination helpers (unit-tested in winome-tests).
int compute_app_grid_page_count (int total_items, int page_size);
AppGridSlice compute_app_grid_slice (int total_items, int page, int page_size);
AppGridDimensions compute_app_grid_dimensions (int avail_w, int avail_h);

// Widget construction & control (logical px for rebuild).
GtkWidget *app_grid_new (void (*on_launch_done) (void *),
                         void (*on_pins_changed) (void *), void *user_data);
void app_grid_set_query (GtkWidget *grid, const std::string &query_lower);
void app_grid_rebuild (GtkWidget *grid, int avail_w, int avail_h,
                       bool refresh_running = true);
void app_grid_next_page (GtkWidget *grid);
void app_grid_prev_page (GtkWidget *grid);
void app_grid_first_page (GtkWidget *grid);
void app_grid_last_page (GtkWidget *grid);
void app_grid_reset_page (GtkWidget *grid);
void app_grid_refresh_running (GtkWidget *grid);
void app_grid_prewarm (GtkWidget *grid, int avail_w, int avail_h);
void app_grid_set_transition_opacity (GtkWidget *grid, bool frozen,
                                      double opacity);
uint64_t app_grid_visual_version (GtkWidget *grid);
int app_grid_current_page (GtkWidget *grid);
bool app_grid_launch_first (GtkWidget *grid);
void app_grid_close_menu (GtkWidget *grid);
bool app_grid_has_open_menu (GtkWidget *grid);
void app_grid_set_menu_closed_cb (GtkWidget *grid,
                                  void (*on_menu_closed) (void *),
                                  void *user_data);
bool app_grid_close_open_folder (GtkWidget *grid, bool immediate = false);
bool app_grid_is_ready_for_snapshot (GtkWidget *grid);
void app_grid_cancel_drag (GtkWidget *grid);
using AppGridDashDropCb = bool (*) (const std::string &app_id, double overlay_x,
                                    double overlay_y, GtkWidget *coord_widget,
                                    bool commit, void *user_data);

void app_grid_set_folder_toggled_cb (GtkWidget *grid,
                                     void (*on_folder_toggled) (bool open, void *),
                                     void *user_data);
void app_grid_set_dash_drop_cb (GtkWidget *grid, AppGridDashDropCb cb,
                                void *user_data);
// Attach Overview's top-level GtkFixed root so dragged app/folder ghosts float
// unclipped above the App Grid, Dash, Search bar, and all other Overview UI.
void app_grid_set_drag_overlay_root (GtkWidget *grid, GtkWidget *root_fixed);
// Reconcile App Grid layout immediately against current pinned_apps & disk
// generation so Dash favorites and App Grid stay strictly disjoint.
void app_grid_sync_pins (GtkWidget *grid);

// External drag-and-drop from Dash pinned favorites back onto the App Grid.
bool app_grid_external_drag_motion (GtkWidget *grid,
                                    const std::string &app_id,
                                    GtkWidget *coord_widget,
                                    double coord_x, double coord_y);
bool app_grid_external_drag_drop (GtkWidget *grid,
                                  const std::string &app_id,
                                  GtkWidget *coord_widget,
                                  double coord_x, double coord_y);
void app_grid_external_drag_cancel (GtkWidget *grid);
void app_grid_set_host_bounds (GtkWidget *grid, int mon_x_px, int mon_y_px,
                               int mon_w_px, int mon_h_px, int panel_h_px,
                               int dash_top_px);
void *app_grid_get_folder_hwnd (GtkWidget *grid);
bool app_grid_folder_step_page (GtkWidget *grid, int delta);
bool app_grid_navigate_key (GtkWidget *grid, guint keyval,
                            GdkModifierType state);
void app_grid_set_overview_animating_probe (bool (*probe) ());
// Clear transient pointer/focus visual states (PRELIGHT/ACTIVE/FOCUSED/
// FOCUS_VISIBLE) on all grid tiles before capturing a static GPU transition
// snapshot so an incidental hover/focus is never baked into enter/exit frames.
void app_grid_clear_transient_tile_states (GtkWidget *grid);

// Trigger long-press context menu at (@coord_x, @coord_y) in @coord_widget's
// coordinate space when a stationary Win32 WM_POINTERDOWN hold fires before
// DefWindowProcW synthesizes WM_LBUTTONDOWN. Returns true if handled/already armed.
bool app_grid_trigger_long_press_menu_at (GtkWidget *grid,
                                          GtkWidget *coord_widget,
                                          double coord_x, double coord_y);
bool app_grid_is_drag_pressed_or_active (GtkWidget *grid);
bool app_grid_is_drag_active (GtkWidget *grid);
// Direct C++ touch-drag handoff driven from OverviewView Raw HID / WM_POINTER
// after long-press menu opens (zero fake WM_LBUTTONDOWN or GetKeyState issues).
bool app_grid_touch_drag_begin (GtkWidget *grid, GtkWidget *coord_widget,
                                double start_x, double start_y,
                                double cur_x, double cur_y);
void app_grid_touch_drag_update (GtkWidget *grid, GtkWidget *coord_widget,
                                 double cur_x, double cur_y);
void app_grid_touch_drag_end (GtkWidget *grid, GtkWidget *coord_widget,
                              double cur_x, double cur_y, bool cancel);
void app_grid_reset_stalled_drag_gesture (GtkWidget *grid);
void app_grid_refresh_long_press_suppress_us (GtkWidget *grid);

// 1:1 continuous horizontal page scrubbing via SwipeTracker (#59).
bool app_grid_swipe_begin (GtkWidget *grid, bool is_touchpad,
                           double distance_units, double time_ms);
void app_grid_swipe_update (GtkWidget *grid, double delta_units,
                            double time_ms);
void app_grid_swipe_end (GtkWidget *grid, double time_ms, bool cancelled);
bool app_grid_is_swiping (GtkWidget *grid);

}  // namespace winome
