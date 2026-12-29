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
