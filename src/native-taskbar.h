// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Hides and restores the native Windows taskbar (Shell_TrayWnd).

#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace winome {

// Pure helper: classifies the HWND returned by ABM_GETAUTOHIDEBAR /
// ABM_GETAUTOHIDEBAREX for a monitor edge. Explorer's own secondary taskbar
// (Shell_SecondaryTrayWnd, same Explorer PID) must NOT be misclassified as a
// third-party auto-hide AppBar, because on Windows 11 multi-monitor Explorer
// can retain a stale Shell_SecondaryTrayWnd auto-hide slot even while global
// ABS_AUTOHIDE == 0.
enum class AutoHideEdgeOwnerKind {
  None,
  PrimaryTaskbar,
  ExplorerSecondaryTaskbar,
  ThirdPartyAppBar,
};

inline AutoHideEdgeOwnerKind classify_autohide_edge_owner(
    bool has_live_owner,
    bool is_primary_taskbar,
    bool is_explorer_secondary_taskbar) {
  if (!has_live_owner)
    return AutoHideEdgeOwnerKind::None;
  if (is_primary_taskbar)
    return AutoHideEdgeOwnerKind::PrimaryTaskbar;
  if (is_explorer_secondary_taskbar)
    return AutoHideEdgeOwnerKind::ExplorerSecondaryTaskbar;
  return AutoHideEdgeOwnerKind::ThirdPartyAppBar;
}

// Pure helper: returns true when a stale Explorer Shell_SecondaryTrayWnd
// auto-hide bar slot should be unregistered via ABM_SETAUTOHIDEBAREX(FALSE)
// because Explorer is currently NOT in global auto-hide mode.
inline bool should_clear_stale_secondary_autohide_bar(
    bool taskbar_is_autohide,
    AutoHideEdgeOwnerKind owner_kind) {
  return !taskbar_is_autohide &&
         owner_kind == AutoHideEdgeOwnerKind::ExplorerSecondaryTaskbar;
}

// Pure helper: ABM_SETSTATE(ABS_AUTOHIDE) is global to the shell taskbar, so
// only the primary Shell_TrayWnd should ever send it, and only when Explorer
// actually responded (not timed out through TrayHost), we have not already
// applied autohide to this Explorer PID, it is not already autohide, and no
// other auto-hide AppBar occupies that edge on any monitor.
inline bool should_send_taskbar_autohide_state(
    bool is_primary,
    bool already_autohide,
    bool edge_occupied_by_other,
    bool explorer_responsive = true,
    bool already_applied_for_pid = false) {
  return is_primary && explorer_responsive && !already_applied_for_pid &&
         !already_autohide && !edge_occupied_by_other;
}

// Pure helper: after attempting to unregister any stale Explorer secondary
// taskbar auto-hide bar slots, ABM_SETSTATE(ABS_AUTOHIDE) may ONLY be sent if
// a fresh edge re-probe confirms ZERO remaining occupants (no third-party bar,
// no stale destroyed-HWND ghost slot, no still-registered primary/secondary
// bar). Otherwise Explorer pops up its modal warning dialog:
// "There is already an auto-hide toolbar on this side of your screen."
inline bool should_apply_autohide_after_edge_reprobe(
    bool other_occupied,
    bool stale_dead_owner,
    bool self_registered,
    bool secondary_bars_remaining) {
  return !other_occupied && !stale_dead_owner && !self_registered &&
         !secondary_bars_remaining;
}

// Pure helper: during restore(), when the user wants a non-autohide taskbar
// but Explorer already reports ABS_AUTOHIDE == 0, ABM_SETSTATE(ABS_ALWAYSONTOP)
// is a no-op inside CTray. A brief ABS_AUTOHIDE -> target_state transition
// forces Explorer to re-run its docked-taskbar layout/XAML show pipeline, but
// is ONLY safe when no other HWND (third-party AppBar or stale secondary tray)
// occupies that edge on any monitor (otherwise Explorer pops up a modal dialog).
inline bool should_nudge_taskbar_autohide_on_restore(
    bool want_non_autohide,
    bool currently_autohide,
    bool edge_occupied_by_other) {
  return want_non_autohide && !currently_autohide && !edge_occupied_by_other;
}

