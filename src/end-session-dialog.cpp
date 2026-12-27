// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Faithful port of gnome-shell js/ui/endSessionDialog.js + modalDialog.js +
// dialog.js + lightbox.js: fullscreen radial-vignette modal lightbox hosting
// the centered GNOME End Session card (title + 60s countdown + equal neutral
// Cancel / Confirm buttons, Escape to cancel, Alt->Boot Options on Restart).

#include "end-session-dialog.h"

#include "easing.h"
#include "fonts.h"
#include "host-utils.h"
#include "i18n.h"
#include "monitor-manager.h"
#include "shell-layer-manager.h"
#include "ui-scale.h"

#include <gtk/gtk.h>
#include <gdk/win32/gdkwin32.h>
#include <shellapi.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace winome {
namespace {

constexpr int kDefaultCountdownSeconds = 60;
constexpr int kCountdownStepInterval = 10;
constexpr int kModalFadeMs = 100;         // modalDialog.js OPEN_AND_CLOSE_TIME
constexpr int kConfirmFadeOutMs = 220;    // smooth card fade before action

struct EndSessionState {
  GtkWidget* window = nullptr;               // active-monitor fullscreen lightbox
  GtkWidget* dialog_card = nullptr;          // .modal-dialog.end-session-dialog
  GtkWidget* button_box = nullptr;           // .modal-dialog-button-box
  GtkWidget* title_label = nullptr;          // .message-dialog-title
  GtkWidget* desc_label = nullptr;           // .message-dialog-description
  GtkWidget* cancel_btn = nullptr;
  GtkWidget* confirm_btn = nullptr;
  ShellOverlayShowPipeline show_pipeline;
  std::vector<GtkWidget*> extra_lightboxes;  // secondary monitor dimmers
  std::vector<std::unique_ptr<ShellOverlayShowPipeline>> extra_pipelines;
  guint timer_id = 0;
  gint64 start_monotonic_us = 0;
  int total_seconds = kDefaultCountdownSeconds;
  int seconds_left = kDefaultCountdownSeconds;
  EndSessionAction action = EndSessionAction::PowerOff;
  std::string user_name;
  bool alt_boot_options = false;
  EndSessionConfirmCallback on_confirm = nullptr;
  void* user_data = nullptr;
  bool closing = false;
  bool completed = false;
  uint64_t generation = 0;
};

EndSessionState g_dlg;

std::string current_display_user_name() {
  const char* real = g_get_real_name();
  if (real != nullptr && real[0] != '\0' && std::string(real) != "Unknown")
    return std::string(real);
  const char* user = g_get_user_name();
  if (user != nullptr && user[0] != '\0' && std::string(user) != "somebody")
    return std::string(user);
  return {};
}

bool prepare_fullscreen_lightbox_rect(HWND hwnd,
                                      const RECT& mon_rc,
                                      RECT* out_rect) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return false;

  LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  SetWindowLongPtrW(hwnd, GWL_EXSTYLE,
                    (ex | WS_EX_TOOLWINDOW | WS_EX_TOPMOST) & ~WS_EX_APPWINDOW);
  harden_shell_overlay_hwnd(hwnd, false);

  const int x = mon_rc.left;
  const int y = mon_rc.top;
  const int w = std::max<int>(mon_rc.right - mon_rc.left, 1);
  const int h = std::max<int>(mon_rc.bottom - mon_rc.top, 1);
  if (out_rect != nullptr)
    *out_rect = RECT{x, y, x + w, y + h};
  return true;
}

void destroy_extra_lightboxes() {
  for (auto& pipe : g_dlg.extra_pipelines) {
    if (pipe)
      pipe->cancel(true);
  }
  g_dlg.extra_pipelines.clear();
  std::vector<GtkWidget*> extras = std::move(g_dlg.extra_lightboxes);
  g_dlg.extra_lightboxes.clear();
  for (GtkWidget* w : extras) {
    if (w != nullptr && GTK_IS_WIDGET(w))
      gtk_window_destroy(GTK_WINDOW(w));
  }
}

void sync_countdown_label() {
  if (g_dlg.desc_label == nullptr)
    return;
  const int display_sec = end_session_round_seconds(
      g_dlg.total_seconds, g_dlg.seconds_left, kCountdownStepInterval);
  const std::string text = end_session_format_description_for_user(
      g_dlg.action, g_dlg.user_name, display_sec, is_zh());
  gtk_label_set_text(GTK_LABEL(g_dlg.desc_label), text.c_str());
}

