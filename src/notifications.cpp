// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Asynchronous SMTC & Toast notification state plus GNOME top-center banner.

#include "notifications.h"

#include "app-index.h"
#include "easing.h"
#include "fonts.h"
#include "host-utils.h"
#include "i18n.h"
#include "monitor-manager.h"
#include "perf-metrics.h"
#include "shell-layer-manager.h"
#include "shell-touch-compat.h"
#include "st-engine.h"
#include "ui-scale.h"
#include "system-status.h"

#include <gtk/gtk.h>
#include <gdk/win32/gdkwin32.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

namespace winome {
namespace {

struct ListenerEntry {
  NotificationsChangedCallback cb;
  void* user_data;
};

struct NotifState {
  std::mutex mu;
  std::vector<ShellNotification> items;
  WinomeMediaInfo media;
  std::set<uint32_t> seen_winrt_ids;
  std::set<uint32_t> dismissed_winrt_ids;
  bool initial_hydration_done = false;
  uint64_t next_key = 1;
  uint64_t generation = 1;
  std::vector<ListenerEntry> listeners;
};

NotifState g_state;
std::atomic<bool> g_running{false};
std::atomic<bool> g_toast_allowed_last{false};
std::atomic<bool> g_media_active_last{false};
guint g_poll_timer_id = 0;
int g_poll_interval_sec = 2;

struct NotifWorker {
  std::mutex mu;
  std::condition_variable cv;
  std::thread thread;
  bool started = false;
  bool stop = false;
  bool poll_requested = false;
  bool clear_all_pending = false;
  std::vector<uint32_t> remove_ids;
  std::vector<WinomeMediaAction> media_actions;
};

NotifWorker g_worker;

constexpr int kBannerAnimMs = 200; // messageTray.js ANIMATION_TIME
constexpr int kBannerTimeoutMs = 4500;

GtkWidget* g_banner_window = nullptr;
GtkWidget* g_banner_scale_bin = nullptr;
GtkWidget* g_banner_slide_bin = nullptr;
GtkWidget* g_banner_wrap = nullptr;
GtkWidget* g_banner_app_label = nullptr;
GtkWidget* g_banner_title_label = nullptr;
GtkWidget* g_banner_body_label = nullptr;
GtkWidget* g_banner_icon_img = nullptr;
GtkWidget* g_banner_logo_pic = nullptr;
GtkWidget* g_banner_hero_pic = nullptr;
GtkWidget* g_banner_actions_box = nullptr;
ShellOverlayShowPipeline g_banner_show_pipeline;
constexpr const wchar_t* kBannerOrigProcProp = L"WINOME_BannerOrigProc";
RECT g_banner_mon_rect{};
RECT g_banner_want_rect{};
int g_banner_top_y = 0;
int g_banner_slide_dx_px = 0;

void apply_banner_slide_offset_local(double dx_local) {
  if (g_banner_window == nullptr)
    return;
  GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(g_banner_window));
  HWND hwnd = surf != nullptr
                  ? static_cast<HWND>(gdk_win32_surface_get_handle(surf))
                  : nullptr;
  const int gdk_scale =
      std::max(1, gtk_widget_get_scale_factor(g_banner_window));
  const double resid =
      g_banner_scale_bin != nullptr
          ? std::max(0.5, winome_ui_scale_bin_get_scale(g_banner_scale_bin))
          : 1.0;
  const int dx_px = static_cast<int>(std::lround(dx_local * resid * gdk_scale));
  if (dx_px == g_banner_slide_dx_px)
    return;
  g_banner_slide_dx_px = dx_px;
  if (hwnd == nullptr || !IsWindow(hwnd) ||
      g_banner_mon_rect.right <= g_banner_mon_rect.left) {
    return;
  }
  RECT r{};
  int cur_w = g_banner_want_rect.right - g_banner_want_rect.left;
  int cur_h = g_banner_want_rect.bottom - g_banner_want_rect.top;
  if (GetWindowRect(hwnd, &r) && r.right > r.left && r.bottom > r.top) {
    cur_w = r.right - r.left;
    cur_h = r.bottom - r.top;
  }
  if (cur_w <= 0)
    return;
  const int mon_w = g_banner_mon_rect.right - g_banner_mon_rect.left;
  const int x = g_banner_mon_rect.left + (mon_w - cur_w) / 2 + dx_px;
  g_banner_want_rect = RECT{x, g_banner_top_y, x + cur_w, g_banner_top_y + cur_h};
  SetWindowPos(hwnd, nullptr, x, g_banner_top_y, 0, 0,
               SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

LRESULT CALLBACK banner_subclass_wndproc(HWND hwnd, UINT msg, WPARAM wParam,
                                         LPARAM lParam) {
  auto orig = reinterpret_cast<WNDPROC>(GetPropW(hwnd, kBannerOrigProcProp));
  if (msg == WM_MOUSEACTIVATE)
    return MA_NOACTIVATE;
  if (msg == WM_WINDOWPOSCHANGING && lParam != 0) {
    auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
    wp->flags |= SWP_NOACTIVATE | SWP_NOOWNERZORDER;
    if ((wp->flags & SWP_HIDEWINDOW) == 0 &&
        g_banner_mon_rect.right > g_banner_mon_rect.left) {
      int cur_w = 0;
      if ((wp->flags & SWP_NOSIZE) == 0 && wp->cx > 0) {
        cur_w = wp->cx;
      } else {
        RECT r{};
        if (GetWindowRect(hwnd, &r) && r.right > r.left)
          cur_w = r.right - r.left;
        else
          cur_w = g_banner_want_rect.right - g_banner_want_rect.left;
      }
      if (cur_w > 0) {
        const int mon_w = g_banner_mon_rect.right - g_banner_mon_rect.left;
        wp->x = g_banner_mon_rect.left + (mon_w - cur_w) / 2 +
                g_banner_slide_dx_px;
        wp->y = g_banner_top_y;
        wp->flags &= ~SWP_NOMOVE;
      }
    }
  } else if (msg == WM_NCDESTROY) {
    RemovePropW(hwnd, kBannerOrigProcProp);
    if (orig != nullptr) {
      if (GetWindowLongPtrW(hwnd, GWLP_WNDPROC) ==
          reinterpret_cast<LONG_PTR>(banner_subclass_wndproc)) {
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
      }
      return CallWindowProcW(orig, hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
  }
  return orig != nullptr ? CallWindowProcW(orig, hwnd, msg, wParam, lParam)
                         : DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ensure_banner_subclass(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  if (GetPropW(hwnd, kBannerOrigProcProp) != nullptr)
    return;
  LONG_PTR prev = SetWindowLongPtrW(
      hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(banner_subclass_wndproc));
  if (prev != 0 &&
      prev != reinterpret_cast<LONG_PTR>(banner_subclass_wndproc)) {
    SetPropW(hwnd, kBannerOrigProcProp, reinterpret_cast<HANDLE>(prev));
  }
}

GdkTexture* load_safe_local_notif_texture(const std::string& path_utf8) {
  if (path_utf8.empty())
    return nullptr;
  // Verify regular local file and cap at 4 MiB so malformed assets never stall UI.
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  const int wn = MultiByteToWideChar(CP_UTF8, 0, path_utf8.c_str(),
                                     static_cast<int>(path_utf8.size()),
                                     nullptr, 0);
  if (wn <= 0)
    return nullptr;
  std::wstring wpath(static_cast<size_t>(wn), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, path_utf8.c_str(),
                      static_cast<int>(path_utf8.size()), &wpath[0], wn);
  if (!GetFileAttributesExW(wpath.c_str(), GetFileExInfoStandard, &fad))
    return nullptr;
  if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
    return nullptr;
  const uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
                         static_cast<uint64_t>(fad.nFileSizeLow);
  if (fsize == 0 || fsize > 4u * 1024u * 1024u)
    return nullptr;
  GError* err = nullptr;
  GdkTexture* tex = gdk_texture_new_from_filename(path_utf8.c_str(), &err);
  if (err != nullptr)
    g_error_free(err);
  return tex;
}
guint g_banner_hide_timer = 0;
uint64_t g_banner_current_key = 0;
uint64_t g_banner_anim_gen = 0;
bool g_banner_hovered = false;

void cancel_banner_hide_timer() {
  if (g_banner_hide_timer != 0) {
    g_source_remove(g_banner_hide_timer);
    g_banner_hide_timer = 0;
  }
}

void notify_listeners_main() {
  std::vector<ListenerEntry> snap;
  {
    std::lock_guard<std::mutex> lock(g_state.mu);
    snap = g_state.listeners;
  }
  for (const auto& entry : snap) {
    if (entry.cb != nullptr)
      entry.cb(entry.user_data);
  }
}

void dismiss_banner_immediately() {
  ++g_banner_anim_gen;
  cancel_banner_hide_timer();
  g_banner_hovered = false;
  g_banner_slide_dx_px = 0;
  g_banner_show_pipeline.cancel(true);
  if (g_banner_slide_bin != nullptr) {
    winome_touch_slide_bin_set_offset(g_banner_slide_bin, 0.0, 0.0);
    gtk_widget_set_opacity(g_banner_slide_bin, 1.0);
  }
  if (g_banner_window != nullptr)
    gtk_widget_set_visible(g_banner_window, FALSE);
  g_banner_current_key = 0;
}

gboolean on_banner_timeout(gpointer G_GNUC_UNUSED data) {
  g_banner_hide_timer = 0;
  if (g_banner_window == nullptr || g_banner_wrap == nullptr)
    return G_SOURCE_REMOVE;
  if (g_banner_hovered)
    return G_SOURCE_REMOVE;

  const uint64_t gen = ++g_banner_anim_gen;
  gtk_widget_set_sensitive(g_banner_wrap, FALSE);
  tween_opacity(g_banner_wrap, gtk_widget_get_opacity(g_banner_wrap), 0.0,
                kBannerAnimMs, Ease::ease_out_quad, [gen] {
                  if (gen != g_banner_anim_gen)
                    return;
                  g_banner_show_pipeline.cancel(true);
                  if (g_banner_window != nullptr)
                    gtk_widget_set_visible(g_banner_window, FALSE);
                  g_banner_current_key = 0;
                });
  return G_SOURCE_REMOVE;
}

void schedule_banner_hide() {
  cancel_banner_hide_timer();
  if (!g_banner_hovered)
    g_banner_hide_timer = g_timeout_add(kBannerTimeoutMs, on_banner_timeout,
                                        nullptr);
}

void on_banner_motion_enter(GtkEventControllerMotion* ctrl G_GNUC_UNUSED,
                            double x G_GNUC_UNUSED,
                            double y G_GNUC_UNUSED,
                            gpointer user_data G_GNUC_UNUSED) {
  g_banner_hovered = true;
  cancel_banner_hide_timer();
}

void on_banner_motion_leave(GtkEventControllerMotion* ctrl G_GNUC_UNUSED,
                            gpointer user_data G_GNUC_UNUSED) {
  g_banner_hovered = false;
  if (g_banner_window != nullptr && gtk_widget_get_visible(g_banner_window) &&
      g_banner_wrap != nullptr && gtk_widget_get_sensitive(g_banner_wrap) &&
      g_banner_current_key != 0) {
    schedule_banner_hide();
  }
}

void on_banner_close_clicked(GtkButton* btn G_GNUC_UNUSED,
                             gpointer user_data G_GNUC_UNUSED) {
  uint64_t key = g_banner_current_key;
  dismiss_banner_immediately();
  if (key != 0)
    notifications_dismiss(key);
}

void on_banner_action_clicked(GtkButton* btn, gpointer user_data G_GNUC_UNUSED) {
  const uint64_t key = g_banner_current_key;
  const int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "action-index"));
  dismiss_banner_immediately();
  if (key != 0)
    notifications_activate(key, idx);
}

int lookup_msg_length(const char* child1,
                      const char* child2,
                      const char* prop,
                      int fallback) {
  StEngine* e = StEngine::get();
  if (e == nullptr)
    return fallback;
  double v = 0.0;
  StEngine::Node root(*e, nullptr, "", "message", "");
  if (child1 == nullptr) {
    if (root.lookup_length(prop, &v) && v > 0.0)
      return static_cast<int>(v + 0.5);
    return fallback;
  }
  StEngine::Node n1(*e, &root, "", child1, "");
  if (child2 == nullptr) {
    if (n1.lookup_length(prop, &v) && v > 0.0)
      return static_cast<int>(v + 0.5);
    return fallback;
  }
  StEngine::Node n2(*e, &n1, "", child2, "");
  if (n2.lookup_length(prop, &v) && v > 0.0)
    return static_cast<int>(v + 0.5);
  return fallback;
}

int banner_header_spacing() {
  return lookup_msg_length("message-header", nullptr, "spacing", 6);
}

int banner_source_icon_size() {
  return lookup_msg_length("message-header", "message-source-icon", "icon-size",
                           16);
}

int banner_box_spacing() {
  return lookup_msg_length("message-box", nullptr, "spacing", 6);
}

int banner_content_spacing() {
  return lookup_msg_length("message-box", "message-content", "spacing", 4);
}

int banner_themed_icon_size() {
  return lookup_msg_length("message-box", "message-icon message-themed-icon",
                           "icon-size", 16);
}

int banner_min_width() {
  StEngine* e = StEngine::get();
  if (e == nullptr)
    return 360;
  StEngine::Node n(*e, nullptr, "", "notification-banner", "");
  double v = 0.0;
  if (n.lookup_length("width", &v) && v > 0.0)
    return static_cast<int>(v + 0.5);
  return 360;
}

bool compute_banner_rect(GtkWidget* window,
                         HWND hwnd,
                         HMONITOR mon,
                         RECT* out_rect) {
  if (window == nullptr || hwnd == nullptr || !IsWindow(hwnd))
    return false;

  LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  SetWindowLongPtrW(hwnd, GWL_EXSTYLE,
                    (ex | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE) &
                        ~WS_EX_APPWINDOW);
  harden_shell_overlay_hwnd(hwnd);
  ensure_banner_subclass(hwnd);

  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (mon == nullptr || !GetMonitorInfoW(mon, &mi)) {
    mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    GetMonitorInfoW(mon, &mi);
  }

  const int scale = std::max(gtk_widget_get_scale_factor(window), 1);
  const double resid =
      (g_banner_scale_bin != nullptr)
          ? winome_ui_scale_bin_sync_for_monitor(g_banner_scale_bin, mon)
          : 1.0;
  GtkWidget* measure_root =
      g_banner_scale_bin != nullptr ? g_banner_scale_bin : window;

  const int mon_logical_w =
      std::max(320, static_cast<int>((mi.rcMonitor.right - mi.rcMonitor.left) / scale));
  const int max_logical_w = std::max(320, mon_logical_w - 32);
  const int base_w = std::min(banner_min_width(),
                              std::max(280, static_cast<int>(max_logical_w / std::max(resid, 0.5))));
  if (g_banner_wrap != nullptr)
    gtk_widget_set_size_request(g_banner_wrap, base_w, -1);

  int min_w = 0, nat_w = base_w;
  int min_h = 0, nat_h = 72;
  gtk_widget_measure(measure_root, GTK_ORIENTATION_HORIZONTAL, -1,
                     &min_w, &nat_w, nullptr, nullptr);
  const int scaled_min_w =
      static_cast<int>(std::ceil(base_w * resid));
  // Use GTK's natural width (clamped to monitor bounds) so Win32 HWND sizing
  // matches our centered x calculation instead of growing rightward off-center.
  const int w = std::clamp(std::max(min_w, std::max(nat_w, scaled_min_w)),
                           scaled_min_w, max_logical_w);
  gtk_widget_measure(measure_root, GTK_ORIENTATION_VERTICAL, w,
                     &min_h, &nat_h, nullptr, nullptr);
  const int h = std::max(nat_h, static_cast<int>(std::ceil(64.0 * resid)));
  gtk_window_set_default_size(GTK_WINDOW(window), w, h);

  const int phys_w = w * scale;
  const int phys_h = h * scale;

  // Sit cleanly below this monitor's panel if one is visible; otherwise anchor
  // directly beneath the top edge of the active monitor.
  int top_y = mi.rcMonitor.top + 8 * scale;
  HWND panel_hwnd = monitor_manager_panel_for_monitor(mon);
  if (panel_hwnd == nullptr)
    panel_hwnd = FindWindowW(nullptr, L"WINOME Shell");
  if (panel_hwnd != nullptr && IsWindowVisible(panel_hwnd)) {
    RECT pr{};
    if (GetWindowRect(panel_hwnd, &pr) &&
        MonitorFromWindow(panel_hwnd, MONITOR_DEFAULTTONULL) == mon &&
        pr.bottom > mi.rcMonitor.top) {
      top_y = pr.bottom;
    }
  }

  const int x =
      mi.rcMonitor.left + (mi.rcMonitor.right - mi.rcMonitor.left - phys_w) / 2;
  g_banner_mon_rect = mi.rcMonitor;
  g_banner_top_y = top_y;
  g_banner_want_rect = RECT{x, top_y, x + phys_w, top_y + phys_h};
  if (out_rect != nullptr)
    *out_rect = g_banner_want_rect;
  return true;
}

void ensure_banner_window() {
  if (g_banner_window != nullptr)
    return;

  g_banner_window = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(g_banner_window), "WINOME Notification");
  gtk_widget_set_name(g_banner_window, "winomeToastWindow");
  gtk_window_set_decorated(GTK_WINDOW(g_banner_window), FALSE);
  gtk_window_set_resizable(GTK_WINDOW(g_banner_window), FALSE);
  gtk_widget_set_focusable(g_banner_window, FALSE);
  g_signal_connect(
      g_banner_window, "close-request",
      G_CALLBACK(+[](GtkWindow* w G_GNUC_UNUSED, gpointer ud G_GNUC_UNUSED) -> gboolean {
        return TRUE;
      }),
      nullptr);
  install_bundled_fonts(g_banner_window);
  enable_gtk_window_touch_compat(g_banner_window);

  g_banner_wrap = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
  gtk_widget_add_css_class(g_banner_wrap, "notification-banner");
  gtk_widget_add_css_class(g_banner_wrap, "message");

  GtkEventController* motion = gtk_event_controller_motion_new();
  g_signal_connect(motion, "enter", G_CALLBACK(on_banner_motion_enter), nullptr);
  g_signal_connect(motion, "leave", G_CALLBACK(on_banner_motion_leave), nullptr);
  gtk_widget_add_controller(g_banner_wrap, motion);

  attach_touch_safe_tap(
      g_banner_wrap,
      [](double /*x*/, double /*y*/) {
        const uint64_t key = g_banner_current_key;
        dismiss_banner_immediately();
        if (key != 0)
          notifications_activate(key, -1);
      },
      true);
  gtk_widget_set_cursor_from_name(g_banner_wrap, "pointer");

  GtkWidget* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, banner_header_spacing());
  gtk_widget_add_css_class(header, "message-header");

  GtkWidget* src_icon = gtk_image_new_from_icon_name("dialog-information-symbolic");
  gtk_image_set_pixel_size(GTK_IMAGE(src_icon), banner_source_icon_size());
  gtk_widget_add_css_class(src_icon, "message-source-icon");
  gtk_box_append(GTK_BOX(header), src_icon);

  GtkWidget* header_content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, banner_header_spacing());
  gtk_widget_add_css_class(header_content, "message-header-content");
  gtk_widget_set_hexpand(header_content, TRUE);

