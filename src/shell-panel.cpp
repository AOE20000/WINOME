// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// GNOME-style top panel, faithful port of gnome-shell's js/ui/panel.js.
//
// Widget tree (panel.js):
//   #panel (window)
//     WinomePanelLayout        -> custom allocate (sideWidth clamp + centered clock)
//       #panelLeft   (box)     -> ActivitiesButton (.panel-button#panelActivities)
//       #panelCenter (box)     -> DateMenuButton (.panel-button.clock-display)
//       #panelRight  (box)     -> QuickSettings  (.panel-button)
//
// The layout replicates panel.js vfunc_allocate() exactly: the clock stays
// centered in the monitor work area, and each side box is clamped to its
// natural width (no stretching). GtkCenterBox cannot do that (it centers the
// middle widget in the leftover space between the sides, shifting it off the
// true center), so a dedicated widget is used.

#include "shell-panel.h"
#include "shell-layer-manager.h"
#include "ui-scale.h"
#include "config.h"
#include "dcomp-wallpaper-layer.h"
#include "easing.h"
#include "anim-driver.h"
#include "host-utils.h"
#include "i18n.h"
#include "st-engine.h"
#include "system-status.h"
#include "explorer-worker-proxy.h"
#include "virtual-desktop.h"
#include "workspace-manager.h"
#include "wifi-networks.h"
#include "quick-settings.h"
#include "plugin-host.h"
#include "plugin-ui-gtk.h"
#include "notifications.h"
#include "osd-window.h"
#include "run-dialog.h"
#include "settings-window.h"
#include "systray.h"
#include "tray-host.h"
#include "overview-secondary.h"
#include "overview-trigger.h"
#include "overview.h"
#include "fonts.h"
#include "fullscreen-watcher.h"
#include "hot-corner.h"
#include "monitor-manager.h"

#include <gdk/win32/gdkwin32.h>
#include <dwmapi.h>
#include <shellapi.h>

#include <time.h>
#include <string.h>
#include <math.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <windows.h>
#include <msctf.h>
#include <oleauto.h>
#include <shlwapi.h>

// --- GNOME theme constants, resolved through the St engine -----------------

static winome::StEngine *
panel_engine (void)
{
  return winome::StEngine::get ();
}

struct PanelThemeMetrics {
  bool resolved = false;
  int panel_h = 32;
  int status_icon = 16;
  int indicators_spacing = 4;
  int ws_dot = 8;
};

static PanelThemeMetrics g_panel_metrics;

static const PanelThemeMetrics &
panel_metrics (void)
{
  if (!g_panel_metrics.resolved) {
    g_panel_metrics.resolved = true;
    g_panel_metrics.panel_h = 32;
    g_panel_metrics.status_icon = 16;
    g_panel_metrics.indicators_spacing = 4;
    g_panel_metrics.ws_dot = 8;
    if (winome::StEngine *e = panel_engine ()) {
      winome::StEngine::Node panel (*e, nullptr, "panel", "", "");
      double v = 0.0;
      if (panel.lookup_length ("height", &v))
        g_panel_metrics.panel_h = (int)(v + 0.5);

      winome::StEngine::Node button (*e, &panel, "", "panel-button", "");
      winome::StEngine::Node icon (*e, &button, "", "system-status-icon", "");
      v = 0.0;
      if (icon.lookup_length ("icon-size", &v))
        g_panel_metrics.status_icon = (int)(v + 0.5);

      winome::StEngine::Node box (*e, &button, "",
                                  "panel-status-indicators-box", "");
      v = 0.0;
      if (box.lookup_length ("spacing", &v))
        g_panel_metrics.indicators_spacing = (int)(v + 0.5);

      winome::StEngine::Node act_btn (*e, &panel, "panelActivities",
                                      "panel-button", "");
      winome::StEngine::Node dot (*e, &act_btn, "", "workspace-dot", "");
      v = 0.0;
      if (dot.lookup_length ("min-width", &v))
        g_panel_metrics.ws_dot = (int)(v + 0.5);
    }
  }
  return g_panel_metrics;
}

static int panel_height (void) { return panel_metrics ().panel_h; }
static int status_icon_size (void) { return panel_metrics ().status_icon; }
static int status_indicators_spacing (void) { return panel_metrics ().indicators_spacing; }
static int workspace_dot_size (void) { return panel_metrics ().ws_dot; }

// --- Activities button & continuous workspace indicators --------------------
//
// Faithful port of gnome-shell js/ui/panel.js WorkspaceDot + WorkspaceIndicators
// + ActivitiesButton:
//   - Draws the rounded pill highlight (inset 3px) driven in lockstep with
//     overview.cpp's eased overview_progress [0..1] plus 150ms ease-out hover.
//   - Draws continuous morphing workspace dots using the exact upstream
//     expansion = clamp(1 - |i - active_pos|, 0, 1) formula: width morphs
//     between 1.0x and widthMultiplier (3.625 / 3.25 / 2.75), scale between
//     0.75 and 1.0, opacity between 0.50 and 1.0. Total width is invariant
//     across transitions so switching workspaces causes zero layout jitter.

constexpr int kActivitiesDotSpacing = 5;
constexpr int kActivitiesPadX = 18;  // 3px border + 12px hpadding + 3px box pad
constexpr double kActivitiesPillInset = 3.0;
constexpr double kActivitiesHoverMs = 150.0;
constexpr double kActivitiesWsSwitchMs = 250.0;
constexpr double kActivitiesDotScaleInMs = 300.0;

typedef struct {
  GtkWidget parent_instance;
  int dot_count;
  bool initialized;
  double display_pos;
  double target_pos;
  double pos_anim_from;
  gint64 pos_anim_start_us;
  bool pos_anim_active;
  bool external_scroll;

  double overview_progress;
  double hover_progress;
  double hover_from;
  double hover_to;
  gint64 hover_start_us;
  bool hover_anim_active;
  bool pressed;

  int prev_dot_count;
  double count_appear_progress;
  gint64 count_appear_start_us;
  bool count_appear_active;

  guint tick_id;
} WinomeActivitiesBtn;

typedef struct {
  GtkWidgetClass parent_class;
} WinomeActivitiesBtnClass;

#define WINOME_TYPE_ACTIVITIES_BTN (winome_activities_btn_get_type ())
#define WINOME_ACTIVITIES_BTN(obj) (G_TYPE_CHECK_INSTANCE_CAST ((obj), \
                                     WINOME_TYPE_ACTIVITIES_BTN, WinomeActivitiesBtn))

G_DEFINE_TYPE (WinomeActivitiesBtn, winome_activities_btn, GTK_TYPE_WIDGET)

static gboolean
winome_activities_btn_tick (GtkWidget *widget, GdkFrameClock *clock,
                            gpointer user_data G_GNUC_UNUSED)
{
  WinomeActivitiesBtn *self = WINOME_ACTIVITIES_BTN (widget);
  const gint64 now_us = gdk_frame_clock_get_frame_time (clock);
  bool keep_running = false;

  if (self->hover_anim_active) {
    const double t = std::clamp (
        (now_us - self->hover_start_us) / 1000.0 / kActivitiesHoverMs,
        0.0, 1.0);
    const double e = winome::ease_sample (winome::Ease::ease_out_quad, t);
    self->hover_progress =
        self->hover_from + (self->hover_to - self->hover_from) * e;
    if (t >= 1.0) {
      self->hover_progress = self->hover_to;
      self->hover_anim_active = false;
    } else {
      keep_running = true;
    }
  }

  if (self->pos_anim_active && !self->external_scroll) {
    const double t = std::clamp (
        (now_us - self->pos_anim_start_us) / 1000.0 / kActivitiesWsSwitchMs,
        0.0, 1.0);
    const double e = winome::ease_sample (winome::Ease::ease_out_cubic, t);
    self->display_pos =
        self->pos_anim_from + (self->target_pos - self->pos_anim_from) * e;
    if (t >= 1.0) {
      self->display_pos = self->target_pos;
      self->pos_anim_active = false;
    } else {
      keep_running = true;
    }
  } else if (self->external_scroll) {
    self->pos_anim_active = false;
  }

  if (self->count_appear_active) {
    const double t = std::clamp (
        (now_us - self->count_appear_start_us) / 1000.0 / kActivitiesDotScaleInMs,
        0.0, 1.0);
    self->count_appear_progress =
        winome::ease_sample (winome::Ease::ease_out_cubic, t);
    if (t >= 1.0) {
      self->count_appear_progress = 1.0;
      self->count_appear_active = false;
    } else {
      keep_running = true;
    }
  }

  gtk_widget_queue_draw (widget);
  if (!keep_running) {
    self->tick_id = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

static void
winome_activities_btn_ensure_tick (WinomeActivitiesBtn *self)
{
  if (self->tick_id == 0) {
    self->tick_id = gtk_widget_add_tick_callback (
        GTK_WIDGET (self), winome_activities_btn_tick, nullptr, nullptr);
  }
}

static void
winome_activities_btn_measure (GtkWidget *widget,
                               GtkOrientation orientation,
                               int for_size G_GNUC_UNUSED,
                               int *minimum, int *natural,
                               int *minimum_baseline, int *natural_baseline)
{
  WinomeActivitiesBtn *self = WINOME_ACTIVITIES_BTN (widget);
  const int dot_size = workspace_dot_size ();
  if (orientation == GTK_ORIENTATION_HORIZONTAL) {
    double dots_w = 0.0;
    winome::compute_workspace_dot_metrics (
        std::max (self->dot_count, 1), 0.0, dot_size, kActivitiesDotSpacing,
        &dots_w);
    const int total = static_cast<int> (std::lround (dots_w)) + 2 * kActivitiesPadX;
    *minimum = total;
    *natural = total;
  } else {
    const int h = panel_height ();
    *minimum = std::min (dot_size + 6, h);
    *natural = h;
  }
  if (minimum_baseline)
    *minimum_baseline = -1;
  if (natural_baseline)
    *natural_baseline = -1;
}

static void
winome_activities_btn_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  WinomeActivitiesBtn *self = WINOME_ACTIVITIES_BTN (widget);
  const int w = gtk_widget_get_width (widget);
  const int h = gtk_widget_get_height (widget);
  if (w <= 0 || h <= 0)
    return;

  double pill_alpha = 0.0;
  winome::compute_panel_overview_colors (self->overview_progress,
                                         self->hover_progress,
                                         self->pressed,
                                         nullptr, nullptr, nullptr,
                                         &pill_alpha);
  if (pill_alpha > 0.002 && w > 6 && h > 6) {
    const float inset = static_cast<float> (kActivitiesPillInset);
    const float pw = static_cast<float> (w) - 2.0f * inset;
    const float ph = static_cast<float> (h) - 2.0f * inset;
    graphene_rect_t prect;
    graphene_rect_init (&prect, inset, inset, pw, ph);
    GskRoundedRect pill_clip;
    gsk_rounded_rect_init_from_rect (&pill_clip, &prect, ph * 0.5f);
    gtk_snapshot_push_rounded_clip (snapshot, &pill_clip);
    GdkRGBA fill = {250.0f / 255.0f, 250.0f / 255.0f, 251.0f / 255.0f,
                    static_cast<float> (pill_alpha)};
    gtk_snapshot_append_color (snapshot, &fill, &prect);
    gtk_snapshot_pop (snapshot);
  }

  const int count = std::max (self->dot_count, 1);
  const int dot_size = workspace_dot_size ();
  double dots_w = 0.0;
  const auto metrics = winome::compute_workspace_dot_metrics (
      count, self->display_pos, dot_size, kActivitiesDotSpacing, &dots_w);
  const double start_x = (static_cast<double> (w) - dots_w) * 0.5;
  const double cy = static_cast<double> (h) * 0.5;

  for (int i = 0; i < static_cast<int> (metrics.size ()); ++i) {
    const auto &m = metrics[static_cast<size_t> (i)];
    const double appear =
        (self->count_appear_active && i >= self->prev_dot_count)
            ? self->count_appear_progress
            : 1.0;
    const double dw = m.draw_w * appear;
    const double dh = m.draw_h * appear;
    if (dw < 0.5 || dh < 0.5)
      continue;
    const double cx = start_x + m.slot_x + m.slot_w * 0.5;
    graphene_rect_t drect;
    graphene_rect_init (&drect,
                        static_cast<float> (cx - dw * 0.5),
                        static_cast<float> (cy - dh * 0.5),
                        static_cast<float> (dw),
                        static_cast<float> (dh));
    GskRoundedRect dclip;
    gsk_rounded_rect_init_from_rect (&dclip, &drect,
                                     static_cast<float> (dh * 0.5));
    gtk_snapshot_push_rounded_clip (snapshot, &dclip);
    GdkRGBA dot_col = {1.0f, 1.0f, 1.0f,
                       static_cast<float> (m.opacity * appear)};
    gtk_snapshot_append_color (snapshot, &dot_col, &drect);
    gtk_snapshot_pop (snapshot);
  }
}

static void
winome_activities_btn_dispose (GObject *obj)
{
  WinomeActivitiesBtn *self = WINOME_ACTIVITIES_BTN (obj);
  if (self->tick_id != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->tick_id);
    self->tick_id = 0;
  }
  G_OBJECT_CLASS (winome_activities_btn_parent_class)->dispose (obj);
}

static void
winome_activities_btn_init (WinomeActivitiesBtn *self)
{
  self->dot_count = 1;
  self->initialized = false;
  self->display_pos = 0.0;
  self->target_pos = 0.0;
  self->pos_anim_from = 0.0;
  self->pos_anim_start_us = 0;
  self->pos_anim_active = false;
  self->external_scroll = false;
  self->overview_progress = 0.0;
  self->hover_progress = 0.0;
  self->hover_from = 0.0;
  self->hover_to = 0.0;
  self->hover_start_us = 0;
  self->hover_anim_active = false;
  self->pressed = false;
  self->prev_dot_count = 1;
  self->count_appear_progress = 1.0;
  self->count_appear_start_us = 0;
  self->count_appear_active = false;
  self->tick_id = 0;
}

static void
winome_activities_btn_class_init (WinomeActivitiesBtnClass *klass)
{
  GObjectClass *obj_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  obj_class->dispose = winome_activities_btn_dispose;
  widget_class->measure = winome_activities_btn_measure;
  widget_class->snapshot = winome_activities_btn_snapshot;
}

static void
winome_activities_btn_set_hover (WinomeActivitiesBtn *self, bool hovered)
{
  const double want = hovered ? 1.0 : 0.0;
  if (std::fabs (self->hover_to - want) < 1e-4 &&
      (self->hover_anim_active || std::fabs (self->hover_progress - want) < 1e-4)) {
    return;
  }
  self->hover_from = self->hover_progress;
  self->hover_to = want;
  GdkFrameClock *clock = gtk_widget_get_frame_clock (GTK_WIDGET (self));
  self->hover_start_us = clock ? gdk_frame_clock_get_frame_time (clock)
                               : g_get_monotonic_time ();
  self->hover_anim_active = true;
  winome_activities_btn_ensure_tick (self);
}

static void
winome_activities_btn_set_overview_progress (GtkWidget *widget, double progress)
{
  if (widget == nullptr)
    return;
  WinomeActivitiesBtn *self = WINOME_ACTIVITIES_BTN (widget);
  const double p = std::clamp (progress, 0.0, 1.0);
  if (std::fabs (self->overview_progress - p) < 1e-4)
    return;
  self->overview_progress = p;
  gtk_widget_queue_draw (widget);
}

static void
winome_activities_btn_set_desktop (GtkWidget *widget, int count, int active)
{
  if (widget == nullptr)
    return;
  WinomeActivitiesBtn *self = WINOME_ACTIVITIES_BTN (widget);
  if (count < 1)
    count = 1;
  if (active < 0 || active >= count)
    active = 0;

  const bool count_changed = (self->dot_count != count);
  if (count_changed) {
    if (self->initialized && count > self->dot_count) {
      self->prev_dot_count = self->dot_count;
      self->count_appear_progress = 0.0;
      GdkFrameClock *clock = gtk_widget_get_frame_clock (widget);
      self->count_appear_start_us = clock ? gdk_frame_clock_get_frame_time (clock)
                                          : g_get_monotonic_time ();
      self->count_appear_active = true;
      winome_activities_btn_ensure_tick (self);
    } else {
      self->prev_dot_count = count;
      self->count_appear_active = false;
      self->count_appear_progress = 1.0;
    }
    self->dot_count = count;
    self->display_pos =
        std::clamp (self->display_pos, 0.0, static_cast<double> (count - 1));
    gtk_widget_queue_resize (widget);
  }

  const double target = static_cast<double> (active);
  if (!self->initialized) {
    self->initialized = true;
    self->display_pos = target;
    self->target_pos = target;
    self->pos_anim_active = false;
    gtk_widget_queue_draw (widget);
    return;
  }

  if (self->external_scroll) {
    self->target_pos = target;
    if (count_changed)
      gtk_widget_queue_draw (widget);
    return;
  }

  if (std::fabs (self->target_pos - target) > 1e-4 ||
      (!self->pos_anim_active && std::fabs (self->display_pos - target) > 1e-4)) {
    self->pos_anim_from = self->display_pos;
    self->target_pos = target;
    GdkFrameClock *clock = gtk_widget_get_frame_clock (widget);
    self->pos_anim_start_us = clock ? gdk_frame_clock_get_frame_time (clock)
                                    : g_get_monotonic_time ();
    self->pos_anim_active = true;
    winome_activities_btn_ensure_tick (self);
  } else if (count_changed) {
    gtk_widget_queue_draw (widget);
  }
}

static HMONITOR widget_monitor_handle (GtkWidget *widget);

static void
winome_activities_btn_set_scroll (GtkWidget *widget, int count, double position)
{
  if (widget == nullptr)
    return;
  WinomeActivitiesBtn *self = WINOME_ACTIVITIES_BTN (widget);
  if (position < 0.0) {
    self->external_scroll = false;
    HMONITOR mon = widget_monitor_handle (widget);
    winome_activities_btn_set_desktop (
        widget, winome::ws::count_for_monitor (mon),
        winome::ws::active_for_monitor (mon));
    return;
  }

  if (count < 1)
    count = 1;
  const bool count_changed = (self->dot_count != count);
  if (count_changed) {
    if (self->initialized && count > self->dot_count) {
      self->prev_dot_count = self->dot_count;
      self->count_appear_progress = 0.0;
      GdkFrameClock *clock = gtk_widget_get_frame_clock (widget);
      self->count_appear_start_us = clock ? gdk_frame_clock_get_frame_time (clock)
                                          : g_get_monotonic_time ();
      self->count_appear_active = true;
      winome_activities_btn_ensure_tick (self);
    } else {
      self->prev_dot_count = count;
      self->count_appear_active = false;
      self->count_appear_progress = 1.0;
    }
    self->dot_count = count;
    gtk_widget_queue_resize (widget);
  }

  self->initialized = true;
  self->external_scroll = true;
  self->pos_anim_active = false;
  const double clamped =
      std::clamp (position, 0.0, static_cast<double> (count - 1));
  if (count_changed || std::fabs (self->display_pos - clamped) > 1e-4) {
    self->display_pos = clamped;
    self->target_pos = clamped;
    gtk_widget_queue_draw (widget);
  }
}

static void
on_activities_pressed (GtkGestureClick *gesture G_GNUC_UNUSED,
                       int n_press G_GNUC_UNUSED,
                       double x G_GNUC_UNUSED, double y G_GNUC_UNUSED,
                       gpointer user_data)
{
  WinomeActivitiesBtn *self = WINOME_ACTIVITIES_BTN (user_data);
  self->pressed = true;
  gtk_widget_queue_draw (GTK_WIDGET (self));
}

static HMONITOR
widget_monitor_handle (GtkWidget *widget)
{
  if (widget == nullptr)
    return nullptr;
  GtkWidget *root = GTK_WIDGET (gtk_widget_get_root (widget));
  if (root == nullptr)
    return nullptr;
  GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (root));
  if (surf == nullptr)
    return nullptr;
  HWND hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surf));
  if (hwnd == nullptr || !IsWindow (hwnd))
    return nullptr;
  return MonitorFromWindow (hwnd, MONITOR_DEFAULTTONEAREST);
}

static void
on_activities_released (GtkGestureClick *gesture G_GNUC_UNUSED,
                        int n_press G_GNUC_UNUSED,
                        double x, double y,
                        gpointer user_data)
{
  WinomeActivitiesBtn *self = WINOME_ACTIVITIES_BTN (user_data);
  const bool was_pressed = self->pressed;
  self->pressed = false;
  gtk_widget_queue_draw (GTK_WIDGET (self));
  const int w = gtk_widget_get_width (GTK_WIDGET (self));
  const int h = gtk_widget_get_height (GTK_WIDGET (self));
  if (was_pressed && x >= 0.0 && x <= w && y >= 0.0 && y <= h) {
    HMONITOR mon = widget_monitor_handle (GTK_WIDGET (self));
    winome::toggle_overview_for_monitor ("activities-button", mon);
  }
}

static void
on_activities_stopped (GtkGestureClick *gesture G_GNUC_UNUSED,
                       gpointer user_data)
{
  WinomeActivitiesBtn *self = WINOME_ACTIVITIES_BTN (user_data);
  if (self->pressed) {
    self->pressed = false;
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }
}

static void
on_activities_enter (GtkEventControllerMotion *ctrl G_GNUC_UNUSED,
                     double x G_GNUC_UNUSED, double y G_GNUC_UNUSED,
                     gpointer user_data)
{
  winome_activities_btn_set_hover (WINOME_ACTIVITIES_BTN (user_data), true);
}

static void
on_activities_leave (GtkEventControllerMotion *ctrl G_GNUC_UNUSED,
                     gpointer user_data)
{
  winome_activities_btn_set_hover (WINOME_ACTIVITIES_BTN (user_data), false);
}

static gint64 g_last_activities_scroll_us = 0;
static double g_activities_scroll_accum = 0.0;
static HMONITOR g_activities_pending_mon = nullptr;
static int g_activities_pending_ws = -1;
static gint64 g_activities_pending_until_us = 0;

static gboolean
on_activities_scroll (GtkEventControllerScroll *ctrl G_GNUC_UNUSED,
                      double dx, double dy,
                      gpointer user_data)
{
  double delta = (fabs (dy) >= fabs (dx)) ? dy : dx;
  if (fabs (delta) < 1e-4)
    return GDK_EVENT_PROPAGATE;
  const gint64 now_us = g_get_monotonic_time ();
  const int step = winome::resolve_workspace_scroll_step (
      delta, now_us - g_last_activities_scroll_us, &g_activities_scroll_accum,
      150000, 150000);
  if (step == 0)
    return GDK_EVENT_STOP;
  g_last_activities_scroll_us = now_us;

  HMONITOR mon = widget_monitor_handle (GTK_WIDGET (user_data));
  // When Overview is open on this monitor, drive OverviewView directly so
  // scrolling the top bar gets the exact same 0ms live retargeting + coalesced
  // async workspace commit.
  if (winome::overview_switch_workspace_delta (mon, step))
    return GDK_EVENT_STOP;

  const int count = winome::ws::count_for_monitor (mon);
  const int live_cur = winome::ws::active_for_monitor (mon);
  if (count <= 1 || live_cur < 0)
    return GDK_EVENT_STOP;
  const bool use_pending =
      (g_activities_pending_mon == mon && g_activities_pending_ws >= 0 &&
       g_activities_pending_ws < count &&
       now_us < g_activities_pending_until_us);
  const int base = use_pending ? g_activities_pending_ws : live_cur;
  const int target = base + step;
  if (target < 0 || target >= count)
    return GDK_EVENT_STOP;

  g_activities_pending_mon = mon;
  g_activities_pending_ws = target;
  g_activities_pending_until_us = now_us + 450000;
  // Immediate visual feedback on the top-bar workspace pill + non-blocking
  // coalesced OS switch (zero GTK main-thread COM stall).
  winome_shell_panel_set_workspace_scroll_for_monitor (
      winome::ws::effective_mode () == winome::ws::MultiMonitorWorkspaceMode::Span
          ? nullptr
          : mon,
      count, static_cast<double> (target));
  winome::ws::switch_to_async (mon, target);
  return GDK_EVENT_STOP;
}

static GtkWidget *
create_activities_button (GtkWidget **out_indicators)
{
  GtkWidget *button =
      GTK_WIDGET (g_object_new (WINOME_TYPE_ACTIVITIES_BTN, NULL));
  gtk_widget_add_css_class (button, "panel-button");
  gtk_widget_set_name (button, "panelActivities");
  gtk_widget_set_focus_on_click (button, FALSE);
  gtk_widget_set_vexpand (button, TRUE);

  if (out_indicators != nullptr)
    *out_indicators = button;

  GtkGesture *click = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (click), GDK_BUTTON_PRIMARY);
  g_signal_connect (click, "pressed", G_CALLBACK (on_activities_pressed),
                    button);
  g_signal_connect (click, "released", G_CALLBACK (on_activities_released),
                    button);
  g_signal_connect (click, "stopped", G_CALLBACK (on_activities_stopped),
                    button);
  gtk_widget_add_controller (button, GTK_EVENT_CONTROLLER (click));

  GtkEventController *motion = gtk_event_controller_motion_new ();
  g_signal_connect (motion, "enter", G_CALLBACK (on_activities_enter), button);
  g_signal_connect (motion, "leave", G_CALLBACK (on_activities_leave), button);
  gtk_widget_add_controller (button, motion);

  GtkEventController *scroll = gtk_event_controller_scroll_new (
      GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
  g_signal_connect (scroll, "scroll", G_CALLBACK (on_activities_scroll),
                    button);
  gtk_widget_add_controller (button, scroll);

  return button;
}

// --- Panel layout -----------------------------------------------------------
//
// Port of Panel.vfunc_allocate()/vfunc_get_preferred_width() from panel.js.
// Three children (start/center/end boxes) are laid out with the center box
// placed exactly at ceil(sideWidth) and the sides clamped to their natural
// widths.

struct PanelMirrorHost {
  HWND panel_hwnd = nullptr;
  HWND mirror_hwnd = nullptr;
  HDC mem_dc = nullptr;
  HBITMAP dib = nullptr;
  HGDIOBJ old_bmp = nullptr;
  void *bits = nullptr;
  cairo_surface_t *cairo_surf = nullptr;
  int dib_w = 0;
  int dib_h = 0;
  bool has_painted_frame = false;
  bool pinned = false;
};

static std::vector<PanelMirrorHost *> g_panel_mirrors;
static constexpr const wchar_t *kPanelMirrorClassName = L"WINOME_PanelMirror";
static bool g_panel_mirror_class_registered = false;

static LRESULT CALLBACK
panel_mirror_wndproc (HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  if (msg == WM_NCHITTEST)
    return HTTRANSPARENT;
  if (msg == WM_MOUSEACTIVATE)
    return MA_NOACTIVATE;
  if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) {
    auto *m = reinterpret_cast<PanelMirrorHost *> (
        GetWindowLongPtrW (hwnd, GWLP_USERDATA));
    if (m != nullptr && m->panel_hwnd != nullptr && IsWindow (m->panel_hwnd))
      return SendMessageW (m->panel_hwnd, msg, wParam, lParam);
    return 0;
  }
  if (msg == WM_ERASEBKGND)
    return 1;
  if (msg == WM_CLOSE)
    return 0;
  if (msg == WM_SYSCOMMAND) {
    if (winome::should_block_overlay_syscommand (wParam, true))
      return 0;
  }
  if (msg == WM_PAINT) {
    PAINTSTRUCT ps {};
    HDC hdc = BeginPaint (hwnd, &ps);
    auto *m = reinterpret_cast<PanelMirrorHost *> (
        GetWindowLongPtrW (hwnd, GWLP_USERDATA));
    if (hdc != nullptr && m != nullptr && m->mem_dc != nullptr &&
        m->dib_w > 0 && m->dib_h > 0) {
      const int pw = ps.rcPaint.right - ps.rcPaint.left;
      const int ph = ps.rcPaint.bottom - ps.rcPaint.top;
      if (pw > 0 && ph > 0) {
        BitBlt (hdc, ps.rcPaint.left, ps.rcPaint.top, pw, ph,
                m->mem_dc, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
      }
    }
    EndPaint (hwnd, &ps);
    return 0;
  }
  return DefWindowProcW (hwnd, msg, wParam, lParam);
}

static void
panel_mirror_free_dib (PanelMirrorHost *m)
{
  if (m == nullptr)
    return;
  if (m->cairo_surf != nullptr) {
    cairo_surface_destroy (m->cairo_surf);
    m->cairo_surf = nullptr;
  }
  if (m->mem_dc != nullptr) {
    if (m->old_bmp != nullptr) {
      SelectObject (m->mem_dc, m->old_bmp);
      m->old_bmp = nullptr;
    }
    DeleteDC (m->mem_dc);
    m->mem_dc = nullptr;
  }
  if (m->dib != nullptr) {
    DeleteObject (m->dib);
    m->dib = nullptr;
  }
  m->bits = nullptr;
  m->dib_w = 0;
  m->dib_h = 0;
}

static bool
panel_mirror_ensure_dib (PanelMirrorHost *m, int w, int h)
{
  if (m == nullptr || w <= 0 || h <= 0)
    return false;
  if (m->dib_w == w && m->dib_h == h && m->cairo_surf != nullptr &&
      m->mem_dc != nullptr && m->dib != nullptr) {
    return true;
  }
  panel_mirror_free_dib (m);
  HDC screen_dc = GetDC (nullptr);
  if (screen_dc == nullptr)
    return false;
  HDC mem_dc = CreateCompatibleDC (screen_dc);
  ReleaseDC (nullptr, screen_dc);
  if (mem_dc == nullptr)
    return false;

  BITMAPINFO bmi {};
  bmi.bmiHeader.biSize = sizeof (BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = w;
  bmi.bmiHeader.biHeight = -h;  // top-down 32-bit BGRX matching Cairo RGB24
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;

  void *bits = nullptr;
  HBITMAP dib = CreateDIBSection (mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (dib == nullptr || bits == nullptr) {
    DeleteDC (mem_dc);
    return false;
  }
  HGDIOBJ old_bmp = SelectObject (mem_dc, dib);
  cairo_surface_t *surf = cairo_image_surface_create_for_data (
      static_cast<unsigned char *> (bits), CAIRO_FORMAT_RGB24, w, h, w * 4);
  if (surf == nullptr || cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
    if (surf != nullptr)
      cairo_surface_destroy (surf);
    SelectObject (mem_dc, old_bmp);
    DeleteObject (dib);
    DeleteDC (mem_dc);
    return false;
  }

  m->mem_dc = mem_dc;
  m->dib = dib;
  m->old_bmp = old_bmp;
  m->bits = bits;
  m->cairo_surf = surf;
  m->dib_w = w;
  m->dib_h = h;
  return true;
}

static bool
panel_mirror_ensure_hwnd (PanelMirrorHost *m, HWND panel_hwnd)
{
  if (m == nullptr || panel_hwnd == nullptr || !IsWindow (panel_hwnd))
    return false;
  m->panel_hwnd = panel_hwnd;
  if (m->mirror_hwnd != nullptr && IsWindow (m->mirror_hwnd))
    return true;

  HINSTANCE inst = GetModuleHandleW (nullptr);
  if (!g_panel_mirror_class_registered) {
    WNDCLASSEXW wc {};
    wc.cbSize = sizeof (wc);
    wc.lpfnWndProc = panel_mirror_wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW (nullptr, IDC_ARROW);
    wc.lpszClassName = kPanelMirrorClassName;
    if (RegisterClassExW (&wc) != 0 ||
        GetLastError () == ERROR_CLASS_ALREADY_EXISTS) {
      g_panel_mirror_class_registered = true;
    }
  }

  // Intentionally omit WS_EX_NOREDIRECTIONBITMAP, WS_EX_LAYERED, AND
  // WS_EX_TRANSPARENT so DWM treats the mirror as a 100% opaque GDI Plane-0
  // window (preventing continuous flicker and permanent vanish on Intel MPO
  // plane dropouts), while same-thread WM_NCHITTEST -> HTTRANSPARENT passes
  // 100% of native GTK4 mouse/touch/DnD input straight through to the panel.
  HWND hwnd = CreateWindowExW (
      WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
      kPanelMirrorClassName, L"WINOME Panel Mirror",
      WS_POPUP | WS_CLIPSIBLINGS,
      0, 0, 1, 1,
      nullptr, nullptr, inst, nullptr);
  if (hwnd == nullptr)
    return false;

  SetWindowLongPtrW (hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR> (m));
  BOOL disable_trans = TRUE;
  DwmSetWindowAttribute (hwnd, DWMWA_TRANSITIONS_FORCEDISABLED,
                         &disable_trans, sizeof (disable_trans));
  BOOL excl_peek = TRUE;
  DwmSetWindowAttribute (hwnd, DWMWA_EXCLUDED_FROM_PEEK,
                         &excl_peek, sizeof (excl_peek));
  m->mirror_hwnd = hwnd;
  m->pinned = false;
  winome::vd::pin_window_async (hwnd);
  m->pinned = true;
  return true;
}

static void
panel_mirror_sync_geometry (PanelMirrorHost *m, bool force_blit)
{
  if (m == nullptr || m->panel_hwnd == nullptr || !IsWindow (m->panel_hwnd) ||
      m->mirror_hwnd == nullptr || !IsWindow (m->mirror_hwnd)) {
    return;
  }

  const bool panel_vis = IsWindowVisible (m->panel_hwnd) != FALSE;
  BOOL panel_cloaked = FALSE;
  DwmGetWindowAttribute (m->panel_hwnd, DWMWA_CLOAKED, &panel_cloaked,
                         sizeof (panel_cloaked));
  RECT pr {};
  if (!GetWindowRect (m->panel_hwnd, &pr))
    pr = RECT {0, 0, 0, 0};

  const bool mirror_vis = IsWindowVisible (m->mirror_hwnd) != FALSE;
  const bool mirror_topmost =
      (GetWindowLongPtrW (m->mirror_hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
  RECT mr {};
  if (!GetWindowRect (m->mirror_hwnd, &mr))
    mr = RECT {0, 0, 0, 0};
  const bool directly_above =
      (GetWindow (m->panel_hwnd, GW_HWNDPREV) == m->mirror_hwnd);

  const winome::PanelMirrorRect pm_pr {pr.left, pr.top, pr.right, pr.bottom};
  const winome::PanelMirrorRect pm_mr {mr.left, mr.top, mr.right, mr.bottom};
  const winome::PanelMirrorSyncPlan plan =
      winome::compute_panel_mirror_sync_plan (
          panel_vis, panel_cloaked != FALSE, pm_pr,
          mirror_vis, mirror_topmost, pm_mr, directly_above,
          m->has_painted_frame);

  if (plan.should_hide) {
    ShowWindow (m->mirror_hwnd, SW_HIDE);
    return;
  }
  if (!plan.should_show && !mirror_vis)
    return;

  if (plan.needs_set_window_pos) {
    HMONITOR pmon = MonitorFromWindow (m->panel_hwnd, MONITOR_DEFAULTTONEAREST);
    auto &layers = winome::ShellLayerManager::instance ();
    layers.register_window (m->panel_hwnd, winome::ShellLayerBand::L4b_PanelHost,
                            pmon, 0, /*bump_activation=*/false);
    if (directly_above && mirror_topmost) {
      const int pw = pr.right - pr.left;
      const int ph = pr.bottom - pr.top;
      UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOZORDER;
      if (plan.should_show)
        flags |= SWP_SHOWWINDOW;
      layers.register_window (m->mirror_hwnd,
                              winome::ShellLayerBand::L4a_PanelMirror, pmon, 0,
                              /*bump_activation=*/false);
      SetWindowPos (m->mirror_hwnd, nullptr, pr.left, pr.top, pw, ph, flags);
    } else {
      layers.place_and_commit (m->mirror_hwnd,
                               winome::ShellLayerBand::L4a_PanelMirror, pmon,
                               &pr, plan.should_show, /*activate=*/false, 0,
                               /*bump_activation=*/false);
    }
    if (plan.should_show)
      force_blit = true;
  }

  if (force_blit && m->mem_dc != nullptr && m->dib_w > 0 && m->dib_h > 0 &&
      IsWindowVisible (m->mirror_hwnd)) {
    HDC wdc = GetDC (m->mirror_hwnd);
    if (wdc != nullptr) {
      BitBlt (wdc, 0, 0, m->dib_w, m->dib_h, m->mem_dc, 0, 0, SRCCOPY);
      ReleaseDC (m->mirror_hwnd, wdc);
      ValidateRect (m->mirror_hwnd, nullptr);
    }
  }
}

static void
panel_mirror_destroy (PanelMirrorHost *m)
{
  if (m == nullptr)
    return;
  g_panel_mirrors.erase (
      std::remove (g_panel_mirrors.begin (), g_panel_mirrors.end (), m),
      g_panel_mirrors.end ());
  if (m->mirror_hwnd != nullptr) {
    winome::ShellLayerManager::instance ().unregister_window (m->mirror_hwnd);
    if (IsWindow (m->mirror_hwnd)) {
      SetWindowLongPtrW (m->mirror_hwnd, GWLP_USERDATA, 0);
      DestroyWindow (m->mirror_hwnd);
    }
    m->mirror_hwnd = nullptr;
  }
  panel_mirror_free_dib (m);
  delete m;
}

typedef struct {
  GtkWidget parent_instance;
  GtkWidget *start;
  GtkWidget *center;
  GtkWidget *end;
  double overview_progress;
  winome::PanelOverviewTransition overview_anim;
  guint overview_tick_id;
  PanelMirrorHost *mirror;
} WinomePanelLayout;

typedef struct {
  GtkWidgetClass parent_class;
} WinomePanelLayoutClass;

#define WINOME_PANEL_LAYOUT(obj) (G_TYPE_CHECK_INSTANCE_CAST ((obj), \
                                   WINOME_TYPE_PANEL_LAYOUT, WinomePanelLayout))

G_DEFINE_TYPE (WinomePanelLayout, winome_panel_layout, GTK_TYPE_WIDGET)

static void
winome_panel_layout_measure (GtkWidget *widget,
                             GtkOrientation orientation,
                             int for_size,
                             int *minimum, int *natural,
                             int *minimum_baseline, int *natural_baseline)
{
  WinomePanelLayout *self = WINOME_PANEL_LAYOUT (widget);
  GtkWidget *children[] = {self->start, self->center, self->end};

  int min_sum = 0, nat_sum = 0;
  int min_max = 0, nat_max = 0;

  for (int i = 0; i < 3; i++) {
    if (children[i] == nullptr)
      continue;
    int cmin = 0, cnat = 0;
    gtk_widget_measure (children[i], orientation, for_size,
                        &cmin, &cnat, nullptr, nullptr);
    if (orientation == GTK_ORIENTATION_HORIZONTAL) {
      min_sum += cmin;
      nat_sum += cnat;
    } else {
      min_max = MAX (min_max, cmin);
      nat_max = MAX (nat_max, cnat);
    }
  }

  if (orientation == GTK_ORIENTATION_HORIZONTAL) {
    *minimum = min_sum;
    *natural = nat_sum;
  } else {
    // Cap requested panel height to the theme bar height so font fallback or
    // child widgets never expand the top bar HWND beyond reserved workarea.
    const int h = panel_height ();
    *minimum = MIN (min_max, h);
    *natural = h;
  }

  if (minimum_baseline)
    *minimum_baseline = -1;
  if (natural_baseline)
    *natural_baseline = -1;
}

static void
winome_panel_layout_size_allocate (GtkWidget *widget,
                                   int width, int height, int baseline)
{
  WinomePanelLayout *self = WINOME_PANEL_LAYOUT (widget);
  GtkWidget *left = self->start;
  GtkWidget *center = self->center;
  GtkWidget *right = self->end;

  int left_nat = 0, center_nat = 0, right_nat = 0;
  if (left)
    gtk_widget_measure (left, GTK_ORIENTATION_HORIZONTAL, -1,
                        nullptr, &left_nat, nullptr, nullptr);
  if (center)
    gtk_widget_measure (center, GTK_ORIENTATION_HORIZONTAL, -1,
                        nullptr, &center_nat, nullptr, nullptr);
  if (right)
    gtk_widget_measure (right, GTK_ORIENTATION_HORIZONTAL, -1,
                        nullptr, &right_nat, nullptr, nullptr);

  // The panel spans the full primary monitor work area, so the center offset
  // from panel.js (work-area relative to the monitor) is always 0.
  int side = MAX (0, (width - center_nat) / 2);
  gboolean rtl = gtk_widget_get_direction (widget) == GTK_TEXT_DIR_RTL;

  GtkAllocation alloc;
  alloc.y = 0;
  alloc.height = height;

  if (left) {
    alloc.width = MIN (side, left_nat);
    alloc.x = rtl ? MAX (width - alloc.width, 0) : 0;
    gtk_widget_size_allocate (left, &alloc, baseline);
  }

  if (center) {
    alloc.width = center_nat;
    alloc.x = rtl ? (width - (int)ceil ((double)side) - center_nat)
                  : (int)ceil ((double)side);
    gtk_widget_size_allocate (center, &alloc, baseline);
  }

  if (right) {
    alloc.width = MIN (side, right_nat);
    alloc.x = rtl ? 0 : MAX (width - alloc.width, 0);
    gtk_widget_size_allocate (right, &alloc, baseline);
  }
}

static bool
panel_mirror_present_node (WinomePanelLayout *self,
                           GtkWidget *widget,
                           GskRenderNode *node,
                           int logical_w,
                           int logical_h)
{
  if (self == nullptr || widget == nullptr || node == nullptr ||
      logical_w <= 0 || logical_h <= 0) {
    return false;
  }
  GtkWidget *root = GTK_WIDGET (gtk_widget_get_root (widget));
  if (root == nullptr || !GTK_IS_NATIVE (root))
    return false;
  GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (root));
  if (surf == nullptr)
    return false;
  HWND panel_hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surf));
  if (panel_hwnd == nullptr || !IsWindow (panel_hwnd))
    return false;

  RECT pr {};
  if (!GetWindowRect (panel_hwnd, &pr))
    return false;
  const int phys_w = pr.right - pr.left;
  const int phys_h = pr.bottom - pr.top;
  if (phys_w <= 0 || phys_h <= 0)
    return false;

  if (self->mirror == nullptr) {
    self->mirror = new PanelMirrorHost ();
    g_panel_mirrors.push_back (self->mirror);
  }
  if (!panel_mirror_ensure_hwnd (self->mirror, panel_hwnd))
    return false;
  if (!panel_mirror_ensure_dib (self->mirror, phys_w, phys_h))
    return false;

  cairo_t *cr = cairo_create (self->mirror->cairo_surf);
  if (cr != nullptr) {
    const double sx = static_cast<double> (phys_w) / static_cast<double> (logical_w);
    const double sy = static_cast<double> (phys_h) / static_cast<double> (logical_h);
    if (std::fabs (sx - 1.0) > 1e-4 || std::fabs (sy - 1.0) > 1e-4)
      cairo_scale (cr, sx, sy);
    gsk_render_node_draw (node, cr);
    cairo_destroy (cr);
  }
  cairo_surface_flush (self->mirror->cairo_surf);

  // Fast path during Overview open/close animation: when the opaque Plane-0
  // mirror HWND is already visible at exact panel geometry, blit directly
  // without redundant per-frame DwmGetWindowAttribute/GetWindow Z-order probes
  // or synchronous GdiFlush().
  const bool fast_blit =
      self->overview_anim.animating && self->mirror->has_painted_frame &&
      self->mirror->mirror_hwnd != nullptr &&
      IsWindowVisible (self->mirror->mirror_hwnd) &&
      self->mirror->mem_dc != nullptr &&
      self->mirror->dib_w == phys_w && self->mirror->dib_h == phys_h;
  self->mirror->has_painted_frame = true;
  if (fast_blit) {
    HDC wdc = GetDC (self->mirror->mirror_hwnd);
    if (wdc != nullptr) {
      BitBlt (wdc, 0, 0, phys_w, phys_h, self->mirror->mem_dc, 0, 0, SRCCOPY);
      ReleaseDC (self->mirror->mirror_hwnd, wdc);
      ValidateRect (self->mirror->mirror_hwnd, nullptr);
    }
    return true;
  }
  panel_mirror_sync_geometry (self->mirror, true);
  return self->mirror->mirror_hwnd != nullptr &&
         IsWindowVisible (self->mirror->mirror_hwnd) != FALSE;
}

