# 系统架构与模块设计

WINOME 采用 **GTK4 薄外壳（`winome.exe`）+ 零 GTK 多域进程外后端（`winome-worker.exe`）** 的隔离架构（维度 A）：`winome.exe` 以 C++17 + GTK4 渲染完整 Shell UI，主线程仅读取本地异步快照缓存与派发非阻塞指令；所有高风险/高抖动的 Windows 原生内容与系统后端均运行在无 GTK/GLib 依赖的 `winome-worker.exe` 子进程内，并通过持久化 Overlapped Named Pipe + 命名共享内存（Shared Memory 双缓冲）与外壳协同（零 DLL 注入）。

### 进程外三域隔离（`worker/`、`src/worker-*.cpp`、`src/*-worker-proxy.cpp`）

| 进程 / 域 | 承载模块 | 隔离与传输机制 |
|---|---|---|
| **`winome.exe`（GTK 薄外壳）** | 顶栏、弹出窗纯视图、Activities 概览、全局钩子、`WorkerSupervisor` 与各域 Proxy | 编译期剥离 `sqlite3`/`powrprof`/`wininet`/`bcrypt` 及 `live-wallpaper`/`virtual-desktop`/`systray`/`winrt-bridge`/`wifi-networks`/`system-status`/`power-modes`，主线程零同步 COM/WLAN/WinRT 阻塞 |
| **`winome-worker.exe --domain system`** | `winrt-bridge`（蓝牙/SMTC/通知/`wpndatabase.db`）、`wifi-networks`、`system-status`、`power-modes` | Win32 Job Object（96MB 上限）+ 2s 心跳防卡死强杀 + 60s/3 次崩溃熔断；事件驱动推送增量快照与能力状态 |
| **`winome-worker.exe --domain explorer`** | `virtual-desktop`（裸 vtable COM）、`systray`（`ToolbarWindow32` + Win11 `IUIAutomation2`） | 专用 Win32 消息泵线程监听 `EVENT_SYSTEM_DESKTOPSWITCH`；托盘 RGBA 图标经 1MB 双缓冲 SHM 零 Base64 交付 |
| **`winome-worker.exe --domain media`** | `app-index`（开始菜单扫描/`start2.bin` AES 解密/`IShellItemImageFactory` 图标解码）、`live-wallpaper`（D3D11 + WGC 30fps） | 应用图标与 30fps 动态壁纸帧均经双缓冲 `WorkerShmDoubleBuffer` 传递；`winome-ctl inspect workers` / `worker restart|reset` 与 `Settings -> Diagnostics` 实时呈现各域 PID、RTT、RSS 与句柄数 |

- **跨进程共享服务复用（`WorkerServiceHub` + `libwinome-service-client`）**：`winome-worker.exe` 除保留 `winome.exe` 的私有受控宿主管道外，同时以 `User-SID + Medium-IL + PIPE_REJECT_REMOTE_CLIENTS` 暴露多客户端共享管道 `\\.\pipe\WINOME_Service_<domain>`（支持并发 RPC、`service.info`、`service.subscribe`/`unsubscribe` 事件 Pub/Sub 扇出，并禁止共享客户端触发 `shutdown`/`fault.*`）；无宿主时亦可通过 `--serve --domain <d> [--idle-exit-sec N]` 独立运行（单实例互斥）。独立进程（`winome-ctl service` 及未来阶段三/四应用）直接链接零 GTK 静态库 `libwinome-service-client`（`WINOME/src/worker-service-client.h/.cpp`）即可复用，无需重复拉起系统监听。

---

## 1. 宿主启动、自愈与退出流程（`src/main.cpp`）

<!-- excerpt:start -->
WINOME 作为独立程序运行，不修改系统文件、不向 `explorer.exe` 注入任何代码。启动时自动拉起独立看门狗进程守护状态，无论是正常退出还是意外崩溃，都会迅速恢复 Windows 原生任务栏与全部窗口，并支持安全模式启动与一键导出排障日志。
<!-- excerpt:end -->

