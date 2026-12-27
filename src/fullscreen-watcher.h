// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Per-monitor fullscreen isolation & lock-screen auto-hide for top panels.

#pragma once

#include <windows.h>

#include <algorithm>
#include <cstdint>

namespace winome {

// Clamp candidate panel height to sane bounds for @monitor_rect so an abnormal
// window rect or layout glitch can never reserve excessive/zero/negative space.
inline int clamp_panel_height_for_monitor(const RECT& monitor_rect,
                                          int candidate_height,
                                          int fallback_height = 32) {
  const int mon_w = monitor_rect.right - monitor_rect.left;
  const int mon_h = monitor_rect.bottom - monitor_rect.top;
  if (mon_w <= 0 || mon_h <= 4)
    return 0;

  const int max_h = std::min(128, std::max(1, mon_h / 4));
  const int min_h = std::min(20, max_h);
  if (candidate_height >= min_h && candidate_height <= max_h)
    return candidate_height;

  const int fb = (fallback_height > 0) ? fallback_height : 32;
  return std::clamp(fb, min_h, max_h);
}

// Compute GTK4 Win32 integer surface scale factor from effective monitor DPI
// (96..191 -> 1, 192..287 -> 2, 288..383 -> 3, clamped to [1, 4]).
inline int compute_panel_scale_for_dpi(UINT dpi_y) {
  if (dpi_y < 96)
    return 1;
  return std::clamp(static_cast<int>(dpi_y / 96), 1, 4);
}

// Scale logical CSS panel height to physical device pixels matching GTK4 Win32
// integer surface scaling on the target monitor.
inline int compute_panel_physical_height_for_dpi(int logical_height,
                                                 UINT dpi_y) {
  const int base = (logical_height > 0) ? logical_height : 32;
  return base * compute_panel_scale_for_dpi(dpi_y);
}

// Expected top-panel HWND rect on @monitor_rect for @panel_height.
inline RECT compute_primary_panel_rect(const RECT& monitor_rect,
                                       int panel_height) {
  const int safe_h = clamp_panel_height_for_monitor(monitor_rect, panel_height, 32);
  if (safe_h <= 0)
    return RECT{};
  return RECT{
      monitor_rect.left,
      monitor_rect.top,
      monitor_rect.right,
      monitor_rect.top + safe_h,
  };
}

enum class WorkareaAssertAction {
  SkipUnchanged,
  SkipHidden,
  SkipInMoveSize,
  SkipInvalidMonitor,
  DeferBackgroundFullscreen,
  DeferCooldown,
  DeferBackoff,
  Apply,
};

// Rate-limits and loop-protects SPI_SETWORKAREA re-assertions so external OS
// workarea updates or window-edge drags never trigger an oscillation storm,
// while recovering quickly without multi-second unreserved gaps.
struct WorkareaAssertGuard {
  static constexpr int64_t kMinApplyIntervalMs = 120;
  static constexpr int64_t kBurstWindowMs = 5000;
  static constexpr int kMaxBurstApplies = 3;
  static constexpr int64_t kSustainedWindowMs = 60000;
  static constexpr int kMaxSustainedApplies = 3;
  static constexpr int64_t kBackoffDurationMs = 2000;
  static constexpr int64_t kResumeBackoffDurationMs = 4000;
  static constexpr int64_t kMaxBackoffDurationMs = 30000;
  static constexpr int64_t kWorkareaSettleGraceMs = 600;
  static constexpr int64_t kStableResetMs = 3000;
  static constexpr int64_t kResumeQuietWindowMs = 180000;
  static constexpr int kIdleCoalesceDelayMs = 200;
  static constexpr int kNormalCoalesceDelayMs = 900;
  static constexpr int kResumeCoalesceDelayMs = 2000;
  static constexpr int kPreserveEdgesBackoffThreshold = 2;

  int64_t last_apply_ms = -1;
  int64_t burst_window_start_ms = -1;
  int64_t sustained_window_start_ms = -1;
  int64_t backoff_until_ms = 0;
  int64_t workarea_settle_until_ms = 0;
  int64_t resume_quiet_until_ms = 0;
  int burst_count = 0;
  int sustained_count = 0;
  int consecutive_backoff_count = 0;
  bool pending_after_defer = false;
  RECT last_desired{};
  bool has_last_desired = false;

  void note_topology_or_shell_reset() {
    burst_window_start_ms = -1;
    burst_count = 0;
    sustained_window_start_ms = -1;
    sustained_count = 0;
    backoff_until_ms = 0;
    consecutive_backoff_count = 0;
    pending_after_defer = false;
  }

  void note_resume_or_unlock(int64_t now_ms) {
    resume_quiet_until_ms = std::max(resume_quiet_until_ms,
                                     now_ms + kResumeQuietWindowMs);
  }

  bool in_resume_quiet_window(int64_t now_ms) const {
    return now_ms < resume_quiet_until_ms;
  }

  int coalesce_delay_ms(int64_t now_ms) const {
    if (in_resume_quiet_window(now_ms))
      return kResumeCoalesceDelayMs;
    return (consecutive_backoff_count > 0) ? kNormalCoalesceDelayMs
                                           : kIdleCoalesceDelayMs;
  }

  bool should_preserve_external_edges(bool cloak_fallback) const {
    return cloak_fallback ||
           consecutive_backoff_count >= kPreserveEdgesBackoffThreshold;
  }

  bool in_settle_grace(int64_t now_ms) const {
    return now_ms < workarea_settle_until_ms;
  }

  static bool rects_equal(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top &&
           a.right == b.right && a.bottom == b.bottom;
  }