static void
winome_panel_layout_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  WinomePanelLayout *self = WINOME_PANEL_LAYOUT (widget);
  const int w = gtk_widget_get_width (widget);
  const int h = gtk_widget_get_height (widget);
  if (w > 0 && h > 0) {
    GtkSnapshot *sub = gtk_snapshot_new ();
    double r = 0.0, g = 0.0, b = 0.0;
    winome::compute_panel_overview_colors (self->overview_progress, 0.0, false,
                                           &r, &g, &b, nullptr);
    graphene_rect_t rect;
    graphene_rect_init (&rect, 0.0f, 0.0f, static_cast<float> (w),
                        static_cast<float> (h));
    GdkRGBA bg = {static_cast<float> (r), static_cast<float> (g),
                  static_cast<float> (b), 1.0f};
    gtk_snapshot_append_color (sub, &bg, &rect);
    GTK_WIDGET_CLASS (winome_panel_layout_parent_class)->snapshot (widget, sub);
    GskRenderNode *node = gtk_snapshot_free_to_node (sub);
    if (node != nullptr) {
      const bool mirror_presented =
          panel_mirror_present_node (self, widget, node, w, h);
      // While opaque Plane-0 mirror_hwnd covers panel_hwnd 100% during
      // intermediate Overview animation frames, skip redundant second CPU
      // rasterization + GDK DComp swap on hidden panel_hwnd; always paint
      // panel_hwnd normally on the settled frame (!overview_anim.animating).
      if (!self->overview_anim.animating || !mirror_presented)
        gtk_snapshot_append_node (snapshot, node);
      gsk_render_node_unref (node);
    }
    return;
  }
  GTK_WIDGET_CLASS (winome_panel_layout_parent_class)->snapshot (widget, snapshot);
}

static void
winome_panel_layout_dispose (GObject *object)
{
  WinomePanelLayout *self = WINOME_PANEL_LAYOUT (object);

  if (self->overview_tick_id != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->overview_tick_id);
    self->overview_tick_id = 0;
  }
  self->overview_anim.animating = false;

  panel_mirror_destroy (self->mirror);
  self->mirror = nullptr;

  g_clear_pointer (&self->start, gtk_widget_unparent);
  g_clear_pointer (&self->center, gtk_widget_unparent);
  g_clear_pointer (&self->end, gtk_widget_unparent);

  G_OBJECT_CLASS (winome_panel_layout_parent_class)->dispose (object);
}

static void
winome_panel_layout_init (WinomePanelLayout *self)
{
  self->overview_progress = 0.0;
  self->overview_anim = winome::PanelOverviewTransition{};
  self->overview_tick_id = 0;
  self->mirror = nullptr;
}

static void
winome_panel_layout_class_init (WinomePanelLayoutClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->dispose = winome_panel_layout_dispose;
  widget_class->measure = winome_panel_layout_measure;
  widget_class->size_allocate = winome_panel_layout_size_allocate;
  widget_class->snapshot = winome_panel_layout_snapshot;
}

static void
winome_panel_layout_set (GtkWidget *layout,
                         GtkWidget *start, GtkWidget *center, GtkWidget *end)
{
  WinomePanelLayout *self = WINOME_PANEL_LAYOUT (layout);

  g_clear_pointer (&self->start, gtk_widget_unparent);
  g_clear_pointer (&self->center, gtk_widget_unparent);
  g_clear_pointer (&self->end, gtk_widget_unparent);

  self->start = start;
  self->center = center;
  self->end = end;

  if (start != nullptr)
    gtk_widget_set_parent (start, layout);
  if (center != nullptr)
    gtk_widget_set_parent (center, layout);
  if (end != nullptr)
    gtk_widget_set_parent (end, layout);
}

// --- Clock ------------------------------------------------------------------

static gboolean
is_24h_clock (void)
{
  const auto &cfg = winome::get_config ();
  if (cfg.clock_format == "24h")
    return TRUE;
  if (cfg.clock_format == "12h")
    return FALSE;

  static gboolean s_cached_24h = FALSE;
  static gint64 s_cached_at_us = 0;
  const gint64 now_us = g_get_monotonic_time ();
  if (s_cached_at_us != 0 && (now_us - s_cached_at_us) < 30LL * 1000 * 1000)
    return s_cached_24h;

  wchar_t buf[8] = {};
  DWORD size = sizeof (buf);
  DWORD type = 0;
  HKEY key = NULL;
  gboolean result = FALSE;

  if (RegOpenKeyExW (HKEY_CURRENT_USER,
                     L"Control Panel\\International", 0, KEY_READ, &key)
      == ERROR_SUCCESS) {
    // Windows stores iTime as REG_SZ ("0" = 12h, "1" = 24h), not DWORD.
    LSTATUS status = RegQueryValueExW (key, L"iTime", NULL, &type,
                                       reinterpret_cast<BYTE *> (buf), &size);
    RegCloseKey (key);
    if (status == ERROR_SUCCESS && type == REG_SZ)
      result = (buf[0] == L'1') ? TRUE : FALSE;
  }

  s_cached_24h = result;
  s_cached_at_us = now_us;
  return result;
}

