// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// GNOME-style Alt+F2 "Run a Command" modal dialog (.run-dialog, port of
// gnome-shell's js/ui/runDialog.js), integrated with Developer Mode internal
// commands (lg / rt / r / debugexit).

#pragma once

#include <windows.h>

#include <string>
#include <vector>

namespace winome {

// Center a modal dialog rect directly within @monitor_rect (matching GNOME
// Shell's MonitorConstraint + ModalDialog centering).
inline RECT compute_run_dialog_centered_rect(const RECT& monitor_rect,
                                             int width,
                                             int height) {
  const int mw = monitor_rect.right - monitor_rect.left;
  const int mh = monitor_rect.bottom - monitor_rect.top;
  const int w = width > 0 ? width : 1;
  const int h = height > 0 ? height : 1;
  const int x = monitor_rect.left + (mw - w) / 2;
  const int y = monitor_rect.top + (mh - h) / 2;
  return RECT{x, y, x + w, y + h};
}

enum class RunInternalAction {
  None = 0,
  OpenLookingGlass,
  ReloadTheme,
  RestartShell,
  DebugExit,
  OpenSettings,
};

struct RunCommandParts {
  std::string executable;
  std::string arguments;
};

struct RunDialogCallbacks {
  bool (*open_looking_glass)() = nullptr;
  bool (*reload_theme)() = nullptr;
  void (*restart_shell)() = nullptr;
  void (*quit_shell)() = nullptr;
  void (*close_popovers)() = nullptr;
  void (*open_settings)() = nullptr;
};

// Pure helpers covered independently by unit tests.
bool split_run_command(const std::string& raw, RunCommandParts* out);
RunInternalAction classify_run_internal_command(const std::string& trimmed,
                                                 bool developer_mode);
std::vector<std::string> run_history_add_item(std::vector<std::string> history,
                                              const std::string& cmd,
                                              size_t max_items = 32);
std::string run_complete_prefix(const std::string& prefix,
                                const std::vector<std::string>& candidates);

// Pure quick calculator evaluator for Alt+F2 live preview (e.g. "= 128*32" or
// "(1920-64)/2"). Returns false on non-math input or division by zero.
bool evaluate_run_calculator(const std::string& expr, std::string* out_result);

// Filesystem path Tab completion (expands %ENV% / ~ and completes via FindFirstFileW).
std::string run_complete_filesystem_path(const std::string& prefix);

// Execute a command string (handles Developer Mode internal commands when
// unlocked, otherwise launches via ShellExecuteExW / terminal / runas).
bool execute_run_command_string(const std::string& raw_cmd,
                                bool in_terminal,
                                const RunDialogCallbacks& cbs,
                                std::string* out_err);
bool execute_run_command_string_ex(const std::string& raw_cmd,
                                   bool in_terminal,
                                   bool run_as_admin,
                                   const RunDialogCallbacks& cbs,
                                   std::string* out_err);

// Build CLI arguments for spawning the isolated out-of-process Alt+F2 helper
// (`winome.exe --run-dialog --shell-pid <pid> [--open] [--safe-mode]`).
inline std::wstring build_run_dialog_helper_args(DWORD shell_pid,
                                                 bool open_immediately,
                                                 bool safe_mode) {
  std::wstring args = L"--run-dialog";
  if (shell_pid != 0) {
    args += L" --shell-pid ";
    args += std::to_wstring(shell_pid);
  }
  if (open_immediately)
    args += L" --open";
  if (safe_mode)
    args += L" --safe-mode";
  return args;
}

void run_dialog_init(const RunDialogCallbacks& cbs);
void run_dialog_open();
void run_dialog_close();
void run_dialog_toggle();
void run_dialog_toggle_async();
void run_dialog_shutdown_helper();

// Entry point for the independent out-of-process Alt+F2 Run Dialog helper
// (`winome.exe --run-dialog`). Runs on its own GTK4 loop so Alt+F2 remains
// responsive (and can rescue/restart a hung shell via `r` / `quit`) even if
// the main shell's UI thread is completely stalled.
int run_standalone_run_dialog_main(DWORD shell_pid,
                                   bool open_immediately,
                                   bool safe_mode,
                                   void (*emergency_restore_cb)() = nullptr);

}  // namespace winome
