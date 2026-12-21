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
