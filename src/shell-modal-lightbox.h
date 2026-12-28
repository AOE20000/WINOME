// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shared multi-monitor fullscreen modal lightbox host (GNOME lightbox.js +
// modalDialog.js). Manages the active monitor's fullscreen radial-vignette
// window, per-monitor WinomeUiScaleBin scaling, secondary monitor dimmer
// windows, ShellOverlayShowPipeline anti-flash reveal, coordinated fade-out,
// and leak-free teardown for system modals (End Session, Wi-Fi auth, etc.).

#pragma once

#include "shell-layer-manager.h"

#include <gtk/gtk.h>
#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace winome {

struct ShellModalLightboxConfig {
  // Monitor on which the primary card window opens (nullptr => active monitor).
  HMONITOR target_monitor = nullptr;
  // Window titles (primary card window and secondary monitor dimmer windows).
  std::string primary_title;
  std::string backdrop_title;
  // ShellLayerManager sub-order inside L1_EmergencyModal.
  int primary_sub_order = shell_layer_sub::kL1ModalDialog;
  int backdrop_sub_order = shell_layer_sub::kL1EndSessionBackdrop;
  // Fade-in / fade-out duration in ms (GNOME modalDialog.js OPEN_AND_CLOSE_TIME).
  int fade_ms = 100;
  // Invoked when the user triggers close-request or presses Escape on either
  // the primary window or a secondary monitor dimmer window.
  std::function<void()> on_request_close;
  // Optional extra key-pressed / key-released hooks attached to the primary
  // window (and secondary dimmers for key-pressed). Return TRUE to stop.
  std::function<bool(guint keyval, GdkModifierType state)> on_key_pressed;
  std::function<void(guint keyval, GdkModifierType state)> on_key_released;
  // Invoked right after the primary window is uncloaked, foregrounded, and
  // geometry-verified on screen (e.g. to focus an entry or clear focus ring).
  std::function<void(GtkWidget* primary_window)> on_revealed;
  // Invoked if the primary window is destroyed externally.
  std::function<void()> on_destroyed;
};

class ShellModalLightbox {
 public:
  ShellModalLightbox() = default;
  ~ShellModalLightbox();

  ShellModalLightbox(const ShellModalLightbox&) = delete;
  ShellModalLightbox& operator=(const ShellModalLightbox&) = delete;

  // Opens a fullscreen multi-monitor lightbox hosting @card_widget centered
  // inside a monitor-synced WinomeUiScaleBin on the resolved target monitor.
  // Returns the created primary GtkWindow (owned by this host until close()).
  GtkWidget* open(GtkWidget* card_widget, const ShellModalLightboxConfig& cfg);

  // Smoothly fades all lightbox windows (primary + secondary dimmers) to 0.0
  // and calls close() on completion (invoking optional @on_closed afterwards).
  void fade_close(std::function<void()> on_closed = nullptr);

  // Immediately cancels any pending show pipelines and destroys all lightbox
  // windows (primary + secondary dimmers). Idempotent.
  void close();

  bool is_open() const { return window_ != nullptr; }
  bool is_closing() const { return closing_; }
  GtkWidget* window() const { return window_; }
  uint64_t generation() const { return generation_; }

 private:
  void destroy_extra_lightboxes();
  GtkWidget* create_secondary_window(const RECT& mon_rc,
                                     HMONITOR hmon,
                                     UINT dpi_x);
  static bool prepare_lightbox_hwnd_rect(HWND hwnd,
                                         const RECT& mon_rc,
                                         RECT* out_rect);
  static gboolean on_key_pressed_cb(GtkEventControllerKey* ctrl,
                                    guint keyval,
                                    guint keycode,
                                    GdkModifierType state,
                                    gpointer ud);
  static void on_key_released_cb(GtkEventControllerKey* ctrl,
                                 guint keyval,
                                 guint keycode,
                                 GdkModifierType state,
                                 gpointer ud);
  static gboolean on_close_request_cb(GtkWindow* w, gpointer ud);
  static void on_primary_destroy_cb(GtkWidget* w, gpointer ud);

  GtkWidget* window_ = nullptr;
  ShellOverlayShowPipeline show_pipeline_;
  std::vector<GtkWidget*> extra_lightboxes_;
  std::vector<std::unique_ptr<ShellOverlayShowPipeline>> extra_pipelines_;
  ShellModalLightboxConfig cfg_{};
  bool closing_ = false;
  bool destroying_self_ = false;
  uint64_t generation_ = 0;
};

}  // namespace winome
