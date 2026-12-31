// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Unified WINOME Touch Compatibility Engine implementation.

#include "shell-touch-compat.h"
#include "easing.h"

#include <algorithm>
#include <cmath>

namespace winome {

#ifdef _WIN32

namespace {

constexpr const wchar_t *kTouchCompatOrigProcProp = L"WINOME_TouchCompatOrigProc";

LRESULT CALLBACK
touch_compat_wndproc (HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  LRESULT handled_res = 0;
  if (handle_win32_touch_wndproc_message (msg, &handled_res))
    return handled_res;

  WNDPROC orig = reinterpret_cast<WNDPROC> (
      GetPropW (hwnd, kTouchCompatOrigProcProp));
  if (msg == WM_NCDESTROY) {
    RemovePropW (hwnd, kTouchCompatOrigProcProp);
    RemovePropW (hwnd, L"MicrosoftTabletPenServiceProperty");
    if (orig != nullptr) {
      if (GetWindowLongPtrW (hwnd, GWLP_WNDPROC) ==
          reinterpret_cast<LONG_PTR> (touch_compat_wndproc)) {
        SetWindowLongPtrW (hwnd, GWLP_WNDPROC,
                           reinterpret_cast<LONG_PTR> (orig));
      }
      return CallWindowProcW (orig, hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW (hwnd, msg, wParam, lParam);
  }
  return orig != nullptr ? CallWindowProcW (orig, hwnd, msg, wParam, lParam)
                         : DefWindowProcW (hwnd, msg, wParam, lParam);
}

void
apply_gtk_window_touch_now (GtkWidget *window)
{
  if (window == nullptr || !GTK_IS_WIDGET (window))
    return;
  HWND hwnd = gtk_widget_win32_hwnd (window);
  if (hwnd != nullptr && IsWindow (hwnd))
    enable_win32_touch_hwnd (hwnd);
}

void
on_touch_compat_window_realize_or_map (GtkWidget *window,
                                       gpointer /*user_data*/)
{
  apply_gtk_window_touch_now (window);
}

}  // namespace

void
enable_win32_touch_hwnd (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  disable_win32_touch_press_and_hold (hwnd);
  if (GetPropW (hwnd, kTouchCompatOrigProcProp) != nullptr)
    return;
  WNDPROC cur = reinterpret_cast<WNDPROC> (
      GetWindowLongPtrW (hwnd, GWLP_WNDPROC));
  if (cur != nullptr && cur != touch_compat_wndproc) {
    SetPropW (hwnd, kTouchCompatOrigProcProp, reinterpret_cast<HANDLE> (cur));
    SetWindowLongPtrW (hwnd, GWLP_WNDPROC,
                       reinterpret_cast<LONG_PTR> (touch_compat_wndproc));
  }
}

#endif  // _WIN32

void
enable_gtk_window_touch_compat (GtkWidget *window)
{
  if (window == nullptr || !GTK_IS_WIDGET (window))
    return;
#ifdef _WIN32
  if (g_object_get_data (G_OBJECT (window), "winome-touch-compat-hooked") !=
      nullptr) {
    apply_gtk_window_touch_now (window);
    return;
  }
  g_object_set_data (G_OBJECT (window), "winome-touch-compat-hooked",
                     GINT_TO_POINTER (1));
  g_signal_connect (window, "realize",
                    G_CALLBACK (on_touch_compat_window_realize_or_map), nullptr);
  g_signal_connect (window, "map",
                    G_CALLBACK (on_touch_compat_window_realize_or_map), nullptr);
  if (gtk_widget_get_realized (window))
    apply_gtk_window_touch_now (window);
#endif
}

// ============================================================================
// WinomeTouchSlideBin — zero-reflow single-child horizontal/vertical slide bin
// ============================================================================

struct WinomeTouchSlideBin {
  GtkWidget parent_instance;
  GtkWidget *child;
  double offset_x;
  double offset_y;
};

struct WinomeTouchSlideBinClass {
  GtkWidgetClass parent_class;
};

#define WINOME_TYPE_TOUCH_SLIDE_BIN (winome_touch_slide_bin_get_type ())
#define WINOME_TOUCH_SLIDE_BIN(obj)                                  \
  (G_TYPE_CHECK_INSTANCE_CAST ((obj), WINOME_TYPE_TOUCH_SLIDE_BIN,   \
                               WinomeTouchSlideBin))
#define WINOME_IS_TOUCH_SLIDE_BIN(obj) \
  (G_TYPE_CHECK_INSTANCE_TYPE ((obj), WINOME_TYPE_TOUCH_SLIDE_BIN))

G_DEFINE_TYPE (WinomeTouchSlideBin, winome_touch_slide_bin, GTK_TYPE_WIDGET)

static void
winome_touch_slide_bin_measure (GtkWidget *widget,
                                GtkOrientation orientation,
                                int for_size,
                                int *minimum,
                                int *natural,
                                int *minimum_baseline,
                                int *natural_baseline)
{
  WinomeTouchSlideBin *self = WINOME_TOUCH_SLIDE_BIN (widget);
  if (self->child != nullptr && gtk_widget_get_visible (self->child)) {
    gtk_widget_measure (self->child, orientation, for_size, minimum, natural,
                        minimum_baseline, natural_baseline);
  } else {
    *minimum = 0;
    *natural = 0;
    if (minimum_baseline)
      *minimum_baseline = -1;
    if (natural_baseline)
      *natural_baseline = -1;
  }
}

static void
winome_touch_slide_bin_size_allocate (GtkWidget *widget,
                                      int width,
                                      int height,
                                      int baseline)
{
  WinomeTouchSlideBin *self = WINOME_TOUCH_SLIDE_BIN (widget);
  if (self->child != nullptr && gtk_widget_get_visible (self->child)) {
    GtkAllocation alloc = {0, 0, width, height};
    gtk_widget_size_allocate (self->child, &alloc, baseline);
  }
}

static void
winome_touch_slide_bin_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  WinomeTouchSlideBin *self = WINOME_TOUCH_SLIDE_BIN (widget);
  if (self->child == nullptr || !gtk_widget_get_visible (self->child))
    return;
  const bool shifted =
      (std::fabs (self->offset_x) > 0.05 || std::fabs (self->offset_y) > 0.05);
  if (shifted) {
    gtk_snapshot_save (snapshot);
    graphene_point_t pt = GRAPHENE_POINT_INIT (
        static_cast<float> (self->offset_x),
        static_cast<float> (self->offset_y));
    gtk_snapshot_translate (snapshot, &pt);
  }
  gtk_widget_snapshot_child (widget, self->child, snapshot);
  if (shifted)
    gtk_snapshot_restore (snapshot);
}

static void
winome_touch_slide_bin_dispose (GObject *object)
{
  WinomeTouchSlideBin *self = WINOME_TOUCH_SLIDE_BIN (object);
  if (self->child != nullptr) {
    gtk_widget_unparent (self->child);
    self->child = nullptr;
  }
  G_OBJECT_CLASS (winome_touch_slide_bin_parent_class)->dispose (object);
}

static void
winome_touch_slide_bin_init (WinomeTouchSlideBin *self)
{
  self->child = nullptr;
  self->offset_x = 0.0;
  self->offset_y = 0.0;
  gtk_widget_set_overflow (GTK_WIDGET (self), GTK_OVERFLOW_VISIBLE);
}

static void
winome_touch_slide_bin_class_init (WinomeTouchSlideBinClass *klass)
{
  GObjectClass *obj_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  obj_class->dispose = winome_touch_slide_bin_dispose;
  widget_class->measure = winome_touch_slide_bin_measure;
  widget_class->size_allocate = winome_touch_slide_bin_size_allocate;
  widget_class->snapshot = winome_touch_slide_bin_snapshot;
}

GtkWidget *
winome_touch_slide_bin_new (GtkWidget *child)
{
  WinomeTouchSlideBin *self = WINOME_TOUCH_SLIDE_BIN (
      g_object_new (WINOME_TYPE_TOUCH_SLIDE_BIN, nullptr));
  if (child != nullptr) {
    self->child = child;
    gtk_widget_set_parent (child, GTK_WIDGET (self));
    gtk_widget_set_hexpand (GTK_WIDGET (self), gtk_widget_get_hexpand (child));
    gtk_widget_set_vexpand (GTK_WIDGET (self), gtk_widget_get_vexpand (child));
  }
  return GTK_WIDGET (self);
}

GtkWidget *
winome_touch_slide_bin_get_child (GtkWidget *bin)
{
  if (bin == nullptr || !WINOME_IS_TOUCH_SLIDE_BIN (bin))
    return nullptr;
  return WINOME_TOUCH_SLIDE_BIN (bin)->child;
}

void
winome_touch_slide_bin_set_offset (GtkWidget *bin, double dx, double dy)
{
  if (bin == nullptr || !WINOME_IS_TOUCH_SLIDE_BIN (bin))
    return;
  WinomeTouchSlideBin *self = WINOME_TOUCH_SLIDE_BIN (bin);
  if (std::fabs (self->offset_x - dx) < 0.05 &&
      std::fabs (self->offset_y - dy) < 0.05) {
    return;
  }
  self->offset_x = dx;
  self->offset_y = dy;
  gtk_widget_queue_draw (bin);
}

double
winome_touch_slide_bin_get_offset_x (GtkWidget *bin)
{
  if (bin == nullptr || !WINOME_IS_TOUCH_SLIDE_BIN (bin))
    return 0.0;
  return WINOME_TOUCH_SLIDE_BIN (bin)->offset_x;
}

// ============================================================================
// 1D drag controller (mouse + touch)
// ============================================================================

namespace {

struct Touch1DDragState {
  GtkWidget *hit_widget = nullptr;
  GtkWidget *coord_widget = nullptr;
  Touch1DDragCallbacks cb;
  bool active = false;
  double start_x = 0.0;
  double start_y = 0.0;

