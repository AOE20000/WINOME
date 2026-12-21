// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Hides and restores the native Windows taskbar (Shell_TrayWnd).

#include "native-taskbar.h"

#include <dwmapi.h>
#include <shellapi.h>

#include <chrono>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace winome {

namespace {

constexpr wchar_t kPrimaryTaskbarClass[] = L"Shell_TrayWnd";
constexpr wchar_t kSecondaryTaskbarClass[] = L"Shell_SecondaryTrayWnd";
constexpr DWORD kRehideIntervalMs = 1000;
constexpr uint64_t kAutohideAssertMinGapMs = 4000;
constexpr int kClassBuffer = 256;
#ifndef ABM_GETAUTOHIDEBAREX
constexpr DWORD kAbmGetAutoHideBarEx = 0x0000000B;
#else
constexpr DWORD kAbmGetAutoHideBarEx = ABM_GETAUTOHIDEBAREX;
#endif

std::atomic<uint64_t> g_last_autohide_check_ms{0};
std::unordered_map<HWND, uint64_t> g_per_hwnd_hide_ms;
std::mutex g_clip_mu;
std::unordered_set<HWND> g_clipped_taskbars;

// Attach a 0x0 empty clip region to Explorer's taskbar HWND while hidden so
// even if Explorer re-shows Shell_TrayWnd / Shell_SecondaryTrayWnd during a
// heavy automatic wallpaper slideshow / ImmersiveColorSet reload (before our
// async SW_HIDE is dequeued), DWM composites 0 pixels and 0 clicks are caught.
void clip_taskbar_region(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  {
    std::lock_guard<std::mutex> lk(g_clip_mu);
    if (g_clipped_taskbars.count(hwnd) > 0)
      return;
  }
  if (HRGN empty_rgn = CreateRectRgn(0, 0, 0, 0)) {
    if (SetWindowRgn(hwnd, empty_rgn, FALSE) != 0) {
      std::lock_guard<std::mutex> lk(g_clip_mu);
      g_clipped_taskbars.insert(hwnd);
    } else {
      DeleteObject(empty_rgn);
    }
  }
}

void unclip_taskbar_region(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  SetWindowRgn(hwnd, nullptr, TRUE);
  std::lock_guard<std::mutex> lk(g_clip_mu);
  g_clipped_taskbars.erase(hwnd);
}

void clear_clipped_taskbars_tracking() {
  std::lock_guard<std::mutex> lk(g_clip_mu);
  g_clipped_taskbars.clear();
}

// Find Explorer's real primary Shell_TrayWnd, always skipping any self-hosted
// Shell_TrayWnd window owned by the current process (tray-host.cpp).
HWND find_explorer_primary_taskbar() {
  const DWORD self_pid = GetCurrentProcessId();
  HWND cur = nullptr;
  while ((cur = FindWindowExW(nullptr, cur, kPrimaryTaskbarClass, nullptr)) !=
         nullptr) {
    DWORD pid = 0;
    GetWindowThreadProcessId(cur, &pid);
    if (pid != 0 && pid != self_pid && GetWindowTextLengthW(cur) == 0)
      return cur;
  }
  return nullptr;
}

// Immediately clip to 0x0 and post SW_HIDE to EVERY Explorer taskbar (primary
// + all secondary monitors). Matching WinRust #252, always hiding primary and
// all secondary taskbars together prevents Explorer's 5Hz bounce-back loop.
// Clipping even already-hidden taskbars prevents 1-frame / slideshow flashes.
bool hide_all_visible_taskbars_async() {
  bool any_hidden = false;
  HWND primary = find_explorer_primary_taskbar();
  if (primary != nullptr) {
    clip_taskbar_region(primary);
    if (IsWindowVisible(primary)) {
      ShowWindowAsync(primary, SW_HIDE);
      any_hidden = true;
    }
  }
  HWND sec = nullptr;
  while ((sec = FindWindowExW(nullptr, sec, kSecondaryTaskbarClass, nullptr)) !=
         nullptr) {
    DWORD pid = 0;
    GetWindowThreadProcessId(sec, &pid);
    if (pid != 0 && pid != GetCurrentProcessId() &&
        GetWindowTextLengthW(sec) == 0) {
      clip_taskbar_region(sec);
      if (IsWindowVisible(sec)) {
        ShowWindowAsync(sec, SW_HIDE);
        any_hidden = true;
      }
    }
  }
  return any_hidden;
}

// EnumWindows callback: collects every top-level window whose class is one of
// the taskbar classes and whose title is empty (the tray window has no title
// text; a titled window with the same class is a different shell surface).
BOOL CALLBACK collect_taskbar(HWND hwnd, LPARAM lparam) {
  auto* out = reinterpret_cast<std::vector<HWND>*>(lparam);
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0 || pid == GetCurrentProcessId())
    return TRUE;
  wchar_t cls[kClassBuffer] = {0};
  if (GetClassNameW(hwnd, cls, kClassBuffer) == 0)
    return TRUE;

