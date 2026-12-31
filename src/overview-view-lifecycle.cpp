// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// OverviewView per-monitor lifecycle (window/widget construction, touch &
// pointer controller wiring, show/hide, App Grid toggle, desktop change,
// reposition, and teardown) extracted from overview.cpp (Item #65 Stage 7).

#include "overview-internal.h"
#include <propidl.h>
#include <propsys.h>

namespace winome {
namespace ov_detail {

namespace {

// Opt Overview's fullscreen HWND out of Windows 10/11 bezel edge swipe
// gestures (PKEY_EdgeGesture_DisableTouchWhenFullscreen = TRUE) using bare
// IPropertyStore vtable calls (immune to GCC -O2 / LTO devirtualization).
void
disable_win_edge_gestures_for_hwnd (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  using GetPropStoreFn = HRESULT (WINAPI *) (HWND, REFIID, void **);
  static GetPropStoreFn fn_get_store = nullptr;
  static bool looked_up = false;
  if (!looked_up) {
    looked_up = true;
    if (HMODULE h_shell = GetModuleHandleW (L"shell32.dll")) {
      void *sym = reinterpret_cast<void *> (
          GetProcAddress (h_shell, "SHGetPropertyStoreForWindow"));
      fn_get_store = reinterpret_cast<GetPropStoreFn> (sym);
    }
  }
  if (fn_get_store == nullptr)
    return;
  static constexpr IID kIidIPropertyStore = {
      0x886d8eebu, 0x8cf2u, 0x4446u,
      {0x8du, 0x02u, 0xcd, 0xba, 0x1d, 0xbd, 0xcf, 0x99}};
  static constexpr PROPERTYKEY kPkeyDisableTouchEdge = {
      {0x32ce38b2u, 0x2c9au, 0x41b1u,
       {0x9bu, 0xc5u, 0xb3u, 0x78u, 0x43u, 0x94u, 0xaau, 0x44u}},
      2u};
  void *store = nullptr;
  if (FAILED (fn_get_store (hwnd, kIidIPropertyStore, &store)) ||
      store == nullptr) {
    return;
  }
  auto **vtbl = *reinterpret_cast<void ***> (store);
  if (vtbl != nullptr && vtbl[6] != nullptr && vtbl[2] != nullptr) {
    using SetValueFn =
        HRESULT (STDMETHODCALLTYPE *) (void *, REFPROPERTYKEY, REFPROPVARIANT);
    using ReleaseFn = ULONG (STDMETHODCALLTYPE *) (void *);
    PROPVARIANT pv{};
    PropVariantInit (&pv);
    pv.vt = VT_BOOL;
    pv.boolVal = VARIANT_TRUE;
    reinterpret_cast<SetValueFn> (vtbl[6]) (store, kPkeyDisableTouchEdge, pv);
    reinterpret_cast<ReleaseFn> (vtbl[2]) (store);
  }
}

gboolean
on_overview_touch_capture_event (GtkEventControllerLegacy *, GdkEvent *ev,
                                 gpointer ud)
{
  auto *self = static_cast<OverviewView *> (ud);
  if (self == nullptr || ev == nullptr || !self->m_placed ||
      self->m_target_state == ControlsState::HIDDEN) {
    return GDK_EVENT_PROPAGATE;
  }
  const GdkEventType et = gdk_event_get_event_type (ev);
  const bool is_touch_ev =
      (et == GDK_TOUCH_BEGIN || et == GDK_TOUCH_UPDATE ||
       et == GDK_TOUCH_END || et == GDK_TOUCH_CANCEL);
  const bool is_ptr_ev =
      (et == GDK_BUTTON_PRESS || et == GDK_MOTION_NOTIFY ||
       et == GDK_BUTTON_RELEASE);
  if (!is_touch_ev && !is_ptr_ev)
    return GDK_EVENT_PROPAGATE;

  // Long-press touch release & synthetic-drag isolation on m_window's
  // own surface (never blocks events on a popover's GdkSurface):
  // GTK4 WinPointer translates WM_POINTERUP directly into GDK_TOUCH_END
  // (bypassing WM_LBUTTONUP), so swallow raw touch / emulated clicks
  // while a long-press menu is open or just lifted (cleared immediately
  // on any brand-new touchdown).
  GdkSurface *ev_surf = gdk_event_get_surface (ev);
  GdkSurface *win_surf =
      self->m_window != nullptr
          ? gtk_native_get_surface (GTK_NATIVE (self->m_window))
          : nullptr;
  const bool on_own_surface =
      (ev_surf == nullptr || win_surf == nullptr || ev_surf == win_surf);
  if (on_own_surface) {
    if (self->m_wmptr_synth_drag) {
      if (is_touch_ev)
        return GDK_EVENT_STOP;
      return GDK_EVENT_PROPAGATE;
    }
    const gint64 now_lp_us = g_get_monotonic_time ();
    const bool lp_guard =
        self->m_wmptr_lp_menu_opened ||
        (self->m_wmptr_lp_up_us > 0 &&
         (now_lp_us - self->m_wmptr_lp_up_us) < 400000);
    if (lp_guard) {
      // Note: do NOT inspect Win32 GetMessageExtraInfo() here because
      // GdkEvents are dispatched asynchronously from GDK's queue, so
      // GetMessageExtraInfo() reflects the latest unrelated Win32
      // message (which could cause our own queued synthetic WM_LBUTTONUP
      // to be misclassified as touch and swallowed). Win32 touch-promoted
      // WM_LBUTTONDOWN/UP is already filtered synchronously in
      // overview_subclass_wndproc.
      const bool is_touch_or_emulated_click =
          is_touch_ev ||
          ((et == GDK_BUTTON_PRESS || et == GDK_BUTTON_RELEASE) &&
           gdk_event_get_pointer_emulated (ev));
      if (is_touch_or_emulated_click)
        return GDK_EVENT_STOP;
    }
  }

  if (!get_config ().touch_gestures_enabled || self->m_search_mode ||
      self->m_folder_dialog_open) {
    return GDK_EVENT_PROPAGATE;
  }

  double ex = 0.0, ey = 0.0;
  if (!gdk_event_get_position (ev, &ex, &ey))
    return GDK_EVENT_PROPAGATE;
  const int scale =
      self->m_window != nullptr
          ? std::max (gtk_widget_get_scale_factor (self->m_window), 1)
          : 1;

  auto is_on_interactive = [&] (double lx, double ly) -> bool {
    const int px = static_cast<int> (lx * scale);
    const int py = static_cast<int> (ly * scale);
    if (py >= self->m_dash_top ||
        (px >= self->m_search_rect.left &&
         px < self->m_search_rect.right &&
         py >= self->m_search_rect.top &&
         py < self->m_search_rect.bottom) ||
        (self->m_thumbs_rect.right > self->m_thumbs_rect.left &&
         px >= self->m_thumbs_rect.left &&
         px < self->m_thumbs_rect.right &&
         py >= self->m_thumbs_rect.top &&
         py < self->m_thumbs_rect.bottom)) {
      return true;
    }
    if (self->m_app_grid_mode) {
      // Inside App Grid, let m_app_grid's own GtkGestureDrag handle
      // 1-finger tile drag-to-reorder, folder drop, and empty-space
      // horizontal page swiping without touch_capture_cb stealing it.
      const int gx0 = self->m_grid_x * scale;
      const int gy0 = self->m_grid_y * scale;
      const int gx1 = (self->m_grid_x + self->m_grid_w) * scale;
      const int gy1 = (self->m_grid_y + self->m_grid_h) * scale;
      if (px >= gx0 && px < gx1 && py >= gy0 && py < gy1)
        return true;
    } else {
      const int active_ws = std::max (self->m_desktop_active, 0);
      for (int i = 0; i < static_cast<int> (self->m_slots.size ()); ++i) {
        if (self->m_slots[static_cast<size_t> (i)].desktop_index !=
            active_ws) {
          continue;
        }
        const RECT r = self->slot_display_rect (i);
        if (px >= r.left && px < r.right && py >= r.top &&
            py < r.bottom) {
          return true;
        }
      }
    }
    return false;
  };

  auto dispatch_action = [&] (OverviewTouchSwipeAction action,
                              gint64 now_us) -> bool {
    bool handled = false;
    switch (action) {
      case OverviewTouchSwipeAction::MonitorPeekNext:
        handled = self->step_remote_monitor_peek (1);
        break;
      case OverviewTouchSwipeAction::MonitorPeekPrev:
        handled = self->step_remote_monitor_peek (-1);
        break;
      case OverviewTouchSwipeAction::WorkspaceNext:
      case OverviewTouchSwipeAction::WorkspacePrev:
        if (self->m_desktops.size () > 1 && self->m_desktop_active >= 0) {
          const int step =
              (action == OverviewTouchSwipeAction::WorkspaceNext) ? 1 : -1;
          const int target = self->m_desktop_active + step;
          if (target >= 0 &&
              target < static_cast<int> (self->m_desktops.size ())) {
            self->switch_workspace_from_user (target);
            handled = true;
          }
        }
        break;
      case OverviewTouchSwipeAction::AppGridNextPage:
        if (self->m_app_grid != nullptr) {
          app_grid_next_page (self->m_app_grid);
          handled = true;
        }
        break;
      case OverviewTouchSwipeAction::AppGridPrevPage:
        if (self->m_app_grid != nullptr) {
          app_grid_prev_page (self->m_app_grid);
          handled = true;
        }
        break;
      case OverviewTouchSwipeAction::OpenAppGrid:
        if (!self->m_app_grid_mode) {
          self->on_dash_show_apps_clicked (nullptr);
          handled = true;
        }
        break;
      case OverviewTouchSwipeAction::CloseAppGrid:
        if (self->m_app_grid_mode) {
          self->on_dash_show_apps_clicked (nullptr);
          handled = true;
        }
        break;
      case OverviewTouchSwipeAction::DismissOverview:
        if (!self->m_app_grid_mode) {
          if (self->is_remote_peek_active ()) {
            self->exit_remote_monitor_peek (true);
            handled = true;
          } else {
            self->dismiss ("touch-swipe");
            handled = true;
          }
        }
        break;
      case OverviewTouchSwipeAction::None:
        break;
    }
    if (handled) {
      self->m_last_touch_swipe_us = now_us;
      self->m_drag_end_us = now_us;
    }
    return handled;
  };

  const gint64 now_ev_us = g_get_monotonic_time ();
  // During a multi-touch lock, block pointer-emulated 1-finger events
  // (so Finger 1's synthetic button release cannot dismiss Overview or
  // trigger App Grid), while NEVER wiping GDK_TOUCH_*'s own tracking.
  if (is_ptr_ev && now_ev_us < self->m_touch_multi_lock_until_us) {
    self->m_ptr_swipe_active = false;
    self->m_ptr_swipe_swallowed = false;
    self->m_click_has_press = false;
    const bool is_emulated_touch =
        winome::is_gdk_event_touch (ev) || winome::is_win32_touch_extra_info ();
    return is_emulated_touch ? GDK_EVENT_STOP : GDK_EVENT_PROPAGATE;
  }
  if (is_touch_ev && self->m_touch_swallowed) {
    for (auto &c : self->m_gdk_touches)
      c = {};
    self->m_gdk_touch_max_fingers = 0;
    self->m_gdk_touch_swallowed = false;
    self->m_gdk_touch_multi_dispatched = false;
    self->m_gdk_touch_start_us = 0;
    return GDK_EVENT_STOP;
  }

  if (is_touch_ev) {
    GdkEventSequence *seq = gdk_event_get_event_sequence (ev);
    auto prune_stale = [&] (gint64 now_us) {
      for (auto &c : self->m_gdk_touches) {
        if (c.active && c.last_us > 0 && (now_us - c.last_us) > 3000000)
          c = {};
      }
    };
    auto count_active = [&] () -> int {
      int n = 0;
      for (const auto &c : self->m_gdk_touches) {
        if (c.active)
          ++n;
      }
      return n;
    };
    auto find_slot = [&] (GdkEventSequence *s) -> OverviewView::GdkTouchSlot * {
      for (auto &c : self->m_gdk_touches) {
        if (c.active && c.seq == s)
          return &c;
      }
      return nullptr;
    };
    auto clear_slots = [&] () {
      for (auto &c : self->m_gdk_touches)
        c = {};
      self->m_gdk_touch_max_fingers = 0;
      self->m_gdk_touch_swallowed = false;
      self->m_gdk_touch_multi_dispatched = false;
      self->m_gdk_touch_started_on_interactive = false;
      self->m_gdk_touch_start_us = 0;
      self->m_gdk_swipe_axis.reset ();
      self->m_gdk_swipe_active = false;
      self->m_gdk_swipe_rejected = false;
      self->m_gdk_swipe_ori = SwipeOrientation::None;
      self->m_gdk_swipe_has_last = false;
      self->m_gdk_swipe_last_cnt = 0;
    };
    auto compute_gdk_active_centroid_px = [&] (double *out_x, double *out_y) -> int {
      double sx = 0.0, sy = 0.0;
      int cnt = 0;
      for (const auto &c : self->m_gdk_touches) {
        if (c.active) {
          sx += c.cur_x;
          sy += c.cur_y;
          ++cnt;
        }
      }
      if (cnt > 0) {
        *out_x = (sx / cnt) * scale;
        *out_y = (sy / cnt) * scale;
      }
      return cnt;
    };
    auto compute_gdk_centroid_px = [&] (double *out_dx, double *out_dy) -> int {
      double sdx = 0.0, sdy = 0.0;
      int cnt = 0;
      for (const auto &c : self->m_gdk_touches) {
        if (c.seen_in_gesture) {
          sdx += (c.cur_x - c.start_x);
          sdy += (c.cur_y - c.start_y);
          ++cnt;
        }
      }
      if (cnt > 0) {
        *out_dx = (sdx / cnt) * scale;
        *out_dy = (sdy / cnt) * scale;
      }
      return cnt;
    };
    if (et == GDK_TOUCH_BEGIN) {
      prune_stale (now_ev_us);
      const int prev_n = count_active ();
      if (prev_n == 0)
        clear_slots ();
      auto *sl = find_slot (seq);
      if (sl == nullptr) {
        for (auto &c : self->m_gdk_touches) {
          if (!c.active && !c.seen_in_gesture) {
            sl = &c;
            break;
          }
        }
      }
      if (sl == nullptr) {
        for (auto &c : self->m_gdk_touches) {
          if (!c.active) {
            sl = &c;
            break;
          }
        }
      }
      if (sl != nullptr) {
        sl->seq = seq;
        sl->start_x = ex;
        sl->start_y = ey;
        sl->cur_x = ex;
        sl->cur_y = ey;
        sl->last_us = now_ev_us;
        sl->active = true;
        sl->seen_in_gesture = true;
      }
      const int cur_n = count_active ();
      if (cur_n > self->m_gdk_touch_max_fingers)
        self->m_gdk_touch_max_fingers = cur_n;
      if (prev_n == 0) {
        self->m_gdk_touch_start_us = now_ev_us;
        self->m_gdk_touch_swallowed = false;
        self->m_gdk_touch_multi_dispatched = false;
        self->m_gdk_touch_started_on_interactive =
            is_on_interactive (ex, ey);
      }
      if (self->m_gdk_touch_max_fingers >= 2) {
        self->m_gdk_touch_swallowed = true;
        self->m_touch_multi_lock_until_us = now_ev_us + 650000;
        self->m_ptr_swipe_active = false;
        self->m_ptr_swipe_swallowed = false;
        self->m_click_has_press = false;
        if (self->m_drag_slot >= 0 || self->m_drag_active)
          self->reset_drag_state (true);
        if (self->m_app_grid != nullptr)
          app_grid_cancel_drag (self->m_app_grid);
        return GDK_EVENT_STOP;
      }
      return GDK_EVENT_PROPAGATE;
    }
    if (et == GDK_TOUCH_UPDATE) {
      auto *sl = find_slot (seq);
      if (sl == nullptr) {
        for (auto &c : self->m_gdk_touches) {
          if (!c.active && !c.seen_in_gesture) {
            sl = &c;
            break;
          }
        }
        if (sl != nullptr) {
          sl->seq = seq;
          sl->start_x = ex;
          sl->start_y = ey;
          sl->cur_x = ex;
          sl->cur_y = ey;
          sl->last_us = now_ev_us;
          sl->active = true;
          sl->seen_in_gesture = true;
          const int cur_n = count_active ();
          if (cur_n > self->m_gdk_touch_max_fingers)
            self->m_gdk_touch_max_fingers = cur_n;
          if (self->m_gdk_touch_start_us == 0)
            self->m_gdk_touch_start_us = now_ev_us;
        }
      }
      if (sl == nullptr)
        return self->m_gdk_touch_swallowed ? GDK_EVENT_STOP
                                           : GDK_EVENT_PROPAGATE;
      sl->cur_x = ex;
      sl->cur_y = ey;
      sl->last_us = now_ev_us;
      if (self->m_gdk_touch_max_fingers >= 2) {
        self->m_gdk_touch_swallowed = true;
        self->m_touch_multi_lock_until_us = now_ev_us + 650000;
        if (now_ev_us < self->m_hid_touch_active_until_us ||
            self->m_swipe_from_hid) {
          return GDK_EVENT_STOP;
        }
        if (self->m_gdk_touch_max_fingers >= 3 &&
            !self->m_gdk_touch_multi_dispatched &&
            self->m_gdk_swipe_rejected) {
          self->m_gdk_swipe_rejected = false;
          self->m_gdk_swipe_axis.reset ();
        }
        const double now_ms = static_cast<double> (now_ev_us) / 1000.0;
        double cx_px = 0.0, cy_px = 0.0;
        const int act_cnt = compute_gdk_active_centroid_px (&cx_px, &cy_px);
        if (self->m_gdk_swipe_active) {
          if (act_cnt >= 2 && self->m_gdk_swipe_has_last &&
              act_cnt == self->m_gdk_swipe_last_cnt) {
            const double step_x = cx_px - self->m_gdk_swipe_last_x;
            const double step_y = cy_px - self->m_gdk_swipe_last_y;
            if (self->m_gdk_swipe_is_peek)
              self->update_peek_swipe (step_y, now_ms);
            else if (self->m_gdk_swipe_ori == SwipeOrientation::Horizontal)
              self->update_horizontal_swipe (-step_x, now_ms);
            else
              self->update_vertical_swipe (-step_y, now_ms);
          }
          if (act_cnt >= 1) {
            self->m_gdk_swipe_last_x = cx_px;
            self->m_gdk_swipe_last_y = cy_px;
            self->m_gdk_swipe_last_cnt = act_cnt;
            self->m_gdk_swipe_has_last = true;
          }
          return GDK_EVENT_STOP;
        }
        // 2-finger vertical remote-monitor preview (1:1 follow-finger).
        if (self->m_gdk_touch_max_fingers == 2 &&
            !self->m_app_grid_mode &&
            !self->m_gdk_touch_multi_dispatched && act_cnt >= 2) {
          double avg_dx_px = 0.0, avg_dy_px = 0.0;
          if (compute_gdk_centroid_px (&avg_dx_px, &avg_dy_px) >= 2) {
            const double thresh_v = 18.0 * static_cast<double> (scale);
            if (std::fabs (avg_dy_px) >= thresh_v &&
                std::fabs (avg_dy_px) > std::fabs (avg_dx_px) * 1.20) {
              const int step = (avg_dy_px < 0.0) ? 1 : -1;
              if (self->begin_peek_swipe (step, std::fabs (avg_dy_px),
                                          now_ms)) {
                self->m_gdk_swipe_active = true;
                self->m_gdk_swipe_is_peek = true;
                self->m_gdk_swipe_ori = SwipeOrientation::Vertical;
                self->m_gdk_swipe_last_x = cx_px;
                self->m_gdk_swipe_last_y = cy_px;
                self->m_gdk_swipe_last_cnt = act_cnt;
                self->m_gdk_swipe_has_last = true;
                self->m_gdk_touch_multi_dispatched = true;
                return GDK_EVENT_STOP;
              }
            }
          }
        }
        if (!self->m_gdk_swipe_rejected && act_cnt >= 2) {
          if (self->m_gdk_swipe_has_last &&
              act_cnt == self->m_gdk_swipe_last_cnt) {
            const double step_x = cx_px - self->m_gdk_swipe_last_x;
            const double step_y = cy_px - self->m_gdk_swipe_last_y;
            const SwipeOrientation locked = self->m_gdk_swipe_axis.feed (
                step_x, step_y, swipe_const::kDragThresholdTouchPx);
            if (locked == SwipeOrientation::Horizontal &&
                (self->m_gdk_touch_max_fingers >= 3 ||
                 std::fabs (self->m_gdk_swipe_axis.cumulative_x ()) >=
                     std::fabs (self->m_gdk_swipe_axis.cumulative_y ()) * 1.25)) {
              const bool for_grid =
                  ((self->m_gdk_touch_max_fingers == 2 ||
                    self->m_gdk_touch_max_fingers == 3) &&
                   self->m_app_grid_mode);
              const double dist_w =
                  for_grid
                      ? std::max (static_cast<double> (self->m_grid_w * scale) * 0.65, 220.0)
                      : std::max (static_cast<double> (self->m_ws_box.right - self->m_ws_box.left) * 0.65, 220.0);
              if (self->begin_horizontal_swipe (
                      false, dist_w,
                      -self->m_gdk_swipe_axis.cumulative_x (), now_ms,
                      for_grid)) {
                self->m_gdk_swipe_active = true;
                self->m_gdk_swipe_is_peek = false;
                self->m_gdk_swipe_ori = SwipeOrientation::Horizontal;
                self->m_gdk_touch_multi_dispatched = true;
              }
            } else if (locked == SwipeOrientation::Vertical) {
              if (self->m_gdk_touch_max_fingers >= 3) {
                const double dist_h =
                    std::max (static_cast<double> (self->m_monitor_h) * 0.34, 220.0);
                if (self->begin_vertical_swipe (
                        false, dist_h,
                        -self->m_gdk_swipe_axis.cumulative_y (), now_ms,
                        false)) {
                  self->m_gdk_swipe_active = true;
                  self->m_gdk_swipe_is_peek = false;
                  self->m_gdk_swipe_ori = SwipeOrientation::Vertical;
                  self->m_gdk_touch_multi_dispatched = true;
                }
              } else {
                self->m_gdk_swipe_rejected = true;
              }
            }
          }
          self->m_gdk_swipe_last_x = cx_px;
          self->m_gdk_swipe_last_y = cy_px;
          self->m_gdk_swipe_last_cnt = act_cnt;
          self->m_gdk_swipe_has_last = true;
        }
        return GDK_EVENT_STOP;
      }
      if (self->m_gdk_swipe_active) {
        const double now_ms = static_cast<double> (now_ev_us) / 1000.0;
        const double cx_px = sl->cur_x * scale;
        const double cy_px = sl->cur_y * scale;
        if (self->m_gdk_swipe_has_last) {
          const double step_x = cx_px - self->m_gdk_swipe_last_x;
          const double step_y = cy_px - self->m_gdk_swipe_last_y;
          if (self->m_gdk_swipe_ori == SwipeOrientation::Horizontal)
            self->update_horizontal_swipe (-step_x, now_ms);
          else
            self->update_vertical_swipe (-step_y, now_ms);
        }
        self->m_gdk_swipe_last_x = cx_px;
        self->m_gdk_swipe_last_y = cy_px;
        self->m_gdk_swipe_has_last = true;
        return GDK_EVENT_STOP;
      }
      if (self->m_gdk_touch_swallowed)
        return GDK_EVENT_STOP;
      if (!self->m_drag_active &&
          !self->m_gdk_touch_started_on_interactive) {
        const double dx_px = (sl->cur_x - sl->start_x) * scale;
        const double dy_px = (sl->cur_y - sl->start_y) * scale;
        const double now_ms = static_cast<double> (now_ev_us) / 1000.0;
        const bool past_stagger_window =
            (self->m_gdk_touch_start_us > 0 &&
             (now_ev_us - self->m_gdk_touch_start_us) >= 45000);
        if (past_stagger_window &&
            std::hypot (dx_px, dy_px) >= 22.0 * scale) {
          const bool horiz = (std::fabs (dx_px) >= std::fabs (dy_px));
          bool started = false;
          if (horiz) {
            const bool for_grid = self->m_app_grid_mode;
            const double dist_w =
                for_grid
                    ? std::max (static_cast<double> (self->m_grid_w * scale) * 0.65, 220.0)
                    : std::max (static_cast<double> (self->m_ws_box.right - self->m_ws_box.left) * 0.65, 220.0);
            started = self->begin_horizontal_swipe (
                false, dist_w, -dx_px, now_ms, for_grid);
            if (started)
              self->m_gdk_swipe_ori = SwipeOrientation::Horizontal;
          } else {
            const double dist_h =
                std::max (static_cast<double> (self->m_monitor_h) * 0.34, 220.0);
            started = self->begin_vertical_swipe (
                false, dist_h, -dy_px, now_ms, false);
            if (started)
              self->m_gdk_swipe_ori = SwipeOrientation::Vertical;
          }
          if (started) {
            self->m_gdk_swipe_active = true;
            self->m_gdk_swipe_last_x = sl->cur_x * scale;
            self->m_gdk_swipe_last_y = sl->cur_y * scale;
            self->m_gdk_swipe_has_last = true;
            self->m_gdk_touch_swallowed = true;
            self->m_gdk_touch_multi_dispatched = true;
            if (self->m_app_grid != nullptr)
              app_grid_cancel_drag (self->m_app_grid);
            return GDK_EVENT_STOP;
          }
          self->m_gdk_touch_swallowed = true;
          return GDK_EVENT_STOP;
        }
      }
      return GDK_EVENT_PROPAGATE;
    }
    // GDK_TOUCH_END / GDK_TOUCH_CANCEL
    auto *sl = find_slot (seq);
    if (sl != nullptr && et == GDK_TOUCH_END) {
      sl->cur_x = ex;
      sl->cur_y = ey;
      sl->last_us = now_ev_us;
    }
    double avg_dx_px = 0.0, avg_dy_px = 0.0;
    const int samples = compute_gdk_centroid_px (&avg_dx_px, &avg_dy_px);
    const bool was_swallowed = self->m_gdk_touch_swallowed;
    const bool already_dispatched = self->m_gdk_touch_multi_dispatched;
    const bool was_gdk_swipe = self->m_gdk_swipe_active;
    const bool was_gdk_peek = self->m_gdk_swipe_is_peek;
    const SwipeOrientation swipe_ori = self->m_gdk_swipe_ori;
    const int max_f = self->m_gdk_touch_max_fingers;
    const bool on_int = self->m_gdk_touch_started_on_interactive;
    const gint64 start_us = self->m_gdk_touch_start_us;
    if (sl != nullptr) {
      sl->active = false;
    }
    const int rem = count_active ();
    if (rem > 0) {
      if (max_f >= 2)
        self->m_touch_multi_lock_until_us = now_ev_us + 650000;
      // For multi-finger swipes, commit cleanly once fingers drop below 2
      // so staggered lift doesn't drag velocity to zero.
      if (was_gdk_swipe && max_f >= 2 && rem < 2) {
        const double now_ms = static_cast<double> (now_ev_us) / 1000.0;
        self->m_gdk_swipe_active = false;
        self->m_gdk_swipe_is_peek = false;
        if (was_gdk_peek)
          self->end_peek_swipe (now_ms, et == GDK_TOUCH_CANCEL);
        else if (swipe_ori == SwipeOrientation::Horizontal)
          self->end_horizontal_swipe (now_ms, et == GDK_TOUCH_CANCEL);
        else
          self->end_vertical_swipe (now_ms, et == GDK_TOUCH_CANCEL);
        self->m_last_touch_swipe_us = now_ev_us;
      }
      return was_swallowed ? GDK_EVENT_STOP : GDK_EVENT_PROPAGATE;
    }
    clear_slots ();
    if (max_f >= 2)
      self->m_touch_multi_lock_until_us = now_ev_us + 450000;
    if (was_gdk_swipe) {
      const double now_ms = static_cast<double> (now_ev_us) / 1000.0;
      if (was_gdk_peek)
        self->end_peek_swipe (now_ms, et == GDK_TOUCH_CANCEL);
      else if (swipe_ori == SwipeOrientation::Horizontal)
        self->end_horizontal_swipe (now_ms, et == GDK_TOUCH_CANCEL);
      else
        self->end_vertical_swipe (now_ms, et == GDK_TOUCH_CANCEL);
      self->m_last_touch_swipe_us = now_ev_us;
      return GDK_EVENT_STOP;
    }
    if (!already_dispatched && samples > 0 && !self->m_drag_active &&
        start_us > 0 && (now_ev_us - start_us) <= 1800000 &&
        (self->m_last_touch_swipe_us == 0 ||
         (now_ev_us - self->m_last_touch_swipe_us) >= 220000)) {
      if (max_f >= 2) {
        const auto act = resolve_overview_two_finger_swipe (
            avg_dx_px, avg_dy_px, scale, self->m_app_grid_mode);
        if (act != OverviewTouchSwipeAction::None) {
          g_print ("[ov-touch] gdk 2-finger end act=%d dx=%.0f dy=%.0f\n",
                   static_cast<int> (act), avg_dx_px, avg_dy_px);
          dispatch_action (act, now_ev_us);
        }
      } else if (!on_int) {
        const auto act = resolve_overview_touch_swipe (
            avg_dx_px, avg_dy_px, scale, self->m_app_grid_mode);
        if (act != OverviewTouchSwipeAction::None)
          dispatch_action (act, now_ev_us);
      }
    }
    return was_swallowed ? GDK_EVENT_STOP : GDK_EVENT_PROPAGATE;
  }

  // Pointer-promoted touch / blank-workspace swipe fallback (catches
  // Windows mouse-emulated touchscreens where GDK delivers button
  // events instead of GDK_TOUCH_*). Never interferes with interactive
  // window drags (is_on_interactive == true).
  if (et == GDK_BUTTON_PRESS) {
    if (gdk_button_event_get_button (ev) != GDK_BUTTON_PRIMARY)
      return GDK_EVENT_PROPAGATE;
    self->m_click_press_x = ex;
    self->m_click_press_y = ey;
    self->m_click_has_press = true;
    const bool is_touch_src =
        winome::is_gdk_event_touch (ev) || winome::is_win32_touch_extra_info ();
    const bool on_int = is_on_interactive (ex, ey);
    if (!on_int && (!self->m_app_grid_mode || is_touch_src)) {
      self->m_ptr_swipe_active = true;
      self->m_ptr_swipe_is_touch = is_touch_src;
      self->m_ptr_swipe_swallowed = false;
      self->m_ptr_swipe_axis.reset ();
      self->m_ptr_swipe_cont = false;
      self->m_ptr_swipe_ori = SwipeOrientation::None;
      self->m_ptr_swipe_start_x = ex;
      self->m_ptr_swipe_start_y = ey;
      self->m_ptr_swipe_last_x = ex;
      self->m_ptr_swipe_last_y = ey;
      self->m_ptr_swipe_start_us = now_ev_us;
    } else {
      self->m_ptr_swipe_active = false;
      self->m_ptr_swipe_swallowed = false;
      self->m_ptr_swipe_cont = false;
    }
    return GDK_EVENT_PROPAGATE;
  }
  if (et == GDK_MOTION_NOTIFY) {
    if (!self->m_ptr_swipe_active)
      return GDK_EVENT_PROPAGATE;
    if (self->m_drag_active || self->m_drag_slot >= 0) {
      self->m_ptr_swipe_active = false;
      self->m_ptr_swipe_cont = false;
      return GDK_EVENT_PROPAGATE;
    }
    const double now_ms = static_cast<double> (now_ev_us) / 1000.0;
    if (self->m_ptr_swipe_cont) {
      const double step_x = (ex - self->m_ptr_swipe_last_x) * scale;
      const double step_y = (ey - self->m_ptr_swipe_last_y) * scale;
      self->m_ptr_swipe_last_x = ex;
      self->m_ptr_swipe_last_y = ey;
      if (self->m_ptr_swipe_ori == SwipeOrientation::Horizontal)
        self->update_horizontal_swipe (-step_x, now_ms);
      else
        self->update_vertical_swipe (-step_y, now_ms);
      return GDK_EVENT_STOP;
    }
    if (self->m_ptr_swipe_swallowed)
      return GDK_EVENT_STOP;
    const double dx_px = (ex - self->m_ptr_swipe_start_x) * scale;
    const double dy_px = (ey - self->m_ptr_swipe_start_y) * scale;
    const double min_px =
        self->m_ptr_swipe_is_touch ? (22.0 * scale) : (14.0 * scale);
    const bool past_stagger =
        !self->m_ptr_swipe_is_touch ||
        (self->m_ptr_swipe_start_us > 0 &&
         (now_ev_us - self->m_ptr_swipe_start_us) >= 45000);
    if (past_stagger && std::hypot (dx_px, dy_px) >= min_px) {
      const bool horiz = (std::fabs (dx_px) >= std::fabs (dy_px));
      bool started = false;
      if (horiz) {
        const bool for_grid = self->m_app_grid_mode;
        const double dist_w =
            for_grid
                ? std::max (static_cast<double> (self->m_grid_w * scale) * 0.65, 220.0)
                : std::max (static_cast<double> (self->m_ws_box.right - self->m_ws_box.left) * 0.65, 220.0);
        started = self->begin_horizontal_swipe (
            false, dist_w, -dx_px, now_ms, for_grid);
        if (started)
          self->m_ptr_swipe_ori = SwipeOrientation::Horizontal;
      } else {
        const double dist_h =
            std::max (static_cast<double> (self->m_monitor_h) * 0.34, 220.0);
        started = self->begin_vertical_swipe (
            false, dist_h, -dy_px, now_ms, false);
        if (started)
          self->m_ptr_swipe_ori = SwipeOrientation::Vertical;
      }
      if (started) {
        self->m_ptr_swipe_cont = true;
        self->m_ptr_swipe_swallowed = true;
        self->m_ptr_swipe_last_x = ex;
        self->m_ptr_swipe_last_y = ey;
        if (self->m_app_grid != nullptr)
          app_grid_cancel_drag (self->m_app_grid);
        return GDK_EVENT_STOP;
      }
      self->m_ptr_swipe_swallowed = true;
      return GDK_EVENT_STOP;
    }
    return GDK_EVENT_PROPAGATE;
  }
  if (et == GDK_BUTTON_RELEASE) {
    if (!self->m_ptr_swipe_active)
      return GDK_EVENT_PROPAGATE;
    const bool was_cont = self->m_ptr_swipe_cont;
    const SwipeOrientation ori = self->m_ptr_swipe_ori;
    const bool was_swallowed = self->m_ptr_swipe_swallowed;
    const double dx_px = (ex - self->m_ptr_swipe_start_x) * scale;
    const double dy_px = (ey - self->m_ptr_swipe_start_y) * scale;
    const gint64 start_us = self->m_ptr_swipe_start_us;
    self->m_ptr_swipe_active = false;
    self->m_ptr_swipe_swallowed = false;
    self->m_ptr_swipe_cont = false;
    if (was_cont) {
      const double now_ms = static_cast<double> (now_ev_us) / 1000.0;
      if (ori == SwipeOrientation::Horizontal)
        self->end_horizontal_swipe (now_ms, false);
      else
        self->end_vertical_swipe (now_ms, false);
      self->m_last_touch_swipe_us = now_ev_us;
      return GDK_EVENT_STOP;
    }
    if (was_swallowed) {
      if ((now_ev_us - start_us) <= 1800000 &&
          (self->m_last_touch_swipe_us == 0 ||
           (now_ev_us - self->m_last_touch_swipe_us) >= 220000)) {
        const auto act = resolve_overview_touch_swipe (
            dx_px, dy_px, scale, self->m_app_grid_mode);
        if (act != OverviewTouchSwipeAction::None)
          dispatch_action (act, now_ev_us);
      }
      self->m_last_touch_swipe_us = now_ev_us;
      return GDK_EVENT_STOP;
    }
    return GDK_EVENT_PROPAGATE;
  }
  return GDK_EVENT_PROPAGATE;
}

}  // namespace

void OverviewView::init_window_and_widgets (HMONITOR monitor)
{
  m_monitor = monitor;

  m_window = gtk_window_new ();
  gtk_window_set_title (GTK_WINDOW (m_window), "WINOME Overview");
  gtk_window_set_decorated (GTK_WINDOW (m_window), FALSE);
  gtk_window_set_hide_on_close (GTK_WINDOW (m_window), TRUE);

  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  if (monitor != nullptr && GetMonitorInfoW (monitor, &mi)) {
    RECT ov_rc = compute_overview_hwnd_rect (mi.rcMonitor,
                                             resolve_panel_inset ());
    gtk_window_set_default_size (
        GTK_WINDOW (m_window),
        std::max<int> (ov_rc.right - ov_rc.left, 1),
        std::max<int> (ov_rc.bottom - ov_rc.top, 1));
  }

  gtk_widget_add_css_class (m_window, "winome-overview");
  install_bundled_fonts (m_window);

  m_root = gtk_fixed_new ();
  gtk_widget_set_focusable (m_root, TRUE);
  gtk_widget_set_focus_on_click (m_root, FALSE);
  gtk_window_set_child (GTK_WINDOW (m_window), m_root);

  m_focus_sink = gtk_drawing_area_new ();
  gtk_widget_set_size_request (m_focus_sink, 0, 0);
  gtk_widget_set_focusable (m_focus_sink, FALSE);
  gtk_widget_set_can_target (m_focus_sink, FALSE);
  gtk_fixed_put (GTK_FIXED (m_root), m_focus_sink, 0, 0);

  m_search = gtk_entry_new ();
  gtk_widget_add_css_class (m_search, "search-entry");
  gtk_widget_add_css_class (m_search, "search-dormant");
  gtk_entry_set_icon_from_icon_name (GTK_ENTRY (m_search),
                                     GTK_ENTRY_ICON_PRIMARY,
                                     "edit-find-symbolic");
  winome::i18n_bind_entry_placeholder (
      m_search, "Type to search", "输入以搜索");
  GtkGesture *search_press = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (search_press), 0);
  gtk_event_controller_set_propagation_phase (
      GTK_EVENT_CONTROLLER (search_press), GTK_PHASE_CAPTURE);
  g_signal_connect (
      search_press, "pressed",
      G_CALLBACK (+[] (GtkGestureClick *g, int n_press G_GNUC_UNUSED,
                       double x G_GNUC_UNUSED, double y G_GNUC_UNUSED,
                       gpointer ud) {
        auto *self = static_cast<OverviewView *> (ud);
        self->set_search_dormant (false);
        const gint64 now_us = g_get_monotonic_time ();
        const bool recent_touch =
            (g_last_touch_input_us > 0 &&
             (now_us - g_last_touch_input_us) < 1500000);
        const bool is_touch =
            winome::is_gesture_touch_input (GTK_GESTURE (g)) || recent_touch;
        if (is_touch) {
          self->focus_overview_for_search ();
          invoke_native_touch_keyboard_best_effort ();
        }
      }),
      this);
  gtk_widget_add_controller (m_search, GTK_EVENT_CONTROLLER (search_press));
  if (GtkEditable *delegate = gtk_editable_get_delegate (GTK_EDITABLE (m_search))) {
    g_signal_connect (
        delegate, "preedit-changed",
        G_CALLBACK (+[] (GtkText *t G_GNUC_UNUSED, const char *preedit,
                         gpointer ud) {
          auto *self = static_cast<OverviewView *> (ud);
          const bool active = (preedit != nullptr && preedit[0] != '\0');
          if (active == self->m_search_preedit_active)
            return;
          self->m_search_preedit_active = active;
          if (active) {
            self->set_search_dormant (false);
            if (self->m_folder_dialog_open && self->m_app_grid != nullptr)
              app_grid_close_open_folder (self->m_app_grid);
          }
        }),
        this);
  }
  g_signal_connect (m_search, "changed", G_CALLBACK (on_search_changed_cb), this);
  g_signal_connect (m_search, "icon-press", G_CALLBACK (on_search_icon_press_cb), this);
  g_signal_connect (m_search, "activate", G_CALLBACK (on_search_activate_cb), this);
#if GTK_CHECK_VERSION (4, 24, 0)
  gtk_editable_set_input_interceptor (GTK_EDITABLE (m_search), m_window);
  g_signal_connect (
      m_search, "input-intercepted",
      G_CALLBACK (+[] (GtkEditable *editable G_GNUC_UNUSED, gpointer ud) {
        auto *self = static_cast<OverviewView *> (ud);
        if (self->m_placed && self->m_target_state != ControlsState::HIDDEN &&
            !self->has_visible_overview_popover ()) {
          g_print ("[ov-key] input_intercepted state=%d fg_ok=%d\n",
                   static_cast<int> (self->m_target_state),
                   GetForegroundWindow () == self->m_hwnd ? 1 : 0);
          self->focus_overview_for_search ();
        }
      }),
      this);
#endif
  m_search_scale_bin = winome_ui_scale_bin_new (m_search);
  gtk_fixed_put (GTK_FIXED (m_root), m_search_scale_bin, 0, 0);

