// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Activities overview rendered in the host process: a faithful port of the
// GNOME Shell overviewControls.js WINDOW_PICKER state.
//
//   #overviewGroup (root fixed)      background-color: #222226
//     .search-entry (GtkEntry)       top center, width 24em, margins 12/6
//     .workspace-background          the WORKAREA-ASPECT box from
//                                    WorkspacesView._getFirstFitSingle-
//                                    WorkspaceBox (as tall as the picker
//                                    container, width = height * workarea
//                                    aspect, centered), wallpaper drawn
//                                    cover-style inside an animated
//                                    0..30px rounded clip
//     #dash (overview-dash.cpp)      bottom center
//     .window-caption (GtkLabel)     hover title pill below a preview
//
// Window previews are DWM live thumbnails on the TOP-LEVEL overview window
// (DwmRegisterThumbnail requires a top-level destination), laid out by the
// ported workspace.js strategy (overview-layout.cpp) inside the workspace
// box with the effective spacing of WorkspaceLayout._adjustSpacingAndPadding
// (theme 6px + windowPreview chrome oversize ~= 30px).
//
// The overview transition mirrors Overview.ANIMATION_TIME = 250ms: opening
// EASE_OUT_SINE, closing EASE_OUT_QUAD. The workspace background interpolates
// between the full work area (radius 0) and the picker box (radius 30) —
// both rects share the workarea aspect so the interpolation keeps it — and
// window clones fly between their real rects and the slots. Minimized
// windows are not on their workspace: they grow from a zero-size point at
// the workspace corner while fading in (WorkspaceLayout.vfunc_allocate's
// "not showing on its workspace" branch + _syncOpacity). The dash and search
// entry do not fade (only the startup animation moves them upstream); they
// appear at their final positions.
//
// Hover chrome (windowPreview.js): the preview scales up by
// WINDOW_ACTIVE_SIZE_INC*2 around its center (200ms EASE_OUT_QUAD), the
// application icon (64px, ICON_OVERLAP 0.7 straddling the bottom edge) and
// the .window-caption pill fade in below, and the 32px .window-close circle
// sits centered on the top-right corner. Because DWM composites thumbnails
// ABOVE everything the window paints, the close button lives in a tiny
// interactive chrome window, the app icon in a second one, and the
// .window-caption pill in a third one (clicking the icon or caption activates
// the window, like event propagation to the preview actor); all three sit above
// the overview, below the panel. The overlay hides 750ms
// after the pointer leaves (WINDOW_OVERLAY_IDLE_HIDE_TIMEOUT), fading out.
//
// Interactions: click a preview (or its icon/title) restores/focuses that
// window and closes the overview; the close button sends WM_CLOSE and
// relayouts; a click elsewhere closes. Esc / a second Win press close it
// through overview-trigger.cpp. A click that dismissed a panel popover
// opened over the overview is swallowed (GNOME's menu grab consumes it).

#include "overview-internal.h"

namespace winome {
namespace ov_detail {

// --- Shared process-wide overview state --------------------------------------

HWND g_panel_hwnd = nullptr;
std::vector<std::unique_ptr<OverviewView>> g_views;
OverviewView *g_focused_view = nullptr;
OverviewView *g_chrome_owner_view = nullptr;
OverviewView *g_live_wallpaper_owner = nullptr;
bool g_global_initialized = false;

std::atomic<HMONITOR> g_requested_monitor{nullptr};
HWND g_prev_foreground_hwnd = nullptr;
std::atomic<bool> g_restore_focus_discarded{false};

std::atomic<bool> g_atomic_can_shift_app_grid{false};
std::atomic<bool> g_pending_shift_app_grid{false};

GdkTexture *g_live_wallpaper = nullptr;
GdkTexture *g_live_wallpaper_thumb = nullptr;
bool g_using_live_wallpaper = false;
uint64_t g_live_wallpaper_seq = 0;
std::vector<uint8_t> g_live_wallpaper_bgrx;
int g_live_wallpaper_bgrx_w = 0;
int g_live_wallpaper_bgrx_h = 0;
int g_live_wallpaper_bgrx_stride = 0;
bool g_live_wallpaper_gpu_active = false;
int g_live_wallpaper_gpu_w = 0;
int g_live_wallpaper_gpu_h = 0;
uint64_t g_live_wallpaper_gpu_seq = 0;
std::atomic<uint64_t> g_next_gpu_surface_id{1};

bool g_last_overview_linked = false;
bool g_suppress_ws_change_rebuild = false;
HWND g_ext_drag_hwnd = nullptr;
RECT g_ext_drag_start_rect{};
guint g_dyn_ws_startup_timer = 0;
guint g_dash_resync_timer = 0;
guint g_idle_trim_timer = 0;
guint g_prewarm_timer = 0;
int g_prewarm_step = 0;
guint g_post_hide_workarea_timer = 0;
guint g_app_index_defer_timer = 0;
std::shared_ptr<std::atomic<bool>> g_overview_alive;

gint64 g_last_touch_input_us = 0;
guint g_touch_lift_suppress_idle = 0;
bool g_touch_lift_need_taskview_dismiss = false;

static gboolean overview_prewarm_idle_cb (gpointer user_data);

std::string
hwnd_title_utf8 (HWND hwnd)
{
  wchar_t title[256] = L"";
  GetWindowTextW (hwnd, title, 256);
  if (title[0] == L'\0')
    return {};
  int n = WideCharToMultiByte (CP_UTF8, 0, title, -1, nullptr, 0, nullptr,
                               nullptr);
  std::string out (n > 0 ? n - 1 : 0, '\0');
  if (n > 0)
    WideCharToMultiByte (CP_UTF8, 0, title, -1, out.data (), n, nullptr,
                         nullptr);
  return out;
}

std::string
hwnd_process_name_utf8 (HWND hwnd)
{
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  if (pid == 0)
    return {};
  HANDLE proc = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (proc == nullptr)
    return {};
  wchar_t buf[MAX_PATH] = L"";
  DWORD len = MAX_PATH;
  BOOL ok = QueryFullProcessImageNameW (proc, 0, buf, &len);
  CloseHandle (proc);
  if (!ok || len == 0)
    return {};
  const wchar_t *base = wcsrchr (buf, L'\\');
  return wide_to_utf8 (base != nullptr ? base + 1 : buf);
}


G_DEFINE_TYPE (WinomeWorkspaceBg, winome_workspace_bg, GTK_TYPE_WIDGET)


static void
winome_workspace_bg_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  winome_workspace_bg_snapshot_impl (WINOME_WORKSPACE_BG (widget), widget, snapshot);
}

static void
winome_workspace_bg_dispose (GObject *object)
{
  WinomeWorkspaceBg *self = WINOME_WORKSPACE_BG (object);
  self->owner = nullptr;
  G_OBJECT_CLASS (winome_workspace_bg_parent_class)->dispose (object);
}

static void
winome_workspace_bg_class_init (WinomeWorkspaceBgClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = winome_workspace_bg_dispose;
  GTK_WIDGET_CLASS (klass)->snapshot = winome_workspace_bg_snapshot;
}

static void
winome_workspace_bg_init (WinomeWorkspaceBg *self)
{
  self->owner = nullptr;
}



void OverviewView::reset_touch_tracking_state (bool clear_multi_lock)
{
  for (auto &c : m_touch_contacts)
    c = {};
  m_touch_max_fingers = 0;
  m_touch_swallowed = false;
  m_touch_multi_dispatched = false;
  m_touch_started_on_interactive = false;
  m_touch_start_us = 0;
  m_gesture_pan_active = false;
  m_gesture_pan_dispatched = false;
  m_wmptr_swipe_axis.reset ();
  m_wmptr_swipe_active = false;
  m_wmptr_swipe_rejected = false;
  m_wmptr_swipe_is_peek = false;
  m_wmptr_swipe_ori = SwipeOrientation::None;
  m_wmptr_swipe_has_last = false;
  m_wmptr_swipe_last_cnt = 0;
  for (auto &g : m_gdk_touches)
    g = {};
  m_gdk_touch_max_fingers = 0;
  m_gdk_touch_swallowed = false;
  m_gdk_touch_multi_dispatched = false;
  m_gdk_touch_started_on_interactive = false;
  m_gdk_touch_start_us = 0;
  m_gdk_swipe_axis.reset ();
  m_gdk_swipe_active = false;
  m_gdk_swipe_rejected = false;
  m_gdk_swipe_is_peek = false;
  m_gdk_swipe_ori = SwipeOrientation::None;
  m_gdk_swipe_has_last = false;
  m_gdk_swipe_last_cnt = 0;
  m_ptr_swipe_active = false;
  m_ptr_swipe_is_touch = false;
  m_ptr_swipe_swallowed = false;
  m_ptr_swipe_axis.reset ();
  m_ptr_swipe_cont = false;
  m_ptr_swipe_ori = SwipeOrientation::None;
  m_click_has_press = false;
  if (m_wmptr_lp_timer != 0) {
    g_source_remove (m_wmptr_lp_timer);
    m_wmptr_lp_timer = 0;
  }
  m_wmptr_lp_pid = 0;
  m_wmptr_lp_active = false;
  m_wmptr_lp_menu_opened = false;
  m_wmptr_lp_up_us = 0;
  m_wmptr_synth_drag = false;
  m_wmptr_synth_from_hid = false;
  if (clear_multi_lock) {
    m_touch_multi_lock_until_us = 0;
    m_hid_touch_active_until_us = 0;
  }
}

void OverviewView::enter_multi_touch_lock (gint64 now_us)
{
  m_touch_swallowed = true;
  m_touch_multi_lock_until_us = now_us + 750000;
  const bool had_single_swipe = (m_ptr_swipe_cont || m_gdk_swipe_active);
  for (auto &g : m_gdk_touches)
    g = {};
  m_gdk_touch_max_fingers = 0;
  m_gdk_touch_swallowed = false;
  m_gdk_touch_multi_dispatched = false;
  m_gdk_swipe_axis.reset ();
  m_gdk_swipe_active = false;
  m_gdk_swipe_rejected = false;
  m_gdk_swipe_is_peek = false;
  m_gdk_swipe_ori = SwipeOrientation::None;
  m_gdk_swipe_has_last = false;
  m_gdk_swipe_last_cnt = 0;
  m_ptr_swipe_active = false;
  m_ptr_swipe_swallowed = false;
  m_ptr_swipe_cont = false;
  m_ptr_swipe_ori = SwipeOrientation::None;
  m_ptr_swipe_axis.reset ();
  m_click_has_press = false;
  if (had_single_swipe && !m_swipe_from_hid) {
    const double now_ms = static_cast<double> (now_us) / 1000.0;
    if (m_swipe_h_active)
      end_horizontal_swipe (now_ms, true);
    if (m_swipe_v_active)
      end_vertical_swipe (now_ms, true);
  }
  if (m_drag_slot >= 0 || m_drag_active)
    reset_drag_state (true);
  if (m_app_grid != nullptr)
    app_grid_cancel_drag (m_app_grid);
}

bool OverviewView::dispatch_overview_touch_action (OverviewTouchSwipeAction action, gint64 now_us)
{
  bool handled = false;
  switch (action) {
    case OverviewTouchSwipeAction::MonitorPeekNext:
      handled = step_remote_monitor_peek (1);
      break;
    case OverviewTouchSwipeAction::MonitorPeekPrev:
      handled = step_remote_monitor_peek (-1);
      break;
    case OverviewTouchSwipeAction::WorkspaceNext:
    case OverviewTouchSwipeAction::WorkspacePrev:
      if (m_desktops.size () > 1 && m_desktop_active >= 0) {
        const int step =
            (action == OverviewTouchSwipeAction::WorkspaceNext) ? 1 : -1;
        const int target = m_desktop_active + step;
        if (target >= 0 &&
            target < static_cast<int> (m_desktops.size ())) {
          switch_workspace_from_user (target);
          handled = true;
        }
      }
      break;
    case OverviewTouchSwipeAction::AppGridNextPage:
      if (m_app_grid != nullptr) {
        app_grid_next_page (m_app_grid);
        handled = true;
      }
      break;
    case OverviewTouchSwipeAction::AppGridPrevPage:
      if (m_app_grid != nullptr) {
        app_grid_prev_page (m_app_grid);
        handled = true;
      }
      break;
    case OverviewTouchSwipeAction::OpenAppGrid:
      if (!m_app_grid_mode) {
        on_dash_show_apps_clicked (nullptr);
        handled = true;
      }
      break;
    case OverviewTouchSwipeAction::CloseAppGrid:
      if (m_app_grid_mode) {
        on_dash_show_apps_clicked (nullptr);
        handled = true;
      }
      break;
    case OverviewTouchSwipeAction::DismissOverview:
      if (!m_app_grid_mode) {
        if (is_remote_peek_active ()) {
          exit_remote_monitor_peek (true);
          handled = true;
        } else {
          dismiss ("touch-swipe");
          handled = true;
        }
      }
      break;
    case OverviewTouchSwipeAction::None:
      break;
  }
  if (handled) {
    m_last_touch_swipe_us = now_us;
    m_drag_end_us = now_us;
  }
  return handled;
}

bool OverviewView::is_any_swipe_active () const
{
  return m_swipe_v_active || m_swipe_h_active || m_swipe_peek_active ||
         m_peek_snap_source != 0 || m_swipe_render_source != 0;
}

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
             "panel_draws=%d\n",
             static_cast<unsigned long long> (fstats.frames),
             static_cast<unsigned long long> (fstats.dropped_frames),
             fstats.drop_threshold_ms, fstats.target_refresh_hz,
             fstats.avg_frame_ms, fstats.p95_frame_ms, fstats.max_frame_ms,
             m_anim_tick_cpu_max_us / 1000.0,
             m_anim_dwm_flush_max_us / 1000.0,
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
    m_search_mode || m_folder_dialog_open) {
  return false;
}
if (m_swipe_v_active)
  end_vertical_swipe (time_ms, true);
if (m_swipe_peek_active)
  end_peek_swipe (time_ms, true);
if (m_peek_snap_source != 0)
  cancel_peek_snap (true);

