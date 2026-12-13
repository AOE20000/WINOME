// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shared runtime context passed to every GNOME Settings panel in
// winome-settings.exe. Zero coupling to winome.exe shell internals.

#pragma once

#include "config.h"
#include "worker-service-client.h"

#include <adwaita.h>
#include <windows.h>

#include <functional>
#include <string>

namespace winome::settings {

struct SettingsContext {
  WinomeConfig config;
  bool shell_online = false;
  bool self_test_mode = false;

  // Optional shared client connected to `\\.\pipe\WINOME_Service_system`.
  WorkerServiceClient system_worker;
  bool system_worker_connected = false;
  WorkerServiceInfo system_worker_info;

  // Callbacks wired by SettingsWindow.
  std::function<void(const std::string& message)> show_toast;
  std::function<void()> sync_theme;
  std::function<void(const std::string& panel_id)> select_panel;

  bool is_zh() const {
    if (config.language == "zh")
      return true;
    if (config.language == "en")
      return false;
    const LANGID lang = GetUserDefaultUILanguage();
    return PRIMARYLANGID(lang) == LANG_CHINESE;
  }

  const char* tr(const char* en, const char* zh) const {
    return is_zh() ? zh : en;
  }
};

// Opens a Windows ms-settings: URI or shell path asynchronously.
void open_windows_uri(const std::string& uri);

}  // namespace winome::settings
