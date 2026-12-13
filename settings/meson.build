# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors
#
# Standalone Medium-IL GNOME Settings executable (`winome-settings.exe`).
# Clean-room GPL-2.0-only implementation linking GTK4 + libadwaita
# (LGPL-2.1-or-later), libwinome-fonts, and libwinome-service-client.

winome_settings_manifest = configure_file(
  input: 'winome-settings.manifest',
  output: 'winome-settings.manifest',
  copy: true,
)

winome_settings_rc = configure_file(
  input: 'winome-settings.rc.in',
  output: 'winome-settings.rc',
  configuration: rc_conf,
)
winome_settings_res = windows.compile_resources(
  winome_settings_rc,
  depend_files: [winome_settings_manifest],
)

winome_settings_deps = [
  gtk4_dep,
  libadwaita_dep,
  winome_fonts_dep,
  winome_i18n_dep,
  winome_service_client_dep,
  cc.find_library('advapi32', required: true),
  cc.find_library('dwmapi', required: true),
  cc.find_library('ole32', required: true),
  cc.find_library('oleaut32', required: true),
  cc.find_library('shell32', required: true),
  cc.find_library('shlwapi', required: true),
  cc.find_library('user32', required: true),
]

winome_settings = executable('winome-settings',
  [
    files(
      'main.cpp',
      'shell-client.cpp',
      'panel-registry.cpp',
      'panels-hardware.cpp',
      'panels-extended.cpp',
      'settings-window.cpp',
      '../src/config.cpp',
      '../src/host-utils.cpp',
    ),
    winome_settings_res,
  ],
  dependencies: winome_settings_deps,
  include_directories: [winome_root_inc, include_directories('../src')],
  cpp_args: ['-DUNICODE', '-D_UNICODE', '-DWINOME_NO_GLIB'],
  win_subsystem: 'windows',
  install: true,
)
