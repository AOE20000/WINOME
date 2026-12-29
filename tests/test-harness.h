// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Shared test harness, assertion macros, scoped temp config directory, and
// subsystem test suite entrypoints for winome-tests.

#pragma once

#include "app-grid.h"
#include "app-grid-layout.h"
#include "app-index.h"
#include "appbar-worker.h"
#include "tray-host.h"
#include "touchpad-gestures.h"
#include "background-apps.h"
#include "cairo-utils.h"
#include "config.h"
#include "crash-dialog.h"
#include "debug-runtime.h"
#include "dev-modules.h"
#include "diagnostics-export.h"
#include "end-session-dialog.h"
#include "../ctl/ctl-protocol.h"
#include "fonts.h"
#include "winome-fonts.h"
#include "host-utils.h"
#include "hot-corner.h"
#include "i18n.h"
#include "json-lite.h"
#include "jump-list.h"
#include "win32-string.h"
#include "winome-i18n.h"
#include "live-wallpaper.h"
#include "osd-window.h"
#include "wallpaper-resolver.h"
#include "monitor-manager.h"
#include "native-taskbar.h"
#include "notifications.h"
#include "overview-dash.h"
#include "overview-layout.h"
#include "overview-search.h"
#include "overview-secondary.h"
#include "dcomp-wallpaper-layer.h"
#include "overview-thumbs.h"
#include "overview-trigger.h"
#include "fullscreen-watcher.h"
#include "winome-version.h"
#include "perf-metrics.h"
#include "plugin-host.h"
#include "power-modes.h"
#include "quick-settings.h"
#include "run-dialog.h"
#include "settings-window.h"
#include "../settings/settings-sync.h"
#include "shell-ipc.h"
#include "shell-layer-manager.h"
#include "shell-panel.h"
#include "st-engine.h"
#include "anim-driver.h"
#include "swipe-tracker.h"
#include "ui-scale.h"
#include "system-status.h"
#include "systray.h"
#include "virtual-desktop.h"
#include "workspace-manager.h"
#include "wifi-networks.h"
#include "window-theming.h"
#include "win-event-hook.h"
#include "winrt-bridge.h"
#include "worker-protocol.h"
#include "worker-service-client.h"
#include "worker-shm.h"
#include "worker-supervisor.h"

#include <cmath>
#include <zlib.h>

#include <windows.h>
#include <d3d11.h>
#include <dcomptypes.h>
#include <dxgi1_3.h>
#include <dwmapi.h>
#include <glib.h>
#include <pango/pangocairo.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace winome_test {

extern int g_failures;

inline void check_true(bool cond, const char* expr, const char* file, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL %s:%d: expected %s\n", file, line, expr);
    ++g_failures;
  }
}

inline void check_streq(const char* actual,
                        const char* expected,
                        const char* file,
                        int line) {
  if ((actual == nullptr) != (expected == nullptr) ||
      (actual != nullptr && std::strcmp(actual, expected) != 0)) {
    std::fprintf(stderr, "FAIL %s:%d: got \"%s\", expected \"%s\"\n",
                 file, line,
                 actual ? actual : "<null>",
                 expected ? expected : "<null>");
    ++g_failures;
  }
}

struct ScopedEnvVar {
  std::wstring name;
  std::wstring prev;
  bool had_prev = false;

  ScopedEnvVar(const wchar_t* var_name, const wchar_t* new_val)
      : name(var_name ? var_name : L"") {
    if (!name.empty()) {
      DWORD len = GetEnvironmentVariableW(name.c_str(), nullptr, 0);
      if (len > 0) {
        prev.resize(len);
        DWORD got = GetEnvironmentVariableW(name.c_str(), &prev[0], len);
        if (got > 0 && got < len) {
          prev.resize(got);
          had_prev = true;
        }
      }
      SetEnvironmentVariableW(name.c_str(), new_val);
    }
  }
  ~ScopedEnvVar() {
    if (!name.empty()) {
      SetEnvironmentVariableW(name.c_str(), had_prev ? prev.c_str() : nullptr);
    }
  }
};

struct ScopedTempConfigDir {
  std::wstring dir;
  ScopedTempConfigDir() {
    wchar_t tmp[MAX_PATH] = {};
    DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n > 0 && n < MAX_PATH) {
      dir = std::wstring(tmp) + L"winome_test_" +
            std::to_wstring(GetCurrentProcessId());
      CreateDirectoryW(dir.c_str(), nullptr);
      SetEnvironmentVariableW(L"WINOME_CONFIG_DIR", dir.c_str());
    }
  }
  ~ScopedTempConfigDir() {
    SetEnvironmentVariableW(L"WINOME_CONFIG_DIR", nullptr);
    if (!dir.empty()) {
      DeleteFileW((dir + L"\\config.json").c_str());
      DeleteFileW((dir + L"\\config.json.tmp").c_str());
      DeleteFileW((dir + L"\\app-grid-layout.json").c_str());
      DeleteFileW((dir + L"\\app-grid-layout.json.tmp").c_str());
      RemoveDirectoryW(dir.c_str());
    }
  }
};

// Subsystem test suite entrypoints (split out of test-main.cpp under Item #65
// to eliminate GCC -fvar-tracking-assignments warnings and accelerate rebuilds).
void run_core_config_tests(ScopedTempConfigDir* temp_dir);
void run_overview_and_appgrid_tests();
void run_shell_and_system_tests();
void run_ipc_plugins_and_dev_tests();
void run_worker_and_phase_tests();
void run_regression_and_touch_tests();

}  // namespace winome_test

#define CHECK(cond) ::winome_test::check_true((cond), #cond, __FILE__, __LINE__)
#define CHECK_STREQ(a, b) \
  ::winome_test::check_streq((a), (b), __FILE__, __LINE__)
