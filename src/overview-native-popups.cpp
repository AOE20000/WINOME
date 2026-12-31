// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "overview-native-popups.h"
#include "host-utils.h"
#include "overview.h"
#include "overview-trigger.h"
#include "win-event-hook.h"
#include "win32-string.h"

#include <dwmapi.h>
#include <shellapi.h>

#include <algorithm>
#include <cstring>
#include <cwchar>

namespace winome {

namespace {

void (*g_reclaim_focus_cb) (void) = nullptr;
gint64 g_suppress_native_taskview_until_us = 0;
gint64 g_suppress_native_edge_until_us = 0;
gint64 g_last_taskview_esc_us = 0;
gint64 g_last_start_win_toggle_us = 0;
guint g_taskview_suppress_timer = 0;
int g_edge_cleanup_retries = 0;
HWND g_overview_cloaked_taskview_hwnd = nullptr;
HWND g_overview_cloaked_edge_hwnd = nullptr;

bool
is_our_process_hwnd (HWND hwnd)
{
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  return pid == GetCurrentProcessId ();
}

void
reclaim_overview_focus_after_dismiss (void)
{
  if (g_reclaim_focus_cb != nullptr)
    g_reclaim_focus_cb ();
}

bool
try_toggle_touch_keyboard_com (HRESULT *out_hr)
{
  // ITipInvocation::Toggle (vtable slot 3: QI=0, AddRef=1, Release=2, Toggle=3).
  // Use bare vtable function pointers so GCC -O2 / LTO never devirtualizes a
  // local pure-virtual COM interface into a null/trap call.
  static constexpr CLSID kClsidUiHostNoLaunch = {
      0x4ce576fau, 0x83dcu, 0x4f88u,
      {0x95, 0x1c, 0x9d, 0x07, 0x82, 0xb4, 0xe3, 0xed}};
  static constexpr IID kIidTipInvocation = {
      0x37c994e7u, 0x432bu, 0x4834u,
      {0xa2, 0xf7, 0xdc, 0xe1, 0xf1, 0x3b, 0x83, 0x4b}};
  void *tip = nullptr;
  const HRESULT hr = CoCreateInstance (
      kClsidUiHostNoLaunch, nullptr, CLSCTX_INPROC_HANDLER | CLSCTX_LOCAL_SERVER,
      kIidTipInvocation, &tip);
  if (out_hr != nullptr)
    *out_hr = hr;
  if (SUCCEEDED (hr) && tip != nullptr) {
    auto **vtbl = *reinterpret_cast<void ***> (tip);
    if (vtbl != nullptr && vtbl[3] != nullptr && vtbl[2] != nullptr) {
      using ToggleFn = HRESULT (STDMETHODCALLTYPE *) (void *, HWND);
      using ReleaseFn = ULONG (STDMETHODCALLTYPE *) (void *);
      auto fn_toggle = reinterpret_cast<ToggleFn> (vtbl[3]);
      auto fn_release = reinterpret_cast<ReleaseFn> (vtbl[2]);
      const HRESULT thr = fn_toggle (tip, GetDesktopWindow ());
      fn_release (tip);
      if (out_hr != nullptr)
        *out_hr = thr;
      return SUCCEEDED (thr);
    }
  }
  return false;
}

gboolean
taskview_suppress_cleanup_cb (gpointer)
{
  const gint64 now_us = g_get_monotonic_time ();
  const gint64 max_until = std::max (g_suppress_native_taskview_until_us,
                                     g_suppress_native_edge_until_us);
  if (now_us < max_until) {
    const guint rem_ms = static_cast<guint> (
        std::clamp<gint64> ((max_until - now_us) / 1000LL + 10,
                            50, 2500));
    g_taskview_suppress_timer =
        g_timeout_add (rem_ms, taskview_suppress_cleanup_cb, nullptr);
    return G_SOURCE_REMOVE;
  }
  g_taskview_suppress_timer = 0;
  // Never uncover a suppressed Start Menu / Search / ShellExperienceHost popup
  // while it STILL holds foreground focus OR while any pre-clipped UWP
  // CoreWindow is still uncloaked (open or mid-close animation). Dismiss if
  // foreground and defer unclipping by 180ms (bounded to 8 retries) until
  // Windows restores DWM_CLOAKED_SHELL=0x2.
  HWND cur_fg = GetForegroundWindow ();
  const bool fg_is_popup = is_native_edge_popup_hwnd (cur_fg);
  const bool any_uncloaked = win_event_hook_has_uncloaked_edge_popup ();
  if (!win_event_hook_is_native_flyout_allowed () &&
      (fg_is_popup || any_uncloaked) &&
      g_edge_cleanup_retries < 8) {
    ++g_edge_cleanup_retries;
    if (fg_is_popup) {
      dismiss_native_edge_popups_if_visible ();
      reclaim_overview_focus_after_dismiss ();
    }
    g_taskview_suppress_timer =
        g_timeout_add (180, taskview_suppress_cleanup_cb, nullptr);
    return G_SOURCE_REMOVE;
  }
  g_edge_cleanup_retries = 0;
  win_event_hook_uncloak_suppressed_taskview ();
  win_event_hook_uncloak_suppressed_edge_popups ();
  if (g_overview_cloaked_taskview_hwnd != nullptr &&
      IsWindow (g_overview_cloaked_taskview_hwnd)) {
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute (g_overview_cloaked_taskview_hwnd, DWMWA_CLOAK,
                           &uncloak, sizeof (uncloak));
  }
  g_overview_cloaked_taskview_hwnd = nullptr;
  if (g_overview_cloaked_edge_hwnd != nullptr &&
      IsWindow (g_overview_cloaked_edge_hwnd)) {
    SetWindowRgn (g_overview_cloaked_edge_hwnd, nullptr, FALSE);
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute (g_overview_cloaked_edge_hwnd, DWMWA_CLOAK,
                           &uncloak, sizeof (uncloak));
  }
  g_overview_cloaked_edge_hwnd = nullptr;
  return G_SOURCE_REMOVE;
}

}  // namespace

void
overview_native_popups_set_reclaim_focus_cb (void (*cb) (void))
{
  g_reclaim_focus_cb = cb;
}

void
overview_native_popups_shutdown (void)
{
  if (g_taskview_suppress_timer != 0) {
    g_source_remove (g_taskview_suppress_timer);
    g_taskview_suppress_timer = 0;
  }
  if (g_overview_cloaked_taskview_hwnd != nullptr &&
      IsWindow (g_overview_cloaked_taskview_hwnd)) {
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute (g_overview_cloaked_taskview_hwnd, DWMWA_CLOAK,
                           &uncloak, sizeof (uncloak));
  }
  g_overview_cloaked_taskview_hwnd = nullptr;
  if (g_overview_cloaked_edge_hwnd != nullptr &&
      IsWindow (g_overview_cloaked_edge_hwnd)) {
    SetWindowRgn (g_overview_cloaked_edge_hwnd, nullptr, FALSE);
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute (g_overview_cloaked_edge_hwnd, DWMWA_CLOAK,
                           &uncloak, sizeof (uncloak));
  }
  g_overview_cloaked_edge_hwnd = nullptr;
  win_event_hook_uncloak_suppressed_taskview ();
  win_event_hook_uncloak_suppressed_edge_popups ();
  g_suppress_native_taskview_until_us = 0;
  g_suppress_native_edge_until_us = 0;
}

std::string
hwnd_class_utf8_diag (HWND h)
{
  if (h == nullptr || !IsWindow (h))
    return "<null>";
  wchar_t cls[96] = L"";
  if (GetClassNameW (h, cls, 96) <= 0)
    return "<unknown>";
  std::string u8 = wide_to_utf8 (cls);
  return u8.empty () ? "<empty>" : u8;
}

std::string
hwnd_process_basename_diag (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return {};
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  if (pid == 0)
    return {};
  HANDLE proc = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (proc == nullptr)
    return {};
  wchar_t path[MAX_PATH] = {};
  DWORD len = MAX_PATH;
  std::string out;
  if (QueryFullProcessImageNameW (proc, 0, path, &len) != 0 && len > 0) {
    std::wstring full (path, len);
    size_t sep = full.find_last_of (L'\\');
    std::wstring base =
        (sep != std::wstring::npos) ? full.substr (sep + 1) : full;
    out = wide_to_utf8 (base);
  }
  CloseHandle (proc);
  return out;
}

bool
is_uwp_or_shell_focus_window (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  wchar_t cls[64] = {};
  const int n = GetClassNameW (hwnd, cls, 63);
  if (n <= 0)
    return false;
  return wcscmp (cls, L"Windows.UI.Core.CoreWindow") == 0 ||
         wcscmp (cls, L"ApplicationFrameWindow") == 0;
}

bool
is_touch_keyboard_hwnd (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  wchar_t cls[96] = {};
  if (GetClassNameW (hwnd, cls, 96) > 0) {
    if (_wcsicmp (cls, L"IPTip_Main_Window") == 0)
      return true;
  }
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  if (pid == 0)
    return false;
  HANDLE hp = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (hp == nullptr)
    return false;
  wchar_t path[MAX_PATH] = {};
  DWORD sz = MAX_PATH;
  bool match = false;
  if (QueryFullProcessImageNameW (hp, 0, path, &sz) && sz > 0) {
    const wchar_t *base = wcsrchr (path, L'\\');
    const wchar_t *name = (base != nullptr) ? (base + 1) : path;
    if (_wcsicmp (name, L"TextInputHost.exe") == 0 ||
        _wcsicmp (name, L"TabTip.exe") == 0) {
      match = true;
    }
  }
  CloseHandle (hp);
  return match;
}

bool
is_touch_keyboard_visible_now (void)
{
  // IFrameworkInputPane::Location (vtable slot 6: QI=0, AddRef=1, Release=2,
  // Advise=3, AdviseWithHWND=4, Unadvise=5, Location=6).
  // Use bare vtable function pointers (never a local C++ abstract struct) to
  // stay 100% immune to GCC -O2 / LTO devirtualization (docs/pitfalls.md).
  static constexpr CLSID kClsidFrameworkInputPane = {
      0xd5120aa3u, 0x46bau, 0x44c5u,
      {0x82, 0x2d, 0xca, 0x80, 0x92, 0xc1, 0xfc, 0x72}};
  static constexpr IID kIidFrameworkInputPane = {
      0x5752238bu, 0x24f0u, 0x495au,
      {0x82, 0xf1, 0x2f, 0xd5, 0x93, 0x05, 0x67, 0x96}};
  void *pane = nullptr;
  bool visible = false;
  if (SUCCEEDED (CoCreateInstance (kClsidFrameworkInputPane, nullptr,
                                   CLSCTX_INPROC_SERVER,
                                   kIidFrameworkInputPane, &pane)) &&
      pane != nullptr) {
    auto **vtbl = *reinterpret_cast<void ***> (pane);
    if (vtbl != nullptr && vtbl[6] != nullptr && vtbl[2] != nullptr) {
      using LocationFn = HRESULT (STDMETHODCALLTYPE *) (void *, RECT *);
      using ReleaseFn = ULONG (STDMETHODCALLTYPE *) (void *);
      auto fn_location = reinterpret_cast<LocationFn> (vtbl[6]);
      auto fn_release = reinterpret_cast<ReleaseFn> (vtbl[2]);
      RECT rc{};
      if (SUCCEEDED (fn_location (pane, &rc)) && rc.right > rc.left &&
          rc.bottom > rc.top) {
        visible = true;
      }
      fn_release (pane);
    }
  }
  return visible;
}

bool
is_native_task_view_hwnd (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  wchar_t cls[128] = {};
  if (GetClassNameW (hwnd, cls, 128) <= 0)
    return false;
  wchar_t title[128] = {};
  GetWindowTextW (hwnd, title, 128);
  if (is_native_task_view_class_or_title (cls, title))
    return true;
  if (_wcsicmp (cls, L"XamlExplorerHostIslandWindow") == 0) {
    RECT r{};
    if (GetWindowRect (hwnd, &r)) {
      HMONITOR mon = MonitorFromWindow (hwnd, MONITOR_DEFAULTTONEAREST);
      MONITORINFO mi{};
      mi.cbSize = sizeof (mi);
      if (mon != nullptr && GetMonitorInfoW (mon, &mi)) {
        const int mw = mi.rcMonitor.right - mi.rcMonitor.left;
        const int mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
        if ((r.right - r.left) >= (mw * 7) / 10 &&
            (r.bottom - r.top) >= (mh * 7) / 10) {
          return true;
        }
      }
    }
  }
  return false;
}

bool
is_native_edge_popup_hwnd (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  if (is_our_process_hwnd (hwnd))
    return false;
  wchar_t cls[128] = {};
  if (GetClassNameW (hwnd, cls, 128) <= 0)
    return false;
  wchar_t title[128] = {};
  GetWindowTextW (hwnd, title, 128);
  std::wstring exe_base;
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  if (pid != 0) {
    HANDLE proc = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc != nullptr) {
      wchar_t path[MAX_PATH] = {};
      DWORD len = MAX_PATH;
      if (QueryFullProcessImageNameW (proc, 0, path, &len) != 0) {
        std::wstring full (path);
        size_t sep = full.find_last_of (L'\\');
        exe_base = (sep != std::wstring::npos) ? full.substr (sep + 1) : full;
      }
      CloseHandle (proc);
    }
  }
  return is_native_edge_popup_process_or_class (exe_base.c_str (), cls, title);
}

