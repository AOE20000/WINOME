// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Clean-room GNOME Settings window built on AdwApplicationWindow +
// AdwNavigationSplitView (libadwaita LGPL-2.1-or-later).

#include "settings-window.h"
#include "shell-touch-compat.h"

#include "panel-registry.h"
#include "host-utils.h"
#include "plugin-ui-adw.h"
#include "shell-client.h"
#include "winome-fonts.h"

#include <adwaita.h>
#include <dwmapi.h>
#include <gdk/win32/gdkwin32.h>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace winome::settings {
namespace {

constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
constexpr wchar_t kSingleInstanceClassName[] =
    L"WINOME_Settings_SingleInstance_Wnd";
constexpr ULONG_PTR kSingleInstanceCopyDataMagic = 0x57494E53u;  // 'WINS'
constexpr UINT kShellSettingsEventMsg = WM_APP + 0x51;

GtkWidget* find_scrolled_window_recursive(GtkWidget* root) {
  if (root == nullptr)
    return nullptr;
  if (GTK_IS_SCROLLED_WINDOW(root))
    return root;
  for (GtkWidget* child = gtk_widget_get_first_child(root); child != nullptr;
       child = gtk_widget_get_next_sibling(child)) {
    if (GtkWidget* found = find_scrolled_window_recursive(child))
      return found;
  }
  return nullptr;
}

double capture_panel_vscroll(GtkWidget* panel_widget) {
  GtkWidget* sw = find_scrolled_window_recursive(panel_widget);
  if (sw == nullptr)
    return 0.0;
  GtkAdjustment* vadj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(sw));
  return vadj != nullptr ? gtk_adjustment_get_value(vadj) : 0.0;
}

struct RestoreScrollPayload {
  GtkWidget* panel_widget = nullptr;
  double vscroll = 0.0;
  std::shared_ptr<std::atomic<bool>> alive;
};

gboolean on_restore_panel_scroll_idle(gpointer ud) {
  std::unique_ptr<RestoreScrollPayload> p(static_cast<RestoreScrollPayload*>(ud));
  if (!p || !p->alive || !p->alive->load(std::memory_order_acquire) ||
      p->panel_widget == nullptr) {
    return G_SOURCE_REMOVE;
  }
  if (GtkWidget* sw = find_scrolled_window_recursive(p->panel_widget)) {
    if (GtkAdjustment* vadj =
            gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(sw))) {
      const double upper = gtk_adjustment_get_upper(vadj);
      const double page = gtk_adjustment_get_page_size(vadj);
      const double max_v = std::max(0.0, upper - page);
      gtk_adjustment_set_value(vadj, std::clamp(p->vscroll, 0.0, max_v));
    }
  }
  g_object_unref(p->panel_widget);
  return G_SOURCE_REMOVE;
}

bool panel_embeds_plugin_slot(const std::string& panel_id,
                              const std::vector<PluginUiSlotSpec>& slots) {
  if (panel_id.rfind("plugin-panel:", 0) == 0 || panel_id == "extensions")
    return true;
  const std::string group_slot = "settings.group:" + panel_id;
  for (const auto& s : slots) {
    if (s.slot == group_slot || s.slot == "settings.prefs")
      return true;
  }
  return false;
}

std::string to_lower_ascii(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char ch : s)
    out.push_back(static_cast<char>(std::tolower(ch)));
  return out;
}

bool windows_prefers_dark_apps() {
  DWORD val = 1;
  DWORD sz = sizeof(val);
  if (RegGetValueW(
          HKEY_CURRENT_USER,
          L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
          L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val,
          &sz) == ERROR_SUCCESS) {
    return val == 0;
  }
  return true;
}

GtkWidget* make_sidebar_row(const PanelDescriptor& desc, SettingsContext* ctx) {
  GtkWidget* row = gtk_list_box_row_new();
  g_object_set_data_full(G_OBJECT(row), "panel-id", g_strdup(desc.id.c_str()),
                         g_free);

  GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_widget_set_margin_start(box, 8);
  gtk_widget_set_margin_end(box, 8);
  gtk_widget_set_margin_top(box, 8);
  gtk_widget_set_margin_bottom(box, 8);

  GtkWidget* icon = gtk_image_new_from_icon_name(desc.icon_name.c_str());
  gtk_image_set_pixel_size(GTK_IMAGE(icon), 16);
  gtk_box_append(GTK_BOX(box), icon);

  GtkWidget* label =
      gtk_label_new(ctx->tr(desc.title_en.c_str(), desc.title_zh.c_str()));
  gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
  gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
  gtk_widget_set_hexpand(label, TRUE);
  gtk_box_append(GTK_BOX(box), label);

  if (!desc.native_implemented) {
    GtkWidget* ext = gtk_image_new_from_icon_name("adw-external-link-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(ext), 12);
    gtk_widget_add_css_class(ext, "dim-label");
    gtk_box_append(GTK_BOX(box), ext);
  }

  gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
  return row;
}

void sidebar_header_func(GtkListBoxRow* row,
                         GtkListBoxRow* before,
                         gpointer /*ud*/) {
  if (before == nullptr) {
    gtk_list_box_row_set_header(row, nullptr);
    return;
  }
  const char* cur_id =
      static_cast<const char*>(g_object_get_data(G_OBJECT(row), "panel-id"));
  const char* prev_id =
      static_cast<const char*>(g_object_get_data(G_OBJECT(before), "panel-id"));
  const PanelDescriptor* cur = cur_id != nullptr ? find_panel(cur_id) : nullptr;
  const PanelDescriptor* prev =
      prev_id != nullptr ? find_panel(prev_id) : nullptr;

  if (cur != nullptr && prev != nullptr && cur->section != prev->section) {
    GtkWidget* sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_set_margin_top(sep, 4);
    gtk_widget_set_margin_bottom(sep, 4);
    gtk_list_box_row_set_header(row, sep);
  } else {
    gtk_list_box_row_set_header(row, nullptr);
  }
}

}  // namespace

SettingsWindow::SettingsWindow(AdwApplication* app, SettingsContext* ctx)
    : ctx_(ctx), alive_token_(std::make_shared<std::atomic<bool>>(true)) {
  ctx_->show_toast = [this](const std::string& msg) { show_toast(msg); };
  ctx_->sync_theme = [this]() { sync_theme(); };
  ctx_->sync_language = [this]() { sync_language(); };
  ctx_->select_panel = [this](const std::string& id) { select_panel(id); };
  build_ui(app);
  sync_theme();
  register_single_instance_window();
  start_config_sync_monitor();
  bind_system_worker_events();
  init_shell_event_cursor_if_needed();
  ensure_reconnect_timer_if_offline();
}

SettingsWindow::~SettingsWindow() {
  if (alive_token_)
    alive_token_->store(false, std::memory_order_release);
  if (ctx_ != nullptr) {
    std::lock_guard<std::mutex> lk(ctx_->worker_event_mu);
    ctx_->on_system_worker_event = nullptr;
  }
  destroy_single_instance_window();
  if (pending_native_move_id_ != 0) {
    g_source_remove(pending_native_move_id_);
    pending_native_move_id_ = 0;
  }
  if (config_sync_timer_id_ != 0) {
    g_source_remove(config_sync_timer_id_);
    config_sync_timer_id_ = 0;
  }
  if (reconnect_timer_id_ != 0) {
    g_source_remove(reconnect_timer_id_);
    reconnect_timer_id_ = 0;
  }
  if (active_panel_refresh_timer_id_ != 0) {
    g_source_remove(active_panel_refresh_timer_id_);
    active_panel_refresh_timer_id_ = 0;
  }
  if (shell_events_timer_id_ != 0) {
    g_source_remove(shell_events_timer_id_);
    shell_events_timer_id_ = 0;
  }
  if (accent_css_provider_ != nullptr) {
    if (GdkDisplay* disp = gdk_display_get_default()) {
      gtk_style_context_remove_provider_for_display(
          disp, GTK_STYLE_PROVIDER(accent_css_provider_));
    }
    g_object_unref(accent_css_provider_);
    accent_css_provider_ = nullptr;
  }
  if (config_monitor_ != nullptr) {
    g_file_monitor_cancel(config_monitor_);
    g_object_unref(config_monitor_);
    config_monitor_ = nullptr;
  }
}

namespace {

HWND hwnd_for_gtk_window(GtkWidget* window) {
  if (window == nullptr || !gtk_widget_get_realized(window))
    return nullptr;
  GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(window));
  if (surf == nullptr || !GDK_IS_WIN32_SURFACE(surf))
    return nullptr;
  return gdk_win32_surface_get_handle(surf);
}

