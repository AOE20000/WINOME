winome_sources = files(
  'main.cpp',
  'config.cpp',
  'i18n.cpp',
  'shell-panel.cpp',
  'fonts.cpp',
  'native-taskbar.cpp',
  'host-utils.cpp',
  'perf-metrics.cpp',
  'win-event-hook.cpp',
  'overview-trigger.cpp',
  'media-worker-proxy.cpp',
  'wallpaper-resolver.cpp',
  'overview.cpp',
  'overview-layout.cpp',
  'overview-dash.cpp',
  'overview-search.cpp',
  'overview-thumbs.cpp',
  'app-index.cpp',
  'jump-list.cpp',
  'app-grid-layout.cpp',
  'app-grid.cpp',
  'explorer-worker-proxy.cpp',
  'workspace-manager.cpp',
  'osd-window.cpp',
  'fullscreen-watcher.cpp',
  'monitor-manager.cpp',
  'hot-corner.cpp',
  'system-worker-proxy.cpp',
  'easing.cpp',
  'notifications.cpp',
  'background-apps.cpp',
  'settings-window.cpp',
  'quick-settings.cpp',
  'end-session-dialog.cpp',
  'shell-ipc.cpp',
  'window-theming.cpp',
  'crash-dialog.cpp',
  'diagnostics-export.cpp',
  'debug-runtime.cpp',
  'dev-channel.cpp',
  'looking-glass.cpp',
  'plugin-host.cpp',
  'run-dialog.cpp',
  'calendar.cpp',
  'st-engine.cpp',
  'worker-protocol.cpp',
  'worker-shm.cpp',
  'worker-supervisor.cpp',
)

winome_src_inc = include_directories('.')

cc = meson.get_compiler('cpp')

shell32_dep = cc.find_library('shell32', required: true)
user32_dep = cc.find_library('user32', required: true)
gdi32_dep = cc.find_library('gdi32', required: true)
psapi_dep = cc.find_library('psapi', required: true)
shlwapi_dep = cc.find_library('shlwapi', required: true)
advapi32_dep = cc.find_library('advapi32', required: true)
ole32_dep = cc.find_library('ole32', required: true)
oleaut32_dep = cc.find_library('oleaut32', required: true)
wininet_dep = cc.find_library('wininet', required: true)
dwmapi_dep = cc.find_library('dwmapi', required: true)
version_dep = cc.find_library('version', required: true)
powrprof_dep = cc.find_library('powrprof', required: true)
bcrypt_dep = cc.find_library('bcrypt', required: true)
epoxy_dep = dependency('epoxy', required: true)

gnome = import('gnome')

subdir('theme')

resources = gnome.compile_resources('winome-resources',
  'theme/winome.gresource.xml',
  source_dir: [meson.current_build_dir() / 'theme', meson.current_source_dir() / 'theme'],
  dependencies: [gnome_shell_gtk4_css, gnome_shell_dark_css],
)

winome_rc = configure_file(
  input: 'winome.rc.in',
  output: 'winome.rc',
  configuration: rc_conf,
)
winome_ver_res = windows.compile_resources(winome_rc)

executable('winome',
  [winome_sources, resources, winome_ver_res],
  dependencies: [gtk4_dep, winome_fonts_dep, winome_i18n_dep, zlib_dep, shell32_dep, user32_dep, gdi32_dep, psapi_dep, shlwapi_dep, advapi32_dep, ole32_dep, oleaut32_dep, dwmapi_dep, version_dep, stcompat_dep, epoxy_dep],
  include_directories: [winome_src_inc, winome_root_inc, include_directories('.')],
  cpp_args: ['-DUNICODE', '-D_UNICODE', '-DWINOME_SHELL_MEDIA_PROXY'],
  win_subsystem: 'windows',
  install: true,
)

# Keep build/src/winome-worker.exe synchronized with build/worker/winome-worker.exe
# on every incremental ninja build so winome.exe never launches a stale worker.
custom_target('winome-worker-sync',
  input: winome_worker,
  output: 'winome-worker.exe',
  command: [py, '-c', 'import shutil, sys; shutil.copy2(sys.argv[1], sys.argv[2])', '@INPUT@', '@OUTPUT@'],
  build_by_default: true,
)

custom_target('winome-ctl-sync',
  input: winome_ctl,
  output: 'winome-ctl.exe',
  command: [py, '-c', 'import shutil, sys; shutil.copy2(sys.argv[1], sys.argv[2])', '@INPUT@', '@OUTPUT@'],
  build_by_default: true,
)

if get_option('build_settings') and libadwaita_dep.found()
  custom_target('winome-settings-sync',
    input: winome_settings,
    output: 'winome-settings.exe',
    command: [py, '-c', 'import shutil, sys; shutil.copy2(sys.argv[1], sys.argv[2])', '@INPUT@', '@OUTPUT@'],
    build_by_default: true,
  )
endif