  ~Touch1DDragState ()
  {
    if (coord_widget != nullptr) {
      g_object_remove_weak_pointer (
          G_OBJECT (coord_widget),
          reinterpret_cast<gpointer *> (&coord_widget));
    }
  }

  void map_to_coord (double hx, double hy, double *cx, double *cy) const
  {
    *cx = hx;
    *cy = hy;
    if (hit_widget != nullptr && coord_widget != nullptr &&
        hit_widget != coord_widget && GTK_IS_WIDGET (hit_widget) &&
        GTK_IS_WIDGET (coord_widget)) {
      graphene_point_t in = GRAPHENE_POINT_INIT (static_cast<float> (hx),
                                                 static_cast<float> (hy));
      graphene_point_t out{};
      if (gtk_widget_compute_point (hit_widget, coord_widget, &in, &out)) {
        *cx = out.x;
        *cy = out.y;
      }
    }
  }
};

void
on_1d_drag_begin (GtkGestureDrag *gesture,
                  double start_x,
                  double start_y,
                  gpointer ud)
{
  auto *st = static_cast<Touch1DDragState *> (ud);
  if (st == nullptr)
    return;
  // Ignore non-primary mouse buttons (allow touch where button == 0 or 1).
  const guint btn =
      gtk_gesture_single_get_current_button (GTK_GESTURE_SINGLE (gesture));
  if (btn != 0 && btn != GDK_BUTTON_PRIMARY) {
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_DENIED);
    return;
  }
  if (st->cb.should_begin && !st->cb.should_begin (start_x, start_y)) {
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_DENIED);
    return;
  }
  st->active = true;
  st->start_x = start_x;
  st->start_y = start_y;
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  double cx = 0.0, cy = 0.0;
  st->map_to_coord (start_x, start_y, &cx, &cy);
  if (st->cb.on_begin)
    st->cb.on_begin (cx, cy);
}

void
on_1d_drag_update (GtkGestureDrag * /*gesture*/,
                   double offset_x,
                   double offset_y,
                   gpointer ud)
{
  auto *st = static_cast<Touch1DDragState *> (ud);
  if (st == nullptr || !st->active)
    return;
  double cx = 0.0, cy = 0.0;
  st->map_to_coord (st->start_x + offset_x, st->start_y + offset_y, &cx, &cy);
  if (st->cb.on_update)
    st->cb.on_update (cx, cy);
}

void
on_1d_drag_end (GtkGestureDrag * /*gesture*/,
                double /*offset_x*/,
                double /*offset_y*/,
                gpointer ud)
{
  auto *st = static_cast<Touch1DDragState *> (ud);
  if (st == nullptr || !st->active)
    return;
  st->active = false;
  if (st->cb.on_end)
    st->cb.on_end (false);
}

void
on_1d_drag_cancel (GtkGesture * /*gesture*/,
                   GdkEventSequence * /*seq*/,
                   gpointer ud)
{
  auto *st = static_cast<Touch1DDragState *> (ud);
  if (st == nullptr || !st->active)
    return;
  st->active = false;
  if (st->cb.on_end)
    st->cb.on_end (true);
}

}  // namespace