1. **CLI 与双向 IPC 入口**：支持 `--restore`（多遍 `force_restore_all()` + 恢复多屏工作区与 `ABM_GETSTATE` 后立即退出）、`--watchdog <pid> [--no-crash-ui]`（基于 `recovery.dat` v2 `RecoverySnapshot`（含主/副屏工作区、原始 `taskbar_state` 与 `parked_workspaces` 标记）与 `CrashState` 自动还原任务栏、工作区及停泊窗口，并在异常退出时拉起零 GTK 依赖的纯 Win32 `show_crash_recovery_dialog` 操作窗口，内置 `diagnostics-export.{h,cpp}` 一键导出 `.zip` 排障压缩包）、`--safe-mode`（跳过外置插件与窗口外观注入）、`--after-pid <pid>`（供 `Alt+F2 -> r` 无竞态平滑重启）、`--status`（经 Named Pipe 查询运行中宿主遥测与健康状态 JSON），以及 `--crash-ui`、`--show-overview`、`--settings`、`--reload`、`--quit`；`src/shell-ipc.{h,cpp}` 通过 `ipc_build_user_pipe_sddl()`（当前用户 SID + `S:(ML;;NW;;;ME)`）保护 Named Pipe `\\.\pipe\WINOME_Shell_IPC`，供无 UAC 清单的 `WINOME/ctl/winome-ctl.exe` 在普通用户权限下发送 `ping`/`status`/`logs.*`/`debug.flags.*`/`subsystem.*`/`inspect.*`/`worker.*`/`overview.*`/`desktop.*`/`theme.reload`/`plugin.*`/`looking_glass.*`/`run.exec`/`test.*`/`dev.*`/`quit` 等紧凑 JSON 指令（详见 [dev-channel.md](dev-channel.md)）。
2. **单实例、配置、字体预装、遥测与崩溃钩子**：通过互斥体 `Local\WINOME_Shell_SingleInstance` 保证单实例；加载 `%LOCALAPPDATA%\WINOME\config.json`（含 `developer_mode`、`shell_theme_mode`、`follow_windows_accent` 与 `disabled_plugins`）；在 `gtk_init` 前预装隔离 `FcConfigCreate()` 字体映射以压缩冷启动枚举；`src/perf-metrics.{h,cpp}` 维护启动遥测与子系统熔断器；`src/debug-runtime.{h,cpp}` 通过 `debug_install_log_capture()` 将 `g_print`/`g_printerr` 与插件日志写入 512 条内存环形缓冲区（并发追加写入 `%LOCALAPPDATA%\WINOME\winome.log`，`5MB` 自动轮转 `winome.prev.log`）；注册 `SetUnhandledExceptionFilter`、`std::set_terminate` 与 `signal(SIGABRT/SIGSEGV/SIGILL/SIGFPE)` 写入 `MiniDump`、`crash-state.json` 并执行无锁 `restore_emergency_no_join()`，同时保留 `recovery.dat` 交给 `--watchdog` 完成多遍自愈兜底。
3. **系统接入与非阻塞任务栏抑制**：启用 Per-Monitor DPI Awareness v2（`src/host-utils.cpp`），尝试 `SeTcbPrivilege`，隐藏原生任务栏并快照初始 `ABM_GETSTATE`（`src/native-taskbar.cpp`，所有运行期重隐藏通过 `request_rehide_async()` 仅在调用线程投递零阻塞 `ShowWindowAsync(SW_HIDE)`，并唤醒后台 `keeper_thread_` 执行 `SHAppBarMessage` 与 `8 × 60ms` 短连发；`TaskbarRehideTracker` 内置 `400ms` 同波突发去重与 `30s` `CloakOnly` 自动恢复，防止切换壁纸/主题时抑制失效），启动事件钩子（`src/win-event-hook.cpp`，锁屏态自动短路）、可选零注入 DWM 窗口外观统一（`src/window-theming.{h,cpp}`，支持 Win10 pre-20H1 暗色标题栏属性 19 回退、明暗策略与可选强调色边框 `DWMWA_BORDER_COLOR = 34`）与全局键盘钩子（`src/overview-trigger.cpp`，涵盖 `Alt+F2` 运行弹窗与虚拟桌面热键）。
4. **多屏面板、运行弹窗、插件宿主机与概览**：创建主/副屏顶栏面板并在主屏 `right_box` 预留 `#panelPlugins` 声明式扩展区；接入 60s 会话确认弹窗（`end-session-dialog`）、`Alt+F2` 运行弹窗（`run-dialog`）、Looking Glass 开发者控制台（`looking-glass`）、`plugin-host` 进程外 stdio JSON 插件宿主机（非安全模式下扫描 `%LOCALAPPDATA%\WINOME\plugins\*\manifest.json` 并在 Win32 Job Object 内隔离运行，通过 `PluginRateLimiter(30, 1000)` 与 `PluginCrashTracker(3, 60000)` 约束行为并在 TopBar/QuickSettings 动态生成 UI 控件）。
5. **延迟初始化与退出清理**：虚拟桌面 COM 延后至主循环启动后初始化并固定自身全部顶层窗；正常退出（`on_shutdown`）依次关闭插件宿主机（优雅发送 `shutdown` JSON 后由 Job Object 收尾）、停止 `ipc_server_stop()`、关闭控制窗与各大对话框/控制台、释放 `window_theming_shutdown()` 与 `app_icon_cache_clear()`、撤销钩子、恢复 `ABM_GETSTATE` 与原生任务栏并清理 `recovery.dat`。

