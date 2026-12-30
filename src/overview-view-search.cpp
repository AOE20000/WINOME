// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// OverviewView dedicated GNOME #searchResults view, search fade animation,
// search entry focus/activation, and keyboard navigation extracted from
// overview.cpp (Item #65 Stage 7).

#include "overview-internal.h"

namespace winome {
namespace ov_detail {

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
  // Never launch a background main-grid app while an App Folder dialog is open.
  if (m_folder_dialog_open)
    return;
  AllowSetForegroundWindow (ASFW_ANY);
  if (app_grid_launch_first (m_app_grid)) {
    overview_discard_restore_focus ();
    dismiss ("app-grid-enter");
  }
  return;
}
if (!m_slots.empty ()) {
  const int active_ws = std::max (m_desktop_active, 0);
  int pick = -1;
  if (m_kb_focus_slot >= 0 &&
      m_kb_focus_slot < static_cast<int> (m_slots.size ()) &&
      m_slots[m_kb_focus_slot].desktop_index == active_ws &&
      IsWindow (m_slots[m_kb_focus_slot].target)) {
    pick = m_kb_focus_slot;
  } else if (m_hover_index >= 0 &&
             m_hover_index < static_cast<int> (m_slots.size ()) &&
             m_slots[m_hover_index].desktop_index == active_ws &&
             IsWindow (m_slots[m_hover_index].target)) {
    pick = m_hover_index;
  } else {
    for (int i = 0; i < static_cast<int> (m_slots.size ()); ++i) {
      if (m_slots[i].desktop_index == active_ws && IsWindow (m_slots[i].target)) {
        pick = i;
        break;
      }
    }
    if (pick < 0)
      pick = 0;
  }
  overview_activate_window_and_close (
      m_slots[pick].target, m_slots[pick].desktop_index, "search-enter-window");
  return;
}
}