  const bool is_primary = wcscmp(cls, kPrimaryTaskbarClass) == 0;
  const bool is_secondary = wcscmp(cls, kSecondaryTaskbarClass) == 0;
  if (!is_primary && !is_secondary)
    return TRUE;

  std::wstring title(kClassBuffer, L'\0');
  int len = GetWindowTextW(hwnd, title.data(), kClassBuffer);
  if (len > 0)
    return TRUE;  // not a bare taskbar surface

  out->push_back(hwnd);
  return TRUE;
}

bool is_primary_taskbar_hwnd(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return false;
  wchar_t cls[kClassBuffer] = {0};
  return GetClassNameW(hwnd, cls, kClassBuffer) > 0 &&
         wcscmp(cls, kPrimaryTaskbarClass) == 0;
}

struct EdgeAutoHideProbe {
  bool self_registered = false;
  bool other_occupied = false;
};

struct MonitorEdgeProbeCtx {
  HWND primary_hwnd = nullptr;
  UINT edge = ABE_BOTTOM;
  EdgeAutoHideProbe result{};
};

BOOL CALLBACK probe_monitor_autohide_edge(HMONITOR, HDC, LPRECT rc, LPARAM lp) {
  auto* ctx = reinterpret_cast<MonitorEdgeProbeCtx*>(lp);
  if (ctx == nullptr || rc == nullptr)
    return TRUE;
  APPBARDATA abd{};
  abd.cbSize = sizeof(APPBARDATA);
  abd.uEdge = ctx->edge;
  abd.rc = *rc;
  HWND owner = reinterpret_cast<HWND>(
      SHAppBarMessage(kAbmGetAutoHideBarEx, &abd));
  if (owner != nullptr && IsWindow(owner) != FALSE) {
    if (owner == ctx->primary_hwnd)
      ctx->result.self_registered = true;
    else
      ctx->result.other_occupied = true;
  }
  return TRUE;
}

EdgeAutoHideProbe probe_taskbar_edge_autohide(HWND primary_hwnd, UINT edge) {
  EdgeAutoHideProbe res{};
  APPBARDATA edge_abd{};
  edge_abd.cbSize = sizeof(APPBARDATA);
  edge_abd.uEdge = edge;
  HWND other = reinterpret_cast<HWND>(
      SHAppBarMessage(ABM_GETAUTOHIDEBAR, &edge_abd));
  if (other != nullptr && IsWindow(other) != FALSE) {
    if (other == primary_hwnd)
      res.self_registered = true;
    else
      res.other_occupied = true;
  }
  MonitorEdgeProbeCtx mctx{primary_hwnd, edge, res};
  EnumDisplayMonitors(nullptr, nullptr, probe_monitor_autohide_edge,
                      reinterpret_cast<LPARAM>(&mctx));
  return mctx.result;
}

bool is_taskbar_cloaked(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return false;
  BOOL cloaked = FALSE;
  return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                         sizeof(cloaked))) &&
         cloaked != FALSE;
}

bool cloak_visible_taskbar_if_needed(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd) || !IsWindowVisible(hwnd))
    return false;
  if (!is_taskbar_cloaked(hwnd)) {
    BOOL cloak = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
  }
  return true;
}

bool is_overflow_flyout_window_open() {
  if (HWND w = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr)) {
    if (IsWindowVisible(w) != FALSE)
      return true;
  }
  if (HWND w = FindWindowW(L"NotifyIconOverflowWindow", nullptr)) {
    if (IsWindowVisible(w) != FALSE)
      return true;
  }
  return false;
}

