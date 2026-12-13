# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors
#
# Unified runtime output directory (`<builddir>/bin/`).
# All four production executables (winome.exe, winome-worker.exe,
# winome-ctl.exe, winome-settings.exe) are linked directly into the same
# directory — matching the final portable/installed 1:1 layout without any
# post-build copy targets or cross-directory binary probing.
#
# Each module's sources, Win32 resources, and compile-time dependency
# firewalls remain isolated in their respective subdirectory meson.build files.

winome_worker = executable('winome-worker',
  [winome_worker_sources, winome_worker_res],
  dependencies: worker_deps,
  include_directories: [winome_root_inc, winome_worker_src_inc],
  cpp_args: ['-DUNICODE', '-D_UNICODE', '-DWINOME_NO_GLIB'],
  win_subsystem: 'windows',
  install: true,
)

winome_ctl = executable('winome-ctl',
  [winome_ctl_sources, winome_ctl_res],
  dependencies: [winome_service_client_dep],
  include_directories: [winome_root_inc],
  cpp_args: ['-DUNICODE', '-D_UNICODE', '-DWINOME_NO_GLIB'],
  win_subsystem: 'console',
  install: true,
)

if get_option('build_settings') and libadwaita_dep.found()
  winome_settings = executable('winome-settings',
    [winome_settings_sources, winome_settings_res],
    dependencies: winome_settings_deps,
    include_directories: [winome_root_inc, winome_settings_inc, winome_settings_src_inc],
    cpp_args: ['-DUNICODE', '-D_UNICODE', '-DWINOME_NO_GLIB'],
    win_subsystem: 'windows',
    install: true,
  )
endif

winome_exe = executable('winome',
  [winome_sources, resources, winome_ver_res],
  dependencies: winome_deps,
  include_directories: [winome_src_inc, winome_root_inc],
  cpp_args: ['-DUNICODE', '-D_UNICODE', '-DWINOME_SHELL_MEDIA_PROXY'],
  win_subsystem: 'windows',
  install: true,
)
