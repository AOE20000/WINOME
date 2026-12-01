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
  worker_cc.find_library('advapi32', required: true),
  worker_cc.find_library('psapi', required: true),
]

winome_worker = executable('winome-worker',
  [
    files(
      'worker-main.cpp',
      '../src/worker-protocol.cpp',
      '../src/worker-shm.cpp',
    ),
    winome_worker_res,
  ],
  dependencies: worker_deps,
  include_directories: [winome_root_inc, include_directories('../src')],
  cpp_args: ['-DUNICODE', '-D_UNICODE'],
  win_subsystem: 'windows',
  install: true,
)