bool OverviewView::navigate_window_picker_key (guint keyval)
{
if (m_search_mode || m_app_grid_mode || !m_search_raw_text.empty () ||
    m_search_preedit_active || m_target_state != ControlsState::WINDOW_PICKER ||
    m_anim.source != 0 || m_switch_source != 0 || is_any_swipe_active () ||
    m_slots.empty ()) {
  return false;
}
const bool is_arrow =
    keyval == GDK_KEY_Left || keyval == GDK_KEY_Right ||
    keyval == GDK_KEY_Up || keyval == GDK_KEY_Down;
if (!is_arrow)
  return false;

const int active_ws = std::max (m_desktop_active, 0);
std::vector<int> candidates;
candidates.reserve (m_slots.size ());
for (int i = 0; i < static_cast<int> (m_slots.size ()); ++i) {
  if (m_slots[i].desktop_index == active_ws && IsWindow (m_slots[i].target))
    candidates.push_back (i);
}
if (candidates.empty ())
  return false;

auto slot_center = [this] (int idx, double *cx, double *cy) {
  const RECT &r = m_slots[idx].rect;
  *cx = 0.5 * (static_cast<double> (r.left) + r.right);
  *cy = 0.5 * (static_cast<double> (r.top) + r.bottom);
};

int cur = -1;
if (m_kb_focus_slot >= 0 &&
    m_kb_focus_slot < static_cast<int> (m_slots.size ()) &&
    m_slots[m_kb_focus_slot].desktop_index == active_ws) {
  cur = m_kb_focus_slot;
} else if (m_hover_index >= 0 &&
           m_hover_index < static_cast<int> (m_slots.size ()) &&
           m_slots[m_hover_index].desktop_index == active_ws) {
  cur = m_hover_index;
}

int best = -1;
if (cur < 0) {
  // First arrow press: select top-leftmost (Right/Down) or bottom-rightmost (Left/Up).
  const bool want_last = (keyval == GDK_KEY_Left || keyval == GDK_KEY_Up);
  best = candidates[0];
  double bx = 0.0, by = 0.0;
  slot_center (best, &bx, &by);
  for (int idx : candidates) {
    double cx = 0.0, cy = 0.0;
    slot_center (idx, &cx, &cy);
    const double bscore = by * 10.0 + bx;
    const double cscore = cy * 10.0 + cx;
    if (want_last ? (cscore > bscore) : (cscore < bscore)) {
      best = idx;
      bx = cx;
      by = cy;
    }
  }
} else {
  double cx = 0.0, cy = 0.0;
  slot_center (cur, &cx, &cy);
  double best_score = 1e18;
  for (int idx : candidates) {
    if (idx == cur)
      continue;
    double tx = 0.0, ty = 0.0;
    slot_center (idx, &tx, &ty);
    const double dx = tx - cx;
    const double dy = ty - cy;
    double score = 1e18;
    if (keyval == GDK_KEY_Right && dx > 8.0)
      score = dx + 2.2 * std::abs (dy);
    else if (keyval == GDK_KEY_Left && dx < -8.0)
      score = -dx + 2.2 * std::abs (dy);
    else if (keyval == GDK_KEY_Down && dy > 8.0)
      score = dy + 2.2 * std::abs (dx);
    else if (keyval == GDK_KEY_Up && dy < -8.0)
      score = -dy + 2.2 * std::abs (dx);
    if (score < best_score) {
      best_score = score;
      best = idx;
    }
  }
  if (best < 0)
    best = cur;
}

m_kb_focus_slot = best;
set_hover (best, false);
hover_layout_chrome ();
return true;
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
    !m_search_preedit_active) {
  if (app_grid_navigate_key (m_app_grid, keyval, state))
    return true;
  if (!m_folder_dialog_open && keyval == GDK_KEY_Up) {
    // Stepping Up off the top App Grid row returns focus cleanly to search.
    focus_overview_window (false);
    return true;
  }
  if (m_folder_dialog_open) {
    if (keyval == GDK_KEY_Home || keyval == GDK_KEY_End)
      return true;
    return false;
  }
  if (keyval == GDK_KEY_Home || keyval == GDK_KEY_End) {
    if (keyval == GDK_KEY_Home)
      app_grid_first_page (m_app_grid);
    else
      app_grid_last_page (m_app_grid);
    return true;
  }
}
if (!m_search_mode && !m_app_grid_mode && m_search_raw_text.empty () &&
    !m_search_preedit_active) {
  if (navigate_window_picker_key (keyval))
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
if (!m_search_mode && !m_app_grid_mode && m_search_raw_text.empty () &&
    !m_search_preedit_active && keyval == GDK_KEY_Delete) {
  const int active_ws = std::max (m_desktop_active, 0);
  int idx = (m_kb_focus_slot >= 0) ? m_kb_focus_slot : m_hover_index;
  if (idx >= 0 && idx < static_cast<int> (m_slots.size ()) &&
      m_slots[idx].desktop_index == active_ws &&
      IsWindow (m_slots[idx].target)) {
    HWND target = m_slots[idx].target;
    if (!PostMessageW (target, WM_CLOSE, 0, 0))
      PostMessageW (target, WM_SYSCOMMAND, SC_CLOSE, 0);
    set_hover (-1, true);
    schedule_delayed_rebuild (250, target);
    return GDK_EVENT_STOP;
  }
}
if ((state & GDK_CONTROL_MASK) && (state & GDK_SHIFT_MASK) &&
    (keyval == GDK_KEY_n || keyval == GDK_KEY_N)) {
  on_thumb_add_desktop (nullptr);
  return GDK_EVENT_STOP;
}
if (keyval == GDK_KEY_Page_Up || keyval == GDK_KEY_Page_Down) {
  if (m_search_mode || m_search_preedit_active)
    return GDK_EVENT_PROPAGATE;
  if (m_app_grid_mode && m_app_grid != nullptr) {
    if (m_folder_dialog_open) {
      app_grid_folder_step_page (m_app_grid,
                                 keyval == GDK_KEY_Page_Up ? -1 : 1);
      return GDK_EVENT_STOP;
    }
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



}  // namespace ov_detail
}  // namespace winome