GtkGesture *
attach_touch_1d_drag (GtkWidget *hit_widget,
                      GtkWidget *coord_widget,
                      Touch1DDragCallbacks callbacks,
                      bool capture_phase)
{
  if (hit_widget == nullptr || !GTK_IS_WIDGET (hit_widget))
    return nullptr;
  if (coord_widget == nullptr)
    coord_widget = hit_widget;

  auto *st = new Touch1DDragState{};
  st->hit_widget = hit_widget;
  st->coord_widget = coord_widget;
  st->cb = std::move (callbacks);
  g_object_add_weak_pointer (G_OBJECT (coord_widget),
                             reinterpret_cast<gpointer *> (&st->coord_widget));

  GtkGesture *drag = gtk_gesture_drag_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (drag), 0);
  if (capture_phase) {
    gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (drag),
                                                GTK_PHASE_CAPTURE);
  }
  g_signal_connect (drag, "drag-begin", G_CALLBACK (on_1d_drag_begin), st);
  g_signal_connect (drag, "drag-update", G_CALLBACK (on_1d_drag_update), st);
  g_signal_connect (drag, "drag-end", G_CALLBACK (on_1d_drag_end), st);
  g_signal_connect (drag, "cancel", G_CALLBACK (on_1d_drag_cancel), st);
  g_object_set_data_full (
      G_OBJECT (drag), "winome-touch-1d-drag", st,
      [] (gpointer p) { delete static_cast<Touch1DDragState *> (p); });
  gtk_widget_add_controller (hit_widget, GTK_EVENT_CONTROLLER (drag));
  return drag;
}

