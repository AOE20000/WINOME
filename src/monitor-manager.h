// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Multi-monitor enumeration, display/DPI/wallpaper/session event watcher,
// and secondary panel lifecycle manager.

#pragma once

#include "appbar-worker.h"

#include <gtk/gtk.h>
#include <windows.h>

#include <string>
#include <vector>

namespace winome {

struct MonitorDescriptor {
  HMONITOR hmonitor = nullptr;
  RECT monitor_rect{};
  RECT work_rect{};
  UINT dpi_x = 96;
  UINT dpi_y = 96;
  double refresh_hz = 60.0;
  bool is_primary = false;
  std::wstring device_name;
};

struct MonitorRuntimeCallbacks {
  int (*panel_height)() = nullptr;
  GtkWidget* (*create_secondary_panel)() = nullptr;
  void (*register_panel)(HWND hwnd) = nullptr;
  void (*unregister_panel)(HWND hwnd) = nullptr;
  bool (*is_panel_hidden_for_monitor)(HMONITOR mon) = nullptr;
  bool (*has_background_fullscreen_for_monitor)(HMONITOR mon) = nullptr;
  void (*refit_windows_for_monitor)(HMONITOR mon, const RECT* prev_work) = nullptr;
  void (*pin_window)(HWND hwnd) = nullptr;
  void (*on_session_lock_changed)(bool locked) = nullptr;
  void (*on_display_changed)(const RECT& primary_monitor_rect) = nullptr;
  void (*on_wallpaper_changed)() = nullptr;
  void (*on_theme_changed)() = nullptr;
  void (*on_workarea_changed)() = nullptr;
  void (*on_power_resume_or_unlock)() = nullptr;
  int (*workarea_coalesce_delay_ms)() = nullptr;
  void (*on_shell_primary_changed)(HMONITOR new_primary) = nullptr;
  void (*on_os_primary_display_changed)() = nullptr;
  void (*on_os_primary_settle)() = nullptr;
  void (*on_topology_pre_hide_disconnected)(
      const std::vector<HMONITOR>& live_monitors) = nullptr;
};

struct DisplayPositionSpec {
  std::wstring device_name;
  LONG x = 0;
  LONG y = 0;
  LONG width = 0;
  LONG height = 0;
  bool is_primary = false;
};

// Pure helper (unit-tested in winome-tests): shift all display coordinates so
// @new_primary_device moves to (0, 0) while preserving exact relative monitor
// geometry. Returns false if @new_primary_device is not found.
inline bool compute_os_primary_display_positions(
    std::vector<DisplayPositionSpec>* displays,
    const std::wstring& new_primary_device) {
  if (displays == nullptr || displays->empty() || new_primary_device.empty())
    return false;
  size_t target_idx = displays->size();
  for (size_t i = 0; i < displays->size(); ++i) {
    if (_wcsicmp((*displays)[i].device_name.c_str(),
                 new_primary_device.c_str()) == 0) {
      target_idx = i;
      break;
    }
  }
  if (target_idx >= displays->size())
    return false;
  const LONG dx = (*displays)[target_idx].x;
  const LONG dy = (*displays)[target_idx].y;
  for (size_t i = 0; i < displays->size(); ++i) {
    (*displays)[i].x -= dx;
    (*displays)[i].y -= dy;
    (*displays)[i].is_primary = (i == target_idx);
  }
  return true;
}

// Enumerate active display monitors (primary monitor sorted first).
std::vector<MonitorDescriptor> enumerate_monitors();

// Query active vertical refresh rate (Hz) for @mon (exact CCD rational rate
// via QueryDisplayConfig when available, falling back to EnumDisplaySettingsExW
// and finally 60.0 Hz).
double monitor_manager_refresh_rate_hz(HMONITOR mon);

// Compute monitor work area with the top panel strip reserved.
RECT compute_panel_work_area(const RECT& monitor_rect, int panel_height);

// Compare two monitor topologies for geometry/DPI/primary changes.
bool same_monitor_topology(const std::vector<MonitorDescriptor>& a,
                           const std::vector<MonitorDescriptor>& b);

// Pure helper (unit-tested in winome-tests): returns true when two consecutive
// topology probes (monitor handles, device names, geometry, DPI, refresh rate,
// primary flags, and tablet/slate mode) are identical, signaling that a
// hot-plug / display-change transition has settled.
inline bool monitor_topology_converged(
    const std::vector<MonitorDescriptor>& a,
    const std::vector<MonitorDescriptor>& b,
    bool tablet_a,
    bool tablet_b) {
  if (tablet_a != tablet_b || a.size() != b.size())
    return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].hmonitor != b[i].hmonitor ||
        a[i].is_primary != b[i].is_primary ||
        a[i].dpi_x != b[i].dpi_x || a[i].dpi_y != b[i].dpi_y ||
        a[i].device_name != b[i].device_name ||
        a[i].monitor_rect.left != b[i].monitor_rect.left ||
        a[i].monitor_rect.top != b[i].monitor_rect.top ||
        a[i].monitor_rect.right != b[i].monitor_rect.right ||
        a[i].monitor_rect.bottom != b[i].monitor_rect.bottom) {
      return false;
    }
  }
  return true;
}

