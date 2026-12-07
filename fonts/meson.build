# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors
#
# Standalone cross-process isolated Fontconfig + Windows native / GNOME 48+
# Adwaita Sans Pango font library (`libwinome-fonts`) shared by winome.exe and
# future independent GTK4/libadwaita Stage 3/4 processes (winome-files,
# winome-settings) so no process ever crawls C:\Windows\Fonts.

gnome_fonts = import('gnome')

adwaita_font_copies = []
foreach font : [
    'AdwaitaSans-Regular.ttf',
    'AdwaitaSans-Italic.ttf',
  ]
  adwaita_font_copies += configure_file(
    input: 'data' / font,
    output: font,
    copy: true,
  )
endforeach

# Manual registration ensures static_library linking never drops the resource
# constructor on MinGW ld / LTO builds; winome-fonts.cpp registers explicitly.
winome_fonts_resources = gnome_fonts.compile_resources(
  'winome-fonts-resources',
  'winome-fonts.gresource.xml',
  source_dir: [meson.current_build_dir()],
  dependencies: [adwaita_font_copies],
  c_name: 'winome_fonts',
  export: true,
  extra_args: ['--manual-register'],
)

winome_fonts_inc = include_directories('.')

winome_fonts_lib = static_library(
  'winome-fonts',
  [
    files('winome-fonts.cpp'),
    winome_fonts_resources,
  ],
  dependencies: [
    gtk4_dep,
    fontconfig_dep,
    pangoft2_dep,
    cc.find_library('shell32', required: true),
    cc.find_library('ole32', required: true),
  ],
  include_directories: [winome_fonts_inc],
  cpp_args: ['-DUNICODE', '-D_UNICODE'],
)

winome_fonts_dep = declare_dependency(
  link_with: winome_fonts_lib,
  dependencies: [gtk4_dep, fontconfig_dep, pangoft2_dep],
  include_directories: [winome_fonts_inc],
)
