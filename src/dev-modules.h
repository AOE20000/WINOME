// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Unified Extensions & Decoupled Disk DEV Control Modules (%LOCALAPPDATA%\WINOME\plugins\).
// Every plugin and every standalone DEV module has its own dedicated folder under plugins/:
//   - Plugin folder:           plugins/<plugin_id>/manifest.json  ("kind": "winome.plugin" or legacy with "exec")
//       * Plugin-bound modules: plugins/<plugin_id>/modules/*.json (or declared in manifest.json "dev_modules")
//         Automatically stamped owner_plugin = "<plugin_id>" and torn down when that plugin stops/disables.
//   - Standalone module folder: plugins/<module_id>/module.json   ("kind": "winome.dev-module", owner_plugin = "")
//       * Exists, imports, and runs independently of any plugin.
// All modules discovered on disk are visible in Settings; disabled or unregistered modules cannot run.

#pragma once

#include "dev-channel.h"

#include <cstdint>
#include <string>
#include <vector>

namespace winome {

struct DevModuleSpec {
  std::string id;
  std::string name;
  std::string description;
  std::string owner_plugin;  // "" = standalone decoupled module; non-empty = bound to plugin
  std::string trigger = "manual";  // manual | startup | overview_open | wallpaper_changed | desktop_changed
  bool enabled = true;
  bool bundled_in_plugin = false;
  std::string source_path_utf8;  // exact file path on disk (runtime metadata, not serialized)
  std::vector<std::string> commands;
  std::vector<std::string> cleanup_commands;
};

struct DevModuleRuntimeStatus {
  bool active = false;
  uint64_t run_count = 0;
  std::string last_error;
};

// --- Pure Store & JSON helpers (zero GTK dependency; usable by winome-settings.exe) ---

bool is_safe_dev_module_id(const std::string& id);
bool is_valid_dev_module_trigger(const std::string& trigger);

std::wstring dev_modules_directory();

std::string serialize_dev_module_json(const DevModuleSpec& mod,
                                      bool pretty = true);
bool parse_dev_module_json(const std::string& json,
                           DevModuleSpec* out,
                           std::string* out_err = nullptr);

std::vector<DevModuleSpec> dev_modules_scan_disk(
    const std::wstring& root_dir = {},
    std::vector<std::string>* out_errors = nullptr);

bool dev_module_save_to_disk(const DevModuleSpec& mod,
                             std::string* out_err = nullptr,
                             const std::wstring& root_dir = {});

bool dev_module_delete_from_disk(const std::string& module_id,
                                 std::string* out_err = nullptr,
                                 const std::wstring& root_dir = {},
                                 const std::string& source_path_utf8 = {},
                                 bool standalone_folder = true);

// --- Runtime Engine (in winome.exe & winome-tests.exe) ---

void dev_modules_init(DevShellOpCallback shell_cb);
void dev_modules_shutdown();
bool dev_modules_reload(std::string* out_err = nullptr);

std::string dev_modules_list_json();

// Saves a module to disk and refreshes runtime registry.
// When @enforced_owner_plugin is non-empty (plugin-initiated creation), owner_plugin
// is forcibly stamped to @enforced_owner_plugin and cannot overwrite a standalone
// or another plugin's module.
bool dev_modules_save_and_reload(const DevModuleSpec& spec,
                                 const std::string& enforced_owner_plugin,
                                 std::string* out_err = nullptr);

// Runs a module's commands (requires developer_mode && !safe_mode).
// If @enforced_owner_plugin is non-empty, only modules bound to that plugin may run.
bool dev_modules_run(const std::string& module_id,
                     const std::string& enforced_owner_plugin,
                     std::string* out_result_json = nullptr,
                     std::string* out_err = nullptr);

// Stops / cleans up a module's live effects (removes its "module:<id>:" CSS layers
// and runs cleanup_commands) without deleting the disk file or altering enabled.
bool dev_modules_stop(const std::string& module_id,
                      const std::string& enforced_owner_plugin = {},
                      std::string* out_err = nullptr);

// Enables or disables a module on disk (disabling runs cleanup_commands & clears
// its "module:<id>:" CSS layers).
bool dev_modules_set_enabled(const std::string& module_id,
                             bool enabled,
                             const std::string& enforced_owner_plugin = {},
                             std::string* out_err = nullptr);

// Deletes a module from disk after running its cleanup.
bool dev_modules_delete(const std::string& module_id,
                        const std::string& enforced_owner_plugin = {},
                        std::string* out_err = nullptr);

// Fires all enabled modules matching @trigger (e.g. "startup", "overview_open",
// "wallpaper_changed", "desktop_changed") when developer_mode is active.
void dev_modules_fire_trigger(const std::string& trigger);

// Automatic binding hooks:
// - Called when a plugin stops/disables/crashes: cleans up ONLY modules bound to @plugin_id.
//   Standalone modules (owner_plugin == "") remain untouched!
void dev_modules_on_plugin_stopped(const std::string& plugin_id);

// - Called when a plugin starts/becomes ready (and is DEV-authorized): runs enabled
//   "startup"-triggered modules bound to @plugin_id.
void dev_modules_on_plugin_started(const std::string& plugin_id,
                                   bool plugin_dev_authorized);

// - Called whenever developer_mode changes: if turned OFF, tears down ALL active
//   modules & style layers cleanly.
void dev_modules_on_developer_mode_changed(bool dev_enabled);

}  // namespace winome