// Monotonic display-topology generation counter (bumped immediately on
// WM_DISPLAYCHANGE, WM_DPICHANGED, tablet-mode switches, and OS primary shifts)
// so in-flight async wallpaper/probe tasks from a stale topology can be dropped.
uint64_t monitor_manager_topology_generation();

// Monotonic timestamp (g_get_monotonic_time() microseconds) of the most recent
// display topology transition (0 if none since startup). Used to suppress
// spurious HDMI/DP audio endpoint volume OSDs during monitor hot-unplug.
int64_t monitor_manager_last_topology_change_us();

// Notify the monitor manager that a visible shell HWND received WM_DPICHANGED
// (bumping topology generation and arming the convergence settler).
void monitor_manager_notify_dpi_changed();

// Pure helper: find index of monitor containing (x, y), or -1 if none.
inline int select_monitor_index_for_point(const std::vector<RECT>& rects,
                                          int x,
                                          int y) {
  for (size_t i = 0; i < rects.size(); ++i) {
    const RECT& r = rects[i];
    if (x >= r.left && x < r.right && y >= r.top && y < r.bottom)
      return static_cast<int>(i);
  }
  return -1;
}

// Pure helper: compute popover top-left inside a target monitor's coordinates
// (supports negative or extended positive virtual-screen offsets).
inline POINT clamp_popover_origin_to_monitor(const RECT& mon_rect,
                                             int panel_bottom,
                                             const RECT& anchor_rect,
                                             int width,
                                             int height,
                                             bool centered,
                                             int top_gap,
                                             int side_gap,
                                             int screen_gap) {
  const int raw_x = centered
                        ? ((anchor_rect.left + anchor_rect.right) / 2 - width / 2)
                        : (mon_rect.right - width - side_gap);
  const int raw_y = panel_bottom + top_gap;

  const int x_min = mon_rect.left + screen_gap;
  const int x_max = (mon_rect.right - width - screen_gap > x_min)
                        ? (mon_rect.right - width - screen_gap)
                        : x_min;
  const int y_min = panel_bottom + top_gap;
  const int y_max = (mon_rect.bottom - height - screen_gap > y_min)
                        ? (mon_rect.bottom - height - screen_gap)
                        : y_min;

  POINT out{};
  out.x = raw_x < x_min ? x_min : (raw_x > x_max ? x_max : raw_x);
  out.y = raw_y < y_min ? y_min : (raw_y > y_max ? y_max : raw_y);
  return out;
}

// Pure gate deciding when a DWM-cloaked panel popover (Quick Settings,
// Notification Center / Date Menu, Tray) is ready to uncloak after opening:
// waits until BOTH Frame 0 has painted (after-paint) AND post-map raise/sync
// has finished, or until the safety fallback timer elapses.
inline bool should_complete_popover_open_uncloak(bool pending_uncloak,
                                                 bool frame_painted,
                                                 bool raise_done,
                                                 bool fallback_timed_out) {
  if (!pending_uncloak)
    return false;
  if (fallback_timed_out)
    return true;
  return frame_painted && raise_done;
}

