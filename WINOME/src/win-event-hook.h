// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// WinEventHook that keeps the native Windows UI hidden when Explorer
// recreates it.

#pragma once

#include <windows.h>

#include <cmath>
#include <cwchar>

namespace winome {

// Start the WinEventHook on a background thread with its own message loop.
// Keeps the native taskbar / notification center / XAML flyouts hidden when
// Explorer recreates them.
void start_win_event_hook();
void stop_win_event_hook();

// Pause WinEvent suppression work while the Windows session is locked.
void win_event_hook_set_session_locked(bool locked);

// Restore native Windows 11 shell flyout windows (uncloak top-level XAML
// islands / ShellExperienceHost windows and ensure their child Composition /
// InputSite hosts are visible again without flashing the top-level flyout).
// Safe to call on shutdown, emergency crash restore, and watchdog recovery.
void restore_suppressed_shell_windows();

// Pure helper: identifies Explorer XAML Island child host classes whose
// visibility must never be left SW_HIDE after WINOME exits.
inline bool is_xaml_island_child_class(const wchar_t* cls) {
  if (cls == nullptr)
    return false;
  return _wcsicmp(cls, L"Windows.UI.Composition.DesktopWindowContentBridge") == 0 ||
         _wcsicmp(cls, L"Windows.UI.Input.InputSite.WindowClass") == 0;
}

// Pure geometry helper: returns true when @win_rc matches the compact
// bottom-center Win11 hardware OSD flyout pill on @mon_rc (excluding
// fullscreen Task View and bottom-right Quick Settings / Notification Center).
inline bool is_hardware_osd_flyout_rect(const RECT& win_rc, const RECT& mon_rc) {
  const int mw = mon_rc.right - mon_rc.left;
  const int mh = mon_rc.bottom - mon_rc.top;
  const int ww = win_rc.right - win_rc.left;
  const int wh = win_rc.bottom - win_rc.top;
  if (mw <= 0 || mh <= 0 || ww < 80 || wh < 24)
    return false;
  if (ww > static_cast<int>(mw * 0.45) || wh > static_cast<int>(mh * 0.25))
    return false;
  const double win_cx = 0.5 * (win_rc.left + win_rc.right);
  const double win_cy = 0.5 * (win_rc.top + win_rc.bottom);
  const double mon_cx = 0.5 * (mon_rc.left + mon_rc.right);
  const bool horiz_centered = std::fabs(win_cx - mon_cx) <= mw * 0.15;
  const bool in_lower_half = win_cy >= mon_rc.top + mh * 0.55;
  return horiz_centered && in_lower_half;
}

// Pure geometry helper: returns true for XAML islands that belong to native
// window switching or window snapping (fullscreen Alt-Tab / Task View, or
// half-screen Snap Assist triggered by Win+Left/Right) so they are NOT hidden
// like small volume/brightness OSD or notification/quick-settings flyouts.
inline bool should_preserve_xaml_island_rect(const RECT& win_rc,
                                             const RECT& mon_rc) {
  const int mw = mon_rc.right - mon_rc.left;
  const int mh = mon_rc.bottom - mon_rc.top;
  const int ww = win_rc.right - win_rc.left;
  const int wh = win_rc.bottom - win_rc.top;
  if (mw <= 0 || mh <= 0 || ww <= 0 || wh <= 0)
    return false;

  constexpr int kTolerance = 8;
  const bool covers_monitor =
      win_rc.left <= mon_rc.left + kTolerance &&
      win_rc.top <= mon_rc.top + kTolerance &&
      win_rc.right >= mon_rc.right - kTolerance &&
      win_rc.bottom >= mon_rc.bottom - kTolerance;
  if (covers_monitor)
    return true;

  // Snap Assist fills roughly half the monitor width & most of the workarea
  // height (or vice versa on portrait / top-bottom split). Small OSD pills and
  // narrow notification/quick-settings flyouts are much smaller in at least one
  // dimension.
  const bool half_side_snap =
      ww >= static_cast<int>(mw * 0.42) && wh >= static_cast<int>(mh * 0.60);
  const bool half_vertical_snap =
      ww >= static_cast<int>(mw * 0.60) && wh >= static_cast<int>(mh * 0.42);
  return half_side_snap || half_vertical_snap;
}

}  // namespace winome