bool is_interactive_header_child(GtkWidget* header, double x, double y) {
  GtkWidget* picked = gtk_widget_pick(header, x, y, GTK_PICK_DEFAULT);
  for (GtkWidget* w = picked; w != nullptr && w != header;
       w = gtk_widget_get_parent(w)) {
    if (GTK_IS_BUTTON(w) || GTK_IS_EDITABLE(w) || GTK_IS_WINDOW_CONTROLS(w) ||
        GTK_IS_MENU_BUTTON(w) || GTK_IS_POPOVER(w) || GTK_IS_SWITCH(w)) {
      return true;
    }
  }
  return false;
}

}  // namespace

void SettingsWindow::build_ui(AdwApplication* app) {
  window_ = adw_application_window_new(GTK_APPLICATION(app));
  gtk_window_set_title(GTK_WINDOW(window_),
                       ctx_->tr("Settings", "设置"));
  gtk_window_set_default_size(GTK_WINDOW(window_), 960, 680);
  gtk_widget_set_size_request(window_, 360, 420);
  winome::fonts::apply_to_widget(window_);
  winome::enable_gtk_window_touch_compat(window_);

  g_signal_connect(window_, "realize", G_CALLBACK(on_window_realize), this);
  g_signal_connect(window_, "map", G_CALLBACK(on_window_map), this);
  g_signal_connect(window_, "notify::is-active",
                   G_CALLBACK(on_window_is_active_changed), this);

  // Capture clicks while unmaximized so cached normal bounds stay fresh right
  // before the user maximizes the window.
  GtkGesture* click_cap = gtk_gesture_click_new();
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click_cap),
                                             GTK_PHASE_CAPTURE);
  g_signal_connect(click_cap, "pressed", G_CALLBACK(on_window_pressed_capture),
                   this);
  gtk_widget_add_controller(window_, GTK_EVENT_CONTROLLER(click_cap));

  // Outer toast overlay -> AdwNavigationSplitView (authentic GNOME Settings 45-51)
  toast_overlay_ = adw_toast_overlay_new();
  split_view_ = adw_navigation_split_view_new();
  adw_navigation_split_view_set_min_sidebar_width(
      ADW_NAVIGATION_SPLIT_VIEW(split_view_), 220.0);
  adw_navigation_split_view_set_max_sidebar_width(
      ADW_NAVIGATION_SPLIT_VIEW(split_view_), 280.0);
  adw_toast_overlay_set_child(ADW_TOAST_OVERLAY(toast_overlay_), split_view_);
  adw_application_window_set_content(ADW_APPLICATION_WINDOW(window_),
                                     toast_overlay_);

  // Responsive collapse under 640sp (matches GNOME Control Center breakpoint)
  AdwBreakpointCondition* cond =
      adw_breakpoint_condition_parse("max-width: 640sp");
  AdwBreakpoint* bp = adw_breakpoint_new(cond);
  GValue val_true = G_VALUE_INIT;
  g_value_init(&val_true, G_TYPE_BOOLEAN);
  g_value_set_boolean(&val_true, TRUE);
  adw_breakpoint_add_setter(bp, G_OBJECT(split_view_), "collapsed", &val_true);
  g_value_unset(&val_true);
  adw_application_window_add_breakpoint(ADW_APPLICATION_WINDOW(window_), bp);

  // ---- Sidebar AdwNavigationPage ----
  GtkWidget* sidebar_toolbar = adw_toolbar_view_new();
  GtkWidget* sidebar_header = adw_header_bar_new();
  search_button_ = gtk_toggle_button_new();
  gtk_button_set_icon_name(GTK_BUTTON(search_button_), "system-search-symbolic");
  gtk_widget_set_tooltip_text(search_button_,
                              ctx_->tr("Search Settings", "搜索设置"));
  g_signal_connect(search_button_, "toggled", G_CALLBACK(on_search_toggled),
                   this);
  adw_header_bar_pack_start(ADW_HEADER_BAR(sidebar_header), search_button_);
  attach_header_drag_fix(sidebar_header);
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(sidebar_toolbar),
                               sidebar_header);

  search_bar_ = gtk_search_bar_new();
  search_entry_ = gtk_search_entry_new();
  gtk_search_entry_set_placeholder_text(
      GTK_SEARCH_ENTRY(search_entry_),
      ctx_->tr("Search panels…", "搜索设置面板…"));
  gtk_search_bar_set_child(GTK_SEARCH_BAR(search_bar_), search_entry_);
  gtk_search_bar_connect_entry(GTK_SEARCH_BAR(search_bar_),
                               GTK_EDITABLE(search_entry_));
  gtk_search_bar_set_key_capture_widget(GTK_SEARCH_BAR(search_bar_), window_);
  g_signal_connect(search_entry_, "search-changed",
                   G_CALLBACK(on_search_changed), this);
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(sidebar_toolbar), search_bar_);

  sidebar_list_ = gtk_list_box_new();
  gtk_widget_add_css_class(sidebar_list_, "navigation-sidebar");
  gtk_list_box_set_selection_mode(GTK_LIST_BOX(sidebar_list_),
                                  GTK_SELECTION_SINGLE);
  gtk_list_box_set_header_func(GTK_LIST_BOX(sidebar_list_), sidebar_header_func,
                               nullptr, nullptr);
  for (const auto& panel : registered_panels()) {
    gtk_list_box_append(GTK_LIST_BOX(sidebar_list_),
                        make_sidebar_row(panel, ctx_));
  }
  g_signal_connect(sidebar_list_, "row-selected", G_CALLBACK(on_row_selected),
                   this);

  GtkWidget* sidebar_scroll = gtk_scrolled_window_new();
  winome::configure_touch_scrolled_window(sidebar_scroll, -1);
  gtk_scrolled_window_set_propagate_natural_width(
      GTK_SCROLLED_WINDOW(sidebar_scroll), FALSE);
  gtk_scrolled_window_set_propagate_natural_height(
      GTK_SCROLLED_WINDOW(sidebar_scroll), FALSE);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sidebar_scroll),
                                sidebar_list_);
  adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(sidebar_toolbar),
                               sidebar_scroll);

  AdwNavigationPage* sidebar_nav = adw_navigation_page_new(
      sidebar_toolbar, ctx_->tr("Settings", "设置"));
  sidebar_page_ = GTK_WIDGET(sidebar_nav);
  adw_navigation_split_view_set_sidebar(ADW_NAVIGATION_SPLIT_VIEW(split_view_),
                                        sidebar_nav);

  // ---- Content AdwNavigationPage ----
  GtkWidget* content_toolbar = adw_toolbar_view_new();
  GtkWidget* content_header = adw_header_bar_new();
  attach_header_drag_fix(content_header);
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(content_toolbar),
                               content_header);

  content_stack_ = gtk_stack_new();
  gtk_stack_set_transition_type(GTK_STACK(content_stack_),
                                GTK_STACK_TRANSITION_TYPE_CROSSFADE);
  adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(content_toolbar),
                               content_stack_);

  AdwNavigationPage* content_nav =
      adw_navigation_page_new(content_toolbar, ctx_->tr("Appearance", "外观"));
  content_page_ = GTK_WIDGET(content_nav);
  adw_navigation_split_view_set_content(ADW_NAVIGATION_SPLIT_VIEW(split_view_),
                                        content_nav);

  // Mount plugin-contributed top-level settings panels (`settings.panel`) from
  // pre-fetched cache (or asynchronously once startup bootstrap completes).
  mount_plugin_panel_slots();
}

