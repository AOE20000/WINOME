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

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

bool env_token_present(const char* raw, const char* token) {
  if (raw == nullptr || token == nullptr || token[0] == '\0')
    return false;
  const std::string s(raw);
  const std::string t(token);
  size_t pos = 0;
  while (pos < s.size()) {
    size_t end = s.find_first_of(",: ", pos);
    if (end == std::string::npos)
      end = s.size();
    if (end > pos && s.compare(pos, end - pos, t) == 0)
      return true;
    pos = end + 1;
  }
  return false;
}

void append_env_token(const char* var, const char* token) {
  const char* cur = g_getenv(var);
  if (cur == nullptr || cur[0] == '\0') {
    g_setenv(var, token, TRUE);
    return;
  }
  if (env_token_present(cur, token))
    return;
  std::string merged(cur);
  merged.push_back(',');
  merged += token;
  g_setenv(var, merged.c_str(), TRUE);
}

// Configure GTK4's Win32 renderer BEFORE Fontconfig/GTK/Adwaita init.
// Without GSK_RENDERER=cairo, GTK4 probes Vulkan/OpenGL on startup, waking up
// Optimus dGPUs from D3cold and compiling GL shaders (+1.5s to +6.5s cold stall).
// Enabling DComp + full-redraw matches winome.exe's proven DXGI-safe path.
void configure_fast_gtk_renderer_env() {
  const char* force_dcomp = g_getenv("GDK_WIN32_FORCE_DCOMP");
  const bool dcomp_disabled =
      (force_dcomp != nullptr && std::strcmp(force_dcomp, "0") == 0);
  if (!dcomp_disabled) {
    append_env_token("GDK_DEBUG", "dcomp");
    if (force_dcomp == nullptr)
      g_setenv("GDK_WIN32_FORCE_DCOMP", "1", FALSE);
  }
  if (g_getenv("GSK_RENDERER") == nullptr)
    g_setenv("GSK_RENDERER", "cairo", FALSE);

  const char* renderer = g_getenv("GSK_RENDERER");
  const char* allow_partial = g_getenv("WINOME_ALLOW_PARTIAL_REDRAW");
  if (!dcomp_disabled && renderer != nullptr &&
      std::strcmp(renderer, "cairo") == 0 &&
      (allow_partial == nullptr || std::strcmp(allow_partial, "1") != 0)) {
    append_env_token("GSK_DEBUG", "full-redraw");
  }
  if (g_getenv("GTK_A11Y") == nullptr)
    g_setenv("GTK_A11Y", "none", FALSE);
  // Prevent GLib/GIO and libadwaita from probing/autolaunching gdbus.exe on
  // Windows: a wedged or High-IL gdbus.exe session daemon deadlocks
  // g_application_run() inside libgio's WaitForMultipleObjectsEx and adds
  // 10-30s cold-start stalls even with G_APPLICATION_NON_UNIQUE.
  if (g_getenv("DBUS_SESSION_BUS_ADDRESS") == nullptr)
    g_setenv("DBUS_SESSION_BUS_ADDRESS", "disabled:", FALSE);
  if (g_getenv("ADW_DISABLE_PORTAL") == nullptr)
    g_setenv("ADW_DISABLE_PORTAL", "1", FALSE);
  if (g_getenv("GTK_USE_PORTAL") == nullptr)
    g_setenv("GTK_USE_PORTAL", "0", FALSE);
}

struct BootstrapState {
  std::mutex mu;
  bool done = false;
  bool applied = false;
  bool window_ready = false;
  std::atomic<bool> alive{true};

  bool has_live_cfg = false;
  winome::WinomeConfig live_cfg;
  bool shell_online = false;
  bool worker_connected = false;
  winome::WorkerServiceInfo worker_info;
  std::vector<winome::PluginUiSlotSpec> plugin_slots;
  bool slots_loaded = false;
};

struct AppState {
  winome::settings::SettingsContext ctx;
  std::unique_ptr<winome::settings::SettingsWindow> window;
  std::string initial_panel = "appearance";
  bool self_test = false;
  bool bench_startup = false;
  int self_test_exit_code = 0;

  std::shared_ptr<BootstrapState> bootstrap;
  std::thread bootstrap_thread;