  OverviewSearchCallbacks search_cbs{};
  search_cbs.on_close_overview = on_search_view_close_cb;
  search_cbs.on_activate_window = on_search_view_activate_cb;
  search_cbs.get_open_windows = on_search_view_get_windows_cb;
  search_cbs.on_open_settings = on_search_view_open_settings_cb;
  search_cbs.on_pins_changed = on_app_grid_pins_changed_cb;
  search_cbs.on_app_drop = on_app_grid_dash_drop_cb;
  search_cbs.user_data = this;
  m_search_view = overview_search_view_new (search_cbs);
  gtk_widget_set_visible (m_search_view, FALSE);
  m_search_view_scale_bin = winome_ui_scale_bin_new (m_search_view);
  gtk_widget_set_opacity (m_search_view_scale_bin, 0.0);
  gtk_fixed_put (GTK_FIXED (m_root), m_search_view_scale_bin, 0, 0);
  gtk_widget_set_visible (m_search_view_scale_bin, FALSE);

  m_app_grid = app_grid_new (on_app_grid_launch_done_cb,
                             on_app_grid_pins_changed_cb, this);
  app_grid_set_folder_toggled_cb (m_app_grid, on_app_grid_folder_toggled_cb, this);
  app_grid_set_dash_drop_cb (m_app_grid, on_app_grid_dash_drop_cb, this);
  app_grid_set_drag_overlay_root (m_app_grid, m_root);
  app_grid_set_menu_closed_cb (
      m_app_grid,
      +[] (void *ud) {
        auto *self = static_cast<OverviewView *> (ud);
        if (self != nullptr && self->is_open ())
          self->restore_focus_if_active ();
      },
      this);
  m_app_grid_clip = app_grid_clip_new (
      m_app_grid, this,
      AppGridClipCallbacks{
          [] (void *o) -> bool {
            return app_grid_clip_can_capture (static_cast<OverviewView *> (o));
          },
          [] (void *o) -> bool {
            return app_grid_clip_owner_unobstructed (
                static_cast<OverviewView *> (o));
          },
          [] (void *o) {
            app_grid_clip_on_page0_captured (static_cast<OverviewView *> (o));
          },
      });
  gtk_fixed_put (GTK_FIXED (m_root), m_app_grid_clip, 0, 0);
  sync_app_grid_visible (false);