  WorkareaAssertAction evaluate(int64_t now_ms,
                                const RECT& desired,
                                const RECT& current,
                                bool primary_valid,
                                bool panel_hidden,
                                bool in_move_size,
                                bool background_fullscreen_present = false) {
    if (!primary_valid || desired.right <= desired.left ||
        desired.bottom <= desired.top) {
      return WorkareaAssertAction::SkipInvalidMonitor;
    }

    // A change in desired workarea geometry (e.g. primary monitor switch or
    // resolution change: 1920x1080 <-> 2048x1536) is a legitimate topology
    // transition, not a ping-pong storm against the previous monitor rect.
    if (has_last_desired && !rects_equal(last_desired, desired)) {
      note_topology_or_shell_reset();
      last_apply_ms = -1;
    }
    last_desired = desired;
    has_last_desired = true;

    if (rects_equal(desired, current)) {
      const bool stable =
          (last_apply_ms < 0) || (now_ms - last_apply_ms) >= kStableResetMs;
      if (burst_window_start_ms >= 0 &&
          (now_ms - burst_window_start_ms) >= kBurstWindowMs) {
        burst_window_start_ms = -1;
        burst_count = 0;
      }
      if (stable && now_ms >= backoff_until_ms) {
        backoff_until_ms = 0;
        consecutive_backoff_count = 0;
        burst_window_start_ms = -1;
        burst_count = 0;
        sustained_window_start_ms = -1;
        sustained_count = 0;
      }
      pending_after_defer = false;
      return WorkareaAssertAction::SkipUnchanged;
    }

    if (panel_hidden) {
      pending_after_defer = true;
      return WorkareaAssertAction::SkipHidden;
    }
    if (in_move_size) {
      pending_after_defer = true;
      return WorkareaAssertAction::SkipInMoveSize;
    }
    // When an unminimized borderless/exclusive fullscreen DirectX/Vulkan
    // window is resident behind normal desktop windows (e.g. Optimus cross-GPU
    // game at z>0), avoid passive SPI_SETWORKAREA re-assertions after the
    // initial workarea setup — writing SPI_SETWORKAREA in response to Explorer
    // Toast/Shell_TrayWnd wakes forces DWM MPO plane reallocation and triggers
    // 1-2s Plane 0 black flashes on Intel iGPU + dGPU systems.
    if (background_fullscreen_present && last_apply_ms >= 0) {
      pending_after_defer = true;
      return WorkareaAssertAction::DeferBackgroundFullscreen;
    }
    if (now_ms < backoff_until_ms) {
      pending_after_defer = true;
      return WorkareaAssertAction::DeferBackoff;
    }
    if (last_apply_ms >= 0 && (now_ms - last_apply_ms) < kMinApplyIntervalMs) {
      pending_after_defer = true;
      return WorkareaAssertAction::DeferCooldown;
    }

    const bool woke_from_backoff = (backoff_until_ms > 0);
    backoff_until_ms = 0;

    bool should_backoff = false;
    if (woke_from_backoff || burst_window_start_ms < 0 ||
        (now_ms - burst_window_start_ms) > kBurstWindowMs) {
      burst_window_start_ms = now_ms;
      // After a sustained backoff, allow a single probe apply before
      // escalating backoff again if Explorer/OS immediately overwrites it.
      burst_count = (consecutive_backoff_count > 0) ? kMaxBurstApplies : 1;
    } else {
      ++burst_count;
      if (burst_count > kMaxBurstApplies)
        should_backoff = true;
    }

    if (woke_from_backoff || sustained_window_start_ms < 0 ||
        (now_ms - sustained_window_start_ms) > kSustainedWindowMs) {
      sustained_window_start_ms = now_ms;
      sustained_count = (consecutive_backoff_count > 0) ? kMaxSustainedApplies : 1;
    } else {
      ++sustained_count;
      if (sustained_count > kMaxSustainedApplies)
        should_backoff = true;
    }

    if (should_backoff) {
      const int shift = std::min(consecutive_backoff_count, 4);
      const int64_t base_dur = in_resume_quiet_window(now_ms)
                                   ? kResumeBackoffDurationMs
                                   : kBackoffDurationMs;
      const int64_t dur = std::min<int64_t>(base_dur << shift,
                                            kMaxBackoffDurationMs);
      ++consecutive_backoff_count;
      backoff_until_ms = now_ms + dur;
      pending_after_defer = true;
      return WorkareaAssertAction::DeferBackoff;
    }

    last_apply_ms = now_ms;
    if (desired.top > current.top)
      workarea_settle_until_ms = now_ms + kWorkareaSettleGraceMs;
    pending_after_defer = false;
    return WorkareaAssertAction::Apply;
  }