bool
is_native_taskview_suppression_active (gint64 now_us)
{
  return now_us <= g_suppress_native_taskview_until_us;
}

bool
is_native_edge_suppression_active (gint64 now_us)
{
  return now_us <= g_suppress_native_edge_until_us;
}

void
dismiss_native_task_view_if_visible (void)
{
  const gint64 now_us = g_get_monotonic_time ();
  HWND fg = GetForegroundWindow ();
  if (is_native_task_view_hwnd (fg)) {
    // Win11 XamlExplorerHostIslandWindow ignores top-level WM_KEYDOWN; cloak
    // immediately so it never flashes visibly, then inject a real SendInput
    // VK_ESCAPE tagged with WINOME's bypass marker so WH_KEYBOARD_LL passes it
    // straight to the foreground Task View InputSite without closing Overview (#60).
    if (g_overview_cloaked_taskview_hwnd != nullptr &&
        g_overview_cloaked_taskview_hwnd != fg &&
        IsWindow (g_overview_cloaked_taskview_hwnd)) {
      BOOL uncloak = FALSE;
      DwmSetWindowAttribute (g_overview_cloaked_taskview_hwnd, DWMWA_CLOAK,
                             &uncloak, sizeof (uncloak));
    }
    BOOL cloak = TRUE;
    DwmSetWindowAttribute (fg, DWMWA_CLOAK, &cloak, sizeof (cloak));
    g_overview_cloaked_taskview_hwnd = fg;
    win_event_hook_remember_cloaked_edge_popup (fg);
    if (g_last_taskview_esc_us == 0 ||
        (now_us - g_last_taskview_esc_us) >= 140LL * 1000) {
      g_last_taskview_esc_us = now_us;
      send_synthetic_escape_bypassing_hook ();
      g_print ("[touch-desk] dismissed native Task View via synthetic ESC "
               "(fg=%p cls=%s)\n",
               static_cast<void *> (fg), hwnd_class_utf8_diag (fg).c_str ());
      for (guint delay_ms : {55u, 150u}) {
        g_timeout_add (
            delay_ms,
            +[] (gpointer) -> gboolean {
              reclaim_overview_focus_after_dismiss ();
              return G_SOURCE_REMOVE;
            },
            nullptr);
      }
    }
    return;
  }

  // Fallback: if MultitaskingViewFrame is visible behind/beside Overview,
  // post Escape to it and any child InputSite window.
  HWND visible_tv = nullptr;
  EnumWindows (
      +[] (HWND hwnd, LPARAM lp) -> BOOL {
        if (!IsWindowVisible (hwnd))
          return TRUE;
        if (!is_native_task_view_hwnd (hwnd))
          return TRUE;
        *reinterpret_cast<HWND *> (lp) = hwnd;
        return FALSE;
      },
      reinterpret_cast<LPARAM> (&visible_tv));
  if (visible_tv != nullptr) {
    PostMessageW (visible_tv, WM_KEYDOWN, VK_ESCAPE, 0);
    PostMessageW (visible_tv, WM_KEYUP, VK_ESCAPE, 0);
    EnumChildWindows (
        visible_tv,
        +[] (HWND child, LPARAM) -> BOOL {
          PostMessageW (child, WM_KEYDOWN, VK_ESCAPE, 0);
          PostMessageW (child, WM_KEYUP, VK_ESCAPE, 0);
          return TRUE;
        },
        0);
    reclaim_overview_focus_after_dismiss ();
  }
}

