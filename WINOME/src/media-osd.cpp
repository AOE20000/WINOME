// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Port of gnome-shell js/ui/osdWindow.js + js/ui/barLevel.js +
// data/theme/gnome-shell-sass/widgets/_osd.scss.
//
// Upstream styling:
//   .osd-window { @extend %osd_panel; @extend %heading;
//     spacing: $base_padding * 2 (12px);
//     padding: $base_padding * 2 $base_padding * 3 (12px 18px);
//     & > * { spacing: $base_margin * 2 (8px); }
//     margin-bottom: 4em (~60px);
//     StIcon { icon-size: $large_icon_size (32px); }
//     .level { min-width: 160px; -barlevel-height: 6px;
//              -barlevel-background-color: transparentize($osd_fg_color, 0.9);
//              -barlevel-active-background-color: $osd_fg_color;
//              margin-right: $base_padding (6px); } }

#include "media-osd.h"
#include "fonts.h"
#include "monitor-manager.h"
#include "st-engine.h"
#include "virtual-desktop.h"
#include "workspace-manager.h"
#include "ws-osd.h"

#include <gtk/gtk.h>
#include <gdk/win32/gdkwin32.h>

#include <windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>

namespace winome {

namespace {

// Fallback defaults matching compiled gnome-shell-dark.css (_osd.scss).
constexpr double kPaddingY = 12.0;      // $base_padding * 2
constexpr double kPaddingX = 18.0;      // $base_padding * 3
constexpr double kSpacing = 12.0;       // $base_padding * 2
constexpr double kVBoxSpacing = 8.0;    // $base_margin * 2
constexpr double kIconSize = 32.0;      // $large_icon_size
constexpr double kBarMinWidth = 160.0;  // .osd-window .level min-width
constexpr double kBarHeight = 6.0;      // $osd_levelbar_height
constexpr double kRightMargin = 6.0;    // $base_padding
constexpr double kMarginBottom = 60.0;  // 4em @ 11pt
constexpr double kShadowPad = 8.0;      // transparent gutter for elevation shadow

constexpr double kOsdBgR = 0x2e / 255.0;
constexpr double kOsdBgG = 0x2e / 255.0;
constexpr double kOsdBgB = 0x33 / 255.0;

struct MediaOsdMetrics {
  double padding_x = kPaddingX;
  double padding_y = kPaddingY;
  double spacing = kSpacing;
  double icon_size = kIconSize;
  double bar_min_width = kBarMinWidth;
  double bar_height = kBarHeight;
  double right_margin = kRightMargin;
  double margin_bottom = kMarginBottom;
  double bg_r = kOsdBgR;
  double bg_g = kOsdBgG;
  double bg_b = kOsdBgB;
  double track_r = 1.0;
  double track_g = 1.0;
  double track_b = 1.0;
  double track_a = 0.12;
  double fill_r = 1.0;
  double fill_g = 1.0;
  double fill_b = 1.0;
  double fill_a = 1.0;
  bool resolved = false;
};

MediaOsdMetrics g_metrics;

const MediaOsdMetrics&
media_osd_metrics ()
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

