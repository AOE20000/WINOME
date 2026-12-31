// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Unified GNOME Shell OSD window:
//   - Media mode (osdWindow.js + barLevel.js + _osd.scss):
//     32px symbolic icon + optional bold heading + 160x6px animated BarLevel,
//     HIDE_TIMEOUT = 1500ms, floats above Overview and elevated windows.
//   - Workspace mode (workspaceSwitcherPopup.js + _workspace-switcher.scss):
//     32px indicator units with active/inactive dots, DISPLAY_TIMEOUT = 600ms,
//     suppressed when Overview is open on the target monitor, floats above
//     normal and elevated windows.
//
// Both modes share a single transparent DComp capsule window (#winomeOsdWindow)
// with one Win32 subclass enforcing WS_EX_TOPMOST / HWND_TOPMOST + locked rect
// + zero focus steal + rate-limited async virtual-desktop pinning.

#include "osd-window.h"
#include "cairo-utils.h"
#include "fonts.h"
#include "host-utils.h"
#include "monitor-manager.h"
#include "overview.h"
#include "shell-layer-manager.h"
#include "shell-theme.h"
#include "st-engine.h"
#include "ui-scale.h"
#include "system-worker-proxy.h"
#include "virtual-desktop.h"
#include "win-event-hook.h"
#include "workspace-manager.h"

#include <gtk/gtk.h>
#include <gdk/win32/gdkwin32.h>

#include <windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <unordered_map>

namespace winome {

namespace {

// Fallback defaults matching compiled gnome-shell-dark.css (_osd.scss and
// _workspace-switcher.scss), overridden dynamically via StEngine when loaded.
constexpr double kPaddingY = 12.0;      // $base_padding * 2
constexpr double kPaddingX = 18.0;      // $base_padding * 3
constexpr double kSpacing = 12.0;       // $base_padding * 2
constexpr double kVBoxSpacing = 8.0;    // $base_margin * 2
constexpr double kIconSize = 32.0;      // $large_icon_size
constexpr double kBarMinWidth = 160.0;  // .osd-window .level min-width
constexpr double kBarHeight = 6.0;      // $osd_levelbar_height
constexpr double kRightMargin = 6.0;    // $base_padding
constexpr double kWsUnit = 32.0;        // $ws_indicator_height
constexpr double kWsDotActive = 32.0 / 3.0;
constexpr double kWsDotInactive = 32.0 / 6.0;
constexpr double kMarginBottom = 60.0;  // 4em @ 11pt
constexpr double kShadowPad = 8.0;      // transparent gutter for elevation shadow

constexpr double kOsdBgR = 0x2e / 255.0;
constexpr double kOsdBgG = 0x2e / 255.0;
constexpr double kOsdBgB = 0x33 / 255.0;

struct UnifiedOsdMetrics {
  double padding_x = kPaddingX;
  double padding_y = kPaddingY;
  double spacing = kSpacing;
  double margin_bottom = kMarginBottom;
  double bg_r = kOsdBgR;
  double bg_g = kOsdBgG;
  double bg_b = kOsdBgB;

  // Media mode tokens (.osd-window).
  double icon_size = kIconSize;
  double bar_min_width = kBarMinWidth;
  double bar_height = kBarHeight;
  double right_margin = kRightMargin;
  double track_r = 1.0;
  double track_g = 1.0;
  double track_b = 1.0;
  double track_a = 0.12;
  double fill_r = 1.0;
  double fill_g = 1.0;
  double fill_b = 1.0;
  double fill_a = 1.0;

  // Workspace mode tokens (.workspace-switcher / .ws-switcher-indicator).
  double ws_padding_x = kPaddingX;
  double ws_padding_y = kPaddingY;
  double ws_spacing = kSpacing;
  double ws_unit = kWsUnit;
  double ws_dot_active = kWsDotActive;
  double ws_dot_inactive = kWsDotInactive;

