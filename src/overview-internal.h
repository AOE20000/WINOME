// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Private internal header shared ONLY among src/overview*.cpp translation
// units (Item #65 Stage 4). External callers must include overview.h only.

#pragma once

#include "overview.h"
#include "overview-secondary.h"
#include "overview-app-grid-clip.h"
#include "overview-chrome-render.h"
#include "overview-drag-ghost.h"
#include "overview-live-watch.h"
#include "overview-native-popups.h"
#include "overview-wallpaper.h"
#include "overview-window-activation.h"
#include "overview-window-enum.h"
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
#include "cairo-utils.h"
#include "gtk-win32-utils.h"
#include "shell-long-press-drag.h"
#include "shell-touch-compat.h"
#include "shell-context-menu.h"
#include "shell-layer-manager.h"
#include "shell-panel.h"
#include "win32-string.h"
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
namespace ov_detail {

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

inline const OvThemeMetrics &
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

inline int close_button_size () { return ov_theme_metrics ().close_btn; }
inline int close_icon_size () { return ov_theme_metrics ().close_ico; }
inline double window_picker_spacing () { return ov_theme_metrics ().picker_spacing; }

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

enum class ControlsState {
  HIDDEN = 0,
  WINDOW_PICKER = 1,
  APP_GRID = 2,
};
constexpr double kGridSlideOffsetPx = 48.0;
constexpr guint kSearchFadeMs = 200;
constexpr guint kSwitchMs = 250;
constexpr int kOverviewPrewarmMaxStep = 6;
constexpr int kIconShadowPad = 6;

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

inline AnimPolicy
current_overview_anim_policy (void)
{
  const WinomeConfig &cfg = get_config ();
  return AnimPolicy::make (cfg.animations_enabled, cfg.animation_speed_percent);
}

inline bool
is_valid_monitor (HMONITOR mon)
{
  if (mon == nullptr)
    return false;
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  return GetMonitorInfoW (mon, &mi) != FALSE;
}

inline bool
is_visible_hwnd (HWND hwnd)
{
  return hwnd != nullptr && IsWindow (hwnd) && IsWindowVisible (hwnd);
}

inline double
ease_out_quad (double t)
{
  return 1.0 - (1.0 - t) * (1.0 - t);
}

inline double
ease_out_sine (double t)
{
  return std::sin (t * G_PI / 2.0);
}

// Clutter.AnimationMode.EASE_OUT_CUBIC (workspace switch scroll).
inline double
ease_out_cubic (double t)
{
  double u = 1.0 - t;
  return 1.0 - u * u * u;
}

// Horizontal slide of a physical-px rect.
inline RECT
translate_rect_x (const RECT &r, LONG dx)
{
  RECT out = r;
  out.left += dx;
  out.right += dx;
  return out;
}

inline RECT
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
inline double
slot_hover_target_scale (const RECT &r, int scale_factor)
{
  double w = r.right - r.left;
  double h = r.bottom - r.top;
  double orig = std::max (w, h);
  if (orig <= 0)
    return 1.0;
  return (orig + kWindowActiveSizeInc * 2.0 * scale_factor) / orig;
}

inline RECT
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


inline int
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
inline RECT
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
inline RECT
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

inline RECT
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

inline RECT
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



inline bool
is_shell_core_window (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  wchar_t cls[64] = {};
  const int n = GetClassNameW (hwnd, cls, 63);
  return n > 0 && wcscmp (cls, L"Windows.UI.Core.CoreWindow") == 0;
}

inline bool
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

inline bool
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


// --- Custom workspace background widget (defined in overview.cpp) ------------
typedef struct {
  GtkWidget parent_instance;
  OverviewView *owner;
} WinomeWorkspaceBg;

typedef struct {
  GtkWidgetClass parent_class;
} WinomeWorkspaceBgClass;

GType winome_workspace_bg_get_type (void);
void winome_workspace_bg_snapshot_impl (WinomeWorkspaceBg *self,
                                        GtkWidget *widget,
                                        GtkSnapshot *snapshot);

#define WINOME_WORKSPACE_BG(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST ((obj), winome_workspace_bg_get_type (), \
                               WinomeWorkspaceBg))

// --- Shared process-wide overview state (defined in overview.cpp) ------------
extern HWND g_panel_hwnd;
extern std::vector<std::unique_ptr<OverviewView>> g_views;
extern OverviewView *g_focused_view;
extern OverviewView *g_chrome_owner_view;
extern OverviewView *g_live_wallpaper_owner;
extern bool g_global_initialized;

extern std::atomic<HMONITOR> g_requested_monitor;
extern HWND g_prev_foreground_hwnd;
extern std::atomic<bool> g_restore_focus_discarded;

