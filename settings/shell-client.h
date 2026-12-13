// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Lightweight Named Pipe client connecting standalone winome-settings.exe to
// running winome.exe (\\.\pipe\WINOME_Shell_IPC) so winome.exe remains the
// single authoritative writer of config.json, with automatic local-file
// fallback when winome.exe is not running.

#pragma once

#include "config.h"

#include <cstdint>
#include <string>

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

// Triggers `looking_glass.open` on running winome.exe (requires developer_mode).
bool request_shell_looking_glass_open();

// Queries `status` JSON from running winome.exe.
bool query_shell_status(std::string* out_status_json);

// Exports a WINOME troubleshooting .zip bundle (via live `diagnostics.export`
// Shell IPC when online, or direct in-process offline fallback when offline)
// and reveals the archive in Explorer.
DiagnosticsExportUiSummary request_diagnostics_bundle_export();

// Resolves a normalized panel ID from legacy or alias names
// (e.g. "behavior" -> "multitasking", "about"/"diagnostics" -> "system").
std::string normalize_panel_id(const std::string& raw);

}  // namespace winome::settings
