# 系统架构与模块设计

WINOME 采用 **GTK4 薄外壳（`winome.exe`）+ 零 GTK 多域进程外后端（`winome-worker.exe`）** 的隔离架构（维度 A）：`winome.exe` 以 C++17 + GTK4 渲染完整 Shell UI，主线程仅读取本地异步快照缓存与派发非阻塞指令；所有高风险/高抖动的 Windows 原生内容与系统后端均运行在无 GTK/GLib 依赖的 `winome-worker.exe` 子进程内，并通过持久化 Overlapped Named Pipe + 命名共享内存（Shared Memory 双缓冲）与外壳协同（零 DLL 注入）。

### 进程外三域隔离（`worker/`、`src/worker-*.cpp`、`src/*-worker-proxy.cpp`）

| 进程 / 域 | 承载模块 | 隔离与传输机制 |
|---|---|---|
| **`winome.exe`（GTK 薄外壳）** | 顶栏（含自定义日期格式 `clock-format.h`）、主题引擎（`shell-theme`）、输入法切换器、主题化 `Win+X` 菜单、控制中心原语（`quick-settings-primitives`）、全壳触摸兼容引擎（`shell-touch-compat`）、Activities 概览、轻量 DWM 动态壁纸目标探测（`live-wallpaper`）、全局自定义快捷键钩子（`overview-trigger` + `hotkeys.h`）、`WorkerSupervisor`、插件宿主机（通用 UI 槽位 + 13 类事件总线）、磁盘 DEV 模块引擎与各域 Proxy | 编译期剥离 `sqlite3`/`powrprof`/`wininet`/`bcrypt` 及 `virtual-desktop`/`systray`/`winrt-bridge`/`wifi-networks`/`system-status`/`power-modes`，主线程零同步 COM/WLAN/WinRT 阻塞；启动外部应用经 `IShellDispatch2` 自动降权至 Medium IL |
| **`winome.exe --run-dialog`** | 独立进程外 `Alt+F2` 运行命令弹窗（`src/run-dialog.{h,cpp}`） | 独立进程承载，主壳 UI 冻结时仍可立即唤出并支持优雅重启/强杀主壳自救（`r` / `rt` / `debugexit` 免开发者模式绑定），带命令历史、静默目标预检与 `Ctrl+Enter` 终端置顶 |
| **`winome-settings.exe`（独立设置中心）** | 16 个原生 GNOME Settings 面板（含扩展与 DEV 模块管理器、系统诊断与一键导出排障包），基于 GTK4 + `libadwaita 1.10` | 普通权限（Medium IL）独立运行，复用 `libwinome-fonts`、`libwinome-i18n` 与 `libwinome-service-client`，经 `WINOME_Shell_IPC` 双向同步（离线读写 `config.json`），严格满足禁用 DLL 隔离与 `GPL-2.0-only` 许可证门禁 |
| **`winome-worker.exe --domain system`** | `winrt-bridge`（蓝牙/SMTC/通知/`wpndatabase.db`）、`wifi-networks`、`system-status`、`power-modes` | Win32 Job Object（96MB 上限）+ 2s 心跳防卡死强杀 + 60s/3 次崩溃熔断；事件驱动推送增量快照与能力状态 |
| **`winome-worker.exe --domain explorer`** | `virtual-desktop`（裸 vtable COM）、`systray`（`ToolbarWindow32` + Win11 `IUIAutomation2`） | 专用 Win32 消息泵线程监听 `EVENT_SYSTEM_DESKTOPSWITCH`；托盘 RGBA 图标经 1MB 双缓冲 SHM 零 Base64 交付 |
| **`winome-worker.exe --domain media`** | `app-index`（开始菜单扫描/`start2.bin` AES 解密/`app-index-cache.json` 启动秒推/`IShellItemImageFactory` 图标解码） | 应用图标经双缓冲 `WorkerShmDoubleBuffer` 传递；启动先秒推磁盘快照缓存并在后台静默重扫；`winome-ctl inspect workers` / `worker restart|reset` 与 `Settings -> System` 实时呈现各域 PID、RTT、RSS 与句柄数 |

- **跨进程共享服务复用（`WorkerServiceHub` + `libwinome-service-client`）**：`winome-worker.exe` 除保留 `winome.exe` 的私有受控宿主管道外，同时以 `User-SID + Medium-IL + PIPE_REJECT_REMOTE_CLIENTS` 暴露多客户端共享管道 `\\.\pipe\WINOME_Service_<domain>`（支持并发 RPC、`service.info`、`service.subscribe`/`unsubscribe` 事件 Pub/Sub 扇出，并禁止共享客户端触发 `shutdown`/`fault.*`）；无宿主时亦可通过 `--serve --domain <d> [--idle-exit-sec N]` 独立运行（单实例互斥）。独立进程（`winome-ctl service` 及未来阶段三/四应用）直接链接零 GTK 静态库 `libwinome-service-client`（`src/worker-service-client.h/.cpp`）即可复用，无需重复拉起系统监听。

---

## 1. 宿主启动、自愈与退出流程（`src/main.cpp`）

<!-- excerpt:start -->
WINOME 作为独立程序运行，不修改系统文件、不向 `explorer.exe` 注入任何代码。启动时自动拉起独立看门狗进程守护状态，无论是正常退出还是意外崩溃，都会迅速恢复 Windows 原生任务栏与全部窗口，并支持安全模式启动与一键导出排障日志。
<!-- excerpt:end -->