// ============================================================================
// GtkScale touch compatibility adapter (for Settings / Plugin UI scales)
// ============================================================================

namespace {

struct TouchScaleState {
  GtkWidget *scale = nullptr;
  bool pressed = false;
  bool locked_h = false;
  double start_x = 0.0;
  double start_y = 0.0;

  void apply_x (double x) const
  {
    if (scale == nullptr || !GTK_IS_SCALE (scale))
      return;
    GtkAdjustment *adj = gtk_range_get_adjustment (GTK_RANGE (scale));
    if (adj == nullptr)
      return;
    GdkRectangle r{};
    gtk_range_get_range_rect (GTK_RANGE (scale), &r);
    const double lo_x = static_cast<double> (r.x);
    const double w = static_cast<double> (r.width);
    const double pad = 10.0;
    const double frac =
        (w > 2.0 * pad)
            ? compute_slider_fraction_from_x (x - lo_x, w, pad)
            : compute_slider_fraction_from_x (
                  x, static_cast<double> (gtk_widget_get_width (scale)), pad);
    const double lower = gtk_adjustment_get_lower (adj);
    const double upper =
        gtk_adjustment_get_upper (adj) - gtk_adjustment_get_page_size (adj);
    if (upper <= lower)
      return;
    double val = lower + frac * (upper - lower);
    const double step = gtk_adjustment_get_step_increment (adj);
    if (step > 0.0)
      val = lower + std::round ((val - lower) / step) * step;
    val = std::clamp (val, lower, upper);
    gtk_range_set_value (GTK_RANGE (scale), val);
  }
};

void
on_scale_touch_begin (GtkGestureDrag *gesture,
                      double start_x,
                      double start_y,
                      gpointer ud)
{
  auto *st = static_cast<TouchScaleState *> (ud);
  if (st == nullptr || st->scale == nullptr)
    return;
  // Let GTK handle native mouse clicks/drags on GtkScale; activate our touch
  // adapter specifically for touch sequences (including touch-emulated pointer)
  // so horizontal drags claim cleanly while vertical drags scroll the page.
  if (!is_gesture_touch_input (GTK_GESTURE (gesture), true)) {
    st->pressed = false;
    st->locked_h = false;
    return;
  }
  st->pressed = true;
  st->locked_h = false;
  st->start_x = start_x;
  st->start_y = start_y;
}

void
on_scale_touch_update (GtkGestureDrag *gesture,
                       double offset_x,
                       double offset_y,
                       gpointer ud)
{
  auto *st = static_cast<TouchScaleState *> (ud);
  if (st == nullptr || !st->pressed)
    return;
  if (!st->locked_h) {
    const auto d = classify_touch_swipe_dismiss (offset_x, offset_y, 8.0);
    if (d == TouchSwipeDismissDecision::Pending)
      return;
    if (d == TouchSwipeDismissDecision::YieldVertical) {
      st->pressed = false;
      gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_DENIED);
      return;
    }
    st->locked_h = true;
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  }
  st->apply_x (st->start_x + offset_x);
}

void
on_scale_touch_end (GtkGestureDrag *gesture,
                    double offset_x,
                    double offset_y,
                    gpointer ud)
{
  auto *st = static_cast<TouchScaleState *> (ud);
  if (st == nullptr || !st->pressed)
    return;
  const bool was_locked = st->locked_h;
  st->pressed = false;
  st->locked_h = false;
  // Touch tap on trough without dragging: jump directly to tapped position.
  if (!was_locked && std::hypot (offset_x, offset_y) <= kTouchTapSlopPx) {
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    st->apply_x (st->start_x + offset_x);
  }
}

void
on_scale_touch_cancel (GtkGesture * /*gesture*/,
                       GdkEventSequence * /*seq*/,
                       gpointer ud)
{
  auto *st = static_cast<TouchScaleState *> (ud);
  if (st != nullptr) {
    st->pressed = false;
    st->locked_h = false;
  }
}

}  // namespace