  g_banner_app_label = gtk_label_new("");
  gtk_widget_add_css_class(g_banner_app_label, "message-source-title");
  gtk_label_set_xalign(GTK_LABEL(g_banner_app_label), 0.0f);
  gtk_label_set_ellipsize(GTK_LABEL(g_banner_app_label), PANGO_ELLIPSIZE_END);
  gtk_box_append(GTK_BOX(header_content), g_banner_app_label);
  gtk_box_append(GTK_BOX(header), header_content);

  GtkWidget* close_btn = gtk_button_new();
  GtkWidget* close_icon = gtk_image_new_from_icon_name("window-close-symbolic");
  gtk_image_set_pixel_size(GTK_IMAGE(close_icon), 16);
  gtk_button_set_child(GTK_BUTTON(close_btn), close_icon);
  gtk_widget_add_css_class(close_btn, "message-close-button");
  gtk_widget_add_css_class(close_btn, "icon-button");
  gtk_widget_set_halign(close_btn, GTK_ALIGN_CENTER);
  gtk_widget_set_valign(close_btn, GTK_ALIGN_CENTER);
  gtk_widget_set_focus_on_click(close_btn, FALSE);
  g_signal_connect(close_btn, "clicked",
                   G_CALLBACK(on_banner_close_clicked), nullptr);
  gtk_box_append(GTK_BOX(header), close_btn);
  gtk_box_append(GTK_BOX(g_banner_wrap), header);

