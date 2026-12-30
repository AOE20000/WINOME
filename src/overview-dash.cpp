// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Overview dash, visual port of gnome-shell js/ui/dash.js. See the header
// for the geometry contract. Applications are discovered by enumerating the
// same alt-tab-eligible windows the overview picker shows, then grouped by
// AppUserModelID (UWP apps) or the owner process image (win32). Icons come
// from (in order) WM_GETICON, the window class icon and
// IShellItemImageFactory on the exe path, converted to GdkTexture.

#include "overview-dash.h"
#include "overview.h"
#include "anim-driver.h"
#include "app-index.h"
#include "config.h"
#include "dcomp-wallpaper-layer.h"
#include "easing.h"
#include "fonts.h"
#include "host-utils.h"
#include "i18n.h"
#include "jump-list.h"
#include "monitor-manager.h"
#include "notifications.h"
#include "overview-secondary.h"
#include "overview-trigger.h"
#include "plugin-host.h"
#include "shell-context-menu.h"
#include "shell-layer-manager.h"
#include "shell-long-press-drag.h"
#include "shell-panel.h"
#include "shell-touch-compat.h"
#include "st-engine.h"
#include "system-status.h"
#include "ui-scale.h"
#include "virtual-desktop.h"
#include "workspace-manager.h"

#include <gdk/gdk.h>
#include <gdk/win32/gdkwin32.h>
#include <dwmapi.h>

#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#include <wchar.h>

namespace winome {

namespace {

std::mutex g_flash_mu;
std::unordered_set<HWND> g_flashing_hwnds;

// dash.js baseIconSizes
constexpr int kBaseIconSizes[] = {16, 22, 24, 32, 48, 64};
constexpr int kBaseIconSizesCount = 6;

// Compiled theme values (see _dash.scss / gnome-shell-dark.css).
constexpr double kDashPillRadius = 28.0;
constexpr int kDashPadV = 12;
constexpr int kDashPadH = 10;
constexpr int kDashSidePadding = 6;   // #dash padding-left/right
constexpr int kDashBottomMargin = 12; // .dash-background margin-bottom
constexpr int kTilePad = 6;           // .overview-icon padding
constexpr double kTileRadius = 16.0;
constexpr int kItemGap = 4;           // margin 0 2px on both neighbours
constexpr int kSeparatorGap = 9;      // .dash-separator (1px + 4px margin * 2)
constexpr int kDotSize = 5;
constexpr int kLabelHoverTimeoutMs = 300; // DASH_ITEM_HOVER_TIMEOUT
constexpr int kLabelShowMs = 150;         // DASH_ITEM_LABEL_SHOW_TIME
constexpr int kLabelHideMs = 100;         // dash.js label hideFade
constexpr int kLabelOffset = 8;           // .dash-label -y-offset
constexpr double kDashDragThresholdPx = 8.0;

// PKEY_AppUserModel_ID (propsys), defined locally to avoid header churn.
constexpr GUID kPKEY_AppUserModel_ID_fmt = {
    0x9F4C2855, 0x9F79, 0x4B39,
    {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}};

struct DashApp {
  std::string id;            // canonical normalized app ID (AUMID / exe / lnk)
  std::wstring exe_path;     // primary exe path if running or resolved
  std::string name;          // hover label text (UTF-8)
  GdkTexture *icon = nullptr;
  std::vector<HWND> windows; // z-order, topmost first
  std::vector<int> window_desktops; // parallel to windows (-1 if unknown)
  bool pinned = false;
  int unread_count = 0;
};

struct DashTileRect {
  double x, y, w, h; // widget-relative
};

// Outgoing Dash icon snapshot that smoothly scales & fades out over 200ms
// (GNOME dash.js DashIcon.animateOutAndDestroy) after an app closes or unpins.
struct LeavingDashIcon {
  GdkTexture *icon = nullptr;
  double cx_from_center = 0.0;
  double tile_size = 76.0;
  double progress = 1.0; // 1.0 -> 0.0 over 200ms
};

struct WinomeDash {
  GtkWidget parent_instance;

  GtkWidget *root_fixed;  // overview root (owns the hover label)
  GtkWidget *label;       // .dash-label GtkLabel
  guint label_timeout;    // hover delay source
  guint label_reset_timeout; // dash.js _resetHoverTimeoutId
  bool label_showing = false;
  uint64_t label_anim_gen = 0;
  GtkWidget *active_menu; // right-click GtkPopover
  int active_menu_index = -1; // tile index owning active_menu (-1 = pill/none)

  // Internal Dash drag-and-drop state (reorder / pin / unpin / workspace drop).
  bool drag_pressed = false;
  bool drag_active = false;
  bool drag_is_touch = false;
  bool drag_on_pill_bg = false;
  bool wmptr_long_press_menu_opened = false;
  winome::LongPressDragState drag_lp;
  int drag_src_index = -1;
  bool drag_src_pinned = false;
  std::string drag_app_id;
  std::wstring drag_exe_path;
  double drag_start_x = 0.0;
  double drag_start_y = 0.0;
  double drag_grab_off_x = 0.0;
  double drag_grab_off_y = 0.0;
  int drag_drop_slot = -1;
  bool drag_over_show_apps_unpin = false;
  GtkWidget *drag_ghost = nullptr;
  bool drag_ghost_dcomp = false;
  int drag_ghost_size = 48;
  GtkGesture *click_gesture = nullptr;
  GtkGesture *drag_gesture = nullptr;

  // Live sibling-slide, source vacate, and GNOME Dash transition animations (#69).
  bool has_initial_layout = false;
  double pill_w_cur = 0.0;
  double pill_h_cur = 0.0;
  double icon_size_cur = 64.0;
  std::vector<double> tile_anim_dx;
  std::vector<double> tile_appear_progress;
  std::vector<double> tile_hover_alpha;
  std::vector<double> tile_dot_alpha;
  std::vector<double> tile_badge_alpha;
  double show_apps_active_alpha = 0.0;
  std::vector<LeavingDashIcon> leaving_icons;
  double sep_anim_dx = 0.0;
  double ext_gap_cur = 0.0;
  double ext_gap_target = 0.0;
  int ext_gap_last_slot = -1;
  int drag_anim_src_index = -1;
  double drag_src_scale_cur = 1.0;
  double drag_src_scale_target = 1.0;
  guint drag_anim_tick_id = 0;
  gint64 drag_anim_last_us = 0;

  // External AppGrid-to-Dash drag-over state.
  bool ext_drag_active = false;
  std::string ext_drag_app_id;
  bool ext_drag_already_pinned = false;
  int ext_drag_drop_slot = -1;
  bool ext_drag_over_unpin = false;

  std::vector<DashApp> apps;
  int pinned_count = 0;    // items [0..pinned_count) are persisted favorites
  double separator_x = -1; // >= 0 when a separator separates favorites & running
  int icon_size = 64;      // logical px
  int item_gap = kItemGap; // logical px horizontal tile spacing

  int pill_x = 0, pill_y = 0, pill_w = 0, pill_h = 0; // widget-relative
  std::vector<DashTileRect> tile_rects;
  int hover_index = -1;    // -1 = none
  int pressed_index = -1;  // -1 = none
  bool show_apps_active = false;

  HMONITOR last_monitor = nullptr;
  int last_max_height = 96;
  int last_active_desktop = -1;

  void (*show_apps_cb) (void *) = nullptr;
  void *show_apps_data = nullptr;
  void (*changed_cb) (void *) = nullptr;
  void *changed_data = nullptr;
  DashWorkspaceDropCb ws_drop_cb = nullptr;
  void *ws_drop_data = nullptr;
  DashLabelShowCb label_show_cb = nullptr;
  DashLabelHideCb label_hide_cb = nullptr;
  void *label_host_data = nullptr;
  guint notify_changed_timer = 0;
  uint64_t icon_load_gen = 0;

