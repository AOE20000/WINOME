// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Lightweight Named Pipe client connecting standalone winome-settings.exe to
// running winome.exe (\\.\pipe\WINOME_Shell_IPC) so winome.exe remains the
// single authoritative writer of config.json, with automatic local-file
// fallback when winome.exe is not running.

#pragma once

#include "config.h"
#include "dev-modules.h"
#include "plugin-ui-schema.h"
#include "settings-sync.h"

#include <cstdint>
#include <string>
#include <vector>

namespace winome::settings {

struct DiagnosticsExportUiSummary {
  bool ok = false;
  bool via_shell_ipc = false;
  size_t file_count = 0;
  uint64_t compressed_bytes = 0;
  std::string zip_path_utf8;
  std::string error;
};

// Low-level JSON request/response against \\.\pipe\WINOME_Shell_IPC
// (honors WINOME_IPC_PIPE_NAME environment override for test isolation).
bool shell_ipc_query(const std::string& req_json,
                     std::string* out_resp,
                     int timeout_ms = 1500);

// Queries live WinomeConfig from running winome.exe via `config.get`.
// If winome.exe is offline, loads config.json locally and sets *out_online=false.
bool load_effective_config(WinomeConfig* out_cfg, bool* out_shell_online);

// Returns a diagnostic string describing the most recent shell_ipc_query error
// (empty on success).
std::string shell_ipc_last_error();

// Sends `config.set` to running winome.exe (single-writer model). If winome.exe
// is offline, persists the updated config locally via update_config().
bool apply_config_key(WinomeConfig* cfg,
                      const std::string& key,
                      const std::string& value,
                      bool* out_applied_via_ipc = nullptr,
                      std::string* out_err = nullptr);

// Triggers `theme.reload` on running winome.exe (no-op if offline).
bool request_shell_theme_reload();

// Triggers `locales.reload` on running winome.exe so external JSON language
// packs are hot-reloaded across all shell surfaces (no-op if offline).
bool request_shell_locales_reload();

// Triggers `looking_glass.open` on running winome.exe (requires developer_mode).
bool request_shell_looking_glass_open();

// Queries `status` JSON from running winome.exe.
bool query_shell_status(std::string* out_status_json);

// Exports a WINOME troubleshooting .zip bundle (via live `diagnostics.export`
// Shell IPC when online, or direct in-process offline fallback when offline)
// and reveals the archive in Explorer.
DiagnosticsExportUiSummary request_diagnostics_bundle_export();

struct PluginListEntry {
  std::string id;
  std::string name;
  std::string version;
  std::string description;
  std::string author;
  std::string homepage;
  std::string dir_utf8;
  std::string state;  // Running / Starting / Stopped / Tripped / Disabled / Offline
  bool enabled = true;
  bool deelevated = false;
  bool declares_dev = false;
  bool dev_allowed = false;
  uint32_t pid = 0;
  int crash_count = 0;
  int max_memory_mb = 64;
  std::string last_error;
  std::vector<std::string> capabilities;
  std::vector<std::string> mounted_slots;
  std::vector<std::string> recent_logs;
};

struct PluginListSnapshot {
  bool via_ipc = false;
  bool safe_mode = false;
  std::string plugins_dir_utf8;
  std::vector<PluginListEntry> plugins;
};

// Queries live installed extensions from running winome.exe (`plugin.list`),
// falling back to scanning %LOCALAPPDATA%\WINOME\plugins\*\manifest.json when offline.
bool query_plugins_list(const WinomeConfig& cfg, PluginListSnapshot* out);

// Queries live log lines for a single plugin from running winome.exe via
// `logs.tail` (tag="plugin:<plugin_id>"), merging fresh `plugin.list` state.
bool query_plugin_live_logs(const std::string& plugin_id,
                            std::vector<std::string>* out_lines,
                            std::string* out_last_error = nullptr,
                            bool* out_via_ipc = nullptr);

// Sends plugin lifecycle control ops (`enable`, `disable`, `start`, `stop`,
// `restart`, `reset`, `reload`) via IPC (with offline config fallback for
// `enable`/`disable`).
bool request_plugin_action(WinomeConfig* cfg,
                           const std::string& op,
                           const std::string& plugin_id,
                           bool* out_via_ipc = nullptr,
                           std::string* out_err = nullptr);

// Queries live declarative UI slots registered by running plugins (`plugin.ui_slots`).
bool query_plugin_ui_slots(std::vector<PluginUiSlotSpec>* out,
                           const std::string& slot_filter = {});

struct DevModuleListEntry {
  DevModuleSpec spec;
  bool active = false;
  uint64_t run_count = 0;
  std::string last_error;
};

struct DevModulesSnapshot {
  bool via_ipc = false;
  bool developer_mode = false;
  std::string modules_dir_utf8;
  std::vector<DevModuleListEntry> modules;
};

bool query_dev_modules_list(const WinomeConfig& cfg, DevModulesSnapshot* out);
bool request_dev_module_save(const DevModuleSpec& spec,
                             bool* out_via_ipc = nullptr,
                             std::string* out_err = nullptr);
bool request_dev_module_action(const std::string& op,  // run | enable | disable | delete | reload
                               const std::string& module_id,
                               bool* out_via_ipc = nullptr,
                               std::string* out_err = nullptr);

// Dispatches a declarative UI widget event back to a running plugin (`plugin.ui_event`).
bool send_plugin_ui_event(const std::string& plugin_id,
                          const std::string& slot,
                          const std::string& widget_id,
                          const std::string& event_type,
                          const std::string& value_json);

// Polls lightweight shell change events (`config.changed`, `plugins.changed`,
// `ui_slots.changed`, `theme.changed`) since @after_seq from running winome.exe.
bool poll_shell_events(uint64_t after_seq, ShellEventsPollResult* out);

// Resolves a normalized panel ID from legacy or alias names
// (e.g. "behavior" -> "multitasking", "about"/"diagnostics" -> "system").
std::string normalize_panel_id(const std::string& raw);

}  // namespace winome::settings
