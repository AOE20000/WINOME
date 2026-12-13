project('winome', ['c', 'cpp'],
  version: '0.0.0',
  meson_version: '>= 1.3.0',
  default_options: [
    'cpp_std=c++17',
    'c_std=c11',
    'warning_level=2',
    'buildtype=debugoptimized',
  ],
  license: 'GPL-2.0-only',
)

py = find_program('python3', 'python')
ver_info = run_command(
  py,
  meson.current_source_dir() / 'tools' / 'resolve-version.py',
  '--meson-lines',
  '--version', get_option('winome_version'),
  check: true,
).stdout().strip().splitlines()

winome_version = ver_info[0]
winome_version_quad = ver_info[1]
winome_version_dot = ver_info[2]
winome_rc_fileflags = ver_info[3]

ver_conf = configuration_data()
ver_conf.set_quoted('WINOME_VERSION', winome_version)
ver_conf.set('WINOME_VERSION_QUAD', winome_version_quad)
ver_conf.set_quoted('WINOME_VERSION_DOT', winome_version_dot)
configure_file(output: 'winome-version.h', configuration: ver_conf)

rc_conf = configuration_data()
rc_conf.set('WINOME_VERSION', winome_version)
rc_conf.set('WINOME_VERSION_QUAD', winome_version_quad)
rc_conf.set('WINOME_RC_FILEFLAGS', winome_rc_fileflags)

winome_root_inc = include_directories('.')
windows = import('windows')

gtk4_dep = dependency('gtk4', version: '>= 4.0')
libadwaita_dep = dependency('libadwaita-1', version: '>= 1.5', required: get_option('build_settings'))
fontconfig_dep = dependency('fontconfig')
pangoft2_dep = dependency('pangoft2')
sqlite3_dep = dependency('sqlite3')
zlib_dep = dependency('zlib')

cc = meson.get_compiler('cpp')

subdir('st-compat')
subdir('i18n')
subdir('fonts')
subdir('worker')
subdir('ctl')
if get_option('build_settings') and libadwaita_dep.found()
  subdir('settings')
endif
subdir('src')
subdir('bin')
subdir('tests')