  GdkRGBA pill_color;
  GdkRGBA pill_border_color;
  GdkRGBA tile_color;
  GdkRGBA tile_hover_color;
  GdkRGBA tile_active_color;
  GdkRGBA tile_checked_color;
  GdkRGBA sep_color;
  GdkRGBA fg_color;
  bool colors_resolved = false;
};

struct WinomeDashClass {
  GtkWidgetClass parent_class;
};

#define WINOME_DASH(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST ((obj), winome_dash_get_type (), WinomeDash))

G_DEFINE_TYPE (WinomeDash, winome_dash, GTK_TYPE_WIDGET)

// --- theme lookups (StEngine, with compiled-CSS fallbacks) -----------------

static void
resolve_colors (WinomeDash *self)
{
  if (self->colors_resolved)
    return;
  self->colors_resolved = true;

  self->pill_color = (GdkRGBA){0.22f, 0.22f, 0.23f, 1.0f};   // #38383b
  self->pill_border_color = (GdkRGBA){0.98f, 0.98f, 0.98f, 0.08f};
  self->tile_color = self->pill_color;                        // flat on dash
  self->tile_hover_color = (GdkRGBA){0.286f, 0.286f, 0.302f, 1.0f}; // #49494d
  self->tile_active_color = (GdkRGBA){0.345f, 0.345f, 0.365f, 1.0f}; // #58585d
  self->tile_checked_color = (GdkRGBA){0.294f, 0.294f, 0.310f, 1.0f}; // #4b4b4f
  self->sep_color = (GdkRGBA){0.98f, 0.98f, 0.98f, 0.14f};
  self->fg_color = (GdkRGBA){0.98f, 0.98f, 0.98f, 1.0f};      // #fafafb

  StEngine *engine = StEngine::get ();
  if (engine == nullptr)
    return;

  // #dash .dash-background { background-color }
  StEngine::Node dash (*engine, nullptr, "dash", "", "");
  StEngine::Node bg (*engine, &dash, "", "dash-background", "");
  std::string color;
  if (bg.lookup_color ("background-color", &color) &&
      gdk_rgba_parse (&self->pill_color, color.c_str ()))
    self->tile_color = self->pill_color;

  StEngine::Node sep (*engine, &dash, "", "dash-separator", "");
  if (sep.lookup_color ("background-color", &color))
    gdk_rgba_parse (&self->sep_color, color.c_str ());

  // Hover / checked: .overview-icon
  StEngine::Node item (*engine, &dash, "", "dash-item-container", "");
  StEngine::Node tile (*engine, &item, "", "overview-tile", "hover");
  StEngine::Node icon (*engine, &tile, "", "overview-icon", "");
  if (icon.lookup_color ("background-color", &color))
    gdk_rgba_parse (&self->tile_hover_color, color.c_str ());

  StEngine::Node tile_chk (*engine, &item, "", "overview-tile", "checked");
  StEngine::Node icon_chk (*engine, &tile_chk, "", "overview-icon", "");
  if (icon_chk.lookup_color ("background-color", &color))
    gdk_rgba_parse (&self->tile_checked_color, color.c_str ());

  StEngine::Node tile_plain (*engine, &item, "", "overview-tile", "");
  StEngine::Node icon_plain (*engine, &tile_plain, "", "overview-icon", "");
  if (icon_plain.lookup_color ("color", &color))
    gdk_rgba_parse (&self->fg_color, color.c_str ());
}

// --- app discovery ----------------------------------------------------------

bool
dash_is_our_process (HWND hwnd)
{
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  return pid == GetCurrentProcessId ();
}

bool
dash_is_alt_tab_window (HWND hwnd)
{
  if (!IsWindowVisible (hwnd))
    return false;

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

  if (GetWindowLongPtrW (hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)
    return false;

  return true;
}

DWORD
dash_cloaked_flags (HWND hwnd)
{
  DWORD cloaked = 0;
  DwmGetWindowAttribute (hwnd, DWMWA_CLOAKED, &cloaked, sizeof (cloaked));
  return cloaked;
}

std::wstring
window_aumid (HWND hwnd)
{
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  struct AumidCacheEntry {
    DWORD pid = 0;
    std::wstring aumid;
  };
  static std::unordered_map<HWND, AumidCacheEntry> s_aumid_cache;
  if (pid != 0) {
    auto it = s_aumid_cache.find (hwnd);
    if (it != s_aumid_cache.end () && it->second.pid == pid)
      return it->second.aumid;
  }

  std::wstring aumid;
  IPropertyStore *store = nullptr;
  // Local definition to dodge propsys propagation into every TU.
  struct WinomePropKey {
    GUID fmtid;
    DWORD pid;
  };
  WinomePropKey key{kPKEY_AppUserModel_ID_fmt, 5};

  if (SUCCEEDED (SHGetPropertyStoreForWindow (hwnd, IID_PPV_ARGS (&store)))) {
    PROPVARIANT pv;
    PropVariantInit (&pv);
    if (SUCCEEDED (store->GetValue (
            *reinterpret_cast<PROPERTYKEY *> (&key), &pv)) &&
        (pv.vt == VT_LPWSTR) && pv.pwszVal != nullptr) {
      aumid = pv.pwszVal;
    }
    PropVariantClear (&pv);
    store->Release ();
  }
  if (pid != 0) {
    if (s_aumid_cache.size () >= 128)
      s_aumid_cache.clear ();
    s_aumid_cache[hwnd] = AumidCacheEntry{pid, aumid};
  }
  return aumid;
}

std::wstring
window_exe_path (HWND hwnd)
{
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  // `return {}` rather than `return L""`: GCC's LTO whole-program analysis
  // misjudges the empty wide literal's length and emits -Wstringop-overread
  // while inlining the wstring copy. Behaviour is identical.
  if (pid == 0)
    return {};

  HANDLE process = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (process == nullptr)
    return {};

  wchar_t path[MAX_PATH];
  DWORD size = MAX_PATH;
  std::wstring result;
  if (QueryFullProcessImageNameW (process, 0, path, &size))
    result.assign (path, size);
  CloseHandle (process);
  return result;
}

std::string
utf8 (const std::wstring &w)
{
  if (w.empty ())
    return {};
  int n = WideCharToMultiByte (CP_UTF8, 0, w.c_str (), (int)w.size (),
                               nullptr, 0, nullptr, nullptr);
  if (n <= 0)
    return {};
  std::string out (n, 0);
  WideCharToMultiByte (CP_UTF8, 0, w.c_str (), (int)w.size (), out.data (),
                       n, nullptr, nullptr);
  return out;
}

std::string
exe_file_description (const std::wstring &exe)
{
  if (exe.empty ())
    return {};
  static std::unordered_map<std::wstring, std::string> s_desc_cache;
  auto it = s_desc_cache.find (exe);
  if (it != s_desc_cache.end ())
    return it->second;

  DWORD zero = 0;
  DWORD size = GetFileVersionInfoSizeW (exe.c_str (), &zero);
  if (size == 0) {
    if (s_desc_cache.size () >= 256)
      s_desc_cache.clear ();
    s_desc_cache.emplace (exe, std::string{});
    return {};
  }
  std::vector<char> buffer (size);
  if (!GetFileVersionInfoW (exe.c_str (), 0, size, buffer.data ()))
    return {};

  const char *buf_begin = buffer.data ();
  const char *buf_end = buf_begin + size;

  struct LangCodePage {
    WORD language;
    WORD code_page;
  } *langs = nullptr;
  UINT count = 0;
  std::string result;
  if (VerQueryValueW (buffer.data (), L"\\VarFileInfo\\Translation",
                      reinterpret_cast<LPVOID *> (&langs), &count) &&
      langs != nullptr && count >= sizeof (LangCodePage) &&
      reinterpret_cast<const char *> (langs) >= buf_begin &&
      reinterpret_cast<const char *> (langs) + sizeof (LangCodePage) <= buf_end) {
    wchar_t query[128];
    std::swprintf (query, 128, L"\\StringFileInfo\\%04x%04x\\FileDescription",
                   langs[0].language, langs[0].code_page);
    wchar_t *desc = nullptr;
    UINT len = 0;
    if (VerQueryValueW (buffer.data (), query,
                        reinterpret_cast<LPVOID *> (&desc), &len) &&
        desc != nullptr && len > 0) {
      const char *desc_bytes = reinterpret_cast<const char *> (desc);
      if (desc_bytes >= buf_begin && desc_bytes < buf_end) {
        size_t max_wchars = std::min<size_t> (
            static_cast<size_t> (len),
            static_cast<size_t> (buf_end - desc_bytes) / sizeof (wchar_t));
        size_t bounded = ::wcsnlen (desc, max_wchars);
        if (bounded > 0)
          result = utf8 (std::wstring (desc, bounded));
      }
    }
  }
  if (s_desc_cache.size () >= 256)
    s_desc_cache.clear ();
  s_desc_cache.emplace (exe, result);
  return result;
}

struct DashWindowEntry {
  HWND hwnd = nullptr;
  int desktop_index = -1;
  DWORD cloaked = 0;
};

struct EnumCtx {
  std::vector<DashWindowEntry> *raw_candidates = nullptr;
  bool use_blacklist = true;
};

BOOL CALLBACK
dash_collect (HWND hwnd, LPARAM lparam)
{
  EnumCtx *ctx = reinterpret_cast<EnumCtx *> (lparam);
  if (dash_is_our_process (hwnd) || !dash_is_alt_tab_window (hwnd) ||
      is_overview_default_blacklisted_hwnd (hwnd, ctx->use_blacklist))
    return TRUE;

  const DWORD cloaked = dash_cloaked_flags (hwnd);
  if ((cloaked & (0x1u | 0x4u)) != 0)
    return TRUE;

  RECT r = {};
  if (IsIconic (hwnd)) {
    WINDOWPLACEMENT wp {};
    wp.length = sizeof (wp);
    if (GetWindowPlacement (hwnd, &wp))
      r = wp.rcNormalPosition;
  } else if (!SUCCEEDED (DwmGetWindowAttribute (
                 hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof (r)))) {
    GetWindowRect (hwnd, &r);
  }
  if (r.right <= r.left || r.bottom <= r.top)
    return TRUE;
  // GNOME Shell dash.js shows running apps across all monitors so users can
  // focus/switch running applications regardless of which monitor hosts the
  // overview.

  ctx->raw_candidates->push_back (DashWindowEntry{hwnd, -1, cloaked});
  return TRUE;
}

void
clear_apps (WinomeDash *self)
{
  for (DashApp &app : self->apps) {
    if (app.icon != nullptr)
      g_object_unref (app.icon);
  }
  self->apps.clear ();
}

void
clear_leaving_icons (WinomeDash *self)
{
  for (LeavingDashIcon &li : self->leaving_icons) {
    if (li.icon != nullptr)
      g_object_unref (li.icon);
  }
  self->leaving_icons.clear ();
}

int
dash_total_width_for (int n_apps, int icon_size, int item_gap, bool has_split)
{
  int tiles = std::max (n_apps, 0) + 1;
  int tile = icon_size + 2 * kTilePad;
  int pill_w = 2 * kDashPadH + tiles * tile +
               std::max (tiles - 1, 0) * item_gap +
               (has_split ? kSeparatorGap : 0);
  return pill_w + 2 * kDashSidePadding;
}

int
dash_monitor_logical_width (HMONITOR monitor, int scale)
{
  int safe_scale = std::max (scale, 1);
  int mw = 0;
  if (monitor != nullptr) {
    MONITORINFO mi{};
    mi.cbSize = sizeof (mi);
    if (GetMonitorInfoW (monitor, &mi))
      mw = mi.rcMonitor.right - mi.rcMonitor.left;
  }
  if (mw <= 0)
    mw = GetSystemMetrics (SM_CXSCREEN);
  const MonitorUiScale ms = ui_scale_for_monitor (monitor, safe_scale);
  const double eff = std::max (ms.effective_scale, 1.0);
  return mw > 0 ? std::max (static_cast<int> (std::floor (mw / eff)), 1) : 0;
}

void
recompute_layout (WinomeDash *self)
{
  self->tile_rects.clear ();
  self->separator_x = -1;

  int n_apps = (int)self->apps.size ();
  int tiles = n_apps + 1; // apps + show-apps
  int tile = self->icon_size + 2 * kTilePad;
  bool has_split =
      self->pinned_count > 0 && self->pinned_count < n_apps;

  self->pill_w = 2 * kDashPadH + tiles * tile +
                 std::max (tiles - 1, 0) * self->item_gap +
                 (has_split ? kSeparatorGap : 0);
  self->pill_h = 2 * kDashPadV + tile;
  self->pill_x = kDashSidePadding;
  self->pill_y = 0;

  double x = self->pill_x + kDashPadH;
  double y = self->pill_y + kDashPadV;
  for (int i = 0; i < tiles; ++i) {
    if (has_split && i == self->pinned_count) {
      self->separator_x = x + (kSeparatorGap - self->item_gap) / 2.0 - 0.5;
      x += kSeparatorGap;
    }
    self->tile_rects.push_back ({x, y, (double)tile, (double)tile});
    x += tile + self->item_gap;
  }
  self->tile_anim_dx.assign (self->tile_rects.size (), 0.0);
  self->tile_appear_progress.assign (self->tile_rects.size (), 1.0);
  self->tile_hover_alpha.assign (self->tile_rects.size (), 0.0);
  self->tile_dot_alpha.assign (self->tile_rects.size (), 0.0);
  self->tile_badge_alpha.assign (self->tile_rects.size (), 0.0);
  for (size_t i = 0; i < self->apps.size () && i < self->tile_rects.size ();
       ++i) {
    self->tile_dot_alpha[i] = !self->apps[i].windows.empty () ? 1.0 : 0.0;
    self->tile_badge_alpha[i] = (self->apps[i].unread_count > 0) ? 1.0 : 0.0;
  }
  self->sep_anim_dx = 0.0;
  self->ext_gap_cur = 0.0;
  self->ext_gap_target = 0.0;
  self->ext_gap_last_slot = -1;
  self->drag_anim_src_index = -1;
  self->drag_src_scale_cur = 1.0;
  self->drag_src_scale_target = 1.0;
}

double
dash_slot_stride (const WinomeDash *self)
{
  if (self == nullptr)
    return 0.0;
  return static_cast<double> (self->icon_size + 2 * kTilePad + self->item_gap);
}

gboolean
dash_drag_anim_tick_cb (GtkWidget *widget, GdkFrameClock *clock G_GNUC_UNUSED,
                        gpointer user_data)
{
  WinomeDash *self = WINOME_DASH (user_data);
  if (self == nullptr)
    return G_SOURCE_REMOVE;

  const gint64 now_us = g_get_monotonic_time ();
  const double dt_ms =
      (self->drag_anim_last_us > 0)
          ? std::clamp (static_cast<double> (now_us - self->drag_anim_last_us) /
                            1000.0,
                        1.0, 64.0)
          : 16.0;
  self->drag_anim_last_us = now_us;

  const WinomeConfig &cfg = get_config ();
  const AnimPolicy pol =
      AnimPolicy::make (cfg.animations_enabled, cfg.animation_speed_percent);
  const double alpha =
      pol.enabled ? (1.0 - std::exp (-dt_ms / (46.0 / pol.speed_scale))) : 1.0;
  const double appear_step =
      pol.enabled ? (dt_ms / std::max (200.0 / pol.speed_scale, 1.0)) : 1.0;
  const double hover_step =
      pol.enabled ? (dt_ms / std::max (140.0 / pol.speed_scale, 1.0)) : 1.0;
  const double badge_step =
      pol.enabled ? (dt_ms / std::max (160.0 / pol.speed_scale, 1.0)) : 1.0;

  bool dirty = false;
  bool moving = false;

  // Smooth pill width / height & icon size tier transitions (GNOME dash.js 200ms).
  const double target_pill_w = static_cast<double> (self->pill_w);
  const double d_pw = target_pill_w - self->pill_w_cur;
  if (std::abs (d_pw) > 0.35) {
    self->pill_w_cur += d_pw * alpha;
    dirty = true;
    moving = true;
  } else if (self->pill_w_cur != target_pill_w) {
    self->pill_w_cur = target_pill_w;
    dirty = true;
  }

  const double target_pill_h = static_cast<double> (self->pill_h);
  const double d_ph = target_pill_h - self->pill_h_cur;
  if (std::abs (d_ph) > 0.35) {
    self->pill_h_cur += d_ph * alpha;
    dirty = true;
    moving = true;
  } else if (self->pill_h_cur != target_pill_h) {
    self->pill_h_cur = target_pill_h;
    dirty = true;
  }

  const double target_icon_sz = static_cast<double> (self->icon_size);
  const double d_isz = target_icon_sz - self->icon_size_cur;
  if (std::abs (d_isz) > 0.25) {
    self->icon_size_cur += d_isz * alpha;
    dirty = true;
    moving = true;
  } else if (self->icon_size_cur != target_icon_sz) {
    self->icon_size_cur = target_icon_sz;
    dirty = true;
  }

  const double d_gap = self->ext_gap_target - self->ext_gap_cur;
  if (std::abs (d_gap) > 0.25) {
    self->ext_gap_cur += d_gap * alpha;
    dirty = true;
    moving = true;
  } else if (self->ext_gap_cur != self->ext_gap_target) {
    self->ext_gap_cur = self->ext_gap_target;
    dirty = true;
  }
  if (self->ext_gap_cur <= 0.01 && self->ext_gap_target <= 0.01)
    self->ext_gap_last_slot = -1;

  const double d_sc = self->drag_src_scale_target - self->drag_src_scale_cur;
  if (std::abs (d_sc) > 0.005) {
    self->drag_src_scale_cur += d_sc * alpha;
    dirty = true;
    moving = true;
  } else if (self->drag_src_scale_cur != self->drag_src_scale_target) {
    self->drag_src_scale_cur = self->drag_src_scale_target;
    dirty = true;
  }
  if (!self->drag_active && self->drag_src_scale_cur >= 0.995)
    self->drag_anim_src_index = -1;

  const size_t n_tiles = self->tile_rects.size ();
  if (self->tile_anim_dx.size () != n_tiles)
    self->tile_anim_dx.assign (n_tiles, 0.0);
  if (self->tile_appear_progress.size () != n_tiles)
    self->tile_appear_progress.assign (n_tiles, 1.0);
  if (self->tile_hover_alpha.size () != n_tiles)
    self->tile_hover_alpha.assign (n_tiles, 0.0);
  if (self->tile_dot_alpha.size () != n_tiles)
    self->tile_dot_alpha.assign (n_tiles, 0.0);
  if (self->tile_badge_alpha.size () != n_tiles)
    self->tile_badge_alpha.assign (n_tiles, 0.0);

  const double stride = dash_slot_stride (self);
  const int ext_slot =
      (self->ext_drag_active && !self->ext_drag_over_unpin &&
       self->ext_drag_drop_slot >= 0)
          ? self->ext_drag_drop_slot
          : self->ext_gap_last_slot;
  const bool unpin_highlight =
      self->drag_over_show_apps_unpin || self->ext_drag_over_unpin;
  const size_t show_apps_idx = self->apps.size ();

  for (size_t i = 0; i < n_tiles; ++i) {
    const double target_dx = compute_dash_drag_tile_target_dx (
        static_cast<int> (i), self->pinned_count, stride, self->drag_active,
        self->drag_src_index, self->drag_src_pinned, self->drag_drop_slot,
        self->ext_gap_cur, ext_slot);
    const double diff = target_dx - self->tile_anim_dx[i];
    if (std::abs (diff) > 0.25) {
      self->tile_anim_dx[i] += diff * alpha;
      dirty = true;
      moving = true;
    } else if (self->tile_anim_dx[i] != target_dx) {
      self->tile_anim_dx[i] = target_dx;
      dirty = true;
    }

    // Pop-in scale/opacity for newly added apps (200ms EASE_OUT_QUAD).
    if (self->tile_appear_progress[i] < 1.0) {
      self->tile_appear_progress[i] =
          std::min (1.0, self->tile_appear_progress[i] + appear_step);
      dirty = true;
      if (self->tile_appear_progress[i] < 1.0)
        moving = true;
    }

    // Smooth hover highlight fade (~140ms).
    const bool want_hover =
        (static_cast<int> (i) == self->hover_index) ||
        (i == show_apps_idx && unpin_highlight);
    const double target_hover = want_hover ? 1.0 : 0.0;
    const double d_hv = target_hover - self->tile_hover_alpha[i];
    if (std::abs (d_hv) > 0.005) {
      if (d_hv > 0.0)
        self->tile_hover_alpha[i] =
            std::min (target_hover, self->tile_hover_alpha[i] + hover_step);
      else
        self->tile_hover_alpha[i] =
            std::max (target_hover, self->tile_hover_alpha[i] - hover_step);
      dirty = true;
      if (std::abs (target_hover - self->tile_hover_alpha[i]) > 0.005)
        moving = true;
    } else if (self->tile_hover_alpha[i] != target_hover) {
      self->tile_hover_alpha[i] = target_hover;
      dirty = true;
    }

    // Smooth running-dot & unread-badge fade (~160ms).
    if (i < self->apps.size ()) {
      const double target_dot = !self->apps[i].windows.empty () ? 1.0 : 0.0;
      const double d_dt = target_dot - self->tile_dot_alpha[i];
      if (std::abs (d_dt) > 0.005) {
        if (d_dt > 0.0)
          self->tile_dot_alpha[i] =
              std::min (target_dot, self->tile_dot_alpha[i] + badge_step);
        else
          self->tile_dot_alpha[i] =
              std::max (target_dot, self->tile_dot_alpha[i] - badge_step);
        dirty = true;
        if (std::abs (target_dot - self->tile_dot_alpha[i]) > 0.005)
          moving = true;
      } else if (self->tile_dot_alpha[i] != target_dot) {
        self->tile_dot_alpha[i] = target_dot;
        dirty = true;
      }

      const double target_badge =
          (self->apps[i].unread_count > 0) ? 1.0 : 0.0;
      const double d_bg = target_badge - self->tile_badge_alpha[i];
      if (std::abs (d_bg) > 0.005) {
        if (d_bg > 0.0)
          self->tile_badge_alpha[i] =
              std::min (target_badge, self->tile_badge_alpha[i] + badge_step);
        else
          self->tile_badge_alpha[i] =
              std::max (target_badge, self->tile_badge_alpha[i] - badge_step);
        dirty = true;
        if (std::abs (target_badge - self->tile_badge_alpha[i]) > 0.005)
          moving = true;
      } else if (self->tile_badge_alpha[i] != target_badge) {
        self->tile_badge_alpha[i] = target_badge;
        dirty = true;
      }
    }
  }

  // Smooth Show Apps active checked background fade (~150ms).
  const double target_sa = self->show_apps_active ? 1.0 : 0.0;
  const double d_sa = target_sa - self->show_apps_active_alpha;
  if (std::abs (d_sa) > 0.005) {
    if (d_sa > 0.0)
      self->show_apps_active_alpha =
          std::min (target_sa, self->show_apps_active_alpha + hover_step);
    else
      self->show_apps_active_alpha =
          std::max (target_sa, self->show_apps_active_alpha - hover_step);
    dirty = true;
    if (std::abs (target_sa - self->show_apps_active_alpha) > 0.005)
      moving = true;
  } else if (self->show_apps_active_alpha != target_sa) {
    self->show_apps_active_alpha = target_sa;
    dirty = true;
  }

  // Outgoing removed/unpinned icons shrink & fade out over 200ms.
  if (!self->leaving_icons.empty ()) {
    size_t write_idx = 0;
    for (size_t i = 0; i < self->leaving_icons.size (); ++i) {
      LeavingDashIcon &li = self->leaving_icons[i];
      li.progress = std::max (0.0, li.progress - appear_step);
      dirty = true;
      if (li.progress > 0.01) {
        if (write_idx != i)
          self->leaving_icons[write_idx] = li;
        ++write_idx;
        moving = true;
      } else {
        if (li.icon != nullptr)
          g_object_unref (li.icon);
      }
    }
    self->leaving_icons.resize (write_idx);
  }

  double sep_target = 0.0;
  if (self->drag_active && !self->drag_src_pinned && self->drag_drop_slot >= 0 &&
      self->drag_src_index >= self->pinned_count) {
    sep_target = stride;
  } else if (self->ext_gap_cur > 0.01 && ext_slot >= 0) {
    sep_target = self->ext_gap_cur * 0.5;
  }
  const double d_sep = sep_target - self->sep_anim_dx;
  if (std::abs (d_sep) > 0.25) {
    self->sep_anim_dx += d_sep * alpha;
    dirty = true;
    moving = true;
  } else if (self->sep_anim_dx != sep_target) {
    self->sep_anim_dx = sep_target;
    dirty = true;
  }

  if (dirty)
    gtk_widget_queue_draw (widget);
  if (!moving) {
    self->drag_anim_tick_id = 0;
    self->drag_anim_last_us = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

void
ensure_dash_drag_anim_running (WinomeDash *self)
{
  if (self == nullptr)
    return;
  if (self->drag_anim_tick_id == 0) {
    self->drag_anim_last_us = g_get_monotonic_time ();
    self->drag_anim_tick_id = gtk_widget_add_tick_callback (
        GTK_WIDGET (self), dash_drag_anim_tick_cb, self, nullptr);
  }
  gtk_widget_queue_draw (GTK_WIDGET (self));
}

bool
is_dash_gesture_touch_input (GtkGesture *gesture)
{
  return winome::is_gesture_touch_input (gesture);
}

void
place_label (WinomeDash *self, int index, const char *override_text = nullptr)
{
  if (self->label == nullptr || self->root_fixed == nullptr ||
      index < 0 || index >= (int)self->tile_rects.size ())
    return;

  DashApp *app =
      index < (int)self->apps.size () ? &self->apps[index] : nullptr;
  const char *text = override_text != nullptr
                         ? override_text
                         : (app ? app->name.c_str ()
                                : winome::tr ("Show Apps", "显示应用"));
  gtk_label_set_text (GTK_LABEL (self->label), text);

  GtkRequisition natural;
  gtk_widget_get_preferred_size (self->label, nullptr, &natural);

  double tile_cx = self->tile_rects[index].x + self->tile_rects[index].w / 2;
  double tile_top = self->tile_rects[index].y;

  graphene_point_t src_pt = GRAPHENE_POINT_INIT (0.f, 0.f);
  graphene_point_t dst_pt = GRAPHENE_POINT_INIT (0.f, 0.f);
  if (self->label_show_cb != nullptr && self->root_fixed != nullptr &&
      gtk_widget_compute_point (GTK_WIDGET (self), self->root_fixed,
                                &src_pt, &dst_pt)) {
    // Route hover label to Overview's topmost overlay window so it sits above
    // DCompWallpaperLayer and DWM window thumbnails (#52).
    if (gtk_widget_get_visible (self->label))
      gtk_widget_set_visible (self->label, FALSE);
    self->label_show_cb (text, dst_pt.x + tile_cx, dst_pt.y + tile_top,
                         self->label_host_data);
    return;
  }

  if (gtk_widget_get_parent (self->label) == self->root_fixed &&
      gtk_widget_compute_point (GTK_WIDGET (self), self->root_fixed,
                                &src_pt, &dst_pt)) {
    double cx = dst_pt.x + tile_cx;
    double top = dst_pt.y + tile_top;
    double x = cx - natural.width / 2.0;
    int root_w = gtk_widget_get_width (self->root_fixed);
    if (root_w > 0) {
      double max_x = std::max (8.0, (double)root_w - natural.width - 8.0);
      x = std::clamp (x, 8.0, max_x);
    }
    double y = std::max (8.0, top - natural.height - kLabelOffset);
    gtk_fixed_move (GTK_FIXED (self->root_fixed), self->label,
                    (int)x, (int)y);
  }

  uint64_t gen = ++self->label_anim_gen;
  g_object_set_data (G_OBJECT (self->label), "dash-fade-gen",
                     GUINT_TO_POINTER ((guint)gen));
  double start_opacity = gtk_widget_get_visible (self->label)
                             ? gtk_widget_get_opacity (self->label)
                             : 0.0;
  gtk_widget_set_opacity (self->label, start_opacity);
  if (self->root_fixed != nullptr &&
      gtk_widget_get_parent (self->label) == self->root_fixed) {
    // Keep .dash-label above g_ws_bg / g_app_grid_clip inside root GtkFixed.
    gtk_widget_insert_before (self->label, self->root_fixed, nullptr);
  }
  gtk_widget_set_visible (self->label, TRUE);
  tween_opacity (self->label, start_opacity, 1.0, kLabelShowMs,
                 Ease::ease_out_quad);
}

void
hide_label (WinomeDash *self)
{
  if (self->label_timeout != 0) {
    g_source_remove (self->label_timeout);
    self->label_timeout = 0;
  }
  if (self->label_hide_cb != nullptr) {
    self->label_hide_cb (self->label_host_data);
  }
  if (self->label == nullptr || !gtk_widget_get_visible (self->label))
    return;

  GtkWidget *lbl = self->label;
  uint64_t gen = ++self->label_anim_gen;
  g_object_set_data (G_OBJECT (lbl), "dash-fade-gen",
                     GUINT_TO_POINTER ((guint)gen));
  tween_opacity (lbl, gtk_widget_get_opacity (lbl), 0.0, kLabelHideMs,
                 Ease::ease_out_quad, [lbl, gen] {
                   if (GPOINTER_TO_UINT (g_object_get_data (
                           G_OBJECT (lbl), "dash-fade-gen")) == (guint)gen) {
                     gtk_widget_set_visible (lbl, FALSE);
                   }
                 });
}

gboolean
label_timeout_cb (gpointer user_data)
{
  WinomeDash *self = WINOME_DASH (user_data);
  self->label_timeout = 0;
  if (self->hover_index >= 0 && !self->drag_active && !self->ext_drag_active) {
    self->label_showing = true;
    place_label (self, self->hover_index);
  }
  return G_SOURCE_REMOVE;
}

gboolean
label_reset_timeout_cb (gpointer user_data)
{
  WinomeDash *self = WINOME_DASH (user_data);
  self->label_reset_timeout = 0;
  self->label_showing = false;
  return G_SOURCE_REMOVE;
}

std::vector<double>
dash_pinned_tile_centers (WinomeDash *self)
{
  std::vector<double> centers;
  const int n = std::min (self->pinned_count, (int)self->tile_rects.size ());
  centers.reserve (std::max (n, 0));
  for (int i = 0; i < n; ++i)
    centers.push_back (self->tile_rects[i].x + self->tile_rects[i].w / 2.0);
  return centers;
}

bool
dash_widget_point_to_screen (WinomeDash *self, double lx, double ly,
                             POINT *out_pt, int *out_scale)
{
  if (self == nullptr || out_pt == nullptr)
    return false;
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  if (root == nullptr || !GTK_IS_NATIVE (root))
    return false;
  GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (root));
  if (surf == nullptr)
    return false;
  HWND hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surf));
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  graphene_point_t in =
      GRAPHENE_POINT_INIT (static_cast<float> (lx), static_cast<float> (ly));
  graphene_point_t out{};
  if (!gtk_widget_compute_point (GTK_WIDGET (self), GTK_WIDGET (root), &in,
                                 &out)) {
    return false;
  }
  const int scale = std::max (gtk_widget_get_scale_factor (GTK_WIDGET (root)), 1);
  POINT pt{static_cast<LONG> (std::lround (out.x * scale)),
           static_cast<LONG> (std::lround (out.y * scale))};
  if (!ClientToScreen (hwnd, &pt))
    return false;
  *out_pt = pt;
  if (out_scale != nullptr)
    *out_scale = scale;
  return true;
}

void
clear_dash_drag_ghost (WinomeDash *self)
{
  if (self->drag_ghost_dcomp) {
    dcomp_drag_icon_ghost_hide ();
    self->drag_ghost_dcomp = false;
  }
  if (self->drag_ghost != nullptr) {
    GtkWidget *ghost = self->drag_ghost;
    g_object_remove_weak_pointer (
        G_OBJECT (ghost), reinterpret_cast<gpointer *> (&self->drag_ghost));
    self->drag_ghost = nullptr;
    if (self->root_fixed != nullptr &&
        gtk_widget_get_parent (ghost) == self->root_fixed) {
      gtk_fixed_remove (GTK_FIXED (self->root_fixed), ghost);
    }
  }
}

void
cancel_dash_internal_drag (WinomeDash *self, bool notify_ws_clear)
{
  const bool was_active = self->drag_active;
  self->drag_on_pill_bg = false;
  self->drag_lp.cancel_press ();
  clear_dash_drag_ghost (self);
  if (notify_ws_clear && was_active && self->ws_drop_cb != nullptr) {
    self->ws_drop_cb (std::string{}, std::wstring{}, -10000.0, -10000.0, false,
                      self->ws_drop_data);
  }
  if (self->drag_over_show_apps_unpin)
    hide_label (self);
  self->drag_pressed = false;
  self->drag_active = false;
  self->drag_is_touch = false;
  self->active_menu_index = -1;
  self->drag_src_index = -1;
  self->drag_src_pinned = false;
  self->drag_app_id.clear ();
  self->drag_exe_path.clear ();
  self->drag_drop_slot = -1;
  self->drag_over_show_apps_unpin = false;
  if (was_active) {
    self->drag_src_scale_target = 1.0;
    ensure_dash_drag_anim_running (self);
  }
}

void
dismiss_overview_from_dash (WinomeDash *self, const char *reason)
{
  if (!get_config ().multi_monitor_overview_linked && self != nullptr &&
      self->last_monitor != nullptr) {
    close_overview_for_monitor (reason, self->last_monitor);
    return;
  }
  close_overview (reason);
}

bool
launch_new_window_for_app (WinomeDash *self, const std::string &app_id,
                           const std::wstring &exe_path, bool as_admin,
                           const char *reason)
{
  overview_discard_restore_focus ();
  HMONITOR target_mon =
      (self != nullptr && self->last_monitor != nullptr)
          ? self->last_monitor
          : monitor_manager_monitor_for_widget (GTK_WIDGET (self));
  bool launched = app_index_launch_id (app_id, as_admin, target_mon);
  if (!launched && !exe_path.empty ()) {
    watch_launched_window_for_monitor (target_mon);
    const bool deelevate = should_deelevate_launch (
        is_process_elevated (), as_admin,
        get_config ().deelevate_launched_apps);
    std::thread ([exe = exe_path, target_mon, as_admin, deelevate] () {
      if (deelevate &&
          launch_deelevated_best_effort (exe, L"", L"", SW_SHOWNORMAL)) {
        return;
      }
      if (deelevate) {
        g_print ("[dash] de-elevated launch fallback failed (gle=%lu); "
                 "falling back to ShellExecuteExW\n",
                 static_cast<unsigned long> (GetLastError ()));
      }
      HRESULT hr = CoInitializeEx (
          nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
      SHELLEXECUTEINFOW sei {};
      sei.cbSize = sizeof (sei);
      sei.fMask = SEE_MASK_FLAG_NO_UI;
      if (target_mon != nullptr) {
        sei.fMask |= SEE_MASK_HMONITOR;
        sei.hMonitor = target_mon;
      }
      sei.lpVerb = as_admin ? L"runas" : L"open";
      sei.lpFile = exe.c_str ();
      sei.nShow = SW_SHOWNORMAL;
      ShellExecuteExW (&sei);
      if (SUCCEEDED (hr))
        CoUninitialize ();
    }).detach ();
    launched = true;
  }
  if (launched)
    dismiss_overview_from_dash (self, reason);
  return launched;
}

int
tile_at (WinomeDash *self, double x, double y)
{
  for (int i = 0; i < (int)self->tile_rects.size (); ++i) {
    const DashTileRect &r = self->tile_rects[i];
    if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h)
      return i;
  }
  return -1;
}

void
activate_app (WinomeDash *self, int index, bool force_new_window = false)
{
  if (index < 0 || index >= (int)self->apps.size ())
    return;

  const DashApp &app = self->apps[index];
  if (force_new_window) {
    launch_new_window_for_app (self, app.id, app.exe_path, false,
                               "dash-new-window-click");
    return;
  }
  const int cur_ws =
      self->last_active_desktop >= 0 ? self->last_active_desktop
                                     : ws::active_for_monitor (nullptr);
  HWND best = nullptr;
  int best_ws = -1;
  // Prefer a window on the currently active workspace if available; otherwise
  // fall back to the topmost window across all workspaces and switch to it.
  for (size_t i = 0; i < app.windows.size (); ++i) {
    HWND hwnd = app.windows[i];
    if (!IsWindow (hwnd))
      continue;
    int ws = (i < app.window_desktops.size ()) ? app.window_desktops[i] : -1;
    if (best == nullptr) {
      best = hwnd;
      best_ws = ws;
    }
    if (cur_ws >= 0 && ws == cur_ws) {
      best = hwnd;
      best_ws = ws;
      break;
    }
  }
  if (best == nullptr) {
    launch_new_window_for_app (self, app.id, app.exe_path, false,
                               "dash-launch-favorite");
    return;
  }

  overview_activate_window_and_close (best, best_ws, "dash-activate");
}

void
open_start_menu_and_close ()
{
  overview_discard_restore_focus ();
  close_overview ("show-apps");
  open_start_menu ();
}

void
activate_show_apps (WinomeDash *self, GdkModifierType mods)
{
  if (!(mods & GDK_SHIFT_MASK) && self->show_apps_cb != nullptr) {
    self->show_apps_cb (self->show_apps_data);
    return;
  }
  open_start_menu_and_close ();
}

struct DashMenuCtx {
  WinomeDash *self = nullptr;
  std::string app_id;
  std::wstring exe_path;
  std::vector<HWND> windows;
  int index = -1;
};

gboolean
deferred_notify_changed (gpointer user_data)
{
  WinomeDash *self = static_cast<WinomeDash *> (user_data);
  self->notify_changed_timer = 0;
  if (GTK_IS_WIDGET (self) && self->changed_cb != nullptr)
    self->changed_cb (self->changed_data);
  g_object_unref (self);
  return G_SOURCE_REMOVE;
}

GtkWidget *
make_dash_menu_btn (const char *text, GCallback cb, gpointer ctx)
{
  GtkWidget *btn = gtk_button_new_with_label (text);
  gtk_widget_set_name (btn, "winome-dash-ctx-item");
  gtk_widget_add_css_class (btn, "popup-menu-item");
  gtk_widget_set_focus_on_click (btn, FALSE);
  GtkWidget *lbl = gtk_button_get_child (GTK_BUTTON (btn));
  if (GTK_IS_LABEL (lbl))
    gtk_label_set_xalign (GTK_LABEL (lbl), 0.0f);
  g_signal_connect (btn, "clicked", cb, ctx);
  return btn;
}

void
on_dash_menu_activate (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<DashMenuCtx *> (user_data);
  WinomeDash *self = ctx->self;
  int index = ctx->index;
  overview_dash_close_menu (GTK_WIDGET (self));
  activate_app (self, index);
}

void
on_dash_menu_new_window (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<DashMenuCtx *> (user_data);
  WinomeDash *self = ctx->self;
  std::string app_id = ctx->app_id;
  std::wstring exe_path = ctx->exe_path;
  overview_dash_close_menu (GTK_WIDGET (self));
  launch_new_window_for_app (self, app_id, exe_path, false, "dash-new-window");
}

void
on_dash_menu_run_admin (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<DashMenuCtx *> (user_data);
  WinomeDash *self = ctx->self;
  std::string app_id = ctx->app_id;
  std::wstring exe_path = ctx->exe_path;
  overview_dash_close_menu (GTK_WIDGET (self));
  launch_new_window_for_app (self, app_id, exe_path, true, "dash-run-admin");
}

void
on_dash_menu_toggle_pin (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<DashMenuCtx *> (user_data);
  WinomeDash *self = ctx->self;
  toggle_app_id_pinned (ctx->app_id);
  overview_dash_close_menu (GTK_WIDGET (self));
  overview_dash_repopulate (GTK_WIDGET (self), self->last_monitor,
                            self->last_max_height, self->last_active_desktop);
  if (self->changed_cb != nullptr)
    self->changed_cb (self->changed_data);
}

void
on_dash_menu_close_all (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<DashMenuCtx *> (user_data);
  WinomeDash *self = ctx->self;
  std::vector<HWND> hwnds = ctx->windows;
  overview_dash_close_menu (GTK_WIDGET (self));
  app_index_close_windows (hwnds);
  if (self->notify_changed_timer != 0) {
    g_source_remove (self->notify_changed_timer);
    self->notify_changed_timer = 0;
    g_object_unref (self);
  }
  g_object_ref (self);
  self->notify_changed_timer = g_timeout_add (140, deferred_notify_changed, self);
}

struct DashWindowCtx {
  WinomeDash *self = nullptr;
  HWND hwnd = nullptr;
  int desktop_index = -1;
};

void
on_dash_menu_window (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *wctx = static_cast<DashWindowCtx *> (user_data);
  WinomeDash *self = wctx->self;
  HWND hwnd = wctx->hwnd;
  int ws = wctx->desktop_index;
  overview_dash_close_menu (GTK_WIDGET (self));
  overview_discard_restore_focus ();
  HMONITOR win_mon = MonitorFromWindow (hwnd, MONITOR_DEFAULTTONEAREST);
  if (ws < 0 && vd::available ())
    ws = ws::window_workspace (hwnd, win_mon);
  if (ws >= 0 && ws != ws::active_for_monitor (win_mon))
    ws::switch_to (win_mon, ws);
  if (app_index_activate_hwnd (hwnd))
    dismiss_overview_from_dash (self, "dash-activate-window");
}

struct DashMoveScreenCtx {
  WinomeDash *self = nullptr;
  std::vector<HWND> hwnds;
};

void
on_dash_menu_move_to_this_screen (GtkButton *btn G_GNUC_UNUSED,
                                  gpointer user_data)
{
  auto *mctx = static_cast<DashMoveScreenCtx *> (user_data);
  if (mctx == nullptr || mctx->self == nullptr)
    return;
  WinomeDash *self = mctx->self;
  HMONITOR dst_mon = self->last_monitor;
  std::vector<HWND> hwnds = mctx->hwnds;
  overview_dash_close_menu (GTK_WIDGET (self));
  if (dst_mon == nullptr || hwnds.empty ())
    return;
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  POINT dst_pt{};
  if (GetMonitorInfoW (dst_mon, &mi)) {
    dst_pt.x = (mi.rcMonitor.left + mi.rcMonitor.right) / 2;
    dst_pt.y = (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2;
  }
  const int dst_ws = std::max (0, ws::active_for_monitor (dst_mon));
  bool any_moved = false;
  for (HWND h : hwnds) {
    if (h != nullptr && IsWindow (h)) {
      if (ws::transfer_window_to_monitor_workspace (h, dst_mon, dst_ws, dst_pt,
                                                    false)) {
        any_moved = true;
      }
    }
  }
  if (any_moved)
    overview_refresh_all_open ();
}

void
on_dash_menu_location (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<DashMenuCtx *> (user_data);
  WinomeDash *self = ctx->self;
  std::string app_id = ctx->app_id;
  std::wstring exe_path = ctx->exe_path;
  overview_dash_close_menu (GTK_WIDGET (self));
  AppEntry entry;
  if (app_index_find_by_id (app_id, &entry)) {
    overview_discard_restore_focus ();
    if (app_index_open_location (entry)) {
      dismiss_overview_from_dash (self, "dash-open-location");
      return;
    }
  }
  if (!exe_path.empty () &&
      GetFileAttributesW (exe_path.c_str ()) != INVALID_FILE_ATTRIBUTES) {
    overview_discard_restore_focus ();
    std::wstring args = L"/select,\"" + exe_path + L"\"";
    bool opened = false;
    if (should_deelevate_launch (is_process_elevated (), false,
                                 get_config ().deelevate_launched_apps)) {
      opened = launch_deelevated_best_effort (L"explorer.exe", args, L"",
                                              SW_SHOWNORMAL);
    }
    if (!opened) {
      HINSTANCE h = ShellExecuteW (nullptr, L"open", L"explorer.exe",
                                   args.c_str (), nullptr, SW_SHOWNORMAL);
      opened = reinterpret_cast<intptr_t> (h) > 32;
    }
    if (opened)
      dismiss_overview_from_dash (self, "dash-open-location");
  }
}

GtkWidget *
make_dash_sep (void)
{
  GtkWidget *sep = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_add_css_class (sep, "popup-separator-menu-item");
  return sep;
}

void
show_dash_context_menu (WinomeDash *self, int index)
{
  if (index < 0 || index >= (int)self->apps.size () ||
      index >= (int)self->tile_rects.size ()) {
    return;
  }

  overview_dash_close_menu (GTK_WIDGET (self));
  hide_label (self);
  if (self->hover_index != -1 || self->pressed_index != -1) {
    self->hover_index = -1;
    self->pressed_index = -1;
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }

  const DashApp &app = self->apps[index];
  const DashTileRect &r = self->tile_rects[index];

  GtkWidget *popover = gtk_popover_new ();
  install_bundled_fonts (popover);
  gtk_widget_add_css_class (popover, "winome-context-popover");
  gtk_widget_set_parent (popover, GTK_WIDGET (self));
  gtk_popover_set_has_arrow (GTK_POPOVER (popover), FALSE);
  gtk_popover_set_position (GTK_POPOVER (popover), GTK_POS_TOP);
  // Disable modal autohide grab so right-clicking another Dash icon/window
  // closes this menu and opens the new menu immediately in one click.
  gtk_popover_set_autohide (GTK_POPOVER (popover), FALSE);
  GdkRectangle target = {(int)r.x, (int)r.y - 6, (int)r.w, (int)r.h};
  gtk_popover_set_pointing_to (GTK_POPOVER (popover), &target);

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);

  auto *ctx = new DashMenuCtx{self, app.id, app.exe_path, app.windows, index};
  g_object_set_data_full (
      G_OBJECT (popover), "winome-dash-ctx", ctx,
      [] (gpointer p) { delete static_cast<DashMenuCtx *> (p); });

  bool is_running = !app.windows.empty ();
  AppEntry matched_entry;
  bool has_entry = app_index_find_by_id (app.id, &matched_entry);

  // Section 1 (upstream AppMenu): open window list when running.
  if (is_running) {
    GtkWidget *hdr = gtk_label_new (tr ("Open Windows", "打开的窗口"));
    gtk_label_set_xalign (GTK_LABEL (hdr), 0.0f);
    gtk_widget_add_css_class (hdr, "popup-menu-item");
    gtk_widget_add_css_class (hdr, "popup-inactive-menu-item");
    gtk_widget_set_sensitive (hdr, FALSE);
    gtk_box_append (GTK_BOX (box), hdr);

    const bool show_ws_tag =
        !get_config ().dash_isolate_workspaces &&
        ws::count_for_monitor (nullptr) > 1;
    const int cur_ws =
        self->last_active_desktop >= 0 ? self->last_active_desktop
                                       : ws::active_for_monitor (nullptr);
    int shown = 0;
    for (size_t wi = 0; wi < app.windows.size () && shown < 8; ++wi) {
      HWND hwnd = app.windows[wi];
      if (!IsWindow (hwnd))
        continue;
      int ws = (wi < app.window_desktops.size ()) ? app.window_desktops[wi] : -1;
      wchar_t wtitle[256] = L"";
      GetWindowTextW (hwnd, wtitle, 256);
      std::string title = app_wide_to_utf8 (wtitle);
      if (title.empty ())
        title = app.name;
      if (show_ws_tag && ws >= 0 && ws != cur_ws) {
        title += std::string (" · ") + tr ("Workspace ", "工作区 ") +
                 std::to_string (ws + 1);
      }
      auto *wctx = new DashWindowCtx{self, hwnd, ws};
      GtkWidget *wbtn = gtk_button_new_with_label (title.c_str ());
      gtk_widget_set_name (wbtn, "winome-dash-ctx-item");
      gtk_widget_add_css_class (wbtn, "popup-menu-item");
      gtk_widget_set_focus_on_click (wbtn, FALSE);
      GtkWidget *lbl = gtk_button_get_child (GTK_BUTTON (wbtn));
      if (GTK_IS_LABEL (lbl)) {
        gtk_label_set_xalign (GTK_LABEL (lbl), 0.0f);
        gtk_label_set_max_width_chars (GTK_LABEL (lbl), 30);
        gtk_label_set_ellipsize (GTK_LABEL (lbl), PANGO_ELLIPSIZE_END);
      }
      g_object_set_data_full (
          G_OBJECT (wbtn), "winome-dash-win-ctx", wctx,
          [] (gpointer p) { delete static_cast<DashWindowCtx *> (p); });
      g_signal_connect (wbtn, "clicked", G_CALLBACK (on_dash_menu_window),
                        wctx);
      gtk_box_append (GTK_BOX (box), wbtn);
      ++shown;
    }
    gtk_box_append (GTK_BOX (box), make_dash_sep ());
  }

  // Section 1.5 (#5/#1990): Zero-injection Windows Jump List recent items / tasks.
  {
    const auto jl_items = jump_list_query_for_app (app.id, app.exe_path, 5);
    if (!jl_items.empty ()) {
      GtkWidget *jhdr = gtk_label_new (tr ("Recent & Tasks", "最近使用与任务"));
      gtk_label_set_xalign (GTK_LABEL (jhdr), 0.0f);
      gtk_widget_add_css_class (jhdr, "popup-menu-item");
      gtk_widget_add_css_class (jhdr, "popup-inactive-menu-item");
      gtk_widget_set_sensitive (jhdr, FALSE);
      gtk_box_append (GTK_BOX (box), jhdr);

      for (const auto &je : jl_items) {
        GtkWidget *jbtn = gtk_button_new_with_label (je.title.c_str ());
        gtk_widget_set_name (jbtn, "winome-dash-ctx-item");
        gtk_widget_add_css_class (jbtn, "popup-menu-item");
        gtk_widget_set_focus_on_click (jbtn, FALSE);
        GtkWidget *jlbl = gtk_button_get_child (GTK_BUTTON (jbtn));
        if (GTK_IS_LABEL (jlbl)) {
          gtk_label_set_xalign (GTK_LABEL (jlbl), 0.0f);
          gtk_label_set_max_width_chars (GTK_LABEL (jlbl), 30);
          gtk_label_set_ellipsize (GTK_LABEL (jlbl), PANGO_ELLIPSIZE_END);
        }
        struct JumpMenuCtx {
          WinomeDash *dash;
          JumpListEntry entry;
        };
        auto *jctx = new JumpMenuCtx {self, je};
        g_signal_connect_data (
            jbtn, "clicked",
            G_CALLBACK (+[] (GtkButton *, gpointer ud) {
              auto *p = static_cast<JumpMenuCtx *> (ud);
              if (p == nullptr)
                return;
              if (p->dash != nullptr && p->dash->active_menu != nullptr)
                gtk_popover_popdown (GTK_POPOVER (p->dash->active_menu));
              jump_list_launch_entry (p->entry);
              close_overview ("dash-jump-list");
            }),
            jctx,
            [] (gpointer p, GClosure *) { delete static_cast<JumpMenuCtx *> (p); },
            static_cast<GConnectFlags> (0));
        gtk_box_append (GTK_BOX (box), jbtn);
      }
      gtk_box_append (GTK_BOX (box), make_dash_sep ());
    }
  }

  // Section 2: New Window / Open & Run as Administrator.
  bool has_disk_path =
      (has_entry && !matched_entry.is_uwp &&
       (!matched_entry.target_exe.empty () ||
        (!matched_entry.launch_path.empty () &&
         matched_entry.launch_path.rfind (L"shell:", 0) != 0))) ||
      (!has_entry && !app.exe_path.empty () &&
       GetFileAttributesW (app.exe_path.c_str ()) != INVALID_FILE_ATTRIBUTES);

  if (is_running) {
    if (!app.exe_path.empty () || has_entry) {
      gtk_box_append (
          GTK_BOX (box),
          make_dash_menu_btn (tr ("New Window", "新建窗口"),
                              G_CALLBACK (on_dash_menu_new_window), ctx));
    }
  } else {
    gtk_box_append (
        GTK_BOX (box),
        make_dash_menu_btn (tr ("Open", "打开"),
                            G_CALLBACK (on_dash_menu_activate), ctx));
  }
  // C.1: Pull all running windows of this app from other monitors onto this
  // monitor's active workspace in one click/tap (multi-monitor touch/mouse).
  if (self->last_monitor != nullptr && enumerate_monitors ().size () > 1) {
    std::vector<HWND> other_mon_hwnds;
    auto collect_if_remote = [&] (HWND h) {
      if (h == nullptr || !IsWindow (h))
        return;
      HMONITOR wm = MonitorFromWindow (h, MONITOR_DEFAULTTONEAREST);
      if (wm == nullptr || wm == self->last_monitor)
        return;
      if (std::find (other_mon_hwnds.begin (), other_mon_hwnds.end (), h) ==
          other_mon_hwnds.end ()) {
        other_mon_hwnds.push_back (h);
      }
    };
    if (has_entry) {
      for (const auto &rw : app_index_running_windows_for_entry (matched_entry))
        collect_if_remote (rw.hwnd);
    }
    for (HWND h : app.windows)
      collect_if_remote (h);
    if (!other_mon_hwnds.empty ()) {
      auto *mctx = new DashMoveScreenCtx{self, std::move (other_mon_hwnds)};
      GtkWidget *mbtn = make_dash_menu_btn (
          tr ("Move Windows to This Screen", "将窗口移至当前屏幕"),
          G_CALLBACK (on_dash_menu_move_to_this_screen), mctx);
      g_object_set_data_full (
          G_OBJECT (mbtn), "winome-dash-move-screen-ctx", mctx,
          [] (gpointer p) { delete static_cast<DashMoveScreenCtx *> (p); });
      gtk_box_append (GTK_BOX (box), mbtn);
    }
  }
  if (has_disk_path) {
    gtk_box_append (
        GTK_BOX (box),
        make_dash_menu_btn (tr ("Run as Administrator", "以管理员身份运行"),
                            G_CALLBACK (on_dash_menu_run_admin), ctx));
  }
  gtk_box_append (GTK_BOX (box), make_dash_sep ());

  // Section 3: Pin / Unpin & Open File Location.
  WinomeConfig cfg = get_config ();
  bool pinned = app.pinned || is_app_id_pinned (cfg.pinned_apps, app.id);
  gtk_box_append (
      GTK_BOX (box),
      make_dash_menu_btn (pinned ? tr ("Unpin", "取消固定")
                                 : tr ("Pin to Dash", "固定到程序坞"),
                          G_CALLBACK (on_dash_menu_toggle_pin), ctx));

  if (has_disk_path) {
    gtk_box_append (
        GTK_BOX (box),
        make_dash_menu_btn (tr ("Open File Location", "打开文件所在位置"),
                            G_CALLBACK (on_dash_menu_location), ctx));
  }

  // Section 3.5 (P5-4): Plugin-registered dash.context_menu actions.
  {
    const auto p_actions =
        plugin_host_get_context_actions ("dash.context_menu", app.id, app.name);
    if (!p_actions.empty ()) {
      gtk_box_append (GTK_BOX (box), make_dash_sep ());
      struct DashPluginActCtx {
        WinomeDash *self;
        std::string plugin_id;
        std::string action_id;
        std::string app_id;
        std::string app_name;
      };
      for (const auto &act : p_actions) {
        auto *pctx = new DashPluginActCtx{
            self, act.plugin_id, act.action_id, app.id, app.name};
        GtkWidget *pbtn = make_dash_menu_btn (
            act.title.c_str (),
            G_CALLBACK (+[] (GtkButton *, gpointer ud) {
              auto *p = static_cast<DashPluginActCtx *> (ud);
              if (p == nullptr)
                return;
              overview_dash_close_menu (GTK_WIDGET (p->self));
              plugin_host_emit_context_action (
                  p->plugin_id, "dash.context_menu", p->action_id, p->app_id,
                  p->app_name);
            }),
            pctx);
        g_object_set_data_full (
            G_OBJECT (pbtn), "winome-dash-plugin-act", pctx,
            [] (gpointer p) { delete static_cast<DashPluginActCtx *> (p); });
        gtk_box_append (GTK_BOX (box), pbtn);
      }
    }
  }

  // Section 4: Quit (close all windows) when running.
  if (is_running) {
    gtk_box_append (GTK_BOX (box), make_dash_sep ());
    gtk_box_append (
        GTK_BOX (box),
        make_dash_menu_btn (tr ("Quit", "退出"),
                            G_CALLBACK (on_dash_menu_close_all), ctx));
  }

  gtk_popover_set_child (GTK_POPOVER (popover), box);
  g_signal_connect (
      popover, "closed", G_CALLBACK (+[] (GtkPopover *p, gpointer d) {
        g_print ("[menu] dash closed\n");
        auto *dash = WINOME_DASH (d);
        if (dash->active_menu == GTK_WIDGET (p)) {
          dash->active_menu = nullptr;
          dash->active_menu_index = -1;
        }
        if (gtk_widget_get_parent (GTK_WIDGET (p)) != nullptr)
          gtk_widget_unparent (GTK_WIDGET (p));
        overview_restore_focus_if_active ();
      }),
      self);
  attach_context_popover_map_effects (popover, 140);
  attach_context_popover_keyboard_nav (popover);
  self->active_menu = popover;
  self->active_menu_index = index;
  g_print ("[menu] dash open index=%d id=%s\n", index, app.id.c_str ());
  popup_context_popover_with_foreground (popover, GTK_WIDGET (self));
}

bool
is_dash_motion_touch_input (GtkEventControllerMotion *motion)
{
  return winome::is_controller_touch_input (GTK_EVENT_CONTROLLER (motion));
}

void
on_dash_motion_enter (GtkEventControllerMotion *motion, double x, double y,
                      gpointer user_data)
{
  WinomeDash *self = WINOME_DASH (user_data);
  if (self->drag_active || self->ext_drag_active || overview_is_animating ())
    return;
  if (is_dash_motion_touch_input (motion))
    return;
  int index = tile_at (self, x, y);
  if (index != self->hover_index) {
    self->hover_index = index;
    ensure_dash_drag_anim_running (self);

    if (self->label_timeout != 0) {
      g_source_remove (self->label_timeout);
      self->label_timeout = 0;
    }
    if (index >= 0 && self->active_menu == nullptr) {
      if (self->label_reset_timeout != 0) {
        g_source_remove (self->label_reset_timeout);
        self->label_reset_timeout = 0;
      }
      if (self->label_showing) {
        place_label (self, index);
      } else {
        self->label_timeout =
            g_timeout_add (kLabelHoverTimeoutMs, label_timeout_cb, self);
      }
    } else {
      hide_label (self);
      if (self->label_showing && self->label_reset_timeout == 0) {
        self->label_reset_timeout =
            g_timeout_add (kLabelHoverTimeoutMs, label_reset_timeout_cb, self);
      }
    }
  }
}

void
on_dash_motion (GtkEventControllerMotion *motion, double x, double y,
                gpointer user_data)
{
  on_dash_motion_enter (motion, x, y, user_data);
}

void
on_dash_motion_leave (GtkEventControllerMotion *motion, gpointer user_data)
{
  (void)motion;
  WinomeDash *self = WINOME_DASH (user_data);
  if (self->drag_active || self->ext_drag_active || overview_is_animating ())
    return;
  if (self->hover_index != -1) {
    self->hover_index = -1;
    ensure_dash_drag_anim_running (self);
  }
  hide_label (self);
  if (self->label_showing && self->label_reset_timeout == 0) {
    self->label_reset_timeout =
        g_timeout_add (kLabelHoverTimeoutMs, label_reset_timeout_cb, self);
  }
}

struct DashScopeCtx {
  WinomeDash *self = nullptr;
  bool isolate = false;
};

void
on_dash_scope_menu_clicked (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *sctx = static_cast<DashScopeCtx *> (user_data);
  WinomeDash *self = sctx->self;
  bool isolate = sctx->isolate;
  overview_dash_close_menu (GTK_WIDGET (self));
  WinomeConfig cfg = get_config ();
  if (cfg.dash_isolate_workspaces != isolate) {
    cfg.dash_isolate_workspaces = isolate;
    update_config (cfg);
  }
}

void
show_dash_scope_menu (WinomeDash *self, double x, double y)
{
  overview_dash_close_menu (GTK_WIDGET (self));
  hide_label (self);
  if (self->hover_index != -1 || self->pressed_index != -1) {
    self->hover_index = -1;
    self->pressed_index = -1;
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }

  GtkWidget *popover = gtk_popover_new ();
  install_bundled_fonts (popover);
  gtk_widget_add_css_class (popover, "winome-context-popover");
  gtk_widget_set_parent (popover, GTK_WIDGET (self));
  gtk_popover_set_has_arrow (GTK_POPOVER (popover), FALSE);
  gtk_popover_set_position (GTK_POPOVER (popover), GTK_POS_TOP);
  // Disable modal autohide grab so right-clicking another Dash icon/window
  // closes this menu and opens the new menu immediately in one click.
  gtk_popover_set_autohide (GTK_POPOVER (popover), FALSE);
  GdkRectangle target = {(int)x - 4, (int)y - 10, 8, 8};
  gtk_popover_set_pointing_to (GTK_POPOVER (popover), &target);

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  GtkWidget *hdr =
      gtk_label_new (tr ("Dash Applications", "程序坞应用范围"));
  gtk_label_set_xalign (GTK_LABEL (hdr), 0.0f);
  gtk_widget_add_css_class (hdr, "popup-menu-item");
  gtk_widget_add_css_class (hdr, "popup-inactive-menu-item");
  gtk_widget_set_sensitive (hdr, FALSE);
  gtk_box_append (GTK_BOX (box), hdr);

  const bool iso = get_config ().dash_isolate_workspaces;
  auto add_opt = [&] (const char *en, const char *zh, bool want_iso) {
    std::string label =
        std::string (iso == want_iso ? "✓  " : "     ") + tr (en, zh);
    auto *sctx = new DashScopeCtx{self, want_iso};
    GtkWidget *btn = gtk_button_new_with_label (label.c_str ());
    gtk_widget_set_name (btn, "winome-dash-ctx-item");
    gtk_widget_add_css_class (btn, "popup-menu-item");
    gtk_widget_set_focus_on_click (btn, FALSE);
    GtkWidget *lbl = gtk_button_get_child (GTK_BUTTON (btn));
    if (GTK_IS_LABEL (lbl))
      gtk_label_set_xalign (GTK_LABEL (lbl), 0.0f);
    g_object_set_data_full (
        G_OBJECT (btn), "winome-dash-scope-ctx", sctx,
        [] (gpointer p) { delete static_cast<DashScopeCtx *> (p); });
    g_signal_connect (btn, "clicked", G_CALLBACK (on_dash_scope_menu_clicked),
                      sctx);
    gtk_box_append (GTK_BOX (box), btn);
  };
  add_opt ("Show Apps from All Workspaces", "显示所有工作区的应用", false);
  add_opt ("Current Workspace Only", "仅显示当前工作区的应用", true);

  gtk_popover_set_child (GTK_POPOVER (popover), box);
  g_signal_connect (
      popover, "closed", G_CALLBACK (+[] (GtkPopover *p, gpointer d) {
        auto *dash = WINOME_DASH (d);
        if (dash->active_menu == GTK_WIDGET (p)) {
          dash->active_menu = nullptr;
          dash->active_menu_index = -1;
        }
        if (gtk_widget_get_parent (GTK_WIDGET (p)) != nullptr)
          gtk_widget_unparent (GTK_WIDGET (p));
        overview_restore_focus_if_active ();
      }),
      self);
  attach_context_popover_map_effects (popover, 140);
  attach_context_popover_keyboard_nav (popover);
  self->active_menu = popover;
  self->active_menu_index = -1;
  popup_context_popover_with_foreground (popover, GTK_WIDGET (self));
}

void
on_dash_press (GtkGestureClick *gesture, int n_press G_GNUC_UNUSED, double x,
               double y, gpointer user_data)
{
  WinomeDash *self = WINOME_DASH (user_data);
  guint button =
      gtk_gesture_single_get_current_button (GTK_GESTURE_SINGLE (gesture));
  if (button != GDK_BUTTON_PRIMARY)
    return;
  int idx = tile_at (self, x, y);
  if (idx != self->pressed_index) {
    self->pressed_index = idx;
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }
}

void
on_dash_click_stopped (GtkGestureClick *gesture G_GNUC_UNUSED,
                       gpointer user_data)
{
  WinomeDash *self = WINOME_DASH (user_data);
  if (self->pressed_index != -1) {
    self->pressed_index = -1;
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }
}

gboolean
on_dash_long_press_timeout (gpointer user_data)
{
  WinomeDash *self = WINOME_DASH (user_data);
  if (self == nullptr)
    return G_SOURCE_REMOVE;
  self->drag_lp.clear_timer_fired ();
  if (self->drag_active)
    return G_SOURCE_REMOVE;
  if (self->drag_on_pill_bg) {
    self->drag_lp.on_menu_opened (g_get_monotonic_time (), false);
    show_dash_scope_menu (self, self->drag_start_x, self->drag_start_y);
    return G_SOURCE_REMOVE;
  }
  if (!self->drag_pressed || self->drag_src_index < 0 ||
      self->drag_src_index >= (int)self->apps.size ()) {
    return G_SOURCE_REMOVE;
  }
  self->drag_lp.on_menu_opened (g_get_monotonic_time ());
  if (self->pressed_index != -1 || self->hover_index != -1) {
    self->pressed_index = -1;
    self->hover_index = -1;
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }
  show_dash_context_menu (self, self->drag_src_index);
  return G_SOURCE_REMOVE;
}

void
on_dash_click (GtkGestureClick *gesture, int n_press, double x, double y,
               gpointer user_data)
{
  (void)n_press;
  WinomeDash *self = WINOME_DASH (user_data);
  const bool touch_click = is_dash_gesture_touch_input (GTK_GESTURE (gesture));
  if (self->pressed_index != -1 || (touch_click && self->hover_index != -1)) {
    self->pressed_index = -1;
    if (touch_click)
      self->hover_index = -1;
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }
  if (touch_click)
    hide_label (self);
  if (self->drag_active ||
      self->drag_lp.should_suppress_click (g_get_monotonic_time ())) {
    return;
  }

  guint button =
      gtk_gesture_single_get_current_button (GTK_GESTURE_SINGLE (gesture));
  int index = tile_at (self, x, y);

  if (button == GDK_BUTTON_SECONDARY) {
    if (index >= 0 && index < (int)self->apps.size ()) {
      gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
      show_dash_context_menu (self, index);
    } else if (x >= self->pill_x && x < self->pill_x + self->pill_w &&
               y >= self->pill_y && y < self->pill_y + self->pill_h) {
      gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
      show_dash_scope_menu (self, x, y);
    }
    return;
  }

  if (button == GDK_BUTTON_MIDDLE) {
    if (index >= 0 && index < (int)self->apps.size ()) {
      gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
      hide_label (self);
      self->label_showing = false;
      activate_app (self, index, true);
    }
    return;
  }

  if (button != GDK_BUTTON_PRIMARY)
    return;

  if (index < 0) {
    // Claim clicks landing on the dash pill padding so they do not bubble up
    // to the parent overview click handler and trigger redundant restacks.
    if (x >= self->pill_x && x < self->pill_x + self->pill_w &&
        y >= self->pill_y && y < self->pill_y + self->pill_h) {
      gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    }
    return;
  }

  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  if (self->hover_index != -1 || self->pressed_index != -1) {
    self->hover_index = -1;
    self->pressed_index = -1;
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }
  hide_label (self);
  self->label_showing = false;
  GdkEvent *ev = gtk_gesture_get_last_event (
      GTK_GESTURE (gesture),
      gtk_gesture_single_get_current_sequence (GTK_GESTURE_SINGLE (gesture)));
  GdkModifierType mods =
      ev != nullptr ? gdk_event_get_modifier_state (ev)
                    : static_cast<GdkModifierType> (0);
  if (index < (int)self->apps.size ()) {
    const bool ctrl_held =
        ((mods & GDK_CONTROL_MASK) != 0) ||
        ((GetKeyState (VK_CONTROL) & 0x8000) != 0);
    activate_app (self, index, ctrl_held);
  } else {
    activate_show_apps (self, mods);
  }
}

void
on_dash_drag_begin (GtkGestureDrag *gesture, double start_x,
                    double start_y, gpointer user_data)
{
  WinomeDash *self = WINOME_DASH (user_data);
  const bool had_wmptr_menu = self->wmptr_long_press_menu_opened;
  self->wmptr_long_press_menu_opened = false;
  cancel_dash_internal_drag (self, false);
  const bool touch_input = is_dash_gesture_touch_input (GTK_GESTURE (gesture));
  int idx = tile_at (self, start_x, start_y);
  if (idx < 0 || idx >= (int)self->apps.size ()) {
    if (idx < 0 && start_x >= self->pill_x &&
        start_x < self->pill_x + self->pill_w && start_y >= self->pill_y &&
        start_y < self->pill_y + self->pill_h) {
      const bool already_pill_menu =
          (self->active_menu != nullptr && self->active_menu_index < 0);
      self->drag_on_pill_bg = true;
      self->drag_start_x = start_x;
      self->drag_start_y = start_y;
      self->drag_lp.menu_opened = already_pill_menu || had_wmptr_menu;
      if (!self->drag_lp.menu_opened) {
        self->drag_lp.arm_default_timer (on_dash_long_press_timeout, self);
      }
    }
    return;
  }

  // Mirror App Grid's on_main_drag_begin: check the live menu & owning tile
  // directly (not only a one-shot boolean) so dragging after long-press ALWAYS
  // starts cleanly regardless of which timer opened the menu.
  const bool already_menu_open =
      (self->active_menu != nullptr &&
       (self->active_menu_index == idx || had_wmptr_menu));
  self->drag_pressed = true;
  self->drag_is_touch = touch_input;
  self->drag_lp.begin_press (touch_input, already_menu_open);
  self->drag_src_index = idx;
  self->drag_src_pinned = self->apps[idx].pinned;
  self->drag_app_id = self->apps[idx].id;
  self->drag_exe_path = self->apps[idx].exe_path;
  self->drag_start_x = start_x;
  self->drag_start_y = start_y;
  const DashTileRect &r = self->tile_rects[idx];
  self->drag_grab_off_x = start_x - (r.x + kTilePad);
  self->drag_grab_off_y = start_y - (r.y + kTilePad);
  if (!already_menu_open) {
    self->drag_lp.arm_default_timer (on_dash_long_press_timeout, self);
  }
}

void
on_dash_drag_update (GtkGestureDrag *gesture, double dx, double dy,
                     gpointer user_data)
{
  WinomeDash *self = WINOME_DASH (user_data);
  if (self->drag_on_pill_bg) {
    if (std::hypot (dx, dy) >= kDashDragThresholdPx) {
      self->drag_lp.cancel_timer ();
      self->drag_on_pill_bg = false;
    }
    return;
  }
  if (!self->drag_pressed || self->drag_src_index < 0 ||
      self->drag_src_index >= (int)self->apps.size ()) {
    return;
  }

  if (!self->drag_active) {
    const auto decision = self->drag_lp.classify_motion (
        self->drag_is_touch, dx, dy, kDashDragThresholdPx);
    if (decision == winome::LongPressDragDecision::Pending)
      return;
    // Match App Grid touch interaction: require long-press menu before entering
    // touch drag so ordinary swipes never accidentally rip Dash icons out.
    if (decision == winome::LongPressDragDecision::CancelPress) {
      cancel_dash_internal_drag (self, false);
      return;
    }
    self->drag_lp.consume_for_drag ();
    self->drag_active = true;
    self->drag_anim_src_index = self->drag_src_index;
    self->drag_src_scale_cur = 1.0;
    self->drag_src_scale_target = 0.0;
    self->pressed_index = -1;
    self->hover_index = -1;
    overview_dash_close_menu (GTK_WIDGET (self));
    hide_label (self);
    self->label_showing = false;
    if (gesture != nullptr)
      gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    ensure_dash_drag_anim_running (self);

    if (self->root_fixed != nullptr &&
        self->apps[self->drag_src_index].icon != nullptr) {
      double dash_scale = 1.0;
      graphene_point_t p0 = GRAPHENE_POINT_INIT (0.f, 0.f);
      graphene_point_t p1 = GRAPHENE_POINT_INIT (100.f, 0.f);
      graphene_point_t q0{}, q1{};
      if (gtk_widget_compute_point (GTK_WIDGET (self), self->root_fixed, &p0,
                                    &q0) &&
          gtk_widget_compute_point (GTK_WIDGET (self), self->root_fixed, &p1,
                                    &q1)) {
        const double d = std::hypot (q1.x - q0.x, q1.y - q0.y);
        if (d > 10.0)
          dash_scale = d / 100.0;
      }
      // Match App Grid / GNOME AppIcon.getDragActor(): bare shrunken icon
      // centered cleanly under cursor on L1 GPU DragIcon layer (above L6a/L6b/L6c/L5).
      const int ghost_css = std::clamp (
          static_cast<int> (std::lround (self->icon_size * 0.68)), 36, 56);
      const int ghost_root_sz = std::max (
          24, static_cast<int> (std::lround (ghost_css * dash_scale)));
      self->drag_ghost_size = ghost_root_sz;

      POINT scr{};
      int win_scale = 1;
      if (dcomp_drag_icon_ghost_is_available () &&
          dash_widget_point_to_screen (self, self->drag_start_x,
                                       self->drag_start_y, &scr, &win_scale) &&
          dcomp_drag_icon_ghost_set_texture (
              self->apps[self->drag_src_index].icon,
              std::max (24, ghost_root_sz * win_scale), win_scale) &&
          dcomp_drag_icon_ghost_show (scr.x, scr.y, 0, 0, 1.0f)) {
        self->drag_ghost_dcomp = true;
      } else {
        GtkWidget *pic = gtk_picture_new_for_paintable (
            GDK_PAINTABLE (self->apps[self->drag_src_index].icon));
        gtk_picture_set_content_fit (GTK_PICTURE (pic), GTK_CONTENT_FIT_CONTAIN);
        gtk_widget_set_size_request (pic, ghost_root_sz, ghost_root_sz);
        gtk_widget_set_can_target (pic, FALSE);
        gtk_widget_set_opacity (pic, 1.0);
        gtk_fixed_put (GTK_FIXED (self->root_fixed), pic, 0, 0);
        gtk_widget_insert_before (pic, self->root_fixed, nullptr);
        self->drag_ghost = pic;
        g_object_add_weak_pointer (
            G_OBJECT (pic), reinterpret_cast<gpointer *> (&self->drag_ghost));
      }
    }
  }

  const double cur_x = self->drag_start_x + dx;
  const double cur_y = self->drag_start_y + dy;

  if (self->drag_ghost_dcomp) {
    POINT scr{};
    if (dash_widget_point_to_screen (self, cur_x, cur_y, &scr, nullptr))
      dcomp_drag_icon_ghost_show (scr.x, scr.y, 0, 0, 1.0f);
  }

  double root_x = cur_x;
  double root_y = cur_y;
  if (self->root_fixed != nullptr) {
    graphene_point_t src_pt = GRAPHENE_POINT_INIT ((float)cur_x, (float)cur_y);
    graphene_point_t dst_pt = GRAPHENE_POINT_INIT (0.f, 0.f);
    if (gtk_widget_compute_point (GTK_WIDGET (self), self->root_fixed,
                                  &src_pt, &dst_pt)) {
      root_x = dst_pt.x;
      root_y = dst_pt.y;
      if (!self->drag_ghost_dcomp && self->drag_ghost != nullptr) {
        gtk_fixed_move (GTK_FIXED (self->root_fixed), self->drag_ghost,
                        root_x - self->drag_ghost_size * 0.5,
                        root_y - self->drag_ghost_size * 0.5);
        gtk_widget_insert_before (self->drag_ghost, self->root_fixed, nullptr);
      }
    }
  }

  const int show_apps_idx = (int)self->apps.size ();
  const int hit = tile_at (self, cur_x, cur_y);
  const bool near_pill =
      (cur_x >= self->pill_x - 16.0 &&
       cur_x <= self->pill_x + self->pill_w + 16.0 &&
       cur_y >= self->pill_y - 28.0 &&
       cur_y <= self->pill_y + self->pill_h + 24.0);

  int new_slot = -1;
  bool new_unpin = false;

  if (hit == show_apps_idx && self->drag_src_pinned) {
    new_unpin = true;
    if (self->ws_drop_cb != nullptr) {
      self->ws_drop_cb (std::string{}, std::wstring{}, -10000.0, -10000.0,
                        false, self->ws_drop_data);
    }
  } else if (near_pill) {
    if (self->ws_drop_cb != nullptr) {
      self->ws_drop_cb (std::string{}, std::wstring{}, -10000.0, -10000.0,
                        false, self->ws_drop_data);
    }
    const double fav_zone_right =
        (self->separator_x >= 0)
            ? (self->separator_x + kSeparatorGap)
            : (self->pinned_count > 0 &&
                       self->pinned_count <= (int)self->tile_rects.size ()
                   ? (self->tile_rects[self->pinned_count - 1].x +
                      self->tile_rects[self->pinned_count - 1].w + 12.0)
                   : (self->pill_x + self->pill_w));
    const bool in_fav_zone =
        self->drag_src_pinned || self->pinned_count == 0 ||
        cur_x <= fav_zone_right;
    if (in_fav_zone) {
      std::vector<double> centers = dash_pinned_tile_centers (self);
      int slot = dash_drop_slot_for_x (cur_x, self->pinned_count, centers);
      if (self->drag_src_pinned &&
          (slot == self->drag_src_index || slot == self->drag_src_index + 1)) {
        slot = -1;
      }
      new_slot = slot;
    }
  } else {
    if (self->ws_drop_cb != nullptr) {
      self->ws_drop_cb (self->drag_app_id, self->drag_exe_path, root_x, root_y,
                        false, self->ws_drop_data);
    }
  }

  const bool unpin_changed = (new_unpin != self->drag_over_show_apps_unpin);
  if (new_slot != self->drag_drop_slot || unpin_changed) {
    self->drag_drop_slot = new_slot;
    self->drag_over_show_apps_unpin = new_unpin;
    if (new_unpin)
      place_label (self, show_apps_idx, tr ("Unpin", "取消固定"));
    else if (unpin_changed)
      hide_label (self);
    ensure_dash_drag_anim_running (self);
  }
}

void
on_dash_drag_end (GtkGestureDrag *gesture G_GNUC_UNUSED, double dx, double dy,
                  gpointer user_data)
{
  WinomeDash *self = WINOME_DASH (user_data);
  if (!self->drag_active) {
    if (self->drag_lp.menu_opened)
      self->drag_lp.refresh_suppress (g_get_monotonic_time ());
    cancel_dash_internal_drag (self, false);
    return;
  }

  const std::string app_id = self->drag_app_id;
  const std::wstring exe_path = self->drag_exe_path;
  const bool src_pinned = self->drag_src_pinned;
  const int drop_slot = self->drag_drop_slot;
  const bool drop_unpin = self->drag_over_show_apps_unpin;
  const double cur_x = self->drag_start_x + dx;
  const double cur_y = self->drag_start_y + dy;

  double root_x = cur_x;
  double root_y = cur_y;
  if (self->root_fixed != nullptr) {
    graphene_point_t src_pt = GRAPHENE_POINT_INIT ((float)cur_x, (float)cur_y);
    graphene_point_t dst_pt = GRAPHENE_POINT_INIT (0.f, 0.f);
    if (gtk_widget_compute_point (GTK_WIDGET (self), self->root_fixed,
                                  &src_pt, &dst_pt)) {
      root_x = dst_pt.x;
      root_y = dst_pt.y;
    }
  }

  cancel_dash_internal_drag (self, false);

  bool fav_changed = false;
  if (drop_unpin && src_pinned) {
    fav_changed = set_app_id_pinned (app_id, false);
  } else if (drop_slot >= 0) {
    fav_changed = pin_app_id_at (app_id, drop_slot);
  } else if (self->ws_drop_cb != nullptr) {
    const bool near_pill =
        (cur_x >= self->pill_x - 16.0 &&
         cur_x <= self->pill_x + self->pill_w + 16.0 &&
         cur_y >= self->pill_y - 28.0 &&
         cur_y <= self->pill_y + self->pill_h + 24.0);
    if (!near_pill) {
      self->ws_drop_cb (app_id, exe_path, root_x, root_y, true,
                        self->ws_drop_data);
    } else {
      self->ws_drop_cb (std::string{}, std::wstring{}, -10000.0, -10000.0,
                        false, self->ws_drop_data);
    }
  }

  if (fav_changed) {
    overview_dash_repopulate (GTK_WIDGET (self), self->last_monitor,
                              self->last_max_height, self->last_active_desktop);
    if (self->changed_cb != nullptr)
      self->changed_cb (self->changed_data);
  }
}

void
on_dash_drag_cancel (GtkGesture *gesture G_GNUC_UNUSED,
                     GdkEventSequence *seq G_GNUC_UNUSED, gpointer user_data)
{
  cancel_dash_internal_drag (WINOME_DASH (user_data), true);
}

// --- widget ------------------------------------------------------------------

static void
winome_dash_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  WinomeDash *self = WINOME_DASH (widget);
  resolve_colors (self);