void SettingsWindow::mount_plugin_panel_slots() {
  if (ctx_ == nullptr || !ctx_->shell_online || sidebar_list_ == nullptr ||
      content_stack_ == nullptr) {
    return;
  }
  if (!ctx_->plugin_slots_loaded) {
    std::vector<PluginUiSlotSpec> fetched;
    if (query_plugin_ui_slots(&fetched)) {
      ctx_->cached_plugin_slots = std::move(fetched);
      ctx_->plugin_slots_loaded = true;
    } else {
      return;
    }
  }
  auto emit_cb = [ctx = ctx_](const std::string& pid,
                              const std::string& slot,
                              const std::string& wid,
                              const std::string& ev,
                              const std::string& val_json) {
    const bool ok = send_plugin_ui_event(pid, slot, wid, ev, val_json);
    if (!ok && ctx && ctx->show_toast) {
      ctx->show_toast(ctx->tr("Extension is not running", "扩展当前未运行"));
    }
  };
  for (const auto& ps : ctx_->cached_plugin_slots) {
    if (ps.slot != "settings.panel" || ps.widgets.empty())
      continue;
    PanelDescriptor pdesc;
    pdesc.id = "plugin-panel:" + ps.key;
    if (gtk_stack_get_child_by_name(GTK_STACK(content_stack_),
                                    pdesc.id.c_str()) != nullptr) {
      continue;
    }
    const std::string raw_title = ps.title.empty() ? ps.plugin_id : ps.title;
    pdesc.title_en = winome::i18n::resolve_text_tokens(raw_title);
    pdesc.title_zh = pdesc.title_en;
    pdesc.icon_name = ps.icon.empty() ? "application-x-addon-symbolic" : ps.icon;
    pdesc.keywords = ps.plugin_id + " " + pdesc.title_en + " extension plugin";
    pdesc.section = PanelSection::System;
    pdesc.native_implemented = true;

    GtkWidget* row = make_sidebar_row(pdesc, ctx_);
    g_object_set_data_full(
        G_OBJECT(row), "panel-id", g_strdup(pdesc.id.c_str()), g_free);
    g_object_set_data_full(
        G_OBJECT(row), "plugin-panel-title",
        g_strdup(pdesc.title_en.c_str()), g_free);
    gtk_list_box_append(GTK_LIST_BOX(sidebar_list_), row);

    GtkWidget* page = adw_preferences_page_new();
    append_plugin_slot_to_preferences_page(
        ADW_PREFERENCES_PAGE(page), ps, emit_cb);
    gtk_stack_add_named(GTK_STACK(content_stack_), page, pdesc.id.c_str());
  }
}

void SettingsWindow::sync_plugin_panel_slots() {
  if (ctx_ == nullptr || sidebar_list_ == nullptr || content_stack_ == nullptr)
    return;
  // Remove previously mounted dynamic `plugin-panel:*` sidebar rows and stack
  // pages before remounting from fresh `cached_plugin_slots`.
  std::vector<GtkWidget*> stale_rows;
  for (GtkWidget* row = gtk_widget_get_first_child(sidebar_list_);
       row != nullptr; row = gtk_widget_get_next_sibling(row)) {
    const char* rid =
        static_cast<const char*>(g_object_get_data(G_OBJECT(row), "panel-id"));
    if (rid != nullptr && std::string(rid).rfind("plugin-panel:", 0) == 0)
      stale_rows.push_back(row);
  }
  g_signal_handlers_block_by_func(sidebar_list_,
                                  reinterpret_cast<gpointer>(on_row_selected),
                                  this);
  for (GtkWidget* row : stale_rows)
    gtk_list_box_remove(GTK_LIST_BOX(sidebar_list_), row);

  std::vector<GtkWidget*> stale_pages;
  for (GtkWidget* child = gtk_widget_get_first_child(content_stack_);
       child != nullptr; child = gtk_widget_get_next_sibling(child)) {
    const char* cname = gtk_stack_page_get_name(
        gtk_stack_get_page(GTK_STACK(content_stack_), child));
    if (cname != nullptr && std::string(cname).rfind("plugin-panel:", 0) == 0)
      stale_pages.push_back(child);
  }
  for (GtkWidget* page : stale_pages)
    gtk_stack_remove(GTK_STACK(content_stack_), page);

  mount_plugin_panel_slots();

  // Re-sync sidebar selection cleanly (fallback to Appearance if active plugin
  // panel was removed).
  if (active_panel_id_.rfind("plugin-panel:", 0) == 0 &&
      gtk_stack_get_child_by_name(GTK_STACK(content_stack_),
                                  active_panel_id_.c_str()) == nullptr) {
    active_panel_id_ = "appearance";
  }
  for (GtkWidget* row = gtk_widget_get_first_child(sidebar_list_);
       row != nullptr; row = gtk_widget_get_next_sibling(row)) {
    const char* rid =
        static_cast<const char*>(g_object_get_data(G_OBJECT(row), "panel-id"));
    if (rid != nullptr && active_panel_id_ == rid) {
      gtk_list_box_select_row(GTK_LIST_BOX(sidebar_list_),
                              GTK_LIST_BOX_ROW(row));
      break;
    }
  }
  g_signal_handlers_unblock_by_func(sidebar_list_,
                                    reinterpret_cast<gpointer>(on_row_selected),
                                    this);
}

bool SettingsWindow::try_activate_existing_instance(
    const std::string& panel_id) {
  HWND existing = FindWindowW(kSingleInstanceClassName, nullptr);
  if (existing == nullptr || !IsWindow(existing))
    return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(existing, &pid);
  if (pid != 0)
    AllowSetForegroundWindow(pid);

  COPYDATASTRUCT cds{};
  cds.dwData = kSingleInstanceCopyDataMagic;
  cds.cbData = static_cast<DWORD>(panel_id.size());
  cds.lpData = panel_id.empty() ? nullptr
                                : const_cast<char*>(panel_id.data());
  DWORD_PTR res = 0;
  const LRESULT ok = SendMessageTimeoutW(
      existing, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
      SMTO_ABORTIFHUNG | SMTO_NORMAL, 1500, &res);
  return ok != 0 && res != 0;
}