// Pure helper: returns true only when @tb_rect is genuinely docked along one
// of the four edges of @mon_rect (within @tolerance_px) and thinner than half
// the monitor along its docking axis. Prevents stale/off-edge secondary tray
// HWNDs (left over by Explorer after DPI/monitor changes) from corrupting a
// monitor's workarea during restoration.
inline bool is_taskbar_rect_docked_to_monitor_edge(const RECT& tb_rect,
                                                   const RECT& mon_rect,
                                                   int tolerance_px = 8) {
  const LONG mon_w = mon_rect.right - mon_rect.left;
  const LONG mon_h = mon_rect.bottom - mon_rect.top;
  if (mon_w <= 0 || mon_h <= 0)
    return false;

  const LONG il = (tb_rect.left > mon_rect.left) ? tb_rect.left : mon_rect.left;
  const LONG it = (tb_rect.top > mon_rect.top) ? tb_rect.top : mon_rect.top;
  const LONG ir = (tb_rect.right < mon_rect.right) ? tb_rect.right : mon_rect.right;
  const LONG ib = (tb_rect.bottom < mon_rect.bottom) ? tb_rect.bottom : mon_rect.bottom;
  const LONG iw = ir - il;
  const LONG ih = ib - it;
  if (iw < 16 || ih < 16)
    return false;

  auto abs_diff = [](LONG a, LONG b) -> LONG { return (a >= b) ? (a - b) : (b - a); };
  if (iw >= ih && ih < mon_h / 2) {
    const bool on_bottom = abs_diff(tb_rect.bottom, mon_rect.bottom) <= tolerance_px;
    const bool on_top = abs_diff(tb_rect.top, mon_rect.top) <= tolerance_px;
    return on_bottom || on_top;
  }
  if (ih > iw && iw < mon_w / 2) {
    const bool on_right = abs_diff(tb_rect.right, mon_rect.right) <= tolerance_px;
    const bool on_left = abs_diff(tb_rect.left, mon_rect.left) <= tolerance_px;
    return on_right || on_left;
  }
  return false;
}

enum class TaskbarRehideAction {
  ApplyHide,
  CloakOnly,
};

// Detects when Explorer or a third-party shell utility immediately reverts
// ShowWindowAsync(Shell_TrayWnd, SW_HIDE) (causing a 1.5s SPI_SETWORKAREA
// reset loop on Win11 24H2) and falls back to DWM cloaking instead of
// endlessly spamming SW_HIDE.
struct TaskbarRehideTracker {
  static constexpr uint64_t kRapidWindowMs = 10000;
  static constexpr int kMaxRapidRehides = 3;
  static constexpr uint64_t kMinRevertGapMs = 400;
  static constexpr uint64_t kCloakFallbackExpiryMs = 30000;
  static constexpr uint64_t kWorkareaSettleCooldownMs = 300;
  static constexpr uint64_t kAutohideCloakCooldownMs = 5000;

  uint64_t window_start_ms = 0;
  uint64_t last_transition_ms = 0;
  uint64_t autohide_cooldown_until_ms = 0;
  uint64_t cloak_fallback_until_ms = 0;
  int rapid_count = 0;
  bool cloak_fallback = false;

  void reset() {
    window_start_ms = 0;
    last_transition_ms = 0;
    autohide_cooldown_until_ms = 0;
    cloak_fallback_until_ms = 0;
    rapid_count = 0;
    cloak_fallback = false;
  }

  TaskbarRehideAction on_visible_detected(uint64_t now_ms) {
    if (cloak_fallback && cloak_fallback_until_ms != 0 &&
        now_ms >= cloak_fallback_until_ms) {
      // Auto-recover from CloakOnly after cooldown so taskbar suppression
      // never stays permanently degraded after a transient Explorer burst.
      cloak_fallback = false;
      cloak_fallback_until_ms = 0;
      window_start_ms = 0;
      rapid_count = 0;
    }
    const uint64_t prev_transition_ms = last_transition_ms;
    last_transition_ms = now_ms;
    if (cloak_fallback)
      return TaskbarRehideAction::CloakOnly;
    // Events arriving within kMinRevertGapMs of an already-dispatched
    // ShowWindowAsync(SW_HIDE) belong to the same Explorer show burst (e.g.
    // Shell_TrayWnd + XAML child notifications on wallpaper/theme switch)
    // before Explorer processes SW_HIDE — do not count them as distinct reverts.
    if (prev_transition_ms != 0 && now_ms >= prev_transition_ms &&
        (now_ms - prev_transition_ms) < kMinRevertGapMs) {
      return TaskbarRehideAction::ApplyHide;
    }
    if (window_start_ms == 0 || now_ms < window_start_ms ||
        (now_ms - window_start_ms) > kRapidWindowMs) {
      window_start_ms = now_ms;
      rapid_count = 1;
      return TaskbarRehideAction::ApplyHide;
    }
    ++rapid_count;
    if (rapid_count > kMaxRapidRehides) {
      cloak_fallback = true;
      autohide_cooldown_until_ms = now_ms + kAutohideCloakCooldownMs;
      cloak_fallback_until_ms = now_ms + kCloakFallbackExpiryMs;
      return TaskbarRehideAction::CloakOnly;
    }
    return TaskbarRehideAction::ApplyHide;
  }

  TaskbarRehideAction on_uncloaked_detected(uint64_t now_ms) {
    if (cloak_fallback && cloak_fallback_until_ms != 0 &&
        now_ms >= cloak_fallback_until_ms) {
      cloak_fallback = false;
      cloak_fallback_until_ms = 0;
      window_start_ms = 0;
      rapid_count = 0;
    }
    if (cloak_fallback) {
      last_transition_ms = now_ms;
      autohide_cooldown_until_ms = now_ms + kAutohideCloakCooldownMs;
      return TaskbarRehideAction::CloakOnly;
    }
    return on_visible_detected(now_ms);
  }

