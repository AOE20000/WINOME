// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Native GTK4 WINOME Settings preferences window.

#pragma once

#include <string>

namespace winome {

struct SettingsPanelRoute {
  bool use_winome_settings = true;
  std::string winome_panel;
  std::string ms_settings_uri;
};

// Pure panel routing table used by Quick Settings, Overview Search, and IPC.
// Routes GNOME Settings panels to winome-settings.exe and keeps Windows-only
// pages (windowsupdate, storagesense) on native ms-settings: URIs.
inline SettingsPanelRoute resolve_settings_panel_route(const char* target) {
  std::string key;
  if (target != nullptr) {
    for (const char* p = target; *p != '\0'; ++p) {
      unsigned char ch = static_cast<unsigned char>(*p);
      if (ch >= 'A' && ch <= 'Z')
        ch = static_cast<unsigned char>(ch - 'A' + 'a');
      key.push_back(static_cast<char>(ch));
    }
  }
  if (key.rfind("ms-settings:", 0) == 0)
    key = key.substr(12);
  else if (key.rfind("winome:settings:", 0) == 0)
    key = key.substr(16);

  // Windows-only system pages remain directly on ms-settings:.
  if (key == "windowsupdate" || key == "update")
    return {false, "", "ms-settings:windowsupdate"};
  if (key == "storagesense" || key == "storage")
    return {false, "", "ms-settings:storagesense"};

  if (key.empty() || key == "appearance" || key == "theme" ||
      key == "personalization" || key == "colors" ||
      key == "personalization-background") {
    return {true, "appearance", "ms-settings:personalization"};
  }
  if (key == "multitasking" || key == "behavior" || key == "developer" ||
      key == "workspaces" || key == "shell") {
    return {true, "multitasking", ""};
  }
  if (key == "system" || key == "about" || key == "diagnostics" ||
      key == "dateandtime" || key == "regionlanguage" || key == "language") {
    return {true, "system", "ms-settings:about"};
  }
  if (key == "wifi" || key == "network" || key == "network-wifi")
    return {true, "wifi", "ms-settings:network-wifi"};
  if (key == "bluetooth" || key == "bt")
    return {true, "bluetooth", "ms-settings:bluetooth"};
  if (key == "sound" || key == "audio")
    return {true, "sound", "ms-settings:sound"};
  if (key == "power" || key == "powersleep" || key == "battery")
    return {true, "power", "ms-settings:powersleep"};
  if (key == "notifications" || key == "dnd")
    return {true, "notifications", "ms-settings:notifications"};
  if (key == "display" || key == "displays" || key == "nightlight")
    return {true, "display", "ms-settings:display"};
  if (key == "keyboard" || key == "typing" || key == "ime")
    return {true, "keyboard", "ms-settings:typing"};
  if (key == "mouse" || key == "mousetouchpad" || key == "touchpad")
    return {true, "mouse", "ms-settings:mousetouchpad"};
  if (key == "printers" || key == "printer")
    return {true, "printers", "ms-settings:printers"};
  if (key == "applications" || key == "apps" || key == "appsfeatures")
    return {true, "applications", "ms-settings:appsfeatures"};
  if (key == "privacy" || key == "security")
    return {true, "privacy", "ms-settings:privacy"};
  if (key == "universal-access" || key == "accessibility" ||
      key == "easeofaccess") {
    return {true, "universal-access", "ms-settings:easeofaccess"};
  }
  if (key == "extensions" || key == "extension" || key == "plugins" ||
      key == "plugin" || key == "addons") {
    return {true, "extensions", ""};
  }
  return {true, "appearance", "ms-settings:"};
}

// Unified entry point to open a settings panel by canonical ID or alias
// (e.g. "appearance", "wifi", "bluetooth", "sound", "power", "display",
// "windowsupdate", "storagesense").
void open_settings_panel(const char* panel_id);

// Open (or focus if already open) the WINOME Settings window.
void open_settings_window();

// Open the WINOME Settings window directly on a named page ("appearance",
// "behavior", "diagnostics", "about").
void open_settings_window_page(const char* page_name);

// Destroy the settings window if currently open (called during shutdown).
void close_settings_window();

// Return true if the settings window is currently created and visible.
bool is_settings_window_open();

// Collect live shell telemetry, worker status, logs, config and crash dumps,
// write a WINOME-diagnostics-*.zip bundle on Desktop, reveal it in Explorer,
// and return a JSON payload (`{"ok":true,"result":{...}}` or error).
std::string export_live_diagnostics_bundle_json();

}  // namespace winome
