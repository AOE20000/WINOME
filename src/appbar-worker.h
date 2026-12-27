// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Dedicated background Win32 AppBar worker (ABM_NEW/ABM_QUERYPOS/ABM_SETPOS/
// ABM_REMOVE) so GTK4 main loop never blocks on Explorer SHAppBarMessage calls.

#pragma once

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace winome {

// Target top-bar AppBar reservation on a single physical monitor.
struct AppBarBandTarget {
  RECT monitor_rect{};
  int strip_height = 0;
};

// Filter invalid monitor bands and deduplicate identical monitor rects while
// preserving deterministic ordering (primary first when supplied first).
inline std::vector<AppBarBandTarget> normalize_appbar_band_targets(
    const std::vector<AppBarBandTarget>& raw) {
  std::vector<AppBarBandTarget> out;
  out.reserve(raw.size());
  for (const auto& t : raw) {
    if (t.monitor_rect.right <= t.monitor_rect.left ||
        t.monitor_rect.bottom <= t.monitor_rect.top || t.strip_height <= 0) {
      continue;
    }
    bool dup = false;
    for (const auto& existing : out) {
      if (existing.monitor_rect.left == t.monitor_rect.left &&
          existing.monitor_rect.top == t.monitor_rect.top &&
          existing.monitor_rect.right == t.monitor_rect.right &&
          existing.monitor_rect.bottom == t.monitor_rect.bottom) {
        dup = true;
        break;
      }
    }
    if (!dup)
      out.push_back(t);
  }
  return out;
}

inline bool same_appbar_band_targets(
    const std::vector<AppBarBandTarget>& a,
    const std::vector<AppBarBandTarget>& b) {
  if (a.size() != b.size())
    return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].strip_height != b[i].strip_height ||
        a[i].monitor_rect.left != b[i].monitor_rect.left ||
        a[i].monitor_rect.top != b[i].monitor_rect.top ||
        a[i].monitor_rect.right != b[i].monitor_rect.right ||
        a[i].monitor_rect.bottom != b[i].monitor_rect.bottom) {
      return false;
    }
  }
  return true;
}

// Sanitize an Explorer ABM_QUERYPOS edge offset (WinRust sane_edge, #106):
// reject negative or corrupt offsets > monitor_extent / 4 by resetting to 0.
inline LONG sanitize_appbar_edge_offset(LONG offset, LONG monitor_extent) {
  if (monitor_extent <= 0)
    return 0;
  if (offset >= 0 && offset <= monitor_extent / 4)
    return offset;
  return 0;
}

// Compute the sanitized ABE_TOP AppBar rect after ABM_QUERYPOS returned
// @query_rect for @monitor_rect and @strip_height.
inline RECT compute_appbar_top_band(const RECT& monitor_rect,
                                    const RECT& query_rect,
                                    int strip_height) {
  const LONG mon_h = monitor_rect.bottom - monitor_rect.top;
  if (monitor_rect.right <= monitor_rect.left || mon_h <= 0 || strip_height <= 0)
    return RECT{};
  const LONG clamped_strip =
      std::clamp<LONG>(strip_height, 1, std::max<LONG>(1, mon_h / 4));
  const LONG offset =
      sanitize_appbar_edge_offset(query_rect.top - monitor_rect.top, mon_h);
  return RECT{
      monitor_rect.left,
      monitor_rect.top + offset,
      monitor_rect.right,
      monitor_rect.top + offset + clamped_strip,
  };
}

// Deduplicates ABM_SETPOS submissions (WinRust LAST_APPBAR) so identical
// (edge, rect) placements are never redundantly sent to Explorer.
struct AppBarDedupState {
  bool registered = false;
  UINT last_edge = static_cast<UINT>(-1);
  RECT last_rect{};

  void reset_for_explorer_restart() {
    registered = false;
    last_edge = static_cast<UINT>(-1);
    last_rect = RECT{};
  }

  void clear_last_pos() {
    last_edge = static_cast<UINT>(-1);
    last_rect = RECT{};
  }

  // Returns true if ABM_SETPOS should be sent and updates cached state.
  bool should_send_setpos(UINT edge, const RECT& rc) {
    if (last_edge == edge && last_rect.left == rc.left &&
        last_rect.top == rc.top && last_rect.right == rc.right &&
        last_rect.bottom == rc.bottom) {
      return false;
    }
    last_edge = edge;
    last_rect = rc;
    return true;
  }
};

struct AppBarWorkerCallbacks {
  // Invoked asynchronously on the GLib main loop when Explorer fires
  // ABN_POSCHANGED. Callers should re-check workarea drift via SPI_SETWORKAREA
  // ONLY (never re-send ABM_SETPOS from a drift handler).
  void (*on_pos_changed)() = nullptr;
};

// Start the background AppBar Win32 message-pump thread (idempotent).
void appbar_worker_start(const AppBarWorkerCallbacks& cbs);

// Asynchronously register (ABM_NEW) if needed and update ABE_TOP reservations
// (ABM_QUERYPOS + sane_edge + deduplicated ABM_SETPOS) across all active panel
// monitors on the worker thread.
// Call ONLY on startup, display/DPI topology change, secondary-panel change,
// or panel height change — never from routine workarea drift correction.
void appbar_worker_sync_top_bars_async(
    const std::vector<AppBarBandTarget>& targets);

// Single-monitor convenience wrapper for appbar_worker_sync_top_bars_async().
void appbar_worker_sync_top_bar_async(const RECT& monitor_rect,
                                      int strip_height);

// Asynchronously reset all AppBar registrations after Explorer restarts
// (TaskbarCreated) and re-register ABM_NEW + ABM_SETPOS for @targets.
void appbar_worker_on_explorer_restarted_async(
    const std::vector<AppBarBandTarget>& targets);

// Single-monitor convenience wrapper for
// appbar_worker_on_explorer_restarted_async().
void appbar_worker_on_explorer_restarted_async(const RECT& monitor_rect,
                                               int strip_height);

// Stop the background AppBar thread and issue ABM_REMOVE cleanly (bounded wait).
void appbar_worker_stop();

}  // namespace winome