extern std::atomic<bool> g_atomic_can_shift_app_grid;
extern std::atomic<bool> g_pending_shift_app_grid;

extern GdkTexture *g_live_wallpaper;
extern GdkTexture *g_live_wallpaper_thumb;
extern bool g_using_live_wallpaper;
extern uint64_t g_live_wallpaper_seq;
extern std::vector<uint8_t> g_live_wallpaper_bgrx;
extern int g_live_wallpaper_bgrx_w;
extern int g_live_wallpaper_bgrx_h;
extern int g_live_wallpaper_bgrx_stride;
extern bool g_live_wallpaper_gpu_active;
extern int g_live_wallpaper_gpu_w;
extern int g_live_wallpaper_gpu_h;
extern uint64_t g_live_wallpaper_gpu_seq;
extern std::atomic<uint64_t> g_next_gpu_surface_id;

extern bool g_last_overview_linked;
extern bool g_suppress_ws_change_rebuild;
extern HWND g_ext_drag_hwnd;
extern RECT g_ext_drag_start_rect;
extern guint g_dyn_ws_startup_timer;
extern guint g_dash_resync_timer;
extern guint g_idle_trim_timer;
extern guint g_prewarm_timer;
extern int g_prewarm_step;
extern guint g_post_hide_workarea_timer;
extern guint g_app_index_defer_timer;
extern std::shared_ptr<std::atomic<bool>> g_overview_alive;

extern gint64 g_last_touch_input_us;
extern guint g_touch_lift_suppress_idle;
extern bool g_touch_lift_need_taskview_dismiss;

// --- Shared chrome state (defined in overview-chrome.cpp) --------------------
extern GtkWidget *g_chrome_window;
extern GtkWidget *g_chrome_button;
extern HWND g_chrome_hwnd;
extern HWND g_chrome_target;
extern RECT g_chrome_want;
extern DCompOverviewChromeHost g_l5_chrome;
extern std::string g_caption_text;
extern OverviewView *g_dash_label_owner_view;
extern OverviewView *g_thumb_badges_owner_view;

inline HWND
l5_chrome_hwnd (void)
{
  return g_l5_chrome.hwnd ();
}

inline bool
is_any_panel_hwnd (HWND h)
{
  return h != nullptr &&
         (h == g_panel_hwnd || monitor_manager_is_panel_hwnd (h) ||
          winome_shell_panel_is_mirror_hwnd (h));
}

// --- Cross-TU internal functions ---------------------------------------------
// overview.cpp (view registry, coordination, global callbacks):
std::string hwnd_title_utf8 (HWND hwnd);
std::string hwnd_process_name_utf8 (HWND hwnd);
OverviewView *find_view (HMONITOR mon);
OverviewView *find_open_view (HMONITOR mon);
OverviewView *find_any_open_view (OverviewView *exclude = nullptr);
OverviewView *get_or_create_view (HMONITOR mon);
void prune_disconnected_views (void);
bool is_any_overview_view_hwnd (HWND h);
OverviewView *active_chrome_or_focused_view (void);
bool view_can_auto_focus_search (OverviewView *v);
HWND view_hwnd (OverviewView *v);
HWND view_panel_hwnd (OverviewView *v);
HWND active_folder_hwnd (void);
bool is_external_foreground_target (HWND fg);
bool any_view_animating (void);
bool any_open_view_busy_for_live_refresh (void);
bool any_view_visible_or_animating (void);
void set_anim_high_res_timer (bool active);
void sync_anim_high_res_timer (void);
void set_external_drop_highlight_all (POINT screen_pt, OverviewView *exclude);
void clear_external_drop_highlight_all (OverviewView *exclude = nullptr);
bool hit_test_any_open_view (POINT screen_pt, OverviewView *exclude,
                             HMONITOR *out_mon, int *out_ws,
                             bool *out_create_new);
void refresh_other_views_dash (OverviewView *exclude);
bool has_multiple_open_views (void);
void sync_sibling_views_workspace_switch (OverviewView *origin, int target,
                                          int known_desktop_count);
void cancel_post_hide_workarea (void);
void schedule_post_hide_workarea (guint delay_ms);
gboolean overview_idle_trim_cb (gpointer user_data);
void schedule_dash_resync (guint delay_ms = 120);
void schedule_dynamic_workspaces_check (guint delay_ms = 250);
void schedule_overview_prewarm_if_needed (guint delay_ms);
void on_live_wallpaper_gpu_handle (HANDLE local_handle, int width, int height,
                                   uint64_t seq, void *user_data);
void on_live_wallpaper_frame (GdkTexture *full_tex, GdkTexture *thumb_tex,
                              void *user_data);
