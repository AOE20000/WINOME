# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors
#
# Compile-time firewall: winome-worker.exe MUST NOT link GTK4, GLib, Pango,
# Cairo, Fontconfig, Epoxy, or StCompat.

worker_cc = meson.get_compiler('cpp')

winome_worker_rc = configure_file(
  input: 'winome-worker.rc.in',
  output: 'winome-worker.rc',
  configuration: rc_conf,
)
winome_worker_res = windows.compile_resources(winome_worker_rc)

worker_deps = [
  sqlite3_dep,
  worker_cc.find_library('advapi32', required: true),
  worker_cc.find_library('psapi', required: true),
  worker_cc.find_library('ole32', required: true),
  worker_cc.find_library('oleaut32', required: true),
  worker_cc.find_library('shell32', required: true),
  worker_cc.find_library('user32', required: true),
  worker_cc.find_library('gdi32', required: true),
  worker_cc.find_library('dwmapi', required: true),
  worker_cc.find_library('powrprof', required: true),
  worker_cc.find_library('wininet', required: true),
  worker_cc.find_library('shlwapi', required: true),
  worker_cc.find_library('bcrypt', required: true),
]

winome_worker = executable('winome-worker',
  [
    files(
      'worker-main.cpp',
      'worker-shims.cpp',
      'domain-system.cpp',
      'domain-explorer.cpp',
      'domain-media.cpp',
      '../src/worker-protocol.cpp',
      '../src/worker-shm.cpp',
      '../src/host-utils.cpp',
      '../src/winrt-bridge.cpp',
      '../src/wifi-networks.cpp',
      '../src/system-status.cpp',
      '../src/power-modes.cpp',
      '../src/virtual-desktop.cpp',
      '../src/systray.cpp',
      '../src/live-wallpaper.cpp',
      '../src/app-index.cpp',
    ),
    winome_worker_res,
  ],
  dependencies: worker_deps,
  include_directories: [winome_root_inc, include_directories('../src')],
  cpp_args: ['-DUNICODE', '-D_UNICODE', '-DWINOME_NO_GLIB'],
  win_subsystem: 'windows',
  install: true,
)

# Zero-GTK reusable cross-process client library for independent Stage 3/4
# executables (winome-ctl, winome-files, winome-settings) to connect to shared
# winome-worker domain services without duplicating Win32/COM/WinRT monitors.
winome_service_client_lib = static_library('winome-service-client',
  files(
    '../src/worker-protocol.cpp',
    '../src/worker-shm.cpp',
    '../src/worker-service-client.cpp',
  ),
  include_directories: [winome_root_inc, include_directories('../src')],
  cpp_args: ['-DUNICODE', '-D_UNICODE', '-DWINOME_NO_GLIB'],
)

winome_service_client_dep = declare_dependency(
  link_with: winome_service_client_lib,
  dependencies: [
    worker_cc.find_library('advapi32', required: true),
  ],
  include_directories: [winome_root_inc, include_directories('../src')],
)