  GtkWidget* msg_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, banner_box_spacing());
  gtk_widget_add_css_class(msg_box, "message-box");

  GtkWidget* icon = gtk_image_new_from_icon_name("preferences-system-notifications-symbolic");
  g_banner_icon_img = icon;
  gtk_image_set_pixel_size(GTK_IMAGE(icon), banner_themed_icon_size());
  gtk_widget_add_css_class(icon, "message-icon");
  gtk_widget_add_css_class(icon, "message-themed-icon");
  gtk_box_append(GTK_BOX(msg_box), icon);

  g_banner_logo_pic = gtk_picture_new();
  gtk_picture_set_content_fit(GTK_PICTURE(g_banner_logo_pic), GTK_CONTENT_FIT_COVER);
  gtk_widget_set_size_request(g_banner_logo_pic, 40, 40);
  gtk_widget_set_valign(g_banner_logo_pic, GTK_ALIGN_START);
  gtk_widget_set_visible(g_banner_logo_pic, FALSE);
  gtk_box_append(GTK_BOX(msg_box), g_banner_logo_pic);

  GtkWidget* content = gtk_box_new(GTK_ORIENTATION_VERTICAL, banner_content_spacing());
  gtk_widget_add_css_class(content, "message-content");
  gtk_widget_set_hexpand(content, TRUE);

