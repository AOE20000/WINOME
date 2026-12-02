// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Port of gnome-shell js/ui/osdWindow.js + js/ui/barLevel.js +
// data/theme/gnome-shell-sass/widgets/_osd.scss:
// Capsule OSD anchored at bottom-center of the active monitor for hardware /
// hotkey volume, mute, and display brightness changes.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace winome {

// Upstream gnome-shell js/ui/osdWindow.js timings.
constexpr int kMediaOsdHideTimeoutMs = 1500;       // HIDE_TIMEOUT
constexpr int kMediaOsdFadeTimeMs = 100;           // FADE_TIME
constexpr int kMediaOsdLevelAnimTimeMs = 100;      // LEVEL_ANIMATION_TIME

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

// Pure decision helper for Win11 hardware OSD flyout boundary fallback:
// On ACPI EC laptops, WmiMonitorBrightnessEvent does not fire when pressing
// Fn+Brightness at 0% or 100%, while Explorer still attempts to show its
// bottom-center hardware OSD flyout. Only fall back to brightness OSD when
// brightness is at a 0%/100% boundary and no volume/brightness/airplane or
// workspace-switch/shell-hotkey event already explained the flyout.
inline bool osd_should_show_boundary_brightness_fallback(
    bool bright_ok,
    double bright,
    bool recent_vol_activity,
    bool recent_bright_osd,
    bool recent_air_change,
    bool recent_ws_or_shell_activity) {
  if (!bright_ok || recent_vol_activity || recent_bright_osd ||
      recent_air_change || recent_ws_or_shell_activity)
    return false;
  return (bright <= 0.015) || (bright >= 0.985);
}

// Initialize / shut down the Media OSD window (must be called on GTK main thread).
void media_osd_init();
void media_osd_shutdown();

// Show the GNOME OSD capsule with an explicit symbolic icon, optional label,
// and level in [0, max_level] (pass level < 0 to hide the level bar).
// Must be called on the GTK main thread.
void media_osd_show(const char* icon_name,
                    const char* label,
                    double level,
                    double max_level = 1.0);

// Convenience helpers matching GNOME Shell's volume/mute & brightness OSDs.
void media_osd_show_volume(double level, bool muted);
void media_osd_show_brightness(double level);

// Thread-safe async wrappers that marshal onto the GTK main loop.
void media_osd_show_volume_async(double level, bool muted);
void media_osd_show_brightness_async(double level);

// Immediately dismiss the Media OSD (used for mutual exclusion with ws-osd).
void media_osd_hide();

// Query whether the Media OSD is currently visible (for diagnostics/IPC).
bool media_osd_is_visible();

}  // namespace winome
