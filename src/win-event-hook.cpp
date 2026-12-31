// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// WinEventHook that keeps the native Windows UI hidden when Explorer
// recreates it.

#include "win-event-hook.h"

#include <windows.h>
#include <dwmapi.h>
#include <glib.h>
#include <psapi.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

#include "config.h"
#include "native-taskbar.h"
#include "overview-trigger.h"
#include "system-worker-proxy.h"
#include "win32-string.h"

namespace winome {

namespace {

// Windows class names used by the shell surfaces WINOME suppresses. These
// are documented Win32 constants, not project-specific strings.
constexpr wchar_t kTaskbarClass[] = L"Shell_TrayWnd";
constexpr wchar_t kSecondaryTaskbarClass[] = L"Shell_SecondaryTrayWnd";
constexpr wchar_t kNotificationCenterClass[] = L"Windows.UI.Core.CoreWindow";
constexpr wchar_t kXamlIslandClass[] = L"XamlExplorerHostIslandWindow";
constexpr wchar_t kShellExperienceHost[] = L"ShellExperienceHost.exe";
constexpr int kClassBuffer = 256;
constexpr int kPathBuffer = MAX_PATH;

constexpr UINT kMsgSuppressHwOsdBurst = WM_APP + 1;
constexpr UINT kMsgRefreshEdgeCoreCache = WM_APP + 2;
constexpr DWORD kHwOsdBurstDurationMs = 600;
constexpr UINT kHwOsdBurstPollMs = 8;
constexpr int kOffscreenParkX = -32000;
constexpr int kOffscreenParkY = -32000;

std::atomic<DWORD> g_explorer_pid{0};
std::atomic<bool> g_allow_snap_layouts_bar{true};
std::atomic<uint64_t> g_hw_osd_burst_until_tick{0};
std::atomic<HWND> g_hw_osd_hwnd{nullptr};
std::atomic<HWND> g_hw_osd_rgn_hwnd{nullptr};
constexpr size_t kMaxWatchedXamls = 8;
std::atomic<HWND> g_watched_xamls[kMaxWatchedXamls]{};
std::atomic<HWND> g_suppressed_snap_bars[kMaxWatchedXamls]{};
std::mutex g_hw_osd_rect_mu;
HWND g_hw_osd_rect_owner = nullptr;
RECT g_hw_osd_orig_rect{0, 0, 0, 0};
bool g_hw_osd_has_orig_rect = false;
struct SavedSnapBarRect {
  HWND hwnd = nullptr;
  RECT rect{0, 0, 0, 0};
};
std::mutex g_snap_bar_rect_mu;
SavedSnapBarRect g_snap_bar_orig_rects[kMaxWatchedXamls]{};

bool is_hw_osd_burst_active() {
  return GetTickCount64() <
         g_hw_osd_burst_until_tick.load(std::memory_order_acquire);
}

void remember_watched_xaml(HWND hwnd) {
  if (hwnd == nullptr)
    return;
  for (size_t i = 0; i < kMaxWatchedXamls; ++i) {
    if (g_watched_xamls[i].load(std::memory_order_acquire) == hwnd)
      return;
  }
  for (size_t i = 0; i < kMaxWatchedXamls; ++i) {
    HWND cur = g_watched_xamls[i].load(std::memory_order_acquire);
    if (cur == nullptr || !IsWindow(cur)) {
      if (g_watched_xamls[i].compare_exchange_strong(
              cur, hwnd, std::memory_order_acq_rel)) {
        return;
      }
    }
  }
  g_watched_xamls[0].store(hwnd, std::memory_order_release);
}

bool is_watched_xaml_hwnd(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  if (hwnd == g_hw_osd_hwnd.load(std::memory_order_acquire))
    return true;
  for (size_t i = 0; i < kMaxWatchedXamls; ++i) {
    if (g_watched_xamls[i].load(std::memory_order_acquire) == hwnd ||
        g_suppressed_snap_bars[i].load(std::memory_order_acquire) == hwnd) {
      return true;
    }
  }
  return false;
}

bool is_suppressed_snap_bar_hwnd(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  for (size_t i = 0; i < kMaxWatchedXamls; ++i) {
    if (g_suppressed_snap_bars[i].load(std::memory_order_acquire) == hwnd)
      return true;
  }
  return false;
}

void remember_suppressed_snap_bar(HWND hwnd) {
  if (hwnd == nullptr)
    return;
  for (size_t i = 0; i < kMaxWatchedXamls; ++i) {
    if (g_suppressed_snap_bars[i].load(std::memory_order_acquire) == hwnd)
      return;
  }
  for (size_t i = 0; i < kMaxWatchedXamls; ++i) {
    HWND cur = g_suppressed_snap_bars[i].load(std::memory_order_acquire);
    if (cur == nullptr || !IsWindow(cur)) {
      if (g_suppressed_snap_bars[i].compare_exchange_strong(
              cur, hwnd, std::memory_order_acq_rel)) {
        return;
      }
    }
  }
  g_suppressed_snap_bars[0].store(hwnd, std::memory_order_release);
}

void save_snap_bar_orig_rect(HWND hwnd, const RECT& r) {
  std::lock_guard<std::mutex> lk(g_snap_bar_rect_mu);
  for (size_t i = 0; i < kMaxWatchedXamls; ++i) {
    if (g_snap_bar_orig_rects[i].hwnd == hwnd)
      return;
  }
  for (size_t i = 0; i < kMaxWatchedXamls; ++i) {
    if (g_snap_bar_orig_rects[i].hwnd == nullptr ||
        !IsWindow(g_snap_bar_orig_rects[i].hwnd)) {
      g_snap_bar_orig_rects[i] = SavedSnapBarRect{hwnd, r};
      return;
    }
  }
  g_snap_bar_orig_rects[0] = SavedSnapBarRect{hwnd, r};
}

bool take_snap_bar_orig_rect(HWND hwnd, RECT* out_rect) {
  std::lock_guard<std::mutex> lk(g_snap_bar_rect_mu);
  for (size_t i = 0; i < kMaxWatchedXamls; ++i) {
    if (g_snap_bar_orig_rects[i].hwnd == hwnd) {
      if (out_rect != nullptr)
        *out_rect = g_snap_bar_orig_rects[i].rect;
      g_snap_bar_orig_rects[i].hwnd = nullptr;
      return true;
    }
  }
  return false;
}

std::wstring window_title(HWND hwnd) {
  wchar_t buffer[kClassBuffer] = {0};
  int len = GetWindowTextW(hwnd, buffer, kClassBuffer);
  return std::wstring(buffer, static_cast<size_t>(len > 0 ? len : 0));
}

// Returns the executable basename (e.g. "StartMenuExperienceHost.exe") for @hwnd.
std::wstring process_basename_for_hwnd(HWND hwnd) {
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0)
    return {};

  HANDLE process =
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (process == nullptr)
    return {};

  wchar_t path[kPathBuffer] = {0};
  DWORD path_len = kPathBuffer;
  bool ok = QueryFullProcessImageNameW(process, 0, path, &path_len) != 0;
  CloseHandle(process);
  if (!ok)
    return {};

  std::wstring full(path);
  size_t sep = full.find_last_of(L'\\');
  return (sep != std::wstring::npos) ? full.substr(sep + 1) : full;
}

// Returns true if the executable image backing @hwnd is named @name.
bool belongs_to_process(HWND hwnd, const wchar_t* name) {
  const std::wstring base = process_basename_for_hwnd(hwnd);
  return !base.empty() && _wcsicmp(base.c_str(), name) == 0;
}

// Fast cached explorer.exe PID check to avoid OpenProcess +
// QueryFullProcessImageNameW on every rapid F7/F8/F2 keypress.
bool belongs_to_explorer_fast(HWND hwnd) {
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0)
    return false;

  DWORD cached = g_explorer_pid.load(std::memory_order_acquire);
  if (cached != 0 && pid == cached)
    return true;

  // Always skip our own process's self-hosted Shell_TrayWnd (tray-host.cpp)
  // so g_explorer_pid records genuine explorer.exe.
  const DWORD self_pid = GetCurrentProcessId();
  HWND tray = nullptr;
  while ((tray = FindWindowExW(nullptr, tray, kTaskbarClass, nullptr)) !=
         nullptr) {
    DWORD tray_pid = 0;
    GetWindowThreadProcessId(tray, &tray_pid);
    if (tray_pid != 0 && tray_pid != self_pid) {
      g_explorer_pid.store(tray_pid, std::memory_order_release);
      if (pid == tray_pid)
        return true;
      break;
    }
  }

  if (belongs_to_process(hwnd, L"explorer.exe")) {
    g_explorer_pid.store(pid, std::memory_order_release);
    return true;
  }
  return false;
}