  bool should_assert_autohide(uint64_t now_ms) const {
    if (!cloak_fallback)
      return true;
    return now_ms >= autohide_cooldown_until_ms;
  }

  void note_autohide_asserted(uint64_t now_ms) {
    if (cloak_fallback)
      autohide_cooldown_until_ms = now_ms + kAutohideCloakCooldownMs;
  }

  bool in_workarea_settle_cooldown(uint64_t now_ms) const {
    return last_transition_ms != 0 && now_ms >= last_transition_ms &&
           (now_ms - last_transition_ms) < kWorkareaSettleCooldownMs;
  }
};

// Owns the visibility of the native Windows taskbar. hide() launches a
// keeper thread that re-hides the taskbar whenever Explorer brings it back,
// so the shell bar cannot reappear while WINOME is running. restore() stops
// the keeper and shows the taskbar again, but only if this process was the
// one that hid it.
class NativeTaskbar {
 public:
  static void hide();
  static void restore();
  // Lock/join-free best-effort signal for crash handlers; preserves recovery.dat
  // so the watchdog completes guaranteed restoration + opens crash recovery UI.
  static void restore_emergency_no_join();
  // Restores taskbars and workarea aggressively and verifies visibility across
  // retries; returns true when at least one taskbar confirms visible.
  static bool force_restore_all(int desired_state = -1);
  static bool is_any_taskbar_visible();
  static bool is_managed() { return hidden_.load(std::memory_order_acquire); }
  static int original_state();
  // Temporarily allow Shell_TrayWnd to stay active/accessible while native
  // system tray overflow or Win11 UIA tray inspection/activation runs.
  static void suspend_keeper_ms(DWORD ms);
  static void set_primary_cloaked(bool cloaked);
  static bool is_tray_overflow_open();
  // Immediately re-suppresses the native taskbar after Explorer restarts
  // (e.g. TaskbarCreated broadcast).
  static void on_explorer_restarted();
  // Non-blocking re-hide request safe to call from the GTK UI thread or
  // WinEvent hooks: immediately posts ShowWindowAsync(SW_HIDE) and wakes the
  // background keeper thread to assert ABM_SETSTATE(ABS_AUTOHIDE) off-thread
  // (never blocking the caller on synchronous SHAppBarMessage).
  static void request_rehide_async(HWND specific_hwnd = nullptr,
                                   bool burst = false,
                                   bool reset_cloak_fallback = false);
  // Re-suppresses a taskbar that became visible while NativeTaskbar owns hiding.
  static void rehide_now(HWND specific_hwnd = nullptr, bool count_rapid = true);
  // Immediately re-cloaks a taskbar uncloaked by Explorer (EVENT_OBJECT_UNCLOAKED).
  static void on_uncloaked(HWND hwnd);
  static bool is_cloak_fallback_active();
  static bool is_rehide_contending();
  // Monotonically incremented whenever ABM_SETSTATE(ABS_AUTOHIDE) succeeds so
  // workarea guards can immediately clear earlier startup backoff / edge
  // preservation and reclaim the freed taskbar space on all monitors.
  static uint64_t autohide_applied_epoch();

 private:
  static std::vector<HWND> find_taskbars(HWND* out_primary = nullptr);
  static bool set_visibility(HWND hwnd, bool visible, int restore_state);
  static void suppress_visible_taskbar(HWND hwnd, bool count_rapid,
                                       bool allow_sync_appbar = true);
  static void wake_keeper_for_rehide(bool burst);
  static void keeper_loop();

  // Set to true while we are suppressing the taskbar. Guarded by the state
  // below so that a late restore() never touches a taskbar we did not hide.
  static inline std::atomic_bool hidden_{false};
  static inline std::atomic_int original_state_{2 /*ABS_ALWAYSONTOP*/};
  static inline std::atomic<uint64_t> suspend_until_tick_{0};
  static inline std::atomic_bool primary_cloaked_{false};
  static inline std::atomic_bool cloak_fallback_active_{false};
  static inline std::atomic_int burst_passes_pending_{0};
  static inline std::atomic<DWORD> autohide_applied_pid_{0};
  static inline std::atomic<uint64_t> autohide_applied_epoch_{0};

  // Keeper thread lifecycle: the thread waits on stop_event_ and rehide_event_,
  // waking immediately on async re-hide requests or every kRehideIntervalMs to
  // re-apply the hidden state. restore() signals stop_event_ to wind down.
  static std::thread keeper_thread_;
  static HANDLE stop_event_;
  static HANDLE rehide_event_;
  static std::mutex rehide_mu_;
  static TaskbarRehideTracker rehide_tracker_;
};

}  // namespace winome
