# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors

winome_test_inc = include_directories('../src')

test_deps = [
  gtk4_dep,
  winome_fonts_dep,
  winome_i18n_dep,
  sqlite3_dep,
  zlib_dep,
  stcompat_dep,
  cc.find_library('shell32', required: true),
  cc.find_library('user32', required: true),
  cc.find_library('gdi32', required: true),
  cc.find_library('advapi32', required: true),
  cc.find_library('ole32', required: true),
  cc.find_library('oleaut32', required: true),
  cc.find_library('wininet', required: true),
  cc.find_library('dwmapi', required: true),
  cc.find_library('powrprof', required: true),
  cc.find_library('shlwapi', required: true),
  cc.find_library('version', required: true),
  cc.find_library('psapi', required: true),
  cc.find_library('bcrypt', required: true),
]

winome_mock_plugin = executable('winome-mock-plugin',
  files('mock-plugin.cpp'),
  win_subsystem: 'console',
)

# Standalone zero-shell-coupling probe executable proving Stage 3/4 processes
# can link ONLY `winome_fonts_dep` to share WINOME's isolated Fontconfig map.
winome_font_probe = executable('winome-font-probe',
  files('font-probe.cpp'),
  dependencies: [winome_fonts_dep],
  win_subsystem: 'console',
)

winome_tests = executable('winome-tests',
  files(
    'test-main.cpp',
    'test-core-config.cpp',
    'test-overview-appgrid.cpp',
    'test-shell-system.cpp',
    'test-ipc-plugins-dev.cpp',
    'test-workers-phases.cpp',
    'test-regressions-touch.cpp',
    '../src/config.cpp',
    '../src/i18n.cpp',
    '../src/host-utils.cpp',
    '../src/shell-layer-manager.cpp',
    '../src/shell-modal-lightbox.cpp',
    '../src/shell-touch-compat.cpp',
    '../src/ui-scale.cpp',
    '../src/perf-metrics.cpp',
    '../src/system-status.cpp',
    '../src/winrt-bridge.cpp',
    '../src/notifications.cpp',
    '../src/systray.cpp',
    '../src/background-apps.cpp',
    '../src/native-taskbar.cpp',
    '../src/appbar-worker.cpp',
    '../src/tray-host.cpp',
    '../src/touchpad-gestures.cpp',
    '../src/monitor-manager.cpp',
    '../src/easing.cpp',
    '../src/wifi-networks.cpp',
    '../src/power-modes.cpp',
    '../src/overview-layout.cpp',
    '../src/dcomp-wallpaper-layer.cpp',
    '../src/live-wallpaper.cpp',
    '../src/wallpaper-resolver.cpp',
    '../src/overview-search.cpp',
    '../src/app-index.cpp',
    '../src/jump-list.cpp',
    '../src/app-grid-layout.cpp',
    '../src/app-grid.cpp',
    '../src/fonts.cpp',
    '../src/st-engine.cpp',
    '../src/virtual-desktop.cpp',
    '../src/workspace-manager.cpp',
    '../src/end-session-dialog.cpp',
    '../src/shell-ipc.cpp',
    '../src/window-theming.cpp',
    '../src/crash-dialog.cpp',
    '../src/diagnostics-export.cpp',
    '../src/debug-runtime.cpp',
    '../src/dev-channel.cpp',
    '../src/dev-modules-store.cpp',
    '../src/dev-modules.cpp',
    '../src/plugin-host.cpp',
    '../src/plugin-ui-schema.cpp',
    '../src/plugin-ui-gtk.cpp',
    '../src/run-dialog.cpp',
    '../src/worker-protocol.cpp',
    '../src/worker-shm.cpp',
    '../src/worker-service-client.cpp',
    '../src/worker-supervisor.cpp',
  ) + resources,
  dependencies: test_deps,
  include_directories: [winome_test_inc, winome_root_inc],
  cpp_args: ['-DUNICODE', '-D_UNICODE'],
)

test('unit-tests', winome_tests,
  depends: [winome_mock_plugin, winome_font_probe, winome_worker],
  # Spawns GTK4/fontconfig + live mock plugin + 4 worker domains; slower CI VMs
  # running css-converter concurrently can exceed Meson's 30s default timeout.
  timeout: 120,
)

test('font-lib-standalone', winome_font_probe,
  timeout: 30,
)

python3 = find_program('python3', 'python')
test('css-converter', python3,
  args: [files('test-css-converter.py'),
         meson.project_source_root() / 'tools' / 'convert-st-css.py'],
  # Full-theme conversion plus GTK4 parse/icon checks take ~30s on slower hosts.
  timeout: 120,
)
test('version-resolver', python3,
  args: [meson.project_source_root() / 'tools' / 'resolve-version.py',
         '--self-test'],
)
test('dev-hotswap', python3,
  args: [meson.project_source_root() / 'tools' / 'dev-hotswap.py',
         '--self-test'],
)

if get_option('build_settings') and libadwaita_dep.found()
  test('settings-license-guard', python3,
    args: [meson.project_source_root() / 'tools' / 'check-settings-licenses.py',
           meson.project_source_root() / 'settings'],
  )
  test('settings-smoke', winome_settings,
    args: ['--self-test'],
    timeout: 30,
  )
endif