bool is_top_snap_layout_bar_window(HWND hwnd) {
  RECT r{};
  if (!GetWindowRect(hwnd, &r) || is_offscreen_parked_rect(r))
    return false;
  HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (mon == nullptr || !GetMonitorInfoW(mon, &mi))
    return false;
  return is_top_snap_layout_bar_rect(r, mi.rcMonitor);
}

// Classify an Explorer XamlExplorerHostIslandWindow by its live screen rect.
XamlIslandAction classify_xaml_island_window(HWND hwnd, bool allow_flyout) {
  RECT r{};
  if (!GetWindowRect(hwnd, &r))
    return XamlIslandAction::WaitForGeometry;
  if (is_offscreen_parked_rect(r))
    return XamlIslandAction::WaitForGeometry;

  HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (mon == nullptr || !GetMonitorInfoW(mon, &mi))
    return XamlIslandAction::WaitForGeometry;

  return classify_xaml_island_action(
      r, mi.rcMonitor, g_allow_snap_layouts_bar.load(std::memory_order_acquire),
      allow_flyout);
}

// True when @hwnd is a fullscreen Alt-Tab/Task View switcher, a half-screen
// Snap Assist overlay (Win+Left/Right), Maximize-hover Snap Layouts, or (when
// enabled in Settings) Windows 11's top-center Snap Layouts bar.
bool should_preserve_xaml_island(HWND hwnd) {
  return classify_xaml_island_window(hwnd, false) == XamlIslandAction::Preserve;
}

void restore_suppressed_snap_bar_hwnd(HWND hwnd, bool restore_pos_if_parked) {
  if (hwnd == nullptr)
    return;
  bool was_suppressed = false;
  for (size_t i = 0; i < kMaxWatchedXamls; ++i) {
    HWND cur = hwnd;
    if (g_suppressed_snap_bars[i].compare_exchange_strong(
            cur, nullptr, std::memory_order_acq_rel)) {
      was_suppressed = true;
    }
  }
  RECT saved_rc{};
  const bool has_saved = take_snap_bar_orig_rect(hwnd, &saved_rc);
  if (!IsWindow(hwnd))
    return;
  if (was_suppressed)
    SetWindowRgn(hwnd, nullptr, FALSE);
  if (restore_pos_if_parked) {
    RECT r{};
    if (GetWindowRect(hwnd, &r) && is_offscreen_parked_rect(r) && has_saved) {
      SetWindowPos(hwnd, nullptr, saved_rc.left, saved_rc.top, 0, 0,
                   SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                       SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
    }
  }
  DWORD cloaked = 0;
  if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                      sizeof(cloaked))) &&
      (cloaked & 0x1u) != 0) {
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
  }
}

void restore_suppressed_snap_bar_windows() {
  for (size_t i = 0; i < kMaxWatchedXamls; ++i) {
    HWND h = g_suppressed_snap_bars[i].exchange(nullptr,
                                                std::memory_order_acq_rel);
    if (h != nullptr) {
      RECT saved_rc{};
      const bool has_saved = take_snap_bar_orig_rect(h, &saved_rc);
      if (IsWindow(h)) {
        SetWindowRgn(h, nullptr, FALSE);
        RECT r{};
        if (GetWindowRect(h, &r) && is_offscreen_parked_rect(r) && has_saved) {
          SetWindowPos(h, nullptr, saved_rc.left, saved_rc.top, 0, 0,
                       SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                           SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
        }
        BOOL uncloak = FALSE;
        DwmSetWindowAttribute(h, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
      }
    }
  }
  // Also uncloak any watched or pre-existing Explorer XAML island currently
  // cloaked as a Snap Bar / preserved surface (including one left cloaked by a
  // prior run) so toggling allow_windows_snap_bar ON takes effect immediately.
  EnumWindows(
      [](HWND h, LPARAM) -> BOOL {
        if (h == g_hw_osd_hwnd.load(std::memory_order_acquire))
          return TRUE;
        wchar_t cls[kClassBuffer] = {0};
        if (GetClassNameW(h, cls, kClassBuffer) <= 0 ||
            wcscmp(cls, kXamlIslandClass) != 0) {
          return TRUE;
        }
        if (!belongs_to_explorer_fast(h))
          return TRUE;
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked,
                                            sizeof(cloaked))) &&
            (cloaked & 0x1u) != 0) {
          const XamlIslandAction act = classify_xaml_island_window(h, false);
          if (act == XamlIslandAction::Preserve ||
              act == XamlIslandAction::WaitForGeometry) {
            BOOL uncloak = FALSE;
            DwmSetWindowAttribute(h, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
          }
        }
        return TRUE;
      },
      0);
}

// Release any stale cloak / 0x0 region when a tracked XAML island resolves to
// a preserved system overlay (such as Top Snap Layouts, Alt+Tab, Snap Assist).
void uncloak_preserved_xaml_island(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  HWND tracked = hwnd;
  g_hw_osd_hwnd.compare_exchange_strong(tracked, nullptr,
                                        std::memory_order_acq_rel);
  HWND rgn_owner = hwnd;
  if (g_hw_osd_rgn_hwnd.compare_exchange_strong(rgn_owner, nullptr,
                                                std::memory_order_acq_rel)) {
    SetWindowRgn(hwnd, nullptr, FALSE);
  }
  if (is_suppressed_snap_bar_hwnd(hwnd)) {
    restore_suppressed_snap_bar_hwnd(hwnd, /*restore_pos_if_parked=*/false);
    return;
  }
  DWORD cloaked = 0;
  if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                      sizeof(cloaked))) &&
      (cloaked & 0x1u) != 0) {
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
  }
}

// Suppress Windows 11's Top Snap Layouts drag bar when disabled in Settings:
// unlike plain DWMWA_CLOAK (which leaves the window invisible yet still
// hit-testable/triggerable on drag-to-top), attaching an empty 0x0 region and
// parking it off-screen disables both visual rendering AND drag-zone hit-tests
// while remaining cleanly reversible when toggled back ON or when WINOME exits.
void suppress_top_snap_bar(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  remember_watched_xaml(hwnd);
  const bool already_tracked = is_suppressed_snap_bar_hwnd(hwnd);
  remember_suppressed_snap_bar(hwnd);

  BOOL cloak = TRUE;
  DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
  if (!already_tracked) {
    if (HRGN empty_rgn = CreateRectRgn(0, 0, 0, 0)) {
      if (SetWindowRgn(hwnd, empty_rgn, FALSE) == 0)
        DeleteObject(empty_rgn);
    }
  }
  RECT r{};
  if (GetWindowRect(hwnd, &r) && !is_offscreen_parked_rect(r)) {
    save_snap_bar_orig_rect(hwnd, r);
    SetWindowPos(hwnd, HWND_BOTTOM, kOffscreenParkX, kOffscreenParkY, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER |
                     SWP_ASYNCWINDOWPOS);
  }
  ShowWindowAsync(hwnd, SW_HIDE);
}

bool is_hardware_osd_window_rect(HWND hwnd, RECT* out_rect = nullptr) {
  RECT r{};
  if (!GetWindowRect(hwnd, &r))
    return false;
  if (out_rect != nullptr)
    *out_rect = r;
  if (is_offscreen_parked_rect(r))
    return false;

  HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (mon == nullptr || !GetMonitorInfoW(mon, &mi))
    return false;

  return is_hardware_osd_flyout_rect(r, mi.rcMonitor);
}

void remember_cloaked_edge_popup(HWND hwnd);

// Dedicated tracker for suppressed passive Windows toast notification
// CoreWindows (ShellExperienceHost.exe "New notification" / "新通知"). Kept
// strictly separate from edge-gesture cloaks so edge-gesture timeouts never
// un-suppress toasts, and cleanly restored (region + cloak + WS_VISIBLE) when
// WINOME exits.
constexpr size_t kMaxSuppressedToasts = 8;
std::atomic<HWND> g_suppressed_toasts[kMaxSuppressedToasts]{};

void remember_suppressed_toast_hwnd(HWND hwnd) {
  if (hwnd == nullptr)
    return;
  for (size_t i = 0; i < kMaxSuppressedToasts; ++i) {
    if (g_suppressed_toasts[i].load(std::memory_order_acquire) == hwnd)
      return;
  }
  for (size_t i = 0; i < kMaxSuppressedToasts; ++i) {
    HWND cur = g_suppressed_toasts[i].load(std::memory_order_acquire);
    if (cur == nullptr || !IsWindow(cur)) {
      if (g_suppressed_toasts[i].compare_exchange_strong(
              cur, hwnd, std::memory_order_acq_rel)) {
        return;
      }
    }
  }
}

bool is_tracked_toast_hwnd(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  for (size_t i = 0; i < kMaxSuppressedToasts; ++i) {
    if (g_suppressed_toasts[i].load(std::memory_order_acquire) == hwnd)
      return true;
  }
  return false;
}