void on_overview_desktop_changed_global (HMONITOR monitor, int count,
                                         int active_index, void *user_data);
void on_overview_config_changed_global (void *user_data);
void collect_wallpaper_probe_targets (
    std::vector<AsyncMonitorProbeSpec> *out_specs);
void sync_all_open_views_wallpapers (bool redraw_all);
bool app_grid_clip_can_capture (OverviewView *v);
bool app_grid_clip_owner_unobstructed (OverviewView *v);
void app_grid_clip_on_page0_captured (OverviewView *v);

// overview-chrome.cpp:
bool is_overview_chrome_or_panel_hwnd (HWND h);
void ensure_hwnd_topmost (HWND hwnd);
void chrome_bind_owner (HWND hwnd);
void chrome_detach_owners (void);
bool cursor_over_chrome_window (void);
void chrome_init (void);
void chrome_shutdown (void);
void chrome_apply_want (void);
void chrome_hide (void);
void chrome_show_at (OverviewView *v, const RECT &preview_rect);
void window_border_hide (void);
void window_border_show_at (OverviewView *v, const RECT &preview_rect,
                            bool focused);
void icon_hide (void);
void icon_show_at (OverviewView *v, const RECT &preview_rect, HWND target);
void caption_hide (void);
void caption_show_at (OverviewView *v, const RECT &preview_rect);
void dash_label_hide (void);
void dash_label_show_for_view (OverviewView *v, const char *text,
                               double root_cx, double root_tile_top);
void thumb_badges_hide (void);
void thumb_badges_update_for_view (OverviewView *v, double expand);
void overlay_hide_all (void);
void chrome_keep_hover_alive (void);
void chrome_schedule_hover_idle_hide (void);

// overview-touch.cpp:
bool handle_overview_win32_touch_pointer (OverviewView *v, HWND hwnd, UINT msg,
                                          WPARAM wParam, LPARAM lParam);
bool handle_overview_raw_hid_touch (LPARAM lParam);
void sync_raw_hid_touch_registration (void);
void overview_touch_reset_all_swipes (void);
void overview_touch_set_ctrl_hwnd (HWND ctrl_hwnd);
void overview_touch_set_enabled (bool enabled);
void overview_touch_on_hwnd_unsubclassed (HWND hwnd);