  g_banner_title_label = gtk_label_new("");
  gtk_widget_add_css_class(g_banner_title_label, "message-title");
  gtk_label_set_xalign(GTK_LABEL(g_banner_title_label), 0.0f);
  gtk_label_set_ellipsize(GTK_LABEL(g_banner_title_label), PANGO_ELLIPSIZE_END);
  gtk_label_set_max_width_chars(GTK_LABEL(g_banner_title_label), 38);
  gtk_box_append(GTK_BOX(content), g_banner_title_label);

  g_banner_body_label = gtk_label_new("");
  gtk_widget_add_css_class(g_banner_body_label, "message-body");
  gtk_label_set_xalign(GTK_LABEL(g_banner_body_label), 0.0f);
  gtk_label_set_wrap(GTK_LABEL(g_banner_body_label), TRUE);
  gtk_label_set_wrap_mode(GTK_LABEL(g_banner_body_label), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_lines(GTK_LABEL(g_banner_body_label), 3);
  gtk_label_set_ellipsize(GTK_LABEL(g_banner_body_label), PANGO_ELLIPSIZE_END);
  gtk_label_set_max_width_chars(GTK_LABEL(g_banner_body_label), 42);
  gtk_box_append(GTK_BOX(content), g_banner_body_label);

  g_banner_hero_pic = gtk_picture_new();
  gtk_picture_set_content_fit(GTK_PICTURE(g_banner_hero_pic), GTK_CONTENT_FIT_CONTAIN);
  gtk_widget_set_size_request(g_banner_hero_pic, -1, 110);
  gtk_widget_set_visible(g_banner_hero_pic, FALSE);
  gtk_box_append(GTK_BOX(content), g_banner_hero_pic);

  g_banner_actions_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_add_css_class(g_banner_actions_box, "notification-actions");
  gtk_widget_set_visible(g_banner_actions_box, FALSE);
  gtk_box_append(GTK_BOX(content), g_banner_actions_box);

  gtk_box_append(GTK_BOX(msg_box), content);
  gtk_box_append(GTK_BOX(g_banner_wrap), msg_box);

  g_banner_slide_bin = winome_touch_slide_bin_new(g_banner_wrap);
  attach_touch_swipe_dismiss(
      g_banner_slide_bin,
      []() {
        const uint64_t key = g_banner_current_key;
        dismiss_banner_immediately();
        if (key != 0)
          notifications_dismiss(key);
      },
      [](bool active) {
        g_banner_hovered = active;
        if (active)
          cancel_banner_hide_timer();
        else if (g_banner_window != nullptr &&
                 gtk_widget_get_visible(g_banner_window) &&
                 g_banner_current_key != 0)
          schedule_banner_hide();
      },
      [](double dx_local) { apply_banner_slide_offset_local(dx_local); });

  g_banner_scale_bin = winome_ui_scale_bin_new(g_banner_slide_bin);
  gtk_window_set_child(GTK_WINDOW(g_banner_window), g_banner_scale_bin);
}

void show_banner_main(const ShellNotification& notif) {
  if (!g_running.load())
    return;

  bool dnd = false;
  if (get_do_not_disturb(&dnd) && dnd)
    return;

  ensure_banner_window();
  g_banner_slide_dx_px = 0;
  if (g_banner_slide_bin != nullptr) {
    winome_touch_slide_bin_set_offset(g_banner_slide_bin, 0.0, 0.0);
    gtk_widget_set_opacity(g_banner_slide_bin, 1.0);
  }
  g_banner_current_key = notif.key;

  gtk_label_set_text(GTK_LABEL(g_banner_app_label),
                     notif.app_name.empty() ? "WINOME" : notif.app_name.c_str());
  gtk_label_set_text(GTK_LABEL(g_banner_title_label), notif.title.c_str());
  gtk_label_set_text(GTK_LABEL(g_banner_body_label), notif.body.c_str());
  gtk_widget_set_visible(g_banner_body_label, !notif.body.empty());

  if (g_banner_logo_pic != nullptr && g_banner_icon_img != nullptr) {
    GdkTexture* logo_tex = load_safe_local_notif_texture(notif.image_logo_path);
    if (logo_tex != nullptr) {
      gtk_picture_set_paintable(GTK_PICTURE(g_banner_logo_pic),
                                GDK_PAINTABLE(logo_tex));
      g_object_unref(logo_tex);
      gtk_widget_set_visible(g_banner_logo_pic, TRUE);
      gtk_widget_set_visible(g_banner_icon_img, FALSE);
    } else {
      gtk_picture_set_paintable(GTK_PICTURE(g_banner_logo_pic), nullptr);
      gtk_widget_set_visible(g_banner_logo_pic, FALSE);
      gtk_widget_set_visible(g_banner_icon_img, TRUE);
    }
  }
  if (g_banner_hero_pic != nullptr) {
    GdkTexture* hero_tex = load_safe_local_notif_texture(notif.image_hero_path);
    if (hero_tex != nullptr) {
      gtk_picture_set_paintable(GTK_PICTURE(g_banner_hero_pic),
                                GDK_PAINTABLE(hero_tex));
      g_object_unref(hero_tex);
      gtk_widget_set_visible(g_banner_hero_pic, TRUE);
    } else {
      gtk_picture_set_paintable(GTK_PICTURE(g_banner_hero_pic), nullptr);
      gtk_widget_set_visible(g_banner_hero_pic, FALSE);
    }
  }

  if (g_banner_actions_box != nullptr) {
    while (GtkWidget* ch = gtk_widget_get_first_child(g_banner_actions_box))
      gtk_box_remove(GTK_BOX(g_banner_actions_box), ch);
    for (size_t i = 0; i < notif.actions.size(); ++i) {
      GtkWidget* btn = gtk_button_new_with_label(notif.actions[i].label.c_str());
      gtk_widget_add_css_class(btn, "notification-button");
      gtk_widget_set_hexpand(btn, TRUE);
      gtk_widget_set_focus_on_click(btn, FALSE);
      g_object_set_data(G_OBJECT(btn), "action-index",
                        GINT_TO_POINTER(static_cast<int>(i)));
      g_signal_connect(btn, "clicked", G_CALLBACK(on_banner_action_clicked),
                       nullptr);
      gtk_box_append(GTK_BOX(g_banner_actions_box), btn);
    }
    gtk_widget_set_visible(g_banner_actions_box,
                           !notif.actions.empty() ? TRUE : FALSE);
  }

  cancel_banner_hide_timer();
  ++g_banner_anim_gen;

  gtk_widget_set_sensitive(g_banner_wrap, TRUE);
  HMONITOR mon = monitor_manager_active_monitor();
  if (mon == nullptr)
    mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);