void suppress_native_toast_window(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  remember_suppressed_toast_hwnd(hwnd);
  BOOL cloak = TRUE;
  DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
  // Cross-process DWMWA_CLOAK alone is ignored or overwritten by
  // ShellExperienceHost on AppContainer toast CoreWindows. Clip to a 0x0
  // region and hide the passive toast banner; restore_suppressed_toast_windows
  // (plus restore_immersive_shell_windows crash recovery) restores both on exit.
  RECT rgn_box{};
  if (GetWindowRgnBox(hwnd, &rgn_box) != NULLREGION) {
    if (HRGN empty_rgn = CreateRectRgn(0, 0, 0, 0)) {
      if (SetWindowRgn(hwnd, empty_rgn, FALSE) == 0)
        DeleteObject(empty_rgn);
    }
  }
  if (IsWindowVisible(hwnd))
    ShowWindowAsync(hwnd, SW_HIDE);
}

void seed_and_suppress_native_toasts() {
  HWND cur = nullptr;
  int guard = 0;
  while ((cur = FindWindowExW(nullptr, cur, kNotificationCenterClass, nullptr)) !=
             nullptr &&
         guard++ < 1024) {
    if (!IsWindow(cur))
      continue;
    if (!belongs_to_process(cur, kShellExperienceHost))
      continue;
    const std::wstring title = window_title(cur);
    if (is_native_toast_notification_title(title.c_str()))
      suppress_native_toast_window(cur);
  }
}

void restore_suppressed_toast_windows() {
  for (size_t i = 0; i < kMaxSuppressedToasts; ++i) {
    HWND h = g_suppressed_toasts[i].exchange(nullptr, std::memory_order_acq_rel);
    if (h == nullptr || !IsWindow(h))
      continue;
    SetWindowRgn(h, nullptr, FALSE);
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute(h, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
    if (!IsWindowVisible(h))
      ShowWindowAsync(h, SW_SHOWNOACTIVATE);
  }
}

// Synchronously cloak via DWM (instant, does not wait for Explorer's message
// queue) and hide top-level shell flyout @hwnd WITHOUT hiding its child XAML
// Islands hosts (DesktopWindowContentBridge / InputSite) and WITHOUT ever
// calling SW_HIDE on interactive AppContainer Windows.UI.Core.CoreWindows
// (StartMenuExperienceHost / SearchHost / Quick Settings).
void suppress_window(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  wchar_t cls[kClassBuffer] = {0};
  const bool is_core = (GetClassNameW(hwnd, cls, kClassBuffer) > 0 &&
                        wcscmp(cls, kNotificationCenterClass) == 0);
  if (is_core) {
    const std::wstring title = window_title(hwnd);
    if (is_native_toast_notification_title(title.c_str())) {
      suppress_native_toast_window(hwnd);
      return;
    }
    BOOL cloak = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
    remember_cloaked_edge_popup(hwnd);
    PostMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
    PostMessageW(hwnd, WM_KEYUP, VK_ESCAPE, 0);
    return;
  }
  BOOL cloak = TRUE;
  DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
  ShowWindowAsync(hwnd, SW_HIDE);
}

// Stronger suppression specifically for Explorer's singleton bottom-center
// Win11 hardware volume/brightness OSD pill:
//   1. Synchronous DWMWA_CLOAK=TRUE (blocks DWM composition immediately even
//      before Explorer processes messages).
//   2. Attach a 0x0 empty window region once per HWND via SetWindowRgn(...,
//      FALSE) so even if Explorer momentarily uncloaks and moves the pill back
//      on-screen during rapid key-repeat, 0 pixels can ever be drawn or hit.
//   3. Save its original on-screen RECT and park it off-screen at
//      (-32000, -32000) via SWP_ASYNCWINDOWPOS as defense-in-depth.
//   4. Intentionally DO NOT call ShowWindowAsync(SW_HIDE): hiding the window
//      causes Explorer to see IsWindowVisible()==FALSE on every held-key repeat
//      (~30Hz) and re-run its full ShowWindow+uncloak+SetWindowPos sequence,
//      creating a VSync flash race. Leaving WS_VISIBLE intact (while cloaked,
//      0x0-clipped, and parked off-screen) lets Explorer think the OSD is
//      already open during key-repeat and naturally dismiss it after release.
void suppress_hardware_osd(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;

  BOOL cloak = TRUE;
  DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));

  g_hw_osd_hwnd.store(hwnd, std::memory_order_release);
  remember_watched_xaml(hwnd);

  if (g_hw_osd_rgn_hwnd.load(std::memory_order_acquire) != hwnd) {
    if (HRGN empty_rgn = CreateRectRgn(0, 0, 0, 0)) {
      if (SetWindowRgn(hwnd, empty_rgn, FALSE) != 0)
        g_hw_osd_rgn_hwnd.store(hwnd, std::memory_order_release);
      else
        DeleteObject(empty_rgn);
    }
  }

  RECT r{};
  if (GetWindowRect(hwnd, &r) && !is_offscreen_parked_rect(r)) {
    {
      std::lock_guard<std::mutex> lk(g_hw_osd_rect_mu);
      if (!g_hw_osd_has_orig_rect || g_hw_osd_rect_owner != hwnd) {
        g_hw_osd_rect_owner = hwnd;
        g_hw_osd_orig_rect = r;
        g_hw_osd_has_orig_rect = true;
      }
    }
    SetWindowPos(hwnd, HWND_BOTTOM, kOffscreenParkX, kOffscreenParkY, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER |
                     SWP_ASYNCWINDOWPOS);
  }
}

BOOL CALLBACK sweep_hw_osd_proc(HWND hwnd, LPARAM /*lparam*/) {
  wchar_t cls[kClassBuffer] = {0};
  if (GetClassNameW(hwnd, cls, kClassBuffer) <= 0 ||
      wcscmp(cls, kXamlIslandClass) != 0) {
    return TRUE;
  }
  if (!window_title(hwnd).empty())
    return TRUE;
  if (!belongs_to_explorer_fast(hwnd))
    return TRUE;
  if (should_preserve_xaml_island(hwnd))
    return TRUE;

  RECT r{};
  const bool matched_rect = is_hardware_osd_window_rect(hwnd, &r);
  const bool is_tracked = (hwnd == g_hw_osd_hwnd.load(std::memory_order_acquire));
  if (matched_rect || (is_tracked && is_offscreen_parked_rect(r))) {
    BOOL cloaked = FALSE;
    DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    const bool needs_rgn =
        (g_hw_osd_rgn_hwnd.load(std::memory_order_acquire) != hwnd);
    if (!cloaked || needs_rgn || !is_offscreen_parked_rect(r))
      suppress_hardware_osd(hwnd);
  }
  return TRUE;
}