if (for_app_grid && m_app_grid_mode && m_app_grid != nullptr) {
  if (!app_grid_swipe_begin (m_app_grid, is_touchpad, distance_units, time_ms))
    return false;
  m_swipe_h_active = true;
  m_swipe_h_is_touchpad = is_touchpad;
  m_swipe_h_app_grid = true;
  if (std::fabs (initial_delta) > 1e-6)
    app_grid_swipe_update (m_app_grid, initial_delta, time_ms);
  return true;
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
      app_grid_clip_capture_page0_now (m_app_grid_clip, false);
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
      app_grid_clip_capture_page0_now (m_app_grid_clip, false);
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

void OverviewView::schedule_delayed_rebuild (guint delay_ms, HWND close_target)
{
cancel_delayed_rebuild ();
m_pending_close_hwnd = close_target;
m_close_rebuild_timer =
    g_timeout_add (delay_ms, delayed_rebuild_static_cb, this);
}

void OverviewView::recenter_thumbs_and_shift_minis ()
{
if (m_thumbs == nullptr || m_root == nullptr || m_window == nullptr ||
    !m_thumbs_has_pills)
  return;
const int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
const int mw = static_cast<int> (
    std::max<LONG> (m_bg_full.right - m_bg_full.left, 1));
const int tw_log = overview_thumbs_get_width (m_thumbs);
const int th_log = overview_thumbs_get_height (m_thumbs);
if (tw_log <= 0 || th_log <= 0)
  return;
const bool had_prev = (m_thumbs_rect.right > m_thumbs_rect.left);
const CenteredThumbsShift shift = compute_centered_thumbs_shift (
    mw, tw_log, scale, m_thumbs_rect.left, had_prev);
const int ty_px = m_thumbs_rect.top;
m_thumbs_rect.left = shift.new_x_phys;
m_thumbs_rect.right = shift.new_x_phys + tw_log * scale;
m_thumbs_rect.bottom = ty_px + th_log * scale;
gtk_fixed_move (GTK_FIXED (m_root), m_thumbs, shift.new_x_logical,
                ty_px / scale);
if (shift.delta_x_phys != 0 && !m_mini_slots.empty ()) {
  for (MiniSlot &m : m_mini_slots)
    OffsetRect (&m.rect, shift.delta_x_phys, 0);
  sync_mini_previews_visibility (m_mini_target_opacity);
}
sync_remote_mini_previews ();
}

void OverviewView::stop_drag_ws_shrink_anim (bool snap_restore_hide)
{
if (m_drag_ws_shrink_source != 0 && m_window != nullptr) {
  gtk_widget_remove_tick_callback (m_window, m_drag_ws_shrink_source);
  m_drag_ws_shrink_source = 0;
}
const bool was_restoring = m_drag_ws_restoring;
m_drag_ws_restoring = false;
if (snap_restore_hide && (was_restoring || m_drag_thumbs_revealed)) {
  m_drag_thumbs_revealed = false;
  m_thumbs_has_pills = false;
  if (m_thumbs != nullptr) {
    overview_thumbs_clear_remote_targets_immediate (m_thumbs);
    gtk_widget_set_opacity (m_thumbs, 0.0);
    gtk_widget_set_visible (m_thumbs, FALSE);
  }
  destroy_mini_previews ();
  m_thumbs_rect = {0, 0, 0, 0};
  if (!m_ws_picker_boxes.empty () && !m_app_grid_mode && !m_search_mode)
    apply_ws_boxes (m_ws_picker_boxes, false);
  for (size_t i = 0; i < m_slots.size (); ++i) {
    if (static_cast<int> (i) == m_drag_slot)
      continue;
    apply_thumb_rect (m_slots[i], m_slots[i].picker_rect,
                      m_slots[i].current_opacity, false);
  }
}
}

void OverviewView::start_drag_ws_shrink_anim (bool reveal)
{
if (m_window == nullptr || m_ws_picker_boxes.empty ())
  return;
if (m_drag_ws_shrink_source != 0) {
  gtk_widget_remove_tick_callback (m_window, m_drag_ws_shrink_source);
  m_drag_ws_shrink_source = 0;
}
const int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
const int mw = static_cast<int> (
    std::max<LONG> (m_bg_full.right - m_bg_full.left, 1));
const int wa_h = static_cast<int> (
    std::max<LONG> (m_bg_full.bottom - m_bg_full.top, 1));
const int ws_count = static_cast<int> (m_ws_picker_boxes.size ());
const int active_ws = std::clamp (m_desktop_active, 0, std::max (ws_count - 1, 0));

m_drag_ws_from_boxes =
    (m_ws_cur_boxes.size () == m_ws_picker_boxes.size ())
        ? m_ws_cur_boxes
        : m_ws_picker_boxes;
m_drag_ws_to_boxes.resize (static_cast<size_t> (ws_count));

if (reveal) {
  const int spacing = static_cast<int> (wa_h * kVerticalSpacingRatio + 0.5);
  const int thumb_adjust = static_cast<int> (spacing * kThumbnailsAdjustTop + 0.5);
  const int thumb_adjust_bottom =
      static_cast<int> (spacing * kThumbnailsAdjustBottom + 0.5);
  const int thumbs_h =
      (m_thumbs != nullptr) ? (overview_thumbs_get_height (m_thumbs) * scale) : 0;
  const int avail_bottom = m_dash_top - spacing;
  const int box_top =
      m_search_rect.bottom + thumb_adjust + thumbs_h + thumb_adjust_bottom;
  const int avail_picker_h = std::max (avail_bottom - box_top, 72);
  const bool peeking_remote = is_remote_peek_active ();
  int content_mw = mw;
  int content_wa_h = wa_h;
  if (peeking_remote && m_content_mon_rect.right > m_content_mon_rect.left &&
      m_content_mon_rect.bottom > m_content_mon_rect.top) {
    content_mw = static_cast<int> (m_content_mon_rect.right -
                                   m_content_mon_rect.left);
    int content_panel = m_panel_height;
    for (const auto &up : g_views) {
      if (up && up->m_monitor == m_peek_monitor && up->m_panel_height > 0) {
        content_panel = up->m_panel_height;
        break;
      }
    }
    content_wa_h = std::max (
        static_cast<int> (m_content_mon_rect.bottom -
                          m_content_mon_rect.top) -
            content_panel,
        1);
  }
  const double wa_aspect =
      static_cast<double> (content_mw) / static_cast<double> (content_wa_h);
  const int picker_side_margin = std::max (spacing, 36 * scale);
  const int max_picker_w =
      peeking_remote ? std::max (72, mw - 2 * picker_side_margin) : mw;
  const winome::FittedAspectSize picker_sz =
      winome::fit_aspect_size_in_bounds (wa_aspect, max_picker_w,
                                         avail_picker_h, 72);
  const int picker_ws_w = picker_sz.width;
  const int picker_ws_h = picker_sz.height;
  const int picker_ws_x = (mw - picker_ws_w) / 2;
  const int picker_ws_y = box_top + (avail_picker_h - picker_ws_h) / 2;
  const RECT shrunk_base = {picker_ws_x, picker_ws_y,
                            picker_ws_x + picker_ws_w,
                            picker_ws_y + picker_ws_h};
  for (int d = 0; d < ws_count; ++d) {
    m_drag_ws_to_boxes[static_cast<size_t> (d)] = picker_box_for_desktop (
        d, static_cast<double> (active_ws), shrunk_base, mw, scale);
  }
  for (SlotEntry &s : m_slots) {
    s.drag_ws_from = s.current;
    const int d = std::clamp (s.desktop_index, 0, ws_count - 1);
    const RECT &src_ws = m_ws_picker_boxes[static_cast<size_t> (d)];
    const RECT &dst_ws = m_drag_ws_to_boxes[static_cast<size_t> (d)];
    const double sw = std::max<double> (src_ws.right - src_ws.left, 1.0);
    const double sh = std::max<double> (src_ws.bottom - src_ws.top, 1.0);
    const double dw = std::max<double> (dst_ws.right - dst_ws.left, 1.0);
    const double dh = std::max<double> (dst_ws.bottom - dst_ws.top, 1.0);
    s.drag_ws_to.left = static_cast<LONG> (std::lround (
        dst_ws.left + (s.picker_rect.left - src_ws.left) * (dw / sw)));
    s.drag_ws_to.top = static_cast<LONG> (std::lround (
        dst_ws.top + (s.picker_rect.top - src_ws.top) * (dh / sh)));
    s.drag_ws_to.right = static_cast<LONG> (std::lround (
        dst_ws.left + (s.picker_rect.right - src_ws.left) * (dw / sw)));
    s.drag_ws_to.bottom = static_cast<LONG> (std::lround (
        dst_ws.top + (s.picker_rect.bottom - src_ws.top) * (dh / sh)));
  }
  m_drag_thumbs_op_from =
      (m_thumbs != nullptr) ? gtk_widget_get_opacity (m_thumbs) : 0.0;
  m_drag_thumbs_op_to = 1.0;
  m_drag_ws_restoring = false;
} else {
  m_drag_ws_to_boxes = m_ws_picker_boxes;
  for (SlotEntry &s : m_slots) {
    s.drag_ws_from = s.current;
    s.drag_ws_to = s.picker_rect;
  }
  m_drag_thumbs_op_from =
      (m_thumbs != nullptr) ? gtk_widget_get_opacity (m_thumbs) : 0.0;
  m_drag_thumbs_op_to = 0.0;
  m_drag_ws_restoring = true;
}

m_drag_ws_shrink_start_us = g_get_monotonic_time ();
m_drag_ws_shrink_source = gtk_widget_add_tick_callback (
    m_window, drag_ws_shrink_tick_cb, this, nullptr);
}

gboolean OverviewView::drag_ws_shrink_tick (GtkWidget *widget G_GNUC_UNUSED, GdkFrameClock *clock G_GNUC_UNUSED)
{
if (m_window == nullptr || m_drag_ws_from_boxes.empty () ||
    m_drag_ws_from_boxes.size () != m_drag_ws_to_boxes.size ()) {
  m_drag_ws_shrink_source = 0;
  m_drag_ws_restoring = false;
  return G_SOURCE_REMOVE;
}
const gint64 now_us = g_get_monotonic_time ();
constexpr double kDurUs = 180000.0;
const double t = std::clamp (
    static_cast<double> (now_us - m_drag_ws_shrink_start_us) / kDurUs, 0.0,
    1.0);
const double e = ease_out_quad (t);

std::vector<RECT> cur_boxes (m_drag_ws_to_boxes.size ());
for (size_t i = 0; i < cur_boxes.size (); ++i)
  cur_boxes[i] = lerp_rect (m_drag_ws_from_boxes[i], m_drag_ws_to_boxes[i], e);
apply_ws_boxes (cur_boxes, false);

for (size_t i = 0; i < m_slots.size (); ++i) {
  if ((m_drag_active && static_cast<int> (i) == m_drag_slot) ||
      (m_drag_snapback_source != 0 &&
       static_cast<int> (i) == m_drag_snapback_slot)) {
    continue;
  }
  SlotEntry &s = m_slots[i];
  const RECT r = lerp_rect (s.drag_ws_from, s.drag_ws_to, e);
  apply_thumb_rect (s, r, s.current_opacity, false);
}

const double op = std::clamp (
    m_drag_thumbs_op_from + (m_drag_thumbs_op_to - m_drag_thumbs_op_from) * e,
    0.0, 1.0);
if (m_thumbs != nullptr)
  gtk_widget_set_opacity (m_thumbs, op);
set_mini_opacity (static_cast<BYTE> (std::lround (op * 255.0)));
sync_remote_mini_previews ();

if (t >= 1.0) {
  m_drag_ws_shrink_source = 0;
  if (m_drag_ws_restoring) {
    m_drag_ws_restoring = false;
    m_drag_thumbs_revealed = false;
    m_thumbs_has_pills = false;
    if (m_thumbs != nullptr) {
      overview_thumbs_clear_remote_targets_immediate (m_thumbs);
      gtk_widget_set_opacity (m_thumbs, 0.0);
      gtk_widget_set_visible (m_thumbs, FALSE);
    }
    destroy_mini_previews ();
    m_thumbs_rect = {0, 0, 0, 0};
    apply_ws_boxes (m_ws_picker_boxes, false);
  } else {
    if (m_thumbs != nullptr)
      gtk_widget_set_opacity (m_thumbs, 1.0);
    set_mini_opacity (255);
  }
  return G_SOURCE_REMOVE;
}
return G_SOURCE_CONTINUE;
}

void OverviewView::refresh_drag_remote_wallpapers (void)
{
if (!m_drag_active || m_thumbs == nullptr || m_drag_remote_meta.empty ())
  return;
std::vector<GdkTexture *> textures;
textures.reserve (m_drag_remote_meta.size ());
for (const auto &meta : m_drag_remote_meta) {
  if (meta.is_activate_original || meta.monitor == nullptr) {
    textures.push_back (nullptr);
    continue;
  }
  GdkTexture *wp = nullptr;
  for (const auto &up : g_views) {
    if (up && up->m_monitor == meta.monitor) {
      wp = up->own_wallpaper_thumb_texture (meta.workspace_index);
      break;
    }
  }
  if (wp == nullptr) {
    MONITORINFO rmi{};
    rmi.cbSize = sizeof (rmi);
    if (GetMonitorInfoW (meta.monitor, &rmi)) {
      const auto rdesks = ws::desktops_for_monitor (meta.monitor);
      GUID rguid{};
      if (meta.workspace_index >= 0 &&
          meta.workspace_index < static_cast<int> (rdesks.size ())) {
        rguid = rdesks[static_cast<size_t> (meta.workspace_index)].id;
      }
      if (const auto *rslot = lookup_workspace_wallpaper_slot (
              rguid, meta.monitor, rmi.rcMonitor)) {
        if (rslot->resolved.kind != winome::WallpaperKind::SolidColor &&
            rslot->asset) {
          wp = rslot->asset->thumb_tex != nullptr ? rslot->asset->thumb_tex
                                                  : rslot->asset->full_tex;
        }
      }
    }
  }
  textures.push_back (wp);
}
overview_thumbs_update_remote_wallpapers (m_thumbs, textures);
}

void OverviewView::reset_drag_state (bool restore_visuals)
{
drag_ghost_hide ();
stop_drag_ws_shrink_anim (restore_visuals);
if (m_drag_tick_source != 0 && m_window != nullptr) {
  gtk_widget_remove_tick_callback (m_window, m_drag_tick_source);
  m_drag_tick_source = 0;
}
if (m_drag_snapback_source != 0 && m_window != nullptr) {
  gtk_widget_remove_tick_callback (m_window, m_drag_snapback_source);
  m_drag_snapback_source = 0;
}
if (restore_visuals && m_drag_snapback_slot >= 0 &&
    m_drag_snapback_slot < static_cast<int> (m_slots.size ())) {
  SlotEntry &s = m_slots[static_cast<size_t> (m_drag_snapback_slot)];
  apply_thumb_rect (s, s.rect, 255);
}
if (m_drag_long_press_timer != 0) {
  g_source_remove (m_drag_long_press_timer);
  m_drag_long_press_timer = 0;
}
m_drag_long_press_menu_opened = false;
m_drag_snapback_slot = -1;
m_drag_slot = -1;
m_drag_hwnd = nullptr;
m_drag_active = false;
m_drag_is_mouse = false;
m_drag_polling_lmb = false;
m_drag_over_thumb = false;
m_drag_remote_meta.clear ();
m_press_slot_hwnd = nullptr;
m_press_slot_ws = -1;
m_drag_thumbs_revealed = false;
m_drag_last_sample_us = 0;
m_drag_vx_px_s = 0.0;
m_drag_vy_px_s = 0.0;
if (m_drag_drop_ws_peek != -1) {
  m_drag_drop_ws_peek = -1;
  if (restore_visuals)
    redraw_ws_bg ();
}
if (m_thumbs != nullptr && GTK_IS_WIDGET (m_thumbs)) {
  overview_thumbs_set_drop_target (m_thumbs, -1);
  overview_thumbs_set_remote_drop_target (m_thumbs, -1);
  overview_thumbs_clear_remote_targets_immediate (m_thumbs);
}
destroy_remote_mini_previews ();
if (m_dash != nullptr && GTK_IS_WIDGET (m_dash) && !m_folder_dialog_open)
  gtk_widget_set_opacity (m_dash, 1.0);
update_search_placeholder ();
}

void OverviewView::retarget_drag_scale (double new_target_scale, bool over_thumb)
{
m_drag_over_thumb = over_thumb;
if (std::abs (new_target_scale - m_drag_target_scale) < 0.008)
  return;
m_drag_scale_from = m_drag_cur_scale;
m_drag_target_scale = new_target_scale;
m_drag_scale_start_us = g_get_monotonic_time ();
if (m_drag_tick_source == 0 && m_window != nullptr && m_drag_active) {
  m_drag_tick_source = gtk_widget_add_tick_callback (
      m_window, drag_scale_tick_cb, this, nullptr);
}
}

bool OverviewView::update_dragged_slot_transform (gint64 now_us)
{
if (!m_drag_active || m_drag_slot < 0 ||
    m_drag_slot >= static_cast<int> (m_slots.size ()) ||
    m_window == nullptr) {
  return false;
}
const int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
double t_s = (now_us - m_drag_scale_start_us) / 1000.0 /
             static_cast<double> (kDragScaleMs);
t_s = std::clamp (t_s, 0.0, 1.0);
const double e_s = ease_out_quad (t_s);
const double cur_scale =
    m_drag_scale_from + (m_drag_target_scale - m_drag_scale_from) * e_s;
m_drag_cur_scale = cur_scale;

double t_op = (now_us - m_drag_op_start_us) / 1000.0 /
              static_cast<double> (kDragScaleMs);
t_op = std::clamp (t_op, 0.0, 1.0);
const double e_op = ease_out_quad (t_op);
const BYTE cur_op = static_cast<BYTE> (std::clamp (
    static_cast<int> (
        std::lround (255.0 + (kDraggingWindowOpacity - 255.0) * e_op)),
    64, 255));

const int orig_w = m_drag_orig_rect.right - m_drag_orig_rect.left;
const int orig_h = m_drag_orig_rect.bottom - m_drag_orig_rect.top;
const int min_w = (m_drag_over_thumb ? 22 : 48) * scale;
const int min_h = (m_drag_over_thumb ? 16 : 36) * scale;
const int dw =
    std::max (static_cast<int> (std::lround (orig_w * cur_scale)), min_w);
const int dh =
    std::max (static_cast<int> (std::lround (orig_h * cur_scale)), min_h);
// dnd.js _updateActorPosition: scale around the grab point so the preview
// never teleports to the cursor center at t=0.
const int left =
    m_drag_cur_px + static_cast<int> (std::lround (m_drag_offset_x * cur_scale));
const int top =
    m_drag_cur_py + static_cast<int> (std::lround (m_drag_offset_y * cur_scale));
RECT moved{left, top, left + dw, top + dh};

// Cross-monitor seamless drag ghost (#42): when the dragged preview crosses
// outside this monitor's bounds (or the cursor enters another monitor), hand
// off rendering to the floating virtual-desktop DWM ghost HWND so there is
// zero clipping at the monitor seam.
POINT cursor_pt{};
HMONITOR cur_mon = nullptr;
const bool have_cursor = (GetCursorPos (&cursor_pt) != FALSE);
if (have_cursor)
  cur_mon = MonitorFromPoint (cursor_pt, MONITOR_DEFAULTTONULL);
const bool outside_self =
    (cur_mon != nullptr && cur_mon != resolve_monitor ()) ||
    moved.left < 0 || moved.right > m_monitor_w ||
    moved.top < 0 || moved.bottom > (m_monitor_h - m_panel_height);
SlotEntry &slot = m_slots[static_cast<size_t> (m_drag_slot)];
if (outside_self && have_cursor && slot.target != nullptr) {
  RECT screen_rc{};
  if (cur_mon != nullptr && cur_mon != resolve_monitor ()) {
    const LONG sl =
        cursor_pt.x + static_cast<LONG> (std::lround (m_drag_offset_x * cur_scale));
    const LONG st =
        cursor_pt.y + static_cast<LONG> (std::lround (m_drag_offset_y * cur_scale));
    screen_rc = RECT{sl, st, sl + dw, st + dh};
  } else {
    screen_rc = RECT{m_mon_rect.left + moved.left,
                     m_mon_rect.top + m_panel_height + moved.top,
                     m_mon_rect.left + moved.right,
                     m_mon_rect.top + m_panel_height + moved.bottom};
  }
  if (drag_ghost_update (slot.target, screen_rc, cur_op,
                         slot.has_source_rect ? &slot.base_source_rect : nullptr,
                         slot.has_source_rect)) {
    apply_thumb_rect (slot, moved, 0);
    return t_s < 1.0 || t_op < 1.0;
  }
}
drag_ghost_hide ();
apply_thumb_rect (slot, moved, cur_op);
return t_s < 1.0 || t_op < 1.0;
}

bool OverviewView::is_primary_mouse_button_down (void)
{
const int vk = (GetSystemMetrics (SM_SWAPBUTTON) != 0) ? VK_RBUTTON : VK_LBUTTON;
return (GetAsyncKeyState (vk) & 0x8000) != 0;
}

void OverviewView::flush_pending_post_drag_rebuild (void)
{
if (!m_pending_post_drag_rebuild || m_drag_active || m_drag_slot >= 0 ||
    m_drag_snapback_source != 0) {
  return;
}
m_pending_post_drag_rebuild = false;
if (m_window != nullptr && gtk_widget_get_visible (m_window) && m_placed &&
    m_target_state != ControlsState::HIDDEN && overview_active () &&
    m_place_idle_source == 0) {
  m_place_idle_source = g_idle_add_full (
      G_PRIORITY_HIGH_IDLE, overview_place_idle_cb, this, nullptr);
}
}

gboolean OverviewView::drag_scale_tick (GtkWidget *widget G_GNUC_UNUSED, GdkFrameClock *clock, gpointer user_data G_GNUC_UNUSED)
{
if (!m_drag_active || m_drag_slot < 0) {
  m_drag_tick_source = 0;
  return G_SOURCE_REMOVE;
}
if (m_drag_polling_lmb) {
  if (g_get_monotonic_time () < m_touch_multi_lock_until_us) {
    reset_drag_state (true);
    flush_pending_post_drag_rebuild ();
    return G_SOURCE_REMOVE;
  }
  POINT screen_pt{};
  int cur_px = m_drag_cur_px;
  int cur_py = m_drag_cur_py;
  if (GetCursorPos (&screen_pt)) {
    if (m_hwnd != nullptr && IsWindow (m_hwnd)) {
      POINT client_pt = screen_pt;
      if (ScreenToClient (m_hwnd, &client_pt)) {
        cur_px = static_cast<int> (client_pt.x);
        cur_py = static_cast<int> (client_pt.y);
      }
    } else {
      cur_px = static_cast<int> (screen_pt.x - m_mon_rect.left);
      cur_py = static_cast<int> (screen_pt.y - m_mon_rect.top - m_panel_height);
    }
  }
  if (!is_primary_mouse_button_down ()) {
    m_drag_polling_lmb = false;
    m_drag_cur_px = cur_px;
    m_drag_cur_py = cur_py;
    complete_drag_drop (cur_px, cur_py);
    return G_SOURCE_REMOVE;
  }
  if (cur_px != m_drag_cur_px || cur_py != m_drag_cur_py) {
    m_drag_cur_px = cur_px;
    m_drag_cur_py = cur_py;
    update_active_drag_position (cur_px, cur_py);
  }
}
const gint64 now = gdk_frame_clock_get_frame_time (clock);
update_dragged_slot_transform (now);
return G_SOURCE_CONTINUE;
}

gboolean OverviewView::drag_snapback_tick (GtkWidget *widget G_GNUC_UNUSED, GdkFrameClock *clock, gpointer user_data G_GNUC_UNUSED)
{
if (m_target_state == ControlsState::HIDDEN || m_app_grid_mode ||
    m_drag_snapback_slot < 0 ||
    m_drag_snapback_slot >= static_cast<int> (m_slots.size ())) {
  m_drag_snapback_slot = -1;
  m_drag_snapback_source = 0;
  return G_SOURCE_REMOVE;
}
const gint64 now = gdk_frame_clock_get_frame_time (clock);
double t = (now - m_drag_snapback_start_us) / 1000.0 /
           static_cast<double> (kDragSnapBackMs);
t = std::clamp (t, 0.0, 1.0);
const double e = ease_out_quad (t);
SlotEntry &s = m_slots[static_cast<size_t> (m_drag_snapback_slot)];
RECT cur = lerp_rect (m_drag_snapback_from, s.rect, e);
BYTE op = static_cast<BYTE> (std::clamp (
    static_cast<int> (std::lround (
        m_drag_snapback_from_op + (255.0 - m_drag_snapback_from_op) * e)),
    0, 255));
apply_thumb_rect (s, cur, op);
if (t >= 1.0) {
  apply_thumb_rect (s, s.rect, 255);
  m_drag_snapback_slot = -1;
  m_drag_snapback_source = 0;
  // Restore canonical back-to-front DWM thumbnail Z-order once the cancelled
  // drag settles so the dragged thumbnail does not remain above frontmost
  // windows when Overview later closes or another window is activated.
  if (m_thumbs_zorder_dirty)
    reorder_active_workspace_thumbs ();
  if (!m_app_grid_mode && m_target_state == ControlsState::WINDOW_PICKER)
    set_hover (slot_at_cursor ());
  flush_pending_post_drag_rebuild ();
  return G_SOURCE_REMOVE;
}
return G_SOURCE_CONTINUE;
}

int OverviewView::resolve_drag_drop_workspace (int px, int py, int scale, int *out_thumb_pill, int *out_peek_ws)
{
if (out_thumb_pill != nullptr)
  *out_thumb_pill = -1;
if (out_peek_ws != nullptr)
  *out_peek_ws = -1;

// 1. ThumbnailsBox pills at the top (workspaceThumbnail.js handleDragOver).
if (m_thumbs != nullptr && m_thumbs_rect.right > m_thumbs_rect.left) {
  const int pad = 8 * scale;
  if (px >= m_thumbs_rect.left - pad && px <= m_thumbs_rect.right + pad &&
      py >= m_thumbs_rect.top - pad && py <= m_thumbs_rect.bottom + pad) {
    double lx = static_cast<double> (px - m_thumbs_rect.left) / scale;
    double ly = static_cast<double> (py - m_thumbs_rect.top) / scale;
    int pill = overview_thumbs_drop_target_at (m_thumbs, lx, ly);
    if (pill >= 0) {
      if (out_thumb_pill != nullptr)
        *out_thumb_pill = pill;
      return pill;
    }
  }
}

// 2. Peeking adjacent workspaces on the left/right edges (or miniature
//    workspaces in APP_GRID) (workspace.js Workspace.handleDragOver /
//    acceptDrop). Match either when the pointer is inside the adjacent
//    workspace box / side margin, or when the dragged window preview
//    significantly overlaps the adjacent workspace box.
const int active_ws = std::max (m_desktop_active, 0);
const RECT dragged_rect =
    (m_drag_slot >= 0 && m_drag_slot < static_cast<int> (m_slots.size ()))
        ? m_slots[static_cast<size_t> (m_drag_slot)].current
        : RECT{px, py, px + 1, py + 1};
const int dragged_w = std::max<int> (dragged_rect.right - dragged_rect.left, 1);

for (int d = 0; d < static_cast<int> (m_ws_cur_boxes.size ()); ++d) {
  if (d == active_ws)
    continue;
  const RECT &b = m_ws_cur_boxes[static_cast<size_t> (d)];
  if (b.right <= 0 || b.left >= m_monitor_w)
    continue;
  bool hit = (px >= b.left && px < b.right && py >= b.top && py < b.bottom);
  if (!hit && !m_app_grid_mode &&
      py >= m_bg_picker.top && py < m_bg_picker.bottom) {
    if (d == active_ws - 1 &&
        (px < m_bg_picker.left ||
         dragged_rect.left < b.right - dragged_w / 4)) {
      hit = true;
    } else if (d == active_ws + 1 &&
               (px >= m_bg_picker.right ||
                dragged_rect.right > b.left + dragged_w / 4)) {
      hit = true;
    }
  }
  if (hit) {
    if (out_peek_ws != nullptr)
      *out_peek_ws = d;
    if (out_thumb_pill != nullptr)
      *out_thumb_pill = d;
    return d;
  }
}
return -1;
}

gboolean OverviewView::slot_drag_long_press_timeout_cb (gpointer ud)
{
auto *self = static_cast<OverviewView *> (ud);
if (self == nullptr)
  return G_SOURCE_REMOVE;
self->m_drag_long_press_timer = 0;
if (!self->is_open () || self->m_search_mode || self->m_app_grid_mode ||
    self->m_drag_active || self->m_drag_slot < 0 ||
    self->m_drag_hwnd == nullptr || !IsWindow (self->m_drag_hwnd) ||
    self->m_window == nullptr) {
  return G_SOURCE_REMOVE;
}
self->m_drag_long_press_menu_opened = true;
self->m_drag_long_press_menu_us = g_get_monotonic_time ();
if (self->m_wmptr_lp_active)
  self->m_wmptr_lp_menu_opened = true;
self->show_window_slot_context_menu (
    self->m_drag_hwnd, self->m_drag_press_lx, self->m_drag_press_ly);
return G_SOURCE_REMOVE;
}

void OverviewView::on_drag_begin (GtkGestureDrag *drag, double x, double y, gpointer user_data G_GNUC_UNUSED)
{
reset_drag_state ();
m_drag_end_us = 0;

if (g_get_monotonic_time () < m_touch_multi_lock_until_us ||
    m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005 ||
    m_folder_dialog_open || m_desktops.empty () || m_window == nullptr ||
    m_target_state == ControlsState::HIDDEN || !overview_active ()) {
  gtk_gesture_set_state (GTK_GESTURE (drag), GTK_EVENT_SEQUENCE_DENIED);
  return;
}

// If the finger already lifted right after WM_POINTERDOWN long-press opened
// the context menu, Windows synthesizes a trailing WM_LBUTTONDOWN+UP tap:
// ignore it here so it neither closes the menu nor arms a duplicate timer.
if (!m_wmptr_synth_drag && m_wmptr_lp_up_us > 0 &&
    (g_get_monotonic_time () - m_wmptr_lp_up_us) < 400000) {
  gtk_gesture_set_state (GTK_GESTURE (drag), GTK_EVENT_SEQUENCE_DENIED);
  return;
}

if (m_switch_source != 0)
  switch_finish (false);
set_hover (-1, true, false);
reset_drag_state (false);
const bool preserve_wmptr_menu =
    ((m_wmptr_lp_menu_opened || m_wmptr_synth_drag) &&
     m_window_menu_popover != nullptr);
// Keep m_wmptr_lp_menu_opened intact while the finger is still down so
// dragging after Windows cancels touch-to-mouse (>750ms) still hands off to
// synthetic drag, and lifting without dragging ALWAYS suppresses trailing tap.
if (!preserve_wmptr_menu)
  close_window_slot_context_menu ();
if (g_live_wallpaper_owner == this &&
    winome::should_pause_live_wallpaper_for_animation (
        is_dcomp_wallpaper_active (), g_live_wallpaper_gpu_active)) {
  live_wallpaper_set_paused (true);
}

int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
int px = (int)(x * scale);
int py = (int)(y * scale);
if (py < 0 || py >= m_dash_top ||
    (px >= m_search_rect.left && px < m_search_rect.right &&
     py >= m_search_rect.top && py < m_search_rect.bottom) ||
    (m_thumbs_rect.right > m_thumbs_rect.left &&
     px >= m_thumbs_rect.left && px < m_thumbs_rect.right &&
     py >= m_thumbs_rect.top && py < m_thumbs_rect.bottom)) {
  gtk_gesture_set_state (GTK_GESTURE (drag), GTK_EVENT_SEQUENCE_DENIED);
  return;
}

const int active_ws = std::max (m_desktop_active, 0);
for (int i = 0; i < (int)m_slots.size (); ++i) {
  if (m_slots[i].desktop_index != active_ws)
    continue;
  const RECT r = slot_display_rect (i);
  if (px >= r.left && px < r.right && py >= r.top && py < r.bottom) {
    // Keep the hover scale/overlay intact until actual drag travel starts
    // so fast clicks never shrink the slot out from under the cursor.
    m_drag_slot = i;
    m_drag_hwnd = m_slots[i].target;
    {
      GdkEvent *ev = gtk_event_controller_get_current_event (
          GTK_EVENT_CONTROLLER (drag));
      m_drag_is_mouse =
          !m_wmptr_synth_drag &&
          (ev != nullptr && gdk_event_get_event_type (ev) == GDK_BUTTON_PRESS &&
           !gdk_event_get_pointer_emulated (ev));
    }
    m_drag_polling_lmb = false;
    m_press_slot_hwnd = m_slots[i].target;
    m_press_slot_ws = active_ws;
    m_drag_orig_rect = m_slots[i].rect;
    m_drag_start_px = px;
    m_drag_start_py = py;
    m_drag_press_lx = x;
    m_drag_press_ly = y;
    m_drag_cur_px = px;
    m_drag_cur_py = py;
    m_drag_long_press_menu_opened = preserve_wmptr_menu;
    if (!preserve_wmptr_menu) {
      if (m_drag_long_press_menu_us > 0 &&
          (g_get_monotonic_time () - m_drag_long_press_menu_us) >= 600000) {
        m_drag_long_press_menu_us = 0;
      }
      m_drag_long_press_timer = g_timeout_add (
          kLongPressMenuDelayMs, slot_drag_long_press_timeout_cb, this);
    }
    m_drag_offset_x = m_drag_orig_rect.left - px;
    m_drag_offset_y = m_drag_orig_rect.top - py;
    const int orig_w = m_drag_orig_rect.right - m_drag_orig_rect.left;
    const int orig_h = m_drag_orig_rect.bottom - m_drag_orig_rect.top;
    const int max_dim = std::max (orig_w, orig_h);
    m_drag_base_scale =
        max_dim > 0
            ? std::clamp (static_cast<double> (kWindowDndSize * scale) /
                              max_dim,
                          0.38, 0.82)
            : 0.65;
    m_drag_scale_from = 1.0;
    m_drag_cur_scale = 1.0;
    m_drag_target_scale = m_drag_base_scale;
    m_drag_over_thumb = false;
    return;
  }
}
gtk_gesture_set_state (GTK_GESTURE (drag), GTK_EVENT_SEQUENCE_DENIED);
}

void OverviewView::on_drag_update (GtkGestureDrag *drag G_GNUC_UNUSED, double dx, double dy, gpointer user_data G_GNUC_UNUSED)
{
if (g_get_monotonic_time () < m_touch_multi_lock_until_us) {
  reset_drag_state (true);
  return;
}
if (m_drag_slot < 0 || m_drag_slot >= (int)m_slots.size () ||
    m_window == nullptr)
  return;

int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
m_drag_cur_px = m_drag_start_px + (int)(dx * scale);
m_drag_cur_py = m_drag_start_py + (int)(dy * scale);

if (!m_drag_active) {
  if (!should_start_overview_slot_drag (dx, dy, 10.0))
    return;
  if (m_drag_long_press_timer != 0) {
    g_source_remove (m_drag_long_press_timer);
    m_drag_long_press_timer = 0;
  }
  if (m_wmptr_lp_timer != 0) {
    g_source_remove (m_wmptr_lp_timer);
    m_wmptr_lp_timer = 0;
  }
  if (!m_wmptr_synth_drag) {
    m_wmptr_lp_pid = 0;
    m_wmptr_lp_active = false;
    m_wmptr_lp_menu_opened = false;
  }
  if (m_drag_long_press_menu_opened) {
    close_window_slot_context_menu ();
    m_drag_long_press_menu_opened = false;
    m_drag_long_press_menu_us = 0;
  }
  m_drag_active = true;
  update_search_placeholder ();
  // Match upstream dash.js _onWindowDragBegin(): dim Dash to 50% opacity.
  if (m_dash != nullptr && !m_folder_dialog_open) {
    tween_opacity (m_dash, gtk_widget_get_opacity (m_dash), 0.5, 125,
                   Ease::ease_out_quad);
  }
  // Claim the gesture sequence so GtkGestureClick (on_click_released, which
  // runs before on_drag_end on button release) does not misinterpret the
  // drop release over a peeking workspace as a workspace-switch click.
  if (drag != nullptr)
    gtk_gesture_set_state (GTK_GESTURE (drag), GTK_EVENT_SEQUENCE_CLAIMED);
  set_hover (-1, true);
  promote_slot_thumb_to_top (m_slots[m_drag_slot]);
  m_drag_scale_start_us = g_get_monotonic_time ();
  m_drag_op_start_us = m_drag_scale_start_us;
  m_drag_scale_from = 1.0;
  m_drag_cur_scale = 1.0;
  m_drag_target_scale = m_drag_base_scale;
  m_drag_over_thumb = false;
  m_drag_last_sample_px = m_drag_cur_px;
  m_drag_last_sample_py = m_drag_cur_py;
  m_drag_last_sample_us = m_drag_scale_start_us;
  m_drag_vx_px_s = 0.0;
  m_drag_vy_px_s = 0.0;

  // Reveal hidden workspace thumbnails (e.g. 2 dynamic workspaces) with a
  // smooth workspace shrink animation + mini-window preview fade-in, and
  // dynamically append other monitors' workspace pills (with live DWM window
  // mini-previews) or, during remote-monitor peek, an "Activate on Original
  // Screen" drop pill + this monitor's workspaces (Item 29).
  if (m_thumbs != nullptr) {
    const auto monitors = enumerate_monitors ();
    const HMONITOR self_mon = resolve_monitor ();
    const bool peeking = is_remote_peek_active ();
    std::vector<RemoteMonitorThumbTarget> remote_targets;
    if (peeking) {
      RemoteMonitorThumbTarget act_orig;
      act_orig.monitor = m_peek_monitor;
      act_orig.workspace_index = m_peek_ws_index;
      act_orig.badge_label =
          winome::tr ("Activate on Screen", "在原屏幕激活");
      act_orig.is_activate_original = true;
      remote_targets.push_back (std::move (act_orig));

      const int self_num = monitor_display_number (self_mon);
      const int self_ws_cnt = std::max (1, ws::count_for_monitor (self_mon));
      const double self_pw = static_cast<double> (
          std::max<LONG> (m_bg_full.right - m_bg_full.left, 1));
      const double self_ph = static_cast<double> (
          std::max<LONG> (m_bg_full.bottom - m_bg_full.top, 1));
      const int max_self = std::min (self_ws_cnt, 3);
      for (int w = 0; w < max_self; ++w) {
        RemoteMonitorThumbTarget rt;
        rt.monitor = self_mon;
        rt.workspace_index = w;
        rt.badge_label =
            std::to_string (self_num) + "·" + std::to_string (w + 1);
        // Always query THIS monitor's own wallpaper (never the peeked monitor's!).
        rt.wallpaper = own_wallpaper_thumb_texture (w);
        rt.porthole_w = self_pw;
        rt.porthole_h = self_ph;
        remote_targets.push_back (std::move (rt));
      }
    } else {
      int mon_num = 0;
      for (const auto &mi : monitors) {
        ++mon_num;
        if (mi.hmonitor == nullptr || mi.hmonitor == self_mon)
          continue;
        const int ws_cnt = std::max (1, ws::count_for_monitor (mi.hmonitor));
        const OverviewView *remote_view = nullptr;
        int remote_panel = m_panel_height;
        for (const auto &up : g_views) {
          if (up && up->m_monitor == mi.hmonitor) {
            remote_view = up.get ();
            if (up->m_panel_height > 0)
              remote_panel = up->m_panel_height;
            break;
          }
        }
        const auto remote_desktops = ws::desktops_for_monitor (mi.hmonitor);
        const double rpw = static_cast<double> (
            std::max<LONG> (mi.monitor_rect.right - mi.monitor_rect.left, 1));
        const double rph = static_cast<double> (std::max<LONG> (
            (mi.monitor_rect.bottom - mi.monitor_rect.top) - remote_panel, 1));
        const int max_per_mon = std::min (ws_cnt, 3);
        for (int w = 0; w < max_per_mon; ++w) {
          GdkTexture *remote_wp = nullptr;
          if (remote_view != nullptr) {
            // Query the remote view's OWN monitor wallpaper so it never
            // leaks whatever monitor that view happens to be peeking!
            remote_wp = remote_view->own_wallpaper_thumb_texture (w);
          } else {
            GUID rguid{};
            if (w < static_cast<int> (remote_desktops.size ()))
              rguid = remote_desktops[static_cast<size_t> (w)].id;
            if (const auto *rslot = lookup_workspace_wallpaper_slot (
                    rguid, mi.hmonitor, mi.monitor_rect)) {
              if (rslot->resolved.kind != winome::WallpaperKind::SolidColor &&
                  rslot->asset) {
                remote_wp = rslot->asset->thumb_tex != nullptr
                                ? rslot->asset->thumb_tex
                                : rslot->asset->full_tex;
              }
            }
          }
          RemoteMonitorThumbTarget rt;
          rt.monitor = mi.hmonitor;
          rt.workspace_index = w;
          rt.badge_label =
              std::to_string (mon_num) + "·" + std::to_string (w + 1);
          rt.wallpaper = remote_wp;
          rt.porthole_w = rpw;
          rt.porthole_h = rph;
          remote_targets.push_back (std::move (rt));
        }
      }
    }
    const bool should_reveal_thumbs =
        !m_thumbs_has_pills && !m_desktops.empty () &&
        (ws::can_manage_workspaces () || !remote_targets.empty ());
    if (should_reveal_thumbs) {
      const int wa_h = static_cast<int> (
          std::max<LONG> (m_bg_full.bottom - m_bg_full.top, 1));
      const int mw = static_cast<int> (
          std::max<LONG> (m_bg_full.right - m_bg_full.left, 1));
      const int box_h = static_cast<int> (wa_h * kMaxThumbnailScale) / scale;
      const double panel_ratio =
          (m_panel_height > 0 && wa_h > 0)
              ? (static_cast<double> (m_panel_height) / static_cast<double> (wa_h))
              : 0.0;
      const double pill_pw = static_cast<double> (
          (peeking && m_content_mon_rect.right > m_content_mon_rect.left)
              ? (m_content_mon_rect.right - m_content_mon_rect.left)
              : mw);
      const double pill_ph = static_cast<double> (
          (peeking && m_content_mon_rect.bottom > m_content_mon_rect.top)
              ? std::max<LONG> (
                    (m_content_mon_rect.bottom - m_content_mon_rect.top) -
                        m_panel_height,
                    1)
              : wa_h);
      overview_thumbs_repopulate (
          m_thumbs, static_cast<int> (m_desktops.size ()), m_desktop_active,
          box_h, static_cast<double> (mw) / scale, pill_pw,
          pill_ph, active_wallpaper_thumb_texture (),
          !peeking && ws::can_manage_workspaces (), true, panel_ratio);
      sync_thumbs_wallpapers ();
      m_thumbs_has_pills = overview_thumbs_get_height (m_thumbs) > 0;
      m_drag_thumbs_revealed = m_thumbs_has_pills;
      if (m_thumbs_has_pills) {
        const int spacing = static_cast<int> (wa_h * kVerticalSpacingRatio + 0.5);
        const int thumb_adjust =
            static_cast<int> (spacing * kThumbnailsAdjustTop + 0.5);
        const int tw_log = overview_thumbs_get_width (m_thumbs);
        const int th_log = overview_thumbs_get_height (m_thumbs);
        const CenteredThumbsShift shift =
            compute_centered_thumbs_shift (mw, tw_log, scale, 0, false);
        const int ty_log = (m_search_rect.bottom + thumb_adjust) / scale;
        m_thumbs_rect = RECT{shift.new_x_phys, ty_log * scale,
                             shift.new_x_phys + tw_log * scale,
                             (ty_log + th_log) * scale};
        gtk_fixed_move (GTK_FIXED (m_root), m_thumbs, shift.new_x_logical,
                        ty_log);
        m_thumbs_cur_scale = 1.0;
        m_thumbs_cur_ty = 0.0;
        m_thumbs_cur_opacity = 0.0;
        overview_thumbs_set_transform (m_thumbs, 1.0, 0.0);
        gtk_widget_set_opacity (m_thumbs, 0.0);
        gtk_widget_set_visible (m_thumbs, TRUE);
        create_mini_previews (peeking ? m_peek_monitor : self_mon,
                              peeking ? m_content_mon_rect
                                      : resolve_monitor_rect (),
                              shift.new_x_logical, ty_log, 0);
        start_drag_ws_shrink_anim (true);
      }
    }
    if (!remote_targets.empty () && m_thumbs_has_pills) {
      bool any_missing_remote_wp = false;
      m_drag_remote_meta.clear ();
      m_drag_remote_meta.reserve (remote_targets.size ());
      for (const auto &rt : remote_targets) {
        m_drag_remote_meta.push_back (
            DragRemoteMeta{rt.monitor, rt.workspace_index,
                           rt.is_activate_original});
        if (!rt.is_activate_original && rt.wallpaper == nullptr)
          any_missing_remote_wp = true;
      }
      overview_thumbs_set_remote_targets (m_thumbs, remote_targets);
      recenter_thumbs_and_shift_minis ();
      create_remote_mini_previews (remote_targets);
      if (any_missing_remote_wp) {
        // On-demand async wallpaper load for unvisited monitors (#41).
        start_workspace_wallpapers_refresh_async (false, false);
      }
    }
    if (m_drag_slot >= 0 &&
        m_drag_slot < static_cast<int> (m_slots.size ())) {
      promote_slot_thumb_to_top (m_slots[static_cast<size_t> (m_drag_slot)]);
    }
  }

  // Apply initial drag transform immediately instead of waiting an extra
  // frame for the tick callback so window dragging responds on frame 0.
  update_dragged_slot_transform (m_drag_scale_start_us);
  if (m_drag_tick_source == 0) {
    m_drag_tick_source = gtk_widget_add_tick_callback (
        m_window, drag_scale_tick_cb, this, nullptr);
  }
} else {
  update_active_drag_position (m_drag_cur_px, m_drag_cur_py);
  return;
}

update_active_drag_targets ();
}

void OverviewView::update_active_drag_position (int cur_px, int cur_py)
{
m_drag_cur_px = cur_px;
m_drag_cur_py = cur_py;
const gint64 now_us = g_get_monotonic_time ();
const double dt_s =
    static_cast<double> (now_us - m_drag_last_sample_us) / 1000000.0;
if (dt_s >= 0.004 && dt_s <= 0.25) {
  const double inst_vx =
      static_cast<double> (m_drag_cur_px - m_drag_last_sample_px) / dt_s;
  const double inst_vy =
      static_cast<double> (m_drag_cur_py - m_drag_last_sample_py) / dt_s;
  m_drag_vx_px_s = m_drag_vx_px_s * 0.45 + inst_vx * 0.55;
  m_drag_vy_px_s = m_drag_vy_px_s * 0.45 + inst_vy * 0.55;
  m_drag_last_sample_px = m_drag_cur_px;
  m_drag_last_sample_py = m_drag_cur_py;
  m_drag_last_sample_us = now_us;
} else if (dt_s > 0.25) {
  m_drag_vx_px_s = 0.0;
  m_drag_vy_px_s = 0.0;
  m_drag_last_sample_px = m_drag_cur_px;
  m_drag_last_sample_py = m_drag_cur_py;
  m_drag_last_sample_us = now_us;
}
if (m_drag_tick_source == 0)
  update_dragged_slot_transform (now_us);
update_active_drag_targets ();
}

void OverviewView::update_active_drag_targets (void)
{
if (m_window == nullptr)
  return;
const int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
POINT screen_pt{};
HMONITOR cur_mon = nullptr;
if (GetCursorPos (&screen_pt))
  cur_mon = MonitorFromPoint (screen_pt, MONITOR_DEFAULTTONULL);

if (cur_mon != nullptr && cur_mon != resolve_monitor ()) {
  if (m_thumbs != nullptr) {
    overview_thumbs_set_drop_target (m_thumbs, -1);
    overview_thumbs_set_remote_drop_target (m_thumbs, -1);
  }
  if (m_drag_drop_ws_peek != -1) {
    m_drag_drop_ws_peek = -1;
    redraw_ws_bg ();
  }
  retarget_drag_scale (m_drag_base_scale, false);
  update_dragged_slot_transform (g_get_monotonic_time ());
  set_external_drop_highlight_all (screen_pt, this);
  return;
}

clear_external_drop_highlight_all (this);

int thumb_pill = -1;
int peek_ws = -1;
resolve_drag_drop_workspace (m_drag_cur_px, m_drag_cur_py, scale, &thumb_pill,
                             &peek_ws);
int remote_pill = -1;
if (m_thumbs != nullptr && m_thumbs_has_pills) {
  const double lx =
      static_cast<double> (m_drag_cur_px - m_thumbs_rect.left) / scale;
  const double ly =
      static_cast<double> (m_drag_cur_py - m_thumbs_rect.top) / scale;
  remote_pill = overview_thumbs_remote_drop_target_at (m_thumbs, lx, ly);
  overview_thumbs_set_drop_target (m_thumbs,
                                   remote_pill >= 0 ? -1 : thumb_pill);
  overview_thumbs_set_remote_drop_target (m_thumbs, remote_pill);
}

// Shrink dragged window preview cleanly inside hovered workspace thumbnail
// pill (both local and remote monitor pills) (#50).
GdkRectangle hovered_pill_rc{};
bool over_any_thumb = false;
if (m_thumbs != nullptr && m_thumbs_has_pills) {
  if (remote_pill >= 0 &&
      overview_thumbs_get_remote_rect (m_thumbs, remote_pill,
                                       &hovered_pill_rc)) {
    over_any_thumb = true;
  } else if (thumb_pill >= 0 && peek_ws < 0 &&
             overview_thumbs_get_rect (m_thumbs, thumb_pill,
                                       &hovered_pill_rc)) {
    over_any_thumb = true;
  }
}
if (over_any_thumb && hovered_pill_rc.width > 8 && hovered_pill_rc.height > 8) {
  const int orig_w = std::max<int> (m_drag_orig_rect.right - m_drag_orig_rect.left, 1);
  const int orig_h = std::max<int> (m_drag_orig_rect.bottom - m_drag_orig_rect.top, 1);
  const double pw_px = static_cast<double> (hovered_pill_rc.width * scale) * 0.78;
  const double ph_px = static_cast<double> (hovered_pill_rc.height * scale) * 0.78;
  const double fit_scale = std::min (pw_px / orig_w, ph_px / orig_h);
  retarget_drag_scale (std::clamp (fit_scale, 0.14, m_drag_base_scale), true);
} else {
  retarget_drag_scale (m_drag_base_scale, false);
}

if (m_drag_drop_ws_peek != peek_ws) {
  m_drag_drop_ws_peek = peek_ws;
  redraw_ws_bg ();
}
}

void OverviewView::on_drag_cancel (GtkGesture *gesture G_GNUC_UNUSED, GdkEventSequence *seq G_GNUC_UNUSED)
{
if (m_drag_slot < 0)
  return;
const bool multi_locked =
    (g_get_monotonic_time () < m_touch_multi_lock_until_us);
if (winome::should_continue_drag_via_button_poll (
        m_drag_active, m_drag_is_mouse, is_primary_mouse_button_down (),
        multi_locked)) {
  // GDK Win32 dropped mouse capture/grab mid-drag while the user is still
  // physically holding the primary button down — keep tracking smoothly via
  // VBlank cursor polling until actual button release.
  m_drag_polling_lmb = true;
  if (m_drag_tick_source == 0 && m_window != nullptr) {
    m_drag_tick_source = gtk_widget_add_tick_callback (
        m_window, drag_scale_tick_cb, this, nullptr);
  }
  return;
}
if (m_drag_active)
  complete_drag_drop (m_drag_cur_px, m_drag_cur_py);
else {
  reset_drag_state (true);
  flush_pending_post_drag_rebuild ();
}
}

void OverviewView::on_drag_end (GtkGestureDrag *drag G_GNUC_UNUSED, double dx, double dy, gpointer user_data G_GNUC_UNUSED)
{
const bool multi_locked =
    (g_get_monotonic_time () < m_touch_multi_lock_until_us);
if (multi_locked) {
  reset_drag_state (true);
  flush_pending_post_drag_rebuild ();
  return;
}
if (m_drag_slot < 0)
  return;
if (winome::should_continue_drag_via_button_poll (
        m_drag_active, m_drag_is_mouse, is_primary_mouse_button_down (),
        multi_locked)) {
  m_drag_polling_lmb = true;
  if (m_drag_tick_source == 0 && m_window != nullptr) {
    m_drag_tick_source = gtk_widget_add_tick_callback (
        m_window, drag_scale_tick_cb, this, nullptr);
  }
  return;
}
if (!m_drag_active && m_drag_long_press_menu_opened) {
  m_drag_long_press_menu_us = g_get_monotonic_time ();
  reset_drag_state (false);
  return;
}
const int scale =
    m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                        : 1;
const int end_px = m_drag_start_px + (int)(dx * scale);
const int end_py = m_drag_start_py + (int)(dy * scale);
complete_drag_drop (end_px, end_py);
}

void OverviewView::complete_drag_drop (int end_px, int end_py)
{
if (m_drag_slot < 0)
  return;

drag_ghost_hide ();
if (m_drag_tick_source != 0 && m_window != nullptr) {
  gtk_widget_remove_tick_callback (m_window, m_drag_tick_source);
  m_drag_tick_source = 0;
}

const int dragged_slot = m_drag_slot;
const bool was_drag = m_drag_active;
const HWND target_hwnd = m_drag_hwnd;
const int scale =
    m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                        : 1;

const double release_vx = m_drag_vx_px_s;
const double release_vy = m_drag_vy_px_s;
const gint64 last_sample_us = m_drag_last_sample_us;
HMONITOR remote_thumb_mon = nullptr;
int remote_thumb_ws = -1;
bool remote_is_activate_orig = false;
if (was_drag && m_thumbs != nullptr && m_thumbs_has_pills) {
  const double lx =
      static_cast<double> (end_px - m_thumbs_rect.left) / scale;
  const double ly =
      static_cast<double> (end_py - m_thumbs_rect.top) / scale;
  overview_thumbs_remote_drop_target_at (
      m_thumbs, lx, ly, &remote_thumb_mon, &remote_thumb_ws,
      &remote_is_activate_orig);
}

m_drag_active = false;
m_drag_is_mouse = false;
m_drag_polling_lmb = false;
update_search_placeholder ();
m_drag_slot = -1;
m_drag_hwnd = nullptr;
m_press_slot_hwnd = nullptr;
m_press_slot_ws = -1;
m_drag_vx_px_s = 0.0;
m_drag_vy_px_s = 0.0;
m_drag_last_sample_us = 0;

if (m_drag_drop_ws_peek != -1) {
  m_drag_drop_ws_peek = -1;
  redraw_ws_bg ();
}
if (m_thumbs != nullptr) {
  overview_thumbs_set_drop_target (m_thumbs, -1);
  overview_thumbs_set_remote_drop_target (m_thumbs, -1);
}
clear_external_drop_highlight_all (this);

if (was_drag && m_dash != nullptr && !m_folder_dialog_open) {
  // Match upstream dash.js _onWindowDragEnd(): restore Dash opacity.
  tween_opacity (m_dash, gtk_widget_get_opacity (m_dash), 1.0, 125,
                 Ease::ease_in_quad);
}

if (!was_drag) {
  flush_pending_post_drag_rebuild ();
  return;
}

m_drag_end_us = g_get_monotonic_time ();

bool moved = false;
POINT screen_pt{};
const bool have_cursor = GetCursorPos (&screen_pt) != FALSE;
const bool was_peeking = is_remote_peek_active ();
const HMONITOR src_mon = was_peeking ? m_peek_monitor : resolve_monitor ();
const HMONITOR drop_mon =
    have_cursor ? MonitorFromPoint (screen_pt, MONITOR_DEFAULTTONULL)
                : nullptr;

if (remote_is_activate_orig && target_hwnd != nullptr && IsWindow (target_hwnd)) {
  const int orig_ws = (remote_thumb_ws >= 0) ? remote_thumb_ws : m_peek_ws_index;
  reset_drag_state (false);
  m_peek_monitor = nullptr;
  m_peek_ws_index = 0;
  update_search_placeholder ();
  overview_activate_window_and_close (target_hwnd, orig_ws,
                                      "remote-peek-activate-original");
  return;
}

if (remote_thumb_mon != nullptr && remote_thumb_ws >= 0 &&
    target_hwnd != nullptr && IsWindow (target_hwnd)) {
  g_suppress_ws_change_rebuild = true;
  moved = ws::transfer_window_to_monitor_workspace (
      target_hwnd, remote_thumb_mon, remote_thumb_ws, screen_pt, false);
  g_suppress_ws_change_rebuild = false;
  if (moved && was_peeking && remote_thumb_mon == resolve_monitor ()) {
    m_peek_monitor = nullptr;
    m_peek_ws_index = 0;
  }
} else if (!was_peeking && drop_mon != nullptr && drop_mon != src_mon &&
    target_hwnd != nullptr && IsWindow (target_hwnd)) {
  g_suppress_ws_change_rebuild = true;
  HMONITOR dst_mon = nullptr;
  int dst_ws = -1;
  bool dst_create = false;
  if (hit_test_any_open_view (screen_pt, this, &dst_mon, &dst_ws, &dst_create)) {
    if (dst_create && ws::create_workspace (dst_mon)) {
      const int n = ws::count_for_monitor (dst_mon);
      if (n > 0) dst_ws = n - 1;
    }
    moved = ws::transfer_window_to_monitor_workspace (
        target_hwnd, dst_mon, dst_ws, screen_pt, false);
  } else {
    // Dropped onto a monitor whose Overview is CLOSED -> transfer directly
    // onto that monitor's live active workspace at the drop cursor point.
    moved = ws::transfer_window_to_monitor_workspace (
        target_hwnd, drop_mon, ws::active_for_monitor (drop_mon),
        screen_pt, true);
  }
  g_suppress_ws_change_rebuild = false;
} else {
  int thumb_pill = -1;
  int peek_ws = -1;
  const int tgt = resolve_drag_drop_workspace (end_px, end_py, scale,
                                               &thumb_pill, &peek_ws);
  if (tgt >= 0 && target_hwnd != nullptr && IsWindow (target_hwnd)) {
    g_suppress_ws_change_rebuild = true;
    if (tgt < (int)m_desktops.size () && tgt != m_desktop_active) {
      moved = ws::move_window_to_workspace (target_hwnd, src_mon, tgt);
    } else if (tgt == (int)m_desktops.size () && ws::create_workspace (src_mon)) {
      int n = ws::count_for_monitor (src_mon);
      if (n > 0)
        moved = ws::move_window_to_workspace (target_hwnd, src_mon, n - 1);
    }
    g_suppress_ws_change_rebuild = false;
  }

  // Flick-to-monitor inertia ("向另一屏幕方向甩出窗口", Item 29): if the user
  // released with high directional velocity and sufficient travel, transfer
  // the window onto the target display (with horizontal workspace conflict
  // protection and Up->Left / Down->Right mapping for horizontal monitor rows).
  const double drag_travel = std::hypot (
      static_cast<double> (end_px - m_drag_start_px),
      static_cast<double> (end_py - m_drag_start_py));
  if (!moved && target_hwnd != nullptr && IsWindow (target_hwnd) &&
      drag_travel >= 72.0 * scale &&
      last_sample_us > 0 && (m_drag_end_us - last_sample_us) < 160000) {
    const auto monitors = enumerate_monitors ();
    if (monitors.size () > 1) {
      std::vector<FlickMonitorCandidate> cands;
      cands.reserve (monitors.size ());
      for (const auto &mi : monitors) {
        if (mi.hmonitor != nullptr && mi.hmonitor != src_mon)
          cands.push_back (FlickMonitorCandidate{mi.hmonitor, mi.monitor_rect});
      }
      const bool has_ws_left = (m_desktop_active > 0);
      const bool has_ws_right =
          (m_desktop_active >= 0 &&
           m_desktop_active + 1 < static_cast<int> (m_desktops.size ()));
      const RECT &ref_mon_rect =
          (was_peeking && m_content_mon_rect.right > m_content_mon_rect.left)
              ? m_content_mon_rect
              : m_mon_rect;
      HMONITOR flick_mon = resolve_flick_target_monitor (
          ref_mon_rect, cands, release_vx, release_vy, scale,
          has_ws_left, has_ws_right);
      if (flick_mon != nullptr) {
        g_suppress_ws_change_rebuild = true;
        moved = ws::transfer_window_to_monitor_workspace (
            target_hwnd, flick_mon, ws::active_for_monitor (flick_mon),
            screen_pt, false);
        g_suppress_ws_change_rebuild = false;
        if (moved && was_peeking && flick_mon == resolve_monitor ()) {
          m_peek_monitor = nullptr;
          m_peek_ws_index = 0;
        }
      }
    }
  }
}

if (moved) {
  reset_drag_state (false);
  m_pending_post_drag_rebuild = false;
  overview_refresh_all_open ();
  // Explorer/fullscreen apps may finish applying SWP_ASYNCWINDOWPOS & DPI
  // re-layout asynchronously; schedule follow-up Overview & Dash resyncs (#56).
  // Never interrupt a subsequent drag started within 480ms of the drop!
  schedule_dash_resync (120);
  auto schedule_ov_resync = [] (guint delay_ms) {
    auto alive = g_overview_alive;
    g_timeout_add (
        delay_ms,
        +[] (gpointer ud) -> gboolean {
          auto *guard = static_cast<std::shared_ptr<std::atomic<bool>> *> (ud);
          if (guard != nullptr && *guard &&
              (*guard)->load (std::memory_order_acquire) &&
              overview_active ()) {
            if (!any_open_view_busy_for_live_refresh ()) {
              overview_refresh_all_open ();
            } else {
              for (auto &up : g_views) {
                if (up && up->is_open () &&
                    winome::should_defer_overview_rebuild_for_drag (
                        up->m_drag_active, up->m_drag_slot)) {
                  up->m_pending_post_drag_rebuild = true;
                }
              }
            }
          }
          delete guard;
          return G_SOURCE_REMOVE;
        },
        new std::shared_ptr<std::atomic<bool>> (alive));
  };
  schedule_ov_resync (180);
  schedule_ov_resync (480);
  return;
}

// Collapse any dynamically appended remote-monitor pills smoothly (with
// live re-centering + mini-preview shift) and, if the entire thumbnail strip
// was revealed only for this drag, smoothly expand workspaces back up while
// fading out the strip.
if (m_thumbs != nullptr)
  overview_thumbs_set_remote_targets (m_thumbs, {});
if (m_drag_thumbs_revealed)
  start_drag_ws_shrink_anim (false);

// dnd.js _cancelDrag: smoothly animate the dragged preview back to its slot
// over SNAP_BACK_ANIMATION_TIME (250ms EASE_OUT_QUAD) instead of rebuilding.
if (dragged_slot >= 0 &&
    dragged_slot < static_cast<int> (m_slots.size ()) &&
    m_window != nullptr) {
  m_drag_snapback_slot = dragged_slot;
  m_drag_snapback_from = m_slots[static_cast<size_t> (dragged_slot)].current;
  m_drag_snapback_from_op =
      m_slots[static_cast<size_t> (dragged_slot)].current_opacity;
  m_drag_snapback_start_us = g_get_monotonic_time ();
  m_drag_snapback_source = gtk_widget_add_tick_callback (
      m_window, drag_snapback_tick_cb, this, nullptr);
} else {
  flush_pending_post_drag_rebuild ();
}
}

void OverviewView::acquire_overview_foreground (HWND hwnd)
{
if (hwnd == nullptr || !IsWindow (hwnd))
  return;
apply_ex_styles (hwnd);
if (GetForegroundWindow () != hwnd && !SetForegroundWindow (hwnd)) {
  // 1) Non-blocking Win32 foreground lock release FIRST: never attach our
  // GTK UI thread to a foreign window's input queue before trying zero-block
  // SendInput unlock (AttachThreadInput against a fullscreen DirectX game or
  // busy/hung app blocks our main loop for 1.5-15s).
  INPUT unlock_input = {};
  unlock_input.type = INPUT_KEYBOARD;
  unlock_input.ki.wVk = 0xFF;
  unlock_input.ki.dwExtraInfo = 0x574E4F31;  // kSyntheticWinExtra
  unlock_input.ki.dwFlags = KEYEVENTF_KEYUP;
  SendInput (1, &unlock_input, sizeof (INPUT));
  AllowSetForegroundWindow (ASFW_ANY);
  if (!SetForegroundWindow (hwnd)) {
    INPUT pair[2] = {};
    pair[0].type = INPUT_KEYBOARD;
    pair[0].ki.wVk = 0xFF;
    pair[0].ki.dwExtraInfo = 0x574E4F31;
    pair[1].type = INPUT_KEYBOARD;
    pair[1].ki.wVk = 0xFF;
    pair[1].ki.dwExtraInfo = 0x574E4F31;
    pair[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput (2, pair, sizeof (INPUT));
    AllowSetForegroundWindow (ASFW_ANY);
    BringWindowToTop (hwnd);
    SetForegroundWindow (hwnd);
  }
  // 2) Only use AttachThreadInput as a fallback for normal, responsive,
  // non-UWP, non-fullscreen Win32 windows.
  if (GetForegroundWindow () != hwnd) {
    HWND fg = GetForegroundWindow ();
    if (fg != nullptr && IsWindow (fg) && !IsHungAppWindow (fg) &&
        !is_uwp_or_shell_focus_window (fg) &&
        !winome::is_fullscreen_target_window (fg)) {
      DWORD fg_tid = GetWindowThreadProcessId (fg, nullptr);
      DWORD cur_tid = GetCurrentThreadId ();
      if (fg_tid != 0 && fg_tid != cur_tid &&
          AttachThreadInput (cur_tid, fg_tid, TRUE)) {
        BringWindowToTop (hwnd);
        SetForegroundWindow (hwnd);
        SetActiveWindow (hwnd);
        AttachThreadInput (cur_tid, fg_tid, FALSE);
      }
    }
  }
  if (GetForegroundWindow () != hwnd) {
    HWND fg = GetForegroundWindow ();
    if (!winome::is_fullscreen_target_window (fg))
      SwitchToThisWindow (hwnd, TRUE);
    if (GetForegroundWindow () != hwnd &&
        is_uwp_or_shell_focus_window (GetForegroundWindow ())) {
      // Win11 AppContainer CoreWindow (Start/Search/QuickSettings/Input)
      // and UWP ApplicationFrameWindow sometimes ignore VK=0xFF foreground
      // unlock; a synthetic VK_MENU pulse releases the foreground lock
      // without triggering a classic Win32 menu bar.
      INPUT alt_pair[2] = {};
      alt_pair[0].type = INPUT_KEYBOARD;
      alt_pair[0].ki.wVk = VK_MENU;
      alt_pair[0].ki.dwExtraInfo = 0x574E4F31;
      alt_pair[1].type = INPUT_KEYBOARD;
      alt_pair[1].ki.wVk = VK_MENU;
      alt_pair[1].ki.dwExtraInfo = 0x574E4F31;
      alt_pair[1].ki.dwFlags = KEYEVENTF_KEYUP;
      SendInput (2, alt_pair, sizeof (INPUT));
      AllowSetForegroundWindow (ASFW_ANY);
      BringWindowToTop (hwnd);
      SetForegroundWindow (hwnd);
    }
  }
}
if (GetForegroundWindow () != hwnd &&
    is_uwp_or_shell_focus_window (GetForegroundWindow ()))
  force_foreground_last_resort (hwnd);
if (GetForegroundWindow () == hwnd && GetFocus () != hwnd)
  SetFocus (hwnd);
if (GetForegroundWindow () != hwnd) {
  HWND cur_fg = GetForegroundWindow ();
  static HWND s_last_fail_target = nullptr;
  static HWND s_last_fail_fg = nullptr;
  static gint64 s_last_fail_us = 0;
  const gint64 now_us = g_get_monotonic_time ();
  if (hwnd != s_last_fail_target || cur_fg != s_last_fail_fg ||
      (now_us - s_last_fail_us) >= 2000000) {
    s_last_fail_target = hwnd;
    s_last_fail_fg = cur_fg;
    s_last_fail_us = now_us;
    g_print ("[ov-focus] acquire_foreground failed target=%p fg=%p(%s:%s)\n",
             static_cast<void *> (hwnd), static_cast<void *> (cur_fg),
             hwnd_class_utf8_diag (cur_fg).c_str (),
             hwnd_process_basename_diag (cur_fg).c_str ());
  }
}
restack_locked ();
}

GtkWidget *OverviewView::search_focus_target (void)
{
if (m_search == nullptr)
  return nullptr;
GtkWidget *delegate =
    GTK_WIDGET (gtk_editable_get_delegate (GTK_EDITABLE (m_search)));
return delegate != nullptr ? delegate : m_search;
}

bool OverviewView::is_search_focused (void)
{
if (m_window == nullptr || m_search == nullptr)
  return false;
GtkWidget *focus = gtk_window_get_focus (GTK_WINDOW (m_window));
GtkWidget *target = search_focus_target ();
return focus != nullptr &&
       (focus == target || focus == m_search ||
        gtk_widget_is_ancestor (focus, m_search));
}

void OverviewView::set_search_dormant (bool dormant)
{
if (m_search == nullptr)
  return;
const bool keep_dormant =
    dormant && m_search_raw_text.empty () && !m_search_preedit_active;
if (keep_dormant)
  gtk_widget_add_css_class (m_search, "search-dormant");
else
  gtk_widget_remove_css_class (m_search, "search-dormant");
}

void OverviewView::ensure_search_entry_focus (void)
{
if (m_window == nullptr || m_search == nullptr)
  return;
if (!is_search_focused ()) {
  gboolean ok = gtk_entry_grab_focus_without_selecting (GTK_ENTRY (m_search));
  if (!is_search_focused ()) {
    GtkWidget *cur = gtk_window_get_focus (GTK_WINDOW (m_window));
    g_print ("[ov-focus] ensure_search_entry_focus failed ok=%d focus=%p\n",
             ok ? 1 : 0, static_cast<void *> (cur));
  }
}
}

bool OverviewView::has_visible_overview_popover (void)
{
if (m_window_menu_popover != nullptr)
  return true;
if (m_app_grid != nullptr && app_grid_has_open_menu (m_app_grid))
  return true;
if (m_dash != nullptr && overview_dash_has_open_menu (m_dash))
  return true;
return false;
}

bool OverviewView::can_auto_focus_overview_search (void)
{
return m_window != nullptr && m_search != nullptr && m_placed &&
       m_target_state != ControlsState::HIDDEN && !m_folder_dialog_open &&
       winome_shell_panel_top_popover_hwnd_for_monitor (resolve_monitor ()) == nullptr &&
       !has_visible_overview_popover () &&
       !winome::NativeTaskbar::is_tray_overflow_open ();
}

void OverviewView::ensure_gtk_window_active_if_foreground (void)
{
if (m_window == nullptr || m_hwnd == nullptr || m_cloaked_for_open ||
    !m_placed || m_anim.source != 0) {
  return;
}
if (GetForegroundWindow () == m_hwnd &&
    !gtk_window_is_active (GTK_WINDOW (m_window))) {
  // Only nudge Win32 keyboard focus when already uncloaked and settled;
  // never forge synchronous WM_ACTIVATE into GDK4's Win32 WndProc.
  if (GetFocus () != m_hwnd)
    SetFocus (m_hwnd);
}
}

void OverviewView::focus_overview_window (bool focus_search)
{
const bool was_fg_and_active =
    (m_window != nullptr && m_hwnd != nullptr &&
     GetForegroundWindow () == m_hwnd &&
     gtk_window_is_active (GTK_WINDOW (m_window)));
const bool was_dormant =
    (m_search != nullptr &&
     gtk_widget_has_css_class (m_search, "search-dormant"));
const bool was_search_focused = is_search_focused ();

if (!was_fg_and_active)
  acquire_overview_foreground (m_hwnd);
if (m_window == nullptr)
  return;
// Keep GTK/IME focus armed on m_search's GtkText at all times while overview
// is open so Windows IME (VK_PROCESSKEY / WM_IME_*) binds before key 1;
// `.search-dormant` hides the blue focus ring & caret when not active.
if (m_search != nullptr) {
  set_search_dormant (!focus_search);
  ensure_search_entry_focus ();
} else if (m_focus_sink != nullptr &&
           gtk_widget_get_focusable (m_focus_sink)) {
  gtk_window_set_focus (GTK_WINDOW (m_window), m_focus_sink);
} else if (m_root != nullptr) {
  gtk_widget_grab_focus (m_root);
}
const bool now_dormant =
    (m_search != nullptr &&
     gtk_widget_has_css_class (m_search, "search-dormant"));
HWND cur_fg = GetForegroundWindow ();
const bool now_active = gtk_window_is_active (GTK_WINDOW (m_window));
const bool now_search_focused = is_search_focused ();
if (was_fg_and_active && cur_fg == m_hwnd && now_active &&
    was_dormant == now_dormant && was_search_focused == now_search_focused) {
  return;
}
g_print ("[ov-focus] focus_overview search=%d fg_ok=%d(%s) active=%d search_focus=%d\n",
         focus_search ? 1 : 0, cur_fg == m_hwnd ? 1 : 0,
         hwnd_class_utf8_diag (cur_fg).c_str (),
         now_active ? 1 : 0,
         now_search_focused ? 1 : 0);
}

void OverviewView::cancel_focus_verify (void)
{
if (m_focus_verify_timer != 0) {
  g_source_remove (m_focus_verify_timer);
  m_focus_verify_timer = 0;
}
}

bool OverviewView::should_reclaim_overview_foreground (HWND fg) const
{
if (fg == m_hwnd)
  return false;
// Never let an unfocused secondary monitor's OverviewView fight for Win32
// foreground against the focused OverviewView or an external UWP window.
if (g_focused_view != nullptr && g_focused_view != this)
  return false;
if (winome::NativeTaskbar::is_tray_overflow_open () ||
    is_native_tray_or_menu_hwnd (fg)) {
  return false;
}
if (is_overview_chrome_or_panel_hwnd (fg) || fg == nullptr ||
    fg == g_prev_foreground_hwnd || is_shell_core_window (fg) ||
    (g_focused_view == this && is_desktop_staging_window (fg))) {
  return true;
}
// If an external non-shell window on this same monitor stole Win32
// foreground while the topmost Overview is open and covering the monitor
// (e.g. a tray app summoned from Quick Settings), reclaim focus so Esc,
// typing search, and keyboard navigation never fall through behind Overview.
if (g_focused_view == this && !is_our_process (fg) && IsWindow (fg)) {
  HMONITOR fg_mon = MonitorFromWindow (fg, MONITOR_DEFAULTTONULL);
  if (fg_mon == resolve_monitor ())
    return true;
}
return false;
}

gboolean OverviewView::focus_verify_cb (gpointer user_data G_GNUC_UNUSED)
{
m_focus_verify_timer = 0;
if (!can_auto_focus_overview_search ())
  return G_SOURCE_REMOVE;
HWND fg = GetForegroundWindow ();
if (is_native_taskview_suppression_active (g_get_monotonic_time ()) &&
    is_native_task_view_hwnd (fg)) {
  dismiss_native_task_view_if_visible ();
} else if (should_reclaim_overview_foreground (fg)) {
  acquire_overview_foreground (m_hwnd);
}
if (GetForegroundWindow () == m_hwnd) {
  ensure_gtk_window_active_if_foreground ();
  ensure_search_entry_focus ();
}
HWND after_fg = GetForegroundWindow ();
g_print ("[ov-focus] verify fg_ok=%d(%s) active=%d search_focus=%d dormant=%d\n",
         after_fg == m_hwnd ? 1 : 0,
         hwnd_class_utf8_diag (after_fg).c_str (),
         gtk_window_is_active (GTK_WINDOW (m_window)) ? 1 : 0,
         is_search_focused () ? 1 : 0,
         (m_search != nullptr &&
          gtk_widget_has_css_class (m_search, "search-dormant"))
             ? 1
             : 0);
return G_SOURCE_REMOVE;
}

void OverviewView::schedule_focus_verify (void)
{
if (m_focus_verify_timer == 0) {
  m_focus_verify_timer = g_idle_add_full (G_PRIORITY_DEFAULT_IDLE,
                                          focus_verify_static_cb, this, nullptr);
}
}

void OverviewView::recheck_overview_search_focus_on_settle (const char *tag)
{
if (!can_auto_focus_overview_search ())
  return;
HWND fg = GetForegroundWindow ();
if (is_native_taskview_suppression_active (g_get_monotonic_time ()) &&
    is_native_task_view_hwnd (fg)) {
  dismiss_native_task_view_if_visible ();
} else if (should_reclaim_overview_foreground (fg)) {
  acquire_overview_foreground (m_hwnd);
}
if (GetForegroundWindow () == m_hwnd) {
  ensure_gtk_window_active_if_foreground ();
  ensure_search_entry_focus ();
}
HWND after_fg = GetForegroundWindow ();
g_print ("[ov-focus] settle(%s) fg_ok=%d(%s) active=%d search_focus=%d dormant=%d\n",
         tag != nullptr ? tag : "?", after_fg == m_hwnd ? 1 : 0,
         hwnd_class_utf8_diag (after_fg).c_str (),
         gtk_window_is_active (GTK_WINDOW (m_window)) ? 1 : 0,
         is_search_focused () ? 1 : 0,
         (m_search != nullptr &&
          gtk_widget_has_css_class (m_search, "search-dormant"))
             ? 1
             : 0);
}

void OverviewView::focus_overview_for_search (void)
{
focus_overview_window (true);
}

void OverviewView::on_click_released (GtkGestureClick *gesture, int n_press, double x, double y, gpointer user_data)
{
(void)n_press;
(void)user_data;
guint button =
    gtk_gesture_single_get_current_button (GTK_GESTURE_SINGLE (gesture));

if (m_drag_active) {
  return;
}
if (m_drag_long_press_menu_opened ||
    (m_drag_long_press_menu_us > 0 &&
     (g_get_monotonic_time () - m_drag_long_press_menu_us) < 600000)) {
  m_drag_long_press_menu_us = 0;
  m_click_has_press = false;
  return;
}
if (should_suppress_post_drag_click (g_get_monotonic_time (), m_drag_end_us)) {
  m_drag_end_us = 0;
  return;
}
m_drag_end_us = 0;
const bool dismissed_menu = m_dismissed_menu_on_press;
m_dismissed_menu_on_press = false;
const bool dismissed_folder = m_dismissed_folder_on_press;
m_dismissed_folder_on_press = false;
if (dismissed_folder) {
  m_click_has_press = false;
  restack_locked ();
  return;
}
const HWND pressed_hwnd = m_press_slot_hwnd;
const int pressed_ws = m_press_slot_ws;
m_press_slot_hwnd = nullptr;
m_press_slot_ws = -1;
if (button != GDK_BUTTON_PRIMARY && button != GDK_BUTTON_MIDDLE &&
    button != GDK_BUTTON_SECONDARY)
  return;

int scale = m_window != nullptr ? gtk_widget_get_scale_factor (m_window) : 1;
int px = (int)(x * scale);
int py = (int)(y * scale);

// A click that just dismissed a panel popover floating above the overview
// is consumed by GNOME's menu grab: close the menu only.
if (m_target_state == ControlsState::HIDDEN || !overview_active ())
  return;

if (m_app_grid_mode && m_folder_dialog_open && m_app_grid != nullptr) {
  m_click_has_press = false;
  app_grid_close_open_folder (m_app_grid);
  restack_locked ();
  return;
}

// Never misinterpret a multi-finger gesture, completed touch/pointer swipe,
// or a pointer drag that travelled >24 logical px as a blank click.
const gint64 now_click_us = g_get_monotonic_time ();
if (now_click_us < m_touch_multi_lock_until_us) {
  m_click_has_press = false;
  return;
}
if (m_last_touch_swipe_us > 0 &&
    (now_click_us - m_last_touch_swipe_us) < 280000) {
  m_click_has_press = false;
  return;
}
if (m_click_has_press &&
    std::hypot (x - m_click_press_x, y - m_click_press_y) > 24.0) {
  m_click_has_press = false;
  return;
}
m_click_has_press = false;

if (winome_shell_panel_popover_just_closed ()) {
  g_print ("[ov] click (%d,%d) swallowed (popover dismiss)\n", px, py);
  return;
}

if (py < 0) {
  g_print ("[ov] click (%d,%d) ignored (panel strip)\n", px, py);
  restack_locked ();
  return;
}

// Clicking outside the search entry when no search query is active unfocuses
// the search box so its focus ring clears cleanly.
const bool in_search_rect =
    (px >= m_search_rect.left && px < m_search_rect.right &&
     py >= m_search_rect.top && py < m_search_rect.bottom);
if (!in_search_rect && m_search_query.empty () && !m_search_preedit_active) {
  set_search_dormant (true);
  ensure_search_entry_focus ();
}

if (m_search_mode) {
  if (in_search_rect)
    focus_overview_for_search ();
  restack_locked ();
  return;
}

const int active_ws = std::max (m_desktop_active, 0);

if (m_app_grid_mode) {
  if (m_folder_dialog_open && m_app_grid != nullptr) {
    app_grid_close_open_folder (m_app_grid);
    restack_locked ();
    return;
  }
  POINT pt = {px, py};
  for (int d = 0; d < static_cast<int> (m_ws_cur_boxes.size ()); ++d) {
    const RECT &b = m_ws_cur_boxes[static_cast<size_t> (d)];
    if (pt.x >= b.left && pt.x < b.right && pt.y >= b.top && pt.y < b.bottom) {
      if (d != active_ws)
        switch_workspace_from_user (d);
      g_print ("[ov] click (%d,%d) small workspace %d -> window picker\n", px,
               py, d);
      toggle_app_grid ();
      return;
    }
  }
  if (pt.x >= m_ws_box.left && pt.x < m_ws_box.right &&
      pt.y >= m_ws_box.top && pt.y < m_ws_box.bottom) {
    g_print ("[ov] click (%d,%d) small workspace -> window picker\n", px,
             py);
    toggle_app_grid ();
    return;
  }
  restack_locked ();
  return;
}

POINT pt = {px, py};

// Clicking on an inactive peeking workspace (or a window preview inside an
// inactive peeking workspace) switches to that workspace while keeping the
// overview open (workspace.js _init clickGesture + _onCloneSelected).
for (int d = 0; d < static_cast<int> (m_ws_cur_boxes.size ()); ++d) {
  if (d == active_ws)
    continue;
  const RECT &b = m_ws_cur_boxes[static_cast<size_t> (d)];
  if (b.right <= 0 || b.left >= m_monitor_w)
    continue;
  if (pt.x >= b.left && pt.x < b.right && pt.y >= b.top && pt.y < b.bottom) {
    if (button == GDK_BUTTON_PRIMARY) {
      g_print ("[ov] click (%d,%d) peeking workspace %d -> switch\n", px, py,
               d);
      switch_workspace_from_user (d);
    } else if (button == GDK_BUTTON_MIDDLE) {
      for (const SlotEntry &e : m_slots) {
        if (e.desktop_index != d)
          continue;
        if (pt.x >= e.rect.left && pt.x < e.rect.right &&
            pt.y >= e.rect.top && pt.y < e.rect.bottom) {
          if (IsWindow (e.target)) {
            PostMessageW (e.target, WM_CLOSE, 0, 0);
            schedule_delayed_rebuild (140);
          }
          break;
        }
      }
    }
    return;
  }
}

if (button == GDK_BUTTON_SECONDARY) {
  for (int i = 0; i < (int)m_slots.size (); ++i) {
    if (m_slots[i].desktop_index != active_ws)
      continue;
    const RECT r = slot_display_rect (i);
    if (pt.x >= r.left && pt.x < r.right && pt.y >= r.top &&
        pt.y < r.bottom) {
      show_window_slot_context_menu (m_slots[i].target, x, y);
      return;
    }
  }
  return;
}

if (button == GDK_BUTTON_MIDDLE) {
  for (const SlotEntry &e : m_slots) {
    if (e.desktop_index != active_ws)
      continue;
    if (pt.x >= e.rect.left && pt.x < e.rect.right && pt.y >= e.rect.top &&
        pt.y < e.rect.bottom) {
      if (IsWindow (e.target)) {
        PostMessageW (e.target, WM_CLOSE, 0, 0);
        schedule_delayed_rebuild (140);
      }
      return;
    }
  }
  return;
}

// Inside a preview slot on the active workspace:
// - In remote-monitor peek mode: clicking a window pulls ONLY that window
//   into this monitor's current workspace and returns to this monitor.
// - Otherwise: restore/focus that window and close Overview.
auto handle_slot_click = [&] (int slot_idx) {
  if (is_remote_peek_active ()) {
    HWND target_hwnd = m_slots[static_cast<size_t> (slot_idx)].target;
    const HMONITOR self_mon = resolve_monitor ();
    const int self_ws = std::max (0, ws::active_for_monitor (self_mon));
    POINT center_pt{(m_mon_rect.left + m_mon_rect.right) / 2,
                    (m_mon_rect.top + m_mon_rect.bottom) / 2};
    if (target_hwnd != nullptr && IsWindow (target_hwnd)) {
      g_suppress_ws_change_rebuild = true;
      ws::transfer_window_to_monitor_workspace (target_hwnd, self_mon,
                                                self_ws, center_pt, false);
      g_suppress_ws_change_rebuild = false;
    }
    m_peek_monitor = nullptr;
    m_peek_ws_index = 0;
    update_search_placeholder ();
    overview_refresh_all_open ();
    schedule_dash_resync (120);
    // Re-assert Overview topmost after async MoveViewToDesktop + 75ms
    // SW_MAXIMIZE so a pulled window from another monitor/workspace can never
    // pop above Overview.
    for (guint delay_ms : {90u, 240u}) {
      auto alive = g_overview_alive;
      g_timeout_add (
          delay_ms,
          +[] (gpointer ud) -> gboolean {
            auto *guard = static_cast<std::shared_ptr<std::atomic<bool>> *> (ud);
            if (guard != nullptr && *guard &&
                (*guard)->load (std::memory_order_acquire) &&
                overview_any_open ()) {
              restack_locked ();
            }
            delete guard;
            return G_SOURCE_REMOVE;
          },
          new std::shared_ptr<std::atomic<bool>> (alive));
    }
    return;
  }
  activate_slot_and_close (slot_idx, "ov-click-slot");
};
for (int i = 0; i < (int)m_slots.size (); ++i) {
  if (m_slots[i].desktop_index != active_ws)
    continue;
  const RECT r = slot_display_rect (i);
  if (pt.x >= r.left && pt.x < r.right && pt.y >= r.top &&
      pt.y < r.bottom) {
    g_print ("[ov] click (%d,%d) hit slot\n", px, py);
    handle_slot_click (i);
    return;
  }
}
{
  const int hover_idx =
      m_hover_index >= 0 ? m_hover_index : m_last_hovered_slot;
  if (hover_idx >= 0 && hover_idx < static_cast<int> (m_slots.size ()) &&
      m_slots[static_cast<size_t> (hover_idx)].desktop_index == active_ws &&
      point_hits_l5_hover_chrome (px, py)) {
    g_print ("[ov] click (%d,%d) hit L5 icon/caption\n", px, py);
    handle_slot_click (hover_idx);
    return;
  }
}
if (pressed_hwnd != nullptr && pressed_ws == active_ws) {
  const int margin = 12 * std::max (scale, 1);
  for (int i = 0; i < (int)m_slots.size (); ++i) {
    if (m_slots[i].desktop_index != active_ws ||
        m_slots[i].target != pressed_hwnd) {
      continue;
    }
    RECT r = slot_display_rect (i);
    InflateRect (&r, margin, margin);
    if (pt.x >= r.left && pt.x < r.right && pt.y >= r.top &&
        pt.y < r.bottom) {
      g_print ("[ov] click (%d,%d) hit pressed slot fallback\n", px, py);
      handle_slot_click (i);
      return;
    }
  }
}

// Dash band and search row handle their own input.
if (py >= m_dash_top) {
  g_print ("[ov] click (%d,%d) ignored (dash band)\n", px, py);
  restack_locked ();
  return;
}
if (pt.x >= m_search_rect.left && pt.x < m_search_rect.right &&
    pt.y >= m_search_rect.top && pt.y < m_search_rect.bottom) {
  g_print ("[ov] click (%d,%d) focus search entry\n", px, py);
  focus_overview_for_search ();
  const ULONG_PTR extra = static_cast<ULONG_PTR> (GetMessageExtraInfo ());
  const bool win_touch_sig = ((extra & 0xFFFFFF00UL) == 0xFF515700UL);
  const bool recent_touch =
      (g_last_touch_input_us > 0 &&
       (g_get_monotonic_time () - g_last_touch_input_us) < 1500000);
  if (win_touch_sig || recent_touch)
    invoke_native_touch_keyboard_best_effort ();
  return;
}
// The workspace thumbnails row handles its own input (clicking a pill
// switches desktop; the overview stays open, exactly like upstream).
if (m_thumbs_rect.right > m_thumbs_rect.left &&
    pt.x >= m_thumbs_rect.left && pt.x < m_thumbs_rect.right &&
    pt.y >= m_thumbs_rect.top && pt.y < m_thumbs_rect.bottom) {
  g_print ("[ov] click (%d,%d) ignored (thumbs row)\n", px, py);
  restack_locked ();
  return;
}

// Every other region is excluded: only clicks INSIDE the workspace box
// (the desktop frame) count as a "blank" click that dismisses the
// overview. The area outside it — the sides, the band between the search
// entry and the workspace box, above the dash — does nothing, so stray
// clicks can never close the overview by accident (GNOME keeps those
// regions inert; the cover pane handles the dismissal semantics).
if (pt.x >= m_ws_box.left && pt.x < m_ws_box.right &&
    pt.y >= m_ws_box.top && pt.y < m_ws_box.bottom) {
  if (dismissed_menu) {
    g_print ("[ov] click (%d,%d) blank inside workspace -> menu already dismissed\n",
             px, py);
    return;
  }
  if (is_remote_peek_active ()) {
    g_print ("[ov] click (%d,%d) blank inside workspace -> exit remote peek\n",
             px, py);
    exit_remote_monitor_peek (true);
    return;
  }
  g_print ("[ov] click (%d,%d) blank inside workspace -> close\n", px, py);
  dismiss ("ov-click-blank");
  return;
}

g_print ("[ov] click (%d,%d) ignored (outside workspace)\n", px, py);
restack_locked ();
}

void OverviewView::on_overview_surface_layout (GdkSurface *surface G_GNUC_UNUSED, int width, int height, gpointer user_data G_GNUC_UNUSED)
{
if (m_window == nullptr || !gtk_widget_get_visible (m_window))
  return;
if (m_anim.source != 0 || m_switch_source != 0 || m_swipe_v_active ||
    m_swipe_h_active || m_swipe_peek_active || m_peek_snap_source != 0)
  return;
const bool size_changed =
    (width != m_last_layout_w || height != m_last_layout_h);
m_last_layout_w = width;
m_last_layout_h = height;
if (!m_placed || size_changed)
  restack_locked ();
if (m_placed && m_target_state != ControlsState::HIDDEN) {
  int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
  int cur_search_h = m_placed_search_h;
  GtkWidget *search_box =
      m_search_scale_bin != nullptr ? m_search_scale_bin : m_search;
  if (search_box != nullptr && gtk_widget_get_visible (search_box)) {
    GtkRequisition nat{};
    gtk_widget_get_preferred_size (search_box, nullptr, &nat);
    if (nat.height > 0)
      cur_search_h = nat.height;
  }
  if (scale != m_placed_scale ||
      std::abs (cur_search_h - m_placed_search_h) > 2)
    reposition_view ();
}
}

void OverviewView::on_realize (GtkWidget *widget, gpointer user_data)
{
(void)user_data;
GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (widget));
if (surface != nullptr) {
  HWND hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surface));
  m_hwnd = hwnd;
  apply_ex_styles (hwnd);
  winome::disable_win32_touch_press_and_hold (hwnd);
  {
    BOOL dark = TRUE;
    DwmSetWindowAttribute (hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */,
                           &dark, sizeof (dark));
    DWORD ncr = DWMNCRP_DISABLED;
    DwmSetWindowAttribute (hwnd, DWMWA_NCRENDERING_POLICY, &ncr,
                           sizeof (ncr));
    DWORD corner = 1 /* DWMWCP_DONOTROUND */;
    DwmSetWindowAttribute (hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */,
                           &corner, sizeof (corner));
  }
  winome::vd::pin_window_async (hwnd);
  if (!m_overview_surface_hooked) {
    m_overview_surface_hooked = true;
    g_signal_connect (surface, "layout",
                      G_CALLBACK (on_overview_surface_layout_cb), this);
  }
  ensure_after_paint_hook (gdk_surface_get_frame_clock (surface));
}
}