---

## 2. 快捷键与热区触发

### 键盘钩子（`src/overview-trigger.cpp`）

- 吞掉单独的 `Win` `WM_KEYDOWN`，阻止系统直接弹出开始菜单；若在 `WM_KEYUP` 判定为裸 `Win` 按下松开：
  - 概览未打开时记录时间戳并打开概览（`WINDOW_PICKER`）；
  - 概览正在打开或处于 `WINDOW_PICKER` 且 **550ms 内再次按下裸 `Win`** 时，调用 `overview_can_shift_to_app_grid()` + `overview_shift_to_app_grid_async()` 丝滑打断过渡到 `APP_GRID`；其余情况关闭概览。
- `Win+PageUp` / `Win+PageDown` 切换到相邻虚拟桌面；`Win+Shift+PageUp` / `Win+Shift+PageDown` 将当前前景应用窗口移动到相邻桌面并跟随切换（均投递给持久化 `HotkeyWorker` 后台线程异步执行，绝不阻塞 `WH_KEYBOARD_LL`）。
- 仅无修饰键的 `Win+Tab` 通过 `SendInput` 原子合成带标记的 `[LWIN DOWN, LWIN UP]` 打开开始菜单（屏蔽长按重复并吞掉配对 `Tab` 抬起；若概览已开则先安全收起再打开开始菜单）。
- 其余与 WINOME 不冲突的 `Win+<key>` 组合键（如 `Win+V` 剪贴板、`Win+E`、`Win+R`、`Win+D`、`Win+Shift+S`、`Win+Ctrl+←/→/D/F4` 并同步发送 `vd::notify_change_hint_async()`、`Win+Alt+Tab`、`Win+Shift+Tab` 等）：对先按下的 `Ctrl/Shift/Alt` 修饰键直接透传，待非修饰触发键按下时通过单次 `SendInput(2, ...)` 原子注入 `[g_win_vk DOWN, 触发键 DOWN]` 并吞掉乱序原始触发键按下，确保 `Win` 严格先于目标键到达系统；且未回注前绝不误用 `GetAsyncKeyState(g_win_vk)` 重置状态。
- `Esc` 在概览激活时关闭概览。

### 左上角热角（`src/hot-corner.cpp`）

独立线程监听 `WH_MOUSE_LL` 指针坐标，通过 SeqLock 维护最多 16 块显示器的热角矩形（纯函数 `hot_corner_hit_test` 校验），指针进入任意未全屏显示器的左上角 `5px` 热角即可在对应显示器独立触发概览（默认 `2s` 冷却）；当开关关闭或所有面板全屏隐藏时自动摘除鼠标钩子，空闲与全屏游戏零开销。

---

## 3. 顶部面板与弹出窗（`src/shell-panel.cpp`）

- **布局移植**：自定义 `WinomePanelLayout` 复刻 `panel.js` `vfunc_allocate()`，保证中间时钟相对显示器工作区严格居中，左右侧盒钳制在各自自然宽度（避免 `GtkCenterBox` 在剩余空间居中导致时钟偏移）。
- **图层与置顶**：面板与弹出窗各自作为独立无边框顶层窗口（`shadow-wrap` 卡片），由 `WH_MOUSE_LL` 钩子处理外部点击关闭；`WS_EX_TOOLWINDOW` 由 `fullscreen-watcher` 周期性重断言防止被 GDK configure 重置。
- **层级契约**：`popover > panel > 概览 chrome 窗口 > 概览窗口 > 应用 > 壁纸`。
- **与概览协作**：
  - 打开概览时关闭已开弹出窗，顶栏背景按概览过渡进度帧同步插值（`#000000 ↔ #222226`），左侧 `WinomeActivitiesBtn` 指示点随概览内连续工作区切换进度实时平滑形变（对齐上游 `WorkspaceDot`）；
  - 允许在概览上方直接打开快速设置或日历；
  - 弹出窗被外部点击关闭时，通过 `winome_shell_panel_popover_just_closed()` 通知概览吞掉该次点击（对应 GNOME 菜单 grab 语义），不连带关闭概览。

---

## 4. 原生 Activities 概览（`src/overview*.cpp`）

<!-- excerpt:start -->
主屏与副屏共用同一套活动概览引擎：展开时一次性同步全部桌面与窗口预览并多屏同步显现，杜绝延迟与壁纸闪屏；在任意屏幕都可直接搜索应用与窗口、拖拽整理工作区，并在底部使用完整的 Dash 应用栏与分页应用网格。
<!-- excerpt:end -->