void sweep_hardware_osd_now(bool full_enum) {
  HWND tracked = g_hw_osd_hwnd.load(std::memory_order_acquire);
  if (tracked != nullptr) {
    if (!IsWindow(tracked)) {
      g_hw_osd_hwnd.store(nullptr, std::memory_order_release);
      HWND rgn_owner = tracked;
      g_hw_osd_rgn_hwnd.compare_exchange_strong(rgn_owner, nullptr,
                                                std::memory_order_acq_rel);
      tracked = nullptr;
    } else if (classify_xaml_island_window(tracked, false) ==
               XamlIslandAction::Preserve) {
      uncloak_preserved_xaml_island(tracked);
    } else if (!should_preserve_xaml_island(tracked)) {
      RECT r{};
      const bool got_r = GetWindowRect(tracked, &r) != FALSE;
      BOOL cloaked = FALSE;
      DwmGetWindowAttribute(tracked, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
      const bool needs_rgn =
          (g_hw_osd_rgn_hwnd.load(std::memory_order_acquire) != tracked);
      if (!cloaked || needs_rgn || (got_r && !is_offscreen_parked_rect(r))) {
        suppress_hardware_osd(tracked);
      }
    }
  }
  for (size_t i = 0; i < kMaxWatchedXamls; ++i) {
    HWND cand = g_watched_xamls[i].load(std::memory_order_acquire);
    if (cand == nullptr)
      continue;
    if (!IsWindow(cand)) {
      g_watched_xamls[i].compare_exchange_strong(cand, nullptr,
                                                 std::memory_order_acq_rel);
    } else if (is_hardware_osd_window_rect(cand)) {
      suppress_hardware_osd(cand);
    }
  }
  if (full_enum || tracked == nullptr)
    EnumWindows(sweep_hw_osd_proc, 0);
}

BOOL CALLBACK restore_xaml_child_proc(HWND child, LPARAM /*lparam*/) {
  wchar_t cls[kClassBuffer] = {0};
  if (GetClassNameW(child, cls, kClassBuffer) > 0 &&
      is_xaml_island_child_class(cls) && !IsWindowVisible(child)) {
    ShowWindowAsync(child, SW_SHOWNOACTIVATE);
  }
  return TRUE;
}

BOOL CALLBACK restore_xaml_top_proc(HWND hwnd, LPARAM /*lparam*/) {
  wchar_t cls[kClassBuffer] = {0};
  if (GetClassNameW(hwnd, cls, kClassBuffer) <= 0)
    return TRUE;

  if (wcscmp(cls, kXamlIslandClass) == 0) {
    RECT r{};
    const bool got_rect = GetWindowRect(hwnd, &r) != FALSE;
    const bool was_parked = got_rect && is_offscreen_parked_rect(r);
    const bool had_rgn =
        (hwnd == g_hw_osd_rgn_hwnd.load(std::memory_order_acquire)) ||
        (hwnd == g_hw_osd_hwnd.load(std::memory_order_acquire));

    // If our suppressed hardware OSD is still WS_VISIBLE while WINOME exits,
    // hide it before removing the 0x0 region/cloak so no stale pill flashes.
    if ((was_parked || had_rgn) && IsWindowVisible(hwnd)) {
      ShowWindowAsync(hwnd, SW_HIDE);
      Sleep(20);
    }

    if (had_rgn || was_parked)
      SetWindowRgn(hwnd, nullptr, FALSE);

    if (was_parked) {
      RECT restore_rc{};
      bool has_saved = false;
      {
        std::lock_guard<std::mutex> lk(g_hw_osd_rect_mu);
        if (g_hw_osd_has_orig_rect && g_hw_osd_rect_owner == hwnd) {
          restore_rc = g_hw_osd_orig_rect;
          has_saved = true;
        }
      }
      int dst_x = restore_rc.left;
      int dst_y = restore_rc.top;
      if (!has_saved) {
        HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (mon != nullptr && GetMonitorInfoW(mon, &mi)) {
          const int ww = r.right - r.left;
          const int wh = r.bottom - r.top;
          dst_x = mi.rcMonitor.left + ((mi.rcMonitor.right - mi.rcMonitor.left) - ww) / 2;
          dst_y = mi.rcMonitor.bottom - wh - 64;
        }
      }
      SetWindowPos(hwnd, nullptr, dst_x, dst_y, 0, 0,
                   SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                       SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
    }

    // Keep top-level hidden while uncloaking so nothing flashes on exit and
    // native Win11 volume/brightness flyouts work normally afterward.
    if (!IsWindowVisible(hwnd) || was_parked || had_rgn) {
      BOOL cloak = FALSE;
      DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
    }

    // Re-enable any DesktopWindowContentBridge / InputSite children that a
    // prior session hid while keeping the top-level island itself hidden so
    // no stale flyout flashes on exit.
    EnumChildWindows(hwnd, restore_xaml_child_proc, 0);
  } else if (wcscmp(cls, kNotificationCenterClass) == 0 &&
             belongs_to_process(hwnd, kShellExperienceHost)) {
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                        sizeof(cloaked))) &&
        (cloaked & 0x1u) != 0) {
      BOOL cloak = FALSE;
      DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
    }
  }
  return TRUE;
}

// EnumWindows() skips higher-ZBID immersive shell windows (ZBID_IMMERSIVE_*)
// such as StartMenuExperienceHost.exe, SearchHost.exe, and
// ShellExperienceHost.exe CoreWindows. Walk them explicitly via FindWindowExW
// on exit / watchdog recovery so Start Menu, Search, Quick Settings, and
// Notifications are never left DWM_CLOAKED_APP or SW_HIDE after WINOME exits.
void restore_immersive_shell_windows() {
  const wchar_t* kImmersiveClasses[] = {
      L"Windows.UI.Core.CoreWindow",
      L"XamlExplorerHostIslandWindow",
      L"WinUIDesktopWin32WindowClass",
      L"ApplicationFrameWindow",
      L"MultitaskingViewFrame",
  };
  for (const wchar_t* target_cls : kImmersiveClasses) {
    HWND cur = nullptr;
    int guard = 0;
    while ((cur = FindWindowExW(nullptr, cur, target_cls, nullptr)) != nullptr &&
           guard++ < 2048) {
      if (!IsWindow(cur))
        continue;
      if (wcscmp(target_cls, kXamlIslandClass) == 0) {
        restore_xaml_top_proc(cur, 0);
        continue;
      }
      if (wcscmp(target_cls, L"MultitaskingViewFrame") == 0) {
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(cur, DWMWA_CLOAKED, &cloaked,
                                            sizeof(cloaked))) &&
            (cloaked & 0x1u) != 0) {
          BOOL uncloak = FALSE;
          DwmSetWindowAttribute(cur, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
        }
        continue;
      }
      const std::wstring exe = process_basename_for_hwnd(cur);
      const bool is_shell_flyout = is_uwp_shell_flyout_process(exe.c_str());
      if (!is_shell_flyout)
        continue;

      DWORD cloaked = 0;
      (void)DwmGetWindowAttribute(cur, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
      const bool vis = IsWindowVisible(cur) != FALSE;
      RECT rgn_box{};
      const bool has_empty_rgn = (GetWindowRgnBox(cur, &rgn_box) == NULLREGION);
      RECT rc{};
      const bool got_rc = GetWindowRect(cur, &rc) != FALSE;
      const int rw = got_rc ? (rc.right - rc.left) : 0;
      const int rh = got_rc ? (rc.bottom - rc.top) : 0;
      const bool is_core = (wcscmp(target_cls, kNotificationCenterClass) == 0);

      const UwpShellWindowRestorePlan plan =
          compute_uwp_shell_window_restore_plan(
              is_shell_flyout, is_core, vis, cloaked, has_empty_rgn, rw, rh);
      if (plan.clear_empty_region)
        SetWindowRgn(cur, nullptr, FALSE);
      if (plan.clear_app_cloak) {
        BOOL uncloak = FALSE;
        DwmSetWindowAttribute(cur, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
      }
      if (plan.restore_ws_visible)
        ShowWindowAsync(cur, SW_SHOWNOACTIVATE);
      EnumChildWindows(cur, restore_xaml_child_proc, 0);

      if (plan.clear_app_cloak || plan.clear_empty_region ||
          plan.restore_ws_visible) {
        g_print("[shell-restore] restored UWP shell hwnd=%p exe=%s "
                "clear_cloak=%d clear_rgn=%d restore_vis=%d "
                "(was vis=%d cloaked=0x%lx rect=%dx%d)\n",
                static_cast<void*>(cur), wide_to_utf8(exe).c_str(),
                plan.clear_app_cloak ? 1 : 0,
                plan.clear_empty_region ? 1 : 0,
                plan.restore_ws_visible ? 1 : 0,
                vis ? 1 : 0, static_cast<unsigned long>(cloaked), rw, rh);
      }
    }
  }
}

std::atomic<bool> g_session_locked{false};
std::atomic<uint64_t> g_allow_native_flyout_until_tick{0};
std::atomic<uint64_t> g_suppress_taskview_until_tick{0};
std::atomic<HWND> g_cloaked_taskview_hwnd{nullptr};
std::atomic<uint64_t> g_suppress_edge_popups_until_tick{0};
constexpr size_t kMaxCloakedEdgePopups = 16;
std::atomic<HWND> g_cloaked_edge_popups[kMaxCloakedEdgePopups]{};
constexpr size_t kMaxCachedEdgeCoreWindows = 12;
std::atomic<HWND> g_cached_edge_core_windows[kMaxCachedEdgeCoreWindows]{};
// Pre-hidden UWP edge popup CoreWindows whose WS_VISIBLE was temporarily
// cleared via ShowWindowAsync(SW_HIDE) while DWM_CLOAKED_SHELL=0x2 on
// screen-edge touchdown (because DWM DirectComposition ignores SetWindowRgn
// and cross-process DWMWA_CLOAK on AppContainer CoreWindows). Each entry is
// silently restored via SW_SHOWNOACTIVATE as soon as DWM_CLOAKED_SHELL=0x2 is
// confirmed after the gesture ends (or on EVENT_OBJECT_CLOAKED / allow_flyout
// / WINOME exit), so Start Menu / Search / Quick Settings never flash 1 frame
// AND always work normally afterward and after exit.
std::atomic<HWND> g_hidden_edge_core_windows[kMaxCachedEdgeCoreWindows]{};

std::atomic<DWORD> g_hook_tid{0};

bool is_native_flyout_window_active() {
  return GetTickCount64() <
         g_allow_native_flyout_until_tick.load(std::memory_order_acquire);
}

bool is_taskview_suppression_active() {
  return GetTickCount64() <
         g_suppress_taskview_until_tick.load(std::memory_order_acquire);
}

bool is_edge_shell_suppression_active() {
  return GetTickCount64() <
         g_suppress_edge_popups_until_tick.load(std::memory_order_acquire);
}

void remember_hidden_edge_core_window(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd) || is_tracked_toast_hwnd(hwnd))
    return;
  for (size_t i = 0; i < kMaxCachedEdgeCoreWindows; ++i) {
    if (g_hidden_edge_core_windows[i].load(std::memory_order_acquire) == hwnd)
      return;
  }
  for (size_t i = 0; i < kMaxCachedEdgeCoreWindows; ++i) {
    HWND cur = g_hidden_edge_core_windows[i].load(std::memory_order_acquire);
    if (cur == nullptr || !IsWindow(cur)) {
      if (g_hidden_edge_core_windows[i].compare_exchange_strong(
              cur, hwnd, std::memory_order_acq_rel)) {
        return;
      }
    }
  }
}