  return g_metrics;
}

GtkWidget* g_window = nullptr;
GtkWidget* g_bg_area = nullptr;
GtkWidget* g_content_box = nullptr;
GtkWidget* g_icon_image = nullptr;
GtkWidget* g_vbox = nullptr;
GtkWidget* g_label = nullptr;
GtkWidget* g_bar_area = nullptr;
HWND g_hwnd = nullptr;

std::string g_cur_icon;
std::string g_cur_label;
bool g_show_level = true;
double g_level_cur = 0.0;
double g_level_from = 0.0;
double g_level_to = 0.0;
double g_level_max = 1.0;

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

HMONITOR g_osd_monitor = nullptr;
RECT g_want_rect = {0, 0, 0, 0};
int g_last_w = -1;
int g_last_h = -1;
bool g_css_loaded = false;

constexpr wchar_t kMediaOsdOrigProcProp[] = L"WINOME_MediaOsdOrigProc";

void
ensure_media_osd_css ()
{
  if (g_css_loaded)
    return;
  g_css_loaded = true;

  static const char* kCss = R"(
#winomeMediaOsdWindow {
  background-color: transparent;
  background-image: none;
  box-shadow: none;
  color: #ffffff;
}
#winomeMediaOsdWindow image,
#winomeMediaOsdWindow label {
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
  const double r = std::min (w, h) * 0.5;
  cairo_new_sub_path (cr);
  cairo_arc (cr, x + w - r, y + r, r, -G_PI_2, G_PI_2);
  cairo_arc (cr, x + r, y + r, r, G_PI_2, 3.0 * G_PI_2);
  cairo_close_path (cr);
}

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

  if (g_fade <= 0.001 || width <= 0 || height <= 0)
    return;

  const MediaOsdMetrics& m = media_osd_metrics ();
  const double x = kShadowPad;
  const double y = kShadowPad;
  const double w = static_cast<double> (width) - 2.0 * kShadowPad;
  const double h = static_cast<double> (height) - 2.0 * kShadowPad;
  if (w <= 4.0 || h <= 4.0)
    return;

  // Soft 3-layer elevation shadow matching ws-osd.cpp / GNOME Shell %osd_panel.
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

  // %osd_panel fill (#2e2e33) + subtle 1px inner border.
  draw_capsule_path (cr, x, y, w, h);
  cairo_set_source_rgba (cr, m.bg_r, m.bg_g, m.bg_b, 0.96 * g_fade);
  cairo_fill (cr);

  draw_capsule_path (cr, x + 0.5, y + 0.5, w - 1.0, h - 1.0);
  cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.08 * g_fade);
  cairo_set_line_width (cr, 1.0);
  cairo_stroke (cr);
}

// Port of gnome-shell js/ui/barLevel.js vfunc_repaint().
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

  if (width <= 0 || height <= 0 || g_fade <= 0.001)
    return;

  const MediaOsdMetrics& m = media_osd_metrics ();
  const double bar_h = std::min (m.bar_height, static_cast<double> (height));
  const double bar_y = (static_cast<double> (height) - bar_h) * 0.5;
  const double w = static_cast<double> (width);
  const double r = std::min (bar_h * 0.5, w * 0.5);

  // Full background trough pill.
  draw_capsule_path (cr, 0.0, bar_y, w, bar_h);
  cairo_set_source_rgba (cr, m.track_r, m.track_g, m.track_b, m.track_a);
  cairo_fill (cr);

  // Active level fill pill (matches barLevel.js arcs + overdrive handling).
  const double end_x =
      osd_bar_fill_end_x (w, bar_h, g_level_cur, g_level_max);
  if (end_x > 0.0) {
    const double fill_w = std::clamp (end_x + r, 2.0 * r, w);
    draw_capsule_path (cr, 0.0, bar_y, fill_w, bar_h);
    cairo_set_source_rgba (cr, m.fill_r, m.fill_g, m.fill_b, m.fill_a);
    cairo_fill (cr);
  }
}

void
sync_visual_opacity ()
{
  if (g_content_box != nullptr)
    gtk_widget_set_opacity (g_content_box, g_fade);
  if (g_bg_area != nullptr)
    gtk_widget_queue_draw (g_bg_area);
  if (g_bar_area != nullptr)
    gtk_widget_queue_draw (g_bar_area);
}

gboolean
on_fade_tick (GtkWidget* widget, GdkFrameClock* clock, gpointer user_data)
{
  (void)widget;
  (void)user_data;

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
    if (g_fade_to <= 0.0 && g_window != nullptr)
      gtk_widget_set_visible (g_window, FALSE);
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
    if (target <= 0.0)
      gtk_widget_set_visible (g_window, FALSE);
    return;
  }

  g_fade_from = g_fade;
  g_fade_to = target;
  g_fade_duration_ms = static_cast<guint> (
      std::max (16, static_cast<int> (kMediaOsdFadeTimeMs * dist + 0.5)));
  GdkFrameClock* clock = gtk_widget_get_frame_clock (g_window);
  g_fade_start_us = clock != nullptr ? gdk_frame_clock_get_frame_time (clock)
                                     : g_get_monotonic_time ();
  g_fade_tick =
      gtk_widget_add_tick_callback (g_window, on_fade_tick, nullptr, nullptr);
}