  int w = gtk_widget_get_width (widget);
  int h = gtk_widget_get_height (widget);
  if (w <= 0 || h <= 0)
    return;

  const double live_pill_w =
      (self->pill_w_cur > 1.0) ? self->pill_w_cur : static_cast<double> (self->pill_w);
  const double live_pill_h =
      (self->pill_h_cur > 1.0) ? self->pill_h_cur : static_cast<double> (self->pill_h);
  const double live_icon_sz =
      (self->icon_size_cur > 1.0) ? self->icon_size_cur
                                  : static_cast<double> (self->icon_size);
  const double live_tile_sz = live_icon_sz + 2.0 * kTilePad;
  const double pill_cx = self->pill_x + self->pill_w * 0.5;
  const double pill_y_draw = self->pill_y + (self->pill_h - live_pill_h);
  const double tile_y_draw = pill_y_draw + kDashPadV;

  // .dash-background pill with subtle 1px GNOME border (smoothly animates
  // width/height around widget center & bottom anchor during icon add/remove,
  // size tier shifts, and external App Grid drag-over).
  graphene_rect_t pill_rect;
  graphene_rect_init (
      &pill_rect,
      static_cast<float> (pill_cx - (live_pill_w + self->ext_gap_cur) * 0.5),
      static_cast<float> (pill_y_draw),
      static_cast<float> (live_pill_w + self->ext_gap_cur),
      static_cast<float> (live_pill_h));
  GskRoundedRect pill;
  gsk_rounded_rect_init_from_rect (&pill, &pill_rect, (float)kDashPillRadius);
  gtk_snapshot_push_rounded_clip (snapshot, &pill);
  gtk_snapshot_append_color (snapshot, &self->pill_color, &pill_rect);
  gtk_snapshot_pop (snapshot);
  const float border_w[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  const GdkRGBA border_c[4] = {self->pill_border_color, self->pill_border_color,
                               self->pill_border_color, self->pill_border_color};
  gtk_snapshot_append_border (snapshot, &pill, border_w, border_c);

  // Separator between Pinned Favorites and Unpinned Running Apps.
  if (self->separator_x >= 0) {
    graphene_rect_t sep_rect;
    graphene_rect_init (
        &sep_rect,
        static_cast<float> (self->separator_x + self->sep_anim_dx),
        static_cast<float> (pill_y_draw + kDashPadV + 6.0), 1.0f,
        static_cast<float> (std::max (live_pill_h - 2.0 * kDashPadV - 12.0, 8.0)));
    gtk_snapshot_append_color (snapshot, &self->sep_color, &sep_rect);
  }

  // Outgoing removed/unpinned icons scaling & fading out cleanly (200ms).
  for (const LeavingDashIcon &li : self->leaving_icons) {
    if (li.icon == nullptr || li.progress <= 0.01)
      continue;
    const double lp =
        ease_sample (Ease::ease_out_quad, std::clamp (li.progress, 0.0, 1.0));
    const double cx = pill_cx + li.cx_from_center;
    const double cy = tile_y_draw + live_tile_sz * 0.5;
    const float sc = static_cast<float> (0.35 + 0.65 * lp);
    const double icon_box = std::max (16.0, li.tile_size - 2.0 * kTilePad);
    const double tw = gdk_texture_get_width (li.icon);
    const double th = gdk_texture_get_height (li.icon);
    if (tw <= 0.0 || th <= 0.0)
      continue;
    const double fit = std::min (icon_box / tw, icon_box / th);
    const double dw = tw * fit;
    const double dh = th * fit;
    graphene_rect_t icon_rect;
    graphene_rect_init (&icon_rect, static_cast<float> (cx - dw * 0.5),
                        static_cast<float> (cy - dh * 0.5),
                        static_cast<float> (dw), static_cast<float> (dh));
    gtk_snapshot_push_opacity (snapshot, lp);
    graphene_point_t p_in =
        GRAPHENE_POINT_INIT (static_cast<float> (cx), static_cast<float> (cy));
    graphene_point_t p_out = GRAPHENE_POINT_INIT (static_cast<float> (-cx),
                                                  static_cast<float> (-cy));
    gtk_snapshot_save (snapshot);
    gtk_snapshot_translate (snapshot, &p_in);
    gtk_snapshot_scale (snapshot, sc, sc);
    gtk_snapshot_translate (snapshot, &p_out);
    gtk_snapshot_append_scaled_texture (snapshot, li.icon,
                                        GSK_SCALING_FILTER_LINEAR, &icon_rect);
    gtk_snapshot_restore (snapshot);
    gtk_snapshot_pop (snapshot);
  }

  // Tiles (with smooth FLIP sibling-shift, pop-in scale, hover/active fade,
  // icon size tier interpolation, and scaleAndFade source vacate).
  for (int i = 0; i < (int)self->tile_rects.size (); ++i) {
    const double anim_dx =
        (i < (int)self->tile_anim_dx.size ()) ? self->tile_anim_dx[i] : 0.0;
    const double tile_cx =
        self->tile_rects[i].x + anim_dx + self->tile_rects[i].w * 0.5;
    DashTileRect r{tile_cx - live_tile_sz * 0.5, tile_y_draw, live_tile_sz,
                   live_tile_sz};
    const bool is_show_apps = (i == (int)self->apps.size ());
    const bool is_anim_src =
        (i == self->drag_anim_src_index && self->drag_src_scale_cur < 0.995);
    const double appear_raw =
        (i < (int)self->tile_appear_progress.size ())
            ? self->tile_appear_progress[i]
            : 1.0;
    const double appear_eased =
        (appear_raw < 0.999)
            ? ease_sample (Ease::ease_out_quad,
                           std::clamp (appear_raw, 0.0, 1.0))
            : 1.0;
    const double src_factor = is_anim_src ? self->drag_src_scale_cur : 1.0;
    const double combined_opacity = src_factor * appear_eased;
    if (combined_opacity <= 0.01)
      continue;

    const bool need_xform = (combined_opacity < 0.995);
    if (need_xform) {
      gtk_snapshot_push_opacity (snapshot, combined_opacity);
      const float s = static_cast<float> (
          (is_anim_src ? (0.5 + 0.5 * self->drag_src_scale_cur) : 1.0) *
          (0.35 + 0.65 * appear_eased));
      const float cx = static_cast<float> (r.x + r.w * 0.5);
      const float cy = static_cast<float> (r.y + r.h * 0.5);
      graphene_point_t p_in = GRAPHENE_POINT_INIT (cx, cy);
      graphene_point_t p_out = GRAPHENE_POINT_INIT (-cx, -cy);
      gtk_snapshot_save (snapshot);
      gtk_snapshot_translate (snapshot, &p_in);
      gtk_snapshot_scale (snapshot, s, s);
      gtk_snapshot_translate (snapshot, &p_out);
    }

    // .overview-icon tile background (smoothly blended hover / checked / active).
    const double hover_a =
        (i < (int)self->tile_hover_alpha.size ()) ? self->tile_hover_alpha[i] : 0.0;
    const double checked_a = is_show_apps ? self->show_apps_active_alpha : 0.0;
    const bool is_pressed = (i == self->pressed_index);
    if (is_pressed || hover_a > 0.01 || checked_a > 0.01) {
      graphene_rect_t rect;
      graphene_rect_init (&rect, static_cast<float> (r.x),
                          static_cast<float> (r.y), static_cast<float> (r.w),
                          static_cast<float> (r.h));
      GskRoundedRect rounded;
      gsk_rounded_rect_init_from_rect (&rounded, &rect, (float)kTileRadius);
      gtk_snapshot_push_rounded_clip (snapshot, &rounded);
      if (is_pressed) {
        gtk_snapshot_append_color (snapshot, &self->tile_active_color, &rect);
      } else {
        if (checked_a > 0.01) {
          GdkRGBA c = self->tile_checked_color;
          c.alpha *= static_cast<float> (checked_a);
          gtk_snapshot_append_color (snapshot, &c, &rect);
        }
        if (hover_a > 0.01) {
          GdkRGBA hcol = self->tile_hover_color;
          hcol.alpha *= static_cast<float> (hover_a);
          gtk_snapshot_append_color (snapshot, &hcol, &rect);
        }
      }
      gtk_snapshot_pop (snapshot);
    }

    // Icon.
    GdkTexture *texture = nullptr;
    if (i < (int)self->apps.size ())
      texture = self->apps[i].icon;

    if (texture != nullptr) {
      double tw = gdk_texture_get_width (texture);
      double th = gdk_texture_get_height (texture);
      double scale = std::min (live_icon_sz / tw, live_icon_sz / th);
      double dw = tw * scale, dh = th * scale;
      graphene_rect_t icon_rect;
      graphene_rect_init (
          &icon_rect,
          static_cast<float> (r.x + kTilePad + (live_icon_sz - dw) / 2.0),
          static_cast<float> (r.y + kTilePad + (live_icon_sz - dh) / 2.0),
          static_cast<float> (dw), static_cast<float> (dh));
      gtk_snapshot_append_scaled_texture (snapshot, texture,
                                          GSK_SCALING_FILTER_LINEAR,
                                          &icon_rect);
    } else if (is_show_apps) {
      // Show Apps: view-app-grid-symbolic as a crisp 3x3 dot grid in a single
      // bounded Cairo node (avoiding 9 per-dot GskRoundedClipNode allocations
      // on every full-redraw animation frame).
      double pad = live_icon_sz * 0.16;
      double grid = live_icon_sz - 2.0 * pad;
      double dot_r = grid / 8.5;
      double step = grid / 3.0;
      double x0 = r.x + kTilePad + pad, y0 = r.y + kTilePad + pad;
      graphene_rect_t dots_bounds;
      graphene_rect_init (&dots_bounds, (float)x0, (float)y0, (float)grid,
                          (float)grid);
      cairo_t *cr = gtk_snapshot_append_cairo (snapshot, &dots_bounds);
      cairo_set_source_rgba (cr, self->fg_color.red, self->fg_color.green,
                             self->fg_color.blue, self->fg_color.alpha);
      for (int dy = 0; dy < 3; ++dy) {
        for (int dx = 0; dx < 3; ++dx) {
          cairo_new_sub_path (cr);
          cairo_arc (cr, x0 + dx * step + step * 0.5,
                     y0 + dy * step + step * 0.5, dot_r, 0.0,
                     2.0 * 3.14159265358979323846);
        }
      }
      cairo_fill (cr);
      cairo_destroy (cr);
    }

    // Running dot: centered cleanly in the bottom padding BELOW the tile
    // (upstream _dash.scss .app-grid-running-dot), smoothly faded in/out.
    const double dot_a =
        (i < (int)self->apps.size () && i < (int)self->tile_dot_alpha.size ())
            ? self->tile_dot_alpha[i]
            : 0.0;
    if (dot_a > 0.01) {
      double cx = r.x + r.w / 2.0;
      double dy = r.y + r.h + 2.5;
      graphene_rect_t dot;
      graphene_rect_init (&dot, static_cast<float> (cx - kDotSize / 2.0),
                          static_cast<float> (dy), (float)kDotSize,
                          (float)kDotSize);
      GskRoundedRect rr;
      gsk_rounded_rect_init_from_rect (&rr, &dot, (float)(kDotSize / 2.0));
      GdkRGBA dcol = self->fg_color;
      dcol.alpha *= static_cast<float> (dot_a);
      gtk_snapshot_push_rounded_clip (snapshot, &rr);
      gtk_snapshot_append_color (snapshot, &dcol, &dot);
      gtk_snapshot_pop (snapshot);
    }

    // Zero-injection unread numeric badge pill (#17) at top-right of icon.
    const double badge_a =
        (i < (int)self->apps.size () && i < (int)self->tile_badge_alpha.size ())
            ? self->tile_badge_alpha[i]
            : 0.0;
    if (i < (int)self->apps.size () && self->apps[i].unread_count > 0 &&
        badge_a > 0.01) {
      const int cnt = self->apps[i].unread_count;
      char btxt[12];
      if (cnt > 99)
        std::snprintf (btxt, sizeof (btxt), "99+");
      else
        std::snprintf (btxt, sizeof (btxt), "%d", cnt);

      PangoLayout *pl = gtk_widget_create_pango_layout (widget, btxt);
      PangoFontDescription *fd = pango_font_description_from_string ("Sans Bold 8");
      pango_layout_set_font_description (pl, fd);
      pango_font_description_free (fd);
      int tw = 0, th = 0;
      pango_layout_get_pixel_size (pl, &tw, &th);

      const float bh = std::max (16.0f, static_cast<float> (th) + 4.0f);
      const float bw = std::max (bh, static_cast<float> (tw) + 9.0f);
      const float bx = static_cast<float> (r.x + r.w) - bw - 1.0f;
      const float by = static_cast<float> (r.y) + 1.0f;

      if (badge_a < 0.995)
        gtk_snapshot_push_opacity (snapshot, badge_a);

      graphene_rect_t br;
      graphene_rect_init (&br, bx, by, bw, bh);
      GskRoundedRect brr;
      gsk_rounded_rect_init_from_rect (&brr, &br, bh * 0.5f);
      const GdkRGBA badge_bg = {0.878f, 0.106f, 0.141f, 0.96f};
      const GdkRGBA badge_fg = {1.0f, 1.0f, 1.0f, 1.0f};
      gtk_snapshot_push_rounded_clip (snapshot, &brr);
      gtk_snapshot_append_color (snapshot, &badge_bg, &br);
      gtk_snapshot_pop (snapshot);

      gtk_snapshot_save (snapshot);
      graphene_point_t pt = {bx + (bw - static_cast<float> (tw)) * 0.5f,
                             by + (bh - static_cast<float> (th)) * 0.5f};
      gtk_snapshot_translate (snapshot, &pt);
      gtk_snapshot_append_layout (snapshot, pl, &badge_fg);
      gtk_snapshot_restore (snapshot);
      if (badge_a < 0.995)
        gtk_snapshot_pop (snapshot);
      g_object_unref (pl);
    }

    if (need_xform) {
      gtk_snapshot_restore (snapshot);
      gtk_snapshot_pop (snapshot);
    }
  }
}

static void
winome_dash_measure (GtkWidget *widget, GtkOrientation orientation,
                     int for_size, int *minimum, int *natural,
                     int *minimum_baseline, int *natural_baseline)
{
  (void)for_size;
  WinomeDash *self = WINOME_DASH (widget);
  if (orientation == GTK_ORIENTATION_HORIZONTAL)
    *natural = self->pill_w + 2 * kDashSidePadding;
  else
    *natural = self->pill_h + kDashBottomMargin;
  *minimum = *natural;
  *minimum_baseline = *natural_baseline = -1;
}

static void
winome_dash_init (WinomeDash *self)
{
  // g_object_new zero-fills C structs without running C++ constructors or
  // default member initializers.
  new (&self->drag_app_id) std::string ();
  new (&self->drag_exe_path) std::wstring ();
  new (&self->ext_drag_app_id) std::string ();
  new (&self->apps) std::vector<DashApp> ();
  new (&self->tile_rects) std::vector<DashTileRect> ();
  new (&self->tile_anim_dx) std::vector<double> ();
  new (&self->tile_appear_progress) std::vector<double> ();
  new (&self->tile_hover_alpha) std::vector<double> ();
  new (&self->tile_dot_alpha) std::vector<double> ();
  new (&self->tile_badge_alpha) std::vector<double> ();
  new (&self->leaving_icons) std::vector<LeavingDashIcon> ();
  self->has_initial_layout = false;
  self->pill_w_cur = 0.0;
  self->pill_h_cur = 0.0;
  self->icon_size_cur = 64.0;
  self->show_apps_active_alpha = 0.0;
  self->active_menu_index = -1;
  self->drag_src_index = -1;
  self->drag_drop_slot = -1;
  self->ext_drag_drop_slot = -1;
  self->ext_gap_last_slot = -1;
  self->drag_anim_src_index = -1;
  self->drag_src_scale_cur = 1.0;
  self->drag_src_scale_target = 1.0;
  self->drag_ghost_size = 48;
  self->separator_x = -1;
  self->icon_size = 64;
  self->item_gap = kItemGap;
  self->hover_index = -1;
  self->pressed_index = -1;
  self->last_max_height = 96;
  self->last_active_desktop = -1;
  gtk_widget_set_overflow (GTK_WIDGET (self), GTK_OVERFLOW_VISIBLE);
  gtk_widget_set_focusable (GTK_WIDGET (self), FALSE);
  gtk_widget_set_focus_on_click (GTK_WIDGET (self), FALSE);
  gtk_widget_set_cursor_from_name (GTK_WIDGET (self), "default");
}

static void
winome_dash_dispose (GObject *object)
{
  WinomeDash *self = WINOME_DASH (object);
  if (self->drag_anim_tick_id != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self),
                                     self->drag_anim_tick_id);
    self->drag_anim_tick_id = 0;
  }
  cancel_dash_internal_drag (self, false);
  overview_dash_external_drag_cancel (GTK_WIDGET (self));
  overview_dash_close_menu (GTK_WIDGET (self));
  if (self->notify_changed_timer != 0) {
    g_source_remove (self->notify_changed_timer);
    self->notify_changed_timer = 0;
    g_object_unref (self);
  }
  self->changed_cb = nullptr;
  self->changed_data = nullptr;
  self->show_apps_cb = nullptr;
  self->show_apps_data = nullptr;
  self->ws_drop_cb = nullptr;
  self->ws_drop_data = nullptr;
  if (self->label_timeout != 0) {
    g_source_remove (self->label_timeout);
    self->label_timeout = 0;
  }
  if (self->label_reset_timeout != 0) {
    g_source_remove (self->label_reset_timeout);
    self->label_reset_timeout = 0;
  }
  self->label_showing = false;
  ++self->label_anim_gen;
  ++self->icon_load_gen;
  if (self->label != nullptr) {
    GtkWidget *lbl = self->label;
    g_object_remove_weak_pointer (G_OBJECT (lbl),
                                  reinterpret_cast<gpointer *> (&self->label));
    self->label = nullptr;
    gtk_widget_set_visible (lbl, FALSE);
    if (self->root_fixed != nullptr &&
        gtk_widget_get_parent (lbl) == self->root_fixed) {
      gtk_fixed_remove (GTK_FIXED (self->root_fixed), lbl);
    }
  }
  if (self->root_fixed != nullptr) {
    g_object_remove_weak_pointer (
        G_OBJECT (self->root_fixed),
        reinterpret_cast<gpointer *> (&self->root_fixed));
    self->root_fixed = nullptr;
  }
  clear_leaving_icons (self);
  clear_apps (self);
  G_OBJECT_CLASS (winome_dash_parent_class)->dispose (object);
}