bool is_hidden_edge_core_window(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  for (size_t i = 0; i < kMaxCachedEdgeCoreWindows; ++i) {
    if (g_hidden_edge_core_windows[i].load(std::memory_order_acquire) == hwnd)
      return true;
  }
  return false;
}

void try_restore_hidden_edge_core_window(HWND hwnd, bool force_uncloaked) {
  if (hwnd == nullptr || is_tracked_toast_hwnd(hwnd))
    return;
  if (!IsWindow(hwnd)) {
    for (size_t i = 0; i < kMaxCachedEdgeCoreWindows; ++i) {
      HWND expected = hwnd;
      g_hidden_edge_core_windows[i].compare_exchange_strong(
          expected, nullptr, std::memory_order_acq_rel);
    }
    return;
  }
  DWORD cloaked = 0;
  const bool got_cloak = SUCCEEDED(DwmGetWindowAttribute(
      hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)));
  const bool shell_cloaked = got_cloak && ((cloaked & 0x2u /* DWM_CLOAKED_SHELL */) != 0);
  if (!shell_cloaked && !force_uncloaked)
    return;
  for (size_t i = 0; i < kMaxCachedEdgeCoreWindows; ++i) {
    HWND expected = hwnd;
    g_hidden_edge_core_windows[i].compare_exchange_strong(
        expected, nullptr, std::memory_order_acq_rel);
  }
  if (!shell_cloaked && force_uncloaked) {
    PostMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
    PostMessageW(hwnd, WM_KEYUP, VK_ESCAPE, 0);
    if (HWND shell_win = GetShellWindow()) {
      if (shell_win != hwnd && IsWindow(shell_win))
        SetForegroundWindow(shell_win);
    }
  }
  if (!IsWindowVisible(hwnd))
    ShowWindowAsync(hwnd, SW_SHOWNOACTIVATE);
}

void restore_hidden_edge_core_windows(bool force_uncloaked) {
  for (size_t i = 0; i < kMaxCachedEdgeCoreWindows; ++i) {
    HWND h = g_hidden_edge_core_windows[i].load(std::memory_order_acquire);
    if (h != nullptr)
      try_restore_hidden_edge_core_window(h, force_uncloaked);
  }
}

void remember_cached_edge_core_window(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd) || is_tracked_toast_hwnd(hwnd))
    return;
  for (size_t i = 0; i < kMaxCachedEdgeCoreWindows; ++i) {
    if (g_cached_edge_core_windows[i].load(std::memory_order_acquire) == hwnd)
      return;
  }
  for (size_t i = 0; i < kMaxCachedEdgeCoreWindows; ++i) {
    HWND cur = g_cached_edge_core_windows[i].load(std::memory_order_acquire);
    if (cur == nullptr || !IsWindow(cur)) {
      if (g_cached_edge_core_windows[i].compare_exchange_strong(
              cur, hwnd, std::memory_order_acq_rel)) {
        return;
      }
    }
  }
}

void seed_cached_edge_core_windows() {
  HWND cur = nullptr;
  int guard = 0;
  while ((cur = FindWindowExW(nullptr, cur, kNotificationCenterClass, nullptr)) !=
             nullptr &&
         guard++ < 1024) {
    if (!IsWindow(cur) || is_tracked_toast_hwnd(cur))
      continue;
    const std::wstring exe = process_basename_for_hwnd(cur);
    if (!is_uwp_shell_flyout_process(exe.c_str()))
      continue;
    const std::wstring title = window_title(cur);
    if (is_native_toast_notification_title(title.c_str()))
      continue;
    if (!is_native_edge_popup_process_or_class(
            exe.c_str(), kNotificationCenterClass, title.c_str())) {
      continue;
    }
    RECT rc{};
    if (GetWindowRect(cur, &rc) &&
        (rc.right - rc.left) <= 1 && (rc.bottom - rc.top) <= 1) {
      continue;
    }
    remember_cached_edge_core_window(cur);
  }
}

void remember_cloaked_edge_popup(HWND hwnd) {
  if (hwnd == nullptr || is_tracked_toast_hwnd(hwnd))
    return;
  for (size_t i = 0; i < kMaxCloakedEdgePopups; ++i) {
    if (g_cloaked_edge_popups[i].load(std::memory_order_acquire) == hwnd)
      return;
  }
  for (size_t i = 0; i < kMaxCloakedEdgePopups; ++i) {
    HWND cur = g_cloaked_edge_popups[i].load(std::memory_order_acquire);
    if (cur == nullptr || !IsWindow(cur)) {
      if (g_cloaked_edge_popups[i].compare_exchange_strong(
              cur, hwnd, std::memory_order_acq_rel)) {
        return;
      }
    }
  }
  HWND displaced =
      g_cloaked_edge_popups[0].exchange(hwnd, std::memory_order_acq_rel);
  if (displaced != nullptr && displaced != hwnd && IsWindow(displaced) &&
      !is_tracked_toast_hwnd(displaced)) {
    SetWindowRgn(displaced, nullptr, FALSE);
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute(displaced, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
  }
}

// Synchronously pre-hide currently-closed (DWM_CLOAKED_SHELL) UWP edge popup
// CoreWindows (Start Menu, Search, Quick Settings, Widgets) via SW_HIDE on
// the very first touch-down in an active gesture zone. DirectComposition
// ignores SetWindowRgn and cross-process DWMWA_CLOAK on AppContainer
// CoreWindows, so clearing WS_VISIBLE BEFORE Windows 11 EdgeUI uncloaks them
// 150-250ms later is the only way to guarantee 0 frames flash on screen.
// Every pre-hidden window is tracked in g_hidden_edge_core_windows[] and
// silently restored via SW_SHOWNOACTIVATE once DWM_CLOAKED_SHELL=0x2 returns
// (at gesture cleanup, on EVENT_OBJECT_CLOAKED, on allow_native_flyout, or on
// WINOME exit). Never touches already-open popups or tracked toast banners.
void preclip_cached_edge_core_windows_now() {
  if (g_session_locked.load(std::memory_order_acquire) ||
      is_native_flyout_window_active()) {
    return;
  }
  int valid_count = 0;
  for (size_t i = 0; i < kMaxCachedEdgeCoreWindows; ++i) {
    HWND h = g_cached_edge_core_windows[i].load(std::memory_order_acquire);
    if (h == nullptr)
      continue;
    if (!IsWindow(h)) {
      g_cached_edge_core_windows[i].compare_exchange_strong(
          h, nullptr, std::memory_order_acq_rel);
      continue;
    }
    if (is_tracked_toast_hwnd(h))
      continue;
    ++valid_count;
    DWORD cloaked = 0;
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked,
                                     sizeof(cloaked)))) {
      continue;
    }
    if ((cloaked & 0x2u /* DWM_CLOAKED_SHELL */) == 0)
      continue;
    if (IsWindowVisible(h)) {
      remember_hidden_edge_core_window(h);
      ShowWindowAsync(h, SW_HIDE);
    }
  }
  if (valid_count == 0) {
    const DWORD tid = g_hook_tid.load(std::memory_order_acquire);
    if (tid != 0)
      PostThreadMessageW(tid, kMsgRefreshEdgeCoreCache, 0, 0);
  }
}

std::atomic<uint64_t> g_last_edge_esc_tick{0};

