# WINOME

<img width="1920" height="1080" alt="图片" src="/docs/最新状态.png" />


在 Microsoft Windows 上用 Windows 原生功能支撑的 GNOME Shell UI 复刻。

## 仓库结构

```
.
├── WINOME/          # 主工程（meson 构建根，C++ 宿主 + GTK4 UI + St 引擎）
├── docs/            # 项目开发文档（环境、架构、主题管线、踩坑记录、路线图与官网）
├── extracted/       # 从上游提取、经 WINOME 修改的参考模块（去掉了上游 git）
│   ├── GMONE-Shell/ # Shell 外观（Sass 主题 + SVG）+ 布局/日期/动画算法参考
│   └── WinOverview/ # 旧概览方案（DLL 注入，已退役，仅参考）
├── upstream/        # 上游完整仓库（独立 git，仅供参考/更新提取）
│   ├── gnome-shell/ # GNOME Shell（GPL-2.0-or-later）
│   ├── Seelen-UI/   # 启发实现（AGPL-3.0-or-later，仅致谢，不派生）
│   └── WinOverview/ # GNOME 概览复刻（GPL-2.0）
├── .github/         # GitHub Actions CI 工作流（UCRT64 测试、release 构建与打包）
├── WINOME/package.sh# 自包含便携版打包脚本（收集运行时 DLL、loaders、schemas 与图标）
├── build.sh         # 交互式构建程序（生产/测试/调试方案）
└── LICENSE / README.md
```

- **宿主薄外壳（`WINOME/src/`）**：`winome.exe`（C++17 + GTK4，仅保留轻量 UI 渲染、配置、i18n、设置窗、`osd-window` 统一媒体/亮度/工作区 OSD、`background-apps` 后台应用聚合、`shell-ipc` 双向 Named Pipe、60s 会话结束确认弹窗、`window-theming` 可选 DWM 暗色/浅色标题栏与强调色边框、`perf-metrics` 遥测/熔断、纯 Win32 崩溃恢复弹窗、`diagnostics-export` 一键排障压缩包导出、Looking Glass 控制台、`Alt+F2` 运行弹窗与 `plugin-host` 进程外插件宿主机）
- **零 GTK 多域进程外后端（`WINOME/worker/`）**：`winome-worker.exe`（无 GTK/GLib/Cairo/Pango/Fontconfig/Epoxy 依赖，按 `--domain system|explorer|media` 三域隔离运行 WinRT/WLAN/WASAPI/PowrProf、虚拟桌面 COM/系统托盘 UIA、应用索引/WGC 动态壁纸，通过 Overlapped Named Pipe + 双缓冲共享内存 `WorkerShmDoubleBuffer` 与宿主异步协同，配备 96MB Job Object、2s 心跳防卡死与 Plan 2B DLL 导入防火墙门禁）
- **非提权 CLI 控制端**：`WINOME/ctl/`（`winome-ctl.exe`，无 UAC 清单、无 GTK4 依赖，经 User-SID + Medium-IL Named Pipe DACL 与宿主实时交互，支持 `inspect workers` / `worker restart|reset`、`dev.*` 与 `test.*`）
- **概览（Activities）**：`WINOME/src/overview*.cpp`（含多屏同时展开 `overview-secondary.cpp`）+ `wallpaper-resolver.cpp` + `live-wallpaper.cpp` + `app-index.cpp` + `app-grid.cpp`（搜索、Windows 6 种壁纸适配模式与 Explorer `CachedImage` 1/3 裁切对齐、第三方动态壁纸引擎无边框 WGC 混合同步、开始菜单 `start2.bin` 解密编组与 `Programs` 目录单向同步 GNOME 级独立分页应用网格/完整拖拽建文件夹/分页文件夹弹窗、默认黑名单过滤、Dash Favorites、DWM 缩略图与四向跨屏跨工作区拖拽）
- **St CSS 引擎复刻**：`WINOME/st-compat/`（libcroco + st-theme-node，去 Clutter/Cogl）
- **隐藏/替换 Windows 原生界面**：`WINOME/src/`（`native-taskbar.cpp` + `win-event-hook.cpp`，非阻塞异步任务栏抑制、400ms 突发去重与锁屏短路，独立洁净室实现，思路受 Seelen-UI 启发）
- **多屏工作区与虚拟桌面**：`WINOME/src/workspace-manager.cpp` + `virtual-desktop.cpp`（内置每显示器独立工作区引擎——单屏启用幻灯片壁纸时自动升格并走异步 FIFO 队列避免 `SwitchDesktop` 回退静态壁纸 / GNOME 仅主屏 / 全局同步三模式，底层覆盖 Win10 与 Win11 22621 / 24H2+ 多版本 COM 槽位表）
- **系统集成与通知**：`WINOME/src/winrt-bridge.cpp`、`notifications.cpp`、`systray.cpp`、`monitor-manager.cpp`、`osd-window.cpp`
- **示例插件与外观参考**：`WINOME/examples/plugins/sysmon-sample/`、`extracted/GMONE-Shell/`