void
dismiss_native_edge_popups_if_visible (void)
{
  if (win_event_hook_is_native_flyout_allowed ())
    return;
  const gint64 now_us = g_get_monotonic_time ();
  HWND fg = GetForegroundWindow ();
  if (is_native_edge_popup_hwnd (fg)) {
    const bool is_core = is_uwp_or_shell_focus_window (fg);
    const std::string fg_exe = hwnd_process_basename_diag (fg);
    const bool is_start_host =
        (_stricmp (fg_exe.c_str (), "StartMenuExperienceHost.exe") == 0);
    DWORD cloaked_flags = 0;
    (void) DwmGetWindowAttribute (fg, DWMWA_CLOAKED, &cloaked_flags,
                                  sizeof (cloaked_flags));
    const bool shell_open = ((cloaked_flags & 0x2u /* DWM_CLOAKED_SHELL */) == 0);

    if (g_last_taskview_esc_us == 0 ||
        (now_us - g_last_taskview_esc_us) >= 140LL * 1000) {
      const bool had_recent_esc =
          (g_last_taskview_esc_us != 0 &&
           (now_us - g_last_taskview_esc_us) < 900LL * 1000);
      g_last_taskview_esc_us = now_us;

      // 1) Bypassed VK_ESCAPE (closes SearchHost / ShellExperienceHost / keyboard Start).
      send_synthetic_escape_bypassing_hook ();

      // 2) Light-dismiss via Windows Desktop (Progman) focus transfer: Explorer's
      //    own desktop window can pull foreground from touch-opened Start Menu
      //    even when WS_EX_TOOLWINDOW Overview cannot, immediately setting
      //    DWM_CLOAKED_SHELL=0x2.
      if (HWND shell_win = GetShellWindow ()) {
        if (shell_win != fg && IsWindow (shell_win)) {
          AllowSetForegroundWindow (ASFW_ANY);
          SetForegroundWindow (shell_win);
        }
      }

      // 3) If StartMenuExperienceHost.exe STILL holds foreground AND is verified
      //    shell-open ((cloaked & 0x2) == 0) after an earlier ESC failed, send
      //    at most ONE bypassed VK_LWIN toggle tap per gesture to close it cleanly.
      if (is_start_host && shell_open && had_recent_esc &&
          GetForegroundWindow () == fg &&
          (g_last_start_win_toggle_us == 0 ||
           (now_us - g_last_start_win_toggle_us) >= 1400LL * 1000)) {
        g_last_start_win_toggle_us = now_us;
        send_synthetic_win_tap_bypassing_hook ();
        g_print ("[touch-edge] closed sticky Start Menu via verified Win toggle "
                 "(fg=%p)\n",
                 static_cast<void *> (fg));
      } else {
        g_print ("[touch-edge] dismissed native edge popup via ESC+desktop "
                 "(fg=%p cls=%s exe=%s)\n",
                 static_cast<void *> (fg), hwnd_class_utf8_diag (fg).c_str (),
                 fg_exe.c_str ());
      }

      for (guint delay_ms : {55u, 150u}) {
        g_timeout_add (
            delay_ms,
            +[] (gpointer) -> gboolean {
              reclaim_overview_focus_after_dismiss ();
              return G_SOURCE_REMOVE;
            },
            nullptr);
      }
    }
    if (g_overview_cloaked_edge_hwnd != nullptr &&
        g_overview_cloaked_edge_hwnd != fg &&
        IsWindow (g_overview_cloaked_edge_hwnd)) {
      DWORD prev_cl = 0;
      if (SUCCEEDED (DwmGetWindowAttribute (g_overview_cloaked_edge_hwnd,
                                            DWMWA_CLOAKED, &prev_cl,
                                            sizeof (prev_cl))) &&
          (prev_cl & 0x2u /* DWM_CLOAKED_SHELL */) != 0) {
        SetWindowRgn (g_overview_cloaked_edge_hwnd, nullptr, FALSE);
        BOOL uncloak = FALSE;
        DwmSetWindowAttribute (g_overview_cloaked_edge_hwnd, DWMWA_CLOAK,
                               &uncloak, sizeof (uncloak));
      }
    }
    BOOL cloak = TRUE;
    DwmSetWindowAttribute (fg, DWMWA_CLOAK, &cloak, sizeof (cloak));
    g_overview_cloaked_edge_hwnd = fg;
    win_event_hook_remember_cloaked_edge_popup (fg);
    if (!is_core) {
      wchar_t exe_buf[MAX_PATH] = {};
      bool is_uwp_flyout = false;
      DWORD fg_pid = 0;
      GetWindowThreadProcessId (fg, &fg_pid);
      if (fg_pid != 0) {
        HANDLE hp = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, fg_pid);
        if (hp != nullptr) {
          DWORD n = MAX_PATH;
          if (QueryFullProcessImageNameW (hp, 0, exe_buf, &n) != 0) {
            const wchar_t *base = wcsrchr (exe_buf, L'\\');
            is_uwp_flyout =
                is_uwp_shell_flyout_process (base != nullptr ? base + 1 : exe_buf);
          }
          CloseHandle (hp);
        }
      }
      if (!is_uwp_flyout)
        ShowWindowAsync (fg, SW_HIDE);
    }
  }
}