// Pure 2-phase popover uncloak gate: after Frame 0 overwrites any stale
// pre-hide opacity=1.0 swapchain buffer with transparent 0.0 while cloaked
// (and final size + foreground focus are applied), keep the HWND cloaked for
// one more painted frame so DWM flips Frame 0 cleanly and reveals Frame 1 of
// the fade-in with zero bright flash.
inline bool should_uncloak_popover_after_fade_frame(bool pending_fade_uncloak,
                                                    bool cloaked_for_open,
                                                    bool fallback_timed_out) {
  if (!pending_fade_uncloak)
    return false;
  return cloaked_for_open || fallback_timed_out;
}

// Pure helper for popover WM_WINDOWPOSCHANGING: while a popover is open (and
// not fading out), pin GDK's deferred map/resize requests to the anchor-derived
// target rect so the window never flashes at GTK's default position or stale
// pre-collapse drawer size.
inline bool clamp_popover_windowpos(bool open,
                                    bool fading_out,
                                    bool has_want_pos,
                                    int want_x,
                                    int want_y,
                                    int want_w,
                                    int want_h,
                                    bool cloaked_for_open,
                                    WINDOWPOS* wp) {
  if (!open || fading_out || !has_want_pos || want_w <= 0 || want_h <= 0 ||
      wp == nullptr) {
    return false;
  }
  if ((wp->flags & SWP_HIDEWINDOW) != 0)
    return false;

  bool clamped = false;
  if (cloaked_for_open || (wp->flags & SWP_NOMOVE) == 0) {
    wp->x = want_x;
    wp->y = want_y;
    wp->flags &= ~SWP_NOMOVE;
    clamped = true;
  }
  if (cloaked_for_open || (wp->flags & SWP_NOSIZE) == 0) {
    wp->cx = want_w;
    wp->cy = want_h;
    wp->flags &= ~SWP_NOSIZE;
    clamped = true;
  }
  return clamped;
}

// Pure helper: center a dialog/overlay inside a monitor work area or bounds.
inline POINT center_rect_in_bounds(const RECT& bounds,
                                   int width,
                                   int height,
                                   double y_fraction = 0.5) {
  const int bw = bounds.right - bounds.left;
  const int bh = bounds.bottom - bounds.top;
  POINT out{};
  out.x = bounds.left + (bw - width) / 2;
  out.y = bounds.top + static_cast<int>((bh - height) * y_fraction);
  return out;
}

// Windows OS physical primary monitor handle (MONITORINFOF_PRIMARY, origin 0,0).
HMONITOR monitor_manager_os_primary_monitor();

// WINOME Shell Primary monitor handle (defaults to OS primary; may be promoted
// to any connected monitor via monitor_manager_set_shell_primary_monitor(), and
// automatically falls back to OS primary if disconnected).
HMONITOR monitor_manager_primary_monitor();

// True if @mon is currently WINOME's active Shell Primary monitor.
bool monitor_manager_is_shell_primary(HMONITOR mon);

// Promote @mon to WINOME's Shell Primary monitor. When @allow_os_sync is true
// and config.sync_windows_primary_display is enabled, also promotes @mon to the
// Windows OS primary display with compatibility recovery.
bool monitor_manager_set_shell_primary_monitor(HMONITOR mon,
                                               bool allow_os_sync = true);

// Active monitor handle (GNOME layoutManager.currentMonitor: pointer monitor,
// falling back to foreground window monitor, then primary monitor).
HMONITOR monitor_manager_active_monitor();

// Active monitor work area (falls back to SPI_GETWORKAREA if unavailable).
RECT monitor_manager_active_workarea();

// Panel HWND (primary or secondary) hosted on @mon, or nullptr if none.
HWND monitor_manager_panel_for_monitor(HMONITOR mon);

// True if @hwnd is the primary or any managed secondary panel window.
bool monitor_manager_is_panel_hwnd(HWND hwnd);