  m_dash = overview_dash_new (m_root);
  overview_dash_set_show_apps_cb (m_dash, on_dash_show_apps_clicked_cb, this);
  overview_dash_set_changed_cb (m_dash, on_dash_changed_cb, this);
  overview_dash_set_workspace_drop_cb (m_dash, on_dash_workspace_drop_cb, this);
  overview_dash_set_label_host_cb (
      m_dash,
      +[] (const char *text, double root_cx, double root_tile_top, void *ud) {
        dash_label_show_for_view (static_cast<OverviewView *> (ud), text,
                                  root_cx, root_tile_top);
      },
      +[] (void *ud) {
        if (g_dash_label_owner_view == static_cast<OverviewView *> (ud))
          dash_label_hide ();
      },
      this);
  m_dash_scale_bin = winome_ui_scale_bin_new (m_dash);
  gtk_fixed_put (GTK_FIXED (m_root), m_dash_scale_bin, 0, 0);

  m_thumbs = overview_thumbs_new ();
  overview_thumbs_set_click_cb (m_thumbs, on_thumb_clicked_cb, this);
  overview_thumbs_set_manage_cbs (m_thumbs, on_thumb_add_desktop_cb,
                                  on_thumb_remove_desktop_cb, this);
  overview_thumbs_set_size_changed_cb (m_thumbs, on_thumbs_size_changed_cb,
                                       this);
  gtk_fixed_put (GTK_FIXED (m_root), m_thumbs, 0, 0);
  gtk_widget_set_visible (m_thumbs, FALSE);