LRESULT CALLBACK SettingsWindow::single_instance_wnd_proc(HWND hwnd,
                                                          UINT msg,
                                                          WPARAM wp,
                                                          LPARAM lp) {
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    return TRUE;
  }
  auto* self = reinterpret_cast<SettingsWindow*>(
      GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (self != nullptr && msg == kShellSettingsEventMsg) {
    self->schedule_shell_event_poll();
    return 1;
  }
  if (self != nullptr && msg == WM_COPYDATA) {
    const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lp);
    if (cds != nullptr && cds->dwData == kSingleInstanceCopyDataMagic) {
      std::string requested_panel;
      if (cds->lpData != nullptr && cds->cbData > 0 && cds->cbData <= 256) {
        requested_panel.assign(static_cast<const char*>(cds->lpData),
                               cds->cbData);
      }
      self->refresh_live_connection();
      if (!requested_panel.empty())
        self->select_panel(requested_panel);
      self->present_and_raise();
      return 1;
    }
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

void SettingsWindow::register_single_instance_window() {
  if (ctx_ == nullptr || ctx_->self_test_mode || single_instance_hwnd_ != nullptr)
    return;
  HINSTANCE hinst = GetModuleHandleW(nullptr);
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = &SettingsWindow::single_instance_wnd_proc;
  wc.hInstance = hinst;
  wc.lpszClassName = kSingleInstanceClassName;
  RegisterClassExW(&wc);
  single_instance_hwnd_ = CreateWindowExW(
      0, kSingleInstanceClassName, L"WINOME Settings IPC", 0, 0, 0, 0, 0,
      nullptr, nullptr, hinst, this);
}

void SettingsWindow::destroy_single_instance_window() {
  if (single_instance_hwnd_ != nullptr) {
    DestroyWindow(single_instance_hwnd_);
    single_instance_hwnd_ = nullptr;
  }
}

void SettingsWindow::apply_async_bootstrap(
    const WinomeConfig& live_cfg,
    bool has_live_cfg,
    bool shell_online,
    bool worker_connected,
    const WorkerServiceInfo& worker_info,
    std::vector<PluginUiSlotSpec> plugin_slots,
    bool slots_loaded) {
  if (ctx_ == nullptr)
    return;
  const std::string before = winome::serialize_config(ctx_->config, false);
  const bool prev_shell = ctx_->shell_online;
  const bool prev_worker = ctx_->system_worker_connected;

  ctx_->bootstrap_in_flight = false;
  ctx_->shell_online = shell_online;
  ctx_->system_worker_connected = worker_connected;
  if (worker_connected)
    ctx_->system_worker_info = worker_info;
  if (slots_loaded) {
    ctx_->cached_plugin_slots = std::move(plugin_slots);
    ctx_->plugin_slots_loaded = true;
  }

  bool cfg_changed = false;
  if (has_live_cfg) {
    const std::string after = winome::serialize_config(live_cfg, false);
    if (after != before) {
      ctx_->config = live_cfg;
      cfg_changed = true;
    }
  }

  mount_plugin_panel_slots();
  init_shell_event_cursor_if_needed();
  ensure_reconnect_timer_if_offline();

  const bool conn_changed =
      (prev_shell != ctx_->shell_online) ||
      (prev_worker != ctx_->system_worker_connected);
  if (!cfg_changed && !conn_changed && !slots_loaded)
    return;

  if (cfg_changed)
    sync_theme();

  if (content_stack_ != nullptr && (cfg_changed || conn_changed ||
      (slots_loaded && !ctx_->cached_plugin_slots.empty()))) {
    std::vector<GtkWidget*> to_remove;
    for (GtkWidget* child = gtk_widget_get_first_child(content_stack_);
         child != nullptr; child = gtk_widget_get_next_sibling(child)) {
      const char* cname =
          gtk_stack_page_get_name(gtk_stack_get_page(GTK_STACK(content_stack_), child));
      if (cname != nullptr && std::string(cname).rfind("plugin-panel:", 0) == 0)
        continue;
      to_remove.push_back(child);
    }
    for (GtkWidget* w : to_remove)
      gtk_stack_remove(GTK_STACK(content_stack_), w);
    if (!active_panel_id_.empty())
      select_panel(active_panel_id_);
  }
}

void SettingsWindow::ensure_panel_loaded(const std::string& id) {
  if (gtk_stack_get_child_by_name(GTK_STACK(content_stack_), id.c_str()) !=
      nullptr) {
    return;
  }
  const PanelDescriptor* desc = find_panel(id);
  if (desc == nullptr)
    return;
  GtkWidget* widget = create_panel_widget(*desc, ctx_);
  gtk_stack_add_named(GTK_STACK(content_stack_), widget, desc->id.c_str());
}

bool SettingsWindow::select_panel(const std::string& panel_id) {
  if (panel_id.rfind("plugin-panel:", 0) == 0 &&
      gtk_stack_get_child_by_name(GTK_STACK(content_stack_),
                                  panel_id.c_str()) != nullptr) {
    gtk_stack_set_visible_child_name(GTK_STACK(content_stack_),
                                     panel_id.c_str());
    active_panel_id_ = panel_id;
    for (GtkWidget* child = gtk_widget_get_first_child(sidebar_list_);
         child != nullptr; child = gtk_widget_get_next_sibling(child)) {
      if (!GTK_IS_LIST_BOX_ROW(child))
        continue;
      const char* rid = static_cast<const char*>(
          g_object_get_data(G_OBJECT(child), "panel-id"));
      if (rid != nullptr && panel_id == rid) {
        const char* ptitle = static_cast<const char*>(
            g_object_get_data(G_OBJECT(child), "plugin-panel-title"));
        if (ptitle != nullptr)
          adw_navigation_page_set_title(ADW_NAVIGATION_PAGE(content_page_),
                                        ptitle);
        if (gtk_list_box_get_selected_row(GTK_LIST_BOX(sidebar_list_)) !=
            GTK_LIST_BOX_ROW(child)) {
          gtk_list_box_select_row(GTK_LIST_BOX(sidebar_list_),
                                  GTK_LIST_BOX_ROW(child));
        }
        break;
      }
    }
    adw_navigation_split_view_set_show_content(
        ADW_NAVIGATION_SPLIT_VIEW(split_view_), TRUE);
    return true;
  }

  const std::string norm = normalize_panel_id(panel_id);
  const PanelDescriptor* desc = find_panel(norm);
  if (desc == nullptr)
    desc = find_panel("appearance");
  if (desc == nullptr)
    return false;

  ensure_panel_loaded(desc->id);
  gtk_stack_set_visible_child_name(GTK_STACK(content_stack_), desc->id.c_str());
  adw_navigation_page_set_title(
      ADW_NAVIGATION_PAGE(content_page_),
      ctx_->tr(desc->title_en.c_str(), desc->title_zh.c_str()));
  active_panel_id_ = desc->id;

  // Sync sidebar highlight without recursion loop.
  for (GtkWidget* child = gtk_widget_get_first_child(sidebar_list_);
       child != nullptr; child = gtk_widget_get_next_sibling(child)) {
    if (!GTK_IS_LIST_BOX_ROW(child))
      continue;
    const char* rid =
        static_cast<const char*>(g_object_get_data(G_OBJECT(child), "panel-id"));
    if (rid != nullptr && desc->id == rid) {
      if (gtk_list_box_get_selected_row(GTK_LIST_BOX(sidebar_list_)) !=
          GTK_LIST_BOX_ROW(child)) {
        gtk_list_box_select_row(GTK_LIST_BOX(sidebar_list_),
                                GTK_LIST_BOX_ROW(child));
      }
      break;
    }
  }
  adw_navigation_split_view_set_show_content(
      ADW_NAVIGATION_SPLIT_VIEW(split_view_), TRUE);
  return true;
}

void SettingsWindow::sync_theme() {
  AdwStyleManager* sm = adw_style_manager_get_default();
  if (ctx_->config.shell_theme_mode == "light") {
    adw_style_manager_set_color_scheme(sm, ADW_COLOR_SCHEME_FORCE_LIGHT);
  } else if (ctx_->config.shell_theme_mode == "dark") {
    adw_style_manager_set_color_scheme(sm, ADW_COLOR_SCHEME_FORCE_DARK);
  } else {
    adw_style_manager_set_color_scheme(
        sm, windows_prefers_dark_apps() ? ADW_COLOR_SCHEME_FORCE_DARK
                                        : ADW_COLOR_SCHEME_FORCE_LIGHT);
  }

  // When Follow Windows Accent is ON, let libadwaita 1.6+'s native Win32
  // accent portal map Windows' accent to GNOME's curated 9-color Adwaita
  // palette (matching WINOME Shell's winome_shell_snap_accent_to_gnome_palette).
  // When Follow Windows Accent is OFF (default), explicitly pin Settings to
  // stock GNOME Adwaita Blue so it does NOT follow Windows' accent by default.
  if (accent_css_provider_ == nullptr) {
    accent_css_provider_ = gtk_css_provider_new();
    if (GdkDisplay* disp = gdk_display_get_default()) {
      gtk_style_context_add_provider_for_display(
          disp, GTK_STYLE_PROVIDER(accent_css_provider_),
          GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }
  }
  if (ctx_->config.follow_windows_accent) {
    gtk_css_provider_load_from_string(accent_css_provider_, "");
  } else {
    const gboolean dark = adw_style_manager_get_dark(sm);
    GdkRGBA bg{};
    GdkRGBA fg{};
    adw_accent_color_to_rgba(ADW_ACCENT_COLOR_BLUE, &bg);
    adw_accent_color_to_standalone_rgba(ADW_ACCENT_COLOR_BLUE, dark, &fg);
    auto to_u8 = [](float v) -> int {
      return std::clamp(static_cast<int>(std::lround(v * 255.0f)), 0, 255);
    };
    char css[384];
    std::snprintf(
        css, sizeof(css),
        ":root {\n"
        "  --accent-bg-color: rgb(%d, %d, %d);\n"
        "  --accent-fg-color: #ffffff;\n"
        "  --accent-color: rgb(%d, %d, %d);\n"
        "}\n",
        to_u8(bg.red), to_u8(bg.green), to_u8(bg.blue),
        to_u8(fg.red), to_u8(fg.green), to_u8(fg.blue));
    gtk_css_provider_load_from_string(accent_css_provider_, css);
  }

  apply_dwm_dark_frame();
}

void SettingsWindow::apply_dwm_dark_frame() {
  if (window_ == nullptr || !gtk_widget_get_realized(window_))
    return;
  GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(window_));
  if (surf == nullptr || !GDK_IS_WIN32_SURFACE(surf))
    return;
  HWND hwnd = gdk_win32_surface_get_handle(surf);
  if (hwnd == nullptr)
    return;
  AdwStyleManager* sm = adw_style_manager_get_default();
  const BOOL dark = adw_style_manager_get_dark(sm) ? TRUE : FALSE;
  DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &dark, sizeof(dark));
}

void SettingsWindow::present_and_raise() {
  if (window_ == nullptr)
    return;
  gtk_window_present(GTK_WINDOW(window_));
  HWND hwnd = hwnd_for_gtk_window(window_);
  if (hwnd != nullptr && IsWindow(hwnd)) {
    if (IsIconic(hwnd))
      ShowWindow(hwnd, SW_RESTORE);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
  }
}

void SettingsWindow::show_toast(const std::string& message) {
  if (toast_overlay_ == nullptr || message.empty())
    return;
  AdwToast* toast = adw_toast_new(message.c_str());
  adw_toast_set_timeout(toast, 2);
  adw_toast_overlay_add_toast(ADW_TOAST_OVERLAY(toast_overlay_), toast);
}