void
attach_touch_scale_compat (GtkWidget *scale)
{
  if (scale == nullptr || !GTK_IS_SCALE (scale))
    return;
  if (g_object_get_data (G_OBJECT (scale), "winome-touch-scale-compat") !=
      nullptr) {
    return;
  }
  auto *st = new TouchScaleState{};
  st->scale = scale;

  GtkGesture *drag = gtk_gesture_drag_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (drag), 0);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (drag),
                                              GTK_PHASE_CAPTURE);
  g_signal_connect (drag, "drag-begin", G_CALLBACK (on_scale_touch_begin), st);
  g_signal_connect (drag, "drag-update", G_CALLBACK (on_scale_touch_update), st);
  g_signal_connect (drag, "drag-end", G_CALLBACK (on_scale_touch_end), st);
  g_signal_connect (drag, "cancel", G_CALLBACK (on_scale_touch_cancel), st);
  g_object_set_data_full (
      G_OBJECT (drag), "winome-touch-scale-state", st,
      [] (gpointer p) { delete static_cast<TouchScaleState *> (p); });
  g_object_set_data (G_OBJECT (scale), "winome-touch-scale-compat",
                     GINT_TO_POINTER (1));
  gtk_widget_add_controller (scale, GTK_EVENT_CONTROLLER (drag));
}

// ============================================================================
// Swipe-to-step controller (e.g. Calendar month navigation)
// ============================================================================

namespace {

struct TouchSwipeStepState {
  TouchSwipeAxis axis = TouchSwipeAxis::Horizontal;
  double threshold_px = kTouchSwipeStepThresholdPx;
  std::function<void (int)> on_step;
  bool active = false;
  bool stepped = false;
};

void
on_swipe_step_begin (GtkGestureDrag *gesture,
                     double /*start_x*/,
                     double /*start_y*/,
                     gpointer ud)
{
  auto *st = static_cast<TouchSwipeStepState *> (ud);
  if (st == nullptr)
    return;
  const guint btn =
      gtk_gesture_single_get_current_button (GTK_GESTURE_SINGLE (gesture));
  if (btn != 0 && btn != GDK_BUTTON_PRIMARY) {
    st->active = false;
    return;
  }
  st->active = true;
  st->stepped = false;
}

void
on_swipe_step_update (GtkGestureDrag *gesture,
                      double offset_x,
                      double offset_y,
                      gpointer ud)
{
  auto *st = static_cast<TouchSwipeStepState *> (ud);
  if (st == nullptr || !st->active || st->stepped)
    return;
  const auto res = classify_touch_swipe_step (offset_x, offset_y, st->axis,
                                              st->threshold_px);
  if (res == TouchSwipeStepResult::Pending)
    return;
  if (res == TouchSwipeStepResult::YieldOtherAxis) {
    st->active = false;
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_DENIED);
    return;
  }
  st->stepped = true;
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  if (st->on_step)
    st->on_step (res == TouchSwipeStepResult::StepNext ? +1 : -1);
}

void
on_swipe_step_end (GtkGestureDrag * /*gesture*/,
                   double /*offset_x*/,
                   double /*offset_y*/,
                   gpointer ud)
{
  auto *st = static_cast<TouchSwipeStepState *> (ud);
  if (st != nullptr) {
    st->active = false;
    st->stepped = false;
  }
}

void
on_swipe_step_cancel (GtkGesture * /*gesture*/,
                      GdkEventSequence * /*seq*/,
                      gpointer ud)
{
  auto *st = static_cast<TouchSwipeStepState *> (ud);
  if (st != nullptr) {
    st->active = false;
    st->stepped = false;
  }
}

}  // namespace

GtkGesture *
attach_touch_swipe_step (GtkWidget *widget,
                         TouchSwipeAxis axis,
                         std::function<void (int step_delta)> on_step,
                         double threshold_px)
{
  if (widget == nullptr || !GTK_IS_WIDGET (widget))
    return nullptr;
  auto *st = new TouchSwipeStepState{};
  st->axis = axis;
  st->threshold_px = threshold_px;
  st->on_step = std::move (on_step);

  GtkGesture *drag = gtk_gesture_drag_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (drag), 0);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (drag),
                                              GTK_PHASE_CAPTURE);
  g_signal_connect (drag, "drag-begin", G_CALLBACK (on_swipe_step_begin), st);
  g_signal_connect (drag, "drag-update", G_CALLBACK (on_swipe_step_update), st);
  g_signal_connect (drag, "drag-end", G_CALLBACK (on_swipe_step_end), st);
  g_signal_connect (drag, "cancel", G_CALLBACK (on_swipe_step_cancel), st);
  g_object_set_data_full (
      G_OBJECT (drag), "winome-touch-swipe-step", st,
      [] (gpointer p) { delete static_cast<TouchSwipeStepState *> (p); });
  gtk_widget_add_controller (widget, GTK_EVENT_CONTROLLER (drag));
  return drag;
}

// ============================================================================
// Horizontal swipe-to-dismiss controller (notification cards & banners)
// ============================================================================

namespace {

struct TouchSwipeDismissState {
  GtkWidget *widget = nullptr;
  std::function<void ()> on_dismiss;
  std::function<void (bool)> on_drag_state_changed;
  std::function<void (double)> on_slide_offset;