void
arm_native_taskview_suppression (gint64 duration_ms)
{
  const gint64 target_us = g_get_monotonic_time () + duration_ms * 1000LL;
  if (target_us > g_suppress_native_taskview_until_us)
    g_suppress_native_taskview_until_us = target_us;
  // Event-driven suppression via win-event-hook.cpp (zero 60ms EnumWindows
  // main-thread polling during Overview animations); schedule a single cleanup
  // timer at window expiry to uncloak any suppressed Task View HWND.
  win_event_hook_suppress_native_taskview (static_cast<DWORD> (duration_ms));
  if (g_taskview_suppress_timer == 0) {
    const guint delay_ms =
        static_cast<guint> (std::clamp<gint64> (duration_ms + 20, 60, 3000));
    g_taskview_suppress_timer =
        g_timeout_add (delay_ms, taskview_suppress_cleanup_cb, nullptr);
  }
}

void
arm_native_edge_popup_suppression (gint64 duration_ms)
{
  g_edge_cleanup_retries = 0;
  const gint64 target_us = g_get_monotonic_time () + duration_ms * 1000LL;
  if (target_us > g_suppress_native_edge_until_us)
    g_suppress_native_edge_until_us = target_us;
  win_event_hook_suppress_edge_shell_popups (static_cast<DWORD> (duration_ms));
  if (g_taskview_suppress_timer == 0) {
    const guint delay_ms =
        static_cast<guint> (std::clamp<gint64> (duration_ms + 20, 60, 3000));
    g_taskview_suppress_timer =
        g_timeout_add (delay_ms, taskview_suppress_cleanup_cb, nullptr);
  }
}

