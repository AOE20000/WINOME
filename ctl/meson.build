# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors

winome_ctl_rc = configure_file(
  input: 'winome-ctl.rc.in',
  output: 'winome-ctl.rc',
  configuration: rc_conf,
)
winome_ctl_res = windows.compile_resources(winome_ctl_rc)

winome_ctl = executable('winome-ctl',
  [files('winome-ctl.cpp'), winome_ctl_res],
  dependencies: [winome_service_client_dep],
  include_directories: [winome_root_inc],
  cpp_args: ['-DUNICODE', '-D_UNICODE', '-DWINOME_NO_GLIB'],
  win_subsystem: 'console',
  install: true,
)