  ShellOverlayShowConfig show_cfg{};
  show_cfg.band = ShellLayerBand::L2_TransientFeedback;
  show_cfg.sub_order = shell_layer_sub::kL2NotificationBanner;
  show_cfg.monitor = mon;
  show_cfg.activate_foreground = false;
  show_cfg.fade_widget = g_banner_wrap;
  show_cfg.fade_duration_ms = kBannerAnimMs;
  show_cfg.compute_rect = [mon](HWND hwnd, RECT* out_rc) {
    return compute_banner_rect(g_banner_window, hwnd, mon, out_rc);
  };
  g_banner_show_pipeline.begin_show(g_banner_window, show_cfg);
  schedule_banner_hide();
}

struct PollApplyData {
  WinomeMediaInfo media;
  std::vector<WinomeSystemNotification> sys_notifs;
  bool got_notifs = false;
  bool toast_allowed = false;
};

gboolean poll_tick_forwarder(gpointer data);

bool media_equals(const WinomeMediaInfo& a, const WinomeMediaInfo& b) {
  return a.active == b.active && a.playing == b.playing &&
         a.title == b.title && a.artist == b.artist &&
         a.album == b.album && a.app_id == b.app_id;
}

bool sys_notifs_equal(const std::vector<WinomeSystemNotification>& a,
                      const std::vector<WinomeSystemNotification>& b) {
  if (a.size() != b.size())
    return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].id != b[i].id || a[i].timestamp_unix != b[i].timestamp_unix ||
        a[i].app_name != b[i].app_name || a[i].app_id != b[i].app_id ||
        a[i].title != b[i].title || a[i].body != b[i].body ||
        a[i].launch_args != b[i].launch_args ||
        a[i].activation_type != b[i].activation_type ||
        a[i].url != b[i].url || a[i].actions.size() != b[i].actions.size()) {
      return false;
    }
  }
  return true;
}

