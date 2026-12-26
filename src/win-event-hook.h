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

// Temporarily allow native Windows Control Center / Cast (Win+K) / Project
// (Win+P) / Quick Settings (Win+A) flyouts to display without suppression.
void win_event_hook_allow_native_flyout(DWORD duration_ms = 10000);
bool win_event_hook_is_native_flyout_allowed();

// Briefly suppress Windows 11 native Task View (MultitaskingViewFrame /
// fullscreen Explorer XamlExplorerHostIslandWindow) right after WINOME handles
// a 3-finger touchscreen swipe-up so native Task View doesn't hijack it (#60).
void win_event_hook_suppress_native_taskview(DWORD duration_ms = 900);
bool win_event_hook_is_taskview_suppressed();
void win_event_hook_uncloak_suppressed_taskview();

// Pure helper: returns true for Win10/11 native Task View class/title pairs.
inline bool is_native_task_view_class_or_title(const wchar_t* cls,
                                               const wchar_t* title) {
  if (cls == nullptr || cls[0] == L'\0')
    return false;
  if (_wcsicmp(cls, L"MultitaskingViewFrame") == 0)
    return true;
  if (_wcsicmp(cls, L"XamlExplorerHostIslandWindow") == 0 ||
      _wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0) {
    if (title != nullptr && title[0] != L'\0') {
      if (_wcsicmp(title, L"Task View") == 0 ||
          _wcsicmp(title, L"任务视图") == 0 ||
          _wcsicmp(title, L"Multitasking View") == 0) {
        return true;
      }
    }
  }
  return false;
}

// Trigger a brief high-priority hardware OSD suppression burst on the WinEvent
// hook thread (non-blocking). Called when WINOME displays its own volume or
// brightness OSD so rapid F7/F8/F2 key repeats cannot flash Explorer's
// singleton Win11 XamlExplorerHostIslandWindow pill.
void win_event_hook_suppress_hardware_osd_burst();

// Pure helper: identifies ShellExperienceHost CoreWindow titles that belong
// specifically to native notifications / Action Center (which WINOME replaces),
// while returning false for Cast / Connect / Project / Wireless Display so
// Win+K and Win+P are never suppressed.
inline bool is_suppressed_shell_experience_title(const wchar_t* title) {
  if (title == nullptr || title[0] == L'\0')
    return false;
  auto contains_ci = [](const wchar_t* hay, const wchar_t* needle) {
    const size_t nlen = wcslen(needle);
    if (nlen == 0)
      return true;
    for (const wchar_t* p = hay; *p != L'\0'; ++p) {
      if (_wcsnicmp(p, needle, nlen) == 0)
        return true;
    }
    return false;
  };
  // Never suppress Cast / Connect / Project / Wireless Display flyouts.
  if (contains_ci(title, L"Cast") || contains_ci(title, L"Connect") ||
      contains_ci(title, L"Project") || contains_ci(title, L"投放") ||
      contains_ci(title, L"连接") || contains_ci(title, L"投影") ||
      contains_ci(title, L"无线显示器")) {
    return false;
  }
  return contains_ci(title, L"New notification") ||
         contains_ci(title, L"新通知") ||
         contains_ci(title, L"Notification Center") ||
         contains_ci(title, L"通知中心") ||
         contains_ci(title, L"Action Center") ||
         contains_ci(title, L"操作中心") ||
         contains_ci(title, L"ToastNotification");
}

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

// Pure geometry helper: returns true when @win_rc has been parked off-screen
// by WINOME's hardware OSD suppression (so rapid key repeats cannot flash it
// onto any monitor).
inline bool is_offscreen_parked_rect(const RECT& win_rc) {
  return win_rc.left <= -16000 || win_rc.top <= -16000;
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

  // Never preserve compact bottom-center hardware OSD pills (volume/brightness).
  if (is_hardware_osd_flyout_rect(win_rc, mon_rc))
    return false;

  // Snap Assist overlays:
  //   - Half-screen or 3-column vertical split (>= 28% width & >= 42% height)
  //   - Quarter-screen or horizontal split (>= 42% width & >= 38% height)
  // Narrow bottom-right Quick Settings / Notification flyouts (~360-380px on
  // 1920px = ~20% width) remain below 28% and stay suppressed unless explicitly
  // allowed via win_event_hook_allow_native_flyout().
  const bool side_or_three_col_snap =
      ww >= static_cast<int>(mw * 0.28) && wh >= static_cast<int>(mh * 0.42);
  const bool quarter_or_horiz_snap =
      ww >= static_cast<int>(mw * 0.42) && wh >= static_cast<int>(mh * 0.38);
  return side_or_three_col_snap || quarter_or_horiz_snap;
}

}  // namespace winome
