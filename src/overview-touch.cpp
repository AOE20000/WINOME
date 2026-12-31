// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Win32 WM_POINTER touch gesture interception and Raw Input HID Digitizer
// (UsagePage 0x0D / Usage 0x04) desktop + overview multi-touch & bezel-swipe
// driver extracted from overview.cpp (Item #65 Stage 4).

#include "overview-internal.h"

#include <hidusage.h>
#include <hidpi.h>

namespace winome {
namespace ov_detail {

static bool
query_touch_pointer_screen_pt (WPARAM wParam,
                               LPARAM lParam,
                               POINT *out_pt,
                               UINT32 *out_id,
                               bool *out_in_contact = nullptr)
{
  static constexpr UINT32 kPtTouch = 2u;
  static constexpr UINT32 kPointerFlagInContact = 0x00000004u;
  if (out_in_contact != nullptr)
    *out_in_contact = false;
  using GetPointerTypeFn = BOOL (WINAPI *) (UINT32, UINT32 *);
  struct WinPointerInfoMinimal {
    UINT32 pointerType;
    UINT32 pointerId;
    UINT32 frameId;
    UINT32 pointerFlags;
    HANDLE sourceDevice;
    HWND hwndTarget;
    POINT ptPixelLocation;
    POINT ptHimetricLocation;
    POINT ptPixelLocationRaw;
    POINT ptHimetricLocationRaw;
    DWORD dwTime;
    UINT32 historyCount;
    INT32 InputData;
    DWORD dwKeyStates;
    UINT64 PerformanceCount;
    INT32 ButtonChangeType;
  };
  using GetPointerInfoFn = BOOL (WINAPI *) (UINT32, WinPointerInfoMinimal *);
  static GetPointerTypeFn s_get_type = reinterpret_cast<GetPointerTypeFn> (
      reinterpret_cast<void *> (
          GetProcAddress (GetModuleHandleW (L"user32.dll"), "GetPointerType")));
  static GetPointerInfoFn s_get_info = reinterpret_cast<GetPointerInfoFn> (
      reinterpret_cast<void *> (
          GetProcAddress (GetModuleHandleW (L"user32.dll"), "GetPointerInfo")));
  const UINT32 pid = static_cast<UINT32> (LOWORD (wParam));
  if (s_get_type != nullptr) {
    UINT32 ptype = 0;
    if (s_get_type (pid, &ptype) && ptype != kPtTouch)
      return false;
  }
  if (out_id != nullptr)
    *out_id = pid;
  if (s_get_info != nullptr) {
    WinPointerInfoMinimal info{};
    if (s_get_info (pid, &info)) {
      if (info.pointerType != kPtTouch)
        return false;
      if (out_pt != nullptr)
        *out_pt = info.ptPixelLocation;
      if (out_in_contact != nullptr)
        *out_in_contact = (info.pointerFlags & kPointerFlagInContact) != 0;
      return true;
    }
  }
  // Fallback for WM_POINTERUP / WM_POINTERCAPTURECHANGED where Windows may
  // already have retired the pointer handle: lParam carries screen coordinates.
  if (out_pt != nullptr) {
    out_pt->x = static_cast<int> (static_cast<short> (LOWORD (lParam)));
    out_pt->y = static_cast<int> (static_cast<short> (HIWORD (lParam)));
  }
  return true;
}

bool
handle_overview_win32_touch_pointer (OverviewView *v,
                                     HWND hwnd,
                                     UINT msg,
                                     WPARAM wParam,
                                     LPARAM lParam)
{
  (void)hwnd;
  static constexpr UINT kWmPointerUpdate = 0x0245u;
  static constexpr UINT kWmPointerDown = 0x0246u;
  static constexpr UINT kWmPointerUp = 0x0247u;
  static constexpr UINT kWmPointerCaptureChanged = 0x024Cu;
  static constexpr UINT32 kPtTouch = 2u;
  static constexpr UINT32 kPointerFlagInContact = 0x00000004u;

  if (v == nullptr || !get_config ().touch_gestures_enabled || !v->m_placed ||
      v->m_target_state == ControlsState::HIDDEN || v->m_search_mode ||
      v->m_folder_dialog_open) {
    return false;
  }

  POINT scr_pt{};
  UINT32 pid = 0;
  bool in_contact = false;
  if (!query_touch_pointer_screen_pt (wParam, lParam, &scr_pt, &pid,
                                      &in_contact)) {
    return false;
  }
  if (msg == kWmPointerDown || in_contact)
    g_last_touch_input_us = g_get_monotonic_time ();

  // Query all simultaneous PT_TOUCH contacts in this pointer frame via
  // GetPointerFrameInfo (Win8+, official multi-touch frame API used by
  // Chromium / SDL3 / Qt). Even if Finger 1 lost capture to DefWindowProcW,
  // the hardware frame still reports all currently touching fingers together.
  struct WinPointerInfoMinimal {
    UINT32 pointerType;
    UINT32 pointerId;
    UINT32 frameId;
    UINT32 pointerFlags;
    HANDLE sourceDevice;
    HWND hwndTarget;
    POINT ptPixelLocation;
    POINT ptHimetricLocation;
    POINT ptPixelLocationRaw;
    POINT ptHimetricLocationRaw;
    DWORD dwTime;
    UINT32 historyCount;
    INT32 InputData;
    DWORD dwKeyStates;
    UINT64 PerformanceCount;
    INT32 ButtonChangeType;
  };
  using GetPointerFrameInfoFn =
      BOOL (WINAPI *) (UINT32, UINT32 *, WinPointerInfoMinimal *);
  using SkipPointerFrameMessagesFn = BOOL (WINAPI *) (UINT32);
  static GetPointerFrameInfoFn s_get_frame =
      reinterpret_cast<GetPointerFrameInfoFn> (reinterpret_cast<void *> (
          GetProcAddress (GetModuleHandleW (L"user32.dll"),
                          "GetPointerFrameInfo")));
  static SkipPointerFrameMessagesFn s_skip_frame =
      reinterpret_cast<SkipPointerFrameMessagesFn> (reinterpret_cast<void *> (
          GetProcAddress (GetModuleHandleW (L"user32.dll"),
                          "SkipPointerFrameMessages")));

  auto count_active = [&] () -> int {
    int n = 0;
    for (const auto &c : v->m_touch_contacts) {
      if (c.active)
        ++n;
    }
    return n;
  };
  auto find_contact = [&] (UINT32 id) -> OverviewView::TouchContact * {
    for (auto &c : v->m_touch_contacts) {
      if ((c.active || c.seen_in_gesture) && c.id == id)
        return &c;
    }
    return nullptr;
  };
  auto clear_contacts = [&] () {
    for (auto &c : v->m_touch_contacts)
      c = {};
    v->m_touch_max_fingers = 0;
    v->m_touch_swallowed = false;
    v->m_touch_multi_dispatched = false;
    v->m_touch_started_on_interactive = false;
    v->m_touch_start_us = 0;
    v->m_wmptr_swipe_axis.reset ();
    v->m_wmptr_swipe_active = false;
    v->m_wmptr_swipe_rejected = false;
    v->m_wmptr_swipe_is_peek = false;
    v->m_wmptr_swipe_ori = SwipeOrientation::None;
    v->m_wmptr_swipe_has_last = false;
    v->m_wmptr_swipe_last_cnt = 0;
  };
  auto compute_active_centroid = [&] (double *out_x, double *out_y) -> int {
    double sx = 0.0, sy = 0.0;
    int cnt = 0;
    for (const auto &c : v->m_touch_contacts) {
      if (c.active) {
        sx += static_cast<double> (c.cur_pt.x);
        sy += static_cast<double> (c.cur_pt.y);
        ++cnt;
      }
    }
    if (cnt > 0) {
      *out_x = sx / static_cast<double> (cnt);
      *out_y = sy / static_cast<double> (cnt);
    }
    return cnt;
  };
  auto feed_wmptr_continuous_swipe = [&] (gint64 now_t_us) {
    if (v->m_swipe_from_hid || now_t_us < v->m_hid_touch_active_until_us)
      return;
    if (v->m_touch_max_fingers >= 3 && !v->m_touch_multi_dispatched &&
        v->m_wmptr_swipe_rejected) {
      v->m_wmptr_swipe_rejected = false;
      v->m_wmptr_swipe_axis.reset ();
    }
    const double now_ms = static_cast<double> (now_t_us) / 1000.0;
    double cx = 0.0, cy = 0.0;
    const int act_cnt = compute_active_centroid (&cx, &cy);
    if (v->m_wmptr_swipe_active) {
      if (act_cnt >= 2 && v->m_wmptr_swipe_has_last &&
          act_cnt == v->m_wmptr_swipe_last_cnt) {
        const double step_x = cx - v->m_wmptr_swipe_last_x;
        const double step_y = cy - v->m_wmptr_swipe_last_y;
        if (v->m_wmptr_swipe_is_peek)
          v->update_peek_swipe (step_y, now_ms);
        else if (v->m_wmptr_swipe_ori == SwipeOrientation::Horizontal)
          v->update_horizontal_swipe (-step_x, now_ms);
        else
          v->update_vertical_swipe (-step_y, now_ms);
      }
      if (act_cnt >= 1) {
        v->m_wmptr_swipe_last_x = cx;
        v->m_wmptr_swipe_last_y = cy;
        v->m_wmptr_swipe_last_cnt = act_cnt;
        v->m_wmptr_swipe_has_last = true;
      }
      return;
    }
    if (!v->m_wmptr_swipe_rejected && act_cnt >= 2) {
      if (v->m_wmptr_swipe_has_last && act_cnt == v->m_wmptr_swipe_last_cnt) {
        const double step_x = cx - v->m_wmptr_swipe_last_x;
        const double step_y = cy - v->m_wmptr_swipe_last_y;
        const SwipeOrientation locked = v->m_wmptr_swipe_axis.feed (
            step_x, step_y, swipe_const::kDragThresholdTouchPx);
        if (locked == SwipeOrientation::Horizontal &&
            (v->m_touch_max_fingers >= 3 ||
             std::fabs (v->m_wmptr_swipe_axis.cumulative_x ()) >=
                 std::fabs (v->m_wmptr_swipe_axis.cumulative_y ()) * 1.25)) {
          const bool for_grid =
              ((v->m_touch_max_fingers == 2 || v->m_touch_max_fingers == 3) &&
               v->m_app_grid_mode);
          const int win_scale =
              v->m_window != nullptr
                  ? std::max (gtk_widget_get_scale_factor (v->m_window), 1)
                  : 1;
          const double dist_w =
              for_grid
                  ? std::max (static_cast<double> (v->m_grid_w * win_scale) * 0.65, 220.0)
                  : std::max (static_cast<double> (v->m_ws_box.right - v->m_ws_box.left) * 0.65, 220.0);
          if (v->begin_horizontal_swipe (
                  false, dist_w, -v->m_wmptr_swipe_axis.cumulative_x (),
                  now_ms, for_grid)) {
            v->m_wmptr_swipe_active = true;
            v->m_wmptr_swipe_is_peek = false;
            v->m_wmptr_swipe_ori = SwipeOrientation::Horizontal;
            v->m_touch_multi_dispatched = true;
          }
        } else if (locked == SwipeOrientation::Vertical) {
          if (v->m_touch_max_fingers >= 3) {
            const double dist_h =
                std::max (static_cast<double> (v->m_monitor_h) * 0.34, 220.0);
            if (v->begin_vertical_swipe (
                    false, dist_h, -v->m_wmptr_swipe_axis.cumulative_y (),
                    now_ms, false)) {
              v->m_wmptr_swipe_active = true;
              v->m_wmptr_swipe_is_peek = false;
              v->m_wmptr_swipe_ori = SwipeOrientation::Vertical;
              v->m_touch_multi_dispatched = true;
            }
          } else {
            v->m_wmptr_swipe_rejected = true;
          }
        }
      }
      v->m_wmptr_swipe_last_x = cx;
      v->m_wmptr_swipe_last_y = cy;
      v->m_wmptr_swipe_last_cnt = act_cnt;
      v->m_wmptr_swipe_has_last = true;
    }
  };
  auto compute_centroid = [&] (double *out_dx, double *out_dy) -> int {
    double sdx = 0.0, sdy = 0.0;
    int cnt = 0;
    for (const auto &c : v->m_touch_contacts) {
      if (c.seen_in_gesture) {
        sdx += static_cast<double> (c.cur_pt.x - c.start_pt.x);
        sdy += static_cast<double> (c.cur_pt.y - c.start_pt.y);
        ++cnt;
      }
    }
    if (cnt > 0) {
      *out_dx = sdx / static_cast<double> (cnt);
      *out_dy = sdy / static_cast<double> (cnt);
    }
    return cnt;
  };

  const int scale =
      v->m_window != nullptr
          ? std::max (gtk_widget_get_scale_factor (v->m_window), 1)
          : 1;
  const gint64 now_us = g_get_monotonic_time ();
  auto prune_stale_contacts = [&] () {
    for (auto &c : v->m_touch_contacts) {
      if (c.active && c.last_us > 0 && (now_us - c.last_us) > 3000000)
        c = {};
    }
  };
  auto alloc_contact = [&] () -> OverviewView::TouchContact * {
    for (auto &c : v->m_touch_contacts) {
      if (!c.active && !c.seen_in_gesture)
        return &c;
    }
    for (auto &c : v->m_touch_contacts) {
      if (!c.active)
        return &c;
    }
    return nullptr;
  };

  // Ingest all simultaneous PT_TOUCH contacts from GetPointerFrameInfo whenever
  // available on WM_POINTERDOWN / WM_POINTERUPDATE.
  if ((msg == kWmPointerDown || msg == kWmPointerUpdate) &&
      s_get_frame != nullptr) {
    UINT32 frame_cnt = 0;
    if (s_get_frame (pid, &frame_cnt, nullptr) && frame_cnt >= 2 &&
        frame_cnt <= 16) {
      WinPointerInfoMinimal frame_buf[16]{};
      if (s_get_frame (pid, &frame_cnt, frame_buf)) {
        int touch_in_contact = 0;
        for (UINT32 i = 0; i < frame_cnt; ++i) {
          if (frame_buf[i].pointerType == kPtTouch &&
              (frame_buf[i].pointerFlags & kPointerFlagInContact) != 0) {
            ++touch_in_contact;
          }
        }
        if (touch_in_contact >= 2) {
          prune_stale_contacts ();
          if (v->m_touch_start_us == 0)
            v->m_touch_start_us = now_us;
          for (UINT32 i = 0; i < frame_cnt; ++i) {
            const auto &fi = frame_buf[i];
            if (fi.pointerType != kPtTouch)
              continue;
            const bool contact_on =
                (fi.pointerFlags & kPointerFlagInContact) != 0;
            OverviewView::TouchContact *slot = find_contact (fi.pointerId);
            if (slot == nullptr && contact_on) {
              slot = alloc_contact ();
              if (slot != nullptr) {
                slot->id = fi.pointerId;
                slot->start_pt = fi.ptPixelLocation;
                slot->seen_in_gesture = true;
              }
            }
            if (slot != nullptr) {
              slot->cur_pt = fi.ptPixelLocation;
              slot->last_us = now_us;
              slot->active = contact_on;
              slot->seen_in_gesture = true;
            }
          }
          if (touch_in_contact > v->m_touch_max_fingers)
            v->m_touch_max_fingers = touch_in_contact;
          v->enter_multi_touch_lock (now_us);
          if (now_us >= v->m_hid_touch_active_until_us && !v->m_swipe_from_hid) {
            if (v->m_touch_max_fingers == 2 && !v->m_app_grid_mode &&
                !v->m_touch_multi_dispatched && !v->m_wmptr_swipe_active) {
              double avg_dx = 0.0, avg_dy = 0.0;
              double cx = 0.0, cy = 0.0;
              const int act_cnt = compute_active_centroid (&cx, &cy);
              if (compute_centroid (&avg_dx, &avg_dy) >= 2 && act_cnt >= 2) {
                const double thresh_v = 18.0 * static_cast<double> (scale);
                if (std::fabs (avg_dy) >= thresh_v &&
                    std::fabs (avg_dy) > std::fabs (avg_dx) * 1.20) {
                  const int step = (avg_dy < 0.0) ? 1 : -1;
                  const double now_ms = static_cast<double> (now_us) / 1000.0;
                  if (v->begin_peek_swipe (step, std::fabs (avg_dy), now_ms)) {
                    v->m_wmptr_swipe_active = true;
                    v->m_wmptr_swipe_is_peek = true;
                    v->m_wmptr_swipe_ori = SwipeOrientation::Vertical;
                    v->m_wmptr_swipe_last_x = cx;
                    v->m_wmptr_swipe_last_y = cy;
                    v->m_wmptr_swipe_last_cnt = act_cnt;
                    v->m_wmptr_swipe_has_last = true;
                    v->m_touch_multi_dispatched = true;
                  }
                }
              }
            }
            if (!v->m_touch_multi_dispatched || v->m_wmptr_swipe_active)
              feed_wmptr_continuous_swipe (now_us);
          }
          if (s_skip_frame != nullptr)
            s_skip_frame (pid);
          return true;
        }
      }
    }
  }

  // Swallow all WM_POINTER* frames while synthetic mouse drag (driven from Raw
  // HID) is active so DefWindowProcW never emits WM_CAPTURECHANGED /
  // GDK_GRAB_BROKEN and WinPointer never overwrites the synthetic drag cursor!
  if (v->m_wmptr_synth_drag) {
    if (!v->m_wmptr_synth_from_hid) {
      if (msg == kWmPointerUpdate)
        v->update_touch_long_press_at (scr_pt, pid, false);
      else if (msg == kWmPointerUp || msg == kWmPointerCaptureChanged)
        v->end_touch_long_press (now_us, pid);
    }
    if (s_skip_frame != nullptr)
      s_skip_frame (pid);
    return true;
  }

  // Swallow all Win32 WM_POINTER* packets at the HWND level while an active
  // Raw HID 1-finger or multi-finger follow-finger swipe is running so GTK4's
  // Dash / hover / GtkGestureDrag controllers never wake up and queue 120Hz
  // full-screen CPU Cairo repaints during bottom-edge or multi-finger swipes.
  // Keep non-HID GTK 1-finger swipes (touch_capture_cb) untouched.
  if (v->m_swipe_from_hid || now_us < v->m_hid_touch_active_until_us) {
    if (s_skip_frame != nullptr)
      s_skip_frame (pid);
    return true;
  }

  // Win32 WM_POINTER* handles ONLY multi-finger (>= 2) gestures so 1-finger
  // window drags (GtkGestureDrag) and 1-finger workspace/App Grid swipes
  // (touch_capture_cb) never lose WM_POINTERUP/GDK_TOUCH_END or fight thresholds.
  // For a stationary 1-finger hold, we ALSO arm the shared kLongPressMenuDelayMs
  // timer (coordinated with Raw HID) so the context menu ALWAYS opens while the
  // finger is still held down.
  if (msg == kWmPointerDown) {
    prune_stale_contacts ();
    const int prev_active = count_active ();
    if (prev_active == 0 &&
        (v->m_touch_start_us == 0 || (now_us - v->m_touch_start_us) > 350000)) {
      clear_contacts ();
    }
    OverviewView::TouchContact *slot = find_contact (pid);
    if (slot == nullptr)
      slot = alloc_contact ();
    if (slot != nullptr) {
      slot->id = pid;
      slot->start_pt = scr_pt;
      slot->cur_pt = scr_pt;
      slot->last_us = now_us;
      slot->active = true;
      slot->seen_in_gesture = true;
    }
    const int cur_active = count_active ();
    if (cur_active > v->m_touch_max_fingers)
      v->m_touch_max_fingers = cur_active;

    if (prev_active == 0 && v->m_touch_start_us == 0) {
      v->m_touch_start_us = now_us;
      v->m_touch_swallowed = false;
      v->m_touch_multi_dispatched = false;
      v->m_touch_started_on_interactive = false;
    }
    if (v->m_touch_max_fingers >= 2) {
      v->cancel_touch_long_press ();
      v->enter_multi_touch_lock (now_us);
      return true;
    }
    if (prev_active == 0 && cur_active == 1 && !v->m_search_mode &&
        !v->m_folder_dialog_open) {
      v->start_touch_long_press_at (scr_pt, pid);
    } else if (prev_active == 0) {
      v->m_wmptr_lp_up_us = 0;
      v->m_wmptr_lp_menu_opened = false;
    }
    return false;
  }

  if (msg == kWmPointerUpdate) {
    v->update_touch_long_press_at (scr_pt, pid, false);
    OverviewView::TouchContact *slot = find_contact (pid);
    if (slot == nullptr && in_contact) {
      prune_stale_contacts ();
      const int prev_active = count_active ();
      if (prev_active == 0)
        clear_contacts ();
      slot = alloc_contact ();
      if (slot != nullptr) {
        slot->id = pid;
        slot->start_pt = scr_pt;
        slot->cur_pt = scr_pt;
        slot->last_us = now_us;
        slot->active = true;
        slot->seen_in_gesture = true;
        if (prev_active == 0)
          v->m_touch_start_us = now_us;
        const int cur_active = count_active ();
        if (cur_active > v->m_touch_max_fingers)
          v->m_touch_max_fingers = cur_active;
        if (v->m_touch_max_fingers >= 2)
          v->enter_multi_touch_lock (now_us);
      }
    }
    if (slot == nullptr)
      return v->m_touch_swallowed;
    slot->cur_pt = scr_pt;
    slot->last_us = now_us;
    if (v->m_touch_swallowed || v->m_touch_max_fingers >= 2) {
      v->m_touch_multi_lock_until_us = now_us + 750000;
      if (now_us >= v->m_hid_touch_active_until_us && !v->m_swipe_from_hid) {
        if (v->m_touch_max_fingers == 2 && !v->m_app_grid_mode &&
            !v->m_touch_multi_dispatched && !v->m_wmptr_swipe_active) {
          double avg_dx = 0.0, avg_dy = 0.0;
          double cx = 0.0, cy = 0.0;
          const int act_cnt = compute_active_centroid (&cx, &cy);
          if (compute_centroid (&avg_dx, &avg_dy) >= 2 && act_cnt >= 2) {
            const double thresh_v = 18.0 * static_cast<double> (scale);
            if (std::fabs (avg_dy) >= thresh_v &&
                std::fabs (avg_dy) > std::fabs (avg_dx) * 1.20) {
              const int step = (avg_dy < 0.0) ? 1 : -1;
              const double now_ms = static_cast<double> (now_us) / 1000.0;
              if (v->begin_peek_swipe (step, std::fabs (avg_dy), now_ms)) {
                v->m_wmptr_swipe_active = true;
                v->m_wmptr_swipe_is_peek = true;
                v->m_wmptr_swipe_ori = SwipeOrientation::Vertical;
                v->m_wmptr_swipe_last_x = cx;
                v->m_wmptr_swipe_last_y = cy;
                v->m_wmptr_swipe_last_cnt = act_cnt;
                v->m_wmptr_swipe_has_last = true;
                v->m_touch_multi_dispatched = true;
              }
            }
          }
        }
        if (!v->m_touch_multi_dispatched || v->m_wmptr_swipe_active)
          feed_wmptr_continuous_swipe (now_us);
      }
      return true;
    }
    return false;
  }

  if (msg == kWmPointerUp || msg == kWmPointerCaptureChanged) {
    // Only end long-press on actual finger lift (WM_POINTERUP), never on
    // WM_POINTERCAPTURECHANGED which Windows can emit while the finger is
    // still held down if system touch capture shifts.
    if (msg == kWmPointerUp)
      v->end_touch_long_press (now_us, pid);
    OverviewView::TouchContact *slot = find_contact (pid);
    if (slot != nullptr && msg == kWmPointerUp) {
      slot->cur_pt = scr_pt;
      slot->last_us = now_us;
    }

    double avg_dx = 0.0, avg_dy = 0.0;
    const int samples = compute_centroid (&avg_dx, &avg_dy);
    const bool was_swallowed = v->m_touch_swallowed;
    const bool already_dispatched = v->m_touch_multi_dispatched;
    const bool was_wmptr_swipe = v->m_wmptr_swipe_active;
    const bool was_wmptr_peek = v->m_wmptr_swipe_is_peek;
    const SwipeOrientation wmptr_ori = v->m_wmptr_swipe_ori;
    const int max_fingers = v->m_touch_max_fingers;
    const gint64 start_us = v->m_touch_start_us;

    if (slot != nullptr)
      slot->active = false;

    const int remaining = count_active ();
    if (remaining > 0) {
      if (max_fingers >= 2)
        v->m_touch_multi_lock_until_us = now_us + 750000;
      if (was_wmptr_swipe && remaining < 2) {
        const double now_ms = static_cast<double> (now_us) / 1000.0;
        v->m_wmptr_swipe_active = false;
        v->m_wmptr_swipe_is_peek = false;
        if (was_wmptr_peek)
          v->end_peek_swipe (now_ms, false);
        else if (wmptr_ori == SwipeOrientation::Horizontal)
          v->end_horizontal_swipe (now_ms, false);
        else
          v->end_vertical_swipe (now_ms, false);
        v->m_last_touch_swipe_us = now_us;
      }
      return was_swallowed;
    }

    // On WM_POINTERCAPTURECHANGED for a 1-finger contact, do NOT immediately
    // wipe seen_in_gesture if DefWindowProcW just promoted Finger 1 before
    // Finger 2 arrived; keep the brief window until a real lift or timeout.
    if (msg == kWmPointerCaptureChanged && max_fingers < 2)
      return false;

    clear_contacts ();

    if (was_wmptr_swipe) {
      const double now_ms = static_cast<double> (now_us) / 1000.0;
      v->m_touch_multi_lock_until_us = now_us + 160000;
      if (was_wmptr_peek)
        v->end_peek_swipe (now_ms, false);
      else if (wmptr_ori == SwipeOrientation::Horizontal)
        v->end_horizontal_swipe (now_ms, false);
      else
        v->end_vertical_swipe (now_ms, false);
      v->m_last_touch_swipe_us = now_us;
      return true;
    }

    if (max_fingers >= 2) {
      v->m_touch_multi_lock_until_us = now_us + 160000;
      if (!already_dispatched && samples > 0 && start_us > 0 &&
          (now_us - start_us) <= 1800000) {
        const auto action = resolve_overview_two_finger_swipe (
            avg_dx, avg_dy, scale, v->m_app_grid_mode);
        if (action != OverviewTouchSwipeAction::None) {
          const bool handled =
              v->dispatch_overview_touch_action (action, now_us);
          g_print ("[ov-touch] ptr 2-finger end act=%d handled=%d dx=%.0f dy=%.0f\n",
                   static_cast<int> (action), handled ? 1 : 0, avg_dx, avg_dy);
        }
      }
      return true;
    }
    return false;
  }
  return false;
}


// --- Win32 Raw Input HID Digitizer (WM_INPUT, UsagePage 0x0D / Usage 0x04) --
// Direct hardware multi-touch path (GestureSign / Windows Precision Touch
// pattern): reads raw HID multi-touch frames directly from the touchscreen
// digitizer via dynamically loaded hid.dll (zero static DLL import), completely
// immune to DefWindowProcW / GTK4 winpointer mouse promotion or capture theft.
namespace {

struct HidDynamicApi {
  using GetCapsFn = NTSTATUS (NTAPI *) (PHIDP_PREPARSED_DATA, PHIDP_CAPS);
  using GetValueCapsFn = NTSTATUS (NTAPI *) (HIDP_REPORT_TYPE,
                                             PHIDP_VALUE_CAPS, PUSHORT,
                                             PHIDP_PREPARSED_DATA);
  using GetButtonCapsFn = NTSTATUS (NTAPI *) (HIDP_REPORT_TYPE,
                                              PHIDP_BUTTON_CAPS, PUSHORT,
                                              PHIDP_PREPARSED_DATA);
  using GetUsageValueFn = NTSTATUS (NTAPI *) (HIDP_REPORT_TYPE, USAGE, USHORT,
                                              USAGE, PULONG,
                                              PHIDP_PREPARSED_DATA, PCHAR,
                                              ULONG);
  using GetUsagesFn = NTSTATUS (NTAPI *) (HIDP_REPORT_TYPE, USAGE, USHORT,
                                          PUSAGE, PULONG, PHIDP_PREPARSED_DATA,
                                          PCHAR, ULONG);
  bool initialized = false;
  bool available = false;
  HMODULE mod = nullptr;
  GetCapsFn get_caps = nullptr;
  GetValueCapsFn get_val_caps = nullptr;
  GetButtonCapsFn get_btn_caps = nullptr;
  GetUsageValueFn get_usage_val = nullptr;
  GetUsagesFn get_usages = nullptr;