void OverviewView::on_overview_map (GtkWidget *widget, gpointer user_data)
{
(void)widget;
(void)user_data;
if (g_idle_trim_timer != 0) {
  g_source_remove (g_idle_trim_timer);
  g_idle_trim_timer = 0;
}
if (m_placed)
  return;
// G_PRIORITY_HIGH_IDLE (100) sorts BEFORE the frame clock's repaint source
// (G_PRIORITY_REDRAW 120): the placement runs before the first post-map
// paint, so the first frame is the placed overview, not a dark flash.
cancel_pending_place_idles ();
m_place_opening_source = g_idle_add_full (
    G_PRIORITY_HIGH_IDLE, overview_place_opening_idle_cb, this, nullptr);
}

void OverviewView::on_thumb_clicked (int index, void *user_data)
{
(void)user_data;
g_print ("[ov] thumb click -> desktop %d (current %d)\n", index,
         m_desktop_active);
if (index < 0 || index == m_desktop_active)
  return;
m_last_ws_scroll_us = g_get_monotonic_time ();
if (!switch_workspace_from_user (index)) {
  g_print ("[ov] desktop switch failed\n");
}
}

gboolean OverviewView::on_overview_scroll (GtkEventControllerScroll *ctrl G_GNUC_UNUSED, double dx, double dy, gpointer user_data G_GNUC_UNUSED)
{
if (m_window == nullptr || !gtk_widget_get_visible (m_window) ||
    !overview_active ()) {
  return GDK_EVENT_PROPAGATE;
}
if (m_drag_active || m_drag_slot >= 0 || m_drag_snapback_source != 0 ||
    m_search_mode || m_folder_dialog_open)
  return GDK_EVENT_PROPAGATE;

double delta = (std::fabs (dy) >= std::fabs (dx)) ? dy : dx;
if (std::fabs (delta) < 1e-4)
  return GDK_EVENT_PROPAGATE;

// Buffer early scroll notches arriving during the initial pre-placement
// frames right after pressing Win so rapid open+scroll never drops input.
if (!m_placed) {
  if (!m_opening_in_progress)
    return GDK_EVENT_PROPAGATE;
  const gint64 now_us = g_get_monotonic_time ();
  // Match App Grid scroll cooldown (150ms discrete & smooth, Item 38).
  const int step = winome::resolve_workspace_scroll_step (
      delta, now_us - m_last_ws_scroll_us, &m_ws_scroll_accum,
      150000, 150000);
  if (step != 0) {
    m_last_ws_scroll_us = now_us;
    m_pending_open_ws_delta =
        std::clamp (m_pending_open_ws_delta + step, -8, 8);
  }
  return GDK_EVENT_STOP;
}
if (m_target_state == ControlsState::HIDDEN)
  return GDK_EVENT_PROPAGATE;

// In APP_GRID mode, let the app grid's own scroll controller handle wheel
// scrolling when the pointer is over the app grid area; scrolling above the
// app grid (e.g. over the top miniature workspaces row) switches workspaces.
if (m_app_grid_mode || m_target_state == ControlsState::APP_GRID) {
  if (m_hwnd != nullptr) {
    int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
    POINT pt{};
    if (GetCursorPos (&pt) && ScreenToClient (m_hwnd, &pt)) {
      if (pt.y >= m_grid_y * scale)
        return GDK_EVENT_PROPAGATE;
    }
  }
}

// Shift + scroll wheel cycles temporary remote-monitor preview (Scheme 1)
// without changing the actual active workspace on any display.
if (!m_app_grid_mode && m_target_state != ControlsState::APP_GRID &&
    (GetKeyState (VK_SHIFT) & 0x8000) != 0) {
  const gint64 now_us = g_get_monotonic_time ();
  const int step = winome::resolve_workspace_scroll_step (
      delta, now_us - m_last_ws_scroll_us, &m_ws_scroll_accum,
      150000, 150000);
  if (step != 0) {
    m_last_ws_scroll_us = now_us;
    step_remote_monitor_peek (step);
  }
  return GDK_EVENT_STOP;
}

if (m_desktops.size () <= 1 || m_desktop_active < 0)
  return GDK_EVENT_PROPAGATE;

const gint64 now_us = g_get_monotonic_time ();
// Match App Grid scroll cooldown (150ms discrete & smooth, Item 38).
const int step = winome::resolve_workspace_scroll_step (
    delta, now_us - m_last_ws_scroll_us, &m_ws_scroll_accum,
    150000, 150000);
if (step == 0)
  return GDK_EVENT_STOP;

const int target = m_desktop_active + step;
if (target < 0 || target >= static_cast<int> (m_desktops.size ()))
  return GDK_EVENT_STOP;

m_last_ws_scroll_us = now_us;
switch_workspace_from_user (target);
return GDK_EVENT_STOP;
}