size_t SettingsWindow::instantiate_all_panels_for_test() {
  size_t count = 0;
  for (const auto& panel : registered_panels()) {
    ensure_panel_loaded(panel.id);
    select_panel(panel.id);
    ++count;
  }
  return count;
}

void SettingsWindow::on_row_selected(GtkListBox* /*box*/,
                                     GtkListBoxRow* row,
                                     gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self == nullptr || row == nullptr)
    return;
  const char* pid =
      static_cast<const char*>(g_object_get_data(G_OBJECT(row), "panel-id"));
  if (pid != nullptr && self->active_panel_id_ != pid)
    self->select_panel(pid);
}

void SettingsWindow::on_search_changed(GtkSearchEntry* entry, gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self == nullptr)
    return;
  const char* raw = gtk_editable_get_text(GTK_EDITABLE(entry));
  const std::string needle = to_lower_ascii(raw != nullptr ? raw : "");

  for (GtkWidget* child = gtk_widget_get_first_child(self->sidebar_list_);
       child != nullptr; child = gtk_widget_get_next_sibling(child)) {
    if (!GTK_IS_LIST_BOX_ROW(child))
      continue;
    if (needle.empty()) {
      gtk_widget_set_visible(child, TRUE);
      continue;
    }
    const char* rid =
        static_cast<const char*>(g_object_get_data(G_OBJECT(child), "panel-id"));
    const PanelDescriptor* desc = rid != nullptr ? find_panel(rid) : nullptr;
    if (desc == nullptr) {
      gtk_widget_set_visible(child, FALSE);
      continue;
    }
    const bool match =
        to_lower_ascii(desc->id).find(needle) != std::string::npos ||
        to_lower_ascii(desc->title_en).find(needle) != std::string::npos ||
        desc->title_zh.find(needle) != std::string::npos ||
        to_lower_ascii(desc->keywords).find(needle) != std::string::npos;
    gtk_widget_set_visible(child, match ? TRUE : FALSE);
  }
}

void SettingsWindow::on_search_toggled(GtkToggleButton* btn, gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self == nullptr)
    return;
  const gboolean active = gtk_toggle_button_get_active(btn);
  gtk_search_bar_set_search_mode(GTK_SEARCH_BAR(self->search_bar_), active);
  if (active)
    gtk_widget_grab_focus(self->search_entry_);
}

void SettingsWindow::on_window_realize(GtkWidget* /*widget*/, gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self != nullptr)
    self->apply_dwm_dark_frame();
}

void SettingsWindow::on_window_map(GtkWidget* /*widget*/, gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self != nullptr)
    self->cache_normal_geometry();
}

void SettingsWindow::on_window_pressed_capture(GtkGestureClick* /*gesture*/,
                                               int /*n_press*/,
                                               double /*x*/,
                                               double /*y*/,
                                               gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self != nullptr)
    self->cache_normal_geometry();
}

void SettingsWindow::attach_header_drag_fix(GtkWidget* header) {
  GtkGesture* drag = gtk_gesture_drag_new();
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), GDK_BUTTON_PRIMARY);
  gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(drag),
                                             GTK_PHASE_CAPTURE);
  g_signal_connect(drag, "drag-begin", G_CALLBACK(on_header_drag_begin), this);
  g_signal_connect(drag, "drag-update", G_CALLBACK(on_header_drag_update),
                   this);
  g_signal_connect(drag, "drag-end", G_CALLBACK(on_header_drag_end), this);
  gtk_widget_add_controller(header, GTK_EVENT_CONTROLLER(drag));
}

void SettingsWindow::cache_normal_geometry() {
  HWND hwnd = hwnd_for_gtk_window(window_);
  if (hwnd == nullptr || IsZoomed(hwnd) || IsIconic(hwnd) ||
      !IsWindowVisible(hwnd)) {
    return;
  }
  RECT wr{};
  if (!GetWindowRect(hwnd, &wr))
    return;
  const long hwnd_w = wr.right - wr.left;
  const long hwnd_h = wr.bottom - wr.top;
  if (hwnd_w < 200 || hwnd_h < 200)
    return;

  const UINT dpi = GetDpiForWindow(hwnd);
  const double scale =
      dpi > 0 ? (static_cast<double>(dpi) / 96.0)
              : static_cast<double>(std::max(1, gtk_widget_get_scale_factor(window_)));
  const long vis_w =
      static_cast<long>(std::llround(gtk_widget_get_width(window_) * scale));
  const long vis_h =
      static_cast<long>(std::llround(gtk_widget_get_height(window_) * scale));

  cached_normal_w_ = hwnd_w;
  cached_normal_h_ = hwnd_h;
  if (vis_w > 0 && hwnd_w >= vis_w) {
    cached_shadow_left_ = (hwnd_w - vis_w) / 2;
    cached_shadow_right_ = (hwnd_w - vis_w) - cached_shadow_left_;
  } else {
    cached_shadow_left_ = 0;
    cached_shadow_right_ = 0;
  }
  if (vis_h > 0 && hwnd_h >= vis_h) {
    const long shadow_y = hwnd_h - vis_h;
    // Adwaita CSD shadow is slightly taller on the bottom edge than the top.
    cached_shadow_top_ = (shadow_y * 2) / 5;
  } else {
    cached_shadow_top_ = 0;
  }
  has_cached_normal_ = true;
}

void SettingsWindow::on_header_drag_begin(GtkGestureDrag* gesture,
                                          double start_x,
                                          double start_y,
                                          gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self == nullptr)
    return;
  self->max_drag_armed_ = false;
  self->max_drag_triggered_ = false;

  HWND hwnd = hwnd_for_gtk_window(self->window_);
  if (hwnd == nullptr || !IsZoomed(hwnd)) {
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_DENIED);
    return;
  }

  GtkWidget* header =
      gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
  if (header == nullptr || is_interactive_header_child(header, start_x, start_y)) {
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_DENIED);
    return;
  }

  POINT pt{};
  RECT max_rc{};
  if (!GetCursorPos(&pt) || !GetWindowRect(hwnd, &max_rc))
    return;

  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  RECT work_rc = max_rc;
  if (mon != nullptr && GetMonitorInfoW(mon, &mi))
    work_rc = mi.rcWork;

  const long max_w = std::max<long>(1, work_rc.right - work_rc.left);
  self->max_drag_ratio_x_ = std::clamp(
      static_cast<double>(pt.x - work_rc.left) / static_cast<double>(max_w),
      0.12, 0.88);
  self->max_drag_header_off_y_ =
      std::clamp<long>(pt.y - work_rc.top, 10, 44);
  self->max_drag_armed_ = true;
}

void SettingsWindow::on_header_drag_update(GtkGestureDrag* gesture,
                                           double offset_x,
                                           double offset_y,
                                           gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self == nullptr || !self->max_drag_armed_ || self->max_drag_triggered_)
    return;

  if (std::hypot(offset_x, offset_y) < 8.0)
    return;

  HWND hwnd = hwnd_for_gtk_window(self->window_);
  if (hwnd == nullptr || !IsZoomed(hwnd)) {
    self->max_drag_armed_ = false;
    return;
  }

  // Claim the drag sequence so GtkWindowHandle never invokes GTK4's Win32
  // unmaximize-drag offset bug.
  self->max_drag_triggered_ = true;
  self->max_drag_armed_ = false;
  gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);

  POINT cur_pt{};
  if (!GetCursorPos(&cur_pt))
    return;

  WINDOWPLACEMENT wp{};
  wp.length = sizeof(wp);
  GetWindowPlacement(hwnd, &wp);

  long norm_w = self->has_cached_normal_
                    ? self->cached_normal_w_
                    : (wp.rcNormalPosition.right - wp.rcNormalPosition.left);
  long norm_h = self->has_cached_normal_
                    ? self->cached_normal_h_
                    : (wp.rcNormalPosition.bottom - wp.rcNormalPosition.top);
  if (norm_w < 360) norm_w = 960;
  if (norm_h < 360) norm_h = 680;

  const long sh_l = self->has_cached_normal_ ? self->cached_shadow_left_ : 0;
  const long sh_r = self->has_cached_normal_ ? self->cached_shadow_right_ : 0;
  const long sh_t = self->has_cached_normal_ ? self->cached_shadow_top_ : 0;
  const long vis_w = std::max<long>(360, norm_w - sh_l - sh_r);

  const long target_x =
      cur_pt.x - static_cast<long>(std::llround(self->max_drag_ratio_x_ * vis_w)) -
      sh_l;
  const long target_y = cur_pt.y - self->max_drag_header_off_y_ - sh_t;

  // Pre-update rcNormalPosition (workspace coordinates!) so restoring jumps
  // straight under the cursor in a single frame with zero flash.
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  HMONITOR mon = MonitorFromPoint(cur_pt, MONITOR_DEFAULTTONEAREST);
  RECT work_rc{};
  if (mon != nullptr && GetMonitorInfoW(mon, &mi))
    work_rc = mi.rcWork;
  wp.rcNormalPosition.left = target_x - work_rc.left;
  wp.rcNormalPosition.top = target_y - work_rc.top;
  wp.rcNormalPosition.right = wp.rcNormalPosition.left + norm_w;
  wp.rcNormalPosition.bottom = wp.rcNormalPosition.top + norm_h;
  SetWindowPlacement(hwnd, &wp);

  gtk_window_unmaximize(GTK_WINDOW(self->window_));
  if (IsZoomed(hwnd))
    ShowWindow(hwnd, SW_RESTORE);
  SetWindowPos(hwnd, nullptr, target_x, target_y, norm_w, norm_h,
               SWP_NOZORDER | SWP_NOACTIVATE);
  ReleaseCapture();

  if (self->pending_native_move_id_ != 0)
    g_source_remove(self->pending_native_move_id_);
  self->pending_native_move_id_ = g_idle_add_full(
      G_PRIORITY_HIGH_IDLE, on_begin_native_move_idle, self, nullptr);
}

