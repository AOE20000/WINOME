# WINOME 插件与扩展开发指南

> 本文档面向第三方扩展开发者，覆盖 WINOME Plugin 2.0 架构、沙盒安全边界、`manifest.json` 规范、声明式 UI 组件与全部槽位、宿主事件总线、快速设置折叠菜单与中键/右键交互，以及 DEV 通道受控接入方式。

---

## 1. 架构概览与安全边界

WINOME 采用 **进程外 stdio JSON 插件宿主**（`src/plugin-host.cpp`），每个插件作为独立子进程运行，具备以下工程与安全保证：

1. **强制 Medium-IL 沙盒隔离**：即便 `winome.exe` 以管理员（High IL）权限运行，宿主仍通过受限令牌将所有第三方插件降权至 **Medium IL** 启动，并纳入独立的 Win32 **Job Object**（默认内存上限 `64 MB`，可在 `manifest.json` 中声明 `max_memory_mb`，宿主退出时自动终止子进程树）。
2. **禁止静默提权与 DEV 通道自追加（安全红线）**：
   - 插件 **不能** 以常驻管理员身份运行；若扩展在用户主动点击后确需一次性提权操作（如写入受保护硬件参数），应由扩展拉起短生命周期的原生 UAC Helper（触发系统确认弹窗），或经由受控 DEV Broker 执行白名单原语。
   - 插件 **不能** 自行修改磁盘 `config.json` 将自己追加到 `dev_allowed_plugins`（`reload_config()` 运行期锁存特权字段，且内核级 `IsProcessInJob` 围栏会直接拒绝插件私连 `\\.\pipe\WINOME_Shell_IPC`）。所有 `dev.*` 调用必须同时满足：**用户在设置中心手动开启 Developer Mode** + **用户在「扩展」页显式授权该插件** + **插件 `manifest.json` 声明对应 `dev:<prefix>` 范围**。
3. **限流与熔断**：
   - 速率限制：单插件 stdin/stdout 入站限流 **30 msg/s**，超限返回 `{"type":"error","code":"rate_limited","op":"<msg.type>"}`。
   - 崩溃熔断：60 秒内连续异常退出 **3 次** 自动进入 `Tripped` 熔断态，防止拖垮桌面壳层。

---

## 2. 目录结构与 `manifest.json`

