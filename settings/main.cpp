// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Standalone Medium-IL GNOME Settings executable (`winome-settings.exe`).
// Uses GTK4 + libadwaita (LGPL-2.1-or-later), libwinome-fonts (isolated
// Fontconfig), libwinome-service-client (shared Worker RPC), and WINOME Shell
// Named Pipe IPC.

#include "panel-registry.h"
#include "host-utils.h"
#include "settings-context.h"
#include "settings-window.h"
#include "shell-client.h"
#include "winome-fonts.h"
#include "winome-version.h"

#include <adwaita.h>
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

namespace {

struct AppState {
  winome::settings::SettingsContext ctx;
  std::unique_ptr<winome::settings::SettingsWindow> window;
  std::string initial_panel = "appearance";
  bool self_test = false;
  int self_test_exit_code = 0;
};

void ensure_console_for_cli_output() {
  HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
  if (out != nullptr && out != INVALID_HANDLE_VALUE) {
    DWORD type = GetFileType(out);
    if (type == FILE_TYPE_PIPE || type == FILE_TYPE_DISK ||
        type == FILE_TYPE_CHAR) {
      return;
    }
  }
  if (AttachConsole(ATTACH_PARENT_PROCESS)) {
    FILE* f = nullptr;
    freopen_s(&f, "CONOUT$", "w", stdout);
    freopen_s(&f, "CONOUT$", "w", stderr);
  }
}

std::string parse_panel_arg(int argc, char** argv) {
  for (int i = 1; i < argc; ++i) {
    if (argv[i] == nullptr)
      continue;
    const std::string arg = argv[i];
    if (arg.rfind("--panel=", 0) == 0)
      return arg.substr(8);
    if (arg == "--panel" && i + 1 < argc && argv[i + 1] != nullptr)
      return argv[i + 1];
    if (arg[0] != '-')
      return arg;
  }
  return "";
}

void connect_system_worker_best_effort(winome::settings::SettingsContext* ctx,
                                       std::string* out_err = nullptr) {
  if (ctx == nullptr || ctx->self_test_mode)
    return;
  if (ctx->system_worker_connected && ctx->system_worker.is_connected())
    return;
  ctx->system_worker_connected = false;
  winome::WorkerServiceConnectOptions opts;
  opts.domain = "system";
  opts.auto_spawn_standalone = false;
  opts.connect_timeout_ms = 1000;
  std::string err;
  if (ctx->system_worker.connect(opts, &err)) {
    winome::WorkerServiceInfo info;
    if (ctx->system_worker.query_info(&info, &err, 1000)) {
      ctx->system_worker_connected = true;
      ctx->system_worker_info = info;
      return;
    }
    ctx->system_worker.disconnect();
  }
  if (out_err != nullptr)
    *out_err = err;
}

void on_app_activate(GApplication* app, gpointer ud) {
  auto* state = static_cast<AppState*>(ud);
  if (state == nullptr)
    return;

  if (!state->window) {
    state->window = std::make_unique<winome::settings::SettingsWindow>(
        ADW_APPLICATION(app), &state->ctx);
  } else if (!state->self_test) {
    // Re-sync live connection & config when a running single-instance Settings
    // window is re-activated via CLI/Quick Settings after WINOME started.
    state->window->refresh_live_connection();
  }
  state->window->select_panel(state->initial_panel);

  if (state->self_test) {
    const size_t built = state->window->instantiate_all_panels_for_test();
    const auto stats = winome::fonts::get_stats();
    std::printf(
        "winome-settings self-test OK: adwaita=%u.%u.%u panels=%zu "
        "fonts_isolated=%d font_files=%d\n",
        adw_get_major_version(), adw_get_minor_version(),
        adw_get_micro_version(), built, stats.isolated_mode ? 1 : 0,
        stats.total_files_loaded);
    std::fflush(stdout);
    state->self_test_exit_code = (built >= 3) ? 0 : 1;
    gtk_window_destroy(state->window->window());
    state->window.reset();
    g_application_quit(app);
    return;
  }

  state->window->present_and_raise();
}

int on_app_command_line(GApplication* app,
                        GApplicationCommandLine* cmdline,
                        gpointer ud) {
  auto* state = static_cast<AppState*>(ud);
  int argc = 0;
  gchar** argv = g_application_command_line_get_arguments(cmdline, &argc);
  const std::string panel = parse_panel_arg(argc, argv);
  if (!panel.empty())
    state->initial_panel = panel;
  g_strfreev(argv);

  g_application_activate(app);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  bool self_test = false;
  for (int i = 1; i < argc; ++i) {
    if (argv[i] == nullptr)
      continue;
    if (std::strcmp(argv[i], "--version") == 0 ||
        std::strcmp(argv[i], "-V") == 0) {
      ensure_console_for_cli_output();
      std::printf("%s\n", WINOME_VERSION);
      std::fflush(stdout);
      return 0;
    }
    if (std::strcmp(argv[i], "--list-panels") == 0) {
      ensure_console_for_cli_output();
      for (const auto& p : winome::settings::registered_panels()) {
        std::printf("%-18s %-6s %s\n", p.id.c_str(),
                    p.native_implemented ? "native" : "bridge",
                    p.title_en.c_str());
      }
      std::fflush(stdout);
      return 0;
    }
    if (std::strcmp(argv[i], "--probe-ipc") == 0) {
      ensure_console_for_cli_output();
      winome::settings::SettingsContext probe_ctx;
      winome::settings::load_effective_config(&probe_ctx.config,
                                              &probe_ctx.shell_online);
      std::string werr;
      connect_system_worker_best_effort(&probe_ctx, &werr);
      std::printf(
          "shell_online=%d shell_err=%s worker_connected=%d worker_pid=%llu "
          "worker_err=%s elevated=%d version=%s\n",
          probe_ctx.shell_online ? 1 : 0,
          winome::settings::shell_ipc_last_error().c_str(),
          probe_ctx.system_worker_connected ? 1 : 0,
          static_cast<unsigned long long>(probe_ctx.system_worker_info.pid),
          werr.c_str(),
          winome::is_process_elevated() ? 1 : 0,
          WINOME_VERSION);
      std::fflush(stdout);
      probe_ctx.system_worker.disconnect();
      return (probe_ctx.shell_online && probe_ctx.system_worker_connected) ? 0 : 1;
    }
    if (std::strcmp(argv[i], "--self-test") == 0) {
      self_test = true;
    }
  }

  AppState state;
  state.self_test = self_test;
  state.ctx.self_test_mode = self_test;
  const std::string requested = parse_panel_arg(argc, argv);
  if (!requested.empty())
    state.initial_panel = requested;

  // Load config (live via WINOME_Shell_IPC if winome.exe is running, else local).
  if (!self_test) {
    winome::settings::load_effective_config(&state.ctx.config,
                                            &state.ctx.shell_online);
    connect_system_worker_best_effort(&state.ctx);
  }

  // Initialize isolated Fontconfig PangoFontMap BEFORE GTK4/Adwaita startup so
  // winome-settings.exe never crawls C:\Windows\Fonts.
  winome::fonts::FontInitOptions font_opts;
  font_opts.profile = winome::fonts::parse_font_profile(state.ctx.config.font_profile);
  font_opts.set_as_default = true;
  winome::fonts::init_isolated_font_map(font_opts);

  // Use an anonymous non-unique GApplication during --self-test so parallel CI
  // and local test runs never block on or collide with a live GDBus session bus
  // or a user's open Settings window.
  const GApplicationFlags flags =
      self_test ? G_APPLICATION_NON_UNIQUE
                : G_APPLICATION_HANDLES_COMMAND_LINE;
  AdwApplication* app = adw_application_new(
      self_test ? nullptr : "org.winome.Settings", flags);
  g_signal_connect(app, "activate", G_CALLBACK(on_app_activate), &state);
  if (!self_test) {
    g_signal_connect(app, "command-line", G_CALLBACK(on_app_command_line),
                     &state);
  }

  int status = g_application_run(G_APPLICATION(app), self_test ? 1 : argc, argv);
  state.window.reset();
  state.ctx.system_worker.disconnect();
  g_object_unref(app);
  return self_test ? state.self_test_exit_code : status;
}