  // Monotonic startup phase timestamps (microseconds).
  gint64 t_main_start_us = 0;
  gint64 t_after_disk_cfg_us = 0;
  gint64 t_after_fontmap_us = 0;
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
                                       std::string* out_err = nullptr,
                                       int connect_timeout_ms = 350,
                                       int info_timeout_ms = 450) {
  if (ctx == nullptr || ctx->self_test_mode)
    return;
  if (ctx->system_worker_connected && ctx->system_worker.is_connected())
    return;
  ctx->system_worker_connected = false;
  winome::WorkerServiceConnectOptions opts;
  opts.domain = "system";
  opts.auto_spawn_standalone = false;
  opts.connect_timeout_ms = connect_timeout_ms;
  opts.on_event = [ctx](const std::string& ev, const std::string& data) {
    ctx->dispatch_system_worker_event(ev, data);
  };
  std::string err;
  if (ctx->system_worker.connect(opts, &err)) {
    winome::WorkerServiceInfo info;
    if (ctx->system_worker.query_info(&info, &err, info_timeout_ms)) {
      std::string sub_err;
      (void)ctx->system_worker.subscribe({"system.status"}, &sub_err, 600);
      ctx->system_worker_connected = true;
      ctx->system_worker_info = info;
      return;
    }
    ctx->system_worker.disconnect();
  }
  if (out_err != nullptr)
    *out_err = err;
}

struct BootstrapIdlePayload {
  AppState* state = nullptr;
  std::shared_ptr<BootstrapState> bs;
};

gboolean on_bootstrap_ready_idle(gpointer ud) {
  std::unique_ptr<BootstrapIdlePayload> payload(
      static_cast<BootstrapIdlePayload*>(ud));
  if (!payload || !payload->bs ||
      !payload->bs->alive.load(std::memory_order_acquire) ||
      payload->state == nullptr || !payload->state->window) {
    return G_SOURCE_REMOVE;
  }

  winome::WinomeConfig live_cfg;
  bool has_live_cfg = false;
  bool shell_online = false;
  bool worker_connected = false;
  winome::WorkerServiceInfo worker_info;
  std::vector<winome::PluginUiSlotSpec> slots;
  bool slots_loaded = false;
  {
    std::lock_guard<std::mutex> lk(payload->bs->mu);
    if (payload->bs->applied)
      return G_SOURCE_REMOVE;
    payload->bs->applied = true;
    live_cfg = payload->bs->live_cfg;
    has_live_cfg = payload->bs->has_live_cfg;
    shell_online = payload->bs->shell_online;
    worker_connected = payload->bs->worker_connected;
    worker_info = payload->bs->worker_info;
    slots = std::move(payload->bs->plugin_slots);
    slots_loaded = payload->bs->slots_loaded;
  }

  payload->state->window->apply_async_bootstrap(
      live_cfg, has_live_cfg, shell_online, worker_connected, worker_info,
      std::move(slots), slots_loaded);
  return G_SOURCE_REMOVE;
}

void start_parallel_bootstrap(AppState* state) {
  if (state == nullptr || state->self_test || state->bench_startup)
    return;
  state->ctx.bootstrap_in_flight = true;
  state->bootstrap = std::make_shared<BootstrapState>();
  std::shared_ptr<BootstrapState> bs = state->bootstrap;

  state->bootstrap_thread = std::thread([state, bs]() {
    winome::WinomeConfig live_cfg{};
    bool shell_online = false;
    const bool has_live =
        winome::settings::load_effective_config(&live_cfg, &shell_online);

    bool worker_ok = false;
    winome::WorkerServiceInfo worker_info{};
    {
      winome::WorkerServiceConnectOptions opts;
      opts.domain = "system";
      opts.auto_spawn_standalone = false;
      opts.connect_timeout_ms = 350;
      opts.on_event = [ctx = &state->ctx](const std::string& ev,
                                          const std::string& data) {
        ctx->dispatch_system_worker_event(ev, data);
      };
      std::string err;
      if (state->ctx.system_worker.connect(opts, &err)) {
        if (state->ctx.system_worker.query_info(&worker_info, &err, 450)) {
          std::string sub_err;
          (void)state->ctx.system_worker.subscribe({"system.status"}, &sub_err,
                                                   600);
          worker_ok = true;
        } else {
          state->ctx.system_worker.disconnect();
        }
      }
    }

    std::vector<winome::PluginUiSlotSpec> slots;
    bool slots_loaded = false;
    if (shell_online) {
      if (winome::settings::query_plugin_ui_slots(&slots))
        slots_loaded = true;
    }

    bool need_idle = false;
    {
      std::lock_guard<std::mutex> lk(bs->mu);
      bs->has_live_cfg = has_live;
      bs->live_cfg = std::move(live_cfg);
      bs->shell_online = shell_online;
      bs->worker_connected = worker_ok;
      bs->worker_info = std::move(worker_info);
      bs->plugin_slots = std::move(slots);
      bs->slots_loaded = slots_loaded;
      bs->done = true;
      need_idle = bs->window_ready && !bs->applied &&
                  bs->alive.load(std::memory_order_acquire);
    }
    if (need_idle) {
      auto* payload = new BootstrapIdlePayload{state, bs};
      g_idle_add(on_bootstrap_ready_idle, payload);
    }
  });
}