  bool ensure ()
  {
    if (initialized)
      return available;
    initialized = true;
    mod = LoadLibraryW (L"hid.dll");
    if (mod == nullptr)
      return false;
    get_caps = reinterpret_cast<GetCapsFn> (
        reinterpret_cast<void *> (GetProcAddress (mod, "HidP_GetCaps")));
    get_val_caps = reinterpret_cast<GetValueCapsFn> (
        reinterpret_cast<void *> (GetProcAddress (mod, "HidP_GetValueCaps")));
    get_btn_caps = reinterpret_cast<GetButtonCapsFn> (
        reinterpret_cast<void *> (GetProcAddress (mod, "HidP_GetButtonCaps")));
    get_usage_val = reinterpret_cast<GetUsageValueFn> (
        reinterpret_cast<void *> (GetProcAddress (mod, "HidP_GetUsageValue")));
    get_usages = reinterpret_cast<GetUsagesFn> (
        reinterpret_cast<void *> (GetProcAddress (mod, "HidP_GetUsages")));
    available = (get_caps != nullptr && get_val_caps != nullptr &&
                 get_btn_caps != nullptr && get_usage_val != nullptr &&
                 get_usages != nullptr);
    return available;
  }
};

struct RawHidFingerSlotDesc {
  USHORT link = 0;
  bool has_tip = false;
  bool has_contact_id = false;
  bool has_x = false;
  bool has_y = false;
  LONG x_min = 0;
  LONG x_max = 32767;
  LONG y_min = 0;
  LONG y_max = 32767;
};

struct RawHidTouchDevice {
  HANDLE dev_handle = nullptr;
  bool valid = false;
  std::vector<BYTE> preparsed;
  bool has_contact_count = false;
  USHORT contact_count_link = 0;
  std::vector<RawHidFingerSlotDesc> slots;
  HMONITOR monitor = nullptr;
  RECT mon_rect{0, 0, 1920, 1080};
  DWORD display_orientation = DMDO_DEFAULT;
  gint64 last_orient_check_us = 0;
  // Hybrid multi-report accumulation state:
  int expected_in_frame = 0;
  int seen_in_frame = 0;
  std::vector<RawTouchSample> pending_frame;
  RawTouchFrameTracker tracker;
  // 1:1 continuous SwipeTracker session state (#59):
  SwipeAxisLock swipe_axis;
  bool swipe_active = false;
  bool swipe_rejected = false;
  SwipeOrientation swipe_ori = SwipeOrientation::None;
  bool swipe_for_app_grid = false;
  bool swipe_is_peek = false;
  bool swipe_invert_y = false;
  bool swipe_has_last = false;
  double swipe_last_dx = 0.0;
  double swipe_last_dy = 0.0;
  int swipe_last_cnt = 0;
  int swipe_min_fingers = 1;
  // Brief touch-dropout grace state (prevents 8-35ms capacitive packet drops
  // from prematurely snapping back active workspace/peek/overview swipes).
  gint64 swipe_dropout_since_us = 0;
  double swipe_dropout_end_ms = 0.0;
  guint swipe_dropout_timer = 0;

