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

#include "overview.h"
#include "overview-secondary.h"
#include "dcomp-wallpaper-layer.h"
#include "plugin-host.h"
#include "plugin-ui-gtk.h"
#include "app-grid.h"
#include "app-index.h"
#include "config.h"
#include "debug-runtime.h"
#include "easing.h"
#include "anim-driver.h"
#include "fullscreen-watcher.h"
#include "host-utils.h"
#include "monitor-manager.h"
#include "native-taskbar.h"
#include "workspace-manager.h"
#include "i18n.h"
#include "live-wallpaper.h"
#include "osd-window.h"
#include "wallpaper-resolver.h"
#include "perf-metrics.h"
#include "overview-layout.h"
#include "overview-dash.h"
#include "overview-search.h"
#include "overview-thumbs.h"
#include "overview-trigger.h"
#include "settings-window.h"
#include "shell-layer-manager.h"
#include "shell-panel.h"
#include "st-engine.h"
#include "ui-scale.h"
#include "system-status.h"
#include "fonts.h"
#include "virtual-desktop.h"
#include "win-event-hook.h"

#include <gtk/gtk.h>
#include <gdk/win32/gdkwin32.h>
#include <dwmapi.h>

#include <windows.h>
#include <shellapi.h>
#include <hidusage.h>
#include <hidpi.h>

#ifndef EVENT_OBJECT_CLOAKED
#define EVENT_OBJECT_CLOAKED 0x8017
#endif
#ifndef EVENT_OBJECT_UNCLOAKED
#define EVENT_OBJECT_UNCLOAKED 0x8018
#endif

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace winome {

namespace {

// --- theme constants (compiled gnome-shell-dark.css; StEngine-resolved) ----

// .search-entry carries CSS margin-top: 12px / margin-bottom: 6px directly
// in gtk_widget_get_preferred_size(), matching ControlsManagerLayout startY.
constexpr double kWorkspaceRadiusFallback = 30.0;
constexpr int kCloseButtonSize = 32;     // .window-close width/height
constexpr int kCloseIconSize = 16;       // .window-close StIcon (medium)

// windowPreview.js constants (logical px).
constexpr int kWindowIconSize = 64;      // ICON_SIZE
constexpr double kIconOverlap = 0.7;     // ICON_OVERLAP
constexpr int kIconTitleSpacing = 6;     // ICON_TITLE_SPACING
constexpr int kWindowActiveSizeInc = 5;  // WINDOW_ACTIVE_SIZE_INC
constexpr int kOverlayFadeMs = 200;      // WINDOW_OVERLAY_FADE_TIME
constexpr int kWindowScaleMs = 200;      // WINDOW_SCALE_TIME
constexpr int kOverlayIdleHideMs = 750;  // WINDOW_OVERLAY_IDLE_HIDE_TIMEOUT

// .window-picker { spacing: 6px } (theme) and the chrome oversize added by
// WorkspaceLayout._adjustSpacingAndPadding: max(close 32/2, icon 64*0.3) +
// WINDOW_ACTIVE_SIZE_INC, in logical px.
constexpr double kWindowPickerSpacing = 6.0;

struct OvThemeMetrics {
  bool resolved = false;
  int close_btn = kCloseButtonSize;
  int close_ico = kCloseIconSize;
  double picker_spacing = kWindowPickerSpacing;
};

static const OvThemeMetrics &
ov_theme_metrics (void)
{
  static OvThemeMetrics m;
  if (!m.resolved) {
    m.resolved = true;
    if (StEngine *engine = StEngine::get ()) {
      StEngine::Node close_node (*engine, nullptr, "", "window-close", "");
      double v = 0;
      if (close_node.lookup_length ("width", &v) && v > 0)
        m.close_btn = (int)(v + 0.5);
      v = 0;
      if (close_node.lookup_length ("icon-size", &v) && v > 0)
        m.close_ico = (int)(v + 0.5);

      StEngine::Node picker_node (*engine, nullptr, "", "window-picker", "");
      v = 0;
      if (picker_node.lookup_length ("spacing", &v) && v >= 0)
        m.picker_spacing = v;
    }
  }
  return m;
}

static int close_button_size () { return ov_theme_metrics ().close_btn; }
static int close_icon_size () { return ov_theme_metrics ().close_ico; }
static double window_picker_spacing () { return ov_theme_metrics ().picker_spacing; }

// overviewControls.js & workspacesView.js constants.
constexpr double kVerticalSpacingRatio = 0.02;
constexpr double kThumbnailsAdjustTop = 0.6;
constexpr double kThumbnailsAdjustBottom = 0.4;  // THUMBNAILS_SPACING_ADJ_
                                                  // USTMENT_BOTTOM
constexpr double kMaxThumbnailScale = 0.08;      // MAX_THUMBNAIL_SCALE
constexpr double kDashMaxHeightRatio = 0.16;
constexpr double kSmallWorkspaceRatio = 0.15;    // SMALL_WORKSPACE_RATIO
constexpr int kWorkspaceMinSpacing = 24;         // WORKSPACE_MIN_SPACING
constexpr int kWorkspaceMaxSpacing = 80;         // WORKSPACE_MAX_SPACING
constexpr double kWorkspaceInactiveScale = 0.94; // WORKSPACE_INACTIVE_SCALE
constexpr int kWindowDndSize = 256;              // WINDOW_DND_SIZE
constexpr BYTE kDraggingWindowOpacity = 215;
constexpr guint kDragScaleMs = 250;              // SCALE_ANIMATION_TIME
constexpr guint kDragSnapBackMs = 250;           // SNAP_BACK_ANIMATION_TIME
constexpr guint kRelayoutMs = 200;               // workspace.js layout transition

// Overview.ANIMATION_TIME: opening EASE_OUT_SINE, closing EASE_OUT_QUAD.
constexpr guint kOpenMs = 250;
constexpr guint kCloseMs = 250;



struct OverviewView;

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

enum class ControlsState {
  HIDDEN = 0,
  WINDOW_PICKER = 1,
  APP_GRID = 2,
};
constexpr double kGridSlideOffsetPx = 48.0;
constexpr guint kSearchFadeMs = 200;
constexpr guint kSwitchMs = 250;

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

constexpr size_t kMaxWallpaperAssetLru = 6;
constexpr size_t kMaxWorkspaceWallpaperSlots = 32;

struct DecodedWallpaperKey {
  std::wstring path;
  FILETIME mtime{};
  uint64_t size = 0;
  int target_w = 0;
  int target_h = 0;
  bool valid = false;

  bool operator== (const DecodedWallpaperKey &o) const {
    return valid == o.valid && path == o.path &&
           mtime.dwLowDateTime == o.mtime.dwLowDateTime &&
           mtime.dwHighDateTime == o.mtime.dwHighDateTime &&
           size == o.size && target_w == o.target_w && target_h == o.target_h;
  }
};

struct WallpaperAsset {
  DecodedWallpaperKey key;
  GdkTexture *full_tex = nullptr;
  GdkTexture *thumb_tex = nullptr;
  cairo_surface_t *full_cairo = nullptr;
  int source_w = 0;  // Unscaled original pixel dimensions (for Center/Tile)
  int source_h = 0;
  uint64_t gpu_surface_id = 0;
  uint64_t last_used_seq = 0;

  ~WallpaperAsset () {
    if (full_cairo != nullptr) {
      cairo_surface_destroy (full_cairo);
      full_cairo = nullptr;
    }
    g_clear_object (&full_tex);
    g_clear_object (&thumb_tex);
  }
};

struct WorkspaceWallpaperKey {
  std::wstring desktop_guid;
  std::wstring monitor_id;

  bool operator== (const WorkspaceWallpaperKey &o) const {
    return desktop_guid == o.desktop_guid && monitor_id == o.monitor_id;
  }
};

struct WorkspaceWallpaperSlot {
  WorkspaceWallpaperKey key;
  winome::ResolvedWallpaper resolved;
  std::shared_ptr<WallpaperAsset> asset;
  uint64_t last_used_seq = 0;
};

uint64_t g_wallpaper_lru_seq = 0;
std::vector<std::shared_ptr<WallpaperAsset>> g_wallpaper_assets;
std::vector<WorkspaceWallpaperSlot> g_workspace_wallpapers;
std::unordered_map<HMONITOR, std::wstring> g_monitor_ids;
std::shared_ptr<WallpaperAsset> g_fallback_wallpaper_asset;
winome::ResolvedWallpaper g_fallback_wallpaper_resolved;

bool g_has_emitted_wp_baseline = false;
std::wstring g_last_emitted_wp_path;
FILETIME g_last_emitted_wp_mtime{};
uint64_t g_last_emitted_wp_size = 0;
uint32_t g_last_emitted_wp_color = 0;
winome::WallpaperKind g_last_emitted_wp_kind = winome::WallpaperKind::SolidColor;

struct WallpaperStatSnap {
  bool exists = false;
  FILETIME mtime{};
  uint64_t size = 0;
  bool operator==(const WallpaperStatSnap &o) const {
    return exists == o.exists &&
           mtime.dwLowDateTime == o.mtime.dwLowDateTime &&
           mtime.dwHighDateTime == o.mtime.dwHighDateTime &&
           size == o.size;
  }
  bool operator!=(const WallpaperStatSnap &o) const { return !(*this == o); }
};

bool g_has_transcoded_stat_baseline = false;
WallpaperStatSnap g_last_transcoded_main_stat{};
WallpaperStatSnap g_last_transcoded_000_stat{};
WallpaperStatSnap g_last_cached_image_stat{};

static WallpaperStatSnap stat_file_snap (const std::wstring &path) {
  WallpaperStatSnap snap{};
  if (path.empty ())
    return snap;
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW (path.c_str (), GetFileExInfoStandard, &fad))
    return snap;
  if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
    return snap;
  snap.exists = true;
  snap.mtime = fad.ftLastWriteTime;
  snap.size = (static_cast<uint64_t> (fad.nFileSizeHigh) << 32) |
              fad.nFileSizeLow;
  return snap;
}

std::string overview_wide_to_utf8 (const std::wstring &w) {
  if (w.empty ())
    return {};
  const int need = WideCharToMultiByte (
      CP_UTF8, 0, w.data (), static_cast<int> (w.size ()), nullptr, 0, nullptr,
      nullptr);
  if (need <= 0)
    return {};
  std::string out (static_cast<size_t> (need), '\0');
  WideCharToMultiByte (CP_UTF8, 0, w.data (), static_cast<int> (w.size ()),
                       out.data (), need, nullptr, nullptr);
  return out;
}

// Shared hover-chrome close button toplevel + unified lightweight DComp L5
// overlay host (#62 Stage 3: consolidates icon, caption, dash label, and remote
// workspace badges into 1 zero-swapchain DirectComposition HWND).
GtkWidget *g_chrome_window = nullptr;
GtkWidget *g_chrome_button = nullptr;
HWND g_chrome_hwnd = nullptr;
HWND g_chrome_target = nullptr;
RECT g_chrome_want = {0, 0, 0, 0};

DCompOverviewChromeHost g_l5_chrome;
HWND g_icon_target = nullptr;
int g_icon_cached_size = 0;

std::string g_caption_text;
std::string g_caption_cached_text;
int g_caption_cached_scale = 0;
int g_caption_cached_max_w = 0;
int g_caption_w_px = 0;
int g_caption_h_px = 0;

OverviewView *g_dash_label_owner_view = nullptr;
std::string g_dash_label_cached_text;
int g_dash_label_cached_scale = 0;
int g_dash_label_cached_max_w = 0;
int g_dash_label_w_px = 0;
int g_dash_label_h_px = 0;

// Floating click-through badge overlay above remote_mini_previews DWM
// thumbnails so "2·1" screen/workspace badges are never occluded (#50).
struct RemoteBadgeOverlayItem {
  double x = 0.0;
  double y = 0.0;
  std::string label;
};
OverviewView *g_thumb_badges_owner_view = nullptr;
std::vector<RemoteBadgeOverlayItem> g_thumb_badges_items;
int g_thumb_badges_scale = 0;
RECT g_thumb_badges_last_rect{};
double g_thumb_badges_opacity = 1.0;

static inline HWND
l5_chrome_hwnd (void)
{
  return g_l5_chrome.hwnd ();
}

// Floating cross-monitor DWM drag ghost HWND so dragging a window from screen 1
// to screen 2 stays smoothly visible across monitor boundaries (#42).
HWND g_drag_ghost_hwnd = nullptr;
HTHUMBNAIL g_drag_ghost_thumb = nullptr;
HWND g_drag_ghost_target = nullptr;
bool g_drag_ghost_visible = false;
RECT g_drag_ghost_last_rect{};
BYTE g_drag_ghost_last_op = 0;
bool g_drag_ghost_class_reg = false;

// Shared runtime timers / drag tracking.
bool g_last_overview_linked = false;
bool g_suppress_ws_change_rebuild = false;
HWND g_ext_drag_hwnd = nullptr;
RECT g_ext_drag_start_rect{};
guint g_dyn_ws_startup_timer = 0;
guint g_dash_resync_timer = 0;
guint g_idle_trim_timer = 0;
guint g_prewarm_timer = 0;
int g_prewarm_step = 0;
constexpr int kOverviewPrewarmMaxStep = 6;
static gboolean overview_prewarm_idle_cb (gpointer user_data);
static void schedule_overview_prewarm_if_needed (guint delay_ms);
guint g_post_hide_workarea_timer = 0;
guint g_app_index_defer_timer = 0;
std::shared_ptr<std::atomic<bool>> g_overview_alive;

static void sync_live_window_watch (bool refresh_if_already_watching = false);
static void populate_deferred_live_stamps_if_needed (void);
static void set_anim_high_res_timer (bool active);
static void sync_anim_high_res_timer (void);
static void stop_live_window_watch (void);
static void refresh_live_window_stamps_if_watching (void);

static inline AnimPolicy
current_overview_anim_policy (void)
{
  const WinomeConfig &cfg = get_config ();
  return AnimPolicy::make (cfg.animations_enabled, cfg.animation_speed_percent);
}

static bool is_uwp_or_shell_focus_window (HWND hwnd);

HWND g_pending_activate_hwnd = nullptr;
guint g_post_hide_activate_verify_timer = 0;
HWND g_post_hide_activate_target = nullptr;
HWND g_post_hide_activate_effective = nullptr;
HWND g_post_hide_activate_fg_snapshot = nullptr;

static void
cancel_post_hide_activate_verify (void)
{
  if (g_post_hide_activate_verify_timer != 0) {
    g_source_remove (g_post_hide_activate_verify_timer);
    g_post_hide_activate_verify_timer = 0;
  }
  g_post_hide_activate_target = nullptr;
  g_post_hide_activate_effective = nullptr;
  g_post_hide_activate_fg_snapshot = nullptr;
}

static HWND
resolve_effective_activate_hwnd (HWND target)
{
  if (target == nullptr || !IsWindow (target))
    return nullptr;
  HWND popup = GetLastActivePopup (target);
  if (popup != nullptr && popup != target && IsWindow (popup) &&
      IsWindowVisible (popup) && IsWindowEnabled (popup)) {
    return popup;
  }
  return target;
}

static std::string
hwnd_process_basename_diag (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return {};
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  if (pid == 0)
    return {};
  HANDLE proc = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (proc == nullptr)
    return {};
  wchar_t path[MAX_PATH] = {};
  DWORD len = MAX_PATH;
  std::string out;
  if (QueryFullProcessImageNameW (proc, 0, path, &len) != 0 && len > 0) {
    std::wstring full (path, len);
    size_t sep = full.find_last_of (L'\\');
    std::wstring base =
        (sep != std::wstring::npos) ? full.substr (sep + 1) : full;
    int u8 = WideCharToMultiByte (CP_UTF8, 0, base.c_str (),
                                  static_cast<int> (base.size ()), nullptr, 0,
                                  nullptr, nullptr);
    if (u8 > 0) {
      out.resize (static_cast<size_t> (u8));
      WideCharToMultiByte (CP_UTF8, 0, base.c_str (),
                           static_cast<int> (base.size ()), &out[0], u8,
                           nullptr, nullptr);
    }
  }
  CloseHandle (proc);
  return out;
}

static bool is_cloaked (HWND hwnd);

// Last-resort foreground transfer used when a (possibly stale) AppContainer
// CoreWindow (Start/Search/etc., class Windows.UI.Core.CoreWindow) keeps the
// foreground and every softer tier was rejected. Diagnostics showed fg stuck on
// such a window so that every Overview window switch failed to activate the
// chosen window. Zeroes the foreground lock timeout WITHOUT broadcasting
// WM_SETTINGCHANGE (SPIF_SENDCHANGE caused DWM/wallpaper64/GTK stalls & black
// flashes), dislodges hidden/cloaked CoreWindows, and re-issues activation.
static void
force_foreground_last_resort (HWND effective, bool allow_topmost_flip = true)
{
  if (effective == nullptr || !IsWindow (effective))
    return;
  HWND fg = GetForegroundWindow ();
  if (fg == effective)
    return;

  // Never pass SPIF_SENDCHANGE here: broadcasting WM_SETTINGCHANGE mid-Overview
  // synchronously stalls DWM / wallpaper engines / GTK4 and flashes black.
  DWORD old_timeout = 0;
  const bool have_old = SystemParametersInfoW (
                            SPI_GETFOREGROUNDLOCKTIMEOUT, 0, &old_timeout, 0) != FALSE;
  if (have_old && old_timeout != 0) {
    SystemParametersInfoW (SPI_SETFOREGROUNDLOCKTIMEOUT, 0, (PVOID) 0, 0);
  }

  // If foreground is a stale hidden/cloaked UWP CoreWindow (e.g. Shell/Start
  // flyout), send a single bypassed Escape pulse to ask the UWP host to yield
  // foreground before attempting Win32 transfer.
  if (fg != nullptr && is_uwp_or_shell_focus_window (fg) &&
      (!IsWindowVisible (fg) || is_cloaked (fg))) {
    send_synthetic_escape_bypassing_hook ();
  }

  DWORD cur_tid = GetCurrentThreadId ();
  DWORD fg_tid = 0;
  bool attached_fg = false;
  if (fg != nullptr && IsWindow (fg) && !IsHungAppWindow (fg)) {
    fg_tid = GetWindowThreadProcessId (fg, nullptr);
    if (fg_tid != 0 && fg_tid != cur_tid)
      attached_fg = AttachThreadInput (cur_tid, fg_tid, TRUE) != FALSE;
  }
  DWORD tgt_tid = GetWindowThreadProcessId (effective, nullptr);
  bool attached_tgt = false;
  if (tgt_tid != 0 && tgt_tid != cur_tid && tgt_tid != fg_tid &&
      !IsHungAppWindow (effective))
    attached_tgt = AttachThreadInput (cur_tid, tgt_tid, TRUE) != FALSE;

  AllowSetForegroundWindow (ASFW_ANY);
  if (IsIconic (effective))
    ShowWindow (effective, SW_RESTORE);
  BringWindowToTop (effective);
  SetForegroundWindow (effective);
  if (GetForegroundWindow () != effective) {
    SwitchToThisWindow (effective, TRUE);
    SetForegroundWindow (effective);
  }
  if (GetForegroundWindow () != effective && allow_topmost_flip) {
    // Topmost flip forces the z-order/activation path to re-evaluate (only
    // safe when Overview is no longer covering the screen or effective itself
    // is already topmost).
    const bool was_topmost =
        (GetWindowLongPtrW (effective, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    UINT f = SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER;
    SetWindowPos (effective, HWND_TOPMOST, 0, 0, 0, 0, f);
    if (!was_topmost)
      SetWindowPos (effective, HWND_NOTOPMOST, 0, 0, 0, 0, f);
    SetForegroundWindow (effective);
    SetActiveWindow (effective);
  }

  if (attached_tgt)
    AttachThreadInput (cur_tid, tgt_tid, FALSE);
  if (attached_fg)
    AttachThreadInput (cur_tid, fg_tid, FALSE);
  if (have_old && old_timeout != 0) {
    SystemParametersInfoW (SPI_SETFOREGROUNDLOCKTIMEOUT, 0,
                           (PVOID) (UINT_PTR) old_timeout, 0);
  }
}

// Robustly restore, raise, and transfer Win32 foreground focus to an external
// target window (handling modal popups, non-foreground process lock, UWP /
// AppContainer windows, and multi-monitor focus transitions without ever
// blocking on hung or fullscreen processes).
static bool
activate_target_window_robust (HWND target, bool suppress_dwm_transition,
                               HWND *out_effective = nullptr,
                               bool *out_disabled_dwm_anim = nullptr,
                               bool allow_topmost_flip = true)
{
  if (out_effective != nullptr)
    *out_effective = nullptr;
  if (out_disabled_dwm_anim != nullptr)
    *out_disabled_dwm_anim = false;
  if (target == nullptr || !IsWindow (target))
    return false;

  const bool was_iconic = (IsIconic (target) != FALSE);
  bool disabled_dwm_anim = false;
  if (was_iconic && suppress_dwm_transition) {
    BOOL force_disable = TRUE;
    disabled_dwm_anim = SUCCEEDED (DwmSetWindowAttribute (
        target, DWMWA_TRANSITIONS_FORCEDISABLED, &force_disable,
        sizeof (force_disable)));
    if (out_disabled_dwm_anim != nullptr)
      *out_disabled_dwm_anim = disabled_dwm_anim;
  }
  if (was_iconic) {
    if (IsHungAppWindow (target))
      ShowWindowAsync (target, SW_RESTORE);
    else
      ShowWindow (target, SW_RESTORE);
  }

  HWND effective = resolve_effective_activate_hwnd (target);
  if (out_effective != nullptr)
    *out_effective = effective;

  if ((GetWindowLongPtrW (target, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
    UINT swp_flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                     SWP_NOOWNERZORDER;
    if (IsHungAppWindow (target))
      swp_flags |= SWP_ASYNCWINDOWPOS;
    SetWindowPos (target, HWND_TOP, 0, 0, 0, 0, swp_flags);
  }
  if (effective != target &&
      (GetWindowLongPtrW (effective, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
    UINT swp_flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                     SWP_NOOWNERZORDER;
    if (IsHungAppWindow (effective))
      swp_flags |= SWP_ASYNCWINDOWPOS;
    SetWindowPos (effective, HWND_TOP, 0, 0, 0, 0, swp_flags);
  }

  auto is_activated = [&] () -> bool {
    HWND fg = GetForegroundWindow ();
    return fg != nullptr && (fg == effective || fg == target);
  };

  if (!is_activated ()) {
    // Tier 1: Direct foreground transfer (succeeds when winome owns FG lock).
    AllowSetForegroundWindow (ASFW_ANY);
    SetForegroundWindow (effective);
  }
  if (!is_activated ()) {
    // Tier 2: Zero-block synthetic VK=0xFF foreground lock release.
    INPUT unlock_pair[2] = {};
    unlock_pair[0].type = INPUT_KEYBOARD;
    unlock_pair[0].ki.wVk = 0xFF;
    unlock_pair[0].ki.dwExtraInfo = 0x574E4F31;
    unlock_pair[1].type = INPUT_KEYBOARD;
    unlock_pair[1].ki.wVk = 0xFF;
    unlock_pair[1].ki.dwExtraInfo = 0x574E4F31;
    unlock_pair[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput (2, unlock_pair, sizeof (INPUT));
    AllowSetForegroundWindow (ASFW_ANY);
    BringWindowToTop (effective);
    SetForegroundWindow (effective);
  }
  if (!is_activated ()) {
    // Tier 3: Safe AttachThreadInput against responsive non-UWP/non-fullscreen
    // foreground thread.
    HWND fg = GetForegroundWindow ();
    if (fg != nullptr && IsWindow (fg) && !IsHungAppWindow (fg) &&
        !is_uwp_or_shell_focus_window (fg) &&
        !winome::is_fullscreen_target_window (fg)) {
      DWORD fg_tid = GetWindowThreadProcessId (fg, nullptr);
      DWORD cur_tid = GetCurrentThreadId ();
      if (fg_tid != 0 && fg_tid != cur_tid &&
          AttachThreadInput (cur_tid, fg_tid, TRUE)) {
        BringWindowToTop (effective);
        SetForegroundWindow (effective);
        AttachThreadInput (cur_tid, fg_tid, FALSE);
      }
    }
  }
  if (!is_activated ()) {
    // Tier 4: SwitchToThisWindow (Win32 Alt+Tab path, also handles UWP/tray/
    // elevated transitions where SetForegroundWindow is throttled).
    SwitchToThisWindow (effective, TRUE);
    if (!is_activated ()) {
      AllowSetForegroundWindow (ASFW_ANY);
      SetForegroundWindow (effective);
    }
  }
  if (!is_activated () &&
      is_uwp_or_shell_focus_window (GetForegroundWindow ())) {
    // Tier 5: Synthetic VK_MENU pulse to release AppContainer / CoreWindow lock.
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
    BringWindowToTop (effective);
    SetForegroundWindow (effective);
  }
  if (!is_activated ()) {
    // Tier 6: foreground lock override (stale CoreWindow holding foreground).
    force_foreground_last_resort (effective, allow_topmost_flip);
  }

  return is_activated ();
}

static gboolean
post_hide_activate_verify_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_post_hide_activate_verify_timer = 0;
  HWND target = g_post_hide_activate_target;
  HWND effective = g_post_hide_activate_effective;
  HWND fg_snapshot = g_post_hide_activate_fg_snapshot;
  g_post_hide_activate_target = nullptr;
  g_post_hide_activate_effective = nullptr;
  g_post_hide_activate_fg_snapshot = nullptr;

  if (overview_active () || target == nullptr || !IsWindow (target))
    return G_SOURCE_REMOVE;

  HWND cur_fg = GetForegroundWindow ();
  if (cur_fg == target || (effective != nullptr && cur_fg == effective))
    return G_SOURCE_REMOVE;

  // Only retry if foreground did not move to a brand-new user-chosen window
  // after Overview hid (still stuck on the pre-switch window, null, or our own
  // process).
  DWORD cur_pid = 0;
  if (cur_fg != nullptr)
    GetWindowThreadProcessId (cur_fg, &cur_pid);
  if (cur_fg == fg_snapshot || cur_fg == nullptr ||
      cur_pid == GetCurrentProcessId ()) {
    const bool ok = activate_target_window_robust (target, false);
    g_print ("[ov-activate] post-hide retry target=%p ok=%d fg=%p\n",
             static_cast<void *> (target), ok ? 1 : 0,
             static_cast<void *> (GetForegroundWindow ()));
  }
  return G_SOURCE_REMOVE;
}

static void
schedule_post_hide_activate_verify (HWND target, HWND effective)
{
  cancel_post_hide_activate_verify ();
  if (target == nullptr || !IsWindow (target))
    return;
  g_post_hide_activate_target = target;
  g_post_hide_activate_effective = effective;
  g_post_hide_activate_fg_snapshot = GetForegroundWindow ();
  g_post_hide_activate_verify_timer =
      g_timeout_add (65, post_hide_activate_verify_cb, nullptr);
}

static void
restore_and_focus_target_hwnd (HWND target, bool suppress_dwm_transition)
{
  if (target == nullptr || !IsWindow (target))
    return;
  winome::prehide_panel_for_fullscreen_target (target);
  bool disabled_dwm_anim = false;
  HWND effective = nullptr;
  const bool ok = activate_target_window_robust (
      target, suppress_dwm_transition, &effective, &disabled_dwm_anim);
  if (disabled_dwm_anim && IsWindow (target)) {
    BOOL restore_anim = FALSE;
    DwmSetWindowAttribute (target, DWMWA_TRANSITIONS_FORCEDISABLED,
                           &restore_anim, sizeof (restore_anim));
  }
  if (!ok)
    schedule_post_hide_activate_verify (target, effective);
}

static HWND
take_pending_activate_for_monitor (HMONITOR monitor, bool force_all)
{
  HWND target = g_pending_activate_hwnd;
  if (target == nullptr)
    return nullptr;
  if (!IsWindow (target)) {
    g_pending_activate_hwnd = nullptr;
    return nullptr;
  }
  if (!force_all && monitor != nullptr &&
      MonitorFromWindow (target, MONITOR_DEFAULTTONEAREST) != monitor) {
    return nullptr;
  }
  g_pending_activate_hwnd = nullptr;
  return target;
}

struct SlotEntry {
  RECT canonical_start{};
  RECT start{};
  RECT canonical_picker_rect{};
  RECT picker_rect{};
  RECT canonical_grid_rect{};
  RECT grid_rect{};
  RECT rect{};
  RECT anim_from{};
  RECT anim_to{};
  RECT current{};
  HWND target = nullptr;
  HTHUMBNAIL thumb = nullptr;
  int desktop_index = 0;
  int z_order = 0;
  bool minimized = false;
  bool minimized_any = false;
  BYTE grid_opacity = 255;
  BYTE anim_from_opacity = 255;
  BYTE anim_to_opacity = 255;
  BYTE current_opacity = 255;
  double current_scale = 1.0;
  bool thumb_applied = false;
  bool last_visible = false;
  RECT base_source_rect{};
  bool has_source_rect = false;
  RECT last_dest{};
  RECT last_src{};
  bool last_has_src = false;
  RECT pending_rect{};
  BYTE pending_opacity = 255;
  bool has_pending_dwm = false;
  RECT drag_ws_from{};
  RECT drag_ws_to{};
};

struct MiniSlot {
  HTHUMBNAIL thumb = nullptr;
  RECT rect{};
  SIZE src_size{0, 0};
  bool has_src_size = false;
  RECT base_src_rect{};
  bool has_base_src = false;
  RECT last_dest{};
  RECT last_src{};
  bool last_visible = false;
  bool last_has_src = false;
  BYTE last_opacity = 0;
  bool props_applied = false;
  bool is_live_wp_pill = false;
  int desktop_index = -1;
};

struct Animation {
  guint source = 0;
  bool started = false;
  ControlsState from_state = ControlsState::HIDDEN;
  ControlsState to_state = ControlsState::HIDDEN;
  gint64 start_us = 0;
  guint duration_ms = 0;
  RECT bg_from{};
  RECT bg_to{};
  double radius_from = 0.0;
  double radius_to = 0.0;
  double thumbs_from = 0.0;
  double thumbs_to = 0.0;
  double thumbs_scale_from = 1.0;
  double thumbs_scale_to = 1.0;
  double thumbs_ty_from = 0.0;
  double thumbs_ty_to = 0.0;
  double grid_opacity_from = 0.0;
  double grid_opacity_to = 0.0;
  double grid_slide_from = 0.0;
  double grid_slide_to = 0.0;
  bool use_spring = false;
  double spring_from_p = 0.0;
  double spring_to_p = 0.0;
  double spring_cur_p = 0.0;
  winome::CriticallyDampedSpring spring;
};

struct ScaleAnim {
  int index;
  double from, to;
  gint64 start_us;
};

static bool
is_valid_monitor (HMONITOR mon)
{
  if (mon == nullptr)
    return false;
  MONITORINFO mi {};
  mi.cbSize = sizeof (mi);
  return GetMonitorInfoW (mon, &mi) != FALSE;
}

static void
set_hwnd_cloaked (HWND hwnd, bool cloak)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  BOOL val = cloak ? TRUE : FALSE;
  DwmSetWindowAttribute (hwnd, DWMWA_CLOAK, &val, sizeof (val));
}

static bool
is_any_panel_hwnd (HWND h)
{
  return h != nullptr &&
         (h == g_panel_hwnd || monitor_manager_is_panel_hwnd (h) ||
          winome_shell_panel_is_mirror_hwnd (h));
}

// Forward declarations for cross-view / shared helpers.
static bool is_any_overview_view_hwnd (HWND h);
static OverviewView *active_chrome_or_focused_view (void);
static bool view_can_auto_focus_search (OverviewView *v);
static HWND view_hwnd (OverviewView *v);
static HWND view_panel_hwnd (OverviewView *v);
static OverviewView *find_any_open_view (OverviewView *exclude = nullptr);
static HWND find_owned_overview_popup_hwnd (void);
static bool any_open_view_busy_for_live_refresh (void);
static void restack_locked (void);
static void dump_zorder (OverviewView *v, const char *tag);
static void ensure_overview_subclass (HWND hwnd, OverviewView *view);
static void unsubclass_overview_hwnd (OverviewView *view);
static void sync_raw_hid_touch_registration (void);
static void invoke_native_touch_keyboard_best_effort (void);
static gint64 g_last_touch_input_us = 0;
static gint64 g_suppress_native_taskview_until_us = 0;
static gint64 g_suppress_native_edge_until_us = 0;
static gint64 g_last_taskview_esc_us = 0;
static guint g_taskview_suppress_timer = 0;
static guint g_touch_lift_suppress_idle = 0;
static bool g_touch_lift_need_taskview_dismiss = false;
static HWND g_overview_cloaked_taskview_hwnd = nullptr;
static HWND g_overview_cloaked_edge_hwnd = nullptr;
static bool is_native_task_view_hwnd (HWND hwnd);
static bool is_native_edge_popup_hwnd (HWND hwnd);
static void dismiss_native_task_view_if_visible (void);
static void dismiss_native_edge_popups_if_visible (void);
static void arm_native_taskview_suppression (gint64 duration_ms);
static void arm_native_edge_popup_suppression (gint64 duration_ms);
static void chrome_hide (void);
static void icon_hide (void);
static void caption_hide (void);
static void dash_label_hide (void);
static void dash_label_show_for_view (OverviewView *v, const char *text,
                                      double root_cx, double root_tile_top);
static void thumb_badges_hide (void);
static void thumb_badges_update_for_view (OverviewView *v, double expand);
static void drag_ghost_hide (void);
static bool drag_ghost_update (HWND target_hwnd, const RECT &screen_rect,
                               BYTE opacity, const RECT *source_rect,
                               bool has_source_rect);
static void drag_ghost_shutdown (void);
static void overlay_hide_all (void);
static void chrome_show_at (OverviewView *v, const RECT &preview_rect);
static void icon_show_at (OverviewView *v, const RECT &preview_rect, HWND target);
static void caption_show_at (OverviewView *v, const RECT &preview_rect);
static void chrome_keep_hover_alive (void);
static void chrome_schedule_hover_idle_hide (void);
static void set_external_drop_highlight_all (POINT screen_pt, OverviewView *exclude);
static void clear_external_drop_highlight_all (OverviewView *exclude = nullptr);
static bool hit_test_any_open_view (POINT screen_pt, OverviewView *exclude,
                                    HMONITOR *out_mon, int *out_ws,
                                    bool *out_create_new);
static void refresh_other_views_dash (OverviewView *exclude);
static void sync_sibling_views_workspace_switch (OverviewView *origin, int target,
                                                 int known_desktop_count);
static bool has_multiple_open_views (void);
static void schedule_dash_resync (guint delay_ms = 120);
static void cancel_post_hide_workarea (void);
static void schedule_post_hide_workarea (guint delay_ms);
static gboolean overview_idle_trim_cb (gpointer user_data);
static void on_live_wallpaper_frame (GdkTexture *full_tex, GdkTexture *thumb_tex,
                                     void *user_data);
static void on_live_wallpaper_gpu_handle (HANDLE local_handle, int width,
                                          int height, uint64_t seq,
                                          void *user_data);
static void on_overview_desktop_changed_global (HMONITOR monitor, int count,
                                                int active_index, void *user_data);
static void on_overview_config_changed_global (void *user_data);
static void schedule_dynamic_workspaces_check (guint delay_ms = 250);
static bool is_external_foreground_target (HWND fg);
static void mark_ws_switch_settled_for_live_watch (void);
static void sync_live_window_stamps_after_rebuild (void);

// --- helpers -----------------------------------------------------------------

double
ease_out_quad (double t)
{
  return 1.0 - (1.0 - t) * (1.0 - t);
}

double
ease_out_sine (double t)
{
  return std::sin (t * G_PI / 2.0);
}

// Clutter.AnimationMode.EASE_OUT_CUBIC (workspace switch scroll).
double
ease_out_cubic (double t)
{
  double u = 1.0 - t;
  return 1.0 - u * u * u;
}

// Horizontal slide of a physical-px rect.
RECT
translate_rect_x (const RECT &r, LONG dx)
{
  RECT out = r;
  out.left += dx;
  out.right += dx;
  return out;
}

RECT
lerp_rect (const RECT &a, const RECT &b, double t)
{
  // Interpolate center + dimensions with round-to-nearest instead of truncating
  // independent left/right/top/bottom edges so thumbnail width/height evolve
  // monotonically without +/-1px breathing shimmer on the DWM sampler.
  const double acx = (static_cast<double> (a.left) + a.right) * 0.5;
  const double acy = (static_cast<double> (a.top) + a.bottom) * 0.5;
  const double bcx = (static_cast<double> (b.left) + b.right) * 0.5;
  const double bcy = (static_cast<double> (b.top) + b.bottom) * 0.5;
  const double aw = static_cast<double> (a.right - a.left);
  const double ah = static_cast<double> (a.bottom - a.top);
  const double bw = static_cast<double> (b.right - b.left);
  const double bh = static_cast<double> (b.bottom - b.top);
  const double cx = acx + (bcx - acx) * t;
  const double cy = acy + (bcy - acy) * t;
  const LONG w = std::max<LONG> (0, static_cast<LONG> (std::lround (aw + (bw - aw) * t)));
  const LONG h = std::max<LONG> (0, static_cast<LONG> (std::lround (ah + (bh - ah) * t)));
  const LONG left = static_cast<LONG> (std::lround (cx - static_cast<double> (w) * 0.5));
  const LONG top = static_cast<LONG> (std::lround (cy - static_cast<double> (h) * 0.5));
  return RECT{left, top, left + w, top + h};
}

// windowPreview.js showOverlay: uniform scale around the center so the
// preview grows by WINDOW_ACTIVE_SIZE_INC on each side of its larger side.
double
slot_hover_target_scale (const RECT &r, int scale_factor)
{
  double w = r.right - r.left;
  double h = r.bottom - r.top;
  double orig = std::max (w, h);
  if (orig <= 0)
    return 1.0;
  return (orig + kWindowActiveSizeInc * 2.0 * scale_factor) / orig;
}

RECT
scale_rect_around_center (const RECT &r, double s)
{
  double cx = (r.left + r.right) / 2.0;
  double cy = (r.top + r.bottom) / 2.0;
  double w = (r.right - r.left) * s;
  double h = (r.bottom - r.top) * s;
  RECT out;
  out.left = (LONG)(cx - w / 2.0);
  out.top = (LONG)(cy - h / 2.0);
  out.right = (LONG)(cx + w / 2.0);
  out.bottom = (LONG)(cy + h / 2.0);
  return out;
}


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
wide_to_utf8 (const wchar_t *ws)
{
  if (ws == nullptr || ws[0] == L'\0')
    return {};
  int n = WideCharToMultiByte (CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
  std::string out (n > 0 ? n - 1 : 0, '\0');
  if (n > 0)
    WideCharToMultiByte (CP_UTF8, 0, ws, -1, out.data (), n, nullptr, nullptr);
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

// --- window enumeration (alt-tab eligible, DWM visible bounds) ---------------

bool
is_our_process (HWND hwnd)
{
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  return pid == GetCurrentProcessId ();
}

bool
is_alt_tab_window (HWND hwnd)
{
  const bool sw_hidden = winome::ws::is_software_hidden (hwnd);
  if (!IsWindowVisible (hwnd) && !sw_hidden)
    return false;

  if (!sw_hidden) {
    HWND try_ = GetAncestor (hwnd, GA_ROOTOWNER);
    HWND walk = nullptr;
    while (try_ != walk) {
      walk = try_;
      try_ = GetLastActivePopup (walk);
      if (IsWindowVisible (try_))
        break;
    }
    if (walk != hwnd)
      return false;
  }

  if (GetWindowLong (hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)
    return false;

  return true;
}

DWORD
window_cloaked_flags (HWND hwnd)
{
  DWORD cloaked = 0;
  DwmGetWindowAttribute (hwnd, DWMWA_CLOAKED, &cloaked, sizeof (cloaked));
  return cloaked;
}

bool
is_cloaked (HWND hwnd)
{
  return window_cloaked_flags (hwnd) != 0;
}

// The visible frame bounds (no invisible DWM resize borders); the restored
// placement for minimized windows. Matches MetaWindow's frame rect usage in
// workspace.js bounding boxes.
RECT
window_rect (HWND hwnd)
{
  RECT r = {0, 0, 0, 0};
  if (IsIconic (hwnd)) {
    WINDOWPLACEMENT wp {};
    wp.length = sizeof (wp);
    if (GetWindowPlacement (hwnd, &wp)) {
      HMONITOR mon = MonitorFromWindow (hwnd, MONITOR_DEFAULTTONEAREST);
      MONITORINFO mi {};
      mi.cbSize = sizeof (mi);
      if (mon != nullptr && GetMonitorInfoW (mon, &mi)) {
        return compute_restored_window_rect (wp.rcNormalPosition, wp.flags,
                                             mi.rcMonitor, mi.rcWork);
      }
      return wp.rcNormalPosition;
    }
  }

  if (SUCCEEDED (DwmGetWindowAttribute (hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                        &r, sizeof (r))))
    return r;

  GetWindowRect (hwnd, &r);
  return r;
}

struct EnumContext {
  HMONITOR monitor;
  RECT monitor_rect;
  std::vector<OvWindowInfo> *windows;
  // Desktop-aware filtering (virtual-desktop.cpp). When the virtual desktop
  // API is reachable, membership replaces the cloak filter: a window belongs
  // in the picker when it is on the CURRENT desktop — this shows suspended
  // (cloaked) apps on the active desktop exactly like Meta's workspace
  // windows, and pinned windows too.
  bool vd_filter = false;
  // Include cloaked windows (every desktop): used for the thumbnail
  // mini-previews, which bucket windows by their desktop GUID afterwards.
  bool include_cloaked = false;
  bool use_blacklist = true;
  bool filter_monitor = true;
};

static HMONITOR
resolve_window_monitor_for_overview (HWND hwnd, const RECT &r)
{
  // In Independent mode, trust the workspace model's authoritative monitor
  // (critical during the 800ms SWP_ASYNCWINDOWPOS cross-monitor transfer grace
  // window so fullscreen windows never vanish from Overview, #56).
  if (HMONITOR model_mon = ws::window_model_monitor (hwnd))
    return model_mon;
  return MonitorFromRect (&r, MONITOR_DEFAULTTONEAREST);
}

static bool
rects_intersect_nonempty (const RECT &a, const RECT &b)
{
  return a.left < b.right && a.right > b.left && a.top < b.bottom &&
         a.bottom > b.top;
}

static void
project_midflight_rect_onto_monitor (RECT *r, const RECT &mon_rect)
{
  if (r == nullptr || rects_intersect_nonempty (*r, mon_rect))
    return;
  const int mw = std::max<int> (mon_rect.right - mon_rect.left, 100);
  const int mh = std::max<int> (mon_rect.bottom - mon_rect.top, 100);
  const int w = std::min<int> (std::max<int> (r->right - r->left, 160), mw);
  const int h = std::min<int> (std::max<int> (r->bottom - r->top, 120), mh);
  const int x = mon_rect.left + (mw - w) / 2;
  const int y = mon_rect.top + (mh - h) / 2;
  *r = RECT{x, y, x + w, y + h};
}

BOOL CALLBACK
collect_windows (HWND hwnd, LPARAM lparam)
{
  EnumContext *ctx = reinterpret_cast<EnumContext *> (lparam);

  if (is_our_process (hwnd) || !is_alt_tab_window (hwnd))
    return TRUE;

  if (is_overview_default_blacklisted_hwnd (hwnd, ctx->use_blacklist))
    return TRUE;

  const DWORD cloaked = window_cloaked_flags (hwnd);
  // App-cloaked (DWM_CLOAKED_APP = 0x1, e.g. suspended/pre-launched UWP) and
  // inherited-cloaked (0x4) windows are never real user windows on any desktop.
  if ((cloaked & (0x1u | 0x4u)) != 0)
    return TRUE;

  if (ctx->vd_filter) {
    if (!ws::window_on_active_workspace (hwnd, ctx->monitor) || cloaked != 0)
      return TRUE;
  } else if (!ctx->include_cloaked) {
    if (cloaked != 0 && !ws::is_window_in_move_grace (hwnd))
      return TRUE;
  }

  RECT r = window_rect (hwnd);
  if (r.right - r.left <= 0 || r.bottom - r.top <= 0)
    return TRUE;

  if (ctx->filter_monitor) {
    if (resolve_window_monitor_for_overview (hwnd, r) != ctx->monitor)
      return TRUE;
    project_midflight_rect_onto_monitor (&r, ctx->monitor_rect);
  }

  OffsetRect (&r, -ctx->monitor_rect.left, -ctx->monitor_rect.top);
  ctx->windows->push_back (OvWindowInfo{hwnd, r});
  return TRUE;
}



// --- workspace background widget ----------------------------------------------

typedef struct {
  GtkWidget parent_instance;
  OverviewView *owner;
} WinomeWorkspaceBg;

typedef struct {
  GtkWidgetClass parent_class;
} WinomeWorkspaceBgClass;

#define WINOME_WORKSPACE_BG(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST ((obj), winome_workspace_bg_get_type (), \
                               WinomeWorkspaceBg))

G_DEFINE_TYPE (WinomeWorkspaceBg, winome_workspace_bg, GTK_TYPE_WIDGET)

static void winome_workspace_bg_snapshot_impl (WinomeWorkspaceBg *self,
                                               GtkWidget *widget,
                                               GtkSnapshot *snapshot);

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

// --- clipped App Grid ControlsManager container ------------------------------

typedef struct {
  GtkWidget parent_instance;
  OverviewView *owner;
  GtkWidget *child;
  int target_w;
  int target_h;
  double ui_scale;
  float slide_y;
  float transition_opacity;
  bool transition_active;
  GdkTexture *transition_tex;
  cairo_surface_t *transition_cairo;
  GdkTexture *cached_page0_tex;
  cairo_surface_t *cached_page0_cairo;
  uint64_t cached_page0_version;
  uint64_t cached_page0_upload_gen;
  int cached_page0_w;
  int cached_page0_h;
  int cached_page0_scale;
  double cached_page0_ui_scale;
  guint capture_idle_source;
} WinomeAppGridClip;

typedef struct {
  GtkWidgetClass parent_class;
} WinomeAppGridClipClass;

#define WINOME_APP_GRID_CLIP(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST ((obj), winome_app_grid_clip_get_type (), \
                               WinomeAppGridClip))

G_DEFINE_TYPE (WinomeAppGridClip, winome_app_grid_clip, GTK_TYPE_WIDGET)

static bool app_grid_clip_can_capture (OverviewView *owner);
static bool app_grid_clip_owner_unobstructed (OverviewView *owner);
static void app_grid_clip_on_page0_captured (OverviewView *owner);

static void
winome_app_grid_clip_measure (GtkWidget *widget, GtkOrientation orientation,
                              int for_size, int *minimum, int *natural,
                              int *minimum_baseline, int *natural_baseline)
{
  (void)for_size;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (widget);
  int sz = (orientation == GTK_ORIENTATION_HORIZONTAL) ? self->target_w
                                                       : self->target_h;
  if (sz > 0) {
    *minimum = sz;
    *natural = sz;
  } else if (self->child != nullptr && gtk_widget_should_layout (self->child)) {
    gtk_widget_measure (self->child, orientation, for_size, minimum, natural,
                        nullptr, nullptr);
  } else {
    *minimum = 0;
    *natural = 0;
  }
  *minimum_baseline = -1;
  *natural_baseline = -1;
}

static void
winome_app_grid_clip_size_allocate (GtkWidget *widget, int width, int height,
                                    int baseline)
{
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (widget);
  if (self->child == nullptr || !gtk_widget_should_layout (self->child))
    return;
  // Keep child allocation static at (0,0) and apply slide_y purely inside
  // snapshot so 250ms transitions never trigger recursive layout/allocate passes.
  const double s = self->ui_scale;
  if (std::fabs (s - 1.0) < 0.005) {
    gtk_widget_allocate (self->child, width, height, baseline, nullptr);
    return;
  }
  const int cw = std::max (1, static_cast<int> (std::lround (width / s)));
  const int ch = std::max (1, static_cast<int> (std::lround (height / s)));
  GskTransform *xform =
      gsk_transform_scale (nullptr, static_cast<float> (s),
                           static_cast<float> (s));
  gtk_widget_allocate (self->child, cw, ch, -1, xform);
}

static void
winome_app_grid_clip_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (widget);
  const int w = gtk_widget_get_width (widget);
  const int h = gtk_widget_get_height (widget);
  if (w <= 0 || h <= 0)
    return;

  if (!self->transition_active) {
    if (self->child == nullptr || !gtk_widget_get_visible (self->child))
      return;
    if (std::abs (self->slide_y) > 0.5f) {
      graphene_rect_t clip_rect =
          GRAPHENE_RECT_INIT (0.0f, 0.0f, (float)w, (float)h);
      gtk_snapshot_push_clip (snapshot, &clip_rect);
      graphene_point_t pt = GRAPHENE_POINT_INIT (0.0f, self->slide_y);
      gtk_snapshot_save (snapshot);
      gtk_snapshot_translate (snapshot, &pt);
      gtk_widget_snapshot_child (widget, self->child, snapshot);
      gtk_snapshot_restore (snapshot);
      gtk_snapshot_pop (snapshot);
    } else {
      gtk_widget_snapshot_child (widget, self->child, snapshot);
    }
    return;
  }

  const float alpha = std::clamp (self->transition_opacity, 0.0f, 1.0f);
  if (alpha <= 0.004f)
    return;

  // Fast path: slide & fade a pre-cached GPU texture quad without touching the
  // live App Grid widget tree (zero re-entrant gsk_renderer_render_texture
  // stalls inside snapshot(), zero per-frame layout/FBO overhead).
  graphene_rect_t clip_rect =
      GRAPHENE_RECT_INIT (0.0f, 0.0f, (float)w, (float)h);
  gtk_snapshot_push_clip (snapshot, &clip_rect);
  if (self->transition_cairo != nullptr) {
    // Zero-copy Cairo fast path: paint the pre-rendered page-0 image surface
    // directly with cairo_paint_with_alpha() at integer-snapped Y so Pixman
    // stays on its fast SSE2 scanline blitter instead of fractional fetch.
    cairo_t *cr = gtk_snapshot_append_cairo (snapshot, &clip_rect);
    cairo_set_source_surface (cr, self->transition_cairo, 0.0,
                              std::round (self->slide_y));
    cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_FAST);
    if (alpha < 0.996f)
      cairo_paint_with_alpha (cr, alpha);
    else
      cairo_paint (cr);
    cairo_destroy (cr);
  } else if (self->transition_tex != nullptr) {
    if (alpha < 0.996f)
      gtk_snapshot_push_opacity (snapshot, alpha);
    graphene_rect_t dst =
        GRAPHENE_RECT_INIT (0.0f, self->slide_y, (float)w, (float)h);
    gtk_snapshot_append_scaled_texture (snapshot, self->transition_tex,
                                        GSK_SCALING_FILTER_LINEAR, &dst);
    if (alpha < 0.996f)
      gtk_snapshot_pop (snapshot);
  } else if (self->child != nullptr && gtk_widget_get_visible (self->child)) {
    // Cold fallback (first open before page-0 cache exists, or non-page-0):
    // slide the live child directly without wrapping it in a full-screen
    // GskOpacityNode offscreen FBO (which stalls integrated GPUs 100-180ms).
    graphene_point_t pt = GRAPHENE_POINT_INIT (0.0f, self->slide_y);
    gtk_snapshot_save (snapshot);
    gtk_snapshot_translate (snapshot, &pt);
    gtk_widget_snapshot_child (widget, self->child, snapshot);
    gtk_snapshot_restore (snapshot);
  }
  gtk_snapshot_pop (snapshot);
}

static void
app_grid_clip_cancel_capture (WinomeAppGridClip *self)
{
  if (self != nullptr && self->capture_idle_source != 0) {
    g_source_remove (self->capture_idle_source);
    self->capture_idle_source = 0;
  }
}

static void
winome_app_grid_clip_dispose (GObject *object)
{
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (object);
  self->owner = nullptr;
  app_grid_clip_cancel_capture (self);
  g_clear_object (&self->transition_tex);
  g_clear_pointer (&self->transition_cairo, cairo_surface_destroy);
  g_clear_object (&self->cached_page0_tex);
  g_clear_pointer (&self->cached_page0_cairo, cairo_surface_destroy);
  g_clear_pointer (&self->child, gtk_widget_unparent);
  G_OBJECT_CLASS (winome_app_grid_clip_parent_class)->dispose (object);
}

static void
winome_app_grid_clip_class_init (WinomeAppGridClipClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = winome_app_grid_clip_dispose;
  GtkWidgetClass *wclass = GTK_WIDGET_CLASS (klass);
  wclass->measure = winome_app_grid_clip_measure;
  wclass->size_allocate = winome_app_grid_clip_size_allocate;
  wclass->snapshot = winome_app_grid_clip_snapshot;
}

static void
winome_app_grid_clip_init (WinomeAppGridClip *self)
{
  self->owner = nullptr;
  self->child = nullptr;
  self->target_w = 0;
  self->target_h = 0;
  self->ui_scale = 1.0;
  self->slide_y = 0.0f;
  self->transition_opacity = 1.0f;
  self->transition_active = false;
  self->transition_tex = nullptr;
  self->transition_cairo = nullptr;
  self->cached_page0_tex = nullptr;
  self->cached_page0_cairo = nullptr;
  self->cached_page0_version = 0;
  self->cached_page0_upload_gen = 0;
  self->cached_page0_w = 0;
  self->cached_page0_h = 0;
  self->cached_page0_scale = 0;
  self->cached_page0_ui_scale = 1.0;
  self->capture_idle_source = 0;
  gtk_widget_set_overflow (GTK_WIDGET (self), GTK_OVERFLOW_HIDDEN);
}

static GtkWidget *
app_grid_clip_new (GtkWidget *child, OverviewView *owner)
{
  auto *clip = static_cast<WinomeAppGridClip *> (
      g_object_new (winome_app_grid_clip_get_type (), nullptr));
  clip->owner = owner;
  clip->child = child;
  if (child != nullptr)
    gtk_widget_set_parent (child, GTK_WIDGET (clip));
  return GTK_WIDGET (clip);
}

static void
app_grid_clip_set_ui_scale (GtkWidget *clip_widget, double ui_scale)
{
  if (clip_widget == nullptr)
    return;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  double clamped = std::clamp (ui_scale, 0.5, 3.0);
  if (std::fabs (clamped - 1.0) < 0.01)
    clamped = 1.0;
  if (std::fabs (self->ui_scale - clamped) < 0.002)
    return;
  self->ui_scale = clamped;
  app_grid_clip_cancel_capture (self);
  g_clear_object (&self->transition_tex);
  g_clear_pointer (&self->transition_cairo, cairo_surface_destroy);
  g_clear_object (&self->cached_page0_tex);
  g_clear_pointer (&self->cached_page0_cairo, cairo_surface_destroy);
  self->cached_page0_version = 0;
  self->cached_page0_upload_gen = 0;
  gtk_widget_queue_resize (clip_widget);
  gtk_widget_queue_draw (clip_widget);
}

static double
app_grid_clip_get_ui_scale (GtkWidget *clip_widget)
{
  if (clip_widget == nullptr)
    return 1.0;
  return WINOME_APP_GRID_CLIP (clip_widget)->ui_scale;
}

static void
app_grid_clip_set_bounds (GtkWidget *clip_widget, int w, int h)
{
  if (clip_widget == nullptr)
    return;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  if (self->target_w == w && self->target_h == h)
    return;
  self->target_w = w;
  self->target_h = h;
  app_grid_clip_cancel_capture (self);
  g_clear_object (&self->transition_tex);
  g_clear_pointer (&self->transition_cairo, cairo_surface_destroy);
  g_clear_object (&self->cached_page0_tex);
  g_clear_pointer (&self->cached_page0_cairo, cairo_surface_destroy);
  self->cached_page0_version = 0;
  self->cached_page0_upload_gen = 0;
  gtk_widget_set_size_request (clip_widget, w, h);
  gtk_widget_queue_resize (clip_widget);
}

// Capture page 0 into a persistent CPU/GPU surface OUTSIDE snapshot() so every
// subsequent transition slides & fades a single cached quad (on DirectComposition
// GPU when active, or Pixman SSE2 fallback) with zero capture latency.
static bool
app_grid_clip_capture_page0_now (GtkWidget *clip_widget, bool check_owner_idle)
{
  if (clip_widget == nullptr)
    return false;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  if (self->child == nullptr || self->transition_active)
    return false;
  if (check_owner_idle && !app_grid_clip_can_capture (self->owner))
    return false;
  if (self->owner != nullptr && !app_grid_clip_owner_unobstructed (self->owner))
    return false;
  GtkWidget *widget = GTK_WIDGET (self);
  if (!gtk_widget_get_visible (widget) ||
      !gtk_widget_get_visible (self->child) ||
      !gtk_widget_get_mapped (widget) ||
      !gtk_widget_get_mapped (self->child) ||
      gtk_widget_get_opacity (widget) < 0.995 ||
      app_grid_current_page (self->child) != 0 ||
      !app_grid_is_ready_for_snapshot (self->child)) {
    return false;
  }
  const int w = gtk_widget_get_width (widget);
  const int h = gtk_widget_get_height (widget);
  if (w <= 0 || h <= 0 || gtk_widget_get_width (self->child) <= 0 ||
      gtk_widget_get_height (self->child) <= 0) {
    return false;
  }
  const int scale = std::clamp (gtk_widget_get_scale_factor (widget), 1, 2);
  const uint64_t ver = app_grid_visual_version (self->child);
  if ((self->cached_page0_cairo != nullptr || self->cached_page0_tex != nullptr) &&
      self->cached_page0_w == w && self->cached_page0_h == h &&
      self->cached_page0_scale == scale &&
      std::fabs (self->cached_page0_ui_scale - self->ui_scale) < 0.002 &&
      self->cached_page0_version == ver) {
    return true;
  }
  GtkNative *native = gtk_widget_get_native (widget);
  GskRenderer *renderer =
      native != nullptr ? gtk_native_get_renderer (native) : nullptr;
  if (renderer == nullptr)
    return false;

  // Strip any transient hover/focus flags before capturing the resting page-0
  // texture so an incidental cursor hover or focus highlight is never baked
  // into future enter/exit App Grid transitions.
  app_grid_clear_transient_tile_states (self->child);

  GtkSnapshot *cap = gtk_snapshot_new ();
  if (scale > 1)
    gtk_snapshot_scale (cap, (float)scale, (float)scale);
  gtk_widget_snapshot_child (widget, self->child, cap);
  GskRenderNode *node = gtk_snapshot_free_to_node (cap);
  if (node == nullptr)
    return false;
  graphene_rect_t bounds = GRAPHENE_RECT_INIT (
      0.0f, 0.0f, (float)(w * scale), (float)(h * scale));
  GdkTexture *tex = gsk_renderer_render_texture (renderer, node, &bounds);
  gsk_render_node_unref (node);
  if (tex == nullptr)
    return false;

  g_clear_object (&self->cached_page0_tex);
  g_clear_pointer (&self->cached_page0_cairo, cairo_surface_destroy);
  const char *rtype = G_OBJECT_TYPE_NAME (renderer);
  const bool is_cairo =
      (rtype != nullptr && std::strstr (rtype, "Cairo") != nullptr);
  if (is_cairo) {
    const int tw = gdk_texture_get_width (tex);
    const int th = gdk_texture_get_height (tex);
    cairo_surface_t *surf =
        (tw > 0 && th > 0)
            ? cairo_image_surface_create (CAIRO_FORMAT_ARGB32, tw, th)
            : nullptr;
    if (surf != nullptr &&
        cairo_surface_status (surf) == CAIRO_STATUS_SUCCESS) {
      const int stride = cairo_image_surface_get_stride (surf);
      unsigned char *dst = cairo_image_surface_get_data (surf);
      gdk_texture_download (tex, dst, static_cast<gsize> (stride));
      cairo_surface_mark_dirty (surf);
      cairo_surface_set_device_scale (surf, (double)scale, (double)scale);
      self->cached_page0_cairo = surf;
      static uint64_t s_ag_upload_gen = 0;
      self->cached_page0_upload_gen = ++s_ag_upload_gen;
      g_object_unref (tex);
    } else {
      if (surf != nullptr)
        cairo_surface_destroy (surf);
      self->cached_page0_tex = tex;
      self->cached_page0_upload_gen = 0;
    }
  } else {
    self->cached_page0_tex = tex;
    self->cached_page0_upload_gen = 0;
  }
  self->cached_page0_w = w;
  self->cached_page0_h = h;
  self->cached_page0_scale = scale;
  self->cached_page0_ui_scale = self->ui_scale;
  self->cached_page0_version = ver;
  return true;
}

static gboolean
app_grid_clip_capture_page0_cb (gpointer user_data)
{
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (user_data);
  self->capture_idle_source = 0;
  if (app_grid_clip_capture_page0_now (GTK_WIDGET (self), true))
    app_grid_clip_on_page0_captured (self->owner);
  return G_SOURCE_REMOVE;
}

static cairo_surface_t *
app_grid_clip_get_cached_page0_cairo (GtkWidget *clip_widget,
                                      uint64_t *out_version)
{
  if (out_version != nullptr)
    *out_version = 0;
  if (clip_widget == nullptr)
    return nullptr;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  if (self->cached_page0_cairo == nullptr || self->child == nullptr ||
      app_grid_current_page (self->child) != 0) {
    return nullptr;
  }
  const int scale =
      std::clamp (gtk_widget_get_scale_factor (clip_widget), 1, 2);
  const uint64_t ver = app_grid_visual_version (self->child);
  if (self->cached_page0_w != self->target_w ||
      self->cached_page0_h != self->target_h ||
      self->cached_page0_scale != scale ||
      std::fabs (self->cached_page0_ui_scale - self->ui_scale) >= 0.002 ||
      self->cached_page0_version != ver ||
      self->cached_page0_upload_gen == 0) {
    return nullptr;
  }
  if (out_version != nullptr)
    *out_version = self->cached_page0_upload_gen;
  return self->cached_page0_cairo;
}

static void
app_grid_clip_schedule_page0_capture (GtkWidget *clip_widget)
{
  if (clip_widget == nullptr)
    return;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  if (self->child == nullptr || app_grid_current_page (self->child) != 0)
    return;
  const int w = gtk_widget_get_width (clip_widget);
  const int h = gtk_widget_get_height (clip_widget);
  const int scale =
      std::clamp (gtk_widget_get_scale_factor (clip_widget), 1, 2);
  const uint64_t ver = app_grid_visual_version (self->child);
  if ((self->cached_page0_cairo != nullptr || self->cached_page0_tex != nullptr) &&
      self->cached_page0_w == w && self->cached_page0_h == h &&
      self->cached_page0_scale == scale &&
      std::fabs (self->cached_page0_ui_scale - self->ui_scale) < 0.002 &&
      self->cached_page0_version == ver) {
    return;
  }
  app_grid_clip_cancel_capture (self);
  self->capture_idle_source = g_idle_add_full (
      G_PRIORITY_DEFAULT_IDLE, app_grid_clip_capture_page0_cb, self, nullptr);
}

// Begin a transition on WinomeAppGridClip. Returns true when a valid cached
// page-0 texture/surface was bound (so the caller can keep g_app_grid hidden
// until t>=1.0 and skip all App Grid widget-tree layout/draw work during
// animation).
static bool
app_grid_clip_begin_transition (GtkWidget *clip_widget, double opacity,
                                double slide_y)
{
  if (clip_widget == nullptr)
    return false;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  app_grid_clip_cancel_capture (self);
  g_clear_object (&self->transition_tex);
  g_clear_pointer (&self->transition_cairo, cairo_surface_destroy);

  const int scale =
      std::clamp (gtk_widget_get_scale_factor (clip_widget), 1, 2);
  const uint64_t ver =
      self->child != nullptr ? app_grid_visual_version (self->child) : 0;
  const bool has_cached =
      (self->cached_page0_cairo != nullptr || self->cached_page0_tex != nullptr);
  const bool can_use_cache =
      (has_cached && self->child != nullptr &&
       app_grid_current_page (self->child) == 0 &&
       self->cached_page0_w == self->target_w &&
       self->cached_page0_h == self->target_h &&
       self->cached_page0_scale == scale &&
       self->cached_page0_version == ver &&
       std::fabs (self->cached_page0_ui_scale - self->ui_scale) < 0.002);
  if (can_use_cache) {
    if (self->cached_page0_cairo != nullptr) {
      self->transition_cairo =
          cairo_surface_reference (self->cached_page0_cairo);
    } else if (self->cached_page0_tex != nullptr) {
      self->transition_tex =
          GDK_TEXTURE (g_object_ref (self->cached_page0_tex));
    }
  }

  self->transition_active = true;
  self->transition_opacity =
      static_cast<float> (std::clamp (opacity, 0.0, 1.0));
  self->slide_y = static_cast<float> (slide_y);
  gtk_widget_queue_draw (clip_widget);
  return self->transition_cairo != nullptr || self->transition_tex != nullptr;
}

static void
app_grid_clip_set_transition (GtkWidget *clip_widget, bool active,
                              double opacity, double slide_y,
                              bool invalidate_cache = false)
{
  if (clip_widget == nullptr)
    return;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  const float alpha = static_cast<float> (std::clamp (opacity, 0.0, 1.0));
  const float sy = static_cast<float> (slide_y);
  if (!active || invalidate_cache) {
    g_clear_object (&self->transition_tex);
    g_clear_pointer (&self->transition_cairo, cairo_surface_destroy);
  }
  const bool changed =
      (self->transition_active != active) ||
      (std::abs (self->transition_opacity - alpha) > 0.004f) ||
      (std::abs (self->slide_y - sy) > 0.25f);
  self->transition_active = active;
  self->transition_opacity = alpha;
  self->slide_y = sy;
  if (changed)
    gtk_widget_queue_draw (clip_widget);
}


// --- wallpaper ----------------------------------------------------------------

static std::string
wide_to_utf8 (const std::wstring &ws)
{
  if (ws.empty ())
    return {};
  int need = WideCharToMultiByte (CP_UTF8, 0, ws.c_str (), -1, nullptr, 0,
                                  nullptr, nullptr);
  if (need <= 1)
    return {};
  std::string out (static_cast<size_t> (need - 1), '\0');
  WideCharToMultiByte (CP_UTF8, 0, ws.c_str (), -1, out.data (), need,
                       nullptr, nullptr);
  return out;
}

static std::wstring
monitor_rect_fallback_id (const RECT &rc)
{
  wchar_t buf[64]{};
  std::swprintf (buf, sizeof (buf) / sizeof (buf[0]), L"mon:%ld,%ld,%ld,%ld",
                 rc.left, rc.top, rc.right, rc.bottom);
  return buf;
}

static std::wstring
monitor_id_for_hmonitor (HMONITOR mon, const RECT &mon_rect)
{
  if (mon != nullptr) {
    auto it = g_monitor_ids.find (mon);
    if (it != g_monitor_ids.end () && !it->second.empty ())
      return it->second;
  }
  return monitor_rect_fallback_id (mon_rect);
}

static cairo_surface_t *
texture_to_cairo_rgb24_surface (GdkTexture *tex)
{
  if (tex == nullptr)
    return nullptr;
  const int w = gdk_texture_get_width (tex);
  const int h = gdk_texture_get_height (tex);
  if (w <= 0 || h <= 0)
    return nullptr;
  cairo_surface_t *surf =
      cairo_image_surface_create (CAIRO_FORMAT_RGB24, w, h);
  if (cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy (surf);
    return nullptr;
  }
  const int dst_stride = cairo_image_surface_get_stride (surf);
  unsigned char *dst = cairo_image_surface_get_data (surf);
  // gdk_texture_download() outputs B8G8R8A8_PREMULTIPLIED, which matches
  // little-endian CAIRO_FORMAT_RGB24 (B, G, R, X bytes per pixel).
  gdk_texture_download (tex, dst, static_cast<gsize> (dst_stride));
  cairo_surface_mark_dirty (surf);
  return surf;
}

static void
clear_all_wallpaper_caches (void)
{
  g_workspace_wallpapers.clear ();
  g_wallpaper_assets.clear ();
  g_monitor_ids.clear ();
  g_fallback_wallpaper_asset.reset ();
  g_fallback_wallpaper_resolved = winome::ResolvedWallpaper{};
}

static bool
has_warm_wallpaper_cache (void)
{
  return !g_workspace_wallpapers.empty () ||
         g_fallback_wallpaper_asset != nullptr;
}

static void
compute_wallpaper_target_size (int *out_w, int *out_h,
                               int *out_span_w = nullptr,
                               int *out_span_h = nullptr)
{
  int target_w = GetSystemMetrics (SM_CXSCREEN);
  int target_h = GetSystemMetrics (SM_CYSCREEN);
  bool has_bounds = false;
  RECT virt_bounds{};
  for (const auto &md : enumerate_monitors ()) {
    target_w = std::max<int> (target_w, md.monitor_rect.right - md.monitor_rect.left);
    target_h = std::max<int> (target_h, md.monitor_rect.bottom - md.monitor_rect.top);
    if (!has_bounds) {
      virt_bounds = md.monitor_rect;
      has_bounds = true;
    } else {
      virt_bounds.left = std::min (virt_bounds.left, md.monitor_rect.left);
      virt_bounds.top = std::min (virt_bounds.top, md.monitor_rect.top);
      virt_bounds.right = std::max (virt_bounds.right, md.monitor_rect.right);
      virt_bounds.bottom = std::max (virt_bounds.bottom, md.monitor_rect.bottom);
    }
  }
  const int safe_w = std::max (target_w, 1280);
  const int safe_h = std::max (target_h, 720);
  if (out_w != nullptr)
    *out_w = safe_w;
  if (out_h != nullptr)
    *out_h = safe_h;
  if (out_span_w != nullptr || out_span_h != nullptr) {
    int span_w = has_bounds ? (virt_bounds.right - virt_bounds.left)
                            : GetSystemMetrics (SM_CXVIRTUALSCREEN);
    int span_h = has_bounds ? (virt_bounds.bottom - virt_bounds.top)
                            : GetSystemMetrics (SM_CYVIRTUALSCREEN);
    if (out_span_w != nullptr)
      *out_span_w = std::max (span_w, safe_w);
    if (out_span_h != nullptr)
      *out_span_h = std::max (span_h, safe_h);
  }
}

static std::shared_ptr<WallpaperAsset>
find_cached_wallpaper_asset (const DecodedWallpaperKey &key)
{
  if (!key.valid)
    return nullptr;
  for (auto &asset : g_wallpaper_assets) {
    if (asset && asset->key == key) {
      asset->last_used_seq = ++g_wallpaper_lru_seq;
      return asset;
    }
  }
  return nullptr;
}

static bool
is_wallpaper_asset_in_active_use (const std::shared_ptr<WallpaperAsset> &asset)
{
  if (!asset)
    return false;
  if (g_fallback_wallpaper_asset == asset)
    return true;
  for (const auto &slot : g_workspace_wallpapers) {
    if (slot.asset == asset)
      return true;
  }
  return false;
}

static void
insert_cached_wallpaper_asset (const std::shared_ptr<WallpaperAsset> &asset)
{
  if (!asset || !asset->key.valid)
    return;
  asset->last_used_seq = ++g_wallpaper_lru_seq;
  for (auto &existing : g_wallpaper_assets) {
    if (existing && existing->key == asset->key) {
      existing = asset;
      return;
    }
  }
  // Never evict assets that are actively referenced by current monitor /
  // virtual-desktop slots (e.g. multi-monitor setups with distinct wallpapers
  // per monitor and per desktop); only evict unreferenced historical entries.
  while (g_wallpaper_assets.size () >= kMaxWallpaperAssetLru) {
    auto oldest_unused = g_wallpaper_assets.end ();
    uint64_t oldest_seq = UINT64_MAX;
    for (auto it = g_wallpaper_assets.begin (); it != g_wallpaper_assets.end ();
         ++it) {
      if (!(*it) || !is_wallpaper_asset_in_active_use (*it)) {
        const uint64_t seq = (*it) ? (*it)->last_used_seq : 0;
        if (oldest_unused == g_wallpaper_assets.end () || seq < oldest_seq) {
          oldest_unused = it;
          oldest_seq = seq;
        }
      }
    }
    if (oldest_unused == g_wallpaper_assets.end ())
      break;
    g_wallpaper_assets.erase (oldest_unused);
  }
  g_wallpaper_assets.push_back (asset);
}

// Reclaim historical wallpaper assets (e.g. from Windows desktop slideshow
// rotations) that are no longer referenced by any workspace slot or fallback,
// retaining at most @max_unused recently used unreferenced assets.
static void
prune_unused_wallpaper_assets (size_t max_unused)
{
  if (g_wallpaper_assets.empty ())
    return;
  std::vector<size_t> unused_indices;
  unused_indices.reserve (g_wallpaper_assets.size ());
  for (size_t i = 0; i < g_wallpaper_assets.size (); ++i) {
    if (!g_wallpaper_assets[i] ||
        !is_wallpaper_asset_in_active_use (g_wallpaper_assets[i])) {
      unused_indices.push_back (i);
    }
  }
  if (unused_indices.size () <= max_unused)
    return;
  std::sort (unused_indices.begin (), unused_indices.end (),
             [] (size_t a, size_t b) {
               const uint64_t sa =
                   g_wallpaper_assets[a] ? g_wallpaper_assets[a]->last_used_seq : 0;
               const uint64_t sb =
                   g_wallpaper_assets[b] ? g_wallpaper_assets[b]->last_used_seq : 0;
               return sa < sb;
             });
  const size_t to_remove = unused_indices.size () - max_unused;
  for (size_t i = 0; i < to_remove; ++i)
    g_wallpaper_assets[unused_indices[i]].reset ();
  g_wallpaper_assets.erase (
      std::remove_if (g_wallpaper_assets.begin (), g_wallpaper_assets.end (),
                      [] (const std::shared_ptr<WallpaperAsset> &a) {
                        return !a;
                      }),
      g_wallpaper_assets.end ());
}

static bool
upsert_workspace_wallpaper_slot (const WorkspaceWallpaperKey &wkey,
                                 const winome::ResolvedWallpaper &resolved,
                                 const std::shared_ptr<WallpaperAsset> &asset)
{
  const uint64_t seq = ++g_wallpaper_lru_seq;
  for (auto &slot : g_workspace_wallpapers) {
    if (slot.key == wkey) {
      const bool changed =
          slot.resolved.kind != resolved.kind ||
          slot.resolved.fit != resolved.fit ||
          slot.resolved.path != resolved.path ||
          slot.resolved.color_rgb != resolved.color_rgb ||
          slot.asset != asset;
      slot.resolved = resolved;
      slot.asset = asset;
      slot.last_used_seq = seq;
      return changed;
    }
  }
  while (g_workspace_wallpapers.size () >= kMaxWorkspaceWallpaperSlots) {
    auto oldest = std::min_element (
        g_workspace_wallpapers.begin (), g_workspace_wallpapers.end (),
        [] (const WorkspaceWallpaperSlot &a,
            const WorkspaceWallpaperSlot &b) {
          return a.last_used_seq < b.last_used_seq;
        });
    g_workspace_wallpapers.erase (oldest);
  }
  g_workspace_wallpapers.push_back (
      WorkspaceWallpaperSlot{wkey, resolved, asset, seq});
  return true;
}

static bool
has_exact_workspace_wallpaper_slot (const GUID &desktop_guid,
                                    HMONITOR mon,
                                    const RECT &mon_rect)
{
  const std::wstring mon_id = monitor_id_for_hmonitor (mon, mon_rect);
  const std::wstring guid_str = winome::format_guid_braced_upper (desktop_guid);
  for (const auto &slot : g_workspace_wallpapers) {
    if (slot.key.desktop_guid == guid_str && slot.key.monitor_id == mon_id)
      return true;
  }
  return false;
}

static const WorkspaceWallpaperSlot *
lookup_workspace_wallpaper_slot (const GUID &desktop_guid,
                                 HMONITOR mon,
                                 const RECT &mon_rect)
{
  const std::wstring mon_id = monitor_id_for_hmonitor (mon, mon_rect);
  const std::wstring guid_str = winome::format_guid_braced_upper (desktop_guid);
  for (auto &slot : g_workspace_wallpapers) {
    if (slot.key.desktop_guid == guid_str && slot.key.monitor_id == mon_id) {
      slot.last_used_seq = ++g_wallpaper_lru_seq;
      if (slot.asset)
        slot.asset->last_used_seq = slot.last_used_seq;
      return &slot;
    }
  }
  if (winome::is_non_null_guid (desktop_guid)) {
    const std::wstring zero_guid = winome::format_guid_braced_upper (GUID{});
    for (auto &slot : g_workspace_wallpapers) {
      if (slot.key.desktop_guid == zero_guid && slot.key.monitor_id == mon_id) {
        slot.last_used_seq = ++g_wallpaper_lru_seq;
        if (slot.asset)
          slot.asset->last_used_seq = slot.last_used_seq;
        return &slot;
      }
    }
  }
  // Newly created virtual desktops (both native and synthetic Independent-mode
  // GUIDs) inherit the monitor's current wallpaper until Windows writes a
  // per-desktop override; fall back to the most recently used cached slot on
  // this same monitor so thumbnail pills and workspace cards never flash black.
  WorkspaceWallpaperSlot *best_same_mon = nullptr;
  for (auto &slot : g_workspace_wallpapers) {
    if (slot.key.monitor_id == mon_id &&
        (best_same_mon == nullptr ||
         slot.last_used_seq > best_same_mon->last_used_seq)) {
      best_same_mon = &slot;
    }
  }
  if (best_same_mon != nullptr) {
    if (best_same_mon->asset)
      best_same_mon->asset->last_used_seq = ++g_wallpaper_lru_seq;
    return best_same_mon;
  }
  return nullptr;
}

struct DecodedWallpaperBytes {
  DecodedWallpaperKey key;
  GBytes *full_bytes = nullptr;
  int full_w = 0;
  int full_h = 0;
  int source_w = 0;  // Unscaled original image width before decode downscale
  int source_h = 0;  // Unscaled original image height before decode downscale
  gsize full_stride = 0;
  GBytes *thumb_bytes = nullptr;
  int thumb_w = 0;
  int thumb_h = 0;
  gsize thumb_stride = 0;
  cairo_surface_t *full_cairo = nullptr;
  bool fallback_from_gfile = false;
  std::string utf8_path;

  ~DecodedWallpaperBytes () {
    if (full_bytes != nullptr)
      g_bytes_unref (full_bytes);
    if (thumb_bytes != nullptr)
      g_bytes_unref (thumb_bytes);
    if (full_cairo != nullptr)
      cairo_surface_destroy (full_cairo);
  }
};

static cairo_surface_t *
pixbuf_to_cairo_rgb24_surface (GdkPixbuf *pb, uint32_t fallback_rgb)
{
  if (pb == nullptr)
    return nullptr;
  const int n_channels = gdk_pixbuf_get_n_channels (pb);
  const int bps = gdk_pixbuf_get_bits_per_sample (pb);
  const int rowstride = gdk_pixbuf_get_rowstride (pb);
  const int pw = gdk_pixbuf_get_width (pb);
  const int ph = gdk_pixbuf_get_height (pb);
  if (pw <= 0 || ph <= 0 || bps != 8 || (n_channels != 3 && n_channels != 4))
    return nullptr;
  const gsize src_line_bytes =
      static_cast<gsize> (pw) * static_cast<gsize> (n_channels);
  const gsize pix_bytes = gdk_pixbuf_get_byte_length (pb);
  const gsize required_src =
      static_cast<gsize> (ph - 1) * static_cast<gsize> (rowstride) +
      src_line_bytes;
  if (static_cast<gsize> (rowstride) < src_line_bytes ||
      pix_bytes < required_src) {
    return nullptr;
  }
  cairo_surface_t *surf =
      cairo_image_surface_create (CAIRO_FORMAT_RGB24, pw, ph);
  if (cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy (surf);
    return nullptr;
  }
  const int dst_stride = cairo_image_surface_get_stride (surf);
  unsigned char *dst = cairo_image_surface_get_data (surf);
  const guint8 *src = gdk_pixbuf_read_pixels (pb);
  if (n_channels == 3) {
    for (int y = 0; y < ph; ++y) {
      const guint8 *srow =
          src + static_cast<gsize> (y) * static_cast<gsize> (rowstride);
      unsigned char *drow =
          dst + static_cast<gsize> (y) * static_cast<gsize> (dst_stride);
      for (int x = 0; x < pw; ++x) {
        drow[x * 4 + 0] = srow[x * 3 + 2];  // B
        drow[x * 4 + 1] = srow[x * 3 + 1];  // G
        drow[x * 4 + 2] = srow[x * 3 + 0];  // R
        drow[x * 4 + 3] = 0xFFu;
      }
    }
  } else {
    const unsigned bg_r = (fallback_rgb >> 16) & 0xffu;
    const unsigned bg_g = (fallback_rgb >> 8) & 0xffu;
    const unsigned bg_b = (fallback_rgb >> 0) & 0xffu;
    for (int y = 0; y < ph; ++y) {
      const guint8 *srow =
          src + static_cast<gsize> (y) * static_cast<gsize> (rowstride);
      unsigned char *drow =
          dst + static_cast<gsize> (y) * static_cast<gsize> (dst_stride);
      for (int x = 0; x < pw; ++x) {
        const unsigned a = srow[x * 4 + 3];
        if (a == 255u) {
          drow[x * 4 + 0] = srow[x * 4 + 2];  // B
          drow[x * 4 + 1] = srow[x * 4 + 1];  // G
          drow[x * 4 + 2] = srow[x * 4 + 0];  // R
        } else {
          const unsigned inv = 255u - a;
          drow[x * 4 + 0] =
              static_cast<unsigned char> ((srow[x * 4 + 2] * a + bg_b * inv) / 255u);
          drow[x * 4 + 1] =
              static_cast<unsigned char> ((srow[x * 4 + 1] * a + bg_g * inv) / 255u);
          drow[x * 4 + 2] =
              static_cast<unsigned char> ((srow[x * 4 + 0] * a + bg_r * inv) / 255u);
        }
        drow[x * 4 + 3] = 0xFFu;
      }
    }
  }
  cairo_surface_mark_dirty (surf);
  return surf;
}

static bool
pixbuf_to_opaque_rgb_bytes (GdkPixbuf *pb, uint32_t fallback_rgb,
                            GBytes **out_bytes, int *out_w, int *out_h,
                            gsize *out_stride)
{
  if (pb == nullptr || out_bytes == nullptr || out_w == nullptr ||
      out_h == nullptr || out_stride == nullptr)
    return false;
  const int n_channels = gdk_pixbuf_get_n_channels (pb);
  const int bps = gdk_pixbuf_get_bits_per_sample (pb);
  const int rowstride = gdk_pixbuf_get_rowstride (pb);
  const int pw = gdk_pixbuf_get_width (pb);
  const int ph = gdk_pixbuf_get_height (pb);
  if (pw <= 0 || ph <= 0 || bps != 8 || (n_channels != 3 && n_channels != 4))
    return false;
  const gsize src_line_bytes =
      static_cast<gsize> (pw) * static_cast<gsize> (n_channels);
  const gsize pix_bytes = gdk_pixbuf_get_byte_length (pb);
  const gsize required_src =
      static_cast<gsize> (ph - 1) * static_cast<gsize> (rowstride) +
      src_line_bytes;
  if (static_cast<gsize> (rowstride) < src_line_bytes ||
      pix_bytes < required_src) {
    return false;
  }
  const gsize dst_stride = static_cast<gsize> (pw) * 3u;
  guint8 *packed = static_cast<guint8 *> (
      g_try_malloc_n (static_cast<gsize> (ph), dst_stride));
  if (packed == nullptr)
    return false;

  const guint8 *src = gdk_pixbuf_read_pixels (pb);
  if (n_channels == 3) {
    for (int y = 0; y < ph; ++y) {
      std::memcpy (packed + static_cast<gsize> (y) * dst_stride,
                   src + static_cast<gsize> (y) * static_cast<gsize> (rowstride),
                   dst_stride);
    }
  } else {
    const unsigned bg_r = (fallback_rgb >> 16) & 0xffu;
    const unsigned bg_g = (fallback_rgb >> 8) & 0xffu;
    const unsigned bg_b = (fallback_rgb >> 0) & 0xffu;
    for (int y = 0; y < ph; ++y) {
      const guint8 *srow =
          src + static_cast<gsize> (y) * static_cast<gsize> (rowstride);
      guint8 *drow = packed + static_cast<gsize> (y) * dst_stride;
      for (int x = 0; x < pw; ++x) {
        const unsigned a = srow[x * 4 + 3];
        if (a == 255u) {
          drow[x * 3 + 0] = srow[x * 4 + 0];
          drow[x * 3 + 1] = srow[x * 4 + 1];
          drow[x * 3 + 2] = srow[x * 4 + 2];
        } else {
          const unsigned inv = 255u - a;
          drow[x * 3 + 0] =
              static_cast<guint8> ((srow[x * 4 + 0] * a + bg_r * inv) / 255u);
          drow[x * 3 + 1] =
              static_cast<guint8> ((srow[x * 4 + 1] * a + bg_g * inv) / 255u);
          drow[x * 3 + 2] =
              static_cast<guint8> ((srow[x * 4 + 2] * a + bg_b * inv) / 255u);
        }
      }
    }
  }
  *out_bytes = g_bytes_new_take (packed, static_cast<gsize> (ph) * dst_stride);
  *out_w = pw;
  *out_h = ph;
  *out_stride = dst_stride;
  return true;
}

static std::wstring
active_wallpaper_snapshot_path_wide (void)
{
  const std::wstring dir = winome::app_data_dir ();
  if (dir.empty ())
    return {};
  return dir + L"\\active-wallpaper.png";
}

static cairo_status_t
cairo_write_win32_file_cb (void *closure,
                           const unsigned char *data,
                           unsigned int length)
{
  HANDLE h = static_cast<HANDLE> (closure);
  if (h == INVALID_HANDLE_VALUE || h == nullptr)
    return CAIRO_STATUS_WRITE_ERROR;
  DWORD total = 0;
  while (total < length) {
    DWORD written = 0;
    if (!WriteFile (h, data + total, length - total, &written, nullptr) ||
        written == 0) {
      return CAIRO_STATUS_WRITE_ERROR;
    }
    total += written;
  }
  return CAIRO_STATUS_SUCCESS;
}

static bool
write_cairo_surface_png_atomic_wide (cairo_surface_t *surf,
                                     const std::wstring &dest_w)
{
  if (surf == nullptr || dest_w.empty ())
    return false;
  const std::wstring tmp_w = dest_w + L".tmp";
  HANDLE h = CreateFileW (tmp_w.c_str (), GENERIC_WRITE, FILE_SHARE_READ,
                          nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                          nullptr);
  if (h == INVALID_HANDLE_VALUE)
    return false;
  const cairo_status_t st =
      cairo_surface_write_to_png_stream (surf, cairo_write_win32_file_cb, h);
  CloseHandle (h);
  if (st != CAIRO_STATUS_SUCCESS) {
    DeleteFileW (tmp_w.c_str ());
    return false;
  }
  for (int attempt = 0; attempt < 4; ++attempt) {
    if (MoveFileExW (tmp_w.c_str (), dest_w.c_str (),
                     MOVEFILE_REPLACE_EXISTING)) {
      return true;
    }
    Sleep (25);
  }
  DeleteFileW (tmp_w.c_str ());
  return false;
}

// Captures the live ground-truth desktop wallpaper painted by Windows' own
// win32k/Progman via PaintDesktop(HDC). This guarantees Overview and
// wallpaper.changed plugins always match what the user actually sees on their
// desktop — even when Windows 11 Slideshow updates TranscodedWallpaper /
// IDesktopWallpaper in the background without updating the live desktop.
template <typename KeyAvailPred>
static bool
capture_paint_desktop_bytes (const RECT &mon_rect,
                             int target_w,
                             int target_h,
                             bool write_snapshot_png,
                             KeyAvailPred &&key_already_available,
                             std::wstring *out_snapshot_path,
                             DecodedWallpaperKey *out_key,
                             std::unique_ptr<DecodedWallpaperBytes> *out_bytes)
{
  if (out_key == nullptr || out_bytes == nullptr)
    return false;
  out_bytes->reset ();
  if (out_snapshot_path != nullptr)
    out_snapshot_path->clear ();

  const int mw = static_cast<int> (mon_rect.right - mon_rect.left);
  const int mh = static_cast<int> (mon_rect.bottom - mon_rect.top);
  if (mw < 64 || mh < 64 || mw > 16384 || mh > 16384)
    return false;

  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof (BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = mw;
  bmi.bmiHeader.biHeight = -mh;  // top-down BGRA32
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;

  HDC mem_dc = CreateCompatibleDC (nullptr);
  if (mem_dc == nullptr)
    return false;
  void *bits = nullptr;
  HBITMAP dib =
      CreateDIBSection (mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (dib == nullptr || bits == nullptr) {
    if (dib != nullptr)
      DeleteObject (dib);
    DeleteDC (mem_dc);
    return false;
  }

  // Pre-fill DIB with a non-GDI sentinel (alpha=0xA5) before PaintDesktop so
  // we can detect unpainted boundary strips (e.g. Win32k PaintDesktop clipping
  // negative virtual-screen coordinates like mon_rect.left < 0 on secondary
  // monitors) with zero false positives even on solid-black wallpapers.
  constexpr uint32_t kPaintDesktopSentinel = 0xA5FF00FFu;
  auto *px_mut = static_cast<uint32_t *> (bits);
  const size_t total_px = static_cast<size_t> (mw) * static_cast<size_t> (mh);
  std::fill (px_mut, px_mut + total_px, kPaintDesktopSentinel);

  HGDIOBJ old_bmp = SelectObject (mem_dc, dib);
  SetViewportOrgEx (mem_dc, -mon_rect.left, -mon_rect.top, nullptr);
  SetBrushOrgEx (mem_dc, -mon_rect.left, -mon_rect.top, nullptr);
  const BOOL painted = PaintDesktop (mem_dc);
  GdiFlush ();

  if (!painted) {
    SelectObject (mem_dc, old_bmp);
    DeleteObject (dib);
    DeleteDC (mem_dc);
    return false;
  }

  // Validate boundary edges & interior against unpainted sentinel / all-zero
  // capture (locked/secure desktop or negative-origin clipping) so file-decode
  // fallback seamlessly prevents blank left/top seams.
  const auto *px = static_cast<const uint32_t *> (bits);
  if (!winome::validate_paint_desktop_capture (px, mw, mh,
                                               kPaintDesktopSentinel)) {
    SelectObject (mem_dc, old_bmp);
    DeleteObject (dib);
    DeleteDC (mem_dc);
    return false;
  }

  // Compute 64-bit FNV-1a fingerprint on a 40x40 grid.
  uint64_t hash = 14695981039346656037ULL;
  const int step_x = std::max (1, mw / 40);
  const int step_y = std::max (1, mh / 40);
  for (int y = step_y / 2; y < mh; y += step_y) {
    const uint32_t *row = px + static_cast<size_t> (y) * static_cast<size_t> (mw);
    for (int x = step_x / 2; x < mw; x += step_x) {
      const uint32_t rgb = row[x] & 0x00FFFFFFu;
      hash ^= static_cast<uint64_t> (rgb);
      hash *= 1099511628211ULL;
    }
  }

  std::wstring snap_path;
  if (write_snapshot_png)
    snap_path = active_wallpaper_snapshot_path_wide ();

  DecodedWallpaperKey dkey{};
  if (!snap_path.empty ()) {
    dkey.path = snap_path;
  } else {
    wchar_t tag[96]{};
    std::swprintf (tag, sizeof (tag) / sizeof (tag[0]),
                   L"<paint-desktop>:%ld,%ld,%dx%d", mon_rect.left,
                   mon_rect.top, mw, mh);
    dkey.path = tag;
  }
  dkey.mtime.dwLowDateTime = static_cast<DWORD> (hash & 0xFFFFFFFFULL);
  dkey.mtime.dwHighDateTime = static_cast<DWORD> ((hash >> 32) & 0xFFFFFFFFULL);
  dkey.size = hash;
  dkey.target_w = target_w;
  dkey.target_h = target_h;
  dkey.valid = true;

  const bool snap_exists =
      snap_path.empty () || stat_file_snap (snap_path).exists;
  if (snap_exists && key_already_available (dkey)) {
    SelectObject (mem_dc, old_bmp);
    DeleteObject (dib);
    DeleteDC (mem_dc);
    *out_key = std::move (dkey);
    if (out_snapshot_path != nullptr)
      *out_snapshot_path = std::move (snap_path);
    return true;
  }

  int scaled_w = mw;
  int scaled_h = mh;
  winome::compute_wallpaper_decode_dimensions (mw, mh, target_w, target_h,
                                               &scaled_w, &scaled_h);
  cairo_surface_t *src_surf = cairo_image_surface_create_for_data (
      static_cast<unsigned char *> (bits), CAIRO_FORMAT_RGB24, mw, mh, mw * 4);
  cairo_surface_t *full_cairo =
      cairo_image_surface_create (CAIRO_FORMAT_RGB24, scaled_w, scaled_h);
  if (src_surf == nullptr || cairo_surface_status (src_surf) != CAIRO_STATUS_SUCCESS ||
      full_cairo == nullptr || cairo_surface_status (full_cairo) != CAIRO_STATUS_SUCCESS) {
    if (src_surf != nullptr)
      cairo_surface_destroy (src_surf);
    if (full_cairo != nullptr)
      cairo_surface_destroy (full_cairo);
    SelectObject (mem_dc, old_bmp);
    DeleteObject (dib);
    DeleteDC (mem_dc);
    return false;
  }

  {
    cairo_t *cr = cairo_create (full_cairo);
    if (scaled_w != mw || scaled_h != mh) {
      cairo_scale (cr, static_cast<double> (scaled_w) / mw,
                   static_cast<double> (scaled_h) / mh);
    }
    cairo_set_source_surface (cr, src_surf, 0.0, 0.0);
    cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_BILINEAR);
    cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint (cr);
    cairo_destroy (cr);
    cairo_surface_flush (full_cairo);
  }

  // Write the primary monitor's exact desktop snapshot to active-wallpaper.png
  // so plugins (e.g. overview-blur) render the exact same image & crop.
  if (write_snapshot_png && !snap_path.empty ()) {
    if (!write_cairo_surface_png_atomic_wide (src_surf, snap_path))
      snap_path.clear ();
  }

  cairo_surface_destroy (src_surf);
  SelectObject (mem_dc, old_bmp);
  DeleteObject (dib);
  DeleteDC (mem_dc);

  // Build compact <= 320x180 24bpp RGB thumbnail directly from full_cairo.
  auto out = std::make_unique<DecodedWallpaperBytes> ();
  out->key = dkey;
  out->source_w = mw;
  out->source_h = mh;
  out->full_cairo = full_cairo;
  const double ts = std::min ({320.0 / scaled_w, 180.0 / scaled_h, 1.0});
  const int tw = std::max (1, static_cast<int> (std::lround (scaled_w * ts)));
  const int th = std::max (1, static_cast<int> (std::lround (scaled_h * ts)));
  cairo_surface_t *thumb_surf =
      cairo_image_surface_create (CAIRO_FORMAT_RGB24, tw, th);
  if (thumb_surf != nullptr &&
      cairo_surface_status (thumb_surf) == CAIRO_STATUS_SUCCESS) {
    cairo_t *tcr = cairo_create (thumb_surf);
    cairo_scale (tcr, static_cast<double> (tw) / scaled_w,
                 static_cast<double> (th) / scaled_h);
    cairo_set_source_surface (tcr, full_cairo, 0.0, 0.0);
    cairo_pattern_set_filter (cairo_get_source (tcr), CAIRO_FILTER_BILINEAR);
    cairo_set_operator (tcr, CAIRO_OPERATOR_SOURCE);
    cairo_paint (tcr);
    cairo_destroy (tcr);
    cairo_surface_flush (thumb_surf);

    const gsize tstride = static_cast<gsize> (tw) * 3u;
    guint8 *packed = static_cast<guint8 *> (
        g_try_malloc (static_cast<gsize> (th) * tstride));
    if (packed != nullptr) {
      const unsigned char *sdata = cairo_image_surface_get_data (thumb_surf);
      const int sstride = cairo_image_surface_get_stride (thumb_surf);
      for (int y = 0; y < th; ++y) {
        const auto *srow = reinterpret_cast<const uint32_t *> (
            sdata + static_cast<size_t> (y) * static_cast<size_t> (sstride));
        guint8 *drow = packed + static_cast<size_t> (y) * tstride;
        for (int x = 0; x < tw; ++x) {
          const uint32_t p = srow[x];
          drow[x * 3 + 0] = static_cast<guint8> ((p >> 16) & 0xFFu);
          drow[x * 3 + 1] = static_cast<guint8> ((p >> 8) & 0xFFu);
          drow[x * 3 + 2] = static_cast<guint8> (p & 0xFFu);
        }
      }
      out->thumb_bytes =
          g_bytes_new_take (packed, static_cast<gsize> (th) * tstride);
      out->thumb_w = tw;
      out->thumb_h = th;
      out->thumb_stride = tstride;
    }
    cairo_surface_destroy (thumb_surf);
  }

  *out_key = std::move (dkey);
  *out_bytes = std::move (out);
  if (out_snapshot_path != nullptr)
    *out_snapshot_path = std::move (snap_path);
  return true;
}

static DecodedWallpaperKey
stat_wallpaper_key (const std::wstring &path, int target_w, int target_h)
{
  DecodedWallpaperKey key{};
  if (path.empty ())
    return key;
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW (path.c_str (), GetFileExInfoStandard, &fad))
    return key;
  if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
    return key;
  key.path = path;
  key.mtime = fad.ftLastWriteTime;
  key.size = (static_cast<uint64_t> (fad.nFileSizeHigh) << 32) |
             fad.nFileSizeLow;
  key.target_w = target_w;
  key.target_h = target_h;
  key.valid = (key.size > 0);
  return key;
}

static std::unique_ptr<DecodedWallpaperBytes>
decode_wallpaper_file_bytes (const DecodedWallpaperKey &key,
                             uint32_t fallback_rgb)
{
  if (!key.valid)
    return nullptr;
  const std::string utf8 = wide_to_utf8 (key.path);
  if (utf8.empty ())
    return nullptr;

  int img_w = 0, img_h = 0;
  GdkPixbuf *base_pb = nullptr;
  for (int attempt = 0; attempt < 2 && base_pb == nullptr; ++attempt) {
    if (attempt > 0)
      Sleep (30);
    if (gdk_pixbuf_get_file_info (utf8.c_str (), &img_w, &img_h) != nullptr &&
        img_w > 0 && img_h > 0) {
      int scaled_w = img_w;
      int scaled_h = img_h;
      winome::compute_wallpaper_decode_dimensions (
          img_w, img_h, key.target_w, key.target_h, &scaled_w, &scaled_h);
      if (scaled_w < img_w || scaled_h < img_h) {
        base_pb = gdk_pixbuf_new_from_file_at_scale (utf8.c_str (), scaled_w,
                                                     scaled_h, FALSE, nullptr);
      } else {
        base_pb = gdk_pixbuf_new_from_file (utf8.c_str (), nullptr);
      }
    }
  }

  auto out = std::make_unique<DecodedWallpaperBytes> ();
  out->key = key;
  out->source_w = img_w;
  out->source_h = img_h;
  if (base_pb == nullptr) {
    out->fallback_from_gfile = true;
    out->utf8_path = utf8;
    return out;
  }

  // Pre-build the CAIRO_FORMAT_RGB24 image surface directly from GdkPixbuf off
  // the GTK main thread so we never allocate or retain a duplicate full-size
  // 24bpp GdkTexture alongside full_cairo (saving ~43% wallpaper RAM).
  out->full_cairo = pixbuf_to_cairo_rgb24_surface (base_pb, fallback_rgb);
  bool ok = (out->full_cairo != nullptr);
  if (!ok) {
    ok = pixbuf_to_opaque_rgb_bytes (base_pb, fallback_rgb, &out->full_bytes,
                                     &out->full_w, &out->full_h,
                                     &out->full_stride);
  }
  if (ok) {
    const int bw = gdk_pixbuf_get_width (base_pb);
    const int bh = gdk_pixbuf_get_height (base_pb);
    if (bw > 0 && bh > 0) {
      double ts = std::min ({320.0 / bw, 180.0 / bh, 1.0});
      int tw = std::max (1, static_cast<int> (std::lround (bw * ts)));
      int th = std::max (1, static_cast<int> (std::lround (bh * ts)));
      GdkPixbuf *tpb =
          (tw < bw || th < bh)
              ? gdk_pixbuf_scale_simple (base_pb, tw, th, GDK_INTERP_BILINEAR)
              : g_object_ref (base_pb);
      if (tpb != nullptr) {
        pixbuf_to_opaque_rgb_bytes (tpb, fallback_rgb, &out->thumb_bytes,
                                    &out->thumb_w, &out->thumb_h,
                                    &out->thumb_stride);
        g_object_unref (tpb);
      }
    }
  }
  g_object_unref (base_pb);
  if (!ok)
    return nullptr;
  return out;
}

static std::shared_ptr<WallpaperAsset>
materialize_wallpaper_asset (DecodedWallpaperBytes &bytes)
{
  GdkTexture *full_tex = nullptr;
  GdkTexture *thumb_tex = nullptr;
  cairo_surface_t *full_cairo = nullptr;

  if (bytes.thumb_bytes != nullptr && bytes.thumb_w > 0 && bytes.thumb_h > 0) {
    thumb_tex = gdk_memory_texture_new (
        bytes.thumb_w, bytes.thumb_h, GDK_MEMORY_R8G8B8, bytes.thumb_bytes,
        bytes.thumb_stride);
  }

  if (bytes.full_cairo != nullptr) {
    full_cairo = bytes.full_cairo;
    bytes.full_cairo = nullptr;
  } else if (bytes.full_bytes != nullptr && bytes.full_w > 0 && bytes.full_h > 0) {
    full_tex = gdk_memory_texture_new (bytes.full_w, bytes.full_h,
                                       GDK_MEMORY_R8G8B8, bytes.full_bytes,
                                       bytes.full_stride);
  } else if (bytes.fallback_from_gfile && !bytes.utf8_path.empty ()) {
    GFile *file = g_file_new_for_path (bytes.utf8_path.c_str ());
    full_tex = gdk_texture_new_from_file (file, nullptr);
    g_object_unref (file);
  }

  if (full_cairo == nullptr && full_tex != nullptr) {
    full_cairo = texture_to_cairo_rgb24_surface (full_tex);
    // Keep full_tex only if Cairo conversion failed or if no thumbnail exists
    // yet for the workspace thumbnail strip.
    if (full_cairo != nullptr && thumb_tex != nullptr)
      g_clear_object (&full_tex);
  }

  if (full_cairo == nullptr && full_tex == nullptr) {
    g_clear_object (&thumb_tex);
    return nullptr;
  }

  auto asset = std::make_shared<WallpaperAsset> ();
  asset->key = bytes.key;
  asset->full_tex = full_tex;
  asset->thumb_tex = thumb_tex;
  asset->full_cairo = full_cairo;
  if (bytes.source_w > 0 && bytes.source_h > 0) {
    asset->source_w = bytes.source_w;
    asset->source_h = bytes.source_h;
  } else if (full_cairo != nullptr) {
    asset->source_w = cairo_image_surface_get_width (full_cairo);
    asset->source_h = cairo_image_surface_get_height (full_cairo);
  } else if (full_tex != nullptr) {
    asset->source_w = gdk_texture_get_width (full_tex);
    asset->source_h = gdk_texture_get_height (full_tex);
  }
  asset->gpu_surface_id =
      g_next_gpu_surface_id.fetch_add (1, std::memory_order_relaxed);
  insert_cached_wallpaper_asset (asset);
  return asset;
}

static gint64 g_wallpaper_last_validated_us = 0;

static void
load_wallpapers_sync_for_monitor (HMONITOR monitor,
                                  const RECT &mon_rect,
                                  const std::vector<vd::DesktopInfo> &desktops,
                                  int active_index)
{
  int target_w = 0, target_h = 0, span_w = 0, span_h = 0;
  compute_wallpaper_target_size (&target_w, &target_h, &span_w, &span_h);

  std::vector<GUID> guids;
  if (desktops.empty ()) {
    guids.push_back (GUID{});
  } else {
    guids.reserve (desktops.size ());
    for (const auto &d : desktops)
      guids.push_back (d.id);
  }

  std::wstring mon_id;
  std::vector<winome::ResolvedWallpaper> resolved =
      winome::resolve_workspace_wallpapers (mon_rect, guids, active_index,
                                            &mon_id);
  if (monitor != nullptr && !mon_id.empty ())
    g_monitor_ids[monitor] = mon_id;

  const int safe_active =
      (active_index >= 0 && active_index < static_cast<int> (resolved.size ()))
          ? active_index
          : 0;

  // Ground-truth live desktop capture for the active desktop (and any
  // non-per-desktop shared workspaces on this monitor).
  const HMONITOR primary_mon = winome::monitor_manager_primary_monitor ();
  const bool is_primary =
      (primary_mon == nullptr || monitor == nullptr || monitor == primary_mon);
  bool have_paint_desktop = false;
  DecodedWallpaperKey pd_key{};
  std::shared_ptr<WallpaperAsset> pd_asset;
  std::wstring pd_snap_path;
  if (safe_active < static_cast<int> (resolved.size ()) &&
      resolved[safe_active].kind == winome::WallpaperKind::Image) {
    std::unique_ptr<DecodedWallpaperBytes> pd_bytes;
    auto cache_hit = [&] (const DecodedWallpaperKey &k) -> bool {
      pd_asset = find_cached_wallpaper_asset (k);
      return pd_asset != nullptr;
    };
    if (capture_paint_desktop_bytes (mon_rect, target_w, target_h, is_primary,
                                     cache_hit, &pd_snap_path, &pd_key,
                                     &pd_bytes)) {
      if (!pd_asset && pd_bytes)
        pd_asset = materialize_wallpaper_asset (*pd_bytes);
      have_paint_desktop = (pd_asset != nullptr);
    }
  }

  for (size_t i = 0; i < resolved.size () && i < guids.size (); ++i) {
    auto rw = resolved[i];
    std::shared_ptr<WallpaperAsset> asset;
    if (have_paint_desktop && rw.kind == winome::WallpaperKind::Image &&
        (static_cast<int> (i) == safe_active || !rw.per_desktop)) {
      rw.fit = winome::WallpaperFit::Fill;
      if (is_primary && !pd_snap_path.empty ())
        rw.path = pd_snap_path;
      asset = pd_asset;
    } else if (rw.kind == winome::WallpaperKind::Image && !rw.path.empty ()) {
      const int req_w =
          (rw.fit == winome::WallpaperFit::Span) ? span_w : target_w;
      const int req_h =
          (rw.fit == winome::WallpaperFit::Span) ? span_h : target_h;
      DecodedWallpaperKey dkey = stat_wallpaper_key (rw.path, req_w, req_h);
      asset = find_cached_wallpaper_asset (dkey);
      if (!asset && dkey.valid) {
        if (auto bytes = decode_wallpaper_file_bytes (dkey, rw.color_rgb))
          asset = materialize_wallpaper_asset (*bytes);
      }
    }
    const WorkspaceWallpaperKey wkey{
        winome::format_guid_braced_upper (guids[i]), mon_id};
    upsert_workspace_wallpaper_slot (wkey, rw, asset);
    if (static_cast<int> (i) == safe_active) {
      g_fallback_wallpaper_asset = asset;
      g_fallback_wallpaper_resolved = rw;
      const bool has_stat = (asset && asset->key.valid);
      const FILETIME cur_mtime = has_stat ? asset->key.mtime : FILETIME{};
      const uint64_t cur_size = has_stat ? asset->key.size : 0;
      const bool wp_diff =
          !g_has_emitted_wp_baseline ||
          rw.kind != g_last_emitted_wp_kind ||
          rw.path != g_last_emitted_wp_path ||
          rw.color_rgb != g_last_emitted_wp_color ||
          (has_stat &&
           (cur_mtime.dwLowDateTime != g_last_emitted_wp_mtime.dwLowDateTime ||
            cur_mtime.dwHighDateTime != g_last_emitted_wp_mtime.dwHighDateTime ||
            cur_size != g_last_emitted_wp_size));
      const bool was_initialized = g_has_emitted_wp_baseline;
      g_has_emitted_wp_baseline = true;
      g_last_emitted_wp_kind = rw.kind;
      g_last_emitted_wp_path = rw.path;
      g_last_emitted_wp_color = rw.color_rgb;
      g_last_emitted_wp_mtime = cur_mtime;
      g_last_emitted_wp_size = cur_size;
      const std::string wp_utf8 = overview_wide_to_utf8 (rw.path);
      if (!was_initialized) {
        winome::plugin_host_set_wallpaper_context (wp_utf8);
      } else if (wp_diff) {
        winome::plugin_host_emit_wallpaper_changed (
            overview_wide_to_utf8 (mon_id), wp_utf8, rw.color_rgb);
      }
    }
  }
  prune_unused_wallpaper_assets (1);
  g_wallpaper_last_validated_us = g_get_monotonic_time ();
}

struct AsyncMonitorProbeSpec {
  HMONITOR monitor = nullptr;
  RECT monitor_rect{};
  std::vector<GUID> guids;
  int active_index = 0;
};

struct AsyncMonitorResolvedBatch {
  HMONITOR monitor = nullptr;
  std::wstring monitor_id;
  std::vector<GUID> guids;
  std::vector<winome::ResolvedWallpaper> resolved;
  std::vector<DecodedWallpaperKey> asset_keys;
  int active_index = 0;
};

struct AsyncWallpaperBatchResult {
  std::shared_ptr<std::atomic<bool>> alive;
  uint64_t seq = 0;
  bool force_decode = false;
  bool only_if_changed = false;
  std::vector<std::unique_ptr<DecodedWallpaperBytes>> decoded;
  std::vector<AsyncMonitorResolvedBatch> monitors;
};

static std::atomic<bool> g_wallpaper_refresh_in_flight{false};
static std::atomic<bool> g_wallpaper_refresh_pending{false};
static std::atomic<bool> g_wallpaper_refresh_pending_force{false};
static std::atomic<bool> g_wallpaper_refresh_pending_only_changed{true};
static std::atomic<uint64_t> g_wallpaper_batch_next_seq{0};
static uint64_t g_wallpaper_batch_committed_seq = 0;
static guint g_wallpaper_open_validate_timer = 0;
static guint g_wallpaper_sync_defer_timer = 0;
static bool g_wallpaper_sync_defer_redraw = false;

static void start_workspace_wallpapers_refresh_async (bool force_decode,
                                                      bool only_if_changed);
static void sync_all_open_views_wallpapers (bool redraw_all);
static bool any_view_animating (void);

static gboolean
deferred_open_wallpaper_validate_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_wallpaper_open_validate_timer = 0;
  if (!g_global_initialized)
    return G_SOURCE_REMOVE;
  if (any_view_animating ()) {
    g_wallpaper_open_validate_timer = g_timeout_add_full (
        G_PRIORITY_LOW, 120, deferred_open_wallpaper_validate_cb, nullptr,
        nullptr);
    return G_SOURCE_REMOVE;
  }
  start_workspace_wallpapers_refresh_async (false, true);
  return G_SOURCE_REMOVE;
}

static void
schedule_open_wallpaper_validate_async (guint delay_ms)
{
  if (!g_global_initialized || g_wallpaper_open_validate_timer != 0)
    return;
  g_wallpaper_open_validate_timer = g_timeout_add_full (
      G_PRIORITY_LOW, delay_ms, deferred_open_wallpaper_validate_cb, nullptr,
      nullptr);
}

static gboolean
deferred_wallpaper_sync_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_wallpaper_sync_defer_timer = 0;
  if (!g_global_initialized)
    return G_SOURCE_REMOVE;
  if (any_view_animating ()) {
    g_wallpaper_sync_defer_timer = g_timeout_add_full (
        G_PRIORITY_LOW, 60, deferred_wallpaper_sync_cb, nullptr, nullptr);
    return G_SOURCE_REMOVE;
  }
  const bool redraw = g_wallpaper_sync_defer_redraw;
  g_wallpaper_sync_defer_redraw = false;
  sync_all_open_views_wallpapers (redraw);
  return G_SOURCE_REMOVE;
}

static gboolean
on_async_wallpaper_batch_ready (gpointer user_data)
{
  std::unique_ptr<AsyncWallpaperBatchResult> res (
      static_cast<AsyncWallpaperBatchResult *> (user_data));
  const bool alive = res->alive && res->alive->load (std::memory_order_acquire);
  bool has_gfile_fallback = false;
  for (const auto &item : res->decoded) {
    if (item && item->fallback_from_gfile) {
      has_gfile_fallback = true;
      break;
    }
  }
  if (alive && g_global_initialized && has_gfile_fallback &&
      any_view_animating ()) {
    // Only defer materialization itself when a synchronous GFile decode
    // fallback is required; normal pre-decoded batches wrap GBytes + steal
    // full_cairo in <0.05ms and commit immediately so the next overview_show()
    // never paints a stale wallpaper while only deferring redraws mid-anim.
    g_timeout_add_full (G_PRIORITY_LOW, 60, on_async_wallpaper_batch_ready,
                        res.release (), nullptr);
    return G_SOURCE_REMOVE;
  }
  if (alive && g_global_initialized &&
      res->seq >= g_wallpaper_batch_committed_seq) {
    if (res->seq > g_wallpaper_batch_committed_seq)
      g_wallpaper_batch_committed_seq = res->seq;
    g_wallpaper_last_validated_us = g_get_monotonic_time ();
    std::vector<std::shared_ptr<WallpaperAsset>> newly_materialized;
    newly_materialized.reserve (res->decoded.size ());
    for (const auto &item : res->decoded) {
      if (!item)
        continue;
      if (auto asset = materialize_wallpaper_asset (*item))
        newly_materialized.push_back (std::move (asset));
    }

    auto resolve_asset_for_key =
        [&] (const DecodedWallpaperKey &dkey) -> std::shared_ptr<WallpaperAsset> {
      if (!dkey.valid)
        return nullptr;
      for (const auto &asset : newly_materialized) {
        if (asset && asset->key == dkey)
          return asset;
      }
      return find_cached_wallpaper_asset (dkey);
    };

    bool any_changed = false;
    bool have_primary_wp = false;
    std::wstring primary_wp_mon_id;
    winome::ResolvedWallpaper primary_wp_resolved{};
    DecodedWallpaperKey primary_wp_dkey{};
    const HMONITOR primary_mon = winome::monitor_manager_primary_monitor ();
    std::vector<WorkspaceWallpaperKey> live_slot_keys;
    for (const auto &mb : res->monitors) {
      if (mb.monitor != nullptr && !mb.monitor_id.empty ())
        g_monitor_ids[mb.monitor] = mb.monitor_id;
      const int safe_active =
          (mb.active_index >= 0 &&
           mb.active_index < static_cast<int> (mb.resolved.size ()))
              ? mb.active_index
              : 0;
      for (size_t i = 0; i < mb.resolved.size () && i < mb.guids.size (); ++i) {
        const auto &rw = mb.resolved[i];
        std::shared_ptr<WallpaperAsset> asset;
        if (rw.kind == winome::WallpaperKind::Image &&
            i < mb.asset_keys.size ()) {
          asset = resolve_asset_for_key (mb.asset_keys[i]);
        }
        const WorkspaceWallpaperKey wkey{
            winome::format_guid_braced_upper (mb.guids[i]), mb.monitor_id};
        live_slot_keys.push_back (wkey);
        if (upsert_workspace_wallpaper_slot (wkey, rw, asset))
          any_changed = true;
        if (static_cast<int> (i) == safe_active) {
          g_fallback_wallpaper_asset = asset;
          g_fallback_wallpaper_resolved = rw;
          if (!have_primary_wp ||
              (primary_mon != nullptr && mb.monitor == primary_mon)) {
            have_primary_wp = true;
            primary_wp_mon_id = mb.monitor_id;
            primary_wp_resolved = rw;
            if (i < mb.asset_keys.size ())
              primary_wp_dkey = mb.asset_keys[i];
            else
              primary_wp_dkey = DecodedWallpaperKey{};
          }
        }
      }
    }
    if (have_primary_wp) {
      const bool wp_diff =
          !g_has_emitted_wp_baseline ||
          primary_wp_resolved.kind != g_last_emitted_wp_kind ||
          primary_wp_resolved.path != g_last_emitted_wp_path ||
          primary_wp_resolved.color_rgb != g_last_emitted_wp_color ||
          (primary_wp_dkey.valid &&
           (primary_wp_dkey.mtime.dwLowDateTime !=
                g_last_emitted_wp_mtime.dwLowDateTime ||
            primary_wp_dkey.mtime.dwHighDateTime !=
                g_last_emitted_wp_mtime.dwHighDateTime ||
            primary_wp_dkey.size != g_last_emitted_wp_size));
      const bool was_initialized = g_has_emitted_wp_baseline;
      g_has_emitted_wp_baseline = true;
      g_last_emitted_wp_kind = primary_wp_resolved.kind;
      g_last_emitted_wp_path = primary_wp_resolved.path;
      g_last_emitted_wp_color = primary_wp_resolved.color_rgb;
      if (primary_wp_dkey.valid) {
        g_last_emitted_wp_mtime = primary_wp_dkey.mtime;
        g_last_emitted_wp_size = primary_wp_dkey.size;
      } else {
        g_last_emitted_wp_mtime = FILETIME{};
        g_last_emitted_wp_size = 0;
      }
      const std::string wp_utf8 =
          overview_wide_to_utf8 (primary_wp_resolved.path);
      if (!was_initialized) {
        winome::plugin_host_set_wallpaper_context (wp_utf8);
      } else if (wp_diff) {
        winome::plugin_host_emit_wallpaper_changed (
            overview_wide_to_utf8 (primary_wp_mon_id), wp_utf8,
            primary_wp_resolved.color_rgb);
      }
    }
    // Drop slots for disconnected monitors or removed virtual desktops so
    // their wallpaper assets do not remain pinned in RAM indefinitely.
    if (!live_slot_keys.empty ()) {
      g_workspace_wallpapers.erase (
          std::remove_if (
              g_workspace_wallpapers.begin (), g_workspace_wallpapers.end (),
              [&] (const WorkspaceWallpaperSlot &slot) {
                for (const auto &lk : live_slot_keys) {
                  if (slot.key == lk)
                    return false;
                }
                return true;
              }),
          g_workspace_wallpapers.end ());
    }
    prune_unused_wallpaper_assets (1);

    if (any_changed || !res->only_if_changed) {
      const bool redraw = any_changed || !res->only_if_changed;
      if (any_view_animating ()) {
        g_wallpaper_sync_defer_redraw = g_wallpaper_sync_defer_redraw || redraw;
        if (g_wallpaper_sync_defer_timer == 0) {
          g_wallpaper_sync_defer_timer = g_timeout_add_full (
              G_PRIORITY_LOW, 60, deferred_wallpaper_sync_cb, nullptr, nullptr);
        }
      } else {
        sync_all_open_views_wallpapers (redraw);
      }
    }
  }

  if (alive && g_global_initialized &&
      g_wallpaper_refresh_pending.exchange (false, std::memory_order_acq_rel)) {
    const bool p_force =
        g_wallpaper_refresh_pending_force.exchange (false, std::memory_order_acq_rel);
    const bool p_only_changed = g_wallpaper_refresh_pending_only_changed.exchange (
        true, std::memory_order_acq_rel);
    start_workspace_wallpapers_refresh_async (p_force, p_only_changed);
  }
  return G_SOURCE_REMOVE;
}

static void
collect_wallpaper_probe_targets (std::vector<AsyncMonitorProbeSpec> *out_specs);

static void
start_workspace_wallpapers_refresh_async (bool force_decode,
                                          bool only_if_changed)
{
  if (!g_overview_alive)
    return;
  if (g_wallpaper_refresh_in_flight.exchange (true, std::memory_order_acq_rel)) {
    if (force_decode)
      g_wallpaper_refresh_pending_force.store (true, std::memory_order_release);
    if (!only_if_changed)
      g_wallpaper_refresh_pending_only_changed.store (false, std::memory_order_release);
    g_wallpaper_refresh_pending.store (true, std::memory_order_release);
    return;
  }

  std::vector<AsyncMonitorProbeSpec> specs;
  collect_wallpaper_probe_targets (&specs);
  if (specs.empty ()) {
    g_wallpaper_refresh_in_flight.store (false, std::memory_order_release);
    return;
  }

  int target_w = 0, target_h = 0, span_w = 0, span_h = 0;
  compute_wallpaper_target_size (&target_w, &target_h, &span_w, &span_h);

  std::vector<DecodedWallpaperKey> cached_keys;
  if (!force_decode) {
    cached_keys.reserve (g_wallpaper_assets.size ());
    for (const auto &asset : g_wallpaper_assets) {
      if (asset && asset->key.valid)
        cached_keys.push_back (asset->key);
    }
  }

  const HMONITOR primary_mon_hint = winome::monitor_manager_primary_monitor ();
  std::shared_ptr<std::atomic<bool>> alive = g_overview_alive;
  std::thread ([alive, specs = std::move (specs),
                cached_keys = std::move (cached_keys), primary_mon_hint,
                target_w, target_h, span_w, span_h, force_decode,
                only_if_changed] () mutable {
    struct RefreshResetGuard {
      ~RefreshResetGuard () {
        g_wallpaper_refresh_in_flight.store (false, std::memory_order_release);
      }
    } reset_guard;
    // Run wallpaper decode/downscale below normal priority so it never steals
    // CPU slices from the 60fps GTK Overview animation thread.
    SetThreadPriority (GetCurrentThread (), THREAD_PRIORITY_BELOW_NORMAL);
    if (!alive->load (std::memory_order_acquire))
      return;

    auto batch = std::make_unique<AsyncWallpaperBatchResult> ();
    batch->alive = alive;
    batch->seq = g_wallpaper_batch_next_seq.fetch_add (1, std::memory_order_acq_rel) + 1;
    batch->force_decode = force_decode;
    batch->only_if_changed = only_if_changed;

    auto key_already_available = [&] (const DecodedWallpaperKey &k) -> bool {
      if (!force_decode) {
        for (const auto &ck : cached_keys) {
          if (ck == k)
            return true;
        }
      }
      for (const auto &db : batch->decoded) {
        if (db && db->key == k)
          return true;
      }
      return false;
    };

    for (const auto &sp : specs) {
      if (!alive->load (std::memory_order_acquire))
        return;
      std::vector<GUID> query_guids = sp.guids;
      if (query_guids.empty ())
        query_guids.push_back (GUID{});

      AsyncMonitorResolvedBatch mb;
      mb.monitor = sp.monitor;
      mb.guids = query_guids;
      mb.active_index = sp.active_index;
      mb.resolved = winome::resolve_workspace_wallpapers (
          sp.monitor_rect, query_guids, sp.active_index, &mb.monitor_id);
      mb.asset_keys.resize (mb.resolved.size ());

      const int safe_active =
          (sp.active_index >= 0 &&
           sp.active_index < static_cast<int> (mb.resolved.size ()))
              ? sp.active_index
              : 0;
      const bool is_primary =
          (primary_mon_hint == nullptr || sp.monitor == nullptr ||
           sp.monitor == primary_mon_hint || specs.size () == 1);

      bool have_paint_desktop = false;
      DecodedWallpaperKey pd_key{};
      std::wstring pd_snap_path;
      if (safe_active < static_cast<int> (mb.resolved.size ()) &&
          mb.resolved[safe_active].kind == winome::WallpaperKind::Image) {
        std::unique_ptr<DecodedWallpaperBytes> pd_bytes;
        if (capture_paint_desktop_bytes (sp.monitor_rect, target_w, target_h,
                                         is_primary, key_already_available,
                                         &pd_snap_path, &pd_key, &pd_bytes)) {
          have_paint_desktop = true;
          if (pd_bytes)
            batch->decoded.push_back (std::move (pd_bytes));
        }
      }

      for (size_t i = 0; i < mb.resolved.size (); ++i) {
        auto &rw = mb.resolved[i];
        if (rw.kind != winome::WallpaperKind::Image)
          continue;
        if (have_paint_desktop &&
            (static_cast<int> (i) == safe_active || !rw.per_desktop)) {
          rw.fit = winome::WallpaperFit::Fill;
          if (is_primary && !pd_snap_path.empty ())
            rw.path = pd_snap_path;
          mb.asset_keys[i] = pd_key;
          continue;
        }
        if (rw.path.empty ())
          continue;
        const int req_w =
            (rw.fit == winome::WallpaperFit::Span) ? span_w : target_w;
        const int req_h =
            (rw.fit == winome::WallpaperFit::Span) ? span_h : target_h;
        DecodedWallpaperKey dkey =
            stat_wallpaper_key (rw.path, req_w, req_h);
        if (!dkey.valid)
          continue;
        mb.asset_keys[i] = dkey;
        if (!key_already_available (dkey)) {
          if (auto bytes = decode_wallpaper_file_bytes (dkey, rw.color_rgb))
            batch->decoded.push_back (std::move (bytes));
        }
      }
      batch->monitors.push_back (std::move (mb));
    }

    if (!alive->load (std::memory_order_acquire))
      return;
    g_idle_add_full (G_PRIORITY_LOW, on_async_wallpaper_batch_ready,
                     batch.release (), nullptr);
  }).detach ();
}

static void
start_wallpaper_prewarm_async (void)
{
  if (has_warm_wallpaper_cache ())
    return;
  start_workspace_wallpapers_refresh_async (false, false);
}


// --- chrome windows (close button, app icon, window caption) ----------------

static bool
is_visible_hwnd (HWND hwnd)
{
  return hwnd != nullptr && IsWindow (hwnd) && IsWindowVisible (hwnd);
}

static constexpr const wchar_t *kChromeOrigProcProp =
    L"WinomeChromeOrigWndProc";

static std::string
hwnd_class_utf8_diag (HWND h)
{
  if (h == nullptr || !IsWindow (h))
    return "<null>";
  wchar_t cls[96] = L"";
  if (GetClassNameW (h, cls, 96) <= 0)
    return "<unknown>";
  std::string u8 = wide_to_utf8 (cls);
  return u8.empty () ? "<empty>" : u8;
}

static bool
is_overview_chrome_or_panel_hwnd (HWND h)
{
  return h != nullptr &&
         (h == g_chrome_hwnd || h == l5_chrome_hwnd () ||
          is_any_panel_hwnd (h));
}

static constexpr const wchar_t *kChromeHooksProp =
    L"WinomeChromeHooksPtr";

struct ChromeSurfaceHooks {
  GtkWidget **window;
  HWND *hwnd;
  guint layout_idle;
  guint reenable_idle;
  guint reenable_fallback_timer;
  bool pending_reenable;
  GdkFrameClock *frame_clock;
  gulong after_paint_id;
  void (*apply_want) (void);
  const RECT *want_rect = nullptr;
  bool pending_uncloak = false;
};

static LRESULT CALLBACK
chrome_subclass_wndproc (HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  WNDPROC orig = reinterpret_cast<WNDPROC> (
      GetPropW (hwnd, kChromeOrigProcProp));
  if (msg == WM_MOUSEACTIVATE)
    return MA_NOACTIVATE;
  if (msg == WM_NCACTIVATE && wParam != FALSE)
    return FALSE;
  if (msg == WM_STYLECHANGING && wParam == static_cast<WPARAM> (GWL_EXSTYLE) &&
      lParam != 0) {
    auto *ss = reinterpret_cast<STYLESTRUCT *> (lParam);
    ss->styleNew = (ss->styleNew | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW) &
                   ~WS_EX_APPWINDOW;
  }
  if (msg == WM_WINDOWPOSCHANGING && lParam != 0) {
    auto *wp = reinterpret_cast<WINDOWPOS *> (lParam);
    wp->flags |= SWP_NOACTIVATE | SWP_NOOWNERZORDER;
    auto *hooks = reinterpret_cast<ChromeSurfaceHooks *> (
        GetPropW (hwnd, kChromeHooksProp));
    if (hooks != nullptr && hooks->want_rect != nullptr &&
        (wp->flags & SWP_HIDEWINDOW) == 0) {
      const RECT want = *hooks->want_rect;
      const int want_w = want.right - want.left;
      const int want_h = want.bottom - want.top;
      if (want_w > 0 && want_h > 0) {
        wp->x = want.left;
        wp->y = want.top;
        wp->cx = want_w;
        wp->cy = want_h;
        wp->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
      }
    }
  }
  if ((msg == WM_ACTIVATE && LOWORD (wParam) != WA_INACTIVE) ||
      msg == WM_SETFOCUS) {
    OverviewView *ov = active_chrome_or_focused_view ();
    if (ov != nullptr && view_can_auto_focus_search (ov)) {
      HWND ov_hwnd = view_hwnd (ov);
      if (ov_hwnd != nullptr && IsWindow (ov_hwnd)) {
        if (GetForegroundWindow () != ov_hwnd) {
          if (debug_get_flags ().zorder_trace) {
            g_print ("[ov-focus] blocked chrome activation hwnd=%p msg=0x%x\n",
                     static_cast<void *> (hwnd), msg);
          }
          SetForegroundWindow (ov_hwnd);
        } else if (GetFocus () != ov_hwnd) {
          SetFocus (ov_hwnd);
        }
        return 0;
      }
    }
  }
  if (msg == WM_NCDESTROY) {
    RemovePropW (hwnd, kChromeOrigProcProp);
    RemovePropW (hwnd, kChromeHooksProp);
    if (orig != nullptr &&
        GetWindowLongPtrW (hwnd, GWLP_WNDPROC) ==
            reinterpret_cast<LONG_PTR> (chrome_subclass_wndproc)) {
      SetWindowLongPtrW (hwnd, GWLP_WNDPROC,
                         reinterpret_cast<LONG_PTR> (orig));
    }
  }
  return orig != nullptr ? CallWindowProcW (orig, hwnd, msg, wParam, lParam)
                         : DefWindowProcW (hwnd, msg, wParam, lParam);
}

static void
ensure_chrome_subclass (HWND hwnd, ChromeSurfaceHooks *hooks)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  if (hooks != nullptr)
    SetPropW (hwnd, kChromeHooksProp, reinterpret_cast<HANDLE> (hooks));
  if (GetPropW (hwnd, kChromeOrigProcProp) != nullptr)
    return;
  WNDPROC cur = reinterpret_cast<WNDPROC> (
      GetWindowLongPtrW (hwnd, GWLP_WNDPROC));
  if (cur != nullptr && cur != chrome_subclass_wndproc) {
    SetPropW (hwnd, kChromeOrigProcProp, reinterpret_cast<HANDLE> (cur));
    SetWindowLongPtrW (hwnd, GWLP_WNDPROC,
                       reinterpret_cast<LONG_PTR> (chrome_subclass_wndproc));
  }
}

static void
chrome_apply_base_ex_styles (HWND hwnd)
{
  LONG_PTR ex = GetWindowLongPtrW (hwnd, GWL_EXSTYLE);
  LONG_PTR want = (ex | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW) &
                  ~WS_EX_APPWINDOW;
  if (want != ex)
    SetWindowLongPtrW (hwnd, GWL_EXSTYLE, want);
}

static void
ensure_hwnd_topmost (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  if ((GetWindowLongPtrW (hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
    SetWindowPos (hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                  SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                      SWP_NOOWNERZORDER);
  }
}

static void
chrome_bind_owner (HWND hwnd)
{
  // Keep chrome popups unowned (GWLP_HWNDPARENT == 0): restack_locked()
  // explicitly manages the topmost z-order chain (popover > panel > chrome >
  // overview), and Win32 owner-child z-order coupling would otherwise drag
  // g_overview_hwnd above g_panel_hwnd whenever GDK or SetForegroundWindow
  // touches any window in the group without SWP_NOOWNERZORDER.
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  if (GetWindowLongPtrW (hwnd, GWLP_HWNDPARENT) != 0)
    SetWindowLongPtrW (hwnd, GWLP_HWNDPARENT, 0);
}

static HWND active_folder_hwnd (void);

static void
chrome_detach_owners (void)
{
  HWND chrome_hwnds[] = {active_folder_hwnd (), g_chrome_hwnd, l5_chrome_hwnd ()};
  for (HWND ch : chrome_hwnds) {
    if (ch != nullptr && IsWindow (ch) &&
        GetWindowLongPtrW (ch, GWLP_HWNDPARENT) != 0) {
      SetWindowLongPtrW (ch, GWLP_HWNDPARENT, 0);
    }
  }
}

static void
chrome_window_apply_want (GtkWidget *win, HWND hwnd, const RECT &want,
                          HWND insert_after)
{
  if (win == nullptr || !gtk_widget_get_visible (win) ||
      hwnd == nullptr || !IsWindow (hwnd))
    return;

  chrome_apply_base_ex_styles (hwnd);
  chrome_bind_owner (hwnd);
  ensure_hwnd_topmost (hwnd);

  int want_w = want.right - want.left;
  int want_h = want.bottom - want.top;
  if (want_w <= 0 || want_h <= 0)
    return;

  HWND after = (insert_after != nullptr && IsWindow (insert_after))
                   ? insert_after
                   : HWND_TOPMOST;
  RECT cur{};
  bool same_rect = GetWindowRect (hwnd, &cur) &&
                   cur.left == want.left && cur.top == want.top &&
                   cur.right == want.right && cur.bottom == want.bottom;
  bool vis = IsWindowVisible (hwnd) != FALSE;
  HWND prev = GetWindow (hwnd, GW_HWNDPREV);
  bool same_z = (after == HWND_TOPMOST) ? (prev == nullptr) : (prev == after);
  if (!same_rect || !vis || !same_z) {
    UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER |
                 (vis ? 0 : SWP_SHOWWINDOW) |
                 (same_rect ? (SWP_NOMOVE | SWP_NOSIZE) : 0);
    SetWindowPos (hwnd, after, want.left, want.top, want_w, want_h, flags);
  }
}

static void
chrome_finish_reenable (ChromeSurfaceHooks *hooks)
{
  if (hooks->reenable_idle != 0) {
    g_source_remove (hooks->reenable_idle);
    hooks->reenable_idle = 0;
  }
  if (hooks->reenable_fallback_timer != 0) {
    g_source_remove (hooks->reenable_fallback_timer);
    hooks->reenable_fallback_timer = 0;
  }
  hooks->pending_reenable = false;
  if (hooks->pending_uncloak && hooks->hwnd != nullptr &&
      *hooks->hwnd != nullptr && IsWindow (*hooks->hwnd) &&
      hooks->window != nullptr && *hooks->window != nullptr &&
      gtk_widget_get_visible (*hooks->window)) {
    set_hwnd_cloaked (*hooks->hwnd, false);
    hooks->pending_uncloak = false;
  }
  if (hooks->hwnd != nullptr && *hooks->hwnd != nullptr &&
      IsWindow (*hooks->hwnd) && !IsWindowEnabled (*hooks->hwnd)) {
    EnableWindow (*hooks->hwnd, TRUE);
  }
}

static gboolean
chrome_reenable_idle_cb (gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  hooks->reenable_idle = 0;
  chrome_finish_reenable (hooks);
  return G_SOURCE_REMOVE;
}

static gboolean
chrome_reenable_fallback_cb (gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  hooks->reenable_fallback_timer = 0;
  chrome_finish_reenable (hooks);
  return G_SOURCE_REMOVE;
}

static void
chrome_schedule_reenable (ChromeSurfaceHooks *hooks)
{
  if (hooks->pending_reenable && hooks->reenable_idle == 0) {
    // Schedule strictly below GDK_PRIORITY_REDRAW (120) so GDK4 finishes
    // its frame-clock paint/ShowWindow pass before WS_DISABLED is cleared.
    hooks->reenable_idle = g_idle_add_full (
        G_PRIORITY_DEFAULT_IDLE, chrome_reenable_idle_cb, hooks, nullptr);
  }
}

static void
chrome_disconnect_after_paint (ChromeSurfaceHooks *hooks)
{
  if (hooks->frame_clock != nullptr && hooks->after_paint_id != 0)
    g_signal_handler_disconnect (hooks->frame_clock, hooks->after_paint_id);
  hooks->frame_clock = nullptr;
  hooks->after_paint_id = 0;
}

static void
on_chrome_after_paint (GdkFrameClock *clock G_GNUC_UNUSED, gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  if (hooks->window != nullptr && *hooks->window != nullptr &&
      gtk_widget_get_visible (*hooks->window)) {
    if (hooks->apply_want != nullptr)
      hooks->apply_want ();
    if (hooks->pending_uncloak && hooks->hwnd != nullptr &&
        *hooks->hwnd != nullptr && IsWindow (*hooks->hwnd)) {
      set_hwnd_cloaked (*hooks->hwnd, false);
      hooks->pending_uncloak = false;
    }
  }
  if (hooks->pending_reenable)
    chrome_schedule_reenable (hooks);
}

static void
chrome_ensure_after_paint_hook (ChromeSurfaceHooks *hooks)
{
  if (hooks == nullptr || hooks->window == nullptr || *hooks->window == nullptr)
    return;
  GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (*hooks->window));
  GdkFrameClock *clock =
      surf != nullptr ? gdk_surface_get_frame_clock (surf) : nullptr;
  if (clock == nullptr)
    return;
  if (hooks->frame_clock == clock && hooks->after_paint_id != 0)
    return;
  chrome_disconnect_after_paint (hooks);
  hooks->frame_clock = clock;
  hooks->after_paint_id = g_signal_connect (
      clock, "after-paint", G_CALLBACK (on_chrome_after_paint), hooks);
}

static gboolean
chrome_surface_idle_cb (gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  hooks->layout_idle = 0;
  if (*hooks->window != nullptr && gtk_widget_get_visible (*hooks->window) &&
      !hooks->pending_uncloak) {
    hooks->apply_want ();
    restack_locked ();
  }
  return G_SOURCE_REMOVE;
}

static void
chrome_schedule_apply (ChromeSurfaceHooks *hooks)
{
  if (hooks->layout_idle != 0)
    return;
  hooks->layout_idle = g_idle_add_full (
      G_PRIORITY_HIGH_IDLE, chrome_surface_idle_cb, hooks, nullptr);
}

static void
chrome_cancel_apply (ChromeSurfaceHooks *hooks)
{
  if (hooks->layout_idle != 0) {
    g_source_remove (hooks->layout_idle);
    hooks->layout_idle = 0;
  }
  chrome_finish_reenable (hooks);
}

static void
on_chrome_surface_layout (GdkSurface *surface G_GNUC_UNUSED,
                          int width G_GNUC_UNUSED,
                          int height G_GNUC_UNUSED,
                          gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  if (*hooks->window != nullptr && gtk_widget_get_visible (*hooks->window))
    chrome_schedule_apply (hooks);
}

static void
chrome_present_window (ChromeSurfaceHooks *hooks)
{
  if (hooks == nullptr || hooks->window == nullptr || *hooks->window == nullptr)
    return;
  GtkWidget *win = *hooks->window;
  if (!gtk_widget_get_realized (win))
    gtk_widget_realize (win);
  if (!gtk_widget_get_visible (win)) {
    // GDK4's Win32 backend defers ShowWindow(SW_SHOWNORMAL) to its frame-clock
    // paint tick (GDK_PRIORITY_REDRAW = 120), which ignores WS_EX_NOACTIVATE
    // and initially places the HWND using GDK's stale cached coordinates.
    // Cloak across the first paint while keeping WS_DISABLED and pinning
    // want_rect in WM_WINDOWPOSCHANGING, then apply_want + uncloak in
    // after-paint so the close/icon/caption never flashes at a stale location.
    if (hooks->reenable_idle != 0) {
      g_source_remove (hooks->reenable_idle);
      hooks->reenable_idle = 0;
    }
    if (hooks->reenable_fallback_timer != 0) {
      g_source_remove (hooks->reenable_fallback_timer);
      hooks->reenable_fallback_timer = 0;
    }
    if (GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (win))) {
      HWND hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surf));
      if (hooks->hwnd != nullptr)
        *hooks->hwnd = hwnd;
      if (hwnd != nullptr && IsWindow (hwnd)) {
        chrome_apply_base_ex_styles (hwnd);
        chrome_bind_owner (hwnd);
        ensure_hwnd_topmost (hwnd);
        set_hwnd_cloaked (hwnd, true);
        hooks->pending_uncloak = true;
        if (hooks->want_rect != nullptr) {
          const RECT &wr = *hooks->want_rect;
          if (wr.right > wr.left && wr.bottom > wr.top) {
            SetWindowPos (hwnd, HWND_TOPMOST, wr.left, wr.top,
                          wr.right - wr.left, wr.bottom - wr.top,
                          SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOZORDER);
          }
        }
        if (IsWindowEnabled (hwnd) != FALSE)
          EnableWindow (hwnd, FALSE);
      }
    }
    hooks->pending_reenable = true;
    hooks->reenable_fallback_timer =
        g_timeout_add (160, chrome_reenable_fallback_cb, hooks);
    gtk_widget_set_visible (win, TRUE);
    gtk_widget_queue_draw (win);
    chrome_ensure_after_paint_hook (hooks);
    return;
  }
  if (hooks->pending_uncloak)
    return;
  if (hooks->apply_want != nullptr)
    hooks->apply_want ();
}

static void
on_chrome_window_realize (GtkWidget *widget, gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (widget));
  if (surface == nullptr)
    return;
  HWND hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surface));
  *hooks->hwnd = hwnd;
  chrome_apply_base_ex_styles (hwnd);
  harden_shell_overlay_hwnd (hwnd);
  ensure_chrome_subclass (hwnd, hooks);
  chrome_bind_owner (hwnd);
  ensure_hwnd_topmost (hwnd);
  winome::vd::pin_window_async (hwnd);
  g_signal_connect (surface, "layout", G_CALLBACK (on_chrome_surface_layout),
                    hooks);
}

static void
on_chrome_window_map (GtkWidget *widget G_GNUC_UNUSED, gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  chrome_ensure_after_paint_hook (hooks);
  chrome_schedule_apply (hooks);
}

static GtkWidget *
make_chrome_toplevel (ChromeSurfaceHooks *hooks)
{
  GtkWidget *win = gtk_window_new ();
  gtk_window_set_title (GTK_WINDOW (win), "WINOME Overview Chrome");
  gtk_window_set_decorated (GTK_WINDOW (win), FALSE);
  gtk_window_set_resizable (GTK_WINDOW (win), FALSE);
  gtk_window_set_hide_on_close (GTK_WINDOW (win), TRUE);
  gtk_widget_set_focusable (win, FALSE);
  gtk_widget_add_css_class (win, "winome-overview-chrome");
  install_bundled_fonts (win);
  g_signal_connect (win, "realize", G_CALLBACK (on_chrome_window_realize),
                    hooks);
  g_signal_connect (win, "map", G_CALLBACK (on_chrome_window_map), hooks);
  g_signal_connect (
      win, "close-request",
      G_CALLBACK (+[] (GtkWindow *w, gpointer ud G_GNUC_UNUSED) -> gboolean {
        gtk_widget_set_visible (GTK_WIDGET (w), FALSE);
        return TRUE;
      }),
      nullptr);
  return win;
}

static void
attach_chrome_hover_motion (GtkWidget *widget);
static gboolean
on_chrome_scroll_cb (GtkEventControllerScroll *ctrl, double dx, double dy,
                     gpointer user_data);

static void
attach_chrome_hover_motion (GtkWidget *widget)
{
  GtkEventController *motion = gtk_event_controller_motion_new ();
  g_signal_connect (motion, "enter",
                    G_CALLBACK (+[] (GtkEventControllerMotion *m G_GNUC_UNUSED,
                                     double x G_GNUC_UNUSED,
                                     double y G_GNUC_UNUSED,
                                     gpointer d G_GNUC_UNUSED) {
                      chrome_keep_hover_alive ();
                    }),
                    nullptr);
  g_signal_connect (motion, "motion",
                    G_CALLBACK (+[] (GtkEventControllerMotion *m G_GNUC_UNUSED,
                                     double x G_GNUC_UNUSED,
                                     double y G_GNUC_UNUSED,
                                     gpointer d G_GNUC_UNUSED) {
                      chrome_keep_hover_alive ();
                    }),
                    nullptr);
  g_signal_connect (motion, "leave",
                    G_CALLBACK (+[] (GtkEventControllerMotion *m G_GNUC_UNUSED,
                                     gpointer d G_GNUC_UNUSED) {
                      chrome_schedule_hover_idle_hide ();
                    }),
                    nullptr);
  gtk_widget_add_controller (widget, motion);

  GtkEventController *scroll = gtk_event_controller_scroll_new (
      GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
  g_signal_connect (scroll, "scroll", G_CALLBACK (on_chrome_scroll_cb), nullptr);
  gtk_widget_add_controller (widget, scroll);
}

static bool
cursor_over_chrome_window (void)
{
  POINT pt;
  if (!GetCursorPos (&pt))
    return false;
  if (is_visible_hwnd (g_chrome_hwnd)) {
    RECT r{};
    if (GetWindowRect (g_chrome_hwnd, &r) && PtInRect (&r, pt) != FALSE)
      return true;
  }
  const RECT icon_rc =
      g_l5_chrome.slot_screen_rect (DCompOverviewChromeHost::Slot::Icon);
  if (icon_rc.right > icon_rc.left && PtInRect (&icon_rc, pt) != FALSE)
    return true;
  const RECT cap_rc =
      g_l5_chrome.slot_screen_rect (DCompOverviewChromeHost::Slot::Caption);
  if (cap_rc.right > cap_rc.left && PtInRect (&cap_rc, pt) != FALSE)
    return true;
  return false;
}


// Synchronize Windows virtual desktops with GNOME Shell's dynamic workspace
// rules (windowManager.js WorkspaceTracker._checkWorkspaces):
// - Minimum 2 workspaces at all times (1 workspace -> 2 workspaces on startup).
// - Always 1 trailing empty workspace at the end (if last workspace has a
//   window, append a new empty workspace).
// - Any empty intermediate or extra trailing workspace is removed.
static bool g_in_dynamic_ws_sync = false;

struct SharedOpenSnapshot {
  bool valid = false;
  ws::MultiMonitorWorkspaceMode mode = ws::MultiMonitorWorkspaceMode::Span;
  std::vector<vd::DesktopInfo> desktops;
  int active_index = -1;
  std::vector<OvWindowInfo> global_windows;  // global screen coordinates
  std::vector<HMONITOR> window_monitors;
  std::vector<int> window_desktops;
  std::vector<DWORD> window_cloaked;
  std::unordered_map<HWND, int> hwnd_desktop_map;
};

static SharedOpenSnapshot
capture_shared_open_snapshot (void)
{
  const gint64 snap_t0 = g_get_monotonic_time ();
  SharedOpenSnapshot snap{};
  snap.mode = ws::effective_mode ();
  if (snap.mode == ws::MultiMonitorWorkspaceMode::Independent) {
    // Reconcile Independent workspace model ONCE across all monitors and
    // perform ONE global EnumWindows pass so linked multi-monitor opening
    // avoids 2*N redundant EnumWindows + OpenProcess passes.
    ws::sync_dynamic_workspaces_all ();
    std::vector<OvWindowInfo> raw_global;
    EnumContext ctx{nullptr, RECT{0, 0, 0, 0}, &raw_global, false, true,
                    winome::get_config ().overview_window_blacklist, false};
    EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));
    snap.global_windows.reserve (raw_global.size ());
    snap.window_monitors.reserve (raw_global.size ());
    snap.window_desktops.reserve (raw_global.size ());
    snap.window_cloaked.reserve (raw_global.size ());
    for (const OvWindowInfo &w : raw_global) {
      HMONITOR mon = resolve_window_monitor_for_overview (w.hwnd, w.rect);
      const int d = ws::window_workspace (w.hwnd, mon);
      if (d < 0)
        continue;
      snap.global_windows.push_back (w);
      snap.window_monitors.push_back (mon);
      snap.window_desktops.push_back (d);
      snap.window_cloaked.push_back (0);
      snap.hwnd_desktop_map[w.hwnd] = d;
    }
    snap.valid = true;
    return snap;
  }

  // Single global EnumWindows + single batched COM roundtrip across ALL
  // monitors so linked multi-monitor opening never repeats N COM queries.
  std::vector<OvWindowInfo> raw_global;
  EnumContext ctx{nullptr, RECT{0, 0, 0, 0}, &raw_global, false, true,
                  winome::get_config ().overview_window_blacklist, false};
  EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));
  const gint64 snap_t_enum = g_get_monotonic_time ();

  std::vector<HWND> hwnds;
  hwnds.reserve (raw_global.size ());
  for (const OvWindowInfo &w : raw_global)
    hwnds.push_back (w.hwnd);

  std::vector<vd::DesktopInfo> ds;
  int active_idx = -1;
  std::vector<int> raw_desks;
  vd::query_desktops_and_windows_batch (hwnds, &ds, &active_idx, &raw_desks);
  const gint64 snap_t_vd = g_get_monotonic_time ();

  std::vector<int> global_counts (ds.size (), 0);
  snap.global_windows.reserve (raw_global.size ());
  snap.window_monitors.reserve (raw_global.size ());
  snap.window_desktops.reserve (raw_global.size ());
  snap.window_cloaked.reserve (raw_global.size ());
  snap.hwnd_desktop_map.reserve (raw_global.size ());

  for (size_t i = 0; i < raw_global.size (); ++i) {
    const OvWindowInfo &w = raw_global[i];
    const int d = (i < raw_desks.size () && !ds.empty ()) ? raw_desks[i] : -1;
    const DWORD cloaked = window_cloaked_flags (w.hwnd);
    if (cloaked != 0 && (ds.empty () || d < 0))
      continue;
    if (d >= 0 && d < static_cast<int> (global_counts.size ()))
      ++global_counts[static_cast<size_t> (d)];
    snap.global_windows.push_back (w);
    snap.window_monitors.push_back (
        resolve_window_monitor_for_overview (w.hwnd, w.rect));
    snap.window_desktops.push_back (d);
    snap.window_cloaked.push_back (cloaked);
    if (d >= 0)
      snap.hwnd_desktop_map[w.hwnd] = d;
  }

  const bool can_manage =
      !ds.empty () &&
      vd::vtable_slots_for_build (vd::windows_build_number ())
          .can_manage_desktops;
  bool changed = false;
  if (can_manage) {
    DynamicWorkspacePlan plan =
        compute_dynamic_workspace_plan (global_counts, active_idx);
    const bool defer_prune = ws::is_defer_dynamic_prune ();
    g_in_dynamic_ws_sync = true;
    for (int a = 0; a < plan.append_count; ++a) {
      if (vd::create_desktop ())
        changed = true;
    }
    if (!defer_prune) {
      for (int rm_idx : plan.remove_indices) {
        if (vd::remove_desktop (rm_idx))
          changed = true;
      }
    } else {
      plan.remove_indices.clear ();
    }
    g_in_dynamic_ws_sync = false;

    if (changed) {
      if (plan.remove_indices.empty ()) {
        // Pure trailing desktop creation only appends empty workspaces; no
        // existing window's desktop index changed, so skip per-HWND RPCs.
        std::vector<vd::DesktopInfo> refreshed = vd::desktops ();
        if (!refreshed.empty ())
          ds = std::move (refreshed);
      } else {
        std::vector<HWND> kept_hwnds;
        kept_hwnds.reserve (snap.global_windows.size ());
        for (const OvWindowInfo &w : snap.global_windows)
          kept_hwnds.push_back (w.hwnd);
        std::vector<int> refreshed_desks;
        vd::query_desktops_and_windows_batch (kept_hwnds, &ds, &active_idx,
                                              &refreshed_desks);
        if (refreshed_desks.size () == snap.window_desktops.size ()) {
          snap.window_desktops = std::move (refreshed_desks);
          snap.hwnd_desktop_map.clear ();
          for (size_t i = 0; i < snap.global_windows.size (); ++i) {
            if (snap.window_desktops[i] >= 0)
              snap.hwnd_desktop_map[snap.global_windows[i].hwnd] =
                  snap.window_desktops[i];
          }
        }
      }
    }
  }
  const gint64 snap_t_end = g_get_monotonic_time ();
  const double total_ms = (snap_t_end - snap_t0) / 1000.0;
  if (total_ms >= 35.0) {
    g_print ("[ov-perf] shared_snap total=%.1fms enum=%.1fms vd=%.1fms "
             "dyn=%.1fms win=%zu changed=%d\n",
             total_ms, (snap_t_enum - snap_t0) / 1000.0,
             (snap_t_vd - snap_t_enum) / 1000.0,
             (snap_t_end - snap_t_vd) / 1000.0, raw_global.size (),
             changed ? 1 : 0);
  }

  snap.desktops = std::move (ds);
  snap.active_index = active_idx;
  snap.valid = true;
  return snap;
}

static bool
sync_dynamic_workspaces (HMONITOR monitor, const RECT &monitor_rect,
                         std::vector<OvWindowInfo> *out_all = nullptr,
                         std::vector<int> *out_window_desktop = nullptr,
                         std::vector<vd::DesktopInfo> *out_desktops = nullptr,
                         int *out_active_index = nullptr,
                         std::unordered_map<HWND, int> *out_hwnd_map = nullptr,
                         const SharedOpenSnapshot *shared_snap = nullptr)
{
  const ws::MultiMonitorWorkspaceMode mode = ws::effective_mode ();
  if (mode == ws::MultiMonitorWorkspaceMode::Independent) {
    if (shared_snap != nullptr && shared_snap->valid &&
        shared_snap->mode == ws::MultiMonitorWorkspaceMode::Independent) {
      std::vector<vd::DesktopInfo> ds = ws::desktops_for_monitor (monitor);
      std::vector<OvWindowInfo> all;
      std::vector<int> win_desk;
      all.reserve (shared_snap->global_windows.size ());
      win_desk.reserve (shared_snap->global_windows.size ());
      for (size_t i = 0; i < shared_snap->global_windows.size (); ++i) {
        if (shared_snap->window_monitors[i] != monitor)
          continue;
        OvWindowInfo w = shared_snap->global_windows[i];
        project_midflight_rect_onto_monitor (&w.rect, monitor_rect);
        OffsetRect (&w.rect, -monitor_rect.left, -monitor_rect.top);
        const int d = shared_snap->window_desktops[i];
        all.push_back (w);
        win_desk.push_back (d);
        if (out_hwnd_map != nullptr)
          (*out_hwnd_map)[w.hwnd] = d;
      }
      if (out_all != nullptr)
        *out_all = std::move (all);
      if (out_window_desktop != nullptr)
        *out_window_desktop = std::move (win_desk);
      if (out_desktops != nullptr)
        *out_desktops = std::move (ds);
      if (out_active_index != nullptr)
        *out_active_index = ws::active_for_monitor (monitor);
      return false;
    }
    const bool changed = ws::sync_dynamic_workspaces (monitor);
    std::vector<OvWindowInfo> raw_mon;
    EnumContext ctx{monitor, monitor_rect, &raw_mon, false, true,
                    winome::get_config ().overview_window_blacklist, true};
    EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));

    std::vector<vd::DesktopInfo> ds = ws::desktops_for_monitor (monitor);
    std::vector<OvWindowInfo> all;
    std::vector<int> win_desk;
    all.reserve (raw_mon.size ());
    win_desk.reserve (raw_mon.size ());
    for (const OvWindowInfo &w : raw_mon) {
      const int d = ws::window_workspace (w.hwnd, monitor);
      if (d < 0)
        continue;
      all.push_back (w);
      win_desk.push_back (d);
      if (out_hwnd_map != nullptr)
        (*out_hwnd_map)[w.hwnd] = d;
    }
    if (out_all != nullptr)
      *out_all = std::move (all);
    if (out_window_desktop != nullptr)
      *out_window_desktop = std::move (win_desk);
    if (out_desktops != nullptr)
      *out_desktops = std::move (ds);
    if (out_active_index != nullptr)
      *out_active_index = ws::active_for_monitor (monitor);
    return changed;
  }

  if (mode == ws::MultiMonitorWorkspaceMode::PrimaryOnly &&
      monitor != monitor_manager_primary_monitor ()) {
    // GNOME SecondaryMonitorDisplay: fixed secondary monitor without workspace
    // switcher pills.
    std::vector<OvWindowInfo> all;
    if (shared_snap != nullptr && shared_snap->valid) {
      for (size_t i = 0; i < shared_snap->global_windows.size (); ++i) {
        if (shared_snap->window_monitors[i] != monitor)
          continue;
        if (shared_snap->window_cloaked[i] != 0 &&
            !ws::is_window_in_move_grace (shared_snap->global_windows[i].hwnd)) {
          continue;
        }
        OvWindowInfo w = shared_snap->global_windows[i];
        project_midflight_rect_onto_monitor (&w.rect, monitor_rect);
        OffsetRect (&w.rect, -monitor_rect.left, -monitor_rect.top);
        all.push_back (w);
      }
      if (out_hwnd_map != nullptr)
        *out_hwnd_map = shared_snap->hwnd_desktop_map;
    } else {
      EnumContext ctx{monitor, monitor_rect, &all, false, false,
                      winome::get_config ().overview_window_blacklist, true};
      EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));
    }
    std::vector<vd::DesktopInfo> ds = ws::desktops_for_monitor (monitor);
    std::vector<int> win_desk (all.size (), 0);
    if (out_all != nullptr)
      *out_all = std::move (all);
    if (out_window_desktop != nullptr)
      *out_window_desktop = std::move (win_desk);
    if (out_desktops != nullptr)
      *out_desktops = std::move (ds);
    if (out_active_index != nullptr)
      *out_active_index = 0;
    return false;
  }

  // Fast path: reuse a single shared snapshot captured once for all monitors.
  if (shared_snap != nullptr && shared_snap->valid && shared_snap->mode == mode) {
    std::vector<OvWindowInfo> all;
    std::vector<int> win_desk;
    all.reserve (shared_snap->global_windows.size ());
    win_desk.reserve (shared_snap->global_windows.size ());
    for (size_t i = 0; i < shared_snap->global_windows.size (); ++i) {
      if (shared_snap->window_monitors[i] != monitor)
        continue;
      OvWindowInfo w = shared_snap->global_windows[i];
      OffsetRect (&w.rect, -monitor_rect.left, -monitor_rect.top);
      all.push_back (w);
      win_desk.push_back (shared_snap->window_desktops[i]);
    }
    if (out_all != nullptr)
      *out_all = std::move (all);
    if (out_window_desktop != nullptr)
      *out_window_desktop = std::move (win_desk);
    if (out_desktops != nullptr)
      *out_desktops = shared_snap->desktops;
    if (out_active_index != nullptr)
      *out_active_index = shared_snap->active_index;
    if (out_hwnd_map != nullptr)
      *out_hwnd_map = shared_snap->hwnd_desktop_map;
    return false;
  }

  // Single-monitor path: use ONE batched COM query instead of N per-window RPCs.
  SharedOpenSnapshot local = capture_shared_open_snapshot ();
  std::vector<OvWindowInfo> all;
  std::vector<int> win_desk;
  all.reserve (local.global_windows.size ());
  win_desk.reserve (local.global_windows.size ());
  for (size_t i = 0; i < local.global_windows.size (); ++i) {
    if (local.window_monitors[i] != monitor)
      continue;
    OvWindowInfo w = local.global_windows[i];
    OffsetRect (&w.rect, -monitor_rect.left, -monitor_rect.top);
    all.push_back (w);
    win_desk.push_back (local.window_desktops[i]);
  }
  if (out_all != nullptr)
    *out_all = std::move (all);
  if (out_window_desktop != nullptr)
    *out_window_desktop = std::move (win_desk);
  if (out_desktops != nullptr)
    *out_desktops = std::move (local.desktops);
  if (out_active_index != nullptr)
    *out_active_index = local.active_index;
  if (out_hwnd_map != nullptr)
    *out_hwnd_map = std::move (local.hwnd_desktop_map);
  return false;
}


// --- layout ----------------------------------------------------------------------

static int
picker_workspace_spacing (const RECT &base_picker, int mw, int scale)
{
  int pw = base_picker.right - base_picker.left;
  int avail_space = (mw - pw) / 2;
  int raw = avail_space - static_cast<int> (pw * 0.4);
  return std::clamp (raw, kWorkspaceMinSpacing * scale,
                     kWorkspaceMaxSpacing * scale);
}

// workspacesView.js _getFirstFitSingleWorkspaceBox + _updateWorkspacesState:
// Workspaces are laid out with unscaled center-to-center step (pw + gap), then
// inactive workspaces scale around their centers by WORKSPACE_INACTIVE_SCALE
// (0.94), naturally producing GNOME's wider visual edge gap (gap + 0.03 * pw).
static RECT
picker_box_for_desktop (int d, double scroll_pos, const RECT &base_picker,
                        int mw, int scale)
{
  double pw = static_cast<double> (base_picker.right - base_picker.left);
  double ph = static_cast<double> (base_picker.bottom - base_picker.top);
  double base_cx = (base_picker.left + base_picker.right) * 0.5;
  double base_cy = (base_picker.top + base_picker.bottom) * 0.5;
  int gap = picker_workspace_spacing (base_picker, mw, scale);
  double dist = static_cast<double> (d) - scroll_pos;
  double s_prog = 1.0 - std::clamp (std::abs (dist), 0.0, 1.0);
  double ws_scale =
      kWorkspaceInactiveScale + (1.0 - kWorkspaceInactiveScale) * s_prog;
  double step = pw + gap;
  double cx = base_cx + dist * step;
  double w = pw * ws_scale;
  double h = ph * ws_scale;
  RECT out;
  out.left = static_cast<LONG> (std::lround (cx - w * 0.5));
  out.top = static_cast<LONG> (std::lround (base_cy - h * 0.5));
  out.right = static_cast<LONG> (std::lround (cx + w * 0.5));
  out.bottom = static_cast<LONG> (std::lround (base_cy + h * 0.5));
  return out;
}

// workspacesView.js _getFirstFitAllWorkspaceBox + _updateWorkspacesState
// (FitMode.ALL in APP_GRID):
// All workspaces line up horizontally inside the 15% top workspace bar, and
// inactive workspaces scale around their centers by WORKSPACE_INACTIVE_SCALE
// (0.94) so switching workspaces shows GNOME's active/inactive size contrast.
static RECT
grid_box_for_desktop (int d, int count, double scroll_pos,
                      const RECT &base_grid, int mw, int scale)
{
  int n = std::max (count, 1);
  int base_w = base_grid.right - base_grid.left;
  int base_h = base_grid.bottom - base_grid.top;
  double dist = static_cast<double> (d) - scroll_pos;
  double s_prog = 1.0 - std::clamp (std::abs (dist), 0.0, 1.0);
  double ws_scale =
      kWorkspaceInactiveScale + (1.0 - kWorkspaceInactiveScale) * s_prog;
  if (n <= 1) {
    double cx = (base_grid.left + base_grid.right) * 0.5;
    double cy = (base_grid.top + base_grid.bottom) * 0.5;
    double w = base_w * ws_scale;
    double h = base_h * ws_scale;
    return RECT{static_cast<LONG> (std::lround (cx - w * 0.5)),
                static_cast<LONG> (std::lround (cy - h * 0.5)),
                static_cast<LONG> (std::lround (cx + w * 0.5)),
                static_cast<LONG> (std::lround (cy + h * 0.5))};
  }
  int gap = kWorkspaceMinSpacing * scale;
  int max_total_w = std::max (mw - 2 * gap, n * 64);
  int avail_for_boxes = std::max (max_total_w - (n - 1) * gap, n * 48);
  int ws_w = std::min (base_w, avail_for_boxes / n);
  double aspect =
      base_h > 0 ? static_cast<double> (base_w) / base_h : 1.7777778;
  int ws_h = std::min (
      base_h, std::max (static_cast<int> (ws_w / aspect + 0.5), 48));
  ws_w = std::max (static_cast<int> (ws_h * aspect + 0.5), 48);
  int total_w = n * ws_w + (n - 1) * gap;
  int start_x = (mw - total_w) / 2;
  int top_y = base_grid.top + (base_h - ws_h) / 2;
  double cx = static_cast<double> (start_x + d * (ws_w + gap)) + ws_w * 0.5;
  double cy = static_cast<double> (top_y) + ws_h * 0.5;
  double w = ws_w * ws_scale;
  double h = ws_h * ws_scale;
  return RECT{static_cast<LONG> (std::lround (cx - w * 0.5)),
              static_cast<LONG> (std::lround (cy - h * 0.5)),
              static_cast<LONG> (std::lround (cx + w * 0.5)),
              static_cast<LONG> (std::lround (cy + h * 0.5))};
}

static RECT
full_box_for_desktop (int d, int active_idx, const RECT &full_rect,
                      const RECT &base_picker, int mw, int scale)
{
  int gap = picker_workspace_spacing (base_picker, mw, scale);
  int stride = (full_rect.right - full_rect.left) + gap;
  return translate_rect_x (full_rect,
                           static_cast<LONG> ((d - active_idx) * stride));
}

struct PlacedGeometry {
  int search_x, search_y;      // logical
  int search_w, search_h;      // logical
  int search_view_x, search_view_y; // logical (#searchResults box)
  int search_view_w, search_view_h; // logical
  int dash_x, dash_y;          // logical
  int thumbs_x, thumbs_y;      // logical
  int thumbs_h;                // physical (0 = hidden)
  RECT ws_box_picker;          // physical WINDOW_PICKER workspace box
  RECT ws_box_grid;            // physical APP_GRID workspace box
  RECT app_grid_box;           // physical App Grid container box
  double radius_picker = kWorkspaceRadiusFallback;
  double radius_grid = 5.0;
};

RECT
remap_rect_between_boxes (const RECT &r, const RECT &from_box,
                          const RECT &to_box)
{
  double fw = std::max ((double)(from_box.right - from_box.left), 1.0);
  double fh = std::max ((double)(from_box.bottom - from_box.top), 1.0);
  double tw = std::max ((double)(to_box.right - to_box.left), 1.0);
  double th = std::max ((double)(to_box.bottom - to_box.top), 1.0);
  RECT out;
  out.left = to_box.left + (LONG)((r.left - from_box.left) / fw * tw);
  out.top = to_box.top + (LONG)((r.top - from_box.top) / fh * th);
  out.right = std::max (
      out.left + 1, to_box.left + (LONG)((r.right - from_box.left) / fw * tw));
  out.bottom = std::max (
      out.top + 1, to_box.top + (LONG)((r.bottom - from_box.top) / fh * th));
  return out;
}


// --- clicks --------------------------------------------------------------------------

static bool
is_shell_core_window (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  wchar_t cls[64] = {};
  const int n = GetClassNameW (hwnd, cls, 63);
  return n > 0 && wcscmp (cls, L"Windows.UI.Core.CoreWindow") == 0;
}

static bool
is_uwp_or_shell_focus_window (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  wchar_t cls[64] = {};
  const int n = GetClassNameW (hwnd, cls, 63);
  if (n <= 0)
    return false;
  return wcscmp (cls, L"Windows.UI.Core.CoreWindow") == 0 ||
         wcscmp (cls, L"ApplicationFrameWindow") == 0;
}

static bool
is_desktop_staging_window (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  wchar_t cls[64] = {};
  const int n = GetClassNameW (hwnd, cls, 63);
  if (n <= 0)
    return false;
  return wcscmp (cls, L"WorkerW") == 0 ||
         wcscmp (cls, L"Progman") == 0 ||
         wcscmp (cls, L"ForegroundStaging") == 0;
}

static bool
is_native_tray_or_menu_hwnd (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  wchar_t cls[64] = {};
  const int n = GetClassNameW (hwnd, cls, 63);
  if (n <= 0)
    return false;
  return wcscmp (cls, L"#32768") == 0 ||
         wcscmp (cls, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
         wcscmp (cls, L"NotifyIconOverflowWindow") == 0;
}



// --- Unified Per-Monitor OverviewView ----------------------------------------

struct OverviewView {
  HMONITOR m_monitor = nullptr;
  GtkWidget *m_window = nullptr;
  HWND m_hwnd = nullptr;
  WNDPROC m_orig_overview_wndproc = nullptr;
  bool m_overview_surface_hooked = false;
  int m_panel_height = 0;

  GtkWidget *m_root = nullptr;
  GtkWidget *m_focus_sink = nullptr;
  GtkWidget *m_search = nullptr;
  GtkWidget *m_search_scale_bin = nullptr;
  GtkWidget *m_search_view = nullptr;
  GtkWidget *m_search_view_scale_bin = nullptr;
  GtkWidget *m_window_menu_popover = nullptr;
  GtkWidget *m_ws_bg = nullptr;
  std::unique_ptr<winome::DCompWallpaperLayer> m_dcomp_layer;
  bool m_dcomp_failed = false;
  winome::LiveWallpaperTarget m_live_dwm_target{};
  winome::LiveWallpaperTarget m_peek_live_dwm_target{};
  int m_peek_panel_height = 0;
  bool m_live_dwm_logged = false;
  GtkWidget *m_app_grid_clip = nullptr;
  GtkWidget *m_app_grid = nullptr;
  GtkWidget *m_dash = nullptr;
  GtkWidget *m_dash_scale_bin = nullptr;
  GtkWidget *m_thumbs = nullptr;

  bool m_show_dash = true;
  bool m_want_focus_on_open = true;
  bool m_cloaked_for_open = false;
  bool m_pending_reveal = false;
  bool m_opening_in_progress = false;
  bool m_start_anim_on_uncloak = false;
  ControlsState m_pending_open_state = ControlsState::WINDOW_PICKER;
  bool m_swipe_v_uncloak_spring = false;
  double m_swipe_v_uncloak_start_p = 0.0;
  double m_swipe_v_uncloak_vel = 0.0;
  guint m_swipe_v_uncloak_dur = 180u;
  bool m_pending_finish_hide = false;
  guint m_finish_hide_backstop_timer = 0;
  bool m_overview_painted_for_open = false;
  bool m_uncloak_on_after_paint = false;
  guint m_uncloak_fallback_timer = 0;
  guint m_vd_cloak_guard_timer = 0;
  bool m_app_grid_mode = false;
  bool m_search_mode = false;
  bool m_folder_dialog_open = false;
  bool m_dismissed_menu_on_press = false;
  bool m_dismissed_folder_on_press = false;
  ControlsState m_target_state = ControlsState::HIDDEN;
  ControlsState m_pending_show_state = ControlsState::WINDOW_PICKER;
  bool m_placed = false;
  bool m_app_grid_prewarmed = false;
  bool m_thumbs_has_pills = false;
  int m_grid_x = 0, m_grid_y = 0, m_grid_w = 0, m_grid_h = 0;
  double m_thumbs_cur_opacity = 0.0;
  double m_thumbs_cur_scale = 1.0;
  double m_thumbs_cur_ty = 0.0;
  double m_grid_cur_opacity = 0.0;
  double m_grid_cur_slide_y = kGridSlideOffsetPx;

  int m_drag_slot = -1;
  HWND m_drag_hwnd = nullptr;
  RECT m_drag_orig_rect{};
  int m_drag_start_px = 0;
  int m_drag_start_py = 0;
  int m_drag_offset_x = 0;
  int m_drag_offset_y = 0;
  int m_drag_cur_px = 0;
  int m_drag_cur_py = 0;
  double m_drag_base_scale = 0.55;
  double m_drag_scale_from = 1.0;
  double m_drag_cur_scale = 1.0;
  double m_drag_target_scale = 0.55;
  bool m_drag_over_thumb = false;
  gint64 m_drag_scale_start_us = 0;
  gint64 m_drag_op_start_us = 0;
  struct DragRemoteMeta {
    HMONITOR monitor = nullptr;
    int workspace_index = 0;
    bool is_activate_original = false;
  };
  std::vector<DragRemoteMeta> m_drag_remote_meta;
  guint m_drag_tick_source = 0;
  int m_drag_snapback_slot = -1;
  RECT m_drag_snapback_from{};
  BYTE m_drag_snapback_from_op = 215;
  gint64 m_drag_snapback_start_us = 0;
  guint m_drag_snapback_source = 0;
  int m_drag_drop_ws_peek = -1;
  GtkGesture *m_drag_gesture = nullptr;
  bool m_drag_active = false;
  bool m_drag_is_mouse = false;
  bool m_drag_polling_lmb = false;
  bool m_drag_long_press_menu_opened = false;
  gint64 m_drag_long_press_menu_us = 0;
  guint m_drag_long_press_timer = 0;
  guint m_wmptr_lp_timer = 0;
  uint32_t m_wmptr_lp_pid = 0;
  bool m_wmptr_lp_active = false;
  POINT m_wmptr_lp_start_scr{};
  bool m_wmptr_lp_menu_opened = false;
  gint64 m_wmptr_lp_up_us = 0;
  bool m_wmptr_synth_drag = false;
  bool m_wmptr_synth_from_hid = false;
  enum class DirectTouchDragTarget { None, Dash, AppGrid, WindowSlot };
  DirectTouchDragTarget m_direct_touch_drag_target =
      DirectTouchDragTarget::None;
  POINT m_wmptr_synth_last_cli{};
  double m_drag_press_lx = 0.0;
  double m_drag_press_ly = 0.0;
  bool m_pending_post_drag_rebuild = false;
  gint64 m_drag_end_us = 0;
  HWND m_press_slot_hwnd = nullptr;
  int m_press_slot_ws = -1;
  bool m_drag_thumbs_revealed = false;
  guint m_drag_ws_shrink_source = 0;
  gint64 m_drag_ws_shrink_start_us = 0;
  bool m_drag_ws_restoring = false;
  std::vector<RECT> m_drag_ws_from_boxes;
  std::vector<RECT> m_drag_ws_to_boxes;
  double m_drag_thumbs_op_from = 0.0;
  double m_drag_thumbs_op_to = 0.0;
  int m_drag_last_sample_px = 0;
  int m_drag_last_sample_py = 0;
  gint64 m_drag_last_sample_us = 0;
  double m_drag_vx_px_s = 0.0;
  double m_drag_vy_px_s = 0.0;

  // Win32 WM_POINTER (PT_TOUCH) multi-contact gesture tracker (#39): tracks
  // concurrent fingers natively at the HWND level and swallows active swipes
  // before DefWindowProcW triggers WM_POINTERCAPTURECHANGED.
  struct TouchContact {
    UINT32 id = 0;
    POINT start_pt{};
    POINT cur_pt{};
    gint64 last_us = 0;
    bool active = false;
    bool seen_in_gesture = false;
  };
  static constexpr size_t kMaxTouchContacts = 8;
  TouchContact m_touch_contacts[kMaxTouchContacts]{};
  int m_touch_max_fingers = 0;
  bool m_touch_swallowed = false;
  bool m_touch_multi_dispatched = false;
  bool m_touch_started_on_interactive = false;
  gint64 m_touch_start_us = 0;
  gint64 m_last_touch_swipe_us = 0;
  gint64 m_touch_multi_lock_until_us = 0;
  bool m_gesture_pan_active = false;
  bool m_gesture_pan_dispatched = false;
  POINT m_gesture_pan_start{};

  // Temporary remote-monitor preview state (Scheme 1: Shift+Scroll or
  // 2-finger vertical swipe, zero extra UI, read-only preview of another
  // monitor's workspaces; clicking a window pulls it to this screen).
  HMONITOR m_peek_monitor = nullptr;
  int m_peek_ws_index = 0;
  RECT m_content_mon_rect = {0, 0, 0, 0};
  int m_pending_peek_slide_dir = 0;  // +1 = slide DOWN, -1 = slide UP
  HMONITOR m_peek_out_monitor = nullptr;
  RECT m_peek_out_mon_rect = {0, 0, 0, 0};
  winome::LiveWallpaperTarget m_peek_out_live_dwm_target{};
  int m_peek_out_panel_height = 0;
  std::vector<GUID> m_peek_out_desktop_guids;
  std::vector<RECT> m_ws_peek_out_from;
  std::vector<RECT> m_ws_peek_out_to;
  std::vector<RECT> m_ws_peek_out_cur;
  std::vector<SlotEntry> m_peek_leaving;

  // GTK4 GTK_PHASE_CAPTURE touch & swipe tracker (works for native GDK_TOUCH,
  // touch-emulated mouse events, and blank-workspace drags).
  struct GdkTouchSlot {
    GdkEventSequence *seq = nullptr;
    double start_x = 0.0;
    double start_y = 0.0;
    double cur_x = 0.0;
    double cur_y = 0.0;
    gint64 last_us = 0;
    bool active = false;
    bool seen_in_gesture = false;
  };
  GdkTouchSlot m_gdk_touches[kMaxTouchContacts]{};
  int m_gdk_touch_max_fingers = 0;
  bool m_gdk_touch_swallowed = false;
  bool m_gdk_touch_multi_dispatched = false;
  bool m_gdk_touch_started_on_interactive = false;
  gint64 m_gdk_touch_start_us = 0;
  bool m_ptr_swipe_active = false;
  bool m_ptr_swipe_is_touch = false;
  bool m_ptr_swipe_swallowed = false;
  double m_ptr_swipe_start_x = 0.0;
  double m_ptr_swipe_start_y = 0.0;
  gint64 m_ptr_swipe_start_us = 0;
  double m_click_press_x = 0.0;
  double m_click_press_y = 0.0;
  bool m_click_has_press = false;

  // Per-path 1:1 SwipeTracker axis/incremental state for WM_POINTER,
  // GDK_TOUCH, and 1-finger blank-workspace pointer drags (#59).
  SwipeAxisLock m_wmptr_swipe_axis;
  bool m_wmptr_swipe_active = false;
  bool m_wmptr_swipe_rejected = false;
  bool m_wmptr_swipe_is_peek = false;
  SwipeOrientation m_wmptr_swipe_ori = SwipeOrientation::None;
  bool m_wmptr_swipe_has_last = false;
  double m_wmptr_swipe_last_x = 0.0;
  double m_wmptr_swipe_last_y = 0.0;
  int m_wmptr_swipe_last_cnt = 0;

  SwipeAxisLock m_gdk_swipe_axis;
  bool m_gdk_swipe_active = false;
  bool m_gdk_swipe_rejected = false;
  bool m_gdk_swipe_is_peek = false;
  SwipeOrientation m_gdk_swipe_ori = SwipeOrientation::None;
  bool m_gdk_swipe_has_last = false;
  double m_gdk_swipe_last_x = 0.0;
  double m_gdk_swipe_last_y = 0.0;
  int m_gdk_swipe_last_cnt = 0;

  SwipeAxisLock m_ptr_swipe_axis;
  bool m_ptr_swipe_cont = false;
  SwipeOrientation m_ptr_swipe_ori = SwipeOrientation::None;
  double m_ptr_swipe_last_x = 0.0;
  double m_ptr_swipe_last_y = 0.0;
  gint64 m_hid_touch_active_until_us = 0;

  void reset_touch_tracking_state (bool clear_multi_lock = true)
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

  void enter_multi_touch_lock (gint64 now_us)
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

  bool dispatch_overview_touch_action (OverviewTouchSwipeAction action,
                                       gint64 now_us)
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

  std::string m_search_query;
  std::string m_search_raw_text;
  guint m_search_plugin_debounce = 0;
  bool m_search_preedit_active = false;
  guint m_search_fade_source = 0;
  gint64 m_search_fade_start_us = 0;
  double m_search_fade_from = 0.0;
  double m_search_fade_to = 0.0;
  double m_search_fade_cur = 0.0;

  std::vector<vd::DesktopInfo> m_desktops;
  int m_desktop_active = -1;
  bool m_pending_desktop_sync = false;
  int m_pending_desktop_target = -1;
  bool m_pending_post_anim_rebuild = false;
  int m_pending_open_ws_delta = 0;
  double m_ws_scroll_accum = 0.0;
  guint m_ws_commit_timer = 0;
  int m_ws_commit_target = -1;
  gint64 m_ws_commit_burst_until_us = 0;
  guint m_post_switch_prune_timer = 0;
  bool m_thumbs_zorder_dirty = false;
  guint m_place_opening_source = 0;
  guint m_place_idle_source = 0;
  guint m_close_rebuild_timer = 0;

  int m_grid_last_moved_y = INT_MIN;
  BYTE m_mini_target_opacity = 0;
  double m_ws_bg_last_radius = -1.0;
  bool m_ws_bg_settled_shadow_drawn = false;
  guint m_settle_hover_timer = 0;
  guint m_focus_verify_timer = 0;
  GdkFrameClock *m_overview_clock = nullptr;
  gulong m_overview_after_paint_id = 0;
  bool m_dwm_frame_pending = false;
  bool m_dwm_pending_has_mini = false;
  BYTE m_dwm_pending_mini_opacity = 0;
  gint64 m_anim_tick_cpu_max_us = 0;
  gint64 m_anim_dwm_flush_max_us = 0;
  gint64 m_anim_last_cairo_us = 0;
  gint64 m_anim_last_step_us = 0;
  bool m_defer_dcomp_commit = false;
  bool m_dcomp_app_grid_active = false;
  bool m_clear_dcomp_app_grid_on_after_paint = false;
  bool m_dcomp_thumbs_active = false;
  bool m_clear_dcomp_thumbs_on_after_paint = false;
  cairo_surface_t *m_thumbs_gpu_cairo = nullptr;
  uint64_t m_thumbs_gpu_ver = 0;
  int m_thumbs_gpu_w = 0;
  int m_thumbs_gpu_h = 0;
  int m_thumbs_gpu_scale = 0;
  guint m_thumbs_prewarm_source = 0;
  int m_anim_cairo_skip_ticks = 0;
  int m_anim_panel_dirty_frames = 0;
  FrameTimeTracker m_anim_tracker;
  bool m_gl_backing_sanitized = false;
  bool m_open_perf_pending = false;
  bool m_anim_includes_ws_switch = false;
  bool m_in_place_overview = false;
  HWND m_pending_close_hwnd = nullptr;
  HWND m_last_stubborn_close_hwnd = nullptr;
  gint64 m_last_stubborn_close_us = 0;
  gint64 m_open_perf_show_us = 0;
  gint64 m_open_perf_trans_us = 0;
  gint64 m_open_perf_tick0_enter_us = 0;
  gint64 m_open_perf_tick0_exit_us = 0;
  gint64 m_open_perf_paint0_us = 0;
  gint64 m_open_perf_tick1_enter_us = 0;

  RECT m_bg_full = {0, 0, 0, 0};
  RECT m_bg_picker = {0, 0, 0, 0};
  RECT m_bg_grid = {0, 0, 0, 0};
  RECT m_bg_final = {0, 0, 0, 0};
  RECT m_bg_cur = {0, 0, 0, 0};
  std::vector<RECT> m_ws_full_boxes;
  std::vector<RECT> m_ws_picker_boxes;
  std::vector<RECT> m_ws_grid_boxes;
  std::vector<RECT> m_ws_cur_boxes;
  std::vector<RECT> m_ws_hist1_boxes;
  std::vector<RECT> m_ws_hist2_boxes;
  std::vector<RECT> m_ws_anim_from_boxes;
  std::vector<RECT> m_ws_anim_to_boxes;
  int m_ext_drop_highlight_ws = -1;
  double m_bg_radius_target = kWorkspaceRadiusFallback;
  double m_radius_picker = kWorkspaceRadiusFallback;
  double m_radius_grid = 12.0;
  double m_bg_radius = kWorkspaceRadiusFallback;

  std::vector<SlotEntry> m_slots;
  HTHUMBNAIL m_top_registered_thumb = nullptr;
  int m_hover_index = -1;
  struct RemoteMiniSlot {
    HTHUMBNAIL thumb = nullptr;
    int remote_index = -1;
    double norm_left = 0.0;
    double norm_top = 0.0;
    double norm_right = 1.0;
    double norm_bottom = 1.0;
    bool full_pill_bleed = false;
    RECT base_src_rect{};
    bool has_base_src = false;
    bool last_visible = false;
    BYTE last_opacity = 0;
    RECT last_dest{};
    bool props_applied = false;
  };
  std::vector<MiniSlot> m_mini_slots;
  std::vector<RemoteMiniSlot> m_remote_mini_slots;

  int m_monitor_w = 0, m_monitor_h = 0;
  RECT m_mon_rect = {0, 0, 0, 0};
  int m_last_layout_w = 0, m_last_layout_h = 0;
  int m_placed_scale = 0;
  int m_placed_search_h = 0;
  int m_dash_top = 0;
  RECT m_search_rect = {0, 0, 0, 0};
  RECT m_thumbs_rect = {0, 0, 0, 0};
  RECT m_ws_box = {0, 0, 0, 0};
  RECT m_want_hwnd_rect = {0, 0, 0, 0};

  Animation m_anim;
  std::vector<SlotEntry> m_leaving;
  guint m_switch_source = 0;
  bool m_switch_started = false;
  gint64 m_switch_start_us = 0;
  guint m_switch_duration_ms = kSwitchMs;
  double m_switch_from = -1.0, m_switch_to = -1.0, m_switch_cur_pos = 0.0;
  double m_last_thumbs_indicator_pos = -1.0;
  bool m_switch_use_spring = false;
  CriticallyDampedSpring m_switch_spring;
  double m_switch_spring_max_t = swipe_const::kSpringMaxTimeSec;
  double m_anim_spring_max_t = swipe_const::kSpringMaxTimeSec;
  int m_switch_width = 0;
  gint64 m_last_ws_scroll_us = 0;
  gint64 m_last_internal_switch_us = 0;
  int m_last_internal_switch_from = -1;
  int m_last_internal_switch_to = -1;

  // 1:1 continuous SwipeTracker state (vertical Overview/AppGrid, horizontal
  // Workspaces/AppGrid pager, and vertical 2-finger remote-monitor peek, #59).
  SwipeTrackerEngine m_swipe_v_engine;
  SwipeTrackerEngine m_swipe_h_engine;
  SwipeTrackerEngine m_swipe_peek_engine;
  bool m_swipe_v_active = false;
  bool m_swipe_v_is_touchpad = false;
  bool m_swipe_v_opening_scrub = false;
  bool m_swipe_v_pending_end = false;
  bool m_swipe_v_grid_prepared = false;
  ControlsState m_swipe_v_pending_end_state = ControlsState::WINDOW_PICKER;
  guint m_swipe_v_pending_end_dur = 250;
  bool m_swipe_h_active = false;
  bool m_swipe_h_is_touchpad = false;
  bool m_swipe_h_app_grid = false;
  bool m_swipe_from_hid = false;
  bool m_swipe_peek_active = false;
  bool m_swipe_peek_building = false;
  int m_swipe_peek_step = 0;
  double m_swipe_peek_cur_p = 0.0;
  HMONITOR m_swipe_peek_orig_monitor = nullptr;
  int m_swipe_peek_orig_ws = 0;
  std::vector<RECT> m_peek_in_from_boxes;
  std::vector<RECT> m_peek_in_to_boxes;
  guint m_peek_snap_source = 0;
  bool m_peek_snap_started = false;
  gint64 m_peek_snap_start_us = 0;
  guint m_peek_snap_duration_ms = 200;
  double m_peek_snap_from_p = 0.0;
  double m_peek_snap_to_p = 0.0;
  CriticallyDampedSpring m_peek_spring;
  double m_peek_spring_max_t = swipe_const::kSpringMaxTimeSec;
  // VBlank-locked follow-finger render coalescing (#59 anti-jitter):
  // Raw HID / WM_POINTER arrive at 120-240Hz; coalesce DComp + DWM thumbnail
  // updates onto GdkFrameClock so both commit atomically once per VBlank.
  guint m_swipe_render_source = 0;
  bool m_swipe_render_dirty = false;
  VBlankSwipeSmoother m_swipe_v_smoother;
  double m_last_swipe_panel_t = -1.0;
  VBlankSwipeSmoother m_swipe_h_smoother;
  VBlankSwipeSmoother m_swipe_peek_smoother;

  bool is_any_swipe_active () const
  {
    return m_swipe_v_active || m_swipe_h_active || m_swipe_peek_active ||
           m_peek_snap_source != 0 || m_swipe_render_source != 0;
  }

  std::vector<ScaleAnim> m_scale_anims;
  guint m_scale_anim_source = 0;
  int m_last_hovered_slot = -1;
  double m_overlay_opacity = 0.0;
  double m_overlay_from = 0.0, m_overlay_to = 0.0;
  gint64 m_overlay_anim_start = 0;
  guint m_overlay_anim_ms = 0;
  guint m_hover_idle_source = 0;

  // --- Monitor & wallpaper helpers ---
  HMONITOR resolve_monitor () const
  {
    if (is_valid_monitor (m_monitor))
      return m_monitor;
    HMONITOR active = monitor_manager_active_monitor ();
    if (is_valid_monitor (active))
      return active;
    if (g_panel_hwnd != nullptr && IsWindow (g_panel_hwnd))
      return MonitorFromWindow (g_panel_hwnd, MONITOR_DEFAULTTOPRIMARY);
    return MonitorFromPoint (POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  }

  HWND panel_hwnd_for_view () const
  {
    HMONITOR mon = resolve_monitor ();
    if (HWND managed = monitor_manager_panel_for_monitor (mon))
      return managed;
    if (g_panel_hwnd != nullptr && IsWindow (g_panel_hwnd) &&
        MonitorFromWindow (g_panel_hwnd, MONITOR_DEFAULTTONEAREST) == mon) {
      return g_panel_hwnd;
    }
    return nullptr;
  }

  int resolve_panel_inset () const
  {
    HWND ph = panel_hwnd_for_view ();
    if (ph == nullptr || !IsWindow (ph))
      return 0;
    RECT pr{};
    if (IsWindowVisible (ph) && GetWindowRect (ph, &pr) && pr.bottom > pr.top)
      return pr.bottom - pr.top;
    return std::max (winome_shell_panel_height (), 0);
  }

  bool is_open () const
  {
    return m_window != nullptr && gtk_widget_get_visible (m_window) &&
           m_target_state != ControlsState::HIDDEN;
  }

  bool is_visible_or_animating () const
  {
    return m_opening_in_progress || m_start_anim_on_uncloak ||
           m_pending_finish_hide ||
           (m_window != nullptr && gtk_widget_get_visible (m_window)) ||
           m_anim.source != 0;
  }

  bool requires_panel_visible () const
  {
    return winome::overview_view_requires_panel_visible (
        is_open (), m_opening_in_progress);
  }

  bool is_busy_for_live_refresh () const
  {
    return !m_placed || m_opening_in_progress || m_pending_reveal ||
           m_uncloak_on_after_paint || m_cloaked_for_open ||
           m_anim.source != 0 || m_switch_source != 0 ||
           m_swipe_v_active || m_swipe_h_active || m_swipe_peek_active ||
           m_peek_snap_source != 0 || m_search_fade_source != 0 ||
           m_drag_active || m_drag_slot >= 0 ||
           m_drag_snapback_source != 0 || m_drag_tick_source != 0;
  }

  HWND dcomp_hwnd () const
  {
    return (!m_dcomp_failed && m_dcomp_layer && m_dcomp_layer->is_active ())
               ? m_dcomp_layer->hwnd ()
               : nullptr;
  }

  HWND live_wp_hwnd () const
  {
    return (!m_dcomp_failed && m_dcomp_layer && m_dcomp_layer->is_active ())
               ? m_dcomp_layer->live_hwnd ()
               : nullptr;
  }

  // Lowest visible topmost overlay HWND directly above m_hwnd:
  // live_wp_hwnd (when visible) -> dcomp_hwnd (when visible) -> nullptr.
  HWND lowest_dcomp_overlay_hwnd () const
  {
    HWND lh = live_wp_hwnd ();
    if (is_visible_hwnd (lh) &&
        (GetWindowLongPtrW (lh, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
      return lh;
    }
    HWND dh = dcomp_hwnd ();
    if (is_visible_hwnd (dh) &&
        (GetWindowLongPtrW (dh, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
      return dh;
    }
    return nullptr;
  }

  bool is_dcomp_wallpaper_active () const
  {
    return dcomp_hwnd () != nullptr;
  }

  HWND slot_thumb_host_hwnd () const
  {
    HWND dh = dcomp_hwnd ();
    return (dh != nullptr) ? dh : m_hwnd;
  }

  bool is_dcomp_prewarmed () const
  {
    return m_dcomp_failed || (m_dcomp_layer && m_dcomp_layer->is_active ());
  }

  void prewarm_dcomp_layer ()
  {
    if (is_dcomp_prewarmed ())
      return;
    HMONITOR monitor = resolve_monitor ();
    if (monitor == nullptr)
      return;
    m_monitor = monitor;
    MONITORINFO mi{};
    mi.cbSize = sizeof (mi);
    if (!GetMonitorInfoW (monitor, &mi))
      return;
    const int panel_height = resolve_panel_inset ();
    const RECT ov_rc = compute_overview_hwnd_rect (mi.rcMonitor, panel_height);
    if (ov_rc.right <= ov_rc.left || ov_rc.bottom <= ov_rc.top)
      return;
    ensure_dcomp_layer_for_rect (ov_rc);
  }

  void ensure_dcomp_layer_for_rect (const RECT &ov_rc)
  {
    if (m_dcomp_failed)
      return;
    const bool was_active = (m_dcomp_layer && m_dcomp_layer->is_active ());
    if (!m_dcomp_layer)
      m_dcomp_layer = std::make_unique<winome::DCompWallpaperLayer> ();
    if (!m_dcomp_layer->ensure_created (ov_rc)) {
      g_print ("[ov-dcomp] GPU wallpaper layer unavailable mon=%p; falling back to Cairo\n",
               static_cast<void *> (m_monitor));
      m_dcomp_failed = true;
      m_dcomp_layer.reset ();
    } else {
      if (m_cloaked_for_open) {
        if (HWND dh = dcomp_hwnd ())
          set_hwnd_cloaked (dh, true);
        if (HWND lh = live_wp_hwnd ())
          set_hwnd_cloaked (lh, true);
      }
      if (!was_active) {
        g_print ("[ov-dcomp] GPU wallpaper layer active mon=%p hwnd=%p\n",
                 static_cast<void *> (m_monitor),
                 static_cast<void *> (m_dcomp_layer->hwnd ()));
      }
    }
  }

  void set_ws_bg_opacity (double op)
  {
    const double clamped = std::clamp (op, 0.0, 1.0);
    if (is_dcomp_wallpaper_active ()) {
      m_dcomp_layer->set_opacity (static_cast<float> (clamped));
    } else if (m_ws_bg != nullptr) {
      gtk_widget_set_opacity (m_ws_bg, clamped);
    }
  }

  HWND dcomp_insert_after_anchor () const
  {
    HWND panel = panel_hwnd_for_view ();
    HWND after =
        (panel != nullptr && IsWindow (panel) && IsWindowVisible (panel) &&
         (GetWindowLongPtrW (panel, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0)
            ? panel
            : HWND_TOPMOST;
    HWND chrome_layers[] = {active_folder_hwnd (), g_chrome_hwnd,
                            l5_chrome_hwnd ()};
    for (HWND h : chrome_layers) {
      if (is_visible_hwnd (h) &&
          (GetWindowLongPtrW (h, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
        after = h;
      }
    }
    return after;
  }

  void set_ws_bg_visible (bool vis)
  {
    if (is_dcomp_wallpaper_active ()) {
      HWND anchor = vis ? dcomp_insert_after_anchor () : nullptr;
      m_dcomp_layer->set_visible (vis, anchor);
      if (m_ws_bg != nullptr)
        gtk_widget_set_visible (m_ws_bg, FALSE);
      if (vis && is_visible_hwnd (m_hwnd)) {
        HWND low = lowest_dcomp_overlay_hwnd ();
        if (low != nullptr && GetWindow (m_hwnd, GW_HWNDPREV) != low)
          restack_locked ();
      }
    } else if (m_ws_bg != nullptr) {
      gtk_widget_set_visible (m_ws_bg, vis ? TRUE : FALSE);
    }
  }

  bool sync_dcomp_wallpaper_cards ()
  {
    if (!is_dcomp_wallpaper_active ())
      return false;

    const int scale =
        m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                            : 1;
    const RECT single_fallback[1] = {m_bg_cur};
    const RECT *boxes =
        !m_ws_cur_boxes.empty () ? m_ws_cur_boxes.data () : single_fallback;
    const int box_count =
        !m_ws_cur_boxes.empty () ? static_cast<int> (m_ws_cur_boxes.size ()) : 1;
    const RECT virtual_rc = {
        GetSystemMetrics (SM_XVIRTUALSCREEN),
        GetSystemMetrics (SM_YVIRTUALSCREEN),
        GetSystemMetrics (SM_XVIRTUALSCREEN) + GetSystemMetrics (SM_CXVIRTUALSCREEN),
        GetSystemMetrics (SM_YVIRTUALSCREEN) + GetSystemMetrics (SM_CYVIRTUALSCREEN),
    };
    const double wa_h_px =
        std::max<double> (m_bg_full.bottom - m_bg_full.top, 1.0);
    const double panel_ratio =
        (m_panel_height > 0)
            ? (static_cast<double> (m_panel_height) / wa_h_px)
            : 0.0;

    const bool peeking_remote = is_remote_peek_active ();
    const winome::LiveWallpaperTarget &active_live_dwm =
        peeking_remote ? m_peek_live_dwm_target : m_live_dwm_target;
    const bool use_live_dwm_view =
        active_live_dwm.active && active_live_dwm.capture_hwnd != nullptr &&
        IsWindow (active_live_dwm.capture_hwnd);
    RECT live_dwm_host_rc = active_live_dwm.host_rect;
    if (use_live_dwm_view)
      GetWindowRect (active_live_dwm.capture_hwnd, &live_dwm_host_rc);

    const bool use_out_live_dwm =
        m_peek_out_live_dwm_target.active &&
        m_peek_out_live_dwm_target.capture_hwnd != nullptr &&
        IsWindow (m_peek_out_live_dwm_target.capture_hwnd);
    RECT out_live_dwm_host_rc = m_peek_out_live_dwm_target.host_rect;
    if (use_out_live_dwm)
      GetWindowRect (m_peek_out_live_dwm_target.capture_hwnd,
                     &out_live_dwm_host_rc);

    std::vector<winome::DCompCardDesc> cards;
    cards.reserve (static_cast<size_t> (box_count) + m_ws_peek_out_cur.size ());

    auto append_card_for = [&] (const RECT &b, int d,
                                const WorkspaceWallpaperSlot *override_slot,
                                bool is_outgoing) {
      if (b.right <= m_bg_full.left || b.left >= m_bg_full.right ||
          b.bottom <= m_bg_full.top || b.top >= m_bg_full.bottom) {
        // Emit a zero-size placeholder so subsequent workspace cards keep
        // stable DComp/DWM slot indices across horizontal scrolls & switches
        // (eliminating live-wallpaper thumbnail slot swaps and flicker).
        cards.push_back (winome::DCompCardDesc{});
        return;
      }
      const float rx = static_cast<float> (b.left - m_bg_full.left);
      const float ry = static_cast<float> (b.top - m_bg_full.top);
      const float rw = static_cast<float> (b.right - b.left);
      const float rh = static_cast<float> (b.bottom - b.top);
      if (rw <= 0.5f || rh <= 0.5f) {
        cards.push_back (winome::DCompCardDesc{});
        return;
      }

      winome::DCompCardDesc card{};
      card.left = rx;
      card.top = ry;
      card.right = rx + rw;
      card.bottom = ry + rh;
      card.radius_px =
          (m_bg_radius > 0.5) ? static_cast<float> (m_bg_radius * scale) : 0.0f;
      if (m_bg_radius > 0.5) {
        const double denom = std::max (m_radius_picker, 1.0);
        card.shadow_alpha = static_cast<float> (
            std::clamp (m_bg_radius / denom, 0.0, 1.0));
      } else {
        card.shadow_alpha = 0.0f;
      }
      card.backdrop_rgb = 0x222226u;
      card.highlight_border =
          !is_outgoing &&
          ((m_drag_active && d == m_drag_drop_ws_peek &&
            d != m_desktop_active) ||
           (m_ext_drop_highlight_ws >= 0 && d == m_ext_drop_highlight_ws));

      const bool card_live_dwm =
          is_outgoing ? use_out_live_dwm : use_live_dwm_view;
      if (card_live_dwm) {
        if (is_outgoing) {
          card.live_dwm_hwnd = m_peek_out_live_dwm_target.capture_hwnd;
          card.live_dwm_host_rect = out_live_dwm_host_rc;
          card.live_dwm_monitor_rect = m_peek_out_mon_rect;
          card.live_dwm_panel_height =
              (m_peek_out_panel_height > 0) ? m_peek_out_panel_height
                                            : m_panel_height;
        } else {
          card.live_dwm_hwnd = active_live_dwm.capture_hwnd;
          card.live_dwm_host_rect = live_dwm_host_rc;
          card.live_dwm_monitor_rect =
              peeking_remote ? m_content_mon_rect : m_mon_rect;
          card.live_dwm_panel_height =
              (peeking_remote && m_peek_panel_height > 0) ? m_peek_panel_height
                                                          : m_panel_height;
        }
      }

      const bool use_live_gpu =
          !is_outgoing && !peeking_remote && !card_live_dwm &&
          g_using_live_wallpaper && g_live_wallpaper_owner == this &&
          g_live_wallpaper_gpu_active && g_live_wallpaper_gpu_w > 0 &&
          g_live_wallpaper_gpu_h > 0 && m_dcomp_layer &&
          m_dcomp_layer->has_live_gpu_surface ();
      const bool use_live_shm =
          !is_outgoing && !peeking_remote && !card_live_dwm && !use_live_gpu &&
          g_using_live_wallpaper && g_live_wallpaper_owner == this &&
          !g_live_wallpaper_bgrx.empty () && g_live_wallpaper_bgrx_w > 0 &&
          g_live_wallpaper_bgrx_h > 0;
      const bool use_live = (use_live_gpu || use_live_shm);
      const WorkspaceWallpaperSlot *ws_slot =
          is_outgoing
              ? override_slot
              : (override_slot != nullptr
                     ? override_slot
                     : (!use_live ? slot_for_desktop_index (d) : nullptr));
      const RECT &wp_mon_rect =
          is_outgoing
              ? m_peek_out_mon_rect
              : (peeking_remote && m_content_mon_rect.right > m_content_mon_rect.left
                     ? m_content_mon_rect
                     : m_mon_rect);
      const double wp_mon_w =
          std::max<double> (wp_mon_rect.right - wp_mon_rect.left, 1.0);
      const double wp_mon_h =
          std::max<double> (wp_mon_rect.bottom - wp_mon_rect.top, 1.0);
      uint32_t bg_rgb = 0;
      if (ws_slot != nullptr) {
        bg_rgb = ws_slot->resolved.color_rgb;
      } else {
        DWORD c = GetSysColor (COLOR_DESKTOP);
        bg_rgb = (static_cast<uint32_t> (GetRValue (c)) << 16) |
                 (static_cast<uint32_t> (GetGValue (c)) << 8) |
                 static_cast<uint32_t> (GetBValue (c));
        if (bg_rgb == 0)
          bg_rgb = 0x222226u;
      }
      card.bg_rgb = bg_rgb;

      const WallpaperFit wp_fit =
          use_live
              ? WallpaperFit::Fill
              : (ws_slot != nullptr ? ws_slot->resolved.fit
                                    : g_fallback_wallpaper_resolved.fit);

      if (use_live_gpu) {
        WallpaperDrawRect wr = compute_workarea_wallpaper_draw_rect_for_fit (
            rx, ry, rw, rh, static_cast<double> (g_live_wallpaper_gpu_w),
            static_cast<double> (g_live_wallpaper_gpu_h), panel_ratio, wp_fit,
            wp_mon_w, wp_mon_h, &wp_mon_rect, &virtual_rc);
        card.is_live = true;
        card.use_live_gpu_surface = true;
        card.live_seq = g_live_wallpaper_gpu_seq;
        card.draw_x = static_cast<float> (wr.x);
        card.draw_y = static_cast<float> (wr.y);
        card.draw_w = static_cast<float> (wr.w);
        card.draw_h = static_cast<float> (wr.h);
        card.needs_bg_fill = wr.needs_bg_fill;
        card.repeat_tile = wr.repeat_tile;
      } else if (use_live_shm) {
        WallpaperDrawRect wr = compute_workarea_wallpaper_draw_rect_for_fit (
            rx, ry, rw, rh, static_cast<double> (g_live_wallpaper_bgrx_w),
            static_cast<double> (g_live_wallpaper_bgrx_h), panel_ratio, wp_fit,
            wp_mon_w, wp_mon_h, &wp_mon_rect, &virtual_rc);
        card.is_live = true;
        card.live_seq = g_live_wallpaper_seq;
        card.live_bgrx = g_live_wallpaper_bgrx.data ();
        card.live_w = g_live_wallpaper_bgrx_w;
        card.live_h = g_live_wallpaper_bgrx_h;
        card.live_stride = g_live_wallpaper_bgrx_stride;
        card.draw_x = static_cast<float> (wr.x);
        card.draw_y = static_cast<float> (wr.y);
        card.draw_w = static_cast<float> (wr.w);
        card.draw_h = static_cast<float> (wr.h);
        card.needs_bg_fill = wr.needs_bg_fill;
        card.repeat_tile = wr.repeat_tile;
      } else {
        const std::shared_ptr<WallpaperAsset> *asset_ptr = nullptr;
        if (ws_slot != nullptr &&
            ws_slot->resolved.kind == winome::WallpaperKind::Image &&
            ws_slot->asset) {
          asset_ptr = &ws_slot->asset;
        } else if (ws_slot == nullptr &&
                   g_fallback_wallpaper_resolved.kind !=
                       winome::WallpaperKind::SolidColor &&
                   g_fallback_wallpaper_asset) {
          asset_ptr = &g_fallback_wallpaper_asset;
        }
        if (asset_ptr != nullptr && (*asset_ptr)->full_cairo != nullptr) {
          cairo_surface_t *cs = (*asset_ptr)->full_cairo;
          const double tw =
              static_cast<double> (cairo_image_surface_get_width (cs));
          const double th =
              static_cast<double> (cairo_image_surface_get_height (cs));
          const double src_w =
              ((*asset_ptr)->source_w > 0)
                  ? static_cast<double> ((*asset_ptr)->source_w)
                  : tw;
          const double src_h =
              ((*asset_ptr)->source_h > 0)
                  ? static_cast<double> ((*asset_ptr)->source_h)
                  : th;
          if (tw > 0.0 && th > 0.0) {
            WallpaperDrawRect wr = compute_workarea_wallpaper_draw_rect_for_fit (
                rx, ry, rw, rh, tw, th, panel_ratio, wp_fit,
                wp_mon_w, wp_mon_h, &wp_mon_rect, &virtual_rc, src_w, src_h);
            card.surface_key = (*asset_ptr)->gpu_surface_id;
            card.cairo_surface = cs;
            card.source_w = (*asset_ptr)->source_w;
            card.source_h = (*asset_ptr)->source_h;
            card.draw_x = static_cast<float> (wr.x);
            card.draw_y = static_cast<float> (wr.y);
            card.draw_w = static_cast<float> (wr.w);
            card.draw_h = static_cast<float> (wr.h);
            card.needs_bg_fill = wr.needs_bg_fill;
            card.repeat_tile = wr.repeat_tile;
          }
        }
      }
      cards.push_back (card);
    };

    // Keep workspace cards in stable slot order (0..box_count-1) BEFORE any
    // transient remote-peek outgoing cards so workspace switching, horizontal
    // swiping, and remote-peek transitions NEVER permute live_thumb slot indices.
    for (int d = 0; d < box_count; ++d)
      append_card_for (boxes[d], d, nullptr, false);

    if (!m_ws_peek_out_cur.empty ()) {
      for (size_t oi = 0; oi < m_ws_peek_out_cur.size (); ++oi) {
        const GUID out_guid =
            (oi < m_peek_out_desktop_guids.size ())
                ? m_peek_out_desktop_guids[oi]
                : GUID{};
        const WorkspaceWallpaperSlot *out_slot =
            (m_peek_out_monitor != nullptr)
                ? lookup_workspace_wallpaper_slot (out_guid, m_peek_out_monitor,
                                                   m_peek_out_mon_rect)
                : nullptr;
        append_card_for (m_ws_peek_out_cur[oi], static_cast<int> (oi), out_slot,
                         true);
      }
    }

    const bool updated = m_dcomp_layer->update_cards (cards, !m_defer_dcomp_commit);
    if (updated && !m_cloaked_for_open && is_visible_hwnd (m_hwnd)) {
      HWND lh = live_wp_hwnd ();
      if (is_visible_hwnd (lh) && GetWindow (m_hwnd, GW_HWNDPREV) != lh) {
        SetWindowPos (m_hwnd, lh, 0, 0, 0, 0,
                      SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                          SWP_NOOWNERZORDER);
      }
    }
    if (!updated) {
      // GPU device lost: seamlessly re-host thumbnails onto m_hwnd and fall
      // back to GTK4 Cairo rendering without flashing a black screen.
      m_dcomp_failed = true;
      m_dcomp_app_grid_active = false;
      m_clear_dcomp_app_grid_on_after_paint = false;
      m_dcomp_thumbs_active = false;
      m_clear_dcomp_thumbs_on_after_paint = false;
      destroy_previews ();
      m_dcomp_layer->destroy ();
      m_dcomp_layer.reset ();
      create_previews (false, 0, true);
      if (m_ws_bg != nullptr) {
        gtk_widget_set_visible (m_ws_bg, m_search_mode ? FALSE : TRUE);
        gtk_widget_queue_draw (m_ws_bg);
      }
      return false;
    }
    return true;
  }

  void cancel_thumbs_gpu_prewarm ()
  {
    if (m_thumbs_prewarm_source != 0) {
      g_source_remove (m_thumbs_prewarm_source);
      m_thumbs_prewarm_source = 0;
    }
  }

  static gboolean thumbs_gpu_prewarm_cb (gpointer user_data)
  {
    auto *self = static_cast<OverviewView *> (user_data);
    self->m_thumbs_prewarm_source = 0;
    if (self->m_window == nullptr || self->m_thumbs == nullptr ||
        !gtk_widget_get_visible (self->m_window) ||
        !gtk_widget_get_visible (self->m_thumbs) ||
        self->m_target_state != ControlsState::WINDOW_PICKER ||
        !self->m_thumbs_has_pills || !self->is_dcomp_wallpaper_active ()) {
      return G_SOURCE_REMOVE;
    }
    if (any_view_animating ()) {
      self->m_thumbs_prewarm_source = g_timeout_add_full (
          G_PRIORITY_LOW, 80, thumbs_gpu_prewarm_cb, self, nullptr);
      return G_SOURCE_REMOVE;
    }
    if (self->capture_thumbs_gpu_snapshot () && self->m_dcomp_layer &&
        self->m_thumbs_gpu_cairo != nullptr && self->m_thumbs_gpu_ver != 0) {
      self->m_dcomp_layer->preupload_thumbs_overlay (
          self->m_thumbs_gpu_cairo, self->m_thumbs_gpu_ver);
    }
    return G_SOURCE_REMOVE;
  }

  void schedule_thumbs_gpu_prewarm ()
  {
    if (!is_dcomp_wallpaper_active () || !m_thumbs_has_pills ||
        m_thumbs == nullptr || has_valid_thumbs_gpu_snapshot ()) {
      return;
    }
    if (m_thumbs_prewarm_source != 0)
      return;
    m_thumbs_prewarm_source = g_idle_add_full (
        G_PRIORITY_LOW, thumbs_gpu_prewarm_cb, this, nullptr);
  }

  void preupload_dcomp_app_grid_if_ready ()
  {
    if (!is_dcomp_wallpaper_active () || m_app_grid_clip == nullptr)
      return;
    uint64_t ag_ver = 0;
    cairo_surface_t *ag_cs =
        app_grid_clip_get_cached_page0_cairo (m_app_grid_clip, &ag_ver);
    if (ag_cs != nullptr && ag_ver != 0)
      m_dcomp_layer->preupload_app_grid_overlay (ag_cs, ag_ver);
  }

  void invalidate_thumbs_gpu_snapshot ()
  {
    cancel_thumbs_gpu_prewarm ();
    g_clear_pointer (&m_thumbs_gpu_cairo, cairo_surface_destroy);
    m_thumbs_gpu_w = 0;
    m_thumbs_gpu_h = 0;
    m_thumbs_gpu_scale = 0;
  }

  void clear_dcomp_transition_overlays (bool commit = true)
  {
    m_dcomp_app_grid_active = false;
    m_clear_dcomp_app_grid_on_after_paint = false;
    m_dcomp_thumbs_active = false;
    m_clear_dcomp_thumbs_on_after_paint = false;
    if (m_dcomp_layer) {
      m_dcomp_layer->clear_app_grid_overlay (false);
      m_dcomp_layer->clear_thumbs_overlay (commit);
    }
  }

  bool capture_thumbs_gpu_snapshot ()
  {
    if (m_thumbs == nullptr || m_root == nullptr || m_window == nullptr ||
        !gtk_widget_get_visible (m_thumbs)) {
      return false;
    }
    const int w = gtk_widget_get_width (m_thumbs);
    const int h = gtk_widget_get_height (m_thumbs);
    if (w <= 0 || h <= 0)
      return false;
    const int scale = std::clamp (gtk_widget_get_scale_factor (m_window), 1, 2);
    if (m_thumbs_gpu_cairo != nullptr && m_thumbs_gpu_w == w &&
        m_thumbs_gpu_h == h && m_thumbs_gpu_scale == scale &&
        m_thumbs_gpu_ver != 0) {
      return true;
    }
    GtkNative *native = gtk_widget_get_native (m_thumbs);
    GskRenderer *renderer =
        native != nullptr ? gtk_native_get_renderer (native) : nullptr;
    if (renderer == nullptr)
      return false;
    graphene_point_t origin{};
    const graphene_point_t zero = GRAPHENE_POINT_INIT (0.0f, 0.0f);
    if (!gtk_widget_compute_point (m_thumbs, m_root, &zero, &origin))
      return false;

    GtkSnapshot *cap = gtk_snapshot_new ();
    if (scale > 1)
      gtk_snapshot_scale (cap, (float)scale, (float)scale);
    graphene_point_t neg = GRAPHENE_POINT_INIT (-origin.x, -origin.y);
    gtk_snapshot_translate (cap, &neg);
    gtk_widget_snapshot_child (m_root, m_thumbs, cap);
    GskRenderNode *node = gtk_snapshot_free_to_node (cap);
    if (node == nullptr)
      return false;
    graphene_rect_t bounds = GRAPHENE_RECT_INIT (
        0.0f, 0.0f, (float)(w * scale), (float)(h * scale));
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
    if (surf == nullptr ||
        cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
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

    g_clear_pointer (&m_thumbs_gpu_cairo, cairo_surface_destroy);
    m_thumbs_gpu_cairo = surf;
    static uint64_t s_thumbs_upload_gen = 0;
    m_thumbs_gpu_ver = ++s_thumbs_upload_gen;
    m_thumbs_gpu_w = w;
    m_thumbs_gpu_h = h;
    m_thumbs_gpu_scale = scale;
    return true;
  }

  bool has_valid_thumbs_gpu_snapshot () const
  {
    if (m_thumbs_gpu_cairo == nullptr || m_thumbs_gpu_ver == 0 ||
        m_window == nullptr) {
      return false;
    }
    const int rect_w = m_thumbs_rect.right - m_thumbs_rect.left;
    const int rect_h = m_thumbs_rect.bottom - m_thumbs_rect.top;
    if (rect_w <= 0 || rect_h <= 0)
      return false;
    const int scale = std::clamp (gtk_widget_get_scale_factor (m_window), 1, 2);
    if (m_thumbs_gpu_scale != scale)
      return false;
    const int expected_w = m_thumbs_gpu_w * scale;
    const int expected_h = m_thumbs_gpu_h * scale;
    return std::abs (rect_w - expected_w) <= 2 &&
           std::abs (rect_h - expected_h) <= 2;
  }

  bool sync_dcomp_app_grid_overlay (bool commit)
  {
    if (!is_dcomp_wallpaper_active () || m_app_grid_clip == nullptr)
      return false;
    uint64_t ag_ver = 0;
    cairo_surface_t *ag_cs =
        app_grid_clip_get_cached_page0_cairo (m_app_grid_clip, &ag_ver);
    if (ag_cs == nullptr)
      return false;
    const float fscale = static_cast<float> (
        m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                            : 1);
    return m_dcomp_layer->set_app_grid_overlay (
        ag_cs, ag_ver,
        static_cast<float> (m_grid_x) * fscale,
        static_cast<float> (m_grid_y) * fscale,
        static_cast<float> (m_grid_w) * fscale,
        static_cast<float> (m_grid_h) * fscale,
        static_cast<float> (m_grid_cur_slide_y) * fscale,
        static_cast<float> (std::clamp (m_grid_cur_opacity, 0.0, 1.0)),
        commit);
  }

  bool sync_dcomp_thumbs_overlay (bool commit)
  {
    if (!is_dcomp_wallpaper_active () || !has_valid_thumbs_gpu_snapshot ())
      return false;
    const float fscale = static_cast<float> (
        m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                            : 1);
    return m_dcomp_layer->set_thumbs_overlay (
        m_thumbs_gpu_cairo, m_thumbs_gpu_ver,
        static_cast<float> (m_thumbs_rect.left),
        static_cast<float> (m_thumbs_rect.top),
        static_cast<float> (m_thumbs_rect.right - m_thumbs_rect.left),
        static_cast<float> (m_thumbs_rect.bottom - m_thumbs_rect.top),
        static_cast<float> (m_thumbs_cur_scale),
        static_cast<float> (m_thumbs_cur_ty) * fscale,
        static_cast<float> (std::clamp (m_thumbs_cur_opacity, 0.0, 1.0)),
        commit);
  }

  void redraw_ws_bg ()
  {
    if (is_dcomp_wallpaper_active ()) {
      sync_dcomp_wallpaper_cards ();
    } else if (m_ws_bg != nullptr) {
      gtk_widget_queue_draw (m_ws_bg);
    }
  }

  void uncloak_if_needed ()
  {
    if (m_cloaked_for_open) {
      m_cloaked_for_open = false;
      winome::sanitize_gdk_gl_backing_windows ();
      HWND dh = dcomp_hwnd ();
      HWND lh = live_wp_hwnd ();
      HWND low = lowest_dcomp_overlay_hwnd ();
      // Ensure dcomp_hwnd -> live_wp_hwnd -> m_hwnd Z-order BEFORE uncloaking
      // and uncloak overlay layers FIRST so m_hwnd's dark backdrop never flashes.
      if (low != nullptr && is_visible_hwnd (m_hwnd) &&
          (GetWindow (m_hwnd, GW_HWNDPREV) != low ||
           (is_visible_hwnd (lh) && is_visible_hwnd (dh) &&
            GetWindow (lh, GW_HWNDPREV) != dh))) {
        restack_locked ();
      }
      if (dh != nullptr)
        set_hwnd_cloaked (dh, false);
      if (lh != nullptr)
        set_hwnd_cloaked (lh, false);
      set_hwnd_cloaked (m_hwnd, false);
      winome::sanitize_gdk_gl_backing_windows ();
    }
  }

  void cancel_uncloak_fallback ()
  {
    if (m_uncloak_fallback_timer != 0) {
      g_source_remove (m_uncloak_fallback_timer);
      m_uncloak_fallback_timer = 0;
    }
  }

  void cancel_vd_cloak_guard ()
  {
    if (m_vd_cloak_guard_timer != 0) {
      g_source_remove (m_vd_cloak_guard_timer);
      m_vd_cloak_guard_timer = 0;
    }
  }

  void ensure_overview_visible_on_active_desktop (int reported_active_index = -1)
  {
    if (m_hwnd == nullptr || !IsWindow (m_hwnd) || m_window == nullptr ||
        !gtk_widget_get_visible (m_window) ||
        m_target_state == ControlsState::HIDDEN) {
      return;
    }
    DWORD cloaked = 0;
    DwmGetWindowAttribute (m_hwnd, DWMWA_CLOAKED, &cloaked, sizeof (cloaked));
    const bool shell_cloaked =
        should_rescue_overview_vd_cloak (cloaked, true, true);
    HWND chrome_layers[] = {dcomp_hwnd (), live_wp_hwnd (), g_chrome_hwnd,
                            l5_chrome_hwnd (), active_folder_hwnd ()};
    // In Independent mode all monitors remain on native Desktop 0, so avoid
    // spamming redundant vd::pin_window_async() COM RPCs on every switch
    // unless Explorer actually shell-cloaked the window.
    if (ws::effective_mode () != ws::MultiMonitorWorkspaceMode::Independent ||
        shell_cloaked) {
      winome::vd::pin_window_async (m_hwnd);
      for (HWND ch : chrome_layers) {
        if (is_visible_hwnd (ch))
          winome::vd::pin_window_async (ch);
      }
    }

    if (shell_cloaked) {
      const auto snap = winome::vd::cached_snapshot ();
      int target_vd = resolve_native_desktop_for_overview_rescue (
          ws::effective_mode (), reported_active_index,
          snap.valid ? snap.active_index : -1);
      if (target_vd < 0)
        target_vd = winome::vd::current_index ();
      if (target_vd >= 0) {
        winome::vd::move_window_to_desktop (m_hwnd, target_vd);
        winome::vd::pin_window_async (m_hwnd);
        for (HWND ch : chrome_layers) {
          if (is_visible_hwnd (ch)) {
            DWORD ch_cloak = 0;
            DwmGetWindowAttribute (ch, DWMWA_CLOAKED, &ch_cloak,
                                   sizeof (ch_cloak));
            if ((ch_cloak & 0x2u /* DWM_CLOAKED_SHELL */) != 0) {
              winome::vd::move_window_to_desktop (ch, target_vd);
              winome::vd::pin_window_async (ch);
            }
          }
        }
        if (!m_cloaked_for_open) {
          HWND dh = dcomp_hwnd ();
          HWND lh = live_wp_hwnd ();
          HWND ov_after = HWND_TOPMOST;
          if (is_visible_hwnd (dh)) {
            SetWindowPos (dh, dcomp_insert_after_anchor (), 0, 0, 0, 0,
                          SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                              SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
            ov_after = dh;
          }
          if (is_visible_hwnd (lh)) {
            SetWindowPos (lh, ov_after, 0, 0, 0, 0,
                          SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                              SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
            ov_after = lh;
          }
          SetWindowPos (m_hwnd, ov_after, 0, 0, 0, 0,
                        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                            SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
          restack_locked ();
        }
        g_print ("[ov] rescued shell-cloaked overview mon=%p hwnd=%p -> vd=%d\n",
                 static_cast<void *> (m_monitor),
                 static_cast<void *> (m_hwnd), target_vd);
      }
    }
  }

  void schedule_vd_cloak_guard (guint delay_ms)
  {
    cancel_vd_cloak_guard ();
    m_vd_cloak_guard_timer =
        g_timeout_add (delay_ms, vd_cloak_guard_static_cb, this);
  }

  void cancel_finish_hide_backstop ()
  {
    if (m_finish_hide_backstop_timer != 0) {
      g_source_remove (m_finish_hide_backstop_timer);
      m_finish_hide_backstop_timer = 0;
    }
  }

  static bool has_closing_sibling_animating (const OverviewView *exclude)
  {
    for (const auto &up : g_views) {
      const OverviewView *v = up.get ();
      if (v == nullptr || v == exclude)
        continue;
      if (v->m_anim.source != 0 && v->m_anim.to_state == ControlsState::HIDDEN)
        return true;
    }
    return false;
  }

  void finish_hide_coordinated ()
  {
    std::vector<OverviewView *> batch;
    batch.push_back (this);
    for (const auto &up : g_views) {
      OverviewView *v = up.get ();
      if (v != nullptr && v != this && v->m_pending_finish_hide)
        batch.push_back (v);
    }
    // Hide the focused view FIRST so SetForegroundWindow() transfers focus
    // while its WS_EX_TOPMOST Overview still covers the desktop (zero flash).
    std::stable_sort (
        batch.begin (), batch.end (),
        [] (OverviewView *a, OverviewView *b) {
          const bool a_fg =
              (a->m_hwnd != nullptr && GetForegroundWindow () == a->m_hwnd) ||
              a == g_focused_view;
          const bool b_fg =
              (b->m_hwnd != nullptr && GetForegroundWindow () == b->m_hwnd) ||
              b == g_focused_view;
          return a_fg && !b_fg;
        });
    for (OverviewView *v : batch)
      v->m_pending_finish_hide = false;
    for (OverviewView *v : batch)
      v->finish_hide ();
  }

  void complete_open_uncloak (bool skip_restack = false,
                              bool skip_fs_eval = false)
  {
    m_uncloak_on_after_paint = false;
    m_overview_painted_for_open = false;
    cancel_uncloak_fallback ();
    if (m_window == nullptr || !gtk_widget_get_visible (m_window) ||
        m_target_state == ControlsState::HIDDEN) {
      m_start_anim_on_uncloak = false;
      m_swipe_v_uncloak_spring = false;
      return;
    }
    HMONITOR mon = resolve_monitor ();
    if (!skip_fs_eval && winome::panel_hidden_for_monitor (mon))
      winome::evaluate_fullscreen_state ();

    // If an opening swipe is still live or just lifted before Frame 0 paint,
    // snap GPU wallpaper + DWM thumbnails to the exact handoff progress BEFORE
    // uncloaking so the first visible pixel has zero jump or black flash.
    if (m_swipe_v_active && m_swipe_v_engine.active ()) {
      m_swipe_v_smoother.snap (m_swipe_v_engine.progress ());
      apply_vertical_overview_progress (m_swipe_v_smoother.value ());
    } else if (m_swipe_v_uncloak_spring) {
      apply_vertical_overview_progress (m_swipe_v_uncloak_start_p);
    }

    uncloak_if_needed ();
    schedule_vd_cloak_guard (100);
    if (m_start_anim_on_uncloak) {
      m_start_anim_on_uncloak = false;
      const ControlsState open_target = m_pending_open_state;
      const bool use_swipe_spring = m_swipe_v_uncloak_spring;
      const double spring_start_p = m_swipe_v_uncloak_start_p;
      const double spring_vel = m_swipe_v_uncloak_vel;
      const guint spring_dur = m_swipe_v_uncloak_dur;
      m_swipe_v_uncloak_spring = false;
      // Restore HIDDEN as prev_target so start_state_transition() selects the
      // opening easing curve (ease_out_sine) and anchors open-perf timing cleanly
      // AFTER cloaked paint0 has completed (zero Frame 0 -> Frame 1 collision).
      m_target_state = ControlsState::HIDDEN;
      start_state_transition (open_target, use_swipe_spring ? spring_dur : kOpenMs,
                              skip_restack);
      if (use_swipe_spring) {
        const AnimPolicy policy = current_overview_anim_policy ();
        const double target_p =
            (open_target == ControlsState::APP_GRID) ? 2.0 : 1.0;
        if (policy.enabled && m_anim.source != 0 &&
            std::fabs (target_p - spring_start_p) >= 0.008) {
          m_anim.use_spring = true;
          m_anim.spring_from_p = spring_start_p;
          m_anim.spring_to_p = target_p;
          m_anim.spring_cur_p = spring_start_p;
          m_anim_spring_max_t = policy.scale_spring_max_time_sec ();
          m_anim.spring.start (spring_start_p, target_p, spring_vel,
                               policy.scale_spring_omega (), true, 0.0, 2.0);
        }
      }
      apply_pending_open_ws_delta_if_any ();
    }
    // Focus was already acquired before Frame 0 in start_deferred_open_animation();
    // only re-acquire + restack here as a fallback if Windows refused foreground
    // while cloaked, keeping Frame 0 after-paint strictly <1ms.
    if (m_want_focus_on_open &&
        winome_shell_panel_top_popover_hwnd_for_monitor (mon) == nullptr &&
        GetForegroundWindow () != m_hwnd) {
      focus_overview_window (false);
      if (!skip_restack)
        restack_locked ();
    }
    if (m_want_focus_on_open && can_auto_focus_overview_search ()) {
      if (GetForegroundWindow () == m_hwnd)
        ensure_search_entry_focus ();
      else
        schedule_focus_verify ();
    }
  }

  void try_complete_open_uncloak (bool fallback_timed_out = false)
  {
    if (m_window == nullptr || !gtk_widget_get_visible (m_window) ||
        m_target_state == ControlsState::HIDDEN) {
      return;
    }
    HMONITOR mon = resolve_monitor ();
    const bool panel_pending =
        winome_shell_panel_has_pending_unhide_paint (mon);
    if (winome::should_complete_overview_uncloak (
            m_uncloak_on_after_paint, m_overview_painted_for_open,
            panel_pending, fallback_timed_out)) {
      complete_open_uncloak (false, false);
    }
  }

  void arm_uncloak_after_paint ()
  {
    m_uncloak_on_after_paint = true;
    m_overview_painted_for_open = false;
    if (m_window != nullptr) {
      if (GdkSurface *s = gtk_native_get_surface (GTK_NATIVE (m_window)))
        ensure_after_paint_hook (gdk_surface_get_frame_clock (s));
      gtk_widget_queue_draw (m_window);
    }
    if (m_ws_bg != nullptr)
      gtk_widget_queue_draw (m_ws_bg);
    cancel_uncloak_fallback ();
    // Keep the safety fallback generous (350ms) so slow cold opens (~130ms
    // setup + paint0) never prematurely uncloak m_hwnd before Frame 0 swaps
    // and flash an unpainted translucent white surface. Normal opens still
    // uncloak immediately on Frame 0 after-paint (~15-25ms).
    m_uncloak_fallback_timer =
        g_timeout_add (350, uncloak_fallback_static_cb, this);
  }

  GUID desktop_guid_for_index (int d) const
  {
    if (d >= 0 && d < static_cast<int> (m_desktops.size ()))
      return m_desktops[static_cast<size_t> (d)].id;
    return GUID{};
  }

  RECT resolve_monitor_rect () const
  {
    if (m_mon_rect.right > m_mon_rect.left &&
        m_mon_rect.bottom > m_mon_rect.top) {
      return m_mon_rect;
    }
    HMONITOR mon = resolve_monitor ();
    MONITORINFO mi{};
    mi.cbSize = sizeof (mi);
    if (mon != nullptr && GetMonitorInfoW (mon, &mi))
      return mi.rcMonitor;
    return RECT{0, 0, std::max (m_monitor_w, 1), std::max (m_monitor_h, 1)};
  }

  const WorkspaceWallpaperSlot *slot_for_desktop_index (int d) const
  {
    if (is_remote_peek_active ()) {
      const RECT rc =
          (m_content_mon_rect.right > m_content_mon_rect.left)
              ? m_content_mon_rect
              : resolve_monitor_rect ();
      return lookup_workspace_wallpaper_slot (
          desktop_guid_for_index (d), m_peek_monitor, rc);
    }
    return lookup_workspace_wallpaper_slot (
        desktop_guid_for_index (d), m_monitor, resolve_monitor_rect ());
  }

  // Always return THIS monitor's own wallpaper thumbnail (ignoring any active
  // remote-monitor peek), so Screen 2's workspace pills never borrow Screen 1's
  // wallpaper while Screen 2 is peeking Screen 1.
  GdkTexture *own_wallpaper_thumb_texture (int workspace_index = -1) const
  {
    if (g_using_live_wallpaper && g_live_wallpaper_owner == this &&
        !is_remote_peek_active ()) {
      if (g_live_wallpaper_thumb != nullptr)
        return g_live_wallpaper_thumb;
      if (g_live_wallpaper != nullptr)
        return g_live_wallpaper;
    }
    const HMONITOR mon = resolve_monitor ();
    const RECT rc = resolve_monitor_rect ();
    GUID own_guid{};
    const auto own_desktops = ws::desktops_for_monitor (mon);
    const int idx = (workspace_index >= 0)
                        ? workspace_index
                        : std::max (0, ws::active_for_monitor (mon));
    if (idx >= 0 && idx < static_cast<int> (own_desktops.size ()))
      own_guid = own_desktops[static_cast<size_t> (idx)].id;
    if (const auto *slot = lookup_workspace_wallpaper_slot (own_guid, mon, rc)) {
      if (slot->resolved.kind == winome::WallpaperKind::SolidColor)
        return nullptr;
      if (slot->asset) {
        return slot->asset->thumb_tex != nullptr ? slot->asset->thumb_tex
                                                 : slot->asset->full_tex;
      }
    }
    if (g_fallback_wallpaper_asset) {
      return g_fallback_wallpaper_asset->thumb_tex != nullptr
                 ? g_fallback_wallpaper_asset->thumb_tex
                 : g_fallback_wallpaper_asset->full_tex;
    }
    return nullptr;
  }

  GdkTexture *active_wallpaper_thumb_texture () const
  {
    if (g_using_live_wallpaper && g_live_wallpaper_owner == this) {
      if (g_live_wallpaper_thumb != nullptr)
        return g_live_wallpaper_thumb;
      if (g_live_wallpaper != nullptr)
        return g_live_wallpaper;
    }
    if (const auto *slot = slot_for_desktop_index (m_desktop_active)) {
      if (slot->resolved.kind == winome::WallpaperKind::SolidColor)
        return nullptr;
      if (slot->asset) {
        return slot->asset->thumb_tex != nullptr ? slot->asset->thumb_tex
                                                 : slot->asset->full_tex;
      }
    }
    if (g_fallback_wallpaper_asset) {
      return g_fallback_wallpaper_asset->thumb_tex != nullptr
                 ? g_fallback_wallpaper_asset->thumb_tex
                 : g_fallback_wallpaper_asset->full_tex;
    }
    return nullptr;
  }

  void sync_thumbs_wallpapers ()
  {
    invalidate_thumbs_gpu_snapshot ();
    if (m_thumbs == nullptr)
      return;
    if (g_using_live_wallpaper && g_live_wallpaper_owner == this) {
      overview_thumbs_set_wallpaper (m_thumbs, active_wallpaper_thumb_texture ());
      return;
    }
    if (m_desktops.empty ()) {
      overview_thumbs_set_wallpaper (m_thumbs, active_wallpaper_thumb_texture ());
      return;
    }
    const DWORD sys_bgr = GetSysColor (COLOR_DESKTOP);
    const uint32_t fallback_rgb =
        (static_cast<uint32_t> (GetRValue (sys_bgr)) << 16) |
        (static_cast<uint32_t> (GetGValue (sys_bgr)) << 8) |
        static_cast<uint32_t> (GetBValue (sys_bgr));
    std::vector<GdkTexture *> textures;
    std::vector<uint32_t> colors;
    textures.reserve (m_desktops.size ());
    colors.reserve (m_desktops.size ());
    GdkTexture *active_thumb_fallback = active_wallpaper_thumb_texture ();
    bool any_slot = false;
    for (size_t i = 0; i < m_desktops.size (); ++i) {
      const auto *slot = slot_for_desktop_index (static_cast<int> (i));
      if (slot != nullptr) {
        any_slot = true;
        colors.push_back (slot->resolved.color_rgb);
        if (slot->resolved.kind == winome::WallpaperKind::Image && slot->asset) {
          textures.push_back (slot->asset->thumb_tex != nullptr
                                  ? slot->asset->thumb_tex
                                  : slot->asset->full_tex);
        } else {
          textures.push_back (nullptr);
        }
      } else {
        textures.push_back (active_thumb_fallback);
        colors.push_back (fallback_rgb);
      }
    }
    if (!any_slot) {
      overview_thumbs_set_wallpaper (m_thumbs, active_wallpaper_thumb_texture ());
      return;
    }
    overview_thumbs_set_per_desktop_wallpapers (m_thumbs, textures, colors);
  }

  void ensure_view_wallpapers_loaded (const RECT &mon_rect)
  {
    m_mon_rect = mon_rect;
    const HMONITOR target_mon =
        is_remote_peek_active () ? m_peek_monitor : m_monitor;
    const RECT target_rc =
        (is_remote_peek_active () &&
         m_content_mon_rect.right > m_content_mon_rect.left)
            ? m_content_mon_rect
            : mon_rect;
    const auto *active_slot = slot_for_desktop_index (m_desktop_active);
    if (active_slot == nullptr) {
      if (!is_remote_peek_active () && has_warm_wallpaper_cache ()) {
        // Warm fallback wallpaper is already decoded in RAM (e.g. startup
        // prewarm ran before ws::init() populated real VD GUIDs). Paint the
        // warm fallback immediately and reconcile per-desktop slots off-thread
        // after the 250ms open animation settles, avoiding a 130-200ms UI stall.
        schedule_open_wallpaper_validate_async (380);
        return;
      }
      load_wallpapers_sync_for_monitor (target_mon, target_rc, m_desktops,
                                        m_desktop_active);
      return;
    }
    // If a newly created virtual desktop does not yet have its own exact slot
    // cached, kick off an off-thread refresh immediately while the same-monitor
    // fallback slot renders cleanly on Frame 0.
    bool any_missing_exact = false;
    for (size_t i = 0; i < m_desktops.size (); ++i) {
      if (!has_exact_workspace_wallpaper_slot (m_desktops[i].id, target_mon,
                                               target_rc)) {
        any_missing_exact = true;
        break;
      }
    }
    if (any_missing_exact) {
      start_workspace_wallpapers_refresh_async (false, true);
      return;
    }
    // Defer and throttle background Slideshow / Spotlight validation so
    // opening Overview never spawns a worker thread + Explorer COM RPC right
    // in the middle of the 250ms open animation. Explicit WM_SETTINGCHANGE
    // wallpaper updates still trigger overview_validate_wallpaper_async().
    const gint64 now_us = g_get_monotonic_time ();
    if (g_wallpaper_last_validated_us == 0 ||
        (now_us - g_wallpaper_last_validated_us) >= 15LL * 1000LL * 1000LL) {
      schedule_open_wallpaper_validate_async (420);
    }
  }

  void dismiss (const char *reason)
  {
    if (winome::get_config ().multi_monitor_overview_linked)
      close_overview (reason);
    else
      close_overview_for_monitor (reason, resolve_monitor ());
  }

  // Static GTK/GLib callback trampolines forwarding to `this`.
  static gboolean uncloak_fallback_static_cb (gpointer ud) {
    auto *self = static_cast<OverviewView *> (ud);
    self->m_uncloak_fallback_timer = 0;
    if (!self->m_placed)
      return G_SOURCE_REMOVE;
    self->try_complete_open_uncloak (true);
    return G_SOURCE_REMOVE;
  }
  static gboolean finish_hide_backstop_static_cb (gpointer ud) {
    auto *self = static_cast<OverviewView *> (ud);
    self->m_finish_hide_backstop_timer = 0;
    if (self->m_pending_finish_hide) {
      self->m_pending_finish_hide = false;
      self->finish_hide ();
    }
    return G_SOURCE_REMOVE;
  }
  static gboolean vd_cloak_guard_static_cb (gpointer ud) {
    auto *self = static_cast<OverviewView *> (ud);
    self->m_vd_cloak_guard_timer = 0;
    self->ensure_overview_visible_on_active_desktop (-1);
    return G_SOURCE_REMOVE;
  }
  static gboolean ws_commit_static_cb (gpointer ud) {
    auto *self = static_cast<OverviewView *> (ud);
    self->m_ws_commit_timer = 0;
    self->flush_pending_ws_commit (false, nullptr);
    return G_SOURCE_REMOVE;
  }
  static gboolean post_switch_prune_static_cb (gpointer ud) {
    auto *self = static_cast<OverviewView *> (ud);
    self->m_post_switch_prune_timer = 0;
    self->run_post_switch_dynamic_prune ();
    return G_SOURCE_REMOVE;
  }
  static gboolean hover_anim_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud) {
    return static_cast<OverviewView *> (ud)->hover_anim_tick (w, c, nullptr);
  }
  static gboolean hover_idle_hide_static_cb (gpointer ud) {
    return static_cast<OverviewView *> (ud)->hover_idle_hide_cb (nullptr);
  }
  static void on_overview_after_paint_cb (GdkFrameClock *c, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_overview_after_paint (c, nullptr);
  }
  static gboolean settle_hover_static_cb (gpointer ud) {
    return static_cast<OverviewView *> (ud)->settle_hover_cb (nullptr);
  }
  static gboolean overview_place_idle_cb (gpointer ud) {
    return static_cast<OverviewView *> (ud)->overview_place_idle (nullptr);
  }
  static gboolean overview_place_opening_idle_cb (gpointer ud) {
    return static_cast<OverviewView *> (ud)->overview_place_opening_idle (nullptr);
  }
  static gboolean anim_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud) {
    return static_cast<OverviewView *> (ud)->anim_tick (w, c, nullptr);
  }
  static gboolean switch_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud) {
    return static_cast<OverviewView *> (ud)->switch_tick (w, c, nullptr);
  }
  static gboolean peek_snap_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud) {
    return static_cast<OverviewView *> (ud)->peek_snap_tick (w, c);
  }
  static gboolean swipe_render_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud) {
    return static_cast<OverviewView *> (ud)->swipe_render_tick (w, c);
  }
  static gboolean delayed_rebuild_static_cb (gpointer ud) {
    return static_cast<OverviewView *> (ud)->delayed_rebuild_cb (nullptr);
  }
  static gboolean drag_scale_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud) {
    return static_cast<OverviewView *> (ud)->drag_scale_tick (w, c, nullptr);
  }
  static gboolean drag_snapback_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud) {
    return static_cast<OverviewView *> (ud)->drag_snapback_tick (w, c, nullptr);
  }
  static gboolean drag_ws_shrink_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud) {
    return static_cast<OverviewView *> (ud)->drag_ws_shrink_tick (w, c);
  }
  static void on_thumbs_size_changed_cb (void *ud) {
    static_cast<OverviewView *> (ud)->recenter_thumbs_and_shift_minis ();
  }
  static gboolean focus_verify_static_cb (gpointer ud) {
    return static_cast<OverviewView *> (ud)->focus_verify_cb (nullptr);
  }
  static void on_overview_surface_layout_cb (GdkSurface *s, int w, int h, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_overview_surface_layout (s, w, h, nullptr);
  }
  static gboolean search_fade_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud) {
    return static_cast<OverviewView *> (ud)->search_fade_tick (w, c, nullptr);
  }
  static void on_realize_cb (GtkWidget *w, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_realize (w, nullptr);
  }
  static void on_overview_map_cb (GtkWidget *w, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_overview_map (w, nullptr);
  }
  static void on_root_motion_cb (GtkEventControllerMotion *m, double x, double y, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_root_motion (m, x, y, nullptr);
  }
  static void on_root_motion_leave_cb (GtkEventControllerMotion *m, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_root_motion_leave (m, nullptr);
  }
  static void on_drag_begin_cb (GtkGestureDrag *d, double x, double y, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_drag_begin (d, x, y, nullptr);
  }
  static void on_drag_update_cb (GtkGestureDrag *d, double dx, double dy, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_drag_update (d, dx, dy, nullptr);
  }
  static void on_drag_end_cb (GtkGestureDrag *d, double dx, double dy, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_drag_end (d, dx, dy, nullptr);
  }
  static void on_drag_cancel_cb (GtkGesture *g, GdkEventSequence *seq, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_drag_cancel (g, seq);
  }
  static void on_click_released_cb (GtkGestureClick *g, int n, double x, double y, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_click_released (g, n, x, y, nullptr);
  }
  static gboolean on_overview_key_pressed_cb (GtkEventControllerKey *c, guint kv, guint kc, GdkModifierType st, gpointer ud) {
    return static_cast<OverviewView *> (ud)->on_overview_key_pressed (c, kv, kc, st, nullptr);
  }
  static gboolean on_overview_scroll_cb (GtkEventControllerScroll *c, double dx, double dy, gpointer ud) {
    return static_cast<OverviewView *> (ud)->on_overview_scroll (c, dx, dy, nullptr);
  }
  static void on_thumb_clicked_cb (int idx, void *ud) {
    static_cast<OverviewView *> (ud)->on_thumb_clicked (idx, nullptr);
  }
  static void on_thumb_add_desktop_cb (void *ud) {
    static_cast<OverviewView *> (ud)->on_thumb_add_desktop (nullptr);
  }
  static void on_thumb_remove_desktop_cb (int idx, void *ud) {
    static_cast<OverviewView *> (ud)->on_thumb_remove_desktop (idx, nullptr);
  }
  static void on_dash_show_apps_clicked_cb (void *ud) {
    static_cast<OverviewView *> (ud)->on_dash_show_apps_clicked (nullptr);
  }
  static void on_dash_changed_cb (void *ud) {
    static_cast<OverviewView *> (ud)->on_dash_changed (nullptr);
  }
  static bool on_dash_workspace_drop_cb (const std::string &app_id,
                                         const std::wstring &exe_path,
                                         double root_x, double root_y,
                                         bool commit, void *ud) {
    return static_cast<OverviewView *> (ud)->on_dash_workspace_drop (
        app_id, exe_path, root_x, root_y, commit);
  }
  static bool on_app_grid_dash_drop_cb (const std::string &app_id,
                                        double overlay_x, double overlay_y,
                                        GtkWidget *coord_widget, bool commit,
                                        void *ud) {
    return static_cast<OverviewView *> (ud)->on_app_grid_dash_drop (
        app_id, overlay_x, overlay_y, coord_widget, commit);
  }
  static void on_app_grid_launch_done_cb (void *ud) {
    static_cast<OverviewView *> (ud)->on_app_grid_launch_done (nullptr);
  }
  static void on_app_grid_pins_changed_cb (void *ud) {
    static_cast<OverviewView *> (ud)->on_app_grid_pins_changed (nullptr);
  }
  static void on_app_grid_folder_toggled_cb (bool open, void *ud) {
    static_cast<OverviewView *> (ud)->on_app_grid_folder_toggled (open, nullptr);
  }
  static void on_search_changed_cb (GtkEditable *ed, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_search_changed (ed, nullptr);
  }
  static void on_search_icon_press_cb (GtkEntry *e, GtkEntryIconPosition pos, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_search_icon_press (e, pos, nullptr);
  }
  static void on_search_activate_cb (GtkEntry *e, gpointer ud) {
    static_cast<OverviewView *> (ud)->on_search_activate (e, nullptr);
  }
  static void on_search_view_close_cb (const char *reason, bool discard_focus, void *ud) {
    static_cast<OverviewView *> (ud)->on_search_view_close_overview (reason, discard_focus, nullptr);
  }
  static void on_search_view_activate_cb (HWND hwnd, int desktop_index, void *ud) {
    static_cast<OverviewView *> (ud)->on_search_view_activate_window (hwnd, desktop_index, nullptr);
  }
  static std::vector<SearchWindowCandidate> on_search_view_get_windows_cb (void *ud) {
    return static_cast<OverviewView *> (ud)->on_search_view_get_open_windows (nullptr);
  }
  static void on_search_view_open_settings_cb (const char *page, void *ud) {
    static_cast<OverviewView *> (ud)->on_search_view_open_settings (page, nullptr);
  }

// The chrome (icon, close button, caption) follows the SCALED preview rect
// (windowPreview.js _adjustOverlayOffsets).
RECT
slot_display_rect (int index)
{
  if (index < 0 || index >= (int)m_slots.size ())
    return RECT{0, 0, 0, 0};
  const SlotEntry &slot = m_slots[index];
  if (slot.current_scale != 1.0)
    return scale_rect_around_center (slot.rect, slot.current_scale);
  return slot.rect;
}

RECT
hover_display_rect (void)
{
  int index = m_hover_index >= 0 ? m_hover_index : m_last_hovered_slot;
  return slot_display_rect (index);
}

int
slot_at_cursor (void)
{
  if (m_hwnd == nullptr || m_drag_slot >= 0 || m_drag_active ||
      m_drag_snapback_source != 0)
    return -1;
  POINT pt;
  if (!GetCursorPos (&pt) || !ScreenToClient (m_hwnd, &pt))
    return -1;
  const int active_ws = std::max (m_desktop_active, 0);
  for (int i = 0; i < (int)m_slots.size (); ++i) {
    if (m_slots[i].desktop_index != active_ws)
      continue;
    const RECT r = slot_display_rect (i);
    if (pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom)
      return i;
  }
  return -1;
}

void
activate_slot_and_close (int index, const char *reason)
{
  HWND target =
      (index >= 0 && index < (int)m_slots.size ()) ? m_slots[index].target : nullptr;
  int target_ws =
      (index >= 0 && index < (int)m_slots.size ()) ? m_slots[index].desktop_index : -1;
  overview_activate_window_and_close (target, target_ws, reason);
}

void
sync_active_workspace_for_activate_close (int target_ws)
{
  const int ws_count = std::max (static_cast<int> (m_desktops.size ()), 1);
  if (target_ws < 0 || target_ws >= ws_count || target_ws == m_desktop_active)
    return;
  const int scale =
      m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                          : 1;
  m_desktop_active = target_ws;
  m_ws_full_boxes.resize (static_cast<size_t> (ws_count));
  for (int d = 0; d < ws_count; ++d) {
    m_ws_full_boxes[static_cast<size_t> (d)] =
        full_box_for_desktop (d, target_ws, m_bg_full, m_bg_picker,
                              m_monitor_w, scale);
  }
  for (SlotEntry &s : m_slots) {
    int d = std::clamp (s.desktop_index, 0, ws_count - 1);
    const RECT &ws_full_d = m_ws_full_boxes[static_cast<size_t> (d)];
    s.minimized = (d == target_ws) && s.minimized_any;
    if (s.minimized) {
      s.start = compute_minimized_corner_rect (ws_full_d);
    } else {
      s.start = (d == target_ws)
                    ? s.canonical_start
                    : remap_rect_between_boxes (s.canonical_start, m_bg_full,
                                                ws_full_d);
    }
  }
}

void
prepare_slot_for_activate_close (HWND target)
{
  if (target == nullptr || !IsWindow (target))
    return;
  const bool was_iconic = (IsIconic (target) != FALSE);
  for (SlotEntry &s : m_slots) {
    if (s.target != target)
      continue;
    if (was_iconic) {
      s.minimized = false;
      s.minimized_any = false;
      s.start = s.canonical_start;
      if (m_app_grid_mode || m_search_mode || s.current_opacity == 0) {
        s.current = compute_minimized_corner_rect (m_bg_full);
        s.current_opacity = 0;
      }
    }
    break;
  }
  // Re-establish back-to-front DWM thumbnail stacking for the active workspace
  // (above all inactive workspaces) with @target promoted to the very top.
  reorder_active_workspace_thumbs (target);
  m_thumbs_zorder_dirty = false;
}


void
keep_hover_alive_from_chrome (void)
{
  if (m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005) {
    set_hover (-1, true);
    return;
  }
  cancel_hover_idle ();
  if (m_hover_index < 0 && m_last_hovered_slot >= 0 &&
      m_last_hovered_slot < (int)m_slots.size ()) {
    set_hover (m_last_hovered_slot);
  } else if (m_hover_index >= 0 && m_overlay_to < 1.0) {
    overlay_fade_start (1.0);
    hover_layout_chrome ();
  }
}

// Position the close button, app icon, and caption pill against the current
// scaled preview rect.
void
hover_layout_chrome (void)
{
  int index = m_hover_index >= 0 ? m_hover_index : m_last_hovered_slot;
  if (m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005 ||
      index < 0 || index >= (int)m_slots.size () ||
      !IsWindow (m_slots[index].target) ||
      (m_overlay_opacity <= 0.001 && m_overlay_to <= 0.01)) {
    if (g_chrome_owner_view == this) {
      overlay_hide_all ();
      g_chrome_owner_view = nullptr;
    }
    return;
  }
  if (g_chrome_window != nullptr && !gtk_widget_get_realized (g_chrome_window))
    gtk_widget_realize (g_chrome_window);

  const SlotEntry &slot = m_slots[index];
  RECT disp = hover_display_rect ();
  const bool chrome_changed =
      (g_chrome_target != slot.target || g_chrome_owner_view != this ||
       !is_visible_hwnd (g_chrome_hwnd));
  g_chrome_target = slot.target;
  chrome_show_at (this, disp);
  icon_show_at (this, disp, slot.target);
  caption_show_at (this, disp);
  // Skip expensive EnumDisplayMonitors + 48-HWND Z-order scans on pure
  // hover-scale animation frames when chrome is already visible for this slot.
  if (chrome_changed)
    restack_locked ();
}

// Frame-clock driver for the hover scale + caption fade animations: locked
// to the display refresh instead of a fixed 16ms timer beating against it.
gboolean
hover_anim_tick (GtkWidget *widget, GdkFrameClock *clock, gpointer user_data)
{
  (void)widget;
  (void)user_data;
  if (m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005 ||
      m_anim.source != 0 || m_switch_source != 0 || is_any_swipe_active () ||
      m_target_state == ControlsState::HIDDEN) {
    m_scale_anims.clear ();
    m_hover_index = -1;
    m_last_hovered_slot = -1;
    m_overlay_opacity = 0.0;
    m_overlay_from = 0.0;
    m_overlay_to = 0.0;
    if (g_chrome_owner_view == this) {
      overlay_hide_all ();
      g_chrome_owner_view = nullptr;
    }
    m_scale_anim_source = 0;
    return G_SOURCE_REMOVE;
  }
  gint64 now = gdk_frame_clock_get_frame_time (clock);

  bool active = false;
  for (ScaleAnim &anim : m_scale_anims) {
    double t = (now - anim.start_us) / 1000.0 / (double)kWindowScaleMs;
    if (t < 0.0)
      t = 0.0;   // frame timestamp can predate the anim start
    if (t > 1.0)
      t = 1.0;
    double e = ease_out_quad (t);
    double s = anim.from + (anim.to - anim.from) * e;
    double final_s = (t < 1.0) ? s : anim.to;
    if (anim.index >= 0 && anim.index < (int)m_slots.size () &&
        anim.index != m_drag_slot && anim.index != m_drag_snapback_slot) {
      SlotEntry &slot = m_slots[anim.index];
      slot.current_scale = final_s;
      apply_thumb_rect (slot, scale_rect_around_center (slot.rect, final_s),
                        255);
    }
    if (t < 1.0)
      active = true;
  }
  m_scale_anims.erase (
      std::remove_if (m_scale_anims.begin (), m_scale_anims.end (),
                      [now] (const ScaleAnim &a) {
                        return (now - a.start_us) / 1000.0 >=
                               (double)kWindowScaleMs;
                      }),
      m_scale_anims.end ());

  // Unified overlay fade across close button, app icon, and caption pill.
  if (m_overlay_opacity != m_overlay_to) {
    double t = m_overlay_anim_ms > 0
                   ? (now - m_overlay_anim_start) / 1000.0 /
                         (double)m_overlay_anim_ms
                   : 1.0;
    if (t < 0.0)
      t = 0.0;
    if (t > 1.0)
      t = 1.0;
    double e = ease_out_quad (t);
    m_overlay_opacity =
        m_overlay_from + (m_overlay_to - m_overlay_from) * e;
    if (t >= 1.0) {
      m_overlay_opacity = m_overlay_to;
      if (m_overlay_to <= 0.01)
        if (g_chrome_owner_view == this) {
      overlay_hide_all ();
      g_chrome_owner_view = nullptr;
    }
    } else {
      active = true;
    }
  }

  hover_layout_chrome ();

  if (!active && m_scale_anims.empty () &&
      m_overlay_opacity == m_overlay_to) {
    if (m_hover_index < 0)
      m_last_hovered_slot = -1;
    m_scale_anim_source = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

void
hover_anim_ensure (void)
{
  if (m_scale_anim_source == 0)
    m_scale_anim_source = gtk_widget_add_tick_callback (
        m_window, hover_anim_tick_cb, this, nullptr);
}

void
hover_scale_start (int index, double to)
{
  if (index < 0 || index >= (int)m_slots.size ())
    return;
  double from = m_slots[index].current_scale;
  for (ScaleAnim &a : m_scale_anims) {
    if (a.index == index) {
      a.from = from;
      a.to = to;
      a.start_us = g_get_monotonic_time ();
      hover_anim_ensure ();
      return;
    }
  }
  if (std::fabs (from - to) < 1e-6)
    return;
  m_scale_anims.push_back (
      ScaleAnim{index, from, to, g_get_monotonic_time ()});
  hover_anim_ensure ();
}

void
overlay_fade_start (double to)
{
  if (to > 0.5 && m_overlay_opacity <= 0.01)
    m_overlay_opacity = 0.02;
  m_overlay_from = m_overlay_opacity;
  m_overlay_to = to;
  m_overlay_anim_start = g_get_monotonic_time ();
  m_overlay_anim_ms = kOverlayFadeMs;
  hover_anim_ensure ();
}

// WINDOW_OVERLAY_IDLE_HIDE_TIMEOUT: hide the overlay 750ms after the pointer
// left, unless it is over the preview or one of the overlay pieces (GNOME's
// idle check looks at has-pointer on the close button / icon / title).
gboolean
hover_idle_hide_cb (gpointer user_data)
{
  (void)user_data;

  if (m_drag_slot >= 0 || m_drag_active || m_drag_snapback_source != 0 ||
      m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005) {
    m_hover_idle_source = 0;
    if (m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005)
      if (g_chrome_owner_view == this) {
      overlay_hide_all ();
      g_chrome_owner_view = nullptr;
    }
    return G_SOURCE_REMOVE;
  }

  if (cursor_over_chrome_window ())
    return G_SOURCE_CONTINUE;

  // Pointer back on the preview (it may have travelled over a chrome
  // window, which swallows the overview's motion events).
  if (m_hover_index >= 0 && m_hover_index < (int)m_slots.size () &&
      m_hwnd != nullptr) {
    RECT r = slot_display_rect (m_hover_index);
    POINT pt;
    if (GetCursorPos (&pt) && ScreenToClient (m_hwnd, &pt) &&
        pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom) {
      m_hover_idle_source = 0;
      return G_SOURCE_REMOVE;
    }
  }

  m_hover_idle_source = 0;
  int index = m_hover_index;
  m_last_hovered_slot = index;
  m_hover_index = -1;
  overlay_fade_start (0.0);
  hover_scale_start (index, 1.0);
  return G_SOURCE_REMOVE;
}

void
schedule_hover_idle_hide (void)
{
  if (m_hover_idle_source != 0)
    return;
  m_hover_idle_source =
      g_timeout_add (kOverlayIdleHideMs, hover_idle_hide_static_cb, this);
}

void
cancel_hover_idle (void)
{
  if (m_hover_idle_source != 0) {
    g_source_remove (m_hover_idle_source);
    m_hover_idle_source = 0;
  }
}

void
set_hover (int index, bool immediate = false, bool snap_thumb_rects = true)
{
  if (immediate) {
    cancel_hover_idle ();
    m_scale_anims.clear ();
    if (m_scale_anim_source != 0 && m_window != nullptr) {
      gtk_widget_remove_tick_callback (m_window, m_scale_anim_source);
      m_scale_anim_source = 0;
    }
    // Snap any scaled preview back to its slot rect unless a state transition
    // is about to smoothly interpolate from the live zoomed s.current rect
    // (preventing a backward shrink-then-expand oscillation on window click).
    for (int i = 0; i < (int)m_slots.size (); ++i) {
      SlotEntry &s = m_slots[i];
      if (!snap_thumb_rects || i == m_drag_slot || i == m_drag_snapback_slot) {
        s.current_scale = 1.0;
        continue;
      }
      if (s.current_scale != 1.0) {
        BYTE op = (m_search_mode || m_search_fade_cur > 0.005)
                      ? 0
                      : (m_app_grid_mode ? s.grid_opacity : 255);
        apply_thumb_rect (s, s.rect, op);
        s.current_scale = 1.0;
      }
    }
    m_last_hovered_slot = -1;
    m_hover_index = -1;
    m_overlay_opacity = 0.0;
    m_overlay_from = 0.0;
    m_overlay_to = 0.0;
    if (g_chrome_owner_view == this) {
      overlay_hide_all ();
      g_chrome_owner_view = nullptr;
    }
    return;
  }

  if (m_drag_slot >= 0 || m_drag_active || m_drag_snapback_source != 0 ||
      m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005 ||
      m_anim.source != 0 || m_switch_source != 0 || is_any_swipe_active () ||
      m_search_fade_source != 0 || m_target_state == ControlsState::HIDDEN)
    return;
  cancel_settle_hover ();

  if (index == m_hover_index) {
    if (index >= 0) {
      cancel_hover_idle ();
      bool missing_chrome =
          (g_chrome_window != nullptr &&
           !gtk_widget_get_visible (g_chrome_window)) ||
          !g_l5_chrome.is_slot_visible (DCompOverviewChromeHost::Slot::Icon) ||
          !g_l5_chrome.is_slot_visible (DCompOverviewChromeHost::Slot::Caption);
      if (missing_chrome || m_overlay_to < 1.0) {
        overlay_fade_start (1.0);
        hover_layout_chrome ();
      }
    }
    return;
  }

  // windowPreview.js: overlayEnabled = active && stateAdjustment === 1 —
  // the hover chrome is disabled until open/transition/workspace-switch
  // animations settle on WINDOW_PICKER (and never active during search).
  if (m_anim.source != 0 || m_switch_source != 0 || is_any_swipe_active () ||
      m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005 ||
      m_target_state != ControlsState::WINDOW_PICKER)
    return;

  int previous = m_hover_index;
  cancel_hover_idle ();

  if (index < 0 || index >= (int)m_slots.size ()) {
    // GNOME keeps the overlay for 750ms after the pointer left the preview.
    if (previous >= 0)
      schedule_hover_idle_hide ();
    return;
  }

  const SlotEntry &slot = m_slots[index];
  if (!IsWindow (slot.target) ||
      slot.desktop_index != std::max (m_desktop_active, 0)) {
    if (previous >= 0)
      schedule_hover_idle_hide ();
    return;
  }

  if (g_chrome_owner_view != nullptr && g_chrome_owner_view != this)
    g_chrome_owner_view->set_hover (-1, true);
  g_chrome_owner_view = this;
  m_hover_index = index;
  m_last_hovered_slot = index;

  // Caption pill below the preview.
  std::string cap_title = hwnd_title_utf8 (slot.target);
  if (cap_title.empty ())
    cap_title = hwnd_process_name_utf8 (slot.target);
  g_caption_text = std::move (cap_title);
  overlay_fade_start (1.0);

  // Scale up the preview (WINDOW_SCALE_TIME EASE_OUT_QUAD); the previous
  // one shrinks back at the same time.
  int scale = gtk_widget_get_scale_factor (m_window);
  hover_scale_start (index, slot_hover_target_scale (slot.rect, scale));
  if (previous >= 0 && previous != index)
    hover_scale_start (previous, 1.0);

  hover_layout_chrome ();
}

  bool point_hits_l5_hover_chrome (int px, int py) const
  {
    if (g_chrome_owner_view != this)
      return false;
    const POINT spt{m_mon_rect.left + px, m_mon_rect.top + m_panel_height + py};
    const RECT icon_rc =
        g_l5_chrome.slot_screen_rect (DCompOverviewChromeHost::Slot::Icon);
    if (icon_rc.right > icon_rc.left && PtInRect (&icon_rc, spt) != FALSE)
      return true;
    const RECT cap_rc =
        g_l5_chrome.slot_screen_rect (DCompOverviewChromeHost::Slot::Caption);
    if (cap_rc.right > cap_rc.left && PtInRect (&cap_rc, spt) != FALSE)
      return true;
    return false;
  }

  void
  on_root_motion (GtkEventControllerMotion *motion, double x, double y,
                  gpointer user_data)
  {
    (void)motion;
    (void)user_data;
    if (m_window == nullptr)
      return;
    if (m_drag_slot >= 0 || m_drag_active || m_drag_snapback_source != 0 ||
        m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005 ||
        m_anim.source != 0 || m_switch_source != 0 ||
        m_search_fade_source != 0 || m_target_state == ControlsState::HIDDEN)
      return;
    cancel_settle_hover ();
    if (m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005) {
      set_hover (-1, true);
      return;
    }

    int scale = gtk_widget_get_scale_factor (m_window);
    int px = (int)(x * scale);
    int py = (int)(y * scale);
    const int active_ws = std::max (m_desktop_active, 0);

    for (int i = 0; i < (int)m_slots.size (); ++i) {
      if (m_slots[i].desktop_index != active_ws)
        continue;
      const RECT r = slot_display_rect (i);
      if (px >= r.left && px < r.right && py >= r.top && py < r.bottom) {
        set_hover (i);
        return;
      }
    }
    const int keep_idx = m_hover_index >= 0 ? m_hover_index : m_last_hovered_slot;
    if (keep_idx >= 0 && keep_idx < static_cast<int> (m_slots.size ()) &&
        m_slots[static_cast<size_t> (keep_idx)].desktop_index == active_ws &&
        point_hits_l5_hover_chrome (px, py)) {
      set_hover (keep_idx);
      return;
    }
    set_hover (-1);
  }

void
on_root_motion_leave (GtkEventControllerMotion *motion, gpointer user_data)
{
  (void)motion;
  (void)user_data;
  if (m_drag_slot >= 0 || m_drag_active || m_drag_snapback_source != 0 ||
      m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005 ||
      m_anim.source != 0 || m_switch_source != 0 || is_any_swipe_active () ||
      m_search_fade_source != 0 || m_target_state == ControlsState::HIDDEN)
    return;
  cancel_settle_hover ();
  // Keep the hover alive while the pointer is over the chrome windows (they
  // took the input; we would otherwise see a spurious leave).
  if (cursor_over_chrome_window ())
    return;
  set_hover (-1);
}


// --- previews -------------------------------------------------------------------

void
clear_peek_leaving (void)
{
  for (SlotEntry &ls : m_peek_leaving) {
    if (ls.thumb != nullptr)
      DwmUnregisterThumbnail (ls.thumb);
  }
  m_peek_leaving.clear ();
  m_ws_peek_out_from.clear ();
  m_ws_peek_out_to.clear ();
  m_ws_peek_out_cur.clear ();
  m_peek_out_monitor = nullptr;
  m_peek_out_live_dwm_target = {};
  m_peek_out_panel_height = 0;
  m_peek_out_desktop_guids.clear ();
}

void
destroy_previews (void)
{
  clear_pending_dwm_frame ();
  clear_peek_leaving ();
  for (SlotEntry &e : m_slots)
    if (e.thumb != nullptr)
      DwmUnregisterThumbnail (e.thumb);
  m_slots.clear ();
  m_top_registered_thumb = nullptr;
  m_scale_anims.clear ();
  m_hover_index = -1;
  m_last_hovered_slot = -1;
  reset_drag_state (false);
}

void
init_slot_thumb_source (SlotEntry &e)
{
  e.has_source_rect = false;
  e.base_source_rect = RECT{};
  if (e.thumb == nullptr || e.target == nullptr || !IsWindow (e.target))
    return;
  SIZE src_size{};
  if (FAILED (DwmQueryThumbnailSourceSize (e.thumb, &src_size)) ||
      src_size.cx <= 0 || src_size.cy <= 0) {
    return;
  }
  if (IsIconic (e.target)) {
    e.base_source_rect = RECT{0, 0, src_size.cx, src_size.cy};
    e.has_source_rect = true;
    return;
  }
  RECT win_rect{};
  RECT ext_rect{};
  const bool got_win = (GetWindowRect (e.target, &win_rect) != FALSE);
  const bool got_ext = SUCCEEDED (DwmGetWindowAttribute (
      e.target, DWMWA_EXTENDED_FRAME_BOUNDS, &ext_rect, sizeof (ext_rect)));
  if (got_win && got_ext) {
    e.has_source_rect = winome::compute_dwm_thumbnail_source_rect (
        win_rect, ext_rect, src_size, &e.base_source_rect);
    if (debug_get_flags ().zorder_trace) {
      g_print ("[ov-thumb] hwnd=%p win=(%ld,%ld,%ld,%ld) ext=(%ld,%ld,%ld,%ld) "
               "src_sz=(%ldx%ld) rcSrc=(%ld,%ld,%ld,%ld)\n",
               static_cast<void *> (e.target),
               win_rect.left, win_rect.top, win_rect.right, win_rect.bottom,
               ext_rect.left, ext_rect.top, ext_rect.right, ext_rect.bottom,
               src_size.cx, src_size.cy,
               e.base_source_rect.left, e.base_source_rect.top,
               e.base_source_rect.right, e.base_source_rect.bottom);
    }
  } else {
    e.base_source_rect = RECT{0, 0, src_size.cx, src_size.cy};
    e.has_source_rect = true;
  }
}

void
apply_thumb_rect (SlotEntry &e, const RECT &rect, BYTE opacity, bool force = false)
{
  if (e.thumb == nullptr)
    return;
  const int ov_h = std::max (m_monitor_h - m_panel_height, 1);
  RECT eff_dest = rect;
  RECT eff_src{};
  bool use_src = false;
  bool on_screen = true;
  if (e.has_source_rect && m_monitor_w > 0) {
    on_screen = winome::clip_dwm_thumbnail_to_viewport (
        rect, e.base_source_rect, m_monitor_w, ov_h, &eff_dest, &eff_src);
    use_src = on_screen;
  } else {
    on_screen =
        (m_monitor_w <= 0 ||
         (rect.right > 0 && rect.left < m_monitor_w && rect.bottom > 0 &&
          rect.top < ov_h));
  }
  const bool now_visible = (on_screen && opacity > 0);
  if (!force && e.thumb_applied) {
    if (!now_visible && !e.last_visible) {
      // Skip redundant synchronous DWM ALPC calls while a slot remains
      // completely off-screen (e.g. inactive workspaces) or opacity 0.
      e.current = rect;
      e.current_opacity = opacity;
      return;
    }
    if (EqualRect (&e.last_dest, &eff_dest) && e.current_opacity == opacity &&
        e.last_visible == now_visible && e.last_has_src == use_src &&
        (!use_src || EqualRect (&e.last_src, &eff_src))) {
      e.current = rect;
      return;
    }
  }
  DWM_THUMBNAIL_PROPERTIES props = {};
  props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_RECTDESTINATION |
                  DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
  props.fVisible = now_visible ? TRUE : FALSE;
  props.opacity = opacity;
  props.rcDestination = eff_dest;
  if (use_src &&
      (force || !e.thumb_applied || !e.last_has_src ||
       !EqualRect (&e.last_src, &eff_src))) {
    props.dwFlags |= DWM_TNP_RECTSOURCE;
    props.rcSource = eff_src;
  }
  props.fSourceClientAreaOnly = FALSE;
  DwmUpdateThumbnailProperties (e.thumb, &props);
  e.current = rect;
  e.current_opacity = opacity;
  e.last_dest = eff_dest;
  if (use_src)
    e.last_src = eff_src;
  e.last_has_src = use_src;
  e.last_visible = now_visible;
  e.thumb_applied = true;
}

void
promote_slot_thumb_to_top (SlotEntry &e, bool force = false)
{
  HWND host = slot_thumb_host_hwnd ();
  if (host == nullptr || e.target == nullptr || e.thumb == nullptr)
    return;
  if (!force && e.thumb == m_top_registered_thumb)
    return;
  // Register and position the new topmost thumbnail BEFORE unregistering the
  // old one so DWM never drops the window preview for a frame mid-click.
  HTHUMBNAIL old_thumb = e.thumb;
  HTHUMBNAIL new_thumb = nullptr;
  if (SUCCEEDED (DwmRegisterThumbnail (host, e.target, &new_thumb)) &&
      new_thumb != nullptr) {
    e.thumb = new_thumb;
    e.thumb_applied = false;
    m_top_registered_thumb = new_thumb;
    m_thumbs_zorder_dirty = true;
    if (!e.has_source_rect)
      init_slot_thumb_source (e);
    apply_thumb_rect (e, e.current, e.current_opacity, true);
    DwmUnregisterThumbnail (old_thumb);
  }
}

void
reorder_active_workspace_thumbs (HWND promote_top_hwnd = nullptr)
{
  if (m_hwnd == nullptr || m_slots.empty ())
    return;
  const int ws_count = std::max (static_cast<int> (m_desktops.size ()), 1);
  const int active_ws = std::clamp (m_desktop_active, 0, ws_count - 1);
  std::vector<size_t> order;
  order.reserve (m_slots.size ());
  for (size_t i = 0; i < m_slots.size (); ++i) {
    if (m_slots[i].thumb != nullptr &&
        (m_slots[i].desktop_index == active_ws ||
         (promote_top_hwnd != nullptr && m_slots[i].target == promote_top_hwnd))) {
      order.push_back (i);
    }
  }
  if (order.empty ())
    return;
  std::stable_sort (order.begin (), order.end (),
                    [this, promote_top_hwnd] (size_t a, size_t b) {
                      if (promote_top_hwnd != nullptr) {
                        if (m_slots[a].target == promote_top_hwnd)
                          return false;
                        if (m_slots[b].target == promote_top_hwnd)
                          return true;
                      }
                      return m_slots[a].z_order > m_slots[b].z_order;
                    });
  const bool force_rebind = (order.size () > 1);
  for (size_t idx : order)
    promote_slot_thumb_to_top (m_slots[idx], force_rebind);
  m_thumbs_zorder_dirty = false;
}

void
create_previews (bool at_start_rects, LONG x_offset, bool reorder_existing,
                 bool use_current_rects = false)
{
  HWND host = slot_thumb_host_hwnd ();
  if (host == nullptr)
    return;

  // DWM composites thumbnails registered on the same destination HWND in
  // registration order (earlier = bottom, later = top). Register in reverse
  // desktop Z-order (backmost window first, frontmost window z_order == 0
  // last) so the active foreground window always renders on top of background
  // windows during the open/close transitions — and always AFTER m_mini_slots
  // so workspace thumbnail previews never float above real workspace windows.
  // Register inactive workspaces' windows first and active workspace windows
  // last (each group back-to-front by desktop z_order) so neighboring
  // workspaces never fly on top of active workspace windows during APP_GRID
  // or close transitions.
  const int ws_count = std::max (static_cast<int> (m_desktops.size ()), 1);
  const int active_ws = std::clamp (m_desktop_active, 0, ws_count - 1);
  std::vector<size_t> order (m_slots.size ());
  for (size_t i = 0; i < m_slots.size (); ++i)
    order[i] = i;
  std::stable_sort (order.begin (), order.end (),
                    [this, active_ws] (size_t a, size_t b) {
                      const bool a_act = (m_slots[a].desktop_index == active_ws);
                      const bool b_act = (m_slots[b].desktop_index == active_ws);
                      if (a_act != b_act)
                        return !a_act && b_act;
                      return m_slots[a].z_order > m_slots[b].z_order;
                    });

  for (size_t idx : order) {
    SlotEntry &e = m_slots[idx];
    const bool was_reused = (e.thumb != nullptr);
    if (reorder_existing && e.thumb != nullptr) {
      DwmUnregisterThumbnail (e.thumb);
      e.thumb = nullptr;
    }
    if (e.thumb == nullptr) {
      HTHUMBNAIL thumb = nullptr;
      if (SUCCEEDED (DwmRegisterThumbnail (host, e.target, &thumb)) &&
          thumb != nullptr) {
        e.thumb = thumb;
        init_slot_thumb_source (e);
      }
    } else {
      // Always refresh DWM source size & extended frame bounds on rebuild even
      // for reused thumbnails so maximize/restore/resize/borderless changes on
      // a live non-linked monitor never stretch or crop the preview.
      init_slot_thumb_source (e);
    }
    if (e.thumb != nullptr) {
      m_top_registered_thumb = e.thumb;
      e.thumb_applied = false;
      if ((was_reused || use_current_rects) && x_offset == 0) {
        apply_thumb_rect (e, e.current, e.current_opacity, true);
      } else if (m_search_mode) {
        apply_thumb_rect (e, translate_rect_x (e.rect, x_offset), 0, true);
      } else if (at_start_rects) {
        apply_thumb_rect (e, e.start, e.minimized ? 0 : 255, true);
      } else {
        apply_thumb_rect (e, translate_rect_x (e.rect, x_offset),
                          e.current_opacity, true);
      }
    } else {
      e.thumb_applied = false;
    }
  }
}

// --- thumbnail mini-previews ------------------------------------------------------

void
destroy_remote_mini_previews (void)
{
  for (RemoteMiniSlot &rm : m_remote_mini_slots) {
    if (rm.thumb != nullptr)
      DwmUnregisterThumbnail (rm.thumb);
  }
  m_remote_mini_slots.clear ();
  if (g_thumb_badges_owner_view == this)
    thumb_badges_hide ();
}

void
sync_remote_mini_previews (void)
{
  if (m_thumbs == nullptr || m_window == nullptr)
    return;
  const bool has_targets = overview_thumbs_has_remote_targets (m_thumbs);
  if (!has_targets) {
    if (!m_remote_mini_slots.empty () || g_thumb_badges_owner_view == this)
      destroy_remote_mini_previews ();
    return;
  }
  const double expand = overview_thumbs_get_remote_expand (m_thumbs);
  // Keep floating "2·1" badge overlay synchronized above remote DWM thumbnails (#50).
  thumb_badges_update_for_view (this, expand);
  if (m_remote_mini_slots.empty ())
    return;
  const int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
  const BYTE base_op = m_mini_target_opacity > 0 ? m_mini_target_opacity : 255;
  const BYTE eff_op = static_cast<BYTE> (std::clamp<int> (
      static_cast<int> (std::lround (static_cast<double> (base_op) * expand)),
      0, 255));
  const double pad = 2.0 * scale;

  for (RemoteMiniSlot &rm : m_remote_mini_slots) {
    if (rm.thumb == nullptr)
      continue;
    GdkRectangle rpill{};
    const bool have_pill =
        (eff_op > 0 && expand > 0.05 &&
         overview_thumbs_get_remote_rect (m_thumbs, rm.remote_index, &rpill) &&
         rpill.width >= 6 && rpill.height >= 6);
    if (!have_pill) {
      if (!rm.props_applied || rm.last_visible) {
        DWM_THUMBNAIL_PROPERTIES props = {};
        props.dwFlags =
            DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
        props.fVisible = FALSE;
        props.opacity = 0;
        props.fSourceClientAreaOnly = FALSE;
        DwmUpdateThumbnailProperties (rm.thumb, &props);
        rm.last_visible = false;
        rm.last_opacity = 0;
        rm.props_applied = true;
      }
      continue;
    }
    const double inset = rm.full_pill_bleed ? 0.0 : pad;
    const double ox =
        static_cast<double> (m_thumbs_rect.left) + rpill.x * scale + inset;
    const double oy =
        static_cast<double> (m_thumbs_rect.top) + rpill.y * scale + inset;
    const double pw = std::max (rpill.width * scale - 2.0 * inset, 1.0);
    const double ph = std::max (rpill.height * scale - 2.0 * inset, 1.0);
    RECT dest{};
    dest.left = static_cast<LONG> (std::lround (ox + rm.norm_left * pw));
    dest.top = static_cast<LONG> (std::lround (oy + rm.norm_top * ph));
    dest.right = static_cast<LONG> (std::lround (ox + rm.norm_right * pw));
    dest.bottom = static_cast<LONG> (std::lround (oy + rm.norm_bottom * ph));
    if (dest.right - dest.left < 1 || dest.bottom - dest.top < 1)
      continue;
    if (rm.props_applied && rm.last_visible && rm.last_opacity == eff_op &&
        EqualRect (&rm.last_dest, &dest)) {
      continue;
    }
    DWM_THUMBNAIL_PROPERTIES props = {};
    props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_RECTDESTINATION |
                    DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
    if (rm.has_base_src) {
      props.dwFlags |= DWM_TNP_RECTSOURCE;
      props.rcSource = rm.base_src_rect;
    }
    props.fVisible = TRUE;
    props.opacity = eff_op;
    props.rcDestination = dest;
    props.fSourceClientAreaOnly = FALSE;
    DwmUpdateThumbnailProperties (rm.thumb, &props);
    rm.last_visible = true;
    rm.last_opacity = eff_op;
    rm.last_dest = dest;
    rm.props_applied = true;
  }
}

void
create_remote_mini_previews (const std::vector<RemoteMonitorThumbTarget> &targets)
{
  destroy_remote_mini_previews ();
  if (m_hwnd == nullptr || targets.empty ())
    return;

  const std::string live_mode =
      sanitize_live_wallpaper_mode (winome::get_config ().live_wallpaper_mode);
  const bool allow_live_dwm = (live_mode == "live");

  struct CachedMonWins {
    HMONITOR mon = nullptr;
    RECT mon_rect{};
    int panel_h = 0;
    HWND live_hwnd = nullptr;
    RECT live_host_rc{};
    std::vector<OvWindowInfo> wins;
    std::vector<int> win_ws;
    int active_ws = 0;
  };
  std::vector<CachedMonWins> cache;
  for (const auto &rt : targets) {
    if (rt.is_activate_original || rt.monitor == nullptr)
      continue;
    bool seen = false;
    for (const auto &c : cache) {
      if (c.mon == rt.monitor) {
        seen = true;
        break;
      }
    }
    if (seen)
      continue;
    MONITORINFO rmi{};
    rmi.cbSize = sizeof (rmi);
    if (!GetMonitorInfoW (rt.monitor, &rmi))
      continue;
    CachedMonWins cm{};
    cm.mon = rt.monitor;
    cm.mon_rect = rmi.rcMonitor;
    cm.panel_h = m_panel_height;
    for (const auto &up : g_views) {
      if (up && up->m_monitor == rt.monitor && up->m_panel_height > 0) {
        cm.panel_h = up->m_panel_height;
        break;
      }
    }
    if (allow_live_dwm) {
      LiveWallpaperTarget lt = live_wallpaper_detect_target (cm.mon_rect);
      if (lt.active && lt.capture_hwnd != nullptr && IsWindow (lt.capture_hwnd)) {
        cm.live_hwnd = lt.capture_hwnd;
        cm.live_host_rc = lt.host_rect;
        GetWindowRect (lt.capture_hwnd, &cm.live_host_rc);
      }
    }
    cm.active_ws = std::max (0, ws::active_for_monitor (rt.monitor));
    std::vector<OvWindowInfo> raw_all;
    EnumContext ctx{rt.monitor, rmi.rcMonitor, &raw_all, false, true,
                    winome::get_config ().overview_window_blacklist};
    EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));
    cm.wins.reserve (raw_all.size ());
    cm.win_ws.reserve (raw_all.size ());
    for (const OvWindowInfo &w : raw_all) {
      int wd = ws::window_workspace (w.hwnd, rt.monitor);
      if (window_cloaked_flags (w.hwnd) != 0 && wd < 0)
        continue;
      cm.wins.push_back (w);
      cm.win_ws.push_back (wd);
    }
    cache.push_back (std::move (cm));
  }

  for (size_t ri = 0; ri < targets.size (); ++ri) {
    const auto &rt = targets[ri];
    if (rt.is_activate_original || rt.monitor == nullptr)
      continue;
    const CachedMonWins *cm = nullptr;
    for (const auto &c : cache) {
      if (c.mon == rt.monitor) {
        cm = &c;
        break;
      }
    }
    if (cm == nullptr)
      continue;
    const LONG mw = std::max<LONG> (cm->mon_rect.right - cm->mon_rect.left, 1);
    const LONG mh = std::max<LONG> (cm->mon_rect.bottom - cm->mon_rect.top, 1);
    const RECT porthole = {0, cm->panel_h, mw, mh};
    const double pw = std::max<double> (porthole.right - porthole.left, 1.0);
    const double ph = std::max<double> (porthole.bottom - porthole.top, 1.0);

    // Register remote monitor's live wallpaper DWM thumbnail FIRST (edge-to-edge)
    // so Monitor 2's live wallpaper renders inside unlinked remote workspace
    // pills underneath that monitor's mini app windows.
    if (cm->live_hwnd != nullptr && IsWindow (cm->live_hwnd)) {
      HTHUMBNAIL wp_thumb = nullptr;
      if (SUCCEEDED (DwmRegisterThumbnail (m_hwnd, cm->live_hwnd, &wp_thumb)) &&
          wp_thumb != nullptr) {
        SIZE src_sz{};
        if (SUCCEEDED (DwmQueryThumbnailSourceSize (wp_thumb, &src_sz)) &&
            src_sz.cx > 0 && src_sz.cy > 0) {
          RemoteMiniSlot wp_rm{};
          wp_rm.thumb = wp_thumb;
          wp_rm.remote_index = static_cast<int> (ri);
          wp_rm.norm_left = 0.0;
          wp_rm.norm_top = 0.0;
          wp_rm.norm_right = 1.0;
          wp_rm.norm_bottom = 1.0;
          wp_rm.full_pill_bleed = true;
          wp_rm.base_src_rect = winome::compute_dwm_live_wallpaper_source_rect (
              cm->live_host_rc, cm->mon_rect, src_sz.cx, src_sz.cy,
              cm->panel_h);
          wp_rm.has_base_src = true;
          m_remote_mini_slots.push_back (wp_rm);
        } else {
          DwmUnregisterThumbnail (wp_thumb);
        }
      }
    }

    for (size_t i = cm->wins.size (); i-- > 0;) {
      const int wd = cm->win_ws[i];
      if (wd != rt.workspace_index &&
          !(wd < 0 && rt.workspace_index == cm->active_ws)) {
        continue;
      }
      if (IsIconic (cm->wins[i].hwnd))
        continue;
      const RECT r = cm->wins[i].rect;
      RECT c{};
      c.left = std::max (r.left, porthole.left);
      c.top = std::max (r.top, porthole.top);
      c.right = std::min (r.right, porthole.right);
      c.bottom = std::min (r.bottom, porthole.bottom);
      if (c.right <= c.left || c.bottom <= c.top)
        continue;
      HTHUMBNAIL thumb = nullptr;
      if (SUCCEEDED (DwmRegisterThumbnail (m_hwnd, cm->wins[i].hwnd, &thumb)) &&
          thumb != nullptr) {
        RemoteMiniSlot rm{};
        rm.thumb = thumb;
        rm.remote_index = static_cast<int> (ri);
        rm.norm_left = static_cast<double> (c.left - porthole.left) / pw;
        rm.norm_top = static_cast<double> (c.top - porthole.top) / ph;
        rm.norm_right = static_cast<double> (c.right - porthole.left) / pw;
        rm.norm_bottom = static_cast<double> (c.bottom - porthole.top) / ph;
        m_remote_mini_slots.push_back (rm);
      }
    }
  }
  sync_remote_mini_previews ();
}

void
destroy_mini_previews (void)
{
  destroy_remote_mini_previews ();
  for (MiniSlot &m : m_mini_slots)
    if (m.thumb != nullptr)
      DwmUnregisterThumbnail (m.thumb);
  m_mini_slots.clear ();
  if (is_dcomp_wallpaper_active ())
    m_dcomp_layer->clear_thumb_corner_masks (!m_defer_dcomp_commit);
  m_mini_target_opacity = 0;
}

void
build_mini_occluder_boxes (std::vector<RECT> *out)
{
  out->clear ();
  if (!m_ws_cur_boxes.empty ())
    *out = m_ws_cur_boxes;
  else if (m_bg_cur.right > m_bg_cur.left && m_bg_cur.bottom > m_bg_cur.top)
    out->push_back (m_bg_cur);
}

void
flush_pending_dwm_frame (void)
{
  if (!m_dwm_frame_pending)
    return;
  const gint64 dwm_t0 = g_get_monotonic_time ();
  m_dwm_frame_pending = false;
  for (SlotEntry &s : m_slots) {
    if (s.has_pending_dwm) {
      s.has_pending_dwm = false;
      apply_thumb_rect (s, s.pending_rect, s.pending_opacity);
    }
  }
  for (SlotEntry &ls : m_peek_leaving) {
    if (ls.has_pending_dwm) {
      ls.has_pending_dwm = false;
      apply_thumb_rect (ls, ls.pending_rect, ls.pending_opacity);
    }
  }
  if (m_dwm_pending_has_mini) {
    m_dwm_pending_has_mini = false;
    set_mini_opacity (m_dwm_pending_mini_opacity);
  }
  const gint64 dwm_dt = g_get_monotonic_time () - dwm_t0;
  if (dwm_dt > m_anim_dwm_flush_max_us)
    m_anim_dwm_flush_max_us = dwm_dt;
}

void
clear_pending_dwm_frame (void)
{
  m_dwm_frame_pending = false;
  m_dwm_pending_has_mini = false;
  for (SlotEntry &s : m_slots)
    s.has_pending_dwm = false;
  for (SlotEntry &ls : m_peek_leaving)
    ls.has_pending_dwm = false;
}

void
on_overview_after_paint (GdkFrameClock *clock G_GNUC_UNUSED,
                         gpointer user_data G_GNUC_UNUSED)
{
  if (!m_gl_backing_sanitized) {
    m_gl_backing_sanitized = true;
    winome::sanitize_gdk_gl_backing_windows ();
  }
  if (m_open_perf_pending && m_open_perf_tick0_exit_us != 0 &&
      m_open_perf_paint0_us == 0) {
    m_open_perf_paint0_us = g_get_monotonic_time ();
  }
  flush_pending_dwm_frame ();
  if (m_clear_dcomp_app_grid_on_after_paint ||
      m_clear_dcomp_thumbs_on_after_paint) {
    const bool clear_ag = m_clear_dcomp_app_grid_on_after_paint;
    const bool clear_th = m_clear_dcomp_thumbs_on_after_paint;
    m_clear_dcomp_app_grid_on_after_paint = false;
    m_clear_dcomp_thumbs_on_after_paint = false;
    if (m_dcomp_layer) {
      if (clear_ag)
        m_dcomp_layer->clear_app_grid_overlay (!clear_th);
      if (clear_th)
        m_dcomp_layer->clear_thumbs_overlay (true);
    }
    if (clear_ag && m_target_state == ControlsState::APP_GRID &&
        m_app_grid_clip != nullptr) {
      app_grid_clip_schedule_page0_capture (m_app_grid_clip);
    }
  }
  if (m_uncloak_on_after_paint && m_window != nullptr &&
      gtk_widget_get_visible (m_window) &&
      m_target_state != ControlsState::HIDDEN &&
      (m_anim.started || m_anim.source == 0)) {
    m_overview_painted_for_open = true;
    try_complete_open_uncloak (false);
  }
}

void
disconnect_after_paint_hook (void)
{
  if (m_overview_clock != nullptr && m_overview_after_paint_id != 0) {
    g_signal_handler_disconnect (m_overview_clock, m_overview_after_paint_id);
  }
  m_overview_clock = nullptr;
  m_overview_after_paint_id = 0;
}

void
ensure_after_paint_hook (GdkFrameClock *clock)
{
  if (clock == nullptr)
    return;
  if (m_overview_clock == clock && m_overview_after_paint_id != 0)
    return;
  disconnect_after_paint_hook ();
  m_overview_clock = clock;
  m_overview_after_paint_id = g_signal_connect (
      clock, "after-paint", G_CALLBACK (on_overview_after_paint_cb), this);
}

void
sync_mini_previews_visibility (BYTE opacity)
{
  if (m_mini_slots.empty ()) {
    if (is_dcomp_wallpaper_active ())
      m_dcomp_layer->clear_thumb_corner_masks (!m_defer_dcomp_commit);
    return;
  }

  std::vector<RECT> occluders;
  build_mini_occluder_boxes (&occluders);

  const int dpi_scale =
      m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                          : 1;
  const double pivot_x =
      (static_cast<double> (m_thumbs_rect.left) + m_thumbs_rect.right) * 0.5;
  const double pivot_y =
      (static_cast<double> (m_thumbs_rect.top) + m_thumbs_rect.bottom) * 0.5;
  const double cur_scale = std::clamp (m_thumbs_cur_scale, 0.05, 2.0);
  const double cur_ty_px = m_thumbs_cur_ty * dpi_scale;
  const BYTE effective_opacity = opacity;
  const double pill_radius_px =
      overview_thumbs_get_radius (m_thumbs) * dpi_scale * cur_scale;
  const double inner_ind_radius_px =
      overview_thumbs_get_indicator_inner_radius (m_thumbs) * dpi_scale *
      cur_scale;
  const int drop_tgt = overview_thumbs_get_drop_target (m_thumbs);
  uint32_t active_accent_rgb = 0x3584E4u;
  uint32_t drop_accent_rgb = 0x7AB8FAu;
  {
    GdkRGBA acc{};
    if (winome_shell_active_accent_rgba (&acc)) {
      auto to_u8 = [] (float c) -> uint32_t {
        return static_cast<uint32_t> (
            std::clamp<int> (static_cast<int> (std::lround (c * 255.0f)), 0, 255));
      };
      active_accent_rgb =
          (to_u8 (acc.red) << 16) | (to_u8 (acc.green) << 8) | to_u8 (acc.blue);
      drop_accent_rgb =
          (to_u8 (acc.red * 0.75f + 0.25f) << 16) |
          (to_u8 (acc.green * 0.75f + 0.25f) << 8) |
          to_u8 (acc.blue * 0.75f + 0.25f);
    }
  }
  const bool indicator_settled =
      (m_last_thumbs_indicator_pos < 0.0 ||
       std::abs (m_last_thumbs_indicator_pos -
                 static_cast<double> (m_desktop_active)) < 0.15);
  std::vector<winome::DCompCornerMaskRect> thumb_corner_masks;

  for (MiniSlot &m : m_mini_slots) {
    if (m.thumb == nullptr)
      continue;
    if (effective_opacity == 0) {
      if (!m.props_applied || m.last_visible) {
        DWM_THUMBNAIL_PROPERTIES props = {};
        props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_OPACITY |
                        DWM_TNP_SOURCECLIENTAREAONLY;
        props.fVisible = FALSE;
        props.opacity = 0;
        props.fSourceClientAreaOnly = FALSE;
        DwmUpdateThumbnailProperties (m.thumb, &props);
        m.last_visible = false;
        m.last_opacity = 0;
        m.props_applied = true;
      }
      continue;
    }

    if (!m.has_src_size) {
      SIZE sz{};
      if (SUCCEEDED (DwmQueryThumbnailSourceSize (m.thumb, &sz)) &&
          sz.cx > 0 && sz.cy > 0) {
        m.src_size = sz;
        m.has_src_size = true;
      }
    }

    const RECT transformed = transform_rect_around_pivot (
        m.rect, pivot_x, pivot_y, cur_scale, cur_ty_px);
    MiniThumbClipResult clip =
        compute_mini_thumb_clip (transformed, m.src_size, occluders);
    if (!clip.visible) {
      if (!m.props_applied || m.last_visible) {
        DWM_THUMBNAIL_PROPERTIES props = {};
        props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_OPACITY |
                        DWM_TNP_SOURCECLIENTAREAONLY;
        props.fVisible = FALSE;
        props.opacity = 0;
        props.fSourceClientAreaOnly = FALSE;
        DwmUpdateThumbnailProperties (m.thumb, &props);
        m.last_visible = false;
        m.last_opacity = 0;
        m.props_applied = true;
      }
      continue;
    }

    if (m.is_live_wp_pill && !m_dcomp_thumbs_active) {
      const bool is_active_pill =
          (indicator_settled && m.desktop_index >= 0 &&
           m.desktop_index == m_desktop_active);
      const bool is_drop_pill =
          (!is_active_pill && m.desktop_index >= 0 &&
           m.desktop_index == drop_tgt);
      const auto style = winome::resolve_thumb_pill_corner_mask (
          is_active_pill || is_drop_pill,
          is_active_pill ? active_accent_rgb : drop_accent_rgb, 0x222226u,
          pill_radius_px, inner_ind_radius_px, effective_opacity);
      winome::DCompCornerMaskRect cm{};
      cm.left = static_cast<float> (transformed.left);
      cm.top = static_cast<float> (transformed.top);
      cm.right = static_cast<float> (transformed.right);
      cm.bottom = static_cast<float> (transformed.bottom);
      cm.radius_px = static_cast<float> (style.radius_px);
      cm.backdrop_rgb = style.rgb;
      thumb_corner_masks.push_back (cm);
    }

    const bool uncropped = EqualRect (&clip.dest_rect, &transformed);
    bool set_src = false;
    if (m.has_base_src) {
      clip.src_rect = uncropped
                          ? m.base_src_rect
                          : winome::remap_dwm_sub_source_rect (
                                m.base_src_rect, transformed, clip.dest_rect);
      set_src = true;
    } else {
      if (uncropped && m.last_has_src && m.has_src_size) {
        clip.src_rect = RECT{0, 0, m.src_size.cx, m.src_size.cy};
      }
      set_src = m.has_src_size && (!uncropped || m.last_has_src);
    }
    if (m.props_applied && m.last_visible &&
        m.last_opacity == effective_opacity && m.last_has_src == set_src &&
        EqualRect (&m.last_dest, &clip.dest_rect) &&
        (!set_src || EqualRect (&m.last_src, &clip.src_rect))) {
      continue;
    }

    DWM_THUMBNAIL_PROPERTIES props = {};
    props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_RECTDESTINATION |
                    DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
    if (set_src)
      props.dwFlags |= DWM_TNP_RECTSOURCE;
    props.fVisible = TRUE;
    props.opacity = effective_opacity;
    props.rcDestination = clip.dest_rect;
    props.rcSource = clip.src_rect;
    props.fSourceClientAreaOnly = FALSE;
    DwmUpdateThumbnailProperties (m.thumb, &props);

    m.last_visible = true;
    m.last_opacity = effective_opacity;
    m.last_dest = clip.dest_rect;
    m.last_src = clip.src_rect;
    m.last_has_src = set_src;
    m.props_applied = true;
  }

  if (is_dcomp_wallpaper_active ()) {
    if (!thumb_corner_masks.empty ())
      m_dcomp_layer->update_thumb_corner_masks (thumb_corner_masks,
                                                !m_defer_dcomp_commit);
    else
      m_dcomp_layer->clear_thumb_corner_masks (!m_defer_dcomp_commit);
  }
}

void
set_mini_opacity (BYTE opacity)
{
  m_mini_target_opacity = opacity;
  sync_mini_previews_visibility (opacity);
}

// One DWM thumbnail per (desktop, window) pair inside the pills
// (WorkspaceThumbnail clones the windows of each workspace). Windows on
// other desktops are cloaked, but their thumbnails still render (the same
// mechanism the native Task View uses); registration failures just leave
// that pill wallpaper-only. @initial_opacity starts the fade-in during the
// open animation.
void
create_mini_previews (HMONITOR monitor, const RECT &monitor_rect,
                      int thumbs_x, int thumbs_y, BYTE initial_opacity,
                      const std::vector<OvWindowInfo> *pre_all = nullptr,
                      const std::vector<int> *pre_desktops = nullptr)
{
  destroy_mini_previews ();
  if (m_hwnd == nullptr || m_desktops.empty () ||
      overview_thumbs_get_height (m_thumbs) <= 0)
    return;

  std::vector<OvWindowInfo> local_all;
  std::vector<int> local_desktops;
  const std::vector<OvWindowInfo> *all_ptr = pre_all;
  const std::vector<int> *desk_ptr = pre_desktops;
  if (all_ptr == nullptr || desk_ptr == nullptr ||
      all_ptr->size () != desk_ptr->size ()) {
    std::vector<OvWindowInfo> raw_all;
    EnumContext ctx{monitor, monitor_rect, &raw_all, false, true,
                    winome::get_config ().overview_window_blacklist};
    EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));
    local_all.reserve (raw_all.size ());
    local_desktops.reserve (raw_all.size ());
    for (const OvWindowInfo &w : raw_all) {
      int wd = ws::window_workspace (w.hwnd, monitor);
      if (window_cloaked_flags (w.hwnd) != 0 && wd < 0)
        continue;
      local_all.push_back (w);
      local_desktops.push_back (wd);
    }
    all_ptr = &local_all;
    desk_ptr = &local_desktops;
  }
  const std::vector<OvWindowInfo> &all = *all_ptr;
  const std::vector<int> &window_desktop = *desk_ptr;

  int scale = gtk_widget_get_scale_factor (m_window);
  int panel = (is_remote_peek_active () && m_peek_panel_height > 0)
                  ? m_peek_panel_height
                  : m_panel_height;
  const winome::LiveWallpaperTarget &eff_live =
      is_remote_peek_active () ? m_peek_live_dwm_target : m_live_dwm_target;
  const bool use_live_dwm_pills =
      eff_live.active && eff_live.capture_hwnd != nullptr &&
      IsWindow (eff_live.capture_hwnd);
  overview_thumbs_set_live_dwm_active (m_thumbs, use_live_dwm_pills);
  RECT live_host_rc = eff_live.host_rect;
  if (use_live_dwm_pills)
    GetWindowRect (eff_live.capture_hwnd, &live_host_rc);

  for (int d = 0; d < (int)m_desktops.size (); ++d) {
    GdkRectangle pill;
    if (!overview_thumbs_get_rect (m_thumbs, d, &pill))
      continue;

    // Exact edge-to-edge pill bounds in overview client physical pixels
    // (used for the live wallpaper background so there is zero inset gap).
    const double pill_left = (double)thumbs_x * scale + pill.x * scale;
    const double pill_top = (double)thumbs_y * scale + pill.y * scale;
    const double full_pill_w = std::max ((double)pill.width * scale, 1.0);
    const double full_pill_h = std::max ((double)pill.height * scale, 1.0);

    const double pad = 2.0 * scale;
    // App window previews inset slightly inside the pill so maximized windows
    // sit cleanly inside the wallpaper pill without touching the outer border.
    double ox = pill_left + pad;
    double oy = pill_top + pad;
    double pill_w = std::max (full_pill_w - 2.0 * pad, 1.0);
    double pill_h = std::max (full_pill_h - 2.0 * pad, 1.0);
    const LONG mon_w = std::max<LONG> (monitor_rect.right - monitor_rect.left, 1);
    const LONG mon_h = std::max<LONG> (monitor_rect.bottom - monitor_rect.top, 1);
    RECT porthole = {0, panel, mon_w, mon_h};
    double pw = std::max ((double)(porthole.right - porthole.left), 1.0);
    double ph = std::max ((double)(porthole.bottom - porthole.top), 1.0);
    // Strict uniform scaling (sx == sy) inside the pill so window previews
    // never stretch non-uniformly across heterogeneous monitor aspect ratios.
    double s_uni = std::min (pill_w / pw, pill_h / ph);
    double sx = s_uni;
    double sy = s_uni;
    ox = pill_left + (full_pill_w - pw * s_uni) * 0.5;
    oy = pill_top + (full_pill_h - ph * s_uni) * 0.5;

    // Register the pill's real-time live wallpaper DWM thumbnail FIRST at the
    // exact full pill rect (zero inset margin) so all mini app-window previews
    // for desktop @d render strictly on top of it.
    if (use_live_dwm_pills) {
      MiniSlot wp_m;
      wp_m.rect.left = (LONG)std::lround (pill_left);
      wp_m.rect.top = (LONG)std::lround (pill_top);
      wp_m.rect.right = (LONG)std::lround (pill_left + full_pill_w);
      wp_m.rect.bottom = (LONG)std::lround (pill_top + full_pill_h);
      if (wp_m.rect.right > wp_m.rect.left &&
          wp_m.rect.bottom > wp_m.rect.top) {
        HTHUMBNAIL wp_thumb = nullptr;
        if (SUCCEEDED (DwmRegisterThumbnail (
                m_hwnd, eff_live.capture_hwnd, &wp_thumb)) &&
            wp_thumb != nullptr) {
          SIZE src_sz{};
          if (SUCCEEDED (DwmQueryThumbnailSourceSize (wp_thumb, &src_sz)) &&
              src_sz.cx > 0 && src_sz.cy > 0) {
            wp_m.thumb = wp_thumb;
            wp_m.src_size = src_sz;
            wp_m.has_src_size = true;
            wp_m.base_src_rect = winome::compute_dwm_live_wallpaper_source_rect (
                live_host_rc, monitor_rect, src_sz.cx, src_sz.cy, panel);
            wp_m.has_base_src = true;
            wp_m.is_live_wp_pill = true;
            wp_m.desktop_index = d;
            m_mini_slots.push_back (wp_m);
          } else {
            DwmUnregisterThumbnail (wp_thumb);
          }
        }
      }
    }

    // Register back-to-front so frontmost windows render on top inside pills.
    for (size_t i = all.size (); i-- > 0;) {
      if (window_desktop[i] != d &&
          !(window_desktop[i] < 0 && d == m_desktop_active))
        continue;
      // GNOME WorkspaceThumbnail._isMyWindow: minimized windows are not showing
      // on their workspace and must not render as un-minimized rectangles.
      if (IsIconic (all[i].hwnd))
        continue;

      // Clip the window rect to the porthole (the workarea) before scaling.
      RECT r = all[i].rect;
      RECT c;
      c.left = std::max (r.left, porthole.left);
      c.top = std::max (r.top, porthole.top);
      c.right = std::min (r.right, porthole.right);
      c.bottom = std::min (r.bottom, porthole.bottom);
      if (c.right - c.left <= 0 || c.bottom - c.top <= 0)
        continue;

      MiniSlot m;
      m.thumb = nullptr;
      m.rect.left = (LONG)std::lround (ox + (c.left - porthole.left) * sx);
      m.rect.top = (LONG)std::lround (oy + (c.top - porthole.top) * sy);
      m.rect.right = (LONG)std::lround (ox + (c.right - porthole.left) * sx);
      m.rect.bottom = (LONG)std::lround (oy + (c.bottom - porthole.top) * sy);
      if (m.rect.right - m.rect.left < 1 || m.rect.bottom - m.rect.top < 1)
        continue;

      HTHUMBNAIL thumb = nullptr;
      if (SUCCEEDED (DwmRegisterThumbnail (m_hwnd, all[i].hwnd,
                                           &thumb)) &&
          thumb != nullptr) {
        m.thumb = thumb;
        SIZE src_sz{};
        if (SUCCEEDED (DwmQueryThumbnailSourceSize (thumb, &src_sz)) &&
            src_sz.cx > 0 && src_sz.cy > 0) {
          m.src_size = src_sz;
          m.has_src_size = true;
        }
        m_mini_slots.push_back (m);
      }
    }
  }

  set_mini_opacity (m_search_mode ? 0 : initial_opacity);
}

bool
is_remote_peek_active () const
{
  return m_peek_monitor != nullptr && m_peek_monitor != resolve_monitor ();
}

int
monitor_display_number (HMONITOR mon) const
{
  const auto monitors = enumerate_monitors ();
  int idx = 0;
  for (const auto &mi : monitors) {
    ++idx;
    if (mi.hmonitor == mon)
      return idx;
  }
  return 1;
}

void
update_search_placeholder ()
{
  if (m_search == nullptr || !GTK_IS_ENTRY (m_search))
    return;
  if (m_drag_active && enumerate_monitors ().size () > 1) {
    gtk_entry_set_placeholder_text (
        GTK_ENTRY (m_search),
        winome::tr ("Flick window to move to another display",
                    "甩动窗口移动到其他显示器"));
    return;
  }
  if (is_remote_peek_active ()) {
    const int num = monitor_display_number (m_peek_monitor);
    char buf[128];
    if (winome::is_zh ()) {
      std::snprintf (buf, sizeof (buf), "预览显示器 %d · 点击窗口移至当前屏幕",
                     num);
    } else {
      std::snprintf (buf, sizeof (buf),
                     "Previewing Display %d · Click window to pull here", num);
    }
    gtk_entry_set_placeholder_text (GTK_ENTRY (m_search), buf);
    return;
  }
  gtk_entry_set_placeholder_text (
      GTK_ENTRY (m_search), winome::tr ("Type to search", "输入以搜索"));
}

void
exit_remote_monitor_peek (bool rebuild)
{
  if (m_peek_monitor == nullptr)
    return;
  const HMONITOR prev_mon = m_peek_monitor;
  const HMONITOR self_mon = resolve_monitor ();
  if (rebuild && prev_mon != nullptr && self_mon != nullptr) {
    MONITORINFO pmi{};
    MONITORINFO smi{};
    pmi.cbSize = sizeof (pmi);
    smi.cbSize = sizeof (smi);
    if (GetMonitorInfoW (prev_mon, &pmi) && GetMonitorInfoW (self_mon, &smi)) {
      m_pending_peek_slide_dir =
          winome::resolve_monitor_peek_slide_dir (pmi.rcMonitor, smi.rcMonitor);
      m_peek_out_monitor = prev_mon;
      m_peek_out_mon_rect = pmi.rcMonitor;
      m_peek_out_live_dwm_target = m_peek_live_dwm_target;
      m_peek_out_panel_height =
          (m_peek_panel_height > 0) ? m_peek_panel_height : m_panel_height;
      m_peek_out_desktop_guids.clear ();
      m_peek_out_desktop_guids.reserve (m_desktops.size ());
      for (const auto &dt : m_desktops)
        m_peek_out_desktop_guids.push_back (dt.id);
    }
  }
  m_peek_monitor = nullptr;
  m_peek_ws_index = 0;
  update_search_placeholder ();
  if (rebuild)
    rebuild_now ();
}

bool
step_remote_monitor_peek (int step)
{
  if (step == 0 || m_app_grid_mode || m_search_mode || m_folder_dialog_open ||
      m_drag_active || m_target_state == ControlsState::HIDDEN) {
    return false;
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
  if (next_mon == self_mon) {
    exit_remote_monitor_peek (true);
    return true;
  }
  MONITORINFO pmi{};
  MONITORINFO nmi{};
  pmi.cbSize = sizeof (pmi);
  nmi.cbSize = sizeof (nmi);
  if (cur_mon != nullptr && GetMonitorInfoW (cur_mon, &pmi) &&
      GetMonitorInfoW (next_mon, &nmi)) {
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
  }
  m_peek_monitor = next_mon;
  m_peek_ws_index = std::max (0, ws::active_for_monitor (m_peek_monitor));
  update_search_placeholder ();
  rebuild_now ();
  return true;
}


bool
compute_geometry (HMONITOR monitor, const RECT &monitor_rect, int panel_height,
                  PlacedGeometry *out,
                  const std::unordered_map<HWND, int> *pre_window_desktops = nullptr)
{
  int scale = gtk_widget_get_scale_factor (m_window);
  int mw = monitor_rect.right - monitor_rect.left;
  int mh = monitor_rect.bottom - monitor_rect.top;
  int wa_h = mh - panel_height;
  if (wa_h <= 0 || scale <= 0)
    return false;

  int spacing = (int)(wa_h * kVerticalSpacingRatio + 0.5);
  int thumb_adjust = (int)(spacing * kThumbnailsAdjustTop + 0.5);
  int thumb_adjust_bottom = (int)(spacing * kThumbnailsAdjustBottom + 0.5);

  // Search entry: must be visible (and realized alongside m_window) before
  // measuring; an unmapped/hidden GtkEntry reports preferred height 0 on the
  // very first overview open, pushing ws_box_picker upward across the bar.
  if (m_search != nullptr && !gtk_widget_get_visible (m_search))
    gtk_widget_set_visible (m_search, TRUE);
  if (m_search_scale_bin != nullptr) {
    winome_ui_scale_bin_sync_for_monitor (m_search_scale_bin, monitor);
    if (!gtk_widget_get_visible (m_search_scale_bin))
      gtk_widget_set_visible (m_search_scale_bin, TRUE);
  }
  if (m_search != nullptr && gtk_widget_get_realized (m_window) &&
      !gtk_widget_get_realized (m_search)) {
    gtk_widget_realize (m_search);
  }
  int target_search_w = 0;
  StEngine *engine = StEngine::get ();
  if (engine != nullptr) {
    StEngine::Node node (*engine, nullptr, "", "search-entry", "");
    double v = 0;
    if (node.lookup_length ("width", &v) && v > 0)
      target_search_w = (int)(v + 0.5);
  }
  if (target_search_w <= 0)
    target_search_w = 352;
  const double search_resid =
      m_search_scale_bin != nullptr
          ? winome_ui_scale_bin_get_scale (m_search_scale_bin)
          : 1.0;
  const int scaled_target_search_w =
      std::max (1, static_cast<int> (std::ceil (target_search_w * search_resid)));
  // Apply the desired minimum width BEFORE measuring so GTK4's actual natural
  // width (which includes CSS `min-width: 24em` + horizontal padding/border)
  // is used for horizontal centering; otherwise GtkFixed allocates a wider
  // widget than `search_w` and shifts the entry right of center.
  int search_min_w = 0, search_nat_w = 0;
  int search_min_h = 0, search_nat_h = 0;
  GtkWidget *search_box =
      m_search_scale_bin != nullptr ? m_search_scale_bin : m_search;
  if (m_search != nullptr) {
    gtk_widget_set_size_request (m_search, target_search_w, -1);
    gtk_widget_measure (search_box, GTK_ORIENTATION_HORIZONTAL, -1,
                        &search_min_w, &search_nat_w, nullptr, nullptr);
    const int measure_w =
        std::max ({scaled_target_search_w, search_min_w, search_nat_w});
    gtk_widget_measure (search_box, GTK_ORIENTATION_VERTICAL, measure_w,
                        &search_min_h, &search_nat_h, nullptr, nullptr);
  }
  static int s_last_valid_search_h = 0;
  if (search_nat_h > 0)
    s_last_valid_search_h = search_nat_h;
  int search_w = std::max ({scaled_target_search_w, search_min_w, search_nat_w});
  int search_h = search_nat_h > 0
                     ? search_nat_h
                     : (s_last_valid_search_h > 0 ? s_last_valid_search_h : 56);
  m_placed_scale = scale;
  m_placed_search_h = search_h;
  int search_total = search_h * scale;

  // Unified per-monitor role: Search & App Grid always enabled; Dash and
  // multi-workspace controls follow workspace mode and dynamic Shell Primary
  // (Independent & Span -> all monitors; PrimaryOnly -> Shell Primary only).
  const OverviewMonitorRole role = resolve_monitor_overview_role (
      ws::effective_mode (), monitor_manager_is_shell_primary (monitor));

  // Workspace thumbnails (ThumbnailsBox, aligned with upstream GNOME Shell
  // workspaceThumbnail.js: dynamic workspaces hide until >2, fixed until >1,
  // and always reveal while actively dragging a window).
  const bool peeking_remote = is_remote_peek_active ();
  int content_mw = mw;
  int content_wa_h = wa_h;
  int content_panel = panel_height;
  if (peeking_remote && m_content_mon_rect.right > m_content_mon_rect.left &&
      m_content_mon_rect.bottom > m_content_mon_rect.top) {
    content_mw = static_cast<int> (m_content_mon_rect.right - m_content_mon_rect.left);
    for (const auto &up : g_views) {
      if (up && up->m_monitor == m_peek_monitor && up->m_panel_height > 0) {
        content_panel = up->m_panel_height;
        break;
      }
    }
    content_wa_h = std::max (
        static_cast<int> (m_content_mon_rect.bottom - m_content_mon_rect.top) -
            content_panel,
        1);
  }
  bool can_manage =
      !peeking_remote && role.multi_workspace && ws::can_manage_workspaces ();
  const bool dynamic_ws =
      !peeking_remote &&
      (ws::effective_mode () == ws::MultiMonitorWorkspaceMode::Independent ||
       ws::effective_mode () == ws::MultiMonitorWorkspaceMode::PrimaryOnly);
  int thumbs_h = 0;  // physical
  m_thumbs_has_pills = should_show_overview_workspace_thumbs (
      peeking_remote ? true : role.multi_workspace, m_desktops.size (),
      dynamic_ws, m_drag_active);
  if (m_thumbs_has_pills) {
    int box_h = (int)(wa_h * kMaxThumbnailScale) / scale;  // logical
    const double panel_ratio =
        (content_panel > 0 && content_wa_h > 0)
            ? (static_cast<double> (content_panel) /
               static_cast<double> (content_wa_h))
            : 0.0;
    GdkTexture *thumb_wp = active_wallpaper_thumb_texture ();
    if (peeking_remote) {
      for (const auto &up : g_views) {
        if (up && up->m_monitor == m_peek_monitor) {
          if (GdkTexture *peek_own =
                  up->own_wallpaper_thumb_texture (m_peek_ws_index)) {
            thumb_wp = peek_own;
          }
          break;
        }
      }
    }
    overview_thumbs_repopulate (
        m_thumbs, (int)m_desktops.size (), m_desktop_active, box_h,
        (double)mw / scale, (double)content_mw, (double)content_wa_h,
        thumb_wp,
        can_manage, m_drag_active, panel_ratio);
    sync_thumbs_wallpapers ();
    thumbs_h = overview_thumbs_get_height (m_thumbs) * scale;
  } else {
    invalidate_thumbs_gpu_snapshot ();
    overview_thumbs_repopulate (m_thumbs, 0, -1, 0, 0, 0, 0, nullptr, false,
                                false);
  }
  m_thumbs_has_pills = thumbs_h > 0;

  m_show_dash = role.show_dash;
  int dash_w = 0;
  int dash_h = 0;
  if (m_show_dash && m_dash != nullptr) {
    const double dash_resid =
        m_dash_scale_bin != nullptr
            ? winome_ui_scale_bin_sync_for_monitor (m_dash_scale_bin, monitor)
            : 1.0;
    int dash_max = (int)(wa_h * kDashMaxHeightRatio + 0.5);
    const int dash_max_css = std::max (
        1, static_cast<int> (std::lround (dash_max / (scale * dash_resid))));
    overview_dash_repopulate (m_dash, monitor, dash_max_css,
                              m_desktop_active, pre_window_desktops);
    dash_w = static_cast<int> (
                 std::lround (overview_dash_get_width (m_dash) * dash_resid)) *
             scale;
    dash_h = std::min (
        static_cast<int> (
            std::lround (overview_dash_get_height (m_dash) * dash_resid)) *
            scale,
        dash_max);
  }

  // Picker container box (ControlsManagerLayout WINDOW_PICKER): match upstream
  // overviewControls.js _computeWorkspacesBoxForState — thumb_adjust_bottom is
  // multiplied by expandFraction (0 when thumbnails are hidden, 1 when shown).
  // Add a subtle top breathing gap above searchEntry matching real GNOME (#46).
  const int search_top_log = std::max (4, (spacing / 4) / scale);
  const int search_top_px = search_top_log * scale;
  int avail_bottom = wa_h - dash_h - spacing;
  RECT box;
  box.left = 0;
  box.top = search_top_px + search_total + thumb_adjust + thumbs_h +
            (thumbs_h > 0 ? thumb_adjust_bottom : 0);
  box.right = mw;
  box.bottom = avail_bottom;

  double wa_aspect =
      (content_wa_h > 0)
          ? ((double)content_mw / (double)content_wa_h)
          : ((double)mw / (double)wa_h);

  // WINDOW_PICKER workspace box: match real GNOME's balanced breathing room
  // (~74-76% of workarea height when thumbnails are hidden so 4:3 / tall
  // displays never balloon to 85%+ and always preserve side margins & peek, #46).
  const int raw_avail_picker_h = std::max ((int)(box.bottom - box.top), 72);
  const int max_gnome_picker_h =
      (thumbs_h == 0)
          ? std::max (72, static_cast<int> (std::lround (wa_h * 0.76)))
          : raw_avail_picker_h;
  const int avail_picker_h = std::min (raw_avail_picker_h, max_gnome_picker_h);
  const int picker_side_margin = std::max (spacing, 36 * scale);
  const int max_picker_w =
      peeking_remote ? std::max (72, mw - 2 * picker_side_margin) : mw;
  const winome::FittedAspectSize picker_sz =
      winome::fit_aspect_size_in_bounds (wa_aspect, max_picker_w,
                                         avail_picker_h, 72);
  const int picker_ws_w = picker_sz.width;
  const int picker_ws_h = picker_sz.height;
  int picker_ws_x = (mw - picker_ws_w) / 2;
  int picker_ws_y = box.top + (raw_avail_picker_h - picker_ws_h) / 2;
  RECT ws_box_picker = {picker_ws_x, picker_ws_y, picker_ws_x + picker_ws_w,
                        picker_ws_y + picker_ws_h};

  // APP_GRID 15% workspace bar & AppGrid vertical band.
  // Match upstream overviewControls.js _computeWorkspacesBoxForState(APP_GRID):
  // workspaceBox.set_origin(0, startY + searchHeight + spacing).
  int grid_ws_top = search_top_px + search_total + spacing;
  const int min_app_grid_h =
      std::min (200 * scale, std::max (avail_bottom - grid_ws_top - spacing - 72, 0));
  int max_ws_h = std::max (72, avail_bottom - grid_ws_top - spacing - min_app_grid_h);
  int max_grid_h =
      std::clamp ((int)(wa_h * kSmallWorkspaceRatio + 0.5), 72, max_ws_h);
  const int max_grid_w =
      peeking_remote ? std::max (72, mw - 2 * picker_side_margin) : mw;
  const winome::FittedAspectSize grid_sz =
      winome::fit_aspect_size_in_bounds (wa_aspect, max_grid_w, max_grid_h, 72);
  const int grid_ws_w = grid_sz.width;
  const int grid_ws_h = grid_sz.height;
  int grid_ws_x = (mw - grid_ws_w) / 2;
  RECT ws_box_grid = {grid_ws_x, grid_ws_top, grid_ws_x + grid_ws_w,
                      grid_ws_top + grid_ws_h};
  const int app_grid_top = ws_box_grid.bottom + spacing;
  const int app_grid_bottom =
      std::max (app_grid_top + 180 * scale, avail_bottom - spacing / 2);
  RECT app_grid_box = {0, app_grid_top, mw, std::min (app_grid_bottom, avail_bottom)};

  out->ws_box_picker = ws_box_picker;
  out->ws_box_grid = ws_box_grid;
  out->app_grid_box = app_grid_box;
  out->search_w = search_w;
  out->search_h = search_h;
  out->search_x = (mw / scale - search_w) / 2;
  out->search_y = search_top_log;
  const double sv_resid =
      m_search_view_scale_bin != nullptr
          ? winome_ui_scale_bin_sync_for_monitor (m_search_view_scale_bin,
                                                  monitor)
          : 1.0;
  int sv_top = search_top_px + search_total + spacing;
  const int sv_margin = static_cast<int> (std::lround (48.0 * sv_resid));
  const int sv_min_w = std::min (
      mw / scale, static_cast<int> (std::lround (400.0 * sv_resid)));
  const int sv_max_w = static_cast<int> (std::lround (1044.0 * sv_resid));
  int sv_w = std::clamp (mw / scale - sv_margin, sv_min_w,
                         std::max (sv_min_w, sv_max_w));
  int sv_h = std::max ((avail_bottom - sv_top) / scale, 220);
  out->search_view_w = sv_w;
  out->search_view_h = sv_h;
  out->search_view_x = (mw / scale - sv_w) / 2;
  out->search_view_y = sv_top / scale;
  out->dash_x = (mw - dash_w) / 2 / scale;
  out->dash_y = (wa_h - dash_h) / scale;
  out->thumbs_h = thumbs_h;
  out->thumbs_x =
      thumbs_h > 0 ? (mw / scale - overview_thumbs_get_width (m_thumbs)) / 2
                   : 0;
  out->thumbs_y = (search_top_px + search_total + thumb_adjust) / scale;

  m_monitor_w = mw;
  m_monitor_h = mh;
  m_dash_top = wa_h - dash_h;

  m_bg_full = RECT{0, 0, mw, wa_h};
  m_bg_picker = ws_box_picker;
  m_bg_grid = ws_box_grid;
  m_bg_final = m_app_grid_mode ? ws_box_grid : ws_box_picker;

  const int ws_count = std::max (static_cast<int> (m_desktops.size ()), 1);
  const int active_ws = std::clamp (m_desktop_active, 0, ws_count - 1);
  m_ws_full_boxes.resize (static_cast<size_t> (ws_count));
  m_ws_picker_boxes.resize (static_cast<size_t> (ws_count));
  m_ws_grid_boxes.resize (static_cast<size_t> (ws_count));
  for (int d = 0; d < ws_count; ++d) {
    m_ws_full_boxes[static_cast<size_t> (d)] =
        full_box_for_desktop (d, active_ws, m_bg_full, ws_box_picker, mw,
                              scale);
    m_ws_picker_boxes[static_cast<size_t> (d)] =
        picker_box_for_desktop (d, static_cast<double> (active_ws),
                                ws_box_picker, mw, scale);
    m_ws_grid_boxes[static_cast<size_t> (d)] =
        grid_box_for_desktop (d, ws_count, static_cast<double> (active_ws),
                              ws_box_grid, mw, scale);
  }

  // .workspace-background border-radius (proportionally scaled in APP_GRID).
  double base_radius = kWorkspaceRadiusFallback;
  if (engine != nullptr) {
    StEngine::Node node (*engine, nullptr, "", "workspace-background", "");
    double v = 0;
    if (node.lookup_length ("border-radius", &v) && v > 0)
      base_radius = v;
  }
  out->radius_picker = base_radius;
  double ratio = wa_h > 0
                     ? (double)(ws_box_grid.bottom - ws_box_grid.top) /
                           (double)wa_h
                     : kSmallWorkspaceRatio;
  out->radius_grid = std::clamp (base_radius * ratio, 4.5, 6.0);
  m_radius_picker = out->radius_picker;
  m_radius_grid = out->radius_grid;
  m_bg_radius_target = m_app_grid_mode ? m_radius_grid : m_radius_picker;
  m_ws_box = m_app_grid_mode ? ws_box_grid : ws_box_picker;
  return true;
}

bool
apply_ws_boxes (const std::vector<RECT> &boxes, bool sync_mini = true)
{
  const bool settled =
      (m_anim.source == 0 && m_switch_source == 0 && !is_any_swipe_active ());
  const int active_ws =
      !boxes.empty ()
          ? std::clamp (m_desktop_active, 0, static_cast<int> (boxes.size ()) - 1)
          : 0;
  const RECT active_rect =
      !boxes.empty () ? boxes[static_cast<size_t> (active_ws)] : m_bg_cur;
  bool same = (boxes.size () == m_ws_cur_boxes.size ()) &&
              EqualRect (&m_bg_cur, &active_rect) &&
              m_ws_bg_last_radius == m_bg_radius &&
              m_ws_bg_settled_shadow_drawn == settled;
  if (same) {
    for (size_t i = 0; i < boxes.size (); ++i) {
      if (!EqualRect (&boxes[i], &m_ws_cur_boxes[i])) {
        same = false;
        break;
      }
    }
  }
  if (same)
    return false;
  m_ws_cur_boxes = boxes;
  m_bg_cur = active_rect;
  m_ws_bg_last_radius = m_bg_radius;
  if (sync_mini)
    sync_mini_previews_visibility (m_mini_target_opacity);
  if (is_dcomp_wallpaper_active ()) {
    sync_dcomp_wallpaper_cards ();
    return false;
  }
  if (m_ws_bg != nullptr) {
    gtk_widget_queue_draw (m_ws_bg);
    return true;
  }
  return false;
}

bool
apply_bg_rect (const RECT &rect, bool sync_mini = true)
{
  const bool settled =
      (m_anim.source == 0 && m_switch_source == 0 && !is_any_swipe_active ());
  if (m_ws_cur_boxes.size () <= 1 && EqualRect (&m_bg_cur, &rect) &&
      m_ws_bg_last_radius == m_bg_radius &&
      m_ws_bg_settled_shadow_drawn == settled) {
    return false;
  }
  m_bg_cur = rect;
  if (m_ws_cur_boxes.size () <= 1) {
    m_ws_cur_boxes.assign (1, rect);
  } else {
    const int active_ws = std::clamp (
        m_desktop_active, 0, static_cast<int> (m_ws_cur_boxes.size ()) - 1);
    m_ws_cur_boxes[static_cast<size_t> (active_ws)] = rect;
  }
  m_ws_bg_last_radius = m_bg_radius;
  if (sync_mini)
    sync_mini_previews_visibility (m_mini_target_opacity);
  if (is_dcomp_wallpaper_active ()) {
    sync_dcomp_wallpaper_cards ();
    return false;
  }
  if (m_ws_bg != nullptr) {
    gtk_widget_queue_draw (m_ws_bg);
    return true;
  }
  return false;
}

void
cancel_settle_hover (void)
{
  if (m_settle_hover_timer != 0) {
    g_source_remove (m_settle_hover_timer);
    m_settle_hover_timer = 0;
  }
}

gboolean
settle_hover_cb (gpointer user_data G_GNUC_UNUSED)
{
  m_settle_hover_timer = 0;
  if (m_window == nullptr || !gtk_widget_get_visible (m_window) || !m_placed ||
      m_anim.source != 0 || m_switch_source != 0 || m_search_fade_source != 0 ||
      m_app_grid_mode || m_search_mode ||
      m_target_state != ControlsState::WINDOW_PICKER) {
    return G_SOURCE_REMOVE;
  }
  set_hover (slot_at_cursor ());
  populate_deferred_live_stamps_if_needed ();
  recheck_overview_search_focus_on_settle ("settle-hover");
  return G_SOURCE_REMOVE;
}

void
schedule_settle_hover (guint delay_ms)
{
  cancel_settle_hover ();
  m_settle_hover_timer = g_timeout_add_full (
      G_PRIORITY_LOW, delay_ms, settle_hover_static_cb, this, nullptr);
}

void
ensure_app_grid_synced (bool refresh_running = false)
{
  if (m_app_grid == nullptr || m_grid_w <= 0 || m_grid_h <= 0)
    return;
  const double ag_s = app_grid_clip_get_ui_scale (m_app_grid_clip);
  const int child_w =
      std::max (1, static_cast<int> (std::lround (m_grid_w / ag_s)));
  const int child_h =
      std::max (1, static_cast<int> (std::lround (m_grid_h / ag_s)));
  app_grid_clip_set_bounds (m_app_grid_clip, m_grid_w, m_grid_h);
  gtk_widget_set_size_request (m_app_grid, child_w, child_h);
  app_grid_rebuild (m_app_grid, child_w, child_h, refresh_running);
  if (!m_search_query.empty ())
    app_grid_set_query (m_app_grid, "");
}

void
sync_app_grid_visible (bool visible)
{
  if (m_app_grid_clip != nullptr)
    gtk_widget_set_visible (m_app_grid_clip, visible ? TRUE : FALSE);
  if (m_app_grid != nullptr)
    gtk_widget_set_visible (m_app_grid, visible ? TRUE : FALSE);
}

void
position_widgets (const PlacedGeometry &geo, bool opening, LONG switch_off_x = 0)
{
  (void)switch_off_x;
  GtkWidget *search_host =
      m_search_scale_bin != nullptr ? m_search_scale_bin : m_search;
  gtk_widget_set_size_request (search_host, geo.search_w, geo.search_h);
  gtk_fixed_move (GTK_FIXED (m_root), search_host, geo.search_x, geo.search_y);

  // Keep m_ws_bg fixed to the full workarea allocation and paint/clip m_bg_cur
  // directly inside winome_workspace_bg_snapshot so 250ms animations do zero
  // GtkFixed re-layout or size_request churn.
  int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
  if (m_ws_bg != nullptr) {
    const int full_w = std::max (
        static_cast<int> (m_bg_full.right - m_bg_full.left) / scale, 1);
    const int full_h = std::max (
        static_cast<int> (m_bg_full.bottom - m_bg_full.top) / scale, 1);
    gtk_widget_set_size_request (m_ws_bg, full_w, full_h);
    gtk_fixed_move (GTK_FIXED (m_root), m_ws_bg,
                    static_cast<int> (m_bg_full.left) / scale,
                    static_cast<int> (m_bg_full.top) / scale);
  }

  // The background starts at the full work area (radius 0) when opening —
  // the open animation shrinks it into the target box. For relayouts, let
  // place_overview_locked apply the final boxes AFTER deciding whether to
  // animate from prev_ws_cur_boxes so DComp never flashes the settled state
  // before replaying a relayout transition.
  if (opening) {
    m_bg_radius = 0.0;
    apply_ws_boxes (m_ws_full_boxes);
  }

  GtkWidget *dash_host =
      m_dash_scale_bin != nullptr ? m_dash_scale_bin : m_dash;
  if (dash_host != nullptr && m_show_dash)
    gtk_fixed_move (GTK_FIXED (m_root), dash_host, geo.dash_x, geo.dash_y);

  // Thumbnails row (invisible for a single desktop, settled APP_GRID, or search).
  gtk_fixed_move (GTK_FIXED (m_root), m_thumbs, geo.thumbs_x, geo.thumbs_y);
  bool show_thumbs = !m_search_mode &&
                     (opening ? (geo.thumbs_h > 0)
                              : (!m_app_grid_mode && geo.thumbs_h > 0));
  gtk_widget_set_visible (m_thumbs, show_thumbs);

  GtkWidget *search_view_host =
      m_search_view_scale_bin != nullptr ? m_search_view_scale_bin
                                         : m_search_view;
  if (search_view_host != nullptr) {
    gtk_widget_set_size_request (search_view_host, geo.search_view_w,
                                 geo.search_view_h);
    gtk_fixed_move (GTK_FIXED (m_root), search_view_host,
                    geo.search_view_x, geo.search_view_y);
    const gboolean show_sv =
        (m_search_mode || m_search_fade_cur > 0.005) ? TRUE : FALSE;
    gtk_widget_set_visible (search_view_host, show_sv);
    if (m_search_view != nullptr && m_search_view != search_view_host)
      gtk_widget_set_visible (m_search_view, show_sv);
  }

  m_search_rect.left = geo.search_x * scale;
  m_search_rect.top = geo.search_y * scale;
  m_search_rect.right = (geo.search_x + geo.search_w) * scale;
  m_search_rect.bottom = (geo.search_y + geo.search_h) * scale;

  if (geo.thumbs_h > 0) {
    int thumbs_w = overview_thumbs_get_width (m_thumbs);
    m_thumbs_rect.left = geo.thumbs_x * scale;
    m_thumbs_rect.top = geo.thumbs_y * scale;
    m_thumbs_rect.right = (geo.thumbs_x + thumbs_w) * scale;
    m_thumbs_rect.bottom = (geo.thumbs_y * scale) + geo.thumbs_h;
  } else {
    m_thumbs_rect = {0, 0, 0, 0};
  }

  gtk_widget_set_visible (m_search, TRUE);
  set_ws_bg_visible (!m_search_mode);
  if (m_dash_scale_bin != nullptr)
    gtk_widget_set_visible (m_dash_scale_bin, m_show_dash ? TRUE : FALSE);
  if (m_dash != nullptr)
    gtk_widget_set_visible (m_dash, m_show_dash ? TRUE : FALSE);
  if (!opening)
    sync_app_grid_visible (m_app_grid_mode && !m_search_mode);
}


void
apply_ex_styles (HWND hwnd)
{
  // Allow m_hwnd to activate/take keyboard focus so overview-wide
  // shortcuts (Ctrl+F, Ctrl+Shift+N, PageUp/Down, Home/End, type-to-search,
  // Esc) reach on_overview_key_pressed while staying a topmost tool window
  // excluded from Alt+Tab and the taskbar.
  LONG_PTR ex = GetWindowLongPtrW (hwnd, GWL_EXSTYLE);
  LONG_PTR want = (ex | WS_EX_TOOLWINDOW) & ~(WS_EX_NOACTIVATE | WS_EX_APPWINDOW);
  UINT swp_flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
  if (want != ex) {
    SetWindowLongPtrW (hwnd, GWL_EXSTYLE, want);
    swp_flags |= SWP_FRAMECHANGED;
  }
  LONG_PTR st = GetWindowLongPtrW (hwnd, GWL_STYLE);
  LONG_PTR want_st =
      st & ~static_cast<LONG_PTR> (WS_CAPTION | WS_THICKFRAME | WS_BORDER |
                                   WS_MAXIMIZEBOX | WS_MINIMIZEBOX);
  if (want_st != st) {
    SetWindowLongPtrW (hwnd, GWL_STYLE, want_st);
    swp_flags |= SWP_FRAMECHANGED;
  }
  DWORD corner_pref = 1;  // DWMWCP_DONOTROUND
  DwmSetWindowAttribute (hwnd, 33, &corner_pref, sizeof (corner_pref));
  COLORREF border_none = 0xFFFFFFFEu;  // DWMWA_COLOR_NONE
  DwmSetWindowAttribute (hwnd, 34, &border_none, sizeof (border_none));
  ensure_hwnd_topmost (hwnd);
  harden_shell_overlay_hwnd (hwnd);
  ensure_overview_subclass (hwnd, this);
  sync_raw_hid_touch_registration ();

  HWND after = dcomp_insert_after_anchor ();
  if (HWND low = lowest_dcomp_overlay_hwnd ())
    after = low;
  HWND prev = GetWindow (hwnd, GW_HWNDPREV);
  const bool need_z =
      (after == HWND_TOPMOST) ? (prev != nullptr) : (prev != after);
  if ((swp_flags & SWP_FRAMECHANGED) != 0 || need_z)
    SetWindowPos (hwnd, after, 0, 0, 0, 0, swp_flags);
}

// Rebuild slots, thumbnails and widget positions for the current monitor.
// Must run after the overview window is mapped (GDK's first-map sequence
// would overwrite earlier placement).
void
place_overview_locked (bool opening, int switch_dir = 0,
                       const SharedOpenSnapshot *shared_snap = nullptr,
                       bool defer_reveal = false,
                       bool suppress_relayout_anim = false)
{
  if (m_window == nullptr || !gtk_widget_get_visible (m_window))
    return;
  if (m_in_place_overview)
    return;
  struct PlaceGuard {
    bool &flag;
    explicit PlaceGuard (bool &f) : flag (f) { flag = true; }
    ~PlaceGuard () { flag = false; }
  } place_guard (m_in_place_overview);

  // A plain relayout (window closed etc.) ends any in-flight workspace
  // switch instantly: the rebuilt slots are the new truth.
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

  HMONITOR monitor = resolve_monitor ();
  m_monitor = monitor;
  MONITORINFO mi {};
  mi.cbSize = sizeof (mi);
  if (!GetMonitorInfoW (monitor, &mi))
    return;

  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (m_window));
  if (surface == nullptr)
    return;
  m_hwnd =
      static_cast<HWND> (gdk_win32_surface_get_handle (surface));
  apply_ex_styles (m_hwnd);
  winome::disable_win32_touch_press_and_hold (m_hwnd);

  // Bind owner for the realized interactive close button chrome window.
  chrome_bind_owner (g_chrome_hwnd);

  HWND dcomp_after = dcomp_insert_after_anchor ();
  int w = mi.rcMonitor.right - mi.rcMonitor.left;
  int h = mi.rcMonitor.bottom - mi.rcMonitor.top;
  int panel_height = resolve_panel_inset ();
  RECT ov_rc = compute_overview_hwnd_rect (mi.rcMonitor, panel_height);
  m_want_hwnd_rect = ov_rc;
  int ov_h = ov_rc.bottom - ov_rc.top;
  ensure_dcomp_layer_for_rect (ov_rc);
  HWND place_after_ov = dcomp_after;
  if (HWND dh = dcomp_hwnd ()) {
    if (m_cloaked_for_open) {
      set_hwnd_cloaked (dh, true);
      if (HWND lh = live_wp_hwnd ())
        set_hwnd_cloaked (lh, true);
    }
    m_dcomp_layer->set_visible (!m_search_mode,
                                !m_search_mode ? dcomp_after : nullptr);
    if (!m_search_mode) {
      RECT cur_dh{};
      const bool dh_rect_ok =
          GetWindowRect (dh, &cur_dh) && EqualRect (&cur_dh, &ov_rc);
      const bool dh_z_ok =
          (dcomp_after == HWND_TOPMOST)
              ? (GetWindow (dh, GW_HWNDPREV) == nullptr)
              : (GetWindow (dh, GW_HWNDPREV) == dcomp_after);
      if (!dh_rect_ok || !dh_z_ok) {
        SetWindowPos (dh, dcomp_after, ov_rc.left, ov_rc.top, w, ov_h,
                      SWP_NOACTIVATE | SWP_NOOWNERZORDER);
      }
      place_after_ov = dh;
      if (HWND lh = live_wp_hwnd (); is_visible_hwnd (lh)) {
        RECT cur_lh{};
        if (!GetWindowRect (lh, &cur_lh) || !EqualRect (&cur_lh, &ov_rc) ||
            GetWindow (lh, GW_HWNDPREV) != dh) {
          SetWindowPos (lh, dh, ov_rc.left, ov_rc.top, w, ov_h,
                        SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
        place_after_ov = lh;
      }
    }
  }
  {
    RECT cur_ov{};
    const bool ov_vis = (IsWindowVisible (m_hwnd) != FALSE);
    const bool ov_rect_ok =
        GetWindowRect (m_hwnd, &cur_ov) && EqualRect (&cur_ov, &ov_rc);
    const bool ov_z_ok =
        (place_after_ov == HWND_TOPMOST)
            ? (GetWindow (m_hwnd, GW_HWNDPREV) == nullptr)
            : (GetWindow (m_hwnd, GW_HWNDPREV) == place_after_ov);
    if (!ov_vis || !ov_rect_ok || !ov_z_ok) {
      SetWindowPos (m_hwnd, place_after_ov, ov_rc.left, ov_rc.top, w, ov_h,
                    SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
    }
  }

  m_panel_height = panel_height;
  m_monitor_w = w;
  m_monitor_h = h;
  m_mon_rect = mi.rcMonitor;

  // Hybrid third-party live wallpaper engine support.
  // Primary path (per-monitor, multi-monitor simultaneous, zero-CPU, 60/120Hz):
  // when DCompWallpaperLayer is active and live_mode == "live", composite the
  // engine's WorkerW/Progman directly via DwmRegisterThumbnail on live_wp_hwnd
  // underneath dcomp_hwnd (bypassing Win11 WGC E_ACCESSDENIED & PrintWindow
  // GPU stalls). Falls back to winome-worker WGC only when DComp is inactive.
  const std::string live_mode =
      sanitize_live_wallpaper_mode (winome::get_config ().live_wallpaper_mode);
  if (live_mode != "off") {
    LiveWallpaperTarget target = live_wallpaper_detect_target (mi.rcMonitor);
    if (target.active && is_dcomp_wallpaper_active () && live_mode == "live") {
      const bool changed =
          (!m_live_dwm_target.active ||
           m_live_dwm_target.capture_hwnd != target.capture_hwnd);
      m_live_dwm_target = target;
      if (changed || !m_live_dwm_logged) {
        m_live_dwm_logged = true;
        g_print ("[ov-dcomp] native DWM live wallpaper active mon=%p src=%p engine=%ls\n",
                 static_cast<void *> (m_monitor),
                 static_cast<void *> (target.capture_hwnd),
                 target.process_name.c_str ());
      }
      if (g_live_wallpaper_owner == this) {
        g_using_live_wallpaper = false;
        g_live_wallpaper_owner = nullptr;
        g_live_wallpaper_gpu_active = false;
        g_live_wallpaper_gpu_w = 0;
        g_live_wallpaper_gpu_h = 0;
        g_live_wallpaper_gpu_seq = 0;
        if (m_dcomp_layer)
          m_dcomp_layer->clear_live_gpu_surface ();
        live_wallpaper_stop ();
        g_clear_object (&g_live_wallpaper);
        g_clear_object (&g_live_wallpaper_thumb);
      }
    } else {
      if (m_thumbs != nullptr)
    overview_thumbs_set_live_dwm_active (m_thumbs, false);
  m_live_dwm_target = {};
      m_live_dwm_logged = false;
      if (m_dcomp_layer)
        m_dcomp_layer->clear_live_dwm_wallpaper ();
      if (target.active &&
          (g_live_wallpaper_owner == nullptr || g_live_wallpaper_owner == this)) {
        g_using_live_wallpaper = true;
        g_live_wallpaper_owner = this;
        const bool pause_for_anim =
            (opening || m_anim.source != 0 || m_switch_source != 0) &&
            winome::should_pause_live_wallpaper_for_animation (
                is_dcomp_wallpaper_active (), g_live_wallpaper_gpu_active);
        live_wallpaper_set_paused (pause_for_anim);
        const bool want_live = (live_mode == "live");
        const bool prefer_gpu = (want_live && is_dcomp_wallpaper_active ());
        live_wallpaper_start (target, mi.rcMonitor, want_live,
                              on_live_wallpaper_frame, nullptr, prefer_gpu,
                              prefer_gpu ? on_live_wallpaper_gpu_handle : nullptr);
      } else if (g_live_wallpaper_owner == this) {
        g_using_live_wallpaper = false;
        g_live_wallpaper_owner = nullptr;
        g_live_wallpaper_gpu_active = false;
        g_live_wallpaper_gpu_w = 0;
        g_live_wallpaper_gpu_h = 0;
        g_live_wallpaper_gpu_seq = 0;
        if (m_dcomp_layer)
          m_dcomp_layer->clear_live_gpu_surface ();
        live_wallpaper_stop ();
        g_clear_object (&g_live_wallpaper);
        g_clear_object (&g_live_wallpaper_thumb);
      }
    }
  } else {
    if (m_thumbs != nullptr)
    overview_thumbs_set_live_dwm_active (m_thumbs, false);
  m_live_dwm_target = {};
    m_live_dwm_logged = false;
    if (m_dcomp_layer)
      m_dcomp_layer->clear_live_dwm_wallpaper ();
    if (g_live_wallpaper_owner == this) {
      g_using_live_wallpaper = false;
      g_live_wallpaper_owner = nullptr;
      g_live_wallpaper_gpu_active = false;
      g_live_wallpaper_gpu_w = 0;
      g_live_wallpaper_gpu_h = 0;
      g_live_wallpaper_gpu_seq = 0;
      if (m_dcomp_layer)
        m_dcomp_layer->clear_live_gpu_surface ();
      live_wallpaper_stop ();
      g_clear_object (&g_live_wallpaper);
      g_clear_object (&g_live_wallpaper_thumb);
    }
  }

  // Synchronize dynamic workspaces (GNOME WorkspaceTracker._checkWorkspaces)
  // and enumerate all desktops' eligible windows in a single batched pass.
  // When temporarily peeking another monitor (Scheme 1), enumerate that
  // monitor read-only without mutating its dynamic workspaces or active index.
  if (opening) {
    m_peek_monitor = nullptr;
    m_peek_ws_index = 0;
  }
  HMONITOR content_mon = monitor;
  RECT content_mon_rect = mi.rcMonitor;
  int content_panel_h = panel_height;
  std::vector<OvWindowInfo> all_windows;
  std::vector<int> window_desktop;
  std::vector<vd::DesktopInfo> synced_desktops;
  int synced_active = -1;
  std::unordered_map<HWND, int> local_hwnd_map;

  if (is_remote_peek_active ()) {
    MONITORINFO rmi{};
    rmi.cbSize = sizeof (rmi);
    if (GetMonitorInfoW (m_peek_monitor, &rmi)) {
      content_mon = m_peek_monitor;
      content_mon_rect = rmi.rcMonitor;
      for (const auto &up : g_views) {
        if (up && up->m_monitor == m_peek_monitor && up->m_panel_height > 0) {
          content_panel_h = up->m_panel_height;
          break;
        }
      }
      synced_desktops = ws::desktops_for_monitor (m_peek_monitor);
      const int rcount = std::max (1, ws::count_for_monitor (m_peek_monitor));
      if (static_cast<int> (synced_desktops.size ()) < rcount) {
        synced_desktops.clear ();
        for (int i = 0; i < rcount; ++i)
          synced_desktops.push_back (vd::DesktopInfo{i, GUID{}});
      }
      m_peek_ws_index =
          std::clamp (m_peek_ws_index, 0,
                      std::max (static_cast<int> (synced_desktops.size ()) - 1, 0));
      synced_active = m_peek_ws_index;
      std::vector<OvWindowInfo> raw_all;
      EnumContext ctx{m_peek_monitor, rmi.rcMonitor, &raw_all, false, true,
                      winome::get_config ().overview_window_blacklist};
      EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));
      all_windows.reserve (raw_all.size ());
      window_desktop.reserve (raw_all.size ());
      for (const OvWindowInfo &win : raw_all) {
        int wd = ws::window_workspace (win.hwnd, m_peek_monitor);
        if (window_cloaked_flags (win.hwnd) != 0 && wd < 0)
          continue;
        all_windows.push_back (win);
        window_desktop.push_back (wd);
      }
    } else {
      m_peek_monitor = nullptr;
      m_peek_ws_index = 0;
    }
  }
  m_content_mon_rect = content_mon_rect;
  if (is_remote_peek_active ()) {
    m_peek_panel_height = content_panel_h;
    const std::string live_mode =
        sanitize_live_wallpaper_mode (winome::get_config ().live_wallpaper_mode);
    if (live_mode == "live")
      m_peek_live_dwm_target = live_wallpaper_detect_target (content_mon_rect);
    else
      m_peek_live_dwm_target = {};
  } else {
    m_peek_panel_height = 0;
    m_peek_live_dwm_target = {};
  }

  if (!is_remote_peek_active ()) {
    sync_dynamic_workspaces (monitor, mi.rcMonitor, &all_windows,
                             &window_desktop, &synced_desktops, &synced_active,
                             &local_hwnd_map, shared_snap);
  }

  const int prev_desktop_active = m_desktop_active;
  m_desktops = std::move (synced_desktops);
  m_desktop_active =
      m_desktops.empty ()
          ? -1
          : (synced_active >= 0 ? synced_active
                                : ws::active_for_monitor (content_mon));
  if (m_desktops.empty () || m_desktop_active < 0) {
    // Graceful single-desktop fallback when explorer worker / VD COM is
    // restarting or tripped so overview thumbnails and clicks keep working.
    m_desktops = {vd::DesktopInfo{0, GUID{}}};
    m_desktop_active = 0;
  }
  m_pending_desktop_sync = false;
  m_pending_desktop_target = -1;
  m_thumbs_zorder_dirty = false;
  m_last_internal_switch_us = 0;
  m_last_internal_switch_from = -1;
  m_last_internal_switch_to = -1;
  if (m_drag_active || m_drag_slot >= 0 || m_drag_thumbs_revealed ||
      m_drag_ws_shrink_source != 0)
    reset_drag_state (false);
  g_print ("[ov] desktops=%zu active=%d%s\n", m_desktops.size (),
           m_desktop_active, is_remote_peek_active () ? " (remote-peek)" : "");
  ensure_view_wallpapers_loaded (mi.rcMonitor);
  if (!is_remote_peek_active ()) {
    winome_shell_panel_set_workspace_scroll_for_monitor (
        panel_scroll_target_monitor (),
        std::max (static_cast<int> (m_desktops.size ()), 1),
        static_cast<double> (std::max (m_desktop_active, 0)));
  }
  update_search_placeholder ();

  const std::vector<RECT> prev_ws_cur_boxes = m_ws_cur_boxes;

  // Geometry (ControlsManagerLayout + WorkspacesView workspace box).
  PlacedGeometry geo;
  const std::unordered_map<HWND, int> *dash_map =
      !local_hwnd_map.empty () ? &local_hwnd_map : nullptr;
  if (!compute_geometry (monitor, mi.rcMonitor, panel_height, &geo, dash_map))
    return;
  if (opening) {
    m_target_state = ControlsState::HIDDEN;
    m_app_grid_mode = false;
  }
  const RECT &active_bg = m_app_grid_mode ? m_bg_grid : m_bg_picker;
  const LONG switch_off_x =
      (!opening && switch_dir != 0)
          ? static_cast<LONG> (switch_dir * (active_bg.right - active_bg.left))
          : 0;
  position_widgets (geo, opening, switch_off_x);

  // The dark backdrop applies only once the workspace background actually
  // covers the work area: before that, a bare #overviewGroup would flash
  // full-screen dark in the pre-placement frames.
  gtk_widget_set_name (m_root, "overviewGroup");

  int scale = gtk_widget_get_scale_factor (m_window);
  const double ag_resid =
      ui_scale_for_monitor (monitor, scale).residual_scale;
  if (m_app_grid_clip != nullptr)
    app_grid_clip_set_ui_scale (m_app_grid_clip, ag_resid);
  const int grid_side_pad = static_cast<int> (std::lround (32.0 * ag_resid));
  const int grid_max_w = static_cast<int> (std::lround (1820.0 * ag_resid));
  const int grid_min_w = std::min (
      w / scale, static_cast<int> (std::lround (320.0 * ag_resid)));
  m_grid_w = std::max (std::min (w / scale - grid_side_pad, grid_max_w),
                       grid_min_w);
  m_grid_h = std::max (
      (int)(geo.app_grid_box.bottom - geo.app_grid_box.top) / scale, 180);
  m_grid_x = (w / scale - m_grid_w) / 2;
  m_grid_y = (int)geo.app_grid_box.top / scale;
  if (m_app_grid != nullptr) {
    app_grid_set_host_bounds (m_app_grid, mi.rcMonitor.left, mi.rcMonitor.top,
                              w, h, panel_height, panel_height + m_dash_top);
    if (m_app_grid_clip != nullptr) {
      gtk_fixed_move (GTK_FIXED (m_root), m_app_grid_clip, m_grid_x, m_grid_y);
      app_grid_clip_set_bounds (m_app_grid_clip, m_grid_w, m_grid_h);
    } else {
      gtk_fixed_move (GTK_FIXED (m_root), m_app_grid, m_grid_x, m_grid_y);
    }
    const bool need_grid_now =
        m_app_grid_mode ||
        m_pending_show_state == ControlsState::APP_GRID ||
        !m_search_query.empty ();
    if (need_grid_now)
      ensure_app_grid_synced ();
  }

  RECT workarea = {0, content_panel_h,
                   std::max<LONG> (content_mon_rect.right - content_mon_rect.left, 1),
                   std::max<LONG> (content_mon_rect.bottom - content_mon_rect.top, 1)};
  double chrome_oversize =
      std::max ({close_button_size () / 2.0,
                 kWindowIconSize * (1.0 - kIconOverlap)}) +
      kWindowActiveSizeInc;
  double spacing = (window_picker_spacing () + chrome_oversize) * scale;

  // Preserve existing live DWM thumbnail handles across in-place relayouts
  // (e.g. after dropping a window onto another workspace or closing a window)
  // so remaining windows animate smoothly without a DWM re-register flash.
  struct SavedThumb {
    HWND target = nullptr;
    HTHUMBNAIL thumb = nullptr;
    RECT current{};
    BYTE opacity = 255;
    bool has_source_rect = false;
    RECT base_source_rect{};
  };
  const int peek_slide_dir = (!opening && switch_dir == 0)
                                 ? m_pending_peek_slide_dir
                                 : 0;
  m_pending_peek_slide_dir = 0;

  std::vector<SavedThumb> saved_thumbs;
  std::vector<HTHUMBNAIL> deferred_unreg_thumbs;
  if (!opening && switch_dir == 0) {
    saved_thumbs.reserve (m_slots.size () +
                          (peek_slide_dir == 0 ? m_peek_leaving.size () : 0));
    for (SlotEntry &old_s : m_slots) {
      if (old_s.thumb != nullptr && old_s.target != nullptr) {
        saved_thumbs.push_back (SavedThumb{old_s.target, old_s.thumb,
                                           old_s.current,
                                           old_s.current_opacity,
                                           old_s.has_source_rect,
                                           old_s.base_source_rect});
        old_s.thumb = nullptr;
      }
    }
    // Preserve outgoing peek thumbnails across rebuilds so interrupting or
    // cancelling a workspace peek never leaves dcomp_hwnd/live_hwnd bare
    // without window thumbnails before create_previews() finishes.
    for (SlotEntry &old_ls : m_peek_leaving) {
      if (old_ls.thumb != nullptr) {
        if (peek_slide_dir == 0 && old_ls.target != nullptr) {
          saved_thumbs.push_back (SavedThumb{old_ls.target, old_ls.thumb,
                                             old_ls.current,
                                             old_ls.current_opacity,
                                             old_ls.has_source_rect,
                                             old_ls.base_source_rect});
        } else {
          deferred_unreg_thumbs.push_back (old_ls.thumb);
        }
        old_ls.thumb = nullptr;
      }
    }
  }

  const HMONITOR pending_peek_out_mon = m_peek_out_monitor;
  const RECT pending_peek_out_rect = m_peek_out_mon_rect;
  const winome::LiveWallpaperTarget pending_peek_out_live =
      m_peek_out_live_dwm_target;
  const int pending_peek_out_panel_h = m_peek_out_panel_height;
  const std::vector<GUID> pending_peek_out_guids = m_peek_out_desktop_guids;

  set_hover (-1, true);
  destroy_previews ();
  if (m_anim.source != 0) {
    gtk_widget_remove_tick_callback (m_window, m_anim.source);
    m_anim.source = 0;
  }
  m_anim.started = false;
  m_anim.use_spring = false;
  m_anim.spring.reset ();
  m_anim_last_step_us = 0;

  if (peek_slide_dir != 0) {
    m_peek_out_monitor = pending_peek_out_mon;
    m_peek_out_mon_rect = pending_peek_out_rect;
    m_peek_out_live_dwm_target = pending_peek_out_live;
    m_peek_out_panel_height = pending_peek_out_panel_h;
    m_peek_out_desktop_guids = pending_peek_out_guids;
  }
  const LONG peek_slide_dist = static_cast<LONG> (
      std::max<LONG> (m_bg_full.bottom - m_bg_full.top, 400));
  auto translate_rect_y = [] (RECT r, LONG dy) -> RECT {
    OffsetRect (&r, 0, dy);
    return r;
  };

  const int ws_count = std::max (static_cast<int> (m_desktops.size ()), 1);
  const int active_ws = std::clamp (m_desktop_active, 0, ws_count - 1);
  bool need_relayout_anim = (peek_slide_dir != 0);

  for (int d = 0; d < ws_count; ++d) {
    std::vector<OvWindowInfo> desk_windows;
    for (size_t i = 0; i < all_windows.size (); ++i) {
      int wd = (i < window_desktop.size ()) ? window_desktop[i] : -1;
      if (m_desktops.empty () || wd == d || (wd < 0 && d == active_ws))
        desk_windows.push_back (all_windows[i]);
    }
    if (desk_windows.empty ())
      continue;

    const RECT &ws_picker_d = m_ws_picker_boxes[static_cast<size_t> (d)];
    const RECT &ws_grid_d = m_ws_grid_boxes[static_cast<size_t> (d)];
    const RECT &ws_full_d = m_ws_full_boxes[static_cast<size_t> (d)];

    // Inset the picker layout box inside geo.ws_box_picker (matching upstream
    // WorkspaceLayout._adjustSpacingAndPadding) so window previews never touch
    // the 30px-rounded outer border of .workspace-background.
    RECT picker_layout_box = geo.ws_box_picker;
    const int pad_x = 20 * scale;
    const int pad_top = 18 * scale;
    const int pad_bot = 26 * scale;
    if (picker_layout_box.right - picker_layout_box.left > 2 * pad_x + 64 &&
        picker_layout_box.bottom - picker_layout_box.top >
            pad_top + pad_bot + 64) {
      picker_layout_box.left += pad_x;
      picker_layout_box.right -= pad_x;
      picker_layout_box.top += pad_top;
      picker_layout_box.bottom -= pad_bot;
    }

    std::vector<OvSlot> picker_slots;
    overview_compute_slots (desk_windows, content_mon_rect, workarea,
                            picker_layout_box, spacing, spacing, &picker_slots);

    RECT inset_base_grid = geo.ws_box_grid;
    const int gpad = 2 * scale;
    if (inset_base_grid.right - inset_base_grid.left > 2 * gpad + 8 &&
        inset_base_grid.bottom - inset_base_grid.top > 2 * gpad + 8) {
      inset_base_grid.left += gpad;
      inset_base_grid.top += gpad;
      inset_base_grid.right -= gpad;
      inset_base_grid.bottom -= gpad;
    }

    for (const OvSlot &s : picker_slots) {
      SlotEntry e{};
      e.target = s.window.hwnd;
      e.thumb = nullptr;
      e.desktop_index = d;
      RECT client_start = {s.window.rect.left, s.window.rect.top - panel_height,
                           s.window.rect.right,
                           s.window.rect.bottom - panel_height};
      e.canonical_start = client_start;
      e.start = (d == active_ws)
                    ? client_start
                    : remap_rect_between_boxes (client_start, m_bg_full,
                                                ws_full_d);
      e.z_order = static_cast<int> (all_windows.size ());
      for (size_t wi = 0; wi < all_windows.size (); ++wi) {
        if (all_windows[wi].hwnd == e.target) {
          e.z_order = static_cast<int> (wi);
          break;
        }
      }
      e.minimized_any = (IsIconic (s.window.hwnd) != FALSE);
      e.minimized = (d == active_ws) && e.minimized_any;
      e.grid_opacity = e.minimized_any ? 0 : 255;
      int sw = (int)((s.window.rect.right - s.window.rect.left) * s.scale);
      int sh = (int)((s.window.rect.bottom - s.window.rect.top) * s.scale);
      e.canonical_picker_rect.left = (int)s.x;
      e.canonical_picker_rect.top = (int)s.y;
      e.canonical_picker_rect.right = e.canonical_picker_rect.left + sw;
      e.canonical_picker_rect.bottom = e.canonical_picker_rect.top + sh;
      if (e.canonical_picker_rect.right <= e.canonical_picker_rect.left ||
          e.canonical_picker_rect.bottom <= e.canonical_picker_rect.top)
        continue;

      e.picker_rect =
          (d == active_ws)
              ? e.canonical_picker_rect
              : remap_rect_between_boxes (e.canonical_picker_rect,
                                          geo.ws_box_picker, ws_picker_d);

      // Upstream workspacesView.js _getWorkspaceModeForOverviewState:
      // ControlsState.APP_GRID uses workspaceMode = 0 (true desktop window
      // layout scaled into each miniature workspace card, with minimized
      // windows hidden).
      RECT clipped_win;
      clipped_win.left =
          std::clamp (s.window.rect.left, workarea.left, workarea.right);
      clipped_win.top =
          std::clamp (s.window.rect.top, workarea.top, workarea.bottom);
      clipped_win.right =
          std::clamp (s.window.rect.right, clipped_win.left, workarea.right);
      clipped_win.bottom =
          std::clamp (s.window.rect.bottom, clipped_win.top, workarea.bottom);
      if (clipped_win.right > clipped_win.left &&
          clipped_win.bottom > clipped_win.top) {
        e.canonical_grid_rect =
            remap_rect_between_boxes (clipped_win, workarea, inset_base_grid);
      } else {
        e.canonical_grid_rect = remap_rect_between_boxes (
            e.canonical_picker_rect, geo.ws_box_picker, inset_base_grid);
        e.grid_opacity = 0;
      }
      e.grid_rect = remap_rect_between_boxes (e.canonical_grid_rect,
                                              geo.ws_box_grid, ws_grid_d);

      if (e.minimized) {
        e.start = compute_minimized_corner_rect (ws_full_d);
      }
      e.rect = m_app_grid_mode ? e.grid_rect : e.picker_rect;
      e.anim_from = opening ? e.start : e.rect;
      e.anim_to = e.rect;
      e.current = opening ? e.start : e.rect;
      BYTE settled_op = m_app_grid_mode ? e.grid_opacity : 255;
      if (m_app_grid_mode && m_folder_dialog_open && settled_op > 0)
        settled_op = 76;
      e.current_opacity = opening ? (e.minimized ? 0 : 255)
                                  : (m_search_mode ? 0 : settled_op);

      if (peek_slide_dir == 0) {
        for (SavedThumb &st : saved_thumbs) {
          if (st.thumb != nullptr && st.target == e.target) {
            e.thumb = st.thumb;
            st.thumb = nullptr;
            if (suppress_relayout_anim) {
              e.anim_from = e.rect;
              e.current = e.rect;
              e.anim_from_opacity = m_search_mode ? 0 : settled_op;
              e.current_opacity = m_search_mode ? 0 : settled_op;
            } else {
              e.anim_from = st.current;
              e.current = st.current;
              e.anim_from_opacity = st.opacity;
              e.current_opacity = st.opacity;
              if (!EqualRect (&st.current, &e.rect))
                need_relayout_anim = true;
            }
            break;
          }
        }
        if (!opening && switch_dir == 0 && !suppress_relayout_anim &&
            m_placed && e.thumb == nullptr && !m_app_grid_mode &&
            !m_search_mode) {
          e.anim_from = e.rect;
          e.current = e.rect;
          e.anim_from_opacity = 0;
          e.current_opacity = 0;
          need_relayout_anim = true;
        }
      } else {
        // Incoming monitor's windows enter from above (+1) or below (-1)
        // in lockstep with the incoming workspace cards.
        const LONG in_dy = -peek_slide_dir * peek_slide_dist;
        e.anim_from = translate_rect_y (e.rect, in_dy);
        e.current = e.anim_from;
        e.anim_from_opacity = 255;
        e.current_opacity = 255;
      }

      m_slots.push_back (e);
    }
  }

  if (peek_slide_dir != 0) {
    // Move the outgoing monitor's live window thumbnails into m_peek_leaving
    // so they slide cleanly off-screen alongside the outgoing workspace cards.
    const LONG out_dy = peek_slide_dir * peek_slide_dist;
    for (SavedThumb &st : saved_thumbs) {
      if (st.thumb != nullptr) {
        SlotEntry ls{};
        ls.target = st.target;
        ls.thumb = st.thumb;
        st.thumb = nullptr;
        ls.has_source_rect = st.has_source_rect;
        ls.base_source_rect = st.base_source_rect;
        if (!ls.has_source_rect)
          init_slot_thumb_source (ls);
        ls.anim_from = st.current;
        ls.current = st.current;
        ls.anim_to = translate_rect_y (st.current, out_dy);
        ls.anim_from_opacity = st.opacity;
        ls.current_opacity = st.opacity;
        ls.anim_to_opacity = 0;
        m_peek_leaving.push_back (ls);
      }
    }
    m_ws_peek_out_from = prev_ws_cur_boxes;
    m_ws_peek_out_to.resize (prev_ws_cur_boxes.size ());
    for (size_t oi = 0; oi < prev_ws_cur_boxes.size (); ++oi)
      m_ws_peek_out_to[oi] = translate_rect_y (prev_ws_cur_boxes[oi], out_dy);
    m_ws_peek_out_cur = m_ws_peek_out_from;
  } else {
    for (SavedThumb &st : saved_thumbs) {
      if (st.thumb != nullptr) {
        deferred_unreg_thumbs.push_back (st.thumb);
        st.thumb = nullptr;
      }
    }
  }

  // When opening cloaked, defer uncloak + focus + restack until AFTER all DWM
  // thumbnails are registered at exact t=0 desktop rects so DWM never
  // composites a bare wallpaper frame above real desktop windows.
  if (!opening || !m_cloaked_for_open) {
    if (opening && m_want_focus_on_open && !defer_reveal &&
        winome_shell_panel_top_popover_hwnd_for_monitor (monitor) == nullptr)
      focus_overview_window (false);
    if (!defer_reveal)
      restack_locked ();
  }

  m_ws_hist1_boxes.clear ();
  m_ws_hist2_boxes.clear ();

  const bool opening_to_grid =
      opening && m_pending_show_state == ControlsState::APP_GRID;
  m_thumbs_cur_scale = (opening_to_grid || (!opening && m_app_grid_mode)) ? 0.5 : 1.0;
  m_thumbs_cur_ty = (opening_to_grid || (!opening && m_app_grid_mode))
                        ? (overview_thumbs_get_height (m_thumbs) * 0.5)
                        : 0.0;
  if (m_thumbs != nullptr)
    overview_thumbs_set_transform (m_thumbs, m_thumbs_cur_scale, m_thumbs_cur_ty);

  // Register mini window previews inside the workspace thumbnail pills FIRST
  // so they always sit underneath real workspace window clones in DWM's
  // composition order. When opening to WINDOW_PICKER, mini previews start at
  // opacity 255 (clipped behind m_ws_full_boxes at t=0) and unveil smoothly
  // with zero flash as the active workspace shrinks — matching GNOME Shell's
  // overviewControls.js _getThumbnailsBoxParams().
  const bool had_reused_slots = std::any_of (
      m_slots.begin (), m_slots.end (),
      [] (const SlotEntry &e) { return e.thumb != nullptr; });
  create_mini_previews (content_mon, content_mon_rect, geo.thumbs_x, geo.thumbs_y,
                        (opening_to_grid ||
                         (!opening && (m_app_grid_mode || m_search_mode)))
                            ? 0
                            : 255,
                        &all_windows, &window_desktop);

  // Register workspace window clones AFTER mini previews (in back-to-front
  // desktop Z-order): start at real desktop rects when opening, slide-in
  // start offset when switching desktops, or current/settled rects otherwise.
  // Re-registering existing slots is only needed when m_slots and m_mini_slots
  // share the same destination HWND (non-DComp fallback on m_hwnd).
  create_previews (opening, switch_off_x,
                   had_reused_slots && !m_mini_slots.empty () &&
                       slot_thumb_host_hwnd () == m_hwnd,
                   peek_slide_dir != 0);
  for (HTHUMBNAIL old_t : deferred_unreg_thumbs)
    DwmUnregisterThumbnail (old_t);
  deferred_unreg_thumbs.clear ();

  m_placed = true;
  g_print ("[ov] placed %dx%d slots=%zu ws=%ldx%ld grid=%dx%d@(%d,%d) dash=%d\n",
           w, h, m_slots.size (), (long)(m_ws_box.right - m_ws_box.left),
           (long)(m_ws_box.bottom - m_ws_box.top), m_grid_w, m_grid_h, m_grid_x,
           m_grid_y, overview_dash_get_width (m_dash));

  if (opening) {
    ControlsState desired = m_pending_show_state;
    m_bg_cur = m_bg_full;
    m_ws_cur_boxes = m_ws_full_boxes;
    m_bg_radius = 0.0;
    const bool start_thumbs_ready =
        m_thumbs_has_pills && desired != ControlsState::APP_GRID;
    m_thumbs_cur_opacity = start_thumbs_ready ? 1.0 : 0.0;
    m_thumbs_cur_scale = start_thumbs_ready ? 1.0 : 0.5;
    m_thumbs_cur_ty = start_thumbs_ready
                          ? 0.0
                          : (overview_thumbs_get_height (m_thumbs) * 0.5);
    m_grid_cur_opacity = 0.0;
    m_grid_cur_slide_y = kGridSlideOffsetPx;
    if (m_thumbs != nullptr) {
      overview_thumbs_set_transform (m_thumbs, m_thumbs_cur_scale,
                                     m_thumbs_cur_ty);
      gtk_widget_set_opacity (m_thumbs, m_thumbs_cur_opacity);
      // When DCompWallpaperLayer is active, dcomp_hwnd() sits opaquely above
      // m_hwnd at fullscreen t=0, so pre-show m_thumbs during cloaked paint0
      // to let DWM uncover it on GPU with zero mid-open GTK Cairo redraws.
      const bool pre_show_thumbs =
          is_dcomp_wallpaper_active () && start_thumbs_ready;
      gtk_widget_set_visible (m_thumbs, pre_show_thumbs ? TRUE : FALSE);
    }
    if (m_app_grid != nullptr) {
      app_grid_set_transition_opacity (m_app_grid, true, 1.0);
      app_grid_clip_set_transition (m_app_grid_clip,
                                    desired == ControlsState::APP_GRID, 0.0,
                                    kGridSlideOffsetPx, true);
      sync_app_grid_visible (desired == ControlsState::APP_GRID);
    }
    if (defer_reveal) {
      m_pending_reveal = true;
    } else {
      m_pending_reveal = false;
      if (m_want_focus_on_open &&
          winome_shell_panel_top_popover_hwnd_for_monitor (monitor) == nullptr) {
        focus_overview_window (false);
      }
      if (m_swipe_v_opening_scrub) {
        m_opening_in_progress = false;
        m_target_state = ControlsState::WINDOW_PICKER;
        m_app_grid_mode = false;
        if (m_swipe_v_pending_end) {
          const ControlsState end_st = m_swipe_v_pending_end_state;
          const guint end_dur = m_swipe_v_pending_end_dur;
          m_swipe_v_opening_scrub = false;
          m_swipe_v_pending_end = false;
          if (m_cloaked_for_open && end_st != ControlsState::HIDDEN) {
            // Defer starting the settle animation until Frame 0 is painted and
            // uncloaked so fast 3-finger swipes never run invisibly while
            // cloaked and jump straight to the final frame.
            m_pending_open_state = end_st;
            m_start_anim_on_uncloak = true;
          } else {
            start_state_transition (end_st, end_dur);
          }
        } else {
          apply_vertical_overview_progress (m_swipe_v_engine.progress ());
          if (!m_cloaked_for_open && m_root != nullptr)
            gtk_widget_queue_draw (m_root);
        }
      } else {
        start_state_transition (desired, kOpenMs);
      }
      apply_pending_open_ws_delta_if_any ();
      ensure_overview_visible_on_active_desktop (m_desktop_active);
      if (m_cloaked_for_open) {
        arm_uncloak_after_paint ();
      } else {
        if (m_want_focus_on_open && can_auto_focus_overview_search ()) {
          if (GetForegroundWindow () == m_hwnd)
            ensure_search_entry_focus ();
          else
            schedule_focus_verify ();
        }
      }
    }
  } else {
    m_ws_box = m_app_grid_mode ? m_bg_grid : m_bg_picker;
    m_bg_radius_target = m_app_grid_mode ? m_radius_grid : m_radius_picker;
    m_bg_radius = m_bg_radius_target;
    const bool show_thumbs =
        !m_app_grid_mode && !m_search_mode && m_thumbs_has_pills;
    m_thumbs_cur_opacity = show_thumbs ? 1.0 : 0.0;
    m_thumbs_cur_scale = m_app_grid_mode ? 0.5 : 1.0;
    m_thumbs_cur_ty =
        m_app_grid_mode ? (overview_thumbs_get_height (m_thumbs) * 0.5) : 0.0;
    if (m_thumbs != nullptr) {
      overview_thumbs_set_transform (m_thumbs, m_thumbs_cur_scale,
                                     m_thumbs_cur_ty);
      gtk_widget_set_visible (m_thumbs, show_thumbs);
      gtk_widget_set_opacity (m_thumbs, m_thumbs_cur_opacity);
    }
    set_mini_opacity ((m_app_grid_mode || m_search_mode) ? 0 : 255);
    if (m_app_grid != nullptr) {
      app_grid_set_transition_opacity (m_app_grid, false, 1.0);
      app_grid_clip_set_transition (m_app_grid_clip, false,
                                    m_app_grid_mode ? 1.0 : 0.0,
                                    m_app_grid_mode ? 0.0 : kGridSlideOffsetPx,
                                    true);
      sync_app_grid_visible (m_app_grid_mode);
    }
    m_grid_cur_opacity = m_app_grid_mode ? 1.0 : 0.0;
    m_grid_cur_slide_y = m_app_grid_mode ? 0.0 : kGridSlideOffsetPx;

    if (switch_dir == 0 && need_relayout_anim && !m_search_mode &&
        !suppress_relayout_anim) {
      const std::vector<RECT> &tgt_boxes =
          m_app_grid_mode ? m_ws_grid_boxes : m_ws_picker_boxes;
      if (peek_slide_dir != 0) {
        const LONG in_dy = -peek_slide_dir * peek_slide_dist;
        m_ws_cur_boxes.resize (tgt_boxes.size ());
        for (size_t di = 0; di < tgt_boxes.size (); ++di)
          m_ws_cur_boxes[di] = translate_rect_y (tgt_boxes[di], in_dy);
        if (m_swipe_peek_building) {
          m_peek_in_from_boxes = m_ws_cur_boxes;
          m_peek_in_to_boxes = tgt_boxes;
        }
      } else if (!prev_ws_cur_boxes.empty ()) {
        m_ws_cur_boxes = winome::align_workspace_boxes_for_relayout (
            prev_ws_cur_boxes, tgt_boxes, prev_desktop_active,
            m_desktop_active);
      }
      for (SlotEntry &s : m_slots)
        apply_thumb_rect (s, s.current, s.current_opacity, true);
      if (!m_swipe_peek_building) {
        start_state_transition (m_target_state,
                                peek_slide_dir != 0 ? kSwitchMs : kRelayoutMs);
      }
    } else {
      const std::vector<RECT> &target_boxes =
          m_app_grid_mode ? m_ws_grid_boxes : m_ws_picker_boxes;
      if (switch_off_x == 0) {
        apply_ws_boxes (target_boxes);
      } else {
        std::vector<RECT> shifted = target_boxes;
        for (RECT &r : shifted)
          r = translate_rect_x (r, switch_off_x);
        apply_ws_boxes (shifted);
      }
      for (SlotEntry &s : m_slots) {
        s.rect = m_app_grid_mode ? s.grid_rect : s.picker_rect;
        BYTE op = m_search_mode ? 0 : (m_app_grid_mode ? s.grid_opacity : 255);
        if (m_app_grid_mode && m_folder_dialog_open && op > 0)
          op = 76;
        apply_thumb_rect (s, translate_rect_x (s.rect, switch_off_x), op);
      }
      if (!m_app_grid_mode && !m_search_mode && switch_dir == 0)
        set_hover (slot_at_cursor ());
    }
  }
  if (opening) {
    sync_live_window_watch (true);
  } else {
    sync_live_window_stamps_after_rebuild ();
  }
  if (debug_get_flags ().zorder_trace)
    dump_zorder (this, "placed");
}

void
cancel_pending_place_idles (void)
{
  if (m_place_opening_source != 0) {
    g_source_remove (m_place_opening_source);
    m_place_opening_source = 0;
  }
  if (m_place_idle_source != 0) {
    g_source_remove (m_place_idle_source);
    m_place_idle_source = 0;
  }
}

bool
is_open_animating () const
{
  return m_pending_reveal || m_opening_in_progress ||
         (m_anim.source != 0 && m_anim.from_state == ControlsState::HIDDEN &&
          m_target_state != ControlsState::HIDDEN);
}

gboolean
overview_place_idle (gpointer user_data)
{
  (void)user_data;
  m_place_idle_source = 0;
  if (is_open_animating ()) {
    m_pending_post_anim_rebuild = true;
    return G_SOURCE_REMOVE;
  }
  if (winome::should_defer_overview_rebuild_for_drag (m_drag_active, m_drag_slot)) {
    m_pending_post_drag_rebuild = true;
    return G_SOURCE_REMOVE;
  }
  place_overview_locked (false);
  return G_SOURCE_REMOVE;
}

gboolean
overview_place_opening_idle (gpointer user_data)
{
  (void)user_data;
  m_place_opening_source = 0;
  if (!m_placed)
    place_overview_locked (true);
  else
    restack_locked ();
  return G_SOURCE_REMOVE;
}


// --- animation ---------------------------------------------------------------------

bool
panel_uses_blocking_gl_swap () const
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

gboolean
anim_tick (GtkWidget *widget, GdkFrameClock *clock, gpointer user_data)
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

gboolean
step_anim_frame (gint64 now, GdkFrameClock *clock, bool defer_dcomp_commit)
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

// --- workspace switch animation ---------------------------------------------------

// Cancel an in-flight switch, destroying the outgoing previews without
// snapping (the overview itself is closing).
void
switch_cancel (void)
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

// Snap-finish an in-flight switch with the overview still on screen.
void
switch_finish (bool restore_hover)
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

void
apply_workspace_scroll_pos (double scroll_pos, bool allow_defer_dwm)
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

void
prepare_vertical_swipe_grid_layers ()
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

void
apply_vertical_overview_progress (double raw_p)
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

void
stop_swipe_render_tick ()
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

void
ensure_swipe_render_tick ()
{
  m_swipe_render_dirty = true;
  if (m_swipe_render_source == 0 && m_window != nullptr &&
      gtk_widget_get_visible (m_window)) {
    m_swipe_render_source = gtk_widget_add_tick_callback (
        m_window, swipe_render_tick_cb, this, nullptr);
    set_anim_high_res_timer (true);
  }
}

gboolean
swipe_render_tick (GtkWidget *widget, GdkFrameClock *clock)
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

void
cancel_peek_snap (bool finish_to_target = false)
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

void
cancel_active_swipes ()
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

bool
begin_vertical_swipe (bool is_touchpad, double distance_units,
                      double initial_delta, double time_ms,
                      bool allow_long_swipes)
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

void
update_vertical_swipe (double delta_units, double time_ms)
{
  if (!m_swipe_v_active || !m_swipe_v_engine.active ())
    return;
  const double vscale =
      m_swipe_v_is_touchpad ? swipe_const::kTouchpadVelocityScaleY : 1.0;
  m_swipe_v_engine.update (time_ms, delta_units, vscale);
  if (m_placed && is_open ())
    ensure_swipe_render_tick ();
}

void
end_vertical_swipe (double time_ms, bool cancelled)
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

bool
begin_horizontal_swipe (bool is_touchpad, double distance_units,
                        double initial_delta, double time_ms,
                        bool for_app_grid)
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

void
update_horizontal_swipe (double delta_units, double time_ms)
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

void
end_horizontal_swipe (double time_ms, bool cancelled)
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

void
apply_peek_swipe_progress (double raw_p)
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

gboolean
peek_snap_tick (GtkWidget *widget, GdkFrameClock *clock)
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

bool
begin_peek_swipe (int step, double initial_delta_px, double time_ms)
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

void
update_peek_swipe (double dy_px, double time_ms)
{
  if (!m_swipe_peek_active || !m_swipe_peek_engine.active ())
    return;
  const double directed = (m_swipe_peek_step > 0) ? -dy_px : dy_px;
  m_swipe_peek_engine.update (time_ms, directed, 1.0);
  ensure_swipe_render_tick ();
}

void
end_peek_swipe (double time_ms, bool cancelled)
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

gboolean
switch_tick (GtkWidget *widget, GdkFrameClock *clock, gpointer user_data)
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

void
refresh_dash_in_place (void)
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


HMONITOR
panel_scroll_target_monitor (void) const
{
  if (ws::effective_mode () == ws::MultiMonitorWorkspaceMode::Span &&
      !has_multiple_open_views ()) {
    return nullptr;
  }
  return resolve_monitor ();
}

void
cancel_post_switch_prune (void)
{
  if (m_post_switch_prune_timer != 0) {
    g_source_remove (m_post_switch_prune_timer);
    m_post_switch_prune_timer = 0;
  }
}

void
schedule_post_switch_dynamic_prune (guint delay_ms)
{
  cancel_post_switch_prune ();
  m_post_switch_prune_timer =
      g_timeout_add (delay_ms, post_switch_prune_static_cb, this);
}

void
run_post_switch_dynamic_prune (void)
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

void
cancel_ws_commit (void)
{
  if (m_ws_commit_timer != 0) {
    g_source_remove (m_ws_commit_timer);
    m_ws_commit_timer = 0;
  }
  m_ws_commit_target = -1;
}

void
flush_pending_ws_commit (bool synchronous, HWND promote_hwnd)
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

void
schedule_ws_commit (int target, guint delay_ms = 45)
{
  m_ws_commit_target = target;
  m_ws_commit_burst_until_us = g_get_monotonic_time () + 550000;
  if (m_ws_commit_timer != 0)
    g_source_remove (m_ws_commit_timer);
  m_ws_commit_timer = g_timeout_add (delay_ms, ws_commit_static_cb, this);
}

void
apply_pending_open_ws_delta_if_any (void)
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

bool
switch_workspace_from_user (int target, guint duration_ms = kSwitchMs,
                            double custom_from_pos = -1.0)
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

// Animated workspace switch (WorkspacesView._scrollToActive: 250ms
// EASE_OUT_CUBIC on the scroll adjustment; zero DWM thumbnail teardown or
// EnumWindows re-enumeration when desktop count is unchanged).
void
switch_workspace_animated (int to, bool is_internal = false,
                           int known_desktop_count = -1,
                           guint duration_ms = kSwitchMs,
                           double custom_from_pos = -1.0)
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

void
start_state_transition (ControlsState to_state, guint duration_ms,
                        bool skip_restack = false)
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


void
finish_hide (void)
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
    HWND pending = g_pending_activate_hwnd;
    if (pending != nullptr && !IsWindow (pending)) {
      g_pending_activate_hwnd = nullptr;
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
  if (m_window_menu_popover != nullptr) {
    GtkWidget *pop = m_window_menu_popover;
    m_window_menu_popover = nullptr;
    gtk_popover_popdown (GTK_POPOVER (pop));
    if (gtk_widget_get_parent (pop) != nullptr)
      gtk_widget_unparent (pop);
  }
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
  if (m_window_menu_popover != nullptr) {
    GtkWidget *pop = m_window_menu_popover;
    m_window_menu_popover = nullptr;
    gtk_popover_popdown (GTK_POPOVER (pop));
    if (gtk_widget_get_parent (pop) != nullptr)
      gtk_widget_unparent (pop);
  }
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

void
cancel_delayed_rebuild (void)
{
  if (m_close_rebuild_timer != 0) {
    g_source_remove (m_close_rebuild_timer);
    m_close_rebuild_timer = 0;
  }
  m_pending_close_hwnd = nullptr;
}

gboolean
delayed_rebuild_cb (gpointer user_data G_GNUC_UNUSED)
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
          g_pending_activate_hwnd = popup;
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

void
schedule_delayed_rebuild (guint delay_ms, HWND close_target = nullptr)
{
  cancel_delayed_rebuild ();
  m_pending_close_hwnd = close_target;
  m_close_rebuild_timer =
      g_timeout_add (delay_ms, delayed_rebuild_static_cb, this);
}

void
recenter_thumbs_and_shift_minis ()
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

void
stop_drag_ws_shrink_anim (bool snap_restore_hide)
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

void
start_drag_ws_shrink_anim (bool reveal)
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

gboolean
drag_ws_shrink_tick (GtkWidget *widget G_GNUC_UNUSED,
                     GdkFrameClock *clock G_GNUC_UNUSED)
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

void
refresh_drag_remote_wallpapers (void)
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

void
reset_drag_state (bool restore_visuals = true)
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

void
retarget_drag_scale (double new_target_scale, bool over_thumb)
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

bool
update_dragged_slot_transform (gint64 now_us)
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

static bool
is_primary_mouse_button_down (void)
{
  const int vk = (GetSystemMetrics (SM_SWAPBUTTON) != 0) ? VK_RBUTTON : VK_LBUTTON;
  return (GetAsyncKeyState (vk) & 0x8000) != 0;
}

void
flush_pending_post_drag_rebuild (void)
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

gboolean
drag_scale_tick (GtkWidget *widget G_GNUC_UNUSED, GdkFrameClock *clock,
                 gpointer user_data G_GNUC_UNUSED)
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

gboolean
drag_snapback_tick (GtkWidget *widget G_GNUC_UNUSED, GdkFrameClock *clock,
                    gpointer user_data G_GNUC_UNUSED)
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

int
resolve_drag_drop_workspace (int px, int py, int scale, int *out_thumb_pill,
                             int *out_peek_ws)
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

static gboolean
slot_drag_long_press_timeout_cb (gpointer ud)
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

void
on_drag_begin (GtkGestureDrag *drag, double x, double y,
               gpointer user_data G_GNUC_UNUSED)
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

void
on_drag_update (GtkGestureDrag *drag G_GNUC_UNUSED, double dx, double dy,
                gpointer user_data G_GNUC_UNUSED)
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

void
update_active_drag_position (int cur_px, int cur_py)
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

void
update_active_drag_targets (void)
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

void
on_drag_cancel (GtkGesture *gesture G_GNUC_UNUSED,
                GdkEventSequence *seq G_GNUC_UNUSED)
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

void
on_drag_end (GtkGestureDrag *drag G_GNUC_UNUSED, double dx, double dy,
             gpointer user_data G_GNUC_UNUSED)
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

void
complete_drag_drop (int end_px, int end_py)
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


void
acquire_overview_foreground (HWND hwnd)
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

GtkWidget *
search_focus_target (void)
{
  if (m_search == nullptr)
    return nullptr;
  GtkWidget *delegate =
      GTK_WIDGET (gtk_editable_get_delegate (GTK_EDITABLE (m_search)));
  return delegate != nullptr ? delegate : m_search;
}

bool
is_search_focused (void)
{
  if (m_window == nullptr || m_search == nullptr)
    return false;
  GtkWidget *focus = gtk_window_get_focus (GTK_WINDOW (m_window));
  GtkWidget *target = search_focus_target ();
  return focus != nullptr &&
         (focus == target || focus == m_search ||
          gtk_widget_is_ancestor (focus, m_search));
}

void
set_search_dormant (bool dormant)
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

void
ensure_search_entry_focus (void)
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

bool
has_visible_overview_popover (void)
{
  if (m_window_menu_popover != nullptr)
    return true;
  if (m_app_grid != nullptr && app_grid_has_open_menu (m_app_grid))
    return true;
  if (m_dash != nullptr && overview_dash_has_open_menu (m_dash))
    return true;
  return false;
}

bool
can_auto_focus_overview_search (void)
{
  return m_window != nullptr && m_search != nullptr && m_placed &&
         m_target_state != ControlsState::HIDDEN && !m_folder_dialog_open &&
         winome_shell_panel_top_popover_hwnd_for_monitor (resolve_monitor ()) == nullptr &&
         !has_visible_overview_popover () &&
         !winome::NativeTaskbar::is_tray_overflow_open ();
}

void
ensure_gtk_window_active_if_foreground (void)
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

void
focus_overview_window (bool focus_search)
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

void
cancel_focus_verify (void)
{
  if (m_focus_verify_timer != 0) {
    g_source_remove (m_focus_verify_timer);
    m_focus_verify_timer = 0;
  }
}

bool
should_reclaim_overview_foreground (HWND fg) const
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

gboolean
focus_verify_cb (gpointer user_data G_GNUC_UNUSED)
{
  m_focus_verify_timer = 0;
  if (!can_auto_focus_overview_search ())
    return G_SOURCE_REMOVE;
  HWND fg = GetForegroundWindow ();
  if (g_get_monotonic_time () <= g_suppress_native_taskview_until_us &&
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

void
schedule_focus_verify (void)
{
  if (m_focus_verify_timer == 0) {
    m_focus_verify_timer = g_idle_add_full (G_PRIORITY_DEFAULT_IDLE,
                                            focus_verify_static_cb, this, nullptr);
  }
}

void
recheck_overview_search_focus_on_settle (const char *tag)
{
  if (!can_auto_focus_overview_search ())
    return;
  HWND fg = GetForegroundWindow ();
  if (g_get_monotonic_time () <= g_suppress_native_taskview_until_us &&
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

void
focus_overview_for_search (void)
{
  focus_overview_window (true);
}

void
on_click_released (GtkGestureClick *gesture, int n_press, double x, double y,
                   gpointer user_data)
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

void
on_overview_surface_layout (GdkSurface *surface G_GNUC_UNUSED,
                            int width,
                            int height,
                            gpointer user_data G_GNUC_UNUSED)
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

void
on_realize (GtkWidget *widget, gpointer user_data)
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

void
on_overview_map (GtkWidget *widget, gpointer user_data)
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

// ThumbnailsBox click action -> Workspace.activate: switch the desktop and
// relayout (the overview stays open, exactly like upstream).
void
on_thumb_clicked (int index, void *user_data)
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

// WorkspacesDisplay._onScrollEvent + WindowManager.handleWorkspaceScroll:
// Scroll wheel anywhere on the Overview workspace area switches to the
// previous/next workspace (throttled by SCROLL_TIMEOUT_TIME = 150ms).
gboolean
on_overview_scroll (GtkEventControllerScroll *ctrl G_GNUC_UNUSED, double dx,
                    double dy, gpointer user_data G_GNUC_UNUSED)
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

void
on_thumb_add_desktop (void *user_data G_GNUC_UNUSED)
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

void
on_thumb_remove_desktop (int index, void *user_data G_GNUC_UNUSED)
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

void
on_dash_show_apps_clicked (void *user_data G_GNUC_UNUSED)
{
  toggle_app_grid ();
}

void
on_dash_changed (void *user_data G_GNUC_UNUSED)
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

bool
on_app_grid_dash_drop (const std::string &app_id, double overlay_x,
                       double overlay_y, GtkWidget *coord_widget, bool commit)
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

bool
on_dash_workspace_drop (const std::string &app_id, const std::wstring &exe_path,
                        double root_x, double root_y, bool commit)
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

void
on_app_grid_launch_done (void *user_data G_GNUC_UNUSED)
{
  overview_discard_restore_focus ();
  dismiss ("app-grid-launch");
}

void
on_app_grid_pins_changed (void *user_data G_GNUC_UNUSED)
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


// Relayout without animation (window closed via the chrome button etc.).
void
rebuild_now (const SharedOpenSnapshot *shared_snap = nullptr)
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

void
apply_pending_desktop_sync_if_any (void)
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


// --- Dedicated GNOME Search Results View (#searchResults) --------------------
// Backed by overview-search.cpp (ported from GNOME Shell search.js,
// searchController.js, appDisplay.js, misc/systemActions.js, misc/util.js)
// with smooth 200ms cross-fade (overviewControls.js:623-643 _onSearchChanged).

void
on_search_view_close_overview (const char *reason, bool discard_focus,
                               void *user_data G_GNUC_UNUSED)
{
  if (discard_focus)
    overview_discard_restore_focus ();
  dismiss (reason != nullptr ? reason : "search-activate");
}

void
on_search_view_activate_window (HWND hwnd, int desktop_index,
                                void *user_data G_GNUC_UNUSED)
{
  overview_activate_window_and_close (hwnd, desktop_index,
                                      "search-result-window");
}

std::vector<SearchWindowCandidate>
on_search_view_get_open_windows (void *user_data G_GNUC_UNUSED)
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

void
on_search_view_open_settings (const char *page, void *user_data G_GNUC_UNUSED)
{
  if (page != nullptr && page[0] != '\0')
    open_settings_window_page (page);
  else
    open_settings_window ();
}

void
cancel_search_fade (void)
{
  if (m_search_fade_source != 0 && m_window != nullptr) {
    gtk_widget_remove_tick_callback (m_window, m_search_fade_source);
    m_search_fade_source = 0;
  }
}

void
apply_search_fade_progress (double p)
{
  p = std::clamp (p, 0.0, 1.0);
  m_search_fade_cur = p;
  const double inv = 1.0 - p;

  if (m_search_view_scale_bin != nullptr) {
    gtk_widget_set_opacity (m_search_view_scale_bin, p);
    gtk_widget_set_visible (m_search_view_scale_bin, p > 0.005 ? TRUE : FALSE);
    if (m_search_view != nullptr)
      gtk_widget_set_visible (m_search_view, p > 0.005 ? TRUE : FALSE);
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

gboolean
search_fade_tick (GtkWidget *widget G_GNUC_UNUSED,
                  GdkFrameClock *clock,
                  gpointer user_data G_GNUC_UNUSED)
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

void
start_search_fade (bool to_search)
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

bool
is_search_entry_caret_at_end (void)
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

void
sync_search_mode_ui (void)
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

void
on_app_grid_folder_toggled (bool open, void *user_data G_GNUC_UNUSED)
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

void
on_search_changed (GtkEditable *editable, gpointer user_data G_GNUC_UNUSED)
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

void
on_search_icon_press (GtkEntry *entry, GtkEntryIconPosition icon_pos,
                      gpointer user_data G_GNUC_UNUSED)
{
  if (icon_pos == GTK_ENTRY_ICON_SECONDARY)
    gtk_editable_set_text (GTK_EDITABLE (entry), "");
}

void
on_search_activate (GtkEntry *entry G_GNUC_UNUSED,
                    gpointer user_data G_GNUC_UNUSED)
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

bool
handle_overview_nav_key (guint keyval, GdkModifierType state)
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

gboolean
on_overview_key_pressed (GtkEventControllerKey *controller G_GNUC_UNUSED,
                         guint keyval,
                         guint keycode G_GNUC_UNUSED,
                         GdkModifierType state,
                         gpointer user_data G_GNUC_UNUSED)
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



  void init_for_monitor (HMONITOR monitor)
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
    app_grid_set_menu_closed_cb (
        m_app_grid,
        +[] (void *ud) {
          auto *self = static_cast<OverviewView *> (ud);
          if (self != nullptr && self->is_open ())
            self->restore_focus_if_active ();
        },
        this);
    m_app_grid_clip = app_grid_clip_new (m_app_grid, this);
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

  bool start_deferred_open_animation (bool skip_restack = false)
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

  void show_view (bool shift_to_grid, bool take_focus, bool defer_reveal = false,
                  const SharedOpenSnapshot *shared_snap = nullptr)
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
      g_pending_activate_hwnd = nullptr;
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
    if (m_window_menu_popover != nullptr) {
    GtkWidget *pop = m_window_menu_popover;
    m_window_menu_popover = nullptr;
    gtk_popover_popdown (GTK_POPOVER (pop));
    if (gtk_widget_get_parent (pop) != nullptr)
      gtk_widget_unparent (pop);
  }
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
      gtk_widget_set_opacity (m_search_view, 0.0);
      gtk_widget_set_visible (m_search_view, FALSE);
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

  void hide_view (bool skip_restack = false)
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
        gtk_widget_set_opacity (m_search_view, 0.0);
        gtk_widget_set_visible (m_search_view, FALSE);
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

  void toggle_app_grid ()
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

  void restore_focus_if_active ()
  {
    if (!overview_active () || !is_open () || m_folder_dialog_open ||
        winome_shell_panel_top_popover_hwnd_for_monitor (m_monitor) != nullptr ||
        winome::NativeTaskbar::is_tray_overflow_open () ||
        is_native_tray_or_menu_hwnd (GetForegroundWindow ())) {
      return;
    }
    focus_overview_window (!m_search_raw_text.empty () || m_search_preedit_active);
  }

  void close_window_slot_context_menu ()
  {
    if (m_window_menu_popover != nullptr) {
      GtkWidget *pop = m_window_menu_popover;
      m_window_menu_popover = nullptr;
      g_object_ref (pop);
      gtk_popover_popdown (GTK_POPOVER (pop));
      if (gtk_widget_get_parent (pop) != nullptr)
        gtk_widget_unparent (pop);
      g_object_unref (pop);
    }
  }

  bool has_active_gtk_drag_moving () const
  {
    return m_drag_active ||
           (m_app_grid != nullptr && app_grid_is_drag_active (m_app_grid)) ||
           (m_dash != nullptr && overview_dash_is_drag_active (m_dash));
  }

  bool has_pressed_gtk_drag () const
  {
    return m_drag_slot >= 0 || m_drag_active ||
           (m_app_grid != nullptr &&
            app_grid_is_drag_pressed_or_active (m_app_grid)) ||
           (m_dash != nullptr &&
            overview_dash_is_drag_pressed_or_active (m_dash));
  }

  void reset_stalled_gtk_drags_preserving_menu ()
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

  bool begin_direct_slot_touch_drag (double start_lx, double start_ly,
                                     double cur_lx, double cur_ly)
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

  void finish_direct_touch_drag (bool cancel)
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

  void cancel_touch_long_press ()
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

  void start_touch_long_press_at (POINT scr_pt, uint32_t pid)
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

  void update_touch_long_press_at (POINT scr_pt, uint32_t pid, bool from_hid)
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

  void end_touch_long_press (gint64 now_us, uint32_t pid)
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

  void show_window_slot_context_menu (HWND target_hwnd, double lx, double ly)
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
    auto clear_hud_initial_focus = [] (GtkWidget *pop) {
      if (pop == nullptr || !GTK_IS_WIDGET (pop))
        return;
      if (GtkRoot *root = gtk_widget_get_root (pop)) {
        if (GTK_IS_WINDOW (root)) {
          GtkWidget *cur = gtk_window_get_focus (GTK_WINDOW (root));
          if (cur != nullptr &&
              (cur == pop || gtk_widget_is_ancestor (cur, pop))) {
            gtk_window_set_focus (GTK_WINDOW (root), nullptr);
          }
          gtk_window_set_focus_visible (GTK_WINDOW (root), FALSE);
        }
      }
    };
    GtkEventController *hud_keys = gtk_event_controller_key_new ();
    gtk_event_controller_set_propagation_phase (hud_keys, GTK_PHASE_CAPTURE);
    g_signal_connect (
        hud_keys, "key-pressed",
        G_CALLBACK (+[] (GtkEventControllerKey *, guint keyval, guint,
                         GdkModifierType, gpointer ud) -> gboolean {
          GtkWidget *pop = GTK_WIDGET (ud);
          if (keyval == GDK_KEY_Escape) {
            gtk_popover_popdown (GTK_POPOVER (pop));
            return GDK_EVENT_STOP;
          }
          if (keyval == GDK_KEY_Tab || keyval == GDK_KEY_ISO_Left_Tab ||
              keyval == GDK_KEY_Left || keyval == GDK_KEY_Right ||
              keyval == GDK_KEY_Up || keyval == GDK_KEY_Down) {
            if (GtkRoot *root = gtk_widget_get_root (pop)) {
              if (GTK_IS_WINDOW (root)) {
                gtk_window_set_focus_visible (GTK_WINDOW (root), TRUE);
                GtkWidget *cur = gtk_window_get_focus (GTK_WINDOW (root));
                if (cur == nullptr ||
                    (cur != pop && !gtk_widget_is_ancestor (cur, pop))) {
                  gtk_widget_child_focus (
                      pop, (keyval == GDK_KEY_Left || keyval == GDK_KEY_Up ||
                            keyval == GDK_KEY_ISO_Left_Tab)
                               ? GTK_DIR_TAB_BACKWARD
                               : GTK_DIR_TAB_FORWARD);
                  return GDK_EVENT_STOP;
                }
              }
            }
          }
          return GDK_EVENT_PROPAGATE;
        }),
        popover);
    gtk_widget_add_controller (popover, hud_keys);
    g_signal_connect (
        popover, "map",
        G_CALLBACK (+[] (GtkWidget *w, gpointer) {
          gtk_widget_set_opacity (w, 0.0);
          tween_opacity (w, 0.0, 1.0, 135, Ease::ease_out_quad);
          GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (w));
          if (surf != nullptr) {
            HWND ph = static_cast<HWND> (gdk_win32_surface_get_handle (surf));
            if (ph != nullptr && IsWindow (ph))
              ensure_hwnd_topmost (ph);
          }
          if (GtkRoot *root = gtk_widget_get_root (w)) {
            if (GTK_IS_WINDOW (root)) {
              GtkWidget *cur = gtk_window_get_focus (GTK_WINDOW (root));
              if (cur != nullptr &&
                  (cur == w || gtk_widget_is_ancestor (cur, w))) {
                gtk_window_set_focus (GTK_WINDOW (root), nullptr);
              }
              gtk_window_set_focus_visible (GTK_WINDOW (root), FALSE);
            }
          }
          g_object_ref (w);
          g_idle_add_full (
              G_PRIORITY_HIGH_IDLE,
              [] (gpointer d) -> gboolean {
                GtkWidget *pop = GTK_WIDGET (d);
                if (GtkRoot *root = gtk_widget_get_root (pop)) {
                  if (GTK_IS_WINDOW (root)) {
                    GtkWidget *cur = gtk_window_get_focus (GTK_WINDOW (root));
                    if (cur != nullptr &&
                        (cur == pop || gtk_widget_is_ancestor (cur, pop))) {
                      gtk_window_set_focus (GTK_WINDOW (root), nullptr);
                    }
                    gtk_window_set_focus_visible (GTK_WINDOW (root), FALSE);
                  }
                }
                g_object_unref (pop);
                return G_SOURCE_REMOVE;
              },
              w, nullptr);
          restack_locked ();
        }),
        nullptr);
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
    if (m_hwnd != nullptr && IsWindow (m_hwnd) && GetForegroundWindow () != m_hwnd)
      winome::acquire_shell_foreground (m_hwnd);
    gtk_popover_popup (GTK_POPOVER (popover));
    clear_hud_initial_focus (popover);
  }

  bool handle_escape ()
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

  bool hit_test_screen_point (POINT screen_pt, int *out_ws, bool *out_create_new)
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

  void set_external_drop_highlight (POINT screen_pt)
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

  void clear_external_drop_highlight ()
  {
    if (m_ext_drop_highlight_ws != -1) {
      m_ext_drop_highlight_ws = -1;
      redraw_ws_bg ();
    }
    if (!m_drag_active && m_thumbs != nullptr)
      overview_thumbs_set_drop_target (m_thumbs, -1);
  }

  void on_desktop_changed (HMONITOR monitor, int count, int active_index)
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

  void reposition_view ()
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

  void cleanup_on_destroy (GtkWidget *w)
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
    m_window_menu_popover = nullptr;
    m_ws_bg = nullptr;
    m_app_grid_clip = nullptr;
    m_app_grid = nullptr;
    m_dash = nullptr;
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

  void destroy_view ()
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
      WINOME_APP_GRID_CLIP (m_app_grid_clip)->owner = nullptr;
    m_root = nullptr;
    m_focus_sink = nullptr;
    m_search = nullptr;
  m_search_scale_bin = nullptr;
    m_search_view = nullptr;
    m_window_menu_popover = nullptr;
    m_ws_bg = nullptr;
    m_app_grid_clip = nullptr;
    m_app_grid = nullptr;
    m_dash = nullptr;
    m_thumbs = nullptr;

    GtkWidget *win = m_window;
    if (win != nullptr) {
      gtk_window_destroy (GTK_WINDOW (win));
    } else {
      cleanup_on_destroy (nullptr);
    }
  }
};


// --- Custom widget implementations bound to OverviewView::owner --------------

static void
winome_workspace_bg_snapshot_impl (WinomeWorkspaceBg *self,
                                   GtkWidget *widget,
                                   GtkSnapshot *snapshot)
{
  OverviewView *v = self != nullptr ? self->owner : nullptr;
  if (v == nullptr)
    return;
  // When the native DirectComposition GPU wallpaper layer is active, it owns
  // all workspace wallpaper cards on GPU with zero GTK4 Cairo full-redraws.
  if (v->is_dcomp_wallpaper_active ())
    return;
  int w = gtk_widget_get_width (widget);
  int h = gtk_widget_get_height (widget);
  if (w <= 0 || h <= 0)
    return;

  int scale = std::max (gtk_widget_get_scale_factor (widget), 1);
  const bool settled =
      (v->m_anim.source == 0 && v->m_switch_source == 0 &&
       !v->is_any_swipe_active ());
  v->m_ws_bg_settled_shadow_drawn = settled;

  const RECT single_fallback[1] = {v->m_bg_cur};
  const RECT *boxes =
      !v->m_ws_cur_boxes.empty () ? v->m_ws_cur_boxes.data () : single_fallback;
  const int box_count =
      !v->m_ws_cur_boxes.empty () ? static_cast<int> (v->m_ws_cur_boxes.size ()) : 1;
  const int active_ws =
      (box_count > 1) ? std::clamp (v->m_desktop_active, 0, box_count - 1) : 0;
  const bool animating =
      v->m_anim.source != 0 || v->m_switch_source != 0 ||
      v->m_drag_tick_source != 0 || v->m_drag_snapback_source != 0 ||
      v->m_scale_anim_source != 0;
  const RECT virtual_rc = {
      GetSystemMetrics (SM_XVIRTUALSCREEN),
      GetSystemMetrics (SM_YVIRTUALSCREEN),
      GetSystemMetrics (SM_XVIRTUALSCREEN) + GetSystemMetrics (SM_CXVIRTUALSCREEN),
      GetSystemMetrics (SM_YVIRTUALSCREEN) + GetSystemMetrics (SM_CYVIRTUALSCREEN),
  };

  auto draw_ws_box = [&] (int d) {
    const RECT &b = boxes[d];
    if (b.right <= v->m_bg_full.left || b.left >= v->m_bg_full.right ||
        b.bottom <= v->m_bg_full.top || b.top >= v->m_bg_full.bottom) {
      return;
    }
    float rx = static_cast<float> (b.left - v->m_bg_full.left) / scale;
    float ry = static_cast<float> (b.top - v->m_bg_full.top) / scale;
    float rw = static_cast<float> (b.right - b.left) / scale;
    float rh = static_cast<float> (b.bottom - b.top) / scale;
    if (rw <= 0.0f || rh <= 0.0f)
      return;

    graphene_rect_t rect;
    graphene_rect_init (&rect, rx, ry, rw, rh);
    const bool use_rounded = (v->m_bg_radius > 0.5);
    GskRoundedRect clip;
    if (use_rounded)
      gsk_rounded_rect_init_from_rect (&clip, &rect, (float)v->m_bg_radius);

    // Continuous workspace card shadow (Items 23 & 47): smoothly interpolate
    // shadow depth with corner-radius progress and match GNOME's darker shadow
    // contrast on the #222226 overview backdrop.
    if (use_rounded) {
      const double denom = std::max (v->m_radius_picker, 1.0);
      const float frac = static_cast<float> (
          std::clamp (v->m_bg_radius / denom, 0.0, 1.0));
      const GdkRGBA shadow_rgba = {0.0f, 0.0f, 0.0f, 0.45f * frac};
      gtk_snapshot_append_outset_shadow (snapshot, &clip, &shadow_rgba,
                                         0.0f, 6.0f * frac, 4.0f * frac,
                                         20.0f * frac);
    }

    bool painted_tex = false;
    const bool use_live =
        g_using_live_wallpaper && g_live_wallpaper_owner == v &&
        g_live_wallpaper != nullptr;
    const WorkspaceWallpaperSlot *ws_slot =
        !use_live ? v->slot_for_desktop_index (d) : nullptr;
    const std::shared_ptr<WallpaperAsset> *ws_asset_ptr = nullptr;
    cairo_surface_t *ws_cairo = nullptr;
    if (!use_live && ws_slot != nullptr &&
        ws_slot->resolved.kind == winome::WallpaperKind::Image &&
        ws_slot->asset) {
      ws_asset_ptr = &ws_slot->asset;
      ws_cairo = ws_slot->asset->full_cairo;
    }
    GdkTexture *wp_tex = nullptr;
    if (use_live) {
      wp_tex = g_live_wallpaper;
    } else if (ws_slot != nullptr) {
      if (ws_slot->resolved.kind == winome::WallpaperKind::Image &&
          ws_slot->asset) {
        wp_tex = ws_slot->asset->full_tex;
      }
    } else if (g_fallback_wallpaper_resolved.kind !=
                   winome::WallpaperKind::SolidColor &&
               g_fallback_wallpaper_asset) {
      ws_asset_ptr = &g_fallback_wallpaper_asset;
      ws_cairo = g_fallback_wallpaper_asset->full_cairo;
      wp_tex = g_fallback_wallpaper_asset->full_tex;
    }
    const double wp_src_w =
        (ws_asset_ptr != nullptr && (*ws_asset_ptr)->source_w > 0)
            ? static_cast<double> ((*ws_asset_ptr)->source_w)
            : 0.0;
    const double wp_src_h =
        (ws_asset_ptr != nullptr && (*ws_asset_ptr)->source_h > 0)
            ? static_cast<double> ((*ws_asset_ptr)->source_h)
            : 0.0;

    const WallpaperFit wp_fit =
        use_live
            ? WallpaperFit::Fill
            : (ws_slot != nullptr ? ws_slot->resolved.fit
                                  : g_fallback_wallpaper_resolved.fit);
    auto resolve_desktop_rgba = [&] () -> GdkRGBA {
      uint32_t rgb = 0;
      if (ws_slot != nullptr) {
        rgb = ws_slot->resolved.color_rgb;
      } else {
        DWORD c = GetSysColor (COLOR_DESKTOP);
        rgb = (static_cast<uint32_t> (GetRValue (c)) << 16) |
              (static_cast<uint32_t> (GetGValue (c)) << 8) |
              static_cast<uint32_t> (GetBValue (c));
        if (rgb == 0)
          rgb = 0x222226u;
      }
      return GdkRGBA{((rgb >> 16) & 0xff) / 255.0f,
                     ((rgb >> 8) & 0xff) / 255.0f,
                     (rgb & 0xff) / 255.0f, 1.0f};
    };

    // Fast path for pre-decoded Cairo wallpaper surfaces (avoid wrapping the
    // entire 2-3M pixel card in a GskRoundedClipNode, which forces GskCairoRenderer
    // to rasterize a full-screen antialiased clip mask and disables Pixman's
    // CAIRO_OPERATOR_SOURCE SIMD blitter). Instead, paint the 3 disjoint
    // axis-aligned interior rectangles (~99.9% of pixels) with OPERATOR_SOURCE
    // and fill the 4 tiny r x r corner arcs individually (~2,300 pixels total).
    if (ws_cairo != nullptr) {
      const double tw = static_cast<double> (
          cairo_image_surface_get_width (ws_cairo));
      const double th = static_cast<double> (
          cairo_image_surface_get_height (ws_cairo));
      if (tw > 0.0 && th > 0.0) {
        const double wa_h_px =
            std::max<double> (v->m_bg_full.bottom - v->m_bg_full.top, 1.0);
        const double panel_ratio =
            (v->m_panel_height > 0)
                ? (static_cast<double> (v->m_panel_height) / wa_h_px)
                : 0.0;
        WallpaperDrawRect wr = compute_workarea_wallpaper_draw_rect_for_fit (
            rx, ry, rw, rh, tw, th, panel_ratio, wp_fit,
            static_cast<double> (v->m_monitor_w),
            static_cast<double> (v->m_monitor_h), &v->m_mon_rect, &virtual_rc,
            wp_src_w, wp_src_h);
        if (wr.w > 0.0 && wr.h > 0.0) {
          if (!wr.needs_bg_fill) {
            cairo_t *cr = gtk_snapshot_append_cairo (snapshot, &rect);
            cairo_set_source_surface (cr, ws_cairo, 0.0, 0.0);
            cairo_pattern_t *pat = cairo_get_source (cr);
            cairo_matrix_t mat;
            cairo_matrix_init_scale (&mat, tw / wr.w, th / wr.h);
            cairo_matrix_translate (&mat, -wr.x, -wr.y);
            cairo_pattern_set_matrix (pat, &mat);
            cairo_pattern_set_filter (
                pat, animating ? CAIRO_FILTER_FAST : CAIRO_FILTER_BILINEAR);
            if (wr.repeat_tile)
              cairo_pattern_set_extend (pat, CAIRO_EXTEND_REPEAT);
            else
              cairo_pattern_set_extend (pat, CAIRO_EXTEND_PAD);

            const double r =
                use_rounded
                    ? std::min ({static_cast<double> (v->m_bg_radius),
                                 static_cast<double> (rw) * 0.5,
                                 static_cast<double> (rh) * 0.5})
                    : 0.0;
            if (r <= 0.5) {
              cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
              cairo_set_antialias (cr, CAIRO_ANTIALIAS_NONE);
              cairo_rectangle (cr, rx, ry, rw, rh);
              cairo_fill (cr);
            } else {
              const double ri = std::min ({std::ceil (r),
                                           static_cast<double> (rw) * 0.5,
                                           static_cast<double> (rh) * 0.5});
              cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
              cairo_set_antialias (cr, CAIRO_ANTIALIAS_NONE);
              if (rh > 2.0 * ri)
                cairo_rectangle (cr, rx, ry + ri, rw, rh - 2.0 * ri);
              if (rw > 2.0 * ri) {
                cairo_rectangle (cr, rx + ri, ry, rw - 2.0 * ri, ri);
                cairo_rectangle (cr, rx + ri, ry + rh - ri, rw - 2.0 * ri, ri);
              }
              cairo_fill (cr);

              // Fill each corner independently so Cairo's mask extents remain
              // bounded to r x r instead of expanding across the entire screen.
              constexpr double kPi = 3.14159265358979323846;
              cairo_set_operator (cr, CAIRO_OPERATOR_OVER);
              cairo_set_antialias (
                  cr, animating ? CAIRO_ANTIALIAS_FAST : CAIRO_ANTIALIAS_DEFAULT);

              // Top-left
              cairo_move_to (cr, rx + ri, ry + ri);
              cairo_line_to (cr, rx, ry + ri);
              cairo_arc (cr, rx + r, ry + r, r, kPi, 1.5 * kPi);
              cairo_line_to (cr, rx + ri, ry);
              cairo_close_path (cr);
              cairo_fill (cr);

              // Top-right
              cairo_move_to (cr, rx + rw - ri, ry + ri);
              cairo_line_to (cr, rx + rw - ri, ry);
              cairo_arc (cr, rx + rw - r, ry + r, r, 1.5 * kPi, 2.0 * kPi);
              cairo_line_to (cr, rx + rw, ry + ri);
              cairo_close_path (cr);
              cairo_fill (cr);

              // Bottom-right
              cairo_move_to (cr, rx + rw - ri, ry + rh - ri);
              cairo_line_to (cr, rx + rw, ry + rh - ri);
              cairo_arc (cr, rx + rw - r, ry + rh - r, r, 0.0, 0.5 * kPi);
              cairo_line_to (cr, rx + rw - ri, ry + rh);
              cairo_close_path (cr);
              cairo_fill (cr);

              // Bottom-left
              cairo_move_to (cr, rx + ri, ry + rh - ri);
              cairo_line_to (cr, rx + ri, ry + rh);
              cairo_arc (cr, rx + r, ry + rh - r, r, 0.5 * kPi, kPi);
              cairo_line_to (cr, rx, ry + rh - ri);
              cairo_close_path (cr);
              cairo_fill (cr);
            }
            cairo_destroy (cr);
            painted_tex = true;
          } else {
            if (use_rounded)
              gtk_snapshot_push_rounded_clip (snapshot, &clip);
            else
              gtk_snapshot_push_clip (snapshot, &rect);
            GdkRGBA bg = resolve_desktop_rgba ();
            gtk_snapshot_append_color (snapshot, &bg, &rect);
            cairo_t *cr = gtk_snapshot_append_cairo (snapshot, &rect);
            if (animating)
              cairo_set_antialias (cr, CAIRO_ANTIALIAS_FAST);
            cairo_translate (cr, wr.x, wr.y);
            cairo_scale (cr, wr.w / tw, wr.h / th);
            cairo_set_source_surface (cr, ws_cairo, 0.0, 0.0);
            cairo_pattern_t *pat = cairo_get_source (cr);
            cairo_pattern_set_filter (
                pat, animating ? CAIRO_FILTER_FAST : CAIRO_FILTER_BILINEAR);
            if (wr.repeat_tile) {
              cairo_pattern_set_extend (pat, CAIRO_EXTEND_REPEAT);
              cairo_paint (cr);
            } else {
              cairo_pattern_set_extend (pat, CAIRO_EXTEND_PAD);
              cairo_rectangle (cr, 0.0, 0.0, tw, th);
              cairo_fill (cr);
            }
            cairo_destroy (cr);
            gtk_snapshot_pop (snapshot);
            painted_tex = true;
          }
        }
      }
    }
    if (!painted_tex) {
      if (use_rounded)
        gtk_snapshot_push_rounded_clip (snapshot, &clip);
      else
        gtk_snapshot_push_clip (snapshot, &rect);
      if (wp_tex != nullptr) {
        double tw = gdk_texture_get_width (wp_tex);
        double th = gdk_texture_get_height (wp_tex);
        if (tw > 0 && th > 0) {
          const double wa_h_px =
              std::max<double> (v->m_bg_full.bottom - v->m_bg_full.top, 1.0);
          const double panel_ratio =
              (v->m_panel_height > 0)
                  ? (static_cast<double> (v->m_panel_height) / wa_h_px)
                  : 0.0;
          WallpaperDrawRect wr = compute_workarea_wallpaper_draw_rect_for_fit (
              rx, ry, rw, rh, tw, th, panel_ratio, wp_fit,
              static_cast<double> (v->m_monitor_w),
              static_cast<double> (v->m_monitor_h), &v->m_mon_rect, &virtual_rc,
              wp_src_w, wp_src_h);
          if (wr.needs_bg_fill) {
            GdkRGBA bg = resolve_desktop_rgba ();
            gtk_snapshot_append_color (snapshot, &bg, &rect);
          }
          graphene_rect_t tex_rect;
          graphene_rect_init (&tex_rect, static_cast<float> (wr.x),
                              static_cast<float> (wr.y),
                              static_cast<float> (wr.w),
                              static_cast<float> (wr.h));
          const GskScalingFilter tex_filter =
              animating ? GSK_SCALING_FILTER_NEAREST : GSK_SCALING_FILTER_LINEAR;
          if (wr.repeat_tile) {
            gtk_snapshot_push_repeat (snapshot, &rect, &tex_rect);
            gtk_snapshot_append_scaled_texture (snapshot, wp_tex, tex_filter,
                                                &tex_rect);
            gtk_snapshot_pop (snapshot);
          } else {
            gtk_snapshot_append_scaled_texture (snapshot, wp_tex, tex_filter,
                                                &tex_rect);
          }
          painted_tex = true;
        }
      }
      if (!painted_tex) {
        GdkRGBA desktop_color = resolve_desktop_rgba ();
        gtk_snapshot_append_color (snapshot, &desktop_color, &rect);
      }
      gtk_snapshot_pop (snapshot);
    }

    if ((v->m_drag_active && d == v->m_drag_drop_ws_peek &&
         d != v->m_desktop_active) ||
        (v->m_ext_drop_highlight_ws >= 0 && d == v->m_ext_drop_highlight_ws)) {
      float widths[4] = {3.0f, 3.0f, 3.0f, 3.0f};
      GdkRGBA hi = {0.208f, 0.518f, 0.894f, 0.95f};
      GdkRGBA colors[4] = {hi, hi, hi, hi};
      if (!use_rounded)
        gsk_rounded_rect_init_from_rect (&clip, &rect, 0.0f);
      gtk_snapshot_append_border (snapshot, &clip, widths, colors);
    }
  };

  for (int d = 0; d < box_count; ++d) {
    if (d != active_ws)
      draw_ws_box (d);
  }
  if (active_ws >= 0 && active_ws < box_count)
    draw_ws_box (active_ws);
}

static bool
app_grid_clip_owner_unobstructed (OverviewView *v)
{
  if (v == nullptr)
    return false;
  return !v->m_search_mode && !v->m_folder_dialog_open &&
         !v->m_clear_dcomp_app_grid_on_after_paint;
}

static bool
app_grid_clip_can_capture (OverviewView *v)
{
  if (v == nullptr)
    return false;
  return v->m_anim.source == 0 && v->m_switch_source == 0 &&
         v->m_target_state == ControlsState::APP_GRID &&
         app_grid_clip_owner_unobstructed (v);
}

static void
app_grid_clip_on_page0_captured (OverviewView *v)
{
  if (v != nullptr)
    v->preupload_dcomp_app_grid_if_ready ();
}

// --- Shared view lookup & cross-view helpers ---------------------------------

static OverviewView *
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

static OverviewView *
find_open_view (HMONITOR mon)
{
  OverviewView *v = find_view (mon);
  return (v != nullptr && v->is_open ()) ? v : nullptr;
}

static OverviewView *
find_any_open_view (OverviewView *exclude)
{
  for (auto &up : g_views) {
    if (up && up.get () != exclude && up->is_open ())
      return up.get ();
  }
  return nullptr;
}

static OverviewView *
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

static void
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

static bool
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

static OverviewView *
active_chrome_or_focused_view (void)
{
  if (g_chrome_owner_view != nullptr && g_chrome_owner_view->is_open ())
    return g_chrome_owner_view;
  if (g_focused_view != nullptr && g_focused_view->is_open ())
    return g_focused_view;
  return find_any_open_view ();
}

static bool
view_can_auto_focus_search (OverviewView *v)
{
  return v != nullptr && v->can_auto_focus_overview_search ();
}

static HWND
view_hwnd (OverviewView *v)
{
  return v != nullptr ? v->m_hwnd : nullptr;
}

static HWND
view_panel_hwnd (OverviewView *v)
{
  return v != nullptr ? v->panel_hwnd_for_view () : g_panel_hwnd;
}

static HWND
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

static bool
is_external_foreground_target (HWND fg)
{
  if (fg == nullptr || !IsWindow (fg))
    return false;
  if (is_any_overview_view_hwnd (fg) || is_any_panel_hwnd (fg) ||
      fg == g_chrome_hwnd || fg == l5_chrome_hwnd () ||
      fg == g_drag_ghost_hwnd) {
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

static void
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

static void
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

// --- Shared hover-chrome windows (bound dynamically to g_chrome_owner_view) --

static void
chrome_apply_want (void)
{
  HWND panel = view_panel_hwnd (g_chrome_owner_view);
  chrome_window_apply_want (g_chrome_window, g_chrome_hwnd, g_chrome_want,
                            panel != nullptr ? panel : HWND_TOPMOST);
}

ChromeSurfaceHooks g_chrome_hooks{&g_chrome_window, &g_chrome_hwnd, 0, 0, 0, false,
                                  nullptr, 0, chrome_apply_want, &g_chrome_want};

static void
chrome_hide (void)
{
  chrome_cancel_apply (&g_chrome_hooks);
  g_chrome_target = nullptr;
  if (g_chrome_window != nullptr && gtk_widget_get_visible (g_chrome_window))
    gtk_widget_set_visible (g_chrome_window, FALSE);
}

static void
on_chrome_clicked (GtkButton *btn G_GNUC_UNUSED,
                   gpointer user_data G_GNUC_UNUSED)
{
  HWND target = g_chrome_target;
  OverviewView *owner = g_chrome_owner_view;
  if (owner != nullptr && target != nullptr && IsWindow (target) &&
      owner->m_last_stubborn_close_hwnd == target &&
      (g_get_monotonic_time () - owner->m_last_stubborn_close_us) <=
          8LL * 1000LL * 1000LL) {
    HWND popup = GetLastActivePopup (target);
    const bool modal_blocked =
        !IsWindowEnabled (target) ||
        (popup != nullptr && popup != target && IsWindow (popup) &&
         IsWindowVisible (popup));
    owner->m_last_stubborn_close_hwnd = nullptr;
    owner->m_last_stubborn_close_us = 0;
    if (modal_blocked) {
      g_print ("[ov] close target=%p clicked again while modal-blocked -> focusing\n",
               static_cast<void *> (target));
      owner->set_hover (-1, true);
      g_pending_activate_hwnd =
          (popup != nullptr && popup != target) ? popup : target;
      owner->dismiss ("ov-close-stubborn-focus");
      return;
    }
  }
  if (target != nullptr && IsWindow (target)) {
    const BOOL posted = PostMessageW (target, WM_CLOSE, 0, 0);
    const DWORD gle = posted ? 0 : GetLastError ();
    g_print ("[ov] close requested for slot window hwnd=%p posted=%d gle=%lu\n",
             static_cast<void *> (target), posted ? 1 : 0,
             static_cast<unsigned long> (gle));
    if (!posted)
      PostMessageW (target, WM_SYSCOMMAND, SC_CLOSE, 0);
  }
  if (owner != nullptr) {
    owner->set_hover (-1, true);
    owner->schedule_delayed_rebuild (250, target);
  } else {
    overlay_hide_all ();
  }
}

static void
chrome_init (void)
{
  g_chrome_window = make_chrome_toplevel (&g_chrome_hooks);

  constexpr int kCloseShadowPad = 4;
  constexpr int kCloseShadowPadBottom = 6;
  const char *close_icon_name = "window-close-symbolic";
  GdkDisplay *display = gdk_display_get_default ();
  if (display != nullptr) {
    GtkIconTheme *theme = gtk_icon_theme_get_for_display (display);
    if (theme != nullptr &&
        gtk_icon_theme_has_icon (theme, "preview-close-symbolic")) {
      close_icon_name = "preview-close-symbolic";
    }
  }

  g_chrome_button = gtk_button_new ();
  gtk_widget_add_css_class (g_chrome_button, "window-close");
  gtk_widget_set_focus_on_click (g_chrome_button, FALSE);
  gtk_widget_set_halign (g_chrome_button, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (g_chrome_button, GTK_ALIGN_CENTER);
  gtk_widget_set_margin_start (g_chrome_button, kCloseShadowPad);
  gtk_widget_set_margin_end (g_chrome_button, kCloseShadowPad);
  gtk_widget_set_margin_top (g_chrome_button, kCloseShadowPad);
  gtk_widget_set_margin_bottom (g_chrome_button, kCloseShadowPadBottom);

  GtkWidget *icon = gtk_image_new_from_icon_name (close_icon_name);
  gtk_image_set_pixel_size (GTK_IMAGE (icon), close_icon_size ());
  gtk_widget_set_halign (icon, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (icon, GTK_ALIGN_CENTER);
  gtk_button_set_child (GTK_BUTTON (g_chrome_button), icon);

  GtkWidget *wrap = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_append (GTK_BOX (wrap), g_chrome_button);
  gtk_window_set_child (GTK_WINDOW (g_chrome_window), wrap);

  g_signal_connect (g_chrome_button, "clicked",
                    G_CALLBACK (on_chrome_clicked), nullptr);

  attach_chrome_hover_motion (g_chrome_button);
}

static void
chrome_show_at (OverviewView *v, const RECT &preview_rect)
{
  if (g_chrome_window == nullptr || g_chrome_button == nullptr ||
      v == nullptr || v->m_window == nullptr)
    return;

  GtkWidget *wrap = gtk_window_get_child (GTK_WINDOW (g_chrome_window));
  GtkRequisition wrap_nat{}, btn_nat{};
  gtk_widget_get_preferred_size (wrap, nullptr, &wrap_nat);
  gtk_widget_get_preferred_size (g_chrome_button, nullptr, &btn_nat);
  int fallback = close_button_size ();
  int want_def_w = std::max (wrap_nat.width, fallback);
  int want_def_h = std::max (wrap_nat.height, fallback);
  int cur_def_w = 0, cur_def_h = 0;
  gtk_window_get_default_size (GTK_WINDOW (g_chrome_window), &cur_def_w,
                               &cur_def_h);
  if (cur_def_w != want_def_w || cur_def_h != want_def_h)
    gtk_window_set_default_size (GTK_WINDOW (g_chrome_window), want_def_w,
                                 want_def_h);

  int scale = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
  HMONITOR monitor = v->resolve_monitor ();
  MONITORINFO mi {};
  mi.cbSize = sizeof (mi);
  GetMonitorInfoW (monitor, &mi);

  int w = want_def_w * scale;
  int h = want_def_h * scale;
  int pad = gtk_widget_get_margin_start (g_chrome_button);
  int btn_cx = (pad + std::max (btn_nat.width, fallback) / 2) * scale;
  int btn_cy = (pad + std::max (btn_nat.height, fallback) / 2) * scale;
  g_chrome_want.left = mi.rcMonitor.left + preview_rect.right - btn_cx;
  g_chrome_want.top =
      mi.rcMonitor.top + v->m_panel_height + preview_rect.top - btn_cy;
  g_chrome_want.right = g_chrome_want.left + w;
  g_chrome_want.bottom = g_chrome_want.top + h;

  gtk_widget_set_opacity (g_chrome_button, v->m_overlay_opacity);
  chrome_present_window (&g_chrome_hooks);
}

constexpr int kIconShadowPad = 6;

static cairo_surface_t *
render_icon_chrome_surface (GdkTexture *texture, int icon_px, int pad_px,
                            int scale)
{
  const int total = icon_px + 2 * pad_px;
  if (texture == nullptr || total <= 0)
    return nullptr;
  const int tw = gdk_texture_get_width (texture);
  const int th = gdk_texture_get_height (texture);
  if (tw <= 0 || th <= 0)
    return nullptr;

  cairo_surface_t *src =
      cairo_image_surface_create (CAIRO_FORMAT_ARGB32, tw, th);
  if (src == nullptr || cairo_surface_status (src) != CAIRO_STATUS_SUCCESS) {
    if (src != nullptr)
      cairo_surface_destroy (src);
    return nullptr;
  }
  gdk_texture_download (texture, cairo_image_surface_get_data (src),
                        static_cast<gsize> (cairo_image_surface_get_stride (src)));
  cairo_surface_mark_dirty (src);

  cairo_surface_t *dst =
      cairo_image_surface_create (CAIRO_FORMAT_ARGB32, total, total);
  if (dst == nullptr || cairo_surface_status (dst) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy (src);
    if (dst != nullptr)
      cairo_surface_destroy (dst);
    return nullptr;
  }

  cairo_t *cr = cairo_create (dst);
  cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.0);
  cairo_paint (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_OVER);

  const double sx = static_cast<double> (icon_px) / static_cast<double> (tw);
  const double sy = static_cast<double> (icon_px) / static_cast<double> (th);
  const double sc = std::min (sx, sy);
  const double dw = tw * sc;
  const double dh = th * sc;
  const double ox = pad_px + (icon_px - dw) * 0.5;
  const double oy = pad_px + (icon_px - dh) * 0.5;

  // Soft two-pass drop shadow matching GNOME `.icon-dropshadow`.
  const double dy_off = 2.0 * std::max (scale, 1);
  const double spread = 1.5 * std::max (scale, 1);
  const struct ShadowPass {
    double dx;
    double dy;
    double alpha;
  } passes[] = {
      {-spread, dy_off, 0.09},
      {spread, dy_off, 0.09},
      {0.0, dy_off + spread, 0.14},
      {0.0, dy_off, 0.22},
  };
  for (const auto &sp : passes) {
    cairo_save (cr);
    cairo_translate (cr, ox + sp.dx, oy + sp.dy);
    cairo_scale (cr, sc, sc);
    cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, sp.alpha);
    cairo_mask_surface (cr, src, 0.0, 0.0);
    cairo_restore (cr);
  }

  cairo_save (cr);
  cairo_translate (cr, ox, oy);
  cairo_scale (cr, sc, sc);
  cairo_set_source_surface (cr, src, 0.0, 0.0);
  cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_GOOD);
  cairo_paint (cr);
  cairo_restore (cr);

  cairo_destroy (cr);
  cairo_surface_destroy (src);
  return dst;
}

static cairo_surface_t *
render_pill_chrome_surface (const char *css_class, const std::string &text,
                            int max_w_log, int scale, int *out_w_px,
                            int *out_h_px)
{
  if (text.empty () || max_w_log <= 24)
    return nullptr;

  GdkRGBA bg = {0.0f, 0.0f, 0.0f, 0.90f};
  GdkRGBA border = {1.0f, 1.0f, 1.0f, 0.10f};
  GdkRGBA fg = {1.0f, 1.0f, 1.0f, 1.0f};
  double pad_x = 12.0;
  double pad_y = 6.0;
  double font_px = 13.0;
  double border_w = 1.0;

  if (StEngine *eng = StEngine::get ()) {
    StEngine::Node node (*eng, nullptr, "", css_class, "");
    std::string col;
    GdkRGBA parsed{};
    if (node.lookup_color ("background-color", &col) &&
        gdk_rgba_parse (&parsed, col.c_str ())) {
      bg = parsed;
    }
    if (node.lookup_color ("border-color", &col) &&
        gdk_rgba_parse (&parsed, col.c_str ())) {
      border = parsed;
    }
    if (node.lookup_color ("color", &col) &&
        gdk_rgba_parse (&parsed, col.c_str ())) {
      fg = parsed;
    }
    double v = 0.0;
    if (node.lookup_length ("padding-left", &v) && v > 0.0)
      pad_x = v;
    if (node.lookup_length ("padding-top", &v) && v > 0.0)
      pad_y = v;
    if (node.lookup_length ("font-size", &v) && v >= 8.0)
      font_px = v;
    if (node.lookup_length ("border-width", &v) && v >= 0.0)
      border_w = v;
  }

  // Measure text via Pango-Cairo at logical resolution, then render crisp at
  // physical @scale DPI.
  cairo_surface_t *probe =
      cairo_image_surface_create (CAIRO_FORMAT_ARGB32, 1, 1);
  if (probe == nullptr)
    return nullptr;
  cairo_t *pcr = cairo_create (probe);
  PangoLayout *play = pango_cairo_create_layout (pcr);
  PangoFontDescription *fd = pango_font_description_from_string ("Sans");
  pango_font_description_set_weight (fd, PANGO_WEIGHT_BOLD);
  pango_font_description_set_absolute_size (
      fd, font_px * static_cast<double> (PANGO_SCALE));
  pango_layout_set_font_description (play, fd);
  pango_layout_set_single_paragraph_mode (play, TRUE);
  pango_layout_set_height (play, -1);
  pango_layout_set_ellipsize (play, PANGO_ELLIPSIZE_END);
  const int max_text_w = std::max (16, max_w_log - static_cast<int> (2.0 * pad_x + 4.0));
  pango_layout_set_width (play, max_text_w * PANGO_SCALE);
  pango_layout_set_text (play, text.c_str (), -1);

  int tw = 0, th = 0;
  pango_layout_get_pixel_size (play, &tw, &th);
  g_object_unref (play);
  cairo_destroy (pcr);
  cairo_surface_destroy (probe);

  if (tw <= 0 || th <= 0) {
    pango_font_description_free (fd);
    return nullptr;
  }

  const int pill_w_log = std::clamp (
      static_cast<int> (std::ceil (tw + 2.0 * pad_x + 2.0)), 24, max_w_log);
  const int pill_h_log =
      std::max (18, static_cast<int> (std::ceil (th + 2.0 * pad_y + 2.0)));
  const int w_px = pill_w_log * scale;
  const int h_px = pill_h_log * scale;

  cairo_surface_t *surf =
      cairo_image_surface_create (CAIRO_FORMAT_ARGB32, w_px, h_px);
  if (surf == nullptr || cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
    pango_font_description_free (fd);
    if (surf != nullptr)
      cairo_surface_destroy (surf);
    return nullptr;
  }

  cairo_t *cr = cairo_create (surf);
  cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.0);
  cairo_paint (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_OVER);
  cairo_scale (cr, static_cast<double> (scale), static_cast<double> (scale));

  const double inset = 0.5;
  const double rw = static_cast<double> (pill_w_log) - 2.0 * inset;
  const double rh = static_cast<double> (pill_h_log) - 2.0 * inset;
  const double r = rh * 0.5;

  cairo_new_sub_path (cr);
  cairo_arc (cr, inset + rw - r, inset + r, r, -G_PI / 2.0, G_PI / 2.0);
  cairo_arc (cr, inset + r, inset + r, r, G_PI / 2.0, 1.5 * G_PI);
  cairo_close_path (cr);
  cairo_set_source_rgba (cr, bg.red, bg.green, bg.blue, bg.alpha);
  cairo_fill_preserve (cr);
  if (border_w > 0.0 && border.alpha > 0.001f) {
    cairo_set_source_rgba (cr, border.red, border.green, border.blue,
                           border.alpha);
    cairo_set_line_width (cr, border_w);
    cairo_stroke (cr);
  } else {
    cairo_new_path (cr);
  }

  PangoLayout *lay = pango_cairo_create_layout (cr);
  pango_layout_set_font_description (lay, fd);
  pango_layout_set_single_paragraph_mode (lay, TRUE);
  pango_layout_set_height (lay, -1);
  pango_layout_set_ellipsize (lay, PANGO_ELLIPSIZE_END);
  pango_layout_set_width (lay, max_text_w * PANGO_SCALE);
  pango_layout_set_text (lay, text.c_str (), -1);
  int ltw = 0, lth = 0;
  pango_layout_get_pixel_size (lay, &ltw, &lth);
  const double tx = (static_cast<double> (pill_w_log) - ltw) * 0.5;
  const double ty = (static_cast<double> (pill_h_log) - lth) * 0.5;
  cairo_move_to (cr, tx, ty);
  cairo_set_source_rgba (cr, fg.red, fg.green, fg.blue, fg.alpha);
  pango_cairo_show_layout (cr, lay);

  g_object_unref (lay);
  pango_font_description_free (fd);
  cairo_destroy (cr);

  if (out_w_px != nullptr)
    *out_w_px = w_px;
  if (out_h_px != nullptr)
    *out_h_px = h_px;
  return surf;
}

static void
icon_hide (void)
{
  g_icon_target = nullptr;
  g_l5_chrome.hide_slot (DCompOverviewChromeHost::Slot::Icon);
}

static void
icon_show_at (OverviewView *v, const RECT &preview_rect, HWND target)
{
  if (target == nullptr || v == nullptr || v->m_window == nullptr)
    return;

  const int scale = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
  HMONITOR monitor = v->resolve_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  GetMonitorInfoW (monitor, &mi);

  const int size = kWindowIconSize * scale;
  const int pad = kIconShadowPad * scale;
  const double cx = (preview_rect.left + preview_rect.right) / 2.0;
  const double top = preview_rect.bottom - kIconOverlap * size;

  const int left = mi.rcMonitor.left + static_cast<int> (cx - size / 2.0) - pad;
  const int top_px =
      mi.rcMonitor.top + v->m_panel_height + static_cast<int> (top) - pad;
  const int total = size + 2 * pad;

  if (g_icon_target != target || g_icon_cached_size != size) {
    GdkTexture *texture = winome_window_app_icon (target, size);
    if (texture != nullptr) {
      cairo_surface_t *surf =
          render_icon_chrome_surface (texture, size, pad, scale);
      g_object_unref (texture);
      if (surf != nullptr) {
        g_l5_chrome.set_slot_surface (DCompOverviewChromeHost::Slot::Icon, surf);
        cairo_surface_destroy (surf);
      }
    }
    g_icon_target = target;
    g_icon_cached_size = size;
  }

  g_l5_chrome.show_slot (DCompOverviewChromeHost::Slot::Icon, left, top_px,
                         total, total,
                         static_cast<float> (v->m_overlay_opacity));
}

static void
caption_hide (void)
{
  g_l5_chrome.hide_slot (DCompOverviewChromeHost::Slot::Caption);
}

static void
caption_show_at (OverviewView *v, const RECT &preview_rect)
{
  if (v == nullptr || v->m_window == nullptr || g_caption_text.empty ()) {
    caption_hide ();
    return;
  }

  const int scale = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
  HMONITOR monitor = v->resolve_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  GetMonitorInfoW (monitor, &mi);

  const int mon_w_logical =
      std::max (static_cast<int> (mi.rcMonitor.right - mi.rcMonitor.left) / scale,
                120);
  const int preview_w_logical =
      std::max (static_cast<int> (preview_rect.right - preview_rect.left) / scale,
                120);
  const int raw_max_cap_w =
      std::min (mon_w_logical - 24, std::max (preview_w_logical + 96, 280));
  const int max_cap_w =
      std::min (mon_w_logical - 24, ((raw_max_cap_w + 15) / 16) * 16);

  if (g_caption_w_px <= 0 || g_caption_h_px <= 0 ||
      g_caption_cached_scale != scale || g_caption_cached_max_w != max_cap_w ||
      g_caption_cached_text != g_caption_text) {
    int w_px = 0, h_px = 0;
    cairo_surface_t *surf = render_pill_chrome_surface (
        "window-caption", g_caption_text, max_cap_w, scale, &w_px, &h_px);
    if (surf == nullptr) {
      caption_hide ();
      return;
    }
    g_l5_chrome.set_slot_surface (DCompOverviewChromeHost::Slot::Caption, surf);
    cairo_surface_destroy (surf);
    g_caption_cached_text = g_caption_text;
    g_caption_cached_scale = scale;
    g_caption_cached_max_w = max_cap_w;
    g_caption_w_px = w_px;
    g_caption_h_px = h_px;
  }

  const int w = g_caption_w_px;
  const int h = g_caption_h_px;
  const double cx = (preview_rect.left + preview_rect.right) / 2.0;
  const double top = preview_rect.bottom +
                     (kWindowIconSize * (1.0 - kIconOverlap) +
                      kIconTitleSpacing) *
                         scale;

  LONG left = mi.rcMonitor.left + static_cast<LONG> (std::lround (cx - w / 2.0));
  LONG top_px =
      mi.rcMonitor.top + v->m_panel_height + static_cast<LONG> (std::lround (top));
  const LONG min_left = mi.rcMonitor.left + 8 * scale;
  const LONG max_left = std::max (min_left, mi.rcMonitor.right - 8 * scale - w);
  left = std::clamp (left, min_left, max_left);
  const LONG min_top = mi.rcMonitor.top + v->m_panel_height;
  const LONG max_top = std::max (min_top, mi.rcMonitor.bottom - 8 * scale - h);
  top_px = std::min (top_px, max_top);

  g_l5_chrome.show_slot (DCompOverviewChromeHost::Slot::Caption, left, top_px,
                         w, h, static_cast<float> (v->m_overlay_opacity));
}

static void
dash_label_hide (void)
{
  g_dash_label_owner_view = nullptr;
  g_l5_chrome.hide_slot (DCompOverviewChromeHost::Slot::DashLabel);
}

static void
dash_label_show_for_view (OverviewView *v, const char *text, double root_cx,
                          double root_tile_top)
{
  if (v == nullptr || v->m_window == nullptr || !v->is_open () ||
      text == nullptr || text[0] == '\0') {
    dash_label_hide ();
    return;
  }

  g_dash_label_owner_view = v;
  const int scale = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
  HMONITOR monitor = v->resolve_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  if (!GetMonitorInfoW (monitor, &mi))
    return;

  const int mon_w_logical =
      std::max (static_cast<int> (mi.rcMonitor.right - mi.rcMonitor.left) / scale,
                160);
  const int max_w_log = std::max (mon_w_logical - 16, 48);
  const std::string label_str (text);
  if (g_dash_label_w_px <= 0 || g_dash_label_h_px <= 0 ||
      g_dash_label_cached_scale != scale ||
      g_dash_label_cached_max_w != max_w_log ||
      g_dash_label_cached_text != label_str) {
    int w_px = 0, h_px = 0;
    cairo_surface_t *surf = render_pill_chrome_surface (
        "dash-label", label_str, max_w_log, scale, &w_px, &h_px);
    if (surf == nullptr) {
      dash_label_hide ();
      return;
    }
    g_l5_chrome.set_slot_surface (DCompOverviewChromeHost::Slot::DashLabel, surf);
    cairo_surface_destroy (surf);
    g_dash_label_cached_text = label_str;
    g_dash_label_cached_scale = scale;
    g_dash_label_cached_max_w = max_w_log;
    g_dash_label_w_px = w_px;
    g_dash_label_h_px = h_px;
  }

  const int w_px = g_dash_label_w_px;
  const int h_px = g_dash_label_h_px;
  const int want_def_h = std::max (h_px / scale, 16);
  const int kLabelOffsetLogical = 10;
  const double cx_px = root_cx * scale;
  const double top_px_rel =
      (root_tile_top - want_def_h - kLabelOffsetLogical) * scale;

  LONG left =
      mi.rcMonitor.left + static_cast<LONG> (std::lround (cx_px - w_px / 2.0));
  const LONG min_left = mi.rcMonitor.left + 8 * scale;
  const LONG max_left =
      std::max (min_left, mi.rcMonitor.right - 8 * scale - w_px);
  left = std::clamp (left, min_left, max_left);

  LONG top_px = mi.rcMonitor.top + v->m_panel_height +
                static_cast<LONG> (std::lround (top_px_rel));
  const LONG min_top = mi.rcMonitor.top + v->m_panel_height + 4 * scale;
  top_px = std::max (top_px, min_top);

  g_l5_chrome.show_slot (DCompOverviewChromeHost::Slot::DashLabel, left, top_px,
                         w_px, h_px, 1.0f);
  restack_locked ();
}

static cairo_surface_t *
render_thumb_badges_surface (const std::vector<RemoteBadgeOverlayItem> &items,
                             int box_w_log, int box_h_log, int scale)
{
  const int w_px = box_w_log * scale;
  const int h_px = box_h_log * scale;
  if (items.empty () || w_px <= 0 || h_px <= 0)
    return nullptr;

  cairo_surface_t *surf =
      cairo_image_surface_create (CAIRO_FORMAT_ARGB32, w_px, h_px);
  if (surf == nullptr || cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
    if (surf != nullptr)
      cairo_surface_destroy (surf);
    return nullptr;
  }

  cairo_t *cr = cairo_create (surf);
  cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.0);
  cairo_paint (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_OVER);
  cairo_scale (cr, static_cast<double> (scale), static_cast<double> (scale));

  PangoLayout *lay = pango_cairo_create_layout (cr);
  PangoFontDescription *fd = pango_font_description_from_string ("Sans Bold 8");
  pango_layout_set_font_description (lay, fd);

  for (const auto &it : items) {
    pango_layout_set_text (lay, it.label.c_str (), -1);
    int lw = 0, lh = 0;
    pango_layout_get_pixel_size (lay, &lw, &lh);
    const double bx = it.x;
    const double by = it.y;
    const double px = bx - 3.0;
    const double py = by - 1.5;
    const double pw = static_cast<double> (lw) + 6.0;
    const double ph = static_cast<double> (lh) + 3.0;
    const double r = 4.0;

    cairo_new_sub_path (cr);
    cairo_arc (cr, px + pw - r, py + r, r, -G_PI / 2.0, 0.0);
    cairo_arc (cr, px + pw - r, py + ph - r, r, 0.0, G_PI / 2.0);
    cairo_arc (cr, px + r, py + ph - r, r, G_PI / 2.0, G_PI);
    cairo_arc (cr, px + r, py + r, r, G_PI, 1.5 * G_PI);
    cairo_close_path (cr);
    cairo_set_source_rgba (cr, 0.08, 0.09, 0.11, 0.84);
    cairo_fill (cr);

    cairo_move_to (cr, bx, by);
    cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.98);
    pango_cairo_show_layout (cr, lay);
  }
  pango_font_description_free (fd);
  g_object_unref (lay);
  cairo_destroy (cr);
  return surf;
}

static void
thumb_badges_hide (void)
{
  g_thumb_badges_items.clear ();
  g_thumb_badges_owner_view = nullptr;
  g_thumb_badges_scale = 0;
  g_thumb_badges_last_rect = RECT{};
  g_l5_chrome.hide_slot (DCompOverviewChromeHost::Slot::ThumbBadges);
}

static void
thumb_badges_update_for_view (OverviewView *v, double expand)
{
  if (v == nullptr || v->m_thumbs == nullptr || v->m_window == nullptr ||
      expand <= 0.05) {
    thumb_badges_hide ();
    return;
  }
  const int rcount = overview_thumbs_get_remote_count (v->m_thumbs);
  if (rcount <= 0) {
    thumb_badges_hide ();
    return;
  }
  int min_x = INT_MAX, min_y = INT_MAX, max_x = INT_MIN, max_y = INT_MIN;
  struct RawBadge {
    int rx, ry;
    std::string label;
  };
  std::vector<RawBadge> raw;
  raw.reserve (static_cast<size_t> (rcount));
  for (int i = 0; i < rcount; ++i) {
    bool is_act = false;
    std::string lbl = overview_thumbs_get_remote_badge (v->m_thumbs, i, &is_act);
    if (is_act || lbl.empty ())
      continue;
    GdkRectangle rpill{};
    if (!overview_thumbs_get_remote_rect (v->m_thumbs, i, &rpill) ||
        rpill.width <= 22 || rpill.height <= 12) {
      continue;
    }
    min_x = std::min (min_x, rpill.x);
    min_y = std::min (min_y, rpill.y);
    max_x = std::max (max_x, rpill.x + rpill.width);
    max_y = std::max (max_y, rpill.y + rpill.height);
    raw.push_back (RawBadge{rpill.x, rpill.y, std::move (lbl)});
  }
  if (raw.empty () || max_x <= min_x || max_y <= min_y) {
    thumb_badges_hide ();
    return;
  }

  const int scale = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
  const int box_w_log = max_x - min_x;
  const int box_h_log = max_y - min_y;
  const double next_opacity = std::clamp (expand, 0.0, 1.0);
  const LONG left = v->m_mon_rect.left + v->m_thumbs_rect.left + min_x * scale;
  const LONG top = v->m_mon_rect.top + v->m_panel_height +
                   v->m_thumbs_rect.top + min_y * scale;
  const RECT next_want{left, top, left + box_w_log * scale,
                       top + box_h_log * scale};

  bool items_same =
      (raw.size () == g_thumb_badges_items.size () && g_thumb_badges_scale == scale);
  if (items_same) {
    for (size_t i = 0; i < raw.size (); ++i) {
      const double nx = static_cast<double> (raw[i].rx - min_x) + 6.0;
      const double ny = static_cast<double> (raw[i].ry - min_y) + 4.0;
      if (std::fabs (g_thumb_badges_items[i].x - nx) > 0.25 ||
          std::fabs (g_thumb_badges_items[i].y - ny) > 0.25 ||
          g_thumb_badges_items[i].label != raw[i].label) {
        items_same = false;
        break;
      }
    }
  }
  const bool rect_same =
      (EqualRect (&g_thumb_badges_last_rect, &next_want) != FALSE);
  const bool op_same =
      (std::fabs (g_thumb_badges_opacity - next_opacity) <= 0.004);
  if (g_thumb_badges_owner_view == v && items_same && rect_same && op_same &&
      g_l5_chrome.is_slot_visible (DCompOverviewChromeHost::Slot::ThumbBadges)) {
    return;
  }

  g_thumb_badges_owner_view = v;
  g_thumb_badges_opacity = next_opacity;
  g_thumb_badges_last_rect = next_want;
  if (!items_same ||
      !g_l5_chrome.is_slot_visible (DCompOverviewChromeHost::Slot::ThumbBadges)) {
    g_thumb_badges_items.clear ();
    g_thumb_badges_items.reserve (raw.size ());
    for (const auto &rb : raw) {
      g_thumb_badges_items.push_back (RemoteBadgeOverlayItem{
          static_cast<double> (rb.rx - min_x) + 6.0,
          static_cast<double> (rb.ry - min_y) + 4.0, rb.label});
    }
    g_thumb_badges_scale = scale;
    cairo_surface_t *surf = render_thumb_badges_surface (
        g_thumb_badges_items, box_w_log, box_h_log, scale);
    if (surf != nullptr) {
      g_l5_chrome.set_slot_surface (DCompOverviewChromeHost::Slot::ThumbBadges,
                                    surf);
      cairo_surface_destroy (surf);
    }
  }

  g_l5_chrome.show_slot (DCompOverviewChromeHost::Slot::ThumbBadges, left, top,
                         box_w_log * scale, box_h_log * scale,
                         static_cast<float> (next_opacity));
}

static LRESULT CALLBACK
drag_ghost_wndproc (HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
  if (msg == WM_NCHITTEST)
    return HTTRANSPARENT;
  if (msg == WM_MOUSEACTIVATE)
    return MA_NOACTIVATE;
  if (msg == WM_ERASEBKGND)
    return 1;
  return DefWindowProcW (hwnd, msg, wp, lp);
}

static bool
drag_ghost_ensure_created (void)
{
  if (g_drag_ghost_hwnd != nullptr && IsWindow (g_drag_ghost_hwnd))
    return true;
  if (!g_drag_ghost_class_reg) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof (wc);
    wc.lpfnWndProc = drag_ghost_wndproc;
    wc.hInstance = GetModuleHandleW (nullptr);
    wc.lpszClassName = L"WinomeCrossMonDragGhost";
    if (RegisterClassExW (&wc) != 0 ||
        GetLastError () == ERROR_CLASS_ALREADY_EXISTS) {
      g_drag_ghost_class_reg = true;
    }
  }
  if (!g_drag_ghost_class_reg)
    return false;
  g_drag_ghost_hwnd = CreateWindowExW (
      WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
      L"WinomeCrossMonDragGhost", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
      GetModuleHandleW (nullptr), nullptr);
  if (g_drag_ghost_hwnd != nullptr) {
    BOOL ncr = DWMNCRP_DISABLED;
    DwmSetWindowAttribute (g_drag_ghost_hwnd, DWMWA_NCRENDERING_POLICY, &ncr,
                           sizeof (ncr));
    BOOL no_peek = TRUE;
    DwmSetWindowAttribute (g_drag_ghost_hwnd, DWMWA_EXCLUDED_FROM_PEEK,
                           &no_peek, sizeof (no_peek));
  }
  return g_drag_ghost_hwnd != nullptr;
}

static void
drag_ghost_hide (void)
{
  if (g_drag_ghost_thumb != nullptr) {
    DwmUnregisterThumbnail (g_drag_ghost_thumb);
    g_drag_ghost_thumb = nullptr;
  }
  g_drag_ghost_target = nullptr;
  if (g_drag_ghost_visible && g_drag_ghost_hwnd != nullptr &&
      IsWindow (g_drag_ghost_hwnd)) {
    ShowWindow (g_drag_ghost_hwnd, SW_HIDE);
  }
  g_drag_ghost_visible = false;
  g_drag_ghost_last_rect = RECT{};
  g_drag_ghost_last_op = 0;
}

static bool
drag_ghost_update (HWND target_hwnd, const RECT &screen_rect, BYTE opacity,
                   const RECT *source_rect, bool has_source_rect)
{
  if (target_hwnd == nullptr || !IsWindow (target_hwnd) ||
      screen_rect.right <= screen_rect.left ||
      screen_rect.bottom <= screen_rect.top) {
    drag_ghost_hide ();
    return false;
  }
  if (!drag_ghost_ensure_created ())
    return false;
  if (g_drag_ghost_thumb == nullptr || g_drag_ghost_target != target_hwnd) {
    if (g_drag_ghost_thumb != nullptr) {
      DwmUnregisterThumbnail (g_drag_ghost_thumb);
      g_drag_ghost_thumb = nullptr;
    }
    if (FAILED (DwmRegisterThumbnail (g_drag_ghost_hwnd, target_hwnd,
                                      &g_drag_ghost_thumb)) ||
        g_drag_ghost_thumb == nullptr) {
      g_drag_ghost_target = nullptr;
      return false;
    }
    g_drag_ghost_target = target_hwnd;
  }

  const int w = screen_rect.right - screen_rect.left;
  const int h = screen_rect.bottom - screen_rect.top;
  if (!g_drag_ghost_visible || !EqualRect (&g_drag_ghost_last_rect, &screen_rect)) {
    ShellLayerManager::instance ().place_and_commit (
        g_drag_ghost_hwnd, ShellLayerBand::L1_EmergencyModal, nullptr,
        &screen_rect, /*show_window=*/true, /*activate=*/false,
        shell_layer_sub::kL1DragGhost, /*bump_activation=*/true);
    g_drag_ghost_last_rect = screen_rect;
  }
  DWM_THUMBNAIL_PROPERTIES props{};
  props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_RECTDESTINATION | DWM_TNP_OPACITY |
                  DWM_TNP_SOURCECLIENTAREAONLY;
  props.fVisible = TRUE;
  props.opacity = opacity;
  props.rcDestination = RECT{0, 0, w, h};
  props.fSourceClientAreaOnly = FALSE;
  if (has_source_rect && source_rect != nullptr &&
      source_rect->right > source_rect->left &&
      source_rect->bottom > source_rect->top) {
    props.dwFlags |= DWM_TNP_RECTSOURCE;
    props.rcSource = *source_rect;
  }
  DwmUpdateThumbnailProperties (g_drag_ghost_thumb, &props);
  g_drag_ghost_visible = true;
  g_drag_ghost_last_op = opacity;
  return true;
}

static void
drag_ghost_shutdown (void)
{
  drag_ghost_hide ();
  if (g_drag_ghost_hwnd != nullptr) {
    ShellLayerManager::instance ().unregister_window (g_drag_ghost_hwnd);
    if (IsWindow (g_drag_ghost_hwnd))
      DestroyWindow (g_drag_ghost_hwnd);
  }
  g_drag_ghost_hwnd = nullptr;
}

static void
overlay_hide_all (void)
{
  chrome_hide ();
  icon_hide ();
  caption_hide ();
  dash_label_hide ();
  thumb_badges_hide ();
  drag_ghost_hide ();
}

static void
chrome_keep_hover_alive (void)
{
  if (g_chrome_owner_view != nullptr)
    g_chrome_owner_view->keep_hover_alive_from_chrome ();
}

static void
chrome_schedule_hover_idle_hide (void)
{
  if (g_chrome_owner_view != nullptr)
    g_chrome_owner_view->schedule_hover_idle_hide ();
}

static gboolean
on_chrome_scroll_cb (GtkEventControllerScroll *ctrl, double dx, double dy,
                     gpointer user_data G_GNUC_UNUSED)
{
  OverviewView *owner = active_chrome_or_focused_view ();
  if (owner != nullptr)
    return owner->on_overview_scroll (ctrl, dx, dy, nullptr);
  return GDK_EVENT_PROPAGATE;
}

// --- Unified WndProc subclass (per-HWND OverviewView* property) --------------

constexpr const wchar_t *kOverviewOrigProcProp = L"WINOME_OverviewOrigProc";
constexpr const wchar_t *kOverviewViewProp = L"WINOME_OverviewViewPtr";

static bool
query_touch_pointer_screen_pt (WPARAM wParam,
                               LPARAM lParam,
                               POINT *out_pt,
                               UINT32 *out_id,
                               bool *out_in_contact = nullptr)
{
  static constexpr UINT32 kPtTouch = 2u;
  static constexpr UINT32 kPointerFlagInContact = 0x00000004u;
  if (out_in_contact != nullptr)
    *out_in_contact = false;
  using GetPointerTypeFn = BOOL (WINAPI *) (UINT32, UINT32 *);
  struct WinPointerInfoMinimal {
    UINT32 pointerType;
    UINT32 pointerId;
    UINT32 frameId;
    UINT32 pointerFlags;
    HANDLE sourceDevice;
    HWND hwndTarget;
    POINT ptPixelLocation;
    POINT ptHimetricLocation;
    POINT ptPixelLocationRaw;
    POINT ptHimetricLocationRaw;
    DWORD dwTime;
    UINT32 historyCount;
    INT32 InputData;
    DWORD dwKeyStates;
    UINT64 PerformanceCount;
    INT32 ButtonChangeType;
  };
  using GetPointerInfoFn = BOOL (WINAPI *) (UINT32, WinPointerInfoMinimal *);
  static GetPointerTypeFn s_get_type = reinterpret_cast<GetPointerTypeFn> (
      reinterpret_cast<void *> (
          GetProcAddress (GetModuleHandleW (L"user32.dll"), "GetPointerType")));
  static GetPointerInfoFn s_get_info = reinterpret_cast<GetPointerInfoFn> (
      reinterpret_cast<void *> (
          GetProcAddress (GetModuleHandleW (L"user32.dll"), "GetPointerInfo")));
  const UINT32 pid = static_cast<UINT32> (LOWORD (wParam));
  if (s_get_type != nullptr) {
    UINT32 ptype = 0;
    if (s_get_type (pid, &ptype) && ptype != kPtTouch)
      return false;
  }
  if (out_id != nullptr)
    *out_id = pid;
  if (s_get_info != nullptr) {
    WinPointerInfoMinimal info{};
    if (s_get_info (pid, &info)) {
      if (info.pointerType != kPtTouch)
        return false;
      if (out_pt != nullptr)
        *out_pt = info.ptPixelLocation;
      if (out_in_contact != nullptr)
        *out_in_contact = (info.pointerFlags & kPointerFlagInContact) != 0;
      return true;
    }
  }
  // Fallback for WM_POINTERUP / WM_POINTERCAPTURECHANGED where Windows may
  // already have retired the pointer handle: lParam carries screen coordinates.
  if (out_pt != nullptr) {
    out_pt->x = static_cast<int> (static_cast<short> (LOWORD (lParam)));
    out_pt->y = static_cast<int> (static_cast<short> (HIWORD (lParam)));
  }
  return true;
}

static bool
handle_overview_win32_touch_pointer (OverviewView *v,
                                     HWND hwnd,
                                     UINT msg,
                                     WPARAM wParam,
                                     LPARAM lParam)
{
  (void)hwnd;
  static constexpr UINT kWmPointerUpdate = 0x0245u;
  static constexpr UINT kWmPointerDown = 0x0246u;
  static constexpr UINT kWmPointerUp = 0x0247u;
  static constexpr UINT kWmPointerCaptureChanged = 0x024Cu;
  static constexpr UINT32 kPtTouch = 2u;
  static constexpr UINT32 kPointerFlagInContact = 0x00000004u;

  if (v == nullptr || !get_config ().touch_gestures_enabled || !v->m_placed ||
      v->m_target_state == ControlsState::HIDDEN || v->m_search_mode ||
      v->m_folder_dialog_open) {
    return false;
  }

  POINT scr_pt{};
  UINT32 pid = 0;
  bool in_contact = false;
  if (!query_touch_pointer_screen_pt (wParam, lParam, &scr_pt, &pid,
                                      &in_contact)) {
    return false;
  }
  if (msg == kWmPointerDown || in_contact)
    g_last_touch_input_us = g_get_monotonic_time ();

  // Query all simultaneous PT_TOUCH contacts in this pointer frame via
  // GetPointerFrameInfo (Win8+, official multi-touch frame API used by
  // Chromium / SDL3 / Qt). Even if Finger 1 lost capture to DefWindowProcW,
  // the hardware frame still reports all currently touching fingers together.
  struct WinPointerInfoMinimal {
    UINT32 pointerType;
    UINT32 pointerId;
    UINT32 frameId;
    UINT32 pointerFlags;
    HANDLE sourceDevice;
    HWND hwndTarget;
    POINT ptPixelLocation;
    POINT ptHimetricLocation;
    POINT ptPixelLocationRaw;
    POINT ptHimetricLocationRaw;
    DWORD dwTime;
    UINT32 historyCount;
    INT32 InputData;
    DWORD dwKeyStates;
    UINT64 PerformanceCount;
    INT32 ButtonChangeType;
  };
  using GetPointerFrameInfoFn =
      BOOL (WINAPI *) (UINT32, UINT32 *, WinPointerInfoMinimal *);
  using SkipPointerFrameMessagesFn = BOOL (WINAPI *) (UINT32);
  static GetPointerFrameInfoFn s_get_frame =
      reinterpret_cast<GetPointerFrameInfoFn> (reinterpret_cast<void *> (
          GetProcAddress (GetModuleHandleW (L"user32.dll"),
                          "GetPointerFrameInfo")));
  static SkipPointerFrameMessagesFn s_skip_frame =
      reinterpret_cast<SkipPointerFrameMessagesFn> (reinterpret_cast<void *> (
          GetProcAddress (GetModuleHandleW (L"user32.dll"),
                          "SkipPointerFrameMessages")));

  auto count_active = [&] () -> int {
    int n = 0;
    for (const auto &c : v->m_touch_contacts) {
      if (c.active)
        ++n;
    }
    return n;
  };
  auto find_contact = [&] (UINT32 id) -> OverviewView::TouchContact * {
    for (auto &c : v->m_touch_contacts) {
      if ((c.active || c.seen_in_gesture) && c.id == id)
        return &c;
    }
    return nullptr;
  };
  auto clear_contacts = [&] () {
    for (auto &c : v->m_touch_contacts)
      c = {};
    v->m_touch_max_fingers = 0;
    v->m_touch_swallowed = false;
    v->m_touch_multi_dispatched = false;
    v->m_touch_started_on_interactive = false;
    v->m_touch_start_us = 0;
    v->m_wmptr_swipe_axis.reset ();
    v->m_wmptr_swipe_active = false;
    v->m_wmptr_swipe_rejected = false;
    v->m_wmptr_swipe_is_peek = false;
    v->m_wmptr_swipe_ori = SwipeOrientation::None;
    v->m_wmptr_swipe_has_last = false;
    v->m_wmptr_swipe_last_cnt = 0;
  };
  auto compute_active_centroid = [&] (double *out_x, double *out_y) -> int {
    double sx = 0.0, sy = 0.0;
    int cnt = 0;
    for (const auto &c : v->m_touch_contacts) {
      if (c.active) {
        sx += static_cast<double> (c.cur_pt.x);
        sy += static_cast<double> (c.cur_pt.y);
        ++cnt;
      }
    }
    if (cnt > 0) {
      *out_x = sx / static_cast<double> (cnt);
      *out_y = sy / static_cast<double> (cnt);
    }
    return cnt;
  };
  auto feed_wmptr_continuous_swipe = [&] (gint64 now_t_us) {
    if (v->m_swipe_from_hid || now_t_us < v->m_hid_touch_active_until_us)
      return;
    if (v->m_touch_max_fingers >= 3 && !v->m_touch_multi_dispatched &&
        v->m_wmptr_swipe_rejected) {
      v->m_wmptr_swipe_rejected = false;
      v->m_wmptr_swipe_axis.reset ();
    }
    const double now_ms = static_cast<double> (now_t_us) / 1000.0;
    double cx = 0.0, cy = 0.0;
    const int act_cnt = compute_active_centroid (&cx, &cy);
    if (v->m_wmptr_swipe_active) {
      if (act_cnt >= 2 && v->m_wmptr_swipe_has_last &&
          act_cnt == v->m_wmptr_swipe_last_cnt) {
        const double step_x = cx - v->m_wmptr_swipe_last_x;
        const double step_y = cy - v->m_wmptr_swipe_last_y;
        if (v->m_wmptr_swipe_is_peek)
          v->update_peek_swipe (step_y, now_ms);
        else if (v->m_wmptr_swipe_ori == SwipeOrientation::Horizontal)
          v->update_horizontal_swipe (-step_x, now_ms);
        else
          v->update_vertical_swipe (-step_y, now_ms);
      }
      if (act_cnt >= 1) {
        v->m_wmptr_swipe_last_x = cx;
        v->m_wmptr_swipe_last_y = cy;
        v->m_wmptr_swipe_last_cnt = act_cnt;
        v->m_wmptr_swipe_has_last = true;
      }
      return;
    }
    if (!v->m_wmptr_swipe_rejected && act_cnt >= 2) {
      if (v->m_wmptr_swipe_has_last && act_cnt == v->m_wmptr_swipe_last_cnt) {
        const double step_x = cx - v->m_wmptr_swipe_last_x;
        const double step_y = cy - v->m_wmptr_swipe_last_y;
        const SwipeOrientation locked = v->m_wmptr_swipe_axis.feed (
            step_x, step_y, swipe_const::kDragThresholdTouchPx);
        if (locked == SwipeOrientation::Horizontal &&
            (v->m_touch_max_fingers >= 3 ||
             std::fabs (v->m_wmptr_swipe_axis.cumulative_x ()) >=
                 std::fabs (v->m_wmptr_swipe_axis.cumulative_y ()) * 1.25)) {
          const bool for_grid =
              (v->m_touch_max_fingers == 2 && v->m_app_grid_mode);
          const int win_scale =
              v->m_window != nullptr
                  ? std::max (gtk_widget_get_scale_factor (v->m_window), 1)
                  : 1;
          const double dist_w =
              for_grid
                  ? std::max (static_cast<double> (v->m_grid_w * win_scale) * 0.65, 220.0)
                  : std::max (static_cast<double> (v->m_ws_box.right - v->m_ws_box.left) * 0.65, 220.0);
          if (v->begin_horizontal_swipe (
                  false, dist_w, -v->m_wmptr_swipe_axis.cumulative_x (),
                  now_ms, for_grid)) {
            v->m_wmptr_swipe_active = true;
            v->m_wmptr_swipe_is_peek = false;
            v->m_wmptr_swipe_ori = SwipeOrientation::Horizontal;
            v->m_touch_multi_dispatched = true;
          }
        } else if (locked == SwipeOrientation::Vertical) {
          if (v->m_touch_max_fingers >= 3) {
            const double dist_h =
                std::max (static_cast<double> (v->m_monitor_h) * 0.34, 220.0);
            if (v->begin_vertical_swipe (
                    false, dist_h, -v->m_wmptr_swipe_axis.cumulative_y (),
                    now_ms, false)) {
              v->m_wmptr_swipe_active = true;
              v->m_wmptr_swipe_is_peek = false;
              v->m_wmptr_swipe_ori = SwipeOrientation::Vertical;
              v->m_touch_multi_dispatched = true;
            }
          } else {
            v->m_wmptr_swipe_rejected = true;
          }
        }
      }
      v->m_wmptr_swipe_last_x = cx;
      v->m_wmptr_swipe_last_y = cy;
      v->m_wmptr_swipe_last_cnt = act_cnt;
      v->m_wmptr_swipe_has_last = true;
    }
  };
  auto compute_centroid = [&] (double *out_dx, double *out_dy) -> int {
    double sdx = 0.0, sdy = 0.0;
    int cnt = 0;
    for (const auto &c : v->m_touch_contacts) {
      if (c.seen_in_gesture) {
        sdx += static_cast<double> (c.cur_pt.x - c.start_pt.x);
        sdy += static_cast<double> (c.cur_pt.y - c.start_pt.y);
        ++cnt;
      }
    }
    if (cnt > 0) {
      *out_dx = sdx / static_cast<double> (cnt);
      *out_dy = sdy / static_cast<double> (cnt);
    }
    return cnt;
  };

  const int scale =
      v->m_window != nullptr
          ? std::max (gtk_widget_get_scale_factor (v->m_window), 1)
          : 1;
  const gint64 now_us = g_get_monotonic_time ();
  auto prune_stale_contacts = [&] () {
    for (auto &c : v->m_touch_contacts) {
      if (c.active && c.last_us > 0 && (now_us - c.last_us) > 3000000)
        c = {};
    }
  };
  auto alloc_contact = [&] () -> OverviewView::TouchContact * {
    for (auto &c : v->m_touch_contacts) {
      if (!c.active && !c.seen_in_gesture)
        return &c;
    }
    for (auto &c : v->m_touch_contacts) {
      if (!c.active)
        return &c;
    }
    return nullptr;
  };

  // Ingest all simultaneous PT_TOUCH contacts from GetPointerFrameInfo whenever
  // available on WM_POINTERDOWN / WM_POINTERUPDATE.
  if ((msg == kWmPointerDown || msg == kWmPointerUpdate) &&
      s_get_frame != nullptr) {
    UINT32 frame_cnt = 0;
    if (s_get_frame (pid, &frame_cnt, nullptr) && frame_cnt >= 2 &&
        frame_cnt <= 16) {
      WinPointerInfoMinimal frame_buf[16]{};
      if (s_get_frame (pid, &frame_cnt, frame_buf)) {
        int touch_in_contact = 0;
        for (UINT32 i = 0; i < frame_cnt; ++i) {
          if (frame_buf[i].pointerType == kPtTouch &&
              (frame_buf[i].pointerFlags & kPointerFlagInContact) != 0) {
            ++touch_in_contact;
          }
        }
        if (touch_in_contact >= 2) {
          prune_stale_contacts ();
          if (v->m_touch_start_us == 0)
            v->m_touch_start_us = now_us;
          for (UINT32 i = 0; i < frame_cnt; ++i) {
            const auto &fi = frame_buf[i];
            if (fi.pointerType != kPtTouch)
              continue;
            const bool contact_on =
                (fi.pointerFlags & kPointerFlagInContact) != 0;
            OverviewView::TouchContact *slot = find_contact (fi.pointerId);
            if (slot == nullptr && contact_on) {
              slot = alloc_contact ();
              if (slot != nullptr) {
                slot->id = fi.pointerId;
                slot->start_pt = fi.ptPixelLocation;
                slot->seen_in_gesture = true;
              }
            }
            if (slot != nullptr) {
              slot->cur_pt = fi.ptPixelLocation;
              slot->last_us = now_us;
              slot->active = contact_on;
              slot->seen_in_gesture = true;
            }
          }
          if (touch_in_contact > v->m_touch_max_fingers)
            v->m_touch_max_fingers = touch_in_contact;
          v->enter_multi_touch_lock (now_us);
          if (now_us >= v->m_hid_touch_active_until_us && !v->m_swipe_from_hid) {
            if (v->m_touch_max_fingers == 2 && !v->m_app_grid_mode &&
                !v->m_touch_multi_dispatched && !v->m_wmptr_swipe_active) {
              double avg_dx = 0.0, avg_dy = 0.0;
              double cx = 0.0, cy = 0.0;
              const int act_cnt = compute_active_centroid (&cx, &cy);
              if (compute_centroid (&avg_dx, &avg_dy) >= 2 && act_cnt >= 2) {
                const double thresh_v = 18.0 * static_cast<double> (scale);
                if (std::fabs (avg_dy) >= thresh_v &&
                    std::fabs (avg_dy) > std::fabs (avg_dx) * 1.20) {
                  const int step = (avg_dy < 0.0) ? 1 : -1;
                  const double now_ms = static_cast<double> (now_us) / 1000.0;
                  if (v->begin_peek_swipe (step, std::fabs (avg_dy), now_ms)) {
                    v->m_wmptr_swipe_active = true;
                    v->m_wmptr_swipe_is_peek = true;
                    v->m_wmptr_swipe_ori = SwipeOrientation::Vertical;
                    v->m_wmptr_swipe_last_x = cx;
                    v->m_wmptr_swipe_last_y = cy;
                    v->m_wmptr_swipe_last_cnt = act_cnt;
                    v->m_wmptr_swipe_has_last = true;
                    v->m_touch_multi_dispatched = true;
                  }
                }
              }
            }
            if (!v->m_touch_multi_dispatched || v->m_wmptr_swipe_active)
              feed_wmptr_continuous_swipe (now_us);
          }
          if (s_skip_frame != nullptr)
            s_skip_frame (pid);
          return true;
        }
      }
    }
  }

  // Swallow all WM_POINTER* frames while synthetic mouse drag (driven from Raw
  // HID) is active so DefWindowProcW never emits WM_CAPTURECHANGED /
  // GDK_GRAB_BROKEN and WinPointer never overwrites the synthetic drag cursor!
  if (v->m_wmptr_synth_drag) {
    if (!v->m_wmptr_synth_from_hid) {
      if (msg == kWmPointerUpdate)
        v->update_touch_long_press_at (scr_pt, pid, false);
      else if (msg == kWmPointerUp || msg == kWmPointerCaptureChanged)
        v->end_touch_long_press (now_us, pid);
    }
    if (s_skip_frame != nullptr)
      s_skip_frame (pid);
    return true;
  }

  // Swallow all Win32 WM_POINTER* packets at the HWND level while an active
  // Raw HID 1-finger or multi-finger follow-finger swipe is running so GTK4's
  // Dash / hover / GtkGestureDrag controllers never wake up and queue 120Hz
  // full-screen CPU Cairo repaints during bottom-edge or multi-finger swipes.
  // Keep non-HID GTK 1-finger swipes (touch_capture_cb) untouched.
  if (v->m_swipe_from_hid || now_us < v->m_hid_touch_active_until_us) {
    if (s_skip_frame != nullptr)
      s_skip_frame (pid);
    return true;
  }

  // Win32 WM_POINTER* handles ONLY multi-finger (>= 2) gestures so 1-finger
  // window drags (GtkGestureDrag) and 1-finger workspace/App Grid swipes
  // (touch_capture_cb) never lose WM_POINTERUP/GDK_TOUCH_END or fight thresholds.
  // For a stationary 1-finger hold, we ALSO arm the shared kLongPressMenuDelayMs
  // timer (coordinated with Raw HID) so the context menu ALWAYS opens while the
  // finger is still held down.
  if (msg == kWmPointerDown) {
    prune_stale_contacts ();
    const int prev_active = count_active ();
    if (prev_active == 0 &&
        (v->m_touch_start_us == 0 || (now_us - v->m_touch_start_us) > 350000)) {
      clear_contacts ();
    }
    OverviewView::TouchContact *slot = find_contact (pid);
    if (slot == nullptr)
      slot = alloc_contact ();
    if (slot != nullptr) {
      slot->id = pid;
      slot->start_pt = scr_pt;
      slot->cur_pt = scr_pt;
      slot->last_us = now_us;
      slot->active = true;
      slot->seen_in_gesture = true;
    }
    const int cur_active = count_active ();
    if (cur_active > v->m_touch_max_fingers)
      v->m_touch_max_fingers = cur_active;

    if (prev_active == 0 && v->m_touch_start_us == 0) {
      v->m_touch_start_us = now_us;
      v->m_touch_swallowed = false;
      v->m_touch_multi_dispatched = false;
      v->m_touch_started_on_interactive = false;
    }
    if (v->m_touch_max_fingers >= 2) {
      v->cancel_touch_long_press ();
      v->enter_multi_touch_lock (now_us);
      return true;
    }
    if (prev_active == 0 && cur_active == 1 && !v->m_search_mode &&
        !v->m_folder_dialog_open) {
      v->start_touch_long_press_at (scr_pt, pid);
    } else if (prev_active == 0) {
      v->m_wmptr_lp_up_us = 0;
      v->m_wmptr_lp_menu_opened = false;
    }
    return false;
  }

  if (msg == kWmPointerUpdate) {
    v->update_touch_long_press_at (scr_pt, pid, false);
    OverviewView::TouchContact *slot = find_contact (pid);
    if (slot == nullptr && in_contact) {
      prune_stale_contacts ();
      const int prev_active = count_active ();
      if (prev_active == 0)
        clear_contacts ();
      slot = alloc_contact ();
      if (slot != nullptr) {
        slot->id = pid;
        slot->start_pt = scr_pt;
        slot->cur_pt = scr_pt;
        slot->last_us = now_us;
        slot->active = true;
        slot->seen_in_gesture = true;
        if (prev_active == 0)
          v->m_touch_start_us = now_us;
        const int cur_active = count_active ();
        if (cur_active > v->m_touch_max_fingers)
          v->m_touch_max_fingers = cur_active;
        if (v->m_touch_max_fingers >= 2)
          v->enter_multi_touch_lock (now_us);
      }
    }
    if (slot == nullptr)
      return v->m_touch_swallowed;
    slot->cur_pt = scr_pt;
    slot->last_us = now_us;
    if (v->m_touch_swallowed || v->m_touch_max_fingers >= 2) {
      v->m_touch_multi_lock_until_us = now_us + 750000;
      if (now_us >= v->m_hid_touch_active_until_us && !v->m_swipe_from_hid) {
        if (v->m_touch_max_fingers == 2 && !v->m_app_grid_mode &&
            !v->m_touch_multi_dispatched && !v->m_wmptr_swipe_active) {
          double avg_dx = 0.0, avg_dy = 0.0;
          double cx = 0.0, cy = 0.0;
          const int act_cnt = compute_active_centroid (&cx, &cy);
          if (compute_centroid (&avg_dx, &avg_dy) >= 2 && act_cnt >= 2) {
            const double thresh_v = 18.0 * static_cast<double> (scale);
            if (std::fabs (avg_dy) >= thresh_v &&
                std::fabs (avg_dy) > std::fabs (avg_dx) * 1.20) {
              const int step = (avg_dy < 0.0) ? 1 : -1;
              const double now_ms = static_cast<double> (now_us) / 1000.0;
              if (v->begin_peek_swipe (step, std::fabs (avg_dy), now_ms)) {
                v->m_wmptr_swipe_active = true;
                v->m_wmptr_swipe_is_peek = true;
                v->m_wmptr_swipe_ori = SwipeOrientation::Vertical;
                v->m_wmptr_swipe_last_x = cx;
                v->m_wmptr_swipe_last_y = cy;
                v->m_wmptr_swipe_last_cnt = act_cnt;
                v->m_wmptr_swipe_has_last = true;
                v->m_touch_multi_dispatched = true;
              }
            }
          }
        }
        if (!v->m_touch_multi_dispatched || v->m_wmptr_swipe_active)
          feed_wmptr_continuous_swipe (now_us);
      }
      return true;
    }
    return false;
  }

  if (msg == kWmPointerUp || msg == kWmPointerCaptureChanged) {
    // Only end long-press on actual finger lift (WM_POINTERUP), never on
    // WM_POINTERCAPTURECHANGED which Windows can emit while the finger is
    // still held down if system touch capture shifts.
    if (msg == kWmPointerUp)
      v->end_touch_long_press (now_us, pid);
    OverviewView::TouchContact *slot = find_contact (pid);
    if (slot != nullptr && msg == kWmPointerUp) {
      slot->cur_pt = scr_pt;
      slot->last_us = now_us;
    }

    double avg_dx = 0.0, avg_dy = 0.0;
    const int samples = compute_centroid (&avg_dx, &avg_dy);
    const bool was_swallowed = v->m_touch_swallowed;
    const bool already_dispatched = v->m_touch_multi_dispatched;
    const bool was_wmptr_swipe = v->m_wmptr_swipe_active;
    const bool was_wmptr_peek = v->m_wmptr_swipe_is_peek;
    const SwipeOrientation wmptr_ori = v->m_wmptr_swipe_ori;
    const int max_fingers = v->m_touch_max_fingers;
    const gint64 start_us = v->m_touch_start_us;

    if (slot != nullptr)
      slot->active = false;

    const int remaining = count_active ();
    if (remaining > 0) {
      if (max_fingers >= 2)
        v->m_touch_multi_lock_until_us = now_us + 750000;
      if (was_wmptr_swipe && remaining < 2) {
        const double now_ms = static_cast<double> (now_us) / 1000.0;
        v->m_wmptr_swipe_active = false;
        v->m_wmptr_swipe_is_peek = false;
        if (was_wmptr_peek)
          v->end_peek_swipe (now_ms, false);
        else if (wmptr_ori == SwipeOrientation::Horizontal)
          v->end_horizontal_swipe (now_ms, false);
        else
          v->end_vertical_swipe (now_ms, false);
        v->m_last_touch_swipe_us = now_us;
      }
      return was_swallowed;
    }

    // On WM_POINTERCAPTURECHANGED for a 1-finger contact, do NOT immediately
    // wipe seen_in_gesture if DefWindowProcW just promoted Finger 1 before
    // Finger 2 arrived; keep the brief window until a real lift or timeout.
    if (msg == kWmPointerCaptureChanged && max_fingers < 2)
      return false;

    clear_contacts ();

    if (was_wmptr_swipe) {
      const double now_ms = static_cast<double> (now_us) / 1000.0;
      v->m_touch_multi_lock_until_us = now_us + 160000;
      if (was_wmptr_peek)
        v->end_peek_swipe (now_ms, false);
      else if (wmptr_ori == SwipeOrientation::Horizontal)
        v->end_horizontal_swipe (now_ms, false);
      else
        v->end_vertical_swipe (now_ms, false);
      v->m_last_touch_swipe_us = now_us;
      return true;
    }

    if (max_fingers >= 2) {
      v->m_touch_multi_lock_until_us = now_us + 160000;
      if (!already_dispatched && samples > 0 && start_us > 0 &&
          (now_us - start_us) <= 1800000) {
        const auto action = resolve_overview_two_finger_swipe (
            avg_dx, avg_dy, scale, v->m_app_grid_mode);
        if (action != OverviewTouchSwipeAction::None) {
          const bool handled =
              v->dispatch_overview_touch_action (action, now_us);
          g_print ("[ov-touch] ptr 2-finger end act=%d handled=%d dx=%.0f dy=%.0f\n",
                   static_cast<int> (action), handled ? 1 : 0, avg_dx, avg_dy);
        }
      }
      return true;
    }
    return false;
  }
  return false;
}

// --- Win32 Raw Input HID Digitizer (WM_INPUT, UsagePage 0x0D / Usage 0x04) --
// Direct hardware multi-touch path (GestureSign / Windows Precision Touch
// pattern): reads raw HID multi-touch frames directly from the touchscreen
// digitizer via dynamically loaded hid.dll (zero static DLL import), completely
// immune to DefWindowProcW / GTK4 winpointer mouse promotion or capture theft.
namespace {

struct HidDynamicApi {
  using GetCapsFn = NTSTATUS (NTAPI *) (PHIDP_PREPARSED_DATA, PHIDP_CAPS);
  using GetValueCapsFn = NTSTATUS (NTAPI *) (HIDP_REPORT_TYPE,
                                             PHIDP_VALUE_CAPS, PUSHORT,
                                             PHIDP_PREPARSED_DATA);
  using GetButtonCapsFn = NTSTATUS (NTAPI *) (HIDP_REPORT_TYPE,
                                              PHIDP_BUTTON_CAPS, PUSHORT,
                                              PHIDP_PREPARSED_DATA);
  using GetUsageValueFn = NTSTATUS (NTAPI *) (HIDP_REPORT_TYPE, USAGE, USHORT,
                                              USAGE, PULONG,
                                              PHIDP_PREPARSED_DATA, PCHAR,
                                              ULONG);
  using GetUsagesFn = NTSTATUS (NTAPI *) (HIDP_REPORT_TYPE, USAGE, USHORT,
                                          PUSAGE, PULONG, PHIDP_PREPARSED_DATA,
                                          PCHAR, ULONG);
  bool initialized = false;
  bool available = false;
  HMODULE mod = nullptr;
  GetCapsFn get_caps = nullptr;
  GetValueCapsFn get_val_caps = nullptr;
  GetButtonCapsFn get_btn_caps = nullptr;
  GetUsageValueFn get_usage_val = nullptr;
  GetUsagesFn get_usages = nullptr;

  bool ensure ()
  {
    if (initialized)
      return available;
    initialized = true;
    mod = LoadLibraryW (L"hid.dll");
    if (mod == nullptr)
      return false;
    get_caps = reinterpret_cast<GetCapsFn> (
        reinterpret_cast<void *> (GetProcAddress (mod, "HidP_GetCaps")));
    get_val_caps = reinterpret_cast<GetValueCapsFn> (
        reinterpret_cast<void *> (GetProcAddress (mod, "HidP_GetValueCaps")));
    get_btn_caps = reinterpret_cast<GetButtonCapsFn> (
        reinterpret_cast<void *> (GetProcAddress (mod, "HidP_GetButtonCaps")));
    get_usage_val = reinterpret_cast<GetUsageValueFn> (
        reinterpret_cast<void *> (GetProcAddress (mod, "HidP_GetUsageValue")));
    get_usages = reinterpret_cast<GetUsagesFn> (
        reinterpret_cast<void *> (GetProcAddress (mod, "HidP_GetUsages")));
    available = (get_caps != nullptr && get_val_caps != nullptr &&
                 get_btn_caps != nullptr && get_usage_val != nullptr &&
                 get_usages != nullptr);
    return available;
  }
};

struct RawHidFingerSlotDesc {
  USHORT link = 0;
  bool has_tip = false;
  bool has_contact_id = false;
  bool has_x = false;
  bool has_y = false;
  LONG x_min = 0;
  LONG x_max = 32767;
  LONG y_min = 0;
  LONG y_max = 32767;
};

struct RawHidTouchDevice {
  HANDLE dev_handle = nullptr;
  bool valid = false;
  std::vector<BYTE> preparsed;
  bool has_contact_count = false;
  USHORT contact_count_link = 0;
  std::vector<RawHidFingerSlotDesc> slots;
  HMONITOR monitor = nullptr;
  RECT mon_rect{0, 0, 1920, 1080};
  DWORD display_orientation = DMDO_DEFAULT;
  gint64 last_orient_check_us = 0;
  // Hybrid multi-report accumulation state:
  int expected_in_frame = 0;
  int seen_in_frame = 0;
  std::vector<RawTouchSample> pending_frame;
  RawTouchFrameTracker tracker;
  // 1:1 continuous SwipeTracker session state (#59):
  SwipeAxisLock swipe_axis;
  bool swipe_active = false;
  bool swipe_rejected = false;
  SwipeOrientation swipe_ori = SwipeOrientation::None;
  bool swipe_for_app_grid = false;
  bool swipe_is_peek = false;
  bool swipe_invert_y = false;
  bool swipe_has_last = false;
  double swipe_last_dx = 0.0;
  double swipe_last_dy = 0.0;
  int swipe_last_cnt = 0;
  int swipe_min_fingers = 1;
  // Brief touch-dropout grace state (prevents 8-35ms capacitive packet drops
  // from prematurely snapping back active workspace/peek/overview swipes).
  gint64 swipe_dropout_since_us = 0;
  double swipe_dropout_end_ms = 0.0;
  guint swipe_dropout_timer = 0;

  void cancel_dropout_timer ()
  {
    if (swipe_dropout_timer != 0) {
      g_source_remove (swipe_dropout_timer);
      swipe_dropout_timer = 0;
    }
    swipe_dropout_since_us = 0;
    swipe_dropout_end_ms = 0.0;
  }

  void reset_swipe ()
  {
    cancel_dropout_timer ();
    swipe_axis.reset ();
    swipe_active = false;
    swipe_rejected = false;
    swipe_ori = SwipeOrientation::None;
    swipe_for_app_grid = false;
    swipe_is_peek = false;
    swipe_invert_y = false;
    swipe_has_last = false;
    swipe_last_dx = 0.0;
    swipe_last_dy = 0.0;
    swipe_last_cnt = 0;
    swipe_min_fingers = 1;
  }
};

HidDynamicApi g_hid_api;
HWND g_raw_touch_hwnd = nullptr;
HWND g_global_touch_ctrl_hwnd = nullptr;
bool g_global_touch_enabled = true;
gint64 g_last_desktop_touch_gesture_us = 0;
std::unordered_map<HANDLE, RawHidTouchDevice> g_raw_hid_devs;

DWORD
query_monitor_display_orientation (HMONITOR mon, RECT *out_rect)
{
  if (mon == nullptr)
    return DMDO_DEFAULT;
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof (mi);
  if (!GetMonitorInfoW (mon, &mi))
    return DMDO_DEFAULT;
  if (out_rect != nullptr)
    *out_rect = mi.rcMonitor;
  DEVMODEW dm{};
  dm.dmSize = sizeof (dm);
  if (EnumDisplaySettingsW (mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
    return dm.dmDisplayOrientation;
  return DMDO_DEFAULT;
}

HMONITOR
resolve_touch_device_monitor (HANDLE h_dev, RECT *out_rect)
{
  struct WinPointerDeviceInfoMinimal {
    DWORD displayOrientation;
    HANDLE device;
    INT32 pointerDeviceType;
    HMONITOR monitor;
    ULONG startingCursorId;
    USHORT maxActiveContacts;
    WCHAR productString[520];
  };
  using GetPointerDevicesFn =
      BOOL (WINAPI *) (UINT32 *, WinPointerDeviceInfoMinimal *);
  static GetPointerDevicesFn s_get_pdevs =
      reinterpret_cast<GetPointerDevicesFn> (reinterpret_cast<void *> (
          GetProcAddress (GetModuleHandleW (L"user32.dll"),
                          "GetPointerDevices")));
  HMONITOR best_mon = nullptr;
  if (s_get_pdevs != nullptr) {
    UINT32 cnt = 0;
    if (s_get_pdevs (&cnt, nullptr) && cnt > 0 && cnt <= 32) {
      std::vector<WinPointerDeviceInfoMinimal> devs (cnt);
      if (s_get_pdevs (&cnt, devs.data ())) {
        for (UINT32 i = 0; i < cnt; ++i) {
          if (devs[i].pointerDeviceType != 3 /* POINTER_DEVICE_TYPE_TOUCH */)
            continue;
          if (devs[i].device == h_dev && devs[i].monitor != nullptr) {
            best_mon = devs[i].monitor;
            break;
          }
          if (best_mon == nullptr && devs[i].monitor != nullptr)
            best_mon = devs[i].monitor;
        }
      }
    }
  }
  if (best_mon == nullptr) {
    POINT pt{};
    if (GetCursorPos (&pt))
      best_mon = MonitorFromPoint (pt, MONITOR_DEFAULTTOPRIMARY);
  }
  if (best_mon == nullptr)
    best_mon = MonitorFromPoint (POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  if (best_mon != nullptr && out_rect != nullptr) {
    MONITORINFO mi{};
    mi.cbSize = sizeof (mi);
    if (GetMonitorInfoW (best_mon, &mi))
      *out_rect = mi.rcMonitor;
  }
  return best_mon;
}

RawHidTouchDevice *
get_or_init_raw_hid_touch_device (HANDLE h_dev)
{
  auto it = g_raw_hid_devs.find (h_dev);
  if (it != g_raw_hid_devs.end ())
    return it->second.valid ? &it->second : nullptr;

  RawHidTouchDevice &dev = g_raw_hid_devs[h_dev];
  dev.dev_handle = h_dev;
  dev.valid = false;
  if (!g_hid_api.ensure ())
    return nullptr;

  RID_DEVICE_INFO info{};
  info.cbSize = sizeof (info);
  UINT info_sz = sizeof (info);
  if (GetRawInputDeviceInfoW (h_dev, RIDI_DEVICEINFO, &info, &info_sz) ==
          static_cast<UINT> (-1) ||
      info.dwType != RIM_TYPEHID || info.hid.usUsagePage != 0x000Du ||
      info.hid.usUsage != 0x0004u) {
    return nullptr;
  }

  UINT pp_sz = 0;
  if (GetRawInputDeviceInfoW (h_dev, RIDI_PREPARSEDDATA, nullptr, &pp_sz) != 0 ||
      pp_sz == 0 || pp_sz > 262144) {
    return nullptr;
  }
  dev.preparsed.resize (pp_sz);
  if (GetRawInputDeviceInfoW (h_dev, RIDI_PREPARSEDDATA, dev.preparsed.data (),
                              &pp_sz) == static_cast<UINT> (-1)) {
    return nullptr;
  }

  auto *pp = reinterpret_cast<PHIDP_PREPARSED_DATA> (dev.preparsed.data ());
  HIDP_CAPS caps{};
  if (g_hid_api.get_caps (pp, &caps) != HIDP_STATUS_SUCCESS)
    return nullptr;

  std::unordered_map<USHORT, RawHidFingerSlotDesc> slot_map;

  if (caps.NumberInputValueCaps > 0) {
    USHORT vlen = caps.NumberInputValueCaps;
    std::vector<HIDP_VALUE_CAPS> vcaps (vlen);
    if (g_hid_api.get_val_caps (HidP_Input, vcaps.data (), &vlen, pp) ==
        HIDP_STATUS_SUCCESS) {
      for (USHORT i = 0; i < vlen; ++i) {
        const auto &vc = vcaps[i];
        if (vc.IsRange)
          continue;
        const USAGE u = vc.NotRange.Usage;
        if (vc.UsagePage == 0x000Du && u == 0x0054u /* Contact Count */) {
          dev.has_contact_count = true;
          dev.contact_count_link = vc.LinkCollection;
          continue;
        }
        if (vc.LinkCollection == 0)
          continue;
        auto &sl = slot_map[vc.LinkCollection];
        sl.link = vc.LinkCollection;
        LONG lmin = vc.LogicalMin;
        LONG lmax = vc.LogicalMax;
        if (lmax <= lmin) {
          lmin = 0;
          lmax = (vc.BitSize > 0 && vc.BitSize < 31)
                     ? ((1L << vc.BitSize) - 1L)
                     : 32767L;
        }
        if (vc.UsagePage == 0x0001u && u == 0x0030u /* X */) {
          sl.has_x = true;
          sl.x_min = lmin;
          sl.x_max = lmax;
        } else if (vc.UsagePage == 0x0001u && u == 0x0031u /* Y */) {
          sl.has_y = true;
          sl.y_min = lmin;
          sl.y_max = lmax;
        } else if (vc.UsagePage == 0x000Du && u == 0x0051u /* Contact ID */) {
          sl.has_contact_id = true;
        }
      }
    }
  }

  if (caps.NumberInputButtonCaps > 0) {
    USHORT blen = caps.NumberInputButtonCaps;
    std::vector<HIDP_BUTTON_CAPS> bcaps (blen);
    if (g_hid_api.get_btn_caps (HidP_Input, bcaps.data (), &blen, pp) ==
        HIDP_STATUS_SUCCESS) {
      for (USHORT i = 0; i < blen; ++i) {
        const auto &bc = bcaps[i];
        if (bc.UsagePage != 0x000Du || bc.LinkCollection == 0)
          continue;
        const bool is_tip =
            bc.IsRange ? (bc.Range.UsageMin <= 0x0042u &&
                          bc.Range.UsageMax >= 0x0042u)
                       : (bc.NotRange.Usage == 0x0042u);
        if (is_tip) {
          auto &sl = slot_map[bc.LinkCollection];
          sl.link = bc.LinkCollection;
          sl.has_tip = true;
        }
      }
    }
  }

  for (const auto &kv : slot_map) {
    if (kv.second.has_x && kv.second.has_y)
      dev.slots.push_back (kv.second);
  }
  std::sort (dev.slots.begin (), dev.slots.end (),
             [] (const RawHidFingerSlotDesc &a, const RawHidFingerSlotDesc &b) {
               return a.link < b.link;
             });

  if (dev.slots.empty ())
    return nullptr;

  dev.monitor = resolve_touch_device_monitor (h_dev, &dev.mon_rect);
  dev.display_orientation =
      query_monitor_display_orientation (dev.monitor, &dev.mon_rect);
  dev.last_orient_check_us = g_get_monotonic_time ();
  dev.valid = true;
  g_print ("[ov-touch] raw-hid device ready slots=%zu contact_cnt=%d "
           "mon=%p rect=(%ld,%ld,%ld,%ld) orient=%lu\n",
           dev.slots.size (), dev.has_contact_count ? 1 : 0,
           static_cast<void *> (dev.monitor), dev.mon_rect.left,
           dev.mon_rect.top, dev.mon_rect.right, dev.mon_rect.bottom,
           static_cast<unsigned long> (dev.display_orientation));
  return &dev;
}

void
dispatch_desktop_touch_gesture_on_main (DesktopTouchGestureAction action,
                                        HMONITOR mon,
                                        bool from_multi_finger = false)
{
  const bool mon_ov_open =
      (mon != nullptr) ? (find_open_view (mon) != nullptr) : overview_active ();
  if (action == DesktopTouchGestureAction::None || mon_ov_open)
    return;
  switch (action) {
    case DesktopTouchGestureAction::OpenOverview: {
      arm_native_edge_popup_suppression (2200);
      if (from_multi_finger) {
        // Suppress Win11's concurrent native 3-finger Task View (#60).
        arm_native_taskview_suppression (2200);
        dismiss_native_task_view_if_visible ();
      }
      dismiss_native_edge_popups_if_visible ();
      open_overview_for_monitor ("touch-desk", mon);
      // Lock touch input on the newly opened Overview so a live-triggered
      // top-left corner inward swipe never clicks a window on finger-up.
      if (OverviewView *ov = find_view (mon)) {
        const gint64 now_us = g_get_monotonic_time ();
        ov->m_hid_touch_active_until_us = now_us + 500000;
        ov->enter_multi_touch_lock (now_us);
      }
      break;
    }
    case DesktopTouchGestureAction::ShowDesktop: {
      arm_native_edge_popup_suppression (1200);
      INPUT in[4] = {};
      in[0].type = INPUT_KEYBOARD;
      in[0].ki.wVk = VK_LWIN;
      in[1].type = INPUT_KEYBOARD;
      in[1].ki.wVk = 'D';
      in[2].type = INPUT_KEYBOARD;
      in[2].ki.wVk = 'D';
      in[2].ki.dwFlags = KEYEVENTF_KEYUP;
      in[3].type = INPUT_KEYBOARD;
      in[3].ki.wVk = VK_LWIN;
      in[3].ki.dwFlags = KEYEVENTF_KEYUP;
      SendInput (4, in, sizeof (INPUT));
      break;
    }
    case DesktopTouchGestureAction::WorkspaceNext:
    case DesktopTouchGestureAction::WorkspacePrev: {
      arm_native_edge_popup_suppression (1400);
      dismiss_native_edge_popups_if_visible ();
      HMONITOR target_mon =
          mon != nullptr
              ? mon
              : MonitorFromPoint (POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
      const int delta =
          (action == DesktopTouchGestureAction::WorkspaceNext) ? +1 : -1;
      const int cur = ws::active_for_monitor (target_mon);
      const int cnt = ws::count_for_monitor (target_mon);
      const int target = cur + delta;
      if (target >= 0 && target < cnt)
        ws::switch_to_async (target_mon, target);
      break;
    }
    case DesktopTouchGestureAction::None:
      break;
  }
}

void
commit_hid_swipe_lift (RawHidTouchDevice &dev,
                       double end_ms,
                       gint64 now_us,
                       int act)
{
  const SwipeOrientation ori = dev.swipe_ori;
  const bool was_peek = dev.swipe_is_peek;
  dev.reset_swipe ();
  if (act == 0)
    dev.tracker.reset ();
  else
    dev.tracker.dispatched = true;
  OverviewView *ov =
      (dev.monitor != nullptr ? find_open_view (dev.monitor) : nullptr);
  if (was_peek) {
    if (ov != nullptr)
      ov->end_peek_swipe (end_ms, false);
  } else {
    overview_swipe_end (dev.monitor, ori, end_ms, false);
  }
  if (ov != nullptr) {
    ov->m_touch_multi_lock_until_us = now_us + 160000;
    ov->m_hid_touch_active_until_us = now_us + 90000;
    ov->m_touch_swallowed = false;
    ov->m_touch_multi_dispatched = false;
  }
}

gboolean
hid_swipe_dropout_timeout_cb (gpointer ud)
{
  HANDLE h_dev = reinterpret_cast<HANDLE> (ud);
  auto it = g_raw_hid_devs.find (h_dev);
  if (it == g_raw_hid_devs.end ())
    return G_SOURCE_REMOVE;
  RawHidTouchDevice &dev = it->second;
  dev.swipe_dropout_timer = 0;
  if (!dev.swipe_active || dev.swipe_dropout_since_us <= 0)
    return G_SOURCE_REMOVE;
  const gint64 now_us = g_get_monotonic_time ();
  const double end_ms = (dev.swipe_dropout_end_ms > 0.0)
                            ? dev.swipe_dropout_end_ms
                            : static_cast<double> (now_us) / 1000.0;
  const int act = dev.tracker.active_fingers;
  commit_hid_swipe_lift (dev, end_ms, now_us, act);
  return G_SOURCE_REMOVE;
}

void
process_raw_hid_complete_frame (RawHidTouchDevice &dev,
                                const std::vector<RawTouchSample> &frame_active,
                                gint64 now_us)
{
  if (!frame_active.empty ())
    g_last_touch_input_us = now_us;
  const int prev_max = dev.tracker.max_fingers;
  const bool prev_dispatched = dev.tracker.dispatched;
  const gint64 prev_start_us = dev.tracker.gesture_start_us;
  POINT prev_first_pt{};
  const bool prev_has_first = dev.tracker.first_start_point (&prev_first_pt);
  double prev_dx = 0.0, prev_dy = 0.0;
  const int prev_samples = dev.tracker.compute_centroid (&prev_dx, &prev_dy);

  const int act = dev.tracker.apply_frame (frame_active, now_us);

  const UINT dev_dpi =
      (dev.monitor != nullptr) ? monitor_manager_dpi_for_monitor (dev.monitor)
                               : 96u;
  const int dev_panel_h_px =
      MulDiv (winome_shell_panel_height (), static_cast<int> (dev_dpi), 96);
  const bool dev_edge_blocked =
      fullscreen_watcher_is_game_quiet_active () ||
      panel_hidden_or_hiding_for_monitor (dev.monitor);

  // Immediately pre-arm Windows native bezel/edge popup suppression on the
  // very first touchdown inside active gesture zones (bottom edge, top-left
  // corner, or side edges while Overview is open) so Start Menu, Widgets, and
  // Tablet Taskbar are cloaked on Frame 0 before flashing over WINOME gestures.
  if (act == 1 && prev_max == 0 && !dev_edge_blocked &&
      get_config ().touch_gestures_enabled) {
    POINT edge_pt{};
    if (dev.tracker.first_start_point (&edge_pt)) {
      const ScreenEdgeZone ez =
          classify_screen_edge_zone (edge_pt, dev.mon_rect, dev_panel_h_px);
      const bool ov_open_here =
          (dev.monitor != nullptr && find_open_view (dev.monitor) != nullptr);
      const bool active_zone =
          (ez == ScreenEdgeZone::Bottom) ||
          (!ov_open_here &&
           is_in_top_left_corner_zone (edge_pt, dev.mon_rect, dev_panel_h_px)) ||
          (ov_open_here &&
           (ez == ScreenEdgeZone::Left || ez == ScreenEdgeZone::Right));
      if (active_zone) {
        win_event_hook_suppress_edge_shell_popups (1800);
        g_idle_add (
            +[] (gpointer) -> gboolean {
              arm_native_edge_popup_suppression (1800);
              return G_SOURCE_REMOVE;
            },
            nullptr);
      }
    }
  }

  // When 3+ fingers touch the touchscreen (either on Desktop or inside
  // Overview/AppGrid), pre-arm Win11 Task View suppression immediately so
  // Win11's concurrent 3/4-finger gesture cannot flash Task View even if it
  // commits before or right after finger lift (#60).
  if (dev.tracker.max_fingers >= 3 && prev_max < 3 &&
      get_config ().touch_gestures_enabled) {
    win_event_hook_suppress_native_taskview (2200);
    win_event_hook_suppress_edge_shell_popups (2200);
    g_idle_add (
        +[] (gpointer) -> gboolean {
          arm_native_taskview_suppression (2200);
          arm_native_edge_popup_suppression (2200);
          return G_SOURCE_REMOVE;
        },
        nullptr);
  }

  // When all fingers lift after a 3+ finger gesture or an active edge-popup
  // gesture, coalesce a single idle cleanup so Win11 cannot commit Start,
  // Widgets, Action Center, or Task View right on lift (#60). Critically,
  // NEVER arm/extend Task View suppression or run synchronous EnumWindows() on
  // 1-finger or 2-finger workspace/peek swipes — doing so previously caused a
  // self-extending EnumWindows() storm that progressively added latency during
  // rapid touchscreen switching.
  if (act == 0 && !dev.swipe_active &&
      ((prev_max >= 3 && now_us <= g_suppress_native_taskview_until_us) ||
       (prev_dispatched && now_us <= g_suppress_native_edge_until_us))) {
    const bool need_tv =
        (prev_max >= 3 && now_us <= g_suppress_native_taskview_until_us);
    if (need_tv)
      g_touch_lift_need_taskview_dismiss = true;
    win_event_hook_suppress_edge_shell_popups (900);
    if (g_touch_lift_suppress_idle == 0) {
      g_touch_lift_suppress_idle = g_idle_add (
          +[] (gpointer) -> gboolean {
            g_touch_lift_suppress_idle = 0;
            const bool do_tv = g_touch_lift_need_taskview_dismiss;
            g_touch_lift_need_taskview_dismiss = false;
            if (do_tv &&
                g_get_monotonic_time () <= g_suppress_native_taskview_until_us) {
              arm_native_taskview_suppression (900);
              dismiss_native_task_view_if_visible ();
            }
            arm_native_edge_popup_suppression (900);
            dismiss_native_edge_popups_if_visible ();
            return G_SOURCE_REMOVE;
          },
          nullptr);
    }
  }

  if (!get_config ().touch_gestures_enabled) {
    if (act == 0) {
      if (dev.swipe_active) {
        overview_swipe_end (dev.monitor, dev.swipe_ori,
                            static_cast<double> (now_us) / 1000.0, true);
      }
      dev.reset_swipe ();
      dev.tracker.reset ();
    }
    return;
  }

  const double now_ms = static_cast<double> (now_us) / 1000.0;

  auto compute_frame_active_centroid = [&] (double *out_x, double *out_y) -> int {
    if (frame_active.empty ())
      return 0;
    double sx = 0.0, sy = 0.0;
    for (const auto &s : frame_active) {
      sx += static_cast<double> (s.pt.x);
      sy += static_cast<double> (s.pt.y);
    }
    const double inv = 1.0 / static_cast<double> (frame_active.size ());
    *out_x = sx * inv;
    *out_y = sy * inv;
    return static_cast<int> (frame_active.size ());
  };

  // --- Branch A: Active 1:1 Continuous Touchscreen Swipe (#59) ---------------
  if (dev.swipe_active) {
    const int cur_cnt = static_cast<int> (frame_active.size ());
    const bool lifted =
        (act == 0) || (dev.swipe_min_fingers >= 2 && cur_cnt < 2);
    if (lifted) {
      if (dev.swipe_dropout_since_us <= 0) {
        dev.swipe_dropout_since_us = now_us;
        dev.swipe_dropout_end_ms = now_ms;
      }
      const gint64 elapsed_us = now_us - dev.swipe_dropout_since_us;
      const bool has_remaining = (act > 0);
      if (should_defer_swipe_lift_for_dropout (has_remaining, elapsed_us)) {
        if (dev.swipe_dropout_timer == 0) {
          const gint64 grace_us = has_remaining ? kSwipePartialDropoutGraceUs
                                                : kSwipeFullDropoutGraceUs;
          const guint rem_ms = static_cast<guint> (
              std::max<gint64> (4, (grace_us - elapsed_us + 999) / 1000));
          dev.swipe_dropout_timer = g_timeout_add (
              rem_ms, hid_swipe_dropout_timeout_cb, dev.dev_handle);
        }
        return;
      }
      const double end_ms = (dev.swipe_dropout_end_ms > 0.0)
                                ? dev.swipe_dropout_end_ms
                                : now_ms;
      commit_hid_swipe_lift (dev, end_ms, now_us, act);
      return;
    }

    double cx = 0.0, cy = 0.0;
    const int n_act = compute_frame_active_centroid (&cx, &cy);
    if (dev.swipe_dropout_since_us > 0) {
      // Recovered from a brief capacitive packet dropout: verify spatial
      // coherence before re-anchoring so a genuinely new tap far away within
      // 36ms commits the previous swipe cleanly instead of merging into it.
      if (dev.swipe_has_last && n_act > 0 &&
          !is_swipe_dropout_recovery_coherent (dev.swipe_last_dx,
                                               dev.swipe_last_dy, cx, cy)) {
        const double end_ms = (dev.swipe_dropout_end_ms > 0.0)
                                  ? dev.swipe_dropout_end_ms
                                  : now_ms;
        commit_hid_swipe_lift (dev, end_ms, now_us, 0);
        return;
      }
      dev.cancel_dropout_timer ();
      dev.swipe_has_last = false;  // Jump-free re-anchor on recovery
    }
    if (OverviewView *ov =
            (dev.monitor != nullptr ? find_view (dev.monitor) : nullptr)) {
      // Continuously renew HID touch suppression while scrubbing so 1-finger
      // bottom-edge swipes > 450ms never leak WM_POINTER updates into GTK4/Dash.
      ov->m_hid_touch_active_until_us = now_us + 450000;
      ov->m_touch_swallowed = true;
    }
    if (n_act > 0) {
      if (dev.swipe_has_last && n_act == dev.swipe_last_cnt) {
        const double step_x = cx - dev.swipe_last_dx;
        const double step_y = cy - dev.swipe_last_dy;
        // Reject single-packet hardware contact-ID swap spikes (>220px in <8ms).
        if (std::hypot (step_x, step_y) <= 220.0) {
          if (dev.swipe_is_peek) {
            if (OverviewView *ov =
                    (dev.monitor != nullptr ? find_open_view (dev.monitor)
                                            : nullptr)) {
              if (std::fabs (step_y) > 1e-4)
                ov->update_peek_swipe (step_y, now_ms);
            }
          } else {
            const double step =
                (dev.swipe_ori == SwipeOrientation::Horizontal)
                    ? -step_x
                    : (dev.swipe_invert_y ? step_y : -step_y);
            if (std::fabs (step) > 1e-4)
              overview_swipe_update (dev.monitor, dev.swipe_ori, step, now_ms);
          }
        }
      }
      dev.swipe_last_dx = cx;
      dev.swipe_last_dy = cy;
      dev.swipe_last_cnt = n_act;
      dev.swipe_has_last = true;
    }
    return;
  }

  // Strictly resolve Overview status for THIS touchscreen's own monitor so
  // touching Monitor 2 NEVER hijacks Monitor 1's Overview!
  OverviewView *mon_ov =
      (dev.monitor != nullptr) ? find_open_view (dev.monitor)
                               : find_any_open_view ();

  // --- Branch B: THIS monitor's Overview is CLOSED -> Desktop Gestures -------
  if (mon_ov == nullptr) {
    const bool blocked =
        fullscreen_watcher_is_game_quiet_active () ||
        panel_hidden_or_hiding_for_monitor (dev.monitor);
    const UINT dpi =
        (dev.monitor != nullptr) ? monitor_manager_dpi_for_monitor (dev.monitor)
                                 : 96u;
    const int panel_h_px = MulDiv (winome_shell_panel_height (),
                                   static_cast<int> (dpi), 96);

    auto try_fire_desktop = [&] (int max_f, int cur_act, double dx, double dy,
                                 POINT first_pt, bool has_first,
                                 gint64 start_us, bool is_end) {
      if (blocked || !has_first || start_us <= 0)
        return;
      if (g_last_desktop_touch_gesture_us > 0 &&
          (now_us - g_last_desktop_touch_gesture_us) < 350000) {
        return;
      }
      const auto desk_act = resolve_desktop_touchscreen_gesture (
          max_f, cur_act, dx, dy, first_pt, dev.mon_rect, panel_h_px,
          now_us - start_us, is_end);
      if (desk_act == DesktopTouchGestureAction::None)
        return;
      dev.tracker.dispatched = true;
      g_last_desktop_touch_gesture_us = now_us;
      g_print ("[touch-desk] act=%d fingers=%d(%d) dx=%.0f dy=%.0f "
               "start=(%ld,%ld) end=%d mon=%p\n",
               static_cast<int> (desk_act), max_f, cur_act, dx, dy,
               first_pt.x, first_pt.y, is_end ? 1 : 0,
               static_cast<void *> (dev.monitor));
      struct DeskTouchDispatch {
        DesktopTouchGestureAction action;
        HMONITOR mon;
        bool from_multi_finger;
      };
      auto *d = new DeskTouchDispatch{desk_act, dev.monitor, max_f >= 3};
      g_idle_add (
          +[] (gpointer ud) -> gboolean {
            auto *p = static_cast<DeskTouchDispatch *> (ud);
            if (p != nullptr) {
              dispatch_desktop_touch_gesture_on_main (p->action, p->mon,
                                                      p->from_multi_finger);
              delete p;
            }
            return G_SOURCE_REMOVE;
          },
          d);
    };

    if (act > 0) {
      if (!dev.tracker.dispatched && !blocked) {
        POINT first_pt{};
        const bool has_first = dev.tracker.first_start_point (&first_pt);
        double dx = 0.0, dy = 0.0;
        if (dev.tracker.compute_centroid (&dx, &dy) > 0) {
          const int mon_h =
              std::max<int> (dev.mon_rect.bottom - dev.mon_rect.top, 480);
          const bool from_bottom_edge =
              has_first && dev.tracker.max_fingers == 1 &&
              classify_screen_edge_zone (first_pt, dev.mon_rect, panel_h_px) ==
                  ScreenEdgeZone::Bottom;
          const bool can_cont_open =
              (dev.tracker.max_fingers >= 3 && act >= 3) || from_bottom_edge;
          if (can_cont_open && !dev.swipe_rejected) {
            // Trigger 1:1 opening scrub directly from cumulative centroid
            // motion so staggered 3-finger touchdowns never stall waiting for
            // identical finger-count deltas.
            if (dy <= -18.0 && std::fabs (dy) > std::fabs (dx) * 1.15) {
              double cx = 0.0, cy = 0.0;
              const int n_act = compute_frame_active_centroid (&cx, &cy);
              arm_native_edge_popup_suppression (2200);
              if (!from_bottom_edge) {
                // Only 3+ finger swipes can trigger Win11 native Task View;
                // never run a synchronous EnumWindows() scan on Frame 0 of a
                // 1-finger bottom-edge swipe!
                arm_native_taskview_suppression (2200);
                dismiss_native_task_view_if_visible ();
              }
              const int mon_w =
                  std::max<int> (dev.mon_rect.right - dev.mon_rect.left, 480);
              const double dist_h = std::clamp (
                  static_cast<double> (std::min (mon_w, mon_h)) * 0.32, 260.0,
                  460.0);
              // Pre-lock HID touch suppression BEFORE overview_swipe_begin()
              // maps m_hwnd so initial WM_POINTER traffic never leaks into
              // GTK4 hover/focus during Frame 0 of bottom-edge opening.
              if (OverviewView *pre_ov = find_view (dev.monitor)) {
                pre_ov->m_swipe_from_hid = true;
                pre_ov->m_hid_touch_active_until_us = now_us + 450000;
                pre_ov->enter_multi_touch_lock (now_us);
              }
              if (overview_swipe_begin (dev.monitor,
                                        SwipeOrientation::Vertical, false,
                                        dist_h, -dy, now_ms, false)) {
                dev.swipe_active = true;
                dev.swipe_ori = SwipeOrientation::Vertical;
                dev.swipe_invert_y = false;
                dev.swipe_min_fingers = from_bottom_edge ? 1 : 2;
                dev.swipe_last_dx = cx;
                dev.swipe_last_dy = cy;
                dev.swipe_last_cnt = n_act;
                dev.swipe_has_last = (n_act > 0);
                dev.tracker.dispatched = true;
                g_last_desktop_touch_gesture_us = now_us;
                if (OverviewView *ov = find_view (dev.monitor)) {
                  ov->m_swipe_from_hid = true;
                  ov->m_hid_touch_active_until_us = now_us + 450000;
                  ov->enter_multi_touch_lock (now_us);
                }
                return;
              }
            } else if ((dy >= 24.0 && std::fabs (dy) > std::fabs (dx) * 1.15) ||
                       (std::fabs (dx) >= 24.0 &&
                        std::fabs (dx) > std::fabs (dy) * 1.15)) {
              dev.swipe_rejected = true;
            }
          }
          try_fire_desktop (dev.tracker.max_fingers, act, dx, dy, first_pt,
                            has_first, dev.tracker.gesture_start_us, false);
        }
      }
    } else {
      dev.reset_swipe ();
      dev.tracker.reset ();
      if (!prev_dispatched && prev_samples > 0) {
        try_fire_desktop (prev_max, 0, prev_dx, prev_dy, prev_first_pt,
                          prev_has_first, prev_start_us, true);
      }
    }
    return;
  }

  // --- Branch C: THIS monitor's Overview is OPEN -> Full-screen Edge + Multi-Touch ---
  OverviewView *v = mon_ov;
  if (v == nullptr || !v->m_placed ||
      v->m_target_state == ControlsState::HIDDEN) {
    if (v != nullptr && dev.tracker.dispatched && act > 0)
      v->m_hid_touch_active_until_us = now_us + 350000;
    if (act == 0) {
      dev.reset_swipe ();
      dev.tracker.reset ();
    }
    return;
  }
  if (dev.tracker.dispatched && act > 0) {
    // Keep swallowing trailing pointer updates while the finger that triggered
    // a live desktop gesture (e.g. top-left corner inward swipe) is still down.
    v->m_hid_touch_active_until_us = now_us + 350000;
  }
  // A brand-new touchdown (prev_max == 0) immediately clears any residual
  // post-gesture lock from the previous touch so rapid back-to-back workspace,
  // peek, or App Grid swipes NEVER get silently swallowed.
  if (prev_max == 0 && act >= 1) {
    v->m_touch_multi_dispatched = false;
    v->m_wmptr_lp_up_us = 0;
    if (act == 1 && !v->m_swipe_from_hid) {
      v->m_touch_multi_lock_until_us = 0;
      v->m_hid_touch_active_until_us = 0;
    }
  }

  // Real-time 1-finger stationary long-press driven directly from Raw HID
  // touchscreen contacts (bypasses Windows DefWindowProcW Press-and-Hold
  // buffering so context menus ALWAYS open while the finger is still down,
  // and hands off seamlessly into synthetic drag even after Windows' ~750ms
  // native Press-and-Hold timeout has cancelled WM_LBUTTONDOWN promotion).
  auto point_on_dash_pill = [&] (POINT scr_pt) -> bool {
    if (v->m_dash == nullptr || v->m_root == nullptr || v->m_window == nullptr ||
        v->m_hwnd == nullptr || !IsWindow (v->m_hwnd)) {
      return false;
    }
    POINT cli = scr_pt;
    if (!ScreenToClient (v->m_hwnd, &cli))
      return false;
    const int sc = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
    return overview_dash_contains_root_point (
        v->m_dash, v->m_root, static_cast<double> (cli.x) / sc,
        static_cast<double> (cli.y) / sc);
  };

  if (act == 1 && dev.tracker.max_fingers == 1 && !dev.tracker.dispatched &&
      (!v->m_drag_active || v->m_wmptr_synth_drag) && !v->m_search_mode &&
      !v->m_folder_dialog_open && !frame_active.empty ()) {
    const POINT cur_pt = frame_active[0].pt;
    if (prev_max == 0) {
      const ScreenEdgeZone zone =
          classify_screen_edge_zone (cur_pt, dev.mon_rect, dev_panel_h_px);
      // Treat touches landing on the Dash pill as interactive Dash presses
      // even near the bottom edge so Dash long-press & drag work across the
      // full height of every Dash icon.
      if (zone == ScreenEdgeZone::None ||
          (zone == ScreenEdgeZone::Bottom && point_on_dash_pill (cur_pt))) {
        v->start_touch_long_press_at (cur_pt, 0u);
      }
    } else {
      v->update_touch_long_press_at (cur_pt, 0u, true);
    }
    if (v->m_wmptr_synth_drag) {
      v->m_hid_touch_active_until_us = now_us + 250000;
      return;
    }
  } else if (act >= 2) {
    v->cancel_touch_long_press ();
  } else if (act == 0) {
    const bool was_synth = v->m_wmptr_synth_drag;
    v->end_touch_long_press (now_us, 0u);
    if (was_synth) {
      v->m_hid_touch_active_until_us = now_us + 250000;
      dev.reset_swipe ();
      dev.tracker.reset ();
      return;
    }
  }

  // Full-screen 1-finger bezel/edge gestures while Overview is open:
  //   - Bottom edge swipe up -> 1:1 follow-finger "Go Home" (dismiss Overview)
  //   - Left/Right edge inward swipe (on lift) -> Overview "Back"
  if (act == 1 && dev.tracker.max_fingers == 1 && !dev.tracker.dispatched &&
      !v->m_drag_active && !v->m_wmptr_lp_menu_opened) {
    POINT first_pt{};
    double dx = 0.0, dy = 0.0;
    if (dev.tracker.first_start_point (&first_pt) &&
        dev.tracker.compute_centroid (&dx, &dy) > 0) {
      const ScreenEdgeZone zone =
          classify_screen_edge_zone (first_pt, dev.mon_rect, dev_panel_h_px);
      if (zone == ScreenEdgeZone::Bottom && !dev.swipe_rejected &&
          !point_on_dash_pill (first_pt) &&
          !v->m_search_mode && !v->m_folder_dialog_open) {
        if (dy <= -18.0 && std::fabs (dy) > std::fabs (dx) * 1.25) {
          double cx = 0.0, cy = 0.0;
          const int n_act = compute_frame_active_centroid (&cx, &cy);
          arm_native_edge_popup_suppression (2000);
          // Lock out GTK4/Dash WM_POINTER & hover/tooltip traffic immediately
          // so bottom-edge scrubbing runs pure GPU at full VBlank rate.
          v->enter_multi_touch_lock (now_us);
          v->set_hover (-1, true, false);
          dash_label_hide ();
          const double min_dim = static_cast<double> (
              std::min (std::max (v->m_monitor_w, 640),
                        std::max (v->m_monitor_h, 640)));
          const double dist_h = std::clamp (min_dim * 0.32, 260.0, 460.0);
          if (overview_swipe_begin (dev.monitor, SwipeOrientation::Vertical,
                                    false, dist_h, dy, now_ms, false)) {
            dev.swipe_active = true;
            dev.swipe_ori = SwipeOrientation::Vertical;
            dev.swipe_invert_y = true;
            dev.swipe_min_fingers = 1;
            dev.swipe_last_dx = cx;
            dev.swipe_last_dy = cy;
            dev.swipe_last_cnt = n_act;
            dev.swipe_has_last = (n_act > 0);
            dev.tracker.dispatched = true;
            v->m_swipe_from_hid = true;
            v->m_hid_touch_active_until_us = now_us + 450000;
            return;
          }
        } else if (std::fabs (dx) >= 24.0 &&
                   std::fabs (dx) > std::fabs (dy) * 1.25) {
          dev.swipe_rejected = true;
        }
      }
    }
  }

  // Fire discrete 1-finger edge gestures (Left/Right Back inside Overview) on
  // finger lift so trailing pointer-up cannot click underlying items.
  if (act == 0 && prev_max == 1 && !prev_dispatched && prev_has_first &&
      prev_samples > 0 && prev_start_us > 0 && !v->m_drag_active) {
    const auto edge_act = resolve_overview_edge_swipe (
        prev_first_pt, prev_dx, prev_dy, dev.mon_rect, dev_panel_h_px,
        now_us - prev_start_us);
    if (edge_act != OverviewEdgeSwipeAction::None) {
      dev.reset_swipe ();
      dev.tracker.reset ();
      v->m_hid_touch_active_until_us = now_us + 450000;
      arm_native_edge_popup_suppression (1800);
      dismiss_native_edge_popups_if_visible ();
      if (edge_act == OverviewEdgeSwipeAction::BackOrDismiss) {
        if (v->m_search_mode && v->m_search != nullptr) {
          gtk_editable_set_text (GTK_EDITABLE (v->m_search), "");
          v->focus_overview_window (false);
        } else if (v->m_app_grid_mode) {
          if (v->m_app_grid == nullptr ||
              !app_grid_close_open_folder (v->m_app_grid)) {
            v->toggle_app_grid ();
          }
        } else if (v->is_remote_peek_active ()) {
          v->exit_remote_monitor_peek (true);
        } else {
          v->dismiss ("edge-back");
        }
      }
      return;
    }
  }

  if (v->m_search_mode || v->m_folder_dialog_open) {
    if (act == 0) {
      dev.reset_swipe ();
      dev.tracker.reset ();
    }
    return;
  }

  const int scale =
      v->m_window != nullptr
          ? std::max (gtk_widget_get_scale_factor (v->m_window), 1)
          : 1;

  if (act >= 2 || dev.tracker.max_fingers >= 2) {
    v->m_hid_touch_active_until_us = now_us + 450000;
    v->enter_multi_touch_lock (now_us);
    if (act > 0) {
      if (dev.tracker.max_fingers >= 3 && !dev.tracker.dispatched &&
          !v->m_touch_multi_dispatched && dev.swipe_rejected) {
        dev.swipe_rejected = false;
        dev.swipe_axis.reset ();
      }
      if (!dev.tracker.dispatched && !v->m_touch_multi_dispatched) {
        double avg_dx = 0.0, avg_dy = 0.0;
        const int cnt = dev.tracker.compute_centroid (&avg_dx, &avg_dy);
        double cx = 0.0, cy = 0.0;
        const int n_act = compute_frame_active_centroid (&cx, &cy);
        if (cnt >= 2 && n_act >= 2) {
          // 2-finger vertical remote-monitor preview: 1:1 follow-finger slide
          // between monitors along their spatial axis (clamped at boundaries).
          if (dev.tracker.max_fingers == 2 && !v->m_app_grid_mode) {
            const double thresh_v = 18.0 * static_cast<double> (scale);
            const double adx = std::fabs (avg_dx);
            const double ady = std::fabs (avg_dy);
            if (ady >= thresh_v && ady > adx * 1.20) {
              const int step = (avg_dy < 0.0) ? 1 : -1;
              if (v->begin_peek_swipe (step, ady, now_ms)) {
                dev.swipe_active = true;
                dev.swipe_is_peek = true;
                dev.swipe_ori = SwipeOrientation::Vertical;
                dev.swipe_min_fingers = 2;
                dev.swipe_last_dx = cx;
                dev.swipe_last_dy = cy;
                dev.swipe_last_cnt = n_act;
                dev.swipe_has_last = true;
                dev.tracker.dispatched = true;
                v->m_touch_multi_dispatched = true;
                v->m_swipe_from_hid = true;
                return;
              }
            }
          }

          if (!dev.swipe_rejected) {
            const double thresh_v = 18.0 * static_cast<double> (scale);
            const double thresh_h =
                (dev.tracker.max_fingers == 2 ? 20.0 : 18.0) *
                static_cast<double> (scale);
            const double adx = std::fabs (avg_dx);
            const double ady = std::fabs (avg_dy);

            if (dev.tracker.max_fingers >= 3 && n_act >= 3 &&
                ady >= thresh_v && ady > adx * 1.15) {
              const double min_dim = static_cast<double> (
                  std::min (std::max (v->m_monitor_w, 640),
                            std::max (v->m_monitor_h, 640)));
              const double dist_h = std::clamp (min_dim * 0.32, 260.0, 460.0);
              if (overview_swipe_begin (dev.monitor, SwipeOrientation::Vertical,
                                        false, dist_h, -avg_dy, now_ms,
                                        false)) {
                dev.swipe_active = true;
                dev.swipe_ori = SwipeOrientation::Vertical;
                dev.swipe_min_fingers = 2;
                dev.swipe_last_dx = cx;
                dev.swipe_last_dy = cy;
                dev.swipe_last_cnt = n_act;
                dev.swipe_has_last = true;
                dev.tracker.dispatched = true;
                v->m_touch_multi_dispatched = true;
                v->m_swipe_from_hid = true;
                return;
              }
            } else if (adx >= thresh_h &&
                       adx > ady * (dev.tracker.max_fingers == 2 ? 1.25 : 1.15)) {
              // Inside App Grid, BOTH 2-finger and 3-finger horizontal swipes
              // drive the App Grid pager smoothly (never misrouting 3-finger
              // horizontal swipes to the top miniature workspaces strip).
              const bool for_grid = v->m_app_grid_mode;
              const double dist_w =
                  for_grid
                      ? std::max (static_cast<double> (v->m_grid_w * scale) * 0.65,
                                  220.0)
                      : std::max (
                            static_cast<double> (v->m_ws_box.right -
                                                 v->m_ws_box.left) *
                                0.65,
                            220.0);
              if (overview_swipe_begin (dev.monitor, SwipeOrientation::Horizontal,
                                        false, dist_w, -avg_dx, now_ms,
                                        for_grid)) {
                dev.swipe_active = true;
                dev.swipe_ori = SwipeOrientation::Horizontal;
                dev.swipe_for_app_grid = for_grid;
                dev.swipe_min_fingers = 2;
                dev.swipe_last_dx = cx;
                dev.swipe_last_dy = cy;
                dev.swipe_last_cnt = n_act;
                dev.swipe_has_last = true;
                dev.tracker.dispatched = true;
                v->m_touch_multi_dispatched = true;
                v->m_swipe_from_hid = true;
                return;
              }
            }
          }
        }
      }
      return;
    }
  }

  if (act == 0) {
    dev.reset_swipe ();
    dev.tracker.reset ();
    if (prev_max >= 2) {
      v->m_touch_multi_lock_until_us = now_us + 160000;
      if (!prev_dispatched && !v->m_touch_multi_dispatched &&
          prev_samples >= 2 && prev_start_us > 0 &&
          (now_us - prev_start_us) <= 1800000) {
        const auto action =
            (prev_max >= 3)
                ? resolve_overview_three_finger_swipe (
                      prev_dx, prev_dy, scale, v->m_app_grid_mode)
                : resolve_overview_two_finger_swipe (
                      prev_dx, prev_dy, scale, v->m_app_grid_mode);
        if (action != OverviewTouchSwipeAction::None) {
          v->m_touch_multi_dispatched = true;
          const bool handled =
              v->dispatch_overview_touch_action (action, now_us);
          g_print ("[ov-touch] hid %d-finger end act=%d handled=%d "
                   "dx=%.0f dy=%.0f\n",
                   prev_max, static_cast<int> (action), handled ? 1 : 0,
                   prev_dx, prev_dy);
        }
      }
      v->m_touch_swallowed = false;
      v->m_touch_multi_dispatched = false;
    }
  }
}

bool
handle_overview_raw_hid_touch (LPARAM lParam)
{
  if (!get_config ().touch_gestures_enabled)
    return false;
  UINT sz = 0;
  if (GetRawInputData (reinterpret_cast<HRAWINPUT> (lParam), RID_INPUT, nullptr,
                       &sz, sizeof (RAWINPUTHEADER)) != 0 ||
      sz < sizeof (RAWINPUTHEADER) || sz > 65536) {
    return false;
  }
  BYTE stack_buf[1024];
  std::vector<BYTE> heap_buf;
  BYTE *buf = stack_buf;
  if (sz > sizeof (stack_buf)) {
    heap_buf.resize (sz);
    buf = heap_buf.data ();
  }
  if (GetRawInputData (reinterpret_cast<HRAWINPUT> (lParam), RID_INPUT, buf,
                       &sz, sizeof (RAWINPUTHEADER)) ==
      static_cast<UINT> (-1)) {
    return false;
  }
  const auto *raw = reinterpret_cast<const RAWINPUT *> (buf);
  if (raw->header.dwType != RIM_TYPEHID || raw->data.hid.dwSizeHid == 0 ||
      raw->data.hid.dwCount == 0) {
    return false;
  }

  RawHidTouchDevice *dev =
      get_or_init_raw_hid_touch_device (raw->header.hDevice);
  if (dev == nullptr)
    return false;

  // Refresh monitor handle, rect, and display rotation if display topology
  // or rotation changed (throttled to ~1Hz unless monitor rect changed).
  const gint64 now_us = g_get_monotonic_time ();
  if (!is_valid_monitor (dev->monitor)) {
    dev->monitor = resolve_touch_device_monitor (raw->header.hDevice, &dev->mon_rect);
    dev->display_orientation =
        query_monitor_display_orientation (dev->monitor, &dev->mon_rect);
    dev->last_orient_check_us = now_us;
  } else {
    MONITORINFO mi{};
    mi.cbSize = sizeof (mi);
    if (GetMonitorInfoW (dev->monitor, &mi)) {
      const bool rect_changed =
          (mi.rcMonitor.left != dev->mon_rect.left ||
           mi.rcMonitor.top != dev->mon_rect.top ||
           mi.rcMonitor.right != dev->mon_rect.right ||
           mi.rcMonitor.bottom != dev->mon_rect.bottom);
      dev->mon_rect = mi.rcMonitor;
      if (rect_changed ||
          (!dev->swipe_active &&
           (now_us - dev->last_orient_check_us) >= 1000000)) {
        dev->display_orientation =
            query_monitor_display_orientation (dev->monitor, &dev->mon_rect);
        dev->last_orient_check_us = now_us;
      }
    }
  }

  auto *pp = reinterpret_cast<PHIDP_PREPARSED_DATA> (dev->preparsed.data ());
  const ULONG rep_len = raw->data.hid.dwSizeHid;

  for (DWORD r = 0; r < raw->data.hid.dwCount; ++r) {
    const PCHAR rep = reinterpret_cast<PCHAR> (
        const_cast<BYTE *> (raw->data.hid.bRawData + r * rep_len));

    int report_contact_count = -1;
    if (dev->has_contact_count) {
      ULONG cc = 0;
      if (g_hid_api.get_usage_val (HidP_Input, 0x000Du,
                                   dev->contact_count_link, 0x0054u, &cc, pp,
                                   rep, rep_len) == HIDP_STATUS_SUCCESS) {
        report_contact_count = static_cast<int> (cc);
      }
    }

    if (dev->has_contact_count && report_contact_count > 0) {
      if (dev->expected_in_frame > 0 && dev->seen_in_frame > 0) {
        process_raw_hid_complete_frame (*dev, dev->pending_frame, now_us);
      }
      dev->expected_in_frame = report_contact_count;
      dev->seen_in_frame = 0;
      dev->pending_frame.clear ();
    }

    for (size_t si = 0; si < dev->slots.size (); ++si) {
      if (dev->has_contact_count && dev->expected_in_frame > 0 &&
          dev->seen_in_frame >= dev->expected_in_frame) {
        break;
      }
      const auto &sl = dev->slots[si];
      bool tip_on = true;
      if (sl.has_tip) {
        USAGE usages[16]{};
        ULONG ulen = 16;
        tip_on = false;
        if (g_hid_api.get_usages (HidP_Input, 0x000Du, sl.link, usages, &ulen,
                                  pp, rep, rep_len) == HIDP_STATUS_SUCCESS) {
          for (ULONG ui = 0; ui < ulen; ++ui) {
            if (usages[ui] == 0x0042u) {
              tip_on = true;
              break;
            }
          }
        }
      }
      ULONG raw_x = 0, raw_y = 0;
      const bool ok_x =
          (g_hid_api.get_usage_val (HidP_Input, 0x0001u, sl.link, 0x0030u,
                                    &raw_x, pp, rep, rep_len) ==
           HIDP_STATUS_SUCCESS);
      const bool ok_y =
          (g_hid_api.get_usage_val (HidP_Input, 0x0001u, sl.link, 0x0031u,
                                    &raw_y, pp, rep, rep_len) ==
           HIDP_STATUS_SUCCESS);
      if (!ok_x || !ok_y)
        continue;

      uint32_t cid = static_cast<uint32_t> (si + 1);
      if (sl.has_contact_id) {
        ULONG id_val = 0;
        if (g_hid_api.get_usage_val (HidP_Input, 0x000Du, sl.link, 0x0051u,
                                     &id_val, pp, rep, rep_len) ==
            HIDP_STATUS_SUCCESS) {
          cid = static_cast<uint32_t> (id_val);
        }
      }

      if (dev->has_contact_count && dev->expected_in_frame > 0)
        ++dev->seen_in_frame;

      if (tip_on) {
        POINT scr = map_hid_touch_to_screen_pt (
            static_cast<LONG> (raw_x), sl.x_min, sl.x_max,
            static_cast<LONG> (raw_y), sl.y_min, sl.y_max, dev->mon_rect,
            dev->display_orientation);
        dev->pending_frame.push_back (RawTouchSample{cid, scr});
      }
    }

    const bool frame_complete =
        (!dev->has_contact_count) || (dev->expected_in_frame <= 0) ||
        (dev->seen_in_frame >= dev->expected_in_frame);
    if (frame_complete) {
      std::vector<RawTouchSample> finished;
      finished.swap (dev->pending_frame);
      dev->expected_in_frame = 0;
      dev->seen_in_frame = 0;
      process_raw_hid_complete_frame (*dev, finished, now_us);
    }
  }
  return true;
}

}  // namespace

static bool
is_touch_keyboard_hwnd (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  wchar_t cls[96] = {};
  if (GetClassNameW (hwnd, cls, 96) > 0) {
    if (_wcsicmp (cls, L"IPTip_Main_Window") == 0)
      return true;
  }
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  if (pid == 0)
    return false;
  HANDLE hp = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (hp == nullptr)
    return false;
  wchar_t path[MAX_PATH] = {};
  DWORD sz = MAX_PATH;
  bool match = false;
  if (QueryFullProcessImageNameW (hp, 0, path, &sz) && sz > 0) {
    const wchar_t *base = wcsrchr (path, L'\\');
    const wchar_t *name = (base != nullptr) ? (base + 1) : path;
    if (_wcsicmp (name, L"TextInputHost.exe") == 0 ||
        _wcsicmp (name, L"TabTip.exe") == 0) {
      match = true;
    }
  }
  CloseHandle (hp);
  return match;
}

static bool
is_touch_keyboard_visible_now (void)
{
  // IFrameworkInputPane::Location (vtable slot 6: QI=0, AddRef=1, Release=2,
  // Advise=3, AdviseWithHWND=4, Unadvise=5, Location=6).
  // Use bare vtable function pointers (never a local C++ abstract struct) to
  // stay 100% immune to GCC -O2 / LTO devirtualization (docs/pitfalls.md).
  static constexpr CLSID kClsidFrameworkInputPane = {
      0xd5120aa3u, 0x46bau, 0x44c5u,
      {0x82, 0x2d, 0xca, 0x80, 0x92, 0xc1, 0xfc, 0x72}};
  static constexpr IID kIidFrameworkInputPane = {
      0x5752238bu, 0x24f0u, 0x495au,
      {0x82, 0xf1, 0x2f, 0xd5, 0x93, 0x05, 0x67, 0x96}};
  void *pane = nullptr;
  bool visible = false;
  if (SUCCEEDED (CoCreateInstance (kClsidFrameworkInputPane, nullptr,
                                   CLSCTX_INPROC_SERVER,
                                   kIidFrameworkInputPane, &pane)) &&
      pane != nullptr) {
    auto **vtbl = *reinterpret_cast<void ***> (pane);
    if (vtbl != nullptr && vtbl[6] != nullptr && vtbl[2] != nullptr) {
      using LocationFn = HRESULT (STDMETHODCALLTYPE *) (void *, RECT *);
      using ReleaseFn = ULONG (STDMETHODCALLTYPE *) (void *);
      auto fn_location = reinterpret_cast<LocationFn> (vtbl[6]);
      auto fn_release = reinterpret_cast<ReleaseFn> (vtbl[2]);
      RECT rc{};
      if (SUCCEEDED (fn_location (pane, &rc)) && rc.right > rc.left &&
          rc.bottom > rc.top) {
        visible = true;
      }
      fn_release (pane);
    }
  }
  return visible;
}

static bool
try_toggle_touch_keyboard_com (HRESULT *out_hr)
{
  // ITipInvocation::Toggle (vtable slot 3: QI=0, AddRef=1, Release=2, Toggle=3).
  // Use bare vtable function pointers so GCC -O2 / LTO never devirtualizes a
  // local pure-virtual COM interface into a null/trap call.
  static constexpr CLSID kClsidUiHostNoLaunch = {
      0x4ce576fau, 0x83dcu, 0x4f88u,
      {0x95, 0x1c, 0x9d, 0x07, 0x82, 0xb4, 0xe3, 0xed}};
  static constexpr IID kIidTipInvocation = {
      0x37c994e7u, 0x432bu, 0x4834u,
      {0xa2, 0xf7, 0xdc, 0xe1, 0xf1, 0x3b, 0x83, 0x4b}};
  void *tip = nullptr;
  const HRESULT hr = CoCreateInstance (
      kClsidUiHostNoLaunch, nullptr, CLSCTX_INPROC_HANDLER | CLSCTX_LOCAL_SERVER,
      kIidTipInvocation, &tip);
  if (out_hr != nullptr)
    *out_hr = hr;
  if (SUCCEEDED (hr) && tip != nullptr) {
    auto **vtbl = *reinterpret_cast<void ***> (tip);
    if (vtbl != nullptr && vtbl[3] != nullptr && vtbl[2] != nullptr) {
      using ToggleFn = HRESULT (STDMETHODCALLTYPE *) (void *, HWND);
      using ReleaseFn = ULONG (STDMETHODCALLTYPE *) (void *);
      auto fn_toggle = reinterpret_cast<ToggleFn> (vtbl[3]);
      auto fn_release = reinterpret_cast<ReleaseFn> (vtbl[2]);
      const HRESULT thr = fn_toggle (tip, GetDesktopWindow ());
      fn_release (tip);
      if (out_hr != nullptr)
        *out_hr = thr;
      return SUCCEEDED (thr);
    }
  }
  return false;
}

static bool
is_native_task_view_hwnd (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  wchar_t cls[128] = {};
  if (GetClassNameW (hwnd, cls, 128) <= 0)
    return false;
  wchar_t title[128] = {};
  GetWindowTextW (hwnd, title, 128);
  if (is_native_task_view_class_or_title (cls, title))
    return true;
  if (_wcsicmp (cls, L"XamlExplorerHostIslandWindow") == 0) {
    RECT r{};
    if (GetWindowRect (hwnd, &r)) {
      HMONITOR mon = MonitorFromWindow (hwnd, MONITOR_DEFAULTTONEAREST);
      MONITORINFO mi{};
      mi.cbSize = sizeof (mi);
      if (mon != nullptr && GetMonitorInfoW (mon, &mi)) {
        const int mw = mi.rcMonitor.right - mi.rcMonitor.left;
        const int mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
        if ((r.right - r.left) >= (mw * 7) / 10 &&
            (r.bottom - r.top) >= (mh * 7) / 10) {
          return true;
        }
      }
    }
  }
  return false;
}

static void
reclaim_overview_focus_after_taskview_dismiss (void)
{
  if (!overview_active ())
    return;
  restack_locked ();
  if (g_focused_view != nullptr && g_focused_view->m_hwnd != nullptr &&
      IsWindow (g_focused_view->m_hwnd)) {
    g_focused_view->acquire_overview_foreground (g_focused_view->m_hwnd);
    if (g_focused_view->can_auto_focus_overview_search ())
      g_focused_view->ensure_search_entry_focus ();
  }
}

static void
dismiss_native_task_view_if_visible (void)
{
  const gint64 now_us = g_get_monotonic_time ();
  HWND fg = GetForegroundWindow ();
  if (is_native_task_view_hwnd (fg)) {
    // Win11 XamlExplorerHostIslandWindow ignores top-level WM_KEYDOWN; cloak
    // immediately so it never flashes visibly, then inject a real SendInput
    // VK_ESCAPE tagged with WINOME's bypass marker so WH_KEYBOARD_LL passes it
    // straight to the foreground Task View InputSite without closing Overview (#60).
    BOOL cloak = TRUE;
    DwmSetWindowAttribute (fg, DWMWA_CLOAK, &cloak, sizeof (cloak));
    g_overview_cloaked_taskview_hwnd = fg;
    if (g_last_taskview_esc_us == 0 ||
        (now_us - g_last_taskview_esc_us) >= 140LL * 1000) {
      g_last_taskview_esc_us = now_us;
      send_synthetic_escape_bypassing_hook ();
      g_print ("[touch-desk] dismissed native Task View via synthetic ESC "
               "(fg=%p cls=%s)\n",
               static_cast<void *> (fg), hwnd_class_utf8_diag (fg).c_str ());
      for (guint delay_ms : {55u, 150u}) {
        g_timeout_add (
            delay_ms,
            +[] (gpointer) -> gboolean {
              reclaim_overview_focus_after_taskview_dismiss ();
              return G_SOURCE_REMOVE;
            },
            nullptr);
      }
    }
    return;
  }

  // Fallback: if MultitaskingViewFrame is visible behind/beside Overview,
  // post Escape to it and any child InputSite window.
  HWND visible_tv = nullptr;
  EnumWindows (
      +[] (HWND hwnd, LPARAM lp) -> BOOL {
        if (!IsWindowVisible (hwnd))
          return TRUE;
        if (!is_native_task_view_hwnd (hwnd))
          return TRUE;
        *reinterpret_cast<HWND *> (lp) = hwnd;
        return FALSE;
      },
      reinterpret_cast<LPARAM> (&visible_tv));
  if (visible_tv != nullptr) {
    PostMessageW (visible_tv, WM_KEYDOWN, VK_ESCAPE, 0);
    PostMessageW (visible_tv, WM_KEYUP, VK_ESCAPE, 0);
    EnumChildWindows (
        visible_tv,
        +[] (HWND child, LPARAM) -> BOOL {
          PostMessageW (child, WM_KEYDOWN, VK_ESCAPE, 0);
          PostMessageW (child, WM_KEYUP, VK_ESCAPE, 0);
          return TRUE;
        },
        0);
    reclaim_overview_focus_after_taskview_dismiss ();
  }
}

static bool
is_native_edge_popup_hwnd (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  if (is_our_process (hwnd))
    return false;
  wchar_t cls[128] = {};
  if (GetClassNameW (hwnd, cls, 128) <= 0)
    return false;
  wchar_t title[128] = {};
  GetWindowTextW (hwnd, title, 128);
  std::wstring exe_base;
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  if (pid != 0) {
    HANDLE proc = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc != nullptr) {
      wchar_t path[MAX_PATH] = {};
      DWORD len = MAX_PATH;
      if (QueryFullProcessImageNameW (proc, 0, path, &len) != 0) {
        std::wstring full (path);
        size_t sep = full.find_last_of (L'\\');
        exe_base = (sep != std::wstring::npos) ? full.substr (sep + 1) : full;
      }
      CloseHandle (proc);
    }
  }
  return is_native_edge_popup_process_or_class (exe_base.c_str (), cls, title);
}

static void
dismiss_native_edge_popups_if_visible (void)
{
  if (win_event_hook_is_native_flyout_allowed ())
    return;
  const gint64 now_us = g_get_monotonic_time ();
  HWND fg = GetForegroundWindow ();
  if (is_native_edge_popup_hwnd (fg)) {
    // Send bypassed VK_ESCAPE BEFORE cloaking and NEVER call ShowWindowAsync
    // (fg, SW_HIDE) on a Windows.UI.Core.CoreWindow: hiding an AppContainer
    // CoreWindow causes it to ignore VK_ESCAPE while permanently holding the
    // Win32 foreground lock (which previously broke every subsequent Overview
    // window switch).
    const bool is_core = is_uwp_or_shell_focus_window (fg);
    if (g_last_taskview_esc_us == 0 ||
        (now_us - g_last_taskview_esc_us) >= 140LL * 1000) {
      g_last_taskview_esc_us = now_us;
      send_synthetic_escape_bypassing_hook ();
      g_print ("[touch-edge] dismissed native edge popup via synthetic ESC "
               "(fg=%p cls=%s exe=%s)\n",
               static_cast<void *> (fg), hwnd_class_utf8_diag (fg).c_str (),
               hwnd_process_basename_diag (fg).c_str ());
      for (guint delay_ms : {55u, 150u}) {
        g_timeout_add (
            delay_ms,
            +[] (gpointer) -> gboolean {
              reclaim_overview_focus_after_taskview_dismiss ();
              return G_SOURCE_REMOVE;
            },
            nullptr);
      }
    }
    BOOL cloak = TRUE;
    DwmSetWindowAttribute (fg, DWMWA_CLOAK, &cloak, sizeof (cloak));
    g_overview_cloaked_edge_hwnd = fg;
    if (!is_core)
      ShowWindowAsync (fg, SW_HIDE);
  }
}

static gboolean
taskview_suppress_cleanup_cb (gpointer)
{
  const gint64 now_us = g_get_monotonic_time ();
  const gint64 max_until = std::max (g_suppress_native_taskview_until_us,
                                     g_suppress_native_edge_until_us);
  if (now_us < max_until) {
    const guint rem_ms = static_cast<guint> (
        std::clamp<gint64> ((max_until - now_us) / 1000LL + 10,
                            50, 2500));
    g_taskview_suppress_timer =
        g_timeout_add (rem_ms, taskview_suppress_cleanup_cb, nullptr);
    return G_SOURCE_REMOVE;
  }
  g_taskview_suppress_timer = 0;
  win_event_hook_uncloak_suppressed_taskview ();
  win_event_hook_uncloak_suppressed_edge_popups ();
  if (g_overview_cloaked_taskview_hwnd != nullptr &&
      IsWindow (g_overview_cloaked_taskview_hwnd)) {
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute (g_overview_cloaked_taskview_hwnd, DWMWA_CLOAK,
                           &uncloak, sizeof (uncloak));
  }
  g_overview_cloaked_taskview_hwnd = nullptr;
  if (g_overview_cloaked_edge_hwnd != nullptr &&
      IsWindow (g_overview_cloaked_edge_hwnd)) {
    BOOL uncloak = FALSE;
    DwmSetWindowAttribute (g_overview_cloaked_edge_hwnd, DWMWA_CLOAK,
                           &uncloak, sizeof (uncloak));
  }
  g_overview_cloaked_edge_hwnd = nullptr;
  return G_SOURCE_REMOVE;
}

static void
arm_native_taskview_suppression (gint64 duration_ms)
{
  const gint64 target_us = g_get_monotonic_time () + duration_ms * 1000LL;
  if (target_us > g_suppress_native_taskview_until_us)
    g_suppress_native_taskview_until_us = target_us;
  // Event-driven suppression via win-event-hook.cpp (zero 60ms EnumWindows
  // main-thread polling during Overview animations); schedule a single cleanup
  // timer at window expiry to uncloak any suppressed Task View HWND.
  win_event_hook_suppress_native_taskview (static_cast<DWORD> (duration_ms));
  if (g_taskview_suppress_timer == 0) {
    const guint delay_ms =
        static_cast<guint> (std::clamp<gint64> (duration_ms + 20, 60, 3000));
    g_taskview_suppress_timer =
        g_timeout_add (delay_ms, taskview_suppress_cleanup_cb, nullptr);
  }
}

static void
arm_native_edge_popup_suppression (gint64 duration_ms)
{
  const gint64 target_us = g_get_monotonic_time () + duration_ms * 1000LL;
  if (target_us > g_suppress_native_edge_until_us)
    g_suppress_native_edge_until_us = target_us;
  win_event_hook_suppress_edge_shell_popups (static_cast<DWORD> (duration_ms));
  if (g_taskview_suppress_timer == 0) {
    const guint delay_ms =
        static_cast<guint> (std::clamp<gint64> (duration_ms + 20, 60, 3000));
    g_taskview_suppress_timer =
        g_timeout_add (delay_ms, taskview_suppress_cleanup_cb, nullptr);
  }
}

static void
invoke_native_touch_keyboard_best_effort (void)
{
  static gint64 s_last_invoke_us = 0;
  const gint64 now_us = g_get_monotonic_time ();
  if (s_last_invoke_us > 0 && (now_us - s_last_invoke_us) < 700000)
    return;
  s_last_invoke_us = now_us;

  // Defer 60ms so focus_overview_for_search() finishes placing Win32 focus on
  // m_hwnd / m_search before Windows pops up TextInputHost.exe.
  g_timeout_add (
      60,
      +[] (gpointer) -> gboolean {
        if (!overview_active ())
          return G_SOURCE_REMOVE;
        if (is_touch_keyboard_visible_now ()) {
          g_print ("[ov-kbd] touch keyboard already visible\n");
          return G_SOURCE_REMOVE;
        }
        const bool tip_host_present =
            (FindWindowW (L"IPTip_Main_Window", nullptr) != nullptr);
        HRESULT hr = E_FAIL;
        if (tip_host_present && try_toggle_touch_keyboard_com (&hr)) {
          g_print ("[ov-kbd] ITipInvocation::Toggle ok (host present)\n");
          return G_SOURCE_REMOVE;
        }
        // Cold-start TabTip.exe in Medium IL (user desktop session) so
        // TextInputHost.exe launches and appears reliably even when winome.exe
        // runs elevated (High IL).
        static const wchar_t *kTabTipPath =
            L"C:\\Program Files\\Common Files\\Microsoft Shared\\ink\\TabTip.exe";
        bool launched = false;
        if (GetFileAttributesW (kTabTipPath) != INVALID_FILE_ATTRIBUTES) {
          launched = shell_execute_deelevated (kTabTipPath, L"", L"",
                                               SW_SHOWNORMAL);
          if (!launched) {
            launched = (reinterpret_cast<INT_PTR> (ShellExecuteW (
                            nullptr, L"open", kTabTipPath, nullptr, nullptr,
                            SW_SHOWNORMAL)) > 32);
          }
        }
        g_print ("[ov-kbd] TabTip launch=%d (prev_host=%d com_hr=0x%08lx)\n",
                 launched ? 1 : 0, tip_host_present ? 1 : 0,
                 static_cast<unsigned long> (hr));
        if (launched) {
          // If TabTip.exe cold-started silently without popping up, toggle it
          // open once its COM server finishes initializing.
          g_timeout_add (
              350,
              +[] (gpointer) -> gboolean {
                if (!overview_active () || is_touch_keyboard_visible_now ())
                  return G_SOURCE_REMOVE;
                HRESULT hr2 = E_FAIL;
                const bool ok2 = try_toggle_touch_keyboard_com (&hr2);
                g_print ("[ov-kbd] post-launch Toggle ok=%d hr=0x%08lx\n",
                         ok2 ? 1 : 0, static_cast<unsigned long> (hr2));
                return G_SOURCE_REMOVE;
              },
              nullptr);
        }
        return G_SOURCE_REMOVE;
      },
      nullptr);
}

static void
sync_raw_hid_touch_registration (void)
{
  HWND want = nullptr;
  if (get_config ().touch_gestures_enabled && g_global_touch_enabled) {
    if (g_global_touch_ctrl_hwnd != nullptr &&
        IsWindow (g_global_touch_ctrl_hwnd)) {
      want = g_global_touch_ctrl_hwnd;
    } else if (OverviewView *open = find_any_open_view ()) {
      if (open->m_hwnd != nullptr && IsWindow (open->m_hwnd))
        want = open->m_hwnd;
    }
  }
  if (want == g_raw_touch_hwnd)
    return;

  RAWINPUTDEVICE rid{};
  rid.usUsagePage = 0x000Du;  // HID_USAGE_PAGE_DIGITIZER
  rid.usUsage = 0x0004u;      // HID_USAGE_DIGITIZER_TOUCH_SCREEN
  if (want != nullptr) {
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = want;
    if (RegisterRawInputDevices (&rid, 1, sizeof (rid))) {
      g_raw_touch_hwnd = want;
      g_print ("[touch-desk] global raw-hid touchscreen listener ready hwnd=%p\n",
               static_cast<void *> (want));
      for (auto &kv : g_raw_hid_devs) {
        kv.second.reset_swipe ();
        kv.second.tracker.reset ();
        kv.second.pending_frame.clear ();
        kv.second.expected_in_frame = 0;
        kv.second.seen_in_frame = 0;
      }
    }
  } else if (g_raw_touch_hwnd != nullptr) {
    rid.dwFlags = RIDEV_REMOVE;
    rid.hwndTarget = nullptr;
    RegisterRawInputDevices (&rid, 1, sizeof (rid));
    g_raw_touch_hwnd = nullptr;
    for (auto &kv : g_raw_hid_devs) {
      kv.second.reset_swipe ();
      kv.second.tracker.reset ();
      kv.second.pending_frame.clear ();
      kv.second.expected_in_frame = 0;
      kv.second.seen_in_frame = 0;
    }
  }
}

// Fallback handler for Windows touchscreens / virtual tablet displays that
// promote two-finger touch pans into WM_GESTURE (GID_PAN = 4).
static bool
handle_overview_win32_gesture (OverviewView *v, LPARAM lParam)
{
  if (v == nullptr || !get_config ().touch_gestures_enabled || !v->m_placed ||
      v->m_target_state == ControlsState::HIDDEN || v->m_search_mode ||
      v->m_folder_dialog_open) {
    return false;
  }
  struct WinGestureInfoMinimal {
    UINT cbSize;
    DWORD dwFlags;
    DWORD dwID;
    HWND hwndTarget;
    POINTS ptsLocation;
    DWORD dwInstanceID;
    DWORD dwSequenceID;
    ULONGLONG ullArguments;
    UINT cbExtraArgs;
  };
  using GetGestureInfoFn = BOOL (WINAPI *) (HANDLE, WinGestureInfoMinimal *);
  using CloseGestureInfoFn = BOOL (WINAPI *) (HANDLE);
  static GetGestureInfoFn s_get_gi = reinterpret_cast<GetGestureInfoFn> (
      reinterpret_cast<void *> (
          GetProcAddress (GetModuleHandleW (L"user32.dll"), "GetGestureInfo")));
  static CloseGestureInfoFn s_close_gi = reinterpret_cast<CloseGestureInfoFn> (
      reinterpret_cast<void *> (
          GetProcAddress (GetModuleHandleW (L"user32.dll"),
                          "CloseGestureInfoHandle")));
  if (s_get_gi == nullptr)
    return false;
  WinGestureInfoMinimal gi{};
  gi.cbSize = sizeof (gi);
  if (!s_get_gi (reinterpret_cast<HANDLE> (lParam), &gi))
    return false;
  static constexpr DWORD kGidPan = 4u;
  static constexpr DWORD kGfBegin = 0x00000001u;
  static constexpr DWORD kGfEnd = 0x00000004u;
  if (gi.dwID != kGidPan)
    return false;

  const gint64 now_us = g_get_monotonic_time ();
  const POINT cur_pt{static_cast<LONG> (gi.ptsLocation.x),
                     static_cast<LONG> (gi.ptsLocation.y)};
  if ((gi.dwFlags & kGfBegin) != 0 || !v->m_gesture_pan_active) {
    v->m_gesture_pan_active = true;
    v->m_gesture_pan_dispatched = false;
    v->m_gesture_pan_start = cur_pt;
    v->enter_multi_touch_lock (now_us);
  }
  const int scale =
      v->m_window != nullptr
          ? std::max (gtk_widget_get_scale_factor (v->m_window), 1)
          : 1;
  const double dx = static_cast<double> (cur_pt.x - v->m_gesture_pan_start.x);
  const double dy = static_cast<double> (cur_pt.y - v->m_gesture_pan_start.y);
  v->m_touch_multi_lock_until_us =
      now_us + (((gi.dwFlags & kGfEnd) != 0) ? 450000 : 750000);

  if (!v->m_gesture_pan_dispatched && !v->m_touch_multi_dispatched &&
      (v->m_last_touch_swipe_us == 0 ||
       (now_us - v->m_last_touch_swipe_us) >= 220000)) {
    const auto action = resolve_overview_two_finger_swipe (
        dx, dy, scale, v->m_app_grid_mode);
    if (action != OverviewTouchSwipeAction::None) {
      v->m_gesture_pan_dispatched = true;
      v->m_touch_multi_dispatched = true;
      const bool handled = v->dispatch_overview_touch_action (action, now_us);
      g_print ("[ov-touch] wm_gesture pan act=%d handled=%d dx=%.0f dy=%.0f\n",
               static_cast<int> (action), handled ? 1 : 0, dx, dy);
    }
  }
  if ((gi.dwFlags & kGfEnd) != 0) {
    v->m_gesture_pan_active = false;
    v->m_gesture_pan_dispatched = false;
  }
  if (s_close_gi != nullptr)
    s_close_gi (reinterpret_cast<HANDLE> (lParam));
  return true;
}

static LRESULT CALLBACK
overview_subclass_wndproc (HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  if (msg == WM_ERASEBKGND)
    return 1;
  if (msg == winome::kWmTabletQuerySystemGestureStatus)
    return static_cast<LRESULT> (winome::kTabletDisableSystemGestures);
  // Suppress touch-synthesized WM_RBUTTONDOWN / WM_RBUTTONUP generated by
  // Windows' legacy Press-and-Hold on finger release (MI_WP_SIGNATURE
  // 0xFF515700); real mouse right-clicks do not carry this signature.
  if ((msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) &&
      ((static_cast<ULONG_PTR> (GetMessageExtraInfo ()) & 0xFFFFFF00UL) ==
       0xFF515700UL)) {
    return 0;
  }
  if (winome::should_filter_synthetic_unlock_key (msg, wParam))
    return 0;
  if (msg == WM_STYLECHANGING && wParam == static_cast<WPARAM> (GWL_EXSTYLE) &&
      lParam != 0) {
    auto *ss = reinterpret_cast<STYLESTRUCT *> (lParam);
    ss->styleNew = (static_cast<LONG_PTR> (ss->styleNew) | WS_EX_TOOLWINDOW) &
                   ~(WS_EX_NOACTIVATE | WS_EX_APPWINDOW);
  }

  OverviewView *v = reinterpret_cast<OverviewView *> (
      GetPropW (hwnd, kOverviewViewProp));

  // While synthetic touch drag is actively driving GTK4 directly, suppress any
  // late touch-synthesized Win32 mouse messages AND WM_CAPTURECHANGED from
  // DefWindowProcW so Windows never emits GDK_GRAB_BROKEN and cancels the drag.
  if (v != nullptr && v->m_wmptr_synth_drag && msg == WM_CAPTURECHANGED)
    return 0;
  if (v != nullptr &&
      ((static_cast<ULONG_PTR> (GetMessageExtraInfo ()) & 0xFFFFFF00UL) ==
       0xFF515700UL)) {
    if (v->m_wmptr_synth_drag &&
        (msg == WM_LBUTTONDOWN || msg == WM_MOUSEMOVE || msg == WM_LBUTTONUP)) {
      return 0;
    }
    if (!v->m_wmptr_synth_drag &&
        (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) &&
        (v->m_wmptr_lp_menu_opened ||
         (v->m_wmptr_lp_up_us > 0 &&
          (g_get_monotonic_time () - v->m_wmptr_lp_up_us) < 400000))) {
      return 0;
    }
  }

  if (msg == WM_INPUT) {
    handle_overview_raw_hid_touch (lParam);
  }
  if (v != nullptr &&
      (msg == 0x0245u || msg == 0x0246u || msg == 0x0247u || msg == 0x024Cu)) {
    if (handle_overview_win32_touch_pointer (v, hwnd, msg, wParam, lParam))
      return 0;
  }
  if (v != nullptr && msg == 0x0119u /* WM_GESTURE */) {
    if (handle_overview_win32_gesture (v, lParam))
      return 0;
  }

  if (msg == WM_MOUSEACTIVATE && v != nullptr && overview_active () &&
      v->m_target_state != ControlsState::HIDDEN) {
    if (winome_shell_panel_top_popover_hwnd () != nullptr)
      return MA_NOACTIVATEANDEAT;
    return MA_ACTIVATE;
  }

  if (msg == WM_WINDOWPOSCHANGING && lParam != 0) {
    auto *wp = reinterpret_cast<WINDOWPOS *> (lParam);
    HWND active_panel = v != nullptr ? v->panel_hwnd_for_view () : g_panel_hwnd;
    if (!ShellLayerManager::instance ().is_committing () &&
        (GetWindowLongPtrW (hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0 &&
        (wp->flags & SWP_NOZORDER) == 0) {
      HWND own_overlay =
          (v != nullptr) ? v->lowest_dcomp_overlay_hwnd () : nullptr;
      const bool dcomp_topmost_vis = (own_overlay != nullptr);
      bool override_z = false;
      HWND clamped = winome::resolve_overview_dcomp_insert_after (
          wp->hwndInsertAfter, own_overlay, dcomp_topmost_vis, &override_z);
      if (dcomp_topmost_vis) {
        if (override_z) {
          wp->hwndInsertAfter = clamped;
          wp->flags |= SWP_NOOWNERZORDER;
        }
      } else if (active_panel != nullptr && IsWindow (active_panel) &&
                 IsWindowVisible (active_panel) &&
                 (GetWindowLongPtrW (active_panel, GWL_EXSTYLE) &
                  WS_EX_TOPMOST) != 0) {
        HWND folder_hwnd = active_folder_hwnd ();
        HWND l5_h = l5_chrome_hwnd ();
        HWND allowed_anchor = active_panel;
        HWND chrome_layers[] = {folder_hwnd, g_chrome_hwnd, l5_h};
        for (HWND h : chrome_layers) {
          if (is_visible_hwnd (h) &&
              (GetWindowLongPtrW (h, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
            allowed_anchor = h;
          }
        }
        if (wp->hwndInsertAfter != active_panel &&
            wp->hwndInsertAfter != folder_hwnd &&
            wp->hwndInsertAfter != g_chrome_hwnd &&
            wp->hwndInsertAfter != l5_h &&
            wp->hwndInsertAfter != g_drag_ghost_hwnd &&
            !is_any_panel_hwnd (wp->hwndInsertAfter) &&
            !is_any_overview_view_hwnd (wp->hwndInsertAfter)) {
          wp->hwndInsertAfter = allowed_anchor;
          wp->flags |= SWP_NOOWNERZORDER;
        }
      }
    }
    if (v != nullptr && (wp->flags & SWP_HIDEWINDOW) == 0 &&
        (IsWindowVisible (hwnd) || (wp->flags & SWP_SHOWWINDOW) != 0) &&
        v->m_want_hwnd_rect.right > v->m_want_hwnd_rect.left &&
        v->m_want_hwnd_rect.bottom > v->m_want_hwnd_rect.top) {
      RECT cur_rect{};
      const bool has_cur_rect = GetWindowRect (hwnd, &cur_rect) != FALSE;
      RECT eff_rect{};
      const bool has_eff_rect = winome::resolve_panel_windowpos_rect (
          cur_rect, has_cur_rect, wp->x, wp->y, wp->cx, wp->cy, wp->flags,
          &eff_rect);
      if (!has_eff_rect || !EqualRect (&eff_rect, &v->m_want_hwnd_rect)) {
        const RECT &want = v->m_want_hwnd_rect;
        const int want_w = want.right - want.left;
        const int want_h = want.bottom - want.top;
        const bool need_move =
            !has_cur_rect || (wp->flags & SWP_NOMOVE) == 0 ||
            cur_rect.left != want.left || cur_rect.top != want.top;
        const bool need_size =
            !has_cur_rect || (wp->flags & SWP_NOSIZE) == 0 ||
            (cur_rect.right - cur_rect.left) != want_w ||
            (cur_rect.bottom - cur_rect.top) != want_h;
        if (need_move) {
          wp->x = want.left;
          wp->y = want.top;
          wp->flags &= ~SWP_NOMOVE;
        }
        if (need_size) {
          wp->cx = want_w;
          wp->cy = want_h;
          wp->flags &= ~SWP_NOSIZE;
        }
      }
    }
  }
  if (v != nullptr && is_overview_ime_activation_message (msg, wParam) &&
      v->can_auto_focus_overview_search ()) {
    const bool was_dormant =
        v->m_search != nullptr &&
        gtk_widget_has_css_class (v->m_search, "search-dormant");
    const bool was_focused = v->is_search_focused ();
    v->set_search_dormant (false);
    if (msg == WM_KEYDOWN && wParam == VK_PROCESSKEY &&
        !v->is_search_focused () && !v->m_search_preedit_active) {
      v->ensure_search_entry_focus ();
    }
    if (was_dormant || !was_focused) {
      g_print ("[ov-ime] mon=%p msg=0x%x wp=0x%llx was_dormant=%d was_focus=%d now_focus=%d\n",
               static_cast<void *> (v->m_monitor), msg,
               static_cast<unsigned long long> (wParam),
               was_dormant ? 1 : 0, was_focused ? 1 : 0,
               v->is_search_focused () ? 1 : 0);
    }
  }
  if (v != nullptr && (msg == WM_SYSCHAR || msg == WM_MENUCHAR) &&
      overview_active () && v->m_target_state != ControlsState::HIDDEN) {
    return (msg == WM_MENUCHAR) ? MAKELRESULT (0, MNC_CLOSE) : 0;
  }

  WNDPROC prop_orig = reinterpret_cast<WNDPROC> (
      GetPropW (hwnd, kOverviewOrigProcProp));
  WNDPROC orig = (prop_orig != nullptr)
                     ? prop_orig
                     : (v != nullptr ? v->m_orig_overview_wndproc : nullptr);
  if (msg == WM_NCDESTROY) {
    RemovePropW (hwnd, kOverviewOrigProcProp);
    RemovePropW (hwnd, kOverviewViewProp);
    if (v != nullptr && hwnd == v->m_hwnd)
      v->m_orig_overview_wndproc = nullptr;
    if (orig != nullptr) {
      if (GetWindowLongPtrW (hwnd, GWLP_WNDPROC) ==
          reinterpret_cast<LONG_PTR> (overview_subclass_wndproc)) {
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

  if (v != nullptr) {
    const bool focus_lost_msg =
        (msg == WM_KILLFOCUS) ||
        (msg == WM_ACTIVATE && LOWORD (wParam) == WA_INACTIVE);
    if (focus_lost_msg && overview_active () && v->m_placed &&
        v->m_target_state != ControlsState::HIDDEN) {
      HWND other = (msg == WM_KILLFOCUS) ? reinterpret_cast<HWND> (wParam)
                                         : reinterpret_cast<HWND> (lParam);
      HWND cur_fg = GetForegroundWindow ();
      // Close any non-autohide overview popover (window HUD / Dash menu /
      // App Grid menu) when focus leaves to a window outside our overview
      // popups so menus never linger when switching to another app or panel.
      HWND owned_pop = find_owned_overview_popup_hwnd ();
      if ((other == nullptr || other != owned_pop) &&
          (cur_fg == nullptr || cur_fg != owned_pop) &&
          cur_fg != hwnd) {
        v->close_window_slot_context_menu ();
        if (v->m_dash != nullptr && overview_dash_has_open_menu (v->m_dash))
          overview_dash_close_menu (v->m_dash);
        if (v->m_app_grid != nullptr && app_grid_has_open_menu (v->m_app_grid))
          app_grid_close_menu (v->m_app_grid);
      }
      // Never fight another OverviewView or Windows' native Touch Keyboard
      // (TextInputHost.exe / TabTip.exe, #34) when focus moves to it.
      // If Win11 native Task View momentarily stole focus right after a
      // 3-finger touchscreen swipe-up, dismiss it and keep Overview focused (#60).
      if (g_get_monotonic_time () <= g_suppress_native_taskview_until_us &&
          (is_native_task_view_hwnd (other) ||
           is_native_task_view_hwnd (cur_fg))) {
        dismiss_native_task_view_if_visible ();
        v->schedule_focus_verify ();
      } else if (!is_any_overview_view_hwnd (other) &&
                 !is_any_overview_view_hwnd (cur_fg) &&
                 !is_touch_keyboard_hwnd (other) &&
                 !is_touch_keyboard_hwnd (cur_fg) &&
                 v == g_focused_view && v->can_auto_focus_overview_search () &&
                 (is_overview_chrome_or_panel_hwnd (other) ||
                  is_overview_chrome_or_panel_hwnd (cur_fg))) {
        v->schedule_focus_verify ();
      }
    } else if ((msg == WM_ACTIVATE && LOWORD (wParam) != WA_INACTIVE) ||
               msg == WM_SETFOCUS) {
      g_focused_view = v;
      g_atomic_can_shift_app_grid.store (
          v->m_target_state == ControlsState::WINDOW_PICKER,
          std::memory_order_release);
      restack_locked ();
      // On WA_CLICKACTIVE (user clicking an unfocused OverviewView, e.g. the
      // secondary monitor), do NOT synchronously hijack GTK focus back to
      // m_search mid-click so the clicked Dash/AppGrid/Slot button receives
      // click 1 cleanly.
      const bool click_activating =
          (msg == WM_ACTIVATE && LOWORD (wParam) == WA_CLICKACTIVE);
      if (!click_activating && v->can_auto_focus_overview_search ())
        v->ensure_search_entry_focus ();
    }
  }
  return res;
}

static void
ensure_overview_subclass (HWND hwnd, OverviewView *view)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  SetPropW (hwnd, kOverviewViewProp, reinterpret_cast<HANDLE> (view));
  if (GetPropW (hwnd, kOverviewOrigProcProp) != nullptr)
    return;
  WNDPROC cur = reinterpret_cast<WNDPROC> (
      GetWindowLongPtrW (hwnd, GWLP_WNDPROC));
  if (cur != nullptr && cur != overview_subclass_wndproc) {
    if (view != nullptr)
      view->m_orig_overview_wndproc = cur;
    SetPropW (hwnd, kOverviewOrigProcProp, reinterpret_cast<HANDLE> (cur));
    SetWindowLongPtrW (hwnd, GWLP_WNDPROC,
                       reinterpret_cast<LONG_PTR> (overview_subclass_wndproc));
  }
}

static void
unsubclass_overview_hwnd (OverviewView *view)
{
  if (view == nullptr)
    return;
  HWND hwnd = view->m_hwnd;
  if (hwnd != nullptr && hwnd == g_raw_touch_hwnd) {
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x000Du;
    rid.usUsage = 0x0004u;
    rid.dwFlags = RIDEV_REMOVE;
    rid.hwndTarget = nullptr;
    RegisterRawInputDevices (&rid, 1, sizeof (rid));
    g_raw_touch_hwnd = nullptr;
  }
  if (hwnd != nullptr && IsWindow (hwnd)) {
    WNDPROC prop_orig = reinterpret_cast<WNDPROC> (
        GetPropW (hwnd, kOverviewOrigProcProp));
    WNDPROC orig =
        prop_orig != nullptr ? prop_orig : view->m_orig_overview_wndproc;
    WNDPROC cur = reinterpret_cast<WNDPROC> (
        GetWindowLongPtrW (hwnd, GWLP_WNDPROC));
    if (orig != nullptr && cur == overview_subclass_wndproc) {
      SetWindowLongPtrW (hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR> (orig));
    }
    RemovePropW (hwnd, kOverviewOrigProcProp);
    RemovePropW (hwnd, kOverviewViewProp);
  }
  view->m_orig_overview_wndproc = nullptr;
}

// --- Unified Z-order across all panels, popovers, chrome & OverviewViews -----

static bool
is_popup_menu_window (HWND h)
{
  if (h == nullptr || !IsWindow (h) || !IsWindowVisible (h) || is_cloaked (h))
    return false;
  if (is_any_panel_hwnd (h) || is_any_overview_view_hwnd (h) ||
      h == g_chrome_hwnd || h == l5_chrome_hwnd () ||
      h == g_drag_ghost_hwnd)
    return false;
  if (is_touch_keyboard_hwnd (h))
    return true;
  RECT r{};
  if (!GetWindowRect (h, &r) || r.right <= r.left || r.bottom <= r.top)
    return false;

  wchar_t cls[128] = L"";
  GetClassNameW (h, cls, 128);
  // Only exempt authentic system/context menus, IME candidate windows, and
  // our own owned popups — never arbitrary third-party topmost floating
  // widgets/PiP windows that would otherwise sit above Overview (#57).
  if (wcscmp (cls, L"#32768") == 0 ||
      wcscmp (cls, L"SysShadow") == 0 ||
      wcscmp (cls, L"IME") == 0 ||
      wcscmp (cls, L"MSCTFIME UI") == 0 ||
      wcscmp (cls, L"CiceroUIWndFrame") == 0 ||
      wcsstr (cls, L"Xaml_WindowedPopupClass") != nullptr ||
      wcsstr (cls, L"PopupHost") != nullptr ||
      wcsstr (cls, L"DropDown") != nullptr) {
    return true;
  }

  DWORD pid = 0;
  GetWindowThreadProcessId (h, &pid);
  if (pid == GetCurrentProcessId ()) {
    HWND owner = GetWindow (h, GW_OWNER);
    if (is_any_overview_view_hwnd (owner) || is_any_panel_hwnd (owner) ||
        (active_folder_hwnd () != nullptr && owner == active_folder_hwnd ())) {
      return true;
    }
  }
  return false;
}

static HWND
find_owned_overview_popup_hwnd (void)
{
  const HWND folder_hwnd = active_folder_hwnd ();
  const DWORD self_pid = GetCurrentProcessId ();
  HWND w = GetTopWindow (nullptr);
  for (int i = 0; w != nullptr && i < 256; ++i, w = GetWindow (w, GW_HWNDNEXT)) {
    if (is_any_panel_hwnd (w) || is_any_overview_view_hwnd (w) ||
        w == g_chrome_hwnd || w == l5_chrome_hwnd () ||
        (folder_hwnd != nullptr && w == folder_hwnd))
      continue;
    if (!IsWindowVisible (w) || is_cloaked (w))
      continue;
    DWORD pid = 0;
    GetWindowThreadProcessId (w, &pid);
    if (pid != self_pid)
      continue;
    HWND owner = GetWindow (w, GW_OWNER);
    if (!is_any_overview_view_hwnd (owner) &&
        (folder_hwnd == nullptr || owner != folder_hwnd))
      continue;
    RECT r{};
    if (!GetWindowRect (w, &r) || r.right <= r.left || r.bottom <= r.top)
      continue;
    return w;
  }
  return nullptr;
}

static HWND
find_lowest_popup_menu_above_panel (HWND panel_hwnd)
{
  if (panel_hwnd == nullptr || !IsWindow (panel_hwnd))
    return nullptr;
  for (HWND prev = GetWindow (panel_hwnd, GW_HWNDPREV); prev != nullptr;
       prev = GetWindow (prev, GW_HWNDPREV)) {
    if (is_popup_menu_window (prev))
      return prev;
  }
  return nullptr;
}

static std::vector<HWND>
collect_visible_panels (void)
{
  std::vector<HWND> out;
  auto push_panel_with_mirror = [&] (HWND p) {
    if (!is_visible_hwnd (p))
      return;
    HWND mirror = static_cast<HWND> (winome_shell_panel_mirror_hwnd_for_panel (p));
    if (is_visible_hwnd (mirror) &&
        std::find (out.begin (), out.end (), mirror) == out.end ()) {
      out.push_back (mirror);
    }
    if (std::find (out.begin (), out.end (), p) == out.end ())
      out.push_back (p);
  };
  const auto monitors = enumerate_monitors ();
  for (const auto &m : monitors)
    push_panel_with_mirror (monitor_manager_panel_for_monitor (m.hmonitor));
  push_panel_with_mirror (g_panel_hwnd);
  return out;
}

static std::vector<HWND>
collect_visible_overviews (void)
{
  std::vector<HWND> out;
  auto push_view = [&] (OverviewView *v) {
    if (v == nullptr)
      return;
    HWND dh = v->dcomp_hwnd ();
    if (is_visible_hwnd (dh) &&
        std::find (out.begin (), out.end (), dh) == out.end ()) {
      out.push_back (dh);
    }
    HWND lh = v->live_wp_hwnd ();
    if (is_visible_hwnd (lh) &&
        std::find (out.begin (), out.end (), lh) == out.end ()) {
      out.push_back (lh);
    }
    if (is_visible_hwnd (v->m_hwnd) &&
        std::find (out.begin (), out.end (), v->m_hwnd) == out.end ()) {
      out.push_back (v->m_hwnd);
    }
  };
  if (g_focused_view != nullptr)
    push_view (g_focused_view);
  for (const auto &up : g_views) {
    if (up)
      push_view (up.get ());
  }
  return out;
}

static void
dump_zorder (OverviewView *v, const char *tag)
{
  HWND panel = view_panel_hwnd (v);
  if (panel == nullptr)
    panel = g_panel_hwnd;
  HWND overview = view_hwnd (v);
  HWND popover = static_cast<HWND> (winome_shell_panel_top_popover_hwnd ());

  int pos_panel = -1, pos_overview = -1, pos_popover = -1, pos_chrome = -1,
      pos_caption = -1;

  HWND wnd = GetTopWindow (nullptr);
  for (int i = 0; wnd != nullptr && i < 48; ++i) {
    if (wnd == popover) pos_popover = i;
    if (wnd == panel) pos_panel = i;
    if (wnd == overview) pos_overview = i;
    if (wnd == g_chrome_hwnd) pos_chrome = i;
    if (wnd == l5_chrome_hwnd ()) pos_caption = i;
    wnd = GetWindow (wnd, GW_HWNDNEXT);
  }

  const bool ok =
      (panel == nullptr && pos_overview >= 0) ||
      (pos_panel >= 0 && pos_overview >= 0 && pos_panel < pos_overview);
  g_print ("[zorder:%s mon=%p] panel@%d overview@%d popover@%d chrome@%d caption@%d contract=%s\n",
           tag, static_cast<void *> (v != nullptr ? v->m_monitor : nullptr),
           pos_panel, pos_overview, pos_popover, pos_chrome, pos_caption,
           ok ? "OK" : "BROKEN");
}

static bool
zorder_drifted (const std::vector<HWND> &panels,
                const std::vector<HWND> &overviews)
{
  if (panels.empty () && overviews.empty ())
    return false;

  std::vector<HWND> chain;
  chain.reserve (panels.size () + overviews.size () + 7);

  HWND osd_h = static_cast<HWND> (winome::osd_hwnd ());
  const bool has_osd = is_visible_hwnd (osd_h);
  if (has_osd)
    chain.push_back (osd_h);

  HWND panel_popover =
      static_cast<HWND> (winome_shell_panel_top_popover_hwnd ());
  HWND ov_popup = !overviews.empty () ? find_owned_overview_popup_hwnd () : nullptr;
  if (ov_popup == panel_popover)
    ov_popup = nullptr;
  HWND fg_hwnd = GetForegroundWindow ();
  if (panel_popover != nullptr && ov_popup != nullptr) {
    if (fg_hwnd == ov_popup) {
      chain.push_back (ov_popup);
      chain.push_back (panel_popover);
    } else {
      chain.push_back (panel_popover);
      chain.push_back (ov_popup);
    }
  } else if (panel_popover != nullptr) {
    chain.push_back (panel_popover);
  } else if (ov_popup != nullptr) {
    chain.push_back (ov_popup);
  }
  for (HWND p : panels)
    chain.push_back (p);
  HWND folder_hwnd = active_folder_hwnd ();
  if (is_visible_hwnd (folder_hwnd))
    chain.push_back (folder_hwnd);
  if (is_visible_hwnd (g_chrome_hwnd))
    chain.push_back (g_chrome_hwnd);
  if (is_visible_hwnd (l5_chrome_hwnd ()))
    chain.push_back (l5_chrome_hwnd ());
  for (HWND ov : overviews)
    chain.push_back (ov);

  for (HWND h : chain) {
    if ((GetWindowLongPtrW (h, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0)
      return true;
  }
  for (size_t i = 1; i < chain.size (); ++i) {
    if (GetWindow (chain[i], GW_HWNDPREV) != chain[i - 1])
      return true;
  }
  // Always audit unauthorized windows sitting above chain[0] — even when top
  // panels are hidden or an OSD/popover sits at the top of the chain (#57).
  if (!chain.empty ()) {
    for (HWND prev = GetWindow (chain[0], GW_HWNDPREV); prev != nullptr;
         prev = GetWindow (prev, GW_HWNDPREV)) {
      if (is_popup_menu_window (prev) || is_any_panel_hwnd (prev) ||
          is_any_overview_view_hwnd (prev) ||
          ShellLayerManager::instance ().is_registered (prev) ||
          (osd_h != nullptr && prev == osd_h) ||
          std::find (chain.begin (), chain.end (), prev) != chain.end ())
        continue;
      if (IsWindowVisible (prev) && !is_cloaked (prev)) {
        wchar_t cls[128] = L"";
        if (GetClassNameW (prev, cls, 128) > 0 &&
            winome::is_system_zorder_overlay_class (cls)) {
          continue;
        }
        RECT r{};
        if (GetWindowRect (prev, &r) && r.right > r.left && r.bottom > r.top) {
          if (overviews.empty ()) {
            const LONG_PTR prev_ex = GetWindowLongPtrW (prev, GWL_EXSTYLE);
            if ((prev_ex &
                 (WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW)) != 0) {
              continue;
            }
            bool touches_panel = false;
            for (HWND p : panels) {
              RECT pr{};
              RECT inter{};
              if (GetWindowRect (p, &pr) && IntersectRect (&inter, &r, &pr)) {
                touches_panel = true;
                break;
              }
            }
            if (!touches_panel)
              continue;
          }
          return true;
        }
      }
    }
  }
  return false;
}

static void
restack_locked (void)
{
  std::vector<HWND> panels = collect_visible_panels ();
  std::vector<HWND> overviews = collect_visible_overviews ();
  if (panels.empty () && overviews.empty ())
    return;
  if (!zorder_drifted (panels, overviews))
    return;
  winome::sanitize_gdk_gl_backing_windows ();

  auto &layers = ShellLayerManager::instance ();

  HWND osd_h = static_cast<HWND> (winome::osd_hwnd ());
  const bool has_osd = is_visible_hwnd (osd_h);
  if (has_osd) {
    layers.register_window (osd_h, ShellLayerBand::L2_TransientFeedback,
                            MonitorFromWindow (osd_h, MONITOR_DEFAULTTONULL),
                            shell_layer_sub::kL2Osd, /*bump_activation=*/false);
  }

  HWND panel_popover =
      static_cast<HWND> (winome_shell_panel_top_popover_hwnd ());
  HWND ov_popup =
      !overviews.empty () ? find_owned_overview_popup_hwnd () : nullptr;
  if (ov_popup == panel_popover)
    ov_popup = nullptr;
  HWND fg_hwnd = GetForegroundWindow ();
  bool has_popover = false;
  if (is_visible_hwnd (panel_popover)) {
    layers.register_window (
        panel_popover, ShellLayerBand::L3_InteractivePopover,
        MonitorFromWindow (panel_popover, MONITOR_DEFAULTTONULL),
        shell_layer_sub::kL3Popover, /*bump_activation=*/false);
    has_popover = true;
  }
  if (is_visible_hwnd (ov_popup)) {
    layers.register_window (
        ov_popup, ShellLayerBand::L3_InteractivePopover,
        MonitorFromWindow (ov_popup, MONITOR_DEFAULTTONULL),
        shell_layer_sub::kL3Popover, /*bump_activation=*/false);
    has_popover = true;
  }
  if (is_visible_hwnd (panel_popover) && is_visible_hwnd (ov_popup)) {
    if (fg_hwnd == ov_popup)
      layers.touch_activation (ov_popup);
    else
      layers.touch_activation (panel_popover);
  }

  // Sync L4a (panel mirrors) and L4b (panels) per monitor so each monitor's
  // mirror sits directly GW_HWNDPREV of its panel host.
  auto register_panel_pair = [&] (HWND p, HMONITOR mon) {
    if (!is_visible_hwnd (p))
      return;
    if (mon == nullptr)
      mon = MonitorFromWindow (p, MONITOR_DEFAULTTONEAREST);
    HWND mirror =
        static_cast<HWND> (winome_shell_panel_mirror_hwnd_for_panel (p));
    if (is_visible_hwnd (mirror)) {
      layers.register_window (mirror, ShellLayerBand::L4a_PanelMirror, mon, 0,
                              /*bump_activation=*/false);
    }
    layers.register_window (p, ShellLayerBand::L4b_PanelHost, mon, 0,
                            /*bump_activation=*/false);
  };
  const auto monitors = enumerate_monitors ();
  for (const auto &m : monitors)
    register_panel_pair (monitor_manager_panel_for_monitor (m.hmonitor), m.hmonitor);
  register_panel_pair (g_panel_hwnd, nullptr);

  // Sync L5 Overview chrome overlays in canonical sub_order.
  HWND folder_hwnd = active_folder_hwnd ();
  const struct ChromeReg {
    HWND hwnd;
    int sub_order;
  } chrome_regs[] = {
      {folder_hwnd, shell_layer_sub::kL5FolderDialog},
      {g_chrome_hwnd, shell_layer_sub::kL5Chrome},
      {l5_chrome_hwnd (), shell_layer_sub::kL5Icon},
  };
  for (const auto &cr : chrome_regs) {
    if (!is_visible_hwnd (cr.hwnd))
      continue;
    chrome_bind_owner (cr.hwnd);
    layers.register_window (cr.hwnd, ShellLayerBand::L5_OverviewChrome,
                            MonitorFromWindow (cr.hwnd, MONITOR_DEFAULTTONULL),
                            cr.sub_order, /*bump_activation=*/false);
  }

  // Sync L6a (DComp wallpaper) > L6b (Live wallpaper) > L6c (Overview main)
  // per monitor, bumping the focused view's monitor bucket highest.
  auto register_view_layers = [&] (OverviewView *v, bool focused) {
    if (v == nullptr)
      return;
    HMONITOR mon = v->m_monitor;
    if (mon == nullptr && v->m_hwnd != nullptr)
      mon = MonitorFromWindow (v->m_hwnd, MONITOR_DEFAULTTONEAREST);
    HWND dh = v->dcomp_hwnd ();
    if (is_visible_hwnd (dh)) {
      layers.register_window (dh, ShellLayerBand::L6a_OverviewDComp, mon, 0,
                              focused);
    }
    HWND lh = v->live_wp_hwnd ();
    if (is_visible_hwnd (lh)) {
      layers.register_window (lh, ShellLayerBand::L6b_OverviewLiveWallpaper,
                              mon, 0, focused);
    }
    if (is_visible_hwnd (v->m_hwnd)) {
      layers.register_window (v->m_hwnd, ShellLayerBand::L6c_OverviewMain, mon,
                              0, focused);
    }
  };
  for (const auto &up : g_views) {
    if (up && up.get () != g_focused_view)
      register_view_layers (up.get (), false);
  }
  if (g_focused_view != nullptr)
    register_view_layers (g_focused_view, true);

  ShellLayerCommitOptions opts{};
  if (!has_popover && !has_osd && !panels.empty ()) {
    opts.foreign_popup_above_panel =
        find_lowest_popup_menu_above_panel (panels[0]);
  }
  opts.force_reassert_top = true;
  layers.commit_band_order (opts);

  // Keep currently hidden chrome windows tucked behind the lowest visible
  // overview/panel so they never surface ahead of panels on next show.
  HWND bottom_anchor = !overviews.empty () ? overviews.back () : panels.back ();
  if (bottom_anchor != nullptr && IsWindow (bottom_anchor)) {
    for (const auto &cr : chrome_regs) {
      if (cr.hwnd == nullptr || !IsWindow (cr.hwnd) || is_visible_hwnd (cr.hwnd))
        continue;
      chrome_bind_owner (cr.hwnd);
      SetWindowPos (cr.hwnd, bottom_anchor, 0, 0, 0, 0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                        SWP_NOOWNERZORDER);
    }
  }
}

// --- Cross-view drag helpers & global callbacks ------------------------------

static void
set_external_drop_highlight_all (POINT screen_pt, OverviewView *exclude)
{
  for (auto &up : g_views) {
    if (!up || up.get () == exclude)
      continue;
    up->set_external_drop_highlight (screen_pt);
  }
}

static void
clear_external_drop_highlight_all (OverviewView *exclude)
{
  for (auto &up : g_views) {
    if (!up || up.get () == exclude)
      continue;
    up->clear_external_drop_highlight ();
  }
}

static bool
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

static void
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

static bool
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

static void
sync_sibling_views_workspace_switch (OverviewView *origin, int target,
                                     int known_desktop_count)
{
  for (auto &up : g_views) {
    if (!up || up.get () == origin || !up->is_open ())
      continue;
    up->switch_workspace_animated (target, true, known_desktop_count);
  }
}

static void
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

static void
schedule_post_hide_workarea (guint delay_ms)
{
  cancel_post_hide_workarea ();
  g_post_hide_workarea_timer = g_timeout_add_full (
      G_PRIORITY_LOW, delay_ms, post_hide_workarea_cb, nullptr, nullptr);
}

static gboolean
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
        WinomeAppGridClip *clip = WINOME_APP_GRID_CLIP (up->m_app_grid_clip);
        app_grid_clip_cancel_capture (clip);
        // Keep moderate-sized (<=16MB) page-0 caches warm so reopening App
        // Grid stays 60fps instead of falling back to live 24-widget redraws;
        // trim oversized 4K/multi-monitor buffers when idle.
        const int64_t cache_px =
            static_cast<int64_t> (clip->cached_page0_w) *
            static_cast<int64_t> (clip->cached_page0_h) *
            static_cast<int64_t> (std::max (clip->cached_page0_scale, 1)) *
            static_cast<int64_t> (std::max (clip->cached_page0_scale, 1));
        if (cache_px > 4LL * 1024LL * 1024LL) {
          g_clear_object (&clip->cached_page0_tex);
          g_clear_pointer (&clip->cached_page0_cairo, cairo_surface_destroy);
          clip->cached_page0_version = 0;
        }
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

static void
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

static void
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

static void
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
  if (!any_handled && g_global_initialized && !g_in_dynamic_ws_sync &&
      !explicit_growth) {
    schedule_dynamic_workspaces_check (250);
  }
  if (g_global_initialized && has_warm_wallpaper_cache ())
    start_workspace_wallpapers_refresh_async (false, true);
}

static void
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

static bool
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

static void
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

static void
sync_anim_high_res_timer (void)
{
  set_anim_high_res_timer (any_view_animating ());
}

static void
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

static void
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

static void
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

// --- Live window watcher (active ONLY while at least one Overview is open) ---

HWINEVENTHOOK g_live_hook_obj = nullptr;       // DESTROY..HIDE
HWINEVENTHOOK g_live_hook_name = nullptr;      // NAMECHANGE (delayed title ready)
HWINEVENTHOOK g_live_hook_cloak = nullptr;     // CLOAKED..UNCLOAKED
HWINEVENTHOOK g_live_hook_min = nullptr;       // MINIMIZESTART..MINIMIZEEND
HWINEVENTHOOK g_live_hook_movesize = nullptr;  // MOVESIZEEND (non-linked resize/snap)
HWINEVENTHOOK g_live_hook_loc = nullptr;       // LOCATIONCHANGE (maximize/style/bounds)
guint g_live_reconcile_timer = 0;
guint g_live_poll_timer = 0;
bool g_live_watch_active = false;
std::vector<OverviewWindowStamp> g_live_window_stamps;

static std::vector<OverviewWindowStamp>
capture_live_window_stamps (void)
{
  std::vector<OvWindowInfo> windows;
  EnumContext ctx{
      nullptr, RECT{0, 0, 0, 0}, &windows,
      /*vd_filter=*/false,
      /*include_cloaked=*/true,
      /*use_blacklist=*/get_config ().overview_window_blacklist,
      /*filter_monitor=*/false,
  };
  EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));

  constexpr DWORD kFrameStyleMask =
      WS_MAXIMIZE | WS_CAPTION | WS_THICKFRAME | WS_POPUP | WS_BORDER;
  std::vector<OverviewWindowStamp> stamps;
  stamps.reserve (windows.size ());
  for (const OvWindowInfo &w : windows) {
    OverviewWindowStamp s;
    s.hwnd = w.hwnd;
    s.monitor = MonitorFromWindow (w.hwnd, MONITOR_DEFAULTTONEAREST);
    s.minimized = (IsIconic (w.hwnd) != FALSE);
    s.cloaked = window_cloaked_flags (w.hwnd);
    s.maximized = (IsZoomed (w.hwnd) != FALSE);
    s.frame_style =
        static_cast<DWORD> (GetWindowLongPtrW (w.hwnd, GWL_STYLE)) &
        kFrameStyleMask;
    s.workspace = ws::window_workspace (w.hwnd, s.monitor);
    s.frame_rect = w.rect;
    stamps.push_back (s);
  }
  return stamps;
}

static bool
is_live_tracked_hwnd (HWND hwnd)
{
  for (const OverviewWindowStamp &s : g_live_window_stamps) {
    if (s.hwnd == hwnd)
      return true;
  }
  return false;
}

static bool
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

static void reconcile_live_windows_now (void);

static gboolean
live_window_reconcile_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_live_reconcile_timer = 0;
  reconcile_live_windows_now ();
  return G_SOURCE_REMOVE;
}

static void
schedule_live_window_reconcile (guint delay_ms)
{
  if (!g_live_watch_active)
    return;
  if (g_live_reconcile_timer != 0)
    g_source_remove (g_live_reconcile_timer);
  g_live_reconcile_timer =
      g_timeout_add (delay_ms, live_window_reconcile_cb, nullptr);
}

static bool
any_view_visible_or_animating (void)
{
  for (const auto &up : g_views) {
    if (up && up->m_window != nullptr && gtk_widget_get_visible (up->m_window))
      return true;
  }
  return false;
}

static gboolean
live_window_poll_cb (gpointer user_data G_GNUC_UNUSED)
{
  if (!g_live_watch_active) {
    g_live_poll_timer = 0;
    return G_SOURCE_REMOVE;
  }
  if (!overview_any_open ()) {
    if (any_view_visible_or_animating ())
      return G_SOURCE_CONTINUE;
    g_live_poll_timer = 0;
    stop_live_window_watch ();
    return G_SOURCE_REMOVE;
  }
  if (g_live_reconcile_timer != 0)
    return G_SOURCE_CONTINUE;
  reconcile_live_windows_now ();
  return G_SOURCE_CONTINUE;
}

static gint64 g_live_last_ws_switch_us = 0;
static gint64 g_live_last_rebuild_us = 0;

static void
mark_ws_switch_settled_for_live_watch (void)
{
  g_live_last_ws_switch_us = g_get_monotonic_time ();
  if (!g_live_watch_active)
    return;
  if (g_live_reconcile_timer != 0) {
    g_source_remove (g_live_reconcile_timer);
    g_live_reconcile_timer = 0;
  }
  g_live_window_stamps = capture_live_window_stamps ();
}

static bool g_live_stamps_deferred = false;

static void
populate_deferred_live_stamps_if_needed (void)
{
  if (g_live_watch_active && g_live_stamps_deferred && !any_view_animating ()) {
    g_live_window_stamps = capture_live_window_stamps ();
    g_live_stamps_deferred = false;
  }
}

static void
sync_live_window_stamps_after_rebuild (void)
{
  g_live_last_rebuild_us = g_get_monotonic_time ();
  if (!g_live_watch_active)
    return;
  if (g_live_reconcile_timer != 0) {
    g_source_remove (g_live_reconcile_timer);
    g_live_reconcile_timer = 0;
  }
  g_live_stamps_deferred = false;
  g_live_window_stamps = capture_live_window_stamps ();
}

static void
reconcile_live_windows_now (void)
{
  if (!g_live_watch_active)
    return;
  if (!overview_any_open ()) {
    if (!any_view_visible_or_animating ())
      stop_live_window_watch ();
    return;
  }
  if (any_open_view_busy_for_live_refresh ()) {
    schedule_live_window_reconcile (120);
    return;
  }
  std::vector<OverviewWindowStamp> current = capture_live_window_stamps ();
  if (g_live_stamps_deferred) {
    g_live_window_stamps = std::move (current);
    g_live_stamps_deferred = false;
    return;
  }
  if (!overview_window_stamps_changed (g_live_window_stamps, current))
    return;
  // Explorer flips DWM_CLOAKED_SHELL (0x2) on windows across desktops right
  // after an Overview workspace switch or dynamic workspace rebuild. If ONLY
  // shell-cloak bits changed within 1200ms of our own switch/rebuild, absorb
  // the updated stamps without firing a spurious full overview rebuild.
  const gint64 now_us = g_get_monotonic_time ();
  const bool recent_ws_or_rebuild =
      (g_live_last_ws_switch_us > 0 &&
       (now_us - g_live_last_ws_switch_us) < 1200LL * 1000LL) ||
      (g_live_last_rebuild_us > 0 &&
       (now_us - g_live_last_rebuild_us) < 1200LL * 1000LL);
  if (recent_ws_or_rebuild &&
      !overview_window_stamps_changed_ignoring_shell_cloak (
          g_live_window_stamps, current)) {
    g_live_window_stamps = std::move (current);
    return;
  }
  g_print ("[ov-live] refresh windows %zu -> %zu\n",
           g_live_window_stamps.size (), current.size ());
  g_live_window_stamps = std::move (current);
  overview_refresh_all_open ();
}

static void CALLBACK
on_overview_live_window_event (HWINEVENTHOOK hook G_GNUC_UNUSED,
                               DWORD event,
                               HWND hwnd,
                               LONG idObject,
                               LONG idChild,
                               DWORD idEventThread G_GNUC_UNUSED,
                               DWORD dwmsEventTime G_GNUC_UNUSED)
{
  if (!g_live_watch_active || !overview_any_open () || hwnd == nullptr ||
      idObject != OBJID_WINDOW || idChild != CHILDID_SELF) {
    return;
  }

  if (event == EVENT_OBJECT_DESTROY) {
    if (is_live_tracked_hwnd (hwnd))
      schedule_live_window_reconcile (120);
    return;
  }

  if (is_our_process (hwnd))
    return;
  if ((GetWindowLongPtrW (hwnd, GWL_STYLE) & WS_CHILD) != 0)
    return;

  if (is_live_tracked_hwnd (hwnd)) {
    // Routine title updates on already-tracked windows (e.g. browser tabs)
    // do not alter window membership or preview layout.
    if (event == EVENT_OBJECT_NAMECHANGE)
      return;
    if (event == EVENT_OBJECT_LOCATIONCHANGE) {
      // Only debounce geometry/style updates for windows on a monitor that is
      // NOT covered by an open Overview (non-linked multi-monitor editing
      // while another display is peeking/showing Overview).
      HMONITOR wmon = MonitorFromWindow (hwnd, MONITOR_DEFAULTTONEAREST);
      if (wmon != nullptr && find_open_view (wmon) == nullptr)
        schedule_live_window_reconcile (180);
      return;
    }
    if (event == EVENT_SYSTEM_MOVESIZEEND) {
      schedule_live_window_reconcile (120);
      return;
    }
    if (event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_UNCLOAKED)
      restack_locked ();
    schedule_live_window_reconcile (120);
    return;
  }

  if (event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_UNCLOAKED ||
      event == EVENT_OBJECT_NAMECHANGE || event == EVENT_SYSTEM_MINIMIZEEND) {
    if (IsWindowVisible (hwnd) &&
        (GetWindowLongPtrW (hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0) {
      if (event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_UNCLOAKED)
        restack_locked ();
      schedule_live_window_reconcile (120);
    }
  }
}

static void
start_live_window_watch (void)
{
  if (g_live_watch_active)
    return;
  g_live_watch_active = true;
  if (any_view_animating ()) {
    // Avoid a redundant synchronous EnumWindows + DWM attribute pass right
    // inside Overview open setup; WinEvent hooks arm immediately and stamps
    // materialize once the 250ms open animation settles.
    g_live_window_stamps.clear ();
    g_live_stamps_deferred = true;
  } else {
    g_live_window_stamps = capture_live_window_stamps ();
    g_live_stamps_deferred = false;
  }

  const DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
  g_live_hook_obj = SetWinEventHook (EVENT_OBJECT_DESTROY, EVENT_OBJECT_HIDE,
                                     nullptr, on_overview_live_window_event,
                                     0, 0, flags);
  g_live_hook_name = SetWinEventHook (EVENT_OBJECT_NAMECHANGE,
                                      EVENT_OBJECT_NAMECHANGE, nullptr,
                                      on_overview_live_window_event, 0, 0,
                                      flags);
  g_live_hook_cloak = SetWinEventHook (EVENT_OBJECT_CLOAKED,
                                       EVENT_OBJECT_UNCLOAKED, nullptr,
                                       on_overview_live_window_event, 0, 0,
                                       flags);
  g_live_hook_min = SetWinEventHook (EVENT_SYSTEM_MINIMIZESTART,
                                     EVENT_SYSTEM_MINIMIZEEND, nullptr,
                                     on_overview_live_window_event, 0, 0,
                                     flags);
  g_live_hook_movesize = SetWinEventHook (EVENT_SYSTEM_MOVESIZEEND,
                                          EVENT_SYSTEM_MOVESIZEEND, nullptr,
                                          on_overview_live_window_event, 0, 0,
                                          flags);
  g_live_hook_loc = SetWinEventHook (EVENT_OBJECT_LOCATIONCHANGE,
                                     EVENT_OBJECT_LOCATIONCHANGE, nullptr,
                                     on_overview_live_window_event, 0, 0,
                                     flags);
  if (g_live_poll_timer == 0)
    g_live_poll_timer = g_timeout_add (750, live_window_poll_cb, nullptr);
  g_print ("[ov-live] watch start windows=%zu hooks=%d%d%d%d%d%d\n",
           g_live_window_stamps.size (),
           g_live_hook_obj != nullptr ? 1 : 0,
           g_live_hook_name != nullptr ? 1 : 0,
           g_live_hook_cloak != nullptr ? 1 : 0,
           g_live_hook_min != nullptr ? 1 : 0,
           g_live_hook_movesize != nullptr ? 1 : 0,
           g_live_hook_loc != nullptr ? 1 : 0);
}

static void
stop_live_window_watch (void)
{
  const bool was_active = g_live_watch_active;
  g_live_watch_active = false;
  if (g_live_reconcile_timer != 0) {
    g_source_remove (g_live_reconcile_timer);
    g_live_reconcile_timer = 0;
  }
  if (g_live_poll_timer != 0) {
    g_source_remove (g_live_poll_timer);
    g_live_poll_timer = 0;
  }
  if (g_live_hook_obj != nullptr) {
    UnhookWinEvent (g_live_hook_obj);
    g_live_hook_obj = nullptr;
  }
  if (g_live_hook_name != nullptr) {
    UnhookWinEvent (g_live_hook_name);
    g_live_hook_name = nullptr;
  }
  if (g_live_hook_cloak != nullptr) {
    UnhookWinEvent (g_live_hook_cloak);
    g_live_hook_cloak = nullptr;
  }
  if (g_live_hook_min != nullptr) {
    UnhookWinEvent (g_live_hook_min);
    g_live_hook_min = nullptr;
  }
  if (g_live_hook_movesize != nullptr) {
    UnhookWinEvent (g_live_hook_movesize);
    g_live_hook_movesize = nullptr;
  }
  if (g_live_hook_loc != nullptr) {
    UnhookWinEvent (g_live_hook_loc);
    g_live_hook_loc = nullptr;
  }
  g_live_window_stamps.clear ();
  g_live_stamps_deferred = false;
  if (was_active)
    g_print ("[ov-live] watch stop\n");
}

static void
sync_live_window_watch (bool refresh_if_already_watching)
{
  if (overview_any_open ()) {
    const bool was_active = g_live_watch_active;
    start_live_window_watch ();
    if (was_active && refresh_if_already_watching) {
      if (any_view_animating ()) {
        g_live_stamps_deferred = true;
      } else {
        g_live_stamps_deferred = false;
        g_live_window_stamps = capture_live_window_stamps ();
      }
    }
  } else if (!any_view_visible_or_animating ()) {
    stop_live_window_watch ();
  }
}

static void
refresh_live_window_stamps_if_watching (void)
{
  if (g_live_watch_active)
    g_live_window_stamps = capture_live_window_stamps ();
}

}  // namespace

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
  g_pending_activate_hwnd = nullptr;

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
  if (g_wallpaper_open_validate_timer != 0) {
    g_source_remove (g_wallpaper_open_validate_timer);
    g_wallpaper_open_validate_timer = 0;
  }
  if (g_wallpaper_sync_defer_timer != 0) {
    g_source_remove (g_wallpaper_sync_defer_timer);
    g_wallpaper_sync_defer_timer = 0;
  }
  if (g_touch_lift_suppress_idle != 0) {
    g_source_remove (g_touch_lift_suppress_idle);
    g_touch_lift_suppress_idle = 0;
  }
  g_touch_lift_need_taskview_dismiss = false;
  for (auto &kv : g_raw_hid_devs)
    kv.second.reset_swipe ();
  g_wallpaper_sync_defer_redraw = false;
  g_wallpaper_last_validated_us = 0;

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
  clear_all_wallpaper_caches ();
  g_clear_object (&g_live_wallpaper);
  g_clear_object (&g_live_wallpaper_thumb);
  g_live_wallpaper_bgrx.clear ();
  g_live_wallpaper_bgrx.shrink_to_fit ();
  g_live_wallpaper_bgrx_w = 0;
  g_live_wallpaper_bgrx_h = 0;
  g_live_wallpaper_bgrx_stride = 0;
  winome::dcomp_wallpaper_shutdown ();

  chrome_detach_owners ();
  chrome_cancel_apply (&g_chrome_hooks);
  chrome_disconnect_after_paint (&g_chrome_hooks);
  g_l5_chrome.destroy ();
  drag_ghost_shutdown ();
  g_chrome_target = nullptr;
  g_icon_target = nullptr;
  g_icon_cached_size = 0;
  g_chrome_button = nullptr;
  g_caption_text.clear ();
  g_caption_cached_text.clear ();
  g_caption_w_px = 0;
  g_caption_h_px = 0;
  g_dash_label_cached_text.clear ();
  g_dash_label_owner_view = nullptr;
  g_dash_label_w_px = 0;
  g_dash_label_h_px = 0;
  g_thumb_badges_owner_view = nullptr;
  g_thumb_badges_items.clear ();
  g_thumb_badges_scale = 0;
  g_chrome_hwnd = nullptr;
  GtkWidget *chrome_win = g_chrome_window;
  g_chrome_window = nullptr;
  if (chrome_win != nullptr) gtk_window_destroy (GTK_WINDOW (chrome_win));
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
         hwnd == l5_chrome_hwnd () || hwnd == g_drag_ghost_hwnd;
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
  g_global_touch_ctrl_hwnd = ctrl_hwnd;
  sync_raw_hid_touch_registration ();
}

void
overview_touchscreen_set_enabled (bool enabled)
{
  g_global_touch_enabled = enabled;
  sync_raw_hid_touch_registration ();
}

void
overview_touchscreen_detach (void)
{
  g_global_touch_ctrl_hwnd = nullptr;
  g_global_touch_enabled = false;
  sync_raw_hid_touch_registration ();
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
  g_pending_activate_hwnd = nullptr;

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
      g_pending_activate_hwnd = target;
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
  if (!g_overview_alive || !g_global_initialized ||
      g_wallpaper_refresh_in_flight.load (std::memory_order_acquire)) {
    return;
  }

  static std::wstring s_transcoded_main;
  static std::wstring s_transcoded_000;
  static std::wstring s_cached_image;
  static bool s_paths_init = false;
  if (!s_paths_init) {
    s_paths_init = true;
    wchar_t appdata[MAX_PATH] = {};
    const DWORD len = GetEnvironmentVariableW (L"APPDATA", appdata, MAX_PATH);
    if (len > 0 && len < MAX_PATH - 48) {
      std::wstring base =
          std::wstring (appdata) + L"\\Microsoft\\Windows\\Themes\\";
      s_transcoded_main = base + L"TranscodedWallpaper";
      s_transcoded_000 = base + L"Transcoded_000";
      const int sw = GetSystemMetrics (SM_CXSCREEN);
      const int sh = GetSystemMetrics (SM_CYSCREEN);
      if (sw > 0 && sh > 0) {
        wchar_t ci[96]{};
        std::swprintf (ci, sizeof (ci) / sizeof (ci[0]),
                       L"CachedFiles\\CachedImage_%d_%d_POS4.jpg", sw, sh);
        s_cached_image = base + ci;
      }
    }
  }

  const WallpaperStatSnap main_snap = stat_file_snap (s_transcoded_main);
  const WallpaperStatSnap t000_snap = stat_file_snap (s_transcoded_000);
  const WallpaperStatSnap ci_snap = stat_file_snap (s_cached_image);
  if (!g_has_transcoded_stat_baseline) {
    g_has_transcoded_stat_baseline = true;
    g_last_transcoded_main_stat = main_snap;
    g_last_transcoded_000_stat = t000_snap;
    g_last_cached_image_stat = ci_snap;
    return;
  }

  bool changed = (main_snap != g_last_transcoded_main_stat) ||
                 (t000_snap != g_last_transcoded_000_stat) ||
                 (ci_snap != g_last_cached_image_stat);
  g_last_transcoded_main_stat = main_snap;
  g_last_transcoded_000_stat = t000_snap;
  g_last_cached_image_stat = ci_snap;

  if (!changed && g_has_emitted_wp_baseline &&
      !g_last_emitted_wp_path.empty ()) {
    const WallpaperStatSnap wp_snap = stat_file_snap (g_last_emitted_wp_path);
    if (wp_snap.exists &&
        (wp_snap.mtime.dwLowDateTime != g_last_emitted_wp_mtime.dwLowDateTime ||
         wp_snap.mtime.dwHighDateTime != g_last_emitted_wp_mtime.dwHighDateTime ||
         wp_snap.size != g_last_emitted_wp_size)) {
      changed = true;
    }
  }

  if (changed)
    overview_validate_wallpaper_async ();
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
