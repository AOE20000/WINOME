# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 WINOME contributors
#
# Zero-GTK cross-process internationalization static library (`libwinome-i18n`)
# with embedded + runtime-overridable JSON locale catalogs.

winome_i18n_catalogs_cpp = custom_target(
  'winome-i18n-catalogs',
  input: files(
    'locales/zh-TW.json',
    'locales/ja.json',
    'locales/ko.json',
  ),
  output: 'winome-i18n-catalogs.cpp',
  command: [
    py,
    files('gen-locales.py'),
    '@OUTPUT@',
    '@INPUT@',
  ],
)

winome_i18n_inc = include_directories('.')

winome_i18n_lib = static_library(
  'winome-i18n',
  [
    files('winome-i18n.cpp'),
    winome_i18n_catalogs_cpp,
  ],
  include_directories: [winome_i18n_inc],
  cpp_args: ['-DUNICODE', '-D_UNICODE'],
)

winome_i18n_dep = declare_dependency(
  link_with: winome_i18n_lib,
  include_directories: [winome_i18n_inc],
)
