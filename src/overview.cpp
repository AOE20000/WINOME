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