void OverviewView::on_thumb_add_desktop (void *user_data G_GNUC_UNUSED)
{
HMONITOR mon = resolve_monitor ();
const OverviewMonitorRole role = resolve_monitor_overview_role (
    ws::effective_mode (), monitor_manager_is_shell_primary (mon));
if (!role.multi_workspace)
  return;
if (ws::create_workspace (mon)) {
  int n = ws::count_for_monitor (mon);
  if (n > 0)
    ws::switch_to (mon, n - 1);
  if (ws::effective_mode () == ws::MultiMonitorWorkspaceMode::Span)
    overview_refresh_all_open ();
  else
    rebuild_now ();
}
}

void OverviewView::on_thumb_remove_desktop (int index, void *user_data G_GNUC_UNUSED)
{
HMONITOR mon = resolve_monitor ();
const OverviewMonitorRole role = resolve_monitor_overview_role (
    ws::effective_mode (), monitor_manager_is_shell_primary (mon));
if (!role.multi_workspace)
  return;
if (ws::remove_workspace (mon, index)) {
  if (ws::effective_mode () == ws::MultiMonitorWorkspaceMode::Span)
    overview_refresh_all_open ();
  else
    rebuild_now ();
}
}

void OverviewView::on_dash_show_apps_clicked (void *user_data G_GNUC_UNUSED)
{
toggle_app_grid ();
}

void OverviewView::on_dash_changed (void *user_data G_GNUC_UNUSED)
{
if (m_app_grid != nullptr)
  app_grid_sync_pins (m_app_grid);
if (m_target_state == ControlsState::APP_GRID && g_panel_hwnd != nullptr) {
  refresh_dash_in_place ();
  refresh_other_views_dash (this);
  if (m_app_grid != nullptr)
    app_grid_refresh_running (m_app_grid);
  return;
}
rebuild_now ();
refresh_other_views_dash (this);
}

bool OverviewView::on_app_grid_dash_drop (const std::string &app_id, double overlay_x, double overlay_y, GtkWidget *coord_widget, bool commit)
{
if (m_dash == nullptr || !m_show_dash || m_root == nullptr ||
    !gtk_widget_get_visible (m_dash)) {
  return false;
}
if (app_id.empty () || coord_widget == nullptr) {
  overview_dash_external_drag_cancel (m_dash);
  return false;
}
graphene_point_t src_pt =
    GRAPHENE_POINT_INIT ((float)overlay_x, (float)overlay_y);
graphene_point_t dst_pt = GRAPHENE_POINT_INIT (0.f, 0.f);
if (!gtk_widget_compute_point (coord_widget, m_root, &src_pt, &dst_pt)) {
  overview_dash_external_drag_cancel (m_dash);
  return false;
}
if (commit)
  return overview_dash_external_drag_drop (m_dash, app_id, dst_pt.x, dst_pt.y);
return overview_dash_external_drag_motion (m_dash, app_id, dst_pt.x, dst_pt.y);
}