在宿主进程内基于 `overviewControls.js`（三态 `ControlsState::HIDDEN` / `WINDOW_PICKER` / `APP_GRID`）与 `workspace.js` 逐组件移植，并通过多实例 `OverviewView` 统一驱动主屏与全部副屏。

### 布局与交互模块

| 模块 | 上游参考 | 职责 |
|------|----------|------|
| `overview.cpp` | `overviewControls.js`, `windowPreview.js` | 统一多屏 `OverviewView` 入口（主屏与全部副屏共用同一套状态机与渲染管线，支持单开或全屏联动）：搜索输入过滤（应用+打开窗口）、工作区背景盒与 0→30px 圆角插值（`APP_GRID` 时收起为顶部 15% 工作区缩略条）、`DWMWA_CLOAK` 原子无闪屏展开与单次批量 COM 快照（`SharedOpenSnapshot`）、启动全屏预热、DWM 实时缩略图飞入/开合动画、`GtkGestureDrag` 同屏/跨屏拖拽、桌面实时窗口拖入（经 `EVENT_SYSTEM_MOVESIZESTART/END`）、中键关窗、chrome 淡出与 z-order 管理、快捷键（`Ctrl+F` / `Ctrl+Shift+N` / `PageUp` / `PageDown` / `Esc`） |
| `overview-layout.cpp` | `workspace.js` (`UnalignedLayoutStrategy`) | `lerp(1.5, 1)` 窗口缩放、行搜索最优 scale/space、`WINDOW_PREVIEW_MAXIMUM_SCALE = 0.95`、像素对齐、有效间距（主题 6px + chrome oversize）及全部 6 种 Windows 壁纸适配模式几何投影（`Fill` 对齐 Explorer 顶部 1/3 纵向裁切） |
| `wallpaper-resolver.cpp` | Windows 壁纸/多桌面/幻灯片解析 | 统一探测 `IDesktopWallpaper`、Win11 逐桌面注册表、`TranscodedWallpaper` 与 `%APPDATA%\Microsoft\Windows\Themes\CachedFiles\CachedImage_<W>_<H>_POS<pos>.jpg`（单屏严格 `cached_image_mtime >= transcoded_mtime` 优先直读预合成位图，过渡窗期内优先新 `TranscodedWallpaper` 防桌面与概览壁纸错位） |
| `overview-dash.cpp` | `dash.js` | Favorites 固定列表持久化（`pinned_apps`）+ `.dash-separator` 分割线 + 未固定运行应用、右键菜单、9 点应用网格切换（Shift+点击回退开始菜单）、LRU 图标缓存与 300ms 悬停标签 |
| `app-index.cpp` | `appSystem.js`, `appSearch.js` | 异步索引开始菜单 `.lnk`/`.url`（保留 User/Common `Programs` 目录顺序、`folder_name`/`folder_order`/`item_order`）、原生 AES-256-CBC/MT19937 解密 Win11 `start2.bin`（`decrypt_start2_bin_bytes()`，完整还原固定项与 `pinType: 2` 文件夹编组，含 `KnownFolder` `{GUID}` 与 `Export-StartLayout` 回退）及 `FOLDERID_AppsFolder`（附加 Win32 AUMID、`PKEY_AppUserModel_ID`）、`build_app_grid_items()` 两级单向同步编排（开始菜单固定配置优先 → 未固定项按目录顺序自动分组，严格单向不回写磁盘）、`FindFirstChangeNotificationW` 目录与 `start2.bin` 单向监听、`1024` 条上限 `GdkTexture` LRU 缓存与后台 `RawDecodedIcon` 解码 |
| `app-grid.cpp` | `appDisplay.js`, `iconGrid.js` | 宿主内 GNOME 级独立分页应用网格（对齐上游 `IconGrid` 瓦片尺寸、内边距、底部防裁切与溢出级联；支持完整拖拽排序与合建文件夹、独立分页居中 `.app-folder-dialog` 弹层、固定瓦片槽位隔离悬停标签展开防网格拉伸、零重载缓存、`WinomeAppIcon` + `GSK_SCALING_FILTER_TRILINEAR`、按当前页优先的异步分批图标加载、`app_grid_prewarm()`、`.app-grid-running-dot` 运行点指示、右键 AppMenu 与滚轮/指示点翻页） |
| `overview-thumbs.cpp` | `workspaceThumbnail.js` | 虚拟桌面壁纸药丸行（支持拖拽落点高亮、独立声明点击手势、仅 1 个桌面拖拽时自动展开 `[Desktop 1] [+]`、`+` 新建与悬停 `×`/中键关闭桌面、活动桌面指示器与迷你 DWM 预览） |
| `live-wallpaper.cpp` | 第三方动态壁纸引擎兼容（Option C 混合方案） | 快速探测 `Progman`/`WorkerW` 下的 Wallpaper Engine / Lively / Sucrose 渲染窗口，通过无边框 `Windows.Graphics.Capture`（`IsBorderRequired=false`）在概览内 30 FPS 实时同步或抓帧（受 `live_wallpaper_mode` 控制，静态壁纸场景零开销） |
| `osd-window.cpp` | `osdWindow.js`, `workspaceSwitcherPopup.js` | 统一置顶透明胶囊 OSD 窗口（`#winomeOsdWindow` + 禁用 Win11 DWM 边框/圆角 + `WS_EX_TRANSPARENT` 鼠标穿透）：合并工作区切换指示器（启动或退出概览后首次切工作区即生效）与纯状态驱动 GNOME 媒体 OSD（音量/静音、WMI/DDC-CI 亮度含 0%/100% 边界反馈，并与 `Win+PgDn` 工作区切换隔离防误触） |