  bool pressed = false;
  bool locked_h = false;
  bool dismissing = false;
  double cur_dx = 0.0;
  double applied_dx = 0.0;
  double last_dx = 0.0;
  gint64 last_us = 0;
  double vel_px_s = 0.0;

  guint anim_tick_id = 0;
  gint64 anim_start_us = 0;
  int anim_dur_us = 160000;
  double anim_from_x = 0.0;
  double anim_to_x = 0.0;
  double anim_from_op = 1.0;
  double anim_to_op = 1.0;
  bool anim_commit_dismiss = false;

  void stop_anim ()
  {
    if (anim_tick_id != 0 && widget != nullptr && GTK_IS_WIDGET (widget)) {
      gtk_widget_remove_tick_callback (widget, anim_tick_id);
    }
    anim_tick_id = 0;
  }

  ~TouchSwipeDismissState ()
  {
    stop_anim ();
    if (widget != nullptr) {
      g_object_remove_weak_pointer (G_OBJECT (widget),
                                    reinterpret_cast<gpointer *> (&widget));
    }
  }
};

gboolean
on_swipe_dismiss_anim_tick (GtkWidget *widget,
                            GdkFrameClock *clock,
                            gpointer ud)
{
  auto *st = static_cast<TouchSwipeDismissState *> (ud);
  if (st == nullptr || st->widget == nullptr)
    return G_SOURCE_REMOVE;
  const gint64 now = clock != nullptr ? gdk_frame_clock_get_frame_time (clock)
                                      : g_get_monotonic_time ();
  if (st->anim_start_us == 0)
    st->anim_start_us = now;
  double t = st->anim_dur_us > 0
                 ? static_cast<double> (std::max<gint64> (0, now - st->anim_start_us)) /
                       static_cast<double> (st->anim_dur_us)
                 : 1.0;
  if (t >= 1.0)
    t = 1.0;
  const double e = ease_sample (Ease::ease_out_cubic, t);
  const double x = st->anim_from_x + (st->anim_to_x - st->anim_from_x) * e;
  const double op = st->anim_from_op + (st->anim_to_op - st->anim_from_op) * e;
  if (st->on_slide_offset) {
    st->applied_dx = x;
    st->on_slide_offset (x);
  } else {
    winome_touch_slide_bin_set_offset (widget, x, 0.0);
  }
  gtk_widget_set_opacity (widget, std::clamp (op, 0.0, 1.0));

  if (t < 1.0)
    return G_SOURCE_CONTINUE;

  st->anim_tick_id = 0;
  st->cur_dx = st->anim_to_x;
  const bool should_dismiss = st->anim_commit_dismiss;
  st->anim_commit_dismiss = false;
  if (should_dismiss) {
    // Reset state before callback so reusable widgets (e.g. toast banner)
    // accept subsequent swipes, and copy callback in case dismiss destroys @st.
    st->dismissing = false;
    st->cur_dx = 0.0;
    st->applied_dx = 0.0;
    auto cb = st->on_dismiss;
    if (cb)
      cb ();
  } else {
    st->cur_dx = 0.0;
    st->applied_dx = 0.0;
    if (st->on_slide_offset)
      st->on_slide_offset (0.0);
    else
      winome_touch_slide_bin_set_offset (widget, 0.0, 0.0);
    gtk_widget_set_opacity (widget, 1.0);
    st->dismissing = false;
  }
  return G_SOURCE_REMOVE;
}

void
start_swipe_dismiss_anim (TouchSwipeDismissState *st,
                          double to_x,
                          double to_op,
                          int dur_ms,
                          bool commit_dismiss)
{
  if (st == nullptr || st->widget == nullptr || !GTK_IS_WIDGET (st->widget))
    return;
  st->stop_anim ();
  st->anim_from_x = st->cur_dx;
  st->anim_to_x = to_x;
  st->anim_from_op = gtk_widget_get_opacity (st->widget);
  st->anim_to_op = to_op;
  st->anim_dur_us = std::max (dur_ms, 40) * 1000;
  st->anim_commit_dismiss = commit_dismiss;
  GdkFrameClock *fc = gtk_widget_get_frame_clock (st->widget);
  st->anim_start_us =
      fc != nullptr ? gdk_frame_clock_get_frame_time (fc) : g_get_monotonic_time ();
  st->anim_tick_id = gtk_widget_add_tick_callback (
      st->widget, on_swipe_dismiss_anim_tick, st, nullptr);
}

void
on_swipe_dismiss_begin (GtkGestureDrag *gesture,
                        double /*start_x*/,
                        double /*start_y*/,
                        gpointer ud)
{
  auto *st = static_cast<TouchSwipeDismissState *> (ud);
  if (st == nullptr || st->widget == nullptr || st->dismissing)
    return;
  const guint btn =
      gtk_gesture_single_get_current_button (GTK_GESTURE_SINGLE (gesture));
  if (btn != 0 && btn != GDK_BUTTON_PRIMARY)
    return;
  // Don't hijack typing inside inline notification reply entries.
  double sx = 0.0, sy = 0.0;
  if (gtk_gesture_drag_get_start_point (gesture, &sx, &sy)) {
    GtkWidget *picked =
        gtk_widget_pick (st->widget, sx, sy, GTK_PICK_DEFAULT);
    for (GtkWidget *w = picked; w != nullptr && w != st->widget;
         w = gtk_widget_get_parent (w)) {
      if (GTK_IS_EDITABLE (w))
        return;
    }
  }
  st->stop_anim ();
  st->pressed = true;
  st->locked_h = false;
  st->cur_dx = 0.0;
  st->applied_dx = 0.0;
  st->last_dx = 0.0;
  st->vel_px_s = 0.0;
  st->last_us = g_get_monotonic_time ();
}

void
on_swipe_dismiss_update (GtkGestureDrag *gesture,
                         double offset_x,
                         double offset_y,
                         gpointer ud)
{
  auto *st = static_cast<TouchSwipeDismissState *> (ud);
  if (st == nullptr || !st->pressed || st->widget == nullptr)
    return;
  // When an external floating HWND moves horizontally via @on_slide_offset,
  // GTK's client-relative offset_x shifts inversely with the window origin.
  // Adding back @applied_dx recovers exact screen-space travel with zero feedback.
  const double eff_dx = st->on_slide_offset ? (offset_x + st->applied_dx)
                                            : offset_x;
  if (!st->locked_h) {
    const auto d = classify_touch_swipe_dismiss (eff_dx, offset_y);
    if (d == TouchSwipeDismissDecision::Pending)
      return;
    if (d == TouchSwipeDismissDecision::YieldVertical) {
      st->pressed = false;
      gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_DENIED);
      return;
    }
    st->locked_h = true;
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    if (st->on_drag_state_changed)
      st->on_drag_state_changed (true);
  }