  // Z-order matches upstream ControlsManager.add_child():
  // [search, search_view, app_grid_clip, dash, thumbs, ws_bg] so ws_bg
  // always paints ABOVE thumbs during open/close transitions!
  m_ws_bg = (GtkWidget *)g_object_new (winome_workspace_bg_get_type (), nullptr);
  WINOME_WORKSPACE_BG (m_ws_bg)->owner = this;
  gtk_widget_set_can_target (m_ws_bg, FALSE);
  gtk_fixed_put (GTK_FIXED (m_root), m_ws_bg, 0, 0);
}

void OverviewView::init_input_controllers (void)
{
  g_signal_connect (m_window, "realize", G_CALLBACK (on_realize_cb), this);
  g_signal_connect (m_window, "map", G_CALLBACK (on_overview_map_cb), this);

  GtkEventController *motion = gtk_event_controller_motion_new ();
  g_signal_connect (motion, "enter", G_CALLBACK (on_root_motion_cb), this);
  g_signal_connect (motion, "motion", G_CALLBACK (on_root_motion_cb), this);
  g_signal_connect (motion, "leave", G_CALLBACK (on_root_motion_leave_cb), this);
  gtk_widget_add_controller (m_root, GTK_EVENT_CONTROLLER (motion));

  g_signal_connect (
      m_window, "notify::is-active",
      G_CALLBACK (+[] (GtkWindow *win, GParamSpec *pspec G_GNUC_UNUSED,
                       gpointer ud) {
        auto *self = static_cast<OverviewView *> (ud);
        if (gtk_window_is_active (win)) {
          g_focused_view = self;
          g_atomic_can_shift_app_grid.store (
              self->m_target_state == ControlsState::WINDOW_PICKER,
              std::memory_order_release);
        }
        if (!perf_is_shell_animating ())
          restack_locked ();
        if (gtk_window_is_active (win) && self->can_auto_focus_overview_search ())
          self->ensure_search_entry_focus ();
      }),
      this);

  GtkGesture *drag = gtk_gesture_drag_new ();
  m_drag_gesture = drag;
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (drag), GDK_BUTTON_PRIMARY);
  g_signal_connect (drag, "drag-begin", G_CALLBACK (on_drag_begin_cb), this);
  g_signal_connect (drag, "drag-update", G_CALLBACK (on_drag_update_cb), this);
  g_signal_connect (drag, "drag-end", G_CALLBACK (on_drag_end_cb), this);
  g_signal_connect (drag, "cancel", G_CALLBACK (on_drag_cancel_cb), this);
  gtk_widget_add_controller (m_window, GTK_EVENT_CONTROLLER (drag));

