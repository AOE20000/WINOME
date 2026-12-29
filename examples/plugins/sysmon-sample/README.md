# WINOME Out-of-Process Plugin Example (`sysmon-sample`)

Each plugin runs inside an isolated **Medium-IL Win32 Job Object** child process
(with a kernel `IsProcessInJob` IPC fence blocking direct Named Pipe bypass) and
exchanges line-delimited JSON messages (`<= 64 KB` per line, rate-limited to
`30 msg/s`) over `stdin` / `stdout` (`stderr` lines are forwarded to the live
plugin log viewer in **Settings -> Extensions -> Logs** and Looking Glass under
tag `plugin:<id>`).

## Install

Use **Settings -> Extensions -> Import Folder / Import .zip**, or copy this
folder (`sysmon-sample/`) to:

```text
%LOCALAPPDATA%\WINOME\plugins\sysmon-sample\
```

Ensure `python.exe` is on `PATH`, then click **Reload** in **Settings -> Extensions**
(or run `winome-ctl.exe plugins list`).

## JSON Line Protocol (`protocol = 2`)

### Host -> Plugin (`stdin`)
- `{"type":"hello","protocol":2,"plugin_id":"...","developer_mode":bool,"dev_allowed":bool,"data_dir":"...","capabilities":[...]}`
- `{"type":"event","event":"topbar.click","slot":"..."}`
- `{"type":"event","event":"quicksettings.toggle","slot":"...","active":bool}`
- `{"type":"event","event":"quicksettings.action","slot":"...","action":"menu_open|middle_click|right_click"}`
- `{"type":"event","event":"ui.event","slot":"...","widget_id":"...","action":"...","value":...}`
- Standard readonly host events (13 types):
  - `desktop.changed` *(requires `desktop.read`)*, `foreground.changed` *(requires `window.read`)*
  - `overview.changed`, `overview.search_changed`, `popover.changed`, `wallpaper.changed`, `monitors.changed`, `theme.changed`, `fullscreen.changed`, `session.lock` *(requires `shell.events` or corresponding granular `*.read` / `search.query`)*
  - `power.changed`, `network.changed`, `media.changed` *(requires `system.events` or `power.read` / `network.read` / `media.read`)*
- `{"type":"event","event":"dev.permission_changed","dev_allowed":bool}`
- `{"type":"query.result","req_id":"...","topic":"shell.context","result":{...}}`
- `{"type":"dev.result","req_id":"...","ok":bool,...}`
- `{"type":"ping"}` / `{"type":"shutdown"}`

### Plugin -> Host (`stdout`)
- `{"type":"ready"}` / `{"type":"pong"}`
- `{"type":"log","level":"info","message":"..."}`
- `{"type":"query","req_id":"...","topic":"shell.state.get|shell.context"}`
- `{"type":"topbar.upsert"|"topbar.remove", ...}` *(requires `topbar`)*
- `{"type":"quicksettings.upsert"|"quicksettings.remove", ...}` *(requires `quicksettings`)*
- `{"type":"ui.slot.upsert"|"ui.slot.remove","slot":"topbar.{left,center,right}|quick_settings.{header,toggles,sliders,footer,menu:<slot>}|calendar.{sidebar,events,notifications_header}|overview.{search,window_menu}|dash.context_menu|app_grid.context_menu|tray.{popover_header,popover_footer}|winx.menu|run.providers|background_apps.actions|settings.{panel,prefs,group:<panel_id>}", ...}` *(16 declarative GNOME/Adwaita widgets: `action_row`, `switch_row`, `combo_row`, `slider_row`, `entry_row`, `expander_row`, `preferences_group`, `button`, `icon_button`, `menu_button`, `progress_bar`, `level_bar`, `badge`, `status_card`, `label`, `separator`)*
- `{"type":"search.upsert"|"search.remove"|"search.clear"|"search.results", ...}` *(requires `search` / `search.query`)*
- `{"type":"context_menu.upsert"|"context_menu.remove", ...}` *(requires `context_menu`)*
- `{"type":"ui.dialog.show", ...}` *(requires `ui.dialog`)*
- `{"type":"notify","title":"...","body":"...","app_name":"..."}` *(requires `notify`)*
- `{"type":"dev.invoke"|"dev.style.upsert"|"dev.style.remove"|"dev.module.save"|"dev.module.delete"|"dev.module.run"|"dev.module.stop", ...}` *(requires Developer Mode + per-extension DEV authorization + `dev:<domain>.*` capability)*

## Circuit Breaker & Safe Mode
- `3` unexpected exits within `60s` automatically trip the plugin (`Tripped`) and clear all of its UI widgets and style layers.
- Recover via **Settings -> Extensions -> Restart** or `winome-ctl.exe plugins reset <id>`.
- Launching `winome.exe --safe-mode` skips starting all plugins and DEV modules.