bool ensure_primary_autohide_state(HWND hwnd,
                                   std::atomic<DWORD>* applied_pid,
                                   bool bypass_cooldown = false) {
  if (!is_primary_taskbar_hwnd(hwnd))
    return false;
  DWORD exp_pid = 0;
  GetWindowThreadProcessId(hwnd, &exp_pid);
  if (applied_pid != nullptr && exp_pid != 0 &&
      applied_pid->load(std::memory_order_acquire) == exp_pid) {
    return false;
  }
  const uint64_t now_ms = GetTickCount64();
  if (!bypass_cooldown) {
    const uint64_t prev = g_last_autohide_check_ms.load(std::memory_order_acquire);
    if (prev != 0 && now_ms >= prev &&
        (now_ms - prev) < kAutohideAssertMinGapMs) {
      return false;
    }
  }
  g_last_autohide_check_ms.store(now_ms, std::memory_order_release);

  // Verify Explorer is responsive before trusting ABM_GETSTATE (whose return
  // value 0 is indistinguishable from a 350ms TrayHost forwarding timeout!).
  // Sending ABM_SETSTATE(ABS_AUTOHIDE) on timeout while Explorer already has
  // ABS_AUTOHIDE enabled on multi-monitor triggers Explorer's modal popup:
  // "There is already an auto-hide toolbar on this side of your screen."
  APPBARDATA pos_abd{};
  pos_abd.cbSize = sizeof(APPBARDATA);
  pos_abd.hWnd = hwnd;
  const bool explorer_responsive =
      (SHAppBarMessage(ABM_GETTASKBARPOS, &pos_abd) != 0);
  if (!explorer_responsive)
    return false;

  APPBARDATA abd{};
  abd.cbSize = sizeof(APPBARDATA);
  abd.hWnd = hwnd;
  const UINT_PTR cur_state = SHAppBarMessage(ABM_GETSTATE, &abd);
  bool already_autohide = (cur_state & ABS_AUTOHIDE) != 0;
  bool occupied = false;
  if (!already_autohide) {
    const EdgeAutoHideProbe probe =
        probe_taskbar_edge_autohide(hwnd, pos_abd.uEdge);
    if (probe.self_registered)
      already_autohide = true;
    occupied = probe.other_occupied;
  }
  if (already_autohide) {
    if (applied_pid != nullptr && exp_pid != 0)
      applied_pid->store(exp_pid, std::memory_order_release);
    return false;
  }
  if (should_send_taskbar_autohide_state(true, already_autohide, occupied,
                                         explorer_responsive, false)) {
    abd.lParam = ABS_AUTOHIDE;
    SHAppBarMessage(ABM_SETSTATE, &abd);
    if (applied_pid != nullptr && exp_pid != 0)
      applied_pid->store(exp_pid, std::memory_order_release);
    return true;
  }
  return false;
}

}  // namespace

std::thread NativeTaskbar::keeper_thread_;
HANDLE NativeTaskbar::stop_event_ = nullptr;
HANDLE NativeTaskbar::rehide_event_ = nullptr;
std::mutex NativeTaskbar::rehide_mu_;
TaskbarRehideTracker NativeTaskbar::rehide_tracker_;

std::vector<HWND> NativeTaskbar::find_taskbars(HWND* out_primary) {
  if (out_primary != nullptr)
    *out_primary = nullptr;
  std::vector<HWND> found;
  EnumWindows(collect_taskbar, reinterpret_cast<LPARAM>(&found));
  if (out_primary != nullptr) {
    for (HWND hwnd : found) {
      wchar_t cls[kClassBuffer] = {0};
      if (GetClassNameW(hwnd, cls, kClassBuffer) > 0 &&
          wcscmp(cls, kPrimaryTaskbarClass) == 0) {
        *out_primary = hwnd;
        break;
      }
    }
  }
  return found;
}

bool NativeTaskbar::set_visibility(HWND hwnd, bool visible, int restore_state) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return false;
  const bool is_primary = is_primary_taskbar_hwnd(hwnd);
  APPBARDATA abd{};
  abd.cbSize = sizeof(APPBARDATA);
  abd.hWnd = hwnd;
  bool changed = false;
  if (visible) {
    // Always remove our 0x0 clip region BEFORE re-showing the taskbar so
    // normal exit, crash watchdog, and --restore bring back full pixels.
    unclip_taskbar_region(hwnd);
    // Always restore as visible non-autohide unless caller preserves an
    // explicit state; crash recovery defaults to ABS_ALWAYSONTOP so user
    // immediately sees the taskbar. Only the primary Shell_TrayWnd owns the
    // global ABM_SETSTATE setting.
    if (is_primary) {
      abd.lParam = (restore_state >= 0) ? restore_state : ABS_ALWAYSONTOP;
      SHAppBarMessage(ABM_SETSTATE, &abd);
    }
    ShowWindowAsync(hwnd, SW_SHOWNORMAL);
    // Ensure taskbar is never left DWM-cloaked on restore or emergency exit.
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                     SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
    changed = true;
  } else {
    // Always clip to 0x0 and post non-blocking SW_HIDE FIRST so a busy
    // Explorer during wallpaper/theme switches never paints a visible taskbar!
    clip_taskbar_region(hwnd);
    if (IsWindowVisible(hwnd)) {
      ShowWindowAsync(hwnd, SW_HIDE);
      changed = true;
    }
    // Only send ABM_SETSTATE once per Explorer PID when not already
    // ABS_AUTOHIDE and no third-party auto-hide AppBar occupies that edge on
    // any monitor, avoiding Explorer's duplicate auto-hide toolbar popup.
    if (ensure_primary_autohide_state(hwnd, &autohide_applied_pid_, false))
      changed = true;
  }
  return changed;
}

