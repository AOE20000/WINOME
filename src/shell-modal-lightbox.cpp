// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "shell-modal-lightbox.h"

#include "easing.h"
#include "fonts.h"
#include "gtk-win32-utils.h"
#include "host-utils.h"
#include "monitor-manager.h"
#include "ui-scale.h"

#include <algorithm>

namespace winome {

ShellModalLightbox::~ShellModalLightbox() {
  close();
}

bool ShellModalLightbox::prepare_lightbox_hwnd_rect(HWND hwnd,
                                                    const RECT& mon_rc,
                                                    RECT* out_rect) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return false;
  apply_shell_overlay_exstyle(hwnd, /*activatable=*/true,
                              /*click_through=*/false);
  harden_shell_overlay_hwnd(hwnd, false);

  const int x = mon_rc.left;
  const int y = mon_rc.top;
  const int w = std::max<int>(mon_rc.right - mon_rc.left, 1);
  const int h = std::max<int>(mon_rc.bottom - mon_rc.top, 1);
  if (out_rect != nullptr)
    *out_rect = RECT{x, y, x + w, y + h};
  return true;
}

void ShellModalLightbox::destroy_extra_lightboxes() {
  for (auto& pipe : extra_pipelines_) {
    if (pipe)
      pipe->cancel(true);
  }
  extra_pipelines_.clear();
  std::vector<GtkWidget*> extras = std::move(extra_lightboxes_);
  extra_lightboxes_.clear();
  for (GtkWidget* w : extras) {
    if (w != nullptr && GTK_IS_WIDGET(w))
      gtk_window_destroy(GTK_WINDOW(w));
  }
}

gboolean ShellModalLightbox::on_key_pressed_cb(
    GtkEventControllerKey* ctrl G_GNUC_UNUSED,
    guint keyval,
    guint keycode G_GNUC_UNUSED,
    GdkModifierType state,
    gpointer ud) {
  auto* self = static_cast<ShellModalLightbox*>(ud);
  if (self == nullptr)
    return GDK_EVENT_PROPAGATE;
  if (self->cfg_.on_key_pressed &&
      self->cfg_.on_key_pressed(keyval, state)) {
    return GDK_EVENT_STOP;
  }
  if (keyval == GDK_KEY_Escape) {
    if (self->cfg_.on_request_close)
      self->cfg_.on_request_close();
    else
      self->fade_close();
    return GDK_EVENT_STOP;
  }
  return GDK_EVENT_PROPAGATE;
}

void ShellModalLightbox::on_key_released_cb(
    GtkEventControllerKey* ctrl G_GNUC_UNUSED,
    guint keyval,
    guint keycode G_GNUC_UNUSED,
    GdkModifierType state,
    gpointer ud) {
  auto* self = static_cast<ShellModalLightbox*>(ud);
  if (self != nullptr && self->cfg_.on_key_released)
    self->cfg_.on_key_released(keyval, state);
}

gboolean ShellModalLightbox::on_close_request_cb(GtkWindow* w G_GNUC_UNUSED,
                                                 gpointer ud) {
  auto* self = static_cast<ShellModalLightbox*>(ud);
  if (self != nullptr) {
    if (self->cfg_.on_request_close)
      self->cfg_.on_request_close();
    else
      self->fade_close();
  }
  return TRUE;
}

void ShellModalLightbox::on_primary_destroy_cb(GtkWidget* w, gpointer ud) {
  auto* self = static_cast<ShellModalLightbox*>(ud);
  if (self == nullptr || self->destroying_self_ || w != self->window_)
    return;
  self->show_pipeline_.cancel(true);
  self->destroy_extra_lightboxes();
  self->window_ = nullptr;
  self->closing_ = false;
  auto cb = std::move(self->cfg_.on_destroyed);
  self->cfg_ = {};
  if (cb)
    cb();
}