void sync_confirm_button_label() {
  if (g_dlg.confirm_btn == nullptr)
    return;
  const bool zh = is_zh();
  std::string label;
  if (g_dlg.alt_boot_options && g_dlg.action == EndSessionAction::Restart)
    label = end_session_alt_confirm_label(g_dlg.action, zh);
  if (label.empty())
    label = end_session_confirm_label(g_dlg.action, zh);
  gtk_button_set_label(GTK_BUTTON(g_dlg.confirm_btn), label.c_str());
}

bool launch_windows_boot_options_restart() {
  HINSTANCE h = ShellExecuteW(nullptr, L"open", L"shutdown.exe",
                              L"/r /o /f /t 0", nullptr, SW_HIDE);
  return reinterpret_cast<intptr_t>(h) > 32;
}

void fade_cancel_and_close() {
  if (g_dlg.closing || g_dlg.completed)
    return;
  g_dlg.closing = true;
  if (g_dlg.timer_id != 0) {
    g_source_remove(g_dlg.timer_id);
    g_dlg.timer_id = 0;
  }
  if (g_dlg.button_box != nullptr)
    gtk_widget_set_sensitive(g_dlg.button_box, FALSE);

  if (g_dlg.window == nullptr) {
    close_end_session_dialog();
    return;
  }

  const uint64_t gen = g_dlg.generation;
  for (GtkWidget* extra : g_dlg.extra_lightboxes) {
    if (extra != nullptr && GTK_IS_WIDGET(extra)) {
      tween_opacity(extra, gtk_widget_get_opacity(extra), 0.0,
                    kModalFadeMs, Ease::ease_out_quad);
    }
  }
  tween_opacity(g_dlg.window, gtk_widget_get_opacity(g_dlg.window), 0.0,
                kModalFadeMs, Ease::ease_out_quad, [gen]() {
                  if (g_dlg.generation == gen)
                    close_end_session_dialog();
                });
}

void finish_confirm_and_close(bool boot_options) {
  if (g_dlg.completed || g_dlg.closing)
    return;
  g_dlg.completed = true;
  g_dlg.closing = true;

  if (g_dlg.timer_id != 0) {
    g_source_remove(g_dlg.timer_id);
    g_dlg.timer_id = 0;
  }
  if (g_dlg.button_box != nullptr)
    gtk_widget_set_sensitive(g_dlg.button_box, FALSE);

  const EndSessionAction action = g_dlg.action;
  const EndSessionConfirmCallback cb = g_dlg.on_confirm;
  void* ud = g_dlg.user_data;
  const uint64_t gen = g_dlg.generation;

  auto execute_action = [action, cb, ud, boot_options]() {
    close_end_session_dialog();
    if (boot_options && action == EndSessionAction::Restart) {
      if (launch_windows_boot_options_restart())
        return;
    }
    if (cb != nullptr)
      cb(action, ud);
  };

  if (g_dlg.dialog_card != nullptr && GTK_IS_WIDGET(g_dlg.dialog_card)) {
    // Match modalDialog.js _fadeOutDialog(): fade out the dialog card while the
    // dark lightbox stays in place until the session action fires.
    tween_opacity(g_dlg.dialog_card, gtk_widget_get_opacity(g_dlg.dialog_card),
                  0.0, kConfirmFadeOutMs, Ease::ease_out_quad,
                  [gen, execute_action]() {
                    if (g_dlg.generation == gen)
                      execute_action();
                  });
  } else {
    execute_action();
  }
}

gboolean on_countdown_tick(gpointer user_data) {
  (void)user_data;
  if (g_dlg.window == nullptr || g_dlg.closing || g_dlg.completed) {
    g_dlg.timer_id = 0;
    return G_SOURCE_REMOVE;
  }
  const gint64 now_us = g_get_monotonic_time();
  const double elapsed_s =
      static_cast<double>(now_us - g_dlg.start_monotonic_us) / 1000000.0;
  const int remaining = static_cast<int>(
      std::ceil(static_cast<double>(g_dlg.total_seconds) - elapsed_s));
  g_dlg.seconds_left = std::max(0, remaining);

  if (g_dlg.seconds_left > 0) {
    sync_countdown_label();
    return G_SOURCE_CONTINUE;
  }

  g_dlg.timer_id = 0;
  finish_confirm_and_close(false);
  return G_SOURCE_REMOVE;
}

