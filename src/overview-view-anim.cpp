// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// OverviewView core animation frame stepper, state transitions, workspace
// switch animation, 1:1 continuous vertical/horizontal/peek swipe physics,
// and finish_hide extracted from overview.cpp (Item #65 Stage 6).

#include "overview-internal.h"

namespace winome {
namespace ov_detail {

bool OverviewView::panel_uses_blocking_gl_swap () const
{
if (m_window == nullptr || !GTK_IS_NATIVE (m_window))
  return false;
GskRenderer *renderer = gtk_native_get_renderer (GTK_NATIVE (m_window));
if (renderer == nullptr)
  return false;
const char *type = G_OBJECT_TYPE_NAME (renderer);
return type != nullptr &&
       (std::strstr (type, "GLRenderer") != nullptr ||
        std::strstr (type, "NglRenderer") != nullptr);
}

gboolean OverviewView::anim_tick (GtkWidget *widget, GdkFrameClock *clock, gpointer user_data)
{
(void)widget;
(void)user_data;
const gint64 now = gdk_frame_clock_get_frame_time (clock);
// Drive each OverviewView natively on its own GdkFrameClock so displays with
// independent VBlank phases never ping-pong 10ms/23ms beat jitter across
// monitors, while keeping 1ms OS timer precision active during animation.
const gboolean res = step_anim_frame (now, clock, false);
if (res == G_SOURCE_REMOVE)
  sync_anim_high_res_timer ();
return res;
}

gboolean OverviewView::step_anim_frame (gint64 now, GdkFrameClock *clock, bool defer_dcomp_commit)
{
Animation &anim = m_anim;
m_anim_last_step_us = now;
struct DeferGuard {
  bool &flag;
  explicit DeferGuard (bool &f, bool v) : flag (f) { flag = v; }
  ~DeferGuard () { flag = false; }
} defer_guard (m_defer_dcomp_commit, defer_dcomp_commit);

const gint64 tick_t0 = g_get_monotonic_time ();
if (m_open_perf_pending) {
  if (!anim.started && m_open_perf_tick0_enter_us == 0)
    m_open_perf_tick0_enter_us = tick_t0;
  else if (anim.started && m_open_perf_tick1_enter_us == 0)
    m_open_perf_tick1_enter_us = tick_t0;
}
flush_pending_dwm_frame ();
ensure_after_paint_hook (clock);

// Frame clock keeps the 250ms transition locked to the compositor's
// cadence (a fixed 16ms timer beats against the display refresh). Anchor
// start_us on the first rendered frame so one-time map/GL setup time never
// eats the opening third of the transition.
const bool first_frame = !anim.started;
if (first_frame) {
  anim.started = true;
  const double mon_hz = monitor_manager_refresh_rate_hz (resolve_monitor ());
  double clk_hz = 0.0;
  if (clock != nullptr) {
    gint64 refresh_interval_us = 0;
    gint64 presentation_time_us = 0;
    gdk_frame_clock_get_refresh_info (clock, now, &refresh_interval_us,
                                      &presentation_time_us);
    if (refresh_interval_us > 0)
      clk_hz = 1000000.0 / static_cast<double> (refresh_interval_us);
  }
  m_anim_tracker.set_refresh_rate_hz (
      resolve_effective_refresh_hz (mon_hz, clk_hz));
  const gint64 half_frame_us =
      std::min<gint64> (8000, std::max<gint64> (1000, m_anim_tracker.frame_budget_us () / 2));
  anim.start_us = now - half_frame_us;
  m_anim_tick_cpu_max_us = 0;
  m_anim_dwm_flush_max_us = 0;
  m_anim_paint_start_us = 0;
  m_anim_paint_max_us = 0;
  m_anim_gtk_paint_count = 0;
  m_anim_last_cairo_us = 0;
  m_anim_cairo_skip_ticks = 0;
  m_anim_panel_dirty_frames = 0;
}
m_anim_tracker.record_frame_time_us (now);
double t = 0.0;
double e = 0.0;
if (anim.use_spring && anim.spring.active ()) {
  const double t_sec = std::max (0.0, (now - anim.start_us) / 1000000.0);
  if (!first_frame &&
      (t_sec >= m_anim_spring_max_t || anim.spring.is_settled (t_sec))) {
    t = 1.0;
    e = 1.0;
    anim.spring_cur_p = anim.spring_to_p;
    anim.use_spring = false;
    anim.spring.reset ();
  } else {
    const double x = anim.spring.sample (t_sec);
    anim.spring_cur_p = x;
    const double span = anim.spring_to_p - anim.spring_from_p;
    e = (std::fabs (span) > 1e-4)
            ? std::clamp ((x - anim.spring_from_p) / span, -0.18, 1.0)
            : 1.0;
    t = std::clamp (e, 0.0, 0.999);
  }
} else if (anim.duration_ms == 0u) {
  t = 1.0;
  e = 1.0;
} else {
  t = (now - anim.start_us) / 1000.0 / (double)anim.duration_ms;
  if (t < 0.0)
    t = 0.0;   // frame timestamp can predate the anim start
  if (t > 1.0)
    t = 1.0;

  e = (anim.to_state == ControlsState::HIDDEN ||
       anim.from_state == anim.to_state)
          ? ease_out_quad (t)
          : ((anim.from_state == ControlsState::HIDDEN &&
              anim.to_state == ControlsState::WINDOW_PICKER)
                 ? ease_out_sine (t)
                 : ease_out_cubic (t));
}

// Always animate every monitor at its full native refresh rate (zero
// secondary frame skipping or visual quality degradation).
constexpr bool pace_secondary_cairo = false;

RECT bg = lerp_rect (anim.bg_from, anim.bg_to, e);
m_bg_radius = anim.radius_from + (anim.radius_to - anim.radius_from) * e;
// Top panel color (#000000 <-> #222226) and #panelActivities pill fade are
// self-driven on each panel's own GdkFrameClock via
// winome_shell_panel_animate_overview_for_monitor() declared at transition
// boundaries — zero per-frame push coupling or secondary-monitor throttling.
bool gtk_will_paint = false;
if (!m_ws_peek_out_from.empty () &&
    m_ws_peek_out_from.size () == m_ws_peek_out_to.size ()) {
  m_ws_peek_out_cur.resize (m_ws_peek_out_from.size ());
  for (size_t oi = 0; oi < m_ws_peek_out_from.size (); ++oi)
    m_ws_peek_out_cur[oi] =
        lerp_rect (m_ws_peek_out_from[oi], m_ws_peek_out_to[oi], e);
}
if (!pace_secondary_cairo) {
  if (!m_ws_anim_to_boxes.empty () &&
      m_ws_anim_from_boxes.size () == m_ws_anim_to_boxes.size ()) {
    static thread_local std::vector<RECT> cur_boxes;
    cur_boxes.resize (m_ws_anim_to_boxes.size ());
    for (size_t i = 0; i < m_ws_anim_to_boxes.size (); ++i)
      cur_boxes[i] =
          lerp_rect (m_ws_anim_from_boxes[i], m_ws_anim_to_boxes[i], e);
    gtk_will_paint = apply_ws_boxes (cur_boxes, false) || gtk_will_paint;
  } else {
    gtk_will_paint = apply_bg_rect (bg, false) || gtk_will_paint;
  }
  if (gtk_will_paint) {
    m_anim_last_cairo_us = now;
    m_anim_cairo_skip_ticks = 0;
  }
} else {
  ++m_anim_cairo_skip_ticks;
}

// Keep thumbnails fade/scale/drop ahead of the workspace split gap in
// WINDOW_PICKER <-> APP_GRID so empty pills never peek between separated
// 15% workspace cards.
double p_thumbs = e;
if (anim.to_state == ControlsState::APP_GRID &&
    anim.from_state != ControlsState::APP_GRID) {
  p_thumbs = std::clamp (e * 1.65, 0.0, 1.0);
} else if (anim.from_state == ControlsState::APP_GRID &&
           anim.to_state == ControlsState::WINDOW_PICKER) {
  p_thumbs = std::clamp ((e - 0.35) / 0.65, 0.0, 1.0);
}

m_thumbs_cur_opacity =
    anim.thumbs_from + (anim.thumbs_to - anim.thumbs_from) * p_thumbs;
m_thumbs_cur_scale =
    anim.thumbs_scale_from +
    (anim.thumbs_scale_to - anim.thumbs_scale_from) * p_thumbs;
m_thumbs_cur_ty =
    anim.thumbs_ty_from + (anim.thumbs_ty_to - anim.thumbs_ty_from) * p_thumbs;

bool update_mini = false;
BYTE desired_mini_op = 0;
if (m_dcomp_thumbs_active && is_dcomp_wallpaper_active ()) {
  const double f = std::clamp (m_thumbs_cur_opacity, 0.0, 1.0);
  const int dpi_scale =
      m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                          : 1;
  const double pivot_x =
      (static_cast<double> (m_thumbs_rect.left) + m_thumbs_rect.right) * 0.5;
  const double pivot_y =
      (static_cast<double> (m_thumbs_rect.top) + m_thumbs_rect.bottom) * 0.5;
  const RECT thumbs_live_rect = transform_rect_around_pivot (
      m_thumbs_rect, pivot_x, pivot_y, m_thumbs_cur_scale,
      m_thumbs_cur_ty * dpi_scale);
  const bool covered =
      is_rect_fully_covered_by_boxes (thumbs_live_rect, m_ws_cur_boxes);
  if (!covered && f > 0.01) {
    sync_dcomp_thumbs_overlay (!m_defer_dcomp_commit);
  } else {
    m_dcomp_layer->clear_thumbs_overlay (!m_defer_dcomp_commit);
  }
} else if (!pace_secondary_cairo && m_thumbs != nullptr && m_thumbs_has_pills) {
  const double f = std::clamp (m_thumbs_cur_opacity, 0.0, 1.0);
  const int dpi_scale =
      m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                          : 1;
  const double pivot_x =
      (static_cast<double> (m_thumbs_rect.left) + m_thumbs_rect.right) * 0.5;
  const double pivot_y =
      (static_cast<double> (m_thumbs_rect.top) + m_thumbs_rect.bottom) * 0.5;
  const RECT thumbs_live_rect = transform_rect_around_pivot (
      m_thumbs_rect, pivot_x, pivot_y, m_thumbs_cur_scale,
      m_thumbs_cur_ty * dpi_scale);
  const bool covered =
      is_rect_fully_covered_by_boxes (thumbs_live_rect, m_ws_cur_boxes);
  const bool want_vis = (!covered && f > 0.01);
  const bool thumbs_animating =
      (std::fabs (anim.thumbs_from - anim.thumbs_to) > 0.01 ||
       std::fabs (anim.thumbs_scale_from - anim.thumbs_scale_to) > 0.01 ||
       std::fabs (anim.thumbs_ty_from - anim.thumbs_ty_to) > 0.5);
  if (winome::should_toggle_gtk_thumbs_visibility_mid_anim (
          is_dcomp_wallpaper_active (), thumbs_animating)) {
    if (gtk_widget_get_visible (m_thumbs) != (want_vis ? TRUE : FALSE)) {
      gtk_widget_set_visible (m_thumbs, want_vis ? TRUE : FALSE);
      gtk_will_paint = true;
    }
    if (want_vis) {
      overview_thumbs_set_transform (m_thumbs, m_thumbs_cur_scale,
                                     m_thumbs_cur_ty);
      if (std::fabs (gtk_widget_get_opacity (m_thumbs) - f) > 0.015) {
        gtk_widget_set_opacity (m_thumbs, f);
        gtk_will_paint = true;
      }
    }
  }
  update_mini = true;
  desired_mini_op =
      want_vis ? static_cast<BYTE> (std::lround (255.0 * f)) : 0;
}

// On APP_GRID -> HIDDEN, fade the App Grid ahead of the expanding full-screen
// workspace card and hide it once transparent or fully occluded by m_ws_bg,
// avoiding dual full-screen Cairo compositing (~3.2M px/frame) on CPU.
const double p_grid =
    (anim.to_state == ControlsState::HIDDEN && anim.grid_opacity_from > 0.01)
        ? std::clamp (e * 1.85, 0.0, 1.0)
        : e;
m_grid_cur_opacity = anim.grid_opacity_from +
                     (anim.grid_opacity_to - anim.grid_opacity_from) * p_grid;
m_grid_cur_slide_y =
    anim.grid_slide_from + (anim.grid_slide_to - anim.grid_slide_from) * p_grid;
if (m_dcomp_app_grid_active && is_dcomp_wallpaper_active ()) {
  bool grid_occluded = (m_grid_cur_opacity <= 0.01);
  if (!grid_occluded && anim.to_state == ControlsState::HIDDEN &&
      m_grid_w > 0 && m_grid_h > 0) {
    const int dpi_scale =
        m_window != nullptr
            ? std::max (gtk_widget_get_scale_factor (m_window), 1)
            : 1;
    const RECT grid_phys = {
        m_grid_x * dpi_scale,
        m_grid_y * dpi_scale,
        (m_grid_x + m_grid_w) * dpi_scale,
        (m_grid_y + m_grid_h) * dpi_scale,
    };
    grid_occluded =
        is_rect_fully_covered_by_boxes (grid_phys, m_ws_cur_boxes);
  }
  if (grid_occluded) {
    m_dcomp_layer->clear_app_grid_overlay (!m_defer_dcomp_commit);
  } else {
    sync_dcomp_app_grid_overlay (!m_defer_dcomp_commit);
  }
} else if (!pace_secondary_cairo && m_app_grid != nullptr &&
    m_app_grid_clip != nullptr && gtk_widget_get_visible (m_app_grid_clip)) {
  bool grid_occluded = false;
  if (anim.to_state == ControlsState::HIDDEN) {
    if (m_grid_cur_opacity <= 0.01) {
      grid_occluded = true;
    } else if (m_grid_w > 0 && m_grid_h > 0) {
      const int dpi_scale =
          m_window != nullptr
              ? std::max (gtk_widget_get_scale_factor (m_window), 1)
              : 1;
      const RECT grid_phys = {
          m_grid_x * dpi_scale,
          m_grid_y * dpi_scale,
          (m_grid_x + m_grid_w) * dpi_scale,
          (m_grid_y + m_grid_h) * dpi_scale,
      };
      grid_occluded =
          is_rect_fully_covered_by_boxes (grid_phys, m_ws_cur_boxes);
    }
  }
  if (grid_occluded) {
    gtk_widget_set_visible (m_app_grid_clip, FALSE);
    gtk_will_paint = true;
  } else {
    app_grid_clip_set_transition (
        m_app_grid_clip, true, std::clamp (m_grid_cur_opacity, 0.0, 1.0),
        m_grid_cur_slide_y);
  }
}

// Defer DWM thumbnail commits to GdkFrameClock::after-paint ONLY when using
// a blocking OpenGL wglSwapBuffers renderer (where SwapBuffers blocks until
// VBlank). On default GskCairoRenderer + DirectComposition, deferring until
// after the 8-13ms CPU Cairo paint pushes DwmUpdateThumbnailProperties right
// across the 16.67ms VBlank edge, causing 0-step/2-step phase oscillation
// relative to m_ws_bg; committing early in UPDATE puts both on the same VBlank.
const bool defer_to_after_paint =
    (panel_uses_blocking_gl_swap () &&
     (t < 1.0 || anim.to_state != ControlsState::HIDDEN) &&
     gtk_will_paint && m_overview_after_paint_id != 0);
if (defer_to_after_paint) {
  for (size_t si = 0; si < m_slots.size (); ++si) {
    if (m_drag_active && static_cast<int> (si) == m_drag_slot)
      continue;
    SlotEntry &s = m_slots[si];
    int op = (int)(s.anim_from_opacity +
                   ((double)s.anim_to_opacity - s.anim_from_opacity) * e + 0.5);
    s.pending_rect = lerp_rect (s.anim_from, s.anim_to, e);
    s.pending_opacity = static_cast<BYTE> (std::clamp (op, 0, 255));
    s.has_pending_dwm = true;
  }
  for (SlotEntry &ls : m_peek_leaving) {
    int op = (int)(ls.anim_from_opacity +
                   ((double)ls.anim_to_opacity - ls.anim_from_opacity) * e + 0.5);
    ls.pending_rect = lerp_rect (ls.anim_from, ls.anim_to, e);
    ls.pending_opacity = static_cast<BYTE> (std::clamp (op, 0, 255));
    ls.has_pending_dwm = true;
  }
  m_dwm_pending_has_mini = update_mini;
  m_dwm_pending_mini_opacity = desired_mini_op;
  m_dwm_frame_pending = true;
} else if (!(t >= 1.0 && anim.to_state == ControlsState::HIDDEN)) {
  clear_pending_dwm_frame ();
  const gint64 dwm_t0 = g_get_monotonic_time ();
  for (size_t si = 0; si < m_slots.size (); ++si) {
    if (m_drag_active && static_cast<int> (si) == m_drag_slot)
      continue;
    SlotEntry &s = m_slots[si];
    int op = (int)(s.anim_from_opacity +
                   ((double)s.anim_to_opacity - s.anim_from_opacity) * e + 0.5);
    BYTE clamped_op = static_cast<BYTE> (std::clamp (op, 0, 255));
    apply_thumb_rect (s, lerp_rect (s.anim_from, s.anim_to, e), clamped_op);
  }
  for (SlotEntry &ls : m_peek_leaving) {
    int op = (int)(ls.anim_from_opacity +
                   ((double)ls.anim_to_opacity - ls.anim_from_opacity) * e + 0.5);
    BYTE clamped_op = static_cast<BYTE> (std::clamp (op, 0, 255));
    apply_thumb_rect (ls, lerp_rect (ls.anim_from, ls.anim_to, e), clamped_op);
  }
  if (update_mini)
    set_mini_opacity (desired_mini_op);
  const gint64 dwm_dt = g_get_monotonic_time () - dwm_t0;
  if (dwm_dt > m_anim_dwm_flush_max_us)
    m_anim_dwm_flush_max_us = dwm_dt;
} else {
  clear_pending_dwm_frame ();
}

const gint64 tick_dt = g_get_monotonic_time () - tick_t0;
if (tick_dt > m_anim_tick_cpu_max_us)
  m_anim_tick_cpu_max_us = tick_dt;

if (t >= 1.0) {
  anim.source = 0;
  anim.started = false;
  auto fstats = m_anim_tracker.snapshot ();
  if (fstats.frames > 0) {
    perf_record_overview_frame_stats (fstats);
    g_print ("[perf] overview anim frames=%llu dropped=%llu "
             "(>%.1fms @ %.0fHz) avg=%.2fms "
             "p95=%.2fms max=%.2fms tick_max=%.2fms dwm_max=%.2fms "
             "paint_max=%.2fms gtk_paints=%d panel_draws=%d\n",
             static_cast<unsigned long long> (fstats.frames),
             static_cast<unsigned long long> (fstats.dropped_frames),
             fstats.drop_threshold_ms, fstats.target_refresh_hz,
             fstats.avg_frame_ms, fstats.p95_frame_ms, fstats.max_frame_ms,
             m_anim_tick_cpu_max_us / 1000.0,
             m_anim_dwm_flush_max_us / 1000.0,
             m_anim_paint_max_us / 1000.0,
             m_anim_gtk_paint_count,
             m_anim_panel_dirty_frames);
  }
  if (anim.to_state == ControlsState::HIDDEN) {
    // Snap all window thumbnails to exact t=1.0 desktop rects BEFORE either
    // holding for a closing sibling or transferring foreground in
    // finish_hide() so the expanded fullscreen wallpaper never peeks around
    // shrunken thumbnails while SetForegroundWindow() runs.
    for (size_t si = 0; si < m_slots.size (); ++si) {
      SlotEntry &s = m_slots[si];
      apply_thumb_rect (s, s.anim_to, s.anim_to_opacity);
    }
    if (winome::should_defer_finish_hide_for_closing_sibling (
            has_closing_sibling_animating (this))) {
      m_pending_finish_hide = true;
      cancel_finish_hide_backstop ();
      m_finish_hide_backstop_timer =
          g_timeout_add (45, finish_hide_backstop_static_cb, this);
      return G_SOURCE_REMOVE;
    }
    finish_hide_coordinated ();
    return G_SOURCE_REMOVE;
  }
  if (m_open_perf_pending) {
    m_open_perf_pending = false;
    const gint64 settle_us = g_get_monotonic_time ();
    const double total_ms = (settle_us - m_open_perf_show_us) / 1000.0;
    if (total_ms > 320.0) {
      const double setup_ms =
          m_open_perf_trans_us > m_open_perf_show_us
              ? (m_open_perf_trans_us - m_open_perf_show_us) / 1000.0
              : -1.0;
      const double wait0_ms =
          (m_open_perf_tick0_enter_us > 0 && m_open_perf_trans_us > 0)
              ? (m_open_perf_tick0_enter_us - m_open_perf_trans_us) / 1000.0
              : -1.0;
      const double tick0_ms =
          (m_open_perf_tick0_exit_us > 0 && m_open_perf_tick0_enter_us > 0)
              ? (m_open_perf_tick0_exit_us - m_open_perf_tick0_enter_us) / 1000.0
              : -1.0;
      const double paint0_ms =
          (m_open_perf_paint0_us > 0 && m_open_perf_tick0_exit_us > 0)
              ? (m_open_perf_paint0_us - m_open_perf_tick0_exit_us) / 1000.0
              : -1.0;
      const double wait1_ms =
          (m_open_perf_tick1_enter_us > 0 && m_open_perf_paint0_us > 0)
              ? (m_open_perf_tick1_enter_us - m_open_perf_paint0_us) / 1000.0
              : ((m_open_perf_tick1_enter_us > 0 && m_open_perf_tick0_exit_us > 0)
                     ? (m_open_perf_tick1_enter_us - m_open_perf_tick0_exit_us) / 1000.0
                     : -1.0);
      g_print ("[ov-perf] slow_open total=%.1fms setup=%.1fms wait_tick0=%.1fms "
               "tick0=%.1fms paint0=%.1fms wait_tick1=%.1fms frames=%llu\n",
               total_ms, setup_ms, wait0_ms, tick0_ms, paint0_ms, wait1_ms,
               static_cast<unsigned long long> (fstats.frames));
    }
  }
  // Clear any completed remote-peek outgoing cards/thumbnails before
  // repainting the final settled workspace boxes.
  clear_peek_leaving ();
  // Re-draw settled workspace boxes once anim.source == 0 to paint drop-shadows.
  bool settle_painted = false;
  if (!m_ws_anim_to_boxes.empty ())
    settle_painted = apply_ws_boxes (m_ws_anim_to_boxes, false);
  else
    settle_painted = apply_bg_rect (bg, false);
  const bool settle_defer =
      (settle_painted || defer_to_after_paint) &&
      m_overview_after_paint_id != 0;
  if (anim.to_state == ControlsState::APP_GRID) {
    if (m_dcomp_thumbs_active) {
      m_dcomp_thumbs_active = false;
      m_clear_dcomp_thumbs_on_after_paint = false;
      if (m_dcomp_layer)
        m_dcomp_layer->clear_thumbs_overlay (!m_defer_dcomp_commit);
    }
    m_thumbs_cur_opacity = 0.0;
    m_thumbs_cur_scale = 0.5;
    m_thumbs_cur_ty = overview_thumbs_get_height (m_thumbs) * 0.5;
    if (m_thumbs != nullptr) {
      overview_thumbs_set_transform (m_thumbs, m_thumbs_cur_scale,
                                     m_thumbs_cur_ty);
      if (gtk_widget_get_visible (m_thumbs)) {
        gtk_widget_set_opacity (m_thumbs, 0.0);
        gtk_widget_set_visible (m_thumbs, FALSE);
      }
    }
    if (settle_defer) {
      m_dwm_pending_has_mini = true;
      m_dwm_pending_mini_opacity = 0;
      m_dwm_frame_pending = true;
    } else {
      set_mini_opacity (0);
    }
    const bool had_dcomp_ag = m_dcomp_app_grid_active;
    m_dcomp_app_grid_active = false;
    if (m_app_grid != nullptr) {
      sync_app_grid_visible (true);
      app_grid_clip_set_transition (m_app_grid_clip, false, 1.0, 0.0, true);
      app_grid_set_transition_opacity (m_app_grid, false, 1.0);
      app_grid_refresh_running (m_app_grid);
      app_grid_clip_schedule_page0_capture (m_app_grid_clip);
      if (had_dcomp_ag) {
        if (m_overview_after_paint_id != 0 && m_app_grid_clip != nullptr) {
          m_clear_dcomp_app_grid_on_after_paint = true;
          gtk_widget_queue_draw (m_app_grid_clip);
        } else if (m_dcomp_layer) {
          m_dcomp_layer->clear_app_grid_overlay (!m_defer_dcomp_commit);
        }
      }
    } else if (had_dcomp_ag && m_dcomp_layer) {
      m_dcomp_layer->clear_app_grid_overlay (!m_defer_dcomp_commit);
    }
    m_grid_cur_opacity = 1.0;
    m_grid_cur_slide_y = 0.0;
    if (g_live_wallpaper_owner == this && !m_search_mode)
      live_wallpaper_set_paused (false);
    if (m_thumbs_zorder_dirty) {
      reorder_active_workspace_thumbs ();
      m_thumbs_zorder_dirty = false;
    }
    if (m_anim_includes_ws_switch) {
      m_anim_includes_ws_switch = false;
      mark_ws_switch_settled_for_live_watch ();
      if (ws::is_defer_dynamic_prune ())
        ws::set_defer_dynamic_prune (false);
      if (!is_remote_peek_active ())
        schedule_post_switch_dynamic_prune (120);
    }
    apply_pending_desktop_sync_if_any ();
    if (m_pending_post_anim_rebuild && m_anim.source == 0 &&
        m_switch_source == 0) {
      m_pending_post_anim_rebuild = false;
      rebuild_now ();
    } else if (m_anim.source == 0 && m_switch_source == 0) {
      request_live_window_reconcile_soon (40);
    }
    recheck_overview_search_focus_on_settle ("app-grid");
    return G_SOURCE_REMOVE;
  }
  // Settled on WINDOW_PICKER.
  if (m_dcomp_app_grid_active) {
    m_dcomp_app_grid_active = false;
    m_clear_dcomp_app_grid_on_after_paint = false;
    if (m_dcomp_layer)
      m_dcomp_layer->clear_app_grid_overlay (!m_defer_dcomp_commit);
  }
  if (m_app_grid != nullptr && m_app_grid_clip != nullptr &&
      gtk_widget_get_visible (m_app_grid_clip)) {
    app_grid_clip_set_transition (m_app_grid_clip, false, 0.0,
                                  kGridSlideOffsetPx, true);
    app_grid_set_transition_opacity (m_app_grid, false, 1.0);
    sync_app_grid_visible (false);
  }
  m_grid_cur_opacity = 0.0;
  m_grid_cur_slide_y = kGridSlideOffsetPx;
  m_thumbs_cur_opacity = m_thumbs_has_pills ? 1.0 : 0.0;
  m_thumbs_cur_scale = 1.0;
  m_thumbs_cur_ty = 0.0;
  const bool had_dcomp_thumbs = m_dcomp_thumbs_active;
  m_dcomp_thumbs_active = false;
  if (m_thumbs != nullptr)
    overview_thumbs_set_transform (m_thumbs, 1.0, 0.0);
  if (m_thumbs != nullptr && m_thumbs_has_pills) {
    gtk_widget_set_visible (m_thumbs, TRUE);
    gtk_widget_set_opacity (m_thumbs, 1.0);
    if (had_dcomp_thumbs && m_overview_after_paint_id != 0) {
      m_clear_dcomp_thumbs_on_after_paint = true;
      m_dwm_pending_has_mini = true;
      m_dwm_pending_mini_opacity = 255;
      m_dwm_frame_pending = true;
      gtk_widget_queue_draw (m_thumbs);
    } else {
      if (had_dcomp_thumbs && m_dcomp_layer)
        m_dcomp_layer->clear_thumbs_overlay (!m_defer_dcomp_commit);
      if (settle_defer) {
        m_dwm_pending_has_mini = true;
        m_dwm_pending_mini_opacity = 255;
        m_dwm_frame_pending = true;
      } else {
        set_mini_opacity (255);
      }
    }
  } else if (had_dcomp_thumbs && m_dcomp_layer) {
    m_dcomp_layer->clear_thumbs_overlay (!m_defer_dcomp_commit);
  }
  if (m_thumbs_zorder_dirty) {
    reorder_active_workspace_thumbs ();
    m_thumbs_zorder_dirty = false;
  }
  if (m_anim_includes_ws_switch) {
    m_anim_includes_ws_switch = false;
    mark_ws_switch_settled_for_live_watch ();
    if (ws::is_defer_dynamic_prune ())
      ws::set_defer_dynamic_prune (false);
    if (!is_remote_peek_active ())
      schedule_post_switch_dynamic_prune (120);
  }
  if (m_pending_desktop_sync)
    apply_pending_desktop_sync_if_any ();
  else
    schedule_settle_hover (140);
  if (m_pending_post_anim_rebuild && m_anim.source == 0 &&
      m_switch_source == 0) {
    m_pending_post_anim_rebuild = false;
    rebuild_now ();
  } else if (m_anim.source == 0 && m_switch_source == 0) {
    request_live_window_reconcile_soon (40);
  }
  if (m_anim.source == 0 && m_switch_source == 0 && !m_search_mode)
    if (g_live_wallpaper_owner == this) live_wallpaper_set_paused (false);
  schedule_thumbs_gpu_prewarm ();
  recheck_overview_search_focus_on_settle ("picker");
  return G_SOURCE_REMOVE;
}
if (m_open_perf_pending && m_open_perf_tick0_exit_us == 0)
  m_open_perf_tick0_exit_us = g_get_monotonic_time ();
return G_SOURCE_CONTINUE;
}

void OverviewView::switch_cancel (void)
{
clear_pending_dwm_frame ();
if (m_switch_source != 0) {
  if (m_window != nullptr)
    gtk_widget_remove_tick_callback (m_window, m_switch_source);
  m_switch_source = 0;
}
m_switch_started = false;
m_switch_use_spring = false;
m_switch_spring.reset ();
for (SlotEntry &l : m_leaving)
  if (l.thumb != nullptr)
    DwmUnregisterThumbnail (l.thumb);
m_leaving.clear ();
m_ws_hist1_boxes.clear ();
m_ws_hist2_boxes.clear ();
}

void OverviewView::switch_finish (bool restore_hover)
{
bool was_running = m_switch_source != 0 || !m_leaving.empty ();
switch_cancel ();
sync_anim_high_res_timer ();
if (!was_running || m_window == nullptr || !gtk_widget_get_visible (m_window))
  return;
const RECT &target_bg = m_app_grid_mode ? m_bg_grid : m_bg_picker;
m_bg_final = target_bg;
apply_ws_boxes (m_app_grid_mode ? m_ws_grid_boxes : m_ws_picker_boxes);
m_last_thumbs_indicator_pos = -1.0;
overview_thumbs_set_indicator_value (m_thumbs, -1.0);
winome_shell_panel_set_workspace_scroll_for_monitor (
    panel_scroll_target_monitor (),
    std::max (static_cast<int> (m_desktops.size ()), 1),
    static_cast<double> (std::max (m_desktop_active, 0)));
for (SlotEntry &s : m_slots) {
  BYTE op = m_search_mode ? 0 : (m_app_grid_mode ? s.grid_opacity : 255);
  if (m_app_grid_mode && m_folder_dialog_open && op > 0)
    op = 76;
  apply_thumb_rect (s, s.rect, op);
}
if (m_thumbs_zorder_dirty) {
  reorder_active_workspace_thumbs ();
  m_thumbs_zorder_dirty = false;
}
if (winome::get_config ().dash_isolate_workspaces)
  refresh_dash_in_place ();
if (restore_hover && !m_app_grid_mode && !m_search_mode &&
    m_target_state == ControlsState::WINDOW_PICKER) {
  set_hover (slot_at_cursor ());
}
// Release dynamic empty-workspace pruning deferral now that the 250ms slide
// animation has settled, then prune any empty non-active workspace cleanly
// in-place (e.g. WS 1 after moving all its windows to WS 2 and switching to
// WS 2) without flashing back (Item 33).
if (ws::is_defer_dynamic_prune ())
  ws::set_defer_dynamic_prune (false);
if (!is_remote_peek_active ())
  schedule_post_switch_dynamic_prune (120);
if (m_anim.source == 0)
  if (g_live_wallpaper_owner == this) live_wallpaper_set_paused (false);
// Synchronize live window stamps after the workspace switch completes so
// Explorer's DWM_CLOAKED_SHELL flips on the previous/new workspace never
// trigger a spurious `[ov-live] refresh windows N -> N` full rebuild right
// when the user begins dragging a window on the destination workspace.
mark_ws_switch_settled_for_live_watch ();
}

void OverviewView::apply_workspace_scroll_pos (double scroll_pos, bool allow_defer_dwm)
{
m_switch_cur_pos = scroll_pos;
const int ws_count = std::max (static_cast<int> (m_desktops.size ()), 1);
const int scale =
    m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                        : 1;

static thread_local std::vector<RECT> cur_boxes;
cur_boxes.resize (static_cast<size_t> (ws_count));
if (!m_app_grid_mode) {
  for (int d = 0; d < ws_count; ++d) {
    cur_boxes[static_cast<size_t> (d)] = picker_box_for_desktop (
        d, scroll_pos, m_bg_picker, m_monitor_w, scale);
  }
  const bool gtk_will_paint = apply_ws_boxes (cur_boxes, false);
  const bool defer =
      (allow_defer_dwm && panel_uses_blocking_gl_swap () && gtk_will_paint &&
       m_overview_after_paint_id != 0);
  for (SlotEntry &s : m_slots) {
    int d = std::clamp (s.desktop_index, 0, ws_count - 1);
    RECT r = remap_rect_between_boxes (
        s.canonical_picker_rect, m_bg_picker,
        cur_boxes[static_cast<size_t> (d)]);
    BYTE op = m_search_mode ? 0 : 255;
    if (defer) {
      s.pending_rect = r;
      s.pending_opacity = op;
      s.has_pending_dwm = true;
    } else {
      apply_thumb_rect (s, r, op);
    }
  }
  if (defer) {
    m_dwm_pending_has_mini = false;
    m_dwm_frame_pending = true;
  }
} else {
  for (int d = 0; d < ws_count; ++d) {
    cur_boxes[static_cast<size_t> (d)] = grid_box_for_desktop (
        d, ws_count, scroll_pos, m_bg_grid, m_monitor_w, scale);
  }
  const bool gtk_will_paint = apply_ws_boxes (cur_boxes, false);
  const bool defer =
      (allow_defer_dwm && panel_uses_blocking_gl_swap () && gtk_will_paint &&
       m_overview_after_paint_id != 0);
  for (SlotEntry &s : m_slots) {
    int d = std::clamp (s.desktop_index, 0, ws_count - 1);
    RECT r = remap_rect_between_boxes (
        s.canonical_grid_rect, m_bg_grid,
        cur_boxes[static_cast<size_t> (d)]);
    BYTE op = m_search_mode ? 0 : s.grid_opacity;
    if (m_folder_dialog_open && op > 0)
      op = 76;
    if (defer) {
      s.pending_rect = r;
      s.pending_opacity = op;
      s.has_pending_dwm = true;
    } else {
      apply_thumb_rect (s, r, op);
    }
  }
  if (defer) {
    m_dwm_pending_has_mini = false;
    m_dwm_frame_pending = true;
  }
}
if (m_thumbs != nullptr && gtk_widget_get_visible (m_thumbs)) {
  // Throttle sub-pixel indicator updates during spring/EMA tails so we do
  // not queue redundant full-window CPU Cairo redraws under full-redraw mode.
  const bool near_integer =
      std::fabs (scroll_pos - std::round (scroll_pos)) < 0.001;
  const bool need_indicator =
      (m_last_thumbs_indicator_pos < 0.0) ||
      (std::fabs (scroll_pos - m_last_thumbs_indicator_pos) >= 0.008) ||
      (near_integer &&
       std::fabs (scroll_pos - m_last_thumbs_indicator_pos) > 1e-4);
  if (need_indicator) {
    m_last_thumbs_indicator_pos = scroll_pos;
    overview_thumbs_set_indicator_value (m_thumbs, scroll_pos);
  }
}
winome_shell_panel_set_workspace_scroll_for_monitor (
    panel_scroll_target_monitor (), ws_count, scroll_pos);
}

void OverviewView::prepare_vertical_swipe_grid_layers ()
{
if (m_swipe_v_grid_prepared)
  return;
m_swipe_v_grid_prepared = true;

if (m_thumbs != nullptr && m_thumbs_has_pills &&
    is_dcomp_wallpaper_active () && !m_dcomp_thumbs_active) {
  if (gtk_widget_get_visible (m_thumbs) &&
      std::fabs (m_thumbs_cur_scale - 1.0) < 0.02 &&
      std::fabs (m_thumbs_cur_ty) < 1.0) {
    capture_thumbs_gpu_snapshot ();
  }
  if (has_valid_thumbs_gpu_snapshot ()) {
    m_dcomp_thumbs_active = true;
    if (gtk_widget_get_visible (m_thumbs))
      gtk_widget_set_visible (m_thumbs, FALSE);
    set_mini_opacity (0);
  }
}

if (m_app_grid != nullptr && m_app_grid_clip != nullptr) {
  ensure_app_grid_synced (false);
  const bool live_thumbs_on_gtk =
      (m_thumbs != nullptr && m_thumbs_has_pills && !m_dcomp_thumbs_active);
  const bool can_use_dcomp_ag = winome::should_use_dcomp_app_grid_overlay (
      is_dcomp_wallpaper_active (),
      m_dcomp_layer && m_dcomp_layer->has_live_dwm_wallpaper (),
      live_thumbs_on_gtk);
  if (can_use_dcomp_ag &&
      app_grid_clip_get_cached_page0_cairo (m_app_grid_clip, nullptr) !=
          nullptr) {
    m_dcomp_app_grid_active = true;
    app_grid_clip_set_transition (m_app_grid_clip, false, 0.0,
                                  kGridSlideOffsetPx, true);
    app_grid_set_transition_opacity (m_app_grid, false, 1.0);
    sync_app_grid_visible (false);
  } else {
    m_dcomp_app_grid_active = false;
    if (m_dcomp_layer)
      m_dcomp_layer->clear_app_grid_overlay (true);
    app_grid_set_transition_opacity (m_app_grid, true, 1.0);
    const bool using_cache = app_grid_clip_begin_transition (
        m_app_grid_clip, std::clamp (m_grid_cur_opacity, 0.0, 1.0),
        m_grid_cur_slide_y);
    if (using_cache) {
      gtk_widget_set_visible (m_app_grid_clip, TRUE);
      gtk_widget_set_visible (m_app_grid, FALSE);
    } else {
      sync_app_grid_visible (true);
    }
  }
}
}

void OverviewView::apply_vertical_overview_progress (double raw_p)
{
if (!m_placed || m_window == nullptr)
  return;
const double p = std::clamp (raw_p, 0.0, 2.0);
const size_t ws_count =
    std::max<size_t> (m_ws_picker_boxes.size (), 1);
static thread_local std::vector<RECT> cur_boxes;
cur_boxes.resize (ws_count);

// Batch all DComp mutations (workspace cards + optional overlay updates)
// into a single GPU Commit() per VBlank instead of 2-3 separate commits.
const bool prev_defer = m_defer_dcomp_commit;
m_defer_dcomp_commit = true;

const double thumbs_grid_ty =
    m_thumbs != nullptr ? (overview_thumbs_get_height (m_thumbs) * 0.5) : 0.0;

if (p <= 1.0) {
  // HIDDEN (0.0) <-> WINDOW_PICKER (1.0)
  const double t = p;
  for (size_t i = 0; i < ws_count; ++i) {
    const RECT from_r =
        (i < m_ws_full_boxes.size ()) ? m_ws_full_boxes[i] : m_bg_full;
    const RECT to_r =
        (i < m_ws_picker_boxes.size ()) ? m_ws_picker_boxes[i] : m_bg_picker;
    cur_boxes[i] = lerp_rect (from_r, to_r, t);
  }
  m_bg_radius = m_radius_picker * t;
  apply_ws_boxes (cur_boxes, false);

  m_thumbs_cur_opacity = m_thumbs_has_pills ? 1.0 : 0.0;
  m_thumbs_cur_scale = 1.0;
  m_thumbs_cur_ty = 0.0;
  if (m_dcomp_thumbs_active && is_dcomp_wallpaper_active ()) {
    m_dcomp_thumbs_active = false;
    m_dcomp_layer->clear_thumbs_overlay (false);
  }
  if (m_thumbs != nullptr && m_thumbs_has_pills) {
    overview_thumbs_set_transform (m_thumbs, 1.0, 0.0);
    if (std::fabs (gtk_widget_get_opacity (m_thumbs) - 1.0) > 0.005)
      gtk_widget_set_opacity (m_thumbs, 1.0);
    if (!gtk_widget_get_visible (m_thumbs))
      gtk_widget_set_visible (m_thumbs, TRUE);
    if (m_mini_target_opacity != 255)
      set_mini_opacity (255);
  }

  m_grid_cur_opacity = 0.0;
  m_grid_cur_slide_y = kGridSlideOffsetPx;
  if (m_dcomp_app_grid_active && is_dcomp_wallpaper_active ()) {
    m_dcomp_app_grid_active = false;
    m_dcomp_layer->clear_app_grid_overlay (false);
  }
  if (m_app_grid_clip != nullptr && gtk_widget_get_visible (m_app_grid_clip))
    gtk_widget_set_visible (m_app_grid_clip, FALSE);

  for (SlotEntry &s : m_slots) {
    RECT r = lerp_rect (s.start, s.picker_rect, t);
    const double op0 = s.minimized ? 0.0 : 255.0;
    BYTE op = static_cast<BYTE> (
        std::clamp (static_cast<int> (std::lround (op0 + (255.0 - op0) * t)),
                    0, 255));
    apply_thumb_rect (s, r, op);
  }
  // Throttle panel overview-progress updates during live scrubbing so the
  // top bar does not incur a full GTK Cairo + GDI mirror redraw on every
  // single 60/120Hz touch frame (which caused bottom-edge swipe-open stutter).
  if (!m_cloaked_for_open &&
      (m_last_swipe_panel_t < 0.0 ||
       std::fabs (t - m_last_swipe_panel_t) >= 0.08 ||
       ((t <= 0.01 || t >= 0.99) &&
        std::fabs (t - m_last_swipe_panel_t) > 0.005))) {
    m_last_swipe_panel_t = t;
    winome_shell_panel_set_overview_progress_for_monitor (
        m_monitor != nullptr ? m_monitor : resolve_monitor (), t);
  }
} else {
  // WINDOW_PICKER (1.0) <-> APP_GRID (2.0)
  prepare_vertical_swipe_grid_layers ();
  const double g = p - 1.0;
  for (size_t i = 0; i < ws_count; ++i) {
    const RECT from_r =
        (i < m_ws_picker_boxes.size ()) ? m_ws_picker_boxes[i] : m_bg_picker;
    const RECT to_r =
        (i < m_ws_grid_boxes.size ()) ? m_ws_grid_boxes[i] : m_bg_grid;
    cur_boxes[i] = lerp_rect (from_r, to_r, g);
  }
  m_bg_radius = m_radius_picker + (m_radius_grid - m_radius_picker) * g;
  apply_ws_boxes (cur_boxes, false);

  const double p_thumbs = std::clamp (g * 1.65, 0.0, 1.0);
  m_thumbs_cur_opacity = m_thumbs_has_pills ? (1.0 - p_thumbs) : 0.0;
  m_thumbs_cur_scale = 1.0 - 0.5 * p_thumbs;
  m_thumbs_cur_ty = thumbs_grid_ty * p_thumbs;
  if (m_dcomp_thumbs_active && is_dcomp_wallpaper_active ()) {
    if (m_thumbs_cur_opacity > 0.01)
      sync_dcomp_thumbs_overlay (false);
    else
      m_dcomp_layer->clear_thumbs_overlay (false);
  } else if (m_thumbs != nullptr && m_thumbs_has_pills) {
    const bool vis = m_thumbs_cur_opacity > 0.01;
    if (gtk_widget_get_visible (m_thumbs) != (vis ? TRUE : FALSE))
      gtk_widget_set_visible (m_thumbs, vis ? TRUE : FALSE);
    if (vis) {
      overview_thumbs_set_transform (m_thumbs, m_thumbs_cur_scale,
                                     m_thumbs_cur_ty);
      if (std::fabs (gtk_widget_get_opacity (m_thumbs) -
                     m_thumbs_cur_opacity) > 0.005) {
        gtk_widget_set_opacity (m_thumbs, m_thumbs_cur_opacity);
      }
    }
    const BYTE want_mini =
        vis ? static_cast<BYTE> (std::lround (255.0 * m_thumbs_cur_opacity))
            : 0;
    if (m_mini_target_opacity != want_mini)
      set_mini_opacity (want_mini);
  }

  m_grid_cur_opacity = g;
  m_grid_cur_slide_y = kGridSlideOffsetPx * (1.0 - g);
  if (m_dcomp_app_grid_active && is_dcomp_wallpaper_active ()) {
    if (m_grid_cur_opacity > 0.01)
      sync_dcomp_app_grid_overlay (false);
    else
      m_dcomp_layer->clear_app_grid_overlay (false);
  } else if (m_app_grid_clip != nullptr) {
    if (m_grid_cur_opacity <= 0.01) {
      if (gtk_widget_get_visible (m_app_grid_clip))
        gtk_widget_set_visible (m_app_grid_clip, FALSE);
      if (std::fabs (gtk_widget_get_opacity (m_app_grid_clip) - 1.0) > 0.005)
        gtk_widget_set_opacity (m_app_grid_clip, 1.0);
    } else {
      if (!gtk_widget_get_visible (m_app_grid_clip))
        gtk_widget_set_visible (m_app_grid_clip, TRUE);
      // If cold fallback (live child visible without cached page-0 quad),
      // drive container opacity smoothly so first-time App Grid swipe fades 1:1.
      const bool live_cold =
          (m_app_grid != nullptr && gtk_widget_get_visible (m_app_grid));
      const double want_op =
          live_cold ? std::clamp (m_grid_cur_opacity, 0.0, 1.0) : 1.0;
      if (std::fabs (gtk_widget_get_opacity (m_app_grid_clip) - want_op) >
          0.005) {
        gtk_widget_set_opacity (m_app_grid_clip, want_op);
      }
      app_grid_clip_set_transition (m_app_grid_clip, true,
                                    std::clamp (m_grid_cur_opacity, 0.0, 1.0),
                                    m_grid_cur_slide_y);
    }
  }

  for (SlotEntry &s : m_slots) {
    RECT r = lerp_rect (s.picker_rect, s.grid_rect, g);
    BYTE op = static_cast<BYTE> (std::clamp (
        static_cast<int> (
            std::lround (255.0 + (static_cast<double> (s.grid_opacity) - 255.0) * g)),
        0, 255));
    apply_thumb_rect (s, r, op);
  }
  if (!m_cloaked_for_open &&
      (m_last_swipe_panel_t < 0.0 ||
       std::fabs (1.0 - m_last_swipe_panel_t) >= 0.005)) {
    m_last_swipe_panel_t = 1.0;
    winome_shell_panel_set_overview_progress_for_monitor (
        m_monitor != nullptr ? m_monitor : resolve_monitor (), 1.0);
  }
}

m_defer_dcomp_commit = prev_defer;
if (!m_defer_dcomp_commit && is_dcomp_wallpaper_active ())
  dcomp_wallpaper_commit_all ();
}

void OverviewView::stop_swipe_render_tick ()
{
if (m_swipe_render_source != 0) {
  if (m_window != nullptr)
    gtk_widget_remove_tick_callback (m_window, m_swipe_render_source);
  m_swipe_render_source = 0;
}
m_swipe_render_dirty = false;
m_swipe_v_smoother.reset ();
m_last_swipe_panel_t = -1.0;
m_swipe_h_smoother.reset ();
m_swipe_peek_smoother.reset ();
sync_anim_high_res_timer ();
}

void OverviewView::ensure_swipe_render_tick ()
{
m_swipe_render_dirty = true;
if (m_swipe_render_source == 0 && m_window != nullptr &&
    gtk_widget_get_visible (m_window)) {
  m_swipe_render_source = gtk_widget_add_tick_callback (
      m_window, swipe_render_tick_cb, this, nullptr);
  set_anim_high_res_timer (true);
}
}

gboolean OverviewView::swipe_render_tick (GtkWidget *widget, GdkFrameClock *clock)
{
(void)widget;
(void)clock;
const bool need_v = (m_swipe_v_active && m_swipe_v_engine.active ());
const bool need_h =
    (m_swipe_h_active && !m_swipe_h_app_grid && m_swipe_h_engine.active ());
const bool need_p = (m_swipe_peek_active && m_swipe_peek_engine.active ());
if (!need_v && !need_h && !need_p) {
  m_swipe_render_source = 0;
  m_swipe_render_dirty = false;
  sync_anim_high_res_timer ();
  return G_SOURCE_REMOVE;
}
if (!m_placed || !is_open ())
  return G_SOURCE_CONTINUE;
// While cloaked awaiting GTK4 Frame 0 paint, avoid competing DComp/DWM
// thumbnail commits on invisible frames; complete_open_uncloak() snaps
// directly to the live finger progress right before uncloaking.
if (m_cloaked_for_open)
  return G_SOURCE_CONTINUE;

const bool dirty_now = m_swipe_render_dirty;
m_swipe_render_dirty = false;
double vis = 0.0;

if (need_v) {
  if (m_swipe_v_smoother.step (m_swipe_v_engine.progress (), dirty_now, &vis))
    apply_vertical_overview_progress (vis);
} else if (need_h) {
  if (m_swipe_h_smoother.step (m_swipe_h_engine.visual_progress (0.18),
                               dirty_now, &vis)) {
    apply_workspace_scroll_pos (vis, false);
  }
} else if (need_p) {
  if (m_swipe_peek_smoother.step (m_swipe_peek_engine.progress (), dirty_now,
                                  &vis)) {
    apply_peek_swipe_progress (vis);
  }
}
return G_SOURCE_CONTINUE;
}

void OverviewView::cancel_peek_snap (bool finish_to_target)
{
const bool was_running = (m_peek_snap_source != 0);
if (m_peek_snap_source != 0) {
  if (m_window != nullptr)
    gtk_widget_remove_tick_callback (m_window, m_peek_snap_source);
  m_peek_snap_source = 0;
}
m_peek_snap_started = false;
m_peek_spring.reset ();
if (was_running && finish_to_target) {
  if (m_peek_snap_to_p >= 0.5) {
    apply_peek_swipe_progress (1.0);
    clear_peek_leaving ();
    m_peek_in_from_boxes.clear ();
    m_peek_in_to_boxes.clear ();
  } else {
    m_peek_monitor = m_swipe_peek_orig_monitor;
    m_peek_ws_index = m_swipe_peek_orig_ws;
    m_peek_in_from_boxes.clear ();
    m_peek_in_to_boxes.clear ();
    update_search_placeholder ();
    if (m_placed && is_open ())
      place_overview_locked (false, 0, nullptr, false, true);
    else
      clear_peek_leaving ();
  }
} else if (!m_swipe_peek_active) {
  m_peek_in_from_boxes.clear ();
  m_peek_in_to_boxes.clear ();
}
sync_anim_high_res_timer ();
}

void OverviewView::cancel_active_swipes ()
{
m_swipe_v_engine.reset ();
m_swipe_h_engine.reset ();
m_swipe_peek_engine.reset ();
m_swipe_v_active = false;
m_swipe_v_opening_scrub = false;
m_swipe_v_pending_end = false;
m_swipe_v_uncloak_spring = false;
m_swipe_v_grid_prepared = false;
m_swipe_h_active = false;
m_swipe_h_app_grid = false;
m_swipe_peek_active = false;
m_swipe_peek_building = false;
m_swipe_peek_step = 0;
m_swipe_from_hid = false;
stop_swipe_render_tick ();
cancel_peek_snap (false);
}

bool OverviewView::begin_vertical_swipe (bool is_touchpad, double distance_units, double initial_delta, double time_ms, bool allow_long_swipes)
{
if (m_search_mode || m_folder_dialog_open)
  return false;
if (m_swipe_h_active)
  end_horizontal_swipe (time_ms, true);
if (m_swipe_peek_active || m_peek_snap_source != 0 ||
    is_remote_peek_active ()) {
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
  if (is_open () && m_placed)
    place_overview_locked (false, 0, nullptr, false, true);
  else
    clear_peek_leaving ();
}

const bool already_open = (is_open () && m_placed);
double cur_p = 0.0;
double cancel_p = 0.0;
if (already_open) {
  if (m_anim.source != 0) {
    if (m_window != nullptr)
      gtk_widget_remove_tick_callback (m_window, m_anim.source);
    m_anim.source = 0;
    m_anim.started = false;
    m_anim_last_step_us = 0;
    sync_anim_high_res_timer ();
    if (m_anim.use_spring)
      cur_p = std::clamp (m_anim.spring_cur_p, 0.0, 2.0);
    else if (m_grid_cur_opacity > 0.02 || m_app_grid_mode)
      cur_p = 1.0 + std::clamp (m_grid_cur_opacity, 0.0, 1.0);
    else if (m_radius_picker > 0.1)
      cur_p = std::clamp (m_bg_radius / m_radius_picker, 0.0, 1.0);
    else
      cur_p = (m_target_state == ControlsState::HIDDEN) ? 0.0 : 1.0;
    m_anim.use_spring = false;
    m_anim.spring.reset ();
    cancel_p = std::round (cur_p);
  } else {
    cur_p = m_app_grid_mode ? 2.0 : 1.0;
    cancel_p = cur_p;
  }
  if (m_switch_source != 0)
    switch_finish (false);
  set_hover (-1, true, false);
  reset_drag_state (false);
  close_window_slot_context_menu ();
  if (m_dash != nullptr)
    overview_dash_close_menu (m_dash);
  if (m_app_grid != nullptr)
    app_grid_close_menu (m_app_grid);
}

const double min_dim = static_cast<double> (
    std::min (std::max (m_monitor_w, 640), std::max (m_monitor_h, 640)));
const double dist =
    (distance_units > 1e-4)
        ? distance_units
        : (is_touchpad ? swipe_const::kTouchpadBaseHeight
                       : std::clamp (min_dim * 0.32, 260.0, 460.0));
if (!m_swipe_v_engine.confirm_swipe (dist, {0.0, 1.0, 2.0}, cur_p, cancel_p,
                                     allow_long_swipes, time_ms, true)) {
  return false;
}
m_swipe_v_active = true;
m_swipe_v_is_touchpad = is_touchpad;
m_swipe_v_grid_prepared = (already_open && m_app_grid_mode);
m_swipe_v_pending_end = false;
m_swipe_v_smoother.reset ();

const double vscale =
    is_touchpad ? swipe_const::kTouchpadVelocityScaleY : 1.0;
if (std::fabs (initial_delta) > 1e-6)
  m_swipe_v_engine.update (time_ms, initial_delta, vscale);

if (already_open) {
  m_swipe_v_opening_scrub = false;
  if (g_live_wallpaper_owner == this &&
      winome::should_pause_live_wallpaper_for_animation (
          is_dcomp_wallpaper_active (), g_live_wallpaper_gpu_active)) {
    live_wallpaper_set_paused (true);
  }
  if (m_app_grid_mode)
    prepare_vertical_swipe_grid_layers ();
  m_swipe_v_smoother.snap (m_swipe_v_engine.progress ());
  apply_vertical_overview_progress (m_swipe_v_smoother.value ());
  ensure_swipe_render_tick ();
} else {
  m_swipe_v_opening_scrub = true;
  m_swipe_v_uncloak_spring = false;
  sync_overview_active_state (true);
  show_view (false, true);
  ensure_swipe_render_tick ();
}
return true;
}

void OverviewView::update_vertical_swipe (double delta_units, double time_ms)
{
if (!m_swipe_v_active || !m_swipe_v_engine.active ())
  return;
const double vscale =
    m_swipe_v_is_touchpad ? swipe_const::kTouchpadVelocityScaleY : 1.0;
m_swipe_v_engine.update (time_ms, delta_units, vscale);
if (m_placed && is_open ())
  ensure_swipe_render_tick ();
}

void OverviewView::end_vertical_swipe (double time_ms, bool cancelled)
{
if (!m_swipe_v_active)
  return;
const double start_p =
    m_swipe_v_smoother.initialized () ? m_swipe_v_smoother.value ()
                                      : m_swipe_v_engine.progress ();
stop_swipe_render_tick ();
const double vel_dist =
    m_swipe_v_is_touchpad
        ? (m_swipe_v_engine.distance () * swipe_const::kTouchpadVelocityScaleY)
        : m_swipe_v_engine.distance ();
const SwipeEndResult res = m_swipe_v_engine.end (
    time_ms, m_swipe_v_is_touchpad, cancelled, vel_dist);
m_swipe_v_active = false;
m_swipe_v_grid_prepared = false;
m_swipe_from_hid = false;
if (m_app_grid_clip != nullptr)
  gtk_widget_set_opacity (m_app_grid_clip, 1.0);
if (!res.valid) {
  m_swipe_v_opening_scrub = false;
  return;
}
const int snap = static_cast<int> (std::lround (res.end_progress));
ControlsState target = ControlsState::WINDOW_PICKER;
double target_p = 1.0;
if (snap <= 0) {
  target = ControlsState::HIDDEN;
  target_p = 0.0;
} else if (snap >= 2) {
  target = ControlsState::APP_GRID;
  target_p = 2.0;
}
const guint dur = std::clamp (res.duration_ms, 80u, 240u);

if (!m_placed && m_swipe_v_opening_scrub) {
  m_swipe_v_pending_end = true;
  m_swipe_v_pending_end_state = target;
  m_swipe_v_pending_end_dur = dur;
  return;
}
m_swipe_v_opening_scrub = false;
if (is_open () && m_placed) {
  const auto cloak_act = winome::resolve_swipe_end_cloak_action (
      m_cloaked_for_open, target == ControlsState::HIDDEN);
  if (cloak_act == winome::SwipeEndCloakAction::HideWhileCloaked) {
    // Cancelled back to HIDDEN before Frame 0 paint even revealed Overview:
    // hide immediately while still cloaked so an unpainted black surface can
    // never flash on screen.
    m_start_anim_on_uncloak = false;
    m_swipe_v_uncloak_spring = false;
    hide_view ();
    return;
  }
  if (cloak_act == winome::SwipeEndCloakAction::DeferUntilAfterPaint) {
    // Quick flick-up lifted before GTK4 Frame 0 paint completed: never
    // uncloak an unpainted black surface early. Arm the velocity-matched
    // spring settle to fire right inside complete_open_uncloak() once Frame 0
    // is painted.
    m_pending_open_state = target;
    m_start_anim_on_uncloak = true;
    m_swipe_v_uncloak_spring = true;
    m_swipe_v_uncloak_start_p = start_p;
    m_swipe_v_uncloak_vel = res.velocity_per_sec;
    m_swipe_v_uncloak_dur = dur;
    if (!m_uncloak_on_after_paint)
      arm_uncloak_after_paint ();
    return;
  }
  const AnimPolicy policy = current_overview_anim_policy ();
  start_state_transition (target, dur);
  if (policy.enabled && m_anim.source != 0 &&
      std::fabs (target_p - start_p) >= 0.008) {
    m_anim.use_spring = true;
    m_anim.spring_from_p = start_p;
    m_anim.spring_to_p = target_p;
    m_anim.spring_cur_p = start_p;
    m_anim_spring_max_t = policy.scale_spring_max_time_sec ();
    m_anim.spring.start (start_p, target_p, res.velocity_per_sec,
                         policy.scale_spring_omega (), true, 0.0, 2.0);
  }
}
}

bool OverviewView::begin_horizontal_swipe (bool is_touchpad, double distance_units, double initial_delta, double time_ms, bool for_app_grid)
{
if (!is_open () || !m_placed || m_target_state == ControlsState::HIDDEN ||
    m_search_mode) {
  return false;
}
if (m_folder_dialog_open && !(for_app_grid && m_app_grid_mode && m_app_grid != nullptr))
  return false;
if (m_swipe_v_active)
  end_vertical_swipe (time_ms, true);
if (m_swipe_peek_active)
  end_peek_swipe (time_ms, true);
if (m_peek_snap_source != 0)
  cancel_peek_snap (true);

if (for_app_grid && m_app_grid_mode && m_app_grid != nullptr) {
  if (app_grid_swipe_begin (m_app_grid, is_touchpad, distance_units, time_ms)) {
    m_swipe_h_active = true;
    m_swipe_h_is_touchpad = is_touchpad;
    m_swipe_h_app_grid = true;
    if (std::fabs (initial_delta) > 1e-6)
      app_grid_swipe_update (m_app_grid, initial_delta, time_ms);
    return true;
  }
  if (m_folder_dialog_open)
    return false;
}

const int ws_count = static_cast<int> (m_desktops.size ());
if (ws_count <= 1 || m_desktop_active < 0)
  return false;

const bool was_switching = (m_switch_source != 0);
const double cur_pos =
    was_switching ? m_switch_cur_pos
                  : static_cast<double> (std::max (m_desktop_active, 0));
switch_cancel ();
if (m_anim.source != 0) {
  if (m_window != nullptr)
    gtk_widget_remove_tick_callback (m_window, m_anim.source);
  m_anim.source = 0;
  m_anim.started = false;
  m_anim.use_spring = false;
  m_anim.spring.reset ();
  m_anim_last_step_us = 0;
  sync_anim_high_res_timer ();
}
set_hover (-1, true, false);
reset_drag_state (false);
if (g_live_wallpaper_owner == this &&
    winome::should_pause_live_wallpaper_for_animation (
        is_dcomp_wallpaper_active (), g_live_wallpaper_gpu_active)) {
  live_wallpaper_set_paused (true);
}

std::vector<double> snaps;
snaps.reserve (static_cast<size_t> (ws_count));
for (int i = 0; i < ws_count; ++i)
  snaps.push_back (static_cast<double> (i));

const double ws_w =
    std::max (static_cast<double> (m_ws_box.right - m_ws_box.left), 220.0);
const double dist =
    (distance_units > 1e-4)
        ? distance_units
        : (is_touchpad ? swipe_const::kTouchpadBaseWidth : ws_w * 0.65);
if (!m_swipe_h_engine.confirm_swipe (dist, std::move (snaps), cur_pos,
                                     static_cast<double> (m_desktop_active),
                                     false, time_ms)) {
  return false;
}
m_swipe_h_active = true;
m_swipe_h_is_touchpad = is_touchpad;
m_swipe_h_app_grid = false;
m_swipe_h_smoother.reset ();

const double vscale =
    is_touchpad ? swipe_const::kTouchpadVelocityScaleX : 1.0;
if (std::fabs (initial_delta) > 1e-6)
  m_swipe_h_engine.update (time_ms, initial_delta, vscale);
m_swipe_h_smoother.snap (m_swipe_h_engine.visual_progress (0.18));
apply_workspace_scroll_pos (m_swipe_h_smoother.value (), false);
ensure_swipe_render_tick ();
return true;
}

void OverviewView::update_horizontal_swipe (double delta_units, double time_ms)
{
if (!m_swipe_h_active)
  return;
if (m_swipe_h_app_grid) {
  if (m_app_grid != nullptr)
    app_grid_swipe_update (m_app_grid, delta_units, time_ms);
  return;
}
if (!m_swipe_h_engine.active ())
  return;
const double vscale =
    m_swipe_h_is_touchpad ? swipe_const::kTouchpadVelocityScaleX : 1.0;
m_swipe_h_engine.update (time_ms, delta_units, vscale);
ensure_swipe_render_tick ();
}

void OverviewView::end_horizontal_swipe (double time_ms, bool cancelled)
{
if (!m_swipe_h_active)
  return;
stop_swipe_render_tick ();
if (m_swipe_h_app_grid) {
  m_swipe_h_active = false;
  m_swipe_h_app_grid = false;
  m_swipe_from_hid = false;
  if (m_app_grid != nullptr)
    app_grid_swipe_end (m_app_grid, time_ms, cancelled);
  return;
}
const double vel_dist =
    m_swipe_h_is_touchpad
        ? (m_swipe_h_engine.distance () * swipe_const::kTouchpadVelocityScaleX)
        : m_swipe_h_engine.distance ();
const SwipeEndResult res = m_swipe_h_engine.end (
    time_ms, m_swipe_h_is_touchpad, cancelled, vel_dist);
m_swipe_h_active = false;
m_swipe_from_hid = false;
if (!res.valid)
  return;

const int ws_count = std::max (static_cast<int> (m_desktops.size ()), 1);
const int target = std::clamp (static_cast<int> (std::lround (res.end_progress)),
                               0, ws_count - 1);
const AnimPolicy policy = current_overview_anim_policy ();
const guint dur = std::clamp (res.duration_ms, 80u, 240u);
const double start_pos = m_switch_cur_pos;
if (target != m_desktop_active) {
  switch_workspace_from_user (target, dur, start_pos);
  if (policy.enabled && m_switch_source != 0) {
    m_switch_use_spring = true;
    m_switch_spring_max_t = policy.scale_spring_max_time_sec ();
    m_switch_spring.start (start_pos, static_cast<double> (target),
                           res.velocity_per_sec,
                           policy.scale_spring_omega (), false);
  }
} else if (policy.enabled &&
           std::fabs (start_pos - static_cast<double> (target)) > 0.002) {
  // Smooth velocity-matched spring rubberband / cancel snapback.
  m_switch_from = start_pos;
  m_switch_to = static_cast<double> (target);
  m_switch_duration_ms = policy.scale_duration_ms (dur);
  m_switch_width = m_ws_box.right - m_ws_box.left;
  m_switch_started = false;
  m_switch_start_us = g_get_monotonic_time ();
  m_switch_use_spring = true;
  m_switch_spring_max_t = policy.scale_spring_max_time_sec ();
  m_switch_spring.start (start_pos, static_cast<double> (target),
                         res.velocity_per_sec,
                         policy.scale_spring_omega (), false);
  m_switch_source =
      gtk_widget_add_tick_callback (m_window, switch_tick_cb, this, nullptr);
  set_anim_high_res_timer (true);
} else {
  apply_workspace_scroll_pos (static_cast<double> (target), false);
  m_last_thumbs_indicator_pos = -1.0;
  if (m_thumbs != nullptr)
    overview_thumbs_set_indicator_value (m_thumbs, -1.0);
}
}

void OverviewView::apply_peek_swipe_progress (double raw_p)
{
if (!m_placed || m_window == nullptr)
  return;
const double p = std::clamp (raw_p, 0.0, 1.0);
m_swipe_peek_cur_p = p;

if (!m_ws_peek_out_from.empty () &&
    m_ws_peek_out_from.size () == m_ws_peek_out_to.size ()) {
  m_ws_peek_out_cur.resize (m_ws_peek_out_from.size ());
  for (size_t oi = 0; oi < m_ws_peek_out_from.size (); ++oi) {
    m_ws_peek_out_cur[oi] =
        lerp_rect (m_ws_peek_out_from[oi], m_ws_peek_out_to[oi], p);
  }
}

if (!m_peek_in_from_boxes.empty () &&
    m_peek_in_from_boxes.size () == m_peek_in_to_boxes.size ()) {
  static thread_local std::vector<RECT> cur_boxes;
  cur_boxes.resize (m_peek_in_from_boxes.size ());
  for (size_t i = 0; i < m_peek_in_from_boxes.size (); ++i)
    cur_boxes[i] = lerp_rect (m_peek_in_from_boxes[i], m_peek_in_to_boxes[i], p);
  apply_ws_boxes (cur_boxes, false);
}

for (SlotEntry &ls : m_peek_leaving) {
  const double op_d =
      static_cast<double> (ls.anim_from_opacity) * (1.0 - p * 0.65);
  const BYTE op = static_cast<BYTE> (
      std::clamp (static_cast<int> (std::lround (op_d)), 0, 255));
  apply_thumb_rect (ls, lerp_rect (ls.anim_from, ls.anim_to, p), op);
}
for (SlotEntry &s : m_slots) {
  apply_thumb_rect (s, lerp_rect (s.anim_from, s.anim_to, p), 255);
}
}

gboolean OverviewView::peek_snap_tick (GtkWidget *widget, GdkFrameClock *clock)
{
(void)widget;
const gint64 now = gdk_frame_clock_get_frame_time (clock);
const bool first_frame = !m_peek_snap_started;
if (first_frame) {
  m_peek_snap_started = true;
  m_peek_snap_start_us = now - 8000;
}
double p = m_peek_snap_to_p;
bool done = false;
if (m_peek_spring.active ()) {
  const double t_sec = std::max (0.0, (now - m_peek_snap_start_us) / 1000000.0);
  if (!first_frame &&
      (t_sec >= m_peek_spring_max_t || m_peek_spring.is_settled (t_sec))) {
    p = m_peek_snap_to_p;
    done = true;
  } else {
    p = m_peek_spring.sample (t_sec);
  }
} else if (m_peek_snap_duration_ms == 0u) {
  p = m_peek_snap_to_p;
  done = true;
} else {
  const double dur_ms =
      static_cast<double> (std::max (m_peek_snap_duration_ms, 1u));
  double t = (now - m_peek_snap_start_us) / 1000.0 / dur_ms;
  if (t < 0.0)
    t = 0.0;
  if (t >= 1.0) {
    t = 1.0;
    done = true;
  }
  const double e = ease_out_cubic (t);
  p = m_peek_snap_from_p + (m_peek_snap_to_p - m_peek_snap_from_p) * e;
}
apply_peek_swipe_progress (p);

if (done) {
  m_peek_snap_source = 0;
  m_peek_snap_started = false;
  m_peek_spring.reset ();
  const bool committed = (m_peek_snap_to_p >= 0.5);
  if (committed) {
    apply_peek_swipe_progress (1.0);
    clear_peek_leaving ();
    m_peek_in_from_boxes.clear ();
    m_peek_in_to_boxes.clear ();
    if (!m_app_grid_mode && !m_search_mode)
      set_hover (slot_at_cursor ());
  } else {
    m_peek_monitor = m_swipe_peek_orig_monitor;
    m_peek_ws_index = m_swipe_peek_orig_ws;
    m_peek_in_from_boxes.clear ();
    m_peek_in_to_boxes.clear ();
    update_search_placeholder ();
    if (m_placed && is_open ())
      place_overview_locked (false, 0, nullptr, false, true);
    else
      clear_peek_leaving ();
  }
  sync_anim_high_res_timer ();
  return G_SOURCE_REMOVE;
}
return G_SOURCE_CONTINUE;
}

bool OverviewView::begin_peek_swipe (int step, double initial_delta_px, double time_ms)
{
if (step == 0 || !is_open () || !m_placed || m_app_grid_mode ||
    m_search_mode || m_folder_dialog_open || m_drag_active ||
    m_target_state == ControlsState::HIDDEN) {
  return false;
}
if (m_swipe_v_active)
  end_vertical_swipe (time_ms, true);
if (m_swipe_peek_active)
  end_peek_swipe (time_ms, true);
// Seamless mid-flight re-grab: if a peek settle spring is currently running
// along the same monitor pair (forward or reverse), grab it live at
// m_swipe_peek_cur_p with ZERO hard snap and ZERO rebuild_now() stutter!
if (m_peek_snap_source != 0 && !m_peek_in_from_boxes.empty () &&
    m_peek_in_from_boxes.size () == m_peek_in_to_boxes.size () &&
    (step == m_swipe_peek_step || step == -m_swipe_peek_step)) {
  if (m_window != nullptr)
    gtk_widget_remove_tick_callback (m_window, m_peek_snap_source);
  m_peek_snap_source = 0;
  m_peek_snap_started = false;
  m_peek_spring.reset ();
  const double dist_h = std::max (
      static_cast<double> (m_bg_full.bottom - m_bg_full.top) * 0.50, 260.0);
  const double cur_p = std::clamp (m_swipe_peek_cur_p, 0.0, 1.0);
  const double cancel_p = (m_peek_snap_to_p >= 0.5) ? 1.0 : 0.0;
  if (m_swipe_peek_engine.confirm_swipe (dist_h, {0.0, 1.0}, cur_p, cancel_p,
                                         false, time_ms)) {
    m_swipe_peek_active = true;
    m_swipe_peek_smoother.reset ();
    const double signed_init =
        (step == m_swipe_peek_step) ? initial_delta_px : -initial_delta_px;
    if (std::fabs (signed_init) > 1e-4)
      m_swipe_peek_engine.update (time_ms, signed_init, 1.0);
    m_swipe_peek_smoother.snap (m_swipe_peek_engine.progress ());
    apply_peek_swipe_progress (m_swipe_peek_smoother.value ());
    ensure_swipe_render_tick ();
    return true;
  }
}
if (m_peek_snap_source != 0)
  cancel_peek_snap (true);
if (m_swipe_h_active)
  end_horizontal_swipe (time_ms, true);
if (m_switch_source != 0)
  switch_finish (false);
if (m_anim.source != 0 && m_target_state != ControlsState::HIDDEN) {
  if (m_window != nullptr)
    gtk_widget_remove_tick_callback (m_window, m_anim.source);
  m_anim.source = 0;
  m_anim.started = false;
  m_anim.use_spring = false;
  m_anim.spring.reset ();
  m_anim_last_step_us = 0;
  sync_anim_high_res_timer ();
}
set_hover (-1, true, false);
reset_drag_state (false);
close_window_slot_context_menu ();
if (g_live_wallpaper_owner == this &&
    winome::should_pause_live_wallpaper_for_animation (
        is_dcomp_wallpaper_active (), g_live_wallpaper_gpu_active)) {
  live_wallpaper_set_paused (true);
}

const auto monitors = enumerate_monitors ();
if (monitors.size () <= 1)
  return false;
const HMONITOR self_mon = resolve_monitor ();
const HMONITOR cur_mon =
    is_remote_peek_active () ? m_peek_monitor : self_mon;
std::vector<FlickMonitorCandidate> cands;
cands.reserve (monitors.size ());
for (const auto &mi : monitors) {
  if (mi.hmonitor != nullptr)
    cands.push_back (FlickMonitorCandidate{mi.hmonitor, mi.monitor_rect});
}
const HMONITOR next_mon =
    winome::resolve_clamped_monitor_peek_target (cands, cur_mon, step);
if (next_mon == nullptr || next_mon == cur_mon)
  return false;

MONITORINFO pmi{};
MONITORINFO nmi{};
pmi.cbSize = sizeof (pmi);
nmi.cbSize = sizeof (nmi);
if (cur_mon == nullptr || !GetMonitorInfoW (cur_mon, &pmi) ||
    !GetMonitorInfoW (next_mon, &nmi)) {
  return false;
}

m_swipe_peek_orig_monitor = m_peek_monitor;
m_swipe_peek_orig_ws = m_peek_ws_index;
m_swipe_peek_step = (step > 0) ? 1 : -1;
m_swipe_peek_cur_p = 0.0;

m_pending_peek_slide_dir =
    winome::resolve_monitor_peek_slide_dir (pmi.rcMonitor, nmi.rcMonitor);
m_peek_out_monitor = cur_mon;
m_peek_out_mon_rect = pmi.rcMonitor;
m_peek_out_live_dwm_target =
    is_remote_peek_active () ? m_peek_live_dwm_target : m_live_dwm_target;
m_peek_out_panel_height =
    (is_remote_peek_active () && m_peek_panel_height > 0)
        ? m_peek_panel_height
        : m_panel_height;
m_peek_out_desktop_guids.clear ();
m_peek_out_desktop_guids.reserve (m_desktops.size ());
for (const auto &dt : m_desktops)
  m_peek_out_desktop_guids.push_back (dt.id);

if (next_mon == self_mon) {
  m_peek_monitor = nullptr;
  m_peek_ws_index = 0;
} else {
  m_peek_monitor = next_mon;
  m_peek_ws_index = std::max (0, ws::active_for_monitor (m_peek_monitor));
}
update_search_placeholder ();

m_swipe_peek_building = true;
// Batch place_overview_locked + initial apply_peek_swipe_progress into ONE
// atomic DirectComposition Commit() so outgoing & incoming monitor cards
// never commit half-built (eliminating 1-frame black flashes on peek start).
const bool prev_defer_peek = m_defer_dcomp_commit;
m_defer_dcomp_commit = true;
// Call place_overview_locked directly so an in-flight relayout/open flag can
// never cause rebuild_now() to silently defer and drop the peek swipe.
place_overview_locked (false, 0);
m_swipe_peek_building = false;

const double dist_h = std::max (
    static_cast<double> (m_bg_full.bottom - m_bg_full.top) * 0.50, 260.0);
if (!m_swipe_peek_engine.confirm_swipe (dist_h, {0.0, 1.0}, 0.0, 0.0, false,
                                        time_ms)) {
  m_defer_dcomp_commit = prev_defer_peek;
  if (!m_defer_dcomp_commit && is_dcomp_wallpaper_active ())
    dcomp_wallpaper_commit_all ();
  return false;
}
m_swipe_peek_active = true;
m_swipe_peek_smoother.reset ();
if (initial_delta_px > 1e-4)
  m_swipe_peek_engine.update (time_ms, initial_delta_px, 1.0);
m_swipe_peek_smoother.snap (m_swipe_peek_engine.progress ());
apply_peek_swipe_progress (m_swipe_peek_smoother.value ());
m_defer_dcomp_commit = prev_defer_peek;
if (!m_defer_dcomp_commit && is_dcomp_wallpaper_active ())
  dcomp_wallpaper_commit_all ();
ensure_swipe_render_tick ();
return true;
}

void OverviewView::update_peek_swipe (double dy_px, double time_ms)
{
if (!m_swipe_peek_active || !m_swipe_peek_engine.active ())
  return;
const double directed = (m_swipe_peek_step > 0) ? -dy_px : dy_px;
m_swipe_peek_engine.update (time_ms, directed, 1.0);
ensure_swipe_render_tick ();
}

void OverviewView::end_peek_swipe (double time_ms, bool cancelled)
{
if (!m_swipe_peek_active)
  return;
stop_swipe_render_tick ();
const SwipeEndResult res = m_swipe_peek_engine.end (
    time_ms, false, cancelled, m_swipe_peek_engine.distance ());
m_swipe_peek_active = false;
m_swipe_from_hid = false;

const AnimPolicy policy = current_overview_anim_policy ();
const double target_p =
    (res.valid && std::lround (res.end_progress) >= 1) ? 1.0 : 0.0;
const guint dur = policy.scale_duration_ms (std::clamp (res.duration_ms, 80u, 240u));
if (!policy.enabled || m_window == nullptr ||
    std::fabs (m_swipe_peek_cur_p - target_p) < 0.005) {
  m_peek_snap_to_p = target_p;
  if (target_p >= 0.5) {
    apply_peek_swipe_progress (1.0);
    clear_peek_leaving ();
    m_peek_in_from_boxes.clear ();
    m_peek_in_to_boxes.clear ();
  } else {
    m_peek_monitor = m_swipe_peek_orig_monitor;
    m_peek_ws_index = m_swipe_peek_orig_ws;
    m_peek_in_from_boxes.clear ();
    m_peek_in_to_boxes.clear ();
    update_search_placeholder ();
    if (m_placed && is_open ())
      place_overview_locked (false, 0, nullptr, false, true);
    else
      clear_peek_leaving ();
  }
  return;
}
m_peek_snap_from_p = m_swipe_peek_cur_p;
m_peek_snap_to_p = target_p;
m_peek_snap_duration_ms = dur;
m_peek_snap_started = false;
m_peek_snap_start_us = g_get_monotonic_time ();
m_peek_spring_max_t = policy.scale_spring_max_time_sec ();
m_peek_spring.start (m_swipe_peek_cur_p, target_p, res.velocity_per_sec,
                     policy.scale_spring_omega (), true, 0.0, 1.0);
m_peek_snap_source =
    gtk_widget_add_tick_callback (m_window, peek_snap_tick_cb, this, nullptr);
set_anim_high_res_timer (true);
}

gboolean OverviewView::switch_tick (GtkWidget *widget, GdkFrameClock *clock, gpointer user_data)
{
(void)widget;
(void)user_data;
flush_pending_dwm_frame ();
ensure_after_paint_hook (clock);
const gint64 now = gdk_frame_clock_get_frame_time (clock);
const bool first_frame = !m_switch_started;
if (first_frame) {
  m_switch_started = true;
  m_switch_start_us = now - 8000;
}
double scroll_pos = m_switch_to;
bool done = false;
if (m_switch_use_spring && m_switch_spring.active ()) {
  const double t_sec = std::max (0.0, (now - m_switch_start_us) / 1000000.0);
  if (!first_frame &&
      (t_sec >= m_switch_spring_max_t || m_switch_spring.is_settled (t_sec))) {
    scroll_pos = m_switch_to;
    done = true;
  } else {
    scroll_pos = m_switch_spring.sample (t_sec);
  }
} else if (m_switch_duration_ms == 0u) {
  scroll_pos = m_switch_to;
  done = true;
} else {
  const double dur_ms = static_cast<double> (std::max (m_switch_duration_ms, 1u));
  double t = (now - m_switch_start_us) / 1000.0 / dur_ms;
  if (t < 0.0)
    t = 0.0;
  if (t >= 1.0) {
    t = 1.0;
    done = true;
  }
  const double e = ease_out_cubic (t);
  scroll_pos = m_switch_from + (m_switch_to - m_switch_from) * e;
}

// WorkspacesView._scrollToActive + _updateWorkspacesState:
// Continuous scroll adjustment position slides the entire horizontal
// workspace strip while smoothly interpolating each workspace's scale
// between WORKSPACE_INACTIVE_SCALE (0.94) and 1.0.
apply_workspace_scroll_pos (scroll_pos, !done);

if (done) {
  clear_pending_dwm_frame ();
  m_switch_duration_ms = kSwitchMs;
  m_switch_use_spring = false;
  m_switch_spring.reset ();
  switch_finish (true);
  return G_SOURCE_REMOVE;
}
return G_SOURCE_CONTINUE;
}

void OverviewView::refresh_dash_in_place (void)
{
if (m_dash == nullptr || m_window == nullptr || m_root == nullptr ||
    g_panel_hwnd == nullptr || !gtk_widget_get_visible (m_window) ||
    !m_placed || m_target_state == ControlsState::HIDDEN) {
  return;
}
HMONITOR monitor = resolve_monitor ();
const OverviewMonitorRole role = resolve_monitor_overview_role (
    ws::effective_mode (), monitor_manager_is_shell_primary (monitor));
if (role.show_dash != m_show_dash) {
  rebuild_now ();
  return;
}
if (!m_show_dash) {
  if (m_dash_scale_bin != nullptr)
    gtk_widget_set_visible (m_dash_scale_bin, FALSE);
  gtk_widget_set_visible (m_dash, FALSE);
  return;
}
MONITORINFO mi{};
mi.cbSize = sizeof (mi);
if (!GetMonitorInfoW (monitor, &mi))
  return;
int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
int mw = mi.rcMonitor.right - mi.rcMonitor.left;
int mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
int wa_h = std::max (mh - m_panel_height, 1);
int dash_max = (int)(wa_h * kDashMaxHeightRatio + 0.5);
const double dash_resid =
    m_dash_scale_bin != nullptr
        ? winome_ui_scale_bin_sync_for_monitor (m_dash_scale_bin, monitor)
        : 1.0;
const int dash_max_css = std::max (
    1, static_cast<int> (std::lround (dash_max / (scale * dash_resid))));
overview_dash_repopulate (m_dash, monitor, dash_max_css,
                          m_desktop_active);
int dash_w = static_cast<int> (
                 std::lround (overview_dash_get_width (m_dash) * dash_resid)) *
             scale;
int dash_h = std::min (
    static_cast<int> (
        std::lround (overview_dash_get_height (m_dash) * dash_resid)) *
        scale,
    dash_max);
m_dash_top = wa_h - dash_h;
GtkWidget *dash_host =
    m_dash_scale_bin != nullptr ? m_dash_scale_bin : m_dash;
gtk_fixed_move (GTK_FIXED (m_root), dash_host, (mw - dash_w) / 2 / scale,
                m_dash_top / scale);
if (m_dash_scale_bin != nullptr)
  gtk_widget_set_visible (m_dash_scale_bin, TRUE);
gtk_widget_set_visible (m_dash, TRUE);
}

HMONITOR OverviewView::panel_scroll_target_monitor (void) const
{
if (ws::effective_mode () == ws::MultiMonitorWorkspaceMode::Span &&
    !has_multiple_open_views ()) {
  return nullptr;
}
return resolve_monitor ();
}

void OverviewView::cancel_post_switch_prune (void)
{
if (m_post_switch_prune_timer != 0) {
  g_source_remove (m_post_switch_prune_timer);
  m_post_switch_prune_timer = 0;
}
}

void OverviewView::schedule_post_switch_dynamic_prune (guint delay_ms)
{
cancel_post_switch_prune ();
m_post_switch_prune_timer =
    g_timeout_add (delay_ms, post_switch_prune_static_cb, this);
}

void OverviewView::run_post_switch_dynamic_prune (void)
{
if (!is_open () || !overview_active () || !m_placed ||
    m_target_state == ControlsState::HIDDEN || m_drag_active ||
    is_remote_peek_active () || is_any_swipe_active ()) {
  return;
}
if (m_ws_commit_timer != 0 || m_switch_source != 0 || m_anim.source != 0) {
  schedule_post_switch_dynamic_prune (120);
  return;
}
const ws::MultiMonitorWorkspaceMode mode = ws::effective_mode ();
HMONITOR mon = resolve_monitor ();
if (mode == ws::MultiMonitorWorkspaceMode::Independent) {
  g_suppress_ws_change_rebuild = true;
  const bool changed = ws::sync_dynamic_workspaces (mon);
  g_suppress_ws_change_rebuild = false;
  if (changed) {
    rebuild_now ();
    start_workspace_wallpapers_refresh_async (false, true);
  }
  return;
}
if (mode == ws::MultiMonitorWorkspaceMode::PrimaryOnly &&
    mon != monitor_manager_primary_monitor ()) {
  return;
}
if (m_desktops.size () <= 2 || m_desktop_active < 0)
  return;
std::vector<int> counts (m_desktops.size (), 0);
for (const auto &up : g_views) {
  if (!up || !up->is_open () || up->is_remote_peek_active ())
    continue;
  for (const SlotEntry &s : up->m_slots) {
    if (s.desktop_index >= 0 &&
        s.desktop_index < static_cast<int> (counts.size ())) {
      ++counts[static_cast<size_t> (s.desktop_index)];
    }
  }
}
const DynamicWorkspacePlan plan =
    compute_dynamic_workspace_plan (counts, m_desktop_active);
if (!plan.remove_indices.empty () || plan.append_count > 0) {
  g_suppress_ws_change_rebuild = true;
  overview_refresh_all_open ();
  g_suppress_ws_change_rebuild = false;
  start_workspace_wallpapers_refresh_async (false, true);
}
}

void OverviewView::cancel_ws_commit (void)
{
if (m_ws_commit_timer != 0) {
  g_source_remove (m_ws_commit_timer);
  m_ws_commit_timer = 0;
}
m_ws_commit_target = -1;
}

void OverviewView::flush_pending_ws_commit (bool synchronous, HWND promote_hwnd)
{
if (m_ws_commit_timer != 0) {
  g_source_remove (m_ws_commit_timer);
  m_ws_commit_timer = 0;
}
const int target = m_ws_commit_target;
m_ws_commit_target = -1;
if (target < 0)
  return;
HMONITOR mon = resolve_monitor ();
const bool ok = (synchronous || promote_hwnd != nullptr)
                    ? ws::switch_to (mon, target, promote_hwnd)
                    : ws::switch_to_async (mon, target);
if (ok && ws::effective_mode () != ws::MultiMonitorWorkspaceMode::Independent) {
  ensure_overview_visible_on_active_desktop (target);
  schedule_vd_cloak_guard (60);
  if (ws::effective_mode () == ws::MultiMonitorWorkspaceMode::Span) {
    for (auto &up : g_views) {
      if (up && up.get () != this && up->is_open ()) {
        up->ensure_overview_visible_on_active_desktop (target);
        up->schedule_vd_cloak_guard (60);
      }
    }
  }
}
}

void OverviewView::schedule_ws_commit (int target, guint delay_ms)
{
m_ws_commit_target = target;
m_ws_commit_burst_until_us = g_get_monotonic_time () + 550000;
if (m_ws_commit_timer != 0)
  g_source_remove (m_ws_commit_timer);
m_ws_commit_timer = g_timeout_add (delay_ms, ws_commit_static_cb, this);
}

void OverviewView::apply_pending_open_ws_delta_if_any (void)
{
if (m_pending_open_ws_delta == 0)
  return;
const int delta = m_pending_open_ws_delta;
m_pending_open_ws_delta = 0;
const int count = static_cast<int> (m_desktops.size ());
if (count <= 1 || m_desktop_active < 0)
  return;
const int target = std::clamp (m_desktop_active + delta, 0, count - 1);
if (target != m_desktop_active)
  switch_workspace_from_user (target);
}

bool OverviewView::switch_workspace_from_user (int target, guint duration_ms, double custom_from_pos)
{
const int count = static_cast<int> (m_desktops.size ());
if (target < 0 || target >= count || target == m_desktop_active)
  return false;
if (is_remote_peek_active ()) {
  // Temporary preview only: slide between the remote monitor's workspaces
  // inside this Overview without actually switching the remote monitor.
  m_peek_ws_index = target;
  switch_workspace_animated (target, true, count, duration_ms,
                             custom_from_pos);
  return true;
}
// Drive Overview's visual transition IMMEDIATELY (0ms lag, zero synchronous
// Explorer COM roundtrips on the GTK main thread) and coalesce rapid OS
// desktop switches onto a 45ms latest-target-wins async commit (flushed
// immediately if Overview starts closing).
// Defer dynamic empty-workspace pruning while the 250ms scroll animation is
// running so scrolling off empty workspace 1 -> workspace 2 never removes 1
// mid-slide and shifts indices out from under the user (Item 33).
ws::set_defer_dynamic_prune (true);
cancel_post_switch_prune ();
switch_workspace_animated (target, true, count, duration_ms, custom_from_pos);
if (ws::effective_mode () == ws::MultiMonitorWorkspaceMode::Span) {
  sync_sibling_views_workspace_switch (this, target, count);
}
schedule_ws_commit (target, 45);
return true;
}

void OverviewView::switch_workspace_animated (int to, bool is_internal, int known_desktop_count, guint duration_ms, double custom_from_pos)
{
if (m_window == nullptr || !gtk_widget_get_visible (m_window) ||
    !m_placed || m_target_state == ControlsState::HIDDEN) {
  return;
}
if (to < 0 || to == m_desktop_active)
  return;

// Validate against live virtual desktop count (reusing known_desktop_count
// from user switches, Span sibling broadcasts, or external callbacks to
// avoid redundant synchronous COM roundtrips on the GTK main thread).
int fresh_count = known_desktop_count;
if (fresh_count <= 0) {
  HMONITOR mon = resolve_monitor ();
  fresh_count = static_cast<int> (ws::desktops_for_monitor (mon).size ());
}
if (fresh_count <= 0 || to >= fresh_count)
  return;

if (fresh_count != static_cast<int> (m_desktops.size ())) {
  if (m_anim.source != 0) {
    m_pending_desktop_sync = true;
    m_pending_desktop_target = to;
    return;
  }
  place_overview_locked (false, 0);
  return;
}

const int prev_active = m_desktop_active;
const int ws_count = std::max (static_cast<int> (m_desktops.size ()), 1);
const int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
m_desktop_active = to;
m_thumbs_zorder_dirty = true;
m_ws_picker_boxes.resize (static_cast<size_t> (ws_count));
m_ws_full_boxes.resize (static_cast<size_t> (ws_count));
m_ws_grid_boxes.resize (static_cast<size_t> (ws_count));
for (int d = 0; d < ws_count; ++d) {
  m_ws_picker_boxes[static_cast<size_t> (d)] =
      picker_box_for_desktop (d, static_cast<double> (to), m_bg_picker,
                              m_monitor_w, scale);
  m_ws_full_boxes[static_cast<size_t> (d)] =
      full_box_for_desktop (d, to, m_bg_full, m_bg_picker, m_monitor_w,
                            scale);
  m_ws_grid_boxes[static_cast<size_t> (d)] =
      grid_box_for_desktop (d, ws_count, static_cast<double> (to), m_bg_grid,
                            m_monitor_w, scale);
}
for (SlotEntry &s : m_slots) {
  int d = std::clamp (s.desktop_index, 0, ws_count - 1);
  const RECT &ws_picker_d = m_ws_picker_boxes[static_cast<size_t> (d)];
  const RECT &ws_full_d = m_ws_full_boxes[static_cast<size_t> (d)];
  const RECT &ws_grid_d = m_ws_grid_boxes[static_cast<size_t> (d)];
  s.picker_rect = (d == to)
                      ? s.canonical_picker_rect
                      : remap_rect_between_boxes (
                            s.canonical_picker_rect, m_bg_picker, ws_picker_d);
  s.grid_rect = remap_rect_between_boxes (s.canonical_grid_rect, m_bg_grid,
                                          ws_grid_d);
  s.rect = m_app_grid_mode ? s.grid_rect : s.picker_rect;
  // Keep HIDDEN close-animation endpoints aligned with the newly active
  // workspace so exiting Overview zooms into workspace `to` while sliding
  // neighboring workspaces' windows off-screen with their workspace boxes.
  s.minimized = (d == to) && s.minimized_any;
  if (s.minimized) {
    s.start = compute_minimized_corner_rect (ws_full_d);
  } else {
    s.start = (d == to)
                  ? s.canonical_start
                  : remap_rect_between_boxes (s.canonical_start, m_bg_full,
                                              ws_full_d);
  }
}

if (m_thumbs != nullptr && m_thumbs_has_pills) {
  invalidate_thumbs_gpu_snapshot ();
  overview_thumbs_set_active (m_thumbs, m_desktop_active);
  if (m_live_dwm_target.active && !m_mini_slots.empty ())
    sync_mini_previews_visibility (m_mini_target_opacity);
}

const gint64 now_us = g_get_monotonic_time ();
if (is_internal) {
  m_last_internal_switch_us = now_us;
  m_last_internal_switch_from = prev_active;
  m_last_internal_switch_to = to;
} else {
  m_last_internal_switch_us = 0;
  m_last_internal_switch_from = -1;
  m_last_internal_switch_to = -1;
}

// If the Overview open (or picker<->grid) animation is currently in flight,
// retarget it LIVE from its current interpolated geometry straight onto the
// new workspace instead of freezing for up to 250ms waiting for settle!
if (m_anim.source != 0) {
  set_hover (-1, true);
  reset_drag_state (false);
  // Clear any in-flight vertical remote-peek outgoing cards/thumbnails before
  // resetting m_anim.start_us so they never snap back to t=0 at full opacity.
  clear_peek_leaving ();
  m_anim.from_state = m_target_state;
  m_anim.bg_from = m_bg_cur;
  m_ws_anim_from_boxes =
      (m_ws_cur_boxes.size () == static_cast<size_t> (ws_count))
          ? m_ws_cur_boxes
          : m_ws_picker_boxes;
  m_ws_anim_to_boxes =
      (m_target_state == ControlsState::APP_GRID) ? m_ws_grid_boxes
                                                  : m_ws_picker_boxes;
  m_anim.radius_from = m_bg_radius;
  m_anim.thumbs_from = m_thumbs_cur_opacity;
  m_anim.thumbs_scale_from = m_thumbs_cur_scale;
  m_anim.thumbs_ty_from = m_thumbs_cur_ty;
  m_anim.grid_opacity_from = m_grid_cur_opacity;
  m_anim.grid_slide_from = m_grid_cur_slide_y;
  for (SlotEntry &s : m_slots) {
    s.anim_from = s.current;
    s.anim_from_opacity = s.current_opacity;
    if (m_target_state == ControlsState::APP_GRID) {
      s.anim_to = s.grid_rect;
      s.anim_to_opacity = s.grid_opacity;
    } else {
      s.anim_to = s.picker_rect;
      s.anim_to_opacity = 255;
    }
  }
  m_anim.duration_ms = kSwitchMs;
  m_anim.started = false;
  m_anim.use_spring = false;
  m_anim.spring.reset ();
  m_anim.start_us = now_us;
  m_anim_includes_ws_switch = true;
  // Open animation has now been extended by a user-initiated workspace
  // switch; do not misreport the combined duration as a slow_open.
  m_open_perf_pending = false;
  mark_ws_switch_settled_for_live_watch ();
  m_last_thumbs_indicator_pos = -1.0;
  if (m_thumbs != nullptr)
    overview_thumbs_set_indicator_value (m_thumbs, -1.0);
  if (!is_remote_peek_active ()) {
    winome_shell_panel_set_workspace_scroll_for_monitor (
        panel_scroll_target_monitor (), ws_count, static_cast<double> (to));
  }
  g_print ("[ov] mon=%p workspace switch %d -> %d (live-retarget%s)\n",
           static_cast<void *> (m_monitor), prev_active, to,
           is_internal ? "" : ", external");
  return;
}

const bool was_switching = (m_switch_source != 0);
double inherited_vel = 0.0;
if (was_switching && m_switch_use_spring && m_switch_spring.active ()) {
  const double t_sec =
      std::max (0.0, (now_us - m_switch_start_us) / 1000000.0);
  inherited_vel = m_switch_spring.velocity (t_sec);
}
const double from_pos =
    (custom_from_pos >= 0.0)
        ? custom_from_pos
        : (was_switching ? m_switch_cur_pos
                         : static_cast<double> (std::max (prev_active, 0)));
switch_cancel ();

set_hover (-1, true);
reset_drag_state ();

const AnimPolicy policy = current_overview_anim_policy ();
if (!policy.enabled) {
  apply_workspace_scroll_pos (static_cast<double> (to), false);
  m_last_thumbs_indicator_pos = -1.0;
  if (m_thumbs != nullptr)
    overview_thumbs_set_indicator_value (m_thumbs, -1.0);
  if (!is_remote_peek_active ()) {
    winome_shell_panel_set_workspace_scroll_for_monitor (
        panel_scroll_target_monitor (), ws_count, static_cast<double> (to));
  }
  if (m_thumbs_zorder_dirty) {
    reorder_active_workspace_thumbs ();
    m_thumbs_zorder_dirty = false;
  }
  if (winome::get_config ().dash_isolate_workspaces)
    refresh_dash_in_place ();
  if (ws::is_defer_dynamic_prune ())
    ws::set_defer_dynamic_prune (false);
  if (!is_remote_peek_active ())
    schedule_post_switch_dynamic_prune (120);
  mark_ws_switch_settled_for_live_watch ();
  return;
}

if (g_live_wallpaper_owner == this &&
    winome::should_pause_live_wallpaper_for_animation (
        is_dcomp_wallpaper_active (), g_live_wallpaper_gpu_active)) {
  live_wallpaper_set_paused (true);
}
m_switch_from = from_pos;
m_switch_to = static_cast<double> (to);
m_switch_cur_pos = from_pos;
m_switch_duration_ms = policy.scale_duration_ms (std::max (duration_ms, 80u));
m_switch_width = m_ws_box.right - m_ws_box.left;
m_switch_started = false;
m_switch_start_us = now_us;
if (was_switching && std::fabs (inherited_vel) > 0.05) {
  m_switch_use_spring = true;
  m_switch_spring_max_t = policy.scale_spring_max_time_sec ();
  m_switch_spring.start (from_pos, m_switch_to, inherited_vel,
                         policy.scale_spring_omega (), false);
}
m_last_thumbs_indicator_pos = from_pos;
overview_thumbs_set_indicator_value (m_thumbs, from_pos);
if (!is_remote_peek_active ()) {
  winome_shell_panel_set_workspace_scroll_for_monitor (
      panel_scroll_target_monitor (), ws_count, from_pos);
}
m_switch_source =
    gtk_widget_add_tick_callback (m_window, switch_tick_cb, this, nullptr);
set_anim_high_res_timer (true);
g_print ("[ov] mon=%p workspace switch %.2f -> %d (animated%s)\n",
         static_cast<void *> (m_monitor), from_pos, to,
         is_internal ? "" : ", external");
}

void OverviewView::start_state_transition (ControlsState to_state, guint duration_ms, bool skip_restack)
{
if (m_window == nullptr)
  return;
if (g_live_wallpaper_owner == this &&
    winome::should_pause_live_wallpaper_for_animation (
        is_dcomp_wallpaper_active (), g_live_wallpaper_gpu_active)) {
  live_wallpaper_set_paused (true);
}
flush_pending_dwm_frame ();
if (m_switch_source != 0)
  switch_finish (false);
cancel_search_fade ();
if (to_state == ControlsState::HIDDEN)
  cancel_focus_verify ();
cancel_settle_hover ();
cancel_post_hide_workarea ();
set_hover (-1, true, false);
reset_drag_state (false);

m_opening_in_progress = false;
m_anim_includes_ws_switch = false;
ControlsState prev_target = m_target_state;
m_target_state = to_state;
m_app_grid_mode = (to_state == ControlsState::APP_GRID);
// Cancel any in-flight thumbnail drag / snapback / workspace-shrink tick
// when leaving WINDOW_PICKER (without snapping visuals back) so a recently
// dragged window can never fight the close/grid animation or flash on hide.
if (to_state != ControlsState::WINDOW_PICKER &&
    (m_drag_active || m_drag_tick_source != 0 ||
     m_drag_snapback_source != 0 || m_drag_ws_shrink_source != 0 ||
     !m_remote_mini_slots.empty ())) {
  reset_drag_state (false);
}
// Keep live window WinEvent hooks alive across mid-flight close->open
// reversals; finish_hide() tears them down once Overview actually closes.
if (to_state != ControlsState::HIDDEN)
  sync_live_window_watch ();
if (g_focused_view == this)
  g_atomic_can_shift_app_grid.store (to_state == ControlsState::WINDOW_PICKER,
                                     std::memory_order_release);

close_window_slot_context_menu ();
if (m_search_view != nullptr)
  overview_search_view_close_menu (m_search_view);
if (m_dash != nullptr) {
  overview_dash_close_menu (m_dash);
  overview_dash_clear_transient_states (m_dash);
}
if (to_state != ControlsState::APP_GRID && m_app_grid != nullptr) {
  app_grid_close_open_folder (m_app_grid, true);
  app_grid_close_menu (m_app_grid);
}
if (m_dash != nullptr)
  overview_dash_set_apps_active (m_dash, to_state == ControlsState::APP_GRID);

const AnimPolicy anim_policy = current_overview_anim_policy ();
m_anim.from_state = prev_target;
m_anim.to_state = to_state;
m_anim.duration_ms = anim_policy.scale_duration_ms (duration_ms);
m_anim.use_spring = false;
m_anim.spring.reset ();
m_anim.started = false;
m_grid_last_moved_y = INT_MIN;
m_start_anim_on_uncloak = false;
m_pending_finish_hide = false;
cancel_finish_hide_backstop ();
cancel_settle_hover ();
// If a previous transition settled and armed a deferred DComp overlay clear
// on after-paint, the visual is STILL attached on m_dcomp_layer until either
// reused or explicitly removed here — never drop the flag without tracking it.
if (m_clear_dcomp_app_grid_on_after_paint) {
  m_clear_dcomp_app_grid_on_after_paint = false;
  m_dcomp_app_grid_active = true;
}
if (m_clear_dcomp_thumbs_on_after_paint) {
  m_clear_dcomp_thumbs_on_after_paint = false;
  m_dcomp_thumbs_active = true;
}

// Match GNOME Shell overviewControls.js on HIDDEN -> WINDOW_PICKER when
// L6a DCompWallpaperLayer is active: place m_thumbs stationary at opacity 1.0
// behind the shrinking fullscreen workspace card so it is revealed naturally
// with ZERO per-frame full-screen GTK4 Cairo redraws during open (#68).
if (prev_target == ControlsState::HIDDEN &&
    to_state == ControlsState::WINDOW_PICKER &&
    is_dcomp_wallpaper_active () && m_thumbs != nullptr &&
    m_thumbs_has_pills && m_thumbs_cur_opacity <= 0.01) {
  m_thumbs_cur_opacity = 1.0;
  m_thumbs_cur_scale = 1.0;
  m_thumbs_cur_ty = 0.0;
  overview_thumbs_set_transform (m_thumbs, 1.0, 0.0);
  gtk_widget_set_opacity (m_thumbs, 1.0);
  gtk_widget_set_visible (m_thumbs, TRUE);
}

// Snapshot live visual state so mid-flight interruptions are completely
// seamless with zero jump.
m_anim.bg_from = m_bg_cur;
m_ws_anim_from_boxes = m_ws_cur_boxes;
m_anim.radius_from = m_bg_radius;
m_anim.thumbs_from = m_thumbs_cur_opacity;
m_anim.thumbs_scale_from = m_thumbs_cur_scale;
m_anim.thumbs_ty_from = m_thumbs_cur_ty;
m_anim.grid_opacity_from = m_grid_cur_opacity;
m_anim.grid_slide_from = m_grid_cur_slide_y;
// Declaratively notify this monitor's top panel of the target Overview state;
// WinomePanelLayout drives its own smooth 60/120Hz GdkFrameClock transition.
winome_shell_panel_animate_overview_for_monitor (
    m_monitor != nullptr ? m_monitor : resolve_monitor (),
    (to_state == ControlsState::HIDDEN) ? 0.0 : 1.0,
    m_anim.duration_ms);

const double thumbs_grid_ty =
    m_thumbs != nullptr ? (overview_thumbs_get_height (m_thumbs) * 0.5) : 0.0;

// Compute target workspace-thumbnail animation endpoints FIRST so we can
// decide m_dcomp_thumbs_active BEFORE m_dcomp_app_grid_active. This prevents
// App Grid on dcomp_hwnd() from ever rendering above live GTK m_thumbs on
// m_hwnd (and guarantees th_visual > ag_clip_visual when both are on GPU).
if (to_state == ControlsState::WINDOW_PICKER) {
  m_anim.thumbs_to = m_thumbs_has_pills ? 1.0 : 0.0;
  m_anim.thumbs_scale_to = 1.0;
  m_anim.thumbs_ty_to = 0.0;
} else if (to_state == ControlsState::APP_GRID) {
  // Match GNOME Shell overviewControls.js _getThumbnailsBoxParams():
  // fade opacity 1->0, scale 1->0.5 around (0.5, 0.5), translate_y 0->h/2.
  m_anim.thumbs_to = 0.0;
  m_anim.thumbs_scale_to = 0.5;
  m_anim.thumbs_ty_to = thumbs_grid_ty;
} else {
  // Match GNOME Shell overviewControls.js: when closing from WINDOW_PICKER,
  // keep the thumbnails bar (and its mini window previews) stationary at
  // opacity 1.0 behind the expanding workspace so it is smoothly covered
  // without flashing; when closing directly from APP_GRID, keep it hidden.
  const bool keep_hidden_from_grid =
      (prev_target == ControlsState::APP_GRID && m_thumbs_cur_opacity <= 0.01);
  if (keep_hidden_from_grid) {
    m_anim.thumbs_to = 0.0;
    m_anim.thumbs_scale_to = 0.5;
    m_anim.thumbs_ty_to = thumbs_grid_ty;
  } else {
    m_anim.thumbs_to = m_thumbs_has_pills ? 1.0 : 0.0;
    m_anim.thumbs_scale_to = 1.0;
    m_anim.thumbs_ty_to = 0.0;
  }
}

// Hardware-accelerated thumbs transition (WINDOW_PICKER <-> APP_GRID):
// offload scale/translate/opacity onto DirectComposition so WinomeThumbs
// never triggers per-frame full-screen GTK4 Cairo full-redraw rasterizations.
const bool thumbs_animating =
    (m_thumbs != nullptr && m_thumbs_has_pills &&
     (std::fabs (m_anim.thumbs_from - m_anim.thumbs_to) > 0.01 ||
      std::fabs (m_anim.thumbs_scale_from - m_anim.thumbs_scale_to) > 0.01 ||
      std::fabs (m_anim.thumbs_ty_from - m_anim.thumbs_ty_to) > 0.5));
if (thumbs_animating && is_dcomp_wallpaper_active ()) {
  if (gtk_widget_get_visible (m_thumbs) &&
      std::fabs (m_thumbs_cur_scale - 1.0) < 0.02 &&
      std::fabs (m_thumbs_cur_ty) < 1.0) {
    capture_thumbs_gpu_snapshot ();
  }
  if (has_valid_thumbs_gpu_snapshot ()) {
    m_dcomp_thumbs_active = true;
    if (m_thumbs_cur_opacity > 0.01)
      sync_dcomp_thumbs_overlay (true);
    else
      m_dcomp_layer->clear_thumbs_overlay (true);
    if (gtk_widget_get_visible (m_thumbs))
      gtk_widget_set_visible (m_thumbs, FALSE);
    set_mini_opacity (0);
  } else {
    m_dcomp_thumbs_active = false;
    if (m_dcomp_layer)
      m_dcomp_layer->clear_thumbs_overlay (true);
  }
} else if (m_dcomp_thumbs_active) {
  m_dcomp_thumbs_active = false;
  if (m_dcomp_layer)
    m_dcomp_layer->clear_thumbs_overlay (true);
}

const bool live_thumbs_visible_on_gtk =
    (m_thumbs != nullptr && m_thumbs_has_pills && !m_dcomp_thumbs_active &&
     (m_anim.thumbs_from > 0.01 || m_anim.thumbs_to > 0.01));
const bool can_use_dcomp_app_grid =
    winome::should_use_dcomp_app_grid_overlay (
        is_dcomp_wallpaper_active (),
        m_dcomp_layer && m_dcomp_layer->has_live_dwm_wallpaper (),
        live_thumbs_visible_on_gtk);

if (to_state == ControlsState::WINDOW_PICKER) {
  m_anim.bg_to = m_bg_picker;
  m_ws_anim_to_boxes = m_ws_picker_boxes;
  m_bg_final = m_bg_picker;
  m_anim.radius_to = m_radius_picker;
  m_bg_radius_target = m_radius_picker;
  m_ws_box = m_bg_picker;
  m_anim.grid_opacity_to = 0.0;
  m_anim.grid_slide_to = kGridSlideOffsetPx;
  const bool leaving_grid =
      (m_app_grid != nullptr && m_app_grid_clip != nullptr &&
       (m_dcomp_app_grid_active || gtk_widget_get_visible (m_app_grid_clip)));
  if (leaving_grid) {
    if (can_use_dcomp_app_grid && gtk_widget_get_visible (m_app_grid))
      app_grid_clip_capture_page0_now (m_app_grid_clip, false, true);
    if (can_use_dcomp_app_grid && m_grid_cur_opacity > 0.01 &&
        sync_dcomp_app_grid_overlay (true)) {
      m_dcomp_app_grid_active = true;
      app_grid_clip_set_transition (m_app_grid_clip, false, 0.0,
                                    kGridSlideOffsetPx, true);
      app_grid_set_transition_opacity (m_app_grid, false, 1.0);
      sync_app_grid_visible (false);
    } else {
      m_dcomp_app_grid_active = false;
      if (m_dcomp_layer)
        m_dcomp_layer->clear_app_grid_overlay (true);
      app_grid_set_transition_opacity (m_app_grid, true, 1.0);
      const bool using_cache = app_grid_clip_begin_transition (
          m_app_grid_clip, std::clamp (m_grid_cur_opacity, 0.0, 1.0),
          m_grid_cur_slide_y);
      if (using_cache) {
        gtk_widget_set_visible (m_app_grid_clip, TRUE);
        gtk_widget_set_visible (m_app_grid, FALSE);
      }
    }
  } else if (m_dcomp_app_grid_active) {
    m_dcomp_app_grid_active = false;
    if (m_dcomp_layer)
      m_dcomp_layer->clear_app_grid_overlay (true);
  }
  for (SlotEntry &s : m_slots) {
    s.anim_from = s.current;
    s.anim_from_opacity = s.current_opacity;
    s.anim_to = s.picker_rect;
    s.anim_to_opacity = 255;
    s.rect = s.picker_rect;
  }
} else if (to_state == ControlsState::APP_GRID) {
  m_anim.bg_to = m_bg_grid;
  m_ws_anim_to_boxes = m_ws_grid_boxes;
  m_bg_final = m_bg_grid;
  m_anim.radius_to = m_radius_grid;
  m_bg_radius_target = m_radius_grid;
  m_ws_box = m_bg_grid;
  m_anim.grid_opacity_to = 1.0;
  m_anim.grid_slide_to = 0.0;
  if (m_app_grid != nullptr) {
    ensure_app_grid_synced (false);
    const bool was_hidden =
        (prev_target != ControlsState::APP_GRID &&
         !m_dcomp_app_grid_active &&
         (m_app_grid_clip == nullptr ||
          !gtk_widget_get_visible (m_app_grid_clip)));
    if (was_hidden) {
      app_grid_reset_page (m_app_grid);
      m_grid_cur_opacity = 0.0;
      m_grid_cur_slide_y = kGridSlideOffsetPx;
      m_anim.grid_opacity_from = 0.0;
      m_anim.grid_slide_from = kGridSlideOffsetPx;
    }
    if (can_use_dcomp_app_grid && m_app_grid_clip != nullptr &&
        app_grid_clip_get_cached_page0_cairo (m_app_grid_clip, nullptr) !=
            nullptr) {
      m_dcomp_app_grid_active = true;
      sync_dcomp_app_grid_overlay (true);
      app_grid_clip_set_transition (m_app_grid_clip, false, 0.0,
                                    kGridSlideOffsetPx, true);
      app_grid_set_transition_opacity (m_app_grid, false, 1.0);
      sync_app_grid_visible (false);
    } else {
      m_dcomp_app_grid_active = false;
      if (m_dcomp_layer)
        m_dcomp_layer->clear_app_grid_overlay (true);
      app_grid_set_transition_opacity (m_app_grid, true, 1.0);
      const bool using_cache = app_grid_clip_begin_transition (
          m_app_grid_clip, std::clamp (m_grid_cur_opacity, 0.0, 1.0),
          m_grid_cur_slide_y);
      if (using_cache && m_app_grid_clip != nullptr) {
        gtk_widget_set_visible (m_app_grid_clip, TRUE);
        gtk_widget_set_visible (m_app_grid, FALSE);
      } else {
        sync_app_grid_visible (true);
      }
    }
  }
  for (SlotEntry &s : m_slots) {
    s.anim_from = s.current;
    s.anim_from_opacity = s.current_opacity;
    s.anim_to = s.grid_rect;
    s.anim_to_opacity = s.grid_opacity;
    s.rect = s.grid_rect;
  }
} else {
  m_pending_desktop_sync = false;
  m_pending_desktop_target = -1;
  if (m_thumbs_zorder_dirty) {
    reorder_active_workspace_thumbs ();
    m_thumbs_zorder_dirty = false;
  }
  m_anim.bg_to = m_bg_full;
  m_ws_anim_to_boxes = m_ws_full_boxes;
  m_anim.radius_to = 0.0;
  m_bg_radius_target = 0.0;
  m_anim.grid_opacity_to = 0.0;
  m_anim.grid_slide_to = kGridSlideOffsetPx;
  const bool closing_grid =
      (m_app_grid != nullptr && m_app_grid_clip != nullptr &&
       (m_dcomp_app_grid_active || gtk_widget_get_visible (m_app_grid_clip)));
  if (closing_grid) {
    if (can_use_dcomp_app_grid && gtk_widget_get_visible (m_app_grid))
      app_grid_clip_capture_page0_now (m_app_grid_clip, false, true);
    if (can_use_dcomp_app_grid && m_grid_cur_opacity > 0.01 &&
        sync_dcomp_app_grid_overlay (true)) {
      m_dcomp_app_grid_active = true;
      app_grid_clip_set_transition (m_app_grid_clip, false, 0.0,
                                    kGridSlideOffsetPx, true);
      app_grid_set_transition_opacity (m_app_grid, false, 1.0);
      sync_app_grid_visible (false);
    } else {
      m_dcomp_app_grid_active = false;
      if (m_dcomp_layer)
        m_dcomp_layer->clear_app_grid_overlay (true);
      app_grid_set_transition_opacity (m_app_grid, true, 1.0);
      const bool using_cache = app_grid_clip_begin_transition (
          m_app_grid_clip, std::clamp (m_grid_cur_opacity, 0.0, 1.0),
          m_grid_cur_slide_y);
      if (using_cache) {
        gtk_widget_set_visible (m_app_grid_clip, TRUE);
        gtk_widget_set_visible (m_app_grid, FALSE);
      }
    }
  } else if (m_dcomp_app_grid_active) {
    m_dcomp_app_grid_active = false;
    if (m_dcomp_layer)
      m_dcomp_layer->clear_app_grid_overlay (true);
  }
  for (SlotEntry &s : m_slots) {
    s.anim_from = s.current;
    s.anim_from_opacity = s.current_opacity;
    s.anim_to = s.start;
    s.anim_to_opacity = s.minimized_any ? 0 : 255;
  }
}

if (m_ws_anim_from_boxes.size () != m_ws_anim_to_boxes.size ())
  m_ws_anim_from_boxes = m_ws_anim_to_boxes;

m_ws_hist1_boxes.clear ();
m_ws_hist2_boxes.clear ();

if (!skip_restack)
  restack_locked ();
if (to_state == ControlsState::HIDDEN ||
    prev_target != ControlsState::HIDDEN) {
  m_open_perf_pending = false;
} else if (m_open_perf_pending && prev_target == ControlsState::HIDDEN &&
           m_open_perf_trans_us == 0) {
  m_open_perf_trans_us = g_get_monotonic_time ();
}
m_anim.started = false;
m_anim.start_us = g_get_monotonic_time ();
m_anim_last_step_us = 0;
m_anim_tracker.set_refresh_rate_hz (
    monitor_manager_refresh_rate_hz (resolve_monitor ()));
m_anim_tracker.reset ();
if (m_anim.source == 0) {
  m_anim.source =
      gtk_widget_add_tick_callback (m_window, anim_tick_cb, this, nullptr);
}
set_anim_high_res_timer (true);
}

void OverviewView::finish_hide (void)
{
const bool was_cloaked_before_hide = m_cloaked_for_open;
m_pending_reveal = false;
m_opening_in_progress = false;
m_start_anim_on_uncloak = false;
m_pending_finish_hide = false;
cancel_finish_hide_backstop ();
m_pending_post_anim_rebuild = false;
m_pending_post_drag_rebuild = false;
m_peek_monitor = nullptr;
m_peek_ws_index = 0;
m_anim_includes_ws_switch = false;
m_overview_painted_for_open = false;
m_uncloak_on_after_paint = false;
cancel_uncloak_fallback ();
cancel_vd_cloak_guard ();
cancel_thumbs_gpu_prewarm ();
cancel_post_switch_prune ();
reset_drag_state (false);
reset_touch_tracking_state (true);
if (ws::is_defer_dynamic_prune ()) {
  ws::set_defer_dynamic_prune (false);
  schedule_dynamic_workspaces_check (160);
}
winome_shell_panel_set_workspace_scroll_for_monitor (resolve_monitor (), -1, -1.0);
if (g_live_wallpaper_owner == this) {
  live_wallpaper_stop ();
  g_using_live_wallpaper = false;
  g_live_wallpaper_owner = nullptr;
  g_live_wallpaper_gpu_active = false;
  g_live_wallpaper_gpu_w = 0;
  g_live_wallpaper_gpu_h = 0;
  g_live_wallpaper_gpu_seq = 0;
  if (m_dcomp_layer)
    m_dcomp_layer->clear_live_gpu_surface ();
  g_clear_object (&g_live_wallpaper);
  g_clear_object (&g_live_wallpaper_thumb);
}
clear_pending_dwm_frame ();
cancel_focus_verify ();
cancel_settle_hover ();
set_hover (-1, true);
cancel_pending_place_idles ();
cancel_delayed_rebuild ();
m_last_stubborn_close_hwnd = nullptr;
m_last_stubborn_close_us = 0;
m_opening_in_progress = false;
if (m_anim.source != 0) {
  gtk_widget_remove_tick_callback (m_window, m_anim.source);
  m_anim.source = 0;
}
m_anim.started = false;
m_anim.use_spring = false;
m_anim.spring.reset ();
m_anim_last_step_us = 0;
bool was_overview_fg =
    (m_hwnd != nullptr && GetForegroundWindow () == m_hwnd);
// Flip logical state before transferring focus so overview_subclass_wndproc
// never fights WM_ACTIVATE(WA_INACTIVE) while activating the target behind
// the still-visible topmost Overview window.
m_placed = false;
m_target_state = ControlsState::HIDDEN;

const bool other_view_open = (find_any_open_view (this) != nullptr);
bool other_view_visible = false;
for (const auto &up : g_views) {
  if (up && up.get () != this && up->is_visible_or_animating ()) {
    other_view_visible = true;
    break;
  }
}
HWND focus_target = nullptr;
bool is_explicit_activate = false;
{
  HWND pending = overview_pending_activate_hwnd ();
  if (pending != nullptr && !IsWindow (pending)) {
    overview_set_pending_activate_hwnd (nullptr);
    pending = nullptr;
  }
  const bool same_mon =
      (pending != nullptr &&
       MonitorFromWindow (pending, MONITOR_DEFAULTTONEAREST) ==
           resolve_monitor ());
  if (winome::should_take_pending_activate_on_hide (
          pending != nullptr, same_mon, was_overview_fg, other_view_open,
          other_view_visible)) {
    focus_target = take_pending_activate_for_monitor (nullptr, true);
    is_explicit_activate = (focus_target != nullptr);
  }
}
if (focus_target == nullptr && !other_view_open &&
    (was_overview_fg || !other_view_visible)) {
  bool was_discarded =
      g_restore_focus_discarded.exchange (false, std::memory_order_acq_rel);
  HWND restore_hwnd = g_prev_foreground_hwnd;
  g_prev_foreground_hwnd = nullptr;
  if (!was_discarded && was_overview_fg &&
      is_external_foreground_target (restore_hwnd) &&
      IsWindowVisible (restore_hwnd) && !IsIconic (restore_hwnd) &&
      !is_cloaked (restore_hwnd) &&
      (m_desktops.empty () ||
       ws::window_on_active_workspace (restore_hwnd))) {
    focus_target = restore_hwnd;
  }
}

bool disabled_dwm_anim = false;
HWND effective_focus_target = focus_target;
const bool target_is_fullscreen =
    focus_target != nullptr && IsWindow (focus_target) &&
    winome::is_fullscreen_target_window (focus_target);
if (focus_target != nullptr && IsWindow (focus_target)) {
  if (target_is_fullscreen) {
    // Pre-hide the topmost DComp panel BEFORE SetForegroundWindow so
    // DXGI/Optimus enters FSO with zero 134ms late-hide panel overlap.
    winome::prehide_panel_for_fullscreen_target (focus_target, true);
  }
  // ALWAYS transfer foreground to @focus_target WHILE WS_EX_TOPMOST Overview
  // is still visible covering the screen: otherwise ShowWindow(m_hwnd,
  // SW_HIDE) synchronously activates the previously focused desktop window
  // (Window 2), causing a visible Window 2 flash or focus reversion before
  // @focus_target rises. Keep allow_topmost_flip=false here so @focus_target
  // never briefly pops above the still-visible Overview before atomic hide.
  activate_target_window_robust (focus_target, true, &effective_focus_target,
                                 &disabled_dwm_anim,
                                 /*allow_topmost_flip=*/false);
}
// Atomically cloak m_hwnd + dcomp_hwnd + live_wp_hwnd BEFORE hiding so DWM
// removes all Overview layers in one single VBlank frame with zero black
// backdrop flash or live-wallpaper-over-window flash.
HWND dh_hide = dcomp_hwnd ();
HWND lh_hide = live_wp_hwnd ();
if (m_hwnd != nullptr && IsWindow (m_hwnd))
  set_hwnd_cloaked (m_hwnd, true);
if (dh_hide != nullptr && IsWindow (dh_hide))
  set_hwnd_cloaked (dh_hide, true);
if (lh_hide != nullptr && IsWindow (lh_hide))
  set_hwnd_cloaked (lh_hide, true);
if (m_window != nullptr && gtk_widget_get_visible (m_window))
  gtk_widget_set_visible (m_window, FALSE);
if (m_hwnd != nullptr && IsWindow (m_hwnd) && IsWindowVisible (m_hwnd))
  ShowWindow (m_hwnd, SW_HIDE);
if (m_dcomp_layer) {
  m_dcomp_layer->set_visible (false);
  clear_dcomp_transition_overlays (true);
  m_dcomp_layer->clear_live_dwm_wallpaper ();
} else {
  clear_dcomp_transition_overlays (true);
}
if (dh_hide != nullptr && IsWindow (dh_hide))
  set_hwnd_cloaked (dh_hide, false);
if (lh_hide != nullptr && IsWindow (lh_hide))
  set_hwnd_cloaked (lh_hide, false);
if (m_hwnd != nullptr && IsWindow (m_hwnd))
  set_hwnd_cloaked (m_hwnd, false);
if (m_thumbs != nullptr)
  overview_thumbs_set_live_dwm_active (m_thumbs, false);
m_live_dwm_target = {};
if (disabled_dwm_anim && focus_target != nullptr && IsWindow (focus_target)) {
  BOOL restore_anim = FALSE;
  DwmSetWindowAttribute (focus_target, DWMWA_TRANSITIONS_FORCEDISABLED,
                         &restore_anim, sizeof (restore_anim));
}
// Verify explicit user window switch after ShowWindow(m_hwnd, SW_HIDE):
// if Win32 bounced focus back to the pre-Overview window (or the target is
// still unparking asynchronously from a virtual desktop / slow SW_RESTORE),
// recover immediately and arm a single 65ms verification backstop.
if (is_explicit_activate && focus_target != nullptr &&
    IsWindow (focus_target)) {
  HWND fg_now = GetForegroundWindow ();
  if (fg_now != focus_target && fg_now != effective_focus_target) {
    const bool ok = activate_target_window_robust (
        focus_target, false, &effective_focus_target, nullptr,
        /*allow_topmost_flip=*/true);
    HWND fg_after = GetForegroundWindow ();
    g_print ("[ov-activate] post-SW_HIDE recover target=%p ok=%d fg=%p(%s:%s)\n",
             static_cast<void *> (focus_target), ok ? 1 : 0,
             static_cast<void *> (fg_after),
             hwnd_class_utf8_diag (fg_after).c_str (),
             hwnd_process_basename_diag (fg_after).c_str ());
    if (!ok)
      schedule_post_hide_activate_verify (focus_target,
                                          effective_focus_target);
  }
}
uncloak_if_needed ();
winome::sanitize_gdk_gl_backing_windows ();
// If Overview was cancelled while still cloaked, snap panel back immediately;
// otherwise ensure target=0.0 (idempotent if the close transition is already
// finishing smoothly on the panel's own GdkFrameClock).
winome_shell_panel_animate_overview_for_monitor (
    resolve_monitor (), 0.0, was_cloaked_before_hide ? 0u : kCloseMs);
destroy_previews ();
cancel_active_swipes ();
switch_cancel ();
destroy_mini_previews ();
m_slots.shrink_to_fit ();
m_mini_slots.shrink_to_fit ();
m_pending_show_state = ControlsState::WINDOW_PICKER;
sync_raw_hid_touch_registration ();
m_pending_desktop_sync = false;
m_pending_desktop_target = -1;
m_pending_open_ws_delta = 0;
m_ws_scroll_accum = 0.0;
m_thumbs_zorder_dirty = false;
flush_pending_ws_commit (false, nullptr);
m_last_internal_switch_us = 0;
m_last_internal_switch_from = -1;
m_last_internal_switch_to = -1;
if (g_focused_view == this) {
  g_focused_view = find_any_open_view (this);
  g_atomic_can_shift_app_grid.store (
      g_focused_view != nullptr && g_focused_view->m_target_state == ControlsState::WINDOW_PICKER,
      std::memory_order_release);
  if (g_focused_view == nullptr)
    g_pending_shift_app_grid.store (false, std::memory_order_release);
}
reset_drag_state (false);
m_drag_end_us = 0;
m_press_slot_hwnd = nullptr;
m_press_slot_ws = -1;
close_window_slot_context_menu ();
if (m_search_view != nullptr)
  overview_search_view_close_menu (m_search_view);
if (m_dash != nullptr) {
  overview_dash_close_menu (m_dash);
  overview_dash_clear_transient_states (m_dash);
  overview_dash_set_apps_active (m_dash, false);
}
if (m_app_grid != nullptr) {
  app_grid_close_open_folder (m_app_grid, true);
  app_grid_close_menu (m_app_grid);
  app_grid_reset_page (m_app_grid);
  app_grid_clip_set_transition (m_app_grid_clip, false, 1.0, 0.0, true);
  app_grid_set_transition_opacity (m_app_grid, false, 1.0);
  sync_app_grid_visible (false);
}
m_folder_dialog_open = false;
if (m_search_fade_source != 0 && m_window != nullptr) {
  gtk_widget_remove_tick_callback (m_window, m_search_fade_source);
  m_search_fade_source = 0;
}
m_search_fade_cur = 0.0;
m_search_fade_from = 0.0;
m_search_fade_to = 0.0;
m_search_mode = false;
m_search_preedit_active = false;
if (m_search != nullptr) {
  if (gtk_widget_get_realized (m_search))
    gtk_entry_reset_im_context (GTK_ENTRY (m_search));
  gtk_widget_remove_css_class (m_search, "search-active");
  set_search_dormant (true);
  cancel_tween (m_search, TweenTarget::Kind::opacity);
  gtk_widget_set_opacity (m_search, 1.0);
  gtk_widget_set_can_target (m_search, TRUE);
}
close_window_slot_context_menu ();
if (m_search_view != nullptr)
  overview_search_view_close_menu (m_search_view);
if (m_dash != nullptr) {
  cancel_tween (m_dash, TweenTarget::Kind::opacity);
  gtk_widget_set_opacity (m_dash, 1.0);
  gtk_widget_set_can_target (m_dash, TRUE);
}
if (m_ws_bg != nullptr || is_dcomp_wallpaper_active ())
  set_ws_bg_opacity (1.0);
if (m_app_grid_clip != nullptr)
  gtk_widget_set_opacity (m_app_grid_clip, 1.0);
if (m_search_view != nullptr) {
  overview_search_view_reset (m_search_view);
  gtk_widget_set_visible (m_search_view, FALSE);
}
if (m_search_view_scale_bin != nullptr) {
  gtk_widget_set_opacity (m_search_view_scale_bin, 0.0);
  gtk_widget_set_visible (m_search_view_scale_bin, FALSE);
}
m_grid_cur_opacity = 0.0;
m_grid_cur_slide_y = kGridSlideOffsetPx;
m_grid_last_moved_y = INT_MIN;
m_app_grid_mode = false;
if (!overview_any_open ()) {
  if (g_idle_trim_timer != 0) {
    g_source_remove (g_idle_trim_timer);
    g_idle_trim_timer = 0;
  }
  g_idle_trim_timer =
      g_timeout_add_seconds (15, overview_idle_trim_cb, nullptr);
}
// The side controls stay VISIBLE at their end-of-close geometry (the
// background rests on the full work area, radius 0): the window keeps its
// fullscreen size while hidden, so the first frame of the next open shows
// the wallpaper-covered work area — GNOME's t=0 — instead of a bare
// #222226 flash while the placement idle is still pending.
m_bg_cur = m_bg_full;
m_ws_cur_boxes.assign (1, m_bg_full);
m_ws_hist1_boxes.clear ();
m_ws_hist2_boxes.clear ();
m_bg_radius = 0.0;
m_ws_bg_last_radius = -1.0;
m_ws_bg_settled_shadow_drawn = false;
m_thumbs_cur_opacity = 0.0;
m_thumbs_cur_scale = 1.0;
m_thumbs_cur_ty = 0.0;
if (m_thumbs != nullptr) {
  overview_thumbs_set_transform (m_thumbs, 1.0, 0.0);
  gtk_widget_set_opacity (m_thumbs, 0.0);
  gtk_widget_set_visible (m_thumbs, FALSE);
}
if (m_hwnd != nullptr && IsWindow (m_hwnd))
  apply_ex_styles (m_hwnd);
const bool still_any_open = overview_any_open ();
const bool still_any_visible = overview_is_visible ();
if (still_any_open && was_overview_fg && g_focused_view != nullptr &&
    g_focused_view->is_open ()) {
  g_focused_view->focus_overview_window (false);
}
sync_overview_active_state (still_any_open);
if (!still_any_open && !still_any_visible) {
  winome::evaluate_fullscreen_state_immediate ();
  if (!winome::panel_hidden ()) {
    // Immediately restore any workarea drift (and refit maximized windows
    // pulled under the top panel while Overview was open) without waiting
    // 180ms; keep the trailing 180ms check as a lightweight settle backstop.
    winome::reassert_panel_workarea_now ();
    schedule_post_hide_workarea (180);
  }
}
sync_live_window_watch ();
// Flush any sibling view that deferred finish_hide() while waiting for us.
if (!has_closing_sibling_animating (nullptr)) {
  std::vector<OverviewView *> deferred;
  for (const auto &up : g_views) {
    OverviewView *v = up.get ();
    if (v != nullptr && v != this && v->m_pending_finish_hide) {
      v->m_pending_finish_hide = false;
      deferred.push_back (v);
    }
  }
  for (OverviewView *v : deferred)
    v->finish_hide ();
}
sync_anim_high_res_timer ();
if (!still_any_open && !still_any_visible)
  schedule_overview_prewarm_if_needed (600);
}

void OverviewView::cancel_delayed_rebuild (void)
{
if (m_close_rebuild_timer != 0) {
  g_source_remove (m_close_rebuild_timer);
  m_close_rebuild_timer = 0;
}
m_pending_close_hwnd = nullptr;
}

gboolean OverviewView::delayed_rebuild_cb (gpointer user_data G_GNUC_UNUSED)
{
if (m_drag_slot >= 0 || m_drag_active)
  return G_SOURCE_CONTINUE;
m_close_rebuild_timer = 0;
HWND closed = m_pending_close_hwnd;
m_pending_close_hwnd = nullptr;
if (m_window != nullptr && gtk_widget_get_visible (m_window) && m_placed &&
    m_target_state != ControlsState::HIDDEN && overview_active ()) {
  if (closed != nullptr) {
    const bool still_live =
        IsWindow (closed) && IsWindowVisible (closed) && !is_cloaked (closed);
    if (still_live) {
      HWND popup = GetLastActivePopup (closed);
      if (popup != nullptr && popup != closed && IsWindow (popup) &&
          IsWindowVisible (popup)) {
        g_print ("[ov] close target=%p opened modal popup=%p -> focusing\n",
                 static_cast<void *> (closed), static_cast<void *> (popup));
        overview_set_pending_activate_hwnd (popup);
        dismiss ("ov-close-confirm");
        return G_SOURCE_REMOVE;
      }
      const bool modal_blocked = !IsWindowEnabled (closed);
      if (modal_blocked) {
        m_last_stubborn_close_hwnd = closed;
        m_last_stubborn_close_us = g_get_monotonic_time ();
        g_print ("[ov] close target=%p disabled by modal dialog (click again to focus)\n",
                 static_cast<void *> (closed));
      } else {
        // Multi-tab window (e.g. Win11 File Explorer / browser / terminal)
        // stayed open after closing one tab: do NOT treat as stubborn modal
        // so the next click continues closing tabs inside Overview (Item 1).
        if (m_last_stubborn_close_hwnd == closed) {
          m_last_stubborn_close_hwnd = nullptr;
          m_last_stubborn_close_us = 0;
        }
        g_print ("[ov] close target=%p still open and enabled (multi-tab; keeping Overview open)\n",
                 static_cast<void *> (closed));
      }
      return G_SOURCE_REMOVE;
    }
    // Only rebuild if live-watch has not already removed @closed from slots.
    bool still_in_slots = false;
    for (const SlotEntry &s : m_slots) {
      if (s.target == closed) {
        still_in_slots = true;
        break;
      }
    }
    if (!still_in_slots)
      return G_SOURCE_REMOVE;
  }
  rebuild_now ();
}
return G_SOURCE_REMOVE;
}



}  // namespace ov_detail
}  // namespace winome