GtkWidget* ShellModalLightbox::create_secondary_window(const RECT& mon_rc,
                                                       HMONITOR hmon,
                                                       UINT dpi_x) {
  GtkWidget* win = gtk_window_new();
  gtk_widget_set_name(win, "winomeEndSessionLightbox");
  gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
  gtk_window_set_resizable(GTK_WINDOW(win), TRUE);
  gtk_window_set_title(
      GTK_WINDOW(win),
      cfg_.backdrop_title.empty() ? "WINOME Modal Backdrop"
                                  : cfg_.backdrop_title.c_str());

  GtkWidget* shade = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class(shade, "end-session-lightbox");
  gtk_widget_set_hexpand(shade, TRUE);
  gtk_widget_set_vexpand(shade, TRUE);
  gtk_window_set_child(GTK_WINDOW(win), shade);

  int log_w = 1;
  int log_h = 1;
  compute_fullscreen_gtk_logical_size(mon_rc, dpi_x, 0, &log_w, &log_h);
  gtk_window_set_default_size(GTK_WINDOW(win), log_w, log_h);
  gtk_widget_set_opacity(win, 0.0);

  GtkEventController* key_ctrl = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(key_ctrl, GTK_PHASE_CAPTURE);
  g_signal_connect(key_ctrl, "key-pressed", G_CALLBACK(on_key_pressed_cb), this);
  gtk_widget_add_controller(win, key_ctrl);
  g_signal_connect(win, "close-request", G_CALLBACK(on_close_request_cb), this);

  auto pipe = std::make_unique<ShellOverlayShowPipeline>();
  ShellOverlayShowConfig scfg{};
  scfg.band = ShellLayerBand::L1_EmergencyModal;
  scfg.sub_order = cfg_.backdrop_sub_order;
  scfg.monitor = hmon;
  scfg.activate_foreground = false;
  scfg.fade_widget = win;
  scfg.fade_duration_ms = cfg_.fade_ms;
  scfg.compute_rect = [mon_rc](HWND hwnd, RECT* out_rc) {
    return prepare_lightbox_hwnd_rect(hwnd, mon_rc, out_rc);
  };
  pipe->begin_show(win, scfg);
  extra_pipelines_.push_back(std::move(pipe));
  return win;
}