1. **CLI 与双向 IPC 入口**：支持 `--restore`（多遍 `force_restore_all()` + 恢复多屏工作区与 `ABM_GETSTATE` 后立即退出）、`--watchdog <pid> [--no-crash-ui]`（拉起时优先申请 `CREATE_BREAKAWAY_FROM_JOB | CREATE_NEW_PROCESS_GROUP` 防止被父 Job 连带终止；基于 `recovery.dat` v2 `RecoverySnapshot`（含主/副屏工作区、原始 `taskbar_state` 与 `parked_workspaces` 标记）与 `CrashState` 自动还原任务栏、工作区及停泊窗口，并在异常退出时拉起零 GTK 依赖的纯 Win32 `show_crash_recovery_dialog` 操作窗口，内置 `diagnostics-export.{h,cpp}` 一键导出 `.zip` 排障压缩包）、`--safe-mode`（跳过外置插件与窗口外观注入）、`--after-pid <pid>`（供 `Alt+F2 -> r` 无竞态平滑重启）、`--status`（经 Named Pipe 查询运行中宿主遥测与健康状态 JSON），以及 `--crash-ui`、`--show-overview`、`--no-overview`（临时跳过默认启动进入概览）、`--settings`、`--reload`、`--quit`；`src/shell-ipc.{h,cpp}` 通过 `ipc_build_user_pipe_sddl()`（当前用户 SID + `S:(ML;;NW;;;ME)`）保护 Named Pipe `\\.\pipe\WINOME_Shell_IPC`，供无 UAC 清单的 `ctl/winome-ctl.exe` 在普通用户权限下发送 `ping`/`status`/`logs.*`/`debug.flags.*`/`subsystem.*`/`inspect.*`/`worker.*`/`overview.*`/`desktop.*`/`theme.reload`/`plugin.*`/`looking_glass.*`/`run.exec`/`test.*`/`dev.*`/`quit` 等紧凑 JSON 指令（详见 [dev-channel.md](dev-channel.md)）。
2. **单实例、配置、并行 Worker、字体预装、遥测与崩溃钩子**：通过互斥体 `Local\WINOME_Shell_SingleInstance` 保证单实例；在 GTK 初始化前关闭 Windows 下的 GTK 4.18+ XDG Portal（消除 13–16s `gdbus.exe` 冷启动阻塞）；加载 `%LOCALAPPDATA%\WINOME\config.json`（含 `start_in_overview`、`developer_mode`、`shell_theme_mode`、`follow_windows_accent` 与 `disabled_plugins`）；在 `bundled_font_map()` 与 `g_application_run()` 之前提前并行拉起 `system`/`explorer`/`media` 三个 Worker（`explorer` 0ms 启动 VD COM 探测，`media` 秒推 `app-index-cache.json` 并在后台重扫），与隔离 `FcConfigCreate()` 字体映射及 GTK4 面板初始化完全重叠；`src/perf-metrics.{h,cpp}` 维护启动遥测与子系统熔断器；`src/debug-runtime.{h,cpp}` 通过 `debug_install_log_capture()` 将 `g_print`/`g_printerr` 与插件日志写入 2048 条内存环形缓冲区（并发追加写入 `%LOCALAPPDATA%\WINOME\winome.log`，`5MB` 自动轮转 `winome.prev.log`）；注册 `SetUnhandledExceptionFilter`、`std::set_terminate` 与 `signal(SIGABRT/SIGSEGV/SIGILL/SIGFPE)` 写入 `MiniDump`、`crash-state.json` 并执行无锁/无 `SHAppBarMessage` 阻塞的 `restore_emergency_no_join()`，同时保留 `recovery.dat` 交给 `--watchdog` 完成全屏工作区与原生任务栏自愈兜底。
3. **系统接入与非阻塞任务栏抑制**：启用 Per-Monitor DPI Awareness v2（`src/host-utils.cpp`），尝试 `SeTcbPrivilege`，隐藏原生任务栏并快照初始 `ABM_GETSTATE`（`src/native-taskbar.cpp`，所有运行期重隐藏通过 `request_rehide_async()` 仅在调用线程投递零阻塞 `ShowWindowAsync(SW_HIDE)`，并唤醒后台 `keeper_thread_` 执行 `SHAppBarMessage` 与 `8 × 60ms` 短连发；`TaskbarRehideTracker` 内置 `400ms` 同波突发去重与 `30s` `CloakOnly` 自动恢复，防止切换壁纸/主题时抑制失效），启动事件钩子（`src/win-event-hook.cpp`，锁屏态自动短路）、可选零注入 DWM 窗口外观统一（`src/window-theming.{h,cpp}`，支持 Win10 pre-20H1 暗色标题栏属性 19 回退、明暗策略与可选强调色边框 `DWMWA_BORDER_COLOR = 34`）与全局键盘钩子（`src/overview-trigger.cpp`，涵盖 `Alt+F2` 运行弹窗与虚拟桌面热键）。
4. **多屏面板、运行弹窗、沙盒插件宿主机、DEV 模块与概览**：创建主/副屏顶栏面板（集成输入法切换器、主题化 `Win+X` 菜单与 `#panelPlugins` 声明式扩展槽位）；接入 60s 会话确认弹窗（`end-session-dialog`）、`Alt+F2` 运行弹窗（`run-dialog`，静默目标预检并内联展示错误、`Ctrl+Enter` 终端自动置顶）、Looking Glass 开发者控制台（`looking-glass`）；`plugin-host` 与 `dev-modules` 统一扫描 `%LOCALAPPDATA%\WINOME\plugins\`（插件 `<id>/manifest.json` 及其内置 `modules/*.json`，与独立 DEV 模块 `<id>/module.json`）：插件运行在 **Medium IL + Win32 Job Object** 沙盒内，并由内核级 `IsProcessInJob` IPC 围栏阻止其绕过 stdio 宿主机直连 Named Pipe、`reload_config()` 施加运行期提权锁存（防止篡改 `config.json` 自提权），支持跨顶栏/控制中心/日历/概览搜索/右键菜单/扩展设置页的声明式 GNOME/Adwaita 组件库、13 类只读宿主事件总线（`desktop.changed`、`overview.changed`、`overview.search_changed`、`popover.changed`、`wallpaper.changed`、`monitors.changed`、`theme.changed`、`fullscreen.changed`、`session.lock`、`foreground.changed`、`power.changed`、`network.changed`、`media.changed`）与按插件独立授权的 DEV Broker / 命名 CSS 样式层；`shell-ipc` 封堵 `run.exec` 跨 IL 提权并对所有管理/配置/DEV 指令执行调用方权限与可信设置端身份门控。
5. **默认启动进入概览与退出清理**：对齐 GNOME Shell 40+ 默认体验，正常启动通过 `should_open_overview_on_startup()` 启用启动概览（支持 `start_in_overview` 配置与 `--no-overview` 覆盖，跳过 `--settings` / `--after-pid`），经有界就绪门控 `should_wait_for_startup_overview_ready()`（上限 800ms，热缓存场景等待 0ms）确认虚拟桌面与 `AppIndex` 快照到位并预热应用网格后，首帧直接以 2 工作区 + 完整 Dash 图标展开概览；壳层窗口跨桌面固定延后 3s 避开启动关键路径；正常退出（`on_shutdown`）依次关闭插件宿主机与 IPC、关闭控制窗与各大对话框、**先停用 `fullscreen-watcher` / `win-event-hook` / `hot-corner` 再执行 `monitor_manager_shutdown()`**（防止退出竞态重设顶部 32px 保留区）、释放图标缓存并恢复 `ABM_GETSTATE` 与原生任务栏，随后调用 `verify_and_clear_lingering_top_workarea()`（`compute_repaired_workarea_after_exit`）核验并清除残留顶部工作区（同时保留原生底/侧边任务栏及 `ABE_TOP` 停靠场景），最后清理 `recovery.dat`。

---

## 2. 快捷键与热区触发

### 键盘钩子与自定义快捷键（`src/overview-trigger.cpp`、`src/hotkeys.h`）

- **GNOME 风格快捷键管理**：所有 WINOME 全局快捷键（概览开关/备用、运行命令弹窗、开始菜单、可选 `Win+X` 菜单、切换工作区、跨工作区移动窗口、新建/关闭工作区）均在 `src/hotkeys.h` 统一声明，支持在 **设置 → 键盘与输入法 → 查看和自定义快捷键** 中录制改键、冲突检测替换、单独禁用或一键重置（持久化于 `config.json` 的 `custom_shortcuts`）；运行期打包为无锁原子位表由 `WH_KEYBOARD_LL` 零分配实时匹配，`Ctrl+Win+Alt+K` 紧急恢复退出保留为不可取消的内置安全键。
- 物理 `Win` `WM_KEYDOWN` 原生直通系统（不吞键、不注入 `LLKHF_INJECTED`，保证 Win11 `Win+←/→` 分屏等系统热键原汁原味工作）；若在 `WM_KEYUP` 判定为裸 `Win` 按下松开（且概览绑定保持单按 `Super`），先调用 `inject_masked_win_release()` 原子注入未分配掩码键 `vkE8` 抑制系统开始菜单，再触发概览状态机：
  - 概览未打开时记录时间戳并打开概览（`WINDOW_PICKER`）；
  - 概览正在打开或处于 `WINDOW_PICKER` 且 **550ms 内再次按下裸 `Win`** 时，调用 `overview_can_shift_to_app_grid()` + `overview_shift_to_app_grid_async()` 直接过渡到 `APP_GRID`；其余情况关闭概览。
- `Win+PageUp` / `Win+PageDown` 切换到相邻虚拟桌面；`Win+Shift+PageUp` / `Win+Shift+PageDown` 将当前前景应用窗口移动到相邻桌面并跟随切换（均投递给持久化 `HotkeyWorker` 后台线程异步执行，绝不阻塞 `WH_KEYBOARD_LL`）。
- 仅无修饰键的 `Win+Tab` 通过 `SendInput` 原子合成带标记的 `[LWIN DOWN, LWIN UP]` 打开开始菜单（屏蔽长按重复并吞掉配对 `Tab` 抬起；若概览已开则先安全收起再打开开始菜单）。
- 其余与 WINOME 不冲突的 `Win+<key>` 组合键（如 `Win+Left/Right` 分屏、`Win+V`、`Win+E`、`Win+R`、`Win+D`、`Win+Shift+S`、`Win+Ctrl+←/→/D/F4` 并同步发送 `vd::notify_change_hint_async()`、`Win+Alt+Tab`、`Win+Shift+Tab` 等）全程零干预原生透传；仅对 WINOME 自身拦截的组合键在抬起时补发掩码抑制开始菜单。
- `Esc` 在概览激活时关闭概览。

### 左上角热角（`src/hot-corner.cpp`）

独立线程监听 `WH_MOUSE_LL` 指针坐标，通过 SeqLock 维护最多 16 块显示器的热角矩形（纯函数 `hot_corner_hit_test` 校验），指针进入任意未全屏显示器的左上角 `5px` 热角即可在对应显示器独立触发概览（默认 `500ms` 冷却）；当开关关闭或所有面板全屏隐藏时自动摘除鼠标钩子，空闲与全屏游戏零开销。

---

## 3. 顶部面板与弹出窗（`src/shell-panel.cpp`）

- **布局移植与自定义日期格式**：自定义 `WinomePanelLayout` 复刻 `panel.js` `vfunc_allocate()`，保证中间时钟相对显示器工作区严格居中，左右侧盒钳制在各自自然宽度（避免 `GtkCenterBox` 在剩余空间居中导致时钟偏移）；中央时钟通过共享纯函数 `src/clock-format.h`（`clock_date_format`）支持 GNOME 默认显示、常用日期预设及自定义占位符（`YYYY`/`MM`/`M`/`DD`/`D`/`ddd`/`dddd`/`HH`/`mm`/`ss` 与 `%Y`/`%m`/`%d` 等，含秒级占位符时自动切换 1s 刷新）。
- **图层与置顶**：面板与弹出窗各自作为独立无边框顶层窗口（`shadow-wrap` 卡片），由 `WH_MOUSE_LL` 钩子处理外部点击关闭；`WS_EX_TOOLWINDOW` 由 `fullscreen-watcher` 周期性重断言防止被 GDK configure 重置。
- **层级契约与单点仲裁（`src/shell-layer-manager.{h,cpp}`）**：全壳窗口由 `ShellLayerManager` 统一编排 L1–L6 层级（`popover/OSD > panel > L5 概览 chrome/文件夹弹窗 > 概览 DComp/GTK > 应用 > 壁纸`），概览 L5 悬停图标/标题/Dash 标签/角标合并至单零交换链 GPU 浮层 `DCompOverviewChromeHost`，并提供 `zorder.snapshot` 契约校验；全壳支持基于 `WinomeUiScaleBin`（`src/ui-scale.{h,cpp}`）的每屏独立分数 DPI 及平板模式整体 GPU 缩放，以及控制中心按屏一键旋转系统屏幕方向与时间戳开发版一键构建重启入口。
- **与概览协作**：
  - 打开概览时关闭已开弹出窗，顶栏背景按概览过渡进度帧同步插值（`#000000 ↔ #222226`），左侧 `WinomeActivitiesBtn` 指示点随概览内连续工作区切换进度实时平滑形变（对齐上游 `WorkspaceDot`）；
  - 允许在概览上方直接打开快速设置或日历；
  - 弹出窗被外部点击关闭时，通过 `winome_shell_panel_popover_just_closed()` 通知概览吞掉该次点击（对应 GNOME 菜单 grab 语义），不连带关闭概览。

---

## 4. 原生 Activities 概览（`src/overview*.cpp`）

<!-- excerpt:start -->
主屏与副屏共用同一套活动概览引擎：展开时一次性同步桌面与窗口预览并多屏同步显现，避免延迟与壁纸闪烁；在任意屏幕都可直接搜索应用与窗口、拖拽整理工作区，并在底部使用完整的 Dash 应用栏与分页应用网格。
<!-- excerpt:end -->

在宿主进程内基于 `overviewControls.js`（三态 `ControlsState::HIDDEN` / `WINDOW_PICKER` / `APP_GRID`）与 `workspace.js` 逐组件移植，并通过多实例 `OverviewView` 统一驱动主屏与全部副屏。

### 布局与交互模块

| 模块 | 上游参考 | 职责 |
|------|----------|------|
| `overview.cpp` + `overview-internal.h` + 16 个拆分子模块（`overview-view-{anim,dcomp,input,layout,lifecycle,search}.cpp`、`overview-{chrome,chrome-render,touch,wallpaper,zorder,window-enum,window-activation,native-popups,live-watch,drag-ghost,app-grid-clip}.cpp`、`dcomp-wallpaper-layer.{h,cpp}`、`overview-search.cpp`） | `overviewControls.js`, `windowPreview.js`, `search.js` | 统一多屏 `OverviewView` 状态机、DComp GPU 壁纸/缩略图/L5 装饰合成管线、1:1 连续动画与触摸/拖拽交互、窗口枚举与实时监听、原生边缘弹窗抑制、应用网格过渡裁剪与搜索视图（共享 `shell-long-press-drag.h`、`shell-context-menu.h`、`shell-touch-compat.{h,cpp}`） |
| `overview-layout.cpp` | `workspace.js` (`UnalignedLayoutStrategy`) | `lerp(1.5, 1)` 窗口缩放、行搜索最优 scale/space、`WINDOW_PREVIEW_MAXIMUM_SCALE = 0.95`、像素对齐、有效间距（主题 6px + chrome oversize）及全部 6 种 Windows 壁纸适配模式几何投影（`Fill` 对齐 Explorer 顶部 1/3 纵向裁切） |
| `wallpaper-resolver.cpp` | Windows 壁纸/多桌面/幻灯片解析 | 统一探测 `IDesktopWallpaper`、Win11 逐桌面注册表、`TranscodedWallpaper` 与 `%APPDATA%\Microsoft\Windows\Themes\CachedFiles\CachedImage_<W>_<H>_POS<pos>.jpg`（单屏严格 `cached_image_mtime >= transcoded_mtime` 优先直读预合成位图，过渡窗期内优先新 `TranscodedWallpaper` 防桌面与概览壁纸错位） |
| `overview-dash.cpp` | `dash.js` | Favorites 固定列表持久化（`pinned_apps`，支持首启/手动导入 Windows 任务栏固定项）+ `.dash-separator` 分割线 + 顺序稳定化的未固定运行应用（`stabilize_dash_running_order()`，切窗不重排）、平滑过渡动画、未读角标（`show_app_unread_badges`）、右键菜单（含 `jump-list.cpp` 解析 `PKEY_Title`/`SHLoadIndirectString`/`PIDL` 及 `.automaticDestinations-ms` `DestList` v1/v3/v4 固定优先与 MRU 排序）、9 点应用网格切换（Shift+点击回退开始菜单）、LRU 图标缓存与 300ms 悬停标签 |
| `app-index.cpp` | `appSystem.js`, `appSearch.js` | 异步索引开始菜单 `.lnk`/`.url`（保留 User/Common `Programs` 目录顺序、`folder_name`/`folder_order`/`item_order`）、原生 AES-256-CBC/MT19937 解密 Win11 `start2.bin`（`decrypt_start2_bin_bytes()`，完整还原固定项与 `pinType: 2` 文件夹编组，含 `KnownFolder` `{GUID}` 与 `Export-StartLayout` 回退）及 `FOLDERID_AppsFolder`（附加 Win32 AUMID、`PKEY_AppUserModel_ID`）、`build_app_grid_items()` 两级单向同步编排（开始菜单固定配置优先 → 未固定项按目录顺序自动分组，严格单向不回写磁盘）、`%LOCALAPPDATA%\WINOME\app-index-cache.json` 启动秒推磁盘快照、`FindFirstChangeNotificationW` 目录与 `start2.bin` 单向监听、持久化变更监听器（`app_index_add_change_listener`，联动刷新 Dash 与 App Grid）、`1024` 条上限 `GdkTexture` LRU 缓存（含防抢跑污染的负缓存守卫）与后台 `RawDecodedIcon` 解码 |
| `app-grid.cpp` | `appDisplay.js`, `iconGrid.js` | 宿主内 GNOME 级独立分页应用网格（对齐上游 `IconGrid` 瓦片尺寸、内边距、底部防裁切与溢出级联；支持完整拖拽排序与合建文件夹、独立分页居中 `.app-folder-dialog` 弹层、固定瓦片槽位隔离悬停标签展开防网格拉伸、零重载缓存、`WinomeAppIcon` + `GSK_SCALING_FILTER_TRILINEAR`、按当前页优先的异步分批图标加载、`app_grid_prewarm()`、`.app-grid-running-dot` 运行点指示、右键 AppMenu 与滚轮/指示点翻页） |
| `overview-thumbs.cpp` | `workspaceThumbnail.js` | 虚拟桌面壁纸药丸行（按最大高度等比缩放并双边界限宽、拖拽落点高亮、拖拽时动态扩展其他屏幕等比缩略图与实时 DWM 迷你预览、独立声明点击手势、活动桌面指示器与新工作区同屏壁纸兜底） |
| `live-wallpaper.cpp` | 第三方动态壁纸引擎原生 DWM 缩略图兼容 | 纯零 WGC/零 D3D11 目标探测器：识别 `Progman`/`WorkerW`（含 Win11 24H2 `RaisedDesktop` 规避与 `HWND_BOTTOM` 回退）下的 Wallpaper Engine / Lively / Sucrose 渲染窗口，交由 `DCompWallpaperLayer` 以原生 `DwmRegisterThumbnail` 零拷贝满帧率呈现；受设置开关 `live_wallpaper_mode`（`"live"` / `"off"`）控制，关闭或原生静态壁纸场景均走 `DCompWallpaperLayer` GPU 纹理路径 |
| `osd-window.cpp` | `osdWindow.js`, `workspaceSwitcherPopup.js` | 统一置顶透明胶囊 OSD 窗口（`#winomeOsdWindow` + 禁用 Win11 DWM 边框/圆角 + `WS_EX_TRANSPARENT` 鼠标穿透）：合并工作区切换指示器（启动或退出概览后首次切工作区即生效）与纯状态驱动 GNOME 媒体 OSD（音量/静音、WMI/DDC-CI 亮度含 0%/100% 边界反馈，并与 `Win+PgDn` 工作区切换隔离防误触） |

### 关键实现细节

- **统一三态开合、离线程壁纸管线与零卡顿刷新**：`ControlsState` 驱动 `HIDDEN ↔ WINDOW_PICKER ↔ APP_GRID` 在 `250ms` 帧时钟动画内无缝互转或中途打断（打开概览时提前调用 `app_grid_prewarm()` 预建/预解码当前页图标，并在动画期间临时提升 GTK 合成线程优先级、延后非点击 `WM_ACTIVATE` 重绘与后台钩子干扰）；壁纸刷新线程以 `THREAD_PRIORITY_BELOW_NORMAL` 在后台完成缩放解码与 `CAIRO_FORMAT_RGB24` 表面转换，动画期间延后探测与纹理上传，主线程 `< 0.05ms` 零拷贝接管并按单调批次序号 `seq` 丢弃旧批次；Windows `AutoColorization=1` 触发的 `on_theme_changed` 仅在概览处于动画/滑动/拖拽/触控交互期间避让（`overview_is_busy_for_theme_sync()`），概览作为主页静置时实时同步强调色并联动刷新工作区缩略图，同时 `window_theming_sync_all()` 迁至低优先级后台线程，确保幻灯片轮换与换色期间 60fps 不掉帧。关闭后保留控件几何并在闲置 `15s` 后自动执行 `app_icon_cache_trim(512)` 与 `app_grid_clip_trim_idle_cache(..., 4MB)` 收敛非热点纹理与网格缓存。
- **最小化窗口**：使用 `GetWindowPlacement().rcNormalPosition` 作为原矩形并按恢复矩形归属显示器，避免 `GetWindowRect` 返回离屏坐标；开合动画从工作区角落展开并淡入；点击激活时先 `SW_RESTORE` 再 `SetForegroundWindow`。
- **排除自身窗口与默认黑名单**：枚举窗口时用 `is_our_process()` 过滤本进程所有窗口（面板、弹出窗、概览与 chrome 窗口），并在 `config.json` 开启 `overview_window_blacklist`（默认 `true`，可在 `Settings -> Behavior` 关闭）时通过 `src/host-utils.{h,cpp}` 提供的 `is_overview_default_blacklisted_hwnd()` / `is_overview_default_blacklisted_window_info()` 在 `overview-window-enum.cpp`、`overview-dash.cpp` 与 `app-index.cpp` 统一过滤“Windows 输入体验”（`TextInputHost.exe` / `Windows.UI.Core.CoreWindow`）及 `explorer.exe` 下空白无名幽灵窗（被 cloak 或非 `CabinetWClass`/`ExploreWClass`/`#32770`）。
- **悬停 chrome 与单窗 GPU 浮层**：因为 DWM 缩略图合成在窗口自绘内容之上，交互式关闭按钮（32px）保留在轻量透明顶层窗 `g_chrome_window`（`src/overview-chrome.cpp`），而悬停应用图标（64px）、标题胶囊、Dash 标签与拖入角标已合并进单个零 SwapChain 点击穿透 GPU 浮层 `DCompOverviewChromeHost`（`g_l5_chrome`），指针离开 `750ms` 后淡出；关闭按钮发送 `WM_CLOSE` 并触发重排。
- **跨屏临时预览、四向甩动、统一动画驱动与全面屏触控（`src/anim-driver.h`、`src/swipe-tracker.h`）**：概览内支持 `Shift+滚轮` 或触摸屏双指 1:1 滑动按空间顺序夹紧预览其他显示器工作区（支持半空反向/续接抓取零重建卡顿、点击拉回或拖至「在原屏幕激活」），拖拽窗口支持四向甩动跨屏与动态远端工作区缩略图落点，Dash 右键支持「将窗口移至当前屏幕」；触控由 Raw HID 单一主管道驱动 `SwipeTrackerEngine` → `VBlankSwipeSmoother` → `RetargetableSpring`（速度继承临界阻尼弹簧），全面覆盖 3/4 指、双指、底边 1:1 开关概览/横扫切工作区、左上角向内斜滑打开概览与概览内左右边返回，并事件驱动抑制 Windows 原生边缘弹窗（同时在 `win-event-hook.cpp` 中通过 `allow_windows_snap_bar` 可选保留 Win11 顶部 Snap Layouts 拖动栏）；应用网格翻页采用 VBlank 驱动且触摸下支持图标上方直接单指横滑翻页、长按 280ms 拖拽排序（鼠标保持按下即拖）；全局 `AnimPolicy`（`animations_enabled` / `animation_speed_percent`）统一收口概览、顶栏、弹窗与网格时长及弹簧频率；退出概览切窗采用 5 级非阻塞前景激活与跨屏优先移交（`should_take_pending_activate_on_hide` + `SW_HIDE` 后校验）根治偶发切窗回退。
- **工作区切换动画与事件同步**（`switch_workspace_animated`）：概览内切换桌面时，旧桌面缩略图移入离场组，与新桌面同步横向滑动（`250ms EASE_OUT_CUBIC`），背景盒随行平移，缩略图指示器连续插值滑动；活动空工作区在移空窗口时保留、切离后自然消失且保持目标工作区居中无闪回；概览、`shell-panel` 与 `osd-window` 统一订阅 `vd::add_change_listener()`，不再各自维持定时器轮询。

---

## 5. 多屏工作区引擎与虚拟桌面 COM（`src/workspace-manager.cpp`、`src/virtual-desktop.cpp`）

<!-- excerpt:start -->
提供三种可随时热切换的多显示器工作区模式：**每屏独立**（各屏互不干扰）、**仅主屏**（在副屏选择时可动态设为当前活动主屏，并可选同步 Windows 系统主屏）以及**全局同步**；无论选择哪种模式，每块屏幕展开概览时底部都提供完整 Dash。
<!-- excerpt:end -->

在底层虚拟桌面 COM 之上新增 `src/workspace-manager.{h,cpp}`，提供三档可热切换的多显示器工作区模式（`config.json` `multi_monitor_workspace_mode`）：
- **`independent`（默认，WINOME 内置每屏独立工作区引擎）**：将 Windows 原生桌面 0 作为全局常驻 Live Stage，原生桌面 1 作为停泊桌面（Parking Desktop），**支持多屏及单屏**（单屏配置为 Windows 幻灯片壁纸 `BackgroundType == 2` 时亦自动升格为 `independent`，永不调用会触发 Win11 幻灯片回退固定壁纸的 `SwitchDesktop`）。窗口切换通过单线程串行 FIFO 队列 `enqueue_batch_moves_async()` 异步调用 `vd::move_windows_batch()`（主线程零等待阻塞），并在 `IndependentWorkspaceModel` 中维护 `800ms` DWM cloak 宽限期与 `is_foreground` 门控防止快速连续切换导致窗口错配；支持外部点击/通知激活停泊窗口自动跟随、跨屏窗口迁移及退出/崩溃自愈时全量还原所有停泊窗口；
- **`primary_only`（GNOME 默认）**：工作区仅作用于当前 Shell 主屏，自动跨桌面固定其余屏幕窗口并在切回或退出时解除固定；当在副屏选中该模式时，动态将该副屏认定为新的 Shell 主屏（并支持通过 `sync_windows_primary_display` 可选同步 Windows 系统主显示器）；
- **`span`（全局同步）**：所有显示器以零延迟锁步跟随 Windows 原生虚拟桌面同步切换，且全部显示器在概览中均保留完整 Dash 与流畅的工作区滑动动画。

底层虚拟桌面模块移植并扩展自 [VirtualDesktopAccessor-rust](https://github.com/Ciantic/VirtualDesktopAccessor)（MIT），覆盖 Windows 10 与 Windows 11 22621 / 24H2+：

- **接口获取**：`CoIncrementMTAUsage` → `CLSID_ImmersiveShell` → `QueryService` 获取 `IVirtualDesktopManagerInternal`（枚举/切换/移动/增删）与 `IVirtualDesktopManager`（窗口归属）。
- **多版本 ABI 槽位表（`VtableProfile`）**：通过 `ntdll!RtlGetVersion` 读取 OS Build 号并由 `vtable_slots_for_build()` 动态绑定 Win10（17763+）、Win11 `22000`、`22621..25999` 与 `26100+`（24H2）的方法槽位与 IID，并在 `Span` 模式切桌面后附加 `SlideshowGuard` 检测回退；提供 `move_window_to_desktop()`、`move_windows_batch()`、`create_desktop()`、`remove_desktop()` 与 `unpin_window()`。
- **调用顺序、稳定保护、纯软回退与集中式观察者**：枚举优先于 `GetCurrentDesktop`；全部 COM 调用经裸函数指针（防 GCC LTO 去虚拟化）并在专用工作线程（`std::shared_ptr<Job>` 防超时竞态销毁）带 `8s` 超时顺序执行；当 Windows 虚拟桌面 COM 不可用或触发 `SubsystemId::VirtualDesktop` 熔断器时，不再降级为单桌面，而是无缝回退至 **Pure WINOME 软件多工作区引擎**（独立维护多工作区窗口隐藏/展示/停泊状态）；内置单一共享 `EVENT_SYSTEM_DESKTOPSWITCH` + 热键提示 + `15s` 安全校对器广播变更给订阅者。
- **跨桌面固定（`pin_window`）**：通过 `IVirtualDesktopPinnedApps`（IID `4CE81583`）与 `IApplicationViewCollection`（IID `1841C6D7`）将壳层全部窗口固定到所有桌面。

---

## 6. Windows 原生数据源与系统集成

| 模块 | 实现机制 | 备注与降级策略 |
|------|----------|----------------|
| **Wi-Fi**（`src/wifi-networks.cpp`） | 运行时加载 `wlanapi.dll`，进程常驻 `WlanOpenHandle` 并注册 `WlanRegisterNotification` 事件通知；快速设置抽屉打开期间由事件监听 + 4s 后台扫描异步实时刷新 | 无网卡或缺失 `wlanapi.dll` 时触发状态报告并安静降级；支持异步扫描、BSSID 信号合并、已存 Profile 与内嵌密码输入生成 WLAN XML 连接、断开网络 |
| **电源模式**（`src/power-modes.cpp`） | 动态加载 `powrprof.dll` 的 Windows 10/11 Power Overlay Schemes（`PowerGetEffectiveOverlayScheme` / `PowerGetActualOverlayScheme` / `PowerSetActiveOverlayScheme`）实现节能 / 均衡 / 性能三档与系统设置双向同步 | 若当前为旧版非平衡基础计划则自动切回平衡计划使覆盖方案生效；不支持 Overlay 的旧系统自动回退传统 `PowerEnumerate`/`PowerSetActiveScheme` |
| **系统状态、明暗主题与会话弹窗**（`src/system-status.cpp`、`src/end-session-dialog.cpp`） | 电量 `GetSystemPowerStatus`、音量 WASAPI `IAudioEndpointVolumeCallback`（事件驱动与静音切换）、屏幕亮度 WMI (`ROOT\WMI`) + `dxva2.dll` DDC/CI、细粒度独立 `AppsUseLightTheme` / `SystemUsesLightTheme` 注册表读写（绝不创建或覆盖 Windows `.theme` 与幻灯片壁纸）、蓝牙抽屉 3s 已配对状态异步刷新（无主动 Inquiry 扫描）、电源操作自动申请 `SE_SHUTDOWN_NAME` | 外接显示器/台式机无物理亮度调节能力时动态隐藏亮度滑块行；Restart / Power Off / Log Out 在 `end_session_confirm` 开启时先显示 GNOME `.modal-dialog` 60 秒确认弹窗 |
| **WinRT 与通知中心**（`src/winrt-bridge.cpp`、`src/notifications.cpp`、`src/calendar.cpp`） | 异步桥接 Windows Radio（蓝牙开关/已配对列表）、SMTC 媒体控制与 `UserNotificationListener`（`std::shared_ptr<State>` 防超时 UAF、`winrt_acquire_com_getter_safe()` 补偿 Win11 `wpnapps.dll!NotificationVisual::get_Bindings` 漏 `AddRef`、只读 `wpndatabase.db` SQLite 回退与 XML 元数据补全、Win11 逐 ID `RemoveNotification` 联动清除），并支持点击通知卡片/横幅/操作按钮通过协议 URI、`IApplicationActivationManager` 深链、Win32 窗口唤醒或 `AppIndex` 打开对应应用 | 在顶栏弹出双栏 DateMenu（SMTC 媒体卡片 + 可点击通知列表/操作按钮/勿扰开关 + 日历）并在非勿扰/非全屏下显示顶部通知横幅 |
| **系统托盘、AppBar 预留与后台应用**（`src/tray-host.cpp`、`src/appbar-worker.cpp`、`src/systray.cpp`、`src/background-apps.cpp`、`src/native-taskbar.cpp`） | 混合自建零注入 `Shell_TrayWnd`（`tray-host.cpp`，63-bit ID 隔离、`cb=0` 回退、`.tray-attention` 语义着色与 2s 防抖顶栏 Explorer 离线提示）+ Explorer UIA/经典 `ToolbarWindow32` 回退融合；独立后台线程 `appbar-worker.cpp` 托管 `ABM_NEW`/`ABM_QUERYPOS`/`ABM_SETPOS`/`ABM_REMOVE`，漂移修复仅写 `SPI_SETWORKAREA` 与按 `HMONITOR` 限流定向通知；原生任务栏隐藏采用 `0×0` `SetWindowRgn` + `ShowWindowAsync(SW_HIDE)`，恢复时先解裁切/解隐藏再执行 `ABM_SETSTATE`；支持固定托盘图标到顶栏（`pinned_tray_icons`）及按进程数聚合、渐进升级强杀进程树的后台应用管理 | 受 `tray_location`（`"panel"` 或 `"quick_settings"`）控制；按 `TraySurface` 直达激活，`inspect.tray` 为非阻塞瞬时快照 |
| **多屏、触控手势、外观统一、配置与独立设置中心**（`src/monitor-manager.cpp`、`src/touchpad-gestures.cpp`、`src/window-theming.cpp`、`src/config.cpp`、`i18n/`、`settings/`） | `EnumDisplayMonitors` 与按屏实时 DPI 物理高度管理多屏面板与工作区；Raw Input 精准触控板三指手势（`touchpad-gestures.cpp`，动态加载 `hid.dll`）、全局桌面/概览 Raw HID 触摸屏多指与底边/左上角斜滑手势（`touch_gestures_enabled`），以及供主壳与独立设置共用的统一触摸兼容引擎（`src/shell-touch-compat.{h,cpp}`：Win32 笔势/长按直通、1D 滑块拖拽、日历滑切月份、通知卡片/横幅侧滑清除与滚动防误触）；`window-theming` 通过 `SetWinEventHook` 零注入应用 DWM 暗色标题栏/圆角；`%LOCALAPPDATA%\WINOME\config.json` 热重载；独立 Medium-IL 原生 GNOME 设置应用 `winome-settings.exe`（GTK4 + `libadwaita 1.10`，16 个原生面板，控制中心经 `CreateProcessWithTokenW` 无 SmartScreen 弹窗拉起并支持单实例前置） | 支持单/全屏顶栏、热角与 Win 键策略、游戏静默模式（`game_quiet_mode`）、主题化 `Win+X`、TSF 顶栏输入法指示器、应用未读角标、子进程降权启动（`deelevate_launched_apps`）、自动时间同步开关（默认关闭）、扩展与 DEV 模块管理、一键导出排障压缩包与桌面重启自恢复 |

---

## 7. 性能与权限基线

### 性能优化措施

- **动画走帧时钟与按刷新率自适应帧预算**：概览开合、悬停 chrome、菜单开合均使用 `gtk_widget_add_tick_callback`（对齐显示器 vblank），`overview.cpp` 为每个显示器视图维护独立的 `FrameTimeTracker`（按 `QueryDisplayConfig` / `EnumDisplaySettingsExW` 查询的当前屏幕刷新率动态标定 `drop_threshold_ms`，覆盖 60–360Hz 与混刷多屏），统计平均/P95/最大帧耗时、掉帧计数、`tick_max`、`dwm_max` 与 `panel_draws`；外部静置唤醒率可通过 `tools/bench-idle-wakeups.ps1` + `winome-idle-wakeup.wprp` 量化；概览动画期间节流顶栏进度的跨 GL 窗口推送，避免双 Win32 OpenGL Surface 串行 VSync 将帧率腰斩至 30fps。
- **按屏 Z-order 全屏扫描、既有最大化窗口定向重排、MPO 静默守护与事件化自愈**：`fullscreen-watcher` 改用自顶向下可见窗口 Z-order 按显示器扫描（`detect_fullscreen_monitors()` / `resolve_monitor_fullscreen_from_zorder()`）替代原仅查焦点窗口方案，彻底解决未聚焦全屏窗口、先于 WINOME 启动的全屏窗口及关闭 Overview/弹窗后被顶栏遮挡的问题（启动与副屏注册采用 `immediate_hide` 零闪屏隐藏，且放宽非焦点 `LOCATIONCHANGE`/`UNCLOAKED` 快速通道）；顶栏初始化使用 `SWP_NOACTIVATE | WS_EX_NOACTIVATE` 并先于 `SPI_SETWORKAREA` 检测全屏，应用工作区后仅对非全屏屏上既有标准最大化窗口（`IsZoomed && has_standard_maximized_frame_style`）按 DWM 扩展边框定向发送 `SendNotifyMessageW(WM_SETTINGCHANGE, SPI_SETWORKAREA)` + `SWP_ASYNCWINDOWPOS` 自动贴合新工作区（零 `HWND_BROADCAST`、`Shell_TrayWnd` 无乒乓）；同时在概览关闭 250ms 动画全程通过 `overview_is_visible()` / `overview_blocks_workarea_or_restack()` 封锁 `SPI_SETWORKAREA` 与 `overview_restack()` 抢跑，在 `finish_hide()` 激活全屏目标窗前先经 `prehide_panel_for_fullscreen_target()` 零延迟预隐藏顶栏并执行 `evaluate_fullscreen_state_immediate()`；当后台存在未最小化的非装饰全屏 DirectX/Vulkan 窗口（如双显卡 Optimus 后台游戏）时，`WorkareaAssertGuard` 暂缓被动 `SPI_SETWORKAREA` 回写（`DeferBackgroundFullscreen`），空闲态不与通知 Toast/HUD 等 `WS_EX_NOACTIVATE`/`WS_EX_TOOLWINDOW`/`WS_EX_TRANSPARENT` 浮层争抢 Z-order，避免诱发核显 DWM MPO 平面失步闪黑；`maintenance_tick`（`10s`）与 `MOVESIZEEND` 均先评判全屏再重断言工作区，重断言前校验 `popover > panel > chrome > overview` 链完整即跳过 `SetWindowPos`。
- **并行预热启动、跨进程隔离字体库（`libwinome-fonts`）与空闲纹理收缩**：三域 Worker 与 `app-index-cache.json` 磁盘快照在 GTK4 初始化前并行就绪，热缓存启动总耗时压至 `< 1s`（`startup total ≈ 961ms`，首屏概览等待 `0ms`）；隔离 Fontconfig 方案已抽离为独立静态库 `fonts/libwinome-fonts`（`winome_fonts_dep`，默认采用 **`font_profile = "system"`** Windows 原生排版：`Microsoft YaHei UI` + `Segoe UI` + 10 个精选 CJK/Symbol/Emoji/Consolas 回退、零内置字体磁盘释放；并在设置 → 外观中提供可选 **`font_profile = "adwaita"`** 官方 GNOME 48+ `Adwaita Sans` 51.0 可变字体，通过独立 `winome-fonts` GResource 跨进程原子释放并支持 `set_font_profile()` 免重启实时切换；`src/fonts.cpp` 仅保留壳层配置监听与遥测适配），在 ASCII 用户名下使用 `%LOCALAPPDATA%\WINOME\{fonts,fontconfig-cache}`，在禁用 8.3 短路径的非 ASCII/中文用户名下自动回退至 `C:\Users\Public\.winome-cache`（`INTERACTIVE:(OI)(CI)(M)`，供提权宿主与普通权限阶段三/四伴侣进程安全共享）；概览关闭闲置 `15s` 后执行 `app_icon_cache_trim(512)`（按 `128`/`256` 规范分桶并带防预连污染负缓存）并按 4MB 上限裁剪 `WinomeAppGridClip` 闲置缓存与释放实时壁纸引用。
- **开发者模式自动化测试与通用调试操作通道（`winome-ctl test` / `winome-ctl dev` / Looking Glass）**：当 `developer_mode` 开启时，`\\.\pipe\WINOME_Shell_IPC` 与 Looking Glass 同时提供：
  - **自动化测试接口（`test.*`）**：`test.trigger`（单次触发单次返回）、`test.run`（连续/预设步骤聚合返回，内置 `slow-double-win` 与 `overview-bench`）及 `test.begin`/`test.end`（跨命令追踪会话），自动汇总时间轴日志、内存增量与 `[perf] overview anim` 帧率统计；
  - **通用调试操作通道（`dev.*`，[dev-channel.cpp](../src/dev-channel.cpp) / [dev-channel.md](dev-channel.md)）**：`dev.help` / `dev.op` / `dev.batch` 覆盖 OS 级任意键鼠与文本注入（`key.*`、`type`、`mouse.*`）、Win32 窗口直控（`win.*`）、GTK4 实时窗口/渲染器/Win32 与 DWM 可见性及 `measure` 尺寸树（`gtk.windows`、`gtk.tree`）、命中节点查询（`gtk.node_at`）、非破坏性重绘（`gtk.redraw`）、有状态 CSS 注入（`gtk.css action=replace|append|list|clear`）、属性读写与鼠标回退点击（`gtk.prop`、`gtk.click fallback=mouse`）、WINOME 全子系统直调（`shell.*`，含完整 `inspect.panel` 与 `status` 进程/看门狗 PID 遥测）及性能/日志快照（`perf.snapshot`、`log.*`）；`winome-ctl` 区分 `not_running`、`ipc_access_denied` 与管道超时并附带 Win32 错误码（`gle`）。
- **DXGI DComp 合成渲染与产物基线**：
  - 所有 Shell 窗口默认启用双分支 DirectComposition 环境变量：`GDK_WIN32_FORCE_DCOMP=1`（GTK <= 4.22）+ `GDK_DEBUG=dcomp`（GTK >= 4.24，由 `merge_gdk_debug_dcomp()` 自动合并，尊重显式关闭）+ `GSK_RENDERER=cairo` + `GSK_DEBUG=full-redraw`（由 `merge_gsk_debug_full_redraw()` 识别任一 DComp 开关后合并，规避 `ResizeBuffers` 后局部脏矩形触发 `DXGI_ERROR_INVALID_CALL` 冻结），`GskCairoRenderer` 通过 `DXGI_ALPHA_MODE_PREMULTIPLIED` 合成交换链呈现逐像素透明圆角且无 `GdkWin32GL` 副窗，`overview.cpp` 后台预建 `CAIRO_FORMAT_RGB24` 壁纸表面，`[gpu]` 启动日志同步输出全部环境变量与真实渲染后端；
  - **测试构建（`test` / `debugoptimized`）**：`winome.exe` 约 `85MB`（含完整 DWARF 调试符号）；
  - **生产构建（`release` + LTO + NDEBUG）**：`winome.exe` 约 `6.2MB`（全量便携包目录约 `71MB`，zip 约 `25–26MB`，含 `winome-worker.exe`、`winome-settings.exe`、`winome-ctl.exe` 与示例插件）。

### 权限要求

- 隐藏原生任务栏、操作 Explorer 窗口及完整使用虚拟桌面 COM 服务需要以**管理员权限**运行 `winome.exe`。
- 未提权运行时，若 Explorer RPC 死锁，VD 模块将在 8s 超时后自动禁用并回退单工作区，保证 UI 不崩溃、不冻结。