// Pure helper: center a newly launched window onto @dst_work while preserving
// its intended size (clamped to @dst_work). Used by winome-tests.
inline RECT compute_launched_window_rect(const RECT& src_rect,
                                         const RECT& dst_work) {
  const int work_w =
      (dst_work.right > dst_work.left) ? (dst_work.right - dst_work.left) : 800;
  const int work_h =
      (dst_work.bottom > dst_work.top) ? (dst_work.bottom - dst_work.top) : 600;
  int w = src_rect.right - src_rect.left;
  int h = src_rect.bottom - src_rect.top;
  if (w <= 0)
    w = (work_w * 3) / 4;
  if (h <= 0)
    h = (work_h * 3) / 4;
  if (w > work_w)
    w = work_w;
  if (h > work_h)
    h = work_h;
  RECT out{};
  out.left = dst_work.left + (work_w - w) / 2;
  out.top = dst_work.top + (work_h - h) / 2;
  out.right = out.left + w;
  out.bottom = out.top + h;
  return out;
}

// Pure decision struct and helper for multi-monitor launch & tray-activation
// window relocation (#63).
struct LaunchWatchCandidate {
  HWND hwnd = nullptr;
  DWORD pid = 0;
  bool in_baseline = false;
  bool is_foreground = false;
};

// Choose which manageable window (if any) should be relocated to the target
// monitor:
//   1. Always prefer newly visible / freshly restored windows (!in_baseline),
//      prioritizing foreground + preferred_pid matches.
//   2. When @allow_existing_foreground is true (e.g. left-clicking a tray icon
//      whose main window was already visible on another monitor), also accept
//      an existing window that just took foreground (hwnd != initial_foreground)
//      if it belongs to @preferred_pid — or (when preferred_pid == 0 and
//      @allow_unknown_pid_existing is true) during the brief post-click window
//      while the cursor remains on the target monitor.
inline HWND pick_launched_window_candidate(
    const std::vector<LaunchWatchCandidate>& visible_windows,
    HWND initial_foreground,
    DWORD preferred_pid,
    bool allow_existing_foreground,
    bool allow_unknown_pid_existing = false) {
  HWND best_new_fg_pid = nullptr;
  HWND best_new_pid = nullptr;
  HWND best_new_fg = nullptr;
  HWND best_new_any = nullptr;

  for (const auto& c : visible_windows) {
    if (c.hwnd == nullptr || c.in_baseline)
      continue;
    const bool pid_match = (preferred_pid != 0 && c.pid == preferred_pid);
    if (c.is_foreground && pid_match && best_new_fg_pid == nullptr)
      best_new_fg_pid = c.hwnd;
    else if (pid_match && best_new_pid == nullptr)
      best_new_pid = c.hwnd;
    else if (c.is_foreground && best_new_fg == nullptr)
      best_new_fg = c.hwnd;
    else if (best_new_any == nullptr)
      best_new_any = c.hwnd;
  }

  if (best_new_fg_pid != nullptr)
    return best_new_fg_pid;
  if (best_new_pid != nullptr)
    return best_new_pid;
  if (best_new_fg != nullptr)
    return best_new_fg;
  if (best_new_any != nullptr)
    return best_new_any;

  if (!allow_existing_foreground)
    return nullptr;

  for (const auto& c : visible_windows) {
    if (c.hwnd == nullptr || !c.is_foreground || c.hwnd == initial_foreground)
      continue;
    if (preferred_pid != 0) {
      if (c.pid == preferred_pid)
        return c.hwnd;
    } else if (allow_unknown_pid_existing) {
      return c.hwnd;
    }
  }
  return nullptr;
}

// Resolve the HMONITOR containing @widget (falls back to active monitor).
HMONITOR monitor_manager_monitor_for_widget(GtkWidget* widget);

// Watch briefly for a newly opened app window and relocate it to @target_monitor
// if the OS/app placed its initial window on another display.
void watch_launched_window_for_monitor(HMONITOR target_monitor);

// Extended monitor relocation watch for tray / background-app activations (#63):
// handles hidden->shown, minimized->restored, and (when @allow_existing_foreground
// is true) already-visible windows raised to foreground from another monitor.
void watch_window_activation_for_monitor(HMONITOR target_monitor,
                                         DWORD preferred_pid = 0,
                                         bool allow_existing_foreground = false,
                                         int timeout_ms = 5000);

// Start display/DPI/wallpaper/session watcher and secondary panels.
void monitor_manager_init(HWND primary_panel_hwnd,
                          const MonitorRuntimeCallbacks& callbacks);