// overview-zorder.cpp:
void reclaim_overview_focus_after_taskview_dismiss (void);
bool handle_overview_win32_gesture (OverviewView *v, LPARAM lParam);
void ensure_overview_subclass (HWND hwnd, OverviewView *view);
void unsubclass_overview_hwnd (OverviewView *view);
HWND find_owned_overview_popup_hwnd (void);
void dump_zorder (OverviewView *v, const char *tag);
void restack_locked (void);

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
  bool m_icon_drag_active = false;
  bool m_drag_is_mouse = false;
  bool m_drag_polling_lmb = false;
  winome::LongPressDragState m_drag_lp;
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

  void reset_touch_tracking_state (bool clear_multi_lock = true);

  void enter_multi_touch_lock (gint64 now_us);

  bool dispatch_overview_touch_action (OverviewTouchSwipeAction action, gint64 now_us);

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
  gulong m_overview_paint_id = 0;
  gulong m_overview_after_paint_id = 0;
  bool m_dwm_frame_pending = false;
  bool m_dwm_pending_has_mini = false;
  BYTE m_dwm_pending_mini_opacity = 0;
  gint64 m_anim_tick_cpu_max_us = 0;
  gint64 m_anim_dwm_flush_max_us = 0;
  gint64 m_anim_paint_start_us = 0;
  gint64 m_anim_paint_max_us = 0;
  int m_anim_gtk_paint_count = 0;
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
  int m_kb_focus_slot = -1;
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

  bool is_any_swipe_active () const;

  std::vector<ScaleAnim> m_scale_anims;
  guint m_scale_anim_source = 0;
  int m_last_hovered_slot = -1;
  double m_overlay_opacity = 0.0;
  double m_overlay_from = 0.0, m_overlay_to = 0.0;
  gint64 m_overlay_anim_start = 0;
  guint m_overlay_anim_ms = 0;
  guint m_hover_idle_source = 0;

  // --- Monitor & wallpaper helpers ---
  HMONITOR resolve_monitor () const;

  HWND panel_hwnd_for_view () const;

  int resolve_panel_inset () const;

  bool is_open () const;

  bool is_visible_or_animating () const;

  bool requires_panel_visible () const;

  bool is_busy_for_live_refresh () const;

  HWND dcomp_hwnd () const;

  HWND live_wp_hwnd () const;

  // Lowest visible topmost overlay HWND directly above m_hwnd:
  // live_wp_hwnd (when visible) -> dcomp_hwnd (when visible) -> nullptr.
  HWND lowest_dcomp_overlay_hwnd () const;

  bool is_dcomp_wallpaper_active () const;

  HWND slot_thumb_host_hwnd () const;

  bool is_dcomp_prewarmed () const;

  void prewarm_dcomp_layer ();

  void ensure_dcomp_layer_for_rect (const RECT &ov_rc);

  void set_ws_bg_opacity (double op);

  HWND dcomp_insert_after_anchor () const;

  void set_ws_bg_visible (bool vis);

  bool sync_dcomp_wallpaper_cards ();

  void cancel_thumbs_gpu_prewarm ();

  static gboolean thumbs_gpu_prewarm_cb (gpointer user_data);

  void schedule_thumbs_gpu_prewarm ();

  void preupload_dcomp_app_grid_if_ready ();

  void invalidate_thumbs_gpu_snapshot ();

  void clear_dcomp_transition_overlays (bool commit = true);

  bool capture_thumbs_gpu_snapshot ();

  bool has_valid_thumbs_gpu_snapshot () const;

  bool sync_dcomp_app_grid_overlay (bool commit);

  bool sync_dcomp_thumbs_overlay (bool commit);

  void redraw_ws_bg ();

  void uncloak_if_needed ();

  void cancel_uncloak_fallback ();

  void cancel_vd_cloak_guard ();

  void ensure_overview_visible_on_active_desktop (int reported_active_index = -1);

  void schedule_vd_cloak_guard (guint delay_ms);

  void cancel_finish_hide_backstop ();

  static bool has_closing_sibling_animating (const OverviewView *exclude);

  void finish_hide_coordinated ();

  void complete_open_uncloak (bool skip_restack = false, bool skip_fs_eval = false);

  void try_complete_open_uncloak (bool fallback_timed_out = false);

  void arm_uncloak_after_paint ();

  GUID desktop_guid_for_index (int d) const;

  RECT resolve_monitor_rect () const;

  const WorkspaceWallpaperSlot *slot_for_desktop_index (int d) const;

  // Always return THIS monitor's own wallpaper thumbnail (ignoring any active
  // remote-monitor peek), so Screen 2's workspace pills never borrow Screen 1's
  // wallpaper while Screen 2 is peeking Screen 1.
  GdkTexture *own_wallpaper_thumb_texture (int workspace_index = -1) const;

  GdkTexture *active_wallpaper_thumb_texture () const;

  void sync_thumbs_wallpapers ();

  void ensure_view_wallpapers_loaded (const RECT &mon_rect);

  void dismiss (const char *reason);

  // Static GTK/GLib callback trampolines forwarding to `this`.
  static gboolean uncloak_fallback_static_cb (gpointer ud);
  static gboolean finish_hide_backstop_static_cb (gpointer ud);
  static gboolean vd_cloak_guard_static_cb (gpointer ud);
  static gboolean ws_commit_static_cb (gpointer ud);
  static gboolean post_switch_prune_static_cb (gpointer ud);
  static gboolean hover_anim_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud);
  static gboolean hover_idle_hide_static_cb (gpointer ud);
  static void on_overview_paint_cb (GdkFrameClock *c, gpointer ud);
  static void on_overview_after_paint_cb (GdkFrameClock *c, gpointer ud);
  static gboolean settle_hover_static_cb (gpointer ud);
  static gboolean overview_place_idle_cb (gpointer ud);
  static gboolean overview_place_opening_idle_cb (gpointer ud);
  static gboolean anim_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud);
  static gboolean switch_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud);
  static gboolean peek_snap_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud);
  static gboolean swipe_render_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud);
  static gboolean delayed_rebuild_static_cb (gpointer ud);
  static gboolean drag_scale_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud);
  static gboolean drag_snapback_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud);
  static gboolean drag_ws_shrink_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud);
  static void on_thumbs_size_changed_cb (void *ud);
  static gboolean focus_verify_static_cb (gpointer ud);
  static void on_overview_surface_layout_cb (GdkSurface *s, int w, int h, gpointer ud);
  static gboolean search_fade_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud);
  static void on_realize_cb (GtkWidget *w, gpointer ud);
  static void on_overview_map_cb (GtkWidget *w, gpointer ud);
  static void on_root_motion_cb (GtkEventControllerMotion *m, double x, double y, gpointer ud);
  static void on_root_motion_leave_cb (GtkEventControllerMotion *m, gpointer ud);
  static void on_drag_begin_cb (GtkGestureDrag *d, double x, double y, gpointer ud);
  static void on_drag_update_cb (GtkGestureDrag *d, double dx, double dy, gpointer ud);
  static void on_drag_end_cb (GtkGestureDrag *d, double dx, double dy, gpointer ud);
  static void on_drag_cancel_cb (GtkGesture *g, GdkEventSequence *seq, gpointer ud);
  static void on_click_released_cb (GtkGestureClick *g, int n, double x, double y, gpointer ud);
  static gboolean on_overview_key_pressed_cb (GtkEventControllerKey *c, guint kv, guint kc, GdkModifierType st, gpointer ud);
  static gboolean on_overview_scroll_cb (GtkEventControllerScroll *c, double dx, double dy, gpointer ud);
  static void on_thumb_clicked_cb (int idx, void *ud);
  static void on_thumb_add_desktop_cb (void *ud);
  static void on_thumb_remove_desktop_cb (int idx, void *ud);
  static void on_dash_show_apps_clicked_cb (void *ud);
  static void on_dash_changed_cb (void *ud);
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
  static void on_app_grid_launch_done_cb (void *ud);
  static void on_app_grid_pins_changed_cb (void *ud);
  static void on_app_grid_folder_toggled_cb (bool open, void *ud);
  static void on_search_changed_cb (GtkEditable *ed, gpointer ud);
  static void on_search_icon_press_cb (GtkEntry *e, GtkEntryIconPosition pos, gpointer ud);
  static void on_search_activate_cb (GtkEntry *e, gpointer ud);
  static void on_search_view_close_cb (const char *reason, bool discard_focus, void *ud);
  static void on_search_view_activate_cb (HWND hwnd, int desktop_index, void *ud);
  static std::vector<SearchWindowCandidate> on_search_view_get_windows_cb (void *ud);
  static void on_search_view_open_settings_cb (const char *page, void *ud);