void NativeTaskbar::wake_keeper_for_rehide(bool burst) {
  if (burst) {
    int cur = burst_passes_pending_.load(std::memory_order_acquire);
    while (cur < 8 &&
           !burst_passes_pending_.compare_exchange_weak(
               cur, 8, std::memory_order_acq_rel)) {
    }
  }
  if (rehide_event_ != nullptr)
    SetEvent(rehide_event_);
}

void NativeTaskbar::suppress_visible_taskbar(HWND hwnd, bool count_rapid,
                                             bool allow_sync_appbar) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  const uint64_t now_ms = GetTickCount64();
  TaskbarRehideAction action = TaskbarRehideAction::ApplyHide;
  bool allow_autohide = true;
  if (count_rapid) {
    std::lock_guard<std::mutex> lk(rehide_mu_);
    action = rehide_tracker_.on_visible_detected(now_ms);
    allow_autohide = rehide_tracker_.should_assert_autohide(now_ms);
    cloak_fallback_active_.store(action == TaskbarRehideAction::CloakOnly,
                                 std::memory_order_release);
  } else {
    std::lock_guard<std::mutex> lk(rehide_mu_);
    if (rehide_tracker_.cloak_fallback &&
        rehide_tracker_.cloak_fallback_until_ms != 0 &&
        now_ms >= rehide_tracker_.cloak_fallback_until_ms) {
      rehide_tracker_.cloak_fallback = false;
      rehide_tracker_.cloak_fallback_until_ms = 0;
      cloak_fallback_active_.store(false, std::memory_order_release);
    }
    if (rehide_tracker_.cloak_fallback) {
      action = TaskbarRehideAction::CloakOnly;
      allow_autohide = rehide_tracker_.should_assert_autohide(now_ms);
    }
  }

  if (action == TaskbarRehideAction::CloakOnly) {
    clip_taskbar_region(hwnd);
    bool cloaked_ok = is_taskbar_cloaked(hwnd);
    if (!cloaked_ok) {
      BOOL cloak = TRUE;
      cloaked_ok = SUCCEEDED(
          DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak)));
    }
    // Windows 10/11 returns E_ACCESSDENIED for cross-process DWMWA_CLOAK on
    // Shell_TrayWnd / Shell_SecondaryTrayWnd (pitfalls #55). Never leave any
    // monitor's taskbar exposed: apply a per-HWND (never global!) micro-throttle
    // so hiding primary never starves secondary taskbars.
    if (!cloaked_ok && IsWindowVisible(hwnd)) {
      bool allow_hide = false;
      {
        std::lock_guard<std::mutex> lk(rehide_mu_);
        uint64_t& prev = g_per_hwnd_hide_ms[hwnd];
        if (prev == 0 || now_ms >= prev + 60) {
          prev = now_ms;
          allow_hide = true;
        }
      }
      if (allow_hide)
        ShowWindowAsync(hwnd, SW_HIDE);
    }
    if (allow_autohide) {
      if (allow_sync_appbar) {
        if (ensure_primary_autohide_state(hwnd, &autohide_applied_pid_, false)) {
          std::lock_guard<std::mutex> lk(rehide_mu_);
          rehide_tracker_.note_autohide_asserted(now_ms);
        }
      } else {
        wake_keeper_for_rehide(false);
      }
    }
  } else if (allow_sync_appbar) {
    set_visibility(hwnd, false, ABS_ALWAYSONTOP);
  } else {
    // Non-blocking fast path for UI/WinEvent threads: immediately clip + hide
    // via ShowWindowAsync (never blocks on Explorer) and wake keeper_thread_.
    clip_taskbar_region(hwnd);
    if (IsWindowVisible(hwnd))
      ShowWindowAsync(hwnd, SW_HIDE);
    wake_keeper_for_rehide(false);
  }
}

void NativeTaskbar::request_rehide_async(HWND specific_hwnd, bool burst,
                                         bool reset_cloak_fallback) {
  if (!hidden_.load(std::memory_order_acquire))
    return;
  // Only pause for Explorer's genuine tray overflow flyout, NEVER for a
  // desktop right-click menu (#32768, e.g. "Next desktop background") or
  // third-party popup.
  if (GetTickCount64() < suspend_until_tick_.load(std::memory_order_acquire) ||
      is_overflow_flyout_window_open()) {
    return;
  }
  if (reset_cloak_fallback) {
    {
      std::lock_guard<std::mutex> lk(rehide_mu_);
      rehide_tracker_.reset();
      g_per_hwnd_hide_ms.clear();
    }
    cloak_fallback_active_.store(false, std::memory_order_release);
  }
  // Always hide immediately via non-blocking ShowWindowAsync(SW_HIDE) across
  // primary + secondary monitors (even if cloak_fallback was active, since
  // cross-process DWMWA_CLOAK fails on Win10/11 Shell_TrayWnd).
  if (specific_hwnd != nullptr && IsWindow(specific_hwnd) &&
      IsWindowVisible(specific_hwnd)) {
    ShowWindowAsync(specific_hwnd, SW_HIDE);
  }
  hide_all_visible_taskbars_async();
  wake_keeper_for_rehide(burst);
}