void suppress_native_edge_popup_hwnd(HWND hwnd,
                                     bool avoid_sw_hide = false) {
  if (hwnd == nullptr || !IsWindow(hwnd) || is_tracked_toast_hwnd(hwnd))
    return;
  remember_cloaked_edge_popup(hwnd);
  // Dismiss foreground UWP CoreWindows (Start Menu / Search / Quick Settings)
  // immediately via bypassed SendInput(VK_ESCAPE) + Progman desktop
  // light-dismiss so Windows re-applies DWM_CLOAKED_SHELL cleanly.
  if (GetForegroundWindow() == hwnd) {
    const uint64_t now = GetTickCount64();
    uint64_t prev = g_last_edge_esc_tick.load(std::memory_order_relaxed);
    if (now >= prev + 100 &&
        g_last_edge_esc_tick.compare_exchange_strong(
            prev, now, std::memory_order_acq_rel)) {
      send_synthetic_escape_bypassing_hook();
      if (HWND shell_win = GetShellWindow()) {
        if (shell_win != hwnd && IsWindow(shell_win)) {
          AllowSetForegroundWindow(ASFW_ANY);
          SetForegroundWindow(shell_win);
        }
      }
    }
  } else {
    PostMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
    PostMessageW(hwnd, WM_KEYUP, VK_ESCAPE, 0);
  }
  BOOL cloak = TRUE;
  DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
  // If an uncached UWP edge popup opened despite pre-hiding, hide it cleanly
  // and record it in g_hidden_edge_core_windows[] so it is restored as soon as
  // DWM_CLOAKED_SHELL returns (and on exit). Non-UWP popups use SW_HIDE too.
  if (avoid_sw_hide) {
    remember_hidden_edge_core_window(hwnd);
    if (IsWindowVisible(hwnd))
      ShowWindowAsync(hwnd, SW_HIDE);
  } else {
    ShowWindowAsync(hwnd, SW_HIDE);
  }
}

bool maybe_suppress_native_edge_popup(HWND hwnd, const wchar_t* cls) {
  if (!is_edge_shell_suppression_active() || is_native_flyout_window_active())
    return false;
  if (is_tracked_toast_hwnd(hwnd))
    return false;
  if (wcscmp(cls, kTaskbarClass) == 0 ||
      wcscmp(cls, kSecondaryTaskbarClass) == 0) {
    NativeTaskbar::rehide_now(hwnd);
    return true;
  }
  if (wcscmp(cls, L"Windows.UI.Core.CoreWindow") != 0 &&
      wcscmp(cls, kXamlIslandClass) != 0 &&
      wcscmp(cls, L"WinUIDesktopWin32WindowClass") != 0 &&
      wcscmp(cls, L"ApplicationFrameWindow") != 0 &&
      wcscmp(cls, L"MultitaskingViewFrame") != 0 &&
      wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") != 0 &&
      wcscmp(cls, L"NotifyIconOverflowWindow") != 0) {
    return false;
  }
  const std::wstring title = window_title(hwnd);
  if (is_native_toast_notification_title(title.c_str()))
    return false;
  const std::wstring exe = process_basename_for_hwnd(hwnd);
  if (is_native_edge_popup_process_or_class(exe.c_str(), cls, title.c_str())) {
    const bool is_core = (wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0);
    const bool is_uwp_flyout = is_uwp_shell_flyout_process(exe.c_str());
    if (is_core && is_uwp_flyout)
      remember_cached_edge_core_window(hwnd);
    suppress_native_edge_popup_hwnd(hwnd, is_core || is_uwp_flyout);
    return true;
  }
  if (wcscmp(cls, kXamlIslandClass) == 0 && belongs_to_explorer_fast(hwnd)) {
    if (g_allow_snap_layouts_bar.load(std::memory_order_acquire) &&
        is_top_snap_layout_bar_window(hwnd)) {
      return false;
    }
    suppress_native_edge_popup_hwnd(hwnd);
    return true;
  }
  return false;
}

void dismiss_native_taskview_hwnd(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  // Synchronously cloak Win11 Task View on Frame 0 so it never flashes visibly
  // on screen while overview.cpp dismisses it via synthetic VK_ESCAPE (#60).
  BOOL cloak = TRUE;
  DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
  HWND prev = g_cloaked_taskview_hwnd.exchange(hwnd, std::memory_order_acq_rel);
  if (prev != nullptr && prev != hwnd && IsWindow(prev)) {
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute(prev, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
  }
  PostMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
  PostMessageW(hwnd, WM_KEYUP, VK_ESCAPE, 0);
}

// Lock-free cache of Explorer's taskbar HWNDs (primary + secondary) so
// EVENT_OBJECT_LOCATIONCHANGE can intercept an already-visible taskbar sliding
// back onscreen during wallpaper/theme transitions in O(1) without calling
// GetClassNameW on unrelated windows.
constexpr size_t kMaxTrackedTaskbars = 8;
std::atomic<HWND> g_tracked_taskbars[kMaxTrackedTaskbars]{};

void remember_explorer_taskbar_hwnd(HWND hwnd) {
  if (hwnd == nullptr)
    return;
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0 || pid == GetCurrentProcessId())
    return;
  for (size_t i = 0; i < kMaxTrackedTaskbars; ++i) {
    if (g_tracked_taskbars[i].load(std::memory_order_acquire) == hwnd)
      return;
  }
  for (size_t i = 0; i < kMaxTrackedTaskbars; ++i) {
    HWND cur = g_tracked_taskbars[i].load(std::memory_order_acquire);
    if (cur == nullptr || !IsWindow(cur)) {
      if (g_tracked_taskbars[i].compare_exchange_strong(
              cur, hwnd, std::memory_order_acq_rel)) {
        return;
      }
    }
  }
  g_tracked_taskbars[0].store(hwnd, std::memory_order_release);
}

bool is_tracked_explorer_taskbar_hwnd(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  for (size_t i = 0; i < kMaxTrackedTaskbars; ++i) {
    if (g_tracked_taskbars[i].load(std::memory_order_acquire) == hwnd)
      return true;
  }
  return false;
}

void seed_tracked_explorer_taskbars() {
  const DWORD self_pid = GetCurrentProcessId();
  const wchar_t* classes[2] = {kTaskbarClass, kSecondaryTaskbarClass};
  for (const wchar_t* cls : classes) {
    HWND cur = nullptr;
    while ((cur = FindWindowExW(nullptr, cur, cls, nullptr)) != nullptr) {
      DWORD pid = 0;
      GetWindowThreadProcessId(cur, &pid);
      if (pid != 0 && pid != self_pid && GetWindowTextLengthW(cur) == 0)
        remember_explorer_taskbar_hwnd(cur);
    }
  }
}

void apply_xaml_island_policy(HWND hwnd, DWORD event, bool allow_flyout) {
  const bool belongs_explorer = belongs_to_explorer_fast(hwnd);
  const bool explorer_untitled = belongs_explorer && window_title(hwnd).empty();
  if (belongs_explorer)
    remember_watched_xaml(hwnd);

  const XamlIslandAction action =
      classify_xaml_island_window(hwnd, allow_flyout);
  switch (action) {
    case XamlIslandAction::Preserve:
      uncloak_preserved_xaml_island(hwnd);
      return;
    case XamlIslandAction::SuppressHardwareOsd:
      if (explorer_untitled)
        suppress_hardware_osd(hwnd);
      else if (!allow_flyout)
        suppress_window(hwnd);
      return;
    case XamlIslandAction::SuppressTopSnapBar:
      suppress_top_snap_bar(hwnd);
      return;
    case XamlIslandAction::SuppressShellFlyout:
      if (!allow_flyout)
        suppress_window(hwnd);
      return;
    case XamlIslandAction::WaitForGeometry:
      // 0x0 or offscreen-parked rect: keep suppressing if this is the known
      // hardware OSD singleton, and ONLY speculatively pre-cloak a newly
      // created untitled Explorer island during an active volume/brightness
      // OSD burst so Top Snap Bar / maximize-hover Snap Layouts are NEVER
      // speculatively cloaked on creation.
      if (explorer_untitled &&
          hwnd == g_hw_osd_hwnd.load(std::memory_order_acquire)) {
        suppress_hardware_osd(hwnd);
      } else if (explorer_untitled && event == EVENT_OBJECT_CREATE &&
                 !allow_flyout && is_hw_osd_burst_active()) {
        BOOL cloak = TRUE;
        DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
      }
      return;
  }
}