// The chrome (icon, close button, caption) follows the SCALED preview rect
// (windowPreview.js _adjustOverlayOffsets).
  RECT slot_display_rect (int index);

  RECT hover_display_rect (void);

  int slot_at_cursor (void);

  void activate_slot_and_close (int index, const char *reason);

  void sync_active_workspace_for_activate_close (int target_ws);

  void prepare_slot_for_activate_close (HWND target);


  void keep_hover_alive_from_chrome (void);

// Position the close button, app icon, and caption pill against the current
// scaled preview rect.
  void hover_layout_chrome (void);

// Frame-clock driver for the hover scale + caption fade animations: locked
// to the display refresh instead of a fixed 16ms timer beating against it.
  gboolean hover_anim_tick (GtkWidget *widget, GdkFrameClock *clock, gpointer user_data);

  void hover_anim_ensure (void);

  void hover_scale_start (int index, double to);

  void overlay_fade_start (double to);

// WINDOW_OVERLAY_IDLE_HIDE_TIMEOUT: hide the overlay 750ms after the pointer
// left, unless it is over the preview or one of the overlay pieces (GNOME's
// idle check looks at has-pointer on the close button / icon / title).
  gboolean hover_idle_hide_cb (gpointer user_data);

  void schedule_hover_idle_hide (void);

  void cancel_hover_idle (void);

  void set_hover (int index, bool immediate = false, bool snap_thumb_rects = true);

  bool point_hits_l5_hover_chrome (int px, int py) const;

  void on_root_motion (GtkEventControllerMotion *motion, double x, double y, gpointer user_data);

  void on_root_motion_leave (GtkEventControllerMotion *motion, gpointer user_data);


// --- previews -------------------------------------------------------------------

  void clear_peek_leaving (void);

  void destroy_previews (void);

  void init_slot_thumb_source (SlotEntry &e);

  void apply_thumb_rect (SlotEntry &e, const RECT &rect, BYTE opacity, bool force = false);

  void promote_slot_thumb_to_top (SlotEntry &e, bool force = false);

  void reorder_active_workspace_thumbs (HWND promote_top_hwnd = nullptr);

  void create_previews (bool at_start_rects, LONG x_offset, bool reorder_existing, bool use_current_rects = false);

// --- thumbnail mini-previews ------------------------------------------------------

  void destroy_remote_mini_previews (void);

  void sync_remote_mini_previews (void);

  void create_remote_mini_previews (const std::vector<RemoteMonitorThumbTarget> &targets);

  void destroy_mini_previews (void);

  void build_mini_occluder_boxes (std::vector<RECT> *out);

  void flush_pending_dwm_frame (void);

  void clear_pending_dwm_frame (void);

  void on_overview_after_paint (GdkFrameClock *clock G_GNUC_UNUSED, gpointer user_data G_GNUC_UNUSED);

  void disconnect_after_paint_hook (void);

  void ensure_after_paint_hook (GdkFrameClock *clock);

  void sync_mini_previews_visibility (BYTE opacity);

  void set_mini_opacity (BYTE opacity);