void NativeTaskbar::rehide_now(HWND specific_hwnd, bool count_rapid) {
  if (!hidden_.load(std::memory_order_acquire))
    return;
  const bool explicit_suspend =
      GetTickCount64() < suspend_until_tick_.load(std::memory_order_acquire);
  if (explicit_suspend || is_overflow_flyout_window_open()) {
    return;
  }
  if (is_tray_overflow_open()) {
    // Only a third-party app's right-click context menu (#32768 / custom popup)
    // is open, NOT the Windows tray overflow flyout. Immediately clip + SW_HIDE
    // Shell_TrayWnd (without touching ABM_SETSTATE or foreground) so the
    // native taskbar never lingers alongside the app's context menu.
    if (specific_hwnd != nullptr && IsWindow(specific_hwnd)) {
      clip_taskbar_region(specific_hwnd);
      if (IsWindowVisible(specific_hwnd))
        ShowWindowAsync(specific_hwnd, SW_HIDE);
    }
    hide_all_visible_taskbars_async();
    return;
  }
  const bool cloak_fallback =
      cloak_fallback_active_.load(std::memory_order_acquire);
  if (specific_hwnd != nullptr) {
    if (IsWindow(specific_hwnd) && IsWindowVisible(specific_hwnd) &&
        (!cloak_fallback || !is_taskbar_cloaked(specific_hwnd))) {
      // Never call synchronous SHAppBarMessage on caller thread (UI/hook):
      // post SW_HIDE immediately to ALL visible taskbars (WinRust #252:
      // hiding primary + all secondary together prevents Explorer 5Hz bounce)
      // and wake keeper_thread_ for a short follow-up burst.
      suppress_visible_taskbar(specific_hwnd, count_rapid, false);
      hide_all_visible_taskbars_async();
      wake_keeper_for_rehide(true);
    }
    return;
  }
  for (HWND hwnd : find_taskbars()) {
    if (IsWindowVisible(hwnd) && (!cloak_fallback || !is_taskbar_cloaked(hwnd)))
      suppress_visible_taskbar(hwnd, count_rapid, false);
  }
  wake_keeper_for_rehide(true);
}

void NativeTaskbar::on_uncloaked(HWND hwnd) {
  if (!hidden_.load(std::memory_order_acquire) || hwnd == nullptr ||
      !IsWindow(hwnd)) {
    return;
  }
  if (GetTickCount64() < suspend_until_tick_.load(std::memory_order_acquire) ||
      is_tray_overflow_open()) {
    // Explorer often uncloaks Shell_TrayWnd when Win+B or UIA ShowContextMenu
    // interacts with a tray icon. Re-cloak immediately without touching focus
    // or SW_HIDE so the tray context menu stays open while the taskbar stays
    // invisible.
    if (cloak_visible_taskbar_if_needed(hwnd) && is_primary_taskbar_hwnd(hwnd))
      primary_cloaked_.store(true, std::memory_order_release);
    return;
  }
  if (!IsWindowVisible(hwnd) || is_taskbar_cloaked(hwnd))
    return;

  TaskbarRehideAction action = TaskbarRehideAction::ApplyHide;
  {
    std::lock_guard<std::mutex> lk(rehide_mu_);
    action = rehide_tracker_.on_uncloaked_detected(GetTickCount64());
    cloak_fallback_active_.store(action == TaskbarRehideAction::CloakOnly,
                                 std::memory_order_release);
  }
  if (action == TaskbarRehideAction::CloakOnly) {
    clip_taskbar_region(hwnd);
    BOOL cloak = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
  } else {
    clip_taskbar_region(hwnd);
    ShowWindowAsync(hwnd, SW_HIDE);
    wake_keeper_for_rehide(true);
  }
}

bool NativeTaskbar::is_cloak_fallback_active() {
  return cloak_fallback_active_.load(std::memory_order_acquire);
}

bool NativeTaskbar::is_rehide_contending() {
  if (!hidden_.load(std::memory_order_acquire))
    return false;
  std::lock_guard<std::mutex> lk(rehide_mu_);
  return rehide_tracker_.in_workarea_settle_cooldown(GetTickCount64());
}