void on_window_event(DWORD event, HWND hwnd) {
  if (event == EVENT_OBJECT_LOCATIONCHANGE) {
    if (!is_watched_xaml_hwnd(hwnd))
      return;
    RECT r{};
    if (!GetWindowRect(hwnd, &r) || is_offscreen_parked_rect(r))
      return;
    const bool allow_flyout = is_native_flyout_window_active();
    apply_xaml_island_policy(hwnd, event, allow_flyout);
    return;
  }

  wchar_t cls[kClassBuffer] = {0};
  const int cls_len = GetClassNameW(hwnd, cls, kClassBuffer);
  if (cls_len <= 0)
    return;

  const bool allow_flyout = is_native_flyout_window_active();

  if (event == EVENT_SYSTEM_FOREGROUND) {
    if (maybe_suppress_native_edge_popup(hwnd, cls))
      return;
    if (is_taskview_suppression_active() &&
        (wcscmp(cls, L"MultitaskingViewFrame") == 0 ||
         (wcscmp(cls, kXamlIslandClass) == 0 &&
          belongs_to_explorer_fast(hwnd) &&
          should_preserve_xaml_island(hwnd)))) {
      dismiss_native_taskview_hwnd(hwnd);
    }
    return;
  }

  switch (event) {
    case EVENT_OBJECT_UNCLOAKED: {
      if (wcscmp(cls, kTaskbarClass) == 0 ||
          wcscmp(cls, kSecondaryTaskbarClass) == 0) {
        remember_explorer_taskbar_hwnd(hwnd);
        NativeTaskbar::on_uncloaked(hwnd);
        break;
      }
      if (maybe_suppress_native_edge_popup(hwnd, cls))
        break;
      // Only suppress native notification / Action Center CoreWindows from
      // ShellExperienceHost.exe — never kill Win+K Cast / Win+P Project or
      // user-invoked native flyouts.
      if (wcscmp(cls, kNotificationCenterClass) == 0 &&
          belongs_to_process(hwnd, kShellExperienceHost)) {
        const std::wstring title = window_title(hwnd);
        if (is_native_toast_notification_title(title.c_str())) {
          suppress_native_toast_window(hwnd);
        } else if (!allow_flyout &&
                   is_suppressed_shell_experience_title(title.c_str())) {
          suppress_window(hwnd);
        }
        break;
      }
      // Briefly dismiss Win11 native Task View if it fires concurrently with a
      // WINOME 3-finger touchscreen swipe-up (#60).
      if (is_taskview_suppression_active() &&
          (wcscmp(cls, L"MultitaskingViewFrame") == 0 ||
           (wcscmp(cls, kXamlIslandClass) == 0 &&
            belongs_to_explorer_fast(hwnd) &&
            should_preserve_xaml_island(hwnd) &&
            !is_top_snap_layout_bar_window(hwnd)))) {
        dismiss_native_taskview_hwnd(hwnd);
        break;
      }
      if (wcscmp(cls, kXamlIslandClass) == 0)
        apply_xaml_island_policy(hwnd, event, allow_flyout);
      break;
    }
    case EVENT_OBJECT_SHOW:
    case EVENT_OBJECT_CREATE: {
      bool is_taskbar = wcscmp(cls, kTaskbarClass) == 0 ||
                        wcscmp(cls, kSecondaryTaskbarClass) == 0;
      HWND taskbar_hwnd = is_taskbar ? hwnd : nullptr;
      if (!is_taskbar) {
        if (HWND parent = GetParent(hwnd)) {
          wchar_t pcls[kClassBuffer] = {0};
          if (GetClassNameW(parent, pcls, kClassBuffer) > 0) {
            is_taskbar = wcscmp(pcls, kTaskbarClass) == 0 ||
                         wcscmp(pcls, kSecondaryTaskbarClass) == 0;
            if (is_taskbar)
              taskbar_hwnd = parent;
          }
        }
      }
      if (!is_taskbar) {
        if (HWND root = GetAncestor(hwnd, GA_ROOT);
            root != nullptr && root != hwnd) {
          wchar_t rcls[kClassBuffer] = {0};
          if (GetClassNameW(root, rcls, kClassBuffer) > 0) {
            is_taskbar = wcscmp(rcls, kTaskbarClass) == 0 ||
                         wcscmp(rcls, kSecondaryTaskbarClass) == 0;
            if (is_taskbar)
              taskbar_hwnd = root;
          }
        }
      }
      if (is_taskbar) {
        remember_explorer_taskbar_hwnd(taskbar_hwnd);
        NativeTaskbar::rehide_now(taskbar_hwnd);
        break;
      }

      if (maybe_suppress_native_edge_popup(hwnd, cls))
        break;

      if (wcscmp(cls, kNotificationCenterClass) == 0 &&
          belongs_to_process(hwnd, kShellExperienceHost)) {
        const std::wstring title = window_title(hwnd);
        if (is_native_toast_notification_title(title.c_str())) {
          suppress_native_toast_window(hwnd);
        } else if (!allow_flyout &&
                   is_suppressed_shell_experience_title(title.c_str())) {
          suppress_window(hwnd);
        }
        break;
      }

      if (is_taskview_suppression_active() &&
          (wcscmp(cls, L"MultitaskingViewFrame") == 0 ||
           (wcscmp(cls, kXamlIslandClass) == 0 &&
            belongs_to_explorer_fast(hwnd) &&
            should_preserve_xaml_island(hwnd) &&
            !is_top_snap_layout_bar_window(hwnd)))) {
        dismiss_native_taskview_hwnd(hwnd);
        break;
      }
      if (wcscmp(cls, kXamlIslandClass) == 0)
        apply_xaml_island_policy(hwnd, event, allow_flyout);
      break;
    }
    default:
      break;
  }
}

void CALLBACK win_event_proc(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
                             LONG id_object, LONG id_child, DWORD thread,
                             DWORD time) {
  (void)hook;
  (void)thread;
  (void)time;

  if (g_session_locked.load(std::memory_order_acquire))
    return;

  // Only react to whole-window events; child-level events are irrelevant to
  // the shell surfaces we hide.
  if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF || hwnd == nullptr)
    return;

  if (event == EVENT_OBJECT_CLOAKED) {
    if (!is_edge_shell_suppression_active() &&
        is_hidden_edge_core_window(hwnd)) {
      try_restore_hidden_edge_core_window(hwnd, /*force_uncloaked=*/false);
    }
    return;
  }

  if (event == EVENT_SYSTEM_FOREGROUND) {
    if (!is_edge_shell_suppression_active() && !is_taskview_suppression_active())
      return;
  }

  // Ultra-fast early exit for LOCATIONCHANGE: only tracked Explorer taskbars
  // (catches Win11 Explorer sliding an already-visible taskbar back onscreen
  // on wallpaper/theme changes), tracked hardware OSD, or newly created
  // untitled Explorer XAML candidate HWND.
  if (event == EVENT_OBJECT_LOCATIONCHANGE) {
    if (is_tracked_explorer_taskbar_hwnd(hwnd)) {
      if (IsWindowVisible(hwnd))
        NativeTaskbar::rehide_now(hwnd);
      return;
    }
    if (is_tracked_toast_hwnd(hwnd)) {
      RECT rgn_box{};
      if (IsWindowVisible(hwnd) || GetWindowRgnBox(hwnd, &rgn_box) != NULLREGION)
        suppress_native_toast_window(hwnd);
      return;
    }
    if (is_edge_shell_suppression_active() &&
        !is_native_flyout_window_active() &&
        is_hidden_edge_core_window(hwnd)) {
      if (IsWindowVisible(hwnd))
        ShowWindowAsync(hwnd, SW_HIDE);
      return;
    }
    if (!is_watched_xaml_hwnd(hwnd))
      return;
  }

  on_window_event(event, hwnd);
}

std::thread g_hook_thread;

void hook_thread_main() {
  MSG dummy;
  PeekMessageW(&dummy, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
  g_hook_tid.store(GetCurrentThreadId(), std::memory_order_release);

  // Register each event class of interest separately rather than hooking the
  // entire EVENT_MIN..EVENT_MAX range: we only need creation/show/uncloak
  // notifications for top-level shell windows plus fast-filtered location
  // updates on the tracked singleton hardware OSD window.
  HWINEVENTHOOK hooks[] = {
      SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_CREATE, nullptr,
                      win_event_proc, 0, 0,
                      WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS),
      SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr,
                      win_event_proc, 0, 0,
                      WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS),
      SetWinEventHook(EVENT_OBJECT_UNCLOAKED, EVENT_OBJECT_UNCLOAKED, nullptr,
                      win_event_proc, 0, 0,
                      WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS),
      SetWinEventHook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_CLOAKED, nullptr,
                      win_event_proc, 0, 0,
                      WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS),
      SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE,
                      nullptr, win_event_proc, 0, 0,
                      WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS),
      SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                      nullptr, win_event_proc, 0, 0,
                      WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS),
  };

  UINT_PTR burst_timer = 0;
  uint64_t burst_until_tick = 0;

  // Pre-seed tracked Explorer taskbar HWNDs for O(1) LOCATIONCHANGE catching,
  // pre-suppress native ShellExperienceHost toast banners, cache persistent
  // UWP edge popup CoreWindows for Frame-0 pre-clipping, and pre-suppress any
  // pre-existing Explorer hardware OSD singleton window.
  seed_tracked_explorer_taskbars();
  seed_and_suppress_native_toasts();
  seed_cached_edge_core_windows();
  sweep_hardware_osd_now(/*full_enum=*/true);

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    if (msg.hwnd == nullptr && msg.message == kMsgRefreshEdgeCoreCache) {
      if (!g_session_locked.load(std::memory_order_acquire))
        seed_cached_edge_core_windows();
      continue;
    }
    if (msg.hwnd == nullptr && msg.message == kMsgSuppressHwOsdBurst) {
      if (!g_session_locked.load(std::memory_order_acquire)) {
        sweep_hardware_osd_now(/*full_enum=*/true);
        burst_until_tick = GetTickCount64() + kHwOsdBurstDurationMs;
        if (burst_timer == 0)
          burst_timer = SetTimer(nullptr, 0, kHwOsdBurstPollMs, nullptr);
      }
      continue;
    }
    if (msg.hwnd == nullptr && msg.message == WM_TIMER &&
        burst_timer != 0 && msg.wParam == burst_timer) {
      if (g_session_locked.load(std::memory_order_acquire) ||
          GetTickCount64() >= burst_until_tick) {
        KillTimer(nullptr, burst_timer);
        burst_timer = 0;
      } else {
        sweep_hardware_osd_now(/*full_enum=*/false);
      }
      continue;
    }
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  if (burst_timer != 0) {
    KillTimer(nullptr, burst_timer);
    burst_timer = 0;
  }

  for (HWINEVENTHOOK hook : hooks) {
    if (hook != nullptr)
      UnhookWinEvent(hook);
  }
  g_hook_tid.store(0, std::memory_order_release);
}