插件安装目录位于 `%LOCALAPPDATA%\WINOME\plugins\<plugin-id>\`，支持通过 `winome-settings.exe` →「扩展」直接导入 `.zip` 包。

```json
{
  "id": "com.example.quick-tools",
  "name": "Quick Tools",
  "version": "1.0.0",
  "description": "Quick Settings collapsible menu + live search calculator",
  "author": "Your Name",
  "homepage": "https://example.com/quick-tools",
  "exec": "python",
  "args": ["plugin.py"],
  "max_memory_mb": 64,
  "capabilities": [
    "topbar",
    "quicksettings",
    "ui.slots",
    "calendar",
    "search",
    "search.query",
    "shell.events",
    "desktop.read",
    "overview.read",
    "notify"
  ]
}
```

### 权限（`capabilities`）速查表

| 权限标识 | 允许范围 |
|----------|----------|
| `topbar` | `topbar.upsert` / `topbar.remove` 及 `topbar.left` / `topbar.center` / `topbar.right` 槽位 |
| `quicksettings` | `quicksettings.upsert` / `quicksettings.remove`、`quick_settings.*` 及 `quick_settings.menu:<slot>` 折叠菜单、`background_apps.actions` |
| `calendar` | `calendar.sidebar`、`calendar.events`、`calendar.notifications_header` |
| `search` / `search.query` | `overview.search`、`run.providers` 与实时搜索输入事件 `overview.search_changed` |
| `context_menu` | `dash.context_menu`、`app_grid.context_menu`、`overview.window_menu`、`winx.menu` |
| `tray` | `tray.popover_header`、`tray.popover_footer` |
| `settings` | `settings.panel`、`settings.prefs`、`settings.group:<panel_id>` |
| `ui.slots` | 通用声明式 UI 槽位聚合权限 |
| `ui.dialog` | 弹出原生风格模态对话框（`ui.dialog.show`） |
| `shell.events` | 订阅壳层只读事件总线（`overview.changed`、`popover.changed`、`wallpaper.changed`、`monitors.changed`、`theme.changed`、`fullscreen.changed`、`session.lock`） |
| `system.events` | 订阅系统状态只读事件总线（`power.changed`、`network.changed`、`media.changed`；也可按需单独申请 `power.read` / `network.read` / `media.read`） |
| `desktop.read` / `overview.read` / `window.read` / `wallpaper.read` / `monitors.read` / `theme.read` / `fullscreen.read` / `session.read` | 细粒度工作区、概览、前景窗口及壳层只读状态事件 |
| `notify` | 发送原生桌面通知（`type: "notify"`） |
| `dev` / `dev:<prefix>` | 声明所需 DEV 原语范围（如 `dev:gtk.css`、`dev:win.`），需用户在设置中心手动授权后生效；详见 [dev-channel.md](dev-channel.md) |

---

## 3. 通信协议（Line-Delimited JSON）

宿主与插件通过 **UTF-8 单行 JSON（`\n` 分隔）** 在 `stdin`（宿主 → 插件）与 `stdout`（插件 → 宿主）上双向通信；`stderr` 文本自动归档到扩展实时日志查看器。

### 3.1 启动握手与状态快照拉取

插件启动后发送 `ready`，并可随时通过 `query`（`topic: "shell.state.get"` 或 `"shell.context"`）一次性拉取当前壳层完整快照：

```json
{"type":"ready"}
{"type":"query","req_id":"init-1","topic":"shell.state.get"}
```

宿主响应示例：

```json
{
  "type": "query.result",
  "req_id": "init-1",
  "topic": "shell.context",
  "result": {
    "developer_mode": false,
    "safe_mode": false,
    "theme_mode": "dark",
    "language": "zh",
    "data_dir": "C:\\Users\\Alice\\AppData\\Local\\WINOME\\plugin-data\\com.example.quick-tools",
    "dev_allowed": false,
    "wallpaper_path": "C:\\Users\\Alice\\Pictures\\wall.jpg",
    "overview_state": "hidden",
    "search_query": "",
    "active_popover": "none",
    "desktop_count": 3,
    "desktop_active": 0
  }
}
```

### 3.2 快速设置开关与原生折叠菜单（`QuickMenuToggle`）

1. 先通过 `quicksettings.upsert` 注册 1 列标准 GNOME 开关胶囊（指定 `slot` 名称，如 `"vpn"`）：

```json
{"type":"quicksettings.upsert","slot":"vpn","icon":"network-vpn-symbolic","title":"VPN","subtitle":"Disconnected","active":false}
```

2. 若同时向 `quick_settings.menu:<slot>`（例如 `"quick_settings.menu:vpn"`）发布声明式组件列表，WINOME 会自动将该开关升级为 **GNOME 原生分裂式 `QuickMenuToggle`**（左侧主开关 + 右侧展开箭头），点击箭头即展开与内置 Wi-Fi/蓝牙完全一致的手风琴折叠抽屉并触发背景变暗，同时向插件发送 `quicksettings.action` (`action: "menu_open"`) 以便按需刷新菜单内容：

```json
{
  "type": "ui.slot.upsert",
  "slot": "quick_settings.menu:vpn",
  "item_id": "profiles",
  "widgets": [
    {"id": "us-west", "type": "action_row", "title": "US West", "subtitle": "18 ms", "icon": "network-server-symbolic", "activatable": true},
    {"id": "jp-tokyo", "type": "action_row", "title": "Tokyo", "subtitle": "42 ms", "icon": "network-server-symbolic", "activatable": true}
  ]
}
```

### 3.3 中键点击与右键点击事件

- **快速设置胶囊开关**（`quicksettings.upsert`）：全面支持中键/右键点击，宿主发送：
  ```json
  {"type":"event","event":"quicksettings.action","slot":"vpn","action":"middle_click"}
  {"type":"event","event":"quicksettings.action","slot":"vpn","action":"right_click"}
  ```
- **所有声明式 UI 交互组件**（`button`、`icon_button`、`action_row`、`switch_row`、`menu_button`、`status_card` 等）：均支持 `click`、`toggle`、`change`、`select`、`submit`、`menu_select`，并自动透传 `middle_click` 与 `right_click`：
  ```json
  {"type":"event","event":"ui.event","slot":"quick_settings.menu:vpn","widget_id":"us-west","action":"right_click","value":null}
  ```

---

### 3.4 概览实时搜索结果回填（`search.results`）

当插件声明了 `search` / `search.query` 权限并在收到 `overview.search_changed` 事件后希望异步回填实时搜索结果（类似 Flow Launcher 协议），可发送 `search.results` 帧：

```json
{
  "type": "search.results",
  "query": "=2+2",
  "items": [
    {
      "id": "calc-ans",
      "title": "4",
      "subtitle": "2 + 2",
      "icon": "accessories-calculator-symbolic",
      "score": 100
    }
  ]
}
```

宿主按 `query` 匹配当前搜索框输入并即时刷新概览搜索视图；用户点击该结果后向插件派发 `search.activate` 事件。

---

## 4. 全部扩展 UI 槽位与 16 种声明式组件

### 4.1 标准槽位清单

| 所属板块 | 槽位名 | 说明 |
|----------|--------|------|
| 顶栏 | `topbar.left` / `topbar.center` / `topbar.right` | 顶栏左/中/右紧凑组件区 |
| 快速设置 | `quick_settings.header` / `quick_settings.sliders` / `quick_settings.toggles` / `quick_settings.footer` | 快速设置头部、滑块区、开关区、底部区 |
| 快速设置折叠菜单 | `quick_settings.menu:<slot>` | 为插件快速设置开关挂载原生内联折叠菜单 |
| 后台应用 | `background_apps.actions` | 后台应用列表扩展动作区 |
| 日历与通知 | `calendar.sidebar` / `calendar.events` / `calendar.notifications_header` | 日历侧边栏、日程/世界时钟区、通知头部 |
| 概览与运行 | `overview.search` / `overview.window_menu` / `run.providers` | 概览搜索结果、窗口右键菜单、`Alt+F2` 运行命令 |
| 右键菜单 | `dash.context_menu` / `app_grid.context_menu` / `winx.menu` | Dash/应用网格右键菜单、`Win+X` 快捷菜单 |
| 系统托盘 | `tray.popover_header` / `tray.popover_footer` | 托盘弹出卡片头部/底部 |
| 设置中心 | `settings.panel` / `settings.prefs` / `settings.group:<panel_id>` | 独立设置面板、插件偏好页、嵌入既有设置面板分组 |

### 4.2 16 种声明式组件（`PluginWidgetType`）

`action_row`、`switch_row`、`combo_row`、`slider_row`、`entry_row`、`expander_row`、`preferences_group`、`button`、`icon_button`、`menu_button`、`progress_bar`、`level_bar`、`badge`、`status_card`、`label`、`separator`。

---

## 5. 宿主只读事件总线

| 事件名 | 关键字段 | 所需权限 |
|--------|----------|----------|
| `desktop.changed` | `count`, `active` | `desktop.read` |
| `overview.changed` | `state` (`hidden` / `window_picker` / `app_grid` / `search`) | `shell.events` 或 `overview.read` |
| `overview.search_changed` | `query`（100ms 防抖实时输入文本） | `search.query` / `search` / `shell.events` |
| `popover.changed` | `popover` (`quick_settings` / `calendar` / `tray` / `ime` / `none`) | `shell.events` |
| `wallpaper.changed` | `monitor_id`, `path`, `color` | `shell.events` 或 `wallpaper.read` |
| `monitors.changed` | `count`, `primary_width`, `primary_height`, `panel_height` | `shell.events` 或 `monitors.read` |
| `theme.changed` | `mode`, `follow_accent`, `accent`（`#RRGGBB`） | `shell.events` 或 `theme.read` |
| `fullscreen.changed` | `active`, `game_quiet`, `process_name` | `shell.events` 或 `fullscreen.read` |
| `session.lock` | `locked` | `shell.events` 或 `session.read` |
| `foreground.changed` | `hwnd`, `pid`, `process_name`, `class_name`, `title`, `maximized` | `window.read` |
| `power.changed` | `has_battery`, `percent`, `charging`, `power_mode` | `system.events` 或 `power.read` |
| `network.changed` | `connected`, `wifi_enabled`, `wifi_connected`, `name`, `signal` | `system.events` 或 `network.read` |
| `media.changed` | `active`, `playing`, `title`, `artist`, `album`, `app_id` | `system.events` 或 `media.read` |