gboolean apply_poll_on_main(gpointer user_data) {
  auto* data = static_cast<PollApplyData*>(user_data);
  if (!g_running.load())
    return G_SOURCE_REMOVE;
  if (perf_is_shell_animating()) {
    auto* deferred = new PollApplyData(std::move(*data));
    g_timeout_add_full(
        G_PRIORITY_LOW, 80, apply_poll_on_main, deferred,
        +[](gpointer ud) { delete static_cast<PollApplyData*>(ud); });
    return G_SOURCE_REMOVE;
  }

  bool changed = false;
  std::vector<ShellNotification> newly_arrived;

  {
    std::lock_guard<std::mutex> lock(g_state.mu);
    if (!media_equals(g_state.media, data->media)) {
      g_state.media = data->media;
      changed = true;
    }

    if (data->got_notifs) {
      std::vector<ShellNotification> rebuilt;
      // Preserve existing WINOME shell internal notifications.
      for (const auto& existing : g_state.items) {
        if (!existing.from_winrt)
          rebuilt.push_back(existing);
      }

      // Prune dismissed IDs that Windows has already removed so the set stays
      // bounded and future reused notification IDs are never suppressed.
      if (!g_state.dismissed_winrt_ids.empty()) {
        std::set<uint32_t> live_ids;
        for (const auto& sn : data->sys_notifs)
          live_ids.insert(sn.id);
        for (auto it = g_state.dismissed_winrt_ids.begin();
             it != g_state.dismissed_winrt_ids.end();) {
          if (live_ids.count(*it) == 0)
            it = g_state.dismissed_winrt_ids.erase(it);
          else
            ++it;
        }
      }

      for (const auto& sn : data->sys_notifs) {
        if (g_state.dismissed_winrt_ids.count(sn.id))
          continue;

        ShellNotification item;
        item.winrt_id = sn.id;
        item.from_winrt = true;
        item.timestamp_unix = sn.timestamp_unix;
        item.app_name = sn.app_name.empty() ? "Windows" : sn.app_name;
        item.app_id = sn.app_id;
        item.title = sn.title;
        item.body = sn.body;
        item.launch_args = sn.launch_args;
        item.activation_type = sn.activation_type;
        item.url = sn.url;
        item.image_logo_path = sn.image_logo_path;
        item.image_hero_path = sn.image_hero_path;
        item.input_id = sn.input_id;
        item.input_placeholder = sn.input_placeholder;
        item.actions = sn.actions;

        bool matched_existing = false;
        for (const auto& ex : g_state.items) {
          if (ex.from_winrt && ex.winrt_id == sn.id) {
            item.key = ex.key;
            matched_existing = true;
            break;
          }
        }
        if (!matched_existing)
          item.key = g_state.next_key++;

        rebuilt.push_back(item);
        if (g_state.seen_winrt_ids.insert(sn.id).second &&
            g_state.initial_hydration_done) {
          newly_arrived.push_back(item);
        }
      }
      g_state.initial_hydration_done = true;

      std::sort(rebuilt.begin(), rebuilt.end(),
                [](const ShellNotification& a, const ShellNotification& b) {
                  if (a.timestamp_unix != b.timestamp_unix)
                    return a.timestamp_unix > b.timestamp_unix;
                  return a.key > b.key;
                });
      if (rebuilt.size() > 50)
        rebuilt.resize(50);

      if (rebuilt.size() != g_state.items.size()) {
        changed = true;
      } else {
        for (size_t i = 0; i < rebuilt.size(); ++i) {
          if (rebuilt[i].key != g_state.items[i].key ||
              rebuilt[i].title != g_state.items[i].title ||
              rebuilt[i].body != g_state.items[i].body ||
              rebuilt[i].app_id != g_state.items[i].app_id ||
              rebuilt[i].launch_args != g_state.items[i].launch_args ||
              rebuilt[i].url != g_state.items[i].url ||
              rebuilt[i].actions.size() != g_state.items[i].actions.size()) {
            changed = true;
            break;
          }
        }
      }
      if (changed)
        g_state.items = std::move(rebuilt);
    }

    if (changed)
      ++g_state.generation;
  }

  if (changed)
    notify_listeners_main();
  if (!newly_arrived.empty())
    show_banner_main(newly_arrived.front());

  // Adapt background WinRT polling cadence: 2s when active media or OS toast
  // access is permitted, relaxing to 12s when idle & toast access is denied.
  g_toast_allowed_last.store(data->toast_allowed, std::memory_order_release);
  g_media_active_last.store(data->media.active, std::memory_order_release);
  const int want_sec = (data->toast_allowed || data->media.active) ? 2 : 12;
  if (g_poll_timer_id != 0 && want_sec != g_poll_interval_sec) {
    g_source_remove(g_poll_timer_id);
    g_poll_interval_sec = want_sec;
    g_poll_timer_id = g_timeout_add_seconds(static_cast<guint>(want_sec),
                                            poll_tick_forwarder, nullptr);
  }

  return G_SOURCE_REMOVE;
}

void notif_worker_main() {
  bool has_last_poll = false;
  WinomeMediaInfo last_media{};
  bool last_toast_allowed = false;
  bool last_got_notifs = false;
  std::vector<WinomeSystemNotification> last_notifs;

  for (;;) {
    bool do_poll = false;
    bool do_clear = false;
    std::vector<uint32_t> remove_ids;
    std::vector<WinomeMediaAction> media_actions;
    {
      std::unique_lock<std::mutex> lock(g_worker.mu);
      g_worker.cv.wait(lock, [] {
        return g_worker.stop || g_worker.poll_requested ||
               !g_worker.remove_ids.empty() || g_worker.clear_all_pending ||
               !g_worker.media_actions.empty();
      });
      if (g_worker.stop)
        break;
      do_poll = g_worker.poll_requested;
      g_worker.poll_requested = false;
      do_clear = g_worker.clear_all_pending;
      g_worker.clear_all_pending = false;
      remove_ids.swap(g_worker.remove_ids);
      media_actions.swap(g_worker.media_actions);
    }

    const bool had_removals = !remove_ids.empty() || do_clear;
    std::set<uint32_t> unique_ids(remove_ids.begin(), remove_ids.end());
    for (uint32_t id : unique_ids)
      winrt_remove_notification(id);
    if (do_clear)
      winrt_clear_notifications();
    if (had_removals) {
      Sleep(120);
      do_poll = true;
    }
    if (!media_actions.empty()) {
      for (WinomeMediaAction act : media_actions)
        winrt_media_control(act);
      Sleep(120);
      do_poll = true;
    }

    if (do_poll && g_running.load()) {
      auto* payload = new PollApplyData();
      winrt_get_media_info(&payload->media);
      bool allowed = false;
      payload->got_notifs =
          winrt_get_notifications(&payload->sys_notifs, &allowed);
      payload->toast_allowed = allowed;

      const bool unchanged =
          has_last_poll &&
          media_equals(last_media, payload->media) &&
          last_toast_allowed == payload->toast_allowed &&
          last_got_notifs == payload->got_notifs &&
          (!payload->got_notifs ||
           sys_notifs_equal(last_notifs, payload->sys_notifs));
      if (unchanged) {
        delete payload;
      } else {
        has_last_poll = true;
        last_media = payload->media;
        last_toast_allowed = payload->toast_allowed;
        last_got_notifs = payload->got_notifs;
        if (payload->got_notifs)
          last_notifs = payload->sys_notifs;
        else
          last_notifs.clear();
        g_idle_add_full(
            G_PRIORITY_DEFAULT_IDLE, apply_poll_on_main, payload,
            +[](gpointer ud) { delete static_cast<PollApplyData*>(ud); });
      }
    }
  }
}

void trigger_background_poll() {
  if (!g_running.load())
    return;
  std::lock_guard<std::mutex> lock(g_worker.mu);
  if (g_worker.stop)
    return;
  g_worker.poll_requested = true;
  g_worker.cv.notify_one();
}

