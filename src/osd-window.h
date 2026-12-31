// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Unified GNOME Shell OSD window: merges gnome-shell js/ui/osdWindow.js
// (volume / mute / brightness capsule + BarLevel) and
// js/ui/workspaceSwitcherPopup.js (workspace-switch indicator dots) into one
// shared %osd_panel capsule window that adapts its content, size, timeout, and
// visibility rules by mode.

#pragma once

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace winome {

enum class OsdMode {
  None,
  Media,      // Icon + optional label + BarLevel (1500ms; visible over Overview)
  Workspace,  // Workspace dots (600ms; suppressed when Overview is open)
};

// Upstream gnome-shell timings.
constexpr int kMediaOsdHideTimeoutMs = 1500;       // osdWindow.js HIDE_TIMEOUT
constexpr int kWorkspaceOsdHideTimeoutMs = 600;    // workspaceSwitcherPopup.js DISPLAY_TIMEOUT
constexpr int kOsdFadeTimeMs = 100;                // FADE_TIME / ANIMATION_TIME
constexpr int kOsdLevelAnimTimeMs = 100;           // LEVEL_ANIMATION_TIME

// Compute the physical screen rect for the unified OSD capsule, anchored at
// bottom-center of @monitor_rect and clamped inside it.
inline RECT compute_osd_hwnd_rect(const RECT& monitor_rect,
                                  int logical_w,
                                  int logical_h,
                                  double margin_bottom_logical,
                                  double shadow_pad_logical,
                                  int scale) {
  const int s = std::max(scale, 1);
  const int pw = std::max(logical_w, 1) * s;
  const int ph = std::max(logical_h, 1) * s;
  const int mw = monitor_rect.right - monitor_rect.left;
  const int mh = monitor_rect.bottom - monitor_rect.top;
  if (mw <= 0 || mh <= 0)
    return RECT{0, 0, pw, ph};
  const int margin = static_cast<int>(
      std::max(0.0, margin_bottom_logical - shadow_pad_logical) * s);
  int x = monitor_rect.left + (mw - pw) / 2;
  int y = monitor_rect.bottom - margin - ph;
  x = std::clamp(x, static_cast<int>(monitor_rect.left),
                 std::max(static_cast<int>(monitor_rect.left),
                          static_cast<int>(monitor_rect.right) - pw));
  y = std::clamp(y, static_cast<int>(monitor_rect.top),
                 std::max(static_cast<int>(monitor_rect.top),
                          static_cast<int>(monitor_rect.bottom) - ph));
  return RECT{x, y, x + pw, y + ph};
}

// Backward-compatible alias for existing tests.
inline RECT compute_ws_osd_hwnd_rect(const RECT& monitor_rect,
                                     int logical_w,
                                     int logical_h,
                                     double margin_bottom_logical,
                                     double shadow_pad_logical,
                                     int scale) {
  return compute_osd_hwnd_rect(monitor_rect, logical_w, logical_h,
                               margin_bottom_logical, shadow_pad_logical,
                               scale);
}

// Upstream gnome-shell js/ui/status/volume.js icon selection.
inline const char* osd_volume_icon_name(double level, bool muted) {
  static constexpr const char* kIcons[] = {
      "audio-volume-muted-symbolic",
      "audio-volume-low-symbolic",
      "audio-volume-medium-symbolic",
      "audio-volume-high-symbolic",
      "audio-volume-overamplified-symbolic",
  };
  if (muted || level <= 0.0005)
    return kIcons[0];
  int idx = static_cast<int>(std::ceil(3.0 * level));
  idx = std::clamp(idx, 1, 4);
  return kIcons[idx];
}

// Effective bar level for volume OSD (GNOME shows 0% fill while muted).
inline double osd_effective_volume_level(double level,
                                         bool muted,
                                         double max_level = 1.0) {
  if (muted)
    return 0.0;
  const double cap = std::max(max_level, 1.0);
  return std::clamp(level, 0.0, cap);
}

// Upstream gnome-shell js/ui/barLevel.js active fill endpoint (relative to bar
// left edge): returns 0 when value <= 0, otherwise end-cap center x in
// [radius, width - radius].
inline double osd_bar_fill_end_x(double width,
                                 double height,
                                 double value,
                                 double max_level = 1.0) {
  if (width <= 0.0 || height <= 0.0 || value <= 0.0005)
    return 0.0;
  const double cap = std::max(max_level, 1.0);
  const double clamped = std::clamp(value, 0.0, cap);
  const double radius = std::min(height * 0.5, width * 0.5);
  const double usable = std::max(0.0, width - 2.0 * radius);
  return radius + usable * (clamped / cap);
}

// Suppresses redundant OSD popups while the user is actively adjusting the
// Quick Settings slider/mute button.
inline bool osd_should_suppress_local_write(int64_t now_us,
                                            int64_t last_local_write_us,
                                            int64_t window_us = 600000) {
  if (last_local_write_us <= 0 || now_us < last_local_write_us)
    return false;
  return (now_us - last_local_write_us) < window_us;
}

// Suppresses spontaneous system-worker Volume/Brightness OSD popups during
// shell startup (initial WASAPI/WMI endpoint attach) and briefly after a
// display hot-plug/unplug transition (when removing an HDMI/DP monitor removes
// its audio endpoint and triggers a transient Windows default-device volume
// notification). Explicit user actions (panel scroll/click, hotkeys) bypass
// this helper and still display immediately.
inline bool osd_should_suppress_spontaneous_event(
    int64_t now_us,
    int64_t first_status_us,
    int64_t last_topology_change_us,
    int64_t last_audio_dev_change_us = 0,
    int64_t startup_grace_us = 2500000,
    int64_t topology_grace_us = 2000000,
    int64_t audio_dev_grace_us = 2000000) {
  if (first_status_us <= 0 || now_us < first_status_us ||
      (now_us - first_status_us) < startup_grace_us) {
    return true;
  }
  if (last_topology_change_us > 0 && now_us >= last_topology_change_us &&
      (now_us - last_topology_change_us) < topology_grace_us) {
    return true;
  }
  if (last_audio_dev_change_us > 0 && now_us >= last_audio_dev_change_us &&
      (now_us - last_audio_dev_change_us) < audio_dev_grace_us) {
    return true;
  }
  return false;
}

// Pure decision helper for workspace-switch OSD tracking:
// Updates @tracked_index in place and returns true iff the Workspace OSD
// should be displayed for this transition. Keeping @tracked_index synced to
// @cur while Overview is open (never resetting it to -1) ensures the very
// first workspace switch after closing Overview displays the OSD immediately.
inline bool osd_evaluate_workspace_transition(int* tracked_index,
                                              int count,
                                              int cur,
                                              bool overview_open) {
  if (tracked_index == nullptr || cur < 0)
    return false;
  const int prev = *tracked_index;
  *tracked_index = cur;
  if (count <= 1 || overview_open)
    return false;
  if (prev < 0)
    return false;
  return cur != prev;
}

// Lifecycle (GTK main thread).
void osd_init();
void osd_shutdown();

// Present the unified OSD in Media mode (icon + optional label + BarLevel).
// Pass level < 0 to hide the level bar. Must be called on the GTK main thread.
void osd_show_media(const char* icon_name,
                    const char* label,
                    double level,
                    double max_level = 1.0);

// Convenience helpers for volume / mute / brightness (GTK main thread).
void osd_show_volume(double level, bool muted);
void osd_show_brightness(double level);

// Thread-safe async wrappers marshaling onto the GTK main loop.
void osd_show_volume_async(double level, bool muted);
void osd_show_brightness_async(double level);

// Present the unified OSD in Workspace mode (dots indicator; GTK main thread).
void osd_show_workspace(HMONITOR monitor, int count, int active);

// Immediately dismiss the unified OSD.
void osd_hide();

// Query visibility, active mode, and underlying Win32 HWND (for Z-order).
bool osd_is_visible();
OsdMode osd_active_mode();
void* osd_hwnd();

}  // namespace winome