void NativeTaskbar::suspend_keeper_ms(DWORD ms) {
  if (ms == 0) {
    suspend_until_tick_.store(0, std::memory_order_release);
    return;
  }
  const uint64_t target = GetTickCount64() + static_cast<uint64_t>(ms);
  uint64_t cur = suspend_until_tick_.load(std::memory_order_acquire);
  while (cur < target &&
         !suspend_until_tick_.compare_exchange_weak(cur, target,
                                                    std::memory_order_acq_rel)) {
  }
}

void NativeTaskbar::set_primary_cloaked(bool cloaked) {
  HWND primary = find_explorer_primary_taskbar();
  if (primary != nullptr) {
    const bool effective_cloak =
        cloaked || cloak_fallback_active_.load(std::memory_order_acquire);
    BOOL val = effective_cloak ? TRUE : FALSE;
    DwmSetWindowAttribute(primary, DWMWA_CLOAK, &val, sizeof(val));
  }
  primary_cloaked_.store(cloaked, std::memory_order_release);
}

bool NativeTaskbar::is_tray_overflow_open() {
  if (HWND w = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr)) {
    if (IsWindowVisible(w) != FALSE)
      return true;
  }
  if (HWND w = FindWindowW(L"NotifyIconOverflowWindow", nullptr)) {
    if (IsWindowVisible(w) != FALSE)
      return true;
  }
  if (HWND menu = FindWindowW(L"#32768", nullptr)) {
    if (IsWindowVisible(menu) != FALSE)
      return true;
  }
  // Also recognize third-party custom-drawn tray context menus (Electron /
  // Chromium / Qt / WinUI popups such as Steam, WeChat, Clash, Discord) so the
  // taskbar keeper does not interfere while the user navigates a tray menu.
  if (HWND fg = GetForegroundWindow()) {
    if (IsWindowVisible(fg) != FALSE) {
      DWORD pid = 0;
      GetWindowThreadProcessId(fg, &pid);
      if (pid != 0 && pid != GetCurrentProcessId()) {
        const LONG_PTR style = GetWindowLongPtrW(fg, GWL_STYLE);
        const LONG_PTR ex = GetWindowLongPtrW(fg, GWL_EXSTYLE);
        const bool is_popup = (style & WS_POPUP) != 0 && (style & WS_CAPTION) == 0;
        const bool is_tool_or_top = (ex & (WS_EX_TOPMOST | WS_EX_TOOLWINDOW)) != 0;
        if (is_popup && is_tool_or_top) {
          RECT rc{};
          if (GetWindowRect(fg, &rc)) {
            const int w = rc.right - rc.left;
            const int h = rc.bottom - rc.top;
            if (w >= 60 && w <= 560 && h >= 40 && h <= 760) {
              wchar_t cls[96] = {};
              if (GetClassNameW(fg, cls, 96) > 0) {
                if (wcsstr(cls, L"Popup") != nullptr ||
                    wcsstr(cls, L"Menu") != nullptr ||
                    wcscmp(cls, L"Xaml_WindowedPopupClass") == 0 ||
                    wcscmp(cls, L"Chrome_WidgetWin_1") == 0) {
                  return true;
                }
              }
            }
          }
        }
      }
    }
  }
  return false;
}