static gboolean
update_clock (gpointer data)
{
  if (data == nullptr || !GTK_IS_LABEL (data))
    return G_SOURCE_REMOVE;
  GtkLabel *clock = GTK_LABEL (data);
  GDateTime *now;
  gchar *text;

  now = g_date_time_new_now_local ();

  // Matches gnome-shell DateMenu clock formatting: date + time (e.g.
  // "12月26日 13:15" / "Dec 26  1:15 PM"), with optional weekday & seconds (#44).
  // GDateTime.format() emits UTF-8 directly (avoiding Windows GBK strftime issues).
  const auto &cfg = winome::get_config ();
  const bool use_24h = is_24h_clock ();
  const bool zh = winome::is_zh ();

  std::string out_text;
  if (cfg.clock_show_date) {
    const int mon = g_date_time_get_month (now);
    const int day = g_date_time_get_day_of_month (now);
    if (zh) {
      char dbuf[48];
      std::snprintf (dbuf, sizeof (dbuf), "%d\xE6\x9C\x88%d\xE6\x97\xA5", mon, day);
      out_text += dbuf;
      if (cfg.clock_show_weekday) {
        static const char *const kZhWd[7] = {
            "\xE5\x91\xA8\xE4\xB8\x80", "\xE5\x91\xA8\xE4\xBA\x8C",
            "\xE5\x91\xA8\xE4\xB8\x89", "\xE5\x91\xA8\xE5\x9B\x9B",
            "\xE5\x91\xA8\xE4\xBA\x94", "\xE5\x91\xA8\xE5\x85\xAD",
            "\xE5\x91\xA8\xE6\x97\xA5"};
        const int dow = g_date_time_get_day_of_week (now);  // 1=Mon..7=Sun
        if (dow >= 1 && dow <= 7) {
          out_text += " ";
          out_text += kZhWd[dow - 1];
        }
      }
      out_text += " ";
    } else {
      static const char *const kEnMon[12] = {
          "Jan", "Feb", "Mar", "Apr", "May", "Jun",
          "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
      static const char *const kEnWd[7] = {
          "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
      if (cfg.clock_show_weekday) {
        const int dow = g_date_time_get_day_of_week (now);
        if (dow >= 1 && dow <= 7) {
          out_text += kEnWd[dow - 1];
          out_text += " ";
        }
      }
      if (mon >= 1 && mon <= 12) {
        char dbuf[32];
        std::snprintf (dbuf, sizeof (dbuf), "%s %d  ", kEnMon[mon - 1], day);
        out_text += dbuf;
      }
    }
  } else if (cfg.clock_show_weekday) {
    const int dow = g_date_time_get_day_of_week (now);
    if (dow >= 1 && dow <= 7) {
      if (zh) {
        static const char *const kZhWd[7] = {
            "\xE5\x91\xA8\xE4\xB8\x80", "\xE5\x91\xA8\xE4\xBA\x8C",
            "\xE5\x91\xA8\xE4\xB8\x89", "\xE5\x91\xA8\xE5\x9B\x9B",
            "\xE5\x91\xA8\xE4\xBA\x94", "\xE5\x91\xA8\xE5\x85\xAD",
            "\xE5\x91\xA8\xE6\x97\xA5"};
        out_text += kZhWd[dow - 1];
        out_text += " ";
      } else {
        static const char *const kEnWd[7] = {
            "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
        out_text += kEnWd[dow - 1];
        out_text += " ";
      }
    }
  }

  const char *fmt_24 = cfg.clock_show_seconds ? "%H:%M:%S" : "%H:%M";
  const char *fmt_12 = cfg.clock_show_seconds ? "%l:%M:%S %p" : "%l:%M %p";
  text = g_date_time_format (now, use_24h ? fmt_24 : fmt_12);
  if (text != nullptr) {
    const char *trimmed = text;
    while (*trimmed == ' ')
      ++trimmed;
    out_text += trimmed;
  }

  const char *cur = gtk_label_get_text (clock);
  if (!out_text.empty () && g_strcmp0 (cur, out_text.c_str ()) != 0)
    gtk_label_set_text (clock, out_text.c_str ());

  g_free (text);
  g_date_time_unref (now);

  return G_SOURCE_CONTINUE;
}

// --- Panel popovers ---------------------------------------------------------
//
// The quick-settings and calendar menus are custom borderless toplevels,
// positioned below the panel with a stable gap and kept clear of the screen
// edges. A low-level mouse hook closes them on clicks outside the popover
// (clicks on the anchor button itself are left to its toggle handler), and
// they are raised above the Activities overview.

#define POPOVER_TOP_GAP    2    // small safety gap below panel; shadow-wrap adds 6px padding (~8px visual gap, matching GNOME 42+ BoxPointer)
#define POPOVER_SIDE_GAP   12   // gap from the right screen edge
#define POPOVER_SCREEN_GAP 8    // minimum gap from the other screen edges

typedef struct {
  GtkWidget *window;
  GtkWidget *button;
  GtkWidget *wrap;         // shadow-wrap around the card
  GtkWidget *scale_bin;    // WinomeUiScaleBin wrapping wrap for per-monitor fractional scale (#26)
  GtkWidget *arrow_area;   // BoxPointer upward triangle
  GtkWidget *card;
  GtkWidget *child;        // embedded content widget (quick settings / calendar / tray)
  gboolean open;
  gboolean fading_out;
  gboolean centered;       // calendar: center on the button (quick settings right-aligns)
  RECT anchor_rect;        // the button's screen rect, for the close hook
  int win_x;               // last positioned left edge in physical px
  int want_x;              // desired physical left edge for WM_WINDOWPOSCHANGING
  int want_y;              // desired physical top edge for WM_WINDOWPOSCHANGING
  int want_px_w;           // desired physical width for WM_GETMINMAXINFO / WM_WINDOWPOSCHANGING
  int want_px_h;           // desired physical height for WM_GETMINMAXINFO / WM_WINDOWPOSCHANGING
  gboolean has_want_pos;   // true once want_x/want_y are populated
  gboolean cloaked_for_open;     // true while DWMWA_CLOAK hides pre-first-paint map
  gboolean pending_open_uncloak; // armed to finish Frame 0 setup + start fade-in
  gboolean pending_fade_uncloak; // armed to uncloak on Frame 1 after-paint (zero flash)
  gboolean suppress_initial_focus; // suppress auto-focus highlight on mouse/IPC open until Tab
  gboolean open_frame_painted;   // set by GdkFrameClock::after-paint for current open
  gboolean open_raise_done;      // set by popover_raise_idle #0 for current open
  GdkFrameClock *frame_clock;    // connected frame clock for after-paint uncloak gate
  gulong after_paint_id;         // signal handler id on frame_clock
  guint uncloak_fallback_id;     // safety timer so popover can never remain cloaked
  gint raise_attempts;     // post-map re-assert counter (GDK re-lates late)
  guint raise_source_id;   // pending g_idle/g_timeout id for popover_raise_idle
  guint stale_hover_id;    // pending timer for clear_stale_hover
  guint stale_hover_idle_id; // post-close idle cleanup for GTK4 button release
  int stale_hover_ticks;   // safety cap so hover polling never runs forever
  gboolean closed_force_unhover; // true when closed via touch/outside/Esc/overview
  guint vd_guard_id;       // optional per-popover VD guard timer id
  uint64_t anim_gen;       // invalidates stale open/close fade callbacks
} PanelPopover;

static GList *g_open_popovers = NULL;
static std::vector<PanelPopover *> g_live_popovers;
static HHOOK g_popover_mouse_hook = NULL;
static gboolean g_overview_hooked = FALSE;
static guint g_vd_popover_guard_id = 0;
// Monotonic time of the last popover dismissal by an outside click while the
// overview was open (see popover_mouse_hook_proc).
static gint64 g_popover_outside_close_us = 0;

static constexpr const wchar_t *kPopoverOrigProcProp = L"WINOME_PopoverOrigProc";
static constexpr const wchar_t *kPopoverPtrProp = L"WINOME_PopoverPtr";

static LRESULT CALLBACK
popover_subclass_wndproc (HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  if (msg == WM_ERASEBKGND)
    return 1;
  if (winome::should_filter_synthetic_unlock_key (msg, wParam))
    return 0;
  if (msg == WM_MOUSEACTIVATE)
    return MA_ACTIVATE;

  if (msg == WM_STYLECHANGING && wParam == static_cast<WPARAM> (GWL_EXSTYLE) &&
      lParam != 0) {
    auto *ss = reinterpret_cast<STYLESTRUCT *> (lParam);
    ss->styleNew = (static_cast<LONG_PTR> (ss->styleNew) | WS_EX_TOOLWINDOW) &
                   ~WS_EX_APPWINDOW;
  }

  WNDPROC orig = reinterpret_cast<WNDPROC> (
      GetPropW (hwnd, kPopoverOrigProcProp));
  PanelPopover *pp = reinterpret_cast<PanelPopover *> (
      GetPropW (hwnd, kPopoverPtrProp));

  if (msg == WM_WINDOWPOSCHANGING && lParam != 0 && pp != nullptr) {
    auto *wp = reinterpret_cast<WINDOWPOS *> (lParam);
    winome::clamp_popover_windowpos (
        pp->open != FALSE, pp->fading_out != FALSE, pp->has_want_pos != FALSE,
        pp->want_x, pp->want_y, pp->want_px_w, pp->want_px_h,
        pp->cloaked_for_open != FALSE, wp);
  }

  if (msg == WM_NCDESTROY) {
    RemovePropW (hwnd, kPopoverOrigProcProp);
    RemovePropW (hwnd, kPopoverPtrProp);
    if (orig != nullptr) {
      if (GetWindowLongPtrW (hwnd, GWLP_WNDPROC) ==
          reinterpret_cast<LONG_PTR> (popover_subclass_wndproc)) {
        SetWindowLongPtrW (hwnd, GWLP_WNDPROC,
                           reinterpret_cast<LONG_PTR> (orig));
      }
      return CallWindowProcW (orig, hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW (hwnd, msg, wParam, lParam);
  }

  LRESULT res = orig != nullptr
                    ? CallWindowProcW (orig, hwnd, msg, wParam, lParam)
                    : DefWindowProcW (hwnd, msg, wParam, lParam);

  if (msg == WM_GETMINMAXINFO && lParam != 0 && pp != nullptr &&
      pp->want_px_w > 0 && pp->want_px_h > 0) {
    auto *mmi = reinterpret_cast<MINMAXINFO *> (lParam);
    mmi->ptMinTrackSize.x = std::min<LONG> (mmi->ptMinTrackSize.x, pp->want_px_w);
    mmi->ptMinTrackSize.y = std::min<LONG> (mmi->ptMinTrackSize.y, pp->want_px_h);
    if (mmi->ptMaxTrackSize.x > 0 && mmi->ptMaxTrackSize.x < pp->want_px_w)
      mmi->ptMaxTrackSize.x = pp->want_px_w;
    if (mmi->ptMaxTrackSize.y > 0 && mmi->ptMaxTrackSize.y < pp->want_px_h)
      mmi->ptMaxTrackSize.y = pp->want_px_h;
  }
  return res;
}

static void
ensure_popover_subclass (HWND hwnd, PanelPopover *pp)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  SetPropW (hwnd, kPopoverPtrProp, reinterpret_cast<HANDLE> (pp));
  if (GetPropW (hwnd, kPopoverOrigProcProp) != nullptr)
    return;
  WNDPROC cur = reinterpret_cast<WNDPROC> (
      GetWindowLongPtrW (hwnd, GWLP_WNDPROC));
  if (cur != nullptr && cur != popover_subclass_wndproc) {
    SetPropW (hwnd, kPopoverOrigProcProp, reinterpret_cast<HANDLE> (cur));
    SetWindowLongPtrW (hwnd, GWLP_WNDPROC,
                       reinterpret_cast<LONG_PTR> (popover_subclass_wndproc));
  }
}

static void
unsubclass_popover_hwnd (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  WNDPROC orig = reinterpret_cast<WNDPROC> (
      GetPropW (hwnd, kPopoverOrigProcProp));
  WNDPROC cur = reinterpret_cast<WNDPROC> (
      GetWindowLongPtrW (hwnd, GWLP_WNDPROC));
  if (orig != nullptr && cur == popover_subclass_wndproc)
    SetWindowLongPtrW (hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR> (orig));
  RemovePropW (hwnd, kPopoverOrigProcProp);
  RemovePropW (hwnd, kPopoverPtrProp);
}

static void
panel_popover_cancel_raise (PanelPopover *pp)
{
  if (pp->raise_source_id != 0) {
    g_source_remove (pp->raise_source_id);
    pp->raise_source_id = 0;
  }
}

static void
panel_popover_cancel_uncloak_fallback (PanelPopover *pp)
{
  if (pp != nullptr && pp->uncloak_fallback_id != 0) {
    g_source_remove (pp->uncloak_fallback_id);
    pp->uncloak_fallback_id = 0;
  }
}

static void
panel_popover_disconnect_after_paint (PanelPopover *pp)
{
  if (pp == nullptr)
    return;
  GdkFrameClock *clock = pp->frame_clock;
  const gulong hid = pp->after_paint_id;
  pp->after_paint_id = 0;
  if (clock != nullptr) {
    g_object_remove_weak_pointer (
        G_OBJECT (clock), reinterpret_cast<gpointer *> (&pp->frame_clock));
    pp->frame_clock = nullptr;
    if (hid != 0 && g_signal_handler_is_connected (clock, hid))
      g_signal_handler_disconnect (clock, hid);
  }
}

static HWND panel_popover_hwnd (PanelPopover *pp);
static void panel_popover_sync_size_ex (PanelPopover *pp, gboolean raise_topmost);

static void
panel_popover_set_cloaked (PanelPopover *pp, gboolean cloak)
{
  if (pp == nullptr)
    return;
  HWND hwnd = panel_popover_hwnd (pp);
  if (hwnd != nullptr && IsWindow (hwnd)) {
    if (!cloak)
      winome::sanitize_gdk_gl_backing_windows ();
    BOOL val = cloak ? TRUE : FALSE;
    DwmSetWindowAttribute (hwnd, DWMWA_CLOAK, &val, sizeof (val));
    if (!cloak)
      winome::sanitize_gdk_gl_backing_windows ();
  }
  pp->cloaked_for_open = cloak;
}

static void
panel_popover_uncloak_if_needed (PanelPopover *pp)
{
  if (pp != nullptr && pp->cloaked_for_open)
    panel_popover_set_cloaked (pp, FALSE);
}

static void
panel_popover_clear_initial_focus (PanelPopover *pp)
{
  if (pp == nullptr || pp->window == nullptr || !GTK_IS_WINDOW (pp->window))
    return;
  gtk_window_set_focus (GTK_WINDOW (pp->window), nullptr);
  gtk_window_set_focus_visible (GTK_WINDOW (pp->window), FALSE);
}

static gboolean popover_uncloak_fallback_cb (gpointer data);

static void
finish_popover_fade_uncloak (PanelPopover *pp, gboolean fallback_timed_out)
{
  if (pp == nullptr)
    return;
  if (!winome::should_uncloak_popover_after_fade_frame (
          pp->pending_fade_uncloak != FALSE,
          pp->cloaked_for_open != FALSE,
          fallback_timed_out != FALSE)) {
    return;
  }
  pp->pending_fade_uncloak = FALSE;
  panel_popover_cancel_uncloak_fallback (pp);
  panel_popover_disconnect_after_paint (pp);
  panel_popover_uncloak_if_needed (pp);
}

static void
complete_popover_open_uncloak (PanelPopover *pp, gboolean fallback_timed_out)
{
  if (pp == nullptr)
    return;
  if (pp->pending_fade_uncloak) {
    finish_popover_fade_uncloak (pp, fallback_timed_out);
    return;
  }
  if (!winome::should_complete_popover_open_uncloak (
          pp->pending_open_uncloak != FALSE,
          pp->open_frame_painted != FALSE,
          pp->open_raise_done != FALSE,
          fallback_timed_out != FALSE)) {
    return;
  }

  pp->pending_open_uncloak = FALSE;
  pp->open_frame_painted = FALSE;
  pp->open_raise_done = FALSE;
  panel_popover_cancel_uncloak_fallback (pp);

  if (!pp->open || pp->fading_out || pp->window == nullptr ||
      !gtk_widget_get_visible (pp->window)) {
    pp->pending_fade_uncloak = FALSE;
    panel_popover_disconnect_after_paint (pp);
    panel_popover_uncloak_if_needed (pp);
    return;
  }

  // Finalize exact size/position/Z-order AND acquire Win32 foreground focus
  // while STILL cloaked so :backdrop never flickers and click 1 is always
  // active before the popover becomes visible.
  panel_popover_sync_size_ex (pp, TRUE);
  winome::overview_restack ();
  HWND hwnd = panel_popover_hwnd (pp);
  if (hwnd != nullptr && IsWindow (hwnd))
    winome::acquire_shell_foreground (hwnd);
  panel_popover_clear_initial_focus (pp);

  // Start the smooth opacity fade-in while still cloaked, then uncloak on the
  // next after-paint (Frame 1) so DWM has already flipped Frame 0's clean 0.0
  // transparent buffer and overwritten any stale opacity=1.0 swapchain frame
  // left by the previous GPU fade-out — eliminating 100% of open flashes.
  if (pp->wrap != nullptr) {
    const double cur_op = gtk_widget_get_opacity (pp->wrap);
    winome::tween_opacity (pp->wrap, cur_op, 1.0,
                           winome::BOXPOPOVER_ANIMATION_TIME,
                           winome::Ease::ease_out_quad);
  }
  if (!fallback_timed_out && pp->cloaked_for_open && pp->frame_clock != nullptr) {
    pp->pending_fade_uncloak = TRUE;
    pp->uncloak_fallback_id = g_timeout_add_full (
        G_PRIORITY_DEFAULT_IDLE, 60, popover_uncloak_fallback_cb, pp, nullptr);
    gtk_widget_queue_draw (pp->window);
    return;
  }
  pp->pending_fade_uncloak = FALSE;
  panel_popover_disconnect_after_paint (pp);
  panel_popover_uncloak_if_needed (pp);
}

static void
on_popover_after_paint (GdkFrameClock *clock G_GNUC_UNUSED, gpointer data)
{
  PanelPopover *pp = static_cast<PanelPopover *> (data);
  if (pp == nullptr)
    return;
  if (pp->pending_fade_uncloak) {
    finish_popover_fade_uncloak (pp, FALSE);
    return;
  }
  if (!pp->pending_open_uncloak)
    return;
  pp->open_frame_painted = TRUE;
  complete_popover_open_uncloak (pp, FALSE);
}

static gboolean popover_raise_idle (gpointer data);

static gboolean
popover_uncloak_fallback_cb (gpointer data)
{
  PanelPopover *pp = static_cast<PanelPopover *> (data);
  if (std::find (g_live_popovers.begin (), g_live_popovers.end (), pp) ==
      g_live_popovers.end ()) {
    return G_SOURCE_REMOVE;
  }
  pp->uncloak_fallback_id = 0;
  if (pp->pending_fade_uncloak) {
    finish_popover_fade_uncloak (pp, TRUE);
    return G_SOURCE_REMOVE;
  }
  // Guarantee raise#0 (geometry clamp + HWND_TOPMOST + overview_restack) runs
  // BEFORE uncloaking even when the first layout/paint stalled > fallback ms.
  if (pp->open && !pp->open_raise_done) {
    panel_popover_cancel_raise (pp);
    popover_raise_idle (pp);
    if (!pp->pending_open_uncloak && !pp->pending_fade_uncloak)
      return G_SOURCE_REMOVE;
  }
  complete_popover_open_uncloak (pp, TRUE);
  return G_SOURCE_REMOVE;
}

static void
panel_popover_ensure_after_paint_hook (PanelPopover *pp)
{
  if (pp == nullptr || pp->window == nullptr)
    return;
  GdkFrameClock *clock = gtk_widget_get_frame_clock (pp->window);
  if (clock == nullptr)
    return;
  if (pp->frame_clock == clock && pp->after_paint_id != 0)
    return;
  panel_popover_disconnect_after_paint (pp);
  pp->frame_clock = clock;
  g_object_add_weak_pointer (
      G_OBJECT (clock), reinterpret_cast<gpointer *> (&pp->frame_clock));
  pp->after_paint_id = g_signal_connect (
      clock, "after-paint", G_CALLBACK (on_popover_after_paint), pp);
}

static void
clear_transient_widget_states_recursive (GtkWidget *w)
{
  if (w == nullptr || !GTK_IS_WIDGET (w))
    return;
  constexpr GtkStateFlags kTransient = static_cast<GtkStateFlags> (
      GTK_STATE_FLAG_PRELIGHT | GTK_STATE_FLAG_ACTIVE |
      GTK_STATE_FLAG_FOCUSED | GTK_STATE_FLAG_FOCUS_VISIBLE);
  gtk_widget_unset_state_flags (w, kTransient);
  for (GtkWidget *c = gtk_widget_get_first_child (w); c != nullptr;
       c = gtk_widget_get_next_sibling (c)) {
    clear_transient_widget_states_recursive (c);
  }
}

static void
clear_panel_button_highlight_now (GtkWidget *button)
{
  if (button == nullptr || !GTK_IS_WIDGET (button))
    return;
  clear_transient_widget_states_recursive (button);
  GtkWidget *p = gtk_widget_get_parent (button);
  while (p != nullptr) {
    gtk_widget_unset_state_flags (
        p, static_cast<GtkStateFlags> (GTK_STATE_FLAG_PRELIGHT |
                                       GTK_STATE_FLAG_ACTIVE));
    p = gtk_widget_get_parent (p);
  }
  gtk_widget_queue_draw (button);
  if (GtkRoot *root = gtk_widget_get_root (button)) {
    if (GTK_IS_WIDGET (root))
      gtk_widget_queue_draw (GTK_WIDGET (root));
  }
}

static void
panel_popover_cancel_stale_hover (PanelPopover *pp)
{
  if (pp == nullptr)
    return;
  if (pp->stale_hover_id != 0) {
    g_source_remove (pp->stale_hover_id);
    pp->stale_hover_id = 0;
  }
  if (pp->stale_hover_idle_id != 0) {
    g_source_remove (pp->stale_hover_idle_id);
    pp->stale_hover_idle_id = 0;
  }
  pp->stale_hover_ticks = 0;
}

static void panel_popover_anchor_rect (PanelPopover *pp);

// GTK4's popover/button tracking on Windows frequently leaves the anchor
// button's :hover/:active state stale after a popover closes (especially on
// touchscreen taps, outside clicks, Esc, or fast mouse exits where GDK's
// cached surface-at-position is stale). Check ground-truth Win32 GetCursorPos()
// against the button's screen rect and clear all transient highlight flags.
static gboolean
clear_stale_hover_for_popover (PanelPopover *pp)
{
  if (pp == nullptr || pp->button == nullptr || !GTK_IS_WIDGET (pp->button) ||
      pp->open) {
    return G_SOURCE_REMOVE;
  }

  panel_popover_anchor_rect (pp);
  POINT pt{};
  const bool have_pt = (GetCursorPos (&pt) != FALSE);
  const bool inside =
      have_pt && (pp->anchor_rect.right > pp->anchor_rect.left) &&
      (PtInRect (&pp->anchor_rect, pt) != FALSE);

  if (winome::should_clear_panel_button_hover (
          inside, false, pp->closed_force_unhover != FALSE)) {
    clear_panel_button_highlight_now (pp->button);
    return G_SOURCE_REMOVE;
  }
  if (++pp->stale_hover_ticks >= 35) {
    // Safety cap (~4.2s): never poll indefinitely if user parks cursor on button.
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

static HWND
panel_popover_hwnd (PanelPopover *pp)
{
  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (pp->window));
  if (surface == nullptr)
    return nullptr;
  return static_cast<HWND> (gdk_win32_surface_get_handle (surface));
}

// The anchor's screen rect. For a secondary menu the anchor is the arrow box
// inside the capsule, but the capsule is what the user considers "the button":
// widen to the whole QuickMenuToggle so clicking the toggle row does not
// dismiss a menu the arrow just opened.
static void
panel_popover_anchor_rect (PanelPopover *pp)
{
  GtkWidget *anchor = pp->button;
  GtkWidget *root = GTK_WIDGET (gtk_widget_get_root (anchor));
  if (root == nullptr)
    return;
  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (root));
  if (surface == nullptr)
    return;
  HWND panel_hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surface));
  if (panel_hwnd == nullptr)
    return;

  RECT pr;
  GetWindowRect (panel_hwnd, &pr);

  const int scale = std::max (1, gdk_surface_get_scale_factor (surface));
  graphene_rect_t b;
  if (gtk_widget_compute_bounds (anchor, root, &b)) {
    pp->anchor_rect.left = pr.left + static_cast<LONG> (std::lround (b.origin.x * scale));
    pp->anchor_rect.top = pr.top + static_cast<LONG> (std::lround (b.origin.y * scale));
    pp->anchor_rect.right =
        pp->anchor_rect.left + static_cast<LONG> (std::lround (b.size.width * scale));
    pp->anchor_rect.bottom =
        pp->anchor_rect.top + static_cast<LONG> (std::lround (b.size.height * scale));
  }
}

// BoxPointer metrics, from the theme (popovers.scss / _popovers.scss):
//   -boxpointer-gap 4px, -arrow-rise 10px,
//   -arrow-border-radius 22px, -arrow-border-width 1px, -arrow-base 20px
// which is how BoxPointer._reposition() derives them:
//
//   margin  = 4 * arrow_border_radius + arrow_border_width + arrow_base = 109
//   gap     = boxpointer_gap                                          = 4
//   padding = arrow_rise                                              = 10
//
//   resX = sourceCenterX - (margin/2 + (natWidth - margin) * alignment)
//   resX = clamp(resX, workarea.x + padding,
//                     workarea.x + workarea.width - (padding + natWidth))
//   resY = sourceBottomRight.y + gap
//
// alignment 0.5 (the default _arrowAlignment) centres the menu's arrow slot on
// the anchor's centre; the rest is the room the arrow + shadow needs, which is
// why right-aligning to the anchor's edge lands ~margin/2 off-screen.
#define BOXPOINTER_MARGIN  109
#define BOXPOINTER_GAP     4
#define BOXPOINTER_PADDING 10

struct BoxPointerTheme {
  double arrow_rise = 6.0;
  double arrow_base = 0.0;
  double arrow_border_radius = 20.0;
  double arrow_border_width = 0.0;
  double gap = BOXPOINTER_GAP;
  bool draw_arrow = false;
  GdkRGBA panel_bg = {0x36 / 255.0f, 0x36 / 255.0f, 0x3a / 255.0f, 1.0f};
  GdkRGBA border_color = {0x42 / 255.0f, 0x42 / 255.0f, 0x47 / 255.0f, 1.0f};
  bool resolved = false;
};

static const BoxPointerTheme &
boxpointer_theme (void)
{
  static BoxPointerTheme t;
  if (t.resolved)
    return t;
  t.resolved = true;

  winome::StEngine *e = panel_engine ();
  if (e == nullptr)
    return t;

  // Match upstream GNOME 42+ BoxPointer._drawBorder() + _popovers.scss:
  // .popup-menu-boxpointer only sets `-arrow-rise: 6px` for panel/edge spacing;
  // it omits `-arrow-background-color` and `-arrow-border-width`, so panel
  // popovers float without a triangular beak unless a theme explicitly defines
  // them on .popup-menu-boxpointer itself.
  winome::StEngine::Node bp (*e, nullptr, "", "popup-menu-boxpointer", "");
  bp.lookup_length ("-arrow-rise", &t.arrow_rise);
  if (t.arrow_rise <= 0.0)
    t.arrow_rise = 6.0;
  bp.lookup_length ("-arrow-base", &t.arrow_base);
  bp.lookup_length ("-arrow-border-radius", &t.arrow_border_radius);
  bp.lookup_length ("-arrow-border-width", &t.arrow_border_width);
  bp.lookup_length ("-boxpointer-gap", &t.gap);

  std::string arrow_bg;
  std::string arrow_bc;
  GdkRGBA rgba{};
  const bool has_arrow_bg =
      bp.lookup_color ("-arrow-background-color", &arrow_bg) &&
      gdk_rgba_parse (&rgba, arrow_bg.c_str ());
  if (has_arrow_bg)
    t.panel_bg = rgba;
  const bool has_arrow_bc =
      bp.lookup_color ("-arrow-border-color", &arrow_bc) &&
      gdk_rgba_parse (&rgba, arrow_bc.c_str ());
  if (has_arrow_bc)
    t.border_color = rgba;

  t.draw_arrow = (has_arrow_bg || t.arrow_border_width > 0.0) &&
                 t.arrow_rise > 0.0 && t.arrow_base > 0.0;
  if (t.draw_arrow && !has_arrow_bg) {
    winome::StEngine::Node content (*e, nullptr, "", "popup-menu-content", "");
    std::string hex;
    if (content.lookup_color ("background-color", &hex) &&
        gdk_rgba_parse (&rgba, hex.c_str ()))
      t.panel_bg = rgba;
    if (!has_arrow_bc && content.lookup_color ("border-color", &hex) &&
        gdk_rgba_parse (&rgba, hex.c_str ()))
      t.border_color = rgba;
  }

  return t;
}

static void
draw_popover_arrow (GtkDrawingArea *area, cairo_t *cr, int width, int height,
                    gpointer data)
{
  PanelPopover *pp = static_cast<PanelPopover *> (data);
  if (pp == nullptr || (!pp->open && !pp->fading_out) || width <= 0 || height <= 0)
    return;

  const BoxPointerTheme &t = boxpointer_theme ();
  int scale = gtk_widget_get_scale_factor (GTK_WIDGET (area));
  if (scale <= 0)
    scale = 1;

  // .quick-settings-popover-shadow-wrap adds 16px horizontal padding around the area (#51).
  double wrap_pad = 16.0;
  double anchor_cx =
      ((pp->anchor_rect.left + pp->anchor_rect.right) * 0.5 - pp->win_x) /
          scale -
      wrap_pad;
  double corner_r = pp->centered ? 30.0 : 36.0;
  double half_base = t.arrow_base * 0.5;
  double min_cx = corner_r + half_base;
  double max_cx = (double)width - corner_r - half_base;
  double cx = (max_cx >= min_cx) ? CLAMP (anchor_cx, min_cx, max_cx)
                                 : width * 0.5;

  double x_left = cx - half_base;
  double x_right = cx + half_base;
  double tip_y = MAX (1.0, (double)height - t.arrow_rise + 1.0);
  double base_y = (double)height;

  const bool light = winome_shell_is_light_theme ();
  const GdkRGBA fill =
      light ? GdkRGBA{250.0f / 255.0f, 250.0f / 255.0f, 250.0f / 255.0f, 1.0f}
            : t.panel_bg;
  const GdkRGBA border =
      light ? GdkRGBA{0.0f, 0.0f, 0.0f, 0.14f} : t.border_color;
  cairo_move_to (cr, x_left, base_y);
  cairo_line_to (cr, cx, tip_y);
  cairo_line_to (cr, x_right, base_y);
  cairo_close_path (cr);
  cairo_set_source_rgba (cr, fill.red, fill.green, fill.blue, fill.alpha);
  cairo_fill (cr);

  // Panel cards draw a 1px border; stroke the slanted triangle legs to meet it cleanly.
  cairo_move_to (cr, x_left + 0.5, base_y - 0.5);
  cairo_line_to (cr, cx, tip_y + 0.5);
  cairo_line_to (cr, x_right - 0.5, base_y - 0.5);
  cairo_set_source_rgba (cr, border.red, border.green, border.blue, border.alpha);
  cairo_set_line_width (cr, t.arrow_border_width);
  cairo_stroke (cr);
}

// Compute the popover's top-left corner (screen coordinates, physical px).
// Returns FALSE if the geometry could not be determined.
static gboolean
panel_popover_geometry (PanelPopover *pp, int width, int height,
                        int *out_x, int *out_y)
{
  if (pp == nullptr || pp->button == nullptr)
    return FALSE;
  GtkWidget *root = GTK_WIDGET (gtk_widget_get_root (pp->button));
  if (root == nullptr)
    return FALSE;
  GdkSurface *ps = gtk_native_get_surface (GTK_NATIVE (root));
  HWND panel_hwnd = ps != nullptr
      ? static_cast<HWND> (gdk_win32_surface_get_handle (ps))
      : nullptr;
  RECT pr = {};
  if (panel_hwnd == nullptr || !GetWindowRect (panel_hwnd, &pr))
    return FALSE;

  // Always resolve the target monitor from the anchor panel HWND (never from
  // the popover HWND, which lives on the primary monitor before first placement).
  HMONITOR mon = MonitorFromWindow (panel_hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi = {};
  mi.cbSize = sizeof (mi);
  if (!GetMonitorInfoW (mon, &mi))
    return FALSE;

  const POINT pos = winome::clamp_popover_origin_to_monitor (
      mi.rcMonitor, pr.bottom, pp->anchor_rect, width, height,
      pp->centered != FALSE, POPOVER_TOP_GAP, POPOVER_SIDE_GAP,
      POPOVER_SCREEN_GAP);
  *out_x = pos.x;
  *out_y = pos.y;
  return TRUE;
}

static void
panel_popover_hide_now (PanelPopover *pp)
{
  pp->fading_out = FALSE;
  pp->pending_open_uncloak = FALSE;
  pp->pending_fade_uncloak = FALSE;
  pp->open_frame_painted = FALSE;
  pp->open_raise_done = FALSE;
  panel_popover_cancel_uncloak_fallback (pp);
  panel_popover_disconnect_after_paint (pp);
  if (pp->wrap != nullptr) {
    winome::cancel_tween (pp->wrap, winome::TweenTarget::Kind::opacity);
    gtk_widget_set_opacity (pp->wrap, 0.0);
  }
  if (pp->child != nullptr)
    clear_transient_widget_states_recursive (pp->child);
  gtk_widget_set_visible (pp->window, FALSE);
  panel_popover_uncloak_if_needed (pp);
  HWND hwnd = panel_popover_hwnd (pp);
  if (hwnd != nullptr) {
    winome::ShellLayerManager::instance ().unregister_window (hwnd);
    SetWindowPos (hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                  SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
  }
  winome::evaluate_fullscreen_state ();
  if (g_open_popovers == nullptr &&
      winome_shell_panel_top_popover_hwnd () == nullptr &&
      winome::overview_active ()) {
    winome::overview_restore_focus_if_active ();
  }
}

struct PopoverGpuFadeState {
  winome::DCompFadeOverlay overlay;
  GtkWidget *tick_host = nullptr;
  guint tick_id = 0;
  gint64 start_us = 0;
  double start_opacity = 1.0;
};

static PopoverGpuFadeState &
popover_gpu_fade ()
{
  static auto *s_fade = new PopoverGpuFadeState ();
  return *s_fade;
}

static void
cancel_popover_gpu_fade (void)
{
  auto &st = popover_gpu_fade ();
  if (st.tick_id != 0 && st.tick_host != nullptr && GTK_IS_WIDGET (st.tick_host)) {
    gtk_widget_remove_tick_callback (st.tick_host, st.tick_id);
  }
  st.tick_id = 0;
  st.tick_host = nullptr;
  st.overlay.hide ();
}

static gboolean
on_popover_gpu_fade_tick (GtkWidget *widget G_GNUC_UNUSED,
                          GdkFrameClock *clock,
                          gpointer user_data G_GNUC_UNUSED)
{
  auto &st = popover_gpu_fade ();
  const gint64 now_us = (clock != nullptr) ? gdk_frame_clock_get_frame_time (clock)
                                           : g_get_monotonic_time ();
  if (st.start_us == 0)
    st.start_us = now_us;
  const double dur_us =
      static_cast<double> (winome::BOXPOPOVER_ANIMATION_TIME) * 1000.0;
  const double t =
      std::clamp (static_cast<double> (now_us - st.start_us) / dur_us, 0.0, 1.0);
  // Ease::ease_out_quad: 1 - (1 - t)^2
  const double eased = 1.0 - (1.0 - t) * (1.0 - t);
  const float op =
      static_cast<float> (std::clamp (st.start_opacity * (1.0 - eased), 0.0, 1.0));
  if (t >= 1.0 || op <= 0.004f || !st.overlay.set_opacity (op)) {
    st.overlay.hide ();
    st.tick_id = 0;
    st.tick_host = nullptr;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

// Snapshot the closing popover ONCE and fade it purely on DirectComposition GPU
// (~0.02ms/frame) so dismissing an 800x600 Calendar/QuickSettings menu never
// runs 9 full-surface CPU Cairo paints concurrently with Overview animations.
static bool
try_start_popover_gpu_fade_out (PanelPopover *pp, double start_opacity)
{
  if (pp == nullptr || pp->window == nullptr || pp->wrap == nullptr ||
      !gtk_widget_get_visible (pp->window) || start_opacity <= 0.01) {
    return false;
  }
  HWND hwnd = panel_popover_hwnd (pp);
  if (hwnd == nullptr || !IsWindow (hwnd) || !IsWindowVisible (hwnd))
    return false;
  RECT wrc{};
  if (!GetWindowRect (hwnd, &wrc) ||
      wrc.right <= wrc.left || wrc.bottom <= wrc.top) {
    return false;
  }
  const int w = gtk_widget_get_width (pp->window);
  const int h = gtk_widget_get_height (pp->window);
  if (w <= 0 || h <= 0)
    return false;
  GtkNative *native = gtk_widget_get_native (pp->window);
  GskRenderer *renderer =
      native != nullptr ? gtk_native_get_renderer (native) : nullptr;
  GtkWidget *root_child = gtk_window_get_child (GTK_WINDOW (pp->window));
  if (renderer == nullptr || root_child == nullptr)
    return false;

  const int scale = std::clamp (gtk_widget_get_scale_factor (pp->window), 1, 2);
  GtkSnapshot *cap = gtk_snapshot_new ();
  if (scale > 1)
    gtk_snapshot_scale (cap, static_cast<float> (scale), static_cast<float> (scale));
  gtk_widget_snapshot_child (pp->window, root_child, cap);
  GskRenderNode *node = gtk_snapshot_free_to_node (cap);
  if (node == nullptr)
    return false;
  graphene_rect_t bounds = GRAPHENE_RECT_INIT (
      0.0f, 0.0f, static_cast<float> (w * scale), static_cast<float> (h * scale));
  GdkTexture *tex = gsk_renderer_render_texture (renderer, node, &bounds);
  gsk_render_node_unref (node);
  if (tex == nullptr)
    return false;

  const int tw = gdk_texture_get_width (tex);
  const int th = gdk_texture_get_height (tex);
  cairo_surface_t *surf =
      (tw > 0 && th > 0)
          ? cairo_image_surface_create (CAIRO_FORMAT_ARGB32, tw, th)
          : nullptr;
  if (surf == nullptr || cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
    if (surf != nullptr)
      cairo_surface_destroy (surf);
    g_object_unref (tex);
    return false;
  }
  const int stride = cairo_image_surface_get_stride (surf);
  unsigned char *dst = cairo_image_surface_get_data (surf);
  gdk_texture_download (tex, dst, static_cast<gsize> (stride));
  cairo_surface_mark_dirty (surf);
  g_object_unref (tex);

  GtkWidget *tick_host = nullptr;
  if (pp->button != nullptr)
    tick_host = GTK_WIDGET (gtk_widget_get_root (pp->button));
  if (tick_host == nullptr) {
    cairo_surface_destroy (surf);
    return false;
  }

  cancel_popover_gpu_fade ();
  auto &st = popover_gpu_fade ();
  const bool shown = st.overlay.show_surface (
      surf, wrc, static_cast<float> (start_opacity), HWND_TOPMOST);
  cairo_surface_destroy (surf);
  if (!shown)
    return false;

  st.start_us = 0;
  st.start_opacity = start_opacity;
  st.tick_host = tick_host;
  st.tick_id = gtk_widget_add_tick_callback (
      tick_host, on_popover_gpu_fade_tick, nullptr, nullptr);
  return true;
}

static void
panel_popover_close_ex (PanelPopover *pp, const char *reason, gboolean immediate)
{
  if (!pp->open) {
    if (immediate) {
      ++pp->anim_gen;
      pp->fading_out = FALSE;
      if (pp->window != nullptr && gtk_widget_get_visible (pp->window))
        panel_popover_hide_now (pp);
    }
    return;
  }

  g_print ("[pop] close (%s)\n", reason);
  pp->open = FALSE;
  const uint64_t gen = ++pp->anim_gen;
  panel_popover_cancel_raise (pp);
  panel_popover_cancel_stale_hover (pp);
  gtk_widget_remove_css_class (pp->button, "open");

  if (pp->child != NULL) {
    winome_quick_settings_close_menu (pp->child, FALSE);
    clear_transient_widget_states_recursive (pp->child);
  }

  g_open_popovers = g_list_remove (g_open_popovers, pp);
  if (g_open_popovers == nullptr) {
    if (g_popover_mouse_hook != nullptr) {
      UnhookWindowsHookEx (g_popover_mouse_hook);
      g_popover_mouse_hook = nullptr;
    }
    if (g_vd_popover_guard_id != 0) {
      g_source_remove (g_vd_popover_guard_id);
      g_vd_popover_guard_id = 0;
    }
  }

  // Clear stale :hover/:active/:focus highlights GTK4 leaves on Windows panel
  // launcher buttons (especially after touch taps, outside clicks, Esc, or
  // toggle-clicks where GTK re-applies PRELIGHT after the "clicked" signal).
  const bool closed_by_touch =
      ((static_cast<ULONG_PTR> (GetMessageExtraInfo ()) & 0xFFFFFF00UL) ==
       0xFF515700UL);
  const bool closed_non_toggle =
      (reason == nullptr || std::strcmp (reason, "toggle") != 0);
  pp->closed_force_unhover = (closed_by_touch || closed_non_toggle) ? TRUE : FALSE;
  clear_panel_button_highlight_now (pp->button);
  pp->stale_hover_idle_id = g_idle_add_full (
      G_PRIORITY_DEFAULT_IDLE,
      +[] (gpointer data) -> gboolean {
        PanelPopover *p = static_cast<PanelPopover *> (data);
        if (std::find (g_live_popovers.begin (), g_live_popovers.end (), p) ==
            g_live_popovers.end ()) {
          return G_SOURCE_REMOVE;
        }
        p->stale_hover_idle_id = 0;
        if (!p->open && p->button != nullptr) {
          if (clear_stale_hover_for_popover (p) == G_SOURCE_CONTINUE &&
              p->stale_hover_id == 0) {
            p->stale_hover_id = g_timeout_add_full (
                G_PRIORITY_DEFAULT, 120,
                +[] (gpointer ud) -> gboolean {
                  PanelPopover *q = static_cast<PanelPopover *> (ud);
                  if (std::find (g_live_popovers.begin (),
                                 g_live_popovers.end (), q) ==
                          g_live_popovers.end () ||
                      q->button == nullptr) {
                    return G_SOURCE_REMOVE;
                  }
                  const gboolean cont = clear_stale_hover_for_popover (q);
                  if (!cont)
                    q->stale_hover_id = 0;
                  return cont;
                },
                p, nullptr);
          }
        }
        return G_SOURCE_REMOVE;
      },
      pp, nullptr);

  const double cur_op = pp->wrap != nullptr ? gtk_widget_get_opacity (pp->wrap) : 0.0;
  if (immediate || pp->wrap == nullptr || cur_op <= 0.01) {
    cancel_popover_gpu_fade ();
    pp->fading_out = FALSE;
    panel_popover_hide_now (pp);
    return;
  }

  if (try_start_popover_gpu_fade_out (pp, cur_op)) {
    pp->fading_out = FALSE;
    panel_popover_hide_now (pp);
    return;
  }

  pp->fading_out = TRUE;
  winome::tween_opacity (
      pp->wrap, cur_op, 0.0, winome::BOXPOPOVER_ANIMATION_TIME,
      winome::Ease::ease_out_quad, [pp, gen] () {
        if (std::find (g_live_popovers.begin (), g_live_popovers.end (), pp) ==
            g_live_popovers.end ()) {
          return;
        }
        if (pp->open || pp->anim_gen != gen || pp->window == nullptr)
          return;
        panel_popover_hide_now (pp);
      });
}

static const char *
popover_kind_name (PanelPopover *pp)
{
  if (pp == nullptr || pp->child == nullptr)
    return "none";
  if (pp->centered)
    return "calendar";
  if (g_object_get_data (G_OBJECT (pp->child), "tray-popover") != nullptr)
    return "tray";
  if (g_object_get_data (G_OBJECT (pp->child), "compact-menu-popover") != nullptr)
    return "ime";
  return "quick_settings";
}

static void
panel_popover_close (PanelPopover *pp, const char *reason)
{
  panel_popover_close_ex (pp, reason, FALSE);
  if (g_open_popovers == nullptr)
    winome::plugin_host_emit_popover_changed ("none");
}

// After GTK maps the popover, re-assert the shell-chrome ex styles, the
// topmost z-order AND the anchor-derived position. GTK4's deferred map can
// both demote the window out of the topmost band (hiding it below the
// topmost Activities overview) and reposition the window to GTK's own
// cached geometry — so the current rectangle must never be trusted, only
// the anchor geometry. Re-runs for a short while because GDK may still
// reconfigure right after the map.
// Resolve the target HMONITOR for @pp from its anchor panel (not from the
// popover HWND, which may still sit on another monitor before first placement).
static HMONITOR
panel_popover_target_monitor (PanelPopover *pp, RECT *out_mon_rect = nullptr,
                              int *out_panel_h = nullptr)
{
  HMONITOR mon = nullptr;
  int panel_h = panel_height ();
  if (pp != nullptr && pp->button != nullptr) {
    GtkWidget *root = GTK_WIDGET (gtk_widget_get_root (pp->button));
    if (root != nullptr) {
      GdkSurface *ps = gtk_native_get_surface (GTK_NATIVE (root));
      HWND panel_hwnd = ps != nullptr
          ? static_cast<HWND> (gdk_win32_surface_get_handle (ps))
          : nullptr;
      if (panel_hwnd != nullptr && IsWindow (panel_hwnd)) {
        mon = MonitorFromWindow (panel_hwnd, MONITOR_DEFAULTTONEAREST);
        RECT pr{};
        if (GetWindowRect (panel_hwnd, &pr) && pr.bottom > pr.top)
          panel_h = pr.bottom - pr.top;
      }
    }
  }
  if (mon == nullptr)
    mon = winome::monitor_manager_active_monitor ();
  if (out_mon_rect != nullptr) {
    MONITORINFO mi{};
    mi.cbSize = sizeof (mi);
    if (mon != nullptr && GetMonitorInfoW (mon, &mi))
      *out_mon_rect = mi.rcMonitor;
    else
      *out_mon_rect = winome::monitor_manager_active_workarea ();
  }
  if (out_panel_h != nullptr)
    *out_panel_h = panel_h;
  return mon;
}

static void
panel_popover_sync_size_ex (PanelPopover *pp, gboolean raise_topmost)
{
  if (pp == nullptr || pp->window == nullptr || pp->wrap == nullptr)
    return;

  RECT mon_rc{};
  int panel_h = panel_height ();
  HMONITOR target_mon = panel_popover_target_monitor (pp, &mon_rc, &panel_h);
  if (pp->scale_bin != nullptr)
    winome::winome_ui_scale_bin_sync_for_monitor (pp->scale_bin, target_mon);
  GtkWidget *measure_root = pp->scale_bin != nullptr ? pp->scale_bin : pp->wrap;

  int nat_w = 0;
  int nat_h = 0;
  gtk_widget_measure (measure_root, GTK_ORIENTATION_HORIZONTAL, -1,
                      nullptr, &nat_w, nullptr, nullptr);
  gtk_widget_measure (measure_root, GTK_ORIENTATION_VERTICAL, std::max (nat_w, 1),
                      nullptr, &nat_h, nullptr, nullptr);
  if (nat_w <= 0 || nat_h <= 0)
    return;

  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (pp->window));
  const int scale =
      surface != nullptr ? std::max (1, gdk_surface_get_scale_factor (surface)) : 1;
  int px_w = nat_w * scale;
  int px_h = nat_h * scale;
  winome::clamp_popover_size_to_monitor (
      px_w, px_h, mon_rc, panel_h, POPOVER_SCREEN_GAP * scale, &px_w, &px_h);
  const int def_w = std::max (1, (px_w + scale - 1) / scale);
  const int def_h = std::max (1, (px_h + scale - 1) / scale);

  int cur_def_w = 0, cur_def_h = 0;
  gtk_window_get_default_size (GTK_WINDOW (pp->window), &cur_def_w, &cur_def_h);
  if (cur_def_w != def_w || cur_def_h != def_h) {
    gtk_window_set_default_size (GTK_WINDOW (pp->window), def_w, def_h);
    gtk_widget_queue_resize (pp->window);
  }

  HWND hwnd = surface != nullptr
      ? static_cast<HWND> (gdk_win32_surface_get_handle (surface))
      : nullptr;
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;

  pp->want_px_w = px_w;
  pp->want_px_h = px_h;

  if (!pp->open || pp->fading_out)
    return;

  int x = 0, y = 0;
  if (!panel_popover_geometry (pp, px_w, px_h, &x, &y))
    return;

  pp->want_x = x;
  pp->want_y = y;
  pp->has_want_pos = TRUE;

  if (pp->win_x != x) {
    pp->win_x = x;
    if (pp->arrow_area != nullptr)
      gtk_widget_queue_draw (pp->arrow_area);
  }

  RECT cur{};
  const bool has_cur = GetWindowRect (hwnd, &cur) != FALSE;
  const bool geom_changed =
      !has_cur || cur.left != x || cur.top != y ||
      (cur.right - cur.left) != px_w || (cur.bottom - cur.top) != px_h;
  if (raise_topmost) {
    // Omit SWP_FRAMECHANGED here: window styles were already hardened before
    // map, and forcing a non-client frame recompute right before uncloak causes
    // a visible 1-frame flash on borderless DComp surfaces.
    const RECT pop_rc{x, y, x + px_w, y + px_h};
    HMONITOR pop_mon = MonitorFromRect (&pop_rc, MONITOR_DEFAULTTONEAREST);
    winome::ShellLayerManager::instance ().place_and_commit (
        hwnd, winome::ShellLayerBand::L3_InteractivePopover, pop_mon, &pop_rc,
        /*show_window=*/true, /*activate=*/false,
        winome::shell_layer_sub::kL3Popover, /*bump_activation=*/true);
  } else if (geom_changed) {
    SetWindowPos (hwnd, nullptr, x, y, px_w, px_h,
                  SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
  }
}

void
winome_shell_panel_sync_popover_size (GtkWidget *widget)
{
  if (widget == nullptr)
    return;
  GtkRoot *root = gtk_widget_get_root (widget);
  if (root == nullptr)
    return;
  PanelPopover *pp = static_cast<PanelPopover *> (
      g_object_get_data (G_OBJECT (root), "panel-popover"));
  if (pp != nullptr && pp->open && !pp->fading_out)
    panel_popover_sync_size_ex (pp, FALSE);
}

static gboolean
popover_raise_idle (gpointer data)
{
  PanelPopover *pp = static_cast<PanelPopover *> (data);
  pp->raise_source_id = 0;
  if (!pp->open)
    return G_SOURCE_REMOVE;

  HWND hwnd = panel_popover_hwnd (pp);
  if (hwnd != nullptr) {
    ensure_popover_subclass (hwnd, pp);
    LONG_PTR ex = GetWindowLongPtrW (hwnd, GWL_EXSTYLE);
    LONG_PTR want = (ex & ~WS_EX_APPWINDOW) | WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
    if (want != ex)
      SetWindowLongPtrW (hwnd, GWL_EXSTYLE, want);
    winome::harden_shell_overlay_hwnd (hwnd, false);

    RECT before = {0, 0, 0, 0};
    GetWindowRect (hwnd, &before);
    BOOL cloaked = FALSE;
    DwmGetWindowAttribute (hwnd, DWMWA_CLOAKED, &cloaked, sizeof (cloaked));

    if (pp->raise_attempts == 0) {
      // Pin the mapped popover HWND across all Windows virtual desktops so
      // switching workspaces on another monitor never cloaks/hides it.
      winome::vd::pin_window_async (hwnd);
      g_print ("[pop] raise#%d rect=%ld,%ld %ldx%ld vis=%d cloak=%d\n",
               pp->raise_attempts, before.left, before.top,
               before.right - before.left, before.bottom - before.top,
               (int)IsWindowVisible (hwnd), (int)cloaked);
      panel_popover_sync_size_ex (pp, TRUE);
    } else {
      // Subsequent follow-up passes only re-assert HWND_TOPMOST if GDK/OS
      // actually demoted the popover out of the topmost band, avoiding
      // redundant SetWindowPos churn against DWM MPO planes.
      if ((GetWindowLongPtrW (hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
        winome::ShellLayerManager::instance ().place_and_commit (
            hwnd, winome::ShellLayerBand::L3_InteractivePopover, nullptr,
            nullptr, /*show_window=*/false, /*activate=*/false,
            winome::shell_layer_sub::kL3Popover, /*bump_activation=*/false,
            /*force_reassert_top=*/true);
      }
    }
  }

  // Keep the full shell order (this popover > panel > overview) once right
  // after the map; fullscreen-watcher re-asserts it when needed thereafter.
  if (pp->raise_attempts == 0) {
    winome::overview_restack ();
    if (pp->pending_open_uncloak) {
      pp->open_raise_done = TRUE;
      complete_popover_open_uncloak (pp, FALSE);
    }
  }

  if (++pp->raise_attempts < 4) {
    pp->raise_source_id = g_timeout_add (100, popover_raise_idle, pp);
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_REMOVE;
}

// The popover must be raised AFTER GDK's map sequence completes: GTK4 defers
// the map to the main loop, and GDK's first-map positioning runs after any
// SetWindowPos issued from panel_popover_open(), which otherwise leaves the
// window below the topmost Activities overview.
static void
on_popover_map (GtkWidget *widget, gpointer data)
{
  (void)widget;
  PanelPopover *pp = static_cast<PanelPopover *> (data);
  if (!pp->open)
    return;
  panel_popover_ensure_after_paint_hook (pp);
  panel_popover_cancel_raise (pp);
  panel_popover_cancel_stale_hover (pp);
  pp->raise_source_id =
      g_idle_add_full (G_PRIORITY_HIGH_IDLE, popover_raise_idle, pp, nullptr);
}

static void ensure_popover_mouse_hook (void);

static void
panel_popover_open (PanelPopover *pp)
{
  if (pp->open)
    return;

  // Match upstream PanelMenu: opening one panel menu closes any sibling menu
  // (including any menu still mid-fade so a stale topmost popover never lingers).
  std::vector<PanelPopover *> siblings = g_live_popovers;
  for (PanelPopover *other : siblings) {
    if (std::find (g_live_popovers.begin (), g_live_popovers.end (), other) ==
        g_live_popovers.end ()) {
      continue;
    }
    if (other != pp && (other->open || other->fading_out))
      panel_popover_close_ex (other, "switch", TRUE);
  }

  g_print ("[pop] open\n");
  const gboolean was_visible =
      (pp->window != nullptr && gtk_widget_get_visible (pp->window));
  pp->open = TRUE;
  pp->fading_out = FALSE;
  ++pp->anim_gen;
  pp->raise_attempts = 0;
  pp->pending_open_uncloak = FALSE;
  pp->pending_fade_uncloak = FALSE;
  pp->suppress_initial_focus = TRUE;
  pp->open_frame_painted = FALSE;
  pp->open_raise_done = FALSE;
  panel_popover_cancel_uncloak_fallback (pp);
  gtk_widget_add_css_class (pp->button, "open");
  winome::plugin_host_emit_popover_changed (popover_kind_name (pp));

  if (pp->child != nullptr) {
    clear_transient_widget_states_recursive (pp->child);
    if (!was_visible && !pp->centered)
      winome_quick_settings_close_menu (pp->child, FALSE);
    if (pp->centered) {
      winome_calendar_reset_to_today (pp->child);
      winome_calendar_refresh (pp->child);
    } else if (g_object_get_data (G_OBJECT (pp->child), "qs-grid") != nullptr) {
      winome_quick_settings_refresh (pp->child);
    }
  }

  panel_popover_anchor_rect (pp);

  RECT target_mon_rc{};
  int target_panel_h = panel_height ();
  HMONITOR target_mon =
      panel_popover_target_monitor (pp, &target_mon_rc, &target_panel_h);
  if (pp->scale_bin != nullptr)
    winome::winome_ui_scale_bin_sync_for_monitor (pp->scale_bin, target_mon);
  GtkWidget *measure_root = pp->scale_bin != nullptr ? pp->scale_bin : pp->wrap;

  // Measure natural size (card + shadow margin, scaled for target monitor)
  // for initial Win32 placement.
  int nat_w, nat_h;
  gtk_widget_measure (measure_root, GTK_ORIENTATION_HORIZONTAL, -1,
                      nullptr, &nat_w, nullptr, nullptr);
  gtk_widget_measure (measure_root, GTK_ORIENTATION_VERTICAL, std::max (nat_w, 1),
                      nullptr, &nat_h, nullptr, nullptr);
  gtk_window_set_default_size (GTK_WINDOW (pp->window),
                               std::max (nat_w, 1), std::max (nat_h, 1));
  gtk_widget_queue_resize (pp->window);

  // Realize so the HWND exists, then harden, cloak, and place it at its final
  // rect BEFORE GTK maps it, so DWM never flashes an unpainted frame, stale
  // pre-close opacity/drawer buffer, native Win11 transition, or GDK default rect.
  gtk_widget_realize (pp->window);
  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (pp->window));
  HWND hwnd = surface != nullptr
      ? static_cast<HWND> (gdk_win32_surface_get_handle (surface))
      : nullptr;
  gboolean use_cloak_gate = FALSE;
  if (hwnd != nullptr) {
    int scale = std::max (1, gdk_surface_get_scale_factor (surface));
    int px_w = nat_w * scale;
    int px_h = nat_h * scale;
    winome::clamp_popover_size_to_monitor (
        px_w, px_h, target_mon_rc, target_panel_h, POPOVER_SCREEN_GAP * scale,
        &px_w, &px_h);
    const int def_w = std::max (1, (px_w + scale - 1) / scale);
    const int def_h = std::max (1, (px_h + scale - 1) / scale);
    if (def_w != nat_w || def_h != nat_h)
      gtk_window_set_default_size (GTK_WINDOW (pp->window), def_w, def_h);
    pp->want_px_w = px_w;
    pp->want_px_h = px_h;
    ensure_popover_subclass (hwnd, pp);

    // Disable Windows 11 native DWM open/close zoom animation so it never
    // fights GTK's opacity fade-in, and strip native chrome styles before show.
    BOOL disable_trans = TRUE;
    DwmSetWindowAttribute (hwnd, DWMWA_TRANSITIONS_FORCEDISABLED,
                           &disable_trans, sizeof (disable_trans));
    winome::harden_shell_overlay_hwnd (hwnd, false);

    // Shell chrome: keep the popover out of Alt-Tab and the taskbar.
    LONG_PTR ex = GetWindowLongPtrW (hwnd, GWL_EXSTYLE);
    LONG_PTR want_ex = (ex & ~WS_EX_APPWINDOW) | WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
    if (want_ex != ex)
      SetWindowLongPtrW (hwnd, GWL_EXSTYLE, want_ex);

    int x = 0, y = 0;
    if (panel_popover_geometry (pp, px_w, px_h, &x, &y)) {
      pp->want_x = x;
      pp->want_y = y;
      pp->has_want_pos = TRUE;
      pp->win_x = x;
      if (pp->arrow_area != nullptr)
        gtk_widget_queue_draw (pp->arrow_area);

      if (!was_visible) {
        panel_popover_set_cloaked (pp, TRUE);
        use_cloak_gate = TRUE;
        // Position while hidden & cloaked (no SWP_SHOWWINDOW yet); GTK's map
        // below will show the cloaked HWND and paint Frame 0 cleanly before
        // complete_popover_open_uncloak reveals it.
        const RECT pop_rc{x, y, x + px_w, y + px_h};
        winome::ShellLayerManager::instance ().register_window (
            hwnd, winome::ShellLayerBand::L3_InteractivePopover,
            MonitorFromRect (&pop_rc, MONITOR_DEFAULTTONEAREST),
            winome::shell_layer_sub::kL3Popover, /*bump_activation=*/true);
        SetWindowPos (hwnd, nullptr, x, y, px_w, px_h,
                      SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
      } else {
        RECT cur{};
        const bool geom_changed =
            !GetWindowRect (hwnd, &cur) || cur.left != x || cur.top != y ||
            (cur.right - cur.left) != px_w || (cur.bottom - cur.top) != px_h;
        if (geom_changed) {
          const RECT pop_rc{x, y, x + px_w, y + px_h};
          winome::ShellLayerManager::instance ().place_and_commit (
              hwnd, winome::ShellLayerBand::L3_InteractivePopover,
              MonitorFromRect (&pop_rc, MONITOR_DEFAULTTONEAREST), &pop_rc,
              /*show_window=*/true, /*activate=*/false,
              winome::shell_layer_sub::kL3Popover, /*bump_activation=*/true);
        }
      }
    }
  }

  if (use_cloak_gate) {
    cancel_popover_gpu_fade ();
    pp->pending_open_uncloak = TRUE;
    pp->open_frame_painted = FALSE;
    pp->open_raise_done = FALSE;
    // Lower priority than popover_raise_idle (G_PRIORITY_HIGH_IDLE) so the
    // fallback timer can never preempt raise#0 on a slow first layout/paint.
    pp->uncloak_fallback_id = g_timeout_add_full (
        G_PRIORITY_DEFAULT_IDLE, 150, popover_uncloak_fallback_cb, pp, nullptr);
    if (pp->wrap != nullptr) {
      winome::cancel_tween (pp->wrap, winome::TweenTarget::Kind::opacity);
      gtk_widget_set_opacity (pp->wrap, 0.0);
    }
    gtk_widget_set_visible (pp->window, TRUE);
    panel_popover_ensure_after_paint_hook (pp);
    gtk_widget_queue_draw (pp->window);
  } else {
    cancel_popover_gpu_fade ();
    panel_popover_uncloak_if_needed (pp);
    if (hwnd != nullptr && IsWindow (hwnd))
      winome::acquire_shell_foreground (hwnd);
    panel_popover_clear_initial_focus (pp);
    if (pp->wrap != nullptr) {
      const double start_op =
          was_visible ? gtk_widget_get_opacity (pp->wrap) : 0.0;
      gtk_widget_set_opacity (pp->wrap, start_op);
      gtk_widget_set_visible (pp->window, TRUE);
      winome::tween_opacity (pp->wrap, start_op, 1.0,
                             winome::BOXPOPOVER_ANIMATION_TIME,
                             winome::Ease::ease_out_quad);
    } else {
      gtk_widget_set_visible (pp->window, TRUE);
    }
  }

  if (hwnd != nullptr)
    winome::vd::pin_window_async (hwnd);

  // Re-assert the topmost placement after GTK's map completes (see
  // popover_raise_idle): the first map demotes the window out of the
  // topmost band, hiding it below the overview.
  panel_popover_cancel_raise (pp);
  panel_popover_cancel_stale_hover (pp);
  pp->raise_source_id =
      g_idle_add_full (G_PRIORITY_HIGH_IDLE, popover_raise_idle, pp, nullptr);

  g_open_popovers = g_list_append (g_open_popovers, pp);
  ensure_popover_mouse_hook ();
  winome::evaluate_fullscreen_state ();
}

static void
on_click_popover (GtkButton *button G_GNUC_UNUSED, gpointer data)
{
  PanelPopover *pp = static_cast<PanelPopover *> (data);

  g_print ("[pop] on_click open=%d overview=%d\n", (int)pp->open,
           (int)winome::overview_active ());

  if (pp->open) {
    panel_popover_close (pp, "toggle");
    return;
  }

  // Native GNOME: panel menus opened during the Activities overview float
  // ABOVE the overview (popover > panel > overview); the overview stays
  // visible behind them. popover_raise_idle + overview_restack() keep the
  // layering stable, so no overview close here.
  panel_popover_open (pp);
}

static gboolean
on_popover_key (GtkEventControllerKey *controller G_GNUC_UNUSED,
                guint keyval,
                guint keycode G_GNUC_UNUSED,
                GdkModifierType state G_GNUC_UNUSED,
                gpointer data)
{
  PanelPopover *pp = static_cast<PanelPopover *> (data);
  if (keyval == GDK_KEY_Tab || keyval == GDK_KEY_ISO_Left_Tab ||
      keyval == GDK_KEY_Up || keyval == GDK_KEY_Down ||
      keyval == GDK_KEY_Left || keyval == GDK_KEY_Right) {
    pp->suppress_initial_focus = FALSE;
    if (pp->window != nullptr && GTK_IS_WINDOW (pp->window))
      gtk_window_set_focus_visible (GTK_WINDOW (pp->window), TRUE);
  }
  if (keyval == GDK_KEY_Escape) {
    if (pp->child != nullptr &&
        winome_quick_settings_close_menu (pp->child, TRUE))
      return GDK_EVENT_STOP;
    panel_popover_close (pp, "escape");
    return GDK_EVENT_STOP;
  }
  return GDK_EVENT_PROPAGATE;
}

static gboolean
close_outside_popovers_idle (gpointer data)
{
  POINT *pt = static_cast<POINT *>(data);
  if (pt == nullptr)
    return G_SOURCE_REMOVE;

  GList *snapshot = g_list_copy (g_open_popovers);
  for (GList *l = snapshot; l != nullptr; l = l->next) {
    PanelPopover *pp = static_cast<PanelPopover *>(l->data);
    if (g_list_find (g_open_popovers, pp) == nullptr || !pp->open)
      continue;

    HWND hwnd = panel_popover_hwnd (pp);
    RECT r;
    gboolean inside = FALSE;
    if (hwnd != nullptr && GetWindowRect (hwnd, &r)) {
      inside = PtInRect (&r, *pt) != FALSE;
      if (!inside && PtInRect (&pp->anchor_rect, *pt))
        inside = TRUE;
    }
    if (!inside)
      panel_popover_close (pp, "outside-click");
  }
  g_list_free (snapshot);
  g_free (pt);
  return G_SOURCE_REMOVE;
}

// Low-level mouse hook (installed on the main thread, where the GTK Win32
// backend pumps messages): check popover bounds synchronously and dispatch
// dismissal via idle so the hook returns immediately without blocking Windows.
static LRESULT CALLBACK
popover_mouse_hook_proc (int nCode, WPARAM wParam, LPARAM lParam)
{
  if (nCode == HC_ACTION &&
      (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN ||
       wParam == WM_MBUTTONDOWN) &&
      g_open_popovers != nullptr) {
    MSLLHOOKSTRUCT *ms = reinterpret_cast<MSLLHOOKSTRUCT *>(lParam);
    POINT pt = ms->pt;
    gboolean any_outside = FALSE;

    for (GList *l = g_open_popovers; l != nullptr; l = l->next) {
      PanelPopover *pp = static_cast<PanelPopover *>(l->data);
      if (!pp->open)
        continue;

      HWND hwnd = panel_popover_hwnd (pp);
      RECT r;
      gboolean inside = FALSE;
      if (hwnd != nullptr && GetWindowRect (hwnd, &r)) {
        inside = PtInRect (&r, pt) != FALSE;
        // Clicks on the anchor button are handled by its toggle handler.
        if (!inside && PtInRect (&pp->anchor_rect, pt))
          inside = TRUE;
      }
      if (!inside) {
        any_outside = TRUE;
        break;
      }
    }

    if (any_outside) {
      // GNOME's menu grab consumes an outside click: it dismisses the menu
      // only. When the overview is open underneath, mark the dismissal so
      // the overview ignores the matching mouse-up instead of closing.
      if (winome::overview_active ())
        g_popover_outside_close_us = g_get_monotonic_time ();
      POINT *pt_copy = g_new (POINT, 1);
      *pt_copy = pt;
      g_idle_add_full (G_PRIORITY_HIGH, close_outside_popovers_idle, pt_copy,
                       nullptr);
    }
  }
  return CallNextHookEx (nullptr, nCode, wParam, lParam);
}

static void
ensure_popover_mouse_hook (void)
{
  if (g_popover_mouse_hook == nullptr)
    g_popover_mouse_hook = SetWindowsHookExW (WH_MOUSE_LL,
                                              popover_mouse_hook_proc,
                                              GetModuleHandleW (nullptr), 0);
}

// When the Activities overview opens on a monitor it takes over that monitor:
// close only open popovers hosted on that monitor (or all monitors in linked
// mode), while overview.cpp drives each monitor's top bar backdrop (#000000
// Global panel registry so overview color transitions (#000000 <-> #222226)
// and #panelActivities highlights run self-driven on each panel's own
// GdkFrameClock independently per monitor, with zero overview.cpp throttling.
static std::vector<GtkWidget *> g_registered_panels;
static std::unordered_map<HMONITOR, double> g_panel_progress_by_mon;
static double g_panel_overview_progress = 0.0;
static guint g_panel_overview_backstop_id = 0;
static HMONITOR g_panel_overview_backstop_mon = nullptr;

static HMONITOR
panel_popover_monitor (PanelPopover *pp)
{
  if (pp == nullptr)
    return nullptr;
  if (pp->button != nullptr) {
    HMONITOR mon = widget_monitor_handle (pp->button);
    if (mon != nullptr)
      return mon;
  }
  HWND hwnd = panel_popover_hwnd (pp);
  if (hwnd != nullptr && IsWindow (hwnd))
    return MonitorFromWindow (hwnd, MONITOR_DEFAULTTONEAREST);
  return nullptr;
}

// Guard open panel popovers (Notification Center / Quick Settings / Tray)
// against Windows Virtual Desktop cloaking whenever another monitor switches
// workspaces: re-pin and immediately restore any popover that Explorer cloaked.
static void
keep_popovers_visible_for_vd (int active_index)
{
  if (g_open_popovers == nullptr)
    return;
  int target_vd = active_index;
  if (target_vd < 0) {
    const auto snap = winome::vd::cached_snapshot ();
    target_vd = snap.valid ? snap.active_index : winome::vd::current_index ();
  }
  for (GList *l = g_open_popovers; l != nullptr; l = l->next) {
    PanelPopover *pp = static_cast<PanelPopover *> (l->data);
    if (pp == nullptr || !pp->open)
      continue;
    HWND hwnd = panel_popover_hwnd (pp);
    if (hwnd == nullptr || !IsWindow (hwnd))
      continue;
    winome::vd::pin_window_async (hwnd);
    DWORD cloaked = 0;
    DwmGetWindowAttribute (hwnd, DWMWA_CLOAKED, &cloaked, sizeof (cloaked));
    if ((cloaked & 0x2u /* DWM_CLOAKED_SHELL */) != 0 && target_vd >= 0) {
      winome::vd::move_window_to_desktop_async (hwnd, target_vd);
      winome::vd::pin_window_async (hwnd);
    }
    if (!pp->cloaked_for_open) {
      winome::ShellLayerManager::instance ().place_and_commit (
          hwnd, winome::ShellLayerBand::L3_InteractivePopover, nullptr, nullptr,
          /*show_window=*/true, /*activate=*/false,
          winome::shell_layer_sub::kL3Popover, /*bump_activation=*/false);
    }
  }
}

static gboolean
on_vd_popover_guard_timeout (gpointer user_data G_GNUC_UNUSED)
{
  g_vd_popover_guard_id = 0;
  keep_popovers_visible_for_vd (-1);
  return G_SOURCE_REMOVE;
}

static void
on_vd_changed_keep_popovers_visible (int count,
                                     int active_index,
                                     void *user_data)
{
  (void) count;
  (void) user_data;
  keep_popovers_visible_for_vd (active_index);
  if (g_vd_popover_guard_id != 0) {
    g_source_remove (g_vd_popover_guard_id);
    g_vd_popover_guard_id = 0;
  }
  if (g_open_popovers != nullptr)
    g_vd_popover_guard_id = g_timeout_add (90, on_vd_popover_guard_timeout, nullptr);
}

static void
sync_panel_visual_progress (GtkWidget *panel, double p)
{
  if (panel == nullptr)
    return;
  GtkWidget *layout = static_cast<GtkWidget *> (
      g_object_get_data (G_OBJECT (panel), "panel-layout"));
  if (layout != nullptr) {
    WinomePanelLayout *pl = WINOME_PANEL_LAYOUT (layout);
    if (std::fabs (pl->overview_progress - p) > 1e-4) {
      pl->overview_progress = p;
      gtk_widget_queue_draw (layout);
    }
  }
  GtkWidget *act_btn = static_cast<GtkWidget *> (
      g_object_get_data (G_OBJECT (panel), "activities-button"));
  if (act_btn != nullptr)
    winome_activities_btn_set_overview_progress (act_btn, p);
}

static gboolean
on_panel_overview_tick (GtkWidget *layout, GdkFrameClock *clock,
                        gpointer user_data)
{
  GtkWidget *panel = static_cast<GtkWidget *> (user_data);
  WinomePanelLayout *pl = WINOME_PANEL_LAYOUT (layout);
  if (panel == nullptr || !pl->overview_anim.animating) {
    pl->overview_tick_id = 0;
    return G_SOURCE_REMOVE;
  }
  const gint64 now_us = (clock != nullptr) ? gdk_frame_clock_get_frame_time (clock)
                                           : g_get_monotonic_time ();
  gint64 half_frame_us = 8000;
  if (clock != nullptr) {
    gint64 refresh_us = 0;
    gint64 pres_us = 0;
    gdk_frame_clock_get_refresh_info (clock, now_us, &refresh_us, &pres_us);
    if (refresh_us > 2000 && refresh_us < 50000)
      half_frame_us = refresh_us / 2;
  }
  const bool more = pl->overview_anim.advance (now_us, half_frame_us);
  sync_panel_visual_progress (panel, pl->overview_anim.current);
  if (!more) {
    pl->overview_tick_id = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

static void
animate_panel_overview_widget (GtkWidget *panel, double target_progress,
                               unsigned int duration_ms)
{
  if (panel == nullptr)
    return;
  GtkWidget *layout = static_cast<GtkWidget *> (
      g_object_get_data (G_OBJECT (panel), "panel-layout"));
  if (layout == nullptr)
    return;
  WinomePanelLayout *pl = WINOME_PANEL_LAYOUT (layout);
  const double clamped = std::clamp (target_progress, 0.0, 1.0);
  // If the panel is currently hidden/unmapped (e.g. fullscreen game hiding the
  // top bar), snap immediately to the target so when it maps it renders at the
  // exact Overview color without a stale-frame flash.
  const winome::WinomeConfig &cfg = winome::get_config ();
  const winome::AnimPolicy anim_policy = winome::AnimPolicy::make (
      cfg.animations_enabled, cfg.animation_speed_percent);
  const unsigned int eff_dur =
      gtk_widget_get_mapped (layout)
          ? anim_policy.scale_duration_ms (duration_ms)
          : 0u;
  const bool changed = pl->overview_anim.set_target (
      clamped, eff_dur, g_get_monotonic_time ());
  if (!pl->overview_anim.animating) {
    if (pl->overview_tick_id != 0) {
      gtk_widget_remove_tick_callback (layout, pl->overview_tick_id);
      pl->overview_tick_id = 0;
    }
    if (changed || std::fabs (pl->overview_progress - clamped) > 1e-4)
      sync_panel_visual_progress (panel, pl->overview_anim.current);
    return;
  }
  if (pl->overview_tick_id == 0) {
    pl->overview_tick_id = gtk_widget_add_tick_callback (
        layout, on_panel_overview_tick, panel, nullptr);
  }
}

static gboolean
on_panel_overview_open_backstop (gpointer user_data G_GNUC_UNUSED)
{
  g_panel_overview_backstop_id = 0;
  if (!winome::overview_active ())
    return G_SOURCE_REMOVE;
  HMONITOR target = g_panel_overview_backstop_mon;
  for (GtkWidget *panel : g_registered_panels) {
    if (panel == nullptr)
      continue;
    if (target != nullptr && widget_monitor_handle (panel) != target)
      continue;
    GtkWidget *layout = static_cast<GtkWidget *> (
        g_object_get_data (G_OBJECT (panel), "panel-layout"));
    if (layout == nullptr)
      continue;
    WinomePanelLayout *pl = WINOME_PANEL_LAYOUT (layout);
    // Only intervene if Overview became active without an explicit transition
    // targeting 1.0 (e.g. a future code path bypassing start_state_transition).
    if (pl->overview_anim.target < 0.5)
      animate_panel_overview_widget (panel, 1.0, 250);
  }
  return G_SOURCE_REMOVE;
}

static void
on_overview_state_changed (bool active, HMONITOR monitor,
                           void *user_data G_GNUC_UNUSED)
{
  g_print ("[panel] overview state -> %d mon=%p\n", (int)active,
           static_cast<void *> (monitor));
  if (g_panel_overview_backstop_id != 0) {
    g_source_remove (g_panel_overview_backstop_id);
    g_panel_overview_backstop_id = 0;
  }
  if (active) {
    winome_shell_panel_close_popovers_for_monitor (monitor);
    g_panel_overview_backstop_mon = monitor;
    g_panel_overview_backstop_id = g_timeout_add (
        140, on_panel_overview_open_backstop, nullptr);
  } else {
    // Self-healing close backstop: idempotent if start_state_transition already
    // started fading to 0.0, and guarantees the panel never stays stuck gray.
    winome_shell_panel_animate_overview_for_monitor (monitor, 0.0, 250);
  }
}

static void
on_panel_mapped_sync_overview (GtkWidget *panel, gpointer user_data G_GNUC_UNUSED)
{
  if (panel == nullptr)
    return;
  HMONITOR pmon = widget_monitor_handle (panel);
  double want_p = g_panel_overview_progress;
  if (pmon != nullptr) {
    auto it = g_panel_progress_by_mon.find (pmon);
    if (it != g_panel_progress_by_mon.end ())
      want_p = it->second;
  }
  GtkWidget *layout = static_cast<GtkWidget *> (
      g_object_get_data (G_OBJECT (panel), "panel-layout"));
  if (layout == nullptr)
    return;
  WinomePanelLayout *pl = WINOME_PANEL_LAYOUT (layout);
  if (!pl->overview_anim.animating &&
      std::fabs (pl->overview_progress - want_p) > 1e-4) {
    animate_panel_overview_widget (panel, want_p, 0);
  }
}

// Register a panel window in the shared overview state tracker.
static void
connect_overview_state (GtkWidget *panel)
{
  if (std::find (g_registered_panels.begin (), g_registered_panels.end (),
                 panel) == g_registered_panels.end ()) {
    g_registered_panels.push_back (panel);
    g_signal_connect (panel, "map",
                      G_CALLBACK (on_panel_mapped_sync_overview), nullptr);
  }
  if (!g_overview_hooked) {
    g_overview_hooked = TRUE;
    winome::set_overview_change_callback (on_overview_state_changed, nullptr);
    winome::vd::add_change_listener (on_vd_changed_keep_popovers_visible,
                                     nullptr);
  }
  HMONITOR pmon = widget_monitor_handle (panel);
  double init_p = g_panel_overview_progress;
  if (pmon != nullptr) {
    auto it = g_panel_progress_by_mon.find (pmon);
    init_p = (it != g_panel_progress_by_mon.end ()) ? it->second : 0.0;
  }
  animate_panel_overview_widget (panel, init_p, 0);
}

void
winome_shell_panel_animate_overview_for_monitor (void *hmonitor,
                                                 double target_progress,
                                                 unsigned int duration_ms)
{
  const double p = std::clamp (target_progress, 0.0, 1.0);
  if (hmonitor == nullptr) {
    g_panel_overview_progress = p;
    for (auto &kv : g_panel_progress_by_mon)
      kv.second = p;
    for (GtkWidget *panel : g_registered_panels) {
      if (HMONITOR pmon = widget_monitor_handle (panel))
        g_panel_progress_by_mon[pmon] = p;
      animate_panel_overview_widget (panel, p, duration_ms);
    }
    return;
  }
  HMONITOR target = static_cast<HMONITOR> (hmonitor);
  g_panel_progress_by_mon[target] = p;
  for (GtkWidget *panel : g_registered_panels) {
    HMONITOR pmon = widget_monitor_handle (panel);
    if (pmon == target)
      animate_panel_overview_widget (panel, p, duration_ms);
  }
}

void
winome_shell_panel_set_overview_progress (double progress)
{
  winome_shell_panel_animate_overview_for_monitor (nullptr, progress, 0);
}

void
winome_shell_panel_set_overview_progress_for_monitor (void *hmonitor,
                                                      double progress)
{
  winome_shell_panel_animate_overview_for_monitor (hmonitor, progress, 0);
}

void
winome_shell_panel_set_workspace_scroll_for_monitor (void *hmonitor,
                                                     int count,
                                                     double position)
{
  HMONITOR target = static_cast<HMONITOR> (hmonitor);
  if (position < 0.0) {
    for (GtkWidget *panel : g_registered_panels) {
      if (target != nullptr) {
        HMONITOR pmon = widget_monitor_handle (panel);
        if (pmon != nullptr && pmon != target)
          continue;
      }
      GtkWidget *act_btn = static_cast<GtkWidget *> (
          g_object_get_data (G_OBJECT (panel), "activities-button"));
      if (act_btn != nullptr)
        winome_activities_btn_set_scroll (act_btn, -1, -1.0);
    }
    return;
  }

  if (count < 1)
    count = 1;
  const double clamped_pos =
      std::clamp (position, 0.0, static_cast<double> (count - 1));
  for (GtkWidget *panel : g_registered_panels) {
    if (target != nullptr) {
      HMONITOR pmon = widget_monitor_handle (panel);
      if (pmon != nullptr && pmon != target)
        continue;
    }
    GtkWidget *act_btn = static_cast<GtkWidget *> (
        g_object_get_data (G_OBJECT (panel), "activities-button"));
    if (act_btn != nullptr)
      winome_activities_btn_set_scroll (act_btn, count, clamped_pos);
  }
}

void
winome_shell_panel_set_workspace_scroll (int count, double position)
{
  const bool per_mon =
      winome::ws::effective_mode () != winome::ws::MultiMonitorWorkspaceMode::Span;
  HMONITOR ov_mon = per_mon ? winome::overview_target_monitor () : nullptr;
  winome_shell_panel_set_workspace_scroll_for_monitor (ov_mon, count, position);
}

namespace {

struct PanelUnhideSync {
  GtkWidget *panel = nullptr;
  HMONITOR monitor = nullptr;
  GdkFrameClock *clock = nullptr;
  gulong after_paint_id = 0;
  guint fallback_timer = 0;
};

}  // namespace

static std::unordered_map<GtkWidget *, PanelUnhideSync>
    g_panels_pending_unhide_paint;
static WinomePanelUnhidePaintedCb g_panel_unhide_painted_cb = nullptr;

static void
clear_panel_unhide_sync (GtkWidget *panel, bool notify)
{
  auto it = g_panels_pending_unhide_paint.find (panel);
  if (it == g_panels_pending_unhide_paint.end ())
    return;
  PanelUnhideSync sync = it->second;
  g_panels_pending_unhide_paint.erase (it);
  if (sync.fallback_timer != 0)
    g_source_remove (sync.fallback_timer);
  if (sync.clock != nullptr) {
    if (sync.after_paint_id != 0 &&
        g_signal_handler_is_connected (sync.clock, sync.after_paint_id)) {
      g_signal_handler_disconnect (sync.clock, sync.after_paint_id);
    }
    g_object_unref (sync.clock);
  }
  if (notify && g_panel_unhide_painted_cb != nullptr && sync.monitor != nullptr)
    g_panel_unhide_painted_cb (sync.monitor);
}

static void
on_panel_unhide_after_paint (GdkFrameClock *clock G_GNUC_UNUSED,
                             gpointer user_data)
{
  clear_panel_unhide_sync (static_cast<GtkWidget *> (user_data), true);
}

static gboolean
on_panel_unhide_fallback_cb (gpointer user_data)
{
  GtkWidget *panel = static_cast<GtkWidget *> (user_data);
  auto it = g_panels_pending_unhide_paint.find (panel);
  if (it != g_panels_pending_unhide_paint.end ())
    it->second.fallback_timer = 0;
  clear_panel_unhide_sync (panel, true);
  return G_SOURCE_REMOVE;
}

void
winome_shell_panel_set_unhide_painted_cb (WinomePanelUnhidePaintedCb cb)
{
  g_panel_unhide_painted_cb = cb;
}

void
winome_shell_panel_mark_unhide_redraw (void *hwnd_ptr)
{
  HWND hwnd = static_cast<HWND> (hwnd_ptr);
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  for (GtkWidget *panel : g_registered_panels) {
    if (panel == nullptr || !GTK_IS_WIDGET (panel))
      continue;
    GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (panel));
    if (surf == nullptr)
      continue;
    HWND phwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surf));
    if (phwnd != hwnd)
      continue;
    HMONITOR mon = MonitorFromWindow (hwnd, MONITOR_DEFAULTTOPRIMARY);
    clear_panel_unhide_sync (panel, false);
    gtk_widget_queue_draw (panel);
    if (GtkWidget *child = gtk_window_get_child (GTK_WINDOW (panel)))
      gtk_widget_queue_draw (child);
    InvalidateRect (hwnd, nullptr, FALSE);
    GdkFrameClock *clock = gdk_surface_get_frame_clock (surf);
    if (clock == nullptr)
      return;
    PanelUnhideSync sync;
    sync.panel = panel;
    sync.monitor = mon;
    sync.clock = GDK_FRAME_CLOCK (g_object_ref (clock));
    sync.after_paint_id = g_signal_connect (
        clock, "after-paint", G_CALLBACK (on_panel_unhide_after_paint), panel);
    sync.fallback_timer =
        g_timeout_add (60, on_panel_unhide_fallback_cb, panel);
    g_panels_pending_unhide_paint[panel] = sync;
    return;
  }
}

bool
winome_shell_panel_has_pending_unhide_paint (void *hmonitor)
{
  HMONITOR monitor = static_cast<HMONITOR> (hmonitor);
  if (monitor == nullptr)
    return !g_panels_pending_unhide_paint.empty ();
  for (const auto &kv : g_panels_pending_unhide_paint) {
    if (kv.second.monitor == monitor)
      return true;
  }
  return false;
}

void
winome_shell_panel_queue_redraw_all (void)
{
  for (GtkWidget *panel : g_registered_panels) {
    if (panel == nullptr || !GTK_IS_WIDGET (panel))
      continue;
    gtk_widget_queue_draw (panel);
    if (GtkWidget *child = gtk_window_get_child (GTK_WINDOW (panel)))
      gtk_widget_queue_draw (child);
    if (GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (panel))) {
      HWND hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surf));
      if (hwnd != nullptr && IsWindow (hwnd)) {
        InvalidateRect (hwnd, nullptr, FALSE);
        winome_shell_panel_sync_mirror_for_hwnd (hwnd);
      }
    }
  }
}

void *
winome_shell_panel_mirror_hwnd_for_panel (void *panel_hwnd_ptr)
{
  HWND panel_hwnd = static_cast<HWND> (panel_hwnd_ptr);
  if (panel_hwnd == nullptr)
    return nullptr;
  for (PanelMirrorHost *m : g_panel_mirrors) {
    if (m != nullptr && m->panel_hwnd == panel_hwnd &&
        m->mirror_hwnd != nullptr && IsWindow (m->mirror_hwnd)) {
      return m->mirror_hwnd;
    }
  }
  return nullptr;
}

bool
winome_shell_panel_is_mirror_hwnd (void *hwnd_ptr)
{
  HWND hwnd = static_cast<HWND> (hwnd_ptr);
  if (hwnd == nullptr)
    return false;
  for (PanelMirrorHost *m : g_panel_mirrors) {
    if (m != nullptr && m->mirror_hwnd == hwnd)
      return true;
  }
  return false;
}

void
winome_shell_panel_sync_mirror_for_hwnd (void *panel_hwnd_ptr)
{
  HWND panel_hwnd = static_cast<HWND> (panel_hwnd_ptr);
  if (panel_hwnd == nullptr)
    return;
  for (PanelMirrorHost *m : g_panel_mirrors) {
    if (m != nullptr && m->panel_hwnd == panel_hwnd) {
      panel_mirror_sync_geometry (m, false);
      return;
    }
  }
}

static void
panel_append_json_str (const std::string &s, std::string *out)
{
  out->push_back ('"');
  for (unsigned char c : s) {
    switch (c) {
      case '"':  *out += "\\\""; break;
      case '\\': *out += "\\\\"; break;
      case '\b': *out += "\\b"; break;
      case '\f': *out += "\\f"; break;
      case '\n': *out += "\\n"; break;
      case '\r': *out += "\\r"; break;
      case '\t': *out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf (buf, sizeof (buf), "\\u%04x", c);
          *out += buf;
        } else {
          out->push_back (static_cast<char> (c));
        }
        break;
    }
  }
  out->push_back ('"');
}

std::string
winome_shell_panel_inspect_json (void)
{
  std::string out = "{\"panels\":[";
  size_t panel_count = 0;
  for (size_t i = 0; i < g_registered_panels.size (); ++i) {
    GtkWidget *panel = g_registered_panels[i];
    if (panel == nullptr || !GTK_IS_WIDGET (panel))
      continue;
    if (panel_count > 0)
      out.push_back (',');
    ++panel_count;

    GdkSurface *surf = GTK_IS_NATIVE (panel)
        ? gtk_native_get_surface (GTK_NATIVE (panel))
        : nullptr;
    HWND hwnd = surf != nullptr
        ? static_cast<HWND> (gdk_win32_surface_get_handle (surf))
        : nullptr;
    const bool valid_hwnd = hwnd != nullptr && IsWindow (hwnd) != FALSE;
    const bool w32_vis = valid_hwnd && IsWindowVisible (hwnd) != FALSE;
    BOOL cloaked_val = FALSE;
    if (valid_hwnd)
      (void) DwmGetWindowAttribute (hwnd, DWMWA_CLOAKED, &cloaked_val, sizeof (cloaked_val));
    const LONG_PTR ex = valid_hwnd ? GetWindowLongPtrW (hwnd, GWL_EXSTYLE) : 0;
    const bool topmost = (ex & WS_EX_TOPMOST) != 0;
    RECT rc {};
    if (valid_hwnd)
      GetWindowRect (hwnd, &rc);

    double ov_progress = 0.0;
    if (GtkWidget *child = gtk_window_get_child (GTK_WINDOW (panel))) {
      if (G_TYPE_CHECK_INSTANCE_TYPE (child, winome_panel_layout_get_type ()))
        ov_progress = WINOME_PANEL_LAYOUT (child)->overview_progress;
    }

    HWND mirror_h = static_cast<HWND> (
        winome_shell_panel_mirror_hwnd_for_panel (hwnd));
    const bool mirror_vis =
        mirror_h != nullptr && IsWindow (mirror_h) != FALSE &&
        IsWindowVisible (mirror_h) != FALSE;

    char buf[448];
    std::snprintf (
        buf, sizeof (buf),
        "{\"index\":%zu,\"hwnd\":\"0x%llX\",\"mirror_hwnd\":\"0x%llX\","
        "\"mirror_visible\":%s,\"visible\":%s,\"mapped\":%s,"
        "\"opacity\":%.3f,\"w\":%d,\"h\":%d,"
        "\"win32_visible\":%s,\"cloaked\":%s,\"topmost\":%s,"
        "\"exstyle\":\"0x%llX\",\"rect\":{\"x\":%ld,\"y\":%ld,\"w\":%ld,\"h\":%ld},"
        "\"overview_progress\":%.3f}",
        i,
        static_cast<unsigned long long> (reinterpret_cast<uintptr_t> (hwnd)),
        static_cast<unsigned long long> (reinterpret_cast<uintptr_t> (mirror_h)),
        mirror_vis ? "true" : "false",
        gtk_widget_get_visible (panel) ? "true" : "false",
        gtk_widget_get_mapped (panel) ? "true" : "false",
        gtk_widget_get_opacity (panel),
        gtk_widget_get_width (panel),
        gtk_widget_get_height (panel),
        w32_vis ? "true" : "false",
        cloaked_val ? "true" : "false",
        topmost ? "true" : "false",
        static_cast<unsigned long long> (ex),
        rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
        ov_progress);
    out += buf;
  }

  out += "],\"panel_count\":";
  out += std::to_string (panel_count);
  out += ",\"open_popovers\":[";
  size_t pop_count = 0;
  for (GList *l = g_open_popovers; l != nullptr; l = l->next) {
    PanelPopover *pp = static_cast<PanelPopover *> (l->data);
    if (pp == nullptr)
      continue;
    if (pop_count > 0)
      out.push_back (',');
    ++pop_count;

    const char *btn_name =
        (pp->button != nullptr && GTK_IS_WIDGET (pp->button))
            ? gtk_widget_get_name (pp->button)
            : "";
    GtkWidget *win = pp->window;
    GdkSurface *surf = (win != nullptr && GTK_IS_NATIVE (win))
        ? gtk_native_get_surface (GTK_NATIVE (win))
        : nullptr;
    HWND hwnd = surf != nullptr
        ? static_cast<HWND> (gdk_win32_surface_get_handle (surf))
        : nullptr;
    const bool valid_hwnd = hwnd != nullptr && IsWindow (hwnd) != FALSE;
    const bool w32_vis = valid_hwnd && IsWindowVisible (hwnd) != FALSE;
    BOOL cloaked_val = FALSE;
    if (valid_hwnd)
      (void) DwmGetWindowAttribute (hwnd, DWMWA_CLOAKED, &cloaked_val, sizeof (cloaked_val));
    const LONG_PTR ex = valid_hwnd ? GetWindowLongPtrW (hwnd, GWL_EXSTYLE) : 0;
    RECT rc {};
    if (valid_hwnd)
      GetWindowRect (hwnd, &rc);

    out += "{\"button\":";
    panel_append_json_str (btn_name ? btn_name : "", &out);
    char pbuf[320];
    std::snprintf (
        pbuf, sizeof (pbuf),
        ",\"centered\":%s,\"hwnd\":\"0x%llX\",\"visible\":%s,\"mapped\":%s,"
        "\"w\":%d,\"h\":%d,\"win32_visible\":%s,\"cloaked\":%s,\"topmost\":%s,"
        "\"rect\":{\"x\":%ld,\"y\":%ld,\"w\":%ld,\"h\":%ld}}",
        pp->centered ? "true" : "false",
        static_cast<unsigned long long> (reinterpret_cast<uintptr_t> (hwnd)),
        (win != nullptr && gtk_widget_get_visible (win)) ? "true" : "false",
        (win != nullptr && gtk_widget_get_mapped (win)) ? "true" : "false",
        win != nullptr ? gtk_widget_get_width (win) : 0,
        win != nullptr ? gtk_widget_get_height (win) : 0,
        w32_vis ? "true" : "false",
        cloaked_val ? "true" : "false",
        ((ex & WS_EX_TOPMOST) != 0) ? "true" : "false",
        rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top);
    out += pbuf;
  }

  out += "],\"open_popover_count\":";
  out += std::to_string (pop_count);
  out += ",\"safe_mode\":";
  out += winome::is_safe_mode () ? "true" : "false";
  out += ",\"developer_mode\":";
  out += winome::get_config ().developer_mode ? "true" : "false";
  out += "}";
  return out;
}

static void
on_popover_button_destroy (GtkWidget *button, gpointer data)
{
  PanelPopover *pp = static_cast<PanelPopover *> (data);
  if (pp == nullptr)
    return;
  if (g_object_get_data (G_OBJECT (button), "popover") == pp)
    g_object_set_data (G_OBJECT (button), "popover", nullptr);
  g_live_popovers.erase (
      std::remove (g_live_popovers.begin (), g_live_popovers.end (), pp),
      g_live_popovers.end ());
  pp->open = FALSE;
  pp->fading_out = FALSE;
  pp->pending_open_uncloak = FALSE;
  pp->pending_fade_uncloak = FALSE;
  pp->open_frame_painted = FALSE;
  pp->open_raise_done = FALSE;
  ++pp->anim_gen;
  panel_popover_cancel_raise (pp);
  panel_popover_cancel_uncloak_fallback (pp);
  panel_popover_disconnect_after_paint (pp);
  panel_popover_uncloak_if_needed (pp);
  panel_popover_cancel_stale_hover (pp);
  if (pp->vd_guard_id != 0) {
    g_source_remove (pp->vd_guard_id);
    pp->vd_guard_id = 0;
  }
  g_open_popovers = g_list_remove (g_open_popovers, pp);
  if (g_open_popovers == nullptr) {
    if (g_popover_mouse_hook != nullptr) {
      UnhookWindowsHookEx (g_popover_mouse_hook);
      g_popover_mouse_hook = nullptr;
    }
    if (g_vd_popover_guard_id != 0) {
      g_source_remove (g_vd_popover_guard_id);
      g_vd_popover_guard_id = 0;
    }
  }
  pp->button = nullptr;
  GtkWidget *win = pp->window;
  HWND hwnd = panel_popover_hwnd (pp);
  if (hwnd != nullptr)
    unsubclass_popover_hwnd (hwnd);
  pp->window = nullptr;
  pp->wrap = nullptr;
  pp->arrow_area = nullptr;
  pp->card = nullptr;
  pp->child = nullptr;
  if (win != nullptr && GTK_IS_WINDOW (win)) {
    g_object_set_data (G_OBJECT (win), "panel-popover", nullptr);
    gtk_window_destroy (GTK_WINDOW (win));
  }
  g_free (pp);
}

// A popover anchored to the given panel button: a borderless toplevel card
// (the GNOME dark card background from the GTK4 stylesheet). @centered centers
// the card on the button (calendar); otherwise it right-aligns near the status
// area (quick settings).
static GtkWidget *
make_panel_popover (GtkWidget *button,
                    GtkWidget *child,
                    gboolean centered,
                    gboolean bind_click = TRUE)
{
  PanelPopover *pp = g_new0 (PanelPopover, 1);
  g_live_popovers.push_back (pp);
  pp->button = button;
  pp->centered = centered;

  pp->window = gtk_window_new ();
  g_object_set_data (G_OBJECT (pp->window), "panel-popover", pp);
  gtk_window_set_title (GTK_WINDOW (pp->window), "WINOME Popover");
  gtk_window_set_decorated (GTK_WINDOW (pp->window), FALSE);
  gtk_window_set_resizable (GTK_WINDOW (pp->window), FALSE);
  gtk_widget_add_css_class (pp->window, "quick-settings-popover-window");

  // Shadow-wrap + card: the transparent wrapper leaves room for the card's
  // drop shadow, the card carries the GNOME dark background.
  GtkWidget *wrap = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (wrap, "quick-settings-popover-shadow-wrap");
  pp->wrap = wrap;
  const BoxPointerTheme &bp_theme = boxpointer_theme ();
  if (bp_theme.draw_arrow) {
    pp->arrow_area = gtk_drawing_area_new ();
    gtk_drawing_area_set_content_height (
        GTK_DRAWING_AREA (pp->arrow_area),
        (int)(bp_theme.arrow_rise + 0.5));
    gtk_drawing_area_set_draw_func (GTK_DRAWING_AREA (pp->arrow_area),
                                    draw_popover_arrow, pp, nullptr);
    gtk_box_append (GTK_BOX (wrap), pp->arrow_area);
  }

  pp->card = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (pp->card, "quick-settings-popover-card");
  if (child != nullptr &&
      g_object_get_data (G_OBJECT (child), "compact-menu-popover") != nullptr) {
    gtk_widget_add_css_class (pp->card, "winome-menu-card");
  } else if (centered) {
    gtk_widget_add_css_class (pp->card, "datemenu-card");
  } else if (child != nullptr &&
             g_object_get_data (G_OBJECT (child), "tray-popover") != nullptr) {
    gtk_widget_add_css_class (pp->card, "tray-popover-card");
  }
  pp->child = child;
  gtk_box_append (GTK_BOX (pp->card), child);
  gtk_box_append (GTK_BOX (wrap), pp->card);
  pp->scale_bin = winome::winome_ui_scale_bin_new (wrap);
  gtk_window_set_child (GTK_WINDOW (pp->window), pp->scale_bin);

  // The popover is a separate toplevel window: give it the same Cantarell font
  // map as the panel so the em-based stylesheet values resolve identically.
  gtk_widget_set_font_map (pp->window, winome::bundled_font_map ());

  if (bind_click) {
    g_object_set_data (G_OBJECT (button), "popover", pp);
    g_signal_connect (button, "clicked", G_CALLBACK (on_click_popover), pp);
  }
  g_signal_connect (button, "destroy", G_CALLBACK (on_popover_button_destroy), pp);

  // Raise above the (topmost) overview only after GDK's map completes.
  g_signal_connect (pp->window, "map", G_CALLBACK (on_popover_map), pp);
  g_signal_connect (
      pp->window, "unrealize",
      G_CALLBACK (+[] (GtkWidget *w G_GNUC_UNUSED, gpointer ud) {
        panel_popover_disconnect_after_paint (static_cast<PanelPopover *> (ud));
      }),
      pp);

  // Intercept Alt+F4 / WM_CLOSE so popovers dismiss cleanly instead of
  // destroying pp->window and leaving dangling pointers.
  g_signal_connect (
      pp->window, "close-request",
      G_CALLBACK (+[] (GtkWindow *w G_GNUC_UNUSED, gpointer ud) -> gboolean {
        panel_popover_close (static_cast<PanelPopover *> (ud), "close-request");
        return TRUE;
      }),
      pp);

  GtkEventController *keys = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (keys, GTK_PHASE_CAPTURE);
  g_signal_connect (keys, "key-pressed", G_CALLBACK (on_popover_key), pp);
  gtk_widget_add_controller (pp->window, keys);

  // Prevent GTK4's WM_ACTIVATE -> gtk_window_focus_default() from lighting up
  // button #1 with a :focus-visible ring when a popover is opened via mouse or
  // winome-ctl screenshot; pressing Tab starts keyboard focus from item #1.
  g_signal_connect (
      pp->window, "notify::is-active",
      G_CALLBACK (+[] (GtkWindow *w, GParamSpec * G_GNUC_UNUSED, gpointer ud) {
        PanelPopover *p = static_cast<PanelPopover *> (ud);
        if (p == nullptr || !p->open || !p->suppress_initial_focus)
          return;
        if (gtk_window_is_active (w)) {
          panel_popover_clear_initial_focus (p);
          g_idle_add_full (
              G_PRIORITY_HIGH_IDLE,
              [] (gpointer d) -> gboolean {
                auto *pp_idle = static_cast<PanelPopover *> (d);
                if (std::find (g_live_popovers.begin (), g_live_popovers.end (),
                               pp_idle) == g_live_popovers.end ()) {
                  return G_SOURCE_REMOVE;
                }
                if (pp_idle->open && pp_idle->suppress_initial_focus) {
                  panel_popover_clear_initial_focus (pp_idle);
                  pp_idle->suppress_initial_focus = FALSE;
                }
                return G_SOURCE_REMOVE;
              },
              p, nullptr);
        }
      }),
      pp);

  return pp->window;
}

static void
close_open_popovers_for_monitor (HMONITOR monitor, gboolean immediate)
{
  GList *snapshot = g_list_copy (g_open_popovers);
  for (GList *l = snapshot; l != nullptr; l = l->next) {
    PanelPopover *pp = static_cast<PanelPopover *> (l->data);
    if (g_list_find (g_open_popovers, pp) == nullptr)
      continue;
    if (monitor != nullptr) {
      HMONITOR pmon = panel_popover_monitor (pp);
      if (pmon != nullptr && pmon != monitor)
        continue;
    }
    panel_popover_close_ex (pp, "dismiss", immediate);
  }
  g_list_free (snapshot);
  if (immediate) {
    std::vector<PanelPopover *> live_snap = g_live_popovers;
    for (PanelPopover *pp : live_snap) {
      if (std::find (g_live_popovers.begin (), g_live_popovers.end (), pp) ==
              g_live_popovers.end () ||
          pp == nullptr || !pp->fading_out) {
        continue;
      }
      if (monitor != nullptr) {
        HMONITOR pmon = panel_popover_monitor (pp);
        if (pmon != nullptr && pmon != monitor)
          continue;
      }
      panel_popover_close_ex (pp, "dismiss", TRUE);
    }
  }
}

void
winome_shell_panel_close_popovers (void)
{
  close_open_popovers_for_monitor (nullptr, FALSE);
}

void
winome_shell_panel_close_popovers_for_monitor (void *hmonitor)
{
  close_open_popovers_for_monitor (static_cast<HMONITOR> (hmonitor), FALSE);
}

void
winome_shell_panel_close_popovers_immediate (void)
{
  close_open_popovers_for_monitor (nullptr, TRUE);
}
typedef struct PanelStatus {
  bool is_primary;
  bool destroyed;
  guint status_timer_id;
  guint clock_timer_id;
  GtkWidget *activities_indicators;
  int desktop_count;
  int active_desktop;
  GtkWidget *clock_label;
  GtkWidget *messages_indicator;
  GtkWidget *messages_indicator_pad;
  GtkWidget *network_icon;
  GtkWidget *bluetooth_icon;
  GtkWidget *volume_icon;
  GtkWidget *battery_box;
  GtkWidget *battery_icon;
  GtkWidget *battery_label;
  GtkWidget *quick_settings;
  GtkWidget *date_menu;
  GtkWidget *tray_button;
  GtkWidget *tray_pinned_box;
  GtkWidget *tray_inline_box;
  GtkWidget *plugin_box;
  GtkWidget *plugin_left_box;
  GtkWidget *explorer_offline_btn;
  GtkWidget *explorer_offline_lbl;
  GtkWidget *plugin_center_box;
  GtkWidget *plugin_right_slots_box;
  GtkWidget *tray_menu;
  GtkWidget *tray_header_slots_box;
  GtkWidget *tray_footer_slots_box;
  GtkWidget *tray_count_badge;
  GtkWidget *tray_grid_scroll;
  GtkWidget *tray_grid;
  GtkWidget *tray_empty_box;
  GtkWidget *tray_hint_label;
  GtkWidget *ime_button;
  GtkWidget *ime_label;
  GtkWidget *ime_menu;
  GtkWidget *ime_list_box;
  guint ime_timer_id;
  guint deferred_refresh_id;
  bool deferred_status;
  bool deferred_tray;
  bool deferred_notif;
  HWND last_external_fg;
  PanelPopover *win_x_pp;
  char last_lang[16];
} PanelStatus;

static void rebuild_tray_views (PanelStatus *st);
static void update_messages_indicator (PanelStatus *st);
static gboolean refresh_status (gpointer data);

static gboolean
on_deferred_panel_refresh (gpointer data)
{
  PanelStatus *st = static_cast<PanelStatus *> (data);
  if (st == nullptr || st->destroyed)
    return G_SOURCE_REMOVE;
  if (winome::overview_is_animating ()) {
    st->deferred_refresh_id =
        g_timeout_add (120, on_deferred_panel_refresh, st);
    return G_SOURCE_REMOVE;
  }
  st->deferred_refresh_id = 0;
  const bool do_status = st->deferred_status;
  const bool do_tray = st->deferred_tray;
  const bool do_notif = st->deferred_notif;
  st->deferred_status = false;
  st->deferred_tray = false;
  st->deferred_notif = false;
  if (do_status)
    refresh_status (st);
  if (do_tray)
    rebuild_tray_views (st);
  if (do_notif)
    update_messages_indicator (st);
  return G_SOURCE_REMOVE;
}

static void
schedule_deferred_panel_refresh (PanelStatus *st, bool status, bool tray,
                                 bool notif)
{
  if (st == nullptr || st->destroyed)
    return;
  if (status)
    st->deferred_status = true;
  if (tray)
    st->deferred_tray = true;
  if (notif)
    st->deferred_notif = true;
  if (st->deferred_refresh_id == 0) {
    st->deferred_refresh_id =
        g_timeout_add (120, on_deferred_panel_refresh, st);
  }
}

// Sync Activities workspace dots with active Windows virtual desktops
// (upstream panel.js WorkspaceIndicators).
static void
apply_activities_dots (PanelStatus *st, int count, int active)
{
  if (st == nullptr || st->activities_indicators == nullptr)
    return;

  if (count < 1)
    count = 1;
  if (active < 0 || active >= count)
    active = 0;

  st->desktop_count = count;
  st->active_desktop = active;
  winome_activities_btn_set_desktop (st->activities_indicators, count, active);
}

static void
sync_activities_dots (PanelStatus *st)
{
  if (st == nullptr || st->destroyed)
    return;
  HMONITOR mon = widget_monitor_handle (st->activities_indicators);
  if (mon == nullptr && st->is_primary)
    mon = winome::monitor_manager_os_primary_monitor ();
  apply_activities_dots (st, winome::ws::count_for_monitor (mon),
                         winome::ws::active_for_monitor (mon));
}

static void
on_panel_desktop_changed (HMONITOR monitor, int count, int active_index,
                          void *user_data)
{
  PanelStatus *st = static_cast<PanelStatus *> (user_data);
  if (st == nullptr || st->destroyed)
    return;
  if (monitor != nullptr) {
    HMONITOR panel_mon = widget_monitor_handle (st->activities_indicators);
    if (panel_mon == nullptr && st->is_primary)
      panel_mon = winome::monitor_manager_os_primary_monitor ();
    if (panel_mon != nullptr && panel_mon != monitor)
      return;
  }
  apply_activities_dots (st, count, active_index);
}

// In GNOME the hover/active highlight lives on the .clock child (an St.Widget).
// GtkLabel does not paint its CSS background in GTK4, so the .clock "label" is
// a GtkBox (which does paint it) wrapping the actual text label.
static void
update_messages_indicator (PanelStatus *st)
{
  if (st == nullptr || st->messages_indicator == nullptr)
    return;
  bool dnd_on = false;
  winome::get_do_not_disturb (&dnd_on);
  const bool show = !dnd_on && !winome::notifications_get_all ().empty ();
  gtk_widget_set_visible (st->messages_indicator, show ? TRUE : FALSE);
  if (st->messages_indicator_pad != nullptr)
    gtk_widget_set_visible (st->messages_indicator_pad, show ? TRUE : FALSE);
}

static void
clear_glib_source (guint *source_id)
{
  if (source_id == nullptr || *source_id == 0)
    return;
  const guint id = *source_id;
  *source_id = 0;
  if (g_main_context_find_source_by_id (nullptr, id) != nullptr)
    g_source_remove (id);
}

static void
track_panel_widget (GtkWidget **slot, GtkWidget *widget)
{
  if (slot == nullptr)
    return;
  if (*slot != nullptr) {
    g_object_remove_weak_pointer (G_OBJECT (*slot),
                                  reinterpret_cast<gpointer *> (slot));
    *slot = nullptr;
  }
  if (widget != nullptr) {
    *slot = widget;
    g_object_add_weak_pointer (G_OBJECT (widget),
                               reinterpret_cast<gpointer *> (slot));
  }
}

static void reschedule_clock_timer (PanelStatus *st);

static gboolean
on_clock_second_tick (gpointer data)
{
  auto *st = static_cast<PanelStatus *> (data);
  if (st == nullptr || st->destroyed || st->clock_label == nullptr ||
      !GTK_IS_LABEL (st->clock_label)) {
    if (st != nullptr)
      st->clock_timer_id = 0;
    return G_SOURCE_REMOVE;
  }
  update_clock (st->clock_label);
  if (!winome::get_config ().clock_show_seconds) {
    st->clock_timer_id = 0;
    reschedule_clock_timer (st);
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

static gboolean
on_clock_minute_tick (gpointer data)
{
  auto *st = static_cast<PanelStatus *> (data);
  if (st == nullptr || st->destroyed || st->clock_label == nullptr ||
      !GTK_IS_LABEL (st->clock_label)) {
    if (st != nullptr)
      st->clock_timer_id = 0;
    return G_SOURCE_REMOVE;
  }
  st->clock_timer_id = 0;
  reschedule_clock_timer (st);
  return G_SOURCE_REMOVE;
}

static void
reschedule_clock_timer (PanelStatus *st)
{
  if (st == nullptr)
    return;
  clear_glib_source (&st->clock_timer_id);
  if (st->destroyed || st->clock_label == nullptr ||
      !GTK_IS_LABEL (st->clock_label)) {
    return;
  }
  update_clock (st->clock_label);
  if (winome::get_config ().clock_show_seconds) {
    st->clock_timer_id = g_timeout_add_seconds (1, on_clock_second_tick, st);
  } else {
    GDateTime *now = g_date_time_new_now_local ();
    int sec = now != nullptr ? g_date_time_get_second (now) : 0;
    if (now != nullptr)
      g_date_time_unref (now);
    const guint delay_s =
        static_cast<guint> (std::clamp (60 - sec, 1, 60));
    st->clock_timer_id =
        g_timeout_add_seconds (delay_s, on_clock_minute_tick, st);
  }
}

// Lightweight single-child container that places the top-bar clock GtkLabel
// using its live Pango ink bounding box (for fixed reference digits "08:00")
// so clock text is optically centered in the panel regardless of font metrics
// (Microsoft YaHei UI / Segoe UI / Adwaita Sans / Cantarell), panel height,
// or DPI scale, without any per-second vertical jitter.
#define WINOME_TYPE_CLOCK_CENTER_BIN (winome_clock_center_bin_get_type ())
G_DECLARE_FINAL_TYPE (WinomeClockCenterBin, winome_clock_center_bin, WINOME,
                      CLOCK_CENTER_BIN, GtkWidget)

struct _WinomeClockCenterBin {
  GtkWidget parent_instance;
  GtkWidget *child;
  guint cached_ctx_serial;
  float cached_ink_y;
  float cached_ink_h;
  float cached_logical_h;
  float cached_dpi_scale;
  int child_alloc_h;
};

G_DEFINE_TYPE (WinomeClockCenterBin, winome_clock_center_bin, GTK_TYPE_WIDGET)

static void
winome_clock_center_bin_refresh_metrics (WinomeClockCenterBin *self)
{
  if (self == nullptr || self->child == nullptr || !GTK_IS_LABEL (self->child))
    return;
  PangoLayout *live = gtk_label_get_layout (GTK_LABEL (self->child));
  if (live == nullptr)
    return;
  PangoContext *ctx = pango_layout_get_context (live);
  if (ctx == nullptr)
    return;
  const guint serial = pango_context_get_serial (ctx);
  if (serial != 0 && serial == self->cached_ctx_serial &&
      self->cached_logical_h > 0.5f) {
    return;
  }

  PangoLayout *probe = pango_layout_new (ctx);
  const PangoFontDescription *desc = pango_layout_get_font_description (live);
  if (desc != nullptr)
    pango_layout_set_font_description (probe, desc);
  pango_layout_set_text (probe, "08:00", -1);
  PangoRectangle ink {};
  PangoRectangle logical {};
  pango_layout_get_extents (probe, &ink, &logical);
  g_object_unref (probe);

  const float inv_scale = 1.0f / static_cast<float> (PANGO_SCALE);
  self->cached_ink_y = static_cast<float> (ink.y) * inv_scale;
  self->cached_ink_h = static_cast<float> (ink.height) * inv_scale;
  self->cached_logical_h = static_cast<float> (logical.height) * inv_scale;
  self->cached_ctx_serial = serial;

  float dpi_scale = 1.0f;
  HMONITOR mon = widget_monitor_handle (GTK_WIDGET (self));
  if (mon != nullptr) {
    const UINT dpi = winome::monitor_manager_dpi_for_monitor (mon);
    if (dpi >= 48u)
      dpi_scale = static_cast<float> (dpi) / 96.0f;
  }
  self->cached_dpi_scale = dpi_scale;
}

static void
winome_clock_center_bin_measure (GtkWidget *widget,
                                 GtkOrientation orientation,
                                 int for_size,
                                 int *minimum,
                                 int *natural,
                                 int *minimum_baseline,
                                 int *natural_baseline)
{
  WinomeClockCenterBin *self = WINOME_CLOCK_CENTER_BIN (widget);
  if (self->child != nullptr) {
    gtk_widget_measure (self->child, orientation, for_size, minimum, natural,
                        minimum_baseline, natural_baseline);
    return;
  }
  if (minimum) *minimum = 0;
  if (natural) *natural = 0;
  if (minimum_baseline) *minimum_baseline = -1;
  if (natural_baseline) *natural_baseline = -1;
}

static void
winome_clock_center_bin_size_allocate (GtkWidget *widget,
                                       int width,
                                       int height,
                                       int baseline G_GNUC_UNUSED)
{
  WinomeClockCenterBin *self = WINOME_CLOCK_CENTER_BIN (widget);
  if (self->child == nullptr || !gtk_widget_should_layout (self->child))
    return;
  int child_min_h = 0;
  int child_nat_h = 0;
  gtk_widget_measure (self->child, GTK_ORIENTATION_VERTICAL, width,
                      &child_min_h, &child_nat_h, nullptr, nullptr);
  const int alloc_h =
      (child_nat_h > 0) ? std::min (child_nat_h, std::max (height, child_min_h))
                        : height;
  self->child_alloc_h = alloc_h;
  self->cached_ctx_serial = 0;
  GtkAllocation alloc {0, 0, width, alloc_h};
  gtk_widget_size_allocate (self->child, &alloc, -1);
}

static void
winome_clock_center_bin_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  WinomeClockCenterBin *self = WINOME_CLOCK_CENTER_BIN (widget);
  if (self->child == nullptr || !gtk_widget_get_visible (self->child))
    return;
  const int h = gtk_widget_get_height (widget);
  if (h <= 0)
    return;
  winome_clock_center_bin_refresh_metrics (self);
  const float logical_h =
      (self->cached_logical_h > 0.5f)
          ? self->cached_logical_h
          : static_cast<float> (self->child_alloc_h);
  const float y_off = winome::compute_clock_optical_y_offset (
      static_cast<float> (h), logical_h, self->cached_ink_y,
      self->cached_ink_h, self->cached_dpi_scale);

  gtk_snapshot_save (snapshot);
  graphene_point_t pt = GRAPHENE_POINT_INIT (0.0f, y_off);
  gtk_snapshot_translate (snapshot, &pt);
  gtk_widget_snapshot_child (widget, self->child, snapshot);
  gtk_snapshot_restore (snapshot);
}

static void
winome_clock_center_bin_dispose (GObject *object)
{
  WinomeClockCenterBin *self = WINOME_CLOCK_CENTER_BIN (object);
  g_clear_pointer (&self->child, gtk_widget_unparent);
  G_OBJECT_CLASS (winome_clock_center_bin_parent_class)->dispose (object);
}

static void
winome_clock_center_bin_class_init (WinomeClockCenterBinClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = winome_clock_center_bin_dispose;
  GtkWidgetClass *wc = GTK_WIDGET_CLASS (klass);
  wc->measure = winome_clock_center_bin_measure;
  wc->size_allocate = winome_clock_center_bin_size_allocate;
  wc->snapshot = winome_clock_center_bin_snapshot;
}

static void
winome_clock_center_bin_init (WinomeClockCenterBin *self)
{
  self->child = nullptr;
  self->cached_ctx_serial = 0;
  self->cached_ink_y = 0.0f;
  self->cached_ink_h = 0.0f;
  self->cached_logical_h = 0.0f;
  self->cached_dpi_scale = 1.0f;
  self->child_alloc_h = 0;
}

static GtkWidget *
winome_clock_center_bin_new (GtkWidget *label)
{
  WinomeClockCenterBin *self = WINOME_CLOCK_CENTER_BIN (
      g_object_new (WINOME_TYPE_CLOCK_CENTER_BIN, nullptr));
  if (label != nullptr) {
    self->child = label;
    gtk_widget_set_parent (label, GTK_WIDGET (self));
  }
  gtk_widget_set_vexpand (GTK_WIDGET (self), TRUE);
  gtk_widget_set_valign (GTK_WIDGET (self), GTK_ALIGN_FILL);
  return GTK_WIDGET (self);
}

static GtkWidget *
create_clock_button (PanelStatus *st, bool with_popover)
{
  GtkWidget *button;
  GtkWidget *display_box;
  GtkWidget *indicator_pad;
  GtkWidget *clock_box;
  GtkWidget *clock_center_bin;
  GtkWidget *clock_label;
  GtkWidget *indicator;

  button = gtk_button_new ();
  gtk_widget_add_css_class (button, "panel-button");
  gtk_widget_add_css_class (button, "clock-display");
  gtk_widget_set_focus_on_click (button, FALSE);
  gtk_widget_set_vexpand (button, TRUE);

  display_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 2);
  gtk_widget_add_css_class (display_box, "clock-display-box");
  // Match native GNOME Shell DateMenuButton: .clock-display-box and .clock
  // fill the full top-bar height so the .clock hover/open pill (border: 3px)
  // has the exact same symmetric height & top/bottom margin as #panelActivities
  // and Quick Settings, while the clock glyphs are optically centered inside.
  gtk_widget_set_vexpand (display_box, TRUE);
  gtk_widget_set_valign (display_box, GTK_ALIGN_FILL);

  // Empty mirror widget sized to match .messages-indicator so showing the dot
  // keeps the clock text centered in the monitor work area.
  indicator_pad = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_valign (indicator_pad, GTK_ALIGN_CENTER);
  gtk_widget_set_visible (indicator_pad, FALSE);
  gtk_box_append (GTK_BOX (display_box), indicator_pad);

  clock_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (clock_box, "clock");
  gtk_widget_set_vexpand (clock_box, TRUE);
  gtk_widget_set_valign (clock_box, GTK_ALIGN_FILL);

  clock_label = gtk_label_new ("00:00");
  gtk_label_set_yalign (GTK_LABEL (clock_label), 0.0f);
  clock_center_bin = winome_clock_center_bin_new (clock_label);
  gtk_box_append (GTK_BOX (clock_box), clock_center_bin);
  gtk_box_append (GTK_BOX (display_box), clock_box);

  indicator = gtk_image_new_from_icon_name ("message-indicator-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (indicator), status_icon_size ());
  gtk_widget_add_css_class (indicator, "messages-indicator");
  gtk_widget_set_valign (indicator, GTK_ALIGN_CENTER);
  gtk_widget_set_visible (indicator, FALSE);
  gtk_box_append (GTK_BOX (display_box), indicator);

  GtkSizeGroup *indicator_sg = gtk_size_group_new (GTK_SIZE_GROUP_HORIZONTAL);
  gtk_size_group_add_widget (indicator_sg, indicator_pad);
  gtk_size_group_add_widget (indicator_sg, indicator);
  g_object_set_data_full (G_OBJECT (display_box), "indicator-size-group",
                          indicator_sg, g_object_unref);

  gtk_button_set_child (GTK_BUTTON (button), display_box);

  track_panel_widget (&st->messages_indicator_pad, indicator_pad);
  track_panel_widget (&st->messages_indicator, indicator);
  track_panel_widget (&st->clock_label, clock_label);
  reschedule_clock_timer (st);
  update_messages_indicator (st);

  if (with_popover) {
    // The clock opens the date/calendar popover (like DateMenuButton), centered
    // below the clock.
    st->date_menu = winome_calendar_new ();
    make_panel_popover (button, st->date_menu, TRUE);
  }

  return button;
}

// --- Quick settings ---------------------------------------------------------

static GtkWidget *
create_status_icon (const char *icon_name)
{
  GtkWidget *image;

  image = gtk_image_new_from_icon_name (icon_name);
  gtk_image_set_pixel_size (GTK_IMAGE (image), status_icon_size ());
  gtk_widget_add_css_class (image, "system-status-icon");

  return image;
}

// A SystemIndicator: a .panel-status-indicators-box holding one
// .system-status-icon (see SystemIndicator in quickSettings.js).
static GtkWidget *
make_indicator (GtkWidget **icon_out, const char *icon_name)
{
  GtkWidget *box;
  GtkWidget *icon;

  box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 2);
  gtk_widget_add_css_class (box, "panel-status-indicators-box");

  icon = create_status_icon (icon_name);
  gtk_box_append (GTK_BOX (box), icon);

  if (icon_out)
    *icon_out = icon;
  return box;
}

// --- Status data ------------------------------------------------------------

// gtk_image_set_from_icon_name invalidates the render node even when the
// name did not change; the 2s status poll would otherwise queue needless
// panel redraws for every tick.
static void
set_icon_name_if_changed (GtkImage *image, const char *name)
{
  if (g_strcmp0 (gtk_image_get_icon_name (image), name) == 0)
    return;
  gtk_image_set_from_icon_name (image, name);
}

static void
update_network_icon (GtkWidget *icon)
{
  bool airplane = false;
  if (winome::get_airplane_mode (&airplane) && airplane) {
    set_icon_name_if_changed (GTK_IMAGE (icon), "airplane-mode-symbolic");
    return;
  }

  WinomeWifiStatus wifi = {};
  if (winome_wifi_get_status (&wifi) && wifi.enabled && wifi.connected) {
    const char *name;
    if (wifi.signal_quality >= 80)
      name = "network-wireless-signal-excellent-symbolic";
    else if (wifi.signal_quality >= 55)
      name = "network-wireless-signal-good-symbolic";
    else if (wifi.signal_quality >= 30)
      name = "network-wireless-signal-ok-symbolic";
    else if (wifi.signal_quality > 0)
      name = "network-wireless-signal-weak-symbolic";
    else
      name = "network-wireless-signal-none-symbolic";
    set_icon_name_if_changed (GTK_IMAGE (icon), name);
    return;
  }

  bool connected = false;
  if (winome::get_network_connected (&connected) && connected) {
    set_icon_name_if_changed (GTK_IMAGE (icon), "network-wired-symbolic");
    return;
  }

  set_icon_name_if_changed (GTK_IMAGE (icon), "network-wireless-offline-symbolic");
}

static void
update_bluetooth_icon (GtkWidget *icon)
{
  if (icon == nullptr)
    return;

  bool present = false, enabled = false;
  winome::get_bluetooth_status (&present, &enabled, nullptr, 0);
  GtkWidget *parent = gtk_widget_get_parent (icon);
  if (parent != nullptr)
    gtk_widget_set_visible (parent, present && enabled);
  set_icon_name_if_changed (GTK_IMAGE (icon), "bluetooth-active-symbolic");
}

static void
update_volume_icon (GtkWidget *icon)
{
  double volume = 0.0;
  bool muted = false;
  winome::get_volume (&volume);
  winome::get_mute (&muted);

  const char *name;
  if (muted || volume <= 0.0)
    name = "audio-volume-muted-symbolic";
  else if (volume <= 1.0 / 3.0)
    name = "audio-volume-low-symbolic";
  else if (volume <= 2.0 / 3.0)
    name = "audio-volume-medium-symbolic";
  else
    name = "audio-volume-high-symbolic";

  set_icon_name_if_changed (GTK_IMAGE (icon), name);
}

static void
update_battery_icon (PanelStatus *st)
{
  winome::BatteryStatus battery;
  char name[64];

  if (winome::get_battery_status (&battery)) {
    gtk_widget_set_visible (st->battery_box, TRUE);

    int fill = 10 * (battery.percentage / 10);
    if (battery.percentage >= 100)
      snprintf (name, sizeof (name), "battery-level-100-charged-symbolic");
    else
      snprintf (name, sizeof (name), "battery-level-%d%s-symbolic",
                fill, battery.charging ? "-charging" : "");

    set_icon_name_if_changed (GTK_IMAGE (st->battery_icon), name);

    if (winome::get_config ().show_battery_percentage) {
      char pct[16];
      snprintf (pct, sizeof (pct), "%d%%", battery.percentage);
      if (g_strcmp0 (gtk_label_get_text (GTK_LABEL (st->battery_label)), pct) != 0)
        gtk_label_set_text (GTK_LABEL (st->battery_label), pct);
      if (!gtk_widget_get_visible (st->battery_label))
        gtk_widget_set_visible (st->battery_label, TRUE);
    } else if (gtk_widget_get_visible (st->battery_label)) {
      gtk_widget_set_visible (st->battery_label, FALSE);
    }
  } else {
    // No battery/UPS: like status/system.js, show the power icon instead.
    if (!gtk_widget_get_visible (st->battery_box))
      gtk_widget_set_visible (st->battery_box, TRUE);
    set_icon_name_if_changed (GTK_IMAGE (st->battery_icon),
                               "system-shutdown-symbolic");
    if (gtk_widget_get_visible (st->battery_label))
      gtk_widget_set_visible (st->battery_label, FALSE);
  }
}

static bool
is_panel_child_popover_open (GtkWidget *child)
{
  if (child == nullptr)
    return false;
  for (GList *l = g_open_popovers; l != nullptr; l = l->next) {
    PanelPopover *pp = static_cast<PanelPopover *> (l->data);
    if (pp != nullptr && pp->open && pp->child == child)
      return true;
  }
  return false;
}

static gboolean
refresh_status (gpointer data)
{
  PanelStatus *st = static_cast<PanelStatus *>(data);
  if (st == nullptr || st->destroyed) {
    if (st != nullptr)
      st->status_timer_id = 0;
    return G_SOURCE_REMOVE;
  }
  if (winome::overview_is_animating ()) {
    schedule_deferred_panel_refresh (st, true, false, false);
    return G_SOURCE_CONTINUE;
  }

  if (st->clock_label != nullptr && GTK_IS_LABEL (st->clock_label))
    update_clock (st->clock_label);
  sync_activities_dots (st);
  update_messages_indicator (st);
  if (st->network_icon != nullptr)
    update_network_icon (st->network_icon);
  if (st->bluetooth_icon != nullptr)
    update_bluetooth_icon (st->bluetooth_icon);
  if (st->volume_icon != nullptr)
    update_volume_icon (st->volume_icon);
  if (st->battery_box != nullptr)
    update_battery_icon (st);
  // Popovers refresh immediately on open (panel_popover_open); never waste
  // main-thread COM/I2C/widget rebuild work while they are closed.
  if (st->quick_settings != nullptr &&
      is_panel_child_popover_open (st->quick_settings)) {
    winome_quick_settings_refresh (st->quick_settings);
  }
  if (st->date_menu != nullptr &&
      is_panel_child_popover_open (st->date_menu)) {
    winome_calendar_refresh (st->date_menu);
  }

  return G_SOURCE_CONTINUE;
}

// --- System Tray (compatible toolbar / Win11 UIA overflow) ----------------

typedef struct TrayRowPayload {
  uint64_t id;
} TrayRowPayload;

static void
clear_box_children (GtkWidget *box)
{
  if (box == nullptr)
    return;
  GtkWidget *child = gtk_widget_get_first_child (box);
  while (child != nullptr) {
    GtkWidget *next = gtk_widget_get_next_sibling (child);
    gtk_box_remove (GTK_BOX (box), child);
    child = next;
  }
}

static GtkWidget *
make_tray_image (const winome::TrayIconEntry &item, int px)
{
  GtkWidget *img = nullptr;
  GdkTexture *tex = winome::systray_create_texture (item);
  if (tex != nullptr) {
    img = gtk_image_new_from_paintable (GDK_PAINTABLE (tex));
    g_object_unref (tex);
  } else {
    img = gtk_image_new_from_icon_name (
        winome::tray_fallback_icon_name (item.title, item.app_hint));
  }
  gtk_image_set_pixel_size (GTK_IMAGE (img), px);
  return img;
}

static RECT
update_tray_host_anchor_from_widget (GtkWidget *widget, const POINT &fallback_pt)
{
  RECT anchor{fallback_pt.x - 12, fallback_pt.y - 12, fallback_pt.x + 12,
              fallback_pt.y + 12};
  if (widget != nullptr) {
    GtkWidget *root = GTK_WIDGET (gtk_widget_get_root (widget));
    if (root != nullptr) {
      GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (root));
      HWND hwnd = surf != nullptr
                      ? static_cast<HWND> (gdk_win32_surface_get_handle (surf))
                      : nullptr;
      RECT wr{};
      graphene_rect_t b{};
      if (hwnd != nullptr && GetWindowRect (hwnd, &wr) &&
          gtk_widget_compute_bounds (widget, root, &b)) {
        const int scale = std::max (1, gdk_surface_get_scale_factor (surf));
        anchor.left = wr.left + static_cast<LONG> (std::lround (b.origin.x * scale));
        anchor.top = wr.top + static_cast<LONG> (std::lround (b.origin.y * scale));
        anchor.right =
            anchor.left + static_cast<LONG> (std::lround (b.size.width * scale));
        anchor.bottom =
            anchor.top + static_cast<LONG> (std::lround (b.size.height * scale));
      }
    }
  }
  winome::tray_host_set_anchor_rect (anchor);
  return anchor;
}

static POINT
resolve_tray_activation_point (const RECT &anchor, const POINT &cursor_pt)
{
  if (anchor.right > anchor.left && anchor.bottom > anchor.top &&
      !PtInRect (&anchor, cursor_pt)) {
    return POINT{(anchor.left + anchor.right) / 2,
                 (anchor.top + anchor.bottom) / 2};
  }
  return cursor_pt;
}

static void
on_tray_item_clicked (GtkButton *button, gpointer G_GNUC_UNUSED data)
{
  const gint64 last_lp = static_cast<gint64> (reinterpret_cast<intptr_t> (
      g_object_get_data (G_OBJECT (button), "winome-tray-lp-us")));
  if (last_lp > 0 && (g_get_monotonic_time () - last_lp) < 600000) {
    g_object_set_data (G_OBJECT (button), "winome-tray-lp-us", nullptr);
    return;
  }
  TrayRowPayload *payload = static_cast<TrayRowPayload *> (
      g_object_get_data (G_OBJECT (button), "tray-payload"));
  if (payload == nullptr)
    return;
  g_print ("[tray] click id=%llu\n", static_cast<unsigned long long> (payload->id));
  POINT pt{};
  GetCursorPos (&pt);
  const RECT anchor = update_tray_host_anchor_from_widget (GTK_WIDGET (button), pt);
  const POINT act_pt = resolve_tray_activation_point (anchor, pt);
  // Authorize and hand foreground directly to the target tray owner BEFORE
  // hiding the popover, so hiding our foreground popover does not reactivate
  // an underlying window and dismiss or block the app's tray popup/menu.
  AllowSetForegroundWindow (ASFW_ANY);
  winome::tray_host_prepare_foreground (payload->id);
  winome_shell_panel_close_popovers_immediate ();
  winome::systray_activate_item (payload->id, false, act_pt.x, act_pt.y);
}

static void
trigger_tray_item_context_menu (GtkWidget *button)
{
  if (button == nullptr)
    return;
  TrayRowPayload *payload = static_cast<TrayRowPayload *> (
      g_object_get_data (G_OBJECT (button), "tray-payload"));
  if (payload == nullptr)
    return;
  g_print ("[tray] rclick id=%llu\n", static_cast<unsigned long long> (payload->id));
  POINT pt{};
  GetCursorPos (&pt);
  const RECT anchor = update_tray_host_anchor_from_widget (button, pt);
  const POINT act_pt = resolve_tray_activation_point (anchor, pt);
  AllowSetForegroundWindow (ASFW_ANY);
  winome::tray_host_prepare_foreground (payload->id);
  winome_shell_panel_close_popovers_immediate ();
  winome::systray_activate_item (payload->id, true, act_pt.x, act_pt.y);
}

static void
on_tray_item_right_click (GtkGestureClick *gesture,
                          int n_press G_GNUC_UNUSED,
                          double x G_GNUC_UNUSED,
                          double y G_GNUC_UNUSED,
                          gpointer user_data)
{
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  trigger_tray_item_context_menu (GTK_WIDGET (user_data));
}

static void
on_tray_item_long_press (GtkGestureLongPress *gesture,
                         double x G_GNUC_UNUSED,
                         double y G_GNUC_UNUSED,
                         gpointer user_data)
{
  GtkWidget *button = GTK_WIDGET (user_data);
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  if (button != nullptr) {
    g_object_set_data (G_OBJECT (button), "winome-tray-lp-us",
                       reinterpret_cast<gpointer> (
                           static_cast<intptr_t> (g_get_monotonic_time ())));
  }
  trigger_tray_item_context_menu (button);
}

static void
clear_grid_children (GtkWidget *grid)
{
  if (grid == nullptr)
    return;
  GtkWidget *child = gtk_widget_get_first_child (grid);
  while (child != nullptr) {
    GtkWidget *next = gtk_widget_get_next_sibling (child);
    gtk_grid_remove (GTK_GRID (grid), child);
    child = next;
  }
}

static std::string
compact_tray_label (const std::string &title, const std::string &app_hint)
{
  // Strip verbose multi-line status suffixes ("AppName\nStatus...") or
  // " - Running..." so tile captions stay clean and scannable while the full
  // text remains in the hover tooltip.
  std::string base = title;
  size_t nl = base.find_first_of ("\r\n");
  if (nl != std::string::npos)
    base.resize (nl);
  size_t sep = base.find (" - ");
  if (sep != std::string::npos && sep >= 2)
    base.resize (sep);
  sep = base.find (" — ");
  if (sep != std::string::npos && sep >= 2)
    base.resize (sep);
  while (!base.empty () &&
         (base.back () == ' ' || base.back () == ':' || base.back () == ',')) {
    base.pop_back ();
  }
  if (base.empty ())
    base = !app_hint.empty () ? app_hint : title;
  return base;
}

static void
rebuild_tray_views (PanelStatus *st)
{
  if (st == nullptr || st->destroyed)
    return;

  std::vector<winome::TrayIconEntry> items = winome::systray_get_items ();

  const auto &pinned = winome::get_config ().pinned_tray_icons;
  const bool show_panel_tray = (winome::get_config ().tray_location == "panel");
  auto is_tray_pinned = [&] (const winome::TrayIconEntry &it) -> bool {
    if (!show_panel_tray || pinned.empty ())
      return false;
    const std::string key = compact_tray_label (it.title, it.app_hint);
    for (const auto &p : pinned) {
      if (_stricmp (p.c_str (), key.c_str ()) == 0 ||
          (!it.app_hint.empty () &&
           _stricmp (p.c_str (), it.app_hint.c_str ()) == 0)) {
        return true;
      }
    }
    return false;
  };

  bool any_unpinned_attention = false;
  int pinned_cap_count = 0;
  for (const auto &item : items) {
    const bool shown_as_pinned = is_tray_pinned (item) && pinned_cap_count < 6;
    if (shown_as_pinned)
      ++pinned_cap_count;
    if (item.attention && !shown_as_pinned)
      any_unpinned_attention = true;
  }

  // Top bar stays minimalist GNOME-style: show only a single clean chevron
  // button with dynamic tooltip count instead of a row of inert colored icons,
  // and highlight it by color when any hidden tray item requests attention.
  if (st->tray_button != nullptr) {
    char tip[96];
    if (items.empty ()) {
      std::snprintf (tip, sizeof (tip), "%s",
                     winome::tr ("System Tray", "系统托盘"));
    } else {
      std::snprintf (tip, sizeof (tip),
                     winome::tr ("System Tray (%zu)", "系统托盘 (%zu)"),
                     items.size ());
    }
    gtk_widget_set_tooltip_text (st->tray_button, tip);
    if (any_unpinned_attention)
      gtk_widget_add_css_class (st->tray_button, "tray-attention");
    else
      gtk_widget_remove_css_class (st->tray_button, "tray-attention");
  }

  // #2 Pinned Tray Icons: render user-pinned tray items directly inline on top bar.
  if (st->tray_pinned_box != nullptr) {
    clear_box_children (st->tray_pinned_box);
    int pinned_shown = 0;
    if (show_panel_tray && !pinned.empty ()) {
      for (const auto &item : items) {
        if (!is_tray_pinned (item) || pinned_shown >= 6)
          continue;
        GtkWidget *pbtn = gtk_button_new ();
        gtk_widget_add_css_class (pbtn, "panel-button");
        if (item.attention)
          gtk_widget_add_css_class (pbtn, "tray-attention");
        gtk_widget_set_focus_on_click (pbtn, FALSE);
        gtk_widget_set_tooltip_text (pbtn, item.title.c_str ());
        gtk_button_set_child (GTK_BUTTON (pbtn), make_tray_image (item, 16));

        TrayRowPayload *pl = g_new (TrayRowPayload, 1);
        pl->id = item.id;
        g_object_set_data_full (G_OBJECT (pbtn), "tray-payload", pl, g_free);
        g_signal_connect (pbtn, "clicked", G_CALLBACK (on_tray_item_clicked),
                          nullptr);
        GtkGesture *rc = gtk_gesture_click_new ();
        gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (rc),
                                       GDK_BUTTON_SECONDARY);
        g_signal_connect (rc, "released", G_CALLBACK (on_tray_item_right_click),
                          pbtn);
        gtk_widget_add_controller (pbtn, GTK_EVENT_CONTROLLER (rc));

        GtkGesture *lp = gtk_gesture_long_press_new ();
        gtk_gesture_single_set_touch_only (GTK_GESTURE_SINGLE (lp), FALSE);
        g_signal_connect (lp, "pressed", G_CALLBACK (on_tray_item_long_press),
                          pbtn);
        gtk_widget_add_controller (pbtn, GTK_EVENT_CONTROLLER (lp));

        gtk_box_append (GTK_BOX (st->tray_pinned_box), pbtn);
        ++pinned_shown;
      }
    }
    gtk_widget_set_visible (st->tray_pinned_box, pinned_shown > 0 ? TRUE : FALSE);
  }

  if (st->tray_count_badge != nullptr) {
    if (items.empty ()) {
      gtk_widget_set_visible (st->tray_count_badge, FALSE);
    } else {
      char buf[32];
      std::snprintf (buf, sizeof (buf), "%zu", items.size ());
      gtk_label_set_text (GTK_LABEL (st->tray_count_badge), buf);
      gtk_widget_set_visible (st->tray_count_badge, TRUE);
    }
  }

  if (st->tray_grid != nullptr) {
    clear_grid_children (st->tray_grid);
    const bool empty = items.empty ();
    if (st->tray_empty_box != nullptr)
      gtk_widget_set_visible (st->tray_empty_box, empty ? TRUE : FALSE);
    if (st->tray_grid_scroll != nullptr)
      gtk_widget_set_visible (st->tray_grid_scroll, empty ? FALSE : TRUE);
    if (st->tray_hint_label != nullptr)
      gtk_widget_set_visible (st->tray_hint_label, empty ? FALSE : TRUE);

    constexpr int kCols = 4;
    int idx = 0;
    for (const auto &item : items) {
      GtkWidget *tile = gtk_button_new ();
      gtk_widget_add_css_class (tile, "tray-app-tile");
      if (item.attention)
        gtk_widget_add_css_class (tile, "tray-attention");
      gtk_widget_set_focus_on_click (tile, FALSE);
      gtk_widget_set_size_request (tile, 74, 74);

      GtkWidget *tile_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
      gtk_widget_set_halign (tile_box, GTK_ALIGN_CENTER);
      gtk_widget_set_valign (tile_box, GTK_ALIGN_CENTER);

      GtkWidget *icon = make_tray_image (item, 26);
      gtk_widget_add_css_class (icon, "tray-app-tile-icon");
      gtk_widget_set_halign (icon, GTK_ALIGN_CENTER);

      std::string short_name = compact_tray_label (item.title, item.app_hint);
      GtkWidget *lbl = gtk_label_new (short_name.c_str ());
      gtk_widget_add_css_class (lbl, "tray-app-tile-label");
      gtk_label_set_xalign (GTK_LABEL (lbl), 0.5f);
      gtk_label_set_single_line_mode (GTK_LABEL (lbl), TRUE);
      gtk_label_set_ellipsize (GTK_LABEL (lbl), PANGO_ELLIPSIZE_END);
      gtk_label_set_max_width_chars (GTK_LABEL (lbl), 8);
      gtk_widget_set_halign (lbl, GTK_ALIGN_CENTER);

      gtk_box_append (GTK_BOX (tile_box), icon);
      gtk_box_append (GTK_BOX (tile_box), lbl);
      gtk_button_set_child (GTK_BUTTON (tile), tile_box);
      const std::string tile_tip =
          item.title + "\n" +
          winome::tr ("Middle-click to pin/unpin to top bar",
                      "中键点击：固定/取消固定到顶栏");
      gtk_widget_set_tooltip_text (tile, tile_tip.c_str ());

      TrayRowPayload *payload = g_new (TrayRowPayload, 1);
      payload->id = item.id;
      g_object_set_data_full (G_OBJECT (tile), "tray-payload", payload, g_free);
      g_signal_connect (tile, "clicked",
                        G_CALLBACK (on_tray_item_clicked), nullptr);

      GtkGesture *right_click = gtk_gesture_click_new ();
      gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (right_click),
                                     GDK_BUTTON_SECONDARY);
      g_signal_connect (right_click, "released",
                        G_CALLBACK (on_tray_item_right_click), tile);
      gtk_widget_add_controller (tile, GTK_EVENT_CONTROLLER (right_click));

      GtkGesture *long_press = gtk_gesture_long_press_new ();
      gtk_gesture_single_set_touch_only (GTK_GESTURE_SINGLE (long_press), FALSE);
      g_signal_connect (long_press, "pressed",
                        G_CALLBACK (on_tray_item_long_press), tile);
      gtk_widget_add_controller (tile, GTK_EVENT_CONTROLLER (long_press));

      // Middle-click toggles pinning this tray app directly to top bar (#2).
      GtkGesture *mid_click = gtk_gesture_click_new ();
      gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (mid_click),
                                     GDK_BUTTON_MIDDLE);
      auto *pin_key = new std::string (short_name);
      g_signal_connect_data (
          mid_click, "released",
          G_CALLBACK (+[] (GtkGestureClick *, int, double, double, gpointer ud) {
            auto *k = static_cast<std::string *> (ud);
            if (k == nullptr || k->empty ())
              return;
            winome::WinomeConfig cfg = winome::get_config ();
            auto it = std::find_if (
                cfg.pinned_tray_icons.begin (), cfg.pinned_tray_icons.end (),
                [&] (const std::string &s) {
                  return _stricmp (s.c_str (), k->c_str ()) == 0;
                });
            if (it != cfg.pinned_tray_icons.end ())
              cfg.pinned_tray_icons.erase (it);
            else
              cfg.pinned_tray_icons.push_back (*k);
            winome::update_config (cfg);
          }),
          pin_key,
          [] (gpointer p, GClosure *) { delete static_cast<std::string *> (p); },
          static_cast<GConnectFlags> (0));
      gtk_widget_add_controller (tile, GTK_EVENT_CONTROLLER (mid_click));

      gtk_grid_attach (GTK_GRID (st->tray_grid), tile, idx % kCols, idx / kCols,
                       1, 1);
      ++idx;
    }
  }
}