  bool resolved = false;
};

UnifiedOsdMetrics g_metrics;

const UnifiedOsdMetrics&
osd_metrics ()
{
  if (g_metrics.resolved)
    return g_metrics;
  g_metrics.resolved = true;

  StEngine* e = StEngine::get ();
  if (e == nullptr)
    return g_metrics;

  StEngine::Node panel (*e, nullptr, "", "osd-window", "");
  double v = 0.0;
  if (panel.lookup_length ("spacing", &v) && v > 0.0)
    g_metrics.spacing = v;
  if (panel.lookup_length ("padding-top", &v) && v > 0.0)
    g_metrics.padding_y = v;
  if (panel.lookup_length ("padding-left", &v) && v > 0.0)
    g_metrics.padding_x = v;
  if (panel.lookup_length ("margin-bottom", &v) && v > 0.0)
    g_metrics.margin_bottom = v;

  std::string hex;
  if (panel.lookup_color ("background-color", &hex)) {
    GdkRGBA rgba{};
    if (gdk_rgba_parse (&rgba, hex.c_str ())) {
      g_metrics.bg_r = rgba.red;
      g_metrics.bg_g = rgba.green;
      g_metrics.bg_b = rgba.blue;
    }
  }

  StEngine::Node icon (*e, &panel, "StIcon", "", "");
  if (icon.lookup_length ("icon-size", &v) && v > 0.0)
    g_metrics.icon_size = v;

  StEngine::Node level (*e, &panel, "", "level", "");
  if (level.lookup_length ("min-width", &v) && v > 0.0)
    g_metrics.bar_min_width = v;
  if (level.lookup_length ("-barlevel-height", &v) && v > 0.0)
    g_metrics.bar_height = v;
  if (level.lookup_length ("margin-right", &v) && v >= 0.0)
    g_metrics.right_margin = v;
  if (level.lookup_color ("-barlevel-background-color", &hex)) {
    GdkRGBA rgba{};
    if (gdk_rgba_parse (&rgba, hex.c_str ())) {
      g_metrics.track_r = rgba.red;
      g_metrics.track_g = rgba.green;
      g_metrics.track_b = rgba.blue;
      g_metrics.track_a = std::max (0.10, static_cast<double> (rgba.alpha));
    }
  }
  if (level.lookup_color ("-barlevel-active-background-color", &hex)) {
    GdkRGBA rgba{};
    if (gdk_rgba_parse (&rgba, hex.c_str ())) {
      g_metrics.fill_r = rgba.red;
      g_metrics.fill_g = rgba.green;
      g_metrics.fill_b = rgba.blue;
      g_metrics.fill_a = rgba.alpha;
    }
  }

  StEngine::Node ws_panel (*e, nullptr, "", "workspace-switcher", "");
  if (ws_panel.lookup_length ("spacing", &v) && v > 0.0)
    g_metrics.ws_spacing = v;
  if (ws_panel.lookup_length ("padding-top", &v) && v > 0.0)
    g_metrics.ws_padding_y = v;
  if (ws_panel.lookup_length ("padding-left", &v) && v > 0.0)
    g_metrics.ws_padding_x = v;

  StEngine::Node ind (*e, nullptr, "", "ws-switcher-indicator", "");
  if (ind.lookup_length ("border-radius", &v) && v > 0.0)
    g_metrics.ws_unit = v;
  if (ind.lookup_length ("padding-top", &v) && v > 0.0)
    g_metrics.ws_dot_inactive = 2.0 * v;

  StEngine::Node ind_act (*e, nullptr, "", "ws-switcher-indicator", "active");
  if (ind_act.lookup_length ("padding-top", &v) && v > 0.0)
    g_metrics.ws_dot_active = 2.0 * v;

  return g_metrics;
}

GtkWidget* g_window = nullptr;
GtkWidget* g_osd_scale_bin = nullptr;
GtkWidget* g_bg_area = nullptr;
GtkWidget* g_media_box = nullptr;
GtkWidget* g_icon_image = nullptr;
GtkWidget* g_vbox = nullptr;
GtkWidget* g_label = nullptr;
GtkWidget* g_bar_area = nullptr;
GtkWidget* g_ws_area = nullptr;
HWND g_hwnd = nullptr;

OsdMode g_mode = OsdMode::None;

// Media mode state.
std::string g_cur_icon;
std::string g_cur_label;
bool g_show_level = true;
double g_level_cur = 0.0;
double g_level_from = 0.0;
double g_level_to = 0.0;
double g_level_max = 1.0;

// Workspace mode state.
int g_ws_count = 0;
int g_ws_active = -1;
std::unordered_map<HMONITOR, int> g_last_ws_index_by_mon;

// Shared animation / window state.
double g_fade = 0.0;
double g_fade_from = 0.0;
double g_fade_to = 0.0;
gint64 g_fade_start_us = 0;
guint g_fade_duration_ms = 0;
guint g_fade_tick = 0;

gint64 g_level_start_us = 0;
guint g_level_tick = 0;

guint g_hide_timeout = 0;
guint g_map_idle = 0;
guint g_uncloak_retry_timer = 0;

HMONITOR g_osd_monitor = nullptr;
RECT g_want_rect = {0, 0, 0, 0};
int g_last_w = -1;
int g_last_h = -1;
bool g_css_loaded = false;
bool g_pinned_after_map = false;
gint64 g_last_pin_attempt_us = 0;

constexpr wchar_t kOsdOrigProcProp[] = L"WINOME_UnifiedOsdOrigProc";

void
ensure_osd_css ()
{
  if (g_css_loaded)
    return;
  g_css_loaded = true;

  static const char* kCss = R"(
#winomeOsdWindow {
  background-color: transparent;
  background-image: none;
  box-shadow: none;
  color: #ffffff;
}
#winomeOsdWindow image,
#winomeOsdWindow label {
  color: #ffffff;
  -gtk-icon-style: symbolic;
}
)";
  GtkCssProvider* p = gtk_css_provider_new ();
  gtk_css_provider_load_from_string (p, kCss);
  if (GdkDisplay* disp = gdk_display_get_default ()) {
    gtk_style_context_add_provider_for_display (
        disp, GTK_STYLE_PROVIDER (p),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
  }
  g_object_unref (p);
}

double
ease_out_quad (double t)
{
  return 1.0 - (1.0 - t) * (1.0 - t);
}

void
draw_capsule_path (cairo_t* cr, double x, double y, double w, double h)
{
  cairo_add_rounded_rect (cr, x, y, w, h, std::min (w, h) * 0.5);
}

// Shared %osd_panel capsule backdrop + 3-layer elevation shadow.
void
draw_osd_backdrop (GtkDrawingArea* area G_GNUC_UNUSED,
                   cairo_t* cr,
                   int width,
                   int height,
                   gpointer user_data G_GNUC_UNUSED)
{
  cairo_set_operator (cr, CAIRO_OPERATOR_CLEAR);
  cairo_paint (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_OVER);

  if (g_fade <= 0.001 || width <= 0 || height <= 0 || g_mode == OsdMode::None)
    return;

  const UnifiedOsdMetrics& m = osd_metrics ();
  const double x = kShadowPad;
  const double y = kShadowPad;
  const double w = static_cast<double> (width) - 2.0 * kShadowPad;
  const double h = static_cast<double> (height) - 2.0 * kShadowPad;
  if (w <= 4.0 || h <= 4.0)
    return;

  struct ShadowLayer {
    double spread;
    double dy;
    double alpha;
  };
  static constexpr ShadowLayer kShadows[] = {
      {5.0, 3.0, 0.10},
      {3.0, 2.0, 0.14},
      {1.5, 1.0, 0.18},
  };
  for (const auto& s : kShadows) {
    draw_capsule_path (cr, x - s.spread, y - s.spread + s.dy,
                       w + 2.0 * s.spread, h + 2.0 * s.spread);
    cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, s.alpha * g_fade);
    cairo_fill (cr);
  }

  const bool light = winome_shell_is_light_theme ();
  draw_capsule_path (cr, x, y, w, h);
  if (light) {
    cairo_set_source_rgba (cr, 250.0 / 255.0, 250.0 / 255.0, 251.0 / 255.0,
                           0.96 * g_fade);
  } else {
    cairo_set_source_rgba (cr, m.bg_r, m.bg_g, m.bg_b, 0.96 * g_fade);
  }
  cairo_fill (cr);

  draw_capsule_path (cr, x + 0.5, y + 0.5, w - 1.0, h - 1.0);
  if (light)
    cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.14 * g_fade);
  else
    cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.08 * g_fade);
  cairo_set_line_width (cr, 1.0);
  cairo_stroke (cr);
}