void NativeTaskbar::keeper_loop() {
  // Park on stop_event_ + rehide_event_, waking immediately on async re-hide
  // bursts (e.g. wallpaper/theme change, workspace switch, Explorer restart)
  // or at 1500ms steady-state intervals. During initial startup and explicit
  // shell-transition bursts, apply set_visibility directly on this background
  // thread without blocking the UI thread on SHAppBarMessage or falsely
  // tripping TaskbarRehideTracker's CloakOnly fallback.
  burst_passes_pending_.store(4, std::memory_order_release);
  bool first_pass = true;
  HANDLE wait_handles[2] = {stop_event_, rehide_event_};
  const DWORD handle_count = (rehide_event_ != nullptr) ? 2u : 1u;
  for (;;) {
    const uint64_t now = GetTickCount64();
    const bool explicit_suspend =
        now < suspend_until_tick_.load(std::memory_order_acquire);
    const bool overflow_flyout = is_overflow_flyout_window_open();
    const bool app_menu_only = !overflow_flyout && is_tray_overflow_open();
    const bool suspended = explicit_suspend || overflow_flyout;
    const int burst_left = burst_passes_pending_.load(std::memory_order_acquire);
    bool suspended_with_visible_tray = false;
    if (suspended) {
      HWND primary = find_explorer_primary_taskbar();
      if (primary != nullptr && IsWindowVisible(primary))
        suspended_with_visible_tray = true;
    } else if (app_menu_only) {
      // An app's tray context menu is open (not the Windows overflow flyout):
      // clip + hide any stray visible taskbar via non-disruptive SW_HIDE
      // without calling ABM_SETSTATE or disturbing menu focus.
      hide_all_visible_taskbars_async();
    } else {
      const bool cloak_fallback =
          cloak_fallback_active_.load(std::memory_order_acquire);
      if (first_pass || burst_left > 0) {
        // Always clip + hide ALL taskbars FIRST via non-blocking SW_HIDE so
        // no monitor's taskbar ever flashes during an Explorer wallpaper/theme
        // stall. Only check ABM_SETSTATE if not yet applied to this Explorer PID.
        const bool hid_any = hide_all_visible_taskbars_async();
        if (first_pass || (hid_any && !cloak_fallback)) {
          HWND primary = find_explorer_primary_taskbar();
          if (primary != nullptr)
            ensure_primary_autohide_state(primary, &autohide_applied_pid_,
                                          first_pass);
        }
      } else {
        // Fast direct FindWindowExW lookup for primary and every secondary
        // taskbar so multi-monitor secondary taskbars never wait to re-hide.
        HWND primary = find_explorer_primary_taskbar();
        if (primary != nullptr) {
          clip_taskbar_region(primary);
          if (IsWindowVisible(primary) &&
              (!cloak_fallback || !is_taskbar_cloaked(primary))) {
            suppress_visible_taskbar(primary, true, true);
          }
        }
        if (GetSystemMetrics(SM_CMONITORS) > 1) {
          HWND sec = nullptr;
          while ((sec = FindWindowExW(nullptr, sec, kSecondaryTaskbarClass,
                                      nullptr)) != nullptr) {
            if (GetWindowTextLengthW(sec) == 0) {
              clip_taskbar_region(sec);
              if (IsWindowVisible(sec) &&
                  (!cloak_fallback || !is_taskbar_cloaked(sec))) {
                suppress_visible_taskbar(sec, true, true);
              }
            }
          }
        }
      }
      if (primary_cloaked_.load(std::memory_order_acquire)) {
        HWND primary = find_explorer_primary_taskbar();
        // Wait briefly for Explorer to finish SW_HIDE before uncloaking so
        // Shell_TrayWnd never flashes onscreen for a frame.
        for (int w = 0; w < 8 && primary != nullptr && IsWindowVisible(primary);
             ++w) {
          Sleep(10);
        }
        if (primary == nullptr || !IsWindowVisible(primary)) {
          primary_cloaked_.store(false, std::memory_order_release);
          set_primary_cloaked(false);
        }
      }
    }
    first_pass = false;
    DWORD wait_ms = suspended_with_visible_tray ? 150u : kRehideIntervalMs;
    if (burst_left > 0) {
      wait_ms = 60u;
      int cur = burst_left;
      while (cur > 0 &&
             !burst_passes_pending_.compare_exchange_weak(
                 cur, cur - 1, std::memory_order_acq_rel)) {
      }
    }
    const DWORD wr =
        WaitForMultipleObjects(handle_count, wait_handles, FALSE, wait_ms);
    if (wr == WAIT_OBJECT_0)
      break;
  }
}

void NativeTaskbar::on_explorer_restarted() {
  if (!hidden_.load(std::memory_order_acquire))
    return;
  suspend_keeper_ms(0);
  // Only re-allow ABM_SETSTATE(ABS_AUTOHIDE) if explorer.exe genuinely
  // restarted with a new PID; spurious TaskbarCreated / display transitions
  // on the same PID must not re-fire ABM_SETSTATE (causes multi-monitor
  // "already an auto-hide toolbar on this side" modal dialog).
  HWND primary = find_explorer_primary_taskbar();
  DWORD cur_pid = 0;
  if (primary != nullptr)
    GetWindowThreadProcessId(primary, &cur_pid);
  if (cur_pid == 0 ||
      cur_pid != autohide_applied_pid_.load(std::memory_order_acquire)) {
    autohide_applied_pid_.store(0, std::memory_order_release);
    g_last_autohide_check_ms.store(0, std::memory_order_release);
    clear_clipped_taskbars_tracking();
  }
  // Non-blocking immediate clip + SW_HIDE + background keeper burst (8 x 60ms)
  // so Explorer's post-restart taskbar bounce-back is re-hidden promptly.
  request_rehide_async(nullptr, true, true);
}