### 关键实现细节

- **统一三态开合、离线程壁纸管线与零卡顿刷新**：`ControlsState` 驱动 `HIDDEN ↔ WINDOW_PICKER ↔ APP_GRID` 在 `250ms` 帧时钟动画内无缝互转或中途打断（打开概览时提前调用 `app_grid_prewarm()` 预建/预解码当前页图标）；壁纸刷新线程以 `THREAD_PRIORITY_BELOW_NORMAL` 在后台完成缩放解码与 `CAIRO_FORMAT_RGB24` 表面转换，主线程 `< 0.05ms` 零拷贝接管并按单调批次序号 `seq` 丢弃旧批次、动画期间仅延迟控件重绘；Windows `AutoColorization=1` 触发的 `on_theme_changed` 同步推迟到概览动画/打开会话之后且跳过隐藏态快捷设置轮询，确保换壁纸期间 60fps 不掉帧。关闭后保留控件几何并在闲置 `15s` 后自动执行 `app_icon_cache_trim(256)` + `shrink_to_fit()` 释放非热点纹理。
- **最小化窗口**：使用 `GetWindowPlacement().rcNormalPosition` 作为原矩形并按恢复矩形归属显示器，避免 `GetWindowRect` 返回离屏坐标；开合动画从工作区角落展开并淡入；点击激活时先 `SW_RESTORE` 再 `SetForegroundWindow`。
- **排除自身窗口与默认黑名单**：枚举窗口时用 `is_our_process()` 过滤本进程所有窗口（面板、弹出窗、概览与 chrome 窗口），并在 `config.json` 开启 `overview_window_blacklist`（默认 `true`，可在 `Settings -> Behavior` 关闭）时通过 `src/host-utils.{h,cpp}` 提供的 `is_overview_default_blacklisted_hwnd()` / `is_overview_default_blacklisted_window_info()` 在 `overview.cpp`（主概览与迷你预览）、`overview-dash.cpp` 与 `app-index.cpp` 统一过滤“Windows 输入体验”（`TextInputHost.exe` / `Windows.UI.Core.CoreWindow`）及 `explorer.exe` 下空白无名幽灵窗（被 cloak 或非 `CabinetWClass`/`ExploreWClass`/`#32770`）。
- **悬停 chrome 独立顶层窗**：因为 DWM 缩略图合成在窗口自绘内容之上，关闭按钮（32px）与应用图标（64px，`WM_GETICON` / `IShellItemImageFactory`）置于独立透明顶层窗（`WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST`）浮于缩略图之上，指针离开 `750ms` 后淡出；关闭按钮发送 `WM_CLOSE` 并触发重排。
- **工作区切换动画与事件同步**（`switch_workspace_animated`）：概览内切换桌面时，旧桌面缩略图移入离场组，与新桌面同步横向滑动（`250ms EASE_OUT_CUBIC`），背景盒随行平移，缩略图指示器连续插值滑动；概览、`shell-panel` 与 `osd-window` 统一订阅 `vd::add_change_listener()`，不再各自维持定时器轮询。

---

## 5. 多屏工作区引擎与虚拟桌面 COM（`src/workspace-manager.cpp`、`src/virtual-desktop.cpp`）

<!-- excerpt:start -->
提供三种可随时热切换的多显示器工作区策略：**内置独立切换**（各屏互不干扰）、**仅主屏切换**（支持在副屏选择时动态将其升格为 Shell 主屏，并可选同步 Windows 系统主屏）以及**全屏同步联动**；无论选择哪种模式，每块屏幕展开概览时底部均提供完整 Dash。
<!-- excerpt:end -->

