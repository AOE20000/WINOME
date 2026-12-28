// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Faithful port of gnome-shell js/ui/endSessionDialog.js + modalDialog.js +
// dialog.js + lightbox.js: fullscreen radial-vignette modal lightbox hosting
// the centered GNOME End Session card (title + 60s countdown + equal neutral
// Cancel / Confirm buttons, Escape to cancel, Alt->Boot Options on Restart).

#include "end-session-dialog.h"

#include "easing.h"
#include "i18n.h"
#include "shell-modal-lightbox.h"

#include <gtk/gtk.h>
#include <shellapi.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace winome {
namespace {

constexpr int kDefaultCountdownSeconds = 60;
constexpr int kCountdownStepInterval = 10;
constexpr int kModalFadeMs = 100;         // modalDialog.js OPEN_AND_CLOSE_TIME
constexpr int kConfirmFadeOutMs = 220;    // smooth card fade before action

struct EndSessionState {
  ShellModalLightbox lightbox;               // multi-monitor fullscreen host
  GtkWidget* dialog_card = nullptr;          // .modal-dialog.end-session-dialog
  GtkWidget* button_box = nullptr;           // .modal-dialog-button-box
  GtkWidget* title_label = nullptr;          // .message-dialog-title
  GtkWidget* desc_label = nullptr;           // .message-dialog-description
  GtkWidget* cancel_btn = nullptr;
  GtkWidget* confirm_btn = nullptr;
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

void clear_dialog_widget_refs() {
  if (g_dlg.timer_id != 0) {
    g_source_remove(g_dlg.timer_id);
    g_dlg.timer_id = 0;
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

  const uint64_t gen = g_dlg.generation;
  g_dlg.lightbox.fade_close([gen]() {
    if (g_dlg.generation == gen)
      clear_dialog_widget_refs();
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
  if (!g_dlg.lightbox.is_open() || g_dlg.closing || g_dlg.completed) {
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

bool handle_dialog_key_pressed(guint keyval) {
  if (g_dlg.action == EndSessionAction::Restart &&
      (keyval == GDK_KEY_Alt_L || keyval == GDK_KEY_Alt_R)) {
    if (!g_dlg.alt_boot_options) {
      g_dlg.alt_boot_options = true;
      sync_confirm_button_label();
    }
  }
  // Do NOT hijack Return/Enter here: upstream dialog.js leaves Cancel focused
  // and non-default, so Enter/Space activates whichever button is focused.
  return false;
}

void handle_dialog_key_released(guint keyval) {
  if (g_dlg.action == EndSessionAction::Restart &&
      (keyval == GDK_KEY_Alt_L || keyval == GDK_KEY_Alt_R)) {
    if (g_dlg.alt_boot_options) {
      g_dlg.alt_boot_options = false;
      sync_confirm_button_label();
    }
  }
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

  const std::string title =
      end_session_format_title_for_user(action, g_dlg.user_name, zh);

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

  ShellModalLightboxConfig lb_cfg{};
  lb_cfg.primary_title = title;
  lb_cfg.backdrop_title = "WINOME End Session Backdrop";
  lb_cfg.primary_sub_order = shell_layer_sub::kL1EndSessionPrimary;
  lb_cfg.backdrop_sub_order = shell_layer_sub::kL1EndSessionBackdrop;
  lb_cfg.fade_ms = kModalFadeMs;
  lb_cfg.on_request_close = []() { fade_cancel_and_close(); };
  lb_cfg.on_key_pressed = [](guint keyval, GdkModifierType) {
    return handle_dialog_key_pressed(keyval);
  };
  lb_cfg.on_key_released = [](guint keyval, GdkModifierType) {
    handle_dialog_key_released(keyval);
  };
  lb_cfg.on_revealed = [](GtkWidget* win) {
    // Clear initial focus so no focus-visible ring flashes on Cancel.
    gtk_window_set_focus(GTK_WINDOW(win), nullptr);
    gtk_window_set_focus_visible(GTK_WINDOW(win), FALSE);
  };
  lb_cfg.on_destroyed = []() { clear_dialog_widget_refs(); };
  g_dlg.lightbox.open(box, lb_cfg);

  g_dlg.timer_id = g_timeout_add_seconds(1, on_countdown_tick, nullptr);
}

void close_end_session_dialog() {
  ++g_dlg.generation;
  g_dlg.lightbox.close();
  clear_dialog_widget_refs();
}

}  // namespace winome
