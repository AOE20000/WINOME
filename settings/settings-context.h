// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shared runtime context passed to every GNOME Settings panel in
// winome-settings.exe. Zero coupling to winome.exe shell internals.

#pragma once

#include "config.h"
#include "plugin-ui-schema.h"
#include "winome-i18n.h"
#include "worker-service-client.h"

#include <adwaita.h>
#include <windows.h>

#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace winome::settings {

struct SettingsContext {
  WinomeConfig config;
  bool shell_online = false;
  bool self_test_mode = false;
  bool bootstrap_in_flight = false;

  // Pre-fetched plugin UI slots (`plugin.ui_slots`) so panel creation never
  // blocks on redundant Named Pipe RPCs during cold start or tab switching.
  std::vector<PluginUiSlotSpec> cached_plugin_slots;
  bool plugin_slots_loaded = false;

  // Optional shared client connected to `\\.\pipe\WINOME_Service_system`.
  WorkerServiceClient system_worker;
  bool system_worker_connected = false;
  WorkerServiceInfo system_worker_info;

  // Thread-safe Pub/Sub listener invoked on WorkerServiceClient's reader thread
  // whenever `WINOME_Service_system` publishes `system.status` updates (#16).
  std::mutex worker_event_mu;
  std::function<void(const std::string& event_name,
                     const std::string& data_json)>
      on_system_worker_event;

  void dispatch_system_worker_event(const std::string& event_name,
                                    const std::string& data_json) {
    std::function<void(const std::string&, const std::string&)> cb;
    {
      std::lock_guard<std::mutex> lk(worker_event_mu);
      cb = on_system_worker_event;
    }
    if (cb)
      cb(event_name, data_json);
  }

  // Callbacks wired by SettingsWindow.
  std::function<void(const std::string& message)> show_toast;
  std::function<void()> sync_theme;
  std::function<void()> sync_language;
  std::function<void(const std::string& panel_id)> select_panel;

  bool is_zh() const {
    winome::i18n::set_active_locale(config.language);
    return winome::i18n::is_chinese_locale();
  }

  const char* tr(const char* en, const char* zh) const {
    winome::i18n::set_active_locale(config.language);
    return winome::i18n::translate(en, zh);
  }
};

// Opens a Windows ms-settings: URI or shell path asynchronously.
void open_windows_uri(const std::string& uri);

}  // namespace winome::settings