// One DWM thumbnail per (desktop, window) pair inside the pills
// (WorkspaceThumbnail clones the windows of each workspace). Windows on
// other desktops are cloaked, but their thumbnails still render (the same
// mechanism the native Task View uses); registration failures just leave
// that pill wallpaper-only. @initial_opacity starts the fade-in during the
// open animation.
  void create_mini_previews (HMONITOR monitor, const RECT &monitor_rect, int thumbs_x, int thumbs_y, BYTE initial_opacity, const std::vector<OvWindowInfo> *pre_all = nullptr, const std::vector<int> *pre_desktops = nullptr);

  bool is_remote_peek_active () const;

  int monitor_display_number (HMONITOR mon) const;

  void update_search_placeholder ();

  void exit_remote_monitor_peek (bool rebuild);

  bool step_remote_monitor_peek (int step);


  bool compute_geometry (HMONITOR monitor, const RECT &monitor_rect, int panel_height, PlacedGeometry *out, const std::unordered_map<HWND, int> *pre_window_desktops = nullptr);

  bool apply_ws_boxes (const std::vector<RECT> &boxes, bool sync_mini = true);

  bool apply_bg_rect (const RECT &rect, bool sync_mini = true);

  void cancel_settle_hover (void);

  gboolean settle_hover_cb (gpointer user_data G_GNUC_UNUSED);

  void schedule_settle_hover (guint delay_ms);

  void ensure_app_grid_synced (bool refresh_running = false);

  void sync_app_grid_visible (bool visible);

  void position_widgets (const PlacedGeometry &geo, bool opening, LONG switch_off_x = 0);


  void apply_ex_styles (HWND hwnd);

// Rebuild slots, thumbnails and widget positions for the current monitor.
// Must run after the overview window is mapped (GDK's first-map sequence
// would overwrite earlier placement).
  void place_overview_locked (bool opening, int switch_dir = 0, const SharedOpenSnapshot *shared_snap = nullptr, bool defer_reveal = false, bool suppress_relayout_anim = false);

  void cancel_pending_place_idles (void);

  bool is_open_animating () const;

  gboolean overview_place_idle (gpointer user_data);

  gboolean overview_place_opening_idle (gpointer user_data);


// --- animation ---------------------------------------------------------------------

  bool panel_uses_blocking_gl_swap () const;

  gboolean anim_tick (GtkWidget *widget, GdkFrameClock *clock, gpointer user_data);

  gboolean step_anim_frame (gint64 now, GdkFrameClock *clock, bool defer_dcomp_commit);

// --- workspace switch animation ---------------------------------------------------

// Cancel an in-flight switch, destroying the outgoing previews without
// snapping (the overview itself is closing).
  void switch_cancel (void);

// Snap-finish an in-flight switch with the overview still on screen.
  void switch_finish (bool restore_hover);

  void apply_workspace_scroll_pos (double scroll_pos, bool allow_defer_dwm);

  void prepare_vertical_swipe_grid_layers ();

  void apply_vertical_overview_progress (double raw_p);

  void stop_swipe_render_tick ();

  void ensure_swipe_render_tick ();

  gboolean swipe_render_tick (GtkWidget *widget, GdkFrameClock *clock);

  void cancel_peek_snap (bool finish_to_target = false);

  void cancel_active_swipes ();

  bool begin_vertical_swipe (bool is_touchpad, double distance_units, double initial_delta, double time_ms, bool allow_long_swipes);

  void update_vertical_swipe (double delta_units, double time_ms);

  void end_vertical_swipe (double time_ms, bool cancelled);

  bool begin_horizontal_swipe (bool is_touchpad, double distance_units, double initial_delta, double time_ms, bool for_app_grid);

  void update_horizontal_swipe (double delta_units, double time_ms);

  void end_horizontal_swipe (double time_ms, bool cancelled);

  void apply_peek_swipe_progress (double raw_p);

  gboolean peek_snap_tick (GtkWidget *widget, GdkFrameClock *clock);

  bool begin_peek_swipe (int step, double initial_delta_px, double time_ms);

  void update_peek_swipe (double dy_px, double time_ms);

  void end_peek_swipe (double time_ms, bool cancelled);

  gboolean switch_tick (GtkWidget *widget, GdkFrameClock *clock, gpointer user_data);

  void refresh_dash_in_place (void);


  HMONITOR panel_scroll_target_monitor (void) const;

  void cancel_post_switch_prune (void);

  void schedule_post_switch_dynamic_prune (guint delay_ms);

  void run_post_switch_dynamic_prune (void);

  void cancel_ws_commit (void);

  void flush_pending_ws_commit (bool synchronous, HWND promote_hwnd);

  void schedule_ws_commit (int target, guint delay_ms = 45);

  void apply_pending_open_ws_delta_if_any (void);

  bool switch_workspace_from_user (int target, guint duration_ms = kSwitchMs, double custom_from_pos = -1.0);

