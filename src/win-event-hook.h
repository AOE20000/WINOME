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

// Briefly suppress Windows 10/11 native screen-edge touch popups (Start Menu,
// Search, Widgets Board, Notification/Control Center, Taskbar, Overflow, Task
// View) during WINOME full-screen edge/bezel touch gestures. Automatically
// uncloaks any suppressed windows when the window expires or WINOME exits.
void win_event_hook_suppress_edge_shell_popups(DWORD duration_ms = 1600);
bool win_event_hook_is_edge_shell_suppressed();
void win_event_hook_remember_cloaked_edge_popup(HWND hwnd);
bool win_event_hook_has_uncloaked_edge_popup();
void win_event_hook_uncloak_suppressed_edge_popups();

// Pure helper: returns true for Windows 10/11 AppContainer / UWP shell flyout
// host processes (Start Menu, Search, Quick Settings / Notification Center,
// Widgets) whose Windows.UI.Core.CoreWindow instances live in immersive Z-bands
// skipped by EnumWindows() and must never be left SW_HIDE or DWM_CLOAKED_APP
// when WINOME exits.
inline bool is_uwp_shell_flyout_process(const wchar_t* exe_name) {
  if (exe_name == nullptr || exe_name[0] == L'\0')
    return false;
  return _wcsicmp(exe_name, L"StartMenuExperienceHost.exe") == 0 ||
         _wcsicmp(exe_name, L"SearchHost.exe") == 0 ||
         _wcsicmp(exe_name, L"SearchApp.exe") == 0 ||
         _wcsicmp(exe_name, L"ShellExperienceHost.exe") == 0 ||
         _wcsicmp(exe_name, L"Widgets.exe") == 0 ||
         _wcsicmp(exe_name, L"WidgetService.exe") == 0 ||
         _wcsicmp(exe_name, L"WebExperienceHost.exe") == 0;
}

struct UwpShellWindowRestorePlan {
  bool clear_app_cloak = false;
  bool clear_empty_region = false;
  bool restore_ws_visible = false;
};

// Pure helper: decides how restore_suppressed_shell_windows() should repair a
// UWP shell flyout window on exit/recovery without flashing it visibly on
// screen.
// - DWM_CLOAKED_APP (0x1): always cleared regardless of WS_VISIBLE.
// - Empty 0x0 GDI region: always cleared.
// - WS_VISIBLE == FALSE on a CoreWindow that is still DWM_CLOAKED_SHELL (0x2)
//   and larger than a 1x1 dummy host: silently re-enable WS_VISIBLE via
//   SW_SHOWNOACTIVATE while DWM_CLOAKED_SHELL keeps it hidden, so Start Menu /
//   Search / Notifications render immediately the next time Windows uncloaks
//   DWM_CLOAKED_SHELL.
inline UwpShellWindowRestorePlan compute_uwp_shell_window_restore_plan(
    bool is_shell_flyout_proc,
    bool is_core_window,
    bool is_visible,
    DWORD cloaked_flags,
    bool has_empty_region,
    int rect_w,
    int rect_h) {
  UwpShellWindowRestorePlan plan{};
  if (!is_shell_flyout_proc)
    return plan;
  constexpr DWORD kDwmCloakedApp = 0x1u;
  constexpr DWORD kDwmCloakedShell = 0x2u;
  plan.clear_app_cloak = (cloaked_flags & kDwmCloakedApp) != 0;
  plan.clear_empty_region = has_empty_region;
  const bool non_dummy_rect = (rect_w > 1 || rect_h > 1);
  if (is_core_window && !is_visible &&
      (cloaked_flags & kDwmCloakedShell) != 0 && non_dummy_rect) {
    plan.restore_ws_visible = true;
  }
  return plan;
}

