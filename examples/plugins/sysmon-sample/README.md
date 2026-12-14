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

## JSON Line Protocol (`protocol = 1`)

### Host -> Plugin (`stdin`)
- `{"type":"hello","protocol":1,"plugin_id":"...","developer_mode":bool,"capabilities":[...]}`
- `{"type":"event","event":"topbar.click","slot":"..."}`
- `{"type":"event","event":"quicksettings.toggle","slot":"...","active":bool}`
- `{"type":"event","event":"ui.event","slot":"...","item_id":"...","widget_id":"...","value":...}`
- Standard readonly host events (requires `shell.events`, or specific scoped capabilities):
  - `desktop.changed`, `overview.state`, `wallpaper.changed`, `monitors.changed`,
    `theme.changed`, `fullscreen.changed`, `session.lock`, `foreground.changed`
    *(requires `window.read`)*, `power.changed`, `network.changed`, `media.changed`
- `{"type":"event","event":"dev.permission_changed","dev_allowed":bool}`
- `{"type":"query.result","req_id":"...","ok":bool,"result":{...}}`
- `{"type":"dev.result","req_id":"...","ok":bool,...}`
- `{"type":"ping"}` / `{"type":"shutdown"}`

### Plugin -> Host (`stdout`)
- `{"type":"ready"}` / `{"type":"pong"}`
- `{"type":"log","level":"info","message":"..."}`
- `{"type":"query","req_id":"...","topic":"shell.context"}`
- `{"type":"topbar.upsert"|"topbar.remove", ...}` *(requires `topbar`)*
- `{"type":"quicksettings.upsert"|"quicksettings.remove", ...}` *(requires `quicksettings`)*
- `{"type":"ui.slot.upsert"|"ui.slot.remove","slot":"topbar|quick_settings.header|quick_settings.grid|quick_settings.footer|calendar.sidebar|calendar.footer|overview.search|context.panel|context.dash|settings.prefs", ...}` *(declarative GNOME/Adwaita widgets: `switch_row`, `action_row`, `combo_row`, `slider_row`, `entry_row`, `progress_bar`, `label`, `button`, `badge`)*
- `{"type":"notify","title":"...","body":"...","app_name":"..."}` *(requires `notify`)*
- `{"type":"dev.module.save"|"dev.module.run"|"dev.module.stop", ...}` *(requires Developer Mode + per-extension DEV authorization + `dev:<domain>.*` capability)*

## Circuit Breaker & Safe Mode
- `3` unexpected exits within `60s` automatically trip the plugin (`Tripped`) and clear all of its UI widgets and style layers.
- Recover via **Settings -> Extensions -> Restart** or `winome-ctl.exe plugins reset <id>`.
- Launching `winome.exe --safe-mode` skips starting all plugins and DEV modules.