static void
on_systray_changed (void *data)
{
  PanelStatus *st = static_cast<PanelStatus *> (data);
  if (st == nullptr || st->destroyed)
    return;
  if (winome::overview_is_animating ()) {
    schedule_deferred_panel_refresh (st, false, true, false);
    return;
  }
  rebuild_tray_views (st);
}

static void
on_tray_refresh_clicked (GtkButton *button G_GNUC_UNUSED,
                         gpointer G_GNUC_UNUSED data)
{
  winome::systray_refresh_async (true);
}

static void
on_tray_native_overflow_clicked (GtkButton *button G_GNUC_UNUSED,
                                 gpointer G_GNUC_UNUSED data)
{
  winome_shell_panel_close_popovers_immediate ();
  AllowSetForegroundWindow (ASFW_ANY);
  winome::systray_toggle_native_overflow ();
}

static void
on_tray_popover_map (GtkWidget *win G_GNUC_UNUSED, gpointer data)
{
  PanelStatus *st = static_cast<PanelStatus *> (data);
  winome::systray_refresh_async (false);
  rebuild_tray_views (st);
}

static GtkWidget *
create_tray_button (PanelStatus *st)
{
  GtkWidget *button = gtk_button_new ();
  gtk_widget_add_css_class (button, "panel-button");
  gtk_widget_add_css_class (button, "tray-panel-button");
  gtk_widget_set_focus_on_click (button, FALSE);
  gtk_widget_set_vexpand (button, TRUE);
  gtk_widget_set_tooltip_text (button, winome::tr ("System Tray", "系统托盘"));
  gtk_widget_set_visible (
      button, winome::get_config ().tray_location == "panel" ? TRUE : FALSE);
  st->tray_button = button;

  st->tray_inline_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (st->tray_inline_box, "panel-status-indicators-box");
  gtk_widget_set_valign (st->tray_inline_box, GTK_ALIGN_CENTER);

  GtkWidget *chevron = create_status_icon ("pan-down-symbolic");
  gtk_widget_add_css_class (chevron, "tray-chevron");
  gtk_image_set_pixel_size (GTK_IMAGE (chevron), 14);
  gtk_box_append (GTK_BOX (st->tray_inline_box), chevron);
  gtk_button_set_child (GTK_BUTTON (button), st->tray_inline_box);

  st->tray_menu = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_add_css_class (st->tray_menu, "tray-menu-box");
  g_object_set_data (G_OBJECT (st->tray_menu), "tray-popover",
                     GINT_TO_POINTER (1));
  gtk_widget_set_size_request (st->tray_menu, 336, -1);

  GtkWidget *header = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_add_css_class (header, "tray-menu-header");

  GtkWidget *title_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_hexpand (title_box, TRUE);
  gtk_widget_set_valign (title_box, GTK_ALIGN_CENTER);

  GtkWidget *title = gtk_label_new (winome::tr ("System Tray", "系统托盘"));
  gtk_widget_add_css_class (title, "tray-menu-title");
  gtk_label_set_xalign (GTK_LABEL (title), 0.0f);
  gtk_box_append (GTK_BOX (title_box), title);

  st->tray_count_badge = gtk_label_new ("");
  gtk_widget_add_css_class (st->tray_count_badge, "tray-count-badge");
  gtk_widget_set_valign (st->tray_count_badge, GTK_ALIGN_CENTER);
  gtk_widget_set_visible (st->tray_count_badge, FALSE);
  gtk_box_append (GTK_BOX (title_box), st->tray_count_badge);

  GtkWidget *refresh_btn = gtk_button_new_from_icon_name ("view-refresh-symbolic");
  gtk_widget_add_css_class (refresh_btn, "tray-header-button");
  gtk_widget_add_css_class (refresh_btn, "icon-button");
  gtk_widget_set_focus_on_click (refresh_btn, FALSE);
  gtk_widget_set_tooltip_text (refresh_btn, winome::tr ("Refresh", "刷新托盘"));
  g_signal_connect (refresh_btn, "clicked",
                    G_CALLBACK (on_tray_refresh_clicked), nullptr);

  GtkWidget *overflow_btn = gtk_button_new_from_icon_name ("open-menu-symbolic");
  gtk_widget_add_css_class (overflow_btn, "tray-header-button");
  gtk_widget_add_css_class (overflow_btn, "icon-button");
  gtk_widget_set_focus_on_click (overflow_btn, FALSE);
  gtk_widget_set_tooltip_text (
      overflow_btn,
      winome::tr ("Open Windows native tray", "打开 Windows 原生托盘"));
  g_signal_connect (overflow_btn, "clicked",
                    G_CALLBACK (on_tray_native_overflow_clicked), nullptr);

  gtk_box_append (GTK_BOX (header), title_box);
  gtk_box_append (GTK_BOX (header), refresh_btn);
  gtk_box_append (GTK_BOX (header), overflow_btn);
  gtk_box_append (GTK_BOX (st->tray_menu), header);

  st->tray_header_slots_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_visible (st->tray_header_slots_box, FALSE);
  gtk_box_append (GTK_BOX (st->tray_menu), st->tray_header_slots_box);

  // Empty state (centered GNOME muted icon + label + native tray shortcut).
  st->tray_empty_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_add_css_class (st->tray_empty_box, "tray-empty-box");
  gtk_widget_set_halign (st->tray_empty_box, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (st->tray_empty_box, GTK_ALIGN_CENTER);

  GtkWidget *empty_icon =
      gtk_image_new_from_icon_name ("applications-system-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (empty_icon), 40);
  gtk_widget_add_css_class (empty_icon, "tray-empty-icon");
  gtk_box_append (GTK_BOX (st->tray_empty_box), empty_icon);

  GtkWidget *empty_lbl = gtk_label_new (
      winome::tr ("No Tray Icons", "暂无托盘应用"));
  gtk_widget_add_css_class (empty_lbl, "tray-empty-title");
  gtk_box_append (GTK_BOX (st->tray_empty_box), empty_lbl);

  GtkWidget *empty_native_btn = gtk_button_new_with_label (
      winome::tr ("Open Windows Tray", "打开 Windows 原生托盘"));
  gtk_widget_add_css_class (empty_native_btn, "tray-header-button");
  gtk_widget_set_focus_on_click (empty_native_btn, FALSE);
  gtk_widget_set_halign (empty_native_btn, GTK_ALIGN_CENTER);
  g_signal_connect (empty_native_btn, "clicked",
                    G_CALLBACK (on_tray_native_overflow_clicked), nullptr);
  gtk_box_append (GTK_BOX (st->tray_empty_box), empty_native_btn);
  gtk_box_append (GTK_BOX (st->tray_menu), st->tray_empty_box);

  // 4-column GNOME rounded tile grid for active tray apps.
  st->tray_grid_scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (st->tray_grid_scroll),
                                  GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_propagate_natural_height (
      GTK_SCROLLED_WINDOW (st->tray_grid_scroll), TRUE);
  gtk_scrolled_window_set_max_content_height (
      GTK_SCROLLED_WINDOW (st->tray_grid_scroll), 260);

  st->tray_grid = gtk_grid_new ();
  gtk_widget_add_css_class (st->tray_grid, "tray-grid");
  gtk_grid_set_column_spacing (GTK_GRID (st->tray_grid), 6);
  gtk_grid_set_row_spacing (GTK_GRID (st->tray_grid), 6);
  gtk_grid_set_column_homogeneous (GTK_GRID (st->tray_grid), TRUE);
  gtk_widget_set_halign (st->tray_grid, GTK_ALIGN_FILL);
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (st->tray_grid_scroll),
                                 st->tray_grid);
  gtk_box_append (GTK_BOX (st->tray_menu), st->tray_grid_scroll);

  st->tray_hint_label = gtk_label_new (
      winome::tr ("Left-click to open · Right-click for menu",
                  "左键打开 · 右键弹出菜单"));
  gtk_widget_add_css_class (st->tray_hint_label, "tray-menu-hint");
  gtk_widget_set_halign (st->tray_hint_label, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (st->tray_menu), st->tray_hint_label);

  st->tray_footer_slots_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_visible (st->tray_footer_slots_box, FALSE);
  gtk_box_append (GTK_BOX (st->tray_menu), st->tray_footer_slots_box);

  GtkWidget *pop_win = make_panel_popover (button, st->tray_menu, FALSE);
  g_signal_connect (pop_win, "map", G_CALLBACK (on_tray_popover_map), st);

  rebuild_tray_views (st);
  return button;
}

static gboolean
on_volume_icon_scroll (GtkEventControllerScroll *ctrl,
                       double /*dx*/,
                       double dy,
                       gpointer ud)
{
  if (dy == 0.0)
    return FALSE;
  double vol = 0.5;
  bool muted = false;
  (void)winome::get_volume (&vol);
  (void)winome::get_mute (&muted);

  GdkEvent *ev = gtk_event_controller_get_current_event (
      GTK_EVENT_CONTROLLER (ctrl));
  const bool fine =
      ev != nullptr &&
      (gdk_event_get_modifier_state (ev) & GDK_SHIFT_MASK) != 0;
  const double step = fine ? 0.02 : 0.05;
  const double next = std::clamp (vol + (dy < 0.0 ? step : -step), 0.0, 1.0);
  if (dy < 0.0 && muted) {
    winome::toggle_mute ();
    muted = false;
  }
  winome::set_volume (next);
  winome::osd_show_volume_async (next, muted);
  if (auto *st = static_cast<PanelStatus *> (ud)) {
    if (st->quick_settings != nullptr)
      winome_quick_settings_refresh (st->quick_settings);
  }
  return TRUE;
}

static void
on_volume_icon_middle_click (GtkGestureClick *gesture,
                             int /*n_press*/,
                             double /*x*/,
                             double /*y*/,
                             gpointer ud)
{
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  double vol = 0.5;
  bool muted = false;
  (void)winome::get_volume (&vol);
  (void)winome::get_mute (&muted);
  winome::toggle_mute ();
  winome::osd_show_volume_async (vol, !muted);
  if (auto *st = static_cast<PanelStatus *> (ud)) {
    if (st->quick_settings != nullptr)
      winome_quick_settings_refresh (st->quick_settings);
  }
}

static GtkWidget *
create_quick_settings (PanelStatus *st)
{
  GtkWidget *button;
  GtkWidget *status_box;

  button = gtk_button_new ();
  gtk_widget_add_css_class (button, "panel-button");
  gtk_widget_set_focus_on_click (button, FALSE);
  gtk_widget_set_vexpand (button, TRUE);

  status_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL,
                            status_indicators_spacing ());
  gtk_widget_add_css_class (status_box, "panel-status-indicators-box");
  gtk_widget_set_valign (status_box, GTK_ALIGN_CENTER);

  // Order matches QuickSettings._setupIndicators(): network, bluetooth,
  // volume, system(battery) left to right (rightmost = battery).
  gtk_box_append (GTK_BOX (status_box),
                  make_indicator (&st->network_icon,
                                  "network-wireless-signal-good-symbolic"));
  gtk_box_append (GTK_BOX (status_box),
                  make_indicator (&st->bluetooth_icon,
                                  "bluetooth-active-symbolic"));
  GtkWidget *vol_ind =
      make_indicator (&st->volume_icon, "audio-volume-high-symbolic");
  GtkEventController *vol_scroll = gtk_event_controller_scroll_new (
      static_cast<GtkEventControllerScrollFlags> (
          GTK_EVENT_CONTROLLER_SCROLL_VERTICAL |
          GTK_EVENT_CONTROLLER_SCROLL_DISCRETE));
  g_signal_connect (vol_scroll, "scroll", G_CALLBACK (on_volume_icon_scroll),
                    st);
  gtk_widget_add_controller (vol_ind, vol_scroll);

  GtkGesture *vol_mid = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (vol_mid), GDK_BUTTON_MIDDLE);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (vol_mid),
                                              GTK_PHASE_CAPTURE);
  g_signal_connect (vol_mid, "pressed",
                    G_CALLBACK (on_volume_icon_middle_click), st);
  gtk_widget_add_controller (vol_ind, GTK_EVENT_CONTROLLER (vol_mid));
  gtk_box_append (GTK_BOX (status_box), vol_ind);

  st->battery_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (st->battery_box, "panel-status-indicators-box");
  gtk_widget_add_css_class (st->battery_box, "power-status");
  st->battery_icon = create_status_icon ("battery-level-100-symbolic");
  gtk_box_append (GTK_BOX (st->battery_box), st->battery_icon);
  st->battery_label = gtk_label_new ("");
  gtk_widget_set_visible (st->battery_label, FALSE);
  gtk_box_append (GTK_BOX (st->battery_box), st->battery_label);
  gtk_box_append (GTK_BOX (status_box), st->battery_box);

  gtk_button_set_child (GTK_BUTTON (button), status_box);

  // The status area opens the quick settings popover, right-aligned near the
  // status area.
  st->quick_settings = winome_quick_settings_new ();
  make_panel_popover (button, st->quick_settings, FALSE);

  return button;
}

