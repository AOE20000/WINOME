// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Unified WINOME Touch Compatibility Engine (`shell-touch-compat`).
//
// Single source of truth for touchscreen ergonomics across BOTH winome.exe and
// winome-settings.exe so future touch fixes / enhancements only change here:
//   1. Canonical touch-event identification (GDK + Win32 GetMessageExtraInfo).
//   2. Win32 window touch passthrough (WM_TABLET_QUERYSYSTEMGESTURESTATUS +
//      disable_win32_touch_press_and_hold) for any GtkWindow / HWND.
//   3. 1D axis drag & slider controller (mouse + touch via start + offset,
//      never gtk_gesture_get_point(NULL), capture-phase claim, cancel safety).
//   4. GtkScale touch adapter (horizontal drag claims sequence; vertical drag
//      yields to parent GtkScrolledWindow).
//   5. Axis-locked swipe-to-step (e.g. Calendar month swipe) that never
//      misfires child buttons.
//   6. Zero-reflow WinomeTouchSlideBin + horizontal swipe-to-dismiss with live
//      opacity fade, velocity/threshold commit, and smooth ease-out snapback.
//   7. Scroll-safe tap helper (release inside bounds + travel guard).

#pragma once

#include "host-utils.h"
#include "gtk-win32-utils.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>