static void
winome_dash_finalize (GObject *object)
{
  WinomeDash *self = WINOME_DASH (object);
  using DashAppVecT = std::vector<DashApp>;
  using RectVecT = std::vector<DashTileRect>;
  using DoubleVecT = std::vector<double>;
  using LeavingVecT = std::vector<LeavingDashIcon>;
  using StrT = std::string;
  using WStrT = std::wstring;
  self->leaving_icons.~LeavingVecT ();
  self->tile_badge_alpha.~DoubleVecT ();
  self->tile_dot_alpha.~DoubleVecT ();
  self->tile_hover_alpha.~DoubleVecT ();
  self->tile_appear_progress.~DoubleVecT ();
  self->tile_anim_dx.~DoubleVecT ();
  self->tile_rects.~RectVecT ();
  self->apps.~DashAppVecT ();
  self->ext_drag_app_id.~StrT ();
  self->drag_exe_path.~WStrT ();
  self->drag_app_id.~StrT ();
  G_OBJECT_CLASS (winome_dash_parent_class)->finalize (object);
}

static void
winome_dash_size_allocate (GtkWidget *widget, int width, int height,
                           int baseline)
{
  GTK_WIDGET_CLASS (winome_dash_parent_class)
      ->size_allocate (widget, width, height, baseline);
  WinomeDash *self = WINOME_DASH (widget);
  if (self->active_menu != nullptr)
    gtk_popover_present (GTK_POPOVER (self->active_menu));
}