// Media mode: port of gnome-shell js/ui/barLevel.js vfunc_repaint().
void
draw_bar_level (GtkDrawingArea* area G_GNUC_UNUSED,
                cairo_t* cr,
                int width,
                int height,
                gpointer user_data G_GNUC_UNUSED)
{
  cairo_set_operator (cr, CAIRO_OPERATOR_CLEAR);
  cairo_paint (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_OVER);

  if (width <= 0 || height <= 0 || g_fade <= 0.001 || g_mode != OsdMode::Media)
    return;

  const UnifiedOsdMetrics& m = osd_metrics ();
  const double bar_h = std::min (m.bar_height, static_cast<double> (height));
  const double bar_y = (static_cast<double> (height) - bar_h) * 0.5;
  const double w = static_cast<double> (width);
  const double r = std::min (bar_h * 0.5, w * 0.5);

  const bool light = winome_shell_is_light_theme ();
  draw_capsule_path (cr, 0.0, bar_y, w, bar_h);
  if (light)
    cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.16);
  else
    cairo_set_source_rgba (cr, m.track_r, m.track_g, m.track_b, m.track_a);
  cairo_fill (cr);

  const double end_x = osd_bar_fill_end_x (w, bar_h, g_level_cur, g_level_max);
  if (end_x > 0.0) {
    const double fill_w = std::clamp (end_x + r, 2.0 * r, w);
    draw_capsule_path (cr, 0.0, bar_y, fill_w, bar_h);
    GdkRGBA accent{};
    if (light) {
      if (winome_shell_active_accent_rgba (&accent))
        cairo_set_source_rgba (cr, accent.red, accent.green, accent.blue, 1.0);
      else
        cairo_set_source_rgba (cr, 30.0 / 255.0, 30.0 / 255.0, 34.0 / 255.0, 0.92);
    } else {
      cairo_set_source_rgba (cr, m.fill_r, m.fill_g, m.fill_b, m.fill_a);
    }
    cairo_fill (cr);
  }
}

// Workspace mode: port of gnome-shell workspaceSwitcherPopup.js indicator dots.
void
draw_ws_dots (GtkDrawingArea* area G_GNUC_UNUSED,
              cairo_t* cr,
              int width,
              int height,
              gpointer user_data G_GNUC_UNUSED)
{
  cairo_set_operator (cr, CAIRO_OPERATOR_CLEAR);
  cairo_paint (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_OVER);

  if (g_mode != OsdMode::Workspace || g_ws_count <= 0 ||
      width <= 0 || height <= 0 || g_fade <= 0.001) {
    return;
  }

  const bool light = winome_shell_is_light_theme ();
  const UnifiedOsdMetrics& m = osd_metrics ();
  double x = kShadowPad + m.ws_padding_x + m.ws_unit * 0.5;
  const double cy = static_cast<double> (height) * 0.5;
  for (int i = 0; i < g_ws_count; ++i) {
    const bool active = (i == g_ws_active);
    const double rad = (active ? m.ws_dot_active : m.ws_dot_inactive) * 0.5;
    const double alpha = (active ? 1.0 : 0.45) * g_fade;
    if (light)
      cairo_set_source_rgba (cr, 30.0 / 255.0, 30.0 / 255.0, 34.0 / 255.0, alpha);
    else
      cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, alpha);
    cairo_arc (cr, x, cy, rad, 0.0, 2.0 * G_PI);
    cairo_fill (cr);
    x += m.ws_unit + m.ws_spacing;
  }
}

void
sync_visual_opacity ()
{
  const double op = std::clamp (g_fade, 0.0, 1.0);
  if (g_media_box != nullptr)
    gtk_widget_set_opacity (g_media_box, op);
  if (g_bg_area != nullptr)
    gtk_widget_queue_draw (g_bg_area);
  if (g_mode == OsdMode::Media && g_bar_area != nullptr)
    gtk_widget_queue_draw (g_bar_area);
  if (g_mode == OsdMode::Workspace && g_ws_area != nullptr)
    gtk_widget_queue_draw (g_ws_area);
}