bool OverviewView::on_dash_workspace_drop (const std::string &app_id, const std::wstring &exe_path, double root_x, double root_y, bool commit)
{
auto clear_highlights = [this] () {
  if (m_thumbs != nullptr)
    overview_thumbs_set_drop_target (m_thumbs, -1);
  if (m_drag_drop_ws_peek != -1) {
    m_drag_drop_ws_peek = -1;
    redraw_ws_bg ();
  }
};

if (app_id.empty ()) {
  clear_highlights ();
  if (m_app_grid != nullptr)
    app_grid_external_drag_cancel (m_app_grid);
  return false;
}

// When App Grid is open, dragging a pinned Dash favorite upward onto the
// App Grid unpins it from Dash and places it directly at the dropped slot or
// folder (strict single-owner partition).
if (m_app_grid_mode && m_app_grid != nullptr && m_root != nullptr) {
  clear_highlights ();
  if (commit) {
    return app_grid_external_drag_drop (m_app_grid, app_id, m_root, root_x,
                                        root_y);
  }
  return app_grid_external_drag_motion (m_app_grid, app_id, m_root, root_x,
                                        root_y);
}

if (m_window == nullptr || m_search_mode || m_desktops.empty ()) {
  clear_highlights ();
  return false;
}

const int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
const int px = static_cast<int> (std::lround (root_x * scale));
const int py = static_cast<int> (std::lround (root_y * scale));
int thumb_pill = -1;
int peek_ws = -1;
const int tgt =
    resolve_drag_drop_workspace (px, py, scale, &thumb_pill, &peek_ws);

if (!commit) {
  if (m_thumbs != nullptr)
    overview_thumbs_set_drop_target (m_thumbs, thumb_pill);
  if (m_drag_drop_ws_peek != peek_ws) {
    m_drag_drop_ws_peek = peek_ws;
    redraw_ws_bg ();
  }
  return tgt >= 0;
}

clear_highlights ();
if (tgt < 0)
  return false;

HMONITOR mon = resolve_monitor ();
int dest_ws = tgt;
if (dest_ws == static_cast<int> (m_desktops.size ())) {
  if (ws::create_workspace (mon)) {
    int n = ws::count_for_monitor (mon);
    dest_ws = std::max (0, n - 1);
  } else {
    dest_ws = m_desktop_active;
  }
}
if (dest_ws >= 0 && dest_ws != ws::active_for_monitor (mon))
  ws::switch_to (mon, dest_ws);

overview_discard_restore_focus ();
bool launched = app_index_launch_id (app_id, false, mon);
if (!launched && !exe_path.empty ()) {
  watch_launched_window_for_monitor (mon);
  const bool deelevate = should_deelevate_launch (
      is_process_elevated (), false, get_config ().deelevate_launched_apps);
  std::thread ([exe = exe_path, mon, deelevate] () {
    if (deelevate &&
        launch_deelevated_best_effort (exe, L"", L"", SW_SHOWNORMAL)) {
      return;
    }
    HRESULT hr = CoInitializeEx (
        nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SHELLEXECUTEINFOW sei {};
    sei.cbSize = sizeof (sei);
    sei.fMask = SEE_MASK_FLAG_NO_UI;
    if (mon != nullptr) {
      sei.fMask |= SEE_MASK_HMONITOR;
      sei.hMonitor = mon;
    }
    sei.lpVerb = L"open";
    sei.lpFile = exe.c_str ();
    sei.nShow = SW_SHOWNORMAL;
    ShellExecuteExW (&sei);
    if (SUCCEEDED (hr))
      CoUninitialize ();
  }).detach ();
  launched = true;
}
if (launched)
  dismiss ("dash-drop-workspace-launch");
return launched;
}

void OverviewView::on_app_grid_launch_done (void *user_data G_GNUC_UNUSED)
{
overview_discard_restore_focus ();
dismiss ("app-grid-launch");
}

void OverviewView::on_app_grid_pins_changed (void *user_data G_GNUC_UNUSED)
{
if (m_dash != nullptr && m_window != nullptr &&
    gtk_widget_get_visible (m_window)) {
  if (m_target_state == ControlsState::APP_GRID && g_panel_hwnd != nullptr) {
    refresh_dash_in_place ();
    refresh_other_views_dash (this);
    if (m_app_grid != nullptr)
      app_grid_refresh_running (m_app_grid);
    return;
  }
  rebuild_now ();
}
}

void OverviewView::rebuild_now (const SharedOpenSnapshot *shared_snap)
{
cancel_delayed_rebuild ();
if (m_window == nullptr || !gtk_widget_get_visible (m_window))
  return;
if (m_target_state == ControlsState::HIDDEN)
  return;
if (is_open_animating ()) {
  m_pending_post_anim_rebuild = true;
  return;
}
if (winome::should_defer_overview_rebuild_for_drag (m_drag_active, m_drag_slot)) {
  m_pending_post_drag_rebuild = true;
  return;
}
place_overview_locked (false, 0, shared_snap);
}

void OverviewView::apply_pending_desktop_sync_if_any (void)
{
if (!m_pending_desktop_sync)
  return;
int target_ws = m_pending_desktop_target;
m_pending_desktop_sync = false;
m_pending_desktop_target = -1;
if (m_window == nullptr || !gtk_widget_get_visible (m_window) ||
    !m_placed || m_target_state == ControlsState::HIDDEN ||
    !overview_active ()) {
  return;
}
HMONITOR mon = resolve_monitor ();
int cur_idx = ws::active_for_monitor (mon);
int cur_count = ws::count_for_monitor (mon);
int desired = (cur_idx >= 0) ? cur_idx : target_ws;
ensure_overview_visible_on_active_desktop (desired);
schedule_vd_cloak_guard (60);
if (desired >= 0 && desired != m_desktop_active)
  switch_workspace_animated (desired);
else if (cur_count > 0 && cur_count != (int)m_desktops.size ())
  rebuild_now ();
}

void OverviewView::on_search_view_close_overview (const char *reason, bool discard_focus, void *user_data G_GNUC_UNUSED)
{
if (discard_focus)
  overview_discard_restore_focus ();
dismiss (reason != nullptr ? reason : "search-activate");
}

void OverviewView::on_search_view_activate_window (HWND hwnd, int desktop_index, void *user_data G_GNUC_UNUSED)
{
overview_activate_window_and_close (hwnd, desktop_index,
                                    "search-result-window");
}

std::vector<SearchWindowCandidate> OverviewView::on_search_view_get_open_windows (void *user_data G_GNUC_UNUSED)
{
std::vector<SearchWindowCandidate> out;
out.reserve (m_slots.size ());
for (const SlotEntry &s : m_slots) {
  if (s.target == nullptr || !IsWindow (s.target))
    continue;
  SearchWindowCandidate wc;
  wc.hwnd = s.target;
  wc.desktop_index = s.desktop_index;
  wc.title = hwnd_title_utf8 (s.target);
  wc.process_name = hwnd_process_name_utf8 (s.target);
  out.push_back (std::move (wc));
}
return out;
}

void OverviewView::on_search_view_open_settings (const char *page, void *user_data G_GNUC_UNUSED)
{
if (page != nullptr && page[0] != '\0')
  open_settings_window_page (page);
else
  open_settings_window ();
}

void OverviewView::cancel_search_fade (void)
{
if (m_search_fade_source != 0 && m_window != nullptr) {
  gtk_widget_remove_tick_callback (m_window, m_search_fade_source);
  m_search_fade_source = 0;
}
}

void OverviewView::apply_search_fade_progress (double p)
{
p = std::clamp (p, 0.0, 1.0);
m_search_fade_cur = p;
const double inv = 1.0 - p;

if (m_search_view_scale_bin != nullptr) {
  gtk_widget_set_opacity (m_search_view_scale_bin, p);
  gtk_widget_set_visible (m_search_view_scale_bin, p > 0.005 ? TRUE : FALSE);
  if (m_search_view != nullptr) {
    gtk_widget_set_opacity (m_search_view, 1.0);
    gtk_widget_set_visible (m_search_view, p > 0.005 ? TRUE : FALSE);
  }
} else if (m_search_view != nullptr) {
  gtk_widget_set_opacity (m_search_view, p);
  gtk_widget_set_visible (m_search_view, p > 0.005 ? TRUE : FALSE);
}
if (m_ws_bg != nullptr || is_dcomp_wallpaper_active ()) {
  double bg_base = m_folder_dialog_open ? 0.30 : 1.0;
  set_ws_bg_opacity (inv * bg_base);
  set_ws_bg_visible (inv > 0.005);
}
const bool want_thumbs = !m_app_grid_mode && m_thumbs_has_pills;
if (m_thumbs != nullptr) {
  gtk_widget_set_opacity (m_thumbs, want_thumbs ? inv : 0.0);
  gtk_widget_set_visible (m_thumbs,
                          (want_thumbs && inv > 0.005) ? TRUE : FALSE);
}
set_mini_opacity (
    want_thumbs ? static_cast<BYTE> (std::lround (inv * 255.0)) : 0);

if (m_app_grid_clip != nullptr) {
  if (m_app_grid_mode) {
    gtk_widget_set_opacity (m_app_grid_clip, inv);
    sync_app_grid_visible (inv > 0.005);
  } else {
    gtk_widget_set_opacity (m_app_grid_clip, 1.0);
    sync_app_grid_visible (false);
  }
}

for (SlotEntry &s : m_slots) {
  s.rect = m_app_grid_mode ? s.grid_rect : s.picker_rect;
  int base_op = m_app_grid_mode ? static_cast<int> (s.grid_opacity) : 255;
  if (m_app_grid_mode && m_folder_dialog_open && base_op > 0)
    base_op = 76;
  BYTE op = static_cast<BYTE> (
      std::clamp<long> (std::lround (base_op * inv), 0, 255));
  apply_thumb_rect (s, s.rect, op, false);
}
}

gboolean OverviewView::search_fade_tick (GtkWidget *widget G_GNUC_UNUSED, GdkFrameClock *clock, gpointer user_data G_GNUC_UNUSED)
{
const gint64 now = clock != nullptr ? gdk_frame_clock_get_frame_time (clock)
                                    : g_get_monotonic_time ();
const double elapsed_ms =
    static_cast<double> (now - m_search_fade_start_us) / 1000.0;
const double raw_t =
    std::clamp (elapsed_ms / static_cast<double> (kSearchFadeMs), 0.0, 1.0);
const double eased = ease_out_quad (raw_t);
const double cur =
    m_search_fade_from + (m_search_fade_to - m_search_fade_from) * eased;
apply_search_fade_progress (cur);

if (raw_t >= 1.0) {
  m_search_fade_source = 0;
  if (m_search_fade_to <= 0.001) {
    if (m_search_view != nullptr)
      overview_search_view_reset (m_search_view);
    if (m_app_grid_clip != nullptr)
      gtk_widget_set_opacity (m_app_grid_clip, 1.0);
    if (!m_app_grid_mode && !m_search_mode)
      set_hover (slot_at_cursor ());
  }
  return G_SOURCE_REMOVE;
}
return G_SOURCE_CONTINUE;
}

void OverviewView::start_search_fade (bool to_search)
{
const double target = to_search ? 1.0 : 0.0;
if (m_window == nullptr) {
  apply_search_fade_progress (target);
  return;
}
// Never run search cross-fade concurrently with workspace switch or
// open/app-grid transitions (both drive DWM thumbnail rects & opacities).
if (m_dcomp_app_grid_active || m_dcomp_thumbs_active ||
    m_clear_dcomp_app_grid_on_after_paint ||
    m_clear_dcomp_thumbs_on_after_paint) {
  clear_dcomp_transition_overlays (true);
}
if (m_switch_source != 0)
  switch_finish (false);
set_hover (-1, true, false);
reset_drag_state (false);
close_window_slot_context_menu ();
if (g_live_wallpaper_owner == this &&
    winome::should_pause_live_wallpaper_for_animation (
        is_dcomp_wallpaper_active (), g_live_wallpaper_gpu_active)) {
  live_wallpaper_set_paused (true);
}
if (m_anim.source != 0 && m_target_state != ControlsState::HIDDEN) {
  gtk_widget_remove_tick_callback (m_window, m_anim.source);
  m_anim.source = 0;
  m_anim.started = false;
  if (!m_ws_anim_to_boxes.empty ())
    apply_ws_boxes (m_ws_anim_to_boxes);
  if (m_target_state == ControlsState::APP_GRID && m_app_grid != nullptr) {
    sync_app_grid_visible (true);
    app_grid_clip_set_transition (m_app_grid_clip, false, 1.0, 0.0, true);
    app_grid_set_transition_opacity (m_app_grid, false, 1.0);
    m_grid_cur_opacity = 1.0;
    m_grid_cur_slide_y = 0.0;
  } else if (m_target_state == ControlsState::WINDOW_PICKER) {
    if (m_app_grid_clip != nullptr) {
      app_grid_clip_set_transition (m_app_grid_clip, false, 0.0,
                                    kGridSlideOffsetPx, true);
      sync_app_grid_visible (false);
    }
    m_grid_cur_opacity = 0.0;
    m_grid_cur_slide_y = kGridSlideOffsetPx;
  }
}
if (std::fabs (m_search_fade_cur - target) < 0.005 &&
    m_search_fade_source == 0) {
  apply_search_fade_progress (target);
  return;
}
m_search_fade_from = m_search_fade_cur;
m_search_fade_to = target;
m_search_fade_start_us = g_get_monotonic_time ();
if (m_search_fade_source == 0) {
  m_search_fade_source =
      gtk_widget_add_tick_callback (m_window, search_fade_tick_cb, this,
                                    nullptr);
}
}

bool OverviewView::is_search_entry_caret_at_end (void)
{
if (m_search == nullptr)
  return true;
const char *txt = gtk_editable_get_text (GTK_EDITABLE (m_search));
if (txt == nullptr)
  return true;
const int pos = gtk_editable_get_position (GTK_EDITABLE (m_search));
const int len = static_cast<int> (g_utf8_strlen (txt, -1));
return pos >= len;
}

void OverviewView::sync_search_mode_ui (void)
{
const bool want_search = !m_search_query.empty ();
const bool prev_mode = m_search_mode;
m_search_mode = want_search;

if (m_search != nullptr) {
  if (want_search)
    gtk_widget_add_css_class (m_search, "search-active");
  else
    gtk_widget_remove_css_class (m_search, "search-active");
}

if (m_window == nullptr || !gtk_widget_get_visible (m_window) || !m_placed ||
    m_target_state == ControlsState::HIDDEN) {
  cancel_search_fade ();
  m_search_fade_cur = 0.0;
  if (m_search_view != nullptr) {
    overview_search_view_reset (m_search_view);
    gtk_widget_set_visible (m_search_view, FALSE);
  }
  if (m_search_view_scale_bin != nullptr)
    gtk_widget_set_visible (m_search_view_scale_bin, FALSE);
  return;
}

if (want_search) {
  set_hover (-1, true);
  if (g_live_wallpaper_owner == this)
    live_wallpaper_set_paused (true);
  if (!prev_mode && m_app_grid != nullptr)
    app_grid_close_open_folder (m_app_grid);
  if (m_search_view != nullptr)
    overview_search_view_set_query (m_search_view, m_search_raw_text);
  start_search_fade (true);
} else {
  if (g_live_wallpaper_owner == this && m_anim.source == 0 &&
      m_switch_source == 0) {
    live_wallpaper_set_paused (false);
  }
  start_search_fade (false);
}
}

void OverviewView::on_app_grid_folder_toggled (bool open, void *user_data G_GNUC_UNUSED)
{
m_folder_dialog_open = open;
// Clear stale pointer press coordinates (e.g. from clicking the folder tile
// itself) so the first blank-space click after opening never exceeds the
// 24px post-press drift guard in on_click_released().
m_click_has_press = false;
const AnimPolicy folder_anim = current_overview_anim_policy ();
const bool animate_restore =
    open || (m_app_grid_mode && m_target_state == ControlsState::APP_GRID);
const guint folder_fade_ms =
    animate_restore ? folder_anim.scale_duration_ms (200u) : 0u;
if (m_search != nullptr) {
  const double tgt = open ? 0.30 : 1.0;
  cancel_tween (m_search, TweenTarget::Kind::opacity);
  if (folder_fade_ms > 0) {
    tween_opacity (m_search, gtk_widget_get_opacity (m_search), tgt,
                   folder_fade_ms, Ease::ease_out_quad);
  } else {
    gtk_widget_set_opacity (m_search, tgt);
  }
  gtk_widget_set_can_target (m_search, open ? FALSE : TRUE);
}
close_window_slot_context_menu ();
if (m_dash != nullptr) {
  const double tgt = open ? 0.30 : 1.0;
  cancel_tween (m_dash, TweenTarget::Kind::opacity);
  if (folder_fade_ms > 0) {
    tween_opacity (m_dash, gtk_widget_get_opacity (m_dash), tgt,
                   folder_fade_ms, Ease::ease_out_quad);
  } else {
    gtk_widget_set_opacity (m_dash, tgt);
  }
  gtk_widget_set_can_target (m_dash, open ? FALSE : TRUE);
}
if ((m_ws_bg != nullptr || is_dcomp_wallpaper_active ()) && !m_search_mode)
  set_ws_bg_opacity (open ? 0.30 : 1.0);
if (m_app_grid_mode && !m_search_mode) {
  for (SlotEntry &s : m_slots) {
    BYTE op = (open && s.grid_opacity > 0) ? 76 : s.grid_opacity;
    apply_thumb_rect (s, s.grid_rect, op, true);
  }
}
if (!open && overview_active () && m_window != nullptr &&
    gtk_widget_get_visible (m_window) &&
    m_target_state != ControlsState::HIDDEN) {
  focus_overview_window (!m_search_raw_text.empty () || m_search_preedit_active);
}
// Always restack after focus_overview_window() so an animating closing
// folder dialog (app_grid_get_folder_hwnd()) remains above m_hwnd for its
// full 200ms _zoomAndFadeOut() transition.
restack_locked ();
}

void OverviewView::on_search_changed (GtkEditable *editable, gpointer user_data G_GNUC_UNUSED)
{
const char *text = gtk_editable_get_text (editable);
std::string raw = text != nullptr ? text : "";
if (!raw.empty ())
  set_search_dormant (false);
std::vector<std::string> terms = split_search_terms (raw);
std::string norm;
for (size_t i = 0; i < terms.size (); ++i) {
  if (i > 0)
    norm.push_back (' ');
  norm += terms[i];
}

if (raw.empty () && m_search != nullptr) {
  gtk_entry_set_icon_from_icon_name (GTK_ENTRY (m_search),
                                     GTK_ENTRY_ICON_SECONDARY, nullptr);
} else if (!raw.empty () && m_search != nullptr) {
  gtk_entry_set_icon_from_icon_name (GTK_ENTRY (m_search),
                                     GTK_ENTRY_ICON_SECONDARY,
                                     "edit-clear-symbolic");
}

if (raw == m_search_raw_text && norm == m_search_query)
  return;
m_search_raw_text = std::move (raw);
m_search_query = std::move (norm);
sync_search_mode_ui ();

// Debounced real-time search query event for subscribed plugins (#3).
if (m_search_plugin_debounce != 0)
  g_source_remove (m_search_plugin_debounce);
m_search_plugin_debounce = g_timeout_add (
    100,
    +[] (gpointer ud) -> gboolean {
      auto *self = static_cast<OverviewView *> (ud);
      if (self != nullptr) {
        self->m_search_plugin_debounce = 0;
        winome::plugin_host_emit_overview_search_changed (
            self->m_search_raw_text);
      }
      return G_SOURCE_REMOVE;
    },
    this);
}

void OverviewView::on_search_icon_press (GtkEntry *entry, GtkEntryIconPosition icon_pos, gpointer user_data G_GNUC_UNUSED)
{
if (icon_pos == GTK_ENTRY_ICON_SECONDARY)
  gtk_editable_set_text (GTK_EDITABLE (entry), "");
}

void OverviewView::on_search_activate (GtkEntry *entry G_GNUC_UNUSED, gpointer user_data G_GNUC_UNUSED)
{
if (m_search_preedit_active)
  return;
if (m_search_mode) {
  if (m_search_view != nullptr)
    overview_search_view_activate_selected (m_search_view, false);
  return;
}
if (m_app_grid_mode && m_app_grid != nullptr) {
  AllowSetForegroundWindow (ASFW_ANY);
  if (app_grid_launch_first (m_app_grid)) {
    overview_discard_restore_focus ();
    dismiss ("app-grid-enter");
  }
  return;
}
if (!m_slots.empty ()) {
  overview_activate_window_and_close (
      m_slots[0].target, m_slots[0].desktop_index, "search-enter-window");
  return;
}
}

bool OverviewView::handle_overview_nav_key (guint keyval, GdkModifierType state)
{
if (m_search_mode && m_search_view != nullptr) {
  // Ctrl+Enter launches a new instance of the selected app
  // (upstream search.js SearchEntry activate-new-instance).
  if ((state & GDK_CONTROL_MASK) &&
      (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter)) {
    if (overview_search_view_activate_selected (m_search_view, true))
      return true;
  }
  if (overview_search_view_navigate (m_search_view, keyval,
                                     is_search_entry_caret_at_end ())) {
    return true;
  }
}
if (m_app_grid_mode && m_app_grid != nullptr && m_search_raw_text.empty () &&
    !m_search_preedit_active &&
    (keyval == GDK_KEY_Home || keyval == GDK_KEY_End)) {
  if (keyval == GDK_KEY_Home)
    app_grid_first_page (m_app_grid);
  else
    app_grid_last_page (m_app_grid);
  return true;
}
return false;
}

gboolean OverviewView::on_overview_key_pressed (GtkEventControllerKey *controller G_GNUC_UNUSED, guint keyval, guint keycode G_GNUC_UNUSED, GdkModifierType state, gpointer user_data G_GNUC_UNUSED)
{
if (has_visible_overview_popover ())
  return GDK_EVENT_PROPAGATE;
if (keyval == GDK_KEY_Escape) {
  if (m_search_preedit_active)
    return GDK_EVENT_PROPAGATE;
  if (!m_search_raw_text.empty () || !m_search_query.empty ()) {
    gtk_editable_set_text (GTK_EDITABLE (m_search), "");
    focus_overview_window (false);
    return GDK_EVENT_STOP;
  }
  if (m_app_grid_mode) {
    if (m_app_grid != nullptr && app_grid_close_open_folder (m_app_grid))
      return GDK_EVENT_STOP;
    toggle_app_grid ();
    return GDK_EVENT_STOP;
  }
  if (is_remote_peek_active ()) {
    exit_remote_monitor_peek (true);
    return GDK_EVENT_STOP;
  }
  dismiss ("escape");
  return GDK_EVENT_STOP;
}
if (handle_overview_nav_key (keyval, state))
  return GDK_EVENT_STOP;
if ((state & GDK_CONTROL_MASK) && (state & GDK_SHIFT_MASK) &&
    (keyval == GDK_KEY_n || keyval == GDK_KEY_N)) {
  on_thumb_add_desktop (nullptr);
  return GDK_EVENT_STOP;
}
if (keyval == GDK_KEY_Page_Up || keyval == GDK_KEY_Page_Down) {
  if (m_search_mode || m_search_preedit_active)
    return GDK_EVENT_PROPAGATE;
  if (m_app_grid_mode && m_app_grid != nullptr) {
    if (keyval == GDK_KEY_Page_Up)
      app_grid_prev_page (m_app_grid);
    else
      app_grid_next_page (m_app_grid);
    return GDK_EVENT_STOP;
  }
  if (!m_placed && m_opening_in_progress) {
    const int step = (keyval == GDK_KEY_Page_Up) ? -1 : 1;
    m_pending_open_ws_delta =
        std::clamp (m_pending_open_ws_delta + step, -8, 8);
    return GDK_EVENT_STOP;
  }
  if (m_desktops.size () > 1 && m_desktop_active >= 0) {
    int target = m_desktop_active + (keyval == GDK_KEY_Page_Up ? -1 : 1);
    if (target >= 0 && target < (int)m_desktops.size ())
      switch_workspace_from_user (target);
    return GDK_EVENT_STOP;
  }
}
if ((state & GDK_CONTROL_MASK) &&
    (keyval == GDK_KEY_f || keyval == GDK_KEY_F)) {
  focus_overview_for_search ();
  return GDK_EVENT_STOP;
}
if (m_placed && m_target_state != ControlsState::HIDDEN &&
    m_search != nullptr) {
  const bool has_text = !m_search_raw_text.empty ();
  if (!is_search_focused ()) {
    const guint mods = static_cast<guint> (state) &
                       (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK);
    if (mods == GDK_CONTROL_MASK &&
        (keyval == GDK_KEY_v || keyval == GDK_KEY_V)) {
      g_print ("[ov-key] capture_paste key=0x%x state=%d fg_ok=%d\n",
               keyval, static_cast<int> (m_target_state),
               GetForegroundWindow () == m_hwnd ? 1 : 0);
      focus_overview_for_search ();
      GtkWidget *target = search_focus_target ();
      if (target != nullptr)
        gtk_widget_activate_action (target, "clipboard.paste", nullptr);
      return GDK_EVENT_STOP;
    }
#if GTK_CHECK_VERSION (4, 24, 0)
    // On GTK 4.24+, printable & IME input bubbles to m_window and is routed
    // into m_search via gtk_editable_set_input_interceptor() +
    // GtkEditable::input-intercepted (replaces deprecated
    // gtk_event_controller_key_forward). Guard stray Space when search is
    // empty and focus is not on an interactive child widget.
    if (!has_text && !m_search_preedit_active && mods == 0 &&
        keyval == GDK_KEY_space) {
      GtkWidget *focus = m_window != nullptr
                             ? gtk_window_get_focus (GTK_WINDOW (m_window))
                             : nullptr;
      if (focus == nullptr || focus == m_window || focus == m_root ||
          focus == m_focus_sink) {
        return GDK_EVENT_STOP;
      }
    }
#else
    if (should_overview_capture_search_key (keyval, state, has_text,
                                            m_search_preedit_active)) {
      g_print ("[ov-key] capture_refocus key=0x%x state=%d fg_ok=%d\n",
               keyval, static_cast<int> (m_target_state),
               GetForegroundWindow () == m_hwnd ? 1 : 0);
      focus_overview_for_search ();
      GtkWidget *target = search_focus_target ();
      if (controller != nullptr && target != nullptr)
        gtk_event_controller_key_forward (controller, target);
      return GDK_EVENT_STOP;
    }
#endif
  } else {
    const bool dormant =
        gtk_widget_has_css_class (m_search, "search-dormant");
    if (should_overview_consume_dormant_key (keyval, state, dormant, has_text,
                                             m_search_preedit_active)) {
      return GDK_EVENT_STOP;
    }
    if (dormant &&
        should_overview_capture_search_key (keyval, state, has_text,
                                            m_search_preedit_active)) {
      g_print ("[ov-key] dormant_unlock key=0x%x state=%d\n", keyval,
               static_cast<int> (m_target_state));
      set_search_dormant (false);
    }
  }
}
return GDK_EVENT_PROPAGATE;
}

void OverviewView::init_for_monitor (HMONITOR monitor)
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
  gtk_entry_set_placeholder_text (
      GTK_ENTRY (m_search),
      winome::tr ("Type to search", "输入以搜索"));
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
        GdkEvent *ev = gtk_event_controller_get_current_event (
            GTK_EVENT_CONTROLLER (g));
        GdkDevice *dev = ev != nullptr ? gdk_event_get_device (ev) : nullptr;
        const ULONG_PTR extra = static_cast<ULONG_PTR> (GetMessageExtraInfo ());
        const bool win_touch_sig = ((extra & 0xFFFFFF00UL) == 0xFF515700UL);
        const gint64 now_us = g_get_monotonic_time ();
        const bool recent_touch =
            (g_last_touch_input_us > 0 &&
             (now_us - g_last_touch_input_us) < 1500000);
        const bool is_touch =
            (ev != nullptr &&
             gdk_event_get_event_type (ev) == GDK_TOUCH_BEGIN) ||
            (dev != nullptr &&
             gdk_device_get_source (dev) == GDK_SOURCE_TOUCHSCREEN) ||
            win_touch_sig || recent_touch;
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
  auto touch_capture_cb = +[] (GtkEventControllerLegacy *, GdkEvent *ev,
                               gpointer ud) -> gboolean {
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
              gdk_event_get_pointer_emulated (ev) ||
              ((static_cast<uint32_t> (GetMessageExtraInfo ()) & 0xFFFFFF00u) ==
               0xFF515700u);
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
                        (self->m_gdk_touch_max_fingers == 2 &&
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
              gdk_event_get_pointer_emulated (ev) ||
              ((static_cast<uint32_t> (GetMessageExtraInfo ()) & 0xFFFFFF00u) ==
               0xFF515700u);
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
      };
  g_signal_connect (touch_capture, "event", G_CALLBACK (touch_capture_cb),
                    this);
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
  start_state_transition (m_pending_show_state, kOpenMs, skip_restack);
  apply_pending_open_ws_delta_if_any ();
  if (m_cloaked_for_open) {
    if (m_want_focus_on_open && can_auto_focus_overview_search () &&
        GetForegroundWindow () == m_hwnd) {
      ensure_search_entry_focus ();
    }
    arm_uncloak_after_paint ();
    return false;
  }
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
    gtk_widget_set_visible (m_window, TRUE);
    winome::sanitize_gdk_gl_backing_windows ();
    m_opening_in_progress = true;
    if (!defer_reveal)
      winome::evaluate_fullscreen_state ();
    if (!m_placed)
      place_overview_locked (true, 0, shared_snap, defer_reveal);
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
    const int cur_ws = ws::active_for_monitor (resolve_monitor ());
    m_opening_in_progress = true;
    if (!defer_reveal) {
      winome::evaluate_fullscreen_state ();
      if (m_swipe_v_opening_scrub) {
        m_opening_in_progress = false;
        m_target_state = ControlsState::WINDOW_PICKER;
        m_app_grid_mode = false;
        apply_vertical_overview_progress (m_swipe_v_engine.progress ());
      } else {
        start_state_transition (m_pending_show_state, kOpenMs);
      }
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
  m_wmptr_lp_menu_opened = false;
  m_last_thumbs_indicator_pos = -1.0;
  m_opening_in_progress = false;
  m_pending_post_anim_rebuild = false;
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
    const gint64 saved_lp_us = m_drag_long_press_menu_us;
    reset_drag_state (false);
    if (m_drag_gesture != nullptr)
      gtk_event_controller_reset (GTK_EVENT_CONTROLLER (m_drag_gesture));
    m_drag_long_press_menu_us = saved_lp_us;
  }
  if (m_app_grid != nullptr)
    app_grid_reset_stalled_drag_gesture (m_app_grid);
  if (m_dash != nullptr)
    overview_dash_reset_stalled_drag_gesture (m_dash);
}

bool OverviewView::begin_direct_slot_touch_drag (double start_lx, double start_ly, double cur_lx, double cur_ly)
{
  if (m_window == nullptr || m_app_grid_mode || m_search_mode ||
      m_folder_dialog_open || m_desktops.empty () ||
      m_target_state == ControlsState::HIDDEN || !overview_active ()) {
    return false;
  }
  if (m_switch_source != 0)
    switch_finish (false);
  set_hover (-1, true, false);
  reset_drag_state (false);

  const int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
  const int px = static_cast<int> (start_lx * scale);
  const int py = static_cast<int> (start_ly * scale);
  const int active_ws = std::max (m_desktop_active, 0);
  for (int i = 0; i < static_cast<int> (m_slots.size ()); ++i) {
    if (m_slots[i].desktop_index != active_ws)
      continue;
    const RECT r = slot_display_rect (i);
    if (px >= r.left && px < r.right && py >= r.top && py < r.bottom) {
      if (g_live_wallpaper_owner == this &&
          winome::should_pause_live_wallpaper_for_animation (
              is_dcomp_wallpaper_active (), g_live_wallpaper_gpu_active)) {
        live_wallpaper_set_paused (true);
      }
      m_drag_slot = i;
      m_drag_hwnd = m_slots[i].target;
      m_drag_is_mouse = false;
      m_drag_polling_lmb = false;
      m_press_slot_hwnd = m_slots[i].target;
      m_press_slot_ws = active_ws;
      m_drag_orig_rect = m_slots[i].rect;
      m_drag_start_px = px;
      m_drag_start_py = py;
      m_drag_press_lx = start_lx;
      m_drag_press_ly = start_ly;
      m_drag_cur_px = px;
      m_drag_cur_py = py;
      m_drag_long_press_menu_opened = (m_window_menu_popover != nullptr);
      m_drag_offset_x = m_drag_orig_rect.left - px;
      m_drag_offset_y = m_drag_orig_rect.top - py;
      const int orig_w = m_drag_orig_rect.right - m_drag_orig_rect.left;
      const int orig_h = m_drag_orig_rect.bottom - m_drag_orig_rect.top;
      const int max_dim = std::max (orig_w, orig_h);
      m_drag_base_scale =
          max_dim > 0
              ? std::clamp (static_cast<double> (kWindowDndSize * scale) /
                                max_dim,
                            0.38, 0.82)
              : 0.65;
      m_drag_scale_from = 1.0;
      m_drag_cur_scale = 1.0;
      m_drag_target_scale = m_drag_base_scale;
      m_drag_over_thumb = false;
      on_drag_update (nullptr, cur_lx - start_lx, cur_ly - start_ly, nullptr);
      if (!m_drag_active) {
        reset_drag_state (false);
        return false;
      }
      return true;
    }
  }
  return false;
}

void OverviewView::finish_direct_touch_drag (bool cancel)
{
  if (!m_wmptr_synth_drag)
    return;
  const DirectTouchDragTarget tgt = m_direct_touch_drag_target;
  const POINT cli = m_wmptr_synth_last_cli;
  m_wmptr_synth_drag = false;
  m_wmptr_synth_from_hid = false;
  m_direct_touch_drag_target = DirectTouchDragTarget::None;
  const int sc =
      (m_window != nullptr)
          ? std::max (gtk_widget_get_scale_factor (m_window), 1)
          : 1;
  const double cur_lx = static_cast<double> (cli.x) / sc;
  const double cur_ly = static_cast<double> (cli.y) / sc;
  switch (tgt) {
    case DirectTouchDragTarget::Dash:
      if (m_dash != nullptr)
        overview_dash_touch_drag_end (m_dash, m_root, cur_lx, cur_ly, cancel);
      break;
    case DirectTouchDragTarget::AppGrid:
      if (m_app_grid != nullptr) {
        app_grid_touch_drag_end (m_app_grid, m_root, cur_lx, cur_ly, cancel);
      }
      break;
    case DirectTouchDragTarget::WindowSlot:
      if (cancel) {
        reset_drag_state (true);
        flush_pending_post_drag_rebuild ();
      } else {
        on_drag_end (nullptr, cur_lx - m_drag_press_lx,
                     cur_ly - m_drag_press_ly, nullptr);
      }
      break;
    case DirectTouchDragTarget::None:
      break;
  }
}

void OverviewView::cancel_touch_long_press ()
{
  if (m_wmptr_lp_timer != 0) {
    g_source_remove (m_wmptr_lp_timer);
    m_wmptr_lp_timer = 0;
  }
  if (m_wmptr_synth_drag)
    finish_direct_touch_drag (true);
  m_wmptr_lp_pid = 0;
  m_wmptr_lp_active = false;
}

void OverviewView::start_touch_long_press_at (POINT scr_pt, uint32_t pid)
{
  if (!is_open () || m_hwnd == nullptr || !IsWindow (m_hwnd) ||
      m_search_mode || m_folder_dialog_open || m_touch_max_fingers >= 2) {
    return;
  }
  // Raw HID (pid == 0) and WM_POINTERDOWN (pid != 0) may both fire for the
  // same single-finger touchdown: never reset or duplicate the live timer,
  // just attach the pointer id and refined screen point when WM_POINTERDOWN
  // arrives right after Raw HID.
  if (m_wmptr_lp_active) {
    if (pid != 0 && m_wmptr_lp_pid == 0) {
      m_wmptr_lp_pid = pid;
      if (m_wmptr_lp_timer != 0)
        m_wmptr_lp_start_scr = scr_pt;
    }
    return;
  }
  cancel_touch_long_press ();
  m_wmptr_lp_up_us = 0;
  m_wmptr_lp_active = true;
  m_wmptr_lp_pid = pid;
  m_wmptr_lp_start_scr = scr_pt;
  m_wmptr_lp_menu_opened = false;
  m_wmptr_lp_timer = g_timeout_add (
      kLongPressMenuDelayMs,
      +[] (gpointer ud) -> gboolean {
        auto *ov = static_cast<OverviewView *> (ud);
        if (ov == nullptr)
          return G_SOURCE_REMOVE;
        ov->m_wmptr_lp_timer = 0;
        if (!ov->is_open () || ov->m_hwnd == nullptr ||
            !IsWindow (ov->m_hwnd) || ov->m_root == nullptr ||
            ov->m_window == nullptr || ov->m_search_mode ||
            ov->m_folder_dialog_open || ov->m_touch_max_fingers >= 2 ||
            !ov->m_wmptr_lp_active) {
          return G_SOURCE_REMOVE;
        }
        POINT cli = ov->m_wmptr_lp_start_scr;
        if (!ScreenToClient (ov->m_hwnd, &cli))
          return G_SOURCE_REMOVE;
        const int sc =
            std::max (gtk_widget_get_scale_factor (ov->m_window), 1);
        const double lx = static_cast<double> (cli.x) / sc;
        const double ly = static_cast<double> (cli.y) / sc;
        if (cli.y >= ov->m_dash_top && ov->m_dash != nullptr) {
          if (overview_dash_trigger_long_press_menu_at (ov->m_dash,
                                                        ov->m_root, lx, ly)) {
            ov->m_wmptr_lp_menu_opened = true;
            g_print ("[ov-lp] triggered target=dash (%.0f,%.0f)\n", lx, ly);
          }
          return G_SOURCE_REMOVE;
        }
        if (ov->m_app_grid_mode && ov->m_app_grid != nullptr) {
          if (app_grid_trigger_long_press_menu_at (ov->m_app_grid,
                                                   ov->m_root, lx, ly)) {
            ov->m_wmptr_lp_menu_opened = true;
            g_print ("[ov-lp] triggered target=app-grid (%.0f,%.0f)\n", lx,
                     ly);
          }
          return G_SOURCE_REMOVE;
        }
        if (!ov->m_app_grid_mode && !ov->m_drag_active) {
          if (ov->m_drag_long_press_menu_opened &&
              ov->m_window_menu_popover != nullptr) {
            ov->m_wmptr_lp_menu_opened = true;
            ov->m_drag_long_press_menu_us = g_get_monotonic_time ();
            return G_SOURCE_REMOVE;
          }
          if (ov->m_drag_slot >= 0 && ov->m_drag_long_press_timer != 0) {
            g_source_remove (ov->m_drag_long_press_timer);
            ov->m_drag_long_press_timer = 0;
            slot_drag_long_press_timeout_cb (ov);
            return G_SOURCE_REMOVE;
          }
          const int active_ws = std::max (ov->m_desktop_active, 0);
          for (int i = 0; i < static_cast<int> (ov->m_slots.size ()); ++i) {
            if (ov->m_slots[i].desktop_index != active_ws)
              continue;
            const RECT r = ov->slot_display_rect (i);
            if (cli.x >= r.left && cli.x < r.right && cli.y >= r.top &&
                cli.y < r.bottom) {
              ov->m_wmptr_lp_menu_opened = true;
              ov->m_drag_long_press_menu_us = g_get_monotonic_time ();
              ov->show_window_slot_context_menu (ov->m_slots[i].target, lx,
                                                 ly);
              g_print ("[ov-lp] triggered target=slot (%.0f,%.0f)\n", lx, ly);
              break;
            }
          }
        }
        return G_SOURCE_REMOVE;
      },
      this);
}

void OverviewView::update_touch_long_press_at (POINT scr_pt, uint32_t pid, bool from_hid)
{
  if (m_wmptr_synth_drag) {
    if (from_hid != m_wmptr_synth_from_hid)
      return;
    if (m_hwnd == nullptr || !IsWindow (m_hwnd) || m_window == nullptr)
      return;
    POINT cli = scr_pt;
    if (!ScreenToClient (m_hwnd, &cli))
      return;
    if (cli.x != m_wmptr_synth_last_cli.x ||
        cli.y != m_wmptr_synth_last_cli.y) {
      m_wmptr_synth_last_cli = cli;
      const int sc = std::max (gtk_widget_get_scale_factor (m_window), 1);
      const double cur_lx = static_cast<double> (cli.x) / sc;
      const double cur_ly = static_cast<double> (cli.y) / sc;
      switch (m_direct_touch_drag_target) {
        case DirectTouchDragTarget::Dash:
          if (m_dash != nullptr)
            overview_dash_touch_drag_update (m_dash, m_root, cur_lx, cur_ly);
          break;
        case DirectTouchDragTarget::AppGrid:
          if (m_app_grid != nullptr)
            app_grid_touch_drag_update (m_app_grid, m_root, cur_lx, cur_ly);
          break;
        case DirectTouchDragTarget::WindowSlot:
          on_drag_update (nullptr, cur_lx - m_drag_press_lx,
                          cur_ly - m_drag_press_ly, nullptr);
          break;
        case DirectTouchDragTarget::None:
          break;
      }
    }
    return;
  }
  if (pid != 0 && m_wmptr_lp_pid != 0 && pid != m_wmptr_lp_pid)
    return;
  const double eff_scale =
      std::max (winome::ui_scale_for_monitor (m_monitor).effective_scale, 1.0);
  const double move_px = std::hypot (
      static_cast<double> (scr_pt.x - m_wmptr_lp_start_scr.x),
      static_cast<double> (scr_pt.y - m_wmptr_lp_start_scr.y));
  if (m_wmptr_lp_timer != 0) {
    if (move_px >= 18.0 * eff_scale)
      cancel_touch_long_press ();
    return;
  }
  // Unified direct C++ touch-drag handoff after the long-press menu opens:
  // completely bypasses fake WM_LBUTTONDOWN / GetKeyState(VK_LBUTTON) /
  // SetCapture so Dash, App Grid, and Window Slots all trigger with the exact
  // same crisp 12dp feel regardless of how long the menu has been open.
  if (m_wmptr_lp_active && m_wmptr_lp_menu_opened &&
      move_px >= 12.0 * eff_scale && !has_active_gtk_drag_moving () &&
      m_hwnd != nullptr && IsWindow (m_hwnd) && m_window != nullptr) {
    POINT start_cli = m_wmptr_lp_start_scr;
    POINT cur_cli = scr_pt;
    if (ScreenToClient (m_hwnd, &start_cli) &&
        ScreenToClient (m_hwnd, &cur_cli)) {
      const int sc = std::max (gtk_widget_get_scale_factor (m_window), 1);
      const double start_lx = static_cast<double> (start_cli.x) / sc;
      const double start_ly = static_cast<double> (start_cli.y) / sc;
      const double cur_lx = static_cast<double> (cur_cli.x) / sc;
      const double cur_ly = static_cast<double> (cur_cli.y) / sc;

      reset_stalled_gtk_drags_preserving_menu ();
      m_wmptr_synth_drag = true;
      m_wmptr_synth_from_hid = from_hid;
      m_wmptr_synth_last_cli = cur_cli;

      DirectTouchDragTarget started = DirectTouchDragTarget::None;
      if (start_cli.y >= m_dash_top && m_dash != nullptr) {
        if (overview_dash_touch_drag_begin (m_dash, m_root, start_lx,
                                            start_ly, cur_lx, cur_ly)) {
          started = DirectTouchDragTarget::Dash;
        }
      } else if (m_app_grid_mode && m_app_grid != nullptr) {
        if (app_grid_touch_drag_begin (m_app_grid, m_root, start_lx,
                                       start_ly, cur_lx, cur_ly)) {
          started = DirectTouchDragTarget::AppGrid;
        }
      } else if (!m_app_grid_mode) {
        if (begin_direct_slot_touch_drag (start_lx, start_ly, cur_lx,
                                          cur_ly)) {
          started = DirectTouchDragTarget::WindowSlot;
        }
      }

      if (started != DirectTouchDragTarget::None) {
        m_direct_touch_drag_target = started;
        m_wmptr_lp_menu_opened = false;
        g_print ("[ov-lp] direct-drag begin target=%d from_hid=%d "
                 "(%ld,%ld)->(%ld,%ld)\n",
                 static_cast<int> (started), from_hid ? 1 : 0, start_cli.x,
                 start_cli.y, cur_cli.x, cur_cli.y);
      } else {
        m_wmptr_synth_drag = false;
        m_wmptr_synth_from_hid = false;
        m_direct_touch_drag_target = DirectTouchDragTarget::None;
      }
    }
  }
}

void OverviewView::end_touch_long_press (gint64 now_us, uint32_t pid)
{
  if (!m_wmptr_lp_active && !m_wmptr_synth_drag)
    return;
  if (pid != 0 && m_wmptr_lp_pid != 0 && pid != m_wmptr_lp_pid)
    return;
  const bool was_synth = m_wmptr_synth_drag;
  const bool opened = m_wmptr_lp_menu_opened;
  if (was_synth)
    finish_direct_touch_drag (false);
  cancel_touch_long_press ();
  if (opened || was_synth) {
    m_wmptr_lp_up_us = now_us;
    if (opened && !was_synth) {
      m_drag_long_press_menu_us = now_us;
      if (m_app_grid != nullptr)
        app_grid_refresh_long_press_suppress_us (m_app_grid);
      if (m_dash != nullptr)
        overview_dash_refresh_long_press_suppress_us (m_dash);
      reset_stalled_gtk_drags_preserving_menu ();
    }
  }
  m_wmptr_lp_menu_opened = false;
}

void OverviewView::show_window_slot_context_menu (HWND target_hwnd, double lx, double ly)
{
  if (target_hwnd == nullptr || !IsWindow (target_hwnd) || m_root == nullptr)
    return;
  close_window_slot_context_menu ();

  std::string title_utf8;
  {
    wchar_t wtitle[256] = {};
    const int n = GetWindowTextW (target_hwnd, wtitle, 256);
    if (n > 0) {
      const int u8 = WideCharToMultiByte (CP_UTF8, 0, wtitle, n, nullptr, 0,
                                          nullptr, nullptr);
      if (u8 > 0) {
        title_utf8.resize (static_cast<size_t> (u8));
        WideCharToMultiByte (CP_UTF8, 0, wtitle, n, &title_utf8[0], u8,
                             nullptr, nullptr);
      }
    }
  }
  std::string proc_utf8;
  {
    DWORD pid = 0;
    GetWindowThreadProcessId (target_hwnd, &pid);
    if (pid != 0) {
      HANDLE hp = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
      if (hp != nullptr) {
        wchar_t wpath[MAX_PATH] = {};
        DWORD sz = MAX_PATH;
        if (QueryFullProcessImageNameW (hp, 0, wpath, &sz) && sz > 0) {
          const wchar_t *base = wcsrchr (wpath, L'\\');
          const wchar_t *name = base != nullptr ? base + 1 : wpath;
          const int u8 = WideCharToMultiByte (CP_UTF8, 0, name, -1, nullptr,
                                              0, nullptr, nullptr);
          if (u8 > 1) {
            proc_utf8.resize (static_cast<size_t> (u8 - 1));
            WideCharToMultiByte (CP_UTF8, 0, name, -1, &proc_utf8[0], u8,
                                 nullptr, nullptr);
          }
        }
        CloseHandle (hp);
      }
    }
  }

  GtkWidget *popover = gtk_popover_new ();
  install_bundled_fonts (popover);
  gtk_widget_add_css_class (popover, "winome-window-hud");
  gtk_popover_set_has_arrow (GTK_POPOVER (popover), FALSE);
  // Disable modal autohide grab so right-clicking another window card closes
  // this HUD and immediately opens the new window's HUD in one click.
  gtk_popover_set_autohide (GTK_POPOVER (popover), FALSE);
  gtk_popover_set_position (GTK_POPOVER (popover), GTK_POS_TOP);
  gtk_widget_set_parent (popover, m_root);

  // Anchor centered over the clicked window card (or pointer if slot not found)
  // so the HUD floats like a GNOME action overlay rather than a context menu (#61).
  int anchor_x = static_cast<int> (lx);
  int anchor_y = static_cast<int> (ly);
  const int scale =
      m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                          : 1;
  int slot_ws = m_desktop_active;
  for (const SlotEntry &s : m_slots) {
    if (s.target == target_hwnd) {
      slot_ws = s.desktop_index;
      anchor_x = static_cast<int> ((s.current.left + s.current.right) / 2 / scale);
      anchor_y = static_cast<int> ((s.current.top + s.current.bottom) / 2 / scale);
      break;
    }
  }
  GdkRectangle anchor = {anchor_x, anchor_y, 1, 1};
  gtk_popover_set_pointing_to (GTK_POPOVER (popover), &anchor);

  GtkWidget *card = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_add_css_class (card, "winome-window-hud-card");

  // Compact header with app icon + window title.
  GtkWidget *hdr = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_add_css_class (hdr, "winome-window-hud-header");
  GdkTexture *app_tex = winome_window_app_icon (target_hwnd, 20 * scale);
  if (app_tex != nullptr) {
    GtkWidget *ico = gtk_picture_new_for_paintable (GDK_PAINTABLE (app_tex));
    gtk_picture_set_content_fit (GTK_PICTURE (ico), GTK_CONTENT_FIT_CONTAIN);
    gtk_widget_set_size_request (ico, 18, 18);
    gtk_box_append (GTK_BOX (hdr), ico);
    g_object_unref (app_tex);
  }
  GtkWidget *title_lbl = gtk_label_new (
      !title_utf8.empty () ? title_utf8.c_str ()
                           : (!proc_utf8.empty () ? proc_utf8.c_str ()
                                                  : tr ("Window", "窗口")));
  gtk_widget_add_css_class (title_lbl, "winome-window-hud-title");
  gtk_label_set_xalign (GTK_LABEL (title_lbl), 0.0f);
  gtk_label_set_ellipsize (GTK_LABEL (title_lbl), PANGO_ELLIPSIZE_END);
  gtk_label_set_max_width_chars (GTK_LABEL (title_lbl), 30);
  gtk_box_append (GTK_BOX (hdr), title_lbl);
  gtk_box_append (GTK_BOX (card), hdr);

  auto make_pill_btn = [&] (const char *icon_name, const char *label_text,
                            bool destructive = false) -> GtkWidget * {
    GtkWidget *btn = gtk_button_new ();
    gtk_widget_add_css_class (btn, "winome-window-hud-pill");
    if (destructive)
      gtk_widget_add_css_class (btn, "destructive");
    gtk_widget_set_focus_on_click (btn, FALSE);
    GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_halign (row, GTK_ALIGN_CENTER);
    if (icon_name != nullptr && icon_name[0] != '\0') {
      GtkWidget *ic = gtk_image_new_from_icon_name (icon_name);
      gtk_image_set_pixel_size (GTK_IMAGE (ic), 15);
      gtk_box_append (GTK_BOX (row), ic);
    }
    if (label_text != nullptr && label_text[0] != '\0') {
      GtkWidget *lbl = gtk_label_new (label_text);
      gtk_label_set_single_line_mode (GTK_LABEL (lbl), TRUE);
      gtk_box_append (GTK_BOX (row), lbl);
    }
    gtk_button_set_child (GTK_BUTTON (btn), row);
    return btn;
  };

  // Primary horizontal action capsule bar: Workspaces / Displays / Close.
  GtkWidget *actions_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_add_css_class (actions_row, "winome-window-hud-actions");

  const HMONITOR src_mon = resolve_monitor ();
  const int ws_count = static_cast<int> (m_desktops.size ());
  if (ws_count > 1) {
    struct MoveWsCtx {
      OverviewView *self;
      HWND target;
      HMONITOR mon;
      int dst_ws;
    };
    const int max_ws_pills = std::min (ws_count, 5);
    for (int w = 0; w < max_ws_pills; ++w) {
      if (w == slot_ws)
        continue;
      char wbuf[32];
      std::snprintf (wbuf, sizeof (wbuf), "%s %d", tr ("WS", "工作区"), w + 1);
      GtkWidget *wbtn = make_pill_btn ("go-next-symbolic", wbuf);
      auto *wctx = new MoveWsCtx{this, target_hwnd, src_mon, w};
      g_object_set_data_full (
          G_OBJECT (wbtn), "ov-move-ws-ctx", wctx,
          [] (gpointer p) { delete static_cast<MoveWsCtx *> (p); });
      g_signal_connect (
          wbtn, "clicked",
          G_CALLBACK (+[] (GtkButton *, gpointer ud) {
            auto *c = static_cast<MoveWsCtx *> (ud);
            if (c == nullptr || c->self == nullptr)
              return;
            c->self->close_window_slot_context_menu ();
            if (IsWindow (c->target)) {
              g_suppress_ws_change_rebuild = true;
              ws::move_window_to_workspace (c->target, c->mon, c->dst_ws);
              g_suppress_ws_change_rebuild = false;
              overview_refresh_all_open ();
              schedule_dash_resync (120);
            }
          }),
          wctx);
      gtk_box_append (GTK_BOX (actions_row), wbtn);
    }
  }

  // Move to Display N pills (multi-monitor transfer).
  const auto monitors = enumerate_monitors ();
  struct MoveWinCtx {
    OverviewView *self;
    HWND target;
    HMONITOR dst_mon;
    RECT dst_rect;
  };
  for (size_t i = 0; i < monitors.size (); ++i) {
    if (monitors[i].hmonitor == nullptr || monitors[i].hmonitor == src_mon)
      continue;
    char lbl_buf[64];
    std::snprintf (lbl_buf, sizeof (lbl_buf), "%s %zu",
                   tr ("Display", "屏幕"), i + 1);
    GtkWidget *btn = make_pill_btn ("video-display-symbolic", lbl_buf);
    auto *ctx = new MoveWinCtx{this, target_hwnd, monitors[i].hmonitor,
                               monitors[i].monitor_rect};
    g_object_set_data_full (
        G_OBJECT (btn), "ov-move-win-ctx", ctx,
        [] (gpointer p) { delete static_cast<MoveWinCtx *> (p); });
    auto on_move_win_clicked = +[] (GtkButton *, gpointer ud) {
      auto *c = static_cast<MoveWinCtx *> (ud);
      if (c == nullptr || c->self == nullptr)
        return;
      c->self->close_window_slot_context_menu ();
      if (IsWindow (c->target)) {
        const int dst_ws =
            std::max (0, ws::active_for_monitor (c->dst_mon));
        POINT dst_pt{(c->dst_rect.left + c->dst_rect.right) / 2,
                     (c->dst_rect.top + c->dst_rect.bottom) / 2};
        g_suppress_ws_change_rebuild = true;
        ws::transfer_window_to_monitor_workspace (
            c->target, c->dst_mon, dst_ws, dst_pt, false);
        g_suppress_ws_change_rebuild = false;
        overview_refresh_all_open ();
        schedule_dash_resync (120);
        g_timeout_add (
            200,
            +[] (gpointer) -> gboolean {
              if (overview_active ())
                overview_refresh_all_open ();
              return G_SOURCE_REMOVE;
            },
            nullptr);
        g_timeout_add (
            480,
            +[] (gpointer) -> gboolean {
              if (overview_active ())
                overview_refresh_all_open ();
              return G_SOURCE_REMOVE;
            },
            nullptr);
      }
    };
    g_signal_connect (btn, "clicked", G_CALLBACK (on_move_win_clicked), ctx);
    gtk_box_append (GTK_BOX (actions_row), btn);
  }

  struct CloseWinCtx {
    OverviewView *self;
    HWND target;
  };
  GtkWidget *close_btn =
      make_pill_btn ("window-close-symbolic", tr ("Close", "关闭"), true);
  auto *cctx = new CloseWinCtx{this, target_hwnd};
  g_object_set_data_full (
      G_OBJECT (close_btn), "ov-close-win-ctx", cctx,
      [] (gpointer p) { delete static_cast<CloseWinCtx *> (p); });
  g_signal_connect (
      close_btn, "clicked",
      G_CALLBACK (+[] (GtkButton *, gpointer ud) {
        auto *c = static_cast<CloseWinCtx *> (ud);
        if (c == nullptr || c->self == nullptr)
          return;
        c->self->close_window_slot_context_menu ();
        if (IsWindow (c->target)) {
          PostMessageW (c->target, WM_CLOSE, 0, 0);
          c->self->schedule_delayed_rebuild (140, c->target);
        }
      }),
      cctx);
  gtk_box_append (GTK_BOX (actions_row), close_btn);
  gtk_box_append (GTK_BOX (card), actions_row);

  // Plugin-contributed overview.window_menu actions & declarative slots (#0).
  const auto p_actions = plugin_host_get_context_actions (
      "overview.window_menu", proc_utf8, title_utf8);
  const auto p_slots =
      plugin_host_snapshot_ui_slots ("overview.window_menu");
  if (!p_actions.empty () || !p_slots.empty ()) {
    GtkWidget *sep = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_add_css_class (sep, "winome-window-hud-sep");
    gtk_box_append (GTK_BOX (card), sep);
    if (!p_actions.empty ()) {
      GtkWidget *prow = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
      gtk_widget_add_css_class (prow, "winome-window-hud-actions");
      struct OvWinPluginAct {
        OverviewView *self;
        std::string plugin_id;
        std::string action_id;
        std::string app_id;
        std::string app_name;
      };
      for (const auto &act : p_actions) {
        GtkWidget *pbtn = make_pill_btn (nullptr, act.title.c_str ());
        auto *pctx = new OvWinPluginAct{this, act.plugin_id, act.action_id,
                                        proc_utf8, title_utf8};
        g_object_set_data_full (
            G_OBJECT (pbtn), "ov-win-plugin-act", pctx,
            [] (gpointer p) { delete static_cast<OvWinPluginAct *> (p); });
        g_signal_connect (
            pbtn, "clicked",
            G_CALLBACK (+[] (GtkButton *, gpointer ud) {
              auto *p = static_cast<OvWinPluginAct *> (ud);
              if (p == nullptr || p->self == nullptr)
                return;
              p->self->close_window_slot_context_menu ();
              plugin_host_emit_context_action (
                  p->plugin_id, "overview.window_menu", p->action_id,
                  p->app_id, p->app_name);
            }),
            pctx);
        gtk_box_append (GTK_BOX (prow), pbtn);
      }
      gtk_box_append (GTK_BOX (card), prow);
    }
    if (!p_slots.empty ()) {
      GtkWidget *slot_host = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
      rebuild_plugin_slot_box_gtk (
          slot_host, "overview.window_menu", p_slots,
          PluginUiSurface::PopoverCard,
          [] (const std::string &pid, const std::string &sl,
              const std::string &wid, const std::string &ev,
              const std::string &val) {
            plugin_host_emit_ui_event (pid, sl, wid, ev, val);
          });
      gtk_box_append (GTK_BOX (card), slot_host);
    }
  }

  gtk_popover_set_child (GTK_POPOVER (popover), card);
  attach_context_popover_keyboard_nav (popover);
  attach_context_popover_map_effects (popover, 135, &restack_locked);
  g_signal_connect (
      popover, "closed",
      G_CALLBACK (+[] (GtkPopover *p, gpointer ud) {
        auto *self = static_cast<OverviewView *> (ud);
        if (self != nullptr && self->m_window_menu_popover == GTK_WIDGET (p))
          self->m_window_menu_popover = nullptr;
        if (gtk_widget_get_parent (GTK_WIDGET (p)) != nullptr)
          gtk_widget_unparent (GTK_WIDGET (p));
      }),
      this);

  m_window_menu_popover = popover;
  popup_context_popover_with_foreground (popover, m_window);
}

bool OverviewView::handle_escape ()
{
  if (!is_open ())
    return false;
  if (m_window_menu_popover != nullptr) {
    close_window_slot_context_menu ();
    return true;
  }
  if (m_dash != nullptr && overview_dash_has_open_menu (m_dash)) {
    overview_dash_close_menu (m_dash);
    return true;
  }
  if (m_app_grid != nullptr && app_grid_has_open_menu (m_app_grid)) {
    app_grid_close_menu (m_app_grid);
    return true;
  }
  if (m_search != nullptr) {
    const char *txt = gtk_editable_get_text (GTK_EDITABLE (m_search));
    if (txt != nullptr && txt[0] != '\0') {
      gtk_editable_set_text (GTK_EDITABLE (m_search), "");
      restore_focus_if_active ();
      return true;
    }
  }
  if (m_app_grid_mode || m_target_state == ControlsState::APP_GRID ||
      (!m_placed && m_pending_show_state == ControlsState::APP_GRID)) {
    if (m_app_grid != nullptr && app_grid_close_open_folder (m_app_grid))
      return true;
    toggle_app_grid ();
    return true;
  }
  dismiss ("esc");
  return true;
}

bool OverviewView::hit_test_screen_point (POINT screen_pt, int *out_ws, bool *out_create_new)
{
  if (!is_open () || m_search_mode || m_folder_dialog_open)
    return false;
  HMONITOR mon = resolve_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  if (mon == nullptr || !GetMonitorInfoW (mon, &mi))
    return false;
  if (screen_pt.x < mi.rcMonitor.left || screen_pt.x >= mi.rcMonitor.right ||
      screen_pt.y < mi.rcMonitor.top + m_panel_height ||
      screen_pt.y >= mi.rcMonitor.bottom) {
    return false;
  }
  const int px = screen_pt.x - mi.rcMonitor.left;
  const int py = screen_pt.y - (mi.rcMonitor.top + m_panel_height);
  const int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
  int thumb_pill = -1;
  int peek_ws = -1;
  const int tgt = resolve_drag_drop_workspace (px, py, scale, &thumb_pill, &peek_ws);
  if (tgt >= 0) {
    if (out_ws != nullptr)
      *out_ws = tgt;
    if (out_create_new != nullptr)
      *out_create_new = (tgt == static_cast<int> (m_desktops.size ()));
    return true;
  }
  if (out_ws != nullptr)
    *out_ws = std::max (m_desktop_active, 0);
  if (out_create_new != nullptr)
    *out_create_new = false;
  return true;
}

void OverviewView::set_external_drop_highlight (POINT screen_pt)
{
  if (!is_open () || m_search_mode || m_folder_dialog_open) {
    clear_external_drop_highlight ();
    return;
  }
  HMONITOR mon = resolve_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  if (mon == nullptr || !GetMonitorInfoW (mon, &mi) ||
      screen_pt.x < mi.rcMonitor.left || screen_pt.x >= mi.rcMonitor.right ||
      screen_pt.y < mi.rcMonitor.top + m_panel_height ||
      screen_pt.y >= mi.rcMonitor.bottom) {
    clear_external_drop_highlight ();
    return;
  }
  const int px = screen_pt.x - mi.rcMonitor.left;
  const int py = screen_pt.y - (mi.rcMonitor.top + m_panel_height);
  const int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
  int thumb_pill = -1;
  int peek_ws = -1;
  const int tgt = resolve_drag_drop_workspace (px, py, scale, &thumb_pill, &peek_ws);
  int want_ws_ring = -1;
  int want_pill = -1;
  if (tgt >= 0) {
    want_pill = thumb_pill;
    want_ws_ring = peek_ws;
  } else {
    want_ws_ring = std::max (m_desktop_active, 0);
    want_pill = want_ws_ring;
  }
  if (m_thumbs != nullptr)
    overview_thumbs_set_drop_target (m_thumbs, want_pill);
  if (m_ext_drop_highlight_ws != want_ws_ring) {
    m_ext_drop_highlight_ws = want_ws_ring;
    redraw_ws_bg ();
  }
}

void OverviewView::clear_external_drop_highlight ()
{
  if (m_ext_drop_highlight_ws != -1) {
    m_ext_drop_highlight_ws = -1;
    redraw_ws_bg ();
  }
  if (!m_drag_active && m_thumbs != nullptr)
    overview_thumbs_set_drop_target (m_thumbs, -1);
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
  if (m_window == nullptr || !gtk_widget_get_visible (m_window))
    return;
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

  if (m_drag_long_press_timer != 0) {
    g_source_remove (m_drag_long_press_timer);
    m_drag_long_press_timer = 0;
  }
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
  if (g_live_wallpaper_owner == this) {
    live_wallpaper_stop ();
    g_using_live_wallpaper = false;
    g_live_wallpaper_owner = nullptr;
    g_live_wallpaper_gpu_active = false;
    g_live_wallpaper_gpu_w = 0;
    g_live_wallpaper_gpu_h = 0;
    g_live_wallpaper_gpu_seq = 0;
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

// --- Custom widget implementations bound to OverviewView::owner --------------

bool
app_grid_clip_owner_unobstructed (OverviewView *v)
{
  if (v == nullptr)
    return false;
  return !v->m_search_mode && !v->m_folder_dialog_open &&
         !v->m_clear_dcomp_app_grid_on_after_paint;
}

bool
app_grid_clip_can_capture (OverviewView *v)
{
  if (v == nullptr)
    return false;
  return v->m_anim.source == 0 && v->m_switch_source == 0 &&
         v->m_target_state == ControlsState::APP_GRID &&
         app_grid_clip_owner_unobstructed (v);
}

void
app_grid_clip_on_page0_captured (OverviewView *v)
{
  if (v != nullptr)
    v->preupload_dcomp_app_grid_if_ready ();
}


// --- Shared view lookup & cross-view helpers ---------------------------------

OverviewView *
find_view (HMONITOR mon)
{
  if (mon == nullptr)
    return nullptr;
  for (auto &up : g_views) {
    if (up && up->m_monitor == mon)
      return up.get ();
  }
  return nullptr;
}

OverviewView *
find_open_view (HMONITOR mon)
{
  OverviewView *v = find_view (mon);
  return (v != nullptr && v->is_open ()) ? v : nullptr;
}

OverviewView *
find_any_open_view (OverviewView *exclude)
{
  for (auto &up : g_views) {
    if (up && up.get () != exclude && up->is_open ())
      return up.get ();
  }
  return nullptr;
}

OverviewView *
get_or_create_view (HMONITOR mon)
{
  if (!is_valid_monitor (mon))
    mon = monitor_manager_active_monitor ();
  if (!is_valid_monitor (mon))
    mon = monitor_manager_os_primary_monitor ();
  if (mon == nullptr)
    return nullptr;
  if (OverviewView *existing = find_view (mon))
    return existing;
  auto view = std::make_unique<OverviewView> ();
  view->init_for_monitor (mon);
  OverviewView *raw = view.get ();
  g_views.push_back (std::move (view));
  return raw;
}

void
prune_disconnected_views (void)
{
  const auto monitors = enumerate_monitors ();
  for (size_t i = 0; i < g_views.size ();) {
    bool present = false;
    if (g_views[i]) {
      for (const auto &m : monitors) {
        if (m.hmonitor == g_views[i]->m_monitor) {
          present = true;
          break;
        }
      }
    }
    if (!present) {
      if (g_views[i])
        g_views[i]->destroy_view ();
      g_views.erase (g_views.begin () + static_cast<ptrdiff_t> (i));
    } else {
      ++i;
    }
  }
}

bool
is_any_overview_view_hwnd (HWND h)
{
  if (h == nullptr)
    return false;
  for (const auto &up : g_views) {
    if (up && (up->m_hwnd == h || up->dcomp_hwnd () == h ||
               up->live_wp_hwnd () == h)) {
      return true;
    }
  }
  return false;
}

OverviewView *
active_chrome_or_focused_view (void)
{
  if (g_chrome_owner_view != nullptr && g_chrome_owner_view->is_open ())
    return g_chrome_owner_view;
  if (g_focused_view != nullptr && g_focused_view->is_open ())
    return g_focused_view;
  return find_any_open_view ();
}

bool
view_can_auto_focus_search (OverviewView *v)
{
  return v != nullptr && v->can_auto_focus_overview_search ();
}

HWND
view_hwnd (OverviewView *v)
{
  return v != nullptr ? v->m_hwnd : nullptr;
}

HWND
view_panel_hwnd (OverviewView *v)
{
  return v != nullptr ? v->panel_hwnd_for_view () : g_panel_hwnd;
}

HWND
active_folder_hwnd (void)
{
  for (const auto &up : g_views) {
    if (up && up->m_app_grid != nullptr) {
      HWND fh = static_cast<HWND> (app_grid_get_folder_hwnd (up->m_app_grid));
      if (is_visible_hwnd (fh))
        return fh;
    }
  }
  return nullptr;
}

bool
is_external_foreground_target (HWND fg)
{
  if (fg == nullptr || !IsWindow (fg))
    return false;
  if (is_any_overview_view_hwnd (fg) || is_any_panel_hwnd (fg) ||
      fg == g_chrome_hwnd || fg == l5_chrome_hwnd () ||
      fg == drag_ghost_hwnd ()) {
    return false;
  }
  DWORD fg_pid = 0;
  GetWindowThreadProcessId (fg, &fg_pid);
  if (fg_pid == 0 || fg_pid == GetCurrentProcessId ())
    return false;
  wchar_t cls[128] = {};
  if (GetClassNameW (fg, cls, 128) > 0) {
    if (std::wcscmp (cls, L"Windows.UI.Core.CoreWindow") == 0 ||
        std::wcscmp (cls, L"XamlExplorerHostIslandWindow") == 0 ||
        std::wcscmp (cls, L"Shell_TrayWnd") == 0 ||
        std::wcscmp (cls, L"Shell_SecondaryTrayWnd") == 0 ||
        std::wcscmp (cls, L"Progman") == 0 ||
        std::wcscmp (cls, L"WorkerW") == 0 ||
        std::wcscmp (cls, L"SHELLDLL_DefView") == 0 ||
        std::wcscmp (cls, L"SysListView32") == 0) {
      return false;
    }
  }
  if (is_overview_default_blacklisted_hwnd (fg, true))
    return false;
  return true;
}

void
on_live_wallpaper_gpu_handle (HANDLE local_handle, int width, int height,
                              uint64_t seq, void *user_data G_GNUC_UNUSED)
{
  OverviewView *owner = g_live_wallpaper_owner;
  if (local_handle == nullptr || width <= 0 || height <= 0 ||
      owner == nullptr || owner->m_window == nullptr ||
      !gtk_widget_get_visible (owner->m_window) || !g_using_live_wallpaper ||
      !owner->is_dcomp_wallpaper_active () || !owner->m_dcomp_layer) {
    if (local_handle != nullptr)
      CloseHandle (local_handle);
    g_live_wallpaper_gpu_active = false;
    g_live_wallpaper_gpu_w = 0;
    g_live_wallpaper_gpu_h = 0;
    g_live_wallpaper_gpu_seq = 0;
    if (owner != nullptr && owner->m_dcomp_layer)
      owner->m_dcomp_layer->clear_live_gpu_surface ();
    return;
  }

  if (owner->m_dcomp_layer->set_live_gpu_surface (local_handle, width, height,
                                                  seq)) {
    g_live_wallpaper_gpu_active = true;
    g_live_wallpaper_gpu_w = width;
    g_live_wallpaper_gpu_h = height;
    g_live_wallpaper_gpu_seq = seq;
    // Stage B zero-copy GPU surface plays directly in DWM without CPU readback
    // or Cairo redraw: immediately unpause unless hidden in Search Mode.
    if (!owner->m_search_mode)
      live_wallpaper_set_paused (false);
    g_print ("[ov-dcomp] zero-copy GPU live wallpaper bound %dx%d seq=%llu\n",
             width, height, static_cast<unsigned long long> (seq));
    if (!owner->m_search_mode)
      owner->redraw_ws_bg ();
  } else {
    g_live_wallpaper_gpu_active = false;
    g_live_wallpaper_gpu_w = 0;
    g_live_wallpaper_gpu_h = 0;
    g_live_wallpaper_gpu_seq = 0;
  }
}

void
on_live_wallpaper_frame (GdkTexture *full_tex, GdkTexture *thumb_tex,
                         void *user_data G_GNUC_UNUSED)
{
  OverviewView *owner = g_live_wallpaper_owner;
  if ((full_tex == nullptr && thumb_tex == nullptr) || owner == nullptr ||
      owner->m_window == nullptr ||
      !gtk_widget_get_visible (owner->m_window) || !g_using_live_wallpaper) {
    return;
  }
  if (thumb_tex != nullptr)
    g_set_object (&g_live_wallpaper_thumb, thumb_tex);
  if (full_tex != nullptr) {
    g_set_object (&g_live_wallpaper, full_tex);
    if (owner->is_dcomp_wallpaper_active ()) {
      // Skip CPU pixel download when Stage B zero-copy GPU surface is active.
      if (!g_live_wallpaper_gpu_active) {
        const int tw = gdk_texture_get_width (full_tex);
        const int th = gdk_texture_get_height (full_tex);
        if (tw > 0 && th > 0) {
          const int stride = tw * 4;
          const size_t need =
              static_cast<size_t> (stride) * static_cast<size_t> (th);
          if (g_live_wallpaper_bgrx.size () != need)
            g_live_wallpaper_bgrx.resize (need);
          gdk_texture_download (full_tex, g_live_wallpaper_bgrx.data (),
                                static_cast<gsize> (stride));
          g_live_wallpaper_bgrx_w = tw;
          g_live_wallpaper_bgrx_h = th;
          g_live_wallpaper_bgrx_stride = stride;
          ++g_live_wallpaper_seq;
        }
        if (!owner->m_search_mode)
          owner->redraw_ws_bg ();
      }
    } else if (owner->m_ws_bg != nullptr &&
               gtk_widget_get_visible (owner->m_ws_bg) &&
               !owner->m_search_mode) {
      gtk_widget_queue_draw (owner->m_ws_bg);
    }
  }
  if (owner->m_thumbs != nullptr && owner->m_thumbs_has_pills &&
      thumb_tex != nullptr) {
    overview_thumbs_set_wallpaper (owner->m_thumbs, thumb_tex);
  }
}


// --- Cross-view drag helpers & global callbacks ------------------------------

void
set_external_drop_highlight_all (POINT screen_pt, OverviewView *exclude)
{
  for (auto &up : g_views) {
    if (!up || up.get () == exclude)
      continue;
    up->set_external_drop_highlight (screen_pt);
  }
}

void
clear_external_drop_highlight_all (OverviewView *exclude)
{
  for (auto &up : g_views) {
    if (!up || up.get () == exclude)
      continue;
    up->clear_external_drop_highlight ();
  }
}

bool
hit_test_any_open_view (POINT screen_pt, OverviewView *exclude,
                        HMONITOR *out_mon, int *out_ws, bool *out_create_new)
{
  for (auto &up : g_views) {
    if (!up || up.get () == exclude || !up->is_open ())
      continue;
    int ws = -1;
    bool create = false;
    if (up->hit_test_screen_point (screen_pt, &ws, &create)) {
      if (out_mon != nullptr) *out_mon = up->resolve_monitor ();
      if (out_ws != nullptr) *out_ws = ws;
      if (out_create_new != nullptr) *out_create_new = create;
      return true;
    }
  }
  return false;
}

void
refresh_other_views_dash (OverviewView *exclude)
{
  for (auto &up : g_views) {
    if (up && up.get () != exclude && up->is_open ()) {
      if (up->m_app_grid != nullptr)
        app_grid_sync_pins (up->m_app_grid);
      up->refresh_dash_in_place ();
    }
  }
}

bool
has_multiple_open_views (void)
{
  int n = 0;
  for (const auto &up : g_views) {
    if (up && up->is_open ()) {
      if (++n >= 2)
        return true;
    }
  }
  return false;
}

void
sync_sibling_views_workspace_switch (OverviewView *origin, int target,
                                     int known_desktop_count)
{
  for (auto &up : g_views) {
    if (!up || up.get () == origin || !up->is_open ())
      continue;
    up->switch_workspace_animated (target, true, known_desktop_count);
  }
}

void
cancel_post_hide_workarea (void)
{
  if (g_post_hide_workarea_timer != 0) {
    g_source_remove (g_post_hide_workarea_timer);
    g_post_hide_workarea_timer = 0;
  }
}

static gboolean
post_hide_workarea_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_post_hide_workarea_timer = 0;
  if (!overview_active () && overview_is_open () == 0 &&
      !overview_is_visible () && !overview_is_animating () &&
      !winome::panel_hidden ()) {
    reassert_panel_workarea_now ();
  }
  return G_SOURCE_REMOVE;
}

void
schedule_post_hide_workarea (guint delay_ms)
{
  cancel_post_hide_workarea ();
  g_post_hide_workarea_timer = g_timeout_add_full (
      G_PRIORITY_LOW, delay_ms, post_hide_workarea_cb, nullptr, nullptr);
}

gboolean
overview_idle_trim_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_idle_trim_timer = 0;
  if (!overview_any_open ()) {
    // Reclaim any historical wallpaper assets no longer referenced by active
    // workspace slots (e.g. rotated slideshow images).
    prune_unused_wallpaper_assets (0);
    // Keep up to 512 decoded app icons warm in RAM so reopening the App Grid
    // never forces full icon re-decoding over IPC on systems with many apps.
    app_icon_cache_trim (512);
    for (auto &up : g_views) {
      if (up && up->m_app_grid_clip != nullptr) {
        // Keep moderate-sized (<=16MB) page-0 caches warm so reopening App
        // Grid stays 60fps instead of falling back to live 24-widget redraws;
        // trim oversized 4K/multi-monitor buffers when idle.
        app_grid_clip_trim_idle_cache (up->m_app_grid_clip,
                                       4LL * 1024LL * 1024LL);
      }
    }
  }
  return G_SOURCE_REMOVE;
}

static gboolean
dash_resync_timeout_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_dash_resync_timer = 0;
  for (auto &up : g_views) {
    if (up && up->is_open ())
      up->refresh_dash_in_place ();
  }
  return G_SOURCE_REMOVE;
}