  // Unified GTK_PHASE_CAPTURE touch & blank-workspace swipe controller:
  // intercepts GDK_TOUCH_* (1-finger & 2-finger) and touch-promoted pointer
  // swipes BEFORE GtkGestureClick or App Grid's tile drag can hijack them.
  GtkEventController *touch_capture = gtk_event_controller_legacy_new ();
  gtk_event_controller_set_propagation_phase (touch_capture,
                                              GTK_PHASE_CAPTURE);
  g_signal_connect (touch_capture, "event",
                    G_CALLBACK (on_overview_touch_capture_event), this);
  gtk_widget_add_controller (m_window, touch_capture);

  // Dismiss any open non-autohide overview popover (window HUD, Dash menu,
  // App Grid menu) on pointer press on m_window's own GdkSurface WITHOUT
  // swallowing the click, so right-clicking another window/app/Dash icon
  // closes the previous menu AND immediately triggers the new target in 1 click.
  GtkGesture *menu_dismiss_press = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (menu_dismiss_press), 0);
  gtk_event_controller_set_propagation_phase (
      GTK_EVENT_CONTROLLER (menu_dismiss_press), GTK_PHASE_CAPTURE);
  g_signal_connect (
      menu_dismiss_press, "pressed",
      G_CALLBACK (+[] (GtkGestureClick *g, int, double, double, gpointer ud) {
        auto *self = static_cast<OverviewView *> (ud);
        if (self == nullptr || self->m_window == nullptr)
          return;
        GdkEvent *ev = gtk_event_controller_get_current_event (
            GTK_EVENT_CONTROLLER (g));
        GdkSurface *ev_surf =
            ev != nullptr ? gdk_event_get_surface (ev) : nullptr;
        GdkSurface *win_surf =
            gtk_native_get_surface (GTK_NATIVE (self->m_window));
        if (ev_surf != nullptr && win_surf != nullptr && ev_surf != win_surf)
          return;
        if (self->m_wmptr_synth_drag)
          return;
        const bool from_wmptr_lp =
            self->m_wmptr_lp_menu_opened ||
            (self->m_wmptr_lp_up_us > 0 &&
             (g_get_monotonic_time () - self->m_wmptr_lp_up_us) < 300000);
        if (from_wmptr_lp) {
          const bool is_touch_ev =
              (ev != nullptr &&
               (gdk_event_get_pointer_emulated (ev) ||
                gdk_event_get_event_type (ev) == GDK_TOUCH_BEGIN));
          if (is_touch_ev)
            return;
        }
        self->m_wmptr_lp_up_us = 0;
        bool closed_any = false;
        if (self->m_window_menu_popover != nullptr) {
          self->close_window_slot_context_menu ();
          closed_any = true;
        }
        if (self->m_dash != nullptr &&
            overview_dash_has_open_menu (self->m_dash)) {
          overview_dash_close_menu (self->m_dash);
          closed_any = true;
        }
        if (self->m_app_grid != nullptr &&
            app_grid_has_open_menu (self->m_app_grid)) {
          app_grid_close_menu (self->m_app_grid);
          closed_any = true;
        }
        self->m_dismissed_menu_on_press = closed_any;
        // Match upstream GNOME AppFolderDialog GrabHelper: clicking anywhere
        // outside the open folder dialog immediately dismisses it on the
        // FIRST press and swallows the matching release.
        if (self->m_folder_dialog_open && self->m_app_grid != nullptr) {
          self->m_dismissed_folder_on_press = true;
          self->m_click_has_press = false;
          app_grid_close_open_folder (self->m_app_grid);
        }
      }),
      this);
  gtk_widget_add_controller (m_window,
                             GTK_EVENT_CONTROLLER (menu_dismiss_press));

  GtkGesture *click = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (click), 0);
  g_signal_connect (click, "released", G_CALLBACK (on_click_released_cb), this);
  gtk_widget_add_controller (m_window, GTK_EVENT_CONTROLLER (click));

  GtkEventController *keys = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (keys, GTK_PHASE_CAPTURE);
  g_signal_connect (keys, "key-pressed", G_CALLBACK (on_overview_key_pressed_cb), this);
  gtk_widget_add_controller (m_window, keys);

  GtkEventController *ws_scroll = gtk_event_controller_scroll_new (
      GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
  g_signal_connect (ws_scroll, "scroll", G_CALLBACK (on_overview_scroll_cb), this);
  gtk_widget_add_controller (m_window, ws_scroll);
}