void NativeTaskbar::hide() {
  bool expected = false;
  if (!hidden_.compare_exchange_strong(expected, true,
                                       std::memory_order_acq_rel,
                                       std::memory_order_acquire)) {
    // Already suppressing; nothing further to start.
    return;
  }
  {
    std::lock_guard<std::mutex> lk(rehide_mu_);
    rehide_tracker_.reset();
  }
  clear_clipped_taskbars_tracking();
  autohide_applied_pid_.store(0, std::memory_order_release);
  cloak_fallback_active_.store(false, std::memory_order_release);

  HWND primary = nullptr;
  find_taskbars(&primary);
  if (primary != nullptr) {
    APPBARDATA pos_abd{};
    pos_abd.cbSize = sizeof(APPBARDATA);
    pos_abd.hWnd = primary;
    if (SHAppBarMessage(ABM_GETTASKBARPOS, &pos_abd) != 0) {
      APPBARDATA abd{};
      abd.cbSize = sizeof(APPBARDATA);
      abd.hWnd = primary;
      const UINT_PTR st = SHAppBarMessage(ABM_GETSTATE, &abd);
      const bool was_autohide = (st & ABS_AUTOHIDE) != 0;
      original_state_.store(was_autohide ? ABS_AUTOHIDE : ABS_ALWAYSONTOP,
                            std::memory_order_release);
      if (was_autohide) {
        DWORD exp_pid = 0;
        GetWindowThreadProcessId(primary, &exp_pid);
        if (exp_pid != 0)
          autohide_applied_pid_.store(exp_pid, std::memory_order_release);
      }
    }
  }

  if (keeper_thread_.joinable()) {
    // A previous keeper is still running from an earlier session; leave it
    // to keep re-hiding.
    return;
  }

  stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (stop_event_ == nullptr) {
    hidden_.store(false, std::memory_order_release);
    return;
  }
  rehide_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  keeper_thread_ = std::thread(keeper_loop);
}

void NativeTaskbar::restore() {
  bool expected = true;
  if (!hidden_.compare_exchange_strong(expected, false,
                                       std::memory_order_acq_rel,
                                       std::memory_order_acquire)) {
    // We never hid the taskbar; leave it alone.
    return;
  }
  {
    std::lock_guard<std::mutex> lk(rehide_mu_);
    rehide_tracker_.reset();
  }
  cloak_fallback_active_.store(false, std::memory_order_release);
  burst_passes_pending_.store(0, std::memory_order_release);
  autohide_applied_pid_.store(0, std::memory_order_release);

  if (stop_event_ != nullptr) {
    SetEvent(stop_event_);
    if (keeper_thread_.joinable())
      keeper_thread_.join();
    CloseHandle(stop_event_);
    stop_event_ = nullptr;
  }
  if (rehide_event_ != nullptr) {
    CloseHandle(rehide_event_);
    rehide_event_ = nullptr;
  }

  const int state = original_state_.load(std::memory_order_acquire);
  for (HWND hwnd : find_taskbars())
    set_visibility(hwnd, true, state);
  clear_clipped_taskbars_tracking();
}

void NativeTaskbar::restore_emergency_no_join() {
  hidden_.store(false, std::memory_order_release);
  cloak_fallback_active_.store(false, std::memory_order_release);
  autohide_applied_pid_.store(0, std::memory_order_release);
  if (stop_event_ != nullptr)
    SetEvent(stop_event_);
  for (HWND hwnd : find_taskbars())
    set_visibility(hwnd, true, ABS_ALWAYSONTOP);
}

bool NativeTaskbar::is_any_taskbar_visible() {
  HWND primary = nullptr;
  auto bars = find_taskbars(&primary);
  if (primary != nullptr)
    return IsWindowVisible(primary) != FALSE;
  for (HWND hwnd : bars) {
    if (IsWindowVisible(hwnd) != FALSE)
      return true;
  }
  return bars.empty();
}

int NativeTaskbar::original_state() {
  return original_state_.load(std::memory_order_acquire);
}

bool NativeTaskbar::force_restore_all(int desired_state) {
  hidden_.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(rehide_mu_);
    rehide_tracker_.reset();
  }
  cloak_fallback_active_.store(false, std::memory_order_release);
  burst_passes_pending_.store(0, std::memory_order_release);
  autohide_applied_pid_.store(0, std::memory_order_release);
  clear_clipped_taskbars_tracking();

  if (stop_event_ != nullptr) {
    SetEvent(stop_event_);
    if (keeper_thread_.joinable())
      keeper_thread_.join();
    CloseHandle(stop_event_);
    stop_event_ = nullptr;
  }
  if (rehide_event_ != nullptr) {
    CloseHandle(rehide_event_);
    rehide_event_ = nullptr;
  }

  const int target_state =
      (desired_state >= 0) ? desired_state : ABS_ALWAYSONTOP;

  for (int attempt = 0; attempt < 8; ++attempt) {
    auto bars = find_taskbars();
    for (HWND hwnd : bars)
      set_visibility(hwnd, true, target_state);

    if (attempt == 0) {
      DWORD_PTR res = 0;
      SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, SPI_SETWORKAREA,
                          reinterpret_cast<LPARAM>(L"Environment"),
                          SMTO_ABORTIFHUNG, 300, &res);
    }

    if (is_any_taskbar_visible())
      return true;
    Sleep(90);
  }
  return is_any_taskbar_visible();
}

}  // namespace winome