## 构建（MSYS2 UCRT64）

推荐使用根目录的交互式构建程序（环境配置与已知构建问题见 [docs/build-and-env.md](docs/build-and-env.md)）：

```bash
./build.sh                  # 交互式菜单（默认使用当前时间戳 YYYYMMDD-HHMMSS）
./build.sh release          # 或直接指定方案（自动写入时间戳版本）
./build.sh release -v 0.4.0 # 也可手动指定版本号（或设 WINOME_VERSION=0.4.0）
```

> 本地构建默认不硬编码版本号，而是自动以构建时间戳代替；也可通过 `-v <version>` / `--version <version>` 或 `WINOME_VERSION` 手动覆盖。GitHub Release 工作流在 `v*` 标签或手动传入 `tag` 构建时会自动去除前缀 `v` 并传入标签版本，同步至 `winome.exe` / `winome-ctl.exe`（PE 文件属性、CLI `--version`、IPC、Settings About、排障导出与便携包 `VERSION.txt`）。`./build.sh release` 与 CI 打包后会运行 `WINOME/tools/check-version-sync.sh` 自动校验所有这些位置一致；官网 GitHub Pages 部署时也会用同一版本注入顶栏标签（见 [docs/build-and-env.md](docs/build-and-env.md)）。

| 方案 | 配置 | 构建目录 | 说明 |
|------|------|----------|------|
| `release` 生产 | release + LTO + NDEBUG | `WINOME/build-release/` | 最小体积、最快指令（约 4.8MB） |
| `test` 测试 | debugoptimized | `WINOME/build/` | 项目默认，保留 `g_print` 诊断日志 |
| `debug` 调试 | debug（-O0 -g） | `WINOME/build-debug/` | GDB 友好 |

其他子命令：`./build.sh run`（运行最近构建）、`./build.sh clean`（清理全部构建目录）。三方案独立目录，切换互不触发重编。

### 测试、样式检查与便携打包

```bash
# 运行单元测试与 CSS 转换测试
meson test -C WINOME/build --print-errorlogs

# 检查 St → GTK4 属性覆盖与 C++ 源码样式类覆盖率
python3 WINOME/tools/check-st-css-coverage.py WINOME/build/src/theme/gnome-shell-dark.css WINOME/build/src/theme/gnome-shell-gtk4.css
python3 WINOME/tools/check-widget-classes.py WINOME/build/src/theme/gnome-shell-gtk4.css WINOME/src/*.cpp

# 生成自包含便携目录与 zip 安装包（默认先执行 ./build.sh release，可传 --no-build 复用）
./WINOME/package.sh
```

也可手动构建（等价于测试方案，注意先设置 ASCII 临时目录，详见 [docs/build-and-env.md](docs/build-and-env.md)）：

```bash
cd WINOME
meson setup build
ninja -C build
./build/src/winome.exe
```

## 当前状态