void SettingsWindow::on_header_drag_end(GtkGestureDrag* /*gesture*/,
                                        double /*offset_x*/,
                                        double /*offset_y*/,
                                        gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self != nullptr) {
    self->max_drag_armed_ = false;
    self->max_drag_triggered_ = false;
  }
}

gboolean SettingsWindow::on_begin_native_move_idle(gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self == nullptr)
    return G_SOURCE_REMOVE;
  self->pending_native_move_id_ = 0;

  // Only enter the native OS drag loop if the primary button is still held.
  if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0)
    return G_SOURCE_REMOVE;

  HWND hwnd = hwnd_for_gtk_window(self->window_);
  if (hwnd == nullptr || IsZoomed(hwnd))
    return G_SOURCE_REMOVE;

  POINT cur_pt{};
  RECT wr{};
  if (GetCursorPos(&cur_pt) && GetWindowRect(hwnd, &wr)) {
    const long norm_w = wr.right - wr.left;
    const long sh_l = self->has_cached_normal_ ? self->cached_shadow_left_ : 0;
    const long sh_r = self->has_cached_normal_ ? self->cached_shadow_right_ : 0;
    const long sh_t = self->has_cached_normal_ ? self->cached_shadow_top_ : 0;
    const long vis_w = std::max<long>(360, norm_w - sh_l - sh_r);
    const long target_x =
        cur_pt.x -
        static_cast<long>(std::llround(self->max_drag_ratio_x_ * vis_w)) - sh_l;
    const long target_y = cur_pt.y - self->max_drag_header_off_y_ - sh_t;
    SetWindowPos(hwnd, nullptr, target_x, target_y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
  }

  ReleaseCapture();
  // Hand off to Windows' native move modal loop so dragging + Aero Snap feel
  // 100% native and stay pinned directly beneath the cursor.
  DefWindowProcW(hwnd, WM_SYSCOMMAND, SC_MOVE | HTCAPTION,
                 MAKELPARAM(cur_pt.x, cur_pt.y));
  return G_SOURCE_REMOVE;
}

void SettingsWindow::rebuild_sidebar_for_language() {
  if (ctx_ == nullptr || sidebar_list_ == nullptr)
    return;
  if (window_ != nullptr)
    gtk_window_set_title(GTK_WINDOW(window_), ctx_->tr("Settings", "设置"));
  if (sidebar_page_ != nullptr) {
    adw_navigation_page_set_title(ADW_NAVIGATION_PAGE(sidebar_page_),
                                  ctx_->tr("Settings", "设置"));
  }
  if (search_button_ != nullptr) {
    gtk_widget_set_tooltip_text(search_button_,
                                ctx_->tr("Search Settings", "搜索设置"));
  }
  if (search_entry_ != nullptr) {
    gtk_search_entry_set_placeholder_text(
        GTK_SEARCH_ENTRY(search_entry_),
        ctx_->tr("Search panels…", "搜索设置面板…"));
  }
  g_signal_handlers_block_by_func(sidebar_list_,
                                  reinterpret_cast<gpointer>(on_row_selected),
                                  this);
  while (GtkWidget* child = gtk_widget_get_first_child(sidebar_list_))
    gtk_list_box_remove(GTK_LIST_BOX(sidebar_list_), child);
  for (const auto& panel : registered_panels()) {
    gtk_list_box_append(GTK_LIST_BOX(sidebar_list_),
                        make_sidebar_row(panel, ctx_));
  }
  mount_plugin_panel_slots();
  for (GtkWidget* child = gtk_widget_get_first_child(sidebar_list_);
       child != nullptr; child = gtk_widget_get_next_sibling(child)) {
    const char* pid =
        static_cast<const char*>(g_object_get_data(G_OBJECT(child), "panel-id"));
    if (pid != nullptr && active_panel_id_ == pid) {
      gtk_list_box_select_row(GTK_LIST_BOX(sidebar_list_),
                              GTK_LIST_BOX_ROW(child));
      break;
    }
  }
  g_signal_handlers_unblock_by_func(sidebar_list_,
                                    reinterpret_cast<gpointer>(on_row_selected),
                                    this);
}

void SettingsWindow::start_config_sync_monitor() {
  if (ctx_ == nullptr || ctx_->self_test_mode)
    return;
  std::wstring dir = winome::app_data_dir();
  if (dir.empty())
    return;
  // Watch the directory rather than the single file handle so atomic
  // write-to-.tmp + MoveFileExW replacements on Windows never miss an event (#16).
  const int need = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(),
                                       static_cast<int>(dir.size()),
                                       nullptr, 0, nullptr, nullptr);
  if (need <= 0)
    return;
  std::string utf8(static_cast<size_t>(need), '\0');
  WideCharToMultiByte(CP_UTF8, 0, dir.c_str(),
                      static_cast<int>(dir.size()), &utf8[0], need,
                      nullptr, nullptr);
  GFile* d = g_file_new_for_path(utf8.c_str());
  if (d == nullptr)
    return;
  config_monitor_ =
      g_file_monitor_directory(d, G_FILE_MONITOR_NONE, nullptr, nullptr);
  g_object_unref(d);
  if (config_monitor_ != nullptr) {
    g_signal_connect(config_monitor_, "changed",
                     G_CALLBACK(on_config_file_changed), this);
  }
}

void SettingsWindow::on_config_file_changed(GFileMonitor* /*monitor*/,
                                            GFile* file,
                                            GFile* other_file,
                                            GFileMonitorEvent event_type,
                                            gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self == nullptr)
    return;
  auto is_config_json = [](GFile* f) -> bool {
    if (f == nullptr)
      return false;
    char* base = g_file_get_basename(f);
    const bool match = (base != nullptr && _stricmp(base, "config.json") == 0);
    g_free(base);
    return match;
  };
  if (!is_config_json(file) && !is_config_json(other_file))
    return;
  if (event_type == G_FILE_MONITOR_EVENT_CHANGED ||
      event_type == G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT ||
      event_type == G_FILE_MONITOR_EVENT_CREATED ||
      event_type == G_FILE_MONITOR_EVENT_MOVED_IN ||
      event_type == G_FILE_MONITOR_EVENT_RENAMED) {
    self->schedule_external_config_refresh(false);
  }
}

void SettingsWindow::on_window_is_active_changed(GObject* obj,
                                                 GParamSpec* /*pspec*/,
                                                 gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self == nullptr || !gtk_window_is_active(GTK_WINDOW(obj)))
    return;
  self->schedule_external_config_refresh(true);
}

void SettingsWindow::schedule_external_config_refresh(bool force_active_panel) {
  if (ctx_ == nullptr || ctx_->self_test_mode)
    return;
  if (force_active_panel)
    pending_force_active_refresh_ = true;
  if (config_sync_timer_id_ != 0)
    g_source_remove(config_sync_timer_id_);
  config_sync_timer_id_ =
      g_timeout_add(150, on_config_sync_debounce, this);
}

gboolean SettingsWindow::on_config_sync_debounce(gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self == nullptr)
    return G_SOURCE_REMOVE;
  self->config_sync_timer_id_ = 0;
  const bool force_active = self->pending_force_active_refresh_;
  self->pending_force_active_refresh_ = false;
  self->refresh_from_external_config(force_active);
  return G_SOURCE_REMOVE;
}