static void
winome_dash_class_init (WinomeDashClass *klass)
{
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  widget_class->snapshot = winome_dash_snapshot;
  widget_class->measure = winome_dash_measure;
  widget_class->size_allocate = winome_dash_size_allocate;

  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  object_class->dispose = winome_dash_dispose;
  object_class->finalize = winome_dash_finalize;
}

std::string
display_name_for_window (HWND hwnd, const std::wstring &exe)
{
  wchar_t title[256] = L"";
  GetWindowTextW (hwnd, title, 256);

  std::wstring exe_lower = exe;
  std::transform (exe_lower.begin (), exe_lower.end (), exe_lower.begin (),
                  towlower);
  bool is_frame_host =
      exe_lower.find (L"applicationframehost.exe") != std::wstring::npos;

  std::string name;
  if (is_frame_host || exe.empty ())
    name = utf8 (title);
  else {
    name = exe_file_description (exe);
    if (name.empty ())
      name = utf8 (title);
  }
  return name.empty () ? std::string ("Application") : name;
}

std::string
pinned_fallback_label (const std::string &id)
{
  size_t sep = id.find_last_of ("\\/");
  std::string base = (sep != std::string::npos) ? id.substr (sep + 1) : id;
  if (base.size () > 4 &&
      (base.rfind (".exe") == base.size () - 4 ||
       base.rfind (".lnk") == base.size () - 4)) {
    base.resize (base.size () - 4);
  }
  if (!base.empty ())
    base[0] = (char)toupper ((unsigned char)base[0]);
  return base.empty () ? std::string ("App") : base;
}

}  // namespace

