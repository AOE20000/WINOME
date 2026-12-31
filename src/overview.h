// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// In-host Activities overview window: a borderless GTK4 toplevel covering
// the panel's monitor, z-ordered directly below the panel (layering
// contract: popover > panel > overview > apps > wallpaper). Live window
// previews are DWM thumbnails on child host windows laid out by
// overview-layout.cpp.

#pragma once

#include "swipe-tracker.h"

#include <windows.h>

#include <vector>

namespace winome {

// Create the overview subsystem (once, main thread). @panel_hwnd is the primary
// panel window used as fallback when no per-monitor panel is registered.
void overview_init(HWND panel_hwnd);

// Destroy all managed per-monitor overview views and shared chrome on shutdown.
void overview_shutdown();

// Set the requested target monitor for the next/current overview display.
// Passing nullptr selects the active (pointer/foreground) monitor.
void overview_set_target_monitor(HMONITOR monitor);

// Return the monitor currently hosting (or requested for) the overview.
HMONITOR overview_target_monitor();

// Show/hide on the main thread (idempotent).
void overview_show();
void overview_show_for_monitor(HMONITOR monitor);
void overview_show_all_linked(HMONITOR focus_monitor = nullptr);
void overview_hide();
void overview_hide_for_monitor(HMONITOR monitor);
void overview_hide_all();

// Re-assert the layering contract popover > panel > chrome > overview > apps.
void overview_restack();

// Thread-safe variants, marshaled to the GLib main context.
void overview_show_async();
void overview_hide_async();

// TRUE while any overview window is mapped.
int overview_is_open();

// Per-monitor and aggregate overview open queries (main thread).
bool overview_is_open_for_monitor(HMONITOR monitor);
bool overview_any_open();
bool overview_is_animating();
// True while any overview view is actively animating, swiping, dragging, or
// handling active touch input (deferring heavy theme CSS reloads until idle,
// while still allowing live theme/accent updates when Overview stays open as
// the GNOME home screen).
bool overview_is_busy_for_theme_sync();
// Refresh accent-colored Overview widgets/snapshots (e.g. workspace thumbnail
// active rings) after a live dynamic theme or Windows accent change.
void overview_on_theme_changed();
// True while any overview window is mapped, opening, or animating (including
// the entire close animation until finish_hide() unmaps the window).
bool overview_is_visible();
bool overview_is_visible_for_monitor(HMONITOR monitor);
bool overview_is_hwnd(HWND hwnd);

// Handle GNOME layered Escape dismissal on the active/preferred open monitor
// (popover -> dash/app-grid menu -> search query -> folder/app-grid -> close).
bool overview_handle_escape(HMONITOR preferred_monitor = nullptr);

// Step the active workspace by @delta (-1/+1) on an open Overview view for
// @monitor (0ms live animation + coalesced backend commit). Returns true if an
// open/opening Overview view handled the step.
bool overview_switch_workspace_delta(HMONITOR monitor, int delta);

// Rebuild all currently open overview displays (e.g. after cross-monitor drop,
// workspace mode change, or Shell Primary switch).
void overview_refresh_all_open();

// Refresh plugin search results in any open Overview search view (e.g. when a
// plugin returns async search.results in response to overview.search_changed).
void overview_refresh_search_plugins();

// Global Raw HID Touchscreen listener (HID_USAGE_PAGE_DIGITIZER 0x0D /
// HID_USAGE_DIGITIZER_TOUCH_SCREEN 0x04) attached to the persistent shell
// control HWND so 3-finger / 4-finger / edge touchscreen gestures work both on
// the desktop (Overview closed) and inside Overview (#26).
void overview_touchscreen_attach(HWND ctrl_hwnd);
void overview_touchscreen_set_enabled(bool enabled);
void overview_touchscreen_detach();
bool overview_touchscreen_handle_wm_input(LPARAM lParam);

// 1:1 continuous SwipeTracker entry points for Raw HID touchscreen and
// Precision Touchpad gestures (#59). Must be called on the GTK main thread.
bool overview_swipe_begin(HMONITOR monitor,
                          SwipeOrientation orientation,
                          bool is_touchpad,
                          double distance_units,
                          double initial_delta,
                          double time_ms,
                          bool for_app_grid = false);
void overview_swipe_update(HMONITOR monitor,
                           SwipeOrientation orientation,
                           double delta_units,
                           double time_ms);
void overview_swipe_end(HMONITOR monitor,
                        SwipeOrientation orientation,
                        double time_ms,
                        bool cancelled);

// Activate @target (switching workspace if needed, animating minimized windows
// smoothly to their restored rect, and deferring SW_RESTORE until hide with DWM
// transitions suppressed) and close the overview.
void overview_activate_window_and_close(HWND target,
                                        int desktop_index,
                                        const char *reason);

// Live desktop window drag hooks (called on GTK main thread from WinEvent).
void overview_on_external_window_drag_start(HWND hwnd);
void overview_on_external_window_drag_move(HWND hwnd);
void overview_on_external_window_drag_end(HWND hwnd);

// Number of virtual desktops of the last layout (0 when the virtual
// desktop module is unavailable). The OSD uses it to size its indicator
// row without re-enumerating the COM interface on every poll.
int overview_workspace_count();

// Reload desktop wallpaper texture on WM_SETTINGCHANGE (SPI_SETDESKWALLPAPER).
void overview_invalidate_wallpaper();

// Lightweight delayed consistency check (e.g. after .theme / ImmersiveColorSet
// change) that probes per-desktop/monitor wallpapers off the main thread and
// only reloads/redraws when resolved paths, timestamps, or colors changed.
void overview_validate_wallpaper_async();

// Ultra-lightweight (<0.05ms) stat-only check for silent Windows Slideshow /
// Spotlight wallpaper changes in %APPDATA%\Microsoft\Windows\Themes; triggers
// overview_validate_wallpaper_async() only when file mtime/size actually changed.
void overview_check_wallpaper_files_stat_changed();

// Immediately hide & cloak any OverviewView / DComp wallpaper overlays whose
// monitor has vanished (called synchronously at WM_DISPLAYCHANGE t=0ms so
// Windows cannot relocate a disconnected monitor's Overview onto Monitor 1).
void overview_hide_disconnected_views_now(
    const std::vector<HMONITOR> &live_monitors);

// Reflow overview geometry and window bounds after display/DPI changes.
void overview_reposition();

// Toggle in-host paginated App Grid view inside the open overview.
void overview_toggle_app_grid();

// Ensure App Grid view is opened on @monitor (migrating the main overview
// window onto @monitor when triggered from a Secondary Overview's Dash).
void overview_open_app_grid_on_monitor(HMONITOR monitor);

// Thread-safe double-Win progression: interrupt/advance an opening or open
// WINDOW_PICKER overview into the APP_GRID state.
void overview_shift_to_app_grid_async();
bool overview_can_shift_to_app_grid();

// Discard any saved pre-overview foreground HWND and release foreground lock
// before launching or activating a target outside the overview.
void overview_discard_restore_focus();

// Re-acquire Win32 foreground and restore search-ready keyboard/IME focus
// when an overlaid panel popover or menu closes while overview remains active.
void overview_restore_focus_if_active();

// Trigger immediate App Grid layout + page-0 icon prewarm when app index is
// already populated (e.g. right before startup Overview opens).
void overview_prewarm_app_grid_now();

// Startup readiness helpers so start_in_overview waits for wallpaper decode
// and pre-realizes all connected monitor views before revealing Frame 0.
bool overview_startup_wallpaper_ready();
void overview_prewarm_startup_views_now();

}  // namespace winome