  int remaining_defer_ms(int64_t now_ms) const {
    if (now_ms < backoff_until_ms) {
      const int64_t rem = backoff_until_ms - now_ms;
      return static_cast<int>(
          std::clamp<int64_t>(rem + 25, 50, kMaxBackoffDurationMs + 50));
    }
    if (last_apply_ms >= 0 && (now_ms - last_apply_ms) < kMinApplyIntervalMs) {
      const int64_t rem = kMinApplyIntervalMs - (now_ms - last_apply_ms);
      return static_cast<int>(std::clamp<int64_t>(rem + 25, 50, kMinApplyIntervalMs + 50));
    }
    return 200;
  }
};

// Compute the desired primary workarea rect for the GNOME top bar.
// Normally reclaims the full monitor below @panel_height; when Explorer keeps
// Shell_TrayWnd unhidden (CloakOnly fallback or sustained SPI_SETWORKAREA
// conflict), preserves Explorer's bottom/side taskbar band in @current_workarea
// so local SPI_SETWORKAREA does not trigger continuous layout ping-pong.
inline RECT compute_desired_workarea_rect(const RECT& monitor_rect,
                                          const RECT& current_workarea,
                                          int panel_height,
                                          bool preserve_external_edges) {
  RECT want = monitor_rect;
  const int safe_h =
      clamp_panel_height_for_monitor(monitor_rect, panel_height, 32);
  const int top_reserved = monitor_rect.top + safe_h;
  if (preserve_external_edges) {
    if (current_workarea.left >= monitor_rect.left &&
        current_workarea.right <= monitor_rect.right &&
        current_workarea.bottom <= monitor_rect.bottom &&
        current_workarea.bottom >= top_reserved + 64 &&
        (current_workarea.right - current_workarea.left) >= 120) {
      want.left = current_workarea.left;
      want.right = current_workarea.right;
      want.bottom = current_workarea.bottom;
    }
  }
  want.top = top_reserved;
  return want;
}

// Compute the desired secondary-monitor workarea rect for a GNOME top bar.
// Reclaims Explorer's hidden secondary taskbar edge back to @monitor_rect
// unless @preserve_external_edges is true (e.g. CloakOnly fallback).
inline RECT compute_desired_secondary_workarea_rect(const RECT& monitor_rect,
                                                    const RECT& current_workarea,
                                                    int panel_height,
                                                    bool preserve_external_edges) {
  return compute_desired_workarea_rect(monitor_rect, current_workarea,
                                       panel_height, preserve_external_edges);
}

// Pure multi-monitor drift predicate: returns true if the primary monitor or
// any active secondary monitor's current rcWork differs from its expected strip.
struct MonitorWorkareaCheck {
  RECT expected_work{};
  RECT current_work{};
  bool skip = false;
};

inline bool has_any_monitor_workarea_drifted(const MonitorWorkareaCheck* items,
                                             size_t count) {
  if (items == nullptr || count == 0)
    return false;
  for (size_t i = 0; i < count; ++i) {
    if (items[i].skip)
      continue;
    if (!WorkareaAssertGuard::rects_equal(items[i].expected_work,
                                          items[i].current_work)) {
      return true;
    }
  }
  return false;
}

// Pure helper: after restoring the native taskbar on exit or crash recovery,
// verify whether a stale top panel-strip reservation is still present in
// @current_work. Returns true and writes a repaired RECT to @out_fixed (which
// clears only the lingering top edge back to @monitor_rect.top while keeping
// Explorer's restored bottom/left/right taskbar edges intact). When the user's
// native taskbar itself is docked at ABE_TOP (@taskbar_is_top_edge == true),
// leaves @current_work.top untouched.
inline bool compute_repaired_workarea_after_exit(const RECT& monitor_rect,
                                                 const RECT& current_work,
                                                 bool taskbar_is_top_edge,
                                                 RECT* out_fixed) {
  if (out_fixed == nullptr || monitor_rect.right <= monitor_rect.left ||
      monitor_rect.bottom <= monitor_rect.top) {
    return false;
  }
  const bool valid_cur =
      current_work.right > current_work.left &&
      current_work.bottom > current_work.top &&
      current_work.left >= monitor_rect.left &&
      current_work.right <= monitor_rect.right &&
      current_work.top >= monitor_rect.top &&
      current_work.bottom <= monitor_rect.bottom;
  if (!valid_cur) {
    *out_fixed = monitor_rect;
    return true;
  }
  if (taskbar_is_top_edge || current_work.top <= monitor_rect.top)
    return false;

  RECT fixed = current_work;
  fixed.top = monitor_rect.top;
  *out_fixed = fixed;
  return true;
}

// Returns true for standard decorated or resizable maximized desktop windows
// (including custom-chrome Electron/WPF/Chromium frames that omit WS_CAPTION
// while retaining WS_THICKFRAME + WS_MAXIMIZEBOX).
inline bool has_standard_maximized_frame_style(LONG_PTR style) {
  return (style & WS_CAPTION) == WS_CAPTION ||
         ((style & WS_THICKFRAME) != 0 && (style & WS_MAXIMIZEBOX) != 0);
}

// Returns true when @window_rect genuinely covers @monitor_rect in fullscreen
// without tripping on normal maximized windows when workarea is unreserved.
inline bool is_fullscreen_bounds_for_monitor(const RECT& window_rect,
                                             const RECT& monitor_rect,
                                             const RECT& work_rect,
                                             bool is_zoomed,
                                             int tolerance_px = 2,
                                             bool has_caption = false,
                                             bool suppress_zoomed = false) {
  if (monitor_rect.right <= monitor_rect.left ||
      monitor_rect.bottom <= monitor_rect.top) {
    return false;
  }
  if (window_rect.right <= window_rect.left ||
      window_rect.bottom <= window_rect.top) {
    return false;
  }
  const bool covers =
      window_rect.left <= monitor_rect.left + tolerance_px &&
      window_rect.top <= monitor_rect.top + tolerance_px &&
      window_rect.right >= monitor_rect.right - tolerance_px &&
      window_rect.bottom >= monitor_rect.bottom - tolerance_px;
  if (!covers)
    return false;

  if (is_zoomed) {
    // Decorated maximized windows (WS_CAPTION + IsZoomed) are normal maximized
    // desktop windows, never true fullscreen. Also suppress captionless zoomed
    // checks right after SPI_SETWORKAREA raises work_rect.top so async window
    // re-layout never produces a 1-tick false fullscreen hide.
    if (has_caption || suppress_zoomed)
      return false;
    // Normal maximized windows fill mi.rcMonitor if top workarea wasn't
    // reserved yet; only treat zoomed windows as fullscreen when top workarea
    // is reserved and the window still intentionally covers monitor_rect.top.
    const bool top_reserved = work_rect.top > monitor_rect.top + tolerance_px;
    if (!top_reserved)
      return false;
  }
  return true;
}

struct FullscreenEvalInput {
  int64_t now_ms = 0;
  bool session_locked = false;
  bool overview_open = false;
  bool popover_open = false;
  bool currently_hidden = false;
  HMONITOR raw_fullscreen_mon = nullptr;
  bool fg_is_transient_or_null = false;
  bool fg_owned_by_tracked_fs = false;
  bool tracked_fs_still_covering = false;
  bool immediate_unhide = false;
  bool immediate_hide = false;
  HMONITOR tracked_fs_mon = nullptr;
};

struct FullscreenEvalResult {
  HMONITOR effective_fullscreen_mon = nullptr;
  bool hide_all_locked = false;
  bool schedule_unhide_timer = false;
  int unhide_delay_ms = 0;
  bool cancel_unhide_timer = false;
  bool schedule_hide_timer = false;
  int hide_delay_ms = 0;
  bool cancel_hide_timer = false;
};

// Stabilizes fullscreen detection against transient focus drops, IME/tooltip
// popups, owned overlays, and rapid enter/exit mode toggles.
struct FullscreenHysteresisTracker {
  static constexpr int64_t kUnhideDebounceMs = 160;

  int64_t hide_debounce_ms = 0;
  int64_t pending_unhide_deadline_ms = -1;
  int64_t pending_hide_deadline_ms = -1;
  HMONITOR pending_hide_mon = nullptr;

  FullscreenHysteresisTracker() = default;
  explicit FullscreenHysteresisTracker(int64_t enter_debounce_ms)
      : hide_debounce_ms(enter_debounce_ms > 0 ? enter_debounce_ms : 0) {}