---

## 6. 最小可运行 Python 插件模板

```python
import json, sys

def send(obj):
    sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
    sys.stdout.flush()

send({"type": "ready"})
send({"type": "query", "req_id": "boot", "topic": "shell.state.get"})
send({
    "type": "quicksettings.upsert",
    "slot": "demo",
    "icon": "weather-clear-night-symbolic",
    "title": "Focus Mode",
    "subtitle": "Off",
    "active": False,
})
send({
    "type": "ui.slot.upsert",
    "slot": "quick_settings.menu:demo",
    "item_id": "presets",
    "widgets": [
        {"id": "p25", "type": "action_row", "title": "25 min Pomodoro", "activatable": True},
        {"id": "p50", "type": "action_row", "title": "50 min Deep Work", "activatable": True},
    ],
})

for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    ev = json.loads(line)
    if ev.get("event") == "quicksettings.toggle":
        active = bool(ev.get("active"))
        send({
            "type": "quicksettings.upsert",
            "slot": "demo",
            "icon": "weather-clear-night-symbolic",
            "title": "Focus Mode",
            "subtitle": "Active" if active else "Off",
            "active": active,
        })
    elif ev.get("event") == "quicksettings.action":
        # Handles middle_click, right_click, and menu_open
        sys.stderr.write(f"[demo] quicksettings action: {ev.get('action')}\n")
        sys.stderr.flush()
    elif ev.get("event") == "overview.search_changed":
        q = ev.get("query", "")
        if q.startswith("="):
            sys.stderr.write(f"[demo] search expression: {q}\n")
            sys.stderr.flush()
```

