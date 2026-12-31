// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Crash recovery persistence helpers, post-exit Windows native UI verification,
// and GTK4 recovery/verification dialog with automatic pure-Win32 fallback.

#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace winome {

struct RecoverySnapshot {
  bool valid = false;
  int32_t taskbar_state = 2;  // ABS_ALWAYSONTOP by default
  RECT primary_work{};
  std::vector<RECT> extra_works;
  bool parked_workspaces = false;
};

struct ExitVerifySnapshot {
  bool valid = false;
  bool taskbar_managed = true;
  int32_t expected_taskbar_state = 2;  // ABS_ALWAYSONTOP by default
  RECT primary_monitor{};
  std::vector<RECT> extra_monitors;
  bool parked_workspaces = false;
};

struct NativeUiAuditFacts {
  bool taskbar_managed = true;
  bool expected_taskbar_autohide = false;
  bool taskbar_found = false;
  bool actual_taskbar_autohide = false;
  int hidden_or_clipped_taskbars = 0;
  bool primary_taskbar_offscreen = false;
  int lingering_workarea_monitors = 0;
  int lingering_top_strip_px = 0;
  int suppressed_flyout_windows = 0;
  int suppressed_notification_windows = 0;
};

struct NativeUiAuditItem {
  std::string id;
  std::string title;
  std::string expected_text;
  std::string actual_text;
  bool ok = true;
};

struct NativeUiAuditReport {
  std::vector<NativeUiAuditItem> items;

  int mismatch_count() const {
    int n = 0;
    for (const auto& item : items) {
      if (!item.ok)
        ++n;
    }
    return n;
  }

  bool all_ok() const { return mismatch_count() == 0; }
};

struct CrashState {
  std::string reason;
  uint32_t exit_code = 0;
  uint32_t pid = 0;
  std::string timestamp_utc;
  std::string minidump_path;
  std::string log_tail;
  bool taskbar_restored = false;
  bool safe_mode = false;
};

enum class RecoveryDialogMode {
  CrashRecovery = 0,
  PostExitVerify,
};

enum class CrashDialogAction {
  ExitKeepTaskbar = 0,
  RestartNormal,
  RestartSafeMode,
};

using CrashRestoreCallback = bool (*)(void* user_data);
using CrashAuditCallback = NativeUiAuditReport (*)(void* user_data);

struct CrashRecoveryDialogInput {
  RecoveryDialogMode mode = RecoveryDialogMode::CrashRecovery;
  CrashState state;
  NativeUiAuditReport initial_audit;
  std::wstring data_dir;
  bool zh = true;
  CrashRestoreCallback on_restore_now = nullptr;
  CrashAuditCallback on_recheck_audit = nullptr;
  void* user_data = nullptr;
};

// Pure snapshot/crash-state serializers & parsers (covered by winome-tests).
std::string serialize_recovery_snapshot(const RecoverySnapshot& snap);
bool parse_recovery_snapshot(const std::string& raw, RecoverySnapshot* out);

std::string serialize_exit_verify_snapshot(const ExitVerifySnapshot& snap);
bool parse_exit_verify_snapshot(const std::string& raw,
                                ExitVerifySnapshot* out);

std::string serialize_crash_state(const CrashState& state);
bool parse_crash_state(const std::string& json, CrashState* out);

// Pure evaluator turning probed Windows UI facts into a user-facing checklist.
NativeUiAuditReport evaluate_native_ui_audit(const NativeUiAuditFacts& facts,
                                             bool zh);

// Live Windows native UI prober (taskbar autohide, taskbar visibility/clip/
// cloak/on-screen, monitor workarea strips, Start Menu/Search/Shell flyouts,
// and native toast/OSD windows).
NativeUiAuditReport probe_windows_native_ui_audit(
    const ExitVerifySnapshot& expected,
    bool zh);

// Allocation-minimal writer safe inside SEH / signal / terminate handlers.
void write_crash_state_emergency_file(const wchar_t* path,
                                      const char* reason,
                                      uint32_t code,
                                      uint32_t pid,
                                      const char* minidump_utf8,
                                      bool safe_mode);

std::string read_log_tail_utf8(const std::wstring& log_path,
                               size_t max_bytes = 3500);

// Blocks until the user chooses an action or closes the recovery window.
// Renders the redesigned GTK4 UI first and falls back automatically to pure
// Win32 if GTK4 fails to initialize or create its window.
CrashDialogAction show_crash_recovery_dialog(
    const CrashRecoveryDialogInput& input);

}  // namespace winome