void on_cancel_clicked(GtkButton* btn G_GNUC_UNUSED, gpointer ud G_GNUC_UNUSED) {
  fade_cancel_and_close();
}

void on_confirm_clicked(GtkButton* btn G_GNUC_UNUSED, gpointer ud G_GNUC_UNUSED) {
  const bool boot_opts =
      g_dlg.alt_boot_options && g_dlg.action == EndSessionAction::Restart;
  finish_confirm_and_close(boot_opts);
}

gboolean on_dialog_key_pressed(GtkEventControllerKey* ctrl G_GNUC_UNUSED,
                               guint keyval,
                               guint keycode G_GNUC_UNUSED,
                               GdkModifierType state G_GNUC_UNUSED,
                               gpointer ud G_GNUC_UNUSED) {
  if (keyval == GDK_KEY_Escape) {
    fade_cancel_and_close();
    return GDK_EVENT_STOP;
  }
  if (g_dlg.action == EndSessionAction::Restart &&
      (keyval == GDK_KEY_Alt_L || keyval == GDK_KEY_Alt_R)) {
    if (!g_dlg.alt_boot_options) {
      g_dlg.alt_boot_options = true;
      sync_confirm_button_label();
    }
  }
  // Do NOT hijack Return/Enter here: upstream dialog.js leaves Cancel focused
  // and non-default, so Enter/Space activates whichever button is focused.
  return GDK_EVENT_PROPAGATE;
}

void on_dialog_key_released(GtkEventControllerKey* ctrl G_GNUC_UNUSED,
                            guint keyval,
                            guint keycode G_GNUC_UNUSED,
                            GdkModifierType state G_GNUC_UNUSED,
                            gpointer ud G_GNUC_UNUSED) {
  if (g_dlg.action == EndSessionAction::Restart &&
      (keyval == GDK_KEY_Alt_L || keyval == GDK_KEY_Alt_R)) {
    if (g_dlg.alt_boot_options) {
      g_dlg.alt_boot_options = false;
      sync_confirm_button_label();
    }
  }
}

void on_dialog_destroy(GtkWidget* widget, gpointer ud G_GNUC_UNUSED) {
  if (widget != g_dlg.window)
    return;
  if (g_dlg.timer_id != 0) {
    g_source_remove(g_dlg.timer_id);
    g_dlg.timer_id = 0;
  }
  g_dlg.show_pipeline.cancel(true);
  destroy_extra_lightboxes();
  g_dlg.window = nullptr;
  g_dlg.dialog_card = nullptr;
  g_dlg.button_box = nullptr;
  g_dlg.title_label = nullptr;
  g_dlg.desc_label = nullptr;
  g_dlg.cancel_btn = nullptr;
  g_dlg.confirm_btn = nullptr;
  g_dlg.on_confirm = nullptr;
  g_dlg.user_data = nullptr;
  g_dlg.alt_boot_options = false;
  g_dlg.closing = false;
}

GtkWidget* create_secondary_lightbox_window(const MonitorDescriptor& mon) {
  GtkWidget* win = gtk_window_new();
  gtk_widget_set_name(win, "winomeEndSessionLightbox");
  gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
  gtk_window_set_resizable(GTK_WINDOW(win), TRUE);
  gtk_window_set_title(GTK_WINDOW(win), "WINOME End Session Backdrop");

  GtkWidget* shade = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class(shade, "end-session-lightbox");
  gtk_widget_set_hexpand(shade, TRUE);
  gtk_widget_set_vexpand(shade, TRUE);
  gtk_window_set_child(GTK_WINDOW(win), shade);

  int log_w = 1;
  int log_h = 1;
  compute_fullscreen_gtk_logical_size(mon.monitor_rect, mon.dpi_x, 0,
                                      &log_w, &log_h);
  gtk_window_set_default_size(GTK_WINDOW(win), log_w, log_h);
  gtk_widget_set_opacity(win, 0.0);

  // Clicking or pressing Escape on a secondary monitor dimmer keeps focus on
  // the primary modal dialog (Escape cancels).
  GtkEventController* key_ctrl = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(key_ctrl, GTK_PHASE_CAPTURE);
  g_signal_connect(key_ctrl, "key-pressed",
                   G_CALLBACK(on_dialog_key_pressed), nullptr);
  gtk_widget_add_controller(win, key_ctrl);
  g_signal_connect(
      win, "close-request",
      G_CALLBACK(+[](GtkWindow* w G_GNUC_UNUSED, gpointer ud G_GNUC_UNUSED) -> gboolean {
        fade_cancel_and_close();
        return TRUE;
      }),
      nullptr);

  auto pipe = std::make_unique<ShellOverlayShowPipeline>();
  ShellOverlayShowConfig cfg{};
  cfg.band = ShellLayerBand::L1_EmergencyModal;
  cfg.sub_order = shell_layer_sub::kL1EndSessionBackdrop;
  cfg.monitor = mon.hmonitor;
  cfg.activate_foreground = false;
  cfg.fade_widget = win;
  cfg.fade_duration_ms = kModalFadeMs;
  const RECT mon_rc = mon.monitor_rect;
  cfg.compute_rect = [mon_rc](HWND hwnd, RECT* out_rc) {
    return prepare_fullscreen_lightbox_rect(hwnd, mon_rc, out_rc);
  };
  pipe->begin_show(win, cfg);
  g_dlg.extra_pipelines.push_back(std::move(pipe));
  return win;
}

}  // namespace