在底层虚拟桌面 COM 之上新增 `src/workspace-manager.{h,cpp}`，提供三档可热切换的多显示器工作区模式（`config.json` `multi_monitor_workspace_mode`）：
- **`independent`（默认，WINOME 内置每屏独立工作区引擎）**：将 Windows 原生桌面 0 作为全局常驻 Live Stage，原生桌面 1 作为停泊桌面（Parking Desktop），**支持多屏及单屏**（单屏配置为 Windows 幻灯片壁纸 `BackgroundType == 2` 时亦自动升格为 `independent`，永不调用会触发 Win11 幻灯片回退固定壁纸的 `SwitchDesktop`）。窗口切换通过单线程串行 FIFO 队列 `enqueue_batch_moves_async()` 异步调用 `vd::move_windows_batch()`（主线程零等待阻塞），并在 `IndependentWorkspaceModel` 中维护 `800ms` DWM cloak 宽限期与 `is_foreground` 门控防止快速连续切换导致窗口错配；支持外部点击/通知激活停泊窗口自动跟随、跨屏窗口迁移及退出/崩溃自愈时全量还原所有停泊窗口；
- **`primary_only`（GNOME 默认）**：工作区仅作用于当前 Shell 主屏，自动跨桌面固定其余屏幕窗口并在切回或退出时解除固定；当在副屏选中该模式时，动态将该副屏认定为新的 Shell 主屏（并支持通过 `sync_windows_primary_display` 可选同步 Windows 系统主显示器）；
- **`span`（全局同步）**：所有显示器以零延迟锁步跟随 Windows 原生虚拟桌面同步切换，且全部显示器在概览中均保留完整 Dash 与流畅的工作区滑动动画。