gboolean
on_level_tick (GtkWidget* widget, GdkFrameClock* clock, gpointer user_data)
{
  (void)widget;
  (void)user_data;

  const gint64 now = clock != nullptr ? gdk_frame_clock_get_frame_time (clock)
                                      : g_get_monotonic_time ();
  const double elapsed_ms = static_cast<double> (now - g_level_start_us) / 1000.0;
  double t = elapsed_ms / static_cast<double> (kMediaOsdLevelAnimTimeMs);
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
  if (!animate || g_window == nullptr || std::fabs (clamped - g_level_cur) < 0.002) {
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

LRESULT CALLBACK
media_osd_subclass_wndproc (HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  WNDPROC orig = reinterpret_cast<WNDPROC> (
      GetPropW (hwnd, kMediaOsdOrigProcProp));
  if (msg == WM_MOUSEACTIVATE)
    return MA_NOACTIVATE;
  if (msg == WM_WINDOWPOSCHANGING && lParam != 0) {
    auto* wp = reinterpret_cast<WINDOWPOS*> (lParam);
    const int want_w = g_want_rect.right - g_want_rect.left;
    const int want_h = g_want_rect.bottom - g_want_rect.top;
    if (want_w > 0 && want_h > 0) {
      wp->x = g_want_rect.left;
      wp->y = g_want_rect.top;
      wp->cx = want_w;
      wp->cy = want_h;
      wp->hwndInsertAfter = HWND_TOPMOST;
      wp->flags &= ~(SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
      wp->flags |= SWP_NOACTIVATE;
    }
  } else if (msg == WM_NCDESTROY) {
    RemovePropW (hwnd, kMediaOsdOrigProcProp);
    if (orig != nullptr) {
      if (GetWindowLongPtrW (hwnd, GWLP_WNDPROC) ==
          reinterpret_cast<LONG_PTR> (media_osd_subclass_wndproc)) {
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
  if (GetPropW (hwnd, kMediaOsdOrigProcProp) != nullptr)
    return;
  WNDPROC cur = reinterpret_cast<WNDPROC> (
      GetWindowLongPtrW (hwnd, GWLP_WNDPROC));
  if (cur != nullptr && cur != media_osd_subclass_wndproc) {
    SetPropW (hwnd, kMediaOsdOrigProcProp, reinterpret_cast<HANDLE> (cur));
    SetWindowLongPtrW (hwnd, GWLP_WNDPROC,
                       reinterpret_cast<LONG_PTR> (media_osd_subclass_wndproc));
  }
}

void
unsubclass_osd_hwnd (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  WNDPROC orig = reinterpret_cast<WNDPROC> (
      GetPropW (hwnd, kMediaOsdOrigProcProp));
  WNDPROC cur = reinterpret_cast<WNDPROC> (
      GetWindowLongPtrW (hwnd, GWLP_WNDPROC));
  if (orig != nullptr && cur == media_osd_subclass_wndproc)
    SetWindowLongPtrW (hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR> (orig));
  RemovePropW (hwnd, kMediaOsdOrigProcProp);
}

void
osd_present (bool ensure_visible = true)
{
  if (g_window == nullptr || g_content_box == nullptr)
    return;

  const MediaOsdMetrics& m = media_osd_metrics ();
  int nat_w = 0;
  int nat_h = 0;
  gtk_widget_measure (g_content_box, GTK_ORIENTATION_HORIZONTAL, -1,
                      nullptr, &nat_w, nullptr, nullptr);
  gtk_widget_measure (g_content_box, GTK_ORIENTATION_VERTICAL, nat_w,
                      nullptr, &nat_h, nullptr, nullptr);

  const int min_h = static_cast<int> (
      std::ceil (2.0 * (m.padding_y + kShadowPad) + m.icon_size));
  const int w = std::max (nat_w, static_cast<int> (
      std::ceil (2.0 * (m.padding_x + kShadowPad) + m.icon_size)));
  const int h = std::max (nat_h, min_h);

  if (w != g_last_w || h != g_last_h) {
    gtk_widget_set_size_request (g_bg_area, w, h);
    gtk_window_set_default_size (GTK_WINDOW (g_window), w, h);
    gtk_widget_queue_resize (g_window);
    g_last_w = w;
    g_last_h = h;
  }

  if (!gtk_widget_get_realized (g_window))
    gtk_widget_realize (g_window);
  if (g_hwnd == nullptr || !IsWindow (g_hwnd))
    return;

  HMONITOR mon = g_osd_monitor != nullptr
                     ? g_osd_monitor
                     : monitor_manager_active_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  if (mon == nullptr || !GetMonitorInfoW (mon, &mi))
    return;

  const int scale = std::max (1, gtk_widget_get_scale_factor (g_window));
  const RECT want = compute_ws_osd_hwnd_rect (
      mi.rcMonitor, w, h, m.margin_bottom, kShadowPad, scale);
  g_want_rect = want;

  vd::pin_window_async (g_hwnd);
  DWORD cloaked = 0;
  DwmGetWindowAttribute (g_hwnd, DWMWA_CLOAKED, &cloaked, sizeof (cloaked));
  if ((cloaked & 0x2u /* DWM_CLOAKED_SHELL */) != 0) {
    int target_vd = 0;
    if (ws::effective_mode () != ws::MultiMonitorWorkspaceMode::Independent) {
      const auto snap = vd::cached_snapshot ();
      target_vd = snap.valid ? snap.active_index : vd::current_index ();
    }
    if (target_vd >= 0) {
      vd::move_window_to_desktop (g_hwnd, target_vd);
      vd::pin_window_async (g_hwnd);
    }
  }

  RECT cur_rect{};
  const bool has_cur = GetWindowRect (g_hwnd, &cur_rect) != FALSE;
  const bool need_show = ensure_visible && !IsWindowVisible (g_hwnd);
  if (!has_cur || !EqualRect (&cur_rect, &want) || need_show) {
    UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER;
    if (ensure_visible)
      flags |= SWP_SHOWWINDOW;
    SetWindowPos (g_hwnd, HWND_TOPMOST, want.left, want.top,
                  want.right - want.left, want.bottom - want.top, flags);
  }
}

gboolean
on_hide_timeout (gpointer user_data G_GNUC_UNUSED)
{
  g_hide_timeout = 0;
  fade_to (0.0);
  return G_SOURCE_REMOVE;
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
  ensure_osd_subclass (g_hwnd);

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
  if (g_window != nullptr && gtk_widget_get_visible (g_window))
    osd_present (true);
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

struct AsyncOsdPayload {
  bool is_volume = true;
  double level = 0.0;
  bool muted = false;
};

}  // namespace

void
media_osd_init ()
{
  if (g_window != nullptr)
    return;

  ensure_media_osd_css ();
  const MediaOsdMetrics& m = media_osd_metrics ();

  g_window = gtk_window_new ();
  gtk_window_set_title (GTK_WINDOW (g_window), "WINOME Media OSD");
  gtk_widget_set_name (g_window, "winomeMediaOsdWindow");
  gtk_window_set_decorated (GTK_WINDOW (g_window), FALSE);
  gtk_window_set_resizable (GTK_WINDOW (g_window), FALSE);
  gtk_widget_set_focusable (g_window, FALSE);
  install_bundled_fonts (g_window);

  g_signal_connect (g_window, "realize", G_CALLBACK (on_osd_realize), nullptr);
  g_signal_connect (g_window, "map", G_CALLBACK (on_osd_map), nullptr);

  GtkWidget* overlay = gtk_overlay_new ();

  g_bg_area = gtk_drawing_area_new ();
  gtk_drawing_area_set_draw_func (GTK_DRAWING_AREA (g_bg_area),
                                  draw_osd_backdrop, nullptr, nullptr);
  gtk_overlay_set_child (GTK_OVERLAY (overlay), g_bg_area);

  g_content_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL,
                               static_cast<int> (m.spacing + 0.5));
  gtk_widget_set_halign (g_content_box, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (g_content_box, GTK_ALIGN_CENTER);
  const int pad_x = static_cast<int> (m.padding_x + kShadowPad + 0.5);
  const int pad_y = static_cast<int> (m.padding_y + kShadowPad + 0.5);
  gtk_widget_set_margin_start (g_content_box, pad_x);
  gtk_widget_set_margin_end (g_content_box, pad_x);
  gtk_widget_set_margin_top (g_content_box, pad_y);
  gtk_widget_set_margin_bottom (g_content_box, pad_y);
  gtk_widget_set_opacity (g_content_box, 0.0);

  g_icon_image = gtk_image_new_from_icon_name ("audio-volume-high-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (g_icon_image),
                            static_cast<int> (m.icon_size + 0.5));
  gtk_widget_set_valign (g_icon_image, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (g_content_box), g_icon_image);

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

  gtk_box_append (GTK_BOX (g_content_box), g_vbox);
  gtk_overlay_add_overlay (GTK_OVERLAY (overlay), g_content_box);

  gtk_window_set_child (GTK_WINDOW (g_window), overlay);
}

void
media_osd_shutdown ()
{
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
    g_content_box = nullptr;
    g_icon_image = nullptr;
    g_vbox = nullptr;
    g_label = nullptr;
    g_bar_area = nullptr;
    g_hwnd = nullptr;
  }
  g_osd_monitor = nullptr;
  g_want_rect = RECT{0, 0, 0, 0};
  g_last_w = -1;
  g_last_h = -1;
  g_fade = 0.0;
}

void
media_osd_hide ()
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
  if (g_window != nullptr && gtk_widget_get_visible (g_window))
    gtk_widget_set_visible (g_window, FALSE);
}

void
media_osd_show (const char* icon_name,
                const char* label,
                double level,
                double max_level)
{
  if (g_window == nullptr)
    return;

  // Mutual exclusion with workspace-switch OSD so capsules never overlap.
  ws_osd_hide ();

  const bool already_visible =
      gtk_widget_get_visible (g_window) != FALSE && g_fade > 0.15;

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
    animate_level_to (level, already_visible);

  g_osd_monitor = monitor_manager_active_monitor ();
  osd_present (false);
  if (!gtk_widget_get_visible (g_window))
    gtk_widget_set_visible (g_window, TRUE);
  osd_present (true);

  fade_to (1.0);

  if (g_hide_timeout != 0)
    g_source_remove (g_hide_timeout);
  g_hide_timeout =
      g_timeout_add (kMediaOsdHideTimeoutMs, on_hide_timeout, nullptr);
}

void
media_osd_show_volume (double level, bool muted)
{
  const char* icon = osd_volume_icon_name (level, muted);
  const double bar_val = osd_effective_volume_level (level, muted, 1.0);
  media_osd_show (icon, nullptr, bar_val, 1.0);
}

void
media_osd_show_brightness (double level)
{
  media_osd_show ("display-brightness-symbolic", nullptr,
                  std::clamp (level, 0.0, 1.0), 1.0);
}

void
media_osd_show_volume_async (double level, bool muted)
{
  auto* p = new AsyncOsdPayload{true, level, muted};
  g_idle_add_full (
      G_PRIORITY_HIGH_IDLE,
      +[] (gpointer ud) -> gboolean {
        std::unique_ptr<AsyncOsdPayload> payload (
            static_cast<AsyncOsdPayload*> (ud));
        media_osd_show_volume (payload->level, payload->muted);
        return G_SOURCE_REMOVE;
      },
      p, nullptr);
}

void
media_osd_show_brightness_async (double level)
{
  auto* p = new AsyncOsdPayload{false, level, false};
  g_idle_add_full (
      G_PRIORITY_HIGH_IDLE,
      +[] (gpointer ud) -> gboolean {
        std::unique_ptr<AsyncOsdPayload> payload (
            static_cast<AsyncOsdPayload*> (ud));
        media_osd_show_brightness (payload->level);
        return G_SOURCE_REMOVE;
      },
      p, nullptr);
}

bool
media_osd_is_visible ()
{
  return g_window != nullptr && gtk_widget_get_visible (g_window) != FALSE &&
         g_fade > 0.01;
}

}  // namespace winome
