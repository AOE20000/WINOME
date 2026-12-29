// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Modular unit test runner for WINOME. Individual subsystem test suites live
// in tests/test-*.cpp and share tests/test-harness.h.

#include "test-harness.h"

namespace winome_test {
int g_failures = 0;
}  // namespace winome_test

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  winome_test::ScopedTempConfigDir temp_dir;

  winome_test::run_core_config_tests(&temp_dir);
  winome_test::run_overview_and_appgrid_tests();
  winome_test::run_shell_and_system_tests();
  winome_test::run_ipc_plugins_and_dev_tests();
  winome_test::run_worker_and_phase_tests();
  winome_test::run_regression_and_touch_tests();

  // Regression guard: ensure no test suite cleared or mutated WINOME_CONFIG_DIR
  // (clearing it leaks subsequent update_config() writes onto the user's real
  // %LOCALAPPDATA%\WINOME\config.json).
  {
    wchar_t cur_cfg_dir[MAX_PATH] = {};
    DWORD got = GetEnvironmentVariableW(L"WINOME_CONFIG_DIR", cur_cfg_dir,
                                        MAX_PATH);
    CHECK(got > 0 && std::wstring(cur_cfg_dir) == temp_dir.dir);
  }

  if (winome_test::g_failures == 0)
    std::printf("ALL WINOME UNIT TESTS PASSED\n");
  return winome_test::g_failures == 0 ? 0 : 1;
}