// Exported for the overview window-preview hover chrome (windowPreview.js
// shows the window's application icon at ICON_SIZE 64 logical px on hover).
void
note_window_flash (HWND hwnd, bool flashing)
{
  if (hwnd == nullptr)
    return;
  std::lock_guard<std::mutex> lk (g_flash_mu);
  if (flashing)
    g_flashing_hwnds.insert (hwnd);
  else
    g_flashing_hwnds.erase (hwnd);
}

bool
is_window_flashing (HWND hwnd)
{
  if (hwnd == nullptr)
    return false;
  std::lock_guard<std::mutex> lk (g_flash_mu);
  return g_flashing_hwnds.count (hwnd) > 0;
}

GdkTexture *
winome_window_app_icon (HWND hwnd, int size)
{
  std::wstring exe = window_exe_path (hwnd);
  std::string key = normalize_app_id (utf8 (exe));
  return app_icon_for_window (hwnd, exe, size, key);
}

GtkWidget *
overview_dash_new (GtkWidget *root_fixed)
{
  WinomeDash *self =
      (WinomeDash *)g_object_new (winome_dash_get_type (), nullptr);
  self->root_fixed = root_fixed;
  if (self->root_fixed != nullptr) {
    g_object_add_weak_pointer (
        G_OBJECT (self->root_fixed),
        reinterpret_cast<gpointer *> (&self->root_fixed));
  }

  // Hover label (.dash-label pill), floating above the dash.
  self->label = gtk_label_new ("");
  gtk_widget_add_css_class (self->label, "dash-label");
  gtk_widget_set_visible (self->label, FALSE);
  gtk_fixed_put (GTK_FIXED (root_fixed), self->label, 0, 0);
  g_object_add_weak_pointer (G_OBJECT (self->label),
                             reinterpret_cast<gpointer *> (&self->label));

  // Controllers: motion for hover + label, left/right click for activation/menu.
  GtkEventController *motion =
      gtk_event_controller_motion_new ();
  g_signal_connect (motion, "enter", G_CALLBACK (on_dash_motion_enter), self);
  g_signal_connect (motion, "motion", G_CALLBACK (on_dash_motion), self);
  g_signal_connect (motion, "leave", G_CALLBACK (on_dash_motion_leave), self);
  gtk_widget_add_controller (GTK_WIDGET (self), motion);

  // Capture-phase drag controller (matching App Grid's main_drag_gesture) runs
  // before click so dragging after long-press or mouse drag always claims the
  // gesture cleanly without fighting GtkGestureClick.
  GtkGesture *drag = gtk_gesture_drag_new ();
  self->drag_gesture = drag;
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (drag), GDK_BUTTON_PRIMARY);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (drag),
                                              GTK_PHASE_CAPTURE);
  g_signal_connect (drag, "drag-begin", G_CALLBACK (on_dash_drag_begin), self);
  g_signal_connect (drag, "drag-update", G_CALLBACK (on_dash_drag_update), self);
  g_signal_connect (drag, "drag-end", G_CALLBACK (on_dash_drag_end), self);
  g_signal_connect (drag, "cancel", G_CALLBACK (on_dash_drag_cancel), self);
  gtk_widget_add_controller (GTK_WIDGET (self), GTK_EVENT_CONTROLLER (drag));

  GtkGesture *click = gtk_gesture_click_new ();
  self->click_gesture = click;
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (click), 0);
  g_signal_connect (click, "pressed", G_CALLBACK (on_dash_press), self);
  g_signal_connect (click, "stopped", G_CALLBACK (on_dash_click_stopped), self);
  g_signal_connect (click, "released", G_CALLBACK (on_dash_click), self);
  gtk_widget_add_controller (GTK_WIDGET (self), GTK_EVENT_CONTROLLER (click));

  return GTK_WIDGET (self);
}

void
overview_dash_set_show_apps_cb (GtkWidget *dash, void (*cb) (void *),
                                void *user_data)
{
  WinomeDash *self = WINOME_DASH (dash);
  self->show_apps_cb = cb;
  self->show_apps_data = user_data;
}

void
overview_dash_set_apps_active (GtkWidget *dash, bool active)
{
  WinomeDash *self = WINOME_DASH (dash);
  if (self->show_apps_active != active) {
    self->show_apps_active = active;
    // Snap directly rather than running a 9-frame full-window Cairo fade
    // concurrently with Overview's WINDOW_PICKER <-> APP_GRID / HIDDEN
    // transition (under GSK_DEBUG=full-redraw each Dash redraw rasterizes
    // the entire 1920x1080 Overview window on CPU, ~7ms/frame, #68).
    self->show_apps_active_alpha = active ? 1.0 : 0.0;
    gtk_widget_queue_draw (dash);
  }
}

void
overview_dash_set_changed_cb (GtkWidget *dash, void (*cb) (void *),
                              void *user_data)
{
  WinomeDash *self = WINOME_DASH (dash);
  self->changed_cb = cb;
  self->changed_data = user_data;
}

void
overview_dash_set_workspace_drop_cb (GtkWidget *dash, DashWorkspaceDropCb cb,
                                     void *user_data)
{
  if (dash == nullptr)
    return;
  WinomeDash *self = WINOME_DASH (dash);
  self->ws_drop_cb = cb;
  self->ws_drop_data = user_data;
}

bool
overview_dash_external_drag_motion (GtkWidget *dash, const std::string &app_id,
                                    double root_x, double root_y)
{
  if (dash == nullptr || !gtk_widget_get_visible (dash))
    return false;
  WinomeDash *self = WINOME_DASH (dash);
  if (self->root_fixed == nullptr)
    return false;

  graphene_point_t src_pt = GRAPHENE_POINT_INIT ((float)root_x, (float)root_y);
  graphene_point_t dst_pt = GRAPHENE_POINT_INIT (0.f, 0.f);
  if (!gtk_widget_compute_point (self->root_fixed, dash, &src_pt, &dst_pt)) {
    overview_dash_external_drag_cancel (dash);
    return false;
  }

  const double lx = dst_pt.x;
  const double ly = dst_pt.y;
  const bool over_pill =
      (lx >= self->pill_x - 16.0 &&
       lx <= self->pill_x + self->pill_w + 16.0 &&
       ly >= self->pill_y - 24.0 &&
       ly <= self->pill_y + self->pill_h + 24.0);
  if (!over_pill) {
    overview_dash_external_drag_cancel (dash);
    return false;
  }

  const std::string norm_id = normalize_app_id (app_id);
  const bool already_pinned =
      (self->ext_drag_active && self->ext_drag_app_id == norm_id)
          ? self->ext_drag_already_pinned
          : is_app_id_pinned (get_config ().pinned_apps, norm_id);
  const int show_apps_idx = (int)self->apps.size ();
  const int hit = tile_at (self, lx, ly);

  int next_slot = -1;
  bool next_unpin = false;
  if (hit == show_apps_idx && already_pinned) {
    next_unpin = true;
  } else {
    std::vector<double> centers = dash_pinned_tile_centers (self);
    next_slot = dash_drop_slot_for_x (lx, self->pinned_count, centers);
  }

  const bool unpin_changed = (next_unpin != self->ext_drag_over_unpin);
  if (!self->ext_drag_active || self->ext_drag_app_id != norm_id ||
      self->ext_drag_drop_slot != next_slot || unpin_changed) {
    self->ext_drag_active = true;
    self->ext_drag_app_id = norm_id;
    self->ext_drag_already_pinned = already_pinned;
    self->ext_drag_drop_slot = next_slot;
    self->ext_drag_over_unpin = next_unpin;
    if (next_unpin)
      place_label (self, show_apps_idx, tr ("Unpin", "取消固定"));
    else if (unpin_changed)
      hide_label (self);
    if (!next_unpin && next_slot >= 0) {
      self->ext_gap_last_slot = next_slot;
      self->ext_gap_target = dash_slot_stride (self);
    } else {
      self->ext_gap_target = 0.0;
    }
    ensure_dash_drag_anim_running (self);
  }
  return true;
}

bool
overview_dash_trigger_long_press_menu_at (GtkWidget *dash,
                                          GtkWidget *coord_widget,
                                          double coord_x, double coord_y)
{
  if (dash == nullptr || !GTK_IS_WIDGET (dash) || coord_widget == nullptr)
    return false;
  WinomeDash *self = WINOME_DASH (dash);
  if (self->drag_active)
    return false;
  // If GTK's own drag gesture already opened the long-press menu on this same
  // finger hold, acknowledge it and refresh suppression so Overview keeps
  // tracking long-press drag handoff and release suppression seamlessly.
  if (self->drag_lp.menu_opened && self->active_menu != nullptr) {
    self->drag_lp.refresh_suppress (g_get_monotonic_time ());
    self->wmptr_long_press_menu_opened = true;
    return true;
  }
  if ((self->drag_pressed || self->drag_on_pill_bg) &&
      self->drag_lp.has_pending_timer ()) {
    self->drag_lp.cancel_timer ();
    on_dash_long_press_timeout (self);
    if (self->drag_lp.menu_opened && self->active_menu != nullptr) {
      self->wmptr_long_press_menu_opened = true;
      return true;
    }
    return false;
  }
  graphene_point_t src = GRAPHENE_POINT_INIT (static_cast<float> (coord_x),
                                              static_cast<float> (coord_y));
  graphene_point_t dst = GRAPHENE_POINT_INIT (0.f, 0.f);
  if (!gtk_widget_compute_point (coord_widget, dash, &src, &dst))
    return false;
  const int idx = tile_at (self, dst.x, dst.y);
  if (idx >= 0 && idx < (int)self->apps.size ()) {
    self->drag_lp.refresh_suppress (g_get_monotonic_time ());
    self->wmptr_long_press_menu_opened = true;
    if (self->pressed_index != -1) {
      self->pressed_index = -1;
      gtk_widget_queue_draw (dash);
    }
    show_dash_context_menu (self, idx);
    return true;
  }
  if (idx < 0 && dst.x >= self->pill_x && dst.x < self->pill_x + self->pill_w &&
      dst.y >= self->pill_y && dst.y < self->pill_y + self->pill_h) {
    self->drag_lp.refresh_suppress (g_get_monotonic_time ());
    self->wmptr_long_press_menu_opened = true;
    show_dash_scope_menu (self, dst.x, dst.y);
    return true;
  }
  return false;
}

bool
overview_dash_is_drag_pressed_or_active (GtkWidget *dash)
{
  if (dash == nullptr || !GTK_IS_WIDGET (dash))
    return false;
  WinomeDash *self = WINOME_DASH (dash);
  return self->drag_pressed || self->drag_active;
}

bool
overview_dash_is_drag_active (GtkWidget *dash)
{
  if (dash == nullptr || !GTK_IS_WIDGET (dash))
    return false;
  WinomeDash *self = WINOME_DASH (dash);
  return self->drag_active;
}

bool
overview_dash_contains_root_point (GtkWidget *dash, GtkWidget *coord_widget,
                                   double coord_x, double coord_y)
{
  if (dash == nullptr || !GTK_IS_WIDGET (dash) ||
      !gtk_widget_get_visible (dash) || coord_widget == nullptr) {
    return false;
  }
  WinomeDash *self = WINOME_DASH (dash);
  graphene_point_t src = GRAPHENE_POINT_INIT (static_cast<float> (coord_x),
                                              static_cast<float> (coord_y));
  graphene_point_t dst = GRAPHENE_POINT_INIT (0.f, 0.f);
  if (!gtk_widget_compute_point (coord_widget, dash, &src, &dst))
    return false;
  return dst.x >= self->pill_x && dst.x <= self->pill_x + self->pill_w &&
         dst.y >= self->pill_y && dst.y <= self->pill_y + self->pill_h;
}