void
schedule_dash_resync (guint delay_ms)
{
  if (g_dash_resync_timer != 0)
    g_source_remove (g_dash_resync_timer);
  g_dash_resync_timer =
      g_timeout_add (delay_ms, dash_resync_timeout_cb, nullptr);
}

static gboolean
dynamic_workspaces_startup_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_dyn_ws_startup_timer = 0;
  if (!g_global_initialized || overview_any_open ())
    return G_SOURCE_REMOVE;
  HMONITOR mon = monitor_manager_primary_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  if (mon == nullptr || !GetMonitorInfoW (mon, &mi)) {
    mi.rcMonitor = RECT{0, 0, GetSystemMetrics (SM_CXSCREEN),
                        GetSystemMetrics (SM_CYSCREEN)};
  }
  sync_dynamic_workspaces (mon, mi.rcMonitor);
  // Once ws::init() has populated real Windows virtual desktop GUIDs, refresh
  // wallpaper slot mappings off-thread (reusing already-decoded assets) so the
  // very first Overview open hits warm per-desktop slots with zero sync stall.
  start_workspace_wallpapers_refresh_async (false, true);
  return G_SOURCE_REMOVE;
}

void
schedule_dynamic_workspaces_check (guint delay_ms)
{
  if (!g_global_initialized)
    return;
  if (g_dyn_ws_startup_timer != 0)
    g_source_remove (g_dyn_ws_startup_timer);
  g_dyn_ws_startup_timer =
      g_timeout_add (delay_ms, dynamic_workspaces_startup_cb, nullptr);
}