- [x] 宿主进程骨架 + 置顶全宽顶栏（Activities 圆点 + 时钟 + 状态区图标 + 悬停/点击动画）
- [x] **零 GTK 多域进程外 Worker 隔离架构（v0.4.0）**：将系统（WinRT/WLAN/WASAPI/PowrProf）、资源管理器（VD COM/SysTray UIA）与媒体（AppIndex/图标/WGC 动态壁纸）三域迁出宿主至无 GTK 依赖的 `winome-worker.exe`，经 Overlapped Named Pipe + `WorkerShmDoubleBuffer` 共享内存通信，配合 96MB Job Object、2s 心跳自愈、`winome-ctl inspect workers` / `worker restart|reset` 及 Plan 2B DLL 导入防火墙校验
- [x] **崩溃自愈（`recovery.dat` v2）、任务栏兜底恢复与一键排障导出**：独立 `--watchdog` 看门狗、`--restore` 急救、`--safe-mode` 安全模式、`recovery.dat` v2 多显示器工作区 + `taskbar_state` + 停泊窗口救援、`force_restore_all()` + `ABM_GETSTATE` 状态还原、`MiniDumpWriteDump` 转储、无 GTK4 依赖纯 Win32 崩溃恢复弹窗（`crash-dialog.cpp`，提供立即还原任务栏 / 安全重启 / 常规重启 / **一键导出排障压缩包** / 打开数据目录），并在设置页与崩溃弹窗内置 `diagnostics-export.{h,cpp}`，及经当前用户 SID + Medium-IL DACL 加固的双向 Named Pipe IPC（`\\.\pipe\WINOME_Shell_IPC`）与非提权 `winome-ctl.exe`
- [x] **Developer Mode、Looking Glass 调试台、通用调试通道（`dev.*` / `test.*`）与 GNOME `Alt+F2` 运行**：在 `Settings -> Behavior` 内通过 `Developer Mode`（`developer_mode`）开关启用控制台，支持无快捷键打开 Looking Glass 5 页控制台与 `user-debug.css` 热重载；非提权 `winome-ctl.exe` 在开发者模式下提供 `dev` 通用调试通道（36 个 `input` / `window` / `gtk` / `shell` / `telemetry` 原语，含 `gtk.windows`、`gtk.tree` 测量、`gtk.node_at`、`gtk.redraw`、有状态 `gtk.css`、`gtk.click fallback=mouse`）、`test` 自动化测试流水线、`inspect panel/workers/tray` 完整状态查询、`status` PID/Watchdog PID 暴露以及区分 `not_running`/`ipc_access_denied`/管道超时的错误码；`Alt+F2` 打开 GNOME `.run-dialog` 运行弹窗（支持历史记录、PATH 补全、`Ctrl+Enter` 终端运行与开发者内置指令 `lg`/`rt`/`r`/`debugexit`）
- [x] **进程外 stdio JSON 高可靠插件体系**：`plugin-host.{h,cpp}` 基于 Win32 Job Object 隔离、`%LOCALAPPDATA%\WINOME\plugins\<id>\manifest.json` 能力白名单（`topbar`/`quicksettings`/`notify`/`desktop.read`）、`30 msg/s` 限流与 60 秒 3 次崩溃自动熔断（`Tripped`），并在顶栏状态区与快速设置网格提供声明式扩展槽位（内置 Python 示例 `WINOME/examples/plugins/sysmon-sample/`）
- [x] **EndSession 60 秒确认弹窗、动态系统主题色跟随与 DWM 窗口外观统一（可选）**：重启/关机/注销前弹出 GNOME `.modal-dialog` 60 秒倒计时确认弹窗（支持 `config.json` `end_session_confirm` 开关与 `Esc` 取消）；支持 `shell_theme_mode`（`dark` / `light` / `auto`）与 `follow_windows_accent`（实时跟随 Windows `Personalize` / `DWM\AccentColor`，且在概览动画期间延迟 CSS 重载防掉帧）；`window-theming.cpp` 提供零注入可选 `unify_dark_titlebars`（含 Win10 pre-20H1 属性 19 回退与明暗策略）、`unify_rounded_corners` 与可选强调色窗口边框（`DWMWA_BORDER_COLOR = 34`）
- [x] 非阻塞任务栏抑制、事件钩子防重现、系统托盘兼容层与控制中心「后台应用」（`native-taskbar.cpp` 通过 `request_rehide_async()` 将 `SHAppBarMessage` 与短连发全量移至后台 `keeper_thread_`，配合 400ms 突发去重、30s `CloakOnly` 自动恢复与锁屏 WinEvent 短路，避免切换壁纸或工作区时任务栏抑制失效或阻塞主线程；`systray.cpp` 结合 `ToolbarWindow32` 与 Win11 XAML `DesktopWindowContentBridge`/`NotifyItemIcon` 采集第三方托盘图标，并在控制中心底部通过 `background-apps.cpp` 呈现 GNOME 风格「后台应用（Background Apps）」折叠栏，也可在设置中将托盘应用合并并入该折叠栏并明确区分「托盘应用」与「后台应用」）
- [x] **统一置顶 OSD（`osd-window.{h,cpp}`）**：合并工作区切换指示器与纯状态驱动 GNOME 媒体 OSD（音量/静音、WMI/DDC-CI 亮度含 0%/100% 边界反馈，与工作区切换热键互不误触），修复 Win11 原生飞出层残留与首次切桌面 OSD 缺失
- [x] **概览触发与工作区快捷键**：**Win 键**单按开合 `WINDOW_PICKER`、**550ms 内双击 Win 键**丝滑进阶至 `APP_GRID`、**左上角热角**（`WH_MOUSE_LL`，全屏隐藏时自动卸钩）、`Win+PageUp/PageDown` 切换工作区、`Win+Shift+PageUp/PageDown` 移动活动窗口到相邻工作区并跟随，`Win+Tab` 打开开始菜单，其余不冲突快捷键（如 `Win+V` 剪贴板、`Win+E`、`Win+R`、`Win+Shift+S`、`Win+Ctrl+←/→` 等）通过单次原子 `SendInput` 序贯透传，均受 `config.json` 开关控制
- [x] 概览显示**最小化窗口**、默认黑名单过滤（`overview_window_blacklist`，默认屏蔽“Windows 输入体验”与 `explorer.exe` 无名无画面窗，可在设置关闭）；面板与弹出窗位于概览之上；顶栏保留工作区（运行期 `SPI_SETWORKAREA` 传 `fWinIni=0` 防任务栏工作区乒乓退避）；面板按显示器独立判断全屏自动隐藏；隐藏于 Alt-Tab（`WS_EX_TOOLWINDOW`）
- [x] **完整 GNOME 多显示器、独立工作区引擎与多屏同时概览**：
  - **三模式多屏工作区引擎（`workspace-manager.{h,cpp}`）**：内置**每显示器独立工作区**（`independent`，多屏各屏互不干扰；单屏检测到 Windows 幻灯片壁纸 `BackgroundType == 2` 时亦自动升格，驻留原生桌面 0 并通过后台串行 FIFO 队列与 800ms DWM cloak 宽限期防快速切换错配，彻底避免 Win11 `SwitchDesktop` 导致幻灯片回退固定壁纸），并可在设置切换 GNOME 默认**仅主屏工作区**（`primary_only`，副屏窗口自动跨桌面固定）或**全局同步**（`span`）
  - **多屏全功能交互**：每块显示器均拥有完整可交互顶栏（活动圆点、日历/通知、托盘、插件与快速设置，弹出窗自动定位当前屏幕）、每屏独立左上角热角与全屏迟滞隔离、`WM_DISPLAYCHANGE`/`WM_DPICHANGED` 热插拔重排
  - **多屏同时展开概览（`overview-secondary.{h,cpp}`）**：默认允许在各显示器上**同时独立开关概览（不联动）**，也可在设置切换为**全屏联动展开/关闭**（`multi_monitor_overview_linked`）
  - **全向跨屏拖拽窗口**：支持在任意拓扑（左/右/上/下及负坐标）下将窗口从**主/副屏概览 ↔ 另一屏已打开概览**（精准命中工作区药丸/侧边相邻工作区/当前工作区并实时蓝色高亮）、**已打开概览 → 未打开概览的桌面屏幕**，以及**未打开概览的实时桌面窗口 → 任意已打开概览**直接拖拽归位