// Pure helper: returns true for Windows native shell popups that can be
// accidentally woken by single-finger bezel/edge touch swipes (bottom ->
// Start/Search/Taskbar/Overflow, left -> Widgets, right -> Action/Control
// Center, 3-finger -> Task View), while never matching user Cast/Connect/
// Project flyouts or normal application windows.
inline bool is_native_edge_popup_process_or_class(const wchar_t* exe_name,
                                                  const wchar_t* cls,
                                                  const wchar_t* title) {
  auto eq_ci = [](const wchar_t* a, const wchar_t* b) {
    return a != nullptr && b != nullptr && _wcsicmp(a, b) == 0;
  };
  auto contains_ci = [](const wchar_t* hay, const wchar_t* needle) {
    if (hay == nullptr || needle == nullptr)
      return false;
    const size_t nlen = wcslen(needle);
    if (nlen == 0)
      return true;
    for (const wchar_t* p = hay; *p != L'\0'; ++p) {
      if (_wcsnicmp(p, needle, nlen) == 0)
        return true;
    }
    return false;
  };

  // Never suppress user Cast / Connect / Project / Wireless Display flyouts.
  if (title != nullptr && title[0] != L'\0' &&
      (contains_ci(title, L"Cast") || contains_ci(title, L"Connect") ||
       contains_ci(title, L"Project") || contains_ci(title, L"投放") ||
       contains_ci(title, L"连接") || contains_ci(title, L"投影") ||
       contains_ci(title, L"无线显示器"))) {
    return false;
  }

  if (eq_ci(cls, L"MultitaskingViewFrame") ||
      eq_ci(cls, L"TopLevelWindowForOverflowXamlIsland") ||
      eq_ci(cls, L"NotifyIconOverflowWindow")) {
    return true;
  }

  if (eq_ci(exe_name, L"StartMenuExperienceHost.exe") ||
      eq_ci(exe_name, L"SearchHost.exe") ||
      eq_ci(exe_name, L"SearchApp.exe") ||
      eq_ci(exe_name, L"Widgets.exe") ||
      eq_ci(exe_name, L"WidgetService.exe") ||
      eq_ci(exe_name, L"WebExperienceHost.exe")) {
    return eq_ci(cls, L"Windows.UI.Core.CoreWindow") ||
           eq_ci(cls, L"XamlExplorerHostIslandWindow") ||
           eq_ci(cls, L"WinUIDesktopWin32WindowClass") ||
           eq_ci(cls, L"ApplicationFrameWindow");
  }

  if (eq_ci(exe_name, L"ShellExperienceHost.exe")) {
    return eq_ci(cls, L"Windows.UI.Core.CoreWindow") ||
           eq_ci(cls, L"XamlExplorerHostIslandWindow");
  }

  if (eq_ci(cls, L"Windows.UI.Core.CoreWindow") && title != nullptr &&
      (eq_ci(title, L"Start") || eq_ci(title, L"开始") ||
       eq_ci(title, L"Search") || eq_ci(title, L"搜索") ||
       eq_ci(title, L"Widgets") || eq_ci(title, L"小组件") ||
       contains_ci(title, L"Quick settings") ||
       contains_ci(title, L"快速设置") ||
       contains_ci(title, L"Control Center") ||
       contains_ci(title, L"控制中心") ||
       contains_ci(title, L"Notification Center") ||
       contains_ci(title, L"通知中心") ||
       contains_ci(title, L"Action Center") ||
       contains_ci(title, L"操作中心"))) {
    return true;
  }

  return false;
}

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

// Toggle whether Windows 11's top-center Snap Layouts drop bar (shown when
// dragging a window to the top edge of a monitor) is preserved.
void win_event_hook_set_allow_snap_layouts_bar(bool allow);
bool win_event_hook_get_allow_snap_layouts_bar();

// Trigger a brief high-priority hardware OSD suppression burst on the WinEvent
// hook thread (non-blocking). Called when WINOME displays its own volume or
// brightness OSD so rapid F7/F8/F2 key repeats cannot flash Explorer's
// singleton Win11 XamlExplorerHostIslandWindow pill.
void win_event_hook_suppress_hardware_osd_burst();