void OverviewView::init_window_lifecycle_signals (void)
{
  // All 1-finger touch swipes are handled by touch_capture (GTK_PHASE_CAPTURE)
  // and all 2+ finger touch gestures are handled by Win32 WM_POINTER* with
  // multi-touch lock suppression, so no competing GtkGestureSwipe is needed.

  g_signal_connect (
      m_window, "close-request",
      G_CALLBACK (+[] (GtkWindow *w G_GNUC_UNUSED, gpointer ud) -> gboolean {
        static_cast<OverviewView *> (ud)->dismiss ("close-request");
        return TRUE;
      }),
      this);
  g_signal_connect (
      m_window, "unrealize",
      G_CALLBACK (+[] (GtkWidget *w G_GNUC_UNUSED, gpointer ud) {
        auto *self = static_cast<OverviewView *> (ud);
        self->clear_pending_dwm_frame ();
        self->disconnect_after_paint_hook ();
        unsubclass_overview_hwnd (self);
        self->m_overview_surface_hooked = false;
      }),
      this);
  g_signal_connect (
      m_window, "destroy",
      G_CALLBACK (+[] (GtkWidget *w, gpointer ud) {
        static_cast<OverviewView *> (ud)->cleanup_on_destroy (w);
      }),
      this);
}

void OverviewView::init_for_monitor (HMONITOR monitor)
{
  init_window_and_widgets (monitor);
  init_input_controllers ();
  init_window_lifecycle_signals ();
}

bool OverviewView::start_deferred_open_animation (bool skip_restack)
{
  if (!m_pending_reveal) {
    if (m_cloaked_for_open && is_open ())
      arm_uncloak_after_paint ();
    return false;
  }
  m_pending_reveal = false;
  if (m_window == nullptr || !gtk_widget_get_visible (m_window) || !m_placed)
    return false;
  // Acquire Win32 foreground & GTK active state BEFORE Frame 0 starts so
  // cross-process SetForegroundWindow + fullscreen DirectFlip exit + CSS
  // :backdrop invalidation never stall between Frame 0 and Frame 1.
  HMONITOR monitor = resolve_monitor ();
  if (m_want_focus_on_open &&
      winome_shell_panel_top_popover_hwnd_for_monitor (monitor) == nullptr) {
    focus_overview_window (false);
  }
  if (m_cloaked_for_open && m_pending_show_state != ControlsState::HIDDEN) {
    m_opening_in_progress = false;
    m_target_state = m_pending_show_state;
    m_app_grid_mode = (m_pending_show_state == ControlsState::APP_GRID);
    m_pending_open_state = m_pending_show_state;
    m_start_anim_on_uncloak = true;
    apply_ws_boxes (m_ws_full_boxes, true);
    if (!skip_restack)
      restack_locked ();
    if (m_want_focus_on_open && can_auto_focus_overview_search () &&
        GetForegroundWindow () == m_hwnd) {
      ensure_search_entry_focus ();
    }
    arm_uncloak_after_paint ();
    return false;
  }
  start_state_transition (m_pending_show_state, kOpenMs, skip_restack);
  apply_pending_open_ws_delta_if_any ();
  ensure_overview_visible_on_active_desktop (m_desktop_active);
  if (m_want_focus_on_open && can_auto_focus_overview_search ()) {
    if (GetForegroundWindow () == m_hwnd)
      ensure_search_entry_focus ();
    else
      schedule_focus_verify ();
  }
  return true;
}

void OverviewView::show_view (bool shift_to_grid, bool take_focus, bool defer_reveal, const SharedOpenSnapshot *shared_snap)
{
  if (m_window == nullptr)
    return;

  m_gl_backing_sanitized = false;
  m_pending_finish_hide = false;
  cancel_finish_hide_backstop ();
  const bool opening_from_hidden =
      !gtk_widget_get_visible (m_window) ||
      m_target_state == ControlsState::HIDDEN;
  if (opening_from_hidden) {
    set_anim_high_res_timer (true);
    cancel_post_hide_activate_verify ();
    overview_set_pending_activate_hwnd (nullptr);
    m_pending_post_anim_rebuild = false;
    m_pending_post_drag_rebuild = false;
    m_peek_monitor = nullptr;
    m_peek_ws_index = 0;
  }
  m_open_perf_pending = opening_from_hidden;
  m_open_perf_show_us = opening_from_hidden ? g_get_monotonic_time () : 0;
  m_open_perf_trans_us = 0;
  m_open_perf_tick0_enter_us = 0;
  m_open_perf_tick0_exit_us = 0;
  m_open_perf_paint0_us = 0;
  m_open_perf_tick1_enter_us = 0;

  m_want_focus_on_open = take_focus;
  if (take_focus) {
    g_focused_view = this;
    g_requested_monitor.store (m_monitor, std::memory_order_release);
  }

  if (g_prewarm_timer != 0) {
    g_source_remove (g_prewarm_timer);
    g_prewarm_timer = 0;
  }
  cancel_focus_verify ();
  cancel_settle_hover ();
  cancel_post_hide_workarea ();
  cancel_delayed_rebuild ();

  cancel_search_fade ();
  m_search_fade_cur = 0.0;
  m_search_fade_from = 0.0;
  m_search_fade_to = 0.0;
  m_search_preedit_active = false;
  if (m_search != nullptr) {
    if (gtk_widget_get_realized (m_search))
      gtk_entry_reset_im_context (GTK_ENTRY (m_search));
    const char *cur_text = gtk_editable_get_text (GTK_EDITABLE (m_search));
    if (!m_search_query.empty () || !m_search_raw_text.empty () ||
        (cur_text != nullptr && cur_text[0] != '\0')) {
      gtk_editable_set_text (GTK_EDITABLE (m_search), "");
      m_search_query.clear ();
      m_search_raw_text.clear ();
      gtk_entry_set_icon_from_icon_name (GTK_ENTRY (m_search),
                                         GTK_ENTRY_ICON_SECONDARY, nullptr);
    }
    gtk_widget_remove_css_class (m_search, "search-active");
    set_search_dormant (true);
    cancel_tween (m_search, TweenTarget::Kind::opacity);
    gtk_widget_set_opacity (m_search, 1.0);
    gtk_widget_set_can_target (m_search, TRUE);
  }
  close_window_slot_context_menu ();
  if (m_dash != nullptr) {
    if (opening_from_hidden)
      overview_dash_snap_animations (m_dash);
    cancel_tween (m_dash, TweenTarget::Kind::opacity);
    gtk_widget_set_opacity (m_dash, 1.0);
    gtk_widget_set_can_target (m_dash, TRUE);
  }
  if (m_app_grid != nullptr)
    app_grid_close_open_folder (m_app_grid, true);
  m_search_mode = false;
  m_folder_dialog_open = false;
  if (m_search_view != nullptr) {
    overview_search_view_reset (m_search_view);
    gtk_widget_set_opacity (m_search_view,
                            m_search_view_scale_bin != nullptr ? 1.0 : 0.0);
    gtk_widget_set_visible (m_search_view, FALSE);
  }
  if (m_search_view_scale_bin != nullptr) {
    gtk_widget_set_opacity (m_search_view_scale_bin, 0.0);
    gtk_widget_set_visible (m_search_view_scale_bin, FALSE);
  }
  if (m_ws_bg != nullptr || is_dcomp_wallpaper_active ())
    set_ws_bg_opacity (1.0);
  if (m_app_grid_clip != nullptr)
    gtk_widget_set_opacity (m_app_grid_clip, 1.0);

  m_pending_show_state = shift_to_grid ? ControlsState::APP_GRID
                                       : ControlsState::WINDOW_PICKER;
  if (take_focus) {
    g_atomic_can_shift_app_grid.store (!shift_to_grid,
                                       std::memory_order_release);
  }

  if (!gtk_widget_get_visible (m_window)) {
    // Pre-realize, position onto target monitor rect, and DWM-cloak BEFORE
    // mapping so DWM never displays a bare wallpaper frame above real desktop
    // windows before DWM thumbnails are registered at their exact t=0 rects.
    MONITORINFO mi{};
    mi.cbSize = sizeof (mi);
    if (m_monitor != nullptr && GetMonitorInfoW (m_monitor, &mi)) {
      if (!gtk_widget_get_realized (m_window)) {
        gtk_widget_realize (m_window);
        winome::sanitize_gdk_gl_backing_windows ();
      }
      GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (m_window));
      HWND h = surf != nullptr
                   ? static_cast<HWND> (gdk_win32_surface_get_handle (surf))
                   : nullptr;
      if (h != nullptr) {
        if (m_hwnd != h)
          disable_win_edge_gestures_for_hwnd (h);
        m_hwnd = h;
        if (HWND dh = dcomp_hwnd ())
          set_hwnd_cloaked (dh, true);
        if (HWND lh = live_wp_hwnd ())
          set_hwnd_cloaked (lh, true);
        set_hwnd_cloaked (h, true);
        m_cloaked_for_open = true;
        m_gl_backing_sanitized = false;
        const int panel_h = resolve_panel_inset ();
        m_panel_height = panel_h;
        const RECT ov_rc = compute_overview_hwnd_rect (mi.rcMonitor, panel_h);
        m_want_hwnd_rect = ov_rc;
        HWND low = lowest_dcomp_overlay_hwnd ();
        HWND pre_after = (low != nullptr) ? low : HWND_TOPMOST;
        SetWindowPos (h, pre_after, ov_rc.left, ov_rc.top,
                      ov_rc.right - ov_rc.left, ov_rc.bottom - ov_rc.top,
                      SWP_NOACTIVATE | SWP_NOOWNERZORDER);
      }
    }
    cancel_pending_place_idles ();
    m_placed = false;
    m_pending_reveal = false;
    m_target_state = ControlsState::HIDDEN;
    m_app_grid_mode = false;
    g_print ("[ov] show mon=%p focus=%d\n", static_cast<void *> (m_monitor),
             take_focus ? 1 : 0);
    const gint64 sh_t0 = g_get_monotonic_time ();
    gtk_widget_set_visible (m_window, TRUE);
    winome::sanitize_gdk_gl_backing_windows ();
    const gint64 sh_t1 = g_get_monotonic_time ();
    m_opening_in_progress = true;
    // Skip redundant synchronous EnumWindows + OpenProcess fullscreen scan on
    // normal desktop opens when the panel is already visible (#68).
    if (!defer_reveal && winome::panel_hidden_for_monitor (m_monitor))
      winome::evaluate_fullscreen_state ();
    const gint64 sh_t2 = g_get_monotonic_time ();
    if (!m_placed)
      place_overview_locked (true, 0, shared_snap, defer_reveal);
    const gint64 sh_t3 = g_get_monotonic_time ();
    if ((sh_t3 - sh_t0) >= 35000) {
      g_print ("[ov-open-prof] total=%.1fms vis=%.1fms fs=%.1fms place=%.1fms\n",
               (sh_t3 - sh_t0) / 1000.0, (sh_t1 - sh_t0) / 1000.0,
               (sh_t2 - sh_t1) / 1000.0, (sh_t3 - sh_t2) / 1000.0);
    }
    if (m_placed) {
      cancel_pending_place_idles ();
    } else {
      // Stay DWM-cloaked until overview_place_opening_idle_cb places and
      // paints Frame 0; uncloaking before placement flashes a black backdrop
      // behind desktop/thumbnail content.
      if (m_place_opening_source == 0) {
        m_place_opening_source = g_idle_add_full (
            G_PRIORITY_HIGH_IDLE, overview_place_opening_idle_cb, this, nullptr);
      }
    }
  } else if (m_placed && m_target_state == ControlsState::HIDDEN) {
    // Re-entering Overview mid-close (e.g. right after launching an app from
    // Overview): reverse the close animation cleanly and let the live window
    // watcher reconcile once the animation settles (rebuilding ONLY if windows
    // actually changed, avoiding spurious rebuilds & drag-flush races).
    const int cur_ws = ws::active_for_monitor (resolve_monitor ());
    m_opening_in_progress = true;
    if (!defer_reveal) {
      if (winome::panel_hidden_for_monitor (m_monitor))
        winome::evaluate_fullscreen_state ();
      if (m_swipe_v_opening_scrub) {
        m_opening_in_progress = false;
        m_target_state = ControlsState::WINDOW_PICKER;
        m_app_grid_mode = false;
        apply_vertical_overview_progress (m_swipe_v_engine.progress ());
      } else {
        start_state_transition (m_pending_show_state, kOpenMs);
      }
      sync_live_window_watch (true);
      if (m_cloaked_for_open)
        arm_uncloak_after_paint ();
      if (cur_ws >= 0 && cur_ws != m_desktop_active) {
        m_pending_desktop_sync = true;
        m_pending_desktop_target = cur_ws;
      }
      ensure_overview_visible_on_active_desktop (cur_ws);
      schedule_vd_cloak_guard (60);
      if (take_focus &&
          winome_shell_panel_top_popover_hwnd_for_monitor (m_monitor) == nullptr) {
        focus_overview_window (false);
      }
      restack_locked ();
    } else {
      m_pending_reveal = true;
      if (cur_ws >= 0 && cur_ws != m_desktop_active) {
        m_pending_desktop_sync = true;
        m_pending_desktop_target = cur_ws;
      }
    }
  } else if (m_placed) {
    if (m_cloaked_for_open)
      arm_uncloak_after_paint ();
    ensure_overview_visible_on_active_desktop (-1);
    schedule_vd_cloak_guard (60);
    if (m_place_idle_source == 0 && !is_open_animating ()) {
      m_place_idle_source = g_idle_add_full (
          G_PRIORITY_HIGH_IDLE, overview_place_idle_cb, this, nullptr);
    }
    if (!defer_reveal && take_focus &&
        winome_shell_panel_top_popover_hwnd_for_monitor (m_monitor) == nullptr) {
      focus_overview_window (false);
    }
  }
}