gboolean poll_tick(gpointer G_GNUC_UNUSED data) {
  trigger_background_poll();
  return G_SOURCE_CONTINUE;
}

gboolean poll_tick_forwarder(gpointer data) {
  return poll_tick(data);
}

}  // namespace

void notifications_init() {
  if (g_running.exchange(true))
    return;
  {
    std::lock_guard<std::mutex> lock(g_worker.mu);
    if (!g_worker.started) {
      g_worker.stop = false;
      g_worker.poll_requested = true;
      g_worker.started = true;
      g_worker.thread = std::thread(notif_worker_main);
    }
  }
  g_worker.cv.notify_one();
  g_poll_interval_sec = 2;
  g_poll_timer_id = g_timeout_add_seconds(2, poll_tick, nullptr);
}

void notifications_shutdown() {
  if (!g_running.exchange(false))
    return;
  if (g_poll_timer_id != 0) {
    g_source_remove(g_poll_timer_id);
    g_poll_timer_id = 0;
  }
  std::thread to_join;
  {
    std::lock_guard<std::mutex> lock(g_worker.mu);
    if (g_worker.started) {
      g_worker.stop = true;
      g_worker.started = false;
      to_join = std::move(g_worker.thread);
    }
  }
  g_worker.cv.notify_all();
  if (to_join.joinable())
    to_join.join();

  dismiss_banner_immediately();
  if (g_banner_window != nullptr) {
    gtk_window_destroy(GTK_WINDOW(g_banner_window));
    g_banner_window = nullptr;
    g_banner_scale_bin = nullptr;
    g_banner_wrap = nullptr;
    g_banner_actions_box = nullptr;
  }
}

void notify_shell(const std::string& title,
                  const std::string& body,
                  const std::string& app_name) {
  ShellNotification item;
  {
    std::lock_guard<std::mutex> lock(g_state.mu);
    item.key = g_state.next_key++;
    item.from_winrt = false;
    item.timestamp_unix = static_cast<int64_t>(std::time(nullptr));
    item.app_name = app_name.empty() ? "WINOME" : app_name;
    item.title = title;
    item.body = body;
    item.url = extract_notification_url("", "", title, body);
    g_state.items.insert(g_state.items.begin(), item);
    if (g_state.items.size() > 50)
      g_state.items.resize(50);
    ++g_state.generation;
  }

  g_idle_add([](gpointer ud) -> gboolean {
    std::unique_ptr<ShellNotification> n(static_cast<ShellNotification*>(ud));
    notify_listeners_main();
    show_banner_main(*n);
    return G_SOURCE_REMOVE;
  }, new ShellNotification(item));
}

std::vector<ShellNotification> notifications_get_all() {
  std::lock_guard<std::mutex> lock(g_state.mu);
  return g_state.items;
}

WinomeMediaInfo notifications_get_media() {
  std::lock_guard<std::mutex> lock(g_state.mu);
  return g_state.media;
}

uint64_t notifications_generation() {
  std::lock_guard<std::mutex> lock(g_state.mu);
  return g_state.generation;
}

void notifications_activate(uint64_t key, int action_index) {
  notifications_activate_with_input(key, action_index, "", "");
}

void notifications_activate_with_input(uint64_t key,
                                       int action_index,
                                       const std::string& input_id,
                                       const std::string& input_value) {
  ShellNotification snap;
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(g_state.mu);
    for (const auto& item : g_state.items) {
      if (item.key == key) {
        snap = item;
        found = true;
        break;
      }
    }
  }
  if (!found)
    return;

  // Match GNOME Shell and Windows Action Center: activating a notification
  // dismisses it from the banner and notification list.
  notifications_dismiss(key);

  std::string args = snap.launch_args;
  std::string act_type = snap.activation_type;
  std::string fallback_url = snap.url;
  if (action_index >= 0 &&
      static_cast<size_t>(action_index) < snap.actions.size()) {
    const auto& act = snap.actions[static_cast<size_t>(action_index)];
    args = act.arguments;
    act_type = act.activation_type;
    fallback_url = extract_notification_url(args, act_type, "", "");
  }

  std::vector<WinomeNotificationInput> inputs;
  if (!input_id.empty())
    inputs.push_back(WinomeNotificationInput{input_id, input_value});

  std::thread([app_id = std::move(snap.app_id),
               app_name = std::move(snap.app_name),
               args = std::move(args),
               act_type = std::move(act_type),
               fallback_url = std::move(fallback_url),
               inputs = std::move(inputs)]() {
    if (winrt_activate_notification(app_id, app_name, args, act_type,
                                    fallback_url, inputs)) {
      return;
    }

    // Fallback for unpackaged Win32 apps whose AUMID or display name matches a
    // Start Menu / AppsFolder entry in AppIndex: focus an existing window or
    // launch the app shortcut.
    AppEntry entry;
    bool matched = !app_id.empty() && app_index_find_by_id(app_id, &entry);
    if (!matched && !app_name.empty()) {
      const std::string want = app_utf8_tolower(app_name);
      for (const auto& cand : app_index_get_all()) {
        if (cand.name_lower == want || cand.target_lower == want ||
            cand.target_lower == want + ".exe") {
          entry = cand;
          matched = true;
          break;
        }
      }
    }
    if (matched) {
      auto wins = app_index_running_windows_for_entry(entry);
      if (!wins.empty()) {
        app_index_activate_hwnd(wins.front().hwnd);
        return;
      }
      app_index_launch(entry, false);
    }
  }).detach();
}

void notifications_dismiss(uint64_t key) {
  uint32_t winrt_id = 0;
  bool remove_winrt = false;
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(g_state.mu);
    for (auto it = g_state.items.begin(); it != g_state.items.end(); ++it) {
      if (it->key == key) {
        found = true;
        if (it->from_winrt) {
          remove_winrt = true;
          winrt_id = it->winrt_id;
          g_state.dismissed_winrt_ids.insert(winrt_id);
        }
        g_state.items.erase(it);
        ++g_state.generation;
        break;
      }
    }
  }
  if (found) {
    if (g_banner_current_key == key)
      dismiss_banner_immediately();
    notify_listeners_main();
  }
  if (remove_winrt) {
    std::lock_guard<std::mutex> lock(g_worker.mu);
    if (!g_worker.stop) {
      g_worker.remove_ids.push_back(winrt_id);
      g_worker.cv.notify_one();
    }
  }
}