底层虚拟桌面模块移植并扩展自 [VirtualDesktopAccessor-rust](https://github.com/Ciantic/VirtualDesktopAccessor)（MIT），覆盖 Windows 10 与 Windows 11 22621 / 24H2+：

- **接口获取**：`CoIncrementMTAUsage` → `CLSID_ImmersiveShell` → `QueryService` 获取 `IVirtualDesktopManagerInternal`（枚举/切换/移动/增删）与 `IVirtualDesktopManager`（窗口归属）。
- **多版本 ABI 槽位表（`VtableProfile`）**：通过 `ntdll!RtlGetVersion` 读取 OS Build 号并由 `vtable_slots_for_build()` 动态绑定 Win10（19041+）、Win11 `22000`、`22621..25999` 与 `26100+`（24H2）的方法槽位与 IID，并在 `Span` 模式切桌面后附加 `SlideshowGuard` 检测回退；提供 `move_window_to_desktop()`、`move_windows_batch()`、`create_desktop()`、`remove_desktop()` 与 `unpin_window()`。
- **调用顺序、稳定保护与集中式观察者**：枚举优先于 `GetCurrentDesktop`；全部 COM 调用经裸函数指针（防 GCC LTO 去虚拟化）并在专用工作线程（`std::shared_ptr<Job>` 防超时竞态销毁）带 `8s` 超时顺序执行，异常或超时触发 `SubsystemId::VirtualDesktop` 熔断器并平滑降级单工作区布局；内置单一共享 `EVENT_SYSTEM_DESKTOPSWITCH` + 热键提示 + `1.5s` 安全校对器广播变更给订阅者。
- **跨桌面固定（`pin_window`）**：通过 `IVirtualDesktopPinnedApps`（IID `4CE81583`）与 `IApplicationViewCollection`（IID `1841C6D7`）将壳层全部窗口固定到所有桌面。

---

## 6. Windows 原生数据源与系统集成

| 模块 | 实现机制 | 备注与降级策略 |
|------|----------|----------------|
| **Wi-Fi**（`src/wifi-networks.cpp`） | 运行时加载 `wlanapi.dll`，进程常驻 `WlanOpenHandle` 并注册 `WlanRegisterNotification` 事件通知；快速设置抽屉打开期间由事件监听 + 4s 后台扫描异步实时刷新 | 无网卡或缺失 `wlanapi.dll` 时触发状态报告并安静降级；支持异步扫描、BSSID 信号合并、已存 Profile 与内嵌密码输入生成 WLAN XML 连接、断开网络 |
| **电源模式**（`src/power-modes.cpp`） | 动态加载 `powrprof.dll` 的 Windows 10/11 Power Overlay Schemes（`PowerGetEffectiveOverlayScheme` / `PowerGetActualOverlayScheme` / `PowerSetActiveOverlayScheme`）实现节能 / 均衡 / 性能三档与系统设置双向同步 | 若当前为旧版非平衡基础计划则自动切回平衡计划使覆盖方案生效；不支持 Overlay 的旧系统自动回退传统 `PowerEnumerate`/`PowerSetActiveScheme` |
| **系统状态、明暗主题与会话弹窗**（`src/system-status.cpp`、`src/end-session-dialog.cpp`） | 电量 `GetSystemPowerStatus`、音量 WASAPI `IAudioEndpointVolumeCallback`（事件驱动与静音切换）、屏幕亮度 WMI (`ROOT\WMI`) + `dxva2.dll` DDC/CI、细粒度独立 `AppsUseLightTheme` / `SystemUsesLightTheme` 注册表读写（绝不创建或覆盖 Windows `.theme` 与幻灯片壁纸）、蓝牙抽屉 3s/9s 异步刷新、电源操作自动申请 `SE_SHUTDOWN_NAME` | 外接显示器/台式机无物理亮度调节能力时动态隐藏亮度滑块行；Restart / Power Off / Log Out 在 `end_session_confirm` 开启时先显示 GNOME `.modal-dialog` 60 秒确认弹窗 |
| **WinRT 与通知中心**（`src/winrt-bridge.cpp`、`src/notifications.cpp`、`src/calendar.cpp`） | 异步桥接 Windows Radio（蓝牙开关/已配对列表）、SMTC 媒体控制与 `UserNotificationListener`（`std::shared_ptr<State>` 防超时 UAF、`winrt_acquire_com_getter_safe()` 补偿 Win11 `wpnapps.dll!NotificationVisual::get_Bindings` 漏 `AddRef`、只读 `wpndatabase.db` SQLite 回退与 XML 元数据补全、Win11 逐 ID `RemoveNotification` 联动清除），并支持点击通知卡片/横幅/操作按钮通过协议 URI、`IApplicationActivationManager` 深链、Win32 窗口唤醒或 `AppIndex` 打开对应应用 | 在顶栏弹出双栏 DateMenu（SMTC 媒体卡片 + 可点击通知列表/操作按钮/勿扰开关 + 日历）并在非勿扰/非全屏下显示顶部通知横幅 |
| **系统托盘与后台应用**（`src/systray.cpp`、`src/background-apps.cpp`、`src/native-taskbar.cpp`） | 混合采集经典 `ToolbarWindow32` 与 Win11 XAML（`DesktopWindowContentBridge` 中的 `NotifyItemIcon` / `TopLevelWindowForOverflowXamlIsland` / `NotifyIconOverflowWindow`）第三方托盘图标；拆分为独立 `action_worker`（高优点击/溢出切换）与 `scan_worker`（`5s` 巡检并保留 `last_xo_items`，`shell_tray_mu` 保护显隐切换），配置 `IUIAutomation2`（`800ms`/`1500ms` 超时）与 `FindAllBuildCache` 批量拉取属性，并以 `entry.id`/标题双重内存缓存来自 `HKCU\Control Panel\NotifyIconSettings` 的真实图标；`background-apps.cpp` 在后台线程异步合并无可见窗口的已安装桌面应用（按 `app.id` 聚合多进程 PID，排除系统/辅助进程并与托盘应用严格去重） | 受 `tray_location`（默认 `"panel"` 顶栏独立按钮，可选 `"quick_settings"` 合并至控制中心底部「后台应用」折叠栏）控制；在抽屉内清晰区分「托盘应用」（左键激活、右键/按钮呼出原生菜单）与「后台应用」（激活或 `WM_CLOSE` → 超时强退）；按 `TraySurface` 直达激活（溢出项免盲扫 `Shell_TrayWnd`），`inspect.tray` 为非阻塞瞬时快照 |
| **多屏、外观统一、配置与设置**（`src/monitor-manager.cpp`、`src/window-theming.cpp`、`src/config.cpp`、`src/i18n.cpp`、`src/settings-window.cpp`） | `EnumDisplayMonitors` 与 `SPI_SETWORKAREA`（`on_workarea_changed`）管理多屏面板与 DPI 变化；`window-theming` 通过 `SetWinEventHook` 零注入应用 DWM 暗色标题栏/圆角（默认关闭）；`%LOCALAPPDATA%\WINOME\config.json` 热重载；深色 Adwaita GTK4 设置窗 | 支持单/全屏顶栏策略、热角与 Win 键策略、概览默认黑名单（`overview_window_blacklist`）、系统托盘位置（`tray_location`）、可选窗口外观统一、时钟/电量选项、`Diagnostics` 遥测页与桌面重启自恢复 |

---

## 7. 性能与权限基线

### 性能优化措施

- **动画走帧时钟与按刷新率自适应帧预算**：概览开合、悬停 chrome、菜单开合均使用 `gtk_widget_add_tick_callback`（对齐显示器 vblank），`overview.cpp` 为每个显示器视图维护独立的 `FrameTimeTracker`（按 `QueryDisplayConfig` / `EnumDisplaySettingsExW` 查询的当前屏幕刷新率动态标定 `drop_threshold_ms`，覆盖 60–360Hz 与混刷多屏），统计平均/P95/最大帧耗时、掉帧计数、`tick_max`、`dwm_max` 与 `panel_draws`；外部静置唤醒率可通过 `WINOME/tools/bench-idle-wakeups.ps1` + `winome-idle-wakeup.wprp` 量化；概览动画期间节流顶栏进度的跨 GL 窗口推送，避免双 Win32 OpenGL Surface 串行 VSync 将帧率腰斩至 30fps。
- **z-order 漂移门控与事件化自愈**：`fullscreen-watcher` 接入 `EVENT_SYSTEM_MINIMIZEEND` 与工作区变更即时重断言，并将后台维护巡检 `maintenance_tick` 放宽至 `10s`；重断言前校验 `popover > panel > chrome > overview` 链，链路完整即跳过 `SetWindowPos`。
- **隔离 Fontconfig 与空闲纹理收缩**：`fonts.cpp` 使用 `FcConfigCreate()` 隔离 Fontconfig 实例并配置 `%LOCALAPPDATA%\WINOME\fontconfig-cache` 持久化缓存目录与精选 CJK/Emoji 回退链；概览关闭闲置后收敛图标缓存至 64 条（按 `128`/`256` 规范分桶并带负缓存）并释放 `WinomeAppGridClip::cached_page0_tex` 与实时壁纸引用。
- **开发者模式自动化测试与通用调试操作通道（`winome-ctl test` / `winome-ctl dev` / Looking Glass）**：当 `developer_mode` 开启时，`\\.\pipe\WINOME_Shell_IPC` 与 Looking Glass 同时提供：
  - **自动化测试接口（`test.*`）**：`test.trigger`（单次触发单次返回）、`test.run`（连续/预设步骤聚合返回，内置 `slow-double-win` 与 `overview-bench`）及 `test.begin`/`test.end`（跨命令追踪会话），自动汇总时间轴日志、内存增量与 `[perf] overview anim` 帧率统计；
  - **通用调试操作通道（`dev.*`，[dev-channel.cpp](../WINOME/src/dev-channel.cpp) / [dev-channel.md](dev-channel.md)）**：`dev.help` / `dev.op` / `dev.batch` 覆盖 OS 级任意键鼠与文本注入（`key.*`、`type`、`mouse.*`）、Win32 窗口直控（`win.*`）、GTK4 实时窗口/渲染器/Win32 与 DWM 可见性及 `measure` 尺寸树（`gtk.windows`、`gtk.tree`）、命中节点查询（`gtk.node_at`）、非破坏性重绘（`gtk.redraw`）、有状态 CSS 注入（`gtk.css action=replace|append|list|clear`）、属性读写与鼠标回退点击（`gtk.prop`、`gtk.click fallback=mouse`）、WINOME 全子系统直调（`shell.*`，含完整 `inspect.panel` 与 `status` 进程/看门狗 PID 遥测）及性能/日志快照（`perf.snapshot`、`log.*`）；`winome-ctl` 区分 `not_running`、`ipc_access_denied` 与管道超时并附带 Win32 错误码（`gle`）。
- **DXGI DComp 合成渲染与产物基线**：
  - 所有 Shell 窗口默认启用双分支 DirectComposition 环境变量：`GDK_WIN32_FORCE_DCOMP=1`（GTK <= 4.22）+ `GDK_DEBUG=dcomp`（GTK >= 4.24，由 `merge_gdk_debug_dcomp()` 自动合并，尊重显式关闭）+ `GSK_RENDERER=cairo` + `GSK_DEBUG=full-redraw`（由 `merge_gsk_debug_full_redraw()` 识别任一 DComp 开关后合并，规避 `ResizeBuffers` 后局部脏矩形触发 `DXGI_ERROR_INVALID_CALL` 冻结），`GskCairoRenderer` 通过 `DXGI_ALPHA_MODE_PREMULTIPLIED` 合成交换链呈现逐像素透明圆角且无 `GdkWin32GL` 副窗，`overview.cpp` 后台预建 `CAIRO_FORMAT_RGB24` 壁纸表面，`[gpu]` 启动日志同步输出全部环境变量与真实渲染后端；
  - **测试构建（`test` / `debugoptimized`）**：`winome.exe` 约 `43MB`；
  - **生产构建（`release` + LTO + NDEBUG）**：`winome.exe` 约 `4.8MB`（全量便携包目录约 `73MB`，zip 约 `25–26MB`，含 `winome-ctl.exe` 与示例插件）。

### 权限要求

- 隐藏原生任务栏、操作 Explorer 窗口及完整使用虚拟桌面 COM 服务需要以**管理员权限**运行 `winome.exe`。
- 未提权运行时，若 Explorer RPC 死锁，VD 模块将在 8s 超时后自动禁用并回退单工作区，保证 UI 不崩溃、不冻结。
