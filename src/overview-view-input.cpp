// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// OverviewView touch gesture dispatch, window-slot drag-and-drop, click/scroll
// handling, Dash workspace drop, direct touch drag, touch long-press, and
// window-slot context menu extracted from overview.cpp (Item #65 Stage 6).

#include "overview-internal.h"

namespace winome {
namespace ov_detail {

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
m_drag_lp.cancel_press ();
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
if (m_drag_drop_ws_peek != -1 || m_icon_drag_active) {
  m_drag_drop_ws_peek = -1;
  m_icon_drag_active = false;
  if (restore_visuals)
    redraw_ws_bg ();
}
if (m_thumbs != nullptr && GTK_IS_WIDGET (m_thumbs)) {
  overview_thumbs_set_drop_target (m_thumbs, -1);
  overview_thumbs_set_insert_drop_slot (m_thumbs, -1);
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

int OverviewView::resolve_drag_drop_workspace (int px, int py, int scale, int *out_thumb_pill, int *out_peek_ws, bool allow_active_ws)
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
  if (!allow_active_ws && d == active_ws)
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
self->m_drag_lp.clear_timer_fired ();
if (!self->is_open () || self->m_search_mode || self->m_app_grid_mode ||
    self->m_drag_active || self->m_drag_slot < 0 ||
    self->m_drag_hwnd == nullptr || !IsWindow (self->m_drag_hwnd) ||
    self->m_window == nullptr) {
  return G_SOURCE_REMOVE;
}
self->m_drag_lp.on_menu_opened (g_get_monotonic_time ());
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
    m_drag_lp.menu_opened = preserve_wmptr_menu;
    if (!preserve_wmptr_menu) {
      m_drag_lp.expire_stale_suppress (g_get_monotonic_time ());
      m_drag_lp.arm_default_timer (slot_drag_long_press_timeout_cb, this);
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
  if (m_wmptr_lp_timer != 0) {
    g_source_remove (m_wmptr_lp_timer);
    m_wmptr_lp_timer = 0;
  }
  if (!m_wmptr_synth_drag) {
    m_wmptr_lp_pid = 0;
    m_wmptr_lp_active = false;
    m_wmptr_lp_menu_opened = false;
  }
  if (m_drag_lp.menu_opened)
    close_window_slot_context_menu ();
  m_drag_lp.consume_for_drag ();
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
    overview_thumbs_set_insert_drop_slot (m_thumbs, -1);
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
int insert_slot = -1;
if (m_thumbs != nullptr && m_thumbs_has_pills) {
  const double lx =
      static_cast<double> (m_drag_cur_px - m_thumbs_rect.left) / scale;
  const double ly =
      static_cast<double> (m_drag_cur_py - m_thumbs_rect.top) / scale;
  remote_pill = overview_thumbs_remote_drop_target_at (m_thumbs, lx, ly);
  if (remote_pill < 0 && ws::can_manage_workspaces ())
    insert_slot = overview_thumbs_insert_drop_slot_at (m_thumbs, lx, ly);
  overview_thumbs_set_insert_drop_slot (m_thumbs, insert_slot);
  overview_thumbs_set_drop_target (
      m_thumbs, (remote_pill >= 0 || insert_slot >= 0) ? -1 : thumb_pill);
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
if (!m_drag_active && m_drag_lp.menu_opened) {
  m_drag_lp.refresh_suppress (g_get_monotonic_time ());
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
int insert_thumb_slot = -1;
if (was_drag && m_thumbs != nullptr && m_thumbs_has_pills) {
  const double lx =
      static_cast<double> (end_px - m_thumbs_rect.left) / scale;
  const double ly =
      static_cast<double> (end_py - m_thumbs_rect.top) / scale;
  overview_thumbs_remote_drop_target_at (
      m_thumbs, lx, ly, &remote_thumb_mon, &remote_thumb_ws,
      &remote_is_activate_orig);
  if (remote_thumb_mon == nullptr && !remote_is_activate_orig &&
      ws::can_manage_workspaces ()) {
    insert_thumb_slot = overview_thumbs_insert_drop_slot_at (m_thumbs, lx, ly);
  }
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
  overview_thumbs_set_insert_drop_slot (m_thumbs, -1);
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
} else if (insert_thumb_slot >= 0 && target_hwnd != nullptr &&
           IsWindow (target_hwnd)) {
  g_suppress_ws_change_rebuild = true;
  const int created_ws = ws::insert_workspace (src_mon, insert_thumb_slot);
  if (created_ws >= 0)
    moved = ws::move_window_to_workspace (target_hwnd, src_mon, created_ws);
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
if (m_search_view != nullptr && overview_search_view_has_open_menu (m_search_view))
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
if (m_drag_lp.should_suppress_click (g_get_monotonic_time ())) {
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
  const bool win_touch_sig = winome::is_win32_touch_extra_info ();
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
auto clear_icon_ws_highlights = [this] () {
  if (m_thumbs != nullptr) {
    overview_thumbs_set_drop_target (m_thumbs, -1);
    overview_thumbs_set_insert_drop_slot (m_thumbs, -1);
  }
  if (m_drag_drop_ws_peek != -1 || m_icon_drag_active) {
    m_drag_drop_ws_peek = -1;
    m_icon_drag_active = false;
    redraw_ws_bg ();
  }
};

if (m_dash == nullptr || !m_show_dash || m_root == nullptr ||
    !gtk_widget_get_visible (m_dash)) {
  clear_icon_ws_highlights ();
  return false;
}
if (app_id.empty () || coord_widget == nullptr) {
  clear_icon_ws_highlights ();
  overview_dash_external_drag_cancel (m_dash);
  return false;
}
graphene_point_t src_pt =
    GRAPHENE_POINT_INIT ((float)overlay_x, (float)overlay_y);
graphene_point_t dst_pt = GRAPHENE_POINT_INIT (0.f, 0.f);
if (!gtk_widget_compute_point (coord_widget, m_root, &src_pt, &dst_pt)) {
  clear_icon_ws_highlights ();
  overview_dash_external_drag_cancel (m_dash);
  return false;
}

// Allow dragging an App Grid icon upward onto any top miniature workspace box
// (matching upstream GNOME appDisplay.js / workspace.js drop-to-launch).
if (m_app_grid_mode && m_window != nullptr && !m_search_mode &&
    !m_desktops.empty ()) {
  const int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
  const int px = static_cast<int> (std::lround (dst_pt.x * scale));
  const int py = static_cast<int> (std::lround (dst_pt.y * scale));
  int thumb_pill = -1;
  int peek_ws = -1;
  const int tgt = resolve_drag_drop_workspace (px, py, scale, &thumb_pill,
                                               &peek_ws,
                                               /*allow_active_ws=*/true);
  if (tgt >= 0) {
    overview_dash_external_drag_cancel (m_dash);
    const int hi_ws = (peek_ws >= 0) ? peek_ws : tgt;
    if (!commit) {
      if (m_thumbs != nullptr)
        overview_thumbs_set_drop_target (m_thumbs, thumb_pill);
      if (!m_icon_drag_active || m_drag_drop_ws_peek != hi_ws) {
        m_icon_drag_active = true;
        m_drag_drop_ws_peek = hi_ws;
        redraw_ws_bg ();
      }
      return true;
    }
    clear_icon_ws_highlights ();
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
    if (app_index_launch_id (app_id, true, mon))
      dismiss ("app-grid-drop-workspace");
    return true;
  }
}
clear_icon_ws_highlights ();
if (commit)
  return overview_dash_external_drag_drop (m_dash, app_id, dst_pt.x, dst_pt.y);
return overview_dash_external_drag_motion (m_dash, app_id, dst_pt.x, dst_pt.y);
}

bool OverviewView::on_dash_workspace_drop (const std::string &app_id, const std::wstring &exe_path, double root_x, double root_y, bool commit)
{
auto clear_highlights = [this] () {
  if (m_thumbs != nullptr) {
    overview_thumbs_set_drop_target (m_thumbs, -1);
    overview_thumbs_set_insert_drop_slot (m_thumbs, -1);
  }
  if (m_drag_drop_ws_peek != -1 || m_icon_drag_active) {
    m_drag_drop_ws_peek = -1;
    m_icon_drag_active = false;
    redraw_ws_bg ();
  }
};

if (app_id.empty ()) {
  clear_highlights ();
  if (m_app_grid != nullptr)
    app_grid_external_drag_cancel (m_app_grid);
  return false;
}

const int scale =
    m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                        : 1;
const int px = static_cast<int> (std::lround (root_x * scale));
const int py = static_cast<int> (std::lround (root_y * scale));
int insert_slot = -1;
if (!m_app_grid_mode && !m_search_mode && m_thumbs != nullptr &&
    m_thumbs_has_pills && ws::can_manage_workspaces ()) {
  const double lx = static_cast<double> (px - m_thumbs_rect.left) / scale;
  const double ly = static_cast<double> (py - m_thumbs_rect.top) / scale;
  insert_slot = overview_thumbs_insert_drop_slot_at (m_thumbs, lx, ly);
}
int thumb_pill = -1;
int peek_ws = -1;
const int tgt =
    (insert_slot < 0 && m_window != nullptr && !m_search_mode &&
     !m_desktops.empty ())
        ? resolve_drag_drop_workspace (px, py, scale, &thumb_pill, &peek_ws,
                                       /*allow_active_ws=*/true)
        : -1;

// When App Grid is open, prioritize top miniature workspace drops (launch on
// that workspace); otherwise route to the App Grid to unpin & place at a slot.
if (m_app_grid_mode && m_app_grid != nullptr && m_root != nullptr) {
  if (tgt < 0) {
    clear_highlights ();
    if (commit) {
      return app_grid_external_drag_drop (m_app_grid, app_id, m_root, root_x,
                                          root_y);
    }
    return app_grid_external_drag_motion (m_app_grid, app_id, m_root, root_x,
                                          root_y);
  }
  app_grid_external_drag_cancel (m_app_grid);
}

if (m_window == nullptr || m_search_mode || m_desktops.empty ()) {
  clear_highlights ();
  return false;
}

if (!commit) {
  if (m_thumbs != nullptr) {
    overview_thumbs_set_insert_drop_slot (m_thumbs, insert_slot);
    overview_thumbs_set_drop_target (m_thumbs,
                                     insert_slot >= 0 ? -1 : thumb_pill);
  }
  const bool want_active = (insert_slot < 0 && peek_ws >= 0);
  const int want_peek = want_active ? peek_ws : -1;
  if (m_icon_drag_active != want_active || m_drag_drop_ws_peek != want_peek) {
    m_icon_drag_active = want_active;
    m_drag_drop_ws_peek = want_peek;
    redraw_ws_bg ();
  }
  return insert_slot >= 0 || tgt >= 0;
}

clear_highlights ();
if (insert_slot < 0 && tgt < 0)
  return false;

HMONITOR mon = resolve_monitor ();
int dest_ws = tgt;
if (insert_slot >= 0) {
  const int created = ws::insert_workspace (mon, insert_slot);
  dest_ws = (created >= 0) ? created : m_desktop_active;
} else if (dest_ws == static_cast<int> (m_desktops.size ())) {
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
      m_drag_lp.begin_synthetic_drag (m_window_menu_popover != nullptr);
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
          if (ov->m_drag_lp.menu_opened &&
              ov->m_window_menu_popover != nullptr) {
            ov->m_wmptr_lp_menu_opened = true;
            ov->m_drag_lp.refresh_suppress (g_get_monotonic_time ());
            return G_SOURCE_REMOVE;
          }
          if (ov->m_drag_slot >= 0 && ov->m_drag_lp.has_pending_timer ()) {
            ov->m_drag_lp.cancel_timer ();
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
              ov->m_drag_lp.refresh_suppress (g_get_monotonic_time ());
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
      m_drag_lp.refresh_suppress (now_us);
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
  if (is_remote_peek_active ()) {
    exit_remote_monitor_peek (true);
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



}  // namespace ov_detail
}  // namespace winome