// Animated workspace switch (WorkspacesView._scrollToActive: 250ms
// EASE_OUT_CUBIC on the scroll adjustment; zero DWM thumbnail teardown or
// EnumWindows re-enumeration when desktop count is unchanged).
  void switch_workspace_animated (int to, bool is_internal = false, int known_desktop_count = -1, guint duration_ms = kSwitchMs, double custom_from_pos = -1.0);

  void start_state_transition (ControlsState to_state, guint duration_ms, bool skip_restack = false);


  void finish_hide (void);

  void cancel_delayed_rebuild (void);

  gboolean delayed_rebuild_cb (gpointer user_data G_GNUC_UNUSED);

  void schedule_delayed_rebuild (guint delay_ms, HWND close_target = nullptr);

  void recenter_thumbs_and_shift_minis ();

  void stop_drag_ws_shrink_anim (bool snap_restore_hide);

  void start_drag_ws_shrink_anim (bool reveal);

  gboolean drag_ws_shrink_tick (GtkWidget *widget G_GNUC_UNUSED, GdkFrameClock *clock G_GNUC_UNUSED);

  void refresh_drag_remote_wallpapers (void);

  void reset_drag_state (bool restore_visuals = true);

  void retarget_drag_scale (double new_target_scale, bool over_thumb);

  bool update_dragged_slot_transform (gint64 now_us);

  static bool is_primary_mouse_button_down (void);

  void flush_pending_post_drag_rebuild (void);

  gboolean drag_scale_tick (GtkWidget *widget G_GNUC_UNUSED, GdkFrameClock *clock, gpointer user_data G_GNUC_UNUSED);

  gboolean drag_snapback_tick (GtkWidget *widget G_GNUC_UNUSED, GdkFrameClock *clock, gpointer user_data G_GNUC_UNUSED);

  int resolve_drag_drop_workspace (int px, int py, int scale, int *out_thumb_pill, int *out_peek_ws, bool allow_active_ws = false);

  static gboolean slot_drag_long_press_timeout_cb (gpointer ud);

  void on_drag_begin (GtkGestureDrag *drag, double x, double y, gpointer user_data G_GNUC_UNUSED);

  void on_drag_update (GtkGestureDrag *drag G_GNUC_UNUSED, double dx, double dy, gpointer user_data G_GNUC_UNUSED);

  void update_active_drag_position (int cur_px, int cur_py);

  void update_active_drag_targets (void);

  void on_drag_cancel (GtkGesture *gesture G_GNUC_UNUSED, GdkEventSequence *seq G_GNUC_UNUSED);

  void on_drag_end (GtkGestureDrag *drag G_GNUC_UNUSED, double dx, double dy, gpointer user_data G_GNUC_UNUSED);

  void complete_drag_drop (int end_px, int end_py);


  void acquire_overview_foreground (HWND hwnd);

  GtkWidget * search_focus_target (void);

  bool is_search_focused (void);

  void set_search_dormant (bool dormant);

  void ensure_search_entry_focus (void);

  bool has_visible_overview_popover (void);

  bool can_auto_focus_overview_search (void);

  void ensure_gtk_window_active_if_foreground (void);

  void focus_overview_window (bool focus_search);

  void cancel_focus_verify (void);

  bool should_reclaim_overview_foreground (HWND fg) const;

  gboolean focus_verify_cb (gpointer user_data G_GNUC_UNUSED);

  void schedule_focus_verify (void);

  void recheck_overview_search_focus_on_settle (const char *tag);

  void focus_overview_for_search (void);

  void on_click_released (GtkGestureClick *gesture, int n_press, double x, double y, gpointer user_data);

  void on_overview_surface_layout (GdkSurface *surface G_GNUC_UNUSED, int width, int height, gpointer user_data G_GNUC_UNUSED);

  void on_realize (GtkWidget *widget, gpointer user_data);

  void on_overview_map (GtkWidget *widget, gpointer user_data);

// ThumbnailsBox click action -> Workspace.activate: switch the desktop and
// relayout (the overview stays open, exactly like upstream).
  void on_thumb_clicked (int index, void *user_data);

