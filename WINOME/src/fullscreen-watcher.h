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

  const int max_h = std::min(96, std::max(1, mon_h / 4));
  const int min_h = std::min(20, max_h);
  if (candidate_height >= min_h && candidate_height <= max_h)
    return candidate_height;

  const int fb = (fallback_height > 0) ? fallback_height : 32;
  return std::clamp(fb, min_h, max_h);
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
  DeferCooldown,
  DeferBackoff,
  Apply,
};

// Rate-limits and loop-protects SPI_SETWORKAREA re-assertions so external OS
// workarea updates or window-edge drags never trigger an oscillation storm,
// while recovering quickly without multi-second unreserved gaps.
struct WorkareaAssertGuard {
  static constexpr int64_t kMinApplyIntervalMs = 120;
  static constexpr int64_t kBurstWindowMs = 3000;
  static constexpr int kMaxBurstApplies = 8;
  static constexpr int64_t kBackoffDurationMs = 1000;
  static constexpr int64_t kMaxBackoffDurationMs = 8000;
  static constexpr int64_t kWorkareaSettleGraceMs = 600;
  static constexpr int64_t kStableResetMs = 1500;

  int64_t last_apply_ms = -1;
  int64_t burst_window_start_ms = -1;
  int64_t backoff_until_ms = 0;
  int64_t workarea_settle_until_ms = 0;
  int burst_count = 0;
  int consecutive_backoff_count = 0;
  bool pending_after_defer = false;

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
                                bool in_move_size) {
    if (!primary_valid || desired.right <= desired.left ||
        desired.bottom <= desired.top) {
      return WorkareaAssertAction::SkipInvalidMonitor;
    }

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

    if (woke_from_backoff || burst_window_start_ms < 0 ||
        (now_ms - burst_window_start_ms) > kBurstWindowMs) {
      burst_window_start_ms = now_ms;
      // After a sustained backoff, allow a single probe apply before
      // escalating backoff again if Explorer/OS immediately overwrites it.
      burst_count = (consecutive_backoff_count > 0) ? kMaxBurstApplies : 1;
    } else {
      ++burst_count;
      if (burst_count > kMaxBurstApplies) {
        const int shift = std::min(consecutive_backoff_count, 3);
        const int64_t dur = std::min<int64_t>(kBackoffDurationMs << shift,
                                              kMaxBackoffDurationMs);
        ++consecutive_backoff_count;
        backoff_until_ms = now_ms + dur;
        pending_after_defer = true;
        return WorkareaAssertAction::DeferBackoff;
      }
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
      if (!in.currently_hidden && hide_debounce_ms > 0) {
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

// Thread-safe hint from global keyboard hook (e.g. Win+D / Win+M) to
// re-evaluate fullscreen panel visibility shortly after Explorer acts.
void notify_show_desktop_hint_async(void);

// Immediately re-assert panel workarea & toolwindow style (e.g. SPI_SETWORKAREA).
void reassert_panel_workarea_now(void);

// True while the primary panel is hidden (fullscreen app on primary or locked).
bool panel_hidden(void);

// True while the panel covering @mon is hidden.
bool panel_hidden_for_monitor(HMONITOR mon);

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
// (already open, or in the middle of its synchronous opening path before
// start_state_transition() flips m_target_state from HIDDEN).
inline bool overview_view_requires_panel_visible(bool is_open,
                                                 bool opening_in_progress) {
  return is_open || opening_in_progress;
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

}  // namespace winome