// --- CSS --------------------------------------------------------------------

static GtkCssProvider *g_theme_provider = nullptr;
static GtkCssProvider *g_dynamic_theme_provider = nullptr;
static GtkCssProvider *g_dev_css_provider = nullptr;
static bool g_light_theme_active = false;
static bool g_accent_override_active = false;
static GdkRGBA g_accent_override_rgba = {0.208f, 0.518f, 0.894f, 1.0f};

bool
winome_shell_query_windows_accent_rgb (uint32_t *out_rgb)
{
  if (out_rgb == nullptr)
    return false;
  DWORD abgr = 0;
  DWORD sz = sizeof (abgr);
  if (RegGetValueW (HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\DWM",
                    L"AccentColor", RRF_RT_REG_DWORD, nullptr,
                    &abgr, &sz) == ERROR_SUCCESS) {
    const uint32_t r = abgr & 0xFFu;
    const uint32_t g = (abgr >> 8) & 0xFFu;
    const uint32_t b = (abgr >> 16) & 0xFFu;
    *out_rgb = (r << 16) | (g << 8) | b;
    return true;
  }
  DWORD argb = 0;
  BOOL opaque = FALSE;
  if (SUCCEEDED (DwmGetColorizationColor (&argb, &opaque))) {
    *out_rgb = argb & 0x00FFFFFFu;
    return true;
  }
  return false;
}