  FullscreenEvalResult step(const FullscreenEvalInput& in) {
    FullscreenEvalResult out{};
    if (in.session_locked) {
      pending_unhide_deadline_ms = -1;
      pending_hide_deadline_ms = -1;
      pending_hide_mon = nullptr;
      out.hide_all_locked = true;
      out.cancel_unhide_timer = true;
      out.cancel_hide_timer = true;
      return out;
    }

    if (in.overview_open || in.popover_open) {
      pending_unhide_deadline_ms = -1;
      pending_hide_deadline_ms = -1;
      pending_hide_mon = nullptr;
      out.effective_fullscreen_mon = nullptr;
      out.cancel_unhide_timer = true;
      out.cancel_hide_timer = true;
      return out;
    }

    if (in.raw_fullscreen_mon != nullptr) {
      pending_unhide_deadline_ms = -1;
      out.cancel_unhide_timer = true;
      if (!in.currently_hidden && !in.immediate_hide && hide_debounce_ms > 0) {
        if (pending_hide_deadline_ms < 0 ||
            pending_hide_mon != in.raw_fullscreen_mon) {
          pending_hide_mon = in.raw_fullscreen_mon;
          pending_hide_deadline_ms = in.now_ms + hide_debounce_ms;
          out.effective_fullscreen_mon = nullptr;
          out.schedule_hide_timer = true;
          out.hide_delay_ms = static_cast<int>(hide_debounce_ms);
          return out;
        }
        if (in.now_ms < pending_hide_deadline_ms) {
          out.effective_fullscreen_mon = nullptr;
          return out;
        }
      }
      pending_hide_deadline_ms = -1;
      pending_hide_mon = nullptr;
      out.effective_fullscreen_mon = in.raw_fullscreen_mon;
      out.cancel_hide_timer = true;
      return out;
    }

    pending_hide_deadline_ms = -1;
    pending_hide_mon = nullptr;
    out.cancel_hide_timer = true;

    if (in.immediate_unhide) {
      pending_unhide_deadline_ms = -1;
      out.effective_fullscreen_mon = nullptr;
      out.cancel_unhide_timer = true;
      return out;
    }

    if (in.currently_hidden && in.tracked_fs_mon != nullptr &&
        in.tracked_fs_still_covering &&
        (in.fg_owned_by_tracked_fs || in.fg_is_transient_or_null)) {
      pending_unhide_deadline_ms = -1;
      out.effective_fullscreen_mon = in.tracked_fs_mon;
      out.cancel_unhide_timer = true;
      return out;
    }

    if (!in.currently_hidden || in.tracked_fs_mon == nullptr) {
      pending_unhide_deadline_ms = -1;
      out.effective_fullscreen_mon = nullptr;
      out.cancel_unhide_timer = true;
      return out;
    }

    // Currently hidden and no active fullscreen foreground: wait out transient
    // bounces (mode switches, rapid F11 redraws) before re-showing the panel.
    if (pending_unhide_deadline_ms < 0) {
      pending_unhide_deadline_ms = in.now_ms + kUnhideDebounceMs;
      out.effective_fullscreen_mon = in.tracked_fs_mon;
      out.schedule_unhide_timer = true;
      out.unhide_delay_ms = static_cast<int>(kUnhideDebounceMs);
      return out;
    }

    if (in.now_ms < pending_unhide_deadline_ms) {
      out.effective_fullscreen_mon = in.tracked_fs_mon;
      return out;
    }

    pending_unhide_deadline_ms = -1;
    out.effective_fullscreen_mon = nullptr;
    return out;
  }
};

// Start watching foreground fullscreen windows and work area for @primary_panel.
void start_fullscreen_watcher(HWND primary_panel_hwnd);

// Update the expected canonical physical panel height (px) used for workarea
// assertions and panel geometry repairs.
void set_expected_panel_height(int height);

// Unhook event listeners and release tracked panel windows.
void stop_fullscreen_watcher(void);

// Register/unregister secondary monitor panel windows for per-monitor isolation.
void register_panel_window(HWND panel_hwnd);
void unregister_panel_window(HWND panel_hwnd);

// Track workstation lock state (WM_WTSSESSION_CHANGE) to immediately hide/show.
void set_session_locked(bool locked);

// Re-evaluate all panels immediately (called on display or lock changes).
void evaluate_fullscreen_state(void);

// Re-evaluate all panels and hide immediately (skipping enter-fullscreen
// debounce) when uncovering a fullscreen window (e.g. right after Overview
// finishes hiding).
void evaluate_fullscreen_state_immediate(void);

// Returns true when @target_hwnd is a visible, non-iconic fullscreen window
// covering its monitor (excluding shell/overlay/blacklisted windows).
bool is_fullscreen_target_window(HWND target_hwnd);

// Immediately hide the panel on @target_hwnd's monitor BEFORE activating
// @target_hwnd if it is a visible, non-iconic fullscreen window, avoiding an
// extra DWM MPO/FSO transition while the topmost panel still overlaps it.
// Pass @allow_during_overview_hide = true when called from Overview's
// finish_hide() immediately before unmapping the Overview window.
void prehide_panel_for_fullscreen_target(HWND target_hwnd,
                                         bool allow_during_overview_hide = false);

// Thread-safe hint from global keyboard hook (e.g. Win+D / Win+M) to
// re-evaluate fullscreen panel visibility shortly after Explorer acts.
void notify_show_desktop_hint_async(void);

// Immediately re-assert panel workarea & toolwindow style (e.g. SPI_SETWORKAREA).
void reassert_panel_workarea_now(void);

// Notify workarea subsystem that Explorer restarted (TaskbarCreated): resets
// backoff guards and schedules asynchronous ABM_NEW / ABM_SETPOS re-registration.
void notify_workarea_explorer_restarted(void);

// Refit maximized windows, clamp maximized rcNormalPosition, and shrink
// oversized restored windows on @target_mon (safe to call for secondary monitors).
void refit_windows_for_monitor(HMONITOR target_mon,
                               bool bypass_rate_limit = true,
                               const RECT* prev_work = nullptr);

// Returns true if an unminimized borderless/exclusive fullscreen window is
// currently sitting behind desktop apps on @target_mon (Optimus/MPO guard).
bool monitor_has_background_fullscreen(HMONITOR target_mon);

// Record a display-on / sleep-resume / workstation-unlock transition so
// workarea re-assertions use a wider coalescing window and stricter backoff
// while the display driver & DWM MPO planes settle.
void note_workarea_resume_or_unlock(void);

// Clear workarea backoff/burst counters on legitimate display topology or
// Explorer TaskbarCreated resets without discarding the post-wake quiet window.
void reset_workarea_assert_guard(void);

// Coalesce delay (ms) for incoming WM_SETTINGCHANGE(SPI_SETWORKAREA) events.
int workarea_coalesce_delay_ms(void);

// True while the primary panel is hidden (fullscreen app on primary or locked).
bool panel_hidden(void);

// True while the panel covering @mon is hidden.
bool panel_hidden_for_monitor(HMONITOR mon);

// True while the panel covering @mon is hidden OR pending enter-fullscreen hide.
bool panel_hidden_or_hiding_for_monitor(HMONITOR mon);

// Pure helper: decide whether a pending panel HWND rect requires clamping to
// @expected_mon_rect's top bar band given @raw_expected_h (returning TRUE and
// populating *out_want when clamping is needed).
inline bool compute_panel_band_clamp(const RECT& candidate,
                                     const RECT& expected_mon_rect,
                                     int raw_expected_h,
                                     bool has_move_or_size,
                                     bool candidate_matches_valid_monitor,
                                     RECT* out_want) {
  if (has_move_or_size && candidate_matches_valid_monitor)
    return false;
  const int canonical_h =
      clamp_panel_height_for_monitor(expected_mon_rect, raw_expected_h, 32);
  if (canonical_h <= 0 || out_want == nullptr)
    return false;
  *out_want = compute_primary_panel_rect(expected_mon_rect, canonical_h);
  if (has_move_or_size && WorkareaAssertGuard::rects_equal(candidate, *out_want))
    return false;
  return true;
}

// Combine incoming WINDOWPOS move/size fields with @cur_rect for any omitted
// SWP_NOMOVE / SWP_NOSIZE dimension so pure Z-order calls inspect the real
// window rectangle instead of triggering a spurious move/resize clamp.
inline bool resolve_panel_windowpos_rect(const RECT& cur_rect,
                                         bool has_cur_rect,
                                         int wp_x,
                                         int wp_y,
                                         int wp_cx,
                                         int wp_cy,
                                         UINT wp_flags,
                                         RECT* out_effective) {
  if (out_effective == nullptr)
    return false;
  const bool no_move = (wp_flags & SWP_NOMOVE) != 0;
  const bool no_size = (wp_flags & SWP_NOSIZE) != 0;
  if ((no_move || no_size) && !has_cur_rect)
    return false;
  const int x = no_move ? cur_rect.left : wp_x;
  const int y = no_move ? cur_rect.top : wp_y;
  const int w = no_size ? (cur_rect.right - cur_rect.left) : wp_cx;
  const int h = no_size ? (cur_rect.bottom - cur_rect.top) : wp_cy;
  *out_effective = RECT{x, y, x + w, y + h};
  return true;
}

// Higher-ZBID / IME / tooltip / OS shell-overlay classes that sit above
// desktop-band HWND_TOPMOST panels; zorder_drifted() must not fight them.
inline bool is_system_zorder_overlay_class(const wchar_t* cls) {
  if (cls == nullptr || cls[0] == L'\0')
    return false;
  static constexpr const wchar_t* kSystemClasses[] = {
      L"Shell_TrayWnd",
      L"Shell_SecondaryTrayWnd",
      L"IME",
      L"MSCTFIME UI",
      L"tooltips_class32",
      L"NotifyIconOverflowWindow",
      L"TopLevelWindowForOverflowXamlIsland",
      L"Windows.UI.Core.CoreWindow",
      L"EdgeUiInputTopWndClass",
      L"EdgeUiInputWndClass",
      L"ForegroundStaging",
      L"DummyDWMListenerWindow",
      L"ThumbnailDeviceHelperWnd",
      L"XamlExplorerHostIslandWindow",
      L"MultitaskingViewFrame",
      L"SoPY_Status",
  };
  for (const wchar_t* sys : kSystemClasses) {
    if (wcscmp(cls, sys) == 0)
      return true;
  }
  return false;
}

// Desktop shell & taskbar classes whose focus/foreground activation during
// Show Desktop (Win+D / Win+M) means the fullscreen app is no longer owning
// the screen and the panel should unhide without waiting on transient debounces.
inline bool is_desktop_or_taskbar_focus_class(const wchar_t* cls) {
  if (cls == nullptr || cls[0] == L'\0')
    return false;
  static constexpr const wchar_t* kDesktopOrTaskbarClasses[] = {
      L"Progman",
      L"WorkerW",
      L"SHELLDLL_DefView",
      L"SysListView32",
      L"Shell_TrayWnd",
      L"Shell_SecondaryTrayWnd",
  };
  for (const wchar_t* target : kDesktopOrTaskbarClasses) {
    if (wcscmp(cls, target) == 0)
      return true;
  }
  return false;
}

// Whether an Overview view should keep the shell panel visible on its monitor
// (already open, in the middle of its synchronous opening path, or still mapped
// during its closing animation).
inline bool overview_view_requires_panel_visible(bool is_open,
                                                 bool opening_in_progress,
                                                 bool is_visible = false) {
  return is_open || opening_in_progress || is_visible;
}

// Pure gate deciding whether Overview state must block SPI_SETWORKAREA and
// idle overview_restack() assertions — stays true throughout the entire close
// animation until the Overview window is actually unmapped.
inline bool overview_blocks_workarea_or_restack(bool overview_active,
                                                bool overview_open,
                                                bool overview_visible,
                                                bool overview_animating) {
  return overview_active || overview_open || overview_visible ||
         overview_animating;
}

// Pure predicate identifying an unminimized, non-decorated borderless or
// exclusive fullscreen window (e.g. DirectX/Vulkan game) covering @monitor_rect
// while sitting behind foreground desktop apps. Excludes normal maximized
// desktop windows (which have WS_CAPTION or WS_THICKFRAME+WS_MAXIMIZEBOX /
// IsZoomed).
inline bool is_background_fullscreen_candidate(const RECT& window_rect,
                                               const RECT& monitor_rect,
                                               bool is_zoomed,
                                               bool has_standard_frame,
                                               int tolerance_px = 2) {
  if (is_zoomed || has_standard_frame)
    return false;
  if (monitor_rect.right <= monitor_rect.left ||
      monitor_rect.bottom <= monitor_rect.top ||
      window_rect.right <= window_rect.left ||
      window_rect.bottom <= window_rect.top) {
    return false;
  }
  return window_rect.left <= monitor_rect.left + tolerance_px &&
         window_rect.top <= monitor_rect.top + tolerance_px &&
         window_rect.right >= monitor_rect.right - tolerance_px &&
         window_rect.bottom >= monitor_rect.bottom - tolerance_px;
}

// Pure gate deciding when an armed Overview open-uncloak should proceed:
// either the safety fallback timer fired, or both the Overview frame and any
// newly-unhidden shell panel frame on that monitor have painted.
inline bool should_complete_overview_uncloak(bool uncloak_armed,
                                             bool overview_painted,
                                             bool panel_pending_unhide_paint,
                                             bool fallback_timed_out) {
  if (!uncloak_armed)
    return false;
  if (fallback_timed_out)
    return true;
  return overview_painted && !panel_pending_unhide_paint;
}

// Top-to-bottom visible non-shell window entry for per-monitor Z-order
// fullscreen resolution.
struct ZOrderFullscreenCandidate {
  HMONITOR monitor = nullptr;
  bool is_desktop_view = false;
  bool covers_monitor = false;
};

// Resolve whether @target_mon is currently owned by a fullscreen window given
// top-to-bottom visible Z-order @items (excluding own shell windows, system
// overlays, transient/tool windows, and tiny windows). Returns the index of
// the winning fullscreen candidate, or static_cast<size_t>(-1) if unobstructed.
inline size_t resolve_monitor_fullscreen_index_from_zorder(
    HMONITOR target_mon,
    const ZOrderFullscreenCandidate* items,
    size_t count) {
  if (target_mon == nullptr || items == nullptr || count == 0)
    return static_cast<size_t>(-1);
  for (size_t i = 0; i < count; ++i) {
    if (items[i].is_desktop_view)
      return static_cast<size_t>(-1);
    if (items[i].monitor != target_mon)
      continue;
    return items[i].covers_monitor ? i : static_cast<size_t>(-1);
  }
  return static_cast<size_t>(-1);
}

inline bool resolve_monitor_fullscreen_from_zorder(
    HMONITOR target_mon,
    const ZOrderFullscreenCandidate* items,
    size_t count) {
  return resolve_monitor_fullscreen_index_from_zorder(
             target_mon, items, count) != static_cast<size_t>(-1);
}

// Pure predicate: decide whether a zoomed window is actually a borderless
// fullscreen window (e.g. Chromium/Electron F11 fullscreen with WS_THICKFRAME
// + WS_MAXIMIZEBOX but without WS_CAPTION) that must never be resized by
// workarea refit logic.
inline bool is_zoomed_fullscreen_skip_refit(const RECT& frame_rect,
                                            const RECT& monitor_rect,
                                            LONG_PTR style,
                                            int tolerance_px = 2) {
  const bool has_caption = (style & WS_CAPTION) == WS_CAPTION;
  if (has_caption)
    return false;
  if (monitor_rect.right <= monitor_rect.left ||
      monitor_rect.bottom <= monitor_rect.top ||
      frame_rect.right <= frame_rect.left ||
      frame_rect.bottom <= frame_rect.top) {
    return false;
  }
  return frame_rect.left <= monitor_rect.left + tolerance_px &&
         frame_rect.top <= monitor_rect.top + tolerance_px &&
         frame_rect.right >= monitor_rect.right - tolerance_px &&
         frame_rect.bottom >= monitor_rect.bottom - tolerance_px;
}

// Decide whether a pre-existing maximized standard window on a monitor whose
// work area was updated by WINOME needs a targeted refit so it stops sliding
// under the top panel (or leaving a stale taskbar gap at the bottom) without
// waiting for a user click.
inline bool should_refit_maximized_window_to_workarea(
    const RECT& frame_rect,
    const RECT& monitor_rect,
    const RECT& work_rect,
    bool is_zoomed,
    bool has_standard_frame,
    int tolerance_px = 2) {
  if (!is_zoomed || !has_standard_frame)
    return false;
  if (monitor_rect.right <= monitor_rect.left ||
      monitor_rect.bottom <= monitor_rect.top ||
      work_rect.right <= work_rect.left ||
      work_rect.bottom <= work_rect.top ||
      frame_rect.right <= frame_rect.left ||
      frame_rect.bottom <= frame_rect.top) {
    return false;
  }
  const bool work_differs_from_monitor =
      work_rect.left != monitor_rect.left ||
      work_rect.top != monitor_rect.top ||
      work_rect.right != monitor_rect.right ||
      work_rect.bottom != monitor_rect.bottom;
  if (!work_differs_from_monitor)
    return false;
  return frame_rect.top < work_rect.top - tolerance_px ||
         frame_rect.bottom < work_rect.bottom - 8 ||
         frame_rect.bottom > work_rect.bottom + tolerance_px ||
         frame_rect.left < work_rect.left - tolerance_px ||
         frame_rect.right > work_rect.right + tolerance_px;
}

// Compute the raw SetWindowPos rectangle that aligns a maximized window's
// DWM extended frame bounds to @work_rect while preserving its invisible
// Windows 10/11 resize borders (clamped to [0, 20] px per edge).
inline RECT compute_maximized_refit_raw_rect(const RECT& raw_rect,
                                             const RECT& frame_rect,
                                             const RECT& work_rect) {
  auto clamp_pad = [](LONG diff) -> LONG {
    if (diff < 0)
      return 0;
    if (diff > 20)
      return 20;
    return diff;
  };
  const LONG pad_l = clamp_pad(frame_rect.left - raw_rect.left);
  const LONG pad_t = clamp_pad(frame_rect.top - raw_rect.top);
  const LONG pad_r = clamp_pad(raw_rect.right - frame_rect.right);
  const LONG pad_b = clamp_pad(raw_rect.bottom - frame_rect.bottom);
  return RECT{
      work_rect.left - pad_l,
      work_rect.top - pad_t,
      work_rect.right + pad_r,
      work_rect.bottom + pad_b,
  };
}

// Compute resize-border overhang for a maximized window (WinRust frame_overhang):
// standard WS_THICKFRAME windows extend past the work area by
// SM_C{X,Y}FRAME + SM_CXPADDEDBORDER, while frameless or custom-inset windows
// sit flush inside @old_work and get (0, 0) overhang.
inline void compute_maximized_frame_overhang(const RECT& win_rect,
                                             const RECT& old_work,
                                             LONG sys_fx,
                                             LONG sys_fy,
                                             bool has_thickframe,
                                             LONG* out_fx,
                                             LONG* out_fy) {
  LONG fx = 0;
  LONG fy = 0;
  if (has_thickframe &&
      !(win_rect.left >= old_work.left && win_rect.top >= old_work.top &&
        win_rect.right <= old_work.right &&
        win_rect.bottom <= old_work.bottom)) {
    fx = std::max<LONG>(0, sys_fx);
    fy = std::max<LONG>(0, sys_fy);
  }
  if (out_fx != nullptr)
    *out_fx = fx;
  if (out_fy != nullptr)
    *out_fy = fy;
}

// Compute target rectangle for an already-maximized window when work area moves
// from @old_work to @want_work using per-edge invisible border padding
// (@pad_l, @pad_t, @pad_r, @pad_b): trims edges that now overhang @want_work
// and expands edges that @want_work released (or all 4 edges when @refit_all
// is true right after WM_DISPLAYCHANGE). Using per-edge pads prevents UWP /
// WinUI / custom-chrome maximized windows (whose pad_t == 0 while pad_l/r/b >
// 0) from sliding under the top bar.
inline RECT compute_incremental_maximized_refit_rect_padded(
    const RECT& win_rect,
    const RECT& old_work,
    const RECT& want_work,
    LONG pad_l,
    LONG pad_t,
    LONG pad_r,
    LONG pad_b,
    bool refit_all) {
  const LONG wl = want_work.left - std::max<LONG>(0, pad_l);
  const LONG wt = want_work.top - std::max<LONG>(0, pad_t);
  const LONG wr = want_work.right + std::max<LONG>(0, pad_r);
  const LONG wb = want_work.bottom + std::max<LONG>(0, pad_b);
  RECT out{};
  out.left = (win_rect.left < wl ||
              (win_rect.left > wl && (want_work.left < old_work.left || refit_all)))
                 ? wl
                 : win_rect.left;
  out.top = (win_rect.top < wt ||
             (win_rect.top > wt && (want_work.top < old_work.top || refit_all)))
                ? wt
                : win_rect.top;
  out.right = (win_rect.right > wr ||
               (win_rect.right < wr && (want_work.right > old_work.right || refit_all)))
                  ? wr
                  : win_rect.right;
  out.bottom = (win_rect.bottom > wb ||
                (win_rect.bottom < wb && (want_work.bottom > old_work.bottom || refit_all)))
                   ? wb
                   : win_rect.bottom;
  return out;
}

inline RECT compute_incremental_maximized_refit_rect(const RECT& win_rect,
                                                     const RECT& old_work,
                                                     const RECT& want_work,
                                                     LONG fx,
                                                     LONG fy,
                                                     bool refit_all) {
  return compute_incremental_maximized_refit_rect_padded(
      win_rect, old_work, want_work, fx, fy, fx, fy, refit_all);
}

// Convert @work_rect on @monitor_rect into Win32 WINDOWPLACEMENT workspace
// coordinates (shifted by what top/left bars reserve).
inline RECT compute_workspace_rect_for_placement(const RECT& work_rect,
                                                 const RECT& monitor_rect) {
  const LONG dx = work_rect.left - monitor_rect.left;
  const LONG dy = work_rect.top - monitor_rect.top;
  return RECT{
      work_rect.left - dx,
      work_rect.top - dy,
      work_rect.right - dx,
      work_rect.bottom - dy,
  };
}

// Clamp a maximized window's WINDOWPLACEMENT::rcNormalPosition into the
// monitor's workspace coordinates so un-maximizing later never lands under the
// top bar. Returns true and writes *out_clamped only if the rect changed.
inline bool clamp_normal_placement_rect(const RECT& normal_rc,
                                        const RECT& work_rect,
                                        const RECT& monitor_rect,
                                        RECT* out_clamped) {
  if (out_clamped == nullptr || work_rect.right <= work_rect.left ||
      work_rect.bottom <= work_rect.top ||
      normal_rc.right <= normal_rc.left || normal_rc.bottom <= normal_rc.top) {
    return false;
  }
  const RECT ws = compute_workspace_rect_for_placement(work_rect, monitor_rect);
  const LONG max_w = ws.right - ws.left;
  const LONG max_h = ws.bottom - ws.top;
  if (max_w <= 0 || max_h <= 0)
    return false;
  const LONG nw = std::min(normal_rc.right - normal_rc.left, max_w);
  const LONG nh = std::min(normal_rc.bottom - normal_rc.top, max_h);
  const LONG x = std::clamp(normal_rc.left, ws.left, ws.right - nw);
  const LONG y = std::clamp(normal_rc.top, ws.top, ws.bottom - nh);
  const RECT clamped{x, y, x + nw, y + nh};
  if (WorkareaAssertGuard::rects_equal(normal_rc, clamped))
    return false;
  *out_clamped = clamped;
  return true;
}

// Detect a framed restored window that inherited maximized full-monitor +
// invisible resize-border dimensions (mw+8..mw+32 by mh+8..mh+32) and clamp it
// back into @work_rect. Leaves normal windows and multi-monitor windows alone.
inline bool compute_oversized_restored_clamp(const RECT& win_rect,
                                             const RECT& monitor_rect,
                                             const RECT& work_rect,
                                             bool has_caption_and_thickframe,
                                             RECT* out_target) {
  if (!has_caption_and_thickframe || out_target == nullptr ||
      monitor_rect.right <= monitor_rect.left ||
      monitor_rect.bottom <= monitor_rect.top ||
      work_rect.right <= work_rect.left || work_rect.bottom <= work_rect.top) {
    return false;
  }
  const LONG ww = win_rect.right - win_rect.left;
  const LONG wh = win_rect.bottom - win_rect.top;
  const LONG mw = monitor_rect.right - monitor_rect.left;
  const LONG mh = monitor_rect.bottom - monitor_rect.top;
  if (ww < mw + 8 || wh < mh + 8 || ww > mw + 32 || wh > mh + 32)
    return false;
  *out_target = work_rect;
  return true;
}

// Clamp a non-maximized framed window whose visible top frame intrudes into
// this monitor's reserved top-bar strip [monitor_rect.top - 8, work_rect.top):
// - Snapped/arranged windows (IsWindowArranged == TRUE, e.g. top-half, left/
//   right-half, or quadrant tiles) have their top edge trimmed to work_rect.top
//   while preserving their bottom seam with adjacent tiled windows.
// - Normal floating windows trapped under the top bar are shifted downward so
//   their titlebar sits cleanly below work_rect.top (clamped to work_rect.bottom).
// - Windows spanning upward onto a stacked monitor above (frame_rect.top <
//   monitor_rect.top - 8), frameless windows, and full-monitor windows are left
//   untouched.
inline bool compute_non_maximized_workarea_clamp(
    const RECT& raw_rect,
    const RECT& frame_rect,
    const RECT& monitor_rect,
    const RECT& work_rect,
    bool is_arranged,
    bool has_caption_and_thickframe,
    RECT* out_target_raw,
    int tolerance_px = 2) {
  if (!has_caption_and_thickframe || out_target_raw == nullptr ||
      monitor_rect.right <= monitor_rect.left ||
      monitor_rect.bottom <= monitor_rect.top ||
      work_rect.right <= work_rect.left ||
      work_rect.bottom <= work_rect.top ||
      frame_rect.right <= frame_rect.left ||
      frame_rect.bottom <= frame_rect.top) {
    return false;
  }
  if (work_rect.top <= monitor_rect.top)
    return false;
  // Require the visible top edge to lie inside this monitor's top-bar strip
  // (never yank windows that intentionally straddle a monitor stacked above).
  if (frame_rect.top < monitor_rect.top - 8 ||
      frame_rect.top >= work_rect.top - tolerance_px) {
    return false;
  }
  // Never disturb a non-arranged window covering the entire monitor (e.g.
  // decorated fullscreen window).
  if (!is_arranged &&
      frame_rect.left <= monitor_rect.left + tolerance_px &&
      frame_rect.top <= monitor_rect.top + tolerance_px &&
      frame_rect.right >= monitor_rect.right - tolerance_px &&
      frame_rect.bottom >= monitor_rect.bottom - tolerance_px) {
    return false;
  }

  auto clamp_pad = [](LONG diff) -> LONG {
    if (diff < 0)
      return 0;
    if (diff > 20)
      return 20;
    return diff;
  };
  const LONG pad_l = clamp_pad(frame_rect.left - raw_rect.left);
  const LONG pad_t = clamp_pad(frame_rect.top - raw_rect.top);
  const LONG pad_r = clamp_pad(raw_rect.right - frame_rect.right);
  const LONG pad_b = clamp_pad(raw_rect.bottom - frame_rect.bottom);

  const LONG work_h = work_rect.bottom - work_rect.top;
  const LONG min_h = std::min<LONG>(160, work_h);
  RECT new_frame = frame_rect;
  if (is_arranged) {
    new_frame.top = work_rect.top;
    new_frame.bottom = std::min(frame_rect.bottom, work_rect.bottom);
    if (new_frame.bottom - new_frame.top < min_h)
      new_frame.bottom = std::min(work_rect.bottom, new_frame.top + min_h);
    const LONG clamped_l = std::max(frame_rect.left, work_rect.left);
    const LONG clamped_r = std::min(frame_rect.right, work_rect.right);
    if (clamped_r - clamped_l >= 64) {
      new_frame.left = clamped_l;
      new_frame.right = clamped_r;
    }
  } else {
    const LONG dy = work_rect.top - frame_rect.top;
    new_frame.top = work_rect.top;
    new_frame.bottom = std::min(work_rect.bottom, frame_rect.bottom + dy);
    if (new_frame.bottom - new_frame.top < min_h)
      new_frame.bottom = std::min(work_rect.bottom, new_frame.top + min_h);
  }

  const RECT target_raw{
      new_frame.left - pad_l,
      new_frame.top - pad_t,
      new_frame.right + pad_r,
      new_frame.bottom + pad_b,
  };
  if (target_raw.right <= target_raw.left ||
      target_raw.bottom <= target_raw.top ||
      WorkareaAssertGuard::rects_equal(raw_rect, target_raw)) {
    return false;
  }
  *out_target_raw = target_raw;
  return true;
}

// Per-HWND rate limiter for maximized-window workarea refits on SkipUnchanged
// passes: ensures out-of-bounds maximized windows (e.g. uncloaked after a
// virtual desktop switch or Chromium/Electron windows that snapped back to y=0
// after an async refit) are promptly recovered without ever entering a
// SetWindowPos loop against an app that ignores workarea bounds.
struct MaximizedRefitGuard {
  static constexpr int64_t kWindowMs = 2000;
  static constexpr int kMaxAttemptsPerWindow = 3;
  static constexpr int64_t kCooldownMs = 10000;
  static constexpr int64_t kMinGapMs = 100;
  static constexpr size_t kMaxEntries = 64;