int end_session_round_seconds(int total_seconds, int seconds_left,
                              int interval) {
  const int total = std::max(0, total_seconds);
  const int step = std::max(1, interval);
  int time = std::max(0, seconds_left);
  if (time <= step)
    return time;
  time += step - 1;
  if (time > total)
    time = total;
  else
    time -= time % step;
  return time;
}

std::string end_session_format_title(EndSessionAction action, bool zh) {
  switch (action) {
    case EndSessionAction::Restart:
      return zh ? "重启" : "Restart";
    case EndSessionAction::UpdateAndRestart:
      return zh ? "更新并重启" : "Update and Restart";
    case EndSessionAction::PowerOff:
      return zh ? "关机" : "Power Off";
    case EndSessionAction::UpdateAndPowerOff:
      return zh ? "更新并关机" : "Update and Power Off";
    case EndSessionAction::LogOut:
      return zh ? "注销" : "Log Out";
  }
  return zh ? "关机" : "Power Off";
}

std::string end_session_format_title_for_user(EndSessionAction action,
                                              const std::string& user_name,
                                              bool zh) {
  if (action == EndSessionAction::LogOut && !user_name.empty()) {
    return zh ? ("注销 " + user_name) : ("Log Out " + user_name);
  }
  return end_session_format_title(action, zh);
}

std::string end_session_format_description(EndSessionAction action,
                                           int seconds_left,
                                           bool zh) {
  const int sec = std::max(0, seconds_left);
  char buf[192];
  if (zh) {
    switch (action) {
      case EndSessionAction::Restart:
        std::snprintf(buf, sizeof(buf),
                      "系统将在 %d 秒后自动重启。", sec);
        break;
      case EndSessionAction::UpdateAndRestart:
        std::snprintf(buf, sizeof(buf),
                      "系统将在 %d 秒后安装更新并重启。", sec);
        break;
      case EndSessionAction::PowerOff:
        std::snprintf(buf, sizeof(buf),
                      "系统将在 %d 秒后自动关机。", sec);
        break;
      case EndSessionAction::UpdateAndPowerOff:
        std::snprintf(buf, sizeof(buf),
                      "系统将在 %d 秒后安装更新并关机。", sec);
        break;
      case EndSessionAction::LogOut:
        std::snprintf(buf, sizeof(buf),
                      "您将在 %d 秒后自动注销当前会话。", sec);
        break;
    }
    return buf;
  }

  const char* unit = (sec == 1) ? "second" : "seconds";
  switch (action) {
    case EndSessionAction::Restart:
      std::snprintf(buf, sizeof(buf),
                    "The system will restart automatically in %d %s.",
                    sec, unit);
      break;
    case EndSessionAction::UpdateAndRestart:
      std::snprintf(buf, sizeof(buf),
                    "The system will install updates and restart in %d %s.",
                    sec, unit);
      break;
    case EndSessionAction::PowerOff:
      std::snprintf(buf, sizeof(buf),
                    "The system will power off automatically in %d %s.",
                    sec, unit);
      break;
    case EndSessionAction::UpdateAndPowerOff:
      std::snprintf(buf, sizeof(buf),
                    "The system will install updates and power off in %d %s.",
                    sec, unit);
      break;
    case EndSessionAction::LogOut:
      std::snprintf(buf, sizeof(buf),
                    "You will be logged out automatically in %d %s.",
                    sec, unit);
      break;
  }
  return buf;
}