- [x] **快速设置与视觉对齐**：电量/Windows 10·11 Power Overlay 电源模式三档双向同步（兼容旧版电源计划回退）/电源动作（含 `SE_SHUTDOWN_NAME` 与 Quit WINOME）、WASAPI 音量与静音、WMI/DXVA2 屏幕亮度、Wi-Fi 与蓝牙抽屉打开期异步实时刷新（含加密网络模态密码弹窗连接）、细粒度独立应用/系统明暗主题切换（仅写 `Personalize` 注册表、绝不覆写 `.theme` 与幻灯片壁纸）、勿扰/夜间模式/飞行模式；内置 GNOME symbolic SVG 图标并复刻 `QuickToggleMenu` 两阶段居中展开抽屉动效
- [x] **日期与通知中心**：双栏 DateMenu（SMTC 媒体控制卡片 + Windows 通知列表 + 勿扰联动与日历）、支持 `UserNotificationListener` 与只读 `wpndatabase.db` SQLite 回退、Win11 逐条联动清除通知、点击通知/悬浮横幅与 Toast 操作按钮直达协议链接/应用深链（`IApplicationActivationManager` / Win32 窗口唤醒 / AppIndex 回退）
- [x] **Activities 概览完全体、GNOME 级应用网格（v0.4.0–v0.4.1）与壁纸零跳变管线**：`ControlsState` 三态（`HIDDEN` / `WINDOW_PICKER` / `APP_GRID`）统一打断过渡与预热；支持全部 6 种 Windows 壁纸适配模式（`Fill`/`Fit`/`Stretch`/`Tile`/`Center`/`Span`）、对齐 Explorer `DWPOS_FILL` 顶部 1/3 纵向裁切并优先直读最新 `CachedImage_<W>_<H>_POS<pos>.jpg`（严格 `cached_image_mtime >= transcoded_mtime` + 后台低优线程生成 `CAIRO_FORMAT_RGB24` + 单调批次序号防旧图闪回）；无边框 WGC 第三方动态壁纸兼容（Wallpaper Engine / Lively / Sucrose）；顶栏 `#000000 ↔ #222226` 帧同步过渡与左上角工作区圆点实时形变；`Ctrl+F`/直输居中搜索；完全对齐上游 `IconGrid` 尺寸/内边距/溢出级联的独立分页应用网格（支持完整拖拽排序与合建文件夹、独立分页 `.app-folder-dialog`、固定瓦片槽位隔离悬停标签展开防网格拉伸、底部防裁切与零重载缓存）；Dash Favorites 持久化/右键菜单、1024 条 `GdkTexture` 高清图标 LRU 缓存与 `WinomeAppIcon` GPU 三线性缩放、窗口中键关闭、拖拽窗口缩略图跨桌面移动及 `+`/`×` 新建/删除虚拟桌面
- [x] **Windows 虚拟桌面多版本兼容**：基于 `RtlGetVersion` 覆盖 Win10 与 Win11 22621 / 24H2+ 多版本 COM 槽位表（支持查询、切换、固定、移动窗口与创建/移除桌面及幻灯片保护守卫）
- [x] **事件驱动架构、性能遥测与熔断健康度**：消除 `hot-corner` / `overview` / `shell-panel` / `osd-window` 轮询定时器；`fullscreen-watcher` 接入 `EVENT_SYSTEM_MINIMIZEEND` 与 `SPI_SETWORKAREA`；在 `gtk_init` 前预装隔离 `FcConfigCreate()` Fontconfig 映射、壁纸按屏缩放与 15s 闲置 `app_icon_cache_trim`；在 `Settings -> Diagnostics` 与 `--status` 实时暴露遥测、Worker 健康与子系统熔断状态
- [x] 配置、多语言与原生地设置页：`%LOCALAPPDATA%\WINOME\config.json` 热重载、`i18n.cpp` 多语言、深色 Adwaita GTK4 设置窗口（含概览默认黑名单、外观统一、开发者模式开关与 `Diagnostics` 诊断页）
- [x] 自动化测试、CI 与便携打包：`meson test` 单元测试（`winome:unit-tests`）与 CSS 转换测试（`winome:css-converter`）、`check-st-css-coverage.py` / `check-widget-classes.py` 样式检查、GitHub Actions CI（`.github/workflows/ci.yml`）及 `WINOME/package.sh` 自包含便携包