---

## 共享多语言词库标记（`{{...}}`）

声明式 UI 控件（`title`、`subtitle`、`text`、`tooltip`、`placeholder`、`badge_text`、`options`）、设置面板标题、对话框文案、搜索项与右键菜单项均支持轻量词库标记，自动复用 WINOME 内置词库与外部 `<locale>.json` 热重载语言包：

- **`{{Rounded Corners}}` 或 `{{圆角}}`**：中英文均可直接命中内置通用桌面词库（涵盖动作、状态、顶栏/概览/圆角/模糊/不透明度/间隙/常规/高级等 100+ 高频术语），自动翻译为当前所有支持语种（`en`、`zh-CN`、`zh-TW`、`ja`、`ko` 以及用户自定义外部 `*.json`），且随语言切换与热重载实时刷新。
- **`{{Corner Radius|圆角半径}}`**：优先按左侧英文 key 查询系统词库与外部语言包；若未命中，则中文环境回退右侧文案、其他语言回退左侧英文。适合插件自定义控件标题，零额外翻译文件即可同时支持双语和社区语言包覆盖。
- **`\{{...}}`**：需要显示字面量双花括号时使用反斜杠转义。
- **注意**：对于下拉项（`options`），WINOME 仅翻译显示文案，事件回调仍优先回传 `option_ids` 或原始 `options` 值，不受切换语言影响。此外，词库标记适合独立标签/按钮/配置标题，不建议用于长句中拼词。

> **安全提示（默认禁用）**：新放入 `%LOCALAPPDATA%\WINOME\plugins\` 的扩展默认处于 `Disabled` 状态，需由用户在「设置 → 扩展」手动开启（写入 `enabled_plugins`）后才会启动。

更多 DEV 通道原语与命名样式层说明，请参阅 [dev-channel.md](dev-channel.md) 与内置示例 `examples/plugins/sysmon-sample/`。
