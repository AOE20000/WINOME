// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Main GNOME Settings shell window (AdwApplicationWindow +
// AdwNavigationSplitView + responsive AdwBreakpoint + searchable sidebar).

#pragma once

#include "settings-context.h"
#include "settings-sync.h"

#include <adwaita.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace winome::settings {

class SettingsWindow {
 public:
  SettingsWindow(AdwApplication* app, SettingsContext* ctx);
  ~SettingsWindow();

  GtkWindow* window() const { return GTK_WINDOW(window_); }

  // Switches to a named panel (normalized) and brings content into view.
  bool select_panel(const std::string& panel_id);

  // Syncs AdwStyleManager color scheme + Win32 DWM dark titlebar from config.
  void sync_theme();

  // Immediately re-translates the window chrome, sidebar, and cached panels
  // after a language switch or external locale pack hot-reload.
  void sync_language();

  // Displays a brief AdwToast notification inside the window.
  void show_toast(const std::string& message);

  // Re-checks Shell IPC and System Worker connectivity, updating UI panels if
  // WINOME came online or config changed externally.
  void refresh_live_connection();

  // Presents the GTK window and explicitly restores/raises its Win32 HWND to
  // the foreground (needed on single-instance reactivation from background).
  void present_and_raise();

  // Lightweight Win32 WM_COPYDATA single-instance fast-path (<5ms) called at
  // the top of main() before Fontconfig/GTK4 initialization. Returns true if
  // an already-running winome-settings.exe accepted activation.
  static bool try_activate_existing_instance(const std::string& panel_id);

  // Applies results from the parallel startup IPC/Worker/Plugin bootstrap
  // thread without blocking first paint.
  void apply_async_bootstrap(const WinomeConfig& live_cfg,
                             bool has_live_cfg,
                             bool shell_online,
                             bool worker_connected,
                             const WorkerServiceInfo& worker_info,
                             std::vector<PluginUiSlotSpec> plugin_slots,
                             bool slots_loaded);

  // Instantiates every registered panel once (used by --self-test verification).
  size_t instantiate_all_panels_for_test();

 private:
  static void on_row_selected(GtkListBox* box, GtkListBoxRow* row, gpointer ud);
  static void on_search_changed(GtkSearchEntry* entry, gpointer ud);
  static void on_search_toggled(GtkToggleButton* btn, gpointer ud);
  static void on_window_realize(GtkWidget* widget, gpointer ud);
  static void on_window_map(GtkWidget* widget, gpointer ud);
  static void on_window_pressed_capture(GtkGestureClick* gesture,
                                        int n_press,
                                        double x,
                                        double y,
                                        gpointer ud);
  static void on_header_drag_begin(GtkGestureDrag* gesture,
                                   double start_x,
                                   double start_y,
                                   gpointer ud);
  static void on_header_drag_update(GtkGestureDrag* gesture,
                                    double offset_x,
                                    double offset_y,
                                    gpointer ud);
  static void on_header_drag_end(GtkGestureDrag* gesture,
                                 double offset_x,
                                 double offset_y,
                                 gpointer ud);
  static gboolean on_begin_native_move_idle(gpointer ud);
  static void on_config_file_changed(GFileMonitor* monitor,
                                     GFile* file,
                                     GFile* other_file,
                                     GFileMonitorEvent event_type,
                                     gpointer ud);
  static void on_window_is_active_changed(GObject* obj,
                                          GParamSpec* pspec,
                                          gpointer ud);
  static gboolean on_config_sync_debounce(gpointer ud);
  static gboolean on_reconnect_poll_tick(gpointer ud);
  static gboolean on_system_status_event_idle(gpointer ud);
  static gboolean on_active_panel_partial_refresh_tick(gpointer ud);
  static gboolean on_shell_events_debounce(gpointer ud);

  void build_ui(AdwApplication* app);
  void mount_plugin_panel_slots();
  void sync_plugin_panel_slots();
  void register_single_instance_window();
  void destroy_single_instance_window();
  static LRESULT CALLBACK single_instance_wnd_proc(HWND hwnd,
                                                   UINT msg,
                                                   WPARAM wp,
                                                   LPARAM lp);
  void start_config_sync_monitor();
  void bind_system_worker_events();
  void handle_system_status_json(const std::string& data_json);
  void schedule_active_panel_partial_refresh();
  void refresh_single_panel_preserving_scroll(const std::string& panel_id);
  void init_shell_event_cursor_if_needed();
  void schedule_shell_event_poll();
  void handle_shell_events_poll();
  void ensure_reconnect_timer_if_offline();
  void schedule_external_config_refresh(bool force_active_panel = false);
  void refresh_from_external_config(bool force_active_panel = false);
  void rebuild_sidebar_for_language();
  void rebuild_cached_panels_preserving_scroll();
  void attach_header_drag_fix(GtkWidget* header);
  void cache_normal_geometry();
  void apply_dwm_dark_frame();
  void ensure_panel_loaded(const std::string& id);

  SettingsContext* ctx_ = nullptr;
  GtkWidget* window_ = nullptr;
  GtkWidget* split_view_ = nullptr;
  GtkWidget* sidebar_page_ = nullptr;
  GtkWidget* sidebar_list_ = nullptr;
  GtkWidget* search_bar_ = nullptr;
  GtkWidget* search_entry_ = nullptr;
  GtkWidget* search_button_ = nullptr;
  GtkWidget* content_page_ = nullptr;
  GtkWidget* content_stack_ = nullptr;
  GtkWidget* toast_overlay_ = nullptr;
  std::string active_panel_id_;

  // Cached non-maximized geometry (physical pixels) for cursor-anchored
  // unmaximize-drag restoration on Win32 CSD windows.
  bool has_cached_normal_ = false;
  long cached_normal_w_ = 0;
  long cached_normal_h_ = 0;
  long cached_shadow_left_ = 0;
  long cached_shadow_top_ = 0;
  long cached_shadow_right_ = 0;

  // Active maximized-headerbar drag state.
  bool max_drag_armed_ = false;
  bool max_drag_triggered_ = false;
  double max_drag_ratio_x_ = 0.5;
  long max_drag_header_off_y_ = 20;
  guint pending_native_move_id_ = 0;
  GFileMonitor* config_monitor_ = nullptr;
  guint config_sync_timer_id_ = 0;
  bool pending_force_active_refresh_ = false;
  guint reconnect_timer_id_ = 0;
  guint active_panel_refresh_timer_id_ = 0;
  guint shell_events_timer_id_ = 0;
  uint64_t last_shell_event_seq_ = 0;
  bool shell_event_seq_initialized_ = false;
  SystemStatusSyncState last_system_status_{};
  std::shared_ptr<std::atomic<bool>> alive_token_;
  std::mutex pending_sys_mu_;
  std::string pending_sys_json_;
  std::atomic<bool> pending_sys_idle_queued_{false};
  GtkCssProvider* accent_css_provider_ = nullptr;
  HWND single_instance_hwnd_ = nullptr;
};

}  // namespace winome::settings