gboolean
on_fade_tick (GtkWidget* widget G_GNUC_UNUSED,
              GdkFrameClock* clock,
              gpointer user_data G_GNUC_UNUSED)
{
  const gint64 now = clock != nullptr ? gdk_frame_clock_get_frame_time (clock)
                                      : g_get_monotonic_time ();
  const double elapsed_ms = static_cast<double> (now - g_fade_start_us) / 1000.0;
  double t = g_fade_duration_ms > 0
                 ? elapsed_ms / static_cast<double> (g_fade_duration_ms)
                 : 1.0;
  if (t >= 1.0)
    t = 1.0;

  g_fade = g_fade_from + (g_fade_to - g_fade_from) * ease_out_quad (t);
  sync_visual_opacity ();

  if (t >= 1.0) {
    g_fade_tick = 0;
    if (g_fade_to <= 0.0) {
      g_mode = OsdMode::None;
      if (g_window != nullptr)
        gtk_widget_set_visible (g_window, FALSE);
    }
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

void
fade_to (double target)
{
  if (g_window == nullptr)
    return;
  if (g_fade_tick != 0) {
    gtk_widget_remove_tick_callback (g_window, g_fade_tick);
    g_fade_tick = 0;
  }

  const double dist = std::fabs (target - g_fade);
  if (dist < 0.01) {
    g_fade = target;
    sync_visual_opacity ();
    if (target <= 0.0) {
      g_mode = OsdMode::None;
      gtk_widget_set_visible (g_window, FALSE);
    }
    return;
  }

  g_fade_from = g_fade;
  g_fade_to = target;
  g_fade_duration_ms = static_cast<guint> (
      std::max (16, static_cast<int> (kOsdFadeTimeMs * dist + 0.5)));
  GdkFrameClock* clock = gtk_widget_get_frame_clock (g_window);
  const gint64 ft = clock != nullptr ? gdk_frame_clock_get_frame_time (clock) : 0;
  g_fade_start_us = ft > 0 ? ft : g_get_monotonic_time ();
  g_fade_tick =
      gtk_widget_add_tick_callback (g_window, on_fade_tick, nullptr, nullptr);
}

gboolean
on_level_tick (GtkWidget* widget G_GNUC_UNUSED,
               GdkFrameClock* clock,
               gpointer user_data G_GNUC_UNUSED)
{
  const gint64 now = clock != nullptr ? gdk_frame_clock_get_frame_time (clock)
                                      : g_get_monotonic_time ();
  const double elapsed_ms = static_cast<double> (now - g_level_start_us) / 1000.0;
  double t = elapsed_ms / static_cast<double> (kOsdLevelAnimTimeMs);
  if (t >= 1.0)
    t = 1.0;

  g_level_cur = g_level_from + (g_level_to - g_level_from) * ease_out_quad (t);
  if (g_bar_area != nullptr)
    gtk_widget_queue_draw (g_bar_area);

  if (t >= 1.0) {
    g_level_tick = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

void
animate_level_to (double target, bool animate)
{
  if (g_level_tick != 0 && g_window != nullptr) {
    gtk_widget_remove_tick_callback (g_window, g_level_tick);
    g_level_tick = 0;
  }

  const double clamped = std::clamp (target, 0.0, std::max (g_level_max, 1.0));
  if (!animate || g_window == nullptr ||
      std::fabs (clamped - g_level_cur) < 0.002) {
    g_level_cur = clamped;
    g_level_from = clamped;
    g_level_to = clamped;
    if (g_bar_area != nullptr)
      gtk_widget_queue_draw (g_bar_area);
    return;
  }

  g_level_from = g_level_cur;
  g_level_to = clamped;
  GdkFrameClock* clock = gtk_widget_get_frame_clock (g_window);
  g_level_start_us = clock != nullptr ? gdk_frame_clock_get_frame_time (clock)
                                      : g_get_monotonic_time ();
  g_level_tick =
      gtk_widget_add_tick_callback (g_window, on_level_tick, nullptr, nullptr);
}

// Single Win32 subclass enforcing WS_EX_TOPMOST + HWND_TOPMOST + locked
// bottom-center rect + zero focus steal across BOTH Media and Workspace modes,
// so the OSD reliably floats above Overview and Administrator windows.
LRESULT CALLBACK
osd_subclass_wndproc (HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  WNDPROC orig = reinterpret_cast<WNDPROC> (
      GetPropW (hwnd, kOsdOrigProcProp));
  if (msg == WM_ERASEBKGND)
    return 1;
  if (msg == WM_MOUSEACTIVATE)
    return MA_NOACTIVATE;
  if (msg == WM_STYLECHANGING && wParam == static_cast<WPARAM> (GWL_EXSTYLE) &&
      lParam != 0) {
    auto* ss = reinterpret_cast<STYLESTRUCT*> (lParam);
    ss->styleNew = static_cast<DWORD> (
        (static_cast<LONG_PTR> (ss->styleNew) | WS_EX_TOPMOST |
         WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT) &
        ~WS_EX_APPWINDOW);
  }
  if (msg == WM_GETMINMAXINFO && lParam != 0 &&
      g_want_rect.right > g_want_rect.left &&
      g_want_rect.bottom > g_want_rect.top) {
    auto* mmi = reinterpret_cast<MINMAXINFO*> (lParam);
    const LONG want_w = g_want_rect.right - g_want_rect.left;
    const LONG want_h = g_want_rect.bottom - g_want_rect.top;
    mmi->ptMinTrackSize = POINT{want_w, want_h};
    mmi->ptMaxTrackSize = POINT{want_w, want_h};
    return 0;
  }
  if (msg == WM_WINDOWPOSCHANGING && lParam != 0) {
    auto* wp = reinterpret_cast<WINDOWPOS*> (lParam);
    wp->flags |= SWP_NOACTIVATE | SWP_NOOWNERZORDER;
    if ((wp->flags & SWP_HIDEWINDOW) == 0) {
      const int want_w = g_want_rect.right - g_want_rect.left;
      const int want_h = g_want_rect.bottom - g_want_rect.top;
      if (want_w > 0 && want_h > 0) {
        wp->x = g_want_rect.left;
        wp->y = g_want_rect.top;
        wp->cx = want_w;
        wp->cy = want_h;
        wp->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
        if (!ShellLayerManager::instance ().is_committing ()) {
          wp->hwndInsertAfter = HWND_TOPMOST;
          wp->flags &= ~SWP_NOZORDER;
        }
      }
    }
  } else if (msg == WM_NCDESTROY) {
    ShellLayerManager::instance ().unregister_window (hwnd);
    RemovePropW (hwnd, kOsdOrigProcProp);
    if (orig != nullptr) {
      if (GetWindowLongPtrW (hwnd, GWLP_WNDPROC) ==
          reinterpret_cast<LONG_PTR> (osd_subclass_wndproc)) {
        SetWindowLongPtrW (hwnd, GWLP_WNDPROC,
                           reinterpret_cast<LONG_PTR> (orig));
      }
      return CallWindowProcW (orig, hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW (hwnd, msg, wParam, lParam);
  }
  return orig != nullptr ? CallWindowProcW (orig, hwnd, msg, wParam, lParam)
                         : DefWindowProcW (hwnd, msg, wParam, lParam);
}

void
ensure_osd_subclass (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  if (GetPropW (hwnd, kOsdOrigProcProp) != nullptr)
    return;
  WNDPROC cur = reinterpret_cast<WNDPROC> (
      GetWindowLongPtrW (hwnd, GWLP_WNDPROC));
  if (cur != nullptr && cur != osd_subclass_wndproc) {
    SetPropW (hwnd, kOsdOrigProcProp, reinterpret_cast<HANDLE> (cur));
    SetWindowLongPtrW (hwnd, GWLP_WNDPROC,
                       reinterpret_cast<LONG_PTR> (osd_subclass_wndproc));
  }
}

void
unsubclass_osd_hwnd (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  WNDPROC orig = reinterpret_cast<WNDPROC> (
      GetPropW (hwnd, kOsdOrigProcProp));
  WNDPROC cur = reinterpret_cast<WNDPROC> (
      GetWindowLongPtrW (hwnd, GWLP_WNDPROC));
  if (orig != nullptr && cur == osd_subclass_wndproc)
    SetWindowLongPtrW (hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR> (orig));
  RemovePropW (hwnd, kOsdOrigProcProp);
}

void
measure_active_mode_size (int* out_w, int* out_h)
{
  const UnifiedOsdMetrics& m = osd_metrics ();
  if (g_mode == OsdMode::Workspace) {
    const int n = std::max (g_ws_count, 1);
    *out_w = static_cast<int> (
        2.0 * (m.ws_padding_x + kShadowPad) + n * m.ws_unit +
        (n - 1) * m.ws_spacing + 0.5);
    *out_h = static_cast<int> (
        2.0 * (m.ws_padding_y + kShadowPad) + m.ws_unit + 0.5);
    return;
  }

  int nat_w = 0;
  int nat_h = 0;
  if (g_media_box != nullptr) {
    gtk_widget_measure (g_media_box, GTK_ORIENTATION_HORIZONTAL, -1,
                        nullptr, &nat_w, nullptr, nullptr);
    gtk_widget_measure (g_media_box, GTK_ORIENTATION_VERTICAL, nat_w,
                        nullptr, &nat_h, nullptr, nullptr);
  }
  const int min_h = static_cast<int> (
      std::ceil (2.0 * (m.padding_y + kShadowPad) + m.icon_size));
  const int min_w = static_cast<int> (
      std::ceil (2.0 * (m.padding_x + kShadowPad) + m.icon_size));
  *out_w = std::max (nat_w, min_w);
  *out_h = std::max (nat_h, min_h);
}

bool
osd_present (bool ensure_visible = true)
{
  if (g_window == nullptr || g_mode == OsdMode::None)
    return false;

  const UnifiedOsdMetrics& m = osd_metrics ();
  HMONITOR mon = g_osd_monitor != nullptr
                     ? g_osd_monitor
                     : monitor_manager_active_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  if (mon == nullptr || !GetMonitorInfoW (mon, &mi)) {
    mon = monitor_manager_os_primary_monitor ();
    if (mon == nullptr || !GetMonitorInfoW (mon, &mi))
      return false;
    g_osd_monitor = mon;
  }

  const double resid =
      (g_osd_scale_bin != nullptr)
          ? winome_ui_scale_bin_sync_for_monitor (g_osd_scale_bin, mon)
          : 1.0;

  int w = 1;
  int h = 1;
  measure_active_mode_size (&w, &h);
  const int sw = std::max (1, static_cast<int> (std::ceil (w * resid)));
  const int sh = std::max (1, static_cast<int> (std::ceil (h * resid)));

  if (sw != g_last_w || sh != g_last_h) {
    gtk_widget_set_size_request (g_bg_area, w, h);
    if (g_ws_area != nullptr)
      gtk_widget_set_size_request (g_ws_area, w, h);
    gtk_window_set_default_size (GTK_WINDOW (g_window), sw, sh);
    gtk_widget_queue_resize (g_window);
    g_last_w = sw;
    g_last_h = sh;
  }

  if (!gtk_widget_get_realized (g_window))
    gtk_widget_realize (g_window);
  if (g_hwnd == nullptr || !IsWindow (g_hwnd))
    return false;

  const int scale = std::max (1, gtk_widget_get_scale_factor (g_window));
  const RECT want = compute_osd_hwnd_rect (
      mi.rcMonitor, sw, sh, m.margin_bottom * resid, kShadowPad * resid, scale);
  g_want_rect = want;

  // Never block the GTK main thread with synchronous VD COM calls: pin once
  // after first map (when Explorer has registered IApplicationView), and if
  // Windows shell-cloaked the window across a desktop transition, issue an
  // async pin + short non-blocking re-present once uncloaked.
  DWORD cloaked = 0;
  DwmGetWindowAttribute (g_hwnd, DWMWA_CLOAKED, &cloaked, sizeof (cloaked));
  if ((cloaked & 0x2u /* DWM_CLOAKED_SHELL */) != 0) {
    const gint64 now_us = g_get_monotonic_time ();
    if ((now_us - g_last_pin_attempt_us) > 500000) {
      g_last_pin_attempt_us = now_us;
      vd::pin_window_async (g_hwnd);
    }
    if (ensure_visible && g_uncloak_retry_timer == 0) {
      g_uncloak_retry_timer = g_timeout_add (
          45,
          +[] (gpointer) -> gboolean {
            g_uncloak_retry_timer = 0;
            if (g_window != nullptr && gtk_widget_get_visible (g_window) &&
                g_mode != OsdMode::None && g_hwnd != nullptr &&
                IsWindow (g_hwnd)) {
              HMONITOR retry_mon = g_osd_monitor != nullptr
                                       ? g_osd_monitor
                                       : monitor_manager_active_monitor ();
              ShellLayerManager::instance ().place_and_commit (
                  g_hwnd, ShellLayerBand::L2_TransientFeedback, retry_mon,
                  &g_want_rect, /*show_window=*/true, /*activate=*/false,
                  shell_layer_sub::kL2Osd, /*bump_activation=*/true);
              sync_visual_opacity ();
            }
            return G_SOURCE_REMOVE;
          },
          nullptr);
    }
  }

  // Ensure WS_EX_TOPMOST is intact before promoting into L2 via
  // ShellLayerManager (above Overview & panels, below L1 emergency modals).
  LONG_PTR ex = GetWindowLongPtrW (g_hwnd, GWL_EXSTYLE);
  if ((ex & WS_EX_TOPMOST) == 0) {
    SetWindowLongPtrW (g_hwnd, GWL_EXSTYLE,
                       (ex | WS_EX_TOPMOST | WS_EX_TOOLWINDOW |
                        WS_EX_NOACTIVATE | WS_EX_TRANSPARENT) &
                           ~WS_EX_APPWINDOW);
  }

  RECT cur_rect{};
  const bool has_cur = GetWindowRect (g_hwnd, &cur_rect) != FALSE;
  const bool need_show = ensure_visible && !IsWindowVisible (g_hwnd);
  if (ensure_visible || !has_cur || !EqualRect (&cur_rect, &want) || need_show) {
    ShellLayerManager::instance ().place_and_commit (
        g_hwnd, ShellLayerBand::L2_TransientFeedback, mon, &want,
        ensure_visible, /*activate=*/false, shell_layer_sub::kL2Osd,
        /*bump_activation=*/ensure_visible);
  }
  return true;
}

gboolean
on_hide_timeout (gpointer user_data G_GNUC_UNUSED)
{
  g_hide_timeout = 0;
  fade_to (0.0);
  return G_SOURCE_REMOVE;
}

void
arm_hide_timeout (int timeout_ms)
{
  if (g_hide_timeout != 0)
    g_source_remove (g_hide_timeout);
  g_hide_timeout = g_timeout_add (static_cast<guint> (timeout_ms),
                                  on_hide_timeout, nullptr);
}

void
on_osd_realize (GtkWidget* widget, gpointer user_data G_GNUC_UNUSED)
{
  GdkSurface* surface = gtk_native_get_surface (GTK_NATIVE (widget));
  if (surface == nullptr)
    return;
  g_hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surface));
  if (g_hwnd == nullptr)
    return;

  LONG_PTR style = GetWindowLongPtrW (g_hwnd, GWL_STYLE);
  style &= ~(WS_CAPTION | WS_THICKFRAME | WS_BORDER | WS_DLGFRAME |
             WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
  style |= WS_POPUP;
  SetWindowLongPtrW (g_hwnd, GWL_STYLE, style);

  LONG_PTR ex = GetWindowLongPtrW (g_hwnd, GWL_EXSTYLE);
  ex |= WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
  ex &= ~WS_EX_APPWINDOW;
  SetWindowLongPtrW (g_hwnd, GWL_EXSTYLE, ex);
  harden_shell_overlay_hwnd (g_hwnd);
  ensure_osd_subclass (g_hwnd);
  g_last_pin_attempt_us = g_get_monotonic_time ();
  vd::pin_window_async (g_hwnd);

  constexpr DWORD kDwmNcPolicyAttr = 2;
  constexpr DWORD kDwmNcDisabled = 1;
  constexpr DWORD kDwmCornerPrefAttr = 33;
  constexpr DWORD kDwmCornerDoNotRound = 1;
  constexpr DWORD kDwmBorderColorAttr = 34;
  constexpr DWORD kDwmColorNone = 0xFFFFFFFEu;
  DwmSetWindowAttribute (g_hwnd, kDwmNcPolicyAttr, &kDwmNcDisabled,
                         sizeof (kDwmNcDisabled));
  DwmSetWindowAttribute (g_hwnd, kDwmCornerPrefAttr, &kDwmCornerDoNotRound,
                         sizeof (kDwmCornerDoNotRound));
  DwmSetWindowAttribute (g_hwnd, kDwmBorderColorAttr, &kDwmColorNone,
                         sizeof (kDwmColorNone));
}

gboolean
osd_post_map_idle (gpointer user_data G_GNUC_UNUSED)
{
  g_map_idle = 0;
  if (g_window != nullptr && gtk_widget_get_visible (g_window) &&
      g_mode != OsdMode::None) {
    osd_present (true);
    // Explorer creates IApplicationView only once a toplevel window is mapped;
    // pinning here (in addition to realize) ensures PinView succeeds on the
    // very first OSD show so subsequent switches never leave the window cloaked.
    if (!g_pinned_after_map && g_hwnd != nullptr && IsWindow (g_hwnd)) {
      g_pinned_after_map = true;
      g_last_pin_attempt_us = g_get_monotonic_time ();
      vd::pin_window_async (g_hwnd);
    }
  }
  return G_SOURCE_REMOVE;
}

void
on_osd_map (GtkWidget* widget G_GNUC_UNUSED, gpointer user_data G_GNUC_UNUSED)
{
  if (g_map_idle != 0)
    return;
  g_map_idle = g_idle_add_full (G_PRIORITY_HIGH_IDLE, osd_post_map_idle,
                                nullptr, nullptr);
}

// Workspace-switch observer driving Workspace mode on the unified OSD.
void
on_osd_workspace_changed (HMONITOR monitor,
                          int count,
                          int cur,
                          void* user_data G_GNUC_UNUSED)
{
  HMONITOR key = monitor;
  HMONITOR check_mon =
      monitor != nullptr ? monitor : monitor_manager_active_monitor ();
  const bool ov_open = overview_is_open_for_monitor (check_mon);

  auto it = g_last_ws_index_by_mon.find (key);
  int tracked = (it != g_last_ws_index_by_mon.end ()) ? it->second : -1;
  const bool should_show =
      osd_evaluate_workspace_transition (&tracked, count, cur, ov_open);
  g_last_ws_index_by_mon[key] = tracked;
  if (should_show)
    osd_show_workspace (monitor, count, cur);
}

struct AsyncMediaPayload {
  bool is_volume = true;
  double level = 0.0;
  bool muted = false;
};

}  // namespace

void
osd_init ()
{
  if (g_window != nullptr)
    return;

  ensure_osd_css ();
  const UnifiedOsdMetrics& m = osd_metrics ();

  g_window = gtk_window_new ();
  gtk_window_set_title (GTK_WINDOW (g_window), "WINOME OSD");
  gtk_widget_set_name (g_window, "winomeOsdWindow");
  gtk_window_set_decorated (GTK_WINDOW (g_window), FALSE);
  gtk_window_set_resizable (GTK_WINDOW (g_window), FALSE);
  gtk_widget_set_focusable (g_window, FALSE);
  install_bundled_fonts (g_window);

  g_signal_connect (g_window, "realize", G_CALLBACK (on_osd_realize), nullptr);
  g_signal_connect (g_window, "map", G_CALLBACK (on_osd_map), nullptr);
  g_signal_connect (
      g_window, "close-request",
      G_CALLBACK (+[] (GtkWindow *w G_GNUC_UNUSED, gpointer ud G_GNUC_UNUSED) -> gboolean {
        return TRUE;
      }),
      nullptr);

  GtkWidget* overlay = gtk_overlay_new ();

  g_bg_area = gtk_drawing_area_new ();
  gtk_drawing_area_set_draw_func (GTK_DRAWING_AREA (g_bg_area),
                                  draw_osd_backdrop, nullptr, nullptr);
  gtk_overlay_set_child (GTK_OVERLAY (overlay), g_bg_area);

  // Media mode overlay content (icon + optional label + BarLevel).
  g_media_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL,
                             static_cast<int> (m.spacing + 0.5));
  gtk_widget_set_halign (g_media_box, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (g_media_box, GTK_ALIGN_CENTER);
  const int pad_x = static_cast<int> (m.padding_x + kShadowPad + 0.5);
  const int pad_y = static_cast<int> (m.padding_y + kShadowPad + 0.5);
  gtk_widget_set_margin_start (g_media_box, pad_x);
  gtk_widget_set_margin_end (g_media_box, pad_x);
  gtk_widget_set_margin_top (g_media_box, pad_y);
  gtk_widget_set_margin_bottom (g_media_box, pad_y);
  gtk_widget_set_opacity (g_media_box, 0.0);
  gtk_widget_set_visible (g_media_box, FALSE);

  g_icon_image = gtk_image_new_from_icon_name ("audio-volume-high-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (g_icon_image),
                            static_cast<int> (m.icon_size + 0.5));
  gtk_widget_set_valign (g_icon_image, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (g_media_box), g_icon_image);

  g_vbox = gtk_box_new (GTK_ORIENTATION_VERTICAL,
                        static_cast<int> (kVBoxSpacing + 0.5));
  gtk_widget_set_valign (g_vbox, GTK_ALIGN_CENTER);
  gtk_widget_set_margin_end (g_vbox, static_cast<int> (m.right_margin + 0.5));

  g_label = gtk_label_new ("");
  gtk_widget_set_halign (g_label, GTK_ALIGN_CENTER);
  gtk_label_set_ellipsize (GTK_LABEL (g_label), PANGO_ELLIPSIZE_END);
  gtk_label_set_max_width_chars (GTK_LABEL (g_label), 24);
  PangoAttrList* attrs = pango_attr_list_new ();
  pango_attr_list_insert (attrs, pango_attr_weight_new (PANGO_WEIGHT_BOLD));
  gtk_label_set_attributes (GTK_LABEL (g_label), attrs);
  pango_attr_list_unref (attrs);
  gtk_widget_set_visible (g_label, FALSE);
  gtk_box_append (GTK_BOX (g_vbox), g_label);

  g_bar_area = gtk_drawing_area_new ();
  gtk_widget_set_size_request (
      g_bar_area,
      static_cast<int> (m.bar_min_width + 0.5),
      static_cast<int> (std::max (m.bar_height, 6.0) + 0.5));
  gtk_widget_set_valign (g_bar_area, GTK_ALIGN_CENTER);
  gtk_drawing_area_set_draw_func (GTK_DRAWING_AREA (g_bar_area),
                                  draw_bar_level, nullptr, nullptr);
  gtk_box_append (GTK_BOX (g_vbox), g_bar_area);

  gtk_box_append (GTK_BOX (g_media_box), g_vbox);
  gtk_overlay_add_overlay (GTK_OVERLAY (overlay), g_media_box);

  // Workspace mode overlay content (indicator dots).
  g_ws_area = gtk_drawing_area_new ();
  gtk_drawing_area_set_draw_func (GTK_DRAWING_AREA (g_ws_area),
                                  draw_ws_dots, nullptr, nullptr);
  gtk_widget_set_visible (g_ws_area, FALSE);
  gtk_overlay_add_overlay (GTK_OVERLAY (overlay), g_ws_area);

  g_osd_scale_bin = winome_ui_scale_bin_new (overlay);
  gtk_window_set_child (GTK_WINDOW (g_window), g_osd_scale_bin);

  // Seed initial workspace index if the VD snapshot is already ready so the
  // very first switch is never swallowed as an initial sync event.
  const auto snap = vd::cached_snapshot ();
  if (snap.valid && snap.active_index >= 0) {
    HMONITOR seed_key =
        (ws::effective_mode () == ws::MultiMonitorWorkspaceMode::PrimaryOnly)
            ? monitor_manager_primary_monitor ()
            : nullptr;
    g_last_ws_index_by_mon[seed_key] = snap.active_index;
  }

  ws::add_change_listener (on_osd_workspace_changed, nullptr);
}

void
osd_shutdown ()
{
  ws::remove_change_listener (on_osd_workspace_changed, nullptr);
  g_last_ws_index_by_mon.clear ();
  if (g_uncloak_retry_timer != 0) {
    g_source_remove (g_uncloak_retry_timer);
    g_uncloak_retry_timer = 0;
  }
  if (g_map_idle != 0) {
    g_source_remove (g_map_idle);
    g_map_idle = 0;
  }
  if (g_hide_timeout != 0) {
    g_source_remove (g_hide_timeout);
    g_hide_timeout = 0;
  }
  if (g_fade_tick != 0 && g_window != nullptr) {
    gtk_widget_remove_tick_callback (g_window, g_fade_tick);
    g_fade_tick = 0;
  }
  if (g_level_tick != 0 && g_window != nullptr) {
    gtk_widget_remove_tick_callback (g_window, g_level_tick);
    g_level_tick = 0;
  }
  if (g_hwnd != nullptr)
    unsubclass_osd_hwnd (g_hwnd);
  if (g_window != nullptr) {
    gtk_window_destroy (GTK_WINDOW (g_window));
    g_window = nullptr;
    g_bg_area = nullptr;
    g_media_box = nullptr;
    g_icon_image = nullptr;
    g_vbox = nullptr;
    g_label = nullptr;
    g_bar_area = nullptr;
    g_ws_area = nullptr;
    g_hwnd = nullptr;
  }
  g_mode = OsdMode::None;
  g_osd_monitor = nullptr;
  g_want_rect = RECT{0, 0, 0, 0};
  g_last_w = -1;
  g_last_h = -1;
  g_fade = 0.0;
  g_pinned_after_map = false;
}

void
osd_hide ()
{
  if (g_hide_timeout != 0) {
    g_source_remove (g_hide_timeout);
    g_hide_timeout = 0;
  }
  if (g_fade_tick != 0 && g_window != nullptr) {
    gtk_widget_remove_tick_callback (g_window, g_fade_tick);
    g_fade_tick = 0;
  }
  if (g_level_tick != 0 && g_window != nullptr) {
    gtk_widget_remove_tick_callback (g_window, g_level_tick);
    g_level_tick = 0;
  }
  g_fade = 0.0;
  g_mode = OsdMode::None;
  if (g_window != nullptr && gtk_widget_get_visible (g_window))
    gtk_widget_set_visible (g_window, FALSE);
}

void
osd_show_media (const char* icon_name,
                const char* label,
                double level,
                double max_level)
{
  if (g_window == nullptr)
    return;

  const bool already_media =
      (g_mode == OsdMode::Media) &&
      gtk_widget_get_visible (g_window) != FALSE && g_fade > 0.15;

  g_mode = OsdMode::Media;
  gtk_widget_set_visible (g_ws_area, FALSE);
  gtk_widget_set_visible (g_media_box, TRUE);

  const std::string icon_str =
      (icon_name != nullptr && icon_name[0] != '\0')
          ? icon_name
          : "audio-volume-high-symbolic";
  if (icon_str != g_cur_icon) {
    g_cur_icon = icon_str;
    gtk_image_set_from_icon_name (GTK_IMAGE (g_icon_image), g_cur_icon.c_str ());
  }

  const std::string label_str = (label != nullptr) ? label : "";
  const bool has_label = !label_str.empty ();
  if (label_str != g_cur_label) {
    g_cur_label = label_str;
    gtk_label_set_text (GTK_LABEL (g_label), g_cur_label.c_str ());
  }
  gtk_widget_set_visible (g_label, has_label ? TRUE : FALSE);

  g_show_level = (level >= 0.0);
  g_level_max = std::max (max_level, 1.0);
  gtk_widget_set_visible (g_bar_area, g_show_level ? TRUE : FALSE);
  gtk_widget_set_visible (g_vbox, (has_label || g_show_level) ? TRUE : FALSE);

  if (g_show_level)
    animate_level_to (level, already_media);

  g_osd_monitor = monitor_manager_active_monitor ();
  if (!osd_present (false))
    return;
  if (!gtk_widget_get_visible (g_window))
    gtk_widget_set_visible (g_window, TRUE);
  osd_present (true);
  sync_visual_opacity ();

  fade_to (1.0);
  arm_hide_timeout (kMediaOsdHideTimeoutMs);
}

void
osd_show_volume (double level, bool muted)
{
  win_event_hook_suppress_hardware_osd_burst ();
  const char* icon = osd_volume_icon_name (level, muted);
  const double bar_val = osd_effective_volume_level (level, muted, 1.0);
  osd_show_media (icon, nullptr, bar_val, 1.0);
}

void
osd_show_brightness (double level)
{
  win_event_hook_suppress_hardware_osd_burst ();
  osd_show_media ("display-brightness-symbolic", nullptr,
                  std::clamp (level, 0.0, 1.0), 1.0);
}

void
osd_show_volume_async (double level, bool muted)
{
  win_event_hook_suppress_hardware_osd_burst ();
  auto* p = new AsyncMediaPayload{true, level, muted};
  g_idle_add_full (
      G_PRIORITY_HIGH_IDLE,
      +[] (gpointer ud) -> gboolean {
        std::unique_ptr<AsyncMediaPayload> payload (
            static_cast<AsyncMediaPayload*> (ud));
        osd_show_volume (payload->level, payload->muted);
        return G_SOURCE_REMOVE;
      },
      p, nullptr);
}

void
osd_show_brightness_async (double level)
{
  win_event_hook_suppress_hardware_osd_burst ();
  auto* p = new AsyncMediaPayload{false, level, false};
  g_idle_add_full (
      G_PRIORITY_HIGH_IDLE,
      +[] (gpointer ud) -> gboolean {
        std::unique_ptr<AsyncMediaPayload> payload (
            static_cast<AsyncMediaPayload*> (ud));
        osd_show_brightness (payload->level);
        return G_SOURCE_REMOVE;
      },
      p, nullptr);
}

void
osd_show_workspace (HMONITOR monitor, int count, int active)
{
  if (g_window == nullptr || count <= 0)
    return;

  if (g_level_tick != 0) {
    gtk_widget_remove_tick_callback (g_window, g_level_tick);
    g_level_tick = 0;
  }

  g_mode = OsdMode::Workspace;
  g_ws_count = count;
  g_ws_active = std::clamp (active, 0, count - 1);
  g_osd_monitor = monitor;

  gtk_widget_set_visible (g_media_box, FALSE);
  gtk_widget_set_visible (g_ws_area, TRUE);

  if (!osd_present (false))
    return;
  if (!gtk_widget_get_visible (g_window))
    gtk_widget_set_visible (g_window, TRUE);
  osd_present (true);
  sync_visual_opacity ();

  fade_to (1.0);
  arm_hide_timeout (kWorkspaceOsdHideTimeoutMs);
}

bool
osd_is_visible ()
{
  return g_window != nullptr && gtk_widget_get_visible (g_window) != FALSE &&
         g_mode != OsdMode::None && g_fade > 0.01;
}

OsdMode
osd_active_mode ()
{
  return osd_is_visible () ? g_mode : OsdMode::None;
}

void*
osd_hwnd ()
{
  return static_cast<void*> (g_hwnd);
}

}  // namespace winome