// WorkspacesDisplay._onScrollEvent + WindowManager.handleWorkspaceScroll:
// Scroll wheel anywhere on the Overview workspace area switches to the
// previous/next workspace (throttled by SCROLL_TIMEOUT_TIME = 150ms).
  gboolean on_overview_scroll (GtkEventControllerScroll *ctrl G_GNUC_UNUSED, double dx, double dy, gpointer user_data G_GNUC_UNUSED);

  void on_thumb_add_desktop (void *user_data G_GNUC_UNUSED);

  void on_thumb_remove_desktop (int index, void *user_data G_GNUC_UNUSED);

  void on_dash_show_apps_clicked (void *user_data G_GNUC_UNUSED);

  void on_dash_changed (void *user_data G_GNUC_UNUSED);

  bool on_app_grid_dash_drop (const std::string &app_id, double overlay_x, double overlay_y, GtkWidget *coord_widget, bool commit);

  bool on_dash_workspace_drop (const std::string &app_id, const std::wstring &exe_path, double root_x, double root_y, bool commit);

  void on_app_grid_launch_done (void *user_data G_GNUC_UNUSED);

  void on_app_grid_pins_changed (void *user_data G_GNUC_UNUSED);


// Relayout without animation (window closed via the chrome button etc.).
  void rebuild_now (const SharedOpenSnapshot *shared_snap = nullptr);

  void apply_pending_desktop_sync_if_any (void);


// --- Dedicated GNOME Search Results View (#searchResults) --------------------
// Backed by overview-search.cpp (ported from GNOME Shell search.js,
// searchController.js, appDisplay.js, misc/systemActions.js, misc/util.js)
// with smooth 200ms cross-fade (overviewControls.js:623-643 _onSearchChanged).

  void on_search_view_close_overview (const char *reason, bool discard_focus, void *user_data G_GNUC_UNUSED);

  void on_search_view_activate_window (HWND hwnd, int desktop_index, void *user_data G_GNUC_UNUSED);

  std::vector<SearchWindowCandidate> on_search_view_get_open_windows (void *user_data G_GNUC_UNUSED);

  void on_search_view_open_settings (const char *page, void *user_data G_GNUC_UNUSED);

  void cancel_search_fade (void);

  void apply_search_fade_progress (double p);

  gboolean search_fade_tick (GtkWidget *widget G_GNUC_UNUSED, GdkFrameClock *clock, gpointer user_data G_GNUC_UNUSED);

  void start_search_fade (bool to_search);

  bool is_search_entry_caret_at_end (void);

  void sync_search_mode_ui (void);

  void on_app_grid_folder_toggled (bool open, void *user_data G_GNUC_UNUSED);

  void on_search_changed (GtkEditable *editable, gpointer user_data G_GNUC_UNUSED);

  void on_search_icon_press (GtkEntry *entry, GtkEntryIconPosition icon_pos, gpointer user_data G_GNUC_UNUSED);

  void on_search_activate (GtkEntry *entry G_GNUC_UNUSED, gpointer user_data G_GNUC_UNUSED);

  bool handle_overview_nav_key (guint keyval, GdkModifierType state);

  bool navigate_window_picker_key (guint keyval);

  gboolean on_overview_key_pressed (GtkEventControllerKey *controller G_GNUC_UNUSED, guint keyval, guint keycode G_GNUC_UNUSED, GdkModifierType state, gpointer user_data G_GNUC_UNUSED);



  void init_window_and_widgets (HMONITOR monitor);
  void init_input_controllers (void);
  void init_window_lifecycle_signals (void);
  void init_for_monitor (HMONITOR monitor);

  bool start_deferred_open_animation (bool skip_restack = false);

  void show_view (bool shift_to_grid, bool take_focus, bool defer_reveal = false, const SharedOpenSnapshot *shared_snap = nullptr);

  void hide_view (bool skip_restack = false);

  void toggle_app_grid ();

  void restore_focus_if_active ();

  void close_window_slot_context_menu ();

  bool has_active_gtk_drag_moving () const;

  bool has_pressed_gtk_drag () const;

  void reset_stalled_gtk_drags_preserving_menu ();

  bool begin_direct_slot_touch_drag (double start_lx, double start_ly, double cur_lx, double cur_ly);

  void finish_direct_touch_drag (bool cancel);

  void cancel_touch_long_press ();

  void start_touch_long_press_at (POINT scr_pt, uint32_t pid);

  void update_touch_long_press_at (POINT scr_pt, uint32_t pid, bool from_hid);

  void end_touch_long_press (gint64 now_us, uint32_t pid);

  void show_window_slot_context_menu (HWND target_hwnd, double lx, double ly);

  bool handle_escape ();

  bool hit_test_screen_point (POINT screen_pt, int *out_ws, bool *out_create_new);

  void set_external_drop_highlight (POINT screen_pt);

  void clear_external_drop_highlight ();

  void on_desktop_changed (HMONITOR monitor, int count, int active_index);

  void reposition_view ();

  void cleanup_on_destroy (GtkWidget *w);

  void destroy_view ();
};


}  // namespace ov_detail
}  // namespace winome