static bool
query_windows_light_shell_preference (void)
{
  DWORD val = 0;
  DWORD sz = sizeof (val);
  if (RegGetValueW (HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                    L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr,
                    &val, &sz) == ERROR_SUCCESS) {
    return val != 0;
  }
  if (RegGetValueW (HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                    L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr,
                    &val, &sz) == ERROR_SUCCESS) {
    return val != 0;
  }
  return false;
}

static std::string
build_light_shell_overlay_css (void)
{
  return
      /* === Popover cards, context menus, and modal dialogs === */
      ".popup-menu-content,\n"
      ".quick-settings-popover-card,\n"
      ".quick-settings,\n"
      ".datemenu-popover,\n"
      ".modal-dialog,\n"
      ".osd-window,\n"
      "window.winome-overview popover.background.winome-context-popover > contents,\n"
      "window#winomeAppFolderWindow popover.background.winome-context-popover > contents {\n"
      "  background-color: #fafafa;\n"
      "  color: #1e1e22;\n"
      "  border-color: rgba(0, 0, 0, 0.14);\n"
      "}\n"
      "window#winomeModalDialogWindow,\n"
      "window#winomeRunDialogWindow,\n"
      "window#winomeEndSessionLightbox {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".modal-dialog {\n"
      "  border: 1px solid rgba(0, 0, 0, 0.14);\n"
      "  box-shadow: 0 12px 32px 0 rgba(0, 0, 0, 0.24);\n"
      "}\n"
      ".modal-dialog .headline,\n"
      ".modal-dialog .end-session-dialog-subject,\n"
      ".modal-dialog label {\n"
      "  color: #111114;\n"
      "}\n"
      ".modal-dialog .description,\n"
      ".modal-dialog .end-session-dialog-description,\n"
      ".modal-dialog.run-dialog .run-dialog-description {\n"
      "  color: rgba(30, 30, 34, 0.72);\n"
      "}\n"
      ".modal-dialog.run-dialog .run-dialog-description.run-dialog-error-text,\n"
      ".prompt-dialog .prompt-dialog-error-label {\n"
      "  color: #c01c28;\n"
      "}\n"
      ".modal-dialog.run-dialog entry.run-dialog-entry,\n"
      ".prompt-dialog passwordentry.prompt-dialog-password-entry,\n"
      ".prompt-dialog .prompt-dialog-password-entry {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #111114;\n"
      "  caret-color: #111114;\n"
      "}\n"
      ".modal-dialog.run-dialog entry.run-dialog-entry:hover,\n"
      ".prompt-dialog passwordentry.prompt-dialog-password-entry:hover,\n"
      ".prompt-dialog .prompt-dialog-password-entry:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.11);\n"
      "  color: #111114;\n"
      "}\n"
      ".modal-dialog.run-dialog entry.run-dialog-entry:focus,\n"
      ".modal-dialog.run-dialog entry.run-dialog-entry:focus-within,\n"
      ".prompt-dialog passwordentry.prompt-dialog-password-entry:focus-within,\n"
      ".prompt-dialog .prompt-dialog-password-entry:focus-within {\n"
      "  background-color: #ffffff;\n"
      "  color: #111114;\n"
      "  box-shadow: inset 0 0 0 2px @winome_focus_ring;\n"
      "}\n"
      ".prompt-dialog passwordentry.prompt-dialog-password-entry text {\n"
      "  color: #111114;\n"
      "  caret-color: #111114;\n"
      "}\n"
      ".prompt-dialog passwordentry.prompt-dialog-password-entry text placeholder,\n"
      ".modal-dialog.run-dialog entry.run-dialog-entry placeholder {\n"
      "  color: rgba(30, 30, 34, 0.50);\n"
      "}\n"
      ".prompt-dialog .prompt-dialog-password-entry image {\n"
      "  color: rgba(30, 30, 34, 0.72);\n"
      "}\n"
      ".prompt-dialog .prompt-dialog-password-entry image:hover {\n"
      "  color: #111114;\n"
      "}\n"
      ".modal-dialog .modal-dialog-button-box .modal-dialog-button,\n"
      ".modal-dialog .modal-dialog-button {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".modal-dialog .modal-dialog-button-box .modal-dialog-button:hover,\n"
      ".modal-dialog .modal-dialog-button:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.13);\n"
      "  color: #111114;\n"
      "}\n"
      ".modal-dialog .modal-dialog-button-box .modal-dialog-button:active,\n"
      ".modal-dialog .modal-dialog-button:active {\n"
      "  background-color: rgba(0, 0, 0, 0.18);\n"
      "  color: #111114;\n"
      "}\n"
      ".modal-dialog .modal-dialog-button-box .modal-dialog-button:disabled,\n"
      ".modal-dialog.prompt-dialog .modal-dialog-button:disabled {\n"
      "  background-color: rgba(0, 0, 0, 0.04);\n"
      "  color: rgba(30, 30, 34, 0.38);\n"
      "}\n"
      ".modal-dialog .modal-dialog-button-box .modal-dialog-button:focus-visible,\n"
      ".modal-dialog .modal-dialog-button:focus-visible {\n"
      "  color: #111114;\n"
      "  box-shadow: inset 0 0 0 2px @winome_focus_ring;\n"
      "  background-color: alpha(@winome_accent_color, 0.12);\n"
      "}\n"
      ".modal-dialog .modal-dialog-button.destructive-action {\n"
      "  background-color: #e01b24;\n"
      "  color: #ffffff;\n"
      "}\n"
      ".modal-dialog .modal-dialog-button.destructive-action:hover {\n"
      "  background-color: #c01c28;\n"
      "  color: #ffffff;\n"
      "}\n"
      /* === Context popovers & Overview Window HUD === */
      "window.winome-overview popover.background.winome-window-hud > contents {\n"
      "  background-color: rgba(250, 250, 251, 0.96);\n"
      "  color: #1e1e22;\n"
      "  border: 1px solid rgba(0, 0, 0, 0.14);\n"
      "  box-shadow: 0 8px 24px 0 rgba(0, 0, 0, 0.22), 0 2px 6px 0 rgba(0, 0, 0, 0.12);\n"
      "}\n"
      ".winome-window-hud-title {\n"
      "  color: rgba(30, 30, 34, 0.84);\n"
      "}\n"
      ".winome-window-hud-pill {\n"
      "  background-color: rgba(0, 0, 0, 0.07);\n"
      "  color: #1e1e22;\n"
      "  border: 1px solid rgba(0, 0, 0, 0.08);\n"
      "}\n"
      ".winome-window-hud-pill:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.13);\n"
      "  color: #111114;\n"
      "}\n"
      ".winome-window-hud-pill:active {\n"
      "  background-color: rgba(0, 0, 0, 0.19);\n"
      "}\n"
      ".winome-window-hud-pill.destructive {\n"
      "  background-color: rgba(224, 27, 36, 0.12);\n"
      "  border-color: rgba(224, 27, 36, 0.34);\n"
      "  color: #c01c28;\n"
      "}\n"
      ".winome-window-hud-pill.destructive:hover {\n"
      "  background-color: #e01b24;\n"
      "  color: #ffffff;\n"
      "}\n"
      ".winome-window-hud-sep,\n"
      ".winome-menu-sep,\n"
      "separator.popup-separator-menu-item,\n"
      ".popup-separator-menu-item-separator {\n"
      "  background-color: rgba(0, 0, 0, 0.10);\n"
      "}\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item,\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item label,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item label {\n"
      "  color: #1e1e22;\n"
      "}\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:hover,\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:focus-visible,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:hover,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:focus-visible {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #111114;\n"
      "}\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:hover label,\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:focus-visible label,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:hover label,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:focus-visible label {\n"
      "  color: #111114;\n"
      "}\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:active,\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:active:hover,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:active,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:active:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.14);\n"
      "  color: #111114;\n"
      "}\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:disabled,\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:disabled label,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:disabled,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:disabled label {\n"
      "  color: rgba(30, 30, 34, 0.40);\n"
      "}\n"
      "label.popup-menu-item.popup-inactive-menu-item:disabled {\n"
      "  color: rgba(30, 30, 34, 0.56);\n"
      "}\n"
      /* === IME / Win+X / Tray Popover === */
      ".winome-menu-title,\n"
      ".winome-menu-header-icon,\n"
      ".winome-menu-row,\n"
      ".winome-menu-row label,\n"
      ".winome-menu-row image,\n"
      ".tray-menu-title {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".winome-menu-row:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "}\n"
      ".winome-menu-row:active {\n"
      "  background-color: rgba(0, 0, 0, 0.13);\n"
      "}\n"
      ".winome-menu-row.active {\n"
      "  background-color: alpha(@winome_accent_color, 0.14);\n"
      "}\n"
      ".winome-ime-code-badge,\n"
      ".winome-key-badge,\n"
      ".tray-count-badge {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: rgba(30, 30, 34, 0.80);\n"
      "}\n"
      ".tray-header-button {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".tray-header-button:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.13);\n"
      "}\n"
      ".tray-header-button:active {\n"
      "  background-color: rgba(0, 0, 0, 0.19);\n"
      "}\n"
      ".tray-app-tile {\n"
      "  background-color: rgba(0, 0, 0, 0.05);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".tray-app-tile:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.10);\n"
      "  color: #111114;\n"
      "}\n"
      ".tray-app-tile:active {\n"
      "  background-color: rgba(0, 0, 0, 0.16);\n"
      "  color: #111114;\n"
      "}\n"
      ".tray-app-tile-label {\n"
      "  color: rgba(30, 30, 34, 0.90);\n"
      "}\n"
      ".tray-empty-icon {\n"
      "  color: rgba(30, 30, 34, 0.36);\n"
      "}\n"
      ".tray-empty-title {\n"
      "  color: rgba(30, 30, 34, 0.58);\n"
      "}\n"
      ".tray-menu-hint {\n"
      "  color: rgba(30, 30, 34, 0.50);\n"
      "}\n"
      /* === Quick Settings toggles, menus, sliders, and Background Apps === */
      ".quick-toggle,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button,\n"
      ".icon-button,\n"
      ".quick-settings-system-item .icon-button,\n"
      ".quick-settings-system-item .power-item {\n"
      "  background-color: rgba(0, 0, 0, 0.07);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-toggle:hover,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:hover,\n"
      ".icon-button:hover,\n"
      ".quick-settings-system-item .icon-button:hover,\n"
      ".quick-settings-system-item .power-item:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.12);\n"
      "  color: #111114;\n"
      "}\n"
      ".quick-toggle:active,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:active,\n"
      ".icon-button:active,\n"
      ".quick-settings-system-item .icon-button:active {\n"
      "  background-color: rgba(0, 0, 0, 0.17);\n"
      "  color: #111114;\n"
      "}\n"
      ".quick-toggle .quick-toggle-title,\n"
      ".quick-toggle label,\n"
      ".quick-toggle image,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button image,\n"
      ".quick-slider .icon-button image {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-toggle .quick-toggle-subtitle,\n"
      ".quick-toggle-subtitle {\n"
      "  color: rgba(30, 30, 34, 0.65);\n"
      "}\n"
      ".quick-toggle-has-menu .quick-toggle-separator {\n"
      "  background-color: rgba(0, 0, 0, 0.14);\n"
      "}\n"
      /* Preserve crisp light foreground on accent-colored :checked toggles */
      ".quick-toggle:checked,\n"
      ".quick-toggle:checked:hover,\n"
      ".quick-toggle:checked:active,\n"
      ".quick-toggle-has-menu:checked .quick-toggle-menu-button,\n"
      ".quick-toggle-has-menu:checked .quick-toggle-menu-button:hover,\n"
      ".quick-toggle-has-menu:checked .quick-toggle-menu-button:active,\n"
      ".quick-toggle:checked .quick-toggle-title,\n"
      ".quick-toggle:checked label,\n"
      ".quick-toggle:checked image,\n"
      ".quick-toggle-has-menu:checked .quick-toggle-menu-button image {\n"
      "  color: #ffffff;\n"
      "}\n"
      ".quick-toggle:checked .quick-toggle-subtitle {\n"
      "  color: rgba(255, 255, 255, 0.86);\n"
      "}\n"
      ".quick-toggle:checked {\n"
      "  background-color: @winome_accent_color;\n"
      "}\n"
      ".quick-toggle:checked:hover {\n"
      "  background-color: shade(@winome_accent_color, 1.07);\n"
      "}\n"
      ".quick-toggle-has-menu:checked .quick-toggle-menu-button {\n"
      "  background-color: mix(@winome_accent_color, #ffffff, 0.15);\n"
      "}\n"
      ".quick-toggle-has-menu:checked .quick-toggle-menu-button:hover {\n"
      "  background-color: mix(@winome_accent_color, #ffffff, 0.22);\n"
      "}\n"
      ".quick-toggle-has-menu:checked .quick-toggle-separator {\n"
      "  background-color: mix(#ffffff, @winome_accent_color, 0.70);\n"
      "}\n"
      ".quick-slider .icon-button {\n"
      "  background-color: transparent;\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-slider .icon-button:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "}\n"
      ".quick-toggle-menu {\n"
      "  background-color: #efefef;\n"
      "  color: #1e1e22;\n"
      "  border: 1px solid rgba(0, 0, 0, 0.08);\n"
      "}\n"
      ".quick-toggle-menu .header .title {\n"
      "  color: #111114;\n"
      "}\n"
      ".quick-toggle-menu .header .subtitle {\n"
      "  color: rgba(30, 30, 34, 0.65);\n"
      "}\n"
      ".quick-toggle-menu .header .icon {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-toggle-menu .header .icon.active {\n"
      "  background-color: @winome_accent_color;\n"
      "  color: #ffffff;\n"
      "}\n"
      ".quick-toggle-menu .popup-menu-item,\n"
      ".quick-toggle-menu .popup-menu-item label,\n"
      ".quick-toggle-menu .popup-menu-item image,\n"
      ".popup-menu-item,\n"
      ".popup-menu-item label,\n"
      ".popup-menu-item image {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-toggle-menu .popup-menu-item:hover,\n"
      ".popup-menu-item:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #111114;\n"
      "}\n"
      ".quick-toggle-menu .popup-menu-item:active,\n"
      ".popup-menu-item:active {\n"
      "  background-color: rgba(0, 0, 0, 0.14);\n"
      "  color: #111114;\n"
      "}\n"
      ".quick-toggle.background-apps-quick-toggle,\n"
      ".quick-toggle.background-apps-quick-toggle.button,\n"
      ".quick-toggle.background-apps-quick-toggle label,\n"
      ".quick-toggle.background-apps-quick-toggle image,\n"
      ".background-app-item,\n"
      ".background-app-item .title {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-toggle.background-apps-quick-toggle,\n"
      ".quick-toggle.background-apps-quick-toggle.button {\n"
      "  background-color: transparent;\n"
      "}\n"
      ".quick-toggle.background-apps-quick-toggle:hover,\n"
      ".quick-toggle.background-apps-quick-toggle.button:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.07);\n"
      "  color: #111114;\n"
      "}\n"
      ".quick-toggle.background-apps-quick-toggle:active,\n"
      ".quick-toggle.background-apps-quick-toggle.button:active {\n"
      "  background-color: rgba(0, 0, 0, 0.12);\n"
      "  color: #111114;\n"
      "}\n"
      ".background-apps-desc,\n"
      ".background-app-item .subtitle {\n"
      "  color: rgba(30, 30, 34, 0.65);\n"
      "}\n"
      ".quick-toggle-menu .bg-app-action-btn {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-toggle-menu .bg-app-action-btn:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.14);\n"
      "}\n"
      ".quick-toggle-menu .bg-app-action-btn:active {\n"
      "  background-color: rgba(0, 0, 0, 0.20);\n"
      "}\n"
      "button.bg-app-force-kill-btn {\n"
      "  background-color: rgba(224, 27, 36, 0.12);\n"
      "  border: 1px solid rgba(224, 27, 36, 0.38);\n"
      "  color: #c01c28;\n"
      "}\n"
      "button.bg-app-force-kill-btn:hover {\n"
      "  background-color: #e01b24;\n"
      "  border-color: #c01c28;\n"
      "  color: #ffffff;\n"
      "}\n"
      /* === Notification Center, Calendar, Messages, and Floating Toasts === */
      ".message,\n"
      ".notification-banner,\n"
      ".events-button,\n"
      ".world-clocks-button,\n"
      ".weather-button {\n"
      "  background-color: #ffffff;\n"
      "  border: 1px solid rgba(0, 0, 0, 0.09);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".events-button:hover,\n"
      ".world-clocks-button:hover,\n"
      ".weather-button:hover,\n"
      ".message:hover {\n"
      "  background-color: #f2f2f4;\n"
      "}\n"
      ".events-section-title,\n"
      ".world-clocks-header,\n"
      ".world-clocks-city,\n"
      ".world-clocks-time,\n"
      ".message .message-title,\n"
      ".message-group-title {\n"
      "  color: #111114;\n"
      "}\n"
      ".event-time,\n"
      ".world-clocks-timezone,\n"
      ".message .message-body,\n"
      ".message .message-secondary-bin,\n"
      ".message-list-placeholder {\n"
      "  color: rgba(30, 30, 34, 0.62);\n"
      "}\n"
      ".message .message-header .message-close-button,\n"
      ".message .message-header .message-expand-button,\n"
      ".message-media-control,\n"
      ".message .notification-actions button.notification-button,\n"
      ".message-list-clear-button,\n"
      ".datemenu-popover .button {\n"
      "  background-color: rgba(0, 0, 0, 0.07);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".message .message-header .message-close-button:hover,\n"
      ".message .message-header .message-expand-button:hover,\n"
      ".message-media-control:hover,\n"
      ".message .notification-actions button.notification-button:hover,\n"
      ".message-list-clear-button:hover,\n"
      ".datemenu-popover .button:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.13);\n"
      "  color: #111114;\n"
      "}\n"
      ".message .message-header .message-close-button:active,\n"
      ".message .message-header .message-expand-button:active,\n"
      ".message-media-control:active,\n"
      ".message .notification-actions button.notification-button:active,\n"
      ".message-list-clear-button:active,\n"
      ".datemenu-popover .button:active {\n"
      "  background-color: rgba(0, 0, 0, 0.18);\n"
      "}\n"
      ".message-list-clear-button:disabled {\n"
      "  background-color: rgba(0, 0, 0, 0.04);\n"
      "  color: rgba(30, 30, 34, 0.36);\n"
      "}\n"
      ".datemenu-popover .dnd-button,\n"
      ".datemenu-popover label {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".toggle-switch,\n"
      "switch.toggle-switch {\n"
      "  background-color: rgba(0, 0, 0, 0.20);\n"
      "}\n"
      ".toggle-switch:checked,\n"
      "switch.toggle-switch:checked {\n"
      "  background-color: @winome_accent_color;\n"
      "}\n"
      ".datemenu-today-button,\n"
      ".datemenu-today-button:hover,\n"
      ".datemenu-today-button:focus {\n"
      "  background-color: transparent;\n"
      "  box-shadow: none;\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".datemenu-today-button:active:not(.today-selected) {\n"
      "  background-color: rgba(0, 0, 0, 0.10);\n"
      "}\n"
      ".datemenu-today-button .day-label,\n"
      ".datemenu-today-button .date-label {\n"
      "  color: #111114;\n"
      "}\n"
      ".datemenu-today-button.today-selected .day-label,\n"
      ".datemenu-today-button.today-selected .date-label {\n"
      "  color: rgba(30, 30, 34, 0.68);\n"
      "}\n"
      ".calendar .calendar-month-header .pager-button {\n"
      "  color: #1e1e22;\n"
      "  background-color: transparent;\n"
      "}\n"
      ".calendar .calendar-month-header .pager-button:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #111114;\n"
      "}\n"
      ".calendar .calendar-month-header .pager-button:active {\n"
      "  background-color: rgba(0, 0, 0, 0.14);\n"
      "}\n"
      ".calendar .calendar-day,\n"
      ".calendar .calendar-month-label,\n"
      ".calendar .calendar-day-heading {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".calendar .calendar-day:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #111114;\n"
      "}\n"
      ".calendar .calendar-nonwork-day {\n"
      "  color: rgba(30, 30, 34, 0.62);\n"
      "}\n"
      ".calendar .calendar-other-month {\n"
      "  color: rgba(30, 30, 34, 0.38);\n"
      "}\n"
      ".calendar .calendar-week-number {\n"
      "  background-color: rgba(0, 0, 0, 0.05);\n"
      "  color: rgba(30, 30, 34, 0.55);\n"
      "}\n"
      ".calendar .calendar-day.selected,\n"
      ".calendar .calendar-day:selected {\n"
      "  background-color: rgba(0, 0, 0, 0.10);\n"
      "  box-shadow: none;\n"
      "  outline: none;\n"
      "  color: #111114;\n"
      "}\n"
      ".calendar .calendar-day.selected:hover,\n"
      ".calendar .calendar-day:selected:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.15);\n"
      "  box-shadow: none;\n"
      "  outline: none;\n"
      "  color: #111114;\n"
      "}\n"
      ".calendar .calendar-today,\n"
      ".calendar .calendar-today:hover,\n"
      ".calendar .calendar-today.selected,\n"
      ".calendar .calendar-today.selected:hover {\n"
      "  background-color: @winome_accent_color;\n"
      "  color: #ffffff;\n"
      "}\n"
      "button.message-group-toggle,\n"
      "button.message-group-clear {\n"
      "  color: rgba(30, 30, 34, 0.86);\n"
      "}\n"
      "button.message-group-toggle:hover,\n"
      "button.message-group-clear:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #111114;\n"
      "}\n"
      ".message-group-count {\n"
      "  background-color: rgba(0, 0, 0, 0.10);\n"
      "  color: rgba(30, 30, 34, 0.85);\n"
      "}\n"
      "button.message-stack-peek {\n"
      "  background-color: rgba(0, 0, 0, 0.05);\n"
      "  border-color: rgba(0, 0, 0, 0.08);\n"
      "  color: rgba(30, 30, 34, 0.72);\n"
      "}\n"
      "button.message-stack-peek:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.10);\n"
      "  color: #111114;\n"
      "}\n"
      "window.quick-settings-popover-window scrollbar slider {\n"
      "  background-color: rgba(0, 0, 0, 0.28);\n"
      "}\n"
      "window.quick-settings-popover-window scrollbar slider:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.42);\n"
      "}\n"
      "window.quick-settings-popover-window scrollbar slider:active {\n"
      "  background-color: rgba(0, 0, 0, 0.54);\n"
      "}\n"
      "#winomeOsdWindow,\n"
      "#winomeOsdWindow image,\n"
      "#winomeOsdWindow label {\n"
      "  color: #1e1e22;\n"
      "}\n";
}

bool
winome_shell_is_light_theme (void)
{
  return g_light_theme_active;
}

bool
winome_shell_active_accent_rgba (GdkRGBA *out)
{
  if (!g_accent_override_active)
    return false;
  if (out != nullptr)
    *out = g_accent_override_rgba;
  return true;
}

bool
winome_shell_sync_dynamic_theme (void)
{
  const auto &cfg = winome::get_config ();
  std::string css;

  const bool use_light =
      (cfg.shell_theme_mode == "light") ||
      (cfg.shell_theme_mode == "auto" && query_windows_light_shell_preference ());
  if (use_light)
    css += build_light_shell_overlay_css ();

  uint32_t raw_accent_rgb = 0;
  uint32_t accent_rgb = 0;
  bool next_accent_active = false;
  GdkRGBA next_accent_rgba{};
  if (cfg.follow_windows_accent &&
      winome_shell_query_windows_accent_rgb (&raw_accent_rgb)) {
    accent_rgb = winome_shell_snap_accent_to_gnome_palette (raw_accent_rgb);
    next_accent_active = true;
    next_accent_rgba = GdkRGBA{
        static_cast<float> ((accent_rgb >> 16) & 0xFFu) / 255.0f,
        static_cast<float> ((accent_rgb >> 8) & 0xFFu) / 255.0f,
        static_cast<float> (accent_rgb & 0xFFu) / 255.0f,
        1.0f,
    };
    css += winome_shell_build_accent_override_css (accent_rgb);
  }

  static bool s_synced_once = false;
  static std::string s_last_css;
  static bool s_last_accent_active = false;
  static uint32_t s_last_accent_rgb = 0;

  const bool changed = !s_synced_once || css != s_last_css ||
                       use_light != g_light_theme_active ||
                       next_accent_active != s_last_accent_active ||
                       (next_accent_active && accent_rgb != s_last_accent_rgb);

  g_light_theme_active = use_light;
  g_accent_override_active = next_accent_active;
  if (next_accent_active)
    g_accent_override_rgba = next_accent_rgba;

  if (!changed)
    return false;

  const bool was_synced = s_synced_once;
  s_synced_once = true;
  s_last_css = css;
  s_last_accent_active = next_accent_active;
  s_last_accent_rgb = accent_rgb;

  if (g_dynamic_theme_provider != nullptr)
    gtk_css_provider_load_from_string (g_dynamic_theme_provider, css.c_str ());
  for (GList *l = g_open_popovers; l != nullptr; l = l->next) {
    auto *pp = static_cast<PanelPopover *> (l->data);
    if (pp != nullptr && pp->arrow_area != nullptr)
      gtk_widget_queue_draw (pp->arrow_area);
  }
  winome_quick_settings_invalidate_theme_cache ();
  if (was_synced) {
    winome::plugin_host_emit_theme_changed (use_light ? "light" : "dark",
                                            next_accent_active, accent_rgb);
  }
  return true;
}