void on_app_activate(GApplication* app, gpointer ud) {
  auto* state = static_cast<AppState*>(ud);
  if (state == nullptr)
    return;

  const gint64 t_activate_us = g_get_monotonic_time();

  // Adopt parallel bootstrap results immediately if they already finished
  // during Fontconfig + GTK4/Adwaita startup (common case: ~15-40ms IPC vs
  // ~250-500ms toolkit init), avoiding any post-paint rebuild.
  if (state->bootstrap) {
    std::lock_guard<std::mutex> lk(state->bootstrap->mu);
    if (state->bootstrap->done && !state->bootstrap->applied) {
      state->bootstrap->applied = true;
      state->ctx.bootstrap_in_flight = false;
      if (state->bootstrap->has_live_cfg)
        state->ctx.config = state->bootstrap->live_cfg;
      state->ctx.shell_online = state->bootstrap->shell_online;
      state->ctx.system_worker_connected = state->bootstrap->worker_connected;
      if (state->bootstrap->worker_connected)
        state->ctx.system_worker_info = state->bootstrap->worker_info;
      if (state->bootstrap->slots_loaded) {
        state->ctx.cached_plugin_slots = std::move(state->bootstrap->plugin_slots);
        state->ctx.plugin_slots_loaded = true;
      }
    }
  }

  if (!state->window) {
    state->window = std::make_unique<winome::settings::SettingsWindow>(
        ADW_APPLICATION(app), &state->ctx);
  }
  const gint64 t_after_window_us = g_get_monotonic_time();

  state->window->select_panel(state->initial_panel);
  const gint64 t_after_panel_us = g_get_monotonic_time();

  if (state->bootstrap) {
    bool dispatch_now = false;
    {
      std::lock_guard<std::mutex> lk(state->bootstrap->mu);
      state->bootstrap->window_ready = true;
      if (state->bootstrap->done && !state->bootstrap->applied)
        dispatch_now = true;
    }
    if (dispatch_now) {
      auto* payload = new BootstrapIdlePayload{state, state->bootstrap};
      on_bootstrap_ready_idle(payload);
    }
  }

  const auto ms_between = [](gint64 a, gint64 b) -> double {
    return static_cast<double>(b - a) / 1000.0;
  };

  if (state->bench_startup) {
    ensure_console_for_cli_output();
    const auto stats = winome::fonts::get_stats();
    std::printf(
        "winome-settings startup bench: disk_cfg=%.1fms fontmap=%.1fms "
        "gtk_adw_init=%.1fms window_ui=%.1fms panel=%.1fms total=%.1fms "
        "(renderer=%s fonts_isolated=%d font_files=%d)\n",
        ms_between(state->t_main_start_us, state->t_after_disk_cfg_us),
        ms_between(state->t_after_disk_cfg_us, state->t_after_fontmap_us),
        ms_between(state->t_after_fontmap_us, t_activate_us),
        ms_between(t_activate_us, t_after_window_us),
        ms_between(t_after_window_us, t_after_panel_us),
        ms_between(state->t_main_start_us, t_after_panel_us),
        g_getenv("GSK_RENDERER") ? g_getenv("GSK_RENDERER") : "auto",
        stats.isolated_mode ? 1 : 0, stats.total_files_loaded);
    std::fflush(stdout);
    gtk_window_destroy(state->window->window());
    state->window.reset();
    g_application_quit(app);
    return;
  }

  if (state->self_test) {
    const size_t built = state->window->instantiate_all_panels_for_test();
    const gint64 t_after_all_us = g_get_monotonic_time();
    const auto stats = winome::fonts::get_stats();
    std::printf(
        "winome-settings self-test OK: adwaita=%u.%u.%u panels=%zu "
        "fonts_isolated=%d font_files=%d "
        "[fontmap=%.1fms gtk_init=%.1fms ui=%.1fms all_panels=%.1fms total=%.1fms]\n",
        adw_get_major_version(), adw_get_minor_version(),
        adw_get_micro_version(), built, stats.isolated_mode ? 1 : 0,
        stats.total_files_loaded,
        ms_between(state->t_after_disk_cfg_us, state->t_after_fontmap_us),
        ms_between(state->t_after_fontmap_us, t_activate_us),
        ms_between(t_activate_us, t_after_window_us),
        ms_between(t_after_window_us, t_after_all_us),
        ms_between(state->t_main_start_us, t_after_all_us));
    std::fflush(stdout);
    state->self_test_exit_code = (built >= 3) ? 0 : 1;
    gtk_window_destroy(state->window->window());
    state->window.reset();
    g_application_quit(app);
    return;
  }

  state->window->present_and_raise();
}

}  // namespace

