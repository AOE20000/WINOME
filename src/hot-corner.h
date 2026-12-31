// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// GNOME-style top-left hot corner that opens the Activities overview.

#pragma once

#include <windows.h>
#include <cstddef>

namespace winome {

struct HotCornerMonitor {
  HMONITOR hmonitor = nullptr;
  RECT rect{};
};

// Pure boundary hit-test helper (unit-tested in winome-tests).
inline bool hot_corner_hit_test(int x,
                                int y,
                                const RECT& monitor_rect,
                                int corner_size_px = 5) {
  if (corner_size_px < 0 || monitor_rect.right <= monitor_rect.left ||
      monitor_rect.bottom <= monitor_rect.top) {
    return false;
  }
  return x >= monitor_rect.left &&
         x <= monitor_rect.left + corner_size_px &&
         y >= monitor_rect.top &&
         y <= monitor_rect.top + corner_size_px;
}

// Pure multi-monitor hot-corner hit-test helper (unit-tested in winome-tests).
// Returns the index of the monitor whose top-left hot corner contains (x, y),
// or -1 if none matched.
inline int hot_corner_hit_test_monitors(int x,
                                        int y,
                                        const HotCornerMonitor* monitors,
                                        size_t count,
                                        int corner_size_px = 5) {
  if (monitors == nullptr || count == 0)
    return -1;
  for (size_t i = 0; i < count; ++i) {
    if (hot_corner_hit_test(x, y, monitors[i].rect, corner_size_px))
      return static_cast<int>(i);
  }
  return -1;
}

// Pure helper: clamp an unclamped WH_MOUSE_LL pointer coordinate (e.g. (-2, -1)
// when pushing hard against the top-left edge of a monitor) onto the nearest
// point inside the union of active monitor rectangles. Points already inside
// any monitor are returned unchanged.
inline void clamp_point_to_monitors(int x,
                                    int y,
                                    const HotCornerMonitor* monitors,
                                    size_t count,
                                    int* out_x,
                                    int* out_y) {
  int rx = x;
  int ry = y;
  if (monitors != nullptr && count > 0) {
    bool inside_any = false;
    for (size_t i = 0; i < count; ++i) {
      const RECT& r = monitors[i].rect;
      if (r.right > r.left && r.bottom > r.top &&
          x >= r.left && x < r.right && y >= r.top && y < r.bottom) {
        inside_any = true;
        break;
      }
    }
    if (!inside_any) {
      long long best_d2 = -1;
      for (size_t i = 0; i < count; ++i) {
        const RECT& r = monitors[i].rect;
        if (r.right <= r.left || r.bottom <= r.top)
          continue;
        const int cx = (x < r.left) ? r.left : ((x >= r.right) ? (r.right - 1) : x);
        const int cy = (y < r.top) ? r.top : ((y >= r.bottom) ? (r.bottom - 1) : y);
        const long long dx = static_cast<long long>(x) - cx;
        const long long dy = static_cast<long long>(y) - cy;
        const long long d2 = dx * dx + dy * dy;
        if (best_d2 < 0 || d2 < best_d2) {
          best_d2 = d2;
          rx = cx;
          ry = cy;
        }
      }
    }
  }
  if (out_x != nullptr)
    *out_x = rx;
  if (out_y != nullptr)
    *out_y = ry;
}

// Pure hysteresis state transition for the top-left hot corner (matching GNOME
// Shell's exit barrier): once latched in monitor @cur_corner_idx, the pointer
// must leave the wider @exit_size_px zone before re-arming, so staying in the
// corner past the cooldown (including unclamped negative WH_MOUSE_LL edge
// overshoots like (-2, -1)) and then moving out never re-triggers Overview.
inline int hot_corner_step_state(int x,
                                 int y,
                                 const HotCornerMonitor* monitors,
                                 size_t count,
                                 int cur_corner_idx,
                                 int enter_size_px,
                                 int exit_size_px,
                                 bool* out_should_trigger) {
  if (out_should_trigger != nullptr)
    *out_should_trigger = false;
  if (monitors == nullptr || count == 0)
    return -1;
  clamp_point_to_monitors(x, y, monitors, count, &x, &y);
  const int safe_exit =
      exit_size_px >= enter_size_px ? exit_size_px : enter_size_px;
  if (cur_corner_idx >= 0 && static_cast<size_t>(cur_corner_idx) < count) {
    if (hot_corner_hit_test(x, y,
                            monitors[static_cast<size_t>(cur_corner_idx)].rect,
                            safe_exit)) {
      return cur_corner_idx;
    }
    const int other =
        hot_corner_hit_test_monitors(x, y, monitors, count, enter_size_px);
    if (other >= 0 && other != cur_corner_idx) {
      if (out_should_trigger != nullptr)
        *out_should_trigger = true;
      return other;
    }
    return -1;
  }
  const int hit =
      hot_corner_hit_test_monitors(x, y, monitors, count, enter_size_px);
  if (hit >= 0) {
    if (out_should_trigger != nullptr)
      *out_should_trigger = true;
  }
  return hit;
}

// Start event-driven top-left hot-corner monitoring across all active displays.
void start_hot_corner(HWND panel_hwnd);

// Stop the hot-corner hook thread cleanly on shutdown.
void stop_hot_corner(void);

// Suppress/un-suppress hot-corner hook globally while all monitors are hidden
// (locked session or fullscreen on all panels) so fullscreen games incur zero
// hook work. Per-monitor suppression is also checked at trigger time.
void hot_corner_set_suppressed(bool suppressed);

// Refresh cached monitor coordinates across all displays after display/DPI changes.
void hot_corner_refresh_bounds(void);

// Feed pointer screen coordinates from panel motion/leave events into the
// shared hot-corner state machine (bypasses UIPI when elevated apps hold focus).
void hot_corner_notify_pointer(int screen_x, int screen_y);

// Returns true if the cursor was last recorded inside a monitor's hot corner.
bool hot_corner_is_in_corner(void);

}  // namespace winome