// Re-sync primary & secondary panel placements with current displays/config.
void monitor_manager_sync();

// Reserve top-panel work area on all active visible secondary panel monitors.
// If any secondary monitor deferred due to rehide contention or backoff,
// writes the earliest retry delay (ms) to @out_retry_delay_ms when non-null.
void monitor_manager_apply_secondary_workareas(int* out_retry_delay_ms = nullptr);

// Active secondary monitor top-bar AppBar reservation targets (empty when
// multi_monitor_panels is disabled or no secondary monitors exist).
std::vector<AppBarBandTarget> monitor_manager_secondary_appbar_targets();

// Returns true when any active visible secondary monitor's rcWork differs from
// its expected top-panel reserved strip.
bool monitor_manager_any_secondary_workarea_drifted();

// Resolve effective vertical DPI (96, 120, 144, 192...) for @mon.
UINT monitor_manager_dpi_for_monitor(HMONITOR mon);

// Resolve physical pixel height for a top panel on @mon given @logical_h.
int monitor_manager_panel_physical_height(HMONITOR mon, int logical_h);

// Windows display orientation matching DMDO_DEFAULT / DMDO_90 / DMDO_180 / DMDO_270 (#26).
enum class DisplayRotation : uint32_t {
  Deg0 = 0,
  Deg90 = 1,
  Deg180 = 2,
  Deg270 = 3,
};

inline bool is_portrait_display_rotation(DisplayRotation rot) {
  return rot == DisplayRotation::Deg90 || rot == DisplayRotation::Deg270;
}

inline DisplayRotation next_display_rotation_clockwise(DisplayRotation cur) {
  switch (cur) {
    case DisplayRotation::Deg0:
      return DisplayRotation::Deg90;
    case DisplayRotation::Deg90:
      return DisplayRotation::Deg180;
    case DisplayRotation::Deg180:
      return DisplayRotation::Deg270;
    case DisplayRotation::Deg270:
      return DisplayRotation::Deg0;
  }
  return DisplayRotation::Deg0;
}

// Pure Win32 ChangeDisplaySettingsExW dimension helper: swaps dmPelsWidth and
// dmPelsHeight whenever crossing between landscape (0/180) and portrait (90/270).
inline void compute_rotated_display_mode(DWORD cur_w,
                                         DWORD cur_h,
                                         DisplayRotation cur_rot,
                                         DisplayRotation target_rot,
                                         DWORD* out_w,
                                         DWORD* out_h) {
  const bool swap =
      (is_portrait_display_rotation(cur_rot) !=
       is_portrait_display_rotation(target_rot));
  if (out_w != nullptr)
    *out_w = swap ? cur_h : cur_w;
  if (out_h != nullptr)
    *out_h = swap ? cur_w : cur_h;
}

inline const char* display_rotation_label(DisplayRotation rot, bool zh) {
  switch (rot) {
    case DisplayRotation::Deg0:
      return zh ? "横向" : "Landscape";
    case DisplayRotation::Deg90:
      return zh ? "竖向 (90°)" : "Portrait (90°)";
    case DisplayRotation::Deg180:
      return zh ? "横向翻转" : "Landscape (180°)";
    case DisplayRotation::Deg270:
      return zh ? "竖向 (270°)" : "Portrait (270°)";
  }
  return zh ? "横向" : "Landscape";
}

// Query or switch the live Windows display orientation for @mon (one-click
// per-monitor rotation via ChangeDisplaySettingsExW, #26).
DisplayRotation monitor_manager_get_display_rotation(HMONITOR mon);
bool monitor_manager_set_display_rotation(HMONITOR mon,
                                          DisplayRotation target_rot);
bool monitor_manager_rotate_display_clockwise(HMONITOR mon);

// Reset per-secondary-monitor workarea backoff guards on topology/Explorer reset.
void monitor_manager_reset_secondary_workarea_guards();

// Full monitor RECTs of secondary monitors whose work area WINOME reserved
// (used by recovery.dat and clean/crash shutdown restoration).
std::vector<RECT> monitor_manager_secondary_workarea_rects();

// Destroy secondary panels, unhook session notifications, and close watcher.
void monitor_manager_shutdown();

}  // namespace winome
