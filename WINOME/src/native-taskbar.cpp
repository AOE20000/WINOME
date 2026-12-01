// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Hides and restores the native Windows taskbar (Shell_TrayWnd).

#include "native-taskbar.h"

#include <dwmapi.h>
#include <shellapi.h>

#include <chrono>
#include <cstring>
#include <string>

namespace winome {

namespace {

constexpr wchar_t kPrimaryTaskbarClass[] = L"Shell_TrayWnd";
constexpr wchar_t kSecondaryTaskbarClass[] = L"Shell_SecondaryTrayWnd";
constexpr DWORD kRehideIntervalMs = 1500;
constexpr int kClassBuffer = 256;

// EnumWindows callback: collects every top-level window whose class is one of
// the taskbar classes and whose title is empty (the tray window has no title
// text; a titled window with the same class is a different shell surface).
BOOL CALLBACK collect_taskbar(HWND hwnd, LPARAM lparam) {
  auto* out = reinterpret_cast<std::vector<HWND>*>(lparam);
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

bool is_taskbar_edge_occupied_by_other_autohide(HWND primary_hwnd) {
  APPBARDATA pos_abd{};
  pos_abd.cbSize = sizeof(APPBARDATA);
  pos_abd.hWnd = primary_hwnd;
  UINT edge = ABE_BOTTOM;
  if (SHAppBarMessage(ABM_GETTASKBARPOS, &pos_abd) != 0)
    edge = pos_abd.uEdge;

  APPBARDATA edge_abd{};
  edge_abd.cbSize = sizeof(APPBARDATA);
  edge_abd.uEdge = edge;
  HWND other = reinterpret_cast<HWND>(
      SHAppBarMessage(ABM_GETAUTOHIDEBAR, &edge_abd));
  return other != nullptr && other != primary_hwnd && IsWindow(other) != FALSE;
}

bool is_taskbar_cloaked(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return false;
  BOOL cloaked = FALSE;
  return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                         sizeof(cloaked))) &&
         cloaked != FALSE;
}

bool ensure_primary_autohide_state(HWND hwnd) {
  if (!is_primary_taskbar_hwnd(hwnd))
    return false;
  APPBARDATA abd{};
  abd.cbSize = sizeof(APPBARDATA);
  abd.hWnd = hwnd;
  const UINT_PTR cur_state = SHAppBarMessage(ABM_GETSTATE, &abd);
  const bool already_autohide = (cur_state & ABS_AUTOHIDE) != 0;
  const bool occupied =
      !already_autohide &&
      is_taskbar_edge_occupied_by_other_autohide(hwnd);
  if (should_send_taskbar_autohide_state(true, already_autohide, occupied)) {
    abd.lParam = ABS_AUTOHIDE;
    SHAppBarMessage(ABM_SETSTATE, &abd);
    return true;
  }
  return false;
}

}  // namespace

std::thread NativeTaskbar::keeper_thread_;
HANDLE NativeTaskbar::stop_event_ = nullptr;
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
    // Only send ABM_SETSTATE from the primary taskbar when not already
    // ABS_AUTOHIDE and no third-party auto-hide AppBar occupies that edge,
    // avoiding Explorer's "already an auto-hide toolbar on this side" popup.
    if (ensure_primary_autohide_state(hwnd))
      changed = true;
    if (IsWindowVisible(hwnd)) {
      ShowWindowAsync(hwnd, SW_HIDE);
      changed = true;
    }
  }
  return changed;
}

void NativeTaskbar::suppress_visible_taskbar(HWND hwnd, bool count_rapid) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  const uint64_t now_ms = GetTickCount64();
  TaskbarRehideAction action = TaskbarRehideAction::ApplyHide;
  bool allow_autohide = true;
  if (count_rapid) {
    std::lock_guard<std::mutex> lk(rehide_mu_);
    action = rehide_tracker_.on_visible_detected(now_ms);
    allow_autohide = rehide_tracker_.should_assert_autohide(now_ms);
    if (action == TaskbarRehideAction::CloakOnly)
      cloak_fallback_active_.store(true, std::memory_order_release);
  } else if (cloak_fallback_active_.load(std::memory_order_acquire)) {
    action = TaskbarRehideAction::CloakOnly;
    std::lock_guard<std::mutex> lk(rehide_mu_);
    allow_autohide = rehide_tracker_.should_assert_autohide(now_ms);
  }

  if (action == TaskbarRehideAction::CloakOnly) {
    if (is_taskbar_cloaked(hwnd))
      return;
    BOOL cloak = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
    if (allow_autohide && ensure_primary_autohide_state(hwnd)) {
      std::lock_guard<std::mutex> lk(rehide_mu_);
      rehide_tracker_.note_autohide_asserted(now_ms);
    }
  } else {
    set_visibility(hwnd, false, ABS_ALWAYSONTOP);
  }
}