// Pure helper: identifies ShellExperienceHost CoreWindow titles belonging
// specifically to passive native toast notification banners (which never take
// focus and require empty region + SW_HIDE suppression while WINOME runs,
// cleanly restored on WINOME exit).
inline bool is_native_toast_notification_title(const wchar_t* title) {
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
  return contains_ci(title, L"New notification") ||
         contains_ci(title, L"新通知") ||
         contains_ci(title, L"ToastNotification");
}

// Pure helper: identifies ShellExperienceHost CoreWindow titles that belong
// specifically to native notifications / Action Center (which WINOME replaces),
// while returning false for Cast / Connect / Project / Wireless Display so
// Win+K and Win+P are never suppressed.
inline bool is_suppressed_shell_experience_title(const wchar_t* title) {
  if (title == nullptr || title[0] == L'\0')
    return false;
  if (is_native_toast_notification_title(title))
    return true;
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
  return contains_ci(title, L"Notification Center") ||
         contains_ci(title, L"通知中心") ||
         contains_ci(title, L"Action Center") ||
         contains_ci(title, L"操作中心") ||
         contains_ci(title, L"Quick settings") ||
         contains_ci(title, L"快速设置") ||
         contains_ci(title, L"Control Center") ||
         contains_ci(title, L"控制中心");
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

// Pure geometry helper: returns true when @win_rc matches Windows 11's
// top-center Snap Layouts drag bar (collapsed trigger pill, expanded layout
// picker drop-down, full-width transparent XAML host strip, or top-edge
// slide-in animation frame). Strictly disjoint from bottom-center hardware OSD
// (win_cy >= 0.55) and bottom-right Quick Settings / Notification flyouts.
inline bool is_top_snap_layout_bar_rect(const RECT& win_rc,
                                        const RECT& mon_rc) {
  const int mw = mon_rc.right - mon_rc.left;
  const int mh = mon_rc.bottom - mon_rc.top;
  const int ww = win_rc.right - win_rc.left;
  const int wh = win_rc.bottom - win_rc.top;
  if (mw <= 0 || mh <= 0 || ww < 40 || wh < 8)
    return false;
  // Win11 22H2+ Snap Bar XAML hosts and portrait/high-DPI monitors can span
  // up to 100% of the monitor width (plus DWM shadow overhang).
  if (ww > mw + 32 || wh > static_cast<int>(mh * 0.50))
    return false;
  const double win_cx = 0.5 * (win_rc.left + win_rc.right);
  const double win_cy = 0.5 * (win_rc.top + win_rc.bottom);
  const double mon_cx = 0.5 * (mon_rc.left + mon_rc.right);
  const bool top_anchored =
      (win_rc.top >= mon_rc.top - wh - 32) &&
      (win_rc.top <= mon_rc.top + 120) &&
      (win_rc.bottom >= mon_rc.top);
  const bool in_upper_band = win_cy <= mon_rc.top + mh * 0.45;
  const bool horiz_centered = std::fabs(win_cx - mon_cx) <= mw * 0.20;
  return top_anchored && in_upper_band && horiz_centered;
}

// Pure geometry helper: returns true for compact/medium native bottom-edge
// taskbar flyouts (Quick Settings, Notification Center, Calendar, Overflow)
// that WINOME replaces unless explicitly allowed via Win+A/K/P.
inline bool is_bottom_taskbar_flyout_rect(const RECT& win_rc,
                                          const RECT& mon_rc) {
  const int mw = mon_rc.right - mon_rc.left;
  const int mh = mon_rc.bottom - mon_rc.top;
  const int ww = win_rc.right - win_rc.left;
  const int wh = win_rc.bottom - win_rc.top;
  if (mw <= 0 || mh <= 0 || ww <= 0 || wh <= 0)
    return false;
  if (ww > static_cast<int>(mw * 0.52) || wh > static_cast<int>(mh * 0.90))
    return false;
  const double win_cy = 0.5 * (win_rc.top + win_rc.bottom);
  const bool bottom_anchored = win_rc.bottom >= mon_rc.bottom - 140;
  const bool in_lower_region = win_cy >= mon_rc.top + mh * 0.42;
  return bottom_anchored && in_lower_region;
}

enum class XamlIslandAction {
  WaitForGeometry = 0,
  Preserve,
  SuppressHardwareOsd,
  SuppressTopSnapBar,
  SuppressShellFlyout,
};

// Targeted classification for Windows 11 Explorer XamlExplorerHostIslandWindow:
// ONLY suppress surfaces WINOME actually replaces (bottom-center hardware OSD,
// bottom-edge native Quick Settings / Notification flyouts, and Top Snap Bar
// when disabled by user config). Never deny-by-default or speculatively cloak
// 0x0 creation frames, full-width Snap Bar hosts, or maximize-hover Snap
// Layouts popups.
inline XamlIslandAction classify_xaml_island_action(
    const RECT& win_rc,
    const RECT& mon_rc,
    bool allow_top_snap_bar = true,
    bool allow_native_flyout = false) {
  const int mw = mon_rc.right - mon_rc.left;
  const int mh = mon_rc.bottom - mon_rc.top;
  const int ww = win_rc.right - win_rc.left;
  const int wh = win_rc.bottom - win_rc.top;
  if (mw <= 0 || mh <= 0 || ww <= 0 || wh <= 0)
    return XamlIslandAction::WaitForGeometry;

  constexpr int kTolerance = 8;
  const bool covers_monitor =
      win_rc.left <= mon_rc.left + kTolerance &&
      win_rc.top <= mon_rc.top + kTolerance &&
      win_rc.right >= mon_rc.right - kTolerance &&
      win_rc.bottom >= mon_rc.bottom - kTolerance;
  if (covers_monitor)
    return XamlIslandAction::Preserve;

  // Always suppress compact bottom-center hardware OSD pills (volume/brightness).
  if (is_hardware_osd_flyout_rect(win_rc, mon_rc))
    return XamlIslandAction::SuppressHardwareOsd;

  if (is_top_snap_layout_bar_rect(win_rc, mon_rc)) {
    return allow_top_snap_bar ? XamlIslandAction::Preserve
                              : XamlIslandAction::SuppressTopSnapBar;
  }

  // Snap Assist overlays:
  //   - Half-screen or 3-column vertical split (>= 28% width & >= 42% height)
  //   - Quarter-screen or horizontal split (>= 42% width & >= 38% height)
  const bool side_or_three_col_snap =
      ww >= static_cast<int>(mw * 0.28) && wh >= static_cast<int>(mh * 0.42);
  const bool quarter_or_horiz_snap =
      ww >= static_cast<int>(mw * 0.42) && wh >= static_cast<int>(mh * 0.38);
  if (side_or_three_col_snap || quarter_or_horiz_snap)
    return XamlIslandAction::Preserve;

  // Bottom-edge / bottom-right native taskbar flyouts (Quick Settings,
  // Notification Center, Calendar).
  if (is_bottom_taskbar_flyout_rect(win_rc, mon_rc)) {
    return allow_native_flyout ? XamlIslandAction::Preserve
                               : XamlIslandAction::SuppressShellFlyout;
  }

  // Preserve all other shell XAML overlays (e.g. maximize-button hover Snap
  // Layouts flyout, transient layout frames) instead of leaving them cloaked.
  return XamlIslandAction::Preserve;
}

// Backwards-compatible predicate: true when @win_rc classifies as a preserved
// non-empty XAML island surface (Alt+Tab, Task View, Snap Assist, Maximize
// hover Snap Layouts, or Top Snap Bar when @allow_top_snap_bar is true).
inline bool should_preserve_xaml_island_rect(const RECT& win_rc,
                                             const RECT& mon_rc,
                                             bool allow_top_snap_bar = true) {
  return classify_xaml_island_action(win_rc, mon_rc, allow_top_snap_bar,
                                     false) == XamlIslandAction::Preserve;
}

}  // namespace winome