void SettingsWindow::bind_system_worker_events() {
  if (ctx_ == nullptr || ctx_->self_test_mode)
    return;
  std::shared_ptr<std::atomic<bool>> alive = alive_token_;
  std::lock_guard<std::mutex> lk(ctx_->worker_event_mu);
  ctx_->on_system_worker_event =
      [this, alive](const std::string& event_name,
                    const std::string& data_json) {
        if (!alive || !alive->load(std::memory_order_acquire))
          return;
        if (event_name != "system.status")
          return;
        {
          std::lock_guard<std::mutex> plk(pending_sys_mu_);
          pending_sys_json_ = data_json;
        }
        bool expected = false;
        if (pending_sys_idle_queued_.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
          struct SysEventIdleCtx {
            SettingsWindow* self = nullptr;
            std::shared_ptr<std::atomic<bool>> alive;
          };
          auto* ctx_p = new SysEventIdleCtx{this, alive};
          g_idle_add(
              +[](gpointer ud) -> gboolean {
                std::unique_ptr<SysEventIdleCtx> p(
                    static_cast<SysEventIdleCtx*>(ud));
                if (p && p->alive &&
                    p->alive->load(std::memory_order_acquire) &&
                    p->self != nullptr) {
                  return SettingsWindow::on_system_status_event_idle(p->self);
                }
                return G_SOURCE_REMOVE;
              },
              ctx_p);
        }
      };
}

gboolean SettingsWindow::on_system_status_event_idle(gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self == nullptr)
    return G_SOURCE_REMOVE;
  std::string payload;
  {
    std::lock_guard<std::mutex> lk(self->pending_sys_mu_);
    payload.swap(self->pending_sys_json_);
  }
  self->pending_sys_idle_queued_.store(false, std::memory_order_release);
  if (!payload.empty())
    self->handle_system_status_json(payload);
  return G_SOURCE_REMOVE;
}

void SettingsWindow::handle_system_status_json(const std::string& data_json) {
  if (ctx_ == nullptr || content_stack_ == nullptr || ctx_->self_test_mode)
    return;
  SystemStatusSyncState fresh{};
  if (!parse_system_status_sync_state(data_json, &fresh))
    return;
  const SystemStatusDiff diff =
      diff_system_status_sync(last_system_status_, fresh);
  last_system_status_ = std::move(fresh);
  if (!diff.any())
    return;

  if (diff.appearance_theme)
    sync_theme();

  // Evict stale non-active cached panels so they load fresh on next visit, and
  // schedule a debounced scroll-preserving partial refresh only if the active
  // panel itself is affected.
  bool active_affected = false;
  std::vector<GtkWidget*> to_evict;
  for (GtkWidget* child = gtk_widget_get_first_child(content_stack_);
       child != nullptr; child = gtk_widget_get_next_sibling(child)) {
    const char* cname = gtk_stack_page_get_name(
        gtk_stack_get_page(GTK_STACK(content_stack_), child));
    if (cname == nullptr)
      continue;
    const std::string pid(cname);
    if (!diff.affects_panel(pid))
      continue;
    if (pid == active_panel_id_) {
      active_affected = true;
    } else {
      to_evict.push_back(child);
    }
  }
  for (GtkWidget* w : to_evict)
    gtk_stack_remove(GTK_STACK(content_stack_), w);

  if (active_affected)
    schedule_active_panel_partial_refresh();
}

void SettingsWindow::schedule_active_panel_partial_refresh() {
  if (ctx_ == nullptr || ctx_->self_test_mode)
    return;
  if (active_panel_refresh_timer_id_ != 0)
    g_source_remove(active_panel_refresh_timer_id_);
  active_panel_refresh_timer_id_ =
      g_timeout_add(180, on_active_panel_partial_refresh_tick, this);
}

gboolean SettingsWindow::on_active_panel_partial_refresh_tick(gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self == nullptr)
    return G_SOURCE_REMOVE;
  // Defer while the user holds the primary mouse button (e.g. dragging a
  // volume or brightness slider inside Settings) so we never rebuild widgets
  // underneath an active drag gesture.
  if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
    self->active_panel_refresh_timer_id_ =
        g_timeout_add(250, on_active_panel_partial_refresh_tick, self);
    return G_SOURCE_REMOVE;
  }
  self->active_panel_refresh_timer_id_ = 0;
  if (!self->active_panel_id_.empty())
    self->refresh_single_panel_preserving_scroll(self->active_panel_id_);
  return G_SOURCE_REMOVE;
}

void SettingsWindow::refresh_single_panel_preserving_scroll(
    const std::string& panel_id) {
  if (ctx_ == nullptr || content_stack_ == nullptr || panel_id.empty())
    return;
  GtkWidget* cur =
      gtk_stack_get_child_by_name(GTK_STACK(content_stack_), panel_id.c_str());
  const double vscroll = (cur != nullptr) ? capture_panel_vscroll(cur) : 0.0;

  const GtkStackTransitionType prev_trans =
      gtk_stack_get_transition_type(GTK_STACK(content_stack_));
  gtk_stack_set_transition_type(GTK_STACK(content_stack_),
                                GTK_STACK_TRANSITION_TYPE_NONE);
  if (panel_id.rfind("plugin-panel:", 0) == 0) {
    sync_plugin_panel_slots();
  } else if (cur != nullptr) {
    gtk_stack_remove(GTK_STACK(content_stack_), cur);
  }
  select_panel(panel_id);
  gtk_stack_set_transition_type(GTK_STACK(content_stack_), prev_trans);

  if (vscroll > 0.5) {
    if (GtkWidget* rebuilt = gtk_stack_get_child_by_name(
            GTK_STACK(content_stack_), panel_id.c_str())) {
      g_object_ref(rebuilt);
      auto* pay = new RestoreScrollPayload{rebuilt, vscroll, alive_token_};
      g_idle_add(on_restore_panel_scroll_idle, pay);
    }
  }
}

void SettingsWindow::init_shell_event_cursor_if_needed() {
  if (ctx_ == nullptr || ctx_->self_test_mode || !ctx_->shell_online ||
      shell_event_seq_initialized_) {
    return;
  }
  ShellEventsPollResult ev{};
  if (poll_shell_events(0, &ev)) {
    last_shell_event_seq_ = ev.latest_seq;
    shell_event_seq_initialized_ = true;
  }
}

void SettingsWindow::schedule_shell_event_poll() {
  if (ctx_ == nullptr || ctx_->self_test_mode)
    return;
  if (shell_events_timer_id_ != 0)
    g_source_remove(shell_events_timer_id_);
  shell_events_timer_id_ = g_timeout_add(100, on_shell_events_debounce, this);
}

gboolean SettingsWindow::on_shell_events_debounce(gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self == nullptr)
    return G_SOURCE_REMOVE;
  self->shell_events_timer_id_ = 0;
  self->handle_shell_events_poll();
  return G_SOURCE_REMOVE;
}

void SettingsWindow::handle_shell_events_poll() {
  if (ctx_ == nullptr || content_stack_ == nullptr || ctx_->bootstrap_in_flight)
    return;
  if (!ctx_->shell_online)
    return;
  ShellEventsPollResult ev{};
  if (!poll_shell_events(last_shell_event_seq_, &ev))
    return;
  const bool had_cursor = shell_event_seq_initialized_;
  last_shell_event_seq_ = ev.latest_seq;
  shell_event_seq_initialized_ = true;
  if (!had_cursor || !ev.any())
    return;

  if (ev.theme_changed)
    sync_theme();

  if (ev.locales_changed) {
    winome::i18n::reload_external_locales();
    sync_language();
    return;
  }

  if (ev.config_changed) {
    refresh_from_external_config(false);
    return;
  }

  bool active_needs_refresh = false;
  if (ev.ui_slots_changed) {
    std::vector<PluginUiSlotSpec> slots;
    if (query_plugin_ui_slots(&slots)) {
      const bool active_had_slot =
          panel_embeds_plugin_slot(active_panel_id_, ctx_->cached_plugin_slots);
      ctx_->cached_plugin_slots = std::move(slots);
      ctx_->plugin_slots_loaded = true;
      sync_plugin_panel_slots();
      const bool active_has_slot =
          panel_embeds_plugin_slot(active_panel_id_, ctx_->cached_plugin_slots);
      if (active_had_slot || active_has_slot)
        active_needs_refresh = true;
      // Evict any non-active panel that embeds plugin groups so it re-renders
      // fresh when selected.
      std::vector<GtkWidget*> to_evict;
      for (GtkWidget* child = gtk_widget_get_first_child(content_stack_);
           child != nullptr; child = gtk_widget_get_next_sibling(child)) {
        const char* cname = gtk_stack_page_get_name(
            gtk_stack_get_page(GTK_STACK(content_stack_), child));
        if (cname == nullptr)
          continue;
        const std::string pid(cname);
        if (pid == active_panel_id_ || pid.rfind("plugin-panel:", 0) == 0)
          continue;
        if (panel_embeds_plugin_slot(pid, ctx_->cached_plugin_slots))
          to_evict.push_back(child);
      }
      for (GtkWidget* w : to_evict)
        gtk_stack_remove(GTK_STACK(content_stack_), w);
    }
  }

  if (ev.plugins_changed) {
    if (active_panel_id_ == "extensions") {
      active_needs_refresh = true;
    } else if (GtkWidget* ext_w = gtk_stack_get_child_by_name(
                   GTK_STACK(content_stack_), "extensions")) {
      gtk_stack_remove(GTK_STACK(content_stack_), ext_w);
    }
  }

  if (active_needs_refresh && !active_panel_id_.empty())
    refresh_single_panel_preserving_scroll(active_panel_id_);
}

