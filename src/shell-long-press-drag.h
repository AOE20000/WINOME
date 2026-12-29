// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Unified Long-Press -> Context Menu -> Continue-Dragging state machine
// shared across App Grid tiles, App Folder tiles, Overview Dash icons/pill,
// and Overview window thumbnail slots (both mouse and touch input).

#pragma once

#include "anim-driver.h"

#include <cmath>
#include <cstdint>

namespace winome {

// Post-long-press release click-suppression window (600 ms): prevents a finger
// lift or trailing pointer release right after the long-press context menu
// opens from accidentally activating the underlying tile or window.
inline constexpr int64_t kLongPressReleaseSuppressUs = 600000;

enum class LongPressDragDecision {
  Pending = 0,
  CancelPress,
  StartDrag,
};

// Pure motion classifier for drag-capable items that require long-press before
// starting a touch drag (Folder tiles, Dash tiles; App Grid main tiles layer
// horizontal PageSwipe on top via classify_app_grid_tile_motion).
inline LongPressDragDecision
classify_long_press_drag_motion (bool is_touch,
                                 bool long_press_armed,
                                 double dx,
                                 double dy,
                                 double threshold_px)
{
  if (std::hypot (dx, dy) < threshold_px)
    return LongPressDragDecision::Pending;
  if (is_touch && !long_press_armed)
    return LongPressDragDecision::CancelPress;
  return LongPressDragDecision::StartDrag;
}

// Per-gesture long-press hold / context-menu / drag-handoff tracker.
// Pure state transitions work without a GTK main loop (unit-testable); GLib
// timer helpers are enabled whenever <glib.h> is already included.
struct LongPressDragState {
  bool armed = false;
  bool menu_opened = false;
  int64_t menu_opened_us = 0;
  unsigned int timer_id = 0;

  bool has_pending_timer () const { return timer_id != 0; }
  void clear_timer_fired () { timer_id = 0; }

  void begin_press (bool is_touch, bool already_menu_open)
  {
    armed = !is_touch || already_menu_open;
    menu_opened = already_menu_open;
  }

  void begin_synthetic_drag (bool has_active_menu)
  {
    armed = true;
    menu_opened = has_active_menu;
  }

  void on_menu_opened (int64_t now_us, bool arm_drag = true)
  {
    if (arm_drag)
      armed = true;
    menu_opened = true;
    menu_opened_us = now_us;
  }

  void refresh_suppress (int64_t now_us) { menu_opened_us = now_us; }

  void expire_stale_suppress (
      int64_t now_us, int64_t window_us = kLongPressReleaseSuppressUs)
  {
    if (menu_opened_us > 0 && (now_us - menu_opened_us) >= window_us)
      menu_opened_us = 0;
  }

  // Returns true iff a trailing click/release should be suppressed because the
  // long-press menu is currently open or just opened within @window_us.
  bool should_suppress_click (
      int64_t now_us, int64_t window_us = kLongPressReleaseSuppressUs)
  {
    if (menu_opened)
      return true;
    if (menu_opened_us > 0 && (now_us - menu_opened_us) < window_us) {
      menu_opened_us = 0;
      return true;
    }
    menu_opened_us = 0;
    return false;
  }

  LongPressDragDecision classify_motion (bool is_touch,
                                         double dx,
                                         double dy,
                                         double threshold_px) const
  {
    return classify_long_press_drag_motion (is_touch, armed, dx, dy,
                                            threshold_px);
  }

#ifdef GLIB_MAJOR_VERSION
  void cancel_timer ()
  {
    if (timer_id != 0) {
      g_source_remove (timer_id);
      timer_id = 0;
    }
  }

  void arm_timer (unsigned int delay_ms, GSourceFunc cb, gpointer user_data)
  {
    cancel_timer ();
    timer_id = g_timeout_add (delay_ms, cb, user_data);
  }

  void arm_default_timer (GSourceFunc cb, gpointer user_data)
  {
    arm_timer (kLongPressMenuDelayMs, cb, user_data);
  }
#else
  void cancel_timer () { timer_id = 0; }
#endif

  // Called when motion crosses the drag threshold and promotes the active
  // press (with or without an open long-press menu) into an active drag.
  void consume_for_drag ()
  {
    cancel_timer ();
    menu_opened = false;
    menu_opened_us = 0;
  }

  // Cancels active hold flags while preserving menu_opened_us so a trailing
  // click synthesized right after finger lift is still suppressed.
  void cancel_press ()
  {
    cancel_timer ();
    armed = false;
    menu_opened = false;
  }
};

#ifdef G_TYPE_OBJECT
// Per-widget long-press click suppression timestamp stored via GObject data
// (used by App Grid tiles whose GtkButton::clicked handler is attached per
// tile widget rather than per drag state).
inline constexpr const char *kWidgetLongPressSuppressKey = "winome-tile-lp-us";

inline void
mark_widget_long_press_suppress (GObject *obj, gint64 now_us)
{
  if (obj == nullptr)
    return;
  g_object_set_data (
      obj, kWidgetLongPressSuppressKey,
      reinterpret_cast<gpointer> (static_cast<intptr_t> (now_us)));
}

inline bool
consume_widget_long_press_suppress (
    GObject *obj,
    gint64 now_us,
    gint64 window_us = kLongPressReleaseSuppressUs)
{
  if (obj == nullptr)
    return false;
  const gint64 last_lp = static_cast<gint64> (reinterpret_cast<intptr_t> (
      g_object_get_data (obj, kWidgetLongPressSuppressKey)));
  if (last_lp > 0 && (now_us - last_lp) < window_us) {
    g_object_set_data (obj, kWidgetLongPressSuppressKey, nullptr);
    return true;
  }
  return false;
}
#endif

}  // namespace winome