#ifdef __cplusplus
namespace winome {

// --- 1. Pure touch-geometry & gesture classifiers (unit-testable) ------------

inline constexpr double kTouchTapSlopPx = 12.0;
inline constexpr double kTouchAxisLockPx = 12.0;
inline constexpr double kTouchSwipeStepThresholdPx = 36.0;
inline constexpr double kTouchSwipeDismissMinPx = 96.0;
inline constexpr double kTouchSwipeDismissWidthRatio = 0.34;
inline constexpr double kTouchSwipeDismissFlickVelPxPerSec = 650.0;
inline constexpr double kTouchSwipeDismissFlickMinPx = 36.0;

enum class TouchSwipeAxis {
  Horizontal = 0,
  Vertical,
  Both,
};

enum class TouchSwipeStepResult {
  Pending = 0,
  YieldOtherAxis,
  StepPrev,  // swipe right (dx > 0) or swipe down (dy > 0)
  StepNext,  // swipe left  (dx < 0) or swipe up   (dy < 0)
};

// Classify a single-finger drag gesture for discrete page/month stepping.
// Swiping left/up advances (+1 / StepNext); swiping right/down goes back (-1 /
// StepPrev). Cross-axis motion dominates -> YieldOtherAxis so outer scrollbars
// remain effortless.
inline TouchSwipeStepResult
classify_touch_swipe_step (double dx,
                           double dy,
                           TouchSwipeAxis axis,
                           double threshold_px = kTouchSwipeStepThresholdPx,
                           double axis_lock_px = kTouchAxisLockPx)
{
  const double adx = std::fabs (dx);
  const double ady = std::fabs (dy);
  const double dist = std::hypot (dx, dy);
  if (dist < axis_lock_px)
    return TouchSwipeStepResult::Pending;

  if (axis == TouchSwipeAxis::Horizontal) {
    if (ady > adx * 1.15)
      return TouchSwipeStepResult::YieldOtherAxis;
    if (adx < threshold_px)
      return TouchSwipeStepResult::Pending;
    return dx < 0.0 ? TouchSwipeStepResult::StepNext
                    : TouchSwipeStepResult::StepPrev;
  }

  if (axis == TouchSwipeAxis::Vertical) {
    if (adx > ady * 1.15)
      return TouchSwipeStepResult::YieldOtherAxis;
    if (ady < threshold_px)
      return TouchSwipeStepResult::Pending;
    return dy < 0.0 ? TouchSwipeStepResult::StepNext
                    : TouchSwipeStepResult::StepPrev;
  }

  // Both axes allowed: pick whichever crosses threshold first along dominant axis.
  if (adx >= ady) {
    if (adx < threshold_px)
      return TouchSwipeStepResult::Pending;
    return dx < 0.0 ? TouchSwipeStepResult::StepNext
                    : TouchSwipeStepResult::StepPrev;
  }
  if (ady < threshold_px)
    return TouchSwipeStepResult::Pending;
  return dy < 0.0 ? TouchSwipeStepResult::StepNext
                  : TouchSwipeStepResult::StepPrev;
}

enum class TouchSwipeDismissDecision {
  Pending = 0,
  YieldVertical,
  ActiveDrag,
};

// Lock a card swipe-to-dismiss gesture only when horizontal travel clearly
// dominates vertical travel; otherwise yield to parent GtkScrolledWindow.
inline TouchSwipeDismissDecision
classify_touch_swipe_dismiss (double dx,
                              double dy,
                              double lock_px = kTouchAxisLockPx)
{
  const double adx = std::fabs (dx);
  const double ady = std::fabs (dy);
  if (std::hypot (dx, dy) < lock_px)
    return TouchSwipeDismissDecision::Pending;
  if (ady > adx * 0.90)
    return TouchSwipeDismissDecision::YieldVertical;
  return TouchSwipeDismissDecision::ActiveDrag;
}

// Compute live card opacity [0.15, 1.0] as it slides horizontally by @dx.
inline double
compute_touch_swipe_dismiss_opacity (double dx, double width_px)
{
  const double ref_w = std::max (width_px, 220.0);
  const double frac = std::clamp (std::fabs (dx) / (ref_w * 0.85), 0.0, 1.0);
  return std::clamp (1.0 - frac * 0.85, 0.15, 1.0);
}

// Decide whether releasing a horizontal swipe-to-dismiss gesture should dismiss
// the card (true) or snap back smoothly (false).
inline bool
should_commit_touch_swipe_dismiss (double dx,
                                   double velocity_px_per_sec,
                                   double width_px)
{
  const double adx = std::fabs (dx);
  const double dist_thresh =
      std::max (kTouchSwipeDismissMinPx,
                std::max (width_px, 180.0) * kTouchSwipeDismissWidthRatio);
  if (adx >= dist_thresh)
    return true;
  // Fast flick in the same direction as the current displacement.
  if (adx >= kTouchSwipeDismissFlickMinPx &&
      ((dx > 0.0 && velocity_px_per_sec >= kTouchSwipeDismissFlickVelPxPerSec) ||
       (dx < 0.0 && velocity_px_per_sec <= -kTouchSwipeDismissFlickVelPxPerSec))) {
    return true;
  }
  return false;
}

// Map a horizontal coordinate @x inside a 1D slider track of width @width_px
// (with handle radius @handle_radius_px on each end) to normalized [0.0, 1.0].
inline double
compute_slider_fraction_from_x (double x,
                                double width_px,
                                double handle_radius_px)
{
  const double min_x = std::max (0.0, handle_radius_px);
  const double max_x = width_px - min_x;
  if (max_x <= min_x)
    return 0.5;
  return std::clamp ((x - min_x) / (max_x - min_x), 0.0, 1.0);
}

// Validate a scroll-safe tap release: must land inside the widget bounds AND
// must not have drifted more than @slop_px from the press origin.
inline bool
is_touch_safe_tap_release (double press_x,
                           double press_y,
                           double release_x,
                           double release_y,
                           int width,
                           int height,
                           double slop_px = kTouchTapSlopPx)
{
  if (width <= 0 || height <= 0)
    return false;
  if (release_x < 0.0 || release_y < 0.0 ||
      release_x > static_cast<double> (width) ||
      release_y > static_cast<double> (height)) {
    return false;
  }
  return std::hypot (release_x - press_x, release_y - press_y) <= slop_px;
}

// --- 2. Win32 touch detection & window passthrough ---------------------------

inline constexpr ULONG_PTR kWin32TouchExtraInfoMask = 0xFFFFFF00UL;
inline constexpr ULONG_PTR kWin32TouchExtraInfoSignature = 0xFF515700UL;

inline bool
is_win32_touch_extra_info_value (ULONG_PTR extra)
{
  return (extra & kWin32TouchExtraInfoMask) == kWin32TouchExtraInfoSignature;
}

#ifdef _WIN32
inline bool
is_win32_touch_extra_info ()
{
  return is_win32_touch_extra_info_value (
      static_cast<ULONG_PTR> (GetMessageExtraInfo ()));
}

// Shared WndProc snippet for any custom Win32 subclass proc in WINOME.
// Returns true and writes *out_result if @msg was handled.
inline bool
handle_win32_touch_wndproc_message (UINT msg, LRESULT *out_result)
{
  if (msg == kWmTabletQuerySystemGestureStatus) {
    if (out_result != nullptr)
      *out_result = static_cast<LRESULT> (kTabletDisableSystemGestures);
    return true;
  }
  return false;
}

// Apply full WINOME Win32 touch passthrough to any HWND (idempotent):
// disables Windows Tablet Press-and-Hold / Pan buffering AND ensures
// WM_TABLET_QUERYSYSTEMGESTURESTATUS returns kTabletDisableSystemGestures.
void enable_win32_touch_hwnd (HWND hwnd);
#endif

// --- 3. GTK4 touch detection & reusable widget controllers -------------------

#ifdef GTK_MAJOR_VERSION

// Canonical GDK touch event detector (GDK_TOUCH_* or pointer-emulated touch).
inline bool
is_gdk_event_touch (GdkEvent *ev)
{
  if (ev == nullptr)
    return false;
  const GdkEventType et = gdk_event_get_event_type (ev);
  if (et == GDK_TOUCH_BEGIN || et == GDK_TOUCH_UPDATE ||
      et == GDK_TOUCH_END || et == GDK_TOUCH_CANCEL ||
      gdk_event_get_pointer_emulated (ev) != FALSE) {
    return true;
  }
  if (GdkDevice *dev = gdk_event_get_device (ev)) {
    if (gdk_device_get_source (dev) == GDK_SOURCE_TOUCHSCREEN)
      return true;
  }
  return false;
}

// Canonical touch check for a GtkEventController (optionally falling back to
// Win32 GetMessageExtraInfo() when GTK4 synthesizes mouse events from touch).
inline bool
is_controller_touch_input (GtkEventController *ctrl,
                           bool check_win32_fallback = true)
{
  if (ctrl != nullptr) {
    if (GdkEvent *ev = gtk_event_controller_get_current_event (ctrl)) {
      if (is_gdk_event_touch (ev))
        return true;
    }
  }
#ifdef _WIN32
  if (check_win32_fallback && is_win32_touch_extra_info ())
    return true;
#else
  (void)check_win32_fallback;
#endif
  return false;
}

inline bool
is_gesture_touch_input (GtkGesture *gesture, bool check_win32_fallback = true)
{
  if (gesture != nullptr) {
    if (is_controller_touch_input (GTK_EVENT_CONTROLLER (gesture), false))
      return true;
    GdkEventSequence *seq =
        gtk_gesture_single_get_current_sequence (GTK_GESTURE_SINGLE (gesture));
    if (seq != nullptr) {
      if (GdkEvent *ev = gtk_gesture_get_last_event (gesture, seq)) {
        if (is_gdk_event_touch (ev))
          return true;
      }
      // Non-NULL sequence on GtkGestureSingle is always a touch sequence.
      return true;
    }
  }
#ifdef _WIN32
  if (check_win32_fallback && is_win32_touch_extra_info ())
    return true;
#else
  (void)check_win32_fallback;
#endif
  return false;
}

// Enable Win32 touch passthrough automatically on any GtkWindow (now if
// realized, and on realize/map so recreations stay hardened). Safe & idempotent.
void enable_gtk_window_touch_compat (GtkWidget *window);

// --- 3a. Unified 1D drag controller (mouse + touch) --------------------------
// Uses start_x + offset_x exclusively (never gtk_gesture_get_point(NULL)),
// claims sequence in capture phase, converts coordinates from @hit_widget to
// @coord_widget (e.g. .slider-bin -> WinomeQuickSlider), and always fires
// on_end(cancelled) on both drag-end and gesture cancel.
struct Touch1DDragCallbacks {
  std::function<void (double x, double y)> on_begin;
  std::function<void (double x, double y)> on_update;
  std::function<void (bool cancelled)> on_end;
  // Optional: return false to ignore a press at (x, y) in @hit_widget coords.
  std::function<bool (double x, double y)> should_begin;
};

GtkGesture *attach_touch_1d_drag (GtkWidget *hit_widget,
                                  GtkWidget *coord_widget,
                                  Touch1DDragCallbacks callbacks,
                                  bool capture_phase = true);

// Make any standard GTK4 GtkScale (e.g. in Settings or Plugin UI) smoothly
// draggable & tappable by touch without fighting parent GtkScrolledWindow.
void attach_touch_scale_compat (GtkWidget *scale);

// --- 3b. Unified swipe-to-step controller (e.g. Calendar month swipe) --------
// Fires @on_step(-1 for previous, +1 for next) once per gesture; claims the
// sequence on commit so child GtkButtons never fire a spurious click on lift.
GtkGesture *attach_touch_swipe_step (
    GtkWidget *widget,
    TouchSwipeAxis axis,
    std::function<void (int step_delta)> on_step,
    double threshold_px = kTouchSwipeStepThresholdPx);

// --- 3c. Zero-reflow slide bin + horizontal swipe-to-dismiss -----------------
// Lightweight single-child container that translates its child in snapshot()
// with zero layout reflow, enabling smooth 60/120fps horizontal swipe-to-dismiss
// and snapback inside GtkBox / GtkScrolledWindow / floating banners.
GtkWidget *winome_touch_slide_bin_new (GtkWidget *child);
GtkWidget *winome_touch_slide_bin_get_child (GtkWidget *bin);
void       winome_touch_slide_bin_set_offset (GtkWidget *bin,
                                              double dx,
                                              double dy);
double     winome_touch_slide_bin_get_offset_x (GtkWidget *bin);

// Attach horizontal swipe-to-dismiss to a WinomeTouchSlideBin (or any widget;
// live translation animates when @widget is a WinomeTouchSlideBin).
// Optional @on_drag_state_changed(bool active) lets toast banners pause their
// auto-hide timer while the user holds/swipes the banner.
// Optional @on_slide_offset(double dx) delegates horizontal movement to an
// external floating window (e.g. Win32 SetWindowPos on a notification toast)
// instead of translating inside the tight widget/HWND bounds, so the card
// glides and fades smoothly without clipping against its own window edge.
GtkGesture *attach_touch_swipe_dismiss (
    GtkWidget *widget,
    std::function<void ()> on_dismiss,
    std::function<void (bool active)> on_drag_state_changed = nullptr,
    std::function<void (double dx)> on_slide_offset = nullptr);

// --- 3d. Scroll-safe tap controller ------------------------------------------
// Fires @on_tap(x, y) on primary release ONLY when the finger/pointer stays
// within @slop_px of press origin, lands inside widget bounds, and does not
// land on an excluded descendant (e.g. inner GtkButton). Prevents vertical
// scrolling or horizontal swiping from accidentally activating cards/rows.
GtkGesture *attach_touch_safe_tap (
    GtkWidget *widget,
    std::function<void (double x, double y)> on_tap,
    bool ignore_child_buttons = true,
    double slop_px = kTouchTapSlopPx);

#endif  // GTK_MAJOR_VERSION

}  // namespace winome
#endif  // __cplusplus