void OverviewView::hide_view (bool skip_restack)
{
  g_print ("[ov] hide mon=%p\n", static_cast<void *> (m_monitor));
  const bool was_peeking =
      is_remote_peek_active () || m_swipe_peek_active ||
      m_peek_snap_source != 0 || !m_peek_leaving.empty () ||
      !m_ws_peek_out_cur.empty ();
  cancel_active_swipes ();
  cancel_touch_long_press ();
  cancel_pending_place_idles ();
  cancel_delayed_rebuild ();
  m_wmptr_lp_menu_opened = false;
  m_last_thumbs_indicator_pos = -1.0;
  m_opening_in_progress = false;
  m_pending_post_anim_rebuild = false;
  m_pending_post_drag_rebuild = false;
  m_peek_monitor = nullptr;
  m_peek_ws_index = 0;
  m_pending_peek_slide_dir = 0;
  if (!was_peeking)
    clear_peek_leaving ();
  m_pending_open_ws_delta = 0;
  flush_pending_ws_commit (false, nullptr);
  m_overview_painted_for_open = false;
  if (g_focused_view == this) {
    g_atomic_can_shift_app_grid.store (false, std::memory_order_release);
    g_pending_shift_app_grid.store (false, std::memory_order_release);
  }
  set_hover (-1, true, false);
  if (m_dash != nullptr)
    overview_dash_snap_animations (m_dash);
  if (m_app_grid != nullptr)
    app_grid_close_open_folder (m_app_grid, true);
  if (m_search_mode || m_search_fade_source != 0) {
    cancel_search_fade ();
    m_search_fade_cur = 0.0;
    m_search_mode = false;
    m_thumbs_cur_opacity = 0.0;
    if (m_thumbs != nullptr) {
      gtk_widget_set_opacity (m_thumbs, 0.0);
      gtk_widget_set_visible (m_thumbs, FALSE);
    }
    set_mini_opacity (0);
    if (m_search_view != nullptr) {
      overview_search_view_reset (m_search_view);
      gtk_widget_set_opacity (m_search_view,
                              m_search_view_scale_bin != nullptr ? 1.0 : 0.0);
      gtk_widget_set_visible (m_search_view, FALSE);
    }
    if (m_search_view_scale_bin != nullptr) {
      gtk_widget_set_opacity (m_search_view_scale_bin, 0.0);
      gtk_widget_set_visible (m_search_view_scale_bin, FALSE);
    }
    if (m_ws_bg != nullptr || is_dcomp_wallpaper_active ()) {
      set_ws_bg_opacity (1.0);
      set_ws_bg_visible (true);
    }
    if (m_app_grid_clip != nullptr)
      gtk_widget_set_opacity (m_app_grid_clip, 1.0);
  }
  if (m_window == nullptr || !gtk_widget_get_visible (m_window) || !m_placed ||
      m_cloaked_for_open) {
    finish_hide ();
    return;
  }
  if (was_peeking) {
    // Restore this monitor's own workspaces & slots before closing so closing
    // Overview while peeking another display never zooms the remote display's
    // windows full-screen onto this monitor.
    update_search_placeholder ();
    place_overview_locked (false, 0, nullptr, false, true);
  }
  start_state_transition (ControlsState::HIDDEN, kCloseMs, skip_restack);
}

void OverviewView::toggle_app_grid ()
{
  if (m_window == nullptr || !gtk_widget_get_visible (m_window) ||
      !overview_active ()) {
    return;
  }
  if (!m_placed || m_start_anim_on_uncloak) {
    m_pending_show_state =
        (m_pending_show_state == ControlsState::APP_GRID)
            ? ControlsState::WINDOW_PICKER
            : ControlsState::APP_GRID;
    m_pending_open_state = m_pending_show_state;
    if (g_focused_view == this) {
      g_atomic_can_shift_app_grid.store (
          m_pending_show_state == ControlsState::WINDOW_PICKER,
          std::memory_order_release);
    }
    return;
  }
  if (m_target_state == ControlsState::HIDDEN)
    return;
  if (m_search_mode && m_search != nullptr) {
    gtk_editable_set_text (GTK_EDITABLE (m_search), "");
    focus_overview_window (false);
    if (m_target_state == ControlsState::APP_GRID) {
      restack_locked ();
      return;
    }
    cancel_search_fade ();
    apply_search_fade_progress (0.0);
    if (m_search_view != nullptr)
      overview_search_view_reset (m_search_view);
  }
  if (m_app_grid != nullptr)
    app_grid_close_open_folder (m_app_grid, true);
  if (is_remote_peek_active () || m_swipe_peek_active ||
      m_peek_snap_source != 0 || !m_peek_leaving.empty ()) {
    m_swipe_peek_engine.reset ();
    m_swipe_peek_active = false;
    m_swipe_peek_building = false;
    m_swipe_peek_step = 0;
    stop_swipe_render_tick ();
    cancel_peek_snap (false);
    m_peek_monitor = nullptr;
    m_peek_ws_index = 0;
    m_pending_peek_slide_dir = 0;
    update_search_placeholder ();
    place_overview_locked (false, 0, nullptr, false, true);
  }
  ControlsState next = (m_target_state == ControlsState::APP_GRID)
                           ? ControlsState::WINDOW_PICKER
                           : ControlsState::APP_GRID;
  g_focused_view = this;
  start_state_transition (next, kOpenMs, true);
  if (winome_shell_panel_top_popover_hwnd_for_monitor (m_monitor) == nullptr &&
      (GetForegroundWindow () != m_hwnd ||
       !gtk_window_is_active (GTK_WINDOW (m_window)))) {
    focus_overview_window (false);
  }
  restack_locked ();
}

void OverviewView::restore_focus_if_active ()
{
  if (!overview_active () || !is_open () || m_folder_dialog_open ||
      winome_shell_panel_top_popover_hwnd_for_monitor (m_monitor) != nullptr ||
      winome::NativeTaskbar::is_tray_overflow_open () ||
      is_native_tray_or_menu_hwnd (GetForegroundWindow ())) {
    return;
  }
  focus_overview_window (!m_search_raw_text.empty () || m_search_preedit_active);
}

void OverviewView::close_window_slot_context_menu ()
{
  if (m_window_menu_popover != nullptr) {
    GtkWidget *pop = m_window_menu_popover;
    m_window_menu_popover = nullptr;
    safe_popdown_context_popover (pop);
  }
}

bool OverviewView::has_active_gtk_drag_moving () const
{
  return m_drag_active ||
         (m_app_grid != nullptr && app_grid_is_drag_active (m_app_grid)) ||
         (m_dash != nullptr && overview_dash_is_drag_active (m_dash));
}

bool OverviewView::has_pressed_gtk_drag () const
{
  return m_drag_slot >= 0 || m_drag_active ||
         (m_app_grid != nullptr &&
          app_grid_is_drag_pressed_or_active (m_app_grid)) ||
         (m_dash != nullptr &&
          overview_dash_is_drag_pressed_or_active (m_dash));
}

void OverviewView::reset_stalled_gtk_drags_preserving_menu ()
{
  if (!m_drag_active) {
    const gint64 saved_lp_us = m_drag_lp.menu_opened_us;
    reset_drag_state (false);
    if (m_drag_gesture != nullptr)
      gtk_event_controller_reset (GTK_EVENT_CONTROLLER (m_drag_gesture));
    m_drag_lp.menu_opened_us = saved_lp_us;
  }
  if (m_app_grid != nullptr)
    app_grid_reset_stalled_drag_gesture (m_app_grid);
  if (m_dash != nullptr)
    overview_dash_reset_stalled_drag_gesture (m_dash);
}