  struct Entry {
    HWND hwnd = nullptr;
    int64_t window_start_ms = -1;
    int64_t last_attempt_ms = -1;
    int64_t cooldown_until_ms = 0;
    int attempts = 0;
  };

  Entry entries[kMaxEntries]{};
  size_t count = 0;

  void reset() { count = 0; }

  void note_workarea_changed() {
    // A real SPI_SETWORKAREA transition clears prior per-HWND cooldowns so
    // every visible maximized window gets an immediate refit pass.
    count = 0;
  }

  bool allow_refit(HWND hwnd, int64_t now_ms, bool bypass_rate_limit = false) {
    if (hwnd == nullptr)
      return false;
    Entry* slot = nullptr;
    for (size_t i = 0; i < count; ++i) {
      if (entries[i].hwnd == hwnd) {
        slot = &entries[i];
        break;
      }
    }
    if (slot == nullptr) {
      if (count >= kMaxEntries) {
        for (size_t i = 1; i < kMaxEntries; ++i)
          entries[i - 1] = entries[i];
        count = kMaxEntries - 1;
      }
      slot = &entries[count++];
      *slot = Entry{hwnd, -1, -1, 0, 0};
    }
    if (bypass_rate_limit) {
      slot->window_start_ms = now_ms;
      slot->last_attempt_ms = now_ms;
      slot->cooldown_until_ms = 0;
      slot->attempts = 1;
      return true;
    }
    if (now_ms < slot->cooldown_until_ms)
      return false;
    if (slot->last_attempt_ms >= 0 && now_ms >= slot->last_attempt_ms &&
        (now_ms - slot->last_attempt_ms) < kMinGapMs) {
      return false;
    }
    if (slot->window_start_ms < 0 || now_ms < slot->window_start_ms ||
        (now_ms - slot->window_start_ms) > kWindowMs) {
      slot->window_start_ms = now_ms;
      slot->attempts = 1;
    } else {
      ++slot->attempts;
      if (slot->attempts > kMaxAttemptsPerWindow) {
        slot->cooldown_until_ms = now_ms + kCooldownMs;
        return false;
      }
    }
    slot->last_attempt_ms = now_ms;
    return true;
  }
};

// #9 Game / anti-cheat process matcher (pure, unit-tested).
inline bool is_anticheat_or_game_process_name(const wchar_t* proc_name) {
  if (proc_name == nullptr || proc_name[0] == L'\0')
    return false;
  // Match basename only if a full path was passed.
  const wchar_t* base = proc_name;
  for (const wchar_t* p = proc_name; *p != L'\0'; ++p) {
    if (*p == L'\\' || *p == L'/')
      base = p + 1;
  }
  static const wchar_t* const kKnown[] = {
      L"vgtray.exe", L"vgc.exe",
      L"easyanticheat.exe", L"easyanticheat_eos.exe",
      L"beservice.exe", L"bedaisy.exe",
      L"faceitclient.exe", L"ace-tray.exe", L"sguard64.exe", L"sguardsvc64.exe",
      L"worldofwarships64.exe", L"worldofwarships.exe",
      L"genshinimpact.exe", L"starrail.exe", L"zenlesszonezero.exe",
      L"valorant-win64-shipping.exe", L"cs2.exe", L"dota2.exe",
      L"r5apex.exe", L"tslgame.exe", L"overwatch.exe",
  };
  for (const wchar_t* k : kKnown) {
    if (_wcsicmp(base, k) == 0)
      return true;
  }
  return false;
}

// Returns true when Game/Anti-Cheat Auto-Quiet Mode (#9) is enabled and an
// active fullscreen app/game or anti-cheat foreground process is detected.
bool fullscreen_watcher_is_game_quiet_active();

}  // namespace winome