void notifications_dismiss_group(const std::string& group_key) {
  // Copy by value up front: callers may own @group_key on a GTK widget that
  // notify_listeners_main() destroys synchronously.
  const std::string target_group = group_key;
  if (target_group.empty())
    return;

  bool removed_any = false;
  bool removed_banner = false;
  std::vector<uint32_t> ids_to_remove;
  {
    std::lock_guard<std::mutex> lock(g_state.mu);
    auto it = g_state.items.begin();
    while (it != g_state.items.end()) {
      const std::string gk =
          !it->app_id.empty() ? it->app_id : it->app_name;
      if (gk == target_group) {
        if (it->key == g_banner_current_key)
          removed_banner = true;
        if (it->from_winrt) {
          g_state.dismissed_winrt_ids.insert(it->winrt_id);
          ids_to_remove.push_back(it->winrt_id);
        }
        it = g_state.items.erase(it);
        removed_any = true;
      } else {
        ++it;
      }
    }
    if (removed_any)
      ++g_state.generation;
  }

  if (removed_any) {
    if (removed_banner)
      dismiss_banner_immediately();
    notify_listeners_main();
  }
  if (!ids_to_remove.empty()) {
    std::lock_guard<std::mutex> lock(g_worker.mu);
    if (!g_worker.stop) {
      for (uint32_t id : ids_to_remove)
        g_worker.remove_ids.push_back(id);
      g_worker.cv.notify_one();
    }
  }
}

void notifications_clear_all() {
  bool had_any = false;
  std::vector<uint32_t> ids_to_remove;
  {
    std::lock_guard<std::mutex> lock(g_state.mu);
    for (const auto& item : g_state.items) {
      if (item.from_winrt) {
        g_state.dismissed_winrt_ids.insert(item.winrt_id);
        ids_to_remove.push_back(item.winrt_id);
      }
    }
    had_any = !g_state.items.empty();
    g_state.items.clear();
    if (had_any)
      ++g_state.generation;
  }
  if (had_any) {
    dismiss_banner_immediately();
    notify_listeners_main();
  }
  {
    std::lock_guard<std::mutex> lock(g_worker.mu);
    if (!g_worker.stop) {
      for (uint32_t id : ids_to_remove)
        g_worker.remove_ids.push_back(id);
      g_worker.clear_all_pending = true;
      g_worker.cv.notify_one();
    }
  }
}

void notifications_media_action(WinomeMediaAction action) {
  std::lock_guard<std::mutex> lock(g_worker.mu);
  if (!g_worker.stop) {
    g_worker.media_actions.push_back(action);
    g_worker.cv.notify_one();
  }
}

void notifications_notify_dnd_changed() {
  bool dnd = false;
  if (get_do_not_disturb(&dnd) && dnd)
    dismiss_banner_immediately();
  notify_listeners_main();
}

void notifications_request_sync_async() {
  trigger_background_poll();
}

void notifications_add_listener(NotificationsChangedCallback cb, void* user_data) {
  if (cb == nullptr)
    return;
  std::lock_guard<std::mutex> lock(g_state.mu);
  g_state.listeners.push_back({cb, user_data});
}

void notifications_remove_listener(NotificationsChangedCallback cb, void* user_data) {
  std::lock_guard<std::mutex> lock(g_state.mu);
  g_state.listeners.erase(
      std::remove_if(g_state.listeners.begin(), g_state.listeners.end(),
                     [&](const ListenerEntry& e) {
                       return e.cb == cb && e.user_data == user_data;
                     }),
      g_state.listeners.end());
}

std::string format_notification_age(int64_t timestamp_unix,
                                    int64_t now_unix,
                                    bool zh) {
  if (timestamp_unix <= 0 || now_unix < timestamp_unix)
    return zh ? "刚刚" : "Just now";
  int64_t diff = now_unix - timestamp_unix;
  char buf[32];
  if (diff < 60)
    return zh ? "刚刚" : "Just now";
  if (diff < 3600) {
    std::snprintf(buf, sizeof(buf), zh ? "%lld 分钟前" : "%lldm",
                  static_cast<long long>(diff / 60));
    return buf;
  }
  if (diff < 86400) {
    std::snprintf(buf, sizeof(buf), zh ? "%lld 小时前" : "%lldh",
                  static_cast<long long>(diff / 3600));
    return buf;
  }
  std::snprintf(buf, sizeof(buf), zh ? "%lld 天前" : "%lldd",
                static_cast<long long>(diff / 86400));
  return buf;
}

int extract_title_unread_count(const std::string& title) {
  size_t i = 0;
  while (i < title.size() && std::isspace(static_cast<unsigned char>(title[i])))
    ++i;
  if (i >= title.size())
    return 0;
  const char open = title[i];
  char close = 0;
  if (open == '(')
    close = ')';
  else if (open == '[')
    close = ']';
  else
    return 0;

  ++i;
  size_t start = i;
  while (i < title.size() && std::isdigit(static_cast<unsigned char>(title[i])))
    ++i;
  if (i == start || i - start > 3)
    return 0;  // reject empty or 4-digit years like "(2026)"
  const int val = std::atoi(title.substr(start, i - start).c_str());
  if (val <= 0)
    return 0;
  if (i < title.size() && title[i] == '+')
    ++i;
  if (i >= title.size() || title[i] != close)
    return 0;
  // Require end-of-string or separator after closing bracket so "(1)foo" isn't
  // misread unless separated.
  if (i + 1 < title.size() &&
      !std::isspace(static_cast<unsigned char>(title[i + 1])) &&
      title[i + 1] != '-' && title[i + 1] != ':') {
    return 0;
  }
  return std::min(val, 999);
}

int notifications_unread_count_for_app(const std::string& app_id,
                                       const std::string& app_name) {
  auto to_low = [](const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s)
      out.push_back(static_cast<char>(std::tolower(ch)));
    return out;
  };
  const std::string id_low = to_low(app_id);
  const std::string name_low = to_low(app_name);
  if (id_low.empty() && name_low.empty())
    return 0;

  std::lock_guard<std::mutex> lock(g_state.mu);
  int count = 0;
  for (const auto& item : g_state.items) {
    const std::string n_id = to_low(item.app_id);
    const std::string n_name = to_low(item.app_name);
    bool match = false;
    if (!id_low.empty() && !n_id.empty()) {
      if (id_low == n_id || id_low.find(n_id) != std::string::npos ||
          n_id.find(id_low) != std::string::npos) {
        match = true;
      }
    }
    if (!match && !name_low.empty() && !n_name.empty()) {
      if (name_low == n_name)
        match = true;
    }
    if (match)
      ++count;
  }
  return count;
}

}  // namespace winome