  const gint64 now = g_get_monotonic_time ();
  const double dt_s = static_cast<double> (now - st->last_us) / 1000000.0;
  if (dt_s > 0.002) {
    const double inst_v = (eff_dx - st->last_dx) / dt_s;
    st->vel_px_s = st->vel_px_s * 0.35 + inst_v * 0.65;
    st->last_dx = eff_dx;
    st->last_us = now;
  }

  st->cur_dx = eff_dx;
  const double w = static_cast<double> (gtk_widget_get_width (st->widget));
  if (st->on_slide_offset) {
    st->applied_dx = eff_dx;
    st->on_slide_offset (eff_dx);
  } else {
    winome_touch_slide_bin_set_offset (st->widget, eff_dx, 0.0);
  }
  gtk_widget_set_opacity (st->widget,
                          compute_touch_swipe_dismiss_opacity (eff_dx, w));
}

void
finish_swipe_dismiss (TouchSwipeDismissState *st, bool cancelled)
{
  if (st == nullptr || !st->pressed)
    return;
  const bool was_locked = st->locked_h;
  st->pressed = false;
  st->locked_h = false;
  if (!was_locked || st->widget == nullptr)
    return;

  if (st->on_drag_state_changed)
    st->on_drag_state_changed (false);

  const double w =
      std::max (static_cast<double> (gtk_widget_get_width (st->widget)), 240.0);
  if (!cancelled &&
      should_commit_touch_swipe_dismiss (st->cur_dx, st->vel_px_s, w)) {
    st->dismissing = true;
    const double dir = (st->cur_dx >= 0.0 ? 1.0 : -1.0);
    // Floating banners glide smoothly while fading to 0 instead of slamming
    // into a clip wall; embedded list cards slide clear of their row width.
    const double target_x =
        st->on_slide_offset
            ? dir * std::max (std::fabs (st->cur_dx) + 96.0, w * 0.70)
            : dir * (w + 48.0);
    const int dur_ms = st->on_slide_offset ? 180 : 140;
    start_swipe_dismiss_anim (st, target_x, 0.0, dur_ms, true);
  } else {
    start_swipe_dismiss_anim (st, 0.0, 1.0, 160, false);
  }
}

void
on_swipe_dismiss_end (GtkGestureDrag * /*gesture*/,
                      double /*offset_x*/,
                      double /*offset_y*/,
                      gpointer ud)
{
  finish_swipe_dismiss (static_cast<TouchSwipeDismissState *> (ud), false);
}

void
on_swipe_dismiss_cancel (GtkGesture * /*gesture*/,
                         GdkEventSequence * /*seq*/,
                         gpointer ud)
{
  finish_swipe_dismiss (static_cast<TouchSwipeDismissState *> (ud), true);
}

}  // namespace