void NativeTaskbar::rehide_now(HWND specific_hwnd) {
  if (!hidden_.load(std::memory_order_acquire))
    return;
  if (GetTickCount64() < suspend_until_tick_.load(std::memory_order_acquire) ||
      is_tray_overflow_open()) {
    return;
  }
  const bool cloak_fallback =
      cloak_fallback_active_.load(std::memory_order_acquire);
  if (specific_hwnd != nullptr) {
    if (IsWindow(specific_hwnd) && IsWindowVisible(specific_hwnd) &&
        (!cloak_fallback || !is_taskbar_cloaked(specific_hwnd))) {
      suppress_visible_taskbar(specific_hwnd, true);
    }
    return;
  }
  for (HWND hwnd : find_taskbars()) {
    if (IsWindowVisible(hwnd) && (!cloak_fallback || !is_taskbar_cloaked(hwnd)))
      suppress_visible_taskbar(hwnd, true);
  }
}

void NativeTaskbar::on_uncloaked(HWND hwnd) {
  if (!hidden_.load(std::memory_order_acquire) || hwnd == nullptr ||
      !IsWindow(hwnd)) {
    return;
  }
  if (GetTickCount64() < suspend_until_tick_.load(std::memory_order_acquire) ||
      is_tray_overflow_open()) {
    return;
  }
  if (!IsWindowVisible(hwnd) || is_taskbar_cloaked(hwnd))
    return;

  TaskbarRehideAction action = TaskbarRehideAction::ApplyHide;
  {
    std::lock_guard<std::mutex> lk(rehide_mu_);
    action = rehide_tracker_.on_uncloaked_detected(GetTickCount64());
    if (action == TaskbarRehideAction::CloakOnly)
      cloak_fallback_active_.store(true, std::memory_order_release);
  }
  if (action == TaskbarRehideAction::CloakOnly) {
    BOOL cloak = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
  } else {
    set_visibility(hwnd, false, ABS_ALWAYSONTOP);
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
  HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr);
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
  return false;
}

void NativeTaskbar::keeper_loop() {
  // Park on the stop event, waking at 1500ms to re-hide taskbars without
  // running a full EnumWindows sweep on single-monitor setups every tick.
  bool first_pass = true;
  uint32_t tick_count = 0;
  for (;;) {
    const uint64_t now = GetTickCount64();
    const bool suspended =
        now < suspend_until_tick_.load(std::memory_order_acquire) ||
        is_tray_overflow_open();
    if (!suspended) {
      const bool check_secondary =
          first_pass ||
          (GetSystemMetrics(SM_CMONITORS) > 1 && (tick_count % 4 == 0));
      const bool cloak_fallback =
          cloak_fallback_active_.load(std::memory_order_acquire);
      if (check_secondary) {
        for (HWND hwnd : find_taskbars()) {
          if (first_pass)
            set_visibility(hwnd, false, ABS_ALWAYSONTOP);
          else if (IsWindowVisible(hwnd) &&
                   (!cloak_fallback || !is_taskbar_cloaked(hwnd)))
            suppress_visible_taskbar(hwnd, true);
        }
      } else {
        HWND primary = FindWindowW(kPrimaryTaskbarClass, nullptr);
        if (primary != nullptr && IsWindowVisible(primary) &&
            (!cloak_fallback || !is_taskbar_cloaked(primary))) {
          suppress_visible_taskbar(primary, true);
        }
      }
      if (primary_cloaked_.exchange(false, std::memory_order_acq_rel))
        set_primary_cloaked(false);
    }
    first_pass = false;
    ++tick_count;
    if (WaitForSingleObject(stop_event_, kRehideIntervalMs) == WAIT_OBJECT_0)
      break;
  }
}

void NativeTaskbar::on_explorer_restarted() {
  if (!hidden_.load(std::memory_order_acquire))
    return;
  {
    std::lock_guard<std::mutex> lk(rehide_mu_);
    rehide_tracker_.reset();
  }
  cloak_fallback_active_.store(false, std::memory_order_release);
  suspend_keeper_ms(0);
  for (HWND hwnd : find_taskbars())
    set_visibility(hwnd, false, ABS_ALWAYSONTOP);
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
  cloak_fallback_active_.store(false, std::memory_order_release);

  HWND primary = nullptr;
  find_taskbars(&primary);
  if (primary != nullptr) {
    APPBARDATA abd{};
    abd.cbSize = sizeof(APPBARDATA);
    abd.hWnd = primary;
    const UINT_PTR st = SHAppBarMessage(ABM_GETSTATE, &abd);
    original_state_.store((st & ABS_AUTOHIDE) ? ABS_AUTOHIDE : ABS_ALWAYSONTOP,
                          std::memory_order_release);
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

  if (stop_event_ != nullptr) {
    SetEvent(stop_event_);
    if (keeper_thread_.joinable())
      keeper_thread_.join();
    CloseHandle(stop_event_);
    stop_event_ = nullptr;
  }

  const int state = original_state_.load(std::memory_order_acquire);
  for (HWND hwnd : find_taskbars())
    set_visibility(hwnd, true, state);
}

void NativeTaskbar::restore_emergency_no_join() {
  hidden_.store(false, std::memory_order_release);
  cloak_fallback_active_.store(false, std::memory_order_release);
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

  if (stop_event_ != nullptr) {
    SetEvent(stop_event_);
    if (keeper_thread_.joinable())
      keeper_thread_.join();
    CloseHandle(stop_event_);
    stop_event_ = nullptr;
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