void on_win_event_hook_config_changed(void*) {
  win_event_hook_set_allow_snap_layouts_bar(
      get_config().allow_windows_snap_bar);
}

}  // namespace

void win_event_hook_set_allow_snap_layouts_bar(bool allow) {
  g_allow_snap_layouts_bar.store(allow, std::memory_order_release);
  if (allow)
    restore_suppressed_snap_bar_windows();
}

bool win_event_hook_get_allow_snap_layouts_bar() {
  return g_allow_snap_layouts_bar.load(std::memory_order_acquire);
}

void win_event_hook_set_session_locked(bool locked) {
  g_session_locked.store(locked, std::memory_order_release);
}

void win_event_hook_allow_native_flyout(DWORD duration_ms) {
  const uint64_t until = GetTickCount64() + static_cast<uint64_t>(duration_ms);
  uint64_t prev = g_allow_native_flyout_until_tick.load(std::memory_order_relaxed);
  while (until > prev &&
         !g_allow_native_flyout_until_tick.compare_exchange_weak(
             prev, until, std::memory_order_release, std::memory_order_relaxed)) {
  }
  win_event_hook_uncloak_suppressed_edge_popups();
}

bool win_event_hook_is_native_flyout_allowed() {
  return is_native_flyout_window_active();
}

void win_event_hook_suppress_native_taskview(DWORD duration_ms) {
  const uint64_t until = GetTickCount64() + static_cast<uint64_t>(duration_ms);
  uint64_t prev = g_suppress_taskview_until_tick.load(std::memory_order_relaxed);
  while (until > prev &&
         !g_suppress_taskview_until_tick.compare_exchange_weak(
             prev, until, std::memory_order_release,
             std::memory_order_relaxed)) {
  }
}

bool win_event_hook_is_taskview_suppressed() {
  return is_taskview_suppression_active();
}

void win_event_hook_uncloak_suppressed_taskview() {
  HWND h = g_cloaked_taskview_hwnd.exchange(nullptr, std::memory_order_acq_rel);
  if (h != nullptr && IsWindow(h)) {
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute(h, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
  }
}

void win_event_hook_suppress_edge_shell_popups(DWORD duration_ms) {
  const uint64_t until = GetTickCount64() + static_cast<uint64_t>(duration_ms);
  uint64_t prev =
      g_suppress_edge_popups_until_tick.load(std::memory_order_relaxed);
  while (until > prev &&
         !g_suppress_edge_popups_until_tick.compare_exchange_weak(
             prev, until, std::memory_order_release,
             std::memory_order_relaxed)) {
  }
  preclip_cached_edge_core_windows_now();
}

bool win_event_hook_is_edge_shell_suppressed() {
  return is_edge_shell_suppression_active();
}

void win_event_hook_remember_cloaked_edge_popup(HWND hwnd) {
  remember_cloaked_edge_popup(hwnd);
}

bool win_event_hook_has_uncloaked_edge_popup() {
  for (size_t i = 0; i < kMaxCachedEdgeCoreWindows; ++i) {
    HWND h = g_hidden_edge_core_windows[i].load(std::memory_order_acquire);
    if (h == nullptr || !IsWindow(h) || is_tracked_toast_hwnd(h))
      continue;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked,
                                        sizeof(cloaked))) &&
        (cloaked & 0x2u /* DWM_CLOAKED_SHELL */) == 0) {
      return true;
    }
  }
  for (size_t i = 0; i < kMaxCloakedEdgePopups; ++i) {
    HWND h = g_cloaked_edge_popups[i].load(std::memory_order_acquire);
    if (h == nullptr || !IsWindow(h) || is_tracked_toast_hwnd(h))
      continue;
    if (!IsWindowVisible(h))
      continue;
    wchar_t cls[64] = {};
    if (GetClassNameW(h, cls, 64) <= 0 ||
        wcscmp(cls, kNotificationCenterClass) != 0) {
      continue;
    }
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked,
                                        sizeof(cloaked))) &&
        (cloaked & 0x2u /* DWM_CLOAKED_SHELL */) == 0) {
      return true;
    }
  }
  return false;
}

void win_event_hook_uncloak_suppressed_edge_popups() {
  // Only restore WS_VISIBLE on pre-hidden UWP CoreWindows that are back to
  // DWM_CLOAKED_SHELL=0x2; any still-uncloaked entry remains silently hidden
  // until EVENT_OBJECT_CLOAKED fires or WINOME exits.
  restore_hidden_edge_core_windows(/*force_uncloaked=*/false);
  for (size_t i = 0; i < kMaxCloakedEdgePopups; ++i) {
    HWND h =
        g_cloaked_edge_popups[i].exchange(nullptr, std::memory_order_acq_rel);
    if (h != nullptr && IsWindow(h) && !is_tracked_toast_hwnd(h)) {
      SetWindowRgn(h, nullptr, FALSE);
      BOOL uncloak = FALSE;
      DwmSetWindowAttribute(h, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
    }
  }
}

void win_event_hook_suppress_hardware_osd_burst() {
  if (g_session_locked.load(std::memory_order_acquire))
    return;
  const uint64_t until = GetTickCount64() + kHwOsdBurstDurationMs;
  uint64_t prev = g_hw_osd_burst_until_tick.load(std::memory_order_relaxed);
  while (until > prev &&
         !g_hw_osd_burst_until_tick.compare_exchange_weak(
             prev, until, std::memory_order_release,
             std::memory_order_relaxed)) {
  }
  const DWORD tid = g_hook_tid.load(std::memory_order_acquire);
  if (tid != 0)
    PostThreadMessageW(tid, kMsgSuppressHwOsdBurst, 0, 0);
}

void start_win_event_hook() {
  win_event_hook_set_allow_snap_layouts_bar(
      get_config().allow_windows_snap_bar);
  add_config_listener(on_win_event_hook_config_changed, nullptr);
  if (!g_hook_thread.joinable())
    g_hook_thread = std::thread(hook_thread_main);
}

void restore_suppressed_shell_windows() {
  win_event_hook_uncloak_suppressed_taskview();
  restore_hidden_edge_core_windows(/*force_uncloaked=*/true);
  win_event_hook_uncloak_suppressed_edge_popups();
  restore_suppressed_toast_windows();
  restore_suppressed_snap_bar_windows();
  EnumWindows(restore_xaml_top_proc, 0);
  restore_immersive_shell_windows();
  g_hw_osd_hwnd.store(nullptr, std::memory_order_release);
  g_hw_osd_rgn_hwnd.store(nullptr, std::memory_order_release);
  for (size_t i = 0; i < kMaxWatchedXamls; ++i)
    g_watched_xamls[i].store(nullptr, std::memory_order_release);
  std::lock_guard<std::mutex> lk(g_hw_osd_rect_mu);
  g_hw_osd_rect_owner = nullptr;
  g_hw_osd_has_orig_rect = false;
}

void stop_win_event_hook() {
  remove_config_listener(on_win_event_hook_config_changed, nullptr);
  DWORD tid = g_hook_tid.exchange(0, std::memory_order_acq_rel);
  if (tid != 0)
    PostThreadMessageW(tid, WM_QUIT, 0, 0);
  if (g_hook_thread.joinable())
    g_hook_thread.join();
  restore_suppressed_shell_windows();
}

}  // namespace winome