## 快捷键与交互

| 按键 / 操作 | 行为 |
|------|------|
| **Win**（单独按下松开） | 打开/关闭概览（`WINDOW_PICKER`）；打开后 **550ms 内再次按下 Win** 丝滑切换至应用网格（`APP_GRID`） |
| **鼠标移到任意屏幕左上角热角** | 在对应显示器打开/关闭概览（全屏应用所在屏自动抑制） |
| **Win+Tab** | 打开开始菜单 |
| **Win+PageUp / PageDown** | 切换到上一个 / 下一个虚拟桌面 |
| **Win+Shift+PageUp / PageDown** | 将当前活动窗口移动到相邻虚拟桌面并跟随切换 |
| **Alt+F2** | 打开 GNOME `Run a Command` 运行弹窗（开发者模式下支持 `lg`、`rt`、`r`/`restart`、`debugexit`） |
| **Win+V / Win+E / Win+R / Win+D / Win+Shift+S …** | 原子序贯透传给 Windows（剪贴板历史、资源管理器、运行、显示桌面、截图等组合键完整保留） |
| **Win+Alt+Tab** | 任务视图（透传） |
| **Win+Ctrl+←/→ / D / F4** | 原生虚拟桌面快捷键（透传；同时触发集中式 VD 观察者即时同步） |
| **Alt+Tab** | 切换窗口（透传，切换器不被抑制） |
| **Ctrl+F**（概览内） | 聚焦概览搜索框 |
| **Ctrl+Shift+N**（概览内） | 新建虚拟桌面 |
| **PageUp / PageDown**（概览内） | 应用网格翻页或切换上一个/下一个虚拟桌面 |
| **鼠标中键**（概览内） | 关闭窗口缩略图，或关闭悬停中的虚拟桌面药丸 |
| **拖拽窗口卡片（同屏 / 跨屏）** | 拖到桌面药丸、侧边露出的相邻工作区、另一块屏幕已打开的概览，或直接拖到未打开概览的屏幕桌面；也支持直接把桌面实时窗口拖入任意已打开的概览 |
| **Esc** | 依次清空搜索词 → 退出应用网格 → 关闭概览 |