static void
load_optional_dev_css (GtkCssProvider *provider)
{
  if (provider == nullptr)
    return;
  if (!winome::get_config ().developer_mode || winome::is_safe_mode ()) {
    gtk_css_provider_load_from_string (provider, "");
    return;
  }
  const std::wstring dir = winome::app_data_dir ();
  if (dir.empty ()) {
    gtk_css_provider_load_from_string (provider, "");
    return;
  }
  const std::wstring css_path = dir + L"\\user-debug.css";
  HANDLE f = CreateFileW (css_path.c_str (), GENERIC_READ, FILE_SHARE_READ,
                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) {
    gtk_css_provider_load_from_string (provider, "");
    return;
  }
  LARGE_INTEGER sz {};
  std::string content;
  if (GetFileSizeEx (f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 1048576) {
    content.resize (static_cast<size_t> (sz.QuadPart));
    DWORD got = 0;
    if (ReadFile (f, content.data (), static_cast<DWORD> (sz.QuadPart),
                  &got, nullptr)) {
      content.resize (got);
    } else {
      content.clear ();
    }
  }
  CloseHandle (f);
  gtk_css_provider_load_from_string (provider, content.c_str ());
}

static void
load_css (GtkWidget *panel G_GNUC_UNUSED)
{
  GdkDisplay *display = gdk_display_get_default ();

  if (g_theme_provider == nullptr) {
    g_theme_provider = gtk_css_provider_new ();
    gtk_css_provider_load_from_resource (g_theme_provider,
                                         "/org/winome/theme/gnome-shell-gtk4.css");

    // Register custom GNOME Shell symbolic icons bundled in GResource alongside CSS.
    gtk_icon_theme_add_resource_path (gtk_icon_theme_get_for_display (display),
                                      "/org/winome/theme/icons");

    // Load at display scope so descendant selectors (#panel .panel-button,
    // #panel .panel-button.clock-display .clock, etc.) match all child widgets.
    gtk_style_context_add_provider_for_display (
      display,
      GTK_STYLE_PROVIDER (g_theme_provider),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  }

  {
    static GtkCssProvider *s_badge_css = nullptr;
    if (s_badge_css == nullptr) {
      s_badge_css = gtk_css_provider_new ();
      gtk_css_provider_load_from_string (
          s_badge_css,
          ".winome-unread-badge {"
          "  background-color: #e01b24;"
          "  color: #ffffff;"
          "  font-size: 10px;"
          "  font-weight: 700;"
          "  min-width: 16px;"
          "  min-height: 16px;"
          "  padding: 0 5px;"
          "  border-radius: 999px;"
          "}\n"
          "#panel .panel-button.ime-panel-button {"
          "  padding: 0 9px;"
          "}\n"
          ".winome-ime-label {"
          "  font-size: 0.92em;"
          "  font-weight: 700;"
          "  letter-spacing: 0.2px;"
          "  min-width: 20px;"
          "  padding: 0 2px;"
          "}\n"
          ".quick-settings-popover-card.winome-menu-card {"
          "  border-radius: 20px;"
          "  padding: 0;"
          "}\n"
          ".winome-menu-box {"
          "  padding: 10px;"
          "}\n"
          ".winome-menu-header {"
          "  padding: 4px 10px 8px 10px;"
          "}\n"
          ".winome-menu-header-icon {"
          "  opacity: 0.78;"
          "}\n"
          ".winome-menu-title {"
          "  font-weight: 700;"
          "  font-size: 0.94em;"
          "  color: #ffffff;"
          "}\n"
          ".winome-menu-row {"
          "  background-image: none;"
          "  border-image: none;"
          "  border-style: none;"
          "  background-color: transparent;"
          "  color: #ffffff;"
          "  border-radius: 10px;"
          "  padding: 7px 10px;"
          "  min-height: 34px;"
          "  font-weight: 500;"
          "  transition-property: background-color, color;"
          "  transition-duration: 120ms;"
          "}\n"
          ".winome-menu-row:hover {"
          "  background-color: rgba(255, 255, 255, 0.11);"
          "}\n"
          ".winome-menu-row:active {"
          "  background-color: rgba(255, 255, 255, 0.17);"
          "}\n"
          ".winome-menu-row.active {"
          "  background-color: rgba(255, 255, 255, 0.08);"
          "  font-weight: 700;"
          "}\n"
          ".winome-menu-row-icon {"
          "  opacity: 0.88;"
          "}\n"
          ".winome-ime-code-badge,"
          ".winome-key-badge {"
          "  background-color: rgba(255, 255, 255, 0.12);"
          "  color: rgba(255, 255, 255, 0.85);"
          "  border-radius: 6px;"
          "  padding: 1px 6px;"
          "  font-size: 0.78em;"
          "  font-weight: 700;"
          "}\n"
          ".winome-menu-sep {"
          "  background-color: rgba(255, 255, 255, 0.10);"
          "  min-height: 1px;"
          "  margin: 5px 8px;"
          "}\n"
          ".message-notification-group {"
          "  margin-top: 2px;"
          "  margin-bottom: 4px;"
          "}\n"
          ".message-group-header {"
          "  margin: 2px 0 0 0;"
          "}\n"
          "button.message-group-toggle,"
          "button.message-group-clear {"
          "  background-image: none;"
          "  border-image: none;"
          "  border-style: none;"
          "  box-shadow: none;"
          "  background-color: transparent;"
          "  color: rgba(255, 255, 255, 0.88);"
          "  border-radius: 8px;"
          "  min-height: 26px;"
          "  padding: 3px 8px;"
          "  transition-property: background-color, color;"
          "  transition-duration: 120ms;"
          "}\n"
          "button.message-group-clear {"
          "  color: rgba(255, 255, 255, 0.70);"
          "  font-size: 0.86em;"
          "  font-weight: 600;"
          "}\n"
          "button.message-group-toggle:hover,"
          "button.message-group-clear:hover {"
          "  background-color: rgba(255, 255, 255, 0.10);"
          "  color: #ffffff;"
          "}\n"
          "button.message-group-toggle:active,"
          "button.message-group-clear:active {"
          "  background-color: rgba(255, 255, 255, 0.16);"
          "}\n"
          ".message-group-chevron {"
          "  opacity: 0.80;"
          "}\n"
          ".message-group-title {"
          "  font-weight: 700;"
          "  font-size: 0.90em;"
          "}\n"
          ".message-group-count {"
          "  background-color: rgba(255, 255, 255, 0.14);"
          "  color: rgba(255, 255, 255, 0.90);"
          "  border-radius: 999px;"
          "  padding: 1px 7px;"
          "  min-height: 16px;"
          "  font-size: 0.78em;"
          "  font-weight: 700;"
          "}\n"
          ".message.message-stack-top {"
          "  margin-bottom: 0;"
          "}\n"
          "button.message-stack-peek {"
          "  background-image: none;"
          "  border-image: none;"
          "  box-shadow: none;"
          "  background-color: rgba(255, 255, 255, 0.05);"
          "  border: 1px solid rgba(255, 255, 255, 0.07);"
          "  border-top-style: none;"
          "  color: rgba(255, 255, 255, 0.76);"
          "  border-radius: 0 0 11px 11px;"
          "  margin: 0 10px 2px 10px;"
          "  padding: 4px 10px;"
          "  min-height: 24px;"
          "  font-size: 0.84em;"
          "  font-weight: 600;"
          "  transition-property: background-color, color;"
          "  transition-duration: 120ms;"
          "}\n"
          "button.message-stack-peek:hover {"
          "  background-color: rgba(255, 255, 255, 0.11);"
          "  color: #ffffff;"
          "}\n"
          "button.message-stack-peek:active {"
          "  background-color: rgba(255, 255, 255, 0.16);"
          "}\n"
          "button.bg-app-force-kill-btn {"
          "  background-color: rgba(224, 27, 36, 0.26);"
          "  border: 1px solid rgba(255, 107, 107, 0.78);"
          "  color: #ff6b6b;"
          "}\n"
          "button.bg-app-force-kill-btn:hover {"
          "  background-color: rgba(224, 27, 36, 0.44);"
          "  border-color: rgba(255, 138, 138, 0.94);"
          "  color: #ffffff;"
          "}\n"
          "button.bg-app-force-kill-btn:active {"
          "  background-color: #e01b24;"
          "  border-color: #ff8a8a;"
          "  color: #ffffff;"
          "}\n"
          "#panel .panel-button.tray-attention {"
          "  background-color: rgba(245, 166, 35, 0.30);"
          "  background-clip: padding-box;"
          "  box-shadow: inset 0 0 0 1px rgba(255, 196, 77, 0.85);"
          "  color: #ffd166;"
          "}\n"
          "#panel .panel-button.tray-attention:hover {"
          "  background-color: rgba(245, 166, 35, 0.44);"
          "}\n"
          "button.tray-app-tile.tray-attention {"
          "  background-color: rgba(245, 166, 35, 0.24);"
          "  border: 1px solid rgba(255, 196, 77, 0.85);"
          "}\n"
          "button.tray-app-tile.tray-attention:hover {"
          "  background-color: rgba(245, 166, 35, 0.36);"
          "}\n"
          ".background-app-item.tray-attention {"
          "  background-color: rgba(245, 166, 35, 0.22);"
          "  border: 1px solid rgba(255, 196, 77, 0.78);"
          "}\n");
      gtk_style_context_add_provider_for_display (
          display,
          GTK_STYLE_PROVIDER (s_badge_css),
          GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    }
  }

  if (g_dynamic_theme_provider == nullptr) {
    g_dynamic_theme_provider = gtk_css_provider_new ();
    winome_shell_sync_dynamic_theme ();
    gtk_style_context_add_provider_for_display (
      display,
      GTK_STYLE_PROVIDER (g_dynamic_theme_provider),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 2);
  }

  if (g_dev_css_provider == nullptr) {
    g_dev_css_provider = gtk_css_provider_new ();
    load_optional_dev_css (g_dev_css_provider);
    gtk_style_context_add_provider_for_display (
      display,
      GTK_STYLE_PROVIDER (g_dev_css_provider),
      GTK_STYLE_PROVIDER_PRIORITY_USER);
  }
}

bool
winome_shell_reload_theme (void)
{
  if (g_theme_provider != nullptr) {
    gtk_css_provider_load_from_resource (g_theme_provider,
                                         "/org/winome/theme/gnome-shell-gtk4.css");
  }
  winome_shell_sync_dynamic_theme ();
  if (g_dev_css_provider != nullptr)
    load_optional_dev_css (g_dev_css_provider);
  bool st_ok = true;
  if (winome::StEngine *eng = winome::StEngine::get ())
    st_ok = eng->load_stylesheet_resource ("resource:///org/winome/theme/gnome-shell-dark.css");
  g_panel_metrics.resolved = false;
  winome::set_expected_panel_height (panel_height ());
  g_print ("[theme] theme reloaded (st_ok=%d)\n", st_ok ? 1 : 0);
  return st_ok;
}

// HWND of the topmost open popover, or NULL. The list is prepended on open,
// so the LAST element is the most recently opened (topmost) popover.
void *
winome_shell_panel_top_popover_hwnd (void)
{
  return winome_shell_panel_top_popover_hwnd_for_monitor (nullptr);
}

void *
winome_shell_panel_top_popover_hwnd_for_monitor (void *hmonitor)
{
  HMONITOR target = static_cast<HMONITOR> (hmonitor);
  for (GList *l = g_list_last (g_open_popovers); l != nullptr; l = l->prev) {
    PanelPopover *pp = static_cast<PanelPopover *> (l->data);
    if (pp == nullptr || !pp->open)
      continue;
    if (target != nullptr) {
      HMONITOR pmon = panel_popover_monitor (pp);
      if (pmon != nullptr && pmon != target)
        continue;
    }
    HWND h = panel_popover_hwnd (pp);
    if (h != nullptr)
      return h;
  }
  for (auto it = g_live_popovers.rbegin (); it != g_live_popovers.rend (); ++it) {
    PanelPopover *pp = *it;
    if (pp == nullptr)
      continue;
    const bool win_vis =
        pp->window != nullptr && gtk_widget_get_visible (pp->window) != FALSE;
    if (!winome::popover_occupies_top_band (pp->open != FALSE,
                                            pp->fading_out != FALSE, win_vis)) {
      continue;
    }
    if (target != nullptr) {
      HMONITOR pmon = panel_popover_monitor (pp);
      if (pmon != nullptr && pmon != target)
        continue;
    }
    HWND h = panel_popover_hwnd (pp);
    if (h != nullptr)
      return h;
  }
  return nullptr;
}

// See shell-panel.h: TRUE for ~350ms after a popover was dismissed by an
// outside click while the overview was open — the overview must swallow the
// matching click (GNOME's menu grab consumes it).
int
winome_shell_panel_popover_just_closed (void)
{
  if (g_popover_outside_close_us == 0)
    return FALSE;
  return (g_get_monotonic_time () - g_popover_outside_close_us) < 350 * 1000;
}

// --- Panel entry point ------------------------------------------------------

static void rebuild_ime_popover_list (PanelStatus *st);

static void
replace_panel_popover_child (GtkWidget *old_child, GtkWidget *new_child)
{
  if (old_child == nullptr || new_child == nullptr)
    return;
  GtkWidget *top = GTK_WIDGET (gtk_widget_get_root (old_child));
  PanelPopover *pp =
      (top != nullptr)
          ? static_cast<PanelPopover *> (
                g_object_get_data (G_OBJECT (top), "panel-popover"))
          : nullptr;
  if (pp == nullptr || pp->card == nullptr)
    return;
  gtk_box_remove (GTK_BOX (pp->card), old_child);
  pp->child = new_child;
  gtk_box_append (GTK_BOX (pp->card), new_child);
}

static void
on_panel_config_changed (void *data)
{
  auto *st = static_cast<PanelStatus *> (data);
  if (st == nullptr || st->destroyed)
    return;
  const char *cur_lang = winome::current_locale ();
  const bool lang_changed =
      (cur_lang != nullptr && st->last_lang[0] != '\0' &&
       std::strcmp (st->last_lang, cur_lang) != 0);
  if (cur_lang != nullptr)
    std::snprintf (st->last_lang, sizeof (st->last_lang), "%s", cur_lang);

  if (lang_changed) {
    winome_shell_panel_close_popovers_immediate ();
    if (st->quick_settings != nullptr) {
      GtkWidget *fresh_qs = winome_quick_settings_new ();
      replace_panel_popover_child (st->quick_settings, fresh_qs);
      st->quick_settings = fresh_qs;
    }
    if (st->date_menu != nullptr) {
      GtkWidget *fresh_cal = winome_calendar_new ();
      replace_panel_popover_child (st->date_menu, fresh_cal);
      st->date_menu = fresh_cal;
    }
    if (st->ime_list_box != nullptr)
      rebuild_ime_popover_list (st);
  }

  if (st->tray_button != nullptr) {
    const bool show_top_tray = (winome::get_config ().tray_location == "panel");
    if (!show_top_tray && st->tray_menu != nullptr &&
        is_panel_child_popover_open (st->tray_menu)) {
      winome_shell_panel_close_popovers_immediate ();
    }
    gtk_widget_set_visible (st->tray_button, show_top_tray ? TRUE : FALSE);
  }
  rebuild_tray_views (st);
  if (st->ime_button != nullptr) {
    gtk_widget_set_visible (st->ime_button,
                            winome::get_config ().show_ime_indicator ? TRUE : FALSE);
  }
  reschedule_clock_timer (st);
  winome_shell_sync_dynamic_theme ();
  refresh_status (data);
  if (st->quick_settings != nullptr)
    winome_quick_settings_refresh (st->quick_settings);
}

static void
on_panel_volume_event (void *data)
{
  auto *st = static_cast<PanelStatus *> (data);
  if (st == nullptr || st->destroyed)
    return;
  if (st->volume_icon != nullptr)
    update_volume_icon (st->volume_icon);
  if (st->quick_settings != nullptr &&
      is_panel_child_popover_open (st->quick_settings)) {
    winome_quick_settings_refresh (st->quick_settings);
  }
}

static void
on_panel_wifi_event (void *data)
{
  auto *st = static_cast<PanelStatus *> (data);
  if (st == nullptr || st->destroyed)
    return;
  if (st->network_icon != nullptr)
    update_network_icon (st->network_icon);
  if (st->quick_settings != nullptr &&
      is_panel_child_popover_open (st->quick_settings)) {
    winome_quick_settings_refresh (st->quick_settings);
  }
}

static void
on_panel_notifications_event (void *data)
{
  auto *st = static_cast<PanelStatus *> (data);
  if (st == nullptr || st->destroyed)
    return;
  if (winome::overview_is_animating ()) {
    schedule_deferred_panel_refresh (st, false, false, true);
    return;
  }
  update_messages_indicator (st);
}

struct PanelPluginSlotSpec {
  std::string key;
  std::string plugin_id;
  std::string slot;
  std::string icon_name;
  std::string text;
  std::string tooltip;
};

struct PanelPluginClickData {
  std::string plugin_id;
  std::string slot;
};

static std::vector<PanelPluginSlotSpec> g_panel_plugin_slots;
static std::vector<GtkWidget *> g_panel_plugin_boxes;
static WinomePluginTopBarClickCb g_panel_plugin_click_cb = nullptr;

static void
on_panel_plugin_btn_clicked (GtkButton *button, gpointer G_GNUC_UNUSED data)
{
  auto *payload = static_cast<PanelPluginClickData *> (
      g_object_get_data (G_OBJECT (button), "winome-plugin-click"));
  if (payload != nullptr && g_panel_plugin_click_cb != nullptr)
    g_panel_plugin_click_cb (payload->plugin_id.c_str (), payload->slot.c_str ());
}

static void
rebuild_panel_plugin_slots_for_box (GtkWidget *plugin_box)
{
  if (plugin_box == nullptr || !GTK_IS_BOX (plugin_box))
    return;
  clear_box_children (plugin_box);
  gtk_widget_set_visible (plugin_box,
                          g_panel_plugin_slots.empty () ? FALSE : TRUE);

  for (const auto &s : g_panel_plugin_slots) {
    GtkWidget *btn = gtk_button_new ();
    gtk_widget_add_css_class (btn, "panel-button");
    gtk_widget_set_focus_on_click (btn, FALSE);
    gtk_widget_set_vexpand (btn, TRUE);
    if (!s.tooltip.empty ())
      gtk_widget_set_tooltip_text (btn, s.tooltip.c_str ());

    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_add_css_class (box, "panel-status-indicators-box");
    gtk_widget_set_valign (box, GTK_ALIGN_CENTER);

    if (!s.icon_name.empty ())
      gtk_box_append (GTK_BOX (box), create_status_icon (s.icon_name.c_str ()));
    if (!s.text.empty ()) {
      GtkWidget *lbl = gtk_label_new (s.text.c_str ());
      gtk_label_set_single_line_mode (GTK_LABEL (lbl), TRUE);
      gtk_box_append (GTK_BOX (box), lbl);
    }

    gtk_button_set_child (GTK_BUTTON (btn), box);

    auto *click_data = new PanelPluginClickData{s.plugin_id, s.slot};
    g_object_set_data_full (
        G_OBJECT (btn), "winome-plugin-click", click_data,
        +[](gpointer p) { delete static_cast<PanelPluginClickData *>(p); });
    g_signal_connect (btn, "clicked",
                      G_CALLBACK (on_panel_plugin_btn_clicked), nullptr);
    gtk_box_append (GTK_BOX (plugin_box), btn);
  }
}

static void
rebuild_panel_plugin_slots (void)
{
  for (GtkWidget *box : g_panel_plugin_boxes)
    rebuild_panel_plugin_slots_for_box (box);
}

void
winome_shell_panel_set_plugin_click_cb (WinomePluginTopBarClickCb cb)
{
  g_panel_plugin_click_cb = cb;
}

void
winome_shell_panel_plugin_upsert (const char *key,
                                  const char *plugin_id,
                                  const char *slot,
                                  const char *icon_name,
                                  const char *text,
                                  const char *tooltip)
{
  if (key == nullptr || plugin_id == nullptr)
    return;
  PanelPluginSlotSpec spec;
  spec.key = key;
  spec.plugin_id = plugin_id;
  spec.slot = slot ? slot : "";
  spec.icon_name = icon_name ? icon_name : "";
  spec.text = text ? text : "";
  spec.tooltip = tooltip ? tooltip : "";

  bool updated = false;
  for (auto &existing : g_panel_plugin_slots) {
    if (existing.key == spec.key) {
      existing = spec;
      updated = true;
      break;
    }
  }
  if (!updated)
    g_panel_plugin_slots.push_back (std::move (spec));

  rebuild_panel_plugin_slots ();
}

void
winome_shell_panel_plugin_remove (const char *key)
{
  if (key == nullptr)
    return;
  const size_t before = g_panel_plugin_slots.size ();
  g_panel_plugin_slots.erase (
      std::remove_if (g_panel_plugin_slots.begin (), g_panel_plugin_slots.end (),
                      [key](const PanelPluginSlotSpec &s) { return s.key == key; }),
      g_panel_plugin_slots.end ());
  if (g_panel_plugin_slots.size () != before)
    rebuild_panel_plugin_slots ();
}

static void
rebuild_declarative_panel_slots_for_status (
    PanelStatus *st,
    const std::vector<winome::PluginUiSlotSpec> &all_slots)
{
  if (st == nullptr || st->destroyed)
    return;
  auto emit_cb = [] (const std::string &pid, const std::string &slot,
                     const std::string &wid, const std::string &ev,
                     const std::string &val_json) {
    winome::plugin_host_emit_ui_event (pid, slot, wid, ev, val_json);
  };
  winome::rebuild_plugin_slot_box_gtk (
      st->plugin_left_box, "topbar.left", all_slots,
      winome::PluginUiSurface::PanelCompact, emit_cb);
  winome::rebuild_plugin_slot_box_gtk (
      st->plugin_center_box, "topbar.center", all_slots,
      winome::PluginUiSurface::PanelCompact, emit_cb);
  winome::rebuild_plugin_slot_box_gtk (
      st->plugin_right_slots_box, "topbar.right", all_slots,
      winome::PluginUiSurface::PanelCompact, emit_cb);
  winome::rebuild_plugin_slot_box_gtk (
      st->tray_header_slots_box, "tray.popover_header", all_slots,
      winome::PluginUiSurface::PopoverCard, emit_cb);
  winome::rebuild_plugin_slot_box_gtk (
      st->tray_footer_slots_box, "tray.popover_footer", all_slots,
      winome::PluginUiSurface::PopoverCard, emit_cb);
}

void
winome_shell_panel_refresh_ui_slots (void)
{
  const auto all_slots = winome::plugin_host_snapshot_ui_slots ();
  for (GtkWidget *panel : g_registered_panels) {
    if (panel == nullptr)
      continue;
    PanelStatus *st = static_cast<PanelStatus *> (
        g_object_get_data (G_OBJECT (panel), "panel-status"));
    rebuild_declarative_panel_slots_for_status (st, all_slots);
  }
}

static void
on_panel_destroy (GtkWidget *panel, gpointer user_data G_GNUC_UNUSED)
{
  clear_panel_unhide_sync (panel, false);
  g_registered_panels.erase (
      std::remove (g_registered_panels.begin (), g_registered_panels.end (),
                   panel),
      g_registered_panels.end ());

  PanelStatus *st = static_cast<PanelStatus *> (
      g_object_steal_data (G_OBJECT (panel), "panel-status"));
  if (st != nullptr) {
    st->destroyed = true;
    if (st->plugin_box != nullptr) {
      g_panel_plugin_boxes.erase (
          std::remove (g_panel_plugin_boxes.begin (),
                       g_panel_plugin_boxes.end (), st->plugin_box),
          g_panel_plugin_boxes.end ());
    }
    clear_glib_source (&st->status_timer_id);
    clear_glib_source (&st->clock_timer_id);
    clear_glib_source (&st->ime_timer_id);
    clear_glib_source (&st->deferred_refresh_id);
    winome::ws::remove_change_listener (on_panel_desktop_changed, st);
    winome::remove_config_listener (on_panel_config_changed, st);
    winome::notifications_remove_listener (on_panel_notifications_event, st);
    winome::systray_remove_listener (on_systray_changed, st);
    winome::remove_volume_listener (on_panel_volume_event, st);
    winome_wifi_remove_listener (on_panel_wifi_event, st);
    track_panel_widget (&st->activities_indicators, nullptr);
    track_panel_widget (&st->clock_label, nullptr);
    track_panel_widget (&st->messages_indicator, nullptr);
    track_panel_widget (&st->messages_indicator_pad, nullptr);
    track_panel_widget (&st->plugin_box, nullptr);
    st->win_x_pp = nullptr;
    g_free (st);
  }
}

// --- Top-Bar IME Indicator & Switcher (#10) ---------------------------------

static HWND
query_default_ime_wnd_safe (HWND target)
{
  using ImmGetDefaultIMEWndFn = HWND (WINAPI *) (HWND);
  static ImmGetDefaultIMEWndFn s_fn = [] () -> ImmGetDefaultIMEWndFn {
    HMODULE mod = LoadLibraryW (L"imm32.dll");
    if (mod == nullptr)
      return nullptr;
    return reinterpret_cast<ImmGetDefaultIMEWndFn> (
        reinterpret_cast<void *> (GetProcAddress (mod, "ImmGetDefaultIMEWnd")));
  } ();
  return (s_fn != nullptr && target != nullptr) ? s_fn (target) : nullptr;
}

static bool
query_window_ime_state (HWND hwnd, uint16_t *out_lang_id, bool *out_ime_open)
{
  if (out_lang_id != nullptr)
    *out_lang_id = 0x0409u;
  if (out_ime_open != nullptr)
    *out_ime_open = false;
  DWORD tid = 0;
  if (hwnd != nullptr && IsWindow (hwnd))
    tid = GetWindowThreadProcessId (hwnd, nullptr);
  HKL hkl = GetKeyboardLayout (tid);
  const uint16_t lid = static_cast<uint16_t> (
      LOWORD (reinterpret_cast<uintptr_t> (hkl)));
  if (out_lang_id != nullptr)
    *out_lang_id = lid;
  const uint16_t primary = lid & 0x03FFu;
  if ((primary == 0x04u || primary == 0x11u || primary == 0x12u) &&
      hwnd != nullptr && IsWindow (hwnd)) {
    HWND ime_wnd = query_default_ime_wnd_safe (hwnd);
    if (ime_wnd != nullptr) {
      DWORD_PTR open_status = 0;
      // WM_IME_CONTROL (0x0283), IMC_GETOPENSTATUS (0x0005), 50ms timeout.
      if (SendMessageTimeoutW (ime_wnd, 0x0283u, 0x0005u, 0,
                               SMTO_ABORTIFHUNG | SMTO_BLOCK, 50,
                               &open_status) != 0) {
        if (out_ime_open != nullptr)
          *out_ime_open = (open_status != 0);
      }
    }
  }
  return true;
}

static std::string
ime_wide_to_utf8 (const wchar_t *w)
{
  if (w == nullptr || w[0] == L'\0')
    return {};
  const int len = static_cast<int> (wcslen (w));
  const int n = WideCharToMultiByte (CP_UTF8, 0, w, len, nullptr, 0, nullptr,
                                     nullptr);
  if (n <= 0)
    return {};
  std::string out (static_cast<size_t> (n), '\0');
  WideCharToMultiByte (CP_UTF8, 0, w, len, &out[0], n, nullptr, nullptr);
  return out;
}

static constexpr CLSID kClsidTfInputProcessorProfiles = {
    0x33c53a50u, 0xf456u, 0x4884u,
    {0xb0, 0x49, 0x85, 0xfd, 0x64, 0x3e, 0xcf, 0xed}};
static constexpr IID kIidTfInputProcessorProfileMgr = {
    0x71c6e74cu, 0x0f28u, 0x11d8u,
    {0xa8, 0x2a, 0x00, 0x06, 0x5b, 0x84, 0x43, 0x5c}};
static constexpr IID kIidTfInputProcessorProfiles = {
    0x1f02b6c5u, 0x7842u, 0x4ee6u,
    {0x8a, 0x0b, 0x9a, 0x24, 0x18, 0x3a, 0x95, 0xca}};
static constexpr GUID kGuidTfcatTipKeyboard = {
    0x34745c63u, 0xb2f0u, 0x4784u,
    {0x8b, 0x67, 0x5e, 0x12, 0xc8, 0x70, 0x1a, 0x31}};

static constexpr DWORD kTfIppFlagEnabled = 0x00000002u;
static constexpr DWORD kTfIppFlagSubstitutedByTip = 0x00000004u;
static constexpr DWORD kTfIppmfForSession = 0x00000002u;
static constexpr DWORD kTfIppmfDontCareCurrentLang = 0x00000004u;

struct InputSourceItem {
  DWORD profile_type = TF_PROFILETYPE_KEYBOARDLAYOUT;
  LANGID langid = 0x0409u;
  CLSID clsid{};
  GUID guid_profile{};
  HKL hkl = nullptr;
  std::string label;
  bool is_active = false;
};

static bool
guid_equal_ime (const GUID &a, const GUID &b)
{
  return memcmp (&a, &b, sizeof (GUID)) == 0;
}

static std::wstring
read_reg_sz_hklm (const wchar_t *subkey, const wchar_t *value_name)
{
  HKEY hkey = nullptr;
  if (RegOpenKeyExW (HKEY_LOCAL_MACHINE, subkey, 0, KEY_READ, &hkey) !=
      ERROR_SUCCESS) {
    return {};
  }
  wchar_t buf[256] = {};
  DWORD cb = sizeof (buf);
  DWORD type = 0;
  std::wstring out;
  if (RegQueryValueExW (hkey, value_name, nullptr, &type,
                        reinterpret_cast<LPBYTE> (buf), &cb) == ERROR_SUCCESS &&
      (type == REG_SZ || type == REG_EXPAND_SZ) && cb >= sizeof (wchar_t)) {
    buf[255] = L'\0';
    out = buf;
  }
  RegCloseKey (hkey);
  return out;
}

static std::wstring
resolve_klid_for_hkl (HKL hkl)
{
  const uint32_t bits = static_cast<uint32_t> (reinterpret_cast<uintptr_t> (hkl));
  const uint16_t device = static_cast<uint16_t> ((bits >> 16) & 0xFFFFu);
  const uint16_t lang = static_cast<uint16_t> (bits & 0xFFFFu);
  wchar_t klid[16] = {};
  if ((device & 0xF000u) == 0xF000u) {
    const uint16_t target_lid = static_cast<uint16_t> (device & 0x0FFFu);
    HKEY root = nullptr;
    if (RegOpenKeyExW (HKEY_LOCAL_MACHINE,
                       L"SYSTEM\\CurrentControlSet\\Control\\Keyboard Layouts",
                       0, KEY_READ, &root) == ERROR_SUCCESS) {
      wchar_t sub[64] = {};
      for (DWORD i = 0;; ++i) {
        DWORD sub_len = 64;
        if (RegEnumKeyExW (root, i, sub, &sub_len, nullptr, nullptr, nullptr,
                           nullptr) != ERROR_SUCCESS) {
          break;
        }
        std::wstring full =
            std::wstring (
                L"SYSTEM\\CurrentControlSet\\Control\\Keyboard Layouts\\") +
            sub;
        std::wstring lid_str = read_reg_sz_hklm (full.c_str (), L"Layout Id");
        if (!lid_str.empty ()) {
          unsigned long parsed = wcstoul (lid_str.c_str (), nullptr, 16);
          if (parsed == target_lid) {
            RegCloseKey (root);
            return std::wstring (sub);
          }
        }
      }
      RegCloseKey (root);
    }
    return {};
  }
  const uint16_t id = (device != 0) ? device : lang;
  swprintf (klid, 16, L"%08X", static_cast<unsigned> (id));
  return klid;
}

static std::string
localized_layout_label_for_hkl (LANGID langid, HKL hkl)
{
  std::string layout_name;
  const std::wstring klid = resolve_klid_for_hkl (hkl);
  if (!klid.empty ()) {
    const std::wstring subkey =
        L"SYSTEM\\CurrentControlSet\\Control\\Keyboard Layouts\\" + klid;
    std::wstring disp = read_reg_sz_hklm (subkey.c_str (), L"Layout Display Name");
    if (!disp.empty ()) {
      wchar_t resolved[256] = {};
      if (SUCCEEDED (SHLoadIndirectString (disp.c_str (), resolved, 256,
                                           nullptr)) &&
          resolved[0] != L'\0') {
        layout_name = ime_wide_to_utf8 (resolved);
      }
    }
    if (layout_name.empty ()) {
      std::wstring text = read_reg_sz_hklm (subkey.c_str (), L"Layout Text");
      if (!text.empty ())
        layout_name = ime_wide_to_utf8 (text.c_str ());
    }
  }

  wchar_t loc_name[128] = {};
  std::string lang_name;
  if (GetLocaleInfoW (MAKELCID (langid, SORT_DEFAULT),
                      LOCALE_SLOCALIZEDDISPLAYNAME, loc_name, 128) > 0) {
    lang_name = ime_wide_to_utf8 (loc_name);
  }
  if (!layout_name.empty () && !lang_name.empty () &&
      layout_name.find (lang_name) == std::string::npos) {
    return lang_name + " · " + layout_name;
  }
  if (!layout_name.empty ())
    return layout_name;
  if (!lang_name.empty ())
    return lang_name;
  char buf[32];
  std::snprintf (buf, sizeof (buf), "0x%04X", static_cast<unsigned> (langid));
  return buf;
}

static std::vector<InputSourceItem>
enumerate_input_sources (HWND target_hwnd, uint16_t active_lid)
{
  std::vector<InputSourceItem> items;

  HKL loaded_hkls[32] = {};
  const int loaded_count = GetKeyboardLayoutList (32, loaded_hkls);
  auto find_hkl_for_lang = [&] (LANGID lid) -> HKL {
    for (int i = 0; i < loaded_count; ++i) {
      if (static_cast<LANGID> (
              LOWORD (reinterpret_cast<uintptr_t> (loaded_hkls[i]))) == lid) {
        return loaded_hkls[i];
      }
    }
    return reinterpret_cast<HKL> (
        static_cast<uintptr_t> ((static_cast<uint32_t> (lid) << 16) | lid));
  };

  DWORD target_tid = 0;
  if (target_hwnd != nullptr && IsWindow (target_hwnd))
    target_tid = GetWindowThreadProcessId (target_hwnd, nullptr);
  HKL active_hkl = GetKeyboardLayout (target_tid);

  ITfInputProcessorProfileMgr *mgr = nullptr;
  if (SUCCEEDED (CoCreateInstance (
          kClsidTfInputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER,
          kIidTfInputProcessorProfileMgr, reinterpret_cast<void **> (&mgr))) &&
      mgr != nullptr) {
    ITfInputProcessorProfiles *profiles = nullptr;
    (void)mgr->QueryInterface (kIidTfInputProcessorProfiles,
                               reinterpret_cast<void **> (&profiles));

    TF_INPUTPROCESSORPROFILE active_prof{};
    const bool has_active_prof =
        SUCCEEDED (mgr->GetActiveProfile (kGuidTfcatTipKeyboard, &active_prof));

    IEnumTfInputProcessorProfiles *en = nullptr;
    if (SUCCEEDED (mgr->EnumProfiles (0, &en)) && en != nullptr) {
      TF_INPUTPROCESSORPROFILE p{};
      ULONG fetched = 0;
      while (en->Next (1, &p, &fetched) == S_OK && fetched == 1) {
        if ((p.dwFlags & kTfIppFlagEnabled) == 0)
          continue;
        if (p.dwProfileType == TF_PROFILETYPE_INPUTPROCESSOR) {
          if (!guid_equal_ime (p.catid, kGuidTfcatTipKeyboard))
            continue;
          InputSourceItem item;
          item.profile_type = TF_PROFILETYPE_INPUTPROCESSOR;
          item.langid = p.langid;
          item.clsid = p.clsid;
          item.guid_profile = p.guidProfile;
          item.hkl = (p.hkl != nullptr) ? p.hkl : find_hkl_for_lang (p.langid);

          if (profiles != nullptr) {
            BSTR desc = nullptr;
            if (SUCCEEDED (profiles->GetLanguageProfileDescription (
                    p.clsid, p.langid, p.guidProfile, &desc)) &&
                desc != nullptr) {
              item.label = ime_wide_to_utf8 (desc);
              SysFreeString (desc);
            }
          }
          if (item.label.empty ())
            item.label = localized_layout_label_for_hkl (p.langid, item.hkl);

          item.is_active =
              has_active_prof &&
              active_prof.dwProfileType == TF_PROFILETYPE_INPUTPROCESSOR &&
              active_prof.langid == p.langid &&
              guid_equal_ime (active_prof.clsid, p.clsid) &&
              guid_equal_ime (active_prof.guidProfile, p.guidProfile);
          items.push_back (std::move (item));
        } else if (p.dwProfileType == TF_PROFILETYPE_KEYBOARDLAYOUT) {
          if ((p.dwFlags & kTfIppFlagSubstitutedByTip) != 0)
            continue;
          InputSourceItem item;
          item.profile_type = TF_PROFILETYPE_KEYBOARDLAYOUT;
          item.langid = p.langid;
          item.hkl = (p.hkl != nullptr) ? p.hkl : find_hkl_for_lang (p.langid);
          item.label = localized_layout_label_for_hkl (p.langid, item.hkl);
          item.is_active =
              has_active_prof &&
              active_prof.dwProfileType == TF_PROFILETYPE_KEYBOARDLAYOUT &&
              active_prof.langid == p.langid &&
              (active_prof.hkl == item.hkl || active_hkl == item.hkl);
          items.push_back (std::move (item));
        }
      }
      en->Release ();
    }
    if (profiles != nullptr)
      profiles->Release ();
    mgr->Release ();
  }

  // Fallback to loaded HKLs when TSF returned no enabled profiles.
  if (items.empty ()) {
    for (int i = 0; i < loaded_count; ++i) {
      HKL hkl = loaded_hkls[i];
      const LANGID lid =
          static_cast<LANGID> (LOWORD (reinterpret_cast<uintptr_t> (hkl)));
      InputSourceItem item;
      item.profile_type = TF_PROFILETYPE_KEYBOARDLAYOUT;
      item.langid = lid;
      item.hkl = hkl;
      item.label = localized_layout_label_for_hkl (lid, hkl);
      item.is_active = (hkl == active_hkl || lid == active_lid);
      items.push_back (std::move (item));
    }
  } else {
    // Ensure at least one row reflects the target window's current layout when
    // TSF's own thread profile lagged behind a remote window's HKL.
    bool any_active = false;
    for (const auto &it : items) {
      if (it.is_active && it.langid == active_lid) {
        any_active = true;
        break;
      }
    }
    if (!any_active) {
      for (auto &it : items)
        it.is_active = false;
      for (auto &it : items) {
        if (it.langid == active_lid &&
            (it.hkl == active_hkl ||
             it.profile_type == TF_PROFILETYPE_INPUTPROCESSOR)) {
          it.is_active = true;
          any_active = true;
          break;
        }
      }
      if (!any_active) {
        for (auto &it : items) {
          if (it.langid == active_lid) {
            it.is_active = true;
            break;
          }
        }
      }
    }
  }
  return items;
}

static void
activate_input_source (HWND fg, const InputSourceItem &src)
{
  ITfInputProcessorProfileMgr *mgr = nullptr;
  if (SUCCEEDED (CoCreateInstance (
          kClsidTfInputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER,
          kIidTfInputProcessorProfileMgr, reinterpret_cast<void **> (&mgr))) &&
      mgr != nullptr) {
    if (src.profile_type == TF_PROFILETYPE_INPUTPROCESSOR) {
      (void)mgr->ActivateProfile (
          TF_PROFILETYPE_INPUTPROCESSOR, src.langid, src.clsid,
          src.guid_profile, nullptr,
          kTfIppmfForSession | kTfIppmfDontCareCurrentLang);
    } else {
      (void)mgr->ActivateProfile (
          TF_PROFILETYPE_KEYBOARDLAYOUT, src.langid, GUID_NULL, GUID_NULL,
          src.hkl, kTfIppmfForSession | kTfIppmfDontCareCurrentLang);
    }
    mgr->Release ();
  }
  if (fg != nullptr && IsWindow (fg) && src.hkl != nullptr) {
    PostMessageW (fg, WM_INPUTLANGCHANGEREQUEST, 0,
                  reinterpret_cast<LPARAM> (src.hkl));
  }
}

static void
cycle_keyboard_layout_for_panel (PanelStatus *st, int delta)
{
  if (st == nullptr || st->destroyed)
    return;
  HWND fg = (st->last_external_fg != nullptr && IsWindow (st->last_external_fg))
                ? st->last_external_fg
                : GetForegroundWindow ();
  uint16_t active_lid = 0;
  bool active_open = false;
  query_window_ime_state (fg, &active_lid, &active_open);
  const std::vector<InputSourceItem> sources =
      enumerate_input_sources (fg, active_lid);
  if (sources.size () <= 1)
    return;
  int cur_idx = 0;
  for (int i = 0; i < static_cast<int> (sources.size ()); ++i) {
    if (sources[static_cast<size_t> (i)].is_active) {
      cur_idx = i;
      break;
    }
  }
  const int count = static_cast<int> (sources.size ());
  const int next_idx = ((cur_idx + delta) % count + count) % count;
  activate_input_source (fg, sources[static_cast<size_t> (next_idx)]);
}

static void
rebuild_ime_popover_list (PanelStatus *st)
{
  if (st == nullptr || st->ime_list_box == nullptr)
    return;
  clear_box_children (st->ime_list_box);

  // Clean GNOME section header matching Tray / Quick Settings cards.
  GtkWidget *hdr = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_add_css_class (hdr, "winome-menu-header");
  GtkWidget *hdr_icon = gtk_image_new_from_icon_name ("input-keyboard-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (hdr_icon), 15);
  gtk_widget_add_css_class (hdr_icon, "winome-menu-header-icon");
  gtk_box_append (GTK_BOX (hdr), hdr_icon);

  GtkWidget *hdr_lbl =
      gtk_label_new (winome::tr ("Input Sources", "输入法与键盘布局"));
  gtk_widget_add_css_class (hdr_lbl, "winome-menu-title");
  gtk_label_set_xalign (GTK_LABEL (hdr_lbl), 0.0f);
  gtk_widget_set_hexpand (hdr_lbl, TRUE);
  gtk_box_append (GTK_BOX (hdr), hdr_lbl);
  gtk_box_append (GTK_BOX (st->ime_list_box), hdr);

  HWND target = (st->last_external_fg != nullptr && IsWindow (st->last_external_fg))
                    ? st->last_external_fg
                    : GetForegroundWindow ();
  uint16_t active_lid = 0;
  bool active_open = false;
  query_window_ime_state (target, &active_lid, &active_open);

  const std::vector<InputSourceItem> sources =
      enumerate_input_sources (target, active_lid);
  for (const auto &src : sources) {
    const bool is_active = src.is_active;

    GtkWidget *btn = gtk_button_new ();
    gtk_widget_add_css_class (btn, "flat");
    gtk_widget_add_css_class (btn, "winome-menu-row");
    if (is_active)
      gtk_widget_add_css_class (btn, "active");
    gtk_widget_set_focus_on_click (btn, FALSE);

    GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_valign (row, GTK_ALIGN_CENTER);

    GtkWidget *check = gtk_image_new_from_icon_name (
        is_active ? "object-select-symbolic" : "");
    gtk_image_set_pixel_size (GTK_IMAGE (check), 14);
    gtk_widget_set_size_request (check, 16, 16);
    gtk_widget_set_opacity (check, is_active ? 1.0 : 0.0);
    gtk_box_append (GTK_BOX (row), check);

    GtkWidget *name_lbl = gtk_label_new (src.label.c_str ());
    gtk_label_set_xalign (GTK_LABEL (name_lbl), 0.0f);
    gtk_label_set_ellipsize (GTK_LABEL (name_lbl), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars (GTK_LABEL (name_lbl), 24);
    gtk_widget_set_hexpand (name_lbl, TRUE);
    gtk_box_append (GTK_BOX (row), name_lbl);

    const std::string short_code =
        winome::format_ime_short_label (src.langid, is_active ? active_open : true);
    GtkWidget *badge = gtk_label_new (short_code.c_str ());
    gtk_widget_add_css_class (badge, "winome-ime-code-badge");
    gtk_widget_set_valign (badge, GTK_ALIGN_CENTER);
    gtk_box_append (GTK_BOX (row), badge);

    gtk_button_set_child (GTK_BUTTON (btn), row);

    struct ImePickCtx {
      PanelStatus *st;
      InputSourceItem src;
    };
    auto *pctx = new ImePickCtx {st, src};
    g_signal_connect_data (
        btn, "clicked",
        G_CALLBACK (+[] (GtkButton *, gpointer ud) {
          auto *p = static_cast<ImePickCtx *> (ud);
          if (p == nullptr || p->st == nullptr)
            return;
          winome_shell_panel_close_popovers_immediate ();
          HWND fg = (p->st->last_external_fg != nullptr &&
                     IsWindow (p->st->last_external_fg))
                        ? p->st->last_external_fg
                        : GetForegroundWindow ();
          activate_input_source (fg, p->src);
        }),
        pctx,
        [] (gpointer p, GClosure *) { delete static_cast<ImePickCtx *> (p); },
        static_cast<GConnectFlags> (0));
    gtk_box_append (GTK_BOX (st->ime_list_box), btn);
  }

  GtkWidget *sep = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_add_css_class (sep, "winome-menu-sep");
  gtk_box_append (GTK_BOX (st->ime_list_box), sep);

  GtkWidget *cfg_btn = gtk_button_new ();
  gtk_widget_add_css_class (cfg_btn, "flat");
  gtk_widget_add_css_class (cfg_btn, "winome-menu-row");
  gtk_widget_set_focus_on_click (cfg_btn, FALSE);
  GtkWidget *cfg_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
  GtkWidget *cfg_icon =
      gtk_image_new_from_icon_name ("preferences-desktop-keyboard-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (cfg_icon), 15);
  gtk_widget_add_css_class (cfg_icon, "winome-menu-row-icon");
  gtk_widget_set_size_request (cfg_icon, 16, 16);
  gtk_box_append (GTK_BOX (cfg_row), cfg_icon);
  GtkWidget *cfg_lbl = gtk_label_new (
      winome::tr ("Keyboard Settings", "键盘与输入法设置"));
  gtk_label_set_xalign (GTK_LABEL (cfg_lbl), 0.0f);
  gtk_widget_set_hexpand (cfg_lbl, TRUE);
  gtk_box_append (GTK_BOX (cfg_row), cfg_lbl);
  gtk_button_set_child (GTK_BUTTON (cfg_btn), cfg_row);
  g_signal_connect (
      cfg_btn, "clicked",
      G_CALLBACK (+[] (GtkButton *, gpointer) {
        winome_shell_panel_close_popovers_immediate ();
        winome::open_settings_panel ("keyboard");
      }),
      nullptr);
  gtk_box_append (GTK_BOX (st->ime_list_box), cfg_btn);
}

// Single persistent background worker for cross-process WM_IME_CONTROL probing
// so SendMessageTimeoutW(..., SMTO_BLOCK, 50) never blocks the GTK UI thread
// during Overview animations (especially on CJK layouts across dual panels).
struct SharedImeProbeWorker {
  std::mutex mu;
  std::condition_variable cv;
  HWND pending_hwnd = nullptr;
  bool has_request = false;
  bool started = false;
  std::atomic<uint16_t> cached_lid{0x0409u};
  std::atomic<bool> cached_ime_open{false};
  std::atomic<bool> has_result{false};

  void request (HWND probe_hwnd)
  {
    if (probe_hwnd == nullptr || !IsWindow (probe_hwnd))
      return;
    std::lock_guard<std::mutex> lk (mu);
    if (!started) {
      started = true;
      std::thread ([this] () { run (); }).detach ();
    }
    pending_hwnd = probe_hwnd;
    has_request = true;
    cv.notify_one ();
  }

  void run ()
  {
    for (;;) {
      HWND target = nullptr;
      {
        std::unique_lock<std::mutex> lk (mu);
        cv.wait (lk, [this] () { return has_request; });
        target = pending_hwnd;
        has_request = false;
      }
      if (target == nullptr || !IsWindow (target))
        continue;
      uint16_t lid = 0x0409u;
      bool ime_open = false;
      query_window_ime_state (target, &lid, &ime_open);
      const uint16_t prev_lid = cached_lid.exchange (lid, std::memory_order_acq_rel);
      const bool prev_open = cached_ime_open.exchange (ime_open, std::memory_order_acq_rel);
      const bool first = !has_result.exchange (true, std::memory_order_acq_rel);
      if (first || prev_lid != lid || prev_open != ime_open) {
        g_idle_add (
            +[] (gpointer) -> gboolean {
              if (winome::overview_is_animating ())
                return G_SOURCE_REMOVE;
              auto &w = *s_ime_probe_worker_instance ();
              const std::string txt = winome::format_ime_short_label (
                  w.cached_lid.load (std::memory_order_acquire),
                  w.cached_ime_open.load (std::memory_order_acquire));
              for (GtkWidget *panel : g_registered_panels) {
                if (panel == nullptr)
                  continue;
                PanelStatus *ps = static_cast<PanelStatus *> (
                    g_object_get_data (G_OBJECT (panel), "panel-status"));
                if (ps == nullptr || ps->destroyed ||
                    ps->ime_button == nullptr || ps->ime_label == nullptr) {
                  continue;
                }
                if (!winome::get_config ().show_ime_indicator)
                  continue;
                if (!gtk_widget_get_visible (ps->ime_button))
                  gtk_widget_set_visible (ps->ime_button, TRUE);
                if (g_strcmp0 (gtk_label_get_text (GTK_LABEL (ps->ime_label)),
                               txt.c_str ()) != 0) {
                  gtk_label_set_text (GTK_LABEL (ps->ime_label), txt.c_str ());
                }
              }
              return G_SOURCE_REMOVE;
            },
            nullptr);
      }
    }
  }

  static SharedImeProbeWorker *s_ime_probe_worker_instance ()
  {
    static auto *inst = new SharedImeProbeWorker ();
    return inst;
  }
};

static gboolean
update_ime_indicator (gpointer data)
{
  auto *st = static_cast<PanelStatus *> (data);
  if (st == nullptr || st->destroyed || st->ime_button == nullptr ||
      st->ime_label == nullptr) {
    return G_SOURCE_REMOVE;
  }
  const bool enabled = winome::get_config ().show_ime_indicator;
  if (!enabled) {
    if (gtk_widget_get_visible (st->ime_button))
      gtk_widget_set_visible (st->ime_button, FALSE);
    return G_SOURCE_CONTINUE;
  }
  if (winome::overview_is_animating ())
    return G_SOURCE_CONTINUE;

  HWND fg = GetForegroundWindow ();
  if (fg != nullptr) {
    DWORD pid = 0;
    GetWindowThreadProcessId (fg, &pid);
    if (pid != 0 && pid != GetCurrentProcessId ())
      st->last_external_fg = fg;
  }
  HWND probe = (st->last_external_fg != nullptr && IsWindow (st->last_external_fg))
                   ? st->last_external_fg
                   : fg;
  // Trigger off-thread WM_IME_CONTROL probe (zero main-thread blocking).
  auto *worker = SharedImeProbeWorker::s_ime_probe_worker_instance ();
  if (probe != nullptr)
    worker->request (probe);
  if (worker->has_result.load (std::memory_order_acquire)) {
    const std::string txt = winome::format_ime_short_label (
        worker->cached_lid.load (std::memory_order_acquire),
        worker->cached_ime_open.load (std::memory_order_acquire));
    if (!gtk_widget_get_visible (st->ime_button))
      gtk_widget_set_visible (st->ime_button, TRUE);
    if (g_strcmp0 (gtk_label_get_text (GTK_LABEL (st->ime_label)), txt.c_str ()) != 0)
      gtk_label_set_text (GTK_LABEL (st->ime_label), txt.c_str ());
  }
  if (st->ime_menu != nullptr && is_panel_child_popover_open (st->ime_menu))
    rebuild_ime_popover_list (st);
  return G_SOURCE_CONTINUE;
}

static GtkWidget *
create_ime_button (PanelStatus *st)
{
  GtkWidget *btn = gtk_button_new ();
  gtk_widget_add_css_class (btn, "panel-button");
  gtk_widget_add_css_class (btn, "ime-panel-button");
  gtk_widget_set_focus_on_click (btn, FALSE);
  gtk_widget_set_vexpand (btn, TRUE);
  gtk_widget_set_tooltip_text (
      btn, winome::tr ("Input Method / Keyboard Layout (scroll to switch)",
                       "输入法与键盘布局（滚轮可快速切换）"));

  GtkWidget *pill_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (pill_box, "panel-status-indicators-box");
  gtk_widget_set_valign (pill_box, GTK_ALIGN_CENTER);

  GtkWidget *lbl = gtk_label_new ("EN");
  gtk_widget_add_css_class (lbl, "winome-ime-label");
  gtk_widget_set_valign (lbl, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (pill_box), lbl);
  gtk_button_set_child (GTK_BUTTON (btn), pill_box);

  // Scroll wheel on top-bar IME indicator cycles input layouts smoothly.
  GtkEventController *scroll = gtk_event_controller_scroll_new (
      static_cast<GtkEventControllerScrollFlags> (
          GTK_EVENT_CONTROLLER_SCROLL_VERTICAL |
          GTK_EVENT_CONTROLLER_SCROLL_DISCRETE));
  g_signal_connect (
      scroll, "scroll",
      G_CALLBACK (+[] (GtkEventControllerScroll *, double, double dy,
                       gpointer ud) -> gboolean {
        if (dy == 0.0)
          return FALSE;
        cycle_keyboard_layout_for_panel (
            static_cast<PanelStatus *> (ud), dy > 0.0 ? 1 : -1);
        return TRUE;
      }),
      st);
  gtk_widget_add_controller (btn, scroll);

  GtkWidget *menu_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_add_css_class (menu_box, "winome-menu-box");
  g_object_set_data (G_OBJECT (menu_box), "compact-menu-popover",
                     GINT_TO_POINTER (1));
  gtk_widget_set_size_request (menu_box, 260, -1);

  st->ime_button = btn;
  st->ime_label = lbl;
  st->ime_menu = menu_box;
  st->ime_list_box = menu_box;

  // Populate input sources BEFORE make_panel_popover connects on_click_popover
  // so panel_popover_open always measures the exact populated menu size.
  rebuild_ime_popover_list (st);
  g_signal_connect (
      btn, "clicked",
      G_CALLBACK (+[] (GtkButton *, gpointer ud) {
        auto *s = static_cast<PanelStatus *> (ud);
        if (s != nullptr && !s->destroyed)
          rebuild_ime_popover_list (s);
      }),
      st);
  make_panel_popover (btn, menu_box, FALSE);

  gtk_widget_set_visible (btn, winome::get_config ().show_ime_indicator ? TRUE : FALSE);
  update_ime_indicator (st);
  st->ime_timer_id = g_timeout_add (1500, update_ime_indicator, st);
  return btn;
}

// --- Optional GNOME-styled Win+X Quick Power User Menu ----------------------

static GtkWidget *
build_win_x_menu_box (void)
{
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_add_css_class (box, "winome-menu-box");
  g_object_set_data (G_OBJECT (box), "compact-menu-popover",
                     GINT_TO_POINTER (1));
  gtk_widget_set_size_request (box, 264, -1);

  GtkWidget *hdr = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_add_css_class (hdr, "winome-menu-header");
  GtkWidget *hdr_lbl = gtk_label_new (
      winome::tr ("Power User Menu", "系统快捷菜单"));
  gtk_widget_add_css_class (hdr_lbl, "winome-menu-title");
  gtk_label_set_xalign (GTK_LABEL (hdr_lbl), 0.0f);
  gtk_widget_set_hexpand (hdr_lbl, TRUE);
  gtk_box_append (GTK_BOX (hdr), hdr_lbl);

  GtkWidget *key_badge = gtk_label_new ("Win+X");
  gtk_widget_add_css_class (key_badge, "winome-key-badge");
  gtk_widget_set_valign (key_badge, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (hdr), key_badge);
  gtk_box_append (GTK_BOX (box), hdr);

  struct WinXItem {
    const char *icon;
    const char *en;
    const char *zh;
    const char *action;
    bool separator_before;
  };
  static const WinXItem kItems[] = {
      {"utilities-terminal-symbolic", "Terminal", "终端", "wt.exe", false},
      {"utilities-system-monitor-symbolic", "Task Manager", "任务管理器", "taskmgr.exe", false},
      {"computer-symbolic", "Device Manager", "设备管理器", "devmgmt.msc", false},
      {"drive-harddisk-symbolic", "Disk Management", "磁盘管理", "diskmgmt.msc", false},
      {"system-file-manager-symbolic", "File Explorer", "文件资源管理器", "explorer.exe", false},
      {"preferences-system-symbolic", "WINOME Settings", "WINOME 设置", "winome:settings", true},
      {"system-run-symbolic", "Run Command (Alt+F2)", "运行命令 (Alt+F2)", "winome:run", false},
      {"emblem-system-symbolic", "Windows Settings", "Windows 设置", "ms-settings:", true},
      {"applications-system-symbolic", "Control Panel", "控制面板", "control.exe", false},
  };
  for (const auto &it : kItems) {
    if (it.separator_before) {
      GtkWidget *sep = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
      gtk_widget_add_css_class (sep, "winome-menu-sep");
      gtk_box_append (GTK_BOX (box), sep);
    }

    GtkWidget *btn = gtk_button_new ();
    gtk_widget_add_css_class (btn, "flat");
    gtk_widget_add_css_class (btn, "winome-menu-row");
    gtk_widget_set_focus_on_click (btn, FALSE);

    GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_valign (row, GTK_ALIGN_CENTER);

    GtkWidget *ic = gtk_image_new_from_icon_name (it.icon);
    gtk_image_set_pixel_size (GTK_IMAGE (ic), 16);
    gtk_widget_add_css_class (ic, "winome-menu-row-icon");
    gtk_widget_set_size_request (ic, 16, 16);
    gtk_box_append (GTK_BOX (row), ic);

    GtkWidget *lbl = gtk_label_new (winome::tr (it.en, it.zh));
    gtk_label_set_xalign (GTK_LABEL (lbl), 0.0f);
    gtk_widget_set_hexpand (lbl, TRUE);
    gtk_box_append (GTK_BOX (row), lbl);

    gtk_button_set_child (GTK_BUTTON (btn), row);

    g_signal_connect (
        btn, "clicked",
        G_CALLBACK (+[] (GtkButton *, gpointer ud) {
          const char *act = static_cast<const char *> (ud);
          winome_shell_panel_close_popovers_immediate ();
          if (act == nullptr)
            return;
          if (strcmp (act, "winome:settings") == 0) {
            winome::open_settings_panel ("appearance");
            return;
          }
          if (strcmp (act, "winome:run") == 0) {
            winome::run_dialog_open ();
            return;
          }
          std::wstring wact;
          const int n = MultiByteToWideChar (CP_UTF8, 0, act, -1, nullptr, 0);
          if (n > 1) {
            wact.resize (static_cast<size_t> (n - 1));
            MultiByteToWideChar (CP_UTF8, 0, act, -1, &wact[0], n);
            if (winome::should_deelevate_launch (
                    winome::is_process_elevated (), false,
                    winome::get_config ().deelevate_launched_apps) &&
                winome::shell_execute_deelevated (wact, L"", L"", SW_SHOWNORMAL)) {
              return;
            }
            ShellExecuteW (nullptr, L"open", wact.c_str (), nullptr, nullptr,
                           SW_SHOWNORMAL);
          }
        }),
        const_cast<char *> (it.action));
    gtk_box_append (GTK_BOX (box), btn);
  }

  // Plugin-contributed Win+X menu slot (`winx.menu`: context actions + UI slots).
  GtkWidget *plugin_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_visible (plugin_box, FALSE);
  g_object_set_data (G_OBJECT (box), "winx-plugin-box", plugin_box);
  gtk_box_append (GTK_BOX (box), plugin_box);
  return box;
}

static void
refresh_win_x_plugin_box (GtkWidget *menu_box)
{
  if (menu_box == nullptr)
    return;
  GtkWidget *pbox = GTK_WIDGET (
      g_object_get_data (G_OBJECT (menu_box), "winx-plugin-box"));
  if (pbox == nullptr)
    return;
  while (GtkWidget *ch = gtk_widget_get_first_child (pbox))
    gtk_box_remove (GTK_BOX (pbox), ch);

  const auto actions =
      winome::plugin_host_get_context_actions ("winx.menu", "", "");
  const auto slots = winome::plugin_host_snapshot_ui_slots ("winx.menu");
  if (actions.empty () && slots.empty ()) {
    gtk_widget_set_visible (pbox, FALSE);
    return;
  }

  GtkWidget *sep = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_add_css_class (sep, "winome-menu-sep");
  gtk_box_append (GTK_BOX (pbox), sep);

  struct WinXPluginAct {
    std::string plugin_id;
    std::string action_id;
  };
  for (const auto &act : actions) {
    GtkWidget *btn = gtk_button_new ();
    gtk_widget_add_css_class (btn, "flat");
    gtk_widget_add_css_class (btn, "winome-menu-row");
    gtk_widget_set_focus_on_click (btn, FALSE);

    GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_valign (row, GTK_ALIGN_CENTER);

    GtkWidget *ic = gtk_image_new_from_icon_name (
        act.icon.empty () ? "application-x-addon-symbolic" : act.icon.c_str ());
    gtk_image_set_pixel_size (GTK_IMAGE (ic), 16);
    gtk_widget_add_css_class (ic, "winome-menu-row-icon");
    gtk_widget_set_size_request (ic, 16, 16);
    gtk_box_append (GTK_BOX (row), ic);

    GtkWidget *lbl = gtk_label_new (act.title.c_str ());
    gtk_label_set_xalign (GTK_LABEL (lbl), 0.0f);
    gtk_widget_set_hexpand (lbl, TRUE);
    gtk_box_append (GTK_BOX (row), lbl);

    gtk_button_set_child (GTK_BUTTON (btn), row);
    auto *ctx = new WinXPluginAct{act.plugin_id, act.action_id};
    g_object_set_data_full (
        G_OBJECT (btn), "winx-plugin-act", ctx,
        [] (gpointer p) { delete static_cast<WinXPluginAct *> (p); });
    g_signal_connect (
        btn, "clicked",
        G_CALLBACK (+[] (GtkButton *, gpointer ud) {
          auto *c = static_cast<WinXPluginAct *> (ud);
          winome_shell_panel_close_popovers_immediate ();
          if (c != nullptr) {
            winome::plugin_host_emit_context_action (
                c->plugin_id, "winx.menu", c->action_id, "", "");
          }
        }),
        ctx);
    gtk_box_append (GTK_BOX (pbox), btn);
  }

  if (!slots.empty ()) {
    GtkWidget *slot_host = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
    winome::rebuild_plugin_slot_box_gtk (
        slot_host, "winx.menu", slots, winome::PluginUiSurface::PopoverCard,
        [] (const std::string &pid, const std::string &sl,
            const std::string &wid, const std::string &ev,
            const std::string &val) {
          winome::plugin_host_emit_ui_event (pid, sl, wid, ev, val);
        });
    gtk_box_append (GTK_BOX (pbox), slot_host);
  }
  gtk_widget_set_visible (pbox, TRUE);
}

static guint g_explorer_offline_show_timer = 0;
static bool g_explorer_offline_state = false;

static void
apply_explorer_offline_banner_visible (bool visible)
{
  for (GtkWidget *panel : g_registered_panels) {
    if (panel == nullptr)
      continue;
    auto *st = static_cast<PanelStatus *> (
        g_object_get_data (G_OBJECT (panel), "panel-status"));
    if (st == nullptr || st->destroyed || !st->is_primary ||
        st->explorer_offline_btn == nullptr) {
      continue;
    }
    if (st->explorer_offline_lbl != nullptr) {
      gtk_label_set_text (
          GTK_LABEL (st->explorer_offline_lbl),
          winome::tr ("Explorer stopped · Restart",
                      "资源管理器已停止 · 点击重启"));
    }
    gtk_widget_set_visible (st->explorer_offline_btn,
                            visible ? TRUE : FALSE);
  }
}

void
winome_shell_panel_set_explorer_offline (bool offline)
{
  g_explorer_offline_state = offline;
  if (g_explorer_offline_show_timer != 0) {
    g_source_remove (g_explorer_offline_show_timer);
    g_explorer_offline_show_timer = 0;
  }
  if (!offline) {
    apply_explorer_offline_banner_visible (false);
    return;
  }
  // Debounce 2s so normal fast Explorer restarts never flash the notice pill.
  g_explorer_offline_show_timer = g_timeout_add (
      2000,
      +[] (gpointer) -> gboolean {
        g_explorer_offline_show_timer = 0;
        if (g_explorer_offline_state)
          apply_explorer_offline_banner_visible (true);
        return G_SOURCE_REMOVE;
      },
      nullptr);
}

void
winome_shell_panel_open_popover_for_monitor (void *hmonitor, const char *kind)
{
  if (kind == nullptr || g_registered_panels.empty ())
    return;
  GtkWidget *target_panel = nullptr;
  HMONITOR want = static_cast<HMONITOR> (hmonitor);
  for (GtkWidget *p : g_registered_panels) {
    if (p == nullptr)
      continue;
    if (want != nullptr) {
      HMONITOR pmon = winome::monitor_manager_monitor_for_widget (p);
      if (pmon == want) {
        target_panel = p;
        break;
      }
    }
    if (target_panel == nullptr)
      target_panel = p;
  }
  if (target_panel == nullptr)
    return;
  auto *st = static_cast<PanelStatus *> (
      g_object_get_data (G_OBJECT (target_panel), "panel-status"));
  if (st == nullptr || st->destroyed)
    return;

  GtkWidget *content = nullptr;
  if (strcmp (kind, "calendar") == 0)
    content = st->date_menu;
  else if (strcmp (kind, "quick_settings") == 0)
    content = st->quick_settings;
  if (content == nullptr)
    return;

  GtkRoot *root = gtk_widget_get_root (content);
  if (root == nullptr)
    return;
  auto *pp = static_cast<PanelPopover *> (
      g_object_get_data (G_OBJECT (root), "panel-popover"));
  if (pp != nullptr && !pp->open)
    panel_popover_open (pp);
}

void
winome_shell_panel_toggle_win_x_menu (void)
{
  if (g_registered_panels.empty ())
    return;
  GtkWidget *panel = g_registered_panels.front ();
  if (panel == nullptr)
    return;
  GtkWidget *act_btn = static_cast<GtkWidget *> (
      g_object_get_data (G_OBJECT (panel), "activities-button"));
  auto *st = static_cast<PanelStatus *> (
      g_object_get_data (G_OBJECT (panel), "panel-status"));
  if (act_btn == nullptr || st == nullptr || st->destroyed)
    return;

  if (st->win_x_pp == nullptr) {
    GtkWidget *menu_box = build_win_x_menu_box ();
    GtkWidget *pop_win = make_panel_popover (act_btn, menu_box, TRUE, FALSE);
    st->win_x_pp = static_cast<PanelPopover *> (
        g_object_get_data (G_OBJECT (pop_win), "panel-popover"));
  }
  if (st->win_x_pp == nullptr)
    return;

  if (st->win_x_pp->open) {
    panel_popover_close (st->win_x_pp, "winx-toggle");
  } else {
    refresh_win_x_plugin_box (st->win_x_pp->child);
    panel_popover_open (st->win_x_pp);
  }
}

static void
on_panel_motion (GtkEventControllerMotion *ctrl G_GNUC_UNUSED,
                 double x,
                 double y,
                 gpointer data G_GNUC_UNUSED)
{
  if ((x <= 16.0 && y <= 16.0) || winome::hot_corner_is_in_corner ()) {
    POINT pt{};
    if (GetCursorPos (&pt))
      winome::hot_corner_notify_pointer (pt.x, pt.y);
  }
}

static void
on_panel_leave (GtkEventControllerMotion *ctrl G_GNUC_UNUSED,
                gpointer data G_GNUC_UNUSED)
{
  if (winome::hot_corner_is_in_corner ()) {
    POINT pt{};
    if (GetCursorPos (&pt))
      winome::hot_corner_notify_pointer (pt.x, pt.y);
  }
}

static void
sync_single_panel_scale (GtkWidget *panel)
{
  if (panel == nullptr)
    return;
  GtkWidget *sbin = static_cast<GtkWidget *> (
      g_object_get_data (G_OBJECT (panel), "panel-scale-bin"));
  if (sbin == nullptr)
    return;
  HMONITOR mon = widget_monitor_handle (panel);
  if (mon == nullptr)
    mon = winome::monitor_manager_primary_monitor ();
  const double resid = winome::winome_ui_scale_bin_sync_for_monitor (sbin, mon);
  const int want_log_h =
      std::max (16, static_cast<int> (std::lround (panel_height () * resid)));
  gtk_window_set_default_size (GTK_WINDOW (panel), -1, want_log_h);
  gtk_widget_queue_resize (panel);
  gtk_widget_queue_draw (panel);
}

void
winome_shell_panel_sync_scale_all (void)
{
  for (GtkWidget *panel : g_registered_panels) {
    sync_single_panel_scale (panel);
    // Clear any stale :hover/:active highlight left behind by display rotation
    // or monitor reposition (where GTK4 never receives WM_MOUSELEAVE).
    clear_transient_widget_states_recursive (panel);
  }
  for (PanelPopover *pp : g_live_popovers) {
    if (pp == nullptr)
      continue;
    if (pp->child != nullptr)
      clear_transient_widget_states_recursive (pp->child);
    if (pp->open && pp->window != nullptr && gtk_widget_get_visible (pp->window)) {
      panel_popover_anchor_rect (pp);
      panel_popover_sync_size_ex (pp, TRUE);
    } else if (pp->button != nullptr) {
      clear_panel_button_highlight_now (pp->button);
    }
  }
}

static void
on_panel_realize (GtkWidget *panel, gpointer G_GNUC_UNUSED user_data)
{
  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (panel));
  if (surface == nullptr)
    return;
  HWND hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surface));
  if (hwnd == nullptr)
    return;
  winome::harden_shell_overlay_hwnd (hwnd, true);
  sync_single_panel_scale (panel);
  if (PanelStatus *st = static_cast<PanelStatus *> (
          g_object_get_data (G_OBJECT (panel), "panel-status"))) {
    sync_activities_dots (st);
  }
}

static GtkWidget *
build_shell_panel (bool primary)
{
  GtkWidget *panel;
  GtkWidget *layout;
  GtkWidget *left_box;
  GtkWidget *center_box;
  GtkWidget *right_box;
  PanelStatus *status;

  if (primary)
    winome::set_expected_panel_height (panel_height ());

  panel = gtk_window_new ();
  gtk_window_set_title (GTK_WINDOW (panel),
                        primary ? "WINOME Shell" : "WINOME Secondary Panel");
  gtk_window_set_decorated (GTK_WINDOW (panel), FALSE);
  gtk_window_set_default_size (GTK_WINDOW (panel), -1, panel_height ());
  g_signal_connect (panel, "realize", G_CALLBACK (on_panel_realize), nullptr);
  // Permanent top bar: never let Alt+F4 close the panel or exit the shell.
  g_signal_connect (
      panel, "close-request",
      G_CALLBACK (+[] (GtkWindow *w G_GNUC_UNUSED, gpointer ud G_GNUC_UNUSED) -> gboolean {
        return TRUE;
      }),
      nullptr);

  gtk_widget_set_name (panel, "panel");

  layout = GTK_WIDGET (g_object_new (winome_panel_layout_get_type (), NULL));
  g_object_set_data (G_OBJECT (panel), "panel-layout", layout);
  GtkWidget *scale_bin = winome::winome_ui_scale_bin_new (layout);
  g_object_set_data (G_OBJECT (panel), "panel-scale-bin", scale_bin);
  gtk_window_set_child (GTK_WINDOW (panel), scale_bin);

  left_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_name (left_box, "panelLeft");
  center_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_name (center_box, "panelCenter");
  right_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_name (right_box, "panelRight");

  status = g_new0 (PanelStatus, 1);
  status->is_primary = primary;
  status->desktop_count = -1;
  status->active_desktop = -1;
  if (const char *loc = winome::current_locale ())
    std::snprintf (status->last_lang, sizeof (status->last_lang), "%s", loc);
  g_object_set_data (G_OBJECT (panel), "panel-status", status);
  GtkWidget *activities_indicators = nullptr;
  GtkWidget *activities_btn =
      create_activities_button (&activities_indicators);
  track_panel_widget (&status->activities_indicators, activities_indicators);
  g_object_set_data (G_OBJECT (panel), "activities-button", activities_btn);
  gtk_box_append (GTK_BOX (left_box), activities_btn);
  {
    GtkWidget *left_slots = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_set_visible (left_slots, FALSE);
    gtk_box_append (GTK_BOX (left_box), left_slots);
    track_panel_widget (&status->plugin_left_box, left_slots);
  }
  if (primary) {
    GtkWidget *exp_btn = gtk_button_new ();
    gtk_widget_add_css_class (exp_btn, "panel-button");
    gtk_widget_add_css_class (exp_btn, "tray-attention");
    gtk_widget_set_focus_on_click (exp_btn, FALSE);
    gtk_widget_set_visible (exp_btn, FALSE);
    GtkWidget *exp_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *exp_ic =
        gtk_image_new_from_icon_name ("dialog-warning-symbolic");
    gtk_image_set_pixel_size (GTK_IMAGE (exp_ic), 14);
    GtkWidget *exp_lbl = gtk_label_new (
        winome::tr ("Explorer stopped · Restart",
                    "资源管理器已停止 · 点击重启"));
    gtk_label_set_single_line_mode (GTK_LABEL (exp_lbl), TRUE);
    gtk_box_append (GTK_BOX (exp_row), exp_ic);
    gtk_box_append (GTK_BOX (exp_row), exp_lbl);
    gtk_button_set_child (GTK_BUTTON (exp_btn), exp_row);
    g_signal_connect (
        exp_btn, "clicked",
        G_CALLBACK (+[] (GtkButton *, gpointer) {
          winome::restart_explorer_shell_async ();
          winome_shell_panel_set_explorer_offline (false);
        }),
        nullptr);
    gtk_box_append (GTK_BOX (left_box), exp_btn);
    track_panel_widget (&status->explorer_offline_btn, exp_btn);
    track_panel_widget (&status->explorer_offline_lbl, exp_lbl);
  }
  sync_activities_dots (status);
  winome::ws::add_change_listener (on_panel_desktop_changed, status);
  // Every monitor's top bar is fully interactive: Activities + DateMenu +
  // Plugins + System Tray + Quick Settings, with popovers anchored to the
  // clicked panel's monitor.
  gtk_box_append (GTK_BOX (center_box), create_clock_button (status, true));
  {
    GtkWidget *center_slots = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_set_visible (center_slots, FALSE);
    gtk_box_append (GTK_BOX (center_box), center_slots);
    track_panel_widget (&status->plugin_center_box, center_slots);
  }
  {
    GtkWidget *right_slots = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_set_visible (right_slots, FALSE);
    gtk_box_append (GTK_BOX (right_box), right_slots);
    track_panel_widget (&status->plugin_right_slots_box, right_slots);

    GtkWidget *plugin_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_set_name (plugin_box, "panelPlugins");
    gtk_widget_set_visible (plugin_box, FALSE);
    gtk_box_append (GTK_BOX (right_box), plugin_box);
    track_panel_widget (&status->plugin_box, plugin_box);
    g_panel_plugin_boxes.push_back (plugin_box);
    rebuild_panel_plugin_slots_for_box (plugin_box);

    gtk_box_append (GTK_BOX (right_box), create_ime_button (status));
    status->tray_pinned_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_set_visible (status->tray_pinned_box, FALSE);
    gtk_box_append (GTK_BOX (right_box), status->tray_pinned_box);
    gtk_box_append (GTK_BOX (right_box), create_tray_button (status));
    gtk_box_append (GTK_BOX (right_box), create_quick_settings (status));
  }

  rebuild_declarative_panel_slots_for_status (
      status, winome::plugin_host_snapshot_ui_slots ());

  winome_panel_layout_set (layout, left_box, center_box, right_box);

  refresh_status (status);
  // Slow fallback poll for battery percentage / Bluetooth; volume, clock,
  // WLAN, notifications, and VD push event callbacks.
  status->status_timer_id = g_timeout_add_seconds (10, refresh_status, status);
  winome::systray_add_listener (on_systray_changed, status);
  winome::add_volume_listener (on_panel_volume_event, status);
  winome_wifi_add_listener (on_panel_wifi_event, status);
  winome::add_config_listener (on_panel_config_changed, status);
  winome::notifications_add_listener (on_panel_notifications_event, status);
  g_signal_connect (panel, "destroy", G_CALLBACK (on_panel_destroy), nullptr);

  // Give the panel its own font map so the bundled Cantarell font is used.
  winome::install_bundled_fonts (panel);

  if (primary)
    load_css (panel);

  // Make the panel transparent (and close popovers) while the overview is open.
  connect_overview_state (panel);

  // Feed top-left pointer motion into the hot-corner state machine so the hot
  // corner remains responsive even when an elevated window suppresses hooks.
  GtkEventController *panel_motion = gtk_event_controller_motion_new ();
  g_signal_connect (panel_motion, "enter", G_CALLBACK (on_panel_motion),
                    nullptr);
  g_signal_connect (panel_motion, "motion", G_CALLBACK (on_panel_motion),
                    nullptr);
  g_signal_connect (panel_motion, "leave", G_CALLBACK (on_panel_leave),
                    nullptr);
  gtk_widget_add_controller (panel, panel_motion);

  return panel;
}

GtkWidget *
winome_shell_panel_new (void)
{
  return build_shell_panel (true);
}

GtkWidget *
winome_shell_panel_new_secondary (void)
{
  return build_shell_panel (false);
}

int
winome_shell_panel_height (void)
{
  return panel_height ();
}