GtkWidget* ShellModalLightbox::open(GtkWidget* card_widget,
                                    const ShellModalLightboxConfig& cfg) {
  close();
  ++generation_;
  cfg_ = cfg;
  closing_ = false;

  const std::vector<MonitorDescriptor> monitors = enumerate_monitors();
  HMONITOR want_mon = cfg_.target_monitor != nullptr
                          ? cfg_.target_monitor
                          : monitor_manager_active_monitor();
  MonitorDescriptor primary_desc{};
  bool found_target = false;
  for (const MonitorDescriptor& m : monitors) {
    if (m.hmonitor == want_mon) {
      primary_desc = m;
      found_target = true;
      break;
    }
  }
  if (!found_target && !monitors.empty()) {
    primary_desc = monitors[0];
    found_target = true;
  }
  if (!found_target) {
    primary_desc.monitor_rect = monitor_manager_active_workarea();
    primary_desc.dpi_x = 96;
    primary_desc.dpi_y = 96;
  }

  for (const MonitorDescriptor& m : monitors) {
    if (m.hmonitor != primary_desc.hmonitor) {
      extra_lightboxes_.push_back(
          create_secondary_window(m.monitor_rect, m.hmonitor, m.dpi_x));
    }
  }

  GtkWidget* dlg = gtk_window_new();
  window_ = dlg;
  gtk_widget_set_name(dlg, "winomeEndSessionLightbox");
  gtk_window_set_decorated(GTK_WINDOW(dlg), FALSE);
  gtk_window_set_resizable(GTK_WINDOW(dlg), TRUE);
  gtk_window_set_modal(GTK_WINDOW(dlg), TRUE);
  gtk_window_set_title(
      GTK_WINDOW(dlg),
      cfg_.primary_title.empty() ? "WINOME Modal Dialog"
                                 : cfg_.primary_title.c_str());
  install_bundled_fonts(dlg);

  GtkWidget* lightbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class(lightbox, "end-session-lightbox");
  gtk_widget_set_hexpand(lightbox, TRUE);
  gtk_widget_set_vexpand(lightbox, TRUE);

  if (card_widget != nullptr) {
    GtkWidget* card_scale_bin = winome_ui_scale_bin_new(card_widget);
    gtk_widget_set_halign(card_scale_bin, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(card_scale_bin, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(card_scale_bin, TRUE);
    gtk_widget_set_vexpand(card_scale_bin, TRUE);
    winome_ui_scale_bin_sync_for_monitor(card_scale_bin, primary_desc.hmonitor);
    gtk_box_append(GTK_BOX(lightbox), card_scale_bin);
  }
  gtk_window_set_child(GTK_WINDOW(dlg), lightbox);

  GtkEventController* key_ctrl = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(key_ctrl, GTK_PHASE_CAPTURE);
  g_signal_connect(key_ctrl, "key-pressed", G_CALLBACK(on_key_pressed_cb), this);
  g_signal_connect(key_ctrl, "key-released", G_CALLBACK(on_key_released_cb), this);
  gtk_widget_add_controller(dlg, key_ctrl);
  g_signal_connect(dlg, "close-request", G_CALLBACK(on_close_request_cb), this);
  g_signal_connect(dlg, "destroy", G_CALLBACK(on_primary_destroy_cb), this);

  int log_w = 1;
  int log_h = 1;
  compute_fullscreen_gtk_logical_size(primary_desc.monitor_rect,
                                      primary_desc.dpi_x, 0, &log_w, &log_h);
  gtk_window_set_default_size(GTK_WINDOW(dlg), log_w, log_h);
  gtk_widget_set_opacity(dlg, 0.0);

  ShellOverlayShowConfig primary_cfg{};
  primary_cfg.band = ShellLayerBand::L1_EmergencyModal;
  primary_cfg.sub_order = cfg_.primary_sub_order;
  primary_cfg.monitor = primary_desc.hmonitor;
  primary_cfg.activate_foreground = true;
  primary_cfg.fade_widget = dlg;
  primary_cfg.fade_duration_ms = cfg_.fade_ms;
  const RECT primary_rc = primary_desc.monitor_rect;
  const uint64_t gen = generation_;
  primary_cfg.compute_rect = [primary_rc](HWND hwnd, RECT* out_rc) {
    return prepare_lightbox_hwnd_rect(hwnd, primary_rc, out_rc);
  };
  primary_cfg.on_revealed = [this, gen, primary_rc](HWND hwnd) {
    if (generation_ != gen)
      return;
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
    if (window_ != nullptr && GTK_IS_WIDGET(window_) && cfg_.on_revealed)
      cfg_.on_revealed(window_);
  };
  show_pipeline_.begin_show(dlg, primary_cfg);
  return dlg;
}

void ShellModalLightbox::fade_close(std::function<void()> on_closed) {
  if (closing_)
    return;
  closing_ = true;
  if (window_ == nullptr) {
    close();
    if (on_closed)
      on_closed();
    return;
  }
  const uint64_t gen = generation_;
  const int fade_ms = std::max(cfg_.fade_ms, 0);
  for (GtkWidget* extra : extra_lightboxes_) {
    if (extra != nullptr && GTK_IS_WIDGET(extra)) {
      tween_opacity(extra, gtk_widget_get_opacity(extra), 0.0, fade_ms,
                    Ease::ease_out_quad);
    }
  }
  tween_opacity(window_, gtk_widget_get_opacity(window_), 0.0, fade_ms,
                Ease::ease_out_quad, [this, gen, on_closed]() {
                  if (generation_ != gen)
                    return;
                  close();
                  if (on_closed)
                    on_closed();
                });
}

void ShellModalLightbox::close() {
  ++generation_;
  show_pipeline_.cancel(true);
  destroy_extra_lightboxes();
  if (window_ != nullptr) {
    GtkWidget* w = window_;
    window_ = nullptr;
    destroying_self_ = true;
    if (GTK_IS_WIDGET(w))
      gtk_window_destroy(GTK_WINDOW(w));
    destroying_self_ = false;
  }
  closing_ = false;
  cfg_ = {};
}

}  // namespace winome