bool
overview_dash_touch_drag_begin (GtkWidget *dash, GtkWidget *coord_widget,
                                double start_x, double start_y,
                                double cur_x, double cur_y)
{
  if (dash == nullptr || !GTK_IS_WIDGET (dash) || coord_widget == nullptr)
    return false;
  WinomeDash *self = WINOME_DASH (dash);
  graphene_point_t s_in = GRAPHENE_POINT_INIT (static_cast<float> (start_x),
                                               static_cast<float> (start_y));
  graphene_point_t c_in = GRAPHENE_POINT_INIT (static_cast<float> (cur_x),
                                               static_cast<float> (cur_y));
  graphene_point_t s_out{}, c_out{};
  if (!gtk_widget_compute_point (coord_widget, dash, &s_in, &s_out) ||
      !gtk_widget_compute_point (coord_widget, dash, &c_in, &c_out)) {
    return false;
  }
  const int idx = tile_at (self, s_out.x, s_out.y);
  if (idx < 0 || idx >= static_cast<int> (self->apps.size ()))
    return false;

  cancel_dash_internal_drag (self, false);
  self->wmptr_long_press_menu_opened = false;
  self->drag_pressed = true;
  self->drag_is_touch = false;
  self->drag_lp.begin_synthetic_drag (self->active_menu != nullptr);
  self->drag_src_index = idx;
  self->drag_src_pinned = self->apps[idx].pinned;
  self->drag_app_id = self->apps[idx].id;
  self->drag_exe_path = self->apps[idx].exe_path;
  self->drag_start_x = s_out.x;
  self->drag_start_y = s_out.y;
  const DashTileRect &r = self->tile_rects[idx];
  self->drag_grab_off_x = s_out.x - (r.x + kTilePad);
  self->drag_grab_off_y = s_out.y - (r.y + kTilePad);

  on_dash_drag_update (nullptr, c_out.x - s_out.x, c_out.y - s_out.y, self);
  if (!self->drag_active) {
    cancel_dash_internal_drag (self, false);
    return false;
  }
  return true;
}

void
overview_dash_touch_drag_update (GtkWidget *dash, GtkWidget *coord_widget,
                                 double cur_x, double cur_y)
{
  if (dash == nullptr || !GTK_IS_WIDGET (dash) || coord_widget == nullptr)
    return;
  WinomeDash *self = WINOME_DASH (dash);
  if (!self->drag_active)
    return;
  graphene_point_t c_in = GRAPHENE_POINT_INIT (static_cast<float> (cur_x),
                                               static_cast<float> (cur_y));
  graphene_point_t c_out{};
  if (!gtk_widget_compute_point (coord_widget, dash, &c_in, &c_out))
    return;
  on_dash_drag_update (nullptr, c_out.x - self->drag_start_x,
                       c_out.y - self->drag_start_y, self);
}

void
overview_dash_touch_drag_end (GtkWidget *dash, GtkWidget *coord_widget,
                              double cur_x, double cur_y, bool cancel)
{
  if (dash == nullptr || !GTK_IS_WIDGET (dash))
    return;
  WinomeDash *self = WINOME_DASH (dash);
  if (!self->drag_active && !self->drag_pressed)
    return;
  if (cancel || coord_widget == nullptr) {
    cancel_dash_internal_drag (self, true);
    return;
  }
  graphene_point_t c_in = GRAPHENE_POINT_INIT (static_cast<float> (cur_x),
                                               static_cast<float> (cur_y));
  graphene_point_t c_out{};
  if (!gtk_widget_compute_point (coord_widget, dash, &c_in, &c_out)) {
    cancel_dash_internal_drag (self, true);
    return;
  }
  on_dash_drag_end (nullptr, c_out.x - self->drag_start_x,
                    c_out.y - self->drag_start_y, self);
}

void
overview_dash_reset_stalled_drag_gesture (GtkWidget *dash)
{
  if (dash == nullptr || !GTK_IS_WIDGET (dash))
    return;
  WinomeDash *self = WINOME_DASH (dash);
  if (self->drag_active)
    return;
  cancel_dash_internal_drag (self, false);
  if (self->click_gesture != nullptr) {
    gtk_event_controller_reset (GTK_EVENT_CONTROLLER (self->click_gesture));
  }
  if (self->drag_gesture != nullptr) {
    gtk_event_controller_reset (GTK_EVENT_CONTROLLER (self->drag_gesture));
  }
  self->wmptr_long_press_menu_opened = (self->active_menu != nullptr);
}

void
overview_dash_refresh_long_press_suppress_us (GtkWidget *dash)
{
  if (dash == nullptr || !GTK_IS_WIDGET (dash))
    return;
  WinomeDash *self = WINOME_DASH (dash);
  self->drag_lp.refresh_suppress (g_get_monotonic_time ());
}

bool
overview_dash_external_drag_drop (GtkWidget *dash, const std::string &app_id,
                                  double root_x, double root_y)
{
  if (!overview_dash_external_drag_motion (dash, app_id, root_x, root_y))
    return false;
  WinomeDash *self = WINOME_DASH (dash);
  const std::string norm_id = self->ext_drag_app_id;
  const int drop_slot = self->ext_drag_drop_slot;
  const bool do_unpin = self->ext_drag_over_unpin;
  overview_dash_external_drag_cancel (dash);

  bool changed = false;
  if (do_unpin)
    changed = set_app_id_pinned (norm_id, false);
  else if (drop_slot >= 0)
    changed = pin_app_id_at (norm_id, drop_slot);

  if (changed) {
    overview_dash_repopulate (dash, self->last_monitor, self->last_max_height,
                              self->last_active_desktop);
    if (self->changed_cb != nullptr)
      self->changed_cb (self->changed_data);
  }
  return true;
}

void
overview_dash_external_drag_cancel (GtkWidget *dash)
{
  if (dash == nullptr)
    return;
  WinomeDash *self = WINOME_DASH (dash);
  if (!self->ext_drag_active && self->ext_drag_drop_slot < 0 &&
      !self->ext_drag_over_unpin) {
    return;
  }
  if (self->ext_drag_over_unpin)
    hide_label (self);
  self->ext_drag_active = false;
  self->ext_drag_app_id.clear ();
  self->ext_drag_already_pinned = false;
  self->ext_drag_drop_slot = -1;
  self->ext_drag_over_unpin = false;
  self->ext_gap_target = 0.0;
  ensure_dash_drag_anim_running (self);
}

void
overview_dash_close_menu (GtkWidget *dash)
{
  if (dash == nullptr)
    return;
  WinomeDash *self = WINOME_DASH (dash);
  if (self->active_menu != nullptr) {
    GtkWidget *m = self->active_menu;
    self->active_menu = nullptr;
    self->active_menu_index = -1;
    safe_popdown_context_popover (m);
  }
}

bool
overview_dash_has_open_menu (GtkWidget *dash)
{
  if (dash == nullptr)
    return false;
  WinomeDash *self = WINOME_DASH (dash);
  return self->active_menu != nullptr && gtk_widget_get_visible (self->active_menu);
}

void
overview_dash_clear_transient_states (GtkWidget *dash)
{
  if (dash == nullptr || !GTK_IS_WIDGET (dash))
    return;
  WinomeDash *self = WINOME_DASH (dash);
  if (self->label_timeout != 0) {
    g_source_remove (self->label_timeout);
    self->label_timeout = 0;
  }
  if (self->label_reset_timeout != 0) {
    g_source_remove (self->label_reset_timeout);
    self->label_reset_timeout = 0;
  }
  self->label_showing = false;
  hide_label (self);
  bool had_hover_fade = false;
  for (double a : self->tile_hover_alpha) {
    if (a > 0.005) {
      had_hover_fade = true;
      break;
    }
  }
  if (self->hover_index != -1 || self->pressed_index != -1 || had_hover_fade) {
    self->hover_index = -1;
    self->pressed_index = -1;
    std::fill (self->tile_hover_alpha.begin (), self->tile_hover_alpha.end (),
               0.0);
    gtk_widget_queue_draw (dash);
  }
}

void
overview_dash_snap_animations (GtkWidget *dash)
{
  if (dash == nullptr || !GTK_IS_WIDGET (dash))
    return;
  WinomeDash *self = WINOME_DASH (dash);
  const bool had_tick = (self->drag_anim_tick_id != 0);
  if (self->drag_anim_tick_id != 0) {
    gtk_widget_remove_tick_callback (dash, self->drag_anim_tick_id);
    self->drag_anim_tick_id = 0;
  }
  self->drag_anim_last_us = 0;
  self->pill_w_cur = static_cast<double> (self->pill_w);
  self->pill_h_cur = static_cast<double> (self->pill_h);
  self->icon_size_cur = static_cast<double> (self->icon_size);
  self->sep_anim_dx = 0.0;
  self->ext_gap_cur = 0.0;
  self->ext_gap_target = 0.0;
  self->drag_src_scale_cur = 1.0;
  self->drag_src_scale_target = 1.0;
  self->show_apps_active_alpha = self->show_apps_active ? 1.0 : 0.0;
  std::fill (self->tile_anim_dx.begin (), self->tile_anim_dx.end (), 0.0);
  std::fill (self->tile_appear_progress.begin (),
             self->tile_appear_progress.end (), 1.0);
  std::fill (self->tile_hover_alpha.begin (), self->tile_hover_alpha.end (),
             0.0);
  for (size_t i = 0; i < self->apps.size (); ++i) {
    if (i < self->tile_dot_alpha.size ())
      self->tile_dot_alpha[i] = !self->apps[i].windows.empty () ? 1.0 : 0.0;
    if (i < self->tile_badge_alpha.size ())
      self->tile_badge_alpha[i] = (self->apps[i].unread_count > 0) ? 1.0 : 0.0;
  }
  const bool had_leaving = !self->leaving_icons.empty ();
  clear_leaving_icons (self);
  if (had_tick || had_leaving)
    gtk_widget_queue_draw (dash);
}

struct DashAsyncIconJob {
  size_t app_index = 0;
  std::string cache_key;
  int icon_px = 0;
  bool from_running = false;
  bool has_entry = false;
  bool fallback_path = false;
  AppEntry entry;
  std::wstring exe_path;
  std::wstring relaunch_icon;
  std::wstring aumid;
  RawDecodedIcon decoded;
};

struct DashAsyncIconBatch {
  GWeakRef dash_ref{};
  uint64_t gen = 0;
  std::vector<DashAsyncIconJob> jobs;
};

static gboolean
apply_async_dash_icons_idle (gpointer user_data)
{
  auto *holder = static_cast<std::shared_ptr<DashAsyncIconBatch> *> (user_data);
  if (overview_is_animating ()) {
    g_timeout_add_full (G_PRIORITY_LOW, 60, apply_async_dash_icons_idle, holder,
                        nullptr);
    return G_SOURCE_REMOVE;
  }
  std::shared_ptr<DashAsyncIconBatch> batch = std::move (*holder);
  delete holder;
  if (!batch)
    return G_SOURCE_REMOVE;

  WinomeDash *self =
      static_cast<WinomeDash *> (g_weak_ref_get (&batch->dash_ref));
  g_weak_ref_clear (&batch->dash_ref);

  bool need_redraw = false;
  for (DashAsyncIconJob &job : batch->jobs) {
    GdkTexture *tex = nullptr;
    if (job.decoded.bytes != nullptr) {
      tex = app_icon_texture_from_raw (job.decoded);
      app_icon_raw_clear (job.decoded);
    }
    if (tex != nullptr) {
      if (!job.cache_key.empty ())
        app_icon_cache_store (job.cache_key, job.icon_px, tex);
      if (job.has_entry && !job.entry.id.empty () &&
          job.entry.id != job.cache_key) {
        app_icon_cache_store (job.entry.id, job.icon_px, tex);
      }
      if (self != nullptr && self->icon_load_gen == batch->gen &&
          job.app_index < self->apps.size () &&
          self->apps[job.app_index].id == job.cache_key) {
        g_clear_object (&self->apps[job.app_index].icon);
        self->apps[job.app_index].icon = GDK_TEXTURE (g_object_ref (tex));
        need_redraw = true;
      }
      g_object_unref (tex);
    } else if (!job.cache_key.empty ()) {
      app_icon_store_neg_cache (job.cache_key, job.icon_px);
    }
  }

  if (self != nullptr) {
    if (need_redraw)
      gtk_widget_queue_draw (GTK_WIDGET (self));
    g_object_unref (self);
  }
  return G_SOURCE_REMOVE;
}