static int g_last_observed_ws_count = 0;

void
on_overview_desktop_changed_global (HMONITOR monitor, int count,
                                    int active_index,
                                    void *user_data G_GNUC_UNUSED)
{
  const int prev_count = g_last_observed_ws_count;
  if (count > 0)
    g_last_observed_ws_count = count;

  if (g_suppress_ws_change_rebuild) {
    for (auto &up : g_views) {
      if (up && up->is_open () &&
          (monitor == nullptr || monitor == up->resolve_monitor ())) {
        up->ensure_overview_visible_on_active_desktop (active_index);
        up->schedule_vd_cloak_guard (60);
      }
    }
    return;
  }
  bool any_handled = false;
  for (auto &up : g_views) {
    if (up && up->is_open ()) {
      any_handled = true;
      up->on_desktop_changed (monitor, count, active_index);
    }
  }
  // Do not immediately prune when workspace count just increased (explicit user
  // or CLI desktop creation such as Win+Ctrl+D or `shell.ws create`); otherwise
  // the newly created empty workspace is deleted 250ms later.
  const bool explicit_growth = (prev_count > 0 && count > prev_count);
  if (!any_handled && g_global_initialized && !overview_in_dynamic_ws_sync () &&
      !explicit_growth) {
    schedule_dynamic_workspaces_check (250);
  }
  if (g_global_initialized && has_warm_wallpaper_cache ())
    start_workspace_wallpapers_refresh_async (false, true);
}

void
collect_wallpaper_probe_targets (std::vector<AsyncMonitorProbeSpec> *out_specs)
{
  if (out_specs == nullptr)
    return;
  out_specs->clear ();

  const bool independent_active = ws::is_independent_active ();
  std::vector<vd::DesktopInfo> global_desktops;
  int global_active = -1;
  bool global_queried = false;
  auto ensure_global_desktops = [&] () {
    if (!global_queried) {
      global_queried = true;
      // Avoid blocking COM RPCs on the UI thread when cached desktops exist
      // on any view (e.g., while Overview is closing) or in Independent mode.
      for (const auto &up : g_views) {
        if (up && up->is_open () && !up->m_desktops.empty ()) {
          global_desktops = up->m_desktops;
          global_active = std::max (up->m_desktop_active, 0);
          return;
        }
      }
      if (independent_active) {
        global_desktops = ws::desktops_for_monitor (nullptr);
        global_active = std::max (ws::active_for_monitor (nullptr), 0);
        return;
      }
      global_desktops = vd::desktops ();
      global_active = vd::current_index ();
    }
  };

  auto fill_spec_desktops = [&] (HMONITOR mon, const OverviewView *view,
                                 AsyncMonitorProbeSpec *spec) {
    if (view != nullptr && view->is_open () && !view->m_desktops.empty ()) {
      spec->guids.reserve (view->m_desktops.size ());
      for (const auto &d : view->m_desktops)
        spec->guids.push_back (d.id);
      spec->active_index = std::max (view->m_desktop_active, 0);
      return;
    }
    if (independent_active) {
      const auto ds = ws::desktops_for_monitor (mon);
      spec->guids.reserve (ds.size ());
      for (const auto &d : ds)
        spec->guids.push_back (d.id);
      spec->active_index = std::max (ws::active_for_monitor (mon), 0);
      return;
    }
    ensure_global_desktops ();
    spec->guids.reserve (global_desktops.size ());
    for (const auto &d : global_desktops)
      spec->guids.push_back (d.id);
    spec->active_index = std::max (global_active, 0);
  };

  std::vector<HMONITOR> seen_monitors;
  for (const auto &up : g_views) {
    if (!up || !up->is_open ())
      continue;
    HMONITOR mon = up->resolve_monitor ();
    if (mon == nullptr)
      continue;
    if (std::find (seen_monitors.begin (), seen_monitors.end (), mon) !=
        seen_monitors.end ()) {
      continue;
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof (mi);
    if (!GetMonitorInfoW (mon, &mi))
      continue;
    seen_monitors.push_back (mon);
    AsyncMonitorProbeSpec spec{};
    spec.monitor = mon;
    spec.monitor_rect = mi.rcMonitor;
    fill_spec_desktops (mon, up.get (), &spec);
    out_specs->push_back (std::move (spec));
  }

  // Always include every connected monitor in the wallpaper probe set (not only
  // currently open OverviewViews) so unvisited monitors in non-linked mode
  // never lose their cached wallpaper slots when Screen 1 opens Overview (#41).
  const auto all_mons = enumerate_monitors ();
  for (const auto &md : all_mons) {
    if (md.hmonitor == nullptr)
      continue;
    if (std::find (seen_monitors.begin (), seen_monitors.end (), md.hmonitor) !=
        seen_monitors.end ()) {
      continue;
    }
    seen_monitors.push_back (md.hmonitor);
    AsyncMonitorProbeSpec spec{};
    spec.monitor = md.hmonitor;
    spec.monitor_rect = md.monitor_rect;
    OverviewView *existing = find_view (md.hmonitor);
    fill_spec_desktops (md.hmonitor, existing, &spec);
    out_specs->push_back (std::move (spec));
  }
  if (out_specs->empty ()) {
    HMONITOR pri = MonitorFromPoint (POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof (mi);
    if (pri != nullptr && GetMonitorInfoW (pri, &mi)) {
      AsyncMonitorProbeSpec spec{};
      spec.monitor = pri;
      spec.monitor_rect = mi.rcMonitor;
      OverviewView *existing = find_view (pri);
      fill_spec_desktops (pri, existing, &spec);
      out_specs->push_back (std::move (spec));
    }
  }
}

bool
any_view_animating (void)
{
  for (const auto &up : g_views) {
    if (up && (up->m_anim.source != 0 || up->m_switch_source != 0 ||
               up->is_any_swipe_active () ||
               up->m_search_fade_source != 0 || up->m_pending_reveal ||
               up->m_opening_in_progress || up->m_start_anim_on_uncloak ||
               up->m_pending_finish_hide))
      return true;
  }
  return false;
}

static bool g_high_res_timer_active = false;

void
set_anim_high_res_timer (bool active)
{
  if (active == g_high_res_timer_active)
    return;
  using TimePeriodFn = UINT (WINAPI *) (UINT);
  static TimePeriodFn s_begin = nullptr;
  static TimePeriodFn s_end = nullptr;
  static bool s_resolved = false;
  if (!s_resolved) {
    s_resolved = true;
    HMODULE mm = GetModuleHandleW (L"winmm.dll");
    if (mm == nullptr)
      mm = LoadLibraryW (L"winmm.dll");
    if (mm != nullptr) {
      s_begin = reinterpret_cast<TimePeriodFn> (
          reinterpret_cast<void *> (GetProcAddress (mm, "timeBeginPeriod")));
      s_end = reinterpret_cast<TimePeriodFn> (
          reinterpret_cast<void *> (GetProcAddress (mm, "timeEndPeriod")));
    }
  }
  if (active) {
    if (s_begin != nullptr && s_begin (1) == 0)
      g_high_res_timer_active = true;
  } else {
    if (s_end != nullptr)
      s_end (1);
    g_high_res_timer_active = false;
  }
}

void
sync_anim_high_res_timer (void)
{
  set_anim_high_res_timer (any_view_animating ());
}

void
sync_all_open_views_wallpapers (bool redraw_all)
{
  for (auto &up : g_views) {
    if (!up)
      continue;
    up->sync_thumbs_wallpapers ();
    up->refresh_drag_remote_wallpapers ();
    if (redraw_all) {
      if (up->is_dcomp_wallpaper_active ()) {
        if (!up->m_search_mode)
          up->redraw_ws_bg ();
      } else {
        if (up->m_ws_bg != nullptr && gtk_widget_get_visible (up->m_ws_bg))
          gtk_widget_queue_draw (up->m_ws_bg);
        if (up->m_window != nullptr && gtk_widget_get_visible (up->m_window))
          gtk_widget_queue_draw (up->m_window);
      }
    }
  }
}

void
on_overview_config_changed_global (void *user_data G_GNUC_UNUSED)
{
  const bool linked = winome::get_config ().multi_monitor_overview_linked;
  if (linked != g_last_overview_linked) {
    g_last_overview_linked = linked;
    if (linked && overview_any_open ()) {
      // Toggling linked mode ON while at least one monitor is open expands
      // all remaining monitors to match the linked invariant.
      const auto monitors = enumerate_monitors ();
      for (const auto &m : monitors) {
        OverviewView *v = get_or_create_view (m.hmonitor);
        if (v != nullptr && !v->is_open ())
          v->show_view (false, false);
      }
      restack_locked ();
    }
  }

  for (auto &up : g_views) {
    if (!up)
      continue;
    if (up->m_search != nullptr) {
      g_object_set (up->m_search, "placeholder-text",
                    winome::tr ("Type to search", "键入以搜索"), nullptr);
    }
    if (up->is_open ())
      up->refresh_dash_in_place ();
  }

  const std::string live_mode =
      sanitize_live_wallpaper_mode (winome::get_config ().live_wallpaper_mode);
  if (live_mode == "off") {
    for (auto &up : g_views) {
      if (!up)
        continue;
      const bool had_dwm =
          up->m_live_dwm_target.active || up->m_peek_live_dwm_target.active;
      up->m_live_dwm_target = {};
      up->m_peek_live_dwm_target = {};
      up->m_live_dwm_logged = false;
      if (up->m_dcomp_layer)
        up->m_dcomp_layer->clear_live_dwm_wallpaper ();
      if (had_dwm && up->is_open ()) {
        up->redraw_ws_bg ();
        up->rebuild_now ();
      }
    }
    OverviewView *prev_owner = g_live_wallpaper_owner;
    const bool was_live = g_using_live_wallpaper;
    g_using_live_wallpaper = false;
    g_live_wallpaper_owner = nullptr;
    g_live_wallpaper_gpu_active = false;
    g_live_wallpaper_gpu_w = 0;
    g_live_wallpaper_gpu_h = 0;
    g_live_wallpaper_gpu_seq = 0;
    live_wallpaper_stop ();
    g_clear_object (&g_live_wallpaper);
    g_clear_object (&g_live_wallpaper_thumb);
    if (was_live && prev_owner != nullptr) {
      if (prev_owner->m_dcomp_layer)
        prev_owner->m_dcomp_layer->clear_live_gpu_surface ();
      g_live_wallpaper_bgrx.clear ();
      g_live_wallpaper_bgrx_w = 0;
      g_live_wallpaper_bgrx_h = 0;
      g_live_wallpaper_bgrx_stride = 0;
      prev_owner->redraw_ws_bg ();
      prev_owner->sync_thumbs_wallpapers ();
    }
  } else {
    bool any_dwm_bound = false;
    if (live_mode == "live") {
      for (auto &up : g_views) {
        if (!up || !up->is_open () || !up->is_dcomp_wallpaper_active ())
          continue;
        HMONITOR mon = up->resolve_monitor ();
        MONITORINFO mi{};
        mi.cbSize = sizeof (mi);
        if (GetMonitorInfoW (mon, &mi)) {
          LiveWallpaperTarget target = live_wallpaper_detect_target (mi.rcMonitor);
          if (target.active) {
            const bool newly_bound =
                (!up->m_live_dwm_target.active ||
                 up->m_live_dwm_target.capture_hwnd != target.capture_hwnd);
            up->m_live_dwm_target = target;
            any_dwm_bound = true;
            up->redraw_ws_bg ();
            if (newly_bound)
              up->rebuild_now ();
          }
        }
      }
    }
    if (!any_dwm_bound) {
      if (OverviewView *v = active_chrome_or_focused_view ()) {
        HMONITOR mon = v->resolve_monitor ();
        MONITORINFO mi{};
        mi.cbSize = sizeof (mi);
        if (GetMonitorInfoW (mon, &mi)) {
          LiveWallpaperTarget target = live_wallpaper_detect_target (mi.rcMonitor);
          if (target.active) {
            g_using_live_wallpaper = true;
            g_live_wallpaper_owner = v;
            const bool pause_for_anim =
                (v->m_anim.source != 0 || v->m_switch_source != 0) &&
                winome::should_pause_live_wallpaper_for_animation (
                    v->is_dcomp_wallpaper_active (), g_live_wallpaper_gpu_active);
            live_wallpaper_set_paused (pause_for_anim);
            const bool want_live = (live_mode == "live");
            const bool prefer_gpu = (want_live && v->is_dcomp_wallpaper_active ());
            live_wallpaper_start (target, mi.rcMonitor, want_live,
                                  on_live_wallpaper_frame, nullptr, prefer_gpu,
                                  prefer_gpu ? on_live_wallpaper_gpu_handle
                                             : nullptr);
          }
        }
      }
    }
  }
}

static void on_app_index_ready (void *user_data G_GNUC_UNUSED);

static gboolean
deferred_app_index_ready_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_app_index_defer_timer = 0;
  on_app_index_ready (nullptr);
  return G_SOURCE_REMOVE;
}

static void
prewarm_view_app_grid (OverviewView *v)
{
  if (v == nullptr || v->m_window == nullptr || v->m_app_grid == nullptr)
    return;
  HMONITOR monitor = v->resolve_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  if (!GetMonitorInfoW (monitor, &mi))
    return;
  int mw = mi.rcMonitor.right - mi.rcMonitor.left;
  int mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
  int scale = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
  if (!gtk_widget_get_realized (v->m_window)) {
    for (const MonitorDescriptor &md : enumerate_monitors ()) {
      if (md.hmonitor == monitor && md.dpi_x >= 96) {
        scale = std::max (1, static_cast<int> ((md.dpi_x + 48) / 96));
        break;
      }
    }
  }
  const double ag_resid =
      ui_scale_for_monitor (monitor, scale).residual_scale;
  if (v->m_app_grid_clip != nullptr)
    app_grid_clip_set_ui_scale (v->m_app_grid_clip, ag_resid);
  const int grid_side_pad = static_cast<int> (std::lround (32.0 * ag_resid));
  const int grid_max_w = static_cast<int> (std::lround (1820.0 * ag_resid));
  const int grid_min_w = std::min (
      mw / scale, static_cast<int> (std::lround (320.0 * ag_resid)));
  int est_w = std::max (std::min (mw / scale - grid_side_pad, grid_max_w),
                        grid_min_w);
  int est_h = std::max ((int)(mh / scale * 0.58), 180);
  int panel_h = winome_shell_panel_height ();
  HWND panel_hwnd = v->panel_hwnd_for_view ();
  RECT pr{};
  if (panel_hwnd != nullptr && IsWindowVisible (panel_hwnd) &&
      GetWindowRect (panel_hwnd, &pr) && pr.bottom > pr.top) {
    panel_h = pr.bottom - pr.top;
  }
  PlacedGeometry geo{};
  if (v->compute_geometry (monitor, mi.rcMonitor, panel_h, &geo)) {
    // Match place_overview_locked()'s exact m_grid_w formula so startup
    // prewarm and page-0 cache are never invalidated on first App Grid open.
    est_w = std::max (std::min (mw / scale - grid_side_pad, grid_max_w),
                      grid_min_w);
    est_h = std::max (
        static_cast<int> (geo.app_grid_box.bottom - geo.app_grid_box.top) /
            scale,
        180);
  }
  const int child_w =
      std::max (1, static_cast<int> (std::lround (est_w / ag_resid)));
  const int child_h =
      std::max (1, static_cast<int> (std::lround (est_h / ag_resid)));
  app_grid_clip_set_bounds (v->m_app_grid_clip, est_w, est_h);
  gtk_widget_set_size_request (v->m_app_grid, child_w, child_h);
  app_grid_prewarm (v->m_app_grid, child_w, child_h);
  v->m_app_grid_prewarmed = true;
}

void
schedule_overview_prewarm_if_needed (guint delay_ms)
{
  if (!g_global_initialized || g_views.empty () || g_prewarm_timer != 0)
    return;
  if (g_prewarm_step > kOverviewPrewarmMaxStep)
    return;
  g_prewarm_timer = g_timeout_add_full (
      G_PRIORITY_LOW, delay_ms, overview_prewarm_idle_cb, nullptr, nullptr);
}

static void
on_app_index_ready (void *user_data G_GNUC_UNUSED)
{
  if (!g_global_initialized || g_views.empty ())
    return;
  if (any_view_animating ()) {
    if (g_app_index_defer_timer == 0) {
      g_app_index_defer_timer = g_timeout_add_full (
          G_PRIORITY_LOW, 120, deferred_app_index_ready_cb, nullptr, nullptr);
    }
    return;
  }
  if (!has_warm_wallpaper_cache ())
    start_wallpaper_prewarm_async ();

  // Refresh Dash favorites/icons on any currently open view so late-arriving
  // app-index snapshots immediately populate pinned apps and icons.
  for (auto &up : g_views) {
    if (up && up->is_open ())
      up->refresh_dash_in_place ();
  }

  // Prewarm App Grid layout & start async icon decoding on the primary view,
  // active monitor view (so working on Monitor 2 hits a warm grid), and any
  // currently open views. Remaining secondary views are staggered in Step 6.
  HMONITOR active_mon = monitor_manager_active_monitor ();
  prewarm_view_app_grid (g_views.front ().get ());
  bool any_unwarmed_secondary = false;
  for (size_t i = 1; i < g_views.size (); ++i) {
    OverviewView *v = g_views[i].get ();
    if (v == nullptr)
      continue;
    if (v->is_open () ||
        (active_mon != nullptr && v->resolve_monitor () == active_mon)) {
      prewarm_view_app_grid (v);
    } else if (!v->m_app_grid_prewarmed) {
      any_unwarmed_secondary = true;
    }
  }
  if (any_unwarmed_secondary) {
    if (g_prewarm_step > kOverviewPrewarmMaxStep)
      g_prewarm_step = kOverviewPrewarmMaxStep;
    schedule_overview_prewarm_if_needed (450);
  }
}

static gboolean
overview_prewarm_idle_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_prewarm_timer = 0;
  if (!g_global_initialized || g_views.empty ())
    return G_SOURCE_REMOVE;
  if (any_view_animating ()) {
    g_prewarm_timer = g_timeout_add_full (
        G_PRIORITY_LOW, 450, overview_prewarm_idle_cb, nullptr, nullptr);
    return G_SOURCE_REMOVE;
  }
  if (g_prewarm_step == 0) {
    if (!has_warm_wallpaper_cache ())
      start_wallpaper_prewarm_async ();
    g_prewarm_step = 1;
    g_prewarm_timer = g_timeout_add_full (
        G_PRIORITY_LOW, 320, overview_prewarm_idle_cb, nullptr, nullptr);
  } else if (g_prewarm_step == 1) {
    // Stagger-create and pre-realize views for ALL connected monitors so even
    // the very first secondary-monitor or linked open has zero GL cold-start.
    const auto mons = enumerate_monitors ();
    bool realized_one = false;
    for (const auto &m : mons) {
      OverviewView *v = get_or_create_view (m.hmonitor);
      if (v != nullptr && v->m_window != nullptr &&
          !gtk_widget_get_visible (v->m_window) &&
          !gtk_widget_get_realized (v->m_window)) {
        gtk_widget_realize (v->m_window);
        realized_one = true;
        break;
      }
    }
    if (!realized_one)
      g_prewarm_step = 2;
    g_prewarm_timer = g_timeout_add_full (
        G_PRIORITY_LOW, 280, overview_prewarm_idle_cb, nullptr, nullptr);
  } else if (g_prewarm_step == 2) {
    if (g_chrome_window != nullptr && !gtk_widget_get_realized (g_chrome_window))
      gtk_widget_realize (g_chrome_window);
    g_prewarm_step = 5;
    g_prewarm_timer = g_timeout_add_full (
        G_PRIORITY_LOW, 240, overview_prewarm_idle_cb, nullptr, nullptr);
  } else if (g_prewarm_step == 5) {
    // Stagger-prewarm hidden DComp GPU wallpaper layers across all connected
    // monitors (1 per tick) so first open on any secondary screen avoids the
    // ~55ms D3D11/DComp/shadow-blur cold-start inside show_view().
    const auto mons = enumerate_monitors ();
    bool warmed_one = false;
    for (const auto &m : mons) {
      OverviewView *v = get_or_create_view (m.hmonitor);
      if (v != nullptr && !v->is_dcomp_prewarmed ()) {
        v->prewarm_dcomp_layer ();
        warmed_one = true;
        break;
      }
    }
    if (!warmed_one)
      g_prewarm_step = 6;
    g_prewarm_timer = g_timeout_add_full (
        G_PRIORITY_LOW, 220, overview_prewarm_idle_cb, nullptr, nullptr);
  } else if (g_prewarm_step == 6) {
    // Stagger-prewarm App Grid layouts on secondary monitors once app-index is
    // ready so opening App Grid on Monitor 2 never stalls building tiles live.
    if (app_index_revision () == 0)
      return G_SOURCE_REMOVE;
    bool warmed_one = false;
    for (auto &up : g_views) {
      OverviewView *v = up.get ();
      if (v != nullptr && v->m_app_grid != nullptr && !v->m_app_grid_prewarmed) {
        prewarm_view_app_grid (v);
        warmed_one = true;
        break;
      }
    }
    if (warmed_one) {
      g_prewarm_timer = g_timeout_add_full (
          G_PRIORITY_LOW, 260, overview_prewarm_idle_cb, nullptr, nullptr);
    } else {
      g_prewarm_step = kOverviewPrewarmMaxStep + 1;
    }
  }
  return G_SOURCE_REMOVE;
}

static gboolean
show_idle (gpointer user_data G_GNUC_UNUSED)
{
  if (overview_active ())
    overview_show ();
  return G_SOURCE_REMOVE;
}

static gboolean
hide_idle (gpointer user_data G_GNUC_UNUSED)
{
  if (!overview_active ())
    overview_hide_all ();
  return G_SOURCE_REMOVE;
}

