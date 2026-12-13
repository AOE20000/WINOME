# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors

winome_ctl_rc = configure_file(
  input: 'winome-ctl.rc.in',
  output: 'winome-ctl.rc',
  configuration: rc_conf,
)
winome_ctl_res = windows.compile_resources(winome_ctl_rc)

winome_ctl_sources = files('winome-ctl.cpp')