std::string end_session_format_description_for_user(
    EndSessionAction action,
    const std::string& user_name,
    int seconds_left,
    bool zh) {
  if (action == EndSessionAction::LogOut && !user_name.empty()) {
    const int sec = std::max(0, seconds_left);
    char buf[256];
    if (zh) {
      std::snprintf(buf, sizeof(buf),
                    "%s 将在 %d 秒后自动注销。", user_name.c_str(), sec);
    } else {
      const char* unit = (sec == 1) ? "second" : "seconds";
      std::snprintf(buf, sizeof(buf),
                    "%s will be logged out automatically in %d %s.",
                    user_name.c_str(), sec, unit);
    }
    return buf;
  }
  return end_session_format_description(action, seconds_left, zh);
}

std::string end_session_confirm_label(EndSessionAction action, bool zh) {
  return end_session_format_title(action, zh);
}

std::string end_session_alt_confirm_label(EndSessionAction action, bool zh) {
  if (action == EndSessionAction::Restart)
    return zh ? "启动选项" : "Boot Options";
  return {};
}

void show_end_session_dialog(EndSessionAction action,
                             EndSessionConfirmCallback on_confirm,
                             void* user_data) {
  close_end_session_dialog();

  const bool zh = is_zh();
  ++g_dlg.generation;
  g_dlg.action = action;
  g_dlg.user_name =
      (action == EndSessionAction::LogOut) ? current_display_user_name() : "";
  g_dlg.on_confirm = on_confirm;
  g_dlg.user_data = user_data;
  g_dlg.total_seconds = kDefaultCountdownSeconds;
  g_dlg.seconds_left = kDefaultCountdownSeconds;
  g_dlg.start_monotonic_us = g_get_monotonic_time();
  g_dlg.alt_boot_options = false;
  g_dlg.closing = false;
  g_dlg.completed = false;

  // Resolve active monitor & secondary monitors so the radial lightbox covers
  // the entire display topology just like GNOME Shell's ModalDialog.
  const std::vector<MonitorDescriptor> monitors = enumerate_monitors();
  HMONITOR active_mon = monitor_manager_active_monitor();
  MonitorDescriptor primary_desc{};
  bool found_active = false;
  for (const MonitorDescriptor& m : monitors) {
    if (m.hmonitor == active_mon) {
      primary_desc = m;
      found_active = true;
      break;
    }
  }
  if (!found_active && !monitors.empty()) {
    primary_desc = monitors[0];
    found_active = true;
  }
  if (!found_active) {
    primary_desc.monitor_rect = monitor_manager_active_workarea();
    primary_desc.dpi_x = 96;
    primary_desc.dpi_y = 96;
  }

  for (const MonitorDescriptor& m : monitors) {
    if (m.hmonitor != primary_desc.hmonitor) {
      GtkWidget* extra = create_secondary_lightbox_window(m);
      g_dlg.extra_lightboxes.push_back(extra);
    }
  }

  GtkWidget* dlg = gtk_window_new();
  g_dlg.window = dlg;
  gtk_widget_set_name(dlg, "winomeEndSessionLightbox");
  gtk_window_set_decorated(GTK_WINDOW(dlg), FALSE);
  gtk_window_set_resizable(GTK_WINDOW(dlg), TRUE);
  gtk_window_set_modal(GTK_WINDOW(dlg), TRUE);
  const std::string title =
      end_session_format_title_for_user(action, g_dlg.user_name, zh);
  gtk_window_set_title(GTK_WINDOW(dlg), title.c_str());
  install_bundled_fonts(dlg);

  // Fullscreen radial-vignette lightbox container (upstream lightbox.js).
  GtkWidget* lightbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class(lightbox, "end-session-lightbox");
  gtk_widget_set_hexpand(lightbox, TRUE);
  gtk_widget_set_vexpand(lightbox, TRUE);

  // Centered GNOME modal dialog card (.modal-dialog.end-session-dialog).
  // Upstream _dialogs.scss: width 24em, padding 24px, spacing 18px.
  GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
  g_dlg.dialog_card = box;
  gtk_widget_add_css_class(box, "modal-dialog");
  gtk_widget_add_css_class(box, "end-session-dialog");
  gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
  gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
  gtk_widget_set_hexpand(box, TRUE);
  gtk_widget_set_vexpand(box, TRUE);
  gtk_widget_set_size_request(box, 368, -1);

  GtkWidget* content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
  gtk_widget_add_css_class(content, "modal-dialog-content-box");

  // Upstream dialog.js MessageDialogContent: title + description only (no icon).
  GtkWidget* msg_content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
  gtk_widget_add_css_class(msg_content, "message-dialog-content");

  GtkWidget* title_lbl = gtk_label_new(title.c_str());
  g_dlg.title_label = title_lbl;
  gtk_widget_add_css_class(title_lbl, "message-dialog-title");
  if (title.size() > 26)
    gtk_widget_add_css_class(title_lbl, "lightweight");
  gtk_label_set_justify(GTK_LABEL(title_lbl), GTK_JUSTIFY_CENTER);
  gtk_label_set_xalign(GTK_LABEL(title_lbl), 0.5f);
  gtk_label_set_wrap(GTK_LABEL(title_lbl), TRUE);
  gtk_label_set_wrap_mode(GTK_LABEL(title_lbl), PANGO_WRAP_WORD_CHAR);
  gtk_box_append(GTK_BOX(msg_content), title_lbl);

  const int init_display_sec = end_session_round_seconds(
      g_dlg.total_seconds, g_dlg.seconds_left, kCountdownStepInterval);
  const std::string desc = end_session_format_description_for_user(
      action, g_dlg.user_name, init_display_sec, zh);
  GtkWidget* desc_lbl = gtk_label_new(desc.c_str());
  g_dlg.desc_label = desc_lbl;
  gtk_widget_add_css_class(desc_lbl, "message-dialog-description");
  gtk_label_set_justify(GTK_LABEL(desc_lbl), GTK_JUSTIFY_CENTER);
  gtk_label_set_xalign(GTK_LABEL(desc_lbl), 0.5f);
  gtk_label_set_wrap(GTK_LABEL(desc_lbl), TRUE);
  gtk_label_set_wrap_mode(GTK_LABEL(desc_lbl), PANGO_WRAP_WORD_CHAR);
  gtk_box_append(GTK_BOX(msg_content), desc_lbl);

  gtk_box_append(GTK_BOX(content), msg_content);
  gtk_box_append(GTK_BOX(box), content);

  // Upstream dialog.js buttonLayout: homogeneous horizontal box, 12px spacing.
  // Upstream endSessionDialog.js: BOTH Cancel and Confirm are neutral
  // .modal-dialog-button pills (no .default accent), with initial focus on Cancel.
  GtkWidget* btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
  g_dlg.button_box = btns;
  gtk_box_set_homogeneous(GTK_BOX(btns), TRUE);
  gtk_widget_add_css_class(btns, "modal-dialog-button-box");

  GtkWidget* cancel_btn = gtk_button_new_with_label(tr("Cancel", "取消"));
  g_dlg.cancel_btn = cancel_btn;
  gtk_widget_set_hexpand(cancel_btn, TRUE);
  gtk_widget_add_css_class(cancel_btn, "modal-dialog-button");
  g_signal_connect(cancel_btn, "clicked", G_CALLBACK(on_cancel_clicked), nullptr);
  gtk_box_append(GTK_BOX(btns), cancel_btn);

  const std::string confirm_txt = end_session_confirm_label(action, zh);
  GtkWidget* confirm_btn = gtk_button_new_with_label(confirm_txt.c_str());
  g_dlg.confirm_btn = confirm_btn;
  gtk_widget_set_hexpand(confirm_btn, TRUE);
  gtk_widget_add_css_class(confirm_btn, "modal-dialog-button");
  g_signal_connect(confirm_btn, "clicked",
                   G_CALLBACK(on_confirm_clicked), nullptr);
  gtk_box_append(GTK_BOX(btns), confirm_btn);

  gtk_box_append(GTK_BOX(box), btns);
  GtkWidget* card_scale_bin = winome_ui_scale_bin_new(box);
  gtk_widget_set_halign(card_scale_bin, GTK_ALIGN_CENTER);
  gtk_widget_set_valign(card_scale_bin, GTK_ALIGN_CENTER);
  gtk_widget_set_hexpand(card_scale_bin, TRUE);
  gtk_widget_set_vexpand(card_scale_bin, TRUE);
  winome_ui_scale_bin_sync_for_monitor(card_scale_bin, primary_desc.hmonitor);
  gtk_box_append(GTK_BOX(lightbox), card_scale_bin);
  gtk_window_set_child(GTK_WINDOW(dlg), lightbox);

  GtkEventController* key_ctrl = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(key_ctrl, GTK_PHASE_CAPTURE);
  g_signal_connect(key_ctrl, "key-pressed",
                   G_CALLBACK(on_dialog_key_pressed), nullptr);
  g_signal_connect(key_ctrl, "key-released",
                   G_CALLBACK(on_dialog_key_released), nullptr);
  gtk_widget_add_controller(dlg, key_ctrl);
  g_signal_connect(
      dlg, "close-request",
      G_CALLBACK(+[](GtkWindow* w G_GNUC_UNUSED, gpointer ud G_GNUC_UNUSED) -> gboolean {
        fade_cancel_and_close();
        return TRUE;
      }),
      nullptr);
  g_signal_connect(dlg, "destroy", G_CALLBACK(on_dialog_destroy), nullptr);

  int log_w = 1;
  int log_h = 1;
  compute_fullscreen_gtk_logical_size(primary_desc.monitor_rect,
                                      primary_desc.dpi_x, 0, &log_w, &log_h);
  gtk_window_set_default_size(GTK_WINDOW(dlg), log_w, log_h);
  gtk_widget_set_opacity(dlg, 0.0);

  ShellOverlayShowConfig primary_cfg{};
  primary_cfg.band = ShellLayerBand::L1_EmergencyModal;
  primary_cfg.sub_order = shell_layer_sub::kL1EndSessionPrimary;
  primary_cfg.monitor = primary_desc.hmonitor;
  primary_cfg.activate_foreground = true;
  primary_cfg.fade_widget = dlg;
  primary_cfg.fade_duration_ms = kModalFadeMs;
  const RECT primary_rc = primary_desc.monitor_rect;
  primary_cfg.compute_rect = [primary_rc](HWND hwnd, RECT* out_rc) {
    return prepare_fullscreen_lightbox_rect(hwnd, primary_rc, out_rc);
  };
  primary_cfg.on_revealed = [primary_rc](HWND hwnd) {
    if (hwnd != nullptr && IsWindow(hwnd)) {
      const int pw = std::max<int>(primary_rc.right - primary_rc.left, 1);
      const int ph = std::max<int>(primary_rc.bottom - primary_rc.top, 1);
      RECT cur{};
      if (!GetWindowRect(hwnd, &cur) || cur.left != primary_rc.left ||
          cur.top != primary_rc.top || (cur.right - cur.left) != pw ||
          (cur.bottom - cur.top) != ph) {
        SetWindowPos(hwnd, nullptr, primary_rc.left, primary_rc.top, pw, ph,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
      }
    }
    if (g_dlg.window != nullptr && GTK_IS_WIDGET(g_dlg.window)) {
      // Do not call gtk_window_present() here (Win32 backend may re-apply
      // pre-monitor default size); ShellOverlayShowPipeline already foregrounded
      // hwnd. Clear initial focus so no focus-visible ring flashes on Cancel.
      gtk_window_set_focus(GTK_WINDOW(g_dlg.window), nullptr);
      gtk_window_set_focus_visible(GTK_WINDOW(g_dlg.window), FALSE);
    }
  };
  g_dlg.show_pipeline.begin_show(dlg, primary_cfg);

  g_dlg.timer_id = g_timeout_add_seconds(1, on_countdown_tick, nullptr);
}

void close_end_session_dialog() {
  ++g_dlg.generation;
  if (g_dlg.timer_id != 0) {
    g_source_remove(g_dlg.timer_id);
    g_dlg.timer_id = 0;
  }
  g_dlg.show_pipeline.cancel(true);
  destroy_extra_lightboxes();
  if (g_dlg.window != nullptr) {
    GtkWidget* w = g_dlg.window;
    g_dlg.window = nullptr;
    gtk_window_destroy(GTK_WINDOW(w));
  }
  g_dlg.dialog_card = nullptr;
  g_dlg.button_box = nullptr;
  g_dlg.title_label = nullptr;
  g_dlg.desc_label = nullptr;
  g_dlg.cancel_btn = nullptr;
  g_dlg.confirm_btn = nullptr;
  g_dlg.on_confirm = nullptr;
  g_dlg.user_data = nullptr;
  g_dlg.alt_boot_options = false;
  g_dlg.closing = false;
}

}  // namespace winome