void
invoke_native_touch_keyboard_best_effort (void)
{
  static gint64 s_last_invoke_us = 0;
  const gint64 now_us = g_get_monotonic_time ();
  if (s_last_invoke_us > 0 && (now_us - s_last_invoke_us) < 700000)
    return;
  s_last_invoke_us = now_us;

  // Defer 60ms so focus_overview_for_search() finishes placing Win32 focus on
  // m_hwnd / m_search before Windows pops up TextInputHost.exe.
  g_timeout_add (
      60,
      +[] (gpointer) -> gboolean {
        if (!overview_active ())
          return G_SOURCE_REMOVE;
        if (is_touch_keyboard_visible_now ()) {
          g_print ("[ov-kbd] touch keyboard already visible\n");
          return G_SOURCE_REMOVE;
        }
        const bool tip_host_present =
            (FindWindowW (L"IPTip_Main_Window", nullptr) != nullptr);
        HRESULT hr = E_FAIL;
        if (tip_host_present && try_toggle_touch_keyboard_com (&hr)) {
          g_print ("[ov-kbd] ITipInvocation::Toggle ok (host present)\n");
          return G_SOURCE_REMOVE;
        }
        // Cold-start TabTip.exe in Medium IL (user desktop session) so
        // TextInputHost.exe launches and appears reliably even when winome.exe
        // runs elevated (High IL).
        static const wchar_t *kTabTipPath =
            L"C:\\Program Files\\Common Files\\Microsoft Shared\\ink\\TabTip.exe";
        bool launched = false;
        if (GetFileAttributesW (kTabTipPath) != INVALID_FILE_ATTRIBUTES) {
          launched = shell_execute_deelevated (kTabTipPath, L"", L"",
                                               SW_SHOWNORMAL);
          if (!launched) {
            launched = (reinterpret_cast<INT_PTR> (ShellExecuteW (
                            nullptr, L"open", kTabTipPath, nullptr, nullptr,
                            SW_SHOWNORMAL)) > 32);
          }
        }
        g_print ("[ov-kbd] TabTip launch=%d (prev_host=%d com_hr=0x%08lx)\n",
                 launched ? 1 : 0, tip_host_present ? 1 : 0,
                 static_cast<unsigned long> (hr));
        if (launched) {
          // If TabTip.exe cold-started silently without popping up, toggle it
          // open once its COM server finishes initializing.
          g_timeout_add (
              350,
              +[] (gpointer) -> gboolean {
                if (!overview_active () || is_touch_keyboard_visible_now ())
                  return G_SOURCE_REMOVE;
                HRESULT hr2 = E_FAIL;
                const bool ok2 = try_toggle_touch_keyboard_com (&hr2);
                g_print ("[ov-kbd] post-launch Toggle ok=%d hr=0x%08lx\n",
                         ok2 ? 1 : 0, static_cast<unsigned long> (hr2));
                return G_SOURCE_REMOVE;
              },
              nullptr);
        }
        return G_SOURCE_REMOVE;
      },
      nullptr);
}

}  // namespace winome