void
overview_dash_repopulate (
    GtkWidget *dash, HMONITOR monitor, int max_height, int active_desktop,
    const std::unordered_map<HWND, int> *pre_window_desktops,
    bool allow_animate)
{
  if (dash == nullptr)
    return;
  WinomeDash *self = WINOME_DASH (dash);
  ++self->icon_load_gen;
  cancel_dash_internal_drag (self, false);
  overview_dash_external_drag_cancel (dash);
  overview_dash_close_menu (dash);
  if (self->label_reset_timeout != 0) {
    g_source_remove (self->label_reset_timeout);
    self->label_reset_timeout = 0;
  }
  self->label_showing = false;
  hide_label (self);
  self->hover_index = -1;
  self->pressed_index = -1;

  // Snapshot previous Dash geometry & icons BEFORE clearing so live
  // repopulates (pin/unpin, app launch/close, icon-size tier shift) animate
  // smoothly (200ms GNOME dash.js transitions) instead of hard-cutting (#69).
  // Never run Dash transitions during Overview open-from-hidden or active
  // shell animations so GSK_DEBUG=full-redraw never rasterizes 1920x1080 on
  // the CPU every frame alongside GPU Overview transitions.
  const WinomeConfig &anim_cfg = get_config ();
  const bool can_animate =
      allow_animate && self->has_initial_layout && gtk_widget_get_mapped (dash) &&
      self->last_monitor == monitor && anim_cfg.animations_enabled &&
      !overview_is_animating ();
  struct OldDashItem {
    std::string id;
    double cx_rel = 0.0;
    double tile_size = 76.0;
    double appear_progress = 1.0;
    double hover_alpha = 0.0;
    double dot_alpha = 0.0;
    double badge_alpha = 0.0;
    GdkTexture *icon_ref = nullptr;
    bool matched = false;
  };
  std::vector<OldDashItem> old_items;
  double old_pill_w_cur =
      (self->pill_w_cur > 1.0) ? self->pill_w_cur : static_cast<double> (self->pill_w);
  double old_pill_h_cur =
      (self->pill_h_cur > 1.0) ? self->pill_h_cur : static_cast<double> (self->pill_h);
  double old_icon_size_cur =
      (self->icon_size_cur > 1.0) ? self->icon_size_cur
                                  : static_cast<double> (self->icon_size);
  const double old_pill_cx = self->pill_x + self->pill_w * 0.5;
  double old_sep_rel = -1e9;
  double old_show_apps_cx_rel = 0.0;
  bool has_old_show_apps = false;
  if (can_animate) {
    if (self->separator_x >= 0)
      old_sep_rel = self->separator_x + self->sep_anim_dx - old_pill_cx;
    old_items.reserve (self->apps.size ());
    for (size_t i = 0; i < self->apps.size () && i < self->tile_rects.size ();
         ++i) {
      OldDashItem oi;
      oi.id = self->apps[i].id;
      const double dx =
          (i < self->tile_anim_dx.size ()) ? self->tile_anim_dx[i] : 0.0;
      oi.cx_rel = self->tile_rects[i].x + dx + self->tile_rects[i].w * 0.5 -
                  old_pill_cx;
      oi.tile_size = self->tile_rects[i].w;
      oi.appear_progress = (i < self->tile_appear_progress.size ())
                               ? self->tile_appear_progress[i]
                               : 1.0;
      oi.hover_alpha = (i < self->tile_hover_alpha.size ())
                           ? self->tile_hover_alpha[i]
                           : 0.0;
      oi.dot_alpha = (i < self->tile_dot_alpha.size ())
                         ? self->tile_dot_alpha[i]
                         : (!self->apps[i].windows.empty () ? 1.0 : 0.0);
      oi.badge_alpha = (i < self->tile_badge_alpha.size ())
                           ? self->tile_badge_alpha[i]
                           : ((self->apps[i].unread_count > 0) ? 1.0 : 0.0);
      if (self->apps[i].icon != nullptr)
        oi.icon_ref = GDK_TEXTURE (g_object_ref (self->apps[i].icon));
      old_items.push_back (std::move (oi));
    }
    if (!self->tile_rects.empty () &&
        self->tile_rects.size () > self->apps.size ()) {
      const size_t sa = self->apps.size ();
      const double dx =
          (sa < self->tile_anim_dx.size ()) ? self->tile_anim_dx[sa] : 0.0;
      old_show_apps_cx_rel =
          self->tile_rects[sa].x + dx + self->tile_rects[sa].w * 0.5 -
          old_pill_cx;
      has_old_show_apps = true;
    }
  }

  self->last_monitor = monitor;
  self->last_max_height = max_height;
  self->last_active_desktop = active_desktop;
  clear_apps (self);

  // Icon size ceiling from available dash height.
  int scale = std::max (gtk_widget_get_scale_factor (dash), 1);
  int avail = max_height - 2 * kDashPadV - 2 * kTilePad - kDashBottomMargin;
  int max_v_icon = kBaseIconSizes[0];
  for (int i = 0; i < kBaseIconSizesCount; ++i) {
    if (kBaseIconSizes[i] <= avail)
      max_v_icon = kBaseIconSizes[i];
  }

  // Enumerate candidate windows first, then resolve virtual desktop indices in
  // O(1) from @pre_window_desktops (or a single batched COM call when invoked
  // standalone) so Overview opening never pays N synchronous COM roundtrips.
  WinomeConfig cfg = get_config ();
  const ws::MultiMonitorWorkspaceMode ws_mode = ws::effective_mode ();
  const vd::DesktopSnapshot vd_snap = vd::cached_snapshot ();
  const bool vd_avail =
      (ws_mode == ws::MultiMonitorWorkspaceMode::Independent)
          ? true
          : (vd_snap.valid ? (vd_snap.count > 0)
                           : (pre_window_desktops != nullptr
                                  ? !pre_window_desktops->empty ()
                                  : vd::available ()));
  const int target_ws =
      (active_desktop >= 0) ? active_desktop
                            : (vd_avail ? ws::active_for_monitor (monitor) : -1);
  std::vector<DashWindowEntry> raw_candidates;
  EnumCtx ctx{&raw_candidates, cfg.overview_window_blacklist};
  EnumWindows (dash_collect, reinterpret_cast<LPARAM> (&ctx));

  std::vector<int> batch_desktops;
  if (vd_avail && pre_window_desktops == nullptr &&
      ws_mode != ws::MultiMonitorWorkspaceMode::Independent &&
      !raw_candidates.empty ()) {
    std::vector<HWND> hwnds;
    hwnds.reserve (raw_candidates.size ());
    for (const DashWindowEntry &c : raw_candidates)
      hwnds.push_back (c.hwnd);
    vd::query_desktops_and_windows_batch (hwnds, nullptr, nullptr,
                                          &batch_desktops);
  }

  const bool isolate_by_monitor =
      cfg.dash_isolate_workspaces && monitor != nullptr &&
      (ws_mode == ws::MultiMonitorWorkspaceMode::Independent ||
       ws_mode == ws::MultiMonitorWorkspaceMode::PrimaryOnly);
  std::vector<DashWindowEntry> windows;
  windows.reserve (raw_candidates.size ());
  for (size_t i = 0; i < raw_candidates.size (); ++i) {
    DashWindowEntry &cand = raw_candidates[i];
    const bool same_monitor =
        !isolate_by_monitor || ws::window_belongs_to_monitor (cand.hwnd, monitor);
    int win_ws = -1;
    bool on_cur = false;
    if (vd_avail) {
      if (ws_mode == ws::MultiMonitorWorkspaceMode::Independent) {
        win_ws = ws::window_workspace (cand.hwnd, monitor);
      } else if (ws_mode == ws::MultiMonitorWorkspaceMode::PrimaryOnly &&
                 monitor != monitor_manager_primary_monitor ()) {
        win_ws = 0;
      } else if (pre_window_desktops != nullptr) {
        auto it = pre_window_desktops->find (cand.hwnd);
        if (it != pre_window_desktops->end ())
          win_ws = it->second;
      } else if (i < batch_desktops.size ()) {
        win_ws = batch_desktops[i];
      }
      if (win_ws < 0 && cfg.dash_isolate_workspaces)
        on_cur = ws::window_on_active_workspace (cand.hwnd, monitor);
    }
    if (!should_include_dash_window_on_monitor (
            cfg.dash_isolate_workspaces, isolate_by_monitor, same_monitor,
            vd_avail, target_ws, win_ws, on_cur, cand.cloaked)) {
      continue;
    }
    cand.desktop_index = win_ws;
    windows.push_back (cand);
  }

  struct RunningGroup {
    std::string id;
    std::wstring exe;
    std::wstring relaunch_icon;
    std::wstring aumid;
    std::string name;
    bool is_pwa = false;
    std::vector<HWND> windows;
    std::vector<int> window_desktops;
  };
  std::vector<RunningGroup> running;

  for (const DashWindowEntry &we : windows) {
    HWND hwnd = we.hwnd;
    const WindowAppProperties props = query_window_app_properties (hwnd);
    std::wstring aumid = !props.aumid.empty () ? props.aumid : window_aumid (hwnd);
    std::wstring exe = window_exe_path (hwnd);
    const bool pwa = is_pwa_window_identity (aumid, props.relaunch_cmd, exe);
    if (aumid.empty () && pwa) {
      const std::wstring pwa_id = extract_pwa_app_id (props.relaunch_cmd);
      if (!pwa_id.empty ())
        aumid = L"pwa._crx_" + pwa_id;
    }
    std::string id = canonical_app_id (aumid, exe, std::wstring{});
    if (id.empty ())
      continue;

    size_t idx = SIZE_MAX;
    for (size_t i = 0; i < running.size (); ++i) {
      if (running[i].id == id) {
        idx = i;
        break;
      }
    }
    if (idx == SIZE_MAX) {
      RunningGroup g;
      g.id = id;
      g.exe = exe;
      g.relaunch_icon = props.relaunch_icon;
      g.aumid = props.aumid;
      g.is_pwa = pwa;
      if (pwa && !props.relaunch_name.empty () && props.relaunch_name[0] != L'@') {
        g.name = utf8 (props.relaunch_name);
      } else {
        g.name = display_name_for_window (hwnd, exe);
      }
      running.push_back (std::move (g));
      idx = running.size () - 1;
    } else {
      if (running[idx].relaunch_icon.empty () && !props.relaunch_icon.empty ())
        running[idx].relaunch_icon = props.relaunch_icon;
      if (running[idx].aumid.empty () && !props.aumid.empty ())
        running[idx].aumid = props.aumid;
    }
    running[idx].windows.push_back (hwnd);
    running[idx].window_desktops.push_back (we.desktop_index);
  }

  std::vector<bool> running_consumed (running.size (), false);

  auto find_running_match = [&] (const std::string &pin_id) -> size_t {
    for (size_t i = 0; i < running.size (); ++i) {
      if (running_consumed[i])
        continue;
      if (running[i].id == pin_id)
        return i;
      // Never swallow an isolated PWA window into its host browser pin
      // (chrome.exe / msedge.exe) just because they share the same exe path.
      if (!running[i].is_pwa &&
          normalize_app_id (utf8 (running[i].exe)) == pin_id)
        return i;
    }
    return SIZE_MAX;
  };

  struct DashCandidate {
    DashApp app;
    AppEntry entry;
    std::wstring relaunch_icon;
    std::wstring aumid;
    bool has_entry = false;
    bool from_running = false;
    bool fallback_path = false;
  };
  std::vector<DashCandidate> pinned_cands;
  std::vector<DashCandidate> running_cands;

  // 1. Persisted Favorites (in configured order, deduplicated by multi-key
  //    equivalence so .lnk / .exe / AUMID aliases can never duplicate).
  for (const std::string &raw_pin : cfg.pinned_apps) {
    std::string pin_id = normalize_app_id (raw_pin);
    if (pin_id.empty ())
      continue;

    AppEntry entry;
    bool has_entry = app_index_find_by_id (pin_id, &entry);
    std::string canonical_id =
        (has_entry && !entry.id.empty ()) ? normalize_app_id (entry.id) : pin_id;

    bool dup = false;
    for (const DashCandidate &existing : pinned_cands) {
      if (existing.app.id == canonical_id || existing.app.id == pin_id ||
          (has_entry && app_entry_matches_pin_id (entry, existing.app.id)) ||
          (existing.has_entry &&
           app_entry_matches_pin_id (existing.entry, canonical_id))) {
        dup = true;
        break;
      }
    }
    if (dup)
      continue;

    size_t ridx = find_running_match (canonical_id);
    if (ridx == SIZE_MAX && canonical_id != pin_id)
      ridx = find_running_match (pin_id);
    if (ridx == SIZE_MAX && has_entry) {
      if (!entry.target_exe.empty ())
        ridx = find_running_match (normalize_app_id (utf8 (entry.target_exe)));
      if (ridx == SIZE_MAX) {
        for (size_t ri = 0; ri < running.size (); ++ri) {
          if (running_consumed[ri])
            continue;
          if (app_entry_matches_pin_id (entry, running[ri].id) ||
              app_entry_matches_pin_id (entry, utf8 (running[ri].exe))) {
            ridx = ri;
            break;
          }
        }
      }
    }

    DashCandidate cand;
    cand.app.id = canonical_id;
    cand.app.pinned = true;
    cand.has_entry = has_entry;
    if (has_entry)
      cand.entry = std::move (entry);

    if (ridx != SIZE_MAX) {
      running_consumed[ridx] = true;
      cand.app.exe_path = running[ridx].exe;
      cand.relaunch_icon = running[ridx].relaunch_icon;
      cand.aumid = running[ridx].aumid;
      cand.app.windows = std::move (running[ridx].windows);
      cand.app.window_desktops = std::move (running[ridx].window_desktops);
      cand.app.name = cand.has_entry ? cand.entry.name : running[ridx].name;
      cand.from_running = true;
    } else if (cand.has_entry) {
      cand.app.exe_path = cand.entry.target_exe;
      cand.app.name = cand.entry.name;
    } else {
      std::wstring wpath = app_utf8_to_wide (pin_id);
      if (GetFileAttributesW (wpath.c_str ()) == INVALID_FILE_ATTRIBUTES)
        continue; // ignore stale uninstalled favorite path
      cand.app.exe_path = std::move (wpath);
      cand.app.name = pinned_fallback_label (pin_id);
      cand.fallback_path = true;
    }

    pinned_cands.push_back (std::move (cand));
  }

  // 2. Remaining running apps not in favorites.
  for (size_t i = 0; i < running.size (); ++i) {
    if (running_consumed[i])
      continue;
    RunningGroup &g = running[i];
    DashCandidate cand;
    cand.app.id = g.id;
    cand.app.exe_path = g.exe;
    cand.relaunch_icon = g.relaunch_icon;
    cand.aumid = g.aumid;
    cand.app.name = g.name;
    cand.app.windows = std::move (g.windows);
    cand.app.window_desktops = std::move (g.window_desktops);
    cand.app.pinned = false;
    cand.from_running = true;
    running_cands.push_back (std::move (cand));
  }

  // Stabilize unpinned running app order (launch / first-seen order) so
  // switching window focus (which permutes Win32 EnumWindows Z-order) never
  // reorders icons in the right-side dynamic Dash section (GNOME dash.js).
  // Each app's internal windows list stays in Z-order so clicking its icon
  // still raises its most recently focused window.
  {
    static std::vector<std::string> g_dash_running_order;
    std::unordered_set<std::string> pinned_id_set;
    pinned_id_set.reserve (pinned_cands.size ());
    for (const DashCandidate &pc : pinned_cands) {
      if (!pc.app.id.empty ())
        pinned_id_set.insert (pc.app.id);
    }
    std::vector<std::string> current_running_ids;
    current_running_ids.reserve (running_cands.size ());
    for (const DashCandidate &rc : running_cands)
      current_running_ids.push_back (rc.app.id);

    const std::vector<size_t> ordered_idx = stabilize_dash_running_order (
        &g_dash_running_order, current_running_ids, pinned_id_set,
        !cfg.dash_isolate_workspaces);
    if (ordered_idx.size () == running_cands.size ()) {
      std::vector<DashCandidate> stabilized;
      stabilized.reserve (running_cands.size ());
      for (size_t idx : ordered_idx)
        stabilized.push_back (std::move (running_cands[idx]));
      running_cands = std::move (stabilized);
    }
  }

  // Fit dash horizontally to the target monitor width so dash_x never goes
  // negative and the trailing Show Apps button always remains visible on screen.
  int max_logical_w = dash_monitor_logical_width (monitor, scale);
  int chosen_icon = max_v_icon;
  int chosen_gap = kItemGap;
  int keep_pinned = (int)pinned_cands.size ();
  int keep_running = (int)running_cands.size ();

  if (max_logical_w > 0) {
    auto fits = [&] (int np, int nr, int isize, int gap) {
      bool split = (np > 0 && nr > 0);
      return dash_total_width_for (np + nr, isize, gap, split) <= max_logical_w;
    };

    bool matched = false;
    for (int i = kBaseIconSizesCount - 1; i >= 0; --i) {
      if (kBaseIconSizes[i] > max_v_icon)
        continue;
      if (fits (keep_pinned, keep_running, kBaseIconSizes[i], kItemGap)) {
        chosen_icon = kBaseIconSizes[i];
        chosen_gap = kItemGap;
        matched = true;
        break;
      }
    }

    if (!matched) {
      chosen_icon = kBaseIconSizes[0];
      static constexpr int kCompactGaps[] = {2, 0};
      for (int gap : kCompactGaps) {
        if (fits (keep_pinned, keep_running, chosen_icon, gap)) {
          chosen_gap = gap;
          matched = true;
          break;
        }
      }
    }

    if (!matched) {
      chosen_icon = kBaseIconSizes[0];
      chosen_gap = 0;
      while (keep_running > 0 &&
             !fits (keep_pinned, keep_running, chosen_icon, chosen_gap)) {
        --keep_running;
      }
      while (keep_pinned > 0 &&
             !fits (keep_pinned, keep_running, chosen_icon, chosen_gap)) {
        --keep_pinned;
      }
    }
  }

  self->icon_size = chosen_icon;
  self->item_gap = chosen_gap;
  int super_scale = std::max (scale, 2);
  int icon_px = std::clamp (self->icon_size * super_scale, 96, 256);

  std::vector<DashAsyncIconJob> pending_icon_jobs;
  auto finalize_candidate = [&] (DashCandidate &cand) {
    // Non-blocking RAM LRU lookup first so Overview open / live refresh never
    // blocks the GTK main thread on a 2s media-worker RPC when decoding icons.
    const std::string cache_key =
        !cand.app.id.empty () ? cand.app.id : app_wide_to_utf8 (cand.app.exe_path);
    GdkTexture *cached =
        !cache_key.empty () ? app_icon_cache_lookup (cache_key, icon_px) : nullptr;
    if (cached == nullptr && cand.has_entry && !cand.entry.id.empty () &&
        cand.entry.id != cache_key) {
      cached = app_icon_cache_lookup (cand.entry.id, icon_px);
    }
    if (cached != nullptr) {
      cand.app.icon = cached;
    } else if (!cache_key.empty () && !app_icon_is_neg_cached (cache_key, icon_px)) {
      DashAsyncIconJob job;
      job.app_index = self->apps.size ();
      job.cache_key = cache_key;
      job.icon_px = icon_px;
      job.from_running = cand.from_running;
      job.has_entry = cand.has_entry;
      job.fallback_path = cand.fallback_path;
      if (cand.has_entry)
        job.entry = cand.entry;
      job.exe_path = cand.app.exe_path;
      job.relaunch_icon = cand.relaunch_icon;
      job.aumid = cand.aumid;
      pending_icon_jobs.push_back (std::move (job));
    }
    if (cfg.show_app_unread_badges) {
      int cnt = notifications_unread_count_for_app (cand.app.id, cand.app.name);
      for (HWND hw : cand.app.windows) {
        if (IsWindow (hw) && is_window_flashing (hw)) {
          cnt = std::max (cnt, 1);
          break;
        }
      }
      if (cfg.parse_title_unread_badges && !cand.app.windows.empty ()) {
        int title_max = 0;
        for (HWND hw : cand.app.windows) {
          if (!IsWindow (hw))
            continue;
          wchar_t wt[128] = {};
          if (GetWindowTextW (hw, wt, 128) > 0) {
            const int n = extract_title_unread_count (utf8 (wt));
            if (n > title_max)
              title_max = n;
          }
        }
        cnt = std::max (cnt, title_max);
      }
      cand.app.unread_count = cnt;
    }
    self->apps.push_back (std::move (cand.app));
  };

  for (int i = 0; i < keep_pinned; ++i)
    finalize_candidate (pinned_cands[i]);
  self->pinned_count = keep_pinned;
  for (int i = 0; i < keep_running; ++i)
    finalize_candidate (running_cands[i]);

  if (!pending_icon_jobs.empty ()) {
    auto batch = std::make_shared<DashAsyncIconBatch> ();
    g_weak_ref_init (&batch->dash_ref, self);
    batch->gen = self->icon_load_gen;
    batch->jobs = std::move (pending_icon_jobs);
    std::thread ([batch] () {
      for (DashAsyncIconJob &job : batch->jobs) {
        bool ok = false;
        if (job.from_running) {
          if (!job.relaunch_icon.empty ()) {
            const std::wstring icon_path =
                parse_relaunch_icon_path (job.relaunch_icon);
            if (!icon_path.empty () &&
                GetFileAttributesW (icon_path.c_str ()) !=
                    INVALID_FILE_ATTRIBUTES) {
              ok = app_icon_decode_path_raw (icon_path, job.icon_px,
                                             &job.decoded);
            }
          }
          if (!ok && !job.aumid.empty ()) {
            AppEntry matched;
            if (app_index_find_by_id (app_wide_to_utf8 (job.aumid), &matched)) {
              job.decoded = app_icon_decode_entry_raw (matched, job.icon_px);
              ok = (job.decoded.bytes != nullptr);
            }
          }
          if (!ok && job.has_entry) {
            job.decoded = app_icon_decode_entry_raw (job.entry, job.icon_px);
            ok = (job.decoded.bytes != nullptr);
          }
          if (!ok && !job.exe_path.empty ()) {
            ok = app_icon_decode_path_raw (job.exe_path, job.icon_px,
                                           &job.decoded);
          }
        } else if (job.has_entry) {
          job.decoded = app_icon_decode_entry_raw (job.entry, job.icon_px);
          ok = (job.decoded.bytes != nullptr);
        } else if (job.fallback_path && !job.exe_path.empty ()) {
          ok = app_icon_decode_path_raw (job.exe_path, job.icon_px,
                                         &job.decoded);
        }
        (void)ok;
      }
      auto *holder = new std::shared_ptr<DashAsyncIconBatch> (batch);
      g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, apply_async_dash_icons_idle,
                       holder, nullptr);
    }).detach ();
  }

  const int prev_pill_w = self->pill_w;
  const int prev_pill_h = self->pill_h;
  recompute_layout (self);
  self->has_initial_layout = true;
  self->pressed_index = -1;

  bool need_anim = false;
  if (!can_animate) {
    self->pill_w_cur = static_cast<double> (self->pill_w);
    self->pill_h_cur = static_cast<double> (self->pill_h);
    self->icon_size_cur = static_cast<double> (self->icon_size);
    self->show_apps_active_alpha = self->show_apps_active ? 1.0 : 0.0;
    clear_leaving_icons (self);
  } else {
    self->pill_w_cur = old_pill_w_cur;
    self->pill_h_cur = old_pill_h_cur;
    self->icon_size_cur = old_icon_size_cur;
    if (std::abs (self->pill_w_cur - self->pill_w) > 0.35 ||
        std::abs (self->pill_h_cur - self->pill_h) > 0.35 ||
        std::abs (self->icon_size_cur - self->icon_size) > 0.25) {
      need_anim = true;
    }

    const double new_pill_cx = self->pill_x + self->pill_w * 0.5;
    for (size_t i = 0; i < self->apps.size () && i < self->tile_rects.size ();
         ++i) {
      OldDashItem *match = nullptr;
      for (OldDashItem &oi : old_items) {
        if (!oi.matched && oi.id == self->apps[i].id) {
          oi.matched = true;
          match = &oi;
          break;
        }
      }
      if (match != nullptr) {
        const double new_cx_rel =
            self->tile_rects[i].x + self->tile_rects[i].w * 0.5 - new_pill_cx;
        const double flip_dx = match->cx_rel - new_cx_rel;
        if (std::abs (flip_dx) > 0.35) {
          self->tile_anim_dx[i] = flip_dx;
          need_anim = true;
        }
        self->tile_appear_progress[i] = match->appear_progress;
        self->tile_hover_alpha[i] = match->hover_alpha;
        self->tile_dot_alpha[i] = match->dot_alpha;
        self->tile_badge_alpha[i] = match->badge_alpha;
        const double target_dot = !self->apps[i].windows.empty () ? 1.0 : 0.0;
        const double target_badge =
            (self->apps[i].unread_count > 0) ? 1.0 : 0.0;
        if (match->appear_progress < 0.999 || match->hover_alpha > 0.005 ||
            std::abs (match->dot_alpha - target_dot) > 0.005 ||
            std::abs (match->badge_alpha - target_badge) > 0.005) {
          need_anim = true;
        }
      } else {
        // Brand-new app entering the Dash: smooth 200ms scale & fade in.
        self->tile_appear_progress[i] = 0.0;
        self->tile_dot_alpha[i] = !self->apps[i].windows.empty () ? 1.0 : 0.0;
        self->tile_badge_alpha[i] =
            (self->apps[i].unread_count > 0) ? 1.0 : 0.0;
        need_anim = true;
      }
    }

    // FLIP glide for the trailing Show Apps button.
    const size_t sa = self->apps.size ();
    if (has_old_show_apps && sa < self->tile_rects.size ()) {
      const double new_sa_rel =
          self->tile_rects[sa].x + self->tile_rects[sa].w * 0.5 - new_pill_cx;
      const double sa_dx = old_show_apps_cx_rel - new_sa_rel;
      if (std::abs (sa_dx) > 0.35) {
        self->tile_anim_dx[sa] = sa_dx;
        need_anim = true;
      }
    }

    // FLIP glide for the pinned/running separator.
    if (self->separator_x >= 0 && old_sep_rel > -1e8) {
      const double new_sep_rel = self->separator_x - new_pill_cx;
      const double sep_dx = old_sep_rel - new_sep_rel;
      if (std::abs (sep_dx) > 0.35) {
        self->sep_anim_dx = sep_dx;
        need_anim = true;
      }
    }

    // Any unmatched previous app becomes a 200ms shrinking LeavingDashIcon.
    for (OldDashItem &oi : old_items) {
      if (!oi.matched && oi.icon_ref != nullptr) {
        LeavingDashIcon li;
        li.icon = oi.icon_ref;
        oi.icon_ref = nullptr;
        li.cx_from_center = oi.cx_rel;
        li.tile_size = oi.tile_size;
        li.progress = std::max (0.1, oi.appear_progress);
        self->leaving_icons.push_back (li);
        need_anim = true;
      }
      if (oi.icon_ref != nullptr) {
        g_object_unref (oi.icon_ref);
        oi.icon_ref = nullptr;
      }
    }
    if (!self->leaving_icons.empty ())
      need_anim = true;
  }

  if (self->hover_index >= static_cast<int> (self->tile_rects.size ()) ||
      self->pill_w != prev_pill_w || self->pill_h != prev_pill_h) {
    self->hover_index = -1;
    hide_label (self);
  }
  if (self->pill_w != prev_pill_w || self->pill_h != prev_pill_h)
    gtk_widget_queue_resize (dash);
  if (need_anim)
    ensure_dash_drag_anim_running (self);
  else if (self->pill_w == prev_pill_w && self->pill_h == prev_pill_h)
    gtk_widget_queue_draw (dash);
}

void
overview_dash_set_label_host_cb (GtkWidget *dash, DashLabelShowCb show_cb,
                                 DashLabelHideCb hide_cb, void *user_data)
{
  if (dash == nullptr)
    return;
  WinomeDash *self = WINOME_DASH (dash);
  self->label_show_cb = show_cb;
  self->label_hide_cb = hide_cb;
  self->label_host_data = user_data;
}

int
overview_dash_get_width (GtkWidget *dash)
{
  WinomeDash *self = WINOME_DASH (dash);
  return self->pill_w + 2 * kDashSidePadding;
}

int
overview_dash_get_height (GtkWidget *dash)
{
  WinomeDash *self = WINOME_DASH (dash);
  return self->pill_h + kDashBottomMargin;
}

}  // namespace winome