static gboolean
shift_app_grid_idle (gpointer user_data G_GNUC_UNUSED)
{
  OverviewView *v = active_chrome_or_focused_view ();
  if (!overview_active () || v == nullptr || v->m_window == nullptr) {
    g_pending_shift_app_grid.store (false, std::memory_order_release);
    return G_SOURCE_REMOVE;
  }
  if (!gtk_widget_get_visible (v->m_window) || !v->m_placed) {
    g_print ("[trig] double win-key -> app-grid\n");
    g_pending_shift_app_grid.store (true, std::memory_order_release);
    v->m_pending_show_state = ControlsState::APP_GRID;
    g_atomic_can_shift_app_grid.store (false, std::memory_order_release);
    return G_SOURCE_REMOVE;
  }
  g_pending_shift_app_grid.store (false, std::memory_order_release);
  if (v->m_target_state == ControlsState::HIDDEN)
    return G_SOURCE_REMOVE;
  g_print ("[trig] double win-key -> app-grid\n");
  if (v->m_target_state == ControlsState::WINDOW_PICKER)
    v->start_state_transition (ControlsState::APP_GRID, kOpenMs);
  restack_locked ();
  if (v->can_auto_focus_overview_search () &&
      GetForegroundWindow () == v->m_hwnd) {
    v->ensure_search_entry_focus ();
  }
  return G_SOURCE_REMOVE;
}

static void
capture_prev_foreground_if_opening_first (void)
{
  if (overview_any_open ())
    return;
  HWND fg = GetForegroundWindow ();
  g_restore_focus_discarded.store (false, std::memory_order_release);
  g_prev_foreground_hwnd = is_external_foreground_target (fg) ? fg : nullptr;
}

static void
on_panel_unhide_painted_global (void *hmonitor)
{
  HMONITOR monitor = static_cast<HMONITOR> (hmonitor);
  for (auto &up : g_views) {
    if (up && up->resolve_monitor () == monitor)
      up->try_complete_open_uncloak (false);
  }
}

bool
any_open_view_busy_for_live_refresh (void)
{
  if (g_ext_drag_hwnd != nullptr)
    return true;
  for (const auto &up : g_views) {
    if (up && up->is_open () && up->is_busy_for_live_refresh ())
      return true;
  }
  return false;
}

bool
any_view_visible_or_animating (void)
{
  for (const auto &up : g_views) {
    if (up && up->m_window != nullptr && gtk_widget_get_visible (up->m_window))
      return true;
  }
  return false;
}

}  // namespace ov_detail

using namespace ov_detail;

// --- Public winome:: Overview API (unified multi-monitor engine) -------------

void
overview_init (HWND panel_hwnd)
{
  g_panel_hwnd = panel_hwnd;
  if (g_global_initialized)
    return;
  g_global_initialized = true;
  g_overview_alive = std::make_shared<std::atomic<bool>> (true);
  g_prewarm_step = 0;
  app_grid_set_overview_animating_probe (overview_is_animating);

  app_index_add_change_listener (on_app_index_ready, nullptr);
  app_index_refresh_async (on_app_index_ready, nullptr);

  chrome_init ();

  ws::add_change_listener (on_overview_desktop_changed_global, nullptr);
  g_last_overview_linked = winome::get_config ().multi_monitor_overview_linked;
  add_config_listener (on_overview_config_changed_global, nullptr);
  winome_shell_panel_set_unhide_painted_cb (on_panel_unhide_painted_global);

  overview_live_watch_set_host_callbacks (OverviewLiveWatchCallbacks{
      overview_any_open,
      any_view_visible_or_animating,
      any_view_animating,
      any_open_view_busy_for_live_refresh,
      [] (HMONITOR mon) -> bool { return find_open_view (mon) != nullptr; },
      restack_locked,
      overview_refresh_all_open,
  });
  overview_native_popups_set_reclaim_focus_cb (
      reclaim_overview_focus_after_taskview_dismiss);
  overview_wallpaper_set_host_callbacks (OverviewWallpaperHostCallbacks{
      [] () -> bool { return g_global_initialized; },
      [] () -> std::shared_ptr<std::atomic<bool>> { return g_overview_alive; },
      collect_wallpaper_probe_targets,
      sync_all_open_views_wallpapers,
      any_view_animating,
      [] () -> uint64_t {
        return g_next_gpu_surface_id.fetch_add (1, std::memory_order_relaxed);
      },
  });

  // Start decoding wallpaper immediately off-thread so startup Overview hits a
  // warm cache on frame 1 instead of waiting for the 120ms prewarm timer.
  if (!has_warm_wallpaper_cache ())
    start_wallpaper_prewarm_async ();

  // Pre-create initial view on the primary monitor for fast warm startup.
  HMONITOR initial_mon = monitor_manager_primary_monitor ();
  if (initial_mon == nullptr && panel_hwnd != nullptr && IsWindow (panel_hwnd))
    initial_mon = MonitorFromWindow (panel_hwnd, MONITOR_DEFAULTTOPRIMARY);
  if (initial_mon != nullptr)
    get_or_create_view (initial_mon);

  if (app_index_revision () > 0)
    on_app_index_ready (nullptr);

  if (g_prewarm_timer != 0)
    g_source_remove (g_prewarm_timer);
  g_prewarm_timer = g_timeout_add_full (
      G_PRIORITY_LOW, 120, overview_prewarm_idle_cb, nullptr, nullptr);
  schedule_dynamic_workspaces_check (200);
}

void
overview_shutdown (void)
{
  if (!g_global_initialized)
    return;
  g_global_initialized = false;
  if (g_overview_alive)
    g_overview_alive->store (false, std::memory_order_release);

  app_index_remove_change_listener (on_app_index_ready, nullptr);
  app_grid_set_overview_animating_probe (nullptr);
  set_anim_high_res_timer (false);
  ws::remove_change_listener (on_overview_desktop_changed_global, nullptr);
  remove_config_listener (on_overview_config_changed_global, nullptr);
  winome_shell_panel_set_unhide_painted_cb (nullptr);
  stop_live_window_watch ();
  cancel_post_hide_activate_verify ();
  overview_set_pending_activate_hwnd (nullptr);

  cancel_post_hide_workarea ();
  if (g_idle_trim_timer != 0) {
    g_source_remove (g_idle_trim_timer);
    g_idle_trim_timer = 0;
  }
  if (g_prewarm_timer != 0) {
    g_source_remove (g_prewarm_timer);
    g_prewarm_timer = 0;
  }
  if (g_app_index_defer_timer != 0) {
    g_source_remove (g_app_index_defer_timer);
    g_app_index_defer_timer = 0;
  }
  if (g_dyn_ws_startup_timer != 0) {
    g_source_remove (g_dyn_ws_startup_timer);
    g_dyn_ws_startup_timer = 0;
  }
  if (g_dash_resync_timer != 0) {
    g_source_remove (g_dash_resync_timer);
    g_dash_resync_timer = 0;
  }
  if (g_touch_lift_suppress_idle != 0) {
    g_source_remove (g_touch_lift_suppress_idle);
    g_touch_lift_suppress_idle = 0;
  }
  overview_native_popups_shutdown ();
  g_touch_lift_need_taskview_dismiss = false;
  overview_touch_reset_all_swipes ();

  for (auto &up : g_views) {
    if (up)
      up->destroy_view ();
  }
  g_views.clear ();
  g_focused_view = nullptr;
  g_chrome_owner_view = nullptr;
  g_live_wallpaper_owner = nullptr;
  g_last_observed_ws_count = 0;

  winome_shell_panel_set_overview_progress (0.0);
  winome_shell_panel_set_workspace_scroll_for_monitor (nullptr, -1, -1.0);
  live_wallpaper_stop ();
  g_using_live_wallpaper = false;
  g_live_wallpaper_gpu_active = false;
  g_live_wallpaper_gpu_w = 0;
  g_live_wallpaper_gpu_h = 0;
  g_live_wallpaper_gpu_seq = 0;
  overview_wallpaper_shutdown ();
  g_clear_object (&g_live_wallpaper);
  g_clear_object (&g_live_wallpaper_thumb);
  g_live_wallpaper_bgrx.clear ();
  g_live_wallpaper_bgrx.shrink_to_fit ();
  g_live_wallpaper_bgrx_w = 0;
  g_live_wallpaper_bgrx_h = 0;
  g_live_wallpaper_bgrx_stride = 0;
  winome::dcomp_wallpaper_shutdown ();

  chrome_shutdown ();
  drag_ghost_shutdown ();
  g_prev_foreground_hwnd = nullptr;
  g_restore_focus_discarded.store (false, std::memory_order_release);
}

void
overview_prewarm_app_grid_now (void)
{
  if (app_index_revision () > 0)
    on_app_index_ready (nullptr);
}

bool
overview_startup_wallpaper_ready (void)
{
  return has_warm_wallpaper_cache ();
}

void
overview_prewarm_startup_views_now (void)
{
  if (!g_global_initialized)
    return;
  if (!has_warm_wallpaper_cache ())
    start_wallpaper_prewarm_async ();

  // Pre-create and realize views for all connected monitors BEFORE the startup
  // Overview opens so secondary high-DPI displays never incur a 450-700ms cold
  // widget/DComp realization stall mid-animation (which drops startup to 0fps).
  const auto mons = enumerate_monitors ();
  for (const auto &m : mons) {
    OverviewView *v = get_or_create_view (m.hmonitor);
    if (v != nullptr && v->m_window != nullptr &&
        !gtk_widget_get_visible (v->m_window) &&
        !gtk_widget_get_realized (v->m_window)) {
      gtk_widget_realize (v->m_window);
    }
  }
  // Pre-warm the hidden DComp GPU wallpaper layer on the currently active
  // monitor (e.g. Monitor 2 when the user is working there during boot) so the
  // first show_view() skips ~55ms of D3D11/DComp/shadow-blur cold init.
  HMONITOR active_mon = monitor_manager_active_monitor ();
  if (OverviewView *active_v = get_or_create_view (active_mon))
    active_v->prewarm_dcomp_layer ();
  if (app_index_revision () > 0) {
    // Warm pinned Dash icon decode asynchronously on every pre-created view so
    // Dash icons are ready on Frame 0 instead of popping in after reveal.
    for (auto &up : g_views) {
      if (up && up->m_dash != nullptr)
        up->refresh_dash_in_place ();
    }
    on_app_index_ready (nullptr);
  }
}

void
overview_set_target_monitor (HMONITOR monitor)
{
  g_requested_monitor.store (monitor, std::memory_order_release);
}

HMONITOR
overview_target_monitor (void)
{
  if (g_focused_view != nullptr && g_focused_view->is_open ())
    return g_focused_view->resolve_monitor ();
  HMONITOR req = g_requested_monitor.load (std::memory_order_acquire);
  if (req != nullptr)
    return req;
  if (OverviewView *any = find_any_open_view ())
    return any->resolve_monitor ();
  return monitor_manager_primary_monitor ();
}

void
overview_show_for_monitor (HMONITOR monitor)
{
  if (!g_global_initialized)
    return;
  HMONITOR mon = is_valid_monitor (monitor) ? monitor
                                            : monitor_manager_active_monitor ();
  OverviewView *v = get_or_create_view (mon);
  if (v == nullptr)
    return;
  capture_prev_foreground_if_opening_first ();
  const bool shift_requested =
      g_pending_shift_app_grid.exchange (false, std::memory_order_acq_rel);
  v->show_view (shift_requested, true);
}

void
overview_show_all_linked (HMONITOR focus_monitor)
{
  if (!g_global_initialized)
    return;
  const auto monitors = enumerate_monitors ();
  if (monitors.empty ())
    return;
  HMONITOR focus_mon = is_valid_monitor (focus_monitor)
                           ? focus_monitor
                           : monitor_manager_active_monitor ();
  if (!is_valid_monitor (focus_mon))
    focus_mon = monitors.front ().hmonitor;

  capture_prev_foreground_if_opening_first ();
  const bool shift_requested =
      g_pending_shift_app_grid.exchange (false, std::memory_order_acq_rel);

  // Capture ONE global window + virtual desktop snapshot across all monitors
  // only when at least one monitor needs initial placement (skip full EnumWindows
  // + VD snapshot when reversing an in-flight close animation on already-placed views).
  bool any_needs_snapshot = false;
  for (const auto &m : monitors) {
    OverviewView *v = find_view (m.hmonitor);
    if (v == nullptr || v->m_window == nullptr ||
        !gtk_widget_get_visible (v->m_window) || !v->m_placed) {
      any_needs_snapshot = true;
      break;
    }
  }
  SharedOpenSnapshot shared_snap{};
  const SharedOpenSnapshot *snap_ptr = nullptr;
  if (any_needs_snapshot) {
    shared_snap = capture_shared_open_snapshot ();
    snap_ptr = &shared_snap;
  }
  std::vector<OverviewView *> batch;
  batch.reserve (monitors.size ());

  for (const auto &m : monitors) {
    if (m.hmonitor == focus_mon)
      continue;
    if (OverviewView *v = get_or_create_view (m.hmonitor)) {
      v->show_view (false, false, true, snap_ptr);
      batch.push_back (v);
    }
  }
  OverviewView *fv = get_or_create_view (focus_mon);
  if (fv != nullptr) {
    fv->show_view (shift_requested, true, true, snap_ptr);
    batch.push_back (fv);
  }

  winome::evaluate_fullscreen_state ();
  bool fv_handled_uncloaked_reveal = false;
  const bool batch_restack = (batch.size () > 1);
  // Start focused monitor's transition FIRST so the user's active screen
  // responds on the very first VBlank with zero artificial barrier lag.
  if (fv != nullptr)
    fv_handled_uncloaked_reveal = fv->start_deferred_open_animation (batch_restack);
  for (OverviewView *v : batch) {
    if (v != fv)
      v->start_deferred_open_animation (batch_restack);
  }
  if (!fv_handled_uncloaked_reveal && fv != nullptr && !fv->m_cloaked_for_open) {
    if (winome_shell_panel_top_popover_hwnd_for_monitor (focus_mon) == nullptr)
      fv->focus_overview_window (false);
  }
  if (batch_restack || (!fv_handled_uncloaked_reveal && fv != nullptr &&
                        !fv->m_cloaked_for_open)) {
    restack_locked ();
  }
}

void
overview_show (void)
{
  HMONITOR req = g_requested_monitor.load (std::memory_order_acquire);
  if (winome::get_config ().multi_monitor_overview_linked)
    overview_show_all_linked (req);
  else
    overview_show_for_monitor (req);
}

void
overview_hide_for_monitor (HMONITOR monitor)
{
  if (monitor == nullptr) {
    overview_hide_all ();
    return;
  }
  if (OverviewView *v = find_view (monitor))
    v->hide_view ();
}

void
overview_hide_all (void)
{
  g_atomic_can_shift_app_grid.store (false, std::memory_order_release);
  g_pending_shift_app_grid.store (false, std::memory_order_release);
  bool any_hid = false;
  for (auto &up : g_views) {
    if (up && (up->is_open () ||
               (up->m_window != nullptr && gtk_widget_get_visible (up->m_window)))) {
      up->hide_view (true);
      any_hid = true;
    }
  }
  if (any_hid)
    restack_locked ();
}

void
overview_hide (void)
{
  if (winome::get_config ().multi_monitor_overview_linked) {
    overview_hide_all ();
  } else if (g_focused_view != nullptr && g_focused_view->is_open ()) {
    g_focused_view->hide_view ();
  } else {
    overview_hide_all ();
  }
}

void
overview_discard_restore_focus (void)
{
  g_restore_focus_discarded.store (true, std::memory_order_release);
  g_prev_foreground_hwnd = nullptr;
  AllowSetForegroundWindow (ASFW_ANY);
}

void
overview_restore_focus_if_active (void)
{
  if (OverviewView *v = active_chrome_or_focused_view ())
    v->restore_focus_if_active ();
}

void
overview_restack (void)
{
  restack_locked ();
}

int
overview_is_open (void)
{
  return overview_any_open () ? 1 : 0;
}

bool
overview_is_open_for_monitor (HMONITOR monitor)
{
  if (monitor == nullptr) {
    for (auto &up : g_views) {
      if (up && up->requires_panel_visible ())
        return true;
    }
    return false;
  }
  OverviewView *v = find_view (monitor);
  return v != nullptr && v->requires_panel_visible ();
}

bool
overview_any_open (void)
{
  return find_any_open_view () != nullptr;
}

bool
overview_is_animating (void)
{
  return any_view_animating ();
}

bool
overview_is_visible (void)
{
  for (const auto &up : g_views) {
    if (up && up->is_visible_or_animating ())
      return true;
  }
  return false;
}

bool
overview_is_visible_for_monitor (HMONITOR monitor)
{
  if (monitor == nullptr)
    return overview_is_visible ();
  OverviewView *v = find_view (monitor);
  return v != nullptr && v->is_visible_or_animating ();
}

bool
overview_is_hwnd (HWND hwnd)
{
  if (hwnd == nullptr)
    return false;
  return is_any_overview_view_hwnd (hwnd) || hwnd == g_chrome_hwnd ||
         hwnd == l5_chrome_hwnd () || hwnd == drag_ghost_hwnd ();
}

bool
overview_handle_escape (HMONITOR preferred_monitor)
{
  OverviewView *v = find_open_view (preferred_monitor);
  if (v == nullptr && g_focused_view != nullptr && g_focused_view->is_open ())
    v = g_focused_view;
  if (v == nullptr)
    v = find_any_open_view ();
  if (v == nullptr)
    return false;
  return v->handle_escape ();
}

bool
overview_switch_workspace_delta (HMONITOR monitor, int delta)
{
  if (delta == 0)
    return false;
  OverviewView *v = find_open_view (monitor);
  if (v == nullptr && monitor != nullptr) {
    OverviewView *cand = find_view (monitor);
    if (cand != nullptr && cand->m_opening_in_progress &&
        cand->m_window != nullptr && gtk_widget_get_visible (cand->m_window)) {
      v = cand;
    }
  }
  if (v == nullptr && monitor == nullptr)
    v = find_any_open_view ();
  if (v == nullptr)
    return false;
  if (!v->m_placed && v->m_opening_in_progress) {
    v->m_pending_open_ws_delta =
        std::clamp (v->m_pending_open_ws_delta + delta, -8, 8);
    return true;
  }
  const int count = static_cast<int> (v->m_desktops.size ());
  if (count <= 1 || v->m_desktop_active < 0)
    return true;
  const int target = v->m_desktop_active + delta;
  if (target >= 0 && target < count)
    v->switch_workspace_from_user (target);
  return true;
}

void
overview_refresh_all_open (void)
{
  int open_count = 0;
  for (const auto &up : g_views) {
    if (up && up->is_open ())
      ++open_count;
  }
  if (open_count == 0)
    return;
  if (open_count >= 2) {
    SharedOpenSnapshot snap = capture_shared_open_snapshot ();
    for (auto &up : g_views) {
      if (up && up->is_open ())
        up->rebuild_now (&snap);
    }
  } else {
    for (auto &up : g_views) {
      if (up && up->is_open ())
        up->rebuild_now ();
    }
  }
  refresh_live_window_stamps_if_watching ();
  if (g_focused_view != nullptr && g_focused_view->is_open ())
    g_focused_view->schedule_focus_verify ();
}

void
overview_refresh_search_plugins (void)
{
  for (auto &up : g_views) {
    if (up && up->is_open () && up->m_search_mode &&
        up->m_search_view != nullptr) {
      overview_search_view_refresh_plugins (up->m_search_view);
    }
  }
}

void
overview_touchscreen_attach (HWND ctrl_hwnd)
{
  overview_touch_set_ctrl_hwnd (ctrl_hwnd);
}

void
overview_touchscreen_set_enabled (bool enabled)
{
  overview_touch_set_enabled (enabled);
}

void
overview_touchscreen_detach (void)
{
  overview_touch_set_ctrl_hwnd (nullptr);
  overview_touch_set_enabled (false);
}

bool
overview_touchscreen_handle_wm_input (LPARAM lParam)
{
  return handle_overview_raw_hid_touch (lParam);
}

static OverviewView *
resolve_swipe_target_view (HMONITOR monitor, bool create_if_closed)
{
  if (!g_global_initialized)
    return nullptr;
  // When an explicit @monitor is supplied (e.g. a touchscreen bound to
  // DISPLAY2), NEVER fall back to another monitor's OverviewView!
  if (monitor != nullptr) {
    if (!is_valid_monitor (monitor))
      return nullptr;
    OverviewView *v = find_open_view (monitor);
    if (v == nullptr) {
      // Also match a view on @monitor that is currently opening in scrub mode.
      OverviewView *existing = find_view (monitor);
      if (existing != nullptr &&
          (existing->m_swipe_v_active || existing->m_swipe_h_active)) {
        v = existing;
      }
    }
    if (v == nullptr && create_if_closed) {
      capture_prev_foreground_if_opening_first ();
      v = get_or_create_view (monitor);
    }
    return v;
  }

  // Touchpad (no inherent monitor): follow active cursor/foreground monitor.
  HMONITOR mon = monitor_manager_active_monitor ();
  if (!is_valid_monitor (mon))
    mon = monitor_manager_primary_monitor ();
  OverviewView *v = find_open_view (mon);
  if (v == nullptr)
    v = find_any_open_view ();
  if (v == nullptr) {
    for (auto &up : g_views) {
      if (up && (up->m_swipe_v_active || up->m_swipe_h_active)) {
        v = up.get ();
        break;
      }
    }
  }
  if (v == nullptr && create_if_closed) {
    capture_prev_foreground_if_opening_first ();
    v = get_or_create_view (mon);
  }
  return v;
}

bool
overview_swipe_begin (HMONITOR monitor,
                      SwipeOrientation orientation,
                      bool is_touchpad,
                      double distance_units,
                      double initial_delta,
                      double time_ms,
                      bool for_app_grid)
{
  if (!g_global_initialized || orientation == SwipeOrientation::None)
    return false;
  if (orientation == SwipeOrientation::Vertical) {
    const bool opening_from_desktop =
        (monitor != nullptr) ? (find_open_view (monitor) == nullptr)
                             : !overview_any_open ();
    if (opening_from_desktop && initial_delta <= 0.0)
      return false;
    if (opening_from_desktop && fullscreen_watcher_is_game_quiet_active ())
      return false;
    OverviewView *v = resolve_swipe_target_view (monitor, opening_from_desktop);
    if (v == nullptr)
      return false;
    return v->begin_vertical_swipe (is_touchpad, distance_units, initial_delta,
                                    time_ms, false);
  }
  OverviewView *v = resolve_swipe_target_view (monitor, false);
  if (v == nullptr)
    return false;
  return v->begin_horizontal_swipe (is_touchpad, distance_units, initial_delta,
                                    time_ms, for_app_grid);
}

void
overview_swipe_update (HMONITOR monitor,
                       SwipeOrientation orientation,
                       double delta_units,
                       double time_ms)
{
  if (!g_global_initialized || orientation == SwipeOrientation::None)
    return;
  OverviewView *v = resolve_swipe_target_view (monitor, false);
  if (v == nullptr)
    return;
  if (orientation == SwipeOrientation::Vertical)
    v->update_vertical_swipe (delta_units, time_ms);
  else
    v->update_horizontal_swipe (delta_units, time_ms);
}

void
overview_swipe_end (HMONITOR monitor,
                    SwipeOrientation orientation,
                    double time_ms,
                    bool cancelled)
{
  if (!g_global_initialized || orientation == SwipeOrientation::None)
    return;
  OverviewView *v = resolve_swipe_target_view (monitor, false);
  if (v == nullptr)
    return;
  if (orientation == SwipeOrientation::Vertical)
    v->end_vertical_swipe (time_ms, cancelled);
  else
    v->end_horizontal_swipe (time_ms, cancelled);
}

void
overview_activate_window_and_close (HWND target,
                                    int desktop_index,
                                    const char *reason)
{
  overview_discard_restore_focus ();
  cancel_post_hide_activate_verify ();
  overview_set_pending_activate_hwnd (nullptr);

  OverviewView *target_view = nullptr;
  if (target != nullptr && IsWindow (target)) {
    HMONITOR win_mon = MonitorFromWindow (target, MONITOR_DEFAULTTONEAREST);
    int target_ws = desktop_index;
    if (target_ws < 0 && vd::available ())
      target_ws = ws::window_workspace (target, win_mon);
    target_view = find_open_view (win_mon);
    if (target_view == nullptr)
      target_view = active_chrome_or_focused_view ();

    // Cancel any coalesced workspace commit on target_view before running the
    // explicit window-activating switch below so we never switch twice.
    if (target_view != nullptr)
      target_view->cancel_ws_commit ();

    const bool switched_ws =
        (target_ws >= 0 && target_ws != ws::active_for_monitor (win_mon));
    if (switched_ws)
      ws::switch_to (win_mon, target_ws, target);

    const bool was_iconic = (IsIconic (target) != FALSE);
    if (target_view != nullptr) {
      if (target_ws >= 0)
        target_view->sync_active_workspace_for_activate_close (target_ws);
      target_view->prepare_slot_for_activate_close (target);
      overview_set_pending_activate_hwnd (target);
      // Raise target asynchronously & non-activating to the top of its Z-order
      // band so there is zero old-window flash on hide, while NEVER passing our
      // HWND_TOPMOST Overview handle for a non-topmost window (which in Win32
      // would promote the user's window to WS_EX_TOPMOST!). When switching
      // workspaces in Independent mode, ws::switch_to(..., target) already
      // raises @target on top once MoveViewToDesktop finishes unparking it.
      if (!was_iconic && !switched_ws) {
        const bool target_is_topmost =
            (GetWindowLongPtrW (target, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
        HWND insert_after =
            (target_is_topmost && target_view->m_hwnd != nullptr &&
             IsWindow (target_view->m_hwnd))
                ? target_view->m_hwnd
                : HWND_TOP;
        SetWindowPos (target, insert_after, 0, 0, 0, 0,
                      SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                          SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
      }
    } else {
      restore_and_focus_target_hwnd (target, false);
    }
  }

  if (target_view != nullptr)
    target_view->dismiss (reason);
  else
    close_overview (reason);
}

void
overview_on_external_window_drag_start (HWND hwnd)
{
  g_ext_drag_hwnd = nullptr;
  if (hwnd == nullptr || !IsWindow (hwnd) || !IsWindowVisible (hwnd))
    return;
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  if (pid == 0 || pid == GetCurrentProcessId ())
    return;
  LONG_PTR ex = GetWindowLongPtrW (hwnd, GWL_EXSTYLE);
  if ((ex & WS_EX_TOOLWINDOW) != 0)
    return;
  if (is_overview_default_blacklisted_hwnd (
          hwnd, get_config ().overview_window_blacklist)) {
    return;
  }
  g_ext_drag_hwnd = hwnd;
  GetWindowRect (hwnd, &g_ext_drag_start_rect);
}

void
overview_on_external_window_drag_move (HWND hwnd)
{
  if (hwnd == nullptr || hwnd != g_ext_drag_hwnd || !overview_any_open ())
    return;
  POINT pt{};
  if (!GetCursorPos (&pt))
    return;
  set_external_drop_highlight_all (pt, nullptr);
}

void
overview_on_external_window_drag_end (HWND hwnd)
{
  clear_external_drop_highlight_all (nullptr);

  if (hwnd == nullptr || hwnd != g_ext_drag_hwnd) {
    if (hwnd == g_ext_drag_hwnd)
      g_ext_drag_hwnd = nullptr;
    return;
  }
  g_ext_drag_hwnd = nullptr;

  if (!overview_any_open () || !IsWindow (hwnd))
    return;

  RECT end_rect{};
  if (GetWindowRect (hwnd, &end_rect) &&
      end_rect.left == g_ext_drag_start_rect.left &&
      end_rect.top == g_ext_drag_start_rect.top) {
    return;
  }

  POINT pt{};
  if (!GetCursorPos (&pt))
    return;

  bool moved = false;
  HMONITOR dst_mon = nullptr;
  int dst_ws = -1;
  bool dst_create = false;
  g_suppress_ws_change_rebuild = true;
  if (hit_test_any_open_view (pt, nullptr, &dst_mon, &dst_ws, &dst_create)) {
    if (dst_create && ws::create_workspace (dst_mon)) {
      const int n = ws::count_for_monitor (dst_mon);
      if (n > 0)
        dst_ws = n - 1;
    }
    moved = ws::transfer_window_to_monitor_workspace (hwnd, dst_mon, dst_ws,
                                                      pt, false);
  }
  g_suppress_ws_change_rebuild = false;

  if (moved) {
    overview_refresh_all_open ();
    if (OverviewView *dv = find_open_view (dst_mon)) {
      dv->focus_overview_window (false);
      restack_locked ();
    }
    schedule_dash_resync (120);
  }
}

int
overview_workspace_count (void)
{
  OverviewView *v = active_chrome_or_focused_view ();
  if (v != nullptr)
    return static_cast<int> (v->m_desktops.size ());
  if (!g_views.empty () && g_views.front ())
    return static_cast<int> (g_views.front ()->m_desktops.size ());
  return 0;
}

void
overview_show_async (void)
{
  g_atomic_can_shift_app_grid.store (true, std::memory_order_release);
  g_main_context_invoke (nullptr, show_idle, nullptr);
}

void
overview_hide_async (void)
{
  g_atomic_can_shift_app_grid.store (false, std::memory_order_release);
  g_pending_shift_app_grid.store (false, std::memory_order_release);
  g_main_context_invoke (nullptr, hide_idle, nullptr);
}

void
overview_invalidate_wallpaper (void)
{
  if (!g_overview_alive || !g_global_initialized)
    return;
  start_workspace_wallpapers_refresh_async (true, false);
}

void
overview_validate_wallpaper_async (void)
{
  if (!g_overview_alive || !g_global_initialized)
    return;
  start_workspace_wallpapers_refresh_async (false, true);
}

void
overview_check_wallpaper_files_stat_changed (void)
{
  overview_wallpaper_check_files_stat_changed ();
}

void
overview_reposition (void)
{
  prune_disconnected_views ();
  for (auto &up : g_views) {
    if (up) {
      up->m_app_grid_prewarmed = false;
      up->reposition_view ();
    }
  }
  if (g_prewarm_step > 1)
    g_prewarm_step = 1;
  schedule_overview_prewarm_if_needed (450);
}

void
overview_toggle_app_grid (void)
{
  if (OverviewView *v = active_chrome_or_focused_view ())
    v->toggle_app_grid ();
}

void
overview_open_app_grid_on_monitor (HMONITOR monitor)
{
  if (monitor == nullptr)
    return;
  if (OverviewView *v = find_open_view (monitor)) {
    v->toggle_app_grid ();
    return;
  }
  g_pending_shift_app_grid.store (true, std::memory_order_release);
  overview_show_for_monitor (monitor);
}

void
overview_shift_to_app_grid_async (void)
{
  g_pending_shift_app_grid.store (true, std::memory_order_release);
  g_atomic_can_shift_app_grid.store (false, std::memory_order_release);
  g_idle_add_full (G_PRIORITY_HIGH_IDLE, shift_app_grid_idle, nullptr, nullptr);
}

bool
overview_can_shift_to_app_grid (void)
{
  return g_atomic_can_shift_app_grid.load (std::memory_order_acquire);
}

}  // namespace winome