## 文档导航

完整开发文档已统一收口至 [docs/README.md](docs/README.md)：

- 开发环境与构建排障：[docs/build-and-env.md](docs/build-and-env.md)
- 系统架构、概览与数据源：[docs/architecture.md](docs/architecture.md)
- 开发者调试通道与 `winome-ctl` 指南：[docs/dev-channel.md](docs/dev-channel.md)
- 主题管线、St 引擎与 UI 规范：[docs/theme-and-ui.md](docs/theme-and-ui.md)
- 硬约束与踩坑备忘：[docs/pitfalls.md](docs/pitfalls.md)
- 生产级开发计划与路线图：[docs/roadmap.md](docs/roadmap.md)
- 长期演进蓝图：[docs/long-term-plan.md](docs/long-term-plan.md)

## 权限与数据目录

- 隐藏任务栏、操作 Explorer 窗口需要**管理员权限**运行 `winome.exe`
- 宿主无终端窗口；日志（5MB 自动轮转 `winome.prev.log`）、配置文件 `config.json` 与崩溃转储 `crashes\*.dmp` 均位于 `%LOCALAPPDATA%\WINOME\`
- 如异常退出导致任务栏未恢复，可运行 `winome.exe --restore`（便携包内置 `restore-taskbar.bat`）立即还原任务栏与工作区

## 许可

`GPL-2.0-only`，详见 [LICENSE](LICENSE) 与 [WINOME/THIRD-PARTY-NOTICES](WINOME/THIRD-PARTY-NOTICES)。
