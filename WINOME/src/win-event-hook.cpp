// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// WinEventHook that keeps the native Windows UI hidden when Explorer
// recreates it.

#include "win-event-hook.h"

#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <string>
#include <thread>

#include "native-taskbar.h"
#include "system-worker-proxy.h"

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

std::wstring window_title(HWND hwnd) {
  wchar_t buffer[kClassBuffer] = {0};
  int len = GetWindowTextW(hwnd, buffer, kClassBuffer);
  return std::wstring(buffer, static_cast<size_t>(len > 0 ? len : 0));
}

// Returns true if the executable image backing @hwnd is named @name.
bool belongs_to_process(HWND hwnd, const wchar_t* name) {
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0)
    return false;

  HANDLE process =
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (process == nullptr)
    return false;

  wchar_t path[kPathBuffer] = {0};
  DWORD path_len = kPathBuffer;
  bool ok = QueryFullProcessImageNameW(process, 0, path, &path_len) != 0;
  CloseHandle(process);
  if (!ok)
    return false;

  std::wstring full(path);
  size_t sep = full.find_last_of(L'\\');
  std::wstring base = (sep != std::wstring::npos)
                          ? full.substr(sep + 1)
                          : full;
  return _wcsicmp(base.c_str(), name) == 0;
}

// True when @hwnd covers its entire monitor: the Alt-Tab/Task View switcher
// is a fullscreen XAML island that must NOT be suppressed like the small
// Explorer flyouts.
bool covers_its_monitor(HWND hwnd) {
  RECT r;
  if (!GetWindowRect(hwnd, &r))
    return false;

  HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfo(mon, &mi))
    return false;

  constexpr int kTolerance = 8;
  return r.left <= mi.rcMonitor.left + kTolerance &&
         r.top <= mi.rcMonitor.top + kTolerance &&
         r.right >= mi.rcMonitor.right - kTolerance &&
         r.bottom >= mi.rcMonitor.bottom - kTolerance;
}

// Hides top-level shell flyout @hwnd WITHOUT hiding its child XAML Islands
// hosts (DesktopWindowContentBridge / InputSite). Explorer only calls
// ShowWindow(top, SW_SHOW) when re-displaying its singleton volume/brightness
// flyout and never re-shows hidden child bridges, so hiding child hosts would
// leave the native Win11 flyout permanently invisible after WINOME exits.
void suppress_window(HWND hwnd, bool notify_hw_flyout = false) {
  if (notify_hw_flyout) {
    RECT wr{};
    if (GetWindowRect(hwnd, &wr)) {
      HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
      MONITORINFO mi{};
      mi.cbSize = sizeof(mi);
      if (mon != nullptr && GetMonitorInfoW(mon, &mi) &&
          is_hardware_osd_flyout_rect(wr, mi.rcMonitor)) {
        system_proxy_note_hardware_flyout_suppressed();
      }
    }
  }
  ShowWindowAsync(hwnd, SW_HIDE);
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
  if (GetClassNameW(hwnd, cls, kClassBuffer) > 0 &&
      wcscmp(cls, kXamlIslandClass) == 0) {
    // Re-enable any DesktopWindowContentBridge / InputSite children that a
    // prior session hid while keeping the top-level island itself hidden so
    // no stale flyout flashes on exit.
    EnumChildWindows(hwnd, restore_xaml_child_proc, 0);
  }
  return TRUE;
}

void on_window_event(DWORD event, HWND hwnd) {
  wchar_t cls[kClassBuffer] = {0};
  const int cls_len = GetClassNameW(hwnd, cls, kClassBuffer);
  if (cls_len <= 0)
    return;

  switch (event) {
    case EVENT_OBJECT_UNCLOAKED: {
      if (wcscmp(cls, kTaskbarClass) == 0 ||
          wcscmp(cls, kSecondaryTaskbarClass) == 0) {
        NativeTaskbar::on_uncloaked(hwnd);
        break;
      }
      // Notification center / notification previews reappear uncloaked.
      if (wcscmp(cls, kNotificationCenterClass) == 0 &&
          belongs_to_process(hwnd, kShellExperienceHost)) {
        ShowWindowAsync(hwnd, SW_HIDE);
        break;
      }
      // Win11 singleton hardware volume/brightness OSD reappears via uncloak
      // on explorer.exe's untitled XamlExplorerHostIslandWindow.
      if (wcscmp(cls, kXamlIslandClass) == 0 &&
          window_title(hwnd).empty() &&
          !covers_its_monitor(hwnd) &&
          belongs_to_process(hwnd, L"explorer.exe")) {
        suppress_window(hwnd, /*notify_hw_flyout=*/true);
      }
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
        NativeTaskbar::rehide_now(taskbar_hwnd);
        break;
      }

      // Suppress XAML islands (flyouts, notification center) EXCEPT the
      // fullscreen Alt-Tab/Task View switcher, which must keep working.
      if (wcscmp(cls, kXamlIslandClass) == 0 && !covers_its_monitor(hwnd)) {
        const bool is_hw_flyout =
            (event == EVENT_OBJECT_SHOW) &&
            window_title(hwnd).empty() &&
            belongs_to_process(hwnd, L"explorer.exe");
        suppress_window(hwnd, is_hw_flyout);
      }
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

  // Only react to whole-window events; child-level events are irrelevant to
  // the shell surfaces we hide.
  if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF || hwnd == nullptr)
    return;

  on_window_event(event, hwnd);
}

std::thread g_hook_thread;
std::atomic<DWORD> g_hook_tid{0};

void hook_thread_main() {
  MSG dummy;
  PeekMessageW(&dummy, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
  g_hook_tid.store(GetCurrentThreadId(), std::memory_order_release);

  // Register each event class of interest separately rather than hooking the
  // entire EVENT_MIN..EVENT_MAX range: we only need creation/show/uncloak
  // notifications for top-level shell windows.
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
  };

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  for (HWINEVENTHOOK hook : hooks) {
    if (hook != nullptr)
      UnhookWinEvent(hook);
  }
  g_hook_tid.store(0, std::memory_order_release);
}

}  // namespace

void start_win_event_hook() {
  if (!g_hook_thread.joinable())
    g_hook_thread = std::thread(hook_thread_main);
}

void restore_suppressed_shell_windows() {
  EnumWindows(restore_xaml_top_proc, 0);
}

void stop_win_event_hook() {
  DWORD tid = g_hook_tid.exchange(0, std::memory_order_acq_rel);
  if (tid != 0)
    PostThreadMessageW(tid, WM_QUIT, 0, 0);
  if (g_hook_thread.joinable())
    g_hook_thread.join();
  restore_suppressed_shell_windows();
}

}  // namespace winome