int main(int argc, char** argv) {
  const gint64 t_main_start_us = g_get_monotonic_time();
  bool self_test = false;
  bool bench_startup = false;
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
      connect_system_worker_best_effort(&probe_ctx, &werr, 800, 800);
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
    if (std::strcmp(argv[i], "--bench-startup") == 0) {
      bench_startup = true;
    }
  }

  const std::string requested = parse_panel_arg(argc, argv);

  // <5ms Win32 WM_COPYDATA single-instance reactivation fast-path: runs BEFORE
  // Fontconfig, GTK4, libadwaita, or Named Pipe IPC so clicking Settings again
  // from Quick Settings or CLI focuses the open window almost instantaneously.
  if (!self_test && !bench_startup &&
      winome::settings::SettingsWindow::try_activate_existing_instance(
          requested)) {
    return 0;
  }

  configure_fast_gtk_renderer_env();

  AppState state;
  state.t_main_start_us = t_main_start_us;
  state.self_test = self_test;
  state.bench_startup = bench_startup;
  state.ctx.self_test_mode = self_test || bench_startup;
  if (!requested.empty())
    state.initial_panel = requested;

  // Read local config.json from disk synchronously (<1ms) so font profile,
  // language, dark/light scheme, and accent are ready immediately without
  // blocking on Named Pipe IPC.
  if (!self_test)
    state.ctx.config = winome::get_config();
  state.t_after_disk_cfg_us = g_get_monotonic_time();

  // Run Shell IPC config sync, System Worker connection, and plugin UI slots
  // prefetch in parallel with Fontconfig + GTK4 + libadwaita initialization.
  start_parallel_bootstrap(&state);

  // Initialize isolated Fontconfig PangoFontMap BEFORE GTK4/Adwaita startup so
  // winome-settings.exe never crawls C:\Windows\Fonts.
  winome::fonts::FontInitOptions font_opts;
  font_opts.profile = winome::fonts::parse_font_profile(state.ctx.config.font_profile);
  font_opts.set_as_default = true;
  winome::fonts::init_isolated_font_map(font_opts);
  state.t_after_fontmap_us = g_get_monotonic_time();

#if GTK_CHECK_VERSION(4, 18, 0)
  gtk_disable_portals();
#endif

  // Always use G_APPLICATION_NON_UNIQUE (null app_id) to skip GLib's heavy
  // Win32 unique-app/GDBus bootstrap; our lightweight Win32 WM_COPYDATA
  // message window above handles single-instance activation in <5ms.
  AdwApplication* app = adw_application_new(nullptr, G_APPLICATION_NON_UNIQUE);
  g_signal_connect(app, "activate", G_CALLBACK(on_app_activate), &state);

  int status = g_application_run(G_APPLICATION(app), 1, argv);
  if (state.bootstrap)
    state.bootstrap->alive.store(false, std::memory_order_release);
  state.window.reset();
  if (state.bootstrap_thread.joinable())
    state.bootstrap_thread.join();
  state.ctx.system_worker.disconnect();
  g_object_unref(app);
  return self_test ? state.self_test_exit_code : status;
}