GtkGesture *
attach_touch_swipe_dismiss (
    GtkWidget *widget,
    std::function<void ()> on_dismiss,
    std::function<void (bool active)> on_drag_state_changed,
    std::function<void (double dx)> on_slide_offset)
{
  if (widget == nullptr || !GTK_IS_WIDGET (widget))
    return nullptr;
  auto *st = new TouchSwipeDismissState{};
  st->widget = widget;
  st->on_dismiss = std::move (on_dismiss);
  st->on_drag_state_changed = std::move (on_drag_state_changed);
  st->on_slide_offset = std::move (on_slide_offset);
  g_object_add_weak_pointer (G_OBJECT (widget),
                             reinterpret_cast<gpointer *> (&st->widget));

  GtkGesture *drag = gtk_gesture_drag_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (drag), 0);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (drag),
                                              GTK_PHASE_CAPTURE);
  g_signal_connect (drag, "drag-begin", G_CALLBACK (on_swipe_dismiss_begin), st);
  g_signal_connect (drag, "drag-update", G_CALLBACK (on_swipe_dismiss_update), st);
  g_signal_connect (drag, "drag-end", G_CALLBACK (on_swipe_dismiss_end), st);
  g_signal_connect (drag, "cancel", G_CALLBACK (on_swipe_dismiss_cancel), st);
  g_object_set_data_full (
      G_OBJECT (drag), "winome-touch-swipe-dismiss", st,
      [] (gpointer p) { delete static_cast<TouchSwipeDismissState *> (p); });
  gtk_widget_add_controller (widget, GTK_EVENT_CONTROLLER (drag));
  return drag;
}

// ============================================================================
// Scroll-safe tap controller
// ============================================================================

namespace {

struct TouchSafeTapState {
  GtkWidget *widget = nullptr;
  std::function<void (double, double)> on_tap;
  bool ignore_child_buttons = true;
  double slop_px = kTouchTapSlopPx;
  bool has_press = false;
  double press_x = 0.0;
  double press_y = 0.0;
};

void
on_safe_tap_pressed (GtkGestureClick * /*gesture*/,
                     int /*n_press*/,
                     double x,
                     double y,
                     gpointer ud)
{
  auto *st = static_cast<TouchSafeTapState *> (ud);
  if (st == nullptr)
    return;
  st->has_press = true;
  st->press_x = x;
  st->press_y = y;
}

void
on_safe_tap_released (GtkGestureClick *gesture,
                      int /*n_press*/,
                      double x,
                      double y,
                      gpointer ud)
{
  auto *st = static_cast<TouchSafeTapState *> (ud);
  if (st == nullptr || !st->has_press || st->widget == nullptr)
    return;
  st->has_press = false;

  if (!is_touch_safe_tap_release (st->press_x, st->press_y, x, y,
                                  gtk_widget_get_width (st->widget),
                                  gtk_widget_get_height (st->widget),
                                  st->slop_px)) {
    return;
  }

  if (st->ignore_child_buttons) {
    GtkWidget *picked =
        gtk_widget_pick (st->widget, x, y, GTK_PICK_DEFAULT);
    for (GtkWidget *w = picked; w != nullptr && w != st->widget;
         w = gtk_widget_get_parent (w)) {
      if (GTK_IS_BUTTON (w) || GTK_IS_EDITABLE (w))
        return;
    }
  }

  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  auto cb = st->on_tap;
  if (cb)
    cb (x, y);
}

void
on_safe_tap_cancel (GtkGesture * /*gesture*/,
                    GdkEventSequence * /*seq*/,
                    gpointer ud)
{
  auto *st = static_cast<TouchSafeTapState *> (ud);
  if (st != nullptr)
    st->has_press = false;
}

}  // namespace

GtkGesture *
attach_touch_safe_tap (GtkWidget *widget,
                       std::function<void (double x, double y)> on_tap,
                       bool ignore_child_buttons,
                       double slop_px)
{
  if (widget == nullptr || !GTK_IS_WIDGET (widget))
    return nullptr;
  auto *st = new TouchSafeTapState{};
  st->widget = widget;
  st->on_tap = std::move (on_tap);
  st->ignore_child_buttons = ignore_child_buttons;
  st->slop_px = slop_px;

  GtkGesture *click = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (click),
                                 GDK_BUTTON_PRIMARY);
  g_signal_connect (click, "pressed", G_CALLBACK (on_safe_tap_pressed), st);
  g_signal_connect (click, "released", G_CALLBACK (on_safe_tap_released), st);
  g_signal_connect (click, "cancel", G_CALLBACK (on_safe_tap_cancel), st);
  g_object_set_data_full (
      G_OBJECT (click), "winome-touch-safe-tap", st,
      [] (gpointer p) { delete static_cast<TouchSafeTapState *> (p); });
  gtk_widget_add_controller (widget, GTK_EVENT_CONTROLLER (click));
  return click;
}

}  // namespace winome