void OverviewView::on_desktop_changed (HMONITOR monitor, int count, int active_index)
{
  if (!is_open () || !overview_active ())
    return;
  const bool peeking_this_monitor =
      (is_remote_peek_active () &&
       (monitor == nullptr || monitor == m_peek_monitor));
  if (monitor != nullptr && monitor != resolve_monitor () &&
      !peeking_this_monitor) {
    return;
  }
  if (monitor == nullptr || monitor == resolve_monitor ()) {
    ensure_overview_visible_on_active_desktop (active_index);
    schedule_vd_cloak_guard (60);
  }
  if (!m_placed || m_in_place_overview)
    return;
  if (winome::should_defer_overview_rebuild_for_drag (m_drag_active, m_drag_slot)) {
    m_pending_post_drag_rebuild = true;
    return;
  }
  if (peeking_this_monitor && monitor != resolve_monitor ()) {
    const int clamped_ws =
        (active_index >= 0)
            ? std::clamp (active_index, 0, std::max (count - 1, 0))
            : std::clamp (m_peek_ws_index, 0, std::max (count - 1, 0));
    const bool count_changed = (count != (int)m_desktops.size ());
    const bool active_changed = (clamped_ws != m_peek_ws_index);
    if (!count_changed && !active_changed)
      return;
    m_peek_ws_index = clamped_ws;
    if (!count_changed && active_changed && m_anim.source == 0) {
      switch_workspace_animated (clamped_ws, false, count);
    } else {
      rebuild_now ();
    }
    start_workspace_wallpapers_refresh_async (false, true);
    return;
  }
  const bool count_changed = (count != (int)m_desktops.size ());
  const bool active_changed =
      (active_index >= 0 && active_index != m_desktop_active);
  if (!count_changed && !active_changed)
    return;
  if (!count_changed && active_changed) {
    const gint64 now_us = g_get_monotonic_time ();
    if (m_ws_commit_timer != 0 || now_us < m_ws_commit_burst_until_us ||
        should_ignore_stale_desktop_echo (
            active_index, m_last_internal_switch_from,
            m_last_internal_switch_to,
            now_us - m_last_internal_switch_us)) {
      return;
    }
  }
  if (m_anim.source != 0 && count_changed) {
    m_pending_desktop_sync = true;
    m_pending_desktop_target = active_changed ? active_index : -1;
    return;
  }
  if (active_changed) {
    g_print ("[ov] mon=%p desktop changed %d -> %d (count=%d, external)\n",
             static_cast<void *> (m_monitor), m_desktop_active, active_index, count);
    switch_workspace_animated (active_index, false, count);
  } else {
    g_print ("[ov] mon=%p desktop count changed %zu -> %d (external)\n",
             static_cast<void *> (m_monitor), m_desktops.size (), count);
    rebuild_now ();
  }
  start_workspace_wallpapers_refresh_async (false, true);
}

void OverviewView::reposition_view ()
{
  if (m_window == nullptr)
    return;
  if (!gtk_widget_get_visible (m_window)) {
    // Keep hidden Overview views synchronized with live monitor DPI/rect so
    // the very first frame after a monitor hot-unplug never flashes stale scale.
    HMONITOR mon = (m_monitor != nullptr) ? m_monitor : resolve_monitor ();
    if (mon != nullptr) {
      if (m_dash_scale_bin != nullptr)
        winome::winome_ui_scale_bin_sync_for_monitor (m_dash_scale_bin, mon);
      if (m_search_scale_bin != nullptr)
        winome::winome_ui_scale_bin_sync_for_monitor (m_search_scale_bin, mon);
      if (m_search_view_scale_bin != nullptr) {
        winome::winome_ui_scale_bin_sync_for_monitor (m_search_view_scale_bin,
                                                      mon);
      }
      MONITORINFO mi{};
      mi.cbSize = sizeof (mi);
      if (GetMonitorInfoW (mon, &mi)) {
        const int panel_h = resolve_panel_inset ();
        m_panel_height = panel_h;
        m_want_hwnd_rect = compute_overview_hwnd_rect (mi.rcMonitor, panel_h);
      }
    }
    return;
  }
  if (!m_placed) {
    if (!overview_active ())
      finish_hide ();
    return;
  }
  if (m_target_state == ControlsState::HIDDEN) {
    finish_hide ();
    return;
  }
  if (winome::should_defer_overview_rebuild_for_drag (m_drag_active, m_drag_slot)) {
    m_pending_post_drag_rebuild = true;
    return;
  }
  place_overview_locked (false);
}

void OverviewView::cleanup_on_destroy (GtkWidget *w)
{
  // GTK4 disposes and frees all child widgets BEFORE emitting "destroy" on
  // the parent GtkWindow. Null out every child widget pointer immediately
  // BEFORE calling destroy_previews() -> reset_drag_state() ->
  // update_search_placeholder() so we never dereference freed child memory
  // (SIGSEGV on monitor disconnect / sleep-wake overview teardown).
  m_root = nullptr;
  m_focus_sink = nullptr;
  m_search = nullptr;
  m_search_scale_bin = nullptr;
  m_search_view = nullptr;
  m_search_view_scale_bin = nullptr;
  m_window_menu_popover = nullptr;
  m_ws_bg = nullptr;
  m_app_grid_clip = nullptr;
  m_app_grid = nullptr;
  m_dash = nullptr;
  m_dash_scale_bin = nullptr;
  m_thumbs = nullptr;

  m_pending_reveal = false;
  m_opening_in_progress = false;
  m_start_anim_on_uncloak = false;
  m_pending_finish_hide = false;
  cancel_finish_hide_backstop ();
  m_overview_painted_for_open = false;
  m_uncloak_on_after_paint = false;
  invalidate_thumbs_gpu_snapshot ();
  m_dcomp_app_grid_active = false;
  m_clear_dcomp_app_grid_on_after_paint = false;
  m_dcomp_thumbs_active = false;
  m_clear_dcomp_thumbs_on_after_paint = false;
  cancel_uncloak_fallback ();
  cancel_vd_cloak_guard ();
  cancel_ws_commit ();
  cancel_post_switch_prune ();
  reset_touch_tracking_state (true);
  m_pending_open_ws_delta = 0;
  m_ws_scroll_accum = 0.0;
  m_thumbs_zorder_dirty = false;
  uncloak_if_needed ();
  clear_pending_dwm_frame ();
  disconnect_after_paint_hook ();
  unsubclass_overview_hwnd (this);
  m_overview_surface_hooked = false;
  cancel_pending_place_idles ();
  cancel_delayed_rebuild ();
  m_last_stubborn_close_hwnd = nullptr;
  m_last_stubborn_close_us = 0;
  cancel_hover_idle ();
  cancel_focus_verify ();
  cancel_settle_hover ();

  m_drag_lp.cancel_timer ();
  cancel_touch_long_press ();
  m_wmptr_lp_menu_opened = false;
  m_wmptr_lp_up_us = 0;
  if (m_drag_tick_source != 0 && w != nullptr) {
    gtk_widget_remove_tick_callback (w, m_drag_tick_source);
    m_drag_tick_source = 0;
  }
  if (m_drag_snapback_source != 0 && w != nullptr) {
    gtk_widget_remove_tick_callback (w, m_drag_snapback_source);
    m_drag_snapback_source = 0;
  }
  if (m_drag_ws_shrink_source != 0 && w != nullptr) {
    gtk_widget_remove_tick_callback (w, m_drag_ws_shrink_source);
    m_drag_ws_shrink_source = 0;
  }
  if (m_scale_anim_source != 0 && w != nullptr) {
    gtk_widget_remove_tick_callback (w, m_scale_anim_source);
    m_scale_anim_source = 0;
  }
  m_scale_anims.clear ();
  if (m_search_plugin_debounce != 0) {
    g_source_remove (m_search_plugin_debounce);
    m_search_plugin_debounce = 0;
  }
  if (m_search_fade_source != 0 && w != nullptr) {
    gtk_widget_remove_tick_callback (w, m_search_fade_source);
    m_search_fade_source = 0;
  }
  if (m_anim.source != 0 && w != nullptr) {
    gtk_widget_remove_tick_callback (w, m_anim.source);
    m_anim.source = 0;
  }
  m_anim.started = false;
  m_anim.use_spring = false;
  m_anim.spring.reset ();
  switch_cancel ();
  destroy_previews ();
  destroy_mini_previews ();
  if (m_dcomp_layer)
    m_dcomp_layer.reset ();
  if (g_chrome_owner_view == this) {
    overlay_hide_all ();
    g_chrome_owner_view = nullptr;
  }
  if (g_focused_view == this)
    g_focused_view = find_any_open_view (this);
  winome_shell_panel_set_overview_progress_for_monitor (m_monitor, 0.0);
  winome_shell_panel_set_workspace_scroll_for_monitor (m_monitor, -1, -1.0);

  m_window = nullptr;
  m_hwnd = nullptr;
  m_placed = false;
  m_target_state = ControlsState::HIDDEN;
  sync_live_window_watch ();
}

void OverviewView::destroy_view ()
{
  // Detach frame-clock hook, input interceptor, and custom widget back-pointers
  // WHILE child widgets are still alive, before gtk_window_destroy() frees
  // the child widget tree.
  disconnect_after_paint_hook ();
#if GTK_CHECK_VERSION (4, 24, 0)
  if (m_search != nullptr && GTK_IS_EDITABLE (m_search))
    gtk_editable_set_input_interceptor (GTK_EDITABLE (m_search), nullptr);
#endif
  if (m_ws_bg != nullptr)
    WINOME_WORKSPACE_BG (m_ws_bg)->owner = nullptr;
  if (m_app_grid_clip != nullptr)
    app_grid_clip_clear_owner (m_app_grid_clip);
  m_root = nullptr;
  m_focus_sink = nullptr;
  m_search = nullptr;
  m_search_scale_bin = nullptr;
  m_search_view = nullptr;
  m_search_view_scale_bin = nullptr;
  m_window_menu_popover = nullptr;
  m_ws_bg = nullptr;
  m_app_grid_clip = nullptr;
  m_app_grid = nullptr;
  m_dash = nullptr;
  m_dash_scale_bin = nullptr;
  m_thumbs = nullptr;

  GtkWidget *win = m_window;
  if (win != nullptr) {
    gtk_window_destroy (GTK_WINDOW (win));
  } else {
    cleanup_on_destroy (nullptr);
  }
}



}  // namespace ov_detail
}  // namespace winome