void SettingsWindow::refresh_live_connection() {
  refresh_from_external_config(true);
}

void SettingsWindow::ensure_reconnect_timer_if_offline() {
  if (ctx_ == nullptr || ctx_->self_test_mode)
    return;
  const bool fully_online =
      ctx_->shell_online && ctx_->system_worker_connected &&
      ctx_->system_worker.is_connected();
  if (fully_online) {
    if (reconnect_timer_id_ != 0) {
      g_source_remove(reconnect_timer_id_);
      reconnect_timer_id_ = 0;
    }
    return;
  }
  if (reconnect_timer_id_ == 0) {
    reconnect_timer_id_ = g_timeout_add(2000, on_reconnect_poll_tick, this);
  }
}

gboolean SettingsWindow::on_reconnect_poll_tick(gpointer ud) {
  auto* self = static_cast<SettingsWindow*>(ud);
  if (self == nullptr || self->ctx_ == nullptr)
    return G_SOURCE_REMOVE;
  self->refresh_from_external_config();
  if (self->ctx_->shell_online && self->ctx_->system_worker_connected &&
      self->ctx_->system_worker.is_connected()) {
    self->reconnect_timer_id_ = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

void SettingsWindow::refresh_from_external_config(bool force_active_panel) {
  if (ctx_ == nullptr || content_stack_ == nullptr || ctx_->bootstrap_in_flight)
    return;
  const std::string prev_lang = ctx_->config.language;
  const std::string before = winome::serialize_config(ctx_->config, false);
  const bool prev_shell_online = ctx_->shell_online;
  const bool prev_worker_ok =
      ctx_->system_worker_connected && ctx_->system_worker.is_connected();

  WinomeConfig fresh{};
  bool online = false;
  if (!load_effective_config(&fresh, &online))
    return;
  ctx_->shell_online = online;
  if (online) {
    init_shell_event_cursor_if_needed();
    std::vector<PluginUiSlotSpec> slots;
    if (query_plugin_ui_slots(&slots)) {
      ctx_->cached_plugin_slots = std::move(slots);
      ctx_->plugin_slots_loaded = true;
      sync_plugin_panel_slots();
    }
  } else {
    shell_event_seq_initialized_ = false;
  }

  if (!ctx_->self_test_mode &&
      (!ctx_->system_worker_connected || !ctx_->system_worker.is_connected())) {
    ctx_->system_worker_connected = false;
    winome::WorkerServiceConnectOptions opts;
    opts.domain = "system";
    opts.auto_spawn_standalone = false;
    opts.connect_timeout_ms = 350;
    opts.on_event = [ctx = ctx_](const std::string& ev,
                                 const std::string& data) {
      ctx->dispatch_system_worker_event(ev, data);
    };
    std::string err;
    if (ctx_->system_worker.connect(opts, &err)) {
      winome::WorkerServiceInfo info;
      if (ctx_->system_worker.query_info(&info, &err, 450)) {
        std::string sub_err;
        (void)ctx_->system_worker.subscribe({"system.status"}, &sub_err, 600);
        ctx_->system_worker_connected = true;
        ctx_->system_worker_info = info;
      } else {
        ctx_->system_worker.disconnect();
      }
    }
  }
  const bool now_worker_ok =
      ctx_->system_worker_connected && ctx_->system_worker.is_connected();
  ensure_reconnect_timer_if_offline();

  const std::string after = winome::serialize_config(fresh, false);
  const bool conn_changed =
      (prev_shell_online != ctx_->shell_online) ||
      (prev_worker_ok != now_worker_ok);
  const bool lang_changed = (prev_lang != fresh.language);
  if (before == after && !conn_changed) {
    // Windows system dark/light theme may still have toggled when mode=="auto",
    // and top-bar Quick Settings changes (volume, Wi-Fi, Bluetooth, power mode,
    // dark mode, DND) do not write config.json — refresh the active live panel
    // preserving scroll position when the window regains focus (#16).
    sync_theme();
    if (force_active_panel && !active_panel_id_.empty()) {
      const bool is_live_panel =
          (active_panel_id_ == "wifi" || active_panel_id_ == "network" ||
           active_panel_id_ == "bluetooth" || active_panel_id_ == "sound" ||
           active_panel_id_ == "power" || active_panel_id_ == "appearance" ||
           active_panel_id_ == "notifications" || active_panel_id_ == "display" ||
           active_panel_id_ == "extensions" ||
           panel_embeds_plugin_slot(active_panel_id_, ctx_->cached_plugin_slots));
      if (is_live_panel)
        refresh_single_panel_preserving_scroll(active_panel_id_);
    }
    return;
  }
  ctx_->config = std::move(fresh);
  sync_theme();
  if (lang_changed) {
    winome::i18n::reload_external_locales();
    winome::i18n::set_active_locale(ctx_->config.language);
    rebuild_sidebar_for_language();
  }
  rebuild_cached_panels_preserving_scroll();
}

void SettingsWindow::sync_language() {
  if (ctx_ == nullptr || content_stack_ == nullptr)
    return;
  winome::i18n::set_active_locale(ctx_->config.language);
  rebuild_sidebar_for_language();
  sync_plugin_panel_slots();
  rebuild_cached_panels_preserving_scroll();
}

void SettingsWindow::rebuild_cached_panels_preserving_scroll() {
  if (content_stack_ == nullptr)
    return;
  // Capture current scroll offset on the active panel before rebuilding cached
  // panels so switches/combos/spins and IPC/Worker status stay 100% in sync
  // without jumping the user back to the top.
  double prev_vscroll = 0.0;
  if (!active_panel_id_.empty()) {
    if (GtkWidget* cur = gtk_stack_get_child_by_name(
            GTK_STACK(content_stack_), active_panel_id_.c_str())) {
      prev_vscroll = capture_panel_vscroll(cur);
    }
  }
  const GtkStackTransitionType prev_trans =
      gtk_stack_get_transition_type(GTK_STACK(content_stack_));
  gtk_stack_set_transition_type(GTK_STACK(content_stack_),
                                GTK_STACK_TRANSITION_TYPE_NONE);
  std::vector<GtkWidget*> to_remove;
  for (GtkWidget* child = gtk_widget_get_first_child(content_stack_);
       child != nullptr; child = gtk_widget_get_next_sibling(child)) {
    const char* cname = gtk_stack_page_get_name(
        gtk_stack_get_page(GTK_STACK(content_stack_), child));
    if (cname != nullptr && std::string(cname).rfind("plugin-panel:", 0) == 0)
      continue;
    to_remove.push_back(child);
  }
  for (GtkWidget* w : to_remove)
    gtk_stack_remove(GTK_STACK(content_stack_), w);
  if (!active_panel_id_.empty())
    select_panel(active_panel_id_);
  gtk_stack_set_transition_type(GTK_STACK(content_stack_), prev_trans);
  if (prev_vscroll > 0.5 && !active_panel_id_.empty()) {
    if (GtkWidget* rebuilt = gtk_stack_get_child_by_name(
            GTK_STACK(content_stack_), active_panel_id_.c_str())) {
      g_object_ref(rebuilt);
      auto* pay = new RestoreScrollPayload{rebuilt, prev_vscroll, alive_token_};
      g_idle_add(on_restore_panel_scroll_idle, pay);
    }
  }
}

}  // namespace winome::settings