  void cancel_dropout_timer ()
  {
    if (swipe_dropout_timer != 0) {
      g_source_remove (swipe_dropout_timer);
      swipe_dropout_timer = 0;
    }
    swipe_dropout_since_us = 0;
    swipe_dropout_end_ms = 0.0;
  }

  void reset_swipe ()
  {
    cancel_dropout_timer ();
    swipe_axis.reset ();
    swipe_active = false;
    swipe_rejected = false;
    swipe_ori = SwipeOrientation::None;
    swipe_for_app_grid = false;
    swipe_is_peek = false;
    swipe_invert_y = false;
    swipe_has_last = false;
    swipe_last_dx = 0.0;
    swipe_last_dy = 0.0;
    swipe_last_cnt = 0;
    swipe_min_fingers = 1;
  }
};

HidDynamicApi g_hid_api;
HWND g_raw_touch_hwnd = nullptr;
HWND g_global_touch_ctrl_hwnd = nullptr;
bool g_global_touch_enabled = true;
gint64 g_last_desktop_touch_gesture_us = 0;
std::unordered_map<HANDLE, RawHidTouchDevice> g_raw_hid_devs;

DWORD
query_monitor_display_orientation (HMONITOR mon, RECT *out_rect)
{
  if (mon == nullptr)
    return DMDO_DEFAULT;
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof (mi);
  if (!GetMonitorInfoW (mon, &mi))
    return DMDO_DEFAULT;
  if (out_rect != nullptr)
    *out_rect = mi.rcMonitor;
  DEVMODEW dm{};
  dm.dmSize = sizeof (dm);
  if (EnumDisplaySettingsW (mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
    return dm.dmDisplayOrientation;
  return DMDO_DEFAULT;
}

HMONITOR
resolve_touch_device_monitor (HANDLE h_dev, RECT *out_rect)
{
  struct WinPointerDeviceInfoMinimal {
    DWORD displayOrientation;
    HANDLE device;
    INT32 pointerDeviceType;
    HMONITOR monitor;
    ULONG startingCursorId;
    USHORT maxActiveContacts;
    WCHAR productString[520];
  };
  using GetPointerDevicesFn =
      BOOL (WINAPI *) (UINT32 *, WinPointerDeviceInfoMinimal *);
  static GetPointerDevicesFn s_get_pdevs =
      reinterpret_cast<GetPointerDevicesFn> (reinterpret_cast<void *> (
          GetProcAddress (GetModuleHandleW (L"user32.dll"),
                          "GetPointerDevices")));
  HMONITOR best_mon = nullptr;
  if (s_get_pdevs != nullptr) {
    UINT32 cnt = 0;
    if (s_get_pdevs (&cnt, nullptr) && cnt > 0 && cnt <= 32) {
      std::vector<WinPointerDeviceInfoMinimal> devs (cnt);
      if (s_get_pdevs (&cnt, devs.data ())) {
        for (UINT32 i = 0; i < cnt; ++i) {
          if (devs[i].pointerDeviceType != 3 /* POINTER_DEVICE_TYPE_TOUCH */)
            continue;
          if (devs[i].device == h_dev && devs[i].monitor != nullptr) {
            best_mon = devs[i].monitor;
            break;
          }
          if (best_mon == nullptr && devs[i].monitor != nullptr)
            best_mon = devs[i].monitor;
        }
      }
    }
  }
  if (best_mon == nullptr) {
    POINT pt{};
    if (GetCursorPos (&pt))
      best_mon = MonitorFromPoint (pt, MONITOR_DEFAULTTOPRIMARY);
  }
  if (best_mon == nullptr)
    best_mon = MonitorFromPoint (POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  if (best_mon != nullptr && out_rect != nullptr) {
    MONITORINFO mi{};
    mi.cbSize = sizeof (mi);
    if (GetMonitorInfoW (best_mon, &mi))
      *out_rect = mi.rcMonitor;
  }
  return best_mon;
}

RawHidTouchDevice *
get_or_init_raw_hid_touch_device (HANDLE h_dev)
{
  auto it = g_raw_hid_devs.find (h_dev);
  if (it != g_raw_hid_devs.end ())
    return it->second.valid ? &it->second : nullptr;

  RawHidTouchDevice &dev = g_raw_hid_devs[h_dev];
  dev.dev_handle = h_dev;
  dev.valid = false;
  if (!g_hid_api.ensure ())
    return nullptr;

  RID_DEVICE_INFO info{};
  info.cbSize = sizeof (info);
  UINT info_sz = sizeof (info);
  if (GetRawInputDeviceInfoW (h_dev, RIDI_DEVICEINFO, &info, &info_sz) ==
          static_cast<UINT> (-1) ||
      info.dwType != RIM_TYPEHID || info.hid.usUsagePage != 0x000Du ||
      info.hid.usUsage != 0x0004u) {
    return nullptr;
  }

  UINT pp_sz = 0;
  if (GetRawInputDeviceInfoW (h_dev, RIDI_PREPARSEDDATA, nullptr, &pp_sz) != 0 ||
      pp_sz == 0 || pp_sz > 262144) {
    return nullptr;
  }
  dev.preparsed.resize (pp_sz);
  if (GetRawInputDeviceInfoW (h_dev, RIDI_PREPARSEDDATA, dev.preparsed.data (),
                              &pp_sz) == static_cast<UINT> (-1)) {
    return nullptr;
  }

  auto *pp = reinterpret_cast<PHIDP_PREPARSED_DATA> (dev.preparsed.data ());
  HIDP_CAPS caps{};
  if (g_hid_api.get_caps (pp, &caps) != HIDP_STATUS_SUCCESS)
    return nullptr;

  std::unordered_map<USHORT, RawHidFingerSlotDesc> slot_map;

  if (caps.NumberInputValueCaps > 0) {
    USHORT vlen = caps.NumberInputValueCaps;
    std::vector<HIDP_VALUE_CAPS> vcaps (vlen);
    if (g_hid_api.get_val_caps (HidP_Input, vcaps.data (), &vlen, pp) ==
        HIDP_STATUS_SUCCESS) {
      for (USHORT i = 0; i < vlen; ++i) {
        const auto &vc = vcaps[i];
        if (vc.IsRange)
          continue;
        const USAGE u = vc.NotRange.Usage;
        if (vc.UsagePage == 0x000Du && u == 0x0054u /* Contact Count */) {
          dev.has_contact_count = true;
          dev.contact_count_link = vc.LinkCollection;
          continue;
        }
        if (vc.LinkCollection == 0)
          continue;
        auto &sl = slot_map[vc.LinkCollection];
        sl.link = vc.LinkCollection;
        LONG lmin = vc.LogicalMin;
        LONG lmax = vc.LogicalMax;
        if (lmax <= lmin) {
          lmin = 0;
          lmax = (vc.BitSize > 0 && vc.BitSize < 31)
                     ? ((1L << vc.BitSize) - 1L)
                     : 32767L;
        }
        if (vc.UsagePage == 0x0001u && u == 0x0030u /* X */) {
          sl.has_x = true;
          sl.x_min = lmin;
          sl.x_max = lmax;
        } else if (vc.UsagePage == 0x0001u && u == 0x0031u /* Y */) {
          sl.has_y = true;
          sl.y_min = lmin;
          sl.y_max = lmax;
        } else if (vc.UsagePage == 0x000Du && u == 0x0051u /* Contact ID */) {
          sl.has_contact_id = true;
        }
      }
    }
  }

  if (caps.NumberInputButtonCaps > 0) {
    USHORT blen = caps.NumberInputButtonCaps;
    std::vector<HIDP_BUTTON_CAPS> bcaps (blen);
    if (g_hid_api.get_btn_caps (HidP_Input, bcaps.data (), &blen, pp) ==
        HIDP_STATUS_SUCCESS) {
      for (USHORT i = 0; i < blen; ++i) {
        const auto &bc = bcaps[i];
        if (bc.UsagePage != 0x000Du || bc.LinkCollection == 0)
          continue;
        const bool is_tip =
            bc.IsRange ? (bc.Range.UsageMin <= 0x0042u &&
                          bc.Range.UsageMax >= 0x0042u)
                       : (bc.NotRange.Usage == 0x0042u);
        if (is_tip) {
          auto &sl = slot_map[bc.LinkCollection];
          sl.link = bc.LinkCollection;
          sl.has_tip = true;
        }
      }
    }
  }

  for (const auto &kv : slot_map) {
    if (kv.second.has_x && kv.second.has_y)
      dev.slots.push_back (kv.second);
  }
  std::sort (dev.slots.begin (), dev.slots.end (),
             [] (const RawHidFingerSlotDesc &a, const RawHidFingerSlotDesc &b) {
               return a.link < b.link;
             });

  if (dev.slots.empty ())
    return nullptr;

  dev.monitor = resolve_touch_device_monitor (h_dev, &dev.mon_rect);
  dev.display_orientation =
      query_monitor_display_orientation (dev.monitor, &dev.mon_rect);
  dev.last_orient_check_us = g_get_monotonic_time ();
  dev.valid = true;
  g_print ("[ov-touch] raw-hid device ready slots=%zu contact_cnt=%d "
           "mon=%p rect=(%ld,%ld,%ld,%ld) orient=%lu\n",
           dev.slots.size (), dev.has_contact_count ? 1 : 0,
           static_cast<void *> (dev.monitor), dev.mon_rect.left,
           dev.mon_rect.top, dev.mon_rect.right, dev.mon_rect.bottom,
           static_cast<unsigned long> (dev.display_orientation));
  return &dev;
}

void
dispatch_desktop_touch_gesture_on_main (DesktopTouchGestureAction action,
                                        HMONITOR mon,
                                        bool from_multi_finger = false)
{
  const bool mon_ov_open =
      (mon != nullptr) ? (find_open_view (mon) != nullptr) : overview_active ();
  if (action == DesktopTouchGestureAction::None || mon_ov_open)
    return;
  switch (action) {
    case DesktopTouchGestureAction::OpenOverview: {
      arm_native_edge_popup_suppression (2200);
      if (from_multi_finger) {
        // Suppress Win11's concurrent native 3-finger Task View (#60).
        arm_native_taskview_suppression (2200);
        dismiss_native_task_view_if_visible ();
      }
      dismiss_native_edge_popups_if_visible ();
      open_overview_for_monitor ("touch-desk", mon);
      // Lock touch input on the newly opened Overview so a live-triggered
      // top-left corner inward swipe never clicks a window on finger-up.
      if (OverviewView *ov = find_view (mon)) {
        const gint64 now_us = g_get_monotonic_time ();
        ov->m_hid_touch_active_until_us = now_us + 500000;
        ov->enter_multi_touch_lock (now_us);
      }
      break;
    }
    case DesktopTouchGestureAction::ShowDesktop: {
      arm_native_edge_popup_suppression (1200);
      INPUT in[4] = {};
      in[0].type = INPUT_KEYBOARD;
      in[0].ki.wVk = VK_LWIN;
      in[1].type = INPUT_KEYBOARD;
      in[1].ki.wVk = 'D';
      in[2].type = INPUT_KEYBOARD;
      in[2].ki.wVk = 'D';
      in[2].ki.dwFlags = KEYEVENTF_KEYUP;
      in[3].type = INPUT_KEYBOARD;
      in[3].ki.wVk = VK_LWIN;
      in[3].ki.dwFlags = KEYEVENTF_KEYUP;
      SendInput (4, in, sizeof (INPUT));
      break;
    }
    case DesktopTouchGestureAction::WorkspaceNext:
    case DesktopTouchGestureAction::WorkspacePrev: {
      arm_native_edge_popup_suppression (1400);
      dismiss_native_edge_popups_if_visible ();
      HMONITOR target_mon =
          mon != nullptr
              ? mon
              : MonitorFromPoint (POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
      const int delta =
          (action == DesktopTouchGestureAction::WorkspaceNext) ? +1 : -1;
      const int cur = ws::active_for_monitor (target_mon);
      const int cnt = ws::count_for_monitor (target_mon);
      const int target = cur + delta;
      if (target >= 0 && target < cnt)
        ws::switch_to_async (target_mon, target);
      break;
    }
    case DesktopTouchGestureAction::None:
      break;
  }
}

void
commit_hid_swipe_lift (RawHidTouchDevice &dev,
                       double end_ms,
                       gint64 now_us,
                       int act)
{
  const SwipeOrientation ori = dev.swipe_ori;
  const bool was_peek = dev.swipe_is_peek;
  dev.reset_swipe ();
  if (act == 0)
    dev.tracker.reset ();
  else
    dev.tracker.dispatched = true;
  OverviewView *ov =
      (dev.monitor != nullptr ? find_open_view (dev.monitor) : nullptr);
  if (was_peek) {
    if (ov != nullptr)
      ov->end_peek_swipe (end_ms, false);
  } else {
    overview_swipe_end (dev.monitor, ori, end_ms, false);
  }
  if (ov != nullptr) {
    ov->m_touch_multi_lock_until_us = now_us + 160000;
    ov->m_hid_touch_active_until_us = now_us + 90000;
    ov->m_touch_swallowed = false;
    ov->m_touch_multi_dispatched = false;
  }
}

gboolean
hid_swipe_dropout_timeout_cb (gpointer ud)
{
  HANDLE h_dev = reinterpret_cast<HANDLE> (ud);
  auto it = g_raw_hid_devs.find (h_dev);
  if (it == g_raw_hid_devs.end ())
    return G_SOURCE_REMOVE;
  RawHidTouchDevice &dev = it->second;
  dev.swipe_dropout_timer = 0;
  if (!dev.swipe_active || dev.swipe_dropout_since_us <= 0)
    return G_SOURCE_REMOVE;
  const gint64 now_us = g_get_monotonic_time ();
  const double end_ms = (dev.swipe_dropout_end_ms > 0.0)
                            ? dev.swipe_dropout_end_ms
                            : static_cast<double> (now_us) / 1000.0;
  const int act = dev.tracker.active_fingers;
  commit_hid_swipe_lift (dev, end_ms, now_us, act);
  return G_SOURCE_REMOVE;
}

void
process_raw_hid_complete_frame (RawHidTouchDevice &dev,
                                const std::vector<RawTouchSample> &frame_active,
                                gint64 now_us)
{
  if (!frame_active.empty ())
    g_last_touch_input_us = now_us;
  const int prev_max = dev.tracker.max_fingers;
  const bool prev_dispatched = dev.tracker.dispatched;
  const gint64 prev_start_us = dev.tracker.gesture_start_us;
  POINT prev_first_pt{};
  const bool prev_has_first = dev.tracker.first_start_point (&prev_first_pt);
  double prev_dx = 0.0, prev_dy = 0.0;
  const int prev_samples = dev.tracker.compute_centroid (&prev_dx, &prev_dy);

  const int act = dev.tracker.apply_frame (frame_active, now_us);

  const UINT dev_dpi =
      (dev.monitor != nullptr) ? monitor_manager_dpi_for_monitor (dev.monitor)
                               : 96u;
  const int dev_panel_h_px =
      MulDiv (winome_shell_panel_height (), static_cast<int> (dev_dpi), 96);
  const bool dev_edge_blocked =
      fullscreen_watcher_is_game_quiet_active () ||
      panel_hidden_or_hiding_for_monitor (dev.monitor);

  // Immediately pre-arm Windows native bezel/edge popup suppression on the
  // very first touchdown inside active gesture zones (bottom edge, top-left
  // corner, or side edges while Overview is open) so Start Menu, Widgets, and
  // Tablet Taskbar are cloaked on Frame 0 before flashing over WINOME gestures.
  if (act == 1 && prev_max == 0 && !dev_edge_blocked &&
      get_config ().touch_gestures_enabled) {
    POINT edge_pt{};
    if (dev.tracker.first_start_point (&edge_pt)) {
      const ScreenEdgeZone ez =
          classify_screen_edge_zone (edge_pt, dev.mon_rect, dev_panel_h_px);
      const bool ov_open_here =
          (dev.monitor != nullptr && find_open_view (dev.monitor) != nullptr);
      const bool active_zone =
          (ez == ScreenEdgeZone::Bottom) ||
          (!ov_open_here &&
           is_in_top_left_corner_zone (edge_pt, dev.mon_rect, dev_panel_h_px)) ||
          (ov_open_here &&
           (ez == ScreenEdgeZone::Left || ez == ScreenEdgeZone::Right));
      if (active_zone) {
        win_event_hook_suppress_edge_shell_popups (1800);
        g_idle_add (
            +[] (gpointer) -> gboolean {
              arm_native_edge_popup_suppression (1800);
              return G_SOURCE_REMOVE;
            },
            nullptr);
      }
    }
  }

  // When 3+ fingers touch the touchscreen (either on Desktop or inside
  // Overview/AppGrid), pre-arm Win11 Task View suppression immediately so
  // Win11's concurrent 3/4-finger gesture cannot flash Task View even if it
  // commits before or right after finger lift (#60).
  if (dev.tracker.max_fingers >= 3 && prev_max < 3 &&
      get_config ().touch_gestures_enabled) {
    win_event_hook_suppress_native_taskview (2200);
    win_event_hook_suppress_edge_shell_popups (2200);
    g_idle_add (
        +[] (gpointer) -> gboolean {
          arm_native_taskview_suppression (2200);
          arm_native_edge_popup_suppression (2200);
          return G_SOURCE_REMOVE;
        },
        nullptr);
  }

  // When all fingers lift after a 3+ finger gesture or an active edge-popup
  // gesture (including 1:1 bottom-edge swipes where dev.swipe_active is still
  // true until Branch A below finalizes the swipe!), coalesce a single idle
  // cleanup plus a 120ms follow-up so Win11 cannot commit Start, Widgets,
  // Action Center, or Task View right on lift (#60). Critically, NEVER
  // arm/extend Task View suppression or run synchronous EnumWindows() on
  // 1-finger or 2-finger non-edge workspace/peek swipes.
  const bool lift_needs_taskview =
      (prev_max >= 3 && is_native_taskview_suppression_active (now_us));
  const bool lift_needs_edge =
      (is_native_edge_suppression_active (now_us) &&
       (prev_dispatched || dev.swipe_active));
  if (act == 0 && (lift_needs_taskview || lift_needs_edge)) {
    if (lift_needs_taskview)
      g_touch_lift_need_taskview_dismiss = true;
    win_event_hook_suppress_edge_shell_popups (1100);
    if (g_touch_lift_suppress_idle == 0) {
      g_touch_lift_suppress_idle = g_idle_add (
          +[] (gpointer) -> gboolean {
            g_touch_lift_suppress_idle = 0;
            const bool do_tv = g_touch_lift_need_taskview_dismiss;
            g_touch_lift_need_taskview_dismiss = false;
            if (do_tv &&
                is_native_taskview_suppression_active (g_get_monotonic_time ())) {
              arm_native_taskview_suppression (900);
              dismiss_native_task_view_if_visible ();
            }
            arm_native_edge_popup_suppression (1100);
            dismiss_native_edge_popups_if_visible ();
            // Win11 bottom-edge touch gestures can transition SearchHost ->
            // StartMenuExperienceHost up to 250-400ms after finger lift; run
            // O(1) foreground checks at 100/240/420ms (zero EnumWindows) so
            // late-arriving Start Menu popups are dismissed immediately.
            for (guint delay_ms : {100u, 240u, 420u}) {
              g_timeout_add (
                  delay_ms,
                  +[] (gpointer) -> gboolean {
                    if (is_native_edge_suppression_active (g_get_monotonic_time ()))
                      dismiss_native_edge_popups_if_visible ();
                    return G_SOURCE_REMOVE;
                  },
                  nullptr);
            }
            return G_SOURCE_REMOVE;
          },
          nullptr);
    }
  }

  if (!get_config ().touch_gestures_enabled) {
    if (act == 0) {
      if (dev.swipe_active) {
        overview_swipe_end (dev.monitor, dev.swipe_ori,
                            static_cast<double> (now_us) / 1000.0, true);
      }
      dev.reset_swipe ();
      dev.tracker.reset ();
    }
    return;
  }

  const double now_ms = static_cast<double> (now_us) / 1000.0;

  auto compute_frame_active_centroid = [&] (double *out_x, double *out_y) -> int {
    if (frame_active.empty ())
      return 0;
    double sx = 0.0, sy = 0.0;
    for (const auto &s : frame_active) {
      sx += static_cast<double> (s.pt.x);
      sy += static_cast<double> (s.pt.y);
    }
    const double inv = 1.0 / static_cast<double> (frame_active.size ());
    *out_x = sx * inv;
    *out_y = sy * inv;
    return static_cast<int> (frame_active.size ());
  };

  // --- Branch A: Active 1:1 Continuous Touchscreen Swipe (#59) ---------------
  if (dev.swipe_active) {
    const int cur_cnt = static_cast<int> (frame_active.size ());
    const bool lifted =
        (act == 0) || (dev.swipe_min_fingers >= 2 && cur_cnt < 2);
    if (lifted) {
      if (dev.swipe_dropout_since_us <= 0) {
        dev.swipe_dropout_since_us = now_us;
        dev.swipe_dropout_end_ms = now_ms;
      }
      const gint64 elapsed_us = now_us - dev.swipe_dropout_since_us;
      const bool has_remaining = (act > 0);
      if (should_defer_swipe_lift_for_dropout (has_remaining, elapsed_us)) {
        if (dev.swipe_dropout_timer == 0) {
          const gint64 grace_us = has_remaining ? kSwipePartialDropoutGraceUs
                                                : kSwipeFullDropoutGraceUs;
          const guint rem_ms = static_cast<guint> (
              std::max<gint64> (4, (grace_us - elapsed_us + 999) / 1000));
          dev.swipe_dropout_timer = g_timeout_add (
              rem_ms, hid_swipe_dropout_timeout_cb, dev.dev_handle);
        }
        return;
      }
      const double end_ms = (dev.swipe_dropout_end_ms > 0.0)
                                ? dev.swipe_dropout_end_ms
                                : now_ms;
      commit_hid_swipe_lift (dev, end_ms, now_us, act);
      return;
    }

    double cx = 0.0, cy = 0.0;
    const int n_act = compute_frame_active_centroid (&cx, &cy);
    if (dev.swipe_dropout_since_us > 0) {
      // Recovered from a brief capacitive packet dropout: verify spatial
      // coherence before re-anchoring so a genuinely new tap far away within
      // 36ms commits the previous swipe cleanly instead of merging into it.
      if (dev.swipe_has_last && n_act > 0 &&
          !is_swipe_dropout_recovery_coherent (dev.swipe_last_dx,
                                               dev.swipe_last_dy, cx, cy)) {
        const double end_ms = (dev.swipe_dropout_end_ms > 0.0)
                                  ? dev.swipe_dropout_end_ms
                                  : now_ms;
        commit_hid_swipe_lift (dev, end_ms, now_us, 0);
        return;
      }
      dev.cancel_dropout_timer ();
      dev.swipe_has_last = false;  // Jump-free re-anchor on recovery
    }
    if (OverviewView *ov =
            (dev.monitor != nullptr ? find_view (dev.monitor) : nullptr)) {
      // Continuously renew HID touch suppression while scrubbing so 1-finger
      // bottom-edge swipes > 450ms never leak WM_POINTER updates into GTK4/Dash.
      ov->m_hid_touch_active_until_us = now_us + 450000;
      ov->m_touch_swallowed = true;
    }
    if (n_act > 0) {
      if (dev.swipe_has_last && n_act == dev.swipe_last_cnt) {
        const double step_x = cx - dev.swipe_last_dx;
        const double step_y = cy - dev.swipe_last_dy;
        // Reject single-packet hardware contact-ID swap spikes (>220px in <8ms).
        if (std::hypot (step_x, step_y) <= 220.0) {
          if (dev.swipe_is_peek) {
            if (OverviewView *ov =
                    (dev.monitor != nullptr ? find_open_view (dev.monitor)
                                            : nullptr)) {
              if (std::fabs (step_y) > 1e-4)
                ov->update_peek_swipe (step_y, now_ms);
            }
          } else {
            const double step =
                (dev.swipe_ori == SwipeOrientation::Horizontal)
                    ? -step_x
                    : (dev.swipe_invert_y ? step_y : -step_y);
            if (std::fabs (step) > 1e-4)
              overview_swipe_update (dev.monitor, dev.swipe_ori, step, now_ms);
          }
        }
      }
      dev.swipe_last_dx = cx;
      dev.swipe_last_dy = cy;
      dev.swipe_last_cnt = n_act;
      dev.swipe_has_last = true;
    }
    return;
  }

  // Strictly resolve Overview status for THIS touchscreen's own monitor so
  // touching Monitor 2 NEVER hijacks Monitor 1's Overview!
  OverviewView *mon_ov =
      (dev.monitor != nullptr) ? find_open_view (dev.monitor)
                               : find_any_open_view ();

  // --- Branch B: THIS monitor's Overview is CLOSED -> Desktop Gestures -------
  if (mon_ov == nullptr) {
    const bool blocked =
        fullscreen_watcher_is_game_quiet_active () ||
        panel_hidden_or_hiding_for_monitor (dev.monitor);
    const UINT dpi =
        (dev.monitor != nullptr) ? monitor_manager_dpi_for_monitor (dev.monitor)
                                 : 96u;
    const int panel_h_px = MulDiv (winome_shell_panel_height (),
                                   static_cast<int> (dpi), 96);

    auto try_fire_desktop = [&] (int max_f, int cur_act, double dx, double dy,
                                 POINT first_pt, bool has_first,
                                 gint64 start_us, bool is_end) {
      if (blocked || !has_first || start_us <= 0)
        return;
      if (g_last_desktop_touch_gesture_us > 0 &&
          (now_us - g_last_desktop_touch_gesture_us) < 350000) {
        return;
      }
      const auto desk_act = resolve_desktop_touchscreen_gesture (
          max_f, cur_act, dx, dy, first_pt, dev.mon_rect, panel_h_px,
          now_us - start_us, is_end);
      if (desk_act == DesktopTouchGestureAction::None)
        return;
      dev.tracker.dispatched = true;
      g_last_desktop_touch_gesture_us = now_us;
      g_print ("[touch-desk] act=%d fingers=%d(%d) dx=%.0f dy=%.0f "
               "start=(%ld,%ld) end=%d mon=%p\n",
               static_cast<int> (desk_act), max_f, cur_act, dx, dy,
               first_pt.x, first_pt.y, is_end ? 1 : 0,
               static_cast<void *> (dev.monitor));
      struct DeskTouchDispatch {
        DesktopTouchGestureAction action;
        HMONITOR mon;
        bool from_multi_finger;
      };
      auto *d = new DeskTouchDispatch{desk_act, dev.monitor, max_f >= 3};
      g_idle_add (
          +[] (gpointer ud) -> gboolean {
            auto *p = static_cast<DeskTouchDispatch *> (ud);
            if (p != nullptr) {
              dispatch_desktop_touch_gesture_on_main (p->action, p->mon,
                                                      p->from_multi_finger);
              delete p;
            }
            return G_SOURCE_REMOVE;
          },
          d);
    };

    if (act > 0) {
      if (!dev.tracker.dispatched && !blocked) {
        POINT first_pt{};
        const bool has_first = dev.tracker.first_start_point (&first_pt);
        double dx = 0.0, dy = 0.0;
        if (dev.tracker.compute_centroid (&dx, &dy) > 0) {
          const int mon_h =
              std::max<int> (dev.mon_rect.bottom - dev.mon_rect.top, 480);
          const bool from_bottom_edge =
              has_first && dev.tracker.max_fingers == 1 &&
              classify_screen_edge_zone (first_pt, dev.mon_rect, panel_h_px) ==
                  ScreenEdgeZone::Bottom;
          const bool can_cont_open =
              (dev.tracker.max_fingers >= 3 && act >= 3) || from_bottom_edge;
          if (can_cont_open && !dev.swipe_rejected) {
            // Trigger 1:1 opening scrub directly from cumulative centroid
            // motion so staggered 3-finger touchdowns never stall waiting for
            // identical finger-count deltas.
            if (dy <= -18.0 && std::fabs (dy) > std::fabs (dx) * 1.15) {
              double cx = 0.0, cy = 0.0;
              const int n_act = compute_frame_active_centroid (&cx, &cy);
              arm_native_edge_popup_suppression (2200);
              if (!from_bottom_edge) {
                // Only 3+ finger swipes can trigger Win11 native Task View;
                // never run a synchronous EnumWindows() scan on Frame 0 of a
                // 1-finger bottom-edge swipe!
                arm_native_taskview_suppression (2200);
                dismiss_native_task_view_if_visible ();
              }
              const int mon_w =
                  std::max<int> (dev.mon_rect.right - dev.mon_rect.left, 480);
              const double dist_h = std::clamp (
                  static_cast<double> (std::min (mon_w, mon_h)) * 0.32, 260.0,
                  460.0);
              // Pre-lock HID touch suppression BEFORE overview_swipe_begin()
              // maps m_hwnd so initial WM_POINTER traffic never leaks into
              // GTK4 hover/focus during Frame 0 of bottom-edge opening.
              if (OverviewView *pre_ov = find_view (dev.monitor)) {
                pre_ov->m_swipe_from_hid = true;
                pre_ov->m_hid_touch_active_until_us = now_us + 450000;
                pre_ov->enter_multi_touch_lock (now_us);
              }
              if (overview_swipe_begin (dev.monitor,
                                        SwipeOrientation::Vertical, false,
                                        dist_h, -dy, now_ms, false)) {
                dev.swipe_active = true;
                dev.swipe_ori = SwipeOrientation::Vertical;
                dev.swipe_invert_y = false;
                dev.swipe_min_fingers = from_bottom_edge ? 1 : 2;
                dev.swipe_last_dx = cx;
                dev.swipe_last_dy = cy;
                dev.swipe_last_cnt = n_act;
                dev.swipe_has_last = (n_act > 0);
                dev.tracker.dispatched = true;
                g_last_desktop_touch_gesture_us = now_us;
                if (OverviewView *ov = find_view (dev.monitor)) {
                  ov->m_swipe_from_hid = true;
                  ov->m_hid_touch_active_until_us = now_us + 450000;
                  ov->enter_multi_touch_lock (now_us);
                }
                return;
              }
            } else if ((dy >= 24.0 && std::fabs (dy) > std::fabs (dx) * 1.15) ||
                       (std::fabs (dx) >= 24.0 &&
                        std::fabs (dx) > std::fabs (dy) * 1.15)) {
              dev.swipe_rejected = true;
            }
          }
          try_fire_desktop (dev.tracker.max_fingers, act, dx, dy, first_pt,
                            has_first, dev.tracker.gesture_start_us, false);
        }
      }
    } else {
      dev.reset_swipe ();
      dev.tracker.reset ();
      if (!prev_dispatched && prev_samples > 0) {
        try_fire_desktop (prev_max, 0, prev_dx, prev_dy, prev_first_pt,
                          prev_has_first, prev_start_us, true);
      }
    }
    return;
  }

  // --- Branch C: THIS monitor's Overview is OPEN -> Full-screen Edge + Multi-Touch ---
  OverviewView *v = mon_ov;
  if (v == nullptr || !v->m_placed ||
      v->m_target_state == ControlsState::HIDDEN) {
    if (v != nullptr && dev.tracker.dispatched && act > 0)
      v->m_hid_touch_active_until_us = now_us + 350000;
    if (act == 0) {
      dev.reset_swipe ();
      dev.tracker.reset ();
    }
    return;
  }
  if (dev.tracker.dispatched && act > 0) {
    // Keep swallowing trailing pointer updates while the finger that triggered
    // a live desktop gesture (e.g. top-left corner inward swipe) is still down.
    v->m_hid_touch_active_until_us = now_us + 350000;
  }
  // A brand-new touchdown (prev_max == 0) immediately clears any residual
  // post-gesture lock from the previous touch so rapid back-to-back workspace,
  // peek, or App Grid swipes NEVER get silently swallowed.
  if (prev_max == 0 && act >= 1) {
    v->m_touch_multi_dispatched = false;
    v->m_wmptr_lp_up_us = 0;
    if (act == 1 && !v->m_swipe_from_hid) {
      v->m_touch_multi_lock_until_us = 0;
      v->m_hid_touch_active_until_us = 0;
    }
  }

  // Real-time 1-finger stationary long-press driven directly from Raw HID
  // touchscreen contacts (bypasses Windows DefWindowProcW Press-and-Hold
  // buffering so context menus ALWAYS open while the finger is still down,
  // and hands off seamlessly into synthetic drag even after Windows' ~750ms
  // native Press-and-Hold timeout has cancelled WM_LBUTTONDOWN promotion).
  auto point_on_dash_pill = [&] (POINT scr_pt) -> bool {
    if (v->m_dash == nullptr || v->m_root == nullptr || v->m_window == nullptr ||
        v->m_hwnd == nullptr || !IsWindow (v->m_hwnd)) {
      return false;
    }
    POINT cli = scr_pt;
    if (!ScreenToClient (v->m_hwnd, &cli))
      return false;
    const int sc = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
    return overview_dash_contains_root_point (
        v->m_dash, v->m_root, static_cast<double> (cli.x) / sc,
        static_cast<double> (cli.y) / sc);
  };

  if (act == 1 && dev.tracker.max_fingers == 1 && !dev.tracker.dispatched &&
      (!v->m_drag_active || v->m_wmptr_synth_drag) && !v->m_search_mode &&
      !v->m_folder_dialog_open && !frame_active.empty ()) {
    const POINT cur_pt = frame_active[0].pt;
    if (prev_max == 0) {
      const ScreenEdgeZone zone =
          classify_screen_edge_zone (cur_pt, dev.mon_rect, dev_panel_h_px);
      // Treat touches landing on the Dash pill as interactive Dash presses
      // even near the bottom edge so Dash long-press & drag work across the
      // full height of every Dash icon.
      if (zone == ScreenEdgeZone::None ||
          (zone == ScreenEdgeZone::Bottom && point_on_dash_pill (cur_pt))) {
        v->start_touch_long_press_at (cur_pt, 0u);
      }
    } else {
      v->update_touch_long_press_at (cur_pt, 0u, true);
    }
    if (v->m_wmptr_synth_drag) {
      v->m_hid_touch_active_until_us = now_us + 250000;
      return;
    }
  } else if (act >= 2) {
    v->cancel_touch_long_press ();
  } else if (act == 0) {
    const bool was_synth = v->m_wmptr_synth_drag;
    v->end_touch_long_press (now_us, 0u);
    if (was_synth) {
      v->m_hid_touch_active_until_us = now_us + 250000;
      dev.reset_swipe ();
      dev.tracker.reset ();
      return;
    }
  }

  // Full-screen 1-finger bezel/edge gestures while Overview is open:
  //   - Bottom edge swipe up -> 1:1 follow-finger "Go Home" (dismiss Overview)
  //   - Left/Right edge inward swipe (on lift) -> Overview "Back"
  if (act == 1 && dev.tracker.max_fingers == 1 && !dev.tracker.dispatched &&
      !v->m_drag_active && !v->m_wmptr_lp_menu_opened) {
    POINT first_pt{};
    double dx = 0.0, dy = 0.0;
    if (dev.tracker.first_start_point (&first_pt) &&
        dev.tracker.compute_centroid (&dx, &dy) > 0) {
      const ScreenEdgeZone zone =
          classify_screen_edge_zone (first_pt, dev.mon_rect, dev_panel_h_px);
      if (zone == ScreenEdgeZone::Bottom && !dev.swipe_rejected &&
          !point_on_dash_pill (first_pt) &&
          !v->m_search_mode && !v->m_folder_dialog_open) {
        if (dy <= -18.0 && std::fabs (dy) > std::fabs (dx) * 1.25) {
          double cx = 0.0, cy = 0.0;
          const int n_act = compute_frame_active_centroid (&cx, &cy);
          arm_native_edge_popup_suppression (2000);
          // Lock out GTK4/Dash WM_POINTER & hover/tooltip traffic immediately
          // so bottom-edge scrubbing runs pure GPU at full VBlank rate.
          v->enter_multi_touch_lock (now_us);
          v->set_hover (-1, true, false);
          dash_label_hide ();
          const double min_dim = static_cast<double> (
              std::min (std::max (v->m_monitor_w, 640),
                        std::max (v->m_monitor_h, 640)));
          const double dist_h = std::clamp (min_dim * 0.32, 260.0, 460.0);
          if (overview_swipe_begin (dev.monitor, SwipeOrientation::Vertical,
                                    false, dist_h, dy, now_ms, false)) {
            dev.swipe_active = true;
            dev.swipe_ori = SwipeOrientation::Vertical;
            dev.swipe_invert_y = true;
            dev.swipe_min_fingers = 1;
            dev.swipe_last_dx = cx;
            dev.swipe_last_dy = cy;
            dev.swipe_last_cnt = n_act;
            dev.swipe_has_last = (n_act > 0);
            dev.tracker.dispatched = true;
            v->m_swipe_from_hid = true;
            v->m_hid_touch_active_until_us = now_us + 450000;
            return;
          }
        } else if (std::fabs (dx) >= 24.0 &&
                   std::fabs (dx) > std::fabs (dy) * 1.25) {
          dev.swipe_rejected = true;
        }
      }
    }
  }

  // Fire discrete 1-finger edge gestures (Left/Right Back inside Overview) on
  // finger lift so trailing pointer-up cannot click underlying items.
  if (act == 0 && prev_max == 1 && !prev_dispatched && prev_has_first &&
      prev_samples > 0 && prev_start_us > 0 && !v->m_drag_active) {
    const auto edge_act = resolve_overview_edge_swipe (
        prev_first_pt, prev_dx, prev_dy, dev.mon_rect, dev_panel_h_px,
        now_us - prev_start_us);
    if (edge_act != OverviewEdgeSwipeAction::None) {
      dev.reset_swipe ();
      dev.tracker.reset ();
      v->m_hid_touch_active_until_us = now_us + 450000;
      arm_native_edge_popup_suppression (1800);
      dismiss_native_edge_popups_if_visible ();
      if (edge_act == OverviewEdgeSwipeAction::BackOrDismiss) {
        if (v->m_search_mode && v->m_search != nullptr) {
          gtk_editable_set_text (GTK_EDITABLE (v->m_search), "");
          v->focus_overview_window (false);
        } else if (v->m_app_grid_mode) {
          if (v->m_app_grid == nullptr ||
              !app_grid_close_open_folder (v->m_app_grid)) {
            v->toggle_app_grid ();
          }
        } else if (v->is_remote_peek_active ()) {
          v->exit_remote_monitor_peek (true);
        } else {
          v->dismiss ("edge-back");
        }
      }
      return;
    }
  }

  if (v->m_search_mode || v->m_folder_dialog_open) {
    if (act == 0) {
      dev.reset_swipe ();
      dev.tracker.reset ();
    }
    return;
  }

  const int scale =
      v->m_window != nullptr
          ? std::max (gtk_widget_get_scale_factor (v->m_window), 1)
          : 1;

  if (act >= 2 || dev.tracker.max_fingers >= 2) {
    v->m_hid_touch_active_until_us = now_us + 450000;
    v->enter_multi_touch_lock (now_us);
    if (act > 0) {
      if (dev.tracker.max_fingers >= 3 && !dev.tracker.dispatched &&
          !v->m_touch_multi_dispatched && dev.swipe_rejected) {
        dev.swipe_rejected = false;
        dev.swipe_axis.reset ();
      }
      if (!dev.tracker.dispatched && !v->m_touch_multi_dispatched) {
        double avg_dx = 0.0, avg_dy = 0.0;
        const int cnt = dev.tracker.compute_centroid (&avg_dx, &avg_dy);
        double cx = 0.0, cy = 0.0;
        const int n_act = compute_frame_active_centroid (&cx, &cy);
        if (cnt >= 2 && n_act >= 2) {
          // 2-finger vertical remote-monitor preview: 1:1 follow-finger slide
          // between monitors along their spatial axis (clamped at boundaries).
          if (dev.tracker.max_fingers == 2 && !v->m_app_grid_mode) {
            const double thresh_v = 18.0 * static_cast<double> (scale);
            const double adx = std::fabs (avg_dx);
            const double ady = std::fabs (avg_dy);
            if (ady >= thresh_v && ady > adx * 1.20) {
              const int step = (avg_dy < 0.0) ? 1 : -1;
              if (v->begin_peek_swipe (step, ady, now_ms)) {
                dev.swipe_active = true;
                dev.swipe_is_peek = true;
                dev.swipe_ori = SwipeOrientation::Vertical;
                dev.swipe_min_fingers = 2;
                dev.swipe_last_dx = cx;
                dev.swipe_last_dy = cy;
                dev.swipe_last_cnt = n_act;
                dev.swipe_has_last = true;
                dev.tracker.dispatched = true;
                v->m_touch_multi_dispatched = true;
                v->m_swipe_from_hid = true;
                return;
              }
            }
          }

          if (!dev.swipe_rejected) {
            const double thresh_v = 18.0 * static_cast<double> (scale);
            const double thresh_h =
                (dev.tracker.max_fingers == 2 ? 20.0 : 18.0) *
                static_cast<double> (scale);
            const double adx = std::fabs (avg_dx);
            const double ady = std::fabs (avg_dy);

            if (dev.tracker.max_fingers >= 3 && n_act >= 3 &&
                ady >= thresh_v && ady > adx * 1.15) {
              const double min_dim = static_cast<double> (
                  std::min (std::max (v->m_monitor_w, 640),
                            std::max (v->m_monitor_h, 640)));
              const double dist_h = std::clamp (min_dim * 0.32, 260.0, 460.0);
              if (overview_swipe_begin (dev.monitor, SwipeOrientation::Vertical,
                                        false, dist_h, -avg_dy, now_ms,
                                        false)) {
                dev.swipe_active = true;
                dev.swipe_ori = SwipeOrientation::Vertical;
                dev.swipe_min_fingers = 2;
                dev.swipe_last_dx = cx;
                dev.swipe_last_dy = cy;
                dev.swipe_last_cnt = n_act;
                dev.swipe_has_last = true;
                dev.tracker.dispatched = true;
                v->m_touch_multi_dispatched = true;
                v->m_swipe_from_hid = true;
                return;
              }
            } else if (adx >= thresh_h &&
                       adx > ady * (dev.tracker.max_fingers == 2 ? 1.25 : 1.15)) {
              // Inside App Grid, BOTH 2-finger and 3-finger horizontal swipes
              // drive the App Grid pager smoothly (never misrouting 3-finger
              // horizontal swipes to the top miniature workspaces strip).
              const bool for_grid = v->m_app_grid_mode;
              const double dist_w =
                  for_grid
                      ? std::max (static_cast<double> (v->m_grid_w * scale) * 0.65,
                                  220.0)
                      : std::max (
                            static_cast<double> (v->m_ws_box.right -
                                                 v->m_ws_box.left) *
                                0.65,
                            220.0);
              if (overview_swipe_begin (dev.monitor, SwipeOrientation::Horizontal,
                                        false, dist_w, -avg_dx, now_ms,
                                        for_grid)) {
                dev.swipe_active = true;
                dev.swipe_ori = SwipeOrientation::Horizontal;
                dev.swipe_for_app_grid = for_grid;
                dev.swipe_min_fingers = 2;
                dev.swipe_last_dx = cx;
                dev.swipe_last_dy = cy;
                dev.swipe_last_cnt = n_act;
                dev.swipe_has_last = true;
                dev.tracker.dispatched = true;
                v->m_touch_multi_dispatched = true;
                v->m_swipe_from_hid = true;
                return;
              }
            }
          }
        }
      }
      return;
    }
  }

  if (act == 0) {
    dev.reset_swipe ();
    dev.tracker.reset ();
    if (prev_max >= 2) {
      v->m_touch_multi_lock_until_us = now_us + 160000;
      if (!prev_dispatched && !v->m_touch_multi_dispatched &&
          prev_samples >= 2 && prev_start_us > 0 &&
          (now_us - prev_start_us) <= 1800000) {
        const auto action =
            (prev_max >= 3)
                ? resolve_overview_three_finger_swipe (
                      prev_dx, prev_dy, scale, v->m_app_grid_mode)
                : resolve_overview_two_finger_swipe (
                      prev_dx, prev_dy, scale, v->m_app_grid_mode);
        if (action != OverviewTouchSwipeAction::None) {
          v->m_touch_multi_dispatched = true;
          const bool handled =
              v->dispatch_overview_touch_action (action, now_us);
          g_print ("[ov-touch] hid %d-finger end act=%d handled=%d "
                   "dx=%.0f dy=%.0f\n",
                   prev_max, static_cast<int> (action), handled ? 1 : 0,
                   prev_dx, prev_dy);
        }
      }
      v->m_touch_swallowed = false;
      v->m_touch_multi_dispatched = false;
    }
  }
}

}  // namespace

bool
handle_overview_raw_hid_touch (LPARAM lParam)
{
  if (!get_config ().touch_gestures_enabled)
    return false;
  UINT sz = 0;
  if (GetRawInputData (reinterpret_cast<HRAWINPUT> (lParam), RID_INPUT, nullptr,
                       &sz, sizeof (RAWINPUTHEADER)) != 0 ||
      sz < sizeof (RAWINPUTHEADER) || sz > 65536) {
    return false;
  }
  BYTE stack_buf[1024];
  std::vector<BYTE> heap_buf;
  BYTE *buf = stack_buf;
  if (sz > sizeof (stack_buf)) {
    heap_buf.resize (sz);
    buf = heap_buf.data ();
  }
  if (GetRawInputData (reinterpret_cast<HRAWINPUT> (lParam), RID_INPUT, buf,
                       &sz, sizeof (RAWINPUTHEADER)) ==
      static_cast<UINT> (-1)) {
    return false;
  }
  const auto *raw = reinterpret_cast<const RAWINPUT *> (buf);
  if (raw->header.dwType != RIM_TYPEHID || raw->data.hid.dwSizeHid == 0 ||
      raw->data.hid.dwCount == 0) {
    return false;
  }

  RawHidTouchDevice *dev =
      get_or_init_raw_hid_touch_device (raw->header.hDevice);
  if (dev == nullptr)
    return false;

  // Refresh monitor handle, rect, and display rotation if display topology
  // or rotation changed (throttled to ~1Hz unless monitor rect changed).
  const gint64 now_us = g_get_monotonic_time ();
  if (!is_valid_monitor (dev->monitor)) {
    dev->monitor = resolve_touch_device_monitor (raw->header.hDevice, &dev->mon_rect);
    dev->display_orientation =
        query_monitor_display_orientation (dev->monitor, &dev->mon_rect);
    dev->last_orient_check_us = now_us;
  } else {
    MONITORINFO mi{};
    mi.cbSize = sizeof (mi);
    if (GetMonitorInfoW (dev->monitor, &mi)) {
      const bool rect_changed =
          (mi.rcMonitor.left != dev->mon_rect.left ||
           mi.rcMonitor.top != dev->mon_rect.top ||
           mi.rcMonitor.right != dev->mon_rect.right ||
           mi.rcMonitor.bottom != dev->mon_rect.bottom);
      dev->mon_rect = mi.rcMonitor;
      if (rect_changed ||
          (!dev->swipe_active &&
           (now_us - dev->last_orient_check_us) >= 1000000)) {
        dev->display_orientation =
            query_monitor_display_orientation (dev->monitor, &dev->mon_rect);
        dev->last_orient_check_us = now_us;
      }
    }
  }

  auto *pp = reinterpret_cast<PHIDP_PREPARSED_DATA> (dev->preparsed.data ());
  const ULONG rep_len = raw->data.hid.dwSizeHid;

  for (DWORD r = 0; r < raw->data.hid.dwCount; ++r) {
    const PCHAR rep = reinterpret_cast<PCHAR> (
        const_cast<BYTE *> (raw->data.hid.bRawData + r * rep_len));

    int report_contact_count = -1;
    if (dev->has_contact_count) {
      ULONG cc = 0;
      if (g_hid_api.get_usage_val (HidP_Input, 0x000Du,
                                   dev->contact_count_link, 0x0054u, &cc, pp,
                                   rep, rep_len) == HIDP_STATUS_SUCCESS) {
        report_contact_count = static_cast<int> (cc);
      }
    }

    if (dev->has_contact_count && report_contact_count > 0) {
      if (dev->expected_in_frame > 0 && dev->seen_in_frame > 0) {
        process_raw_hid_complete_frame (*dev, dev->pending_frame, now_us);
      }
      dev->expected_in_frame = report_contact_count;
      dev->seen_in_frame = 0;
      dev->pending_frame.clear ();
    }

    for (size_t si = 0; si < dev->slots.size (); ++si) {
      if (dev->has_contact_count && dev->expected_in_frame > 0 &&
          dev->seen_in_frame >= dev->expected_in_frame) {
        break;
      }
      const auto &sl = dev->slots[si];
      bool tip_on = true;
      if (sl.has_tip) {
        USAGE usages[16]{};
        ULONG ulen = 16;
        tip_on = false;
        if (g_hid_api.get_usages (HidP_Input, 0x000Du, sl.link, usages, &ulen,
                                  pp, rep, rep_len) == HIDP_STATUS_SUCCESS) {
          for (ULONG ui = 0; ui < ulen; ++ui) {
            if (usages[ui] == 0x0042u) {
              tip_on = true;
              break;
            }
          }
        }
      }
      ULONG raw_x = 0, raw_y = 0;
      const bool ok_x =
          (g_hid_api.get_usage_val (HidP_Input, 0x0001u, sl.link, 0x0030u,
                                    &raw_x, pp, rep, rep_len) ==
           HIDP_STATUS_SUCCESS);
      const bool ok_y =
          (g_hid_api.get_usage_val (HidP_Input, 0x0001u, sl.link, 0x0031u,
                                    &raw_y, pp, rep, rep_len) ==
           HIDP_STATUS_SUCCESS);
      if (!ok_x || !ok_y)
        continue;

      uint32_t cid = static_cast<uint32_t> (si + 1);
      if (sl.has_contact_id) {
        ULONG id_val = 0;
        if (g_hid_api.get_usage_val (HidP_Input, 0x000Du, sl.link, 0x0051u,
                                     &id_val, pp, rep, rep_len) ==
            HIDP_STATUS_SUCCESS) {
          cid = static_cast<uint32_t> (id_val);
        }
      }

      if (dev->has_contact_count && dev->expected_in_frame > 0)
        ++dev->seen_in_frame;

      if (tip_on) {
        POINT scr = map_hid_touch_to_screen_pt (
            static_cast<LONG> (raw_x), sl.x_min, sl.x_max,
            static_cast<LONG> (raw_y), sl.y_min, sl.y_max, dev->mon_rect,
            dev->display_orientation);
        dev->pending_frame.push_back (RawTouchSample{cid, scr});
      }
    }

    const bool frame_complete =
        (!dev->has_contact_count) || (dev->expected_in_frame <= 0) ||
        (dev->seen_in_frame >= dev->expected_in_frame);
    if (frame_complete) {
      std::vector<RawTouchSample> finished;
      finished.swap (dev->pending_frame);
      dev->expected_in_frame = 0;
      dev->seen_in_frame = 0;
      process_raw_hid_complete_frame (*dev, finished, now_us);
    }
  }
  return true;
}

void
sync_raw_hid_touch_registration (void)
{
  HWND want = nullptr;
  if (get_config ().touch_gestures_enabled && g_global_touch_enabled) {
    if (g_global_touch_ctrl_hwnd != nullptr &&
        IsWindow (g_global_touch_ctrl_hwnd)) {
      want = g_global_touch_ctrl_hwnd;
    } else if (OverviewView *open = find_any_open_view ()) {
      if (open->m_hwnd != nullptr && IsWindow (open->m_hwnd))
        want = open->m_hwnd;
    }
  }
  if (want == g_raw_touch_hwnd)
    return;

  RAWINPUTDEVICE rid{};
  rid.usUsagePage = 0x000Du;  // HID_USAGE_PAGE_DIGITIZER
  rid.usUsage = 0x0004u;      // HID_USAGE_DIGITIZER_TOUCH_SCREEN
  if (want != nullptr) {
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = want;
    if (RegisterRawInputDevices (&rid, 1, sizeof (rid))) {
      g_raw_touch_hwnd = want;
      g_print ("[touch-desk] global raw-hid touchscreen listener ready hwnd=%p\n",
               static_cast<void *> (want));
      for (auto &kv : g_raw_hid_devs) {
        kv.second.reset_swipe ();
        kv.second.tracker.reset ();
        kv.second.pending_frame.clear ();
        kv.second.expected_in_frame = 0;
        kv.second.seen_in_frame = 0;
      }
    }
  } else if (g_raw_touch_hwnd != nullptr) {
    rid.dwFlags = RIDEV_REMOVE;
    rid.hwndTarget = nullptr;
    RegisterRawInputDevices (&rid, 1, sizeof (rid));
    g_raw_touch_hwnd = nullptr;
    for (auto &kv : g_raw_hid_devs) {
      kv.second.reset_swipe ();
      kv.second.tracker.reset ();
      kv.second.pending_frame.clear ();
      kv.second.expected_in_frame = 0;
      kv.second.seen_in_frame = 0;
    }
  }
}

// Fallback handler for Windows touchscreens / virtual tablet displays that
// promote two-finger touch pans into WM_GESTURE (GID_PAN = 4).


void
overview_touch_reset_all_swipes (void)
{
  for (auto &kv : g_raw_hid_devs)
    kv.second.reset_swipe ();
}

void
overview_touch_set_ctrl_hwnd (HWND ctrl_hwnd)
{
  g_global_touch_ctrl_hwnd = ctrl_hwnd;
  sync_raw_hid_touch_registration ();
}

void
overview_touch_set_enabled (bool enabled)
{
  g_global_touch_enabled = enabled;
  sync_raw_hid_touch_registration ();
}

void
overview_touch_on_hwnd_unsubclassed (HWND hwnd)
{
  if (hwnd != nullptr && hwnd == g_raw_touch_hwnd) {
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x000Du;
    rid.usUsage = 0x0004u;
    rid.dwFlags = RIDEV_REMOVE;
    rid.hwndTarget = nullptr;
    RegisterRawInputDevices (&rid, 1, sizeof (rid));
    g_raw_touch_hwnd = nullptr;
  }
}

}  // namespace ov_detail
}  // namespace winome
