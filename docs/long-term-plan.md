# WINOME 长期规划概览

> 本文为四阶段长期演进总览，串联 **Shell 桌面层（阶段一）→ 性能优化（阶段二）→ 文件管理器（阶段三）→ 系统设置中心（阶段四）** 的目标边界、现有文档索引与关键技术/开源后端选型。

---

## 总体路线图

<!-- excerpt:start -->
WINOME 按四个阶段推进：**阶段一**（GNOME Shell 桌面外壳、共享后台服务与沙盒插件生态）与**阶段二**（三域隔离、事件驱动与性能优化基线）主体已完成；**阶段四**（独立进程 Medium-IL 原生 GNOME 设置中心 `winome-settings.exe`，16 个原生面板与扩展管理器）已提前并入并率先落地；**阶段三**（独立 GNOME 文件管理器）已完成调研归档，将在下一阶段推进。
<!-- excerpt:end -->

```mermaid
flowchart LR
    P1["第一阶段：GNOME Shell 复刻\n(winome.exe, C++17 + GTK4)"] --> P2["第二阶段：性能优化\n(事件驱动/渲染/内存与后台轻量化)"]
    P2 --> P3["第三阶段：GNOME 文件管理器\n(独立进程, GTK4 + libadwaita)"]
    P2 --> P4["第四阶段：GNOME 设置中心\n(独立进程/模块化, GTK4 + libadwaita)"]
    P2 -.->|"共享轻量 Win32/WinRT 能力\n与 WH_KEYBOARD_LL 热键/IPC"| P3
    P2 -.->|"复用已优化的网络/电源/音频/显示/蓝牙后端\n并接入开源 Windows 后端"| P4
```

| 阶段 | 核心定位 | UI 真源（`upstream/`） | 底层依赖策略 | 进程与许可证边界 |
|---|---|---|---|---|
| **第一阶段** | 复刻 GNOME Shell 外观并嫁接 Windows 原生桌面能力 | `gnome-shell/`、`Cantarell/` | 原生 Win32 + WinRT 桥接，零注入 | `winome.exe` + `winome-worker.exe`（`GPL-2.0-only`） |
| **第二阶段** | 多域进程外隔离、消除轮询与启动/渲染冗余，建立多进程复用性能基线 | 性能与渲染基线对照 [architecture.md](architecture.md) | 零 GTK 三域 Worker + 纯事件驱动、隔离 fontmap、离线壁纸转换与 LTO | 沿用并巩固 `winome.exe` + `winome-worker.exe`（`GPL-2.0-only`） |
| **第三阶段** | 移植 GNOME Files 体验并彻底避开 Explorer/Shell 卡顿链 | `nautilus/` | `NtQueryDirectoryFile` + 异步 `ReadDirectoryChangesW` + `xdgmime` + Go VFS 借鉴 | 建议独立进程 + IPC（可选 `GPL-3.0-or-later`） |
| **第四阶段** | 独立进程原生 GNOME 设置中心（已落地 16 个原生面板，持续深化） | `gnome-control-center/`（`51.beta`） | 复用 `libwinome-service-client` + `WINOME_Shell_IPC` + 原生 Win32/COM | 独立 Medium-IL `winome-settings.exe`（GTK4 + `libadwaita 1.10`，`GPL-2.0-only` 洁净室实现） |

---

## 第一阶段：复刻 GNOME 外观与功能嫁接（Shell 层）

第一阶段核心功能骨架已按既有规划落地，详细实现与约束见现有文档：
- **项目现状与模块清单**：[README.md](../README.md)
- **P0–P5 里程碑记录**：[roadmap.md](roadmap.md)
- **系统架构与原生数据源**：[architecture.md](architecture.md)（`wlanapi.dll`、`PowrProf`、WASAPI、WMI/DDC-CI `dxva2.dll`、`winrt-bridge.cpp`、多版本 Win11 虚拟桌面 COM）
- **视觉还原与 CSS 管线**：[theme-and-ui.md](theme-and-ui.md)（`StEngine`、`gnome-shell-dark.css` + `st-compat` + `convert-st-css.py`、`BoxPointer`、动画缓动）
- **Windows/GTK4 工程硬约束**：[pitfalls.md](pitfalls.md)

**已补齐的延伸能力（v0.3 – 当前）**：
- **会话确认与外观统一**：60 秒倒计时会话确认弹窗（[end-session-dialog.cpp](../src/end-session-dialog.cpp)）与零注入 DWM 第三方窗口暗色标题栏/圆角/可选强调色边框（[window-theming.cpp](../src/window-theming.cpp)）均已落地；
- **日常交互与设备控制**：零注入 `Win+←/→/↑/↓` 原生贴靠透传与 Win11 Snap Assist 放行（[overview-trigger.cpp](../src/overview-trigger.cpp)、[win-event-hook.cpp](../src/win-event-hook.cpp)）；对齐 GNOME Shell 40+ 的默认启动进入概览（`start_in_overview` + `--no-overview`）、按屏 Z-order 全屏自动隐藏与游戏静默模式（`game_quiet_mode`）、既有最大化窗口定向无感重排与退出残留顶栏工作区自检清除；快捷面板内置音频输出切换、已配对蓝牙一键直连/断开、Wi-Fi WPA3/BSS 详情、顶栏输入法切换器、主题化 `Win+X` 菜单、Jump List 快捷任务、应用未读角标、PWA 识别、托盘图标固定与隐藏态 `Shell_TrayWnd` 零闪现右键菜单；`Alt+F2` 运行弹窗支持静默目标预检内联报错与 `Ctrl+Enter` 终端置顶；启动第三方应用默认降权至 Medium IL（`deelevate_launched_apps`）；虚拟桌面 COM 熔断时自动回退至 Pure WINOME 软件多工作区引擎；精准触控板与触摸屏 1:1 连续跟手过渡手势（`SwipeTrackerEngine` / `VBlankSwipeSmoother` / `RetargetableSpring` + 事件驱动原生边缘弹窗抑制）与全壳共用触摸兼容引擎（[shell-touch-compat.h](../src/shell-touch-compat.h)：Win32 笔势/长按直通、滑块 1D 触控拖拽、日历左右滑切月份、通知卡片/横幅侧滑清除与滚动防误触）均已全量落地；
- **沙盒化插件生态、通用扩展槽位与解耦 DEV 模块**：基于 Medium-IL 子进程 + Win32 Job Object（含内核级 `IsProcessInJob` IPC 围栏）+ stdio JSON 的插件宿主机（[plugin-host.cpp](../src/plugin-host.cpp)、[dev-modules.cpp](../src/dev-modules.cpp)）统一管理 `%LOCALAPPDATA%\WINOME\plugins\` 下的插件与磁盘 DEV 模块，提供声明式 GNOME/Adwaita 组件库与全壳通用扩展槽位（顶栏、控制中心头/网格/底、日历、概览搜索、右键菜单、扩展偏好设置页）、13 类标准只读宿主事件总线及按扩展独立授权的 DEV Broker / 命名样式层；
- **后端域隔离与跨进程复用**：原 `src/` 中的系统/资源管理器/媒体原生后端已迁入零 GTK 三域 `winome-worker.exe`；`winome-worker.exe` 已支持**宿主托管共享**（`--service-pipe \\.\pipe\WINOME_Service_<domain>`，支持多客户端并发 RPC、事件 Pub/Sub 扇出与越权操作隔离）与**独立 `--serve` 模式**（脱离 `--parent-pid` 独立运行、单实例互斥与空闲自动退出），并导出零 GTK 静态客户端库 `libwinome-service-client`（[worker-service-client.h](../src/worker-service-client.h)）及 `winome-ctl service` 直连子命令，已由第四阶段 `winome-settings.exe` 实战复用。

**第一阶段剩余重点（细节打磨与边界补完）**：
1. **视觉与交互打磨**：持续对照 `upstream/gnome-shell/` 收敛 TopBar、Quick Settings、DateMenu/SMTC 与 Activities Overview 的细节一致性与多屏边缘体验。
2. **外围边缘能力补全**：围绕多屏全屏鼠标限位（`ClipCursor`）、可选第三方应用触控伴侣等低耦合长尾项按需推进。

---

## 第二阶段：性能优化（Shell 加固与轻量化）

> 在把文件管理器与设置中心接入桌面生态前，先完成性能优化与资源瘦身，避免多组件上线后放大空闲功耗、启动延迟或内存占用。

**已完成基线（v0.3.1 – v0.4.6 已落地）**（详见 [architecture.md](architecture.md) 第 7 节）：
- **零 GTK 三域进程外 Worker 隔离（v0.4.0）**：`system` / `explorer` / `media` 三域迁出至 `winome-worker.exe`，配备 96MB Job Object、2s 心跳自愈、共享内存双缓冲与 Plan 2B DLL 导入防火墙；
- **事件驱动、并行秒启与渲染收口**：热角（`WH_MOUSE_LL`）、全屏/工作区（按屏 Z-order 扫描 + `EVENT_SYSTEM_MINIMIZEEND` + `SPI_SETWORKAREA`）、虚拟桌面观察者与壁纸/主题注册表监听均已事件化；三域 Worker 提前至 `gtk_init` 前并行拉起（VD 0ms 探测 + `media-worker` 磁盘缓存 `app-index-cache.json` 秒推 + 有界启动就绪门控与 Dash/AppGrid 联动预热），将热缓存启动总耗时压至 `< 1s`（实测 `~961ms`，首帧即齐备双工作区与程序坞/应用网格图标）；默认采用双分支 DirectComposition（`GDK_WIN32_FORCE_DCOMP=1` + `GDK_DEBUG=dcomp`）+ `GSK_RENDERER=cairo` + `GSK_DEBUG=full-redraw` 达成 GTK 4.22 / 4.24+ 60fps 无黑框合成，`gtk_init` 前预装隔离 Fontconfig 与精选 CJK/Emoji 回退链（持久化缓存至 `%LOCALAPPDATA%\WINOME\fontconfig-cache`），后台低优线程预建 `CAIRO_FORMAT_RGB24` 壁纸表面并在概览动画期间延迟主题 CSS/重绘；
- **双向 IPC、遥测熔断与测试基线**：`\\.\pipe\WINOME_Shell_IPC`（User-SID + Medium-IL DACL）+ `winome-ctl` + 进程内冷启动分阶段计时/按显示器刷新率自适应标定的帧耗时（[perf-metrics.h](../src/perf-metrics.h)、支持 60–360Hz 与混刷多屏独立跟踪）/内存与句柄采样 + 外部 ETW/WPR 空闲唤醒率基准脚本（[winome-idle-wakeup.wprp](../tools/winome-idle-wakeup.wprp)、[bench-idle-wakeups.ps1](../tools/bench-idle-wakeups.ps1)）+ `SubsystemId` 熔断健康度 + `winome-tests` 自动化回归均已就绪。

**第二阶段剩余收口方向**：
1. **高刷真机实测与 PGO 调优**：接入 120Hz+ 高刷多屏后基于既有自适应帧预算与 ETW/WPR 脚本补充真机压测，并评估 LTO + PGO 与按需延迟加载，确保后续接入第三、四阶段独立进程时不重复复制系统监听与缓存。
2. **跨版本长跑回归自动化**：扩充 `winome-ctl test` / CI 多 Build 自动化冒烟与长跑内存/句柄泄漏基线。

---

## 第三阶段：移植 GNOME 文件管理器（Files / Nautilus）

完整技术调研、本机 MSYS2 UCRT64 依赖核查及已拉取参考仓库索引见专项文档：[file-manager-research.md](file-manager-research.md)。

**核心规划**：
1. **UI 与交互复刻**：复用已在 `winome-settings.exe` 中接入的 UCRT64 `libadwaita 1.10`，参考 [upstream/nautilus/](../upstream/nautilus/)（`GPL-3.0-or-later`）的 `GtkGridView`、`GtkColumnView`、路径栏与进度弹窗设计（仅参考 UI 结构与交互逻辑，不照搬 Linux GVfs/D-Bus）。
2. **绕开 Shell 卡顿路径的架构（推荐路线 B）**：
   - 目录枚举直走 `ntdll!NtQueryDirectoryFile` / `FindFirstFileExW(FindExInfoBasic)`，监控走异步 `OVERLAPPED`/`IOCP` 驱动 `ReadDirectoryChangesW`；
   - 大批量传输采用“目录骨架预创建 + 多线程 `CopyFile2`”；仅回收站移入与 UAC 提权写操作按需异步单批触发 `IFileOperation`（或按 `$Recycle.Bin` 二进制 `$I`/`$R` 规范自写）；
   - MIME 与缩略图优先使用 `xdgmime` + 多核限流异步管线，右键主菜单 100% 自绘（第三方扩展按需后台子进程懒加载），严格处理 Junction 环路、OneDrive 云占位符（防触发 Hydration）与 `AppExecLink`。
3. **吸收 Go 家庭存储与 VFS 优秀实践**：参考本地 `upstream/` 已拉取仓库中的 `rclone`（长路径 `\\?\` 与文件锁定退避）、`filebrowser-quantum`（搜索抢占取消与内存/信号量双控缩略图）、`OpenList`（可插拔 VFS 接口与全链路取消）、`libsmb2`/`go-smb2`（非微软 SMB2/3 客户端）、`lf`（监控防抖）。
4. **桌面联动**：复用 [src/overview-trigger.cpp](../src/overview-trigger.cpp) 的 `WH_KEYBOARD_LL` 钩子接管 `Win+E` 唤醒新文件管理器，避免粗暴篡改注册表 `Folder\shell\open` 导致 `explorer.exe` 递归异常。
5. **轻量预览与伴侣视图闭环（长期配套）**：复用 UCRT64 已有文档/媒体库（`poppler`、`ffmpeg`、`libheif`、`libavif`、`libarchive`），顺势承接**空格快速预览（Sushi 语义）**及轻量看图/PDF/归档查看器，避免在高速文件浏览中一双击就跳回卡顿的系统内置“照片”或 Edge。
6. **形态建议**：建议作为独立可执行文件（如 `winome-files.exe`）通过 Named Pipe / CLI 与 `winome.exe` 协同，便于自由选用 `GPL-3.0-or-later` 并与 `WINOME` 主体保持许可证隔离。

---

## 第四阶段：独立 GNOME 设置中心（`winome-settings.exe`）与开源后端矩阵

### 4.1 现状与已落地基础（v0.5.0-Beta – v0.5.1）
- **已落地独立应用 `winome-settings.exe`**（[settings/](../settings/)）：采用 **方案 A（`GPL-2.0-only` 洁净室重构）**，基于 **GTK4 + `libadwaita 1.10`**（`LGPL-2.1-or-later`）与 `AdwNavigationSplitView` + 响应式 `AdwBreakpoint` + 可搜索侧边栏构建，以普通用户权限（Medium IL）独立运行，复用 `libwinome-fonts`、`libwinome-i18n` 与 `libwinome-service-client` 并与 `WINOME_Shell_IPC` 双向实时同步（离线自动读写 `config.json`）；v0.5.1 已通过 Cairo + DComp、`<5ms` `WM_COPYDATA` 单实例快速路径、并行非阻塞初始化与 `FcConfigSetCurrent()` 共享字体表将冷启动优化至 ~400ms。
- **已交付 16 个原生面板**（`settings/panel-registry.cpp`）：`wifi`（Wi-Fi 与网络）、`bluetooth`（蓝牙）、`appearance`（外观与主题/字体/强调色）、`multitasking`（多任务与桌面）、`notifications`（通知）、`extensions`（扩展与 DEV 模块管理器，含文件夹/ZIP 导入、原生 `AdwPreferencesDialog` 扩展设置与实时日志查看器）、`display`（显示器）、`sound`（声音）、`power`（电源）、`keyboard`（键盘与快捷键）、`mouse`（鼠标与触控板）、`printers`（打印机）、`applications`（应用）、`privacy`（隐私与安全）、`universal-access`（辅助功能）、`system`（系统：含日期与时间、区域与语言、系统诊断、一键导出排障包与关于；`datetime` / `region` 作为面板路由别名自动跳转至 `system`）。
- **合规与质量门禁**：CI 与 `meson test` 内置 `settings-license-guard`（确保全部源码保持 `GPL-2.0-only`）、`settings-smoke`（`--self-test` 全量实例化全部面板校验）与 `winome-settings.exe` 禁用 DLL 隔离检查；`src/settings-window.cpp` 已收敛为统一路由器（优先以 `CreateProcessWithTokenW` 无 SmartScreen 弹窗拉起并激活单实例 `winome-settings.exe`）。
- **后续深化方向**：对照 [upstream/gnome-control-center/](../upstream/gnome-control-center/)（`51.beta`，`GPL-2.0-or-later`）持续丰富各硬件/系统面板的高级原位读写能力（如 CCD 多屏排列、Per-App 混音与蓝牙原生配对），其余受 Win11 强保护的高风险项优雅跳转 `ms-settings:*`。

### 4.2 开源 Windows 后端项目调研与映射矩阵

目前 Windows 开源生态中**没有单一 C/C++ 项目覆盖 GNOME 设置全部面板**，建议采用**“WINOME 原生模块优先复用 + 按面板对照/集成专用开源项目 + ReactOS/Seelen-UI 底层参考”**的三层策略：

| 目标 GNOME 面板 | 已有可用 / 开源后端项目 | 语言 | 开源协议 | 核心可复用/借鉴能力与接入方式 |
|---|---|---|---|---|
| **第一层：WINOME 现有后端（直接复用扩展）** | `src/` 现有模块（`monitor-manager.cpp`、`system-status.cpp`、`power-modes.cpp`、`wifi-networks.cpp`、`winrt-bridge.cpp`、`notifications.cpp`、`virtual-desktop.cpp`） | C++17 | `GPL-2.0-only` | 已实现 Wi-Fi、电源模式、WASAPI 主音量、WMI/DDC-CI 亮度、夜间模式、暗色主题、蓝牙开关/已配对设备、通知/免打扰、虚拟桌面与显示器拓扑基础，应作为首选原生后端 |
| **综合控制面板底层参照** | `reactos/reactos`（`dll/cpl/*`：`desk`、`main`、`mmsys`、`powercfg`、`timedate`、`sysdm`、`inetcpl`、`input`、`ncpa`） | C / C++ | `GPL-2.0-or-later` | 最贴近 WINOME 技术栈的**纯 C/C++ Win32 洁净室实现**，可直接对照其调用 `SetupAPI`、`PowrProf`、显示/时间/键盘/鼠标注册表与系统 API 的细节 |
| **综合系统壳参考（本地已有）** | [upstream/Seelen-UI/](../upstream/Seelen-UI/)（`src/background/windows_api/` 与 `src/background/modules/`） | Rust | `AGPL-3.0-or-later` | 覆盖显示器/亮度、媒体/音频策略（`audio_policy_config.rs`）、蓝牙/Wi-Fi、电源、专注助手、语言、字体等，用作 Win32/WinRT API 参考 |
| **综合轻量状态栏参考** | `amnweb/yasb` | Python | `MIT` | 轻量封装 Windows 音量/应用音频会话、蓝牙连接/电量、亮度、电源计划 API 的调用模式参考 |
| **显示与亮度（`display`）** | `MartinGC94/DisplayConfig`<br>`emoacht/Monitorian` / `xanderfrangos/twinkle-tray`<br>`terrymacdonald/DisplayMagician` | C#/PS<br>C#/JS<br>C# | `MIT`<br>`MIT`<br>`GPL-3.0` | `DisplayConfig` 演示 `SetDisplayConfig`/CCD 分辨率、刷新率、缩放与多屏拓扑；`Monitorian`/`twinkle-tray` 补齐外接显示器 DDC/CI 亮度；`DisplayMagician` 参考多屏 Profile 联动 |
| **外观与主题切换（`background`）** | `AutoDarkMode/Windows-Auto-Night-Mode` | C# | `GPL-3.0` | 明暗主题自动切换、壁纸与定时切换的 Windows 注册表/主题通知机制（作规则对照） |
| **声音（`sound`）** | `Belphemur/SoundSwitch`<br>`frgnca/AudioDeviceCmdlets`<br>`File-New-Project/EarTrumpet` | C#<br>C#/PS<br>C# | `GPL-3.0`<br>`MIT`<br>`MIT`*（含排除条款）* | 默认播放/录制端点切换、热插拔事件、Per-App 混音与 WASAPI 路由参考（注意 `EarTrumpet` 含特定法人排除条款，仅作机制理解或改用纯 MIT `AudioDeviceCmdlets`/Win32 `IPolicyConfig` 思路） |
| **蓝牙（`bluetooth`）** | `inthehand/32feet` | C# | `MIT` | 经典蓝牙、BLE 与 OBEX 在 Windows 下的配对、状态查询与协议细节参考，配合扩展 `winrt-bridge.cpp` |
| **色彩管理（`color`）** | `Maassoft/ColorControl`<br>`eoyilmaz/displaycal-py3`（+ `ArgyllCMS`） | C#<br>Python/C | `GPL-3.0`<br>`GPL-3.0-or-later` / `AGPL-3.0` | HDR/ICC 校色配置文件读写参考；若需真硬件校色可作为外部可选工具调用，不内置强 Copyleft 代码 |
| **键鼠 / 多屏 / 数位板（`keyboard` / `mouse` / `wacom`）** | `microsoft/PowerToys`<br>`mgth/LittleBigMouse`<br>`OpenTabletDriver/OpenTabletDriver` | C++/C#<br>C#/Rust<br>C# | `MIT`<br>`GPL-3.0`<br>`LGPL-3.0` | PowerToys Keyboard Manager 提供低级键盘钩子改键参考；`LittleBigMouse` 参考异构 DPI 跨屏鼠标坐标补偿；`OpenTabletDriver` 提供用户态 HID 数位板映射参考 |
| **应用 / 默认程序 / 隐私与网络（`applications` / `privacy` / `network`）** | `Devolutions/UniGetUI`<br>`Raphire/Win11Debloat` / `ChrisTitusTech/winutil`<br>`henrypp/simplewall` | C#<br>PowerShell<br>C | `MIT`<br>`MIT`<br>`GPL-3.0` | `UniGetUI` 提供 WinGet/Scoop/Chocolatey 应用枚举与更新调用；`Win11Debloat`/`winutil` 提供 Windows 隐私与系统开关注册表映射清单；`simplewall` 演示纯 C 调 Windows Filtering Platform (WFP) 规则管理 |

### 4.3 面板优先级与工程合规边界
1. **分批移植与裁剪建议**：
   - **已落地全部 16 个核心与系统面板**：`wifi`、`bluetooth`、`appearance`、`multitasking`、`notifications`、`extensions`、`display`、`sound`、`power`、`keyboard`、`mouse`、`printers`、`applications`、`privacy`、`universal-access`、`system`（聚合日期时间/区域语言/诊断/关于）；
   - **精简或重构面板**：`search` 改为配置 WINOME 本地检索索引；`online-accounts`、`wwan`、`wellbeing`、`sharing` 视桌面场景按需精简或跳转对应系统页；
   - **长期生态与自愈入口**：依托 `applications` 与 `UniGetUI`/WinGet 思路逐步外延轻量**软件管理/更新中心**与 **GNOME 风格系统监视器**（替代高频打开的任务管理器），并在设置内提供“系统冲突诊断与一键安全还原原生桌面”入口。
2. **协议与技术栈隔离原则**：
   - `meson.build` 当前为 `GPL-2.0-only`；`upstream/gnome-control-center` 为 `GPL-2.0-or-later`（兼容 `GPL-2.0-only` 或独立升为 `GPL-3.0-or-later`）。
   - 上表中 **C# / Python / `GPL-3.0` / `AGPL-3.0`** 项目均**不直接静态链接**进 GTK4 C++ 进程：`MIT` 与 `ReactOS`（`GPL-2.0-or-later`）可直接参考其 Win32 API 写法用 C++ 重写；`GPL-3.0` / `AGPL-3.0` 项目仅作黑盒机制研究，或以用户自行安装的外部 CLI 进程形式按需桥接。

---

## 五、前置关键决策与工程补齐项（落地方案前需先定清）

1. **多进程公共服务、权限分层与发行契约**：双向 Named Pipe IPC（`\\.\pipe\WINOME_Shell_IPC`，已含 `settings.open(page)`、`config.*`、`desktop.*` 与 `events.poll` 主题/`config.changed`/`plugins.changed`/`ui_slots.changed` 变更广播）、跨进程共享后台服务（`\\.\pipe\WINOME_Service_{system,explorer,media}` + 多客户端 Pub/Sub 事件扇出 + 独立 `--serve` 模式 + 零 GTK `libwinome-service-client` 客户端库）以及 [package.sh](../package.sh) 共用 `/ucrt64/bin` 与 `libadwaita-1-0.dll` 打包均已落地。**权限分层调研结论已定型**：
   - **桌面外壳本体（`winome.exe`）保持管理员权限（辅以 `--no-elevate` 降级模式与计划任务静默自启）**：受 Windows UIPI 限制，Medium IL 进程在焦点落到管理员窗口时会被截断 `WH_KEYBOARD_LL`/`WH_MOUSE_LL`（导致 `Win` 键、热角与菜单外点击失灵），且无法向高权限窗口发送 `WM_CLOSE`/`SetWindowPos`；而 `uiAccess="true"` 强依赖商业受信任签名与 `Program Files` 安装，不适用于开源便携 zip。
   - **阶段三/四伴侣进程（`winome-files.exe`、`winome-settings.exe`）与 `winome-ctl.exe` 统一采用普通权限 UI（Medium IL）+ 按需短生命周期 UAC Helper**：既保障浏览器/聊天软件/编辑器间的 OLE 跨软件文件拖拽不被 UIPI 拦截、杜绝双击打开文件继承管理员令牌的安全风险，又覆盖 95% 日常读写与 `S:(ML;;NW;;;ME)` 共享管道复用；仅在写入受保护系统目录或修改系统级策略/驱动时短暂拉起 UAC Helper（或 `IFileOperation` 确认）。
2. **跨进程字体复用与外部量化基准**：隔离字体与缓存方案已抽离为独立静态库 **`libwinome-fonts`**（[fonts/winome-fonts.h](../fonts/winome-fonts.h) / [fonts/winome-fonts.cpp](../fonts/winome-fonts.cpp) + 独立 `winome-fonts-resources` GResource，支持 `FontProfile::System`（默认 Windows 原生 `Microsoft YaHei UI` + `Segoe UI` + 10 个精选 CJK/Symbol/Emoji/Consolas，零内置字体释放）与 `FontProfile::Adwaita`（内置官方 GNOME 48+ `Adwaita Sans` 51.0 可变字体，SIL OFL-1.1）双档位及免重启实时切换、跨进程原子字体释放与中文用户名纯 ASCII 共享缓存目录回退，由 `winome.exe`、`winome-settings.exe`、独立零壳耦合探针 `winome-font-probe.exe` 及未来第三阶段文件管理器直接链接 `winome_fonts_dep` 复用）；[src/perf-metrics.h](../src/perf-metrics.h) 已落地冷启动分阶段计时与按显示器刷新率自适应标定的帧耗时统计，[tools/bench-idle-wakeups.ps1](../tools/bench-idle-wakeups.ps1) + [tools/winome-idle-wakeup.wprp](../tools/winome-idle-wakeup.wprp) 已落地 ETW/WPR 与免提权性能计数器空闲唤醒率外部基准，渲染也已固化为双分支 DirectComposition + `GSK_RENDERER=cairo`；剩余在接入 120Hz+ 真机屏幕后补充实测基线。
3. **`libadwaita` + Win32 验证结论（已完成）**：已在 `winome-settings.exe` 中完成 UCRT64 `libadwaita 1.10` 实战落地，解决了 Win32 CSD 最大化窗口拖拽还原的光标锚定偏移、原生 `AdwPreferencesDialog` / `AdwDialog` 嵌套弹层关闭不丢失主窗焦点、`--accent-bg-color` 动态跟随 Windows 强调色以及 `package.sh` 共用运行库打包。后续阶段三文件管理器可直接复用同一套 `libadwaita` Win32 壳层经验。
4. **WinRT / 未文档化 COM 技术栈抉择**：评估是继续在 MinGW UCRT64 的 [src/winrt-bridge.cpp](../src/winrt-bridge.cpp) 中手写 `combase.dll` + vtable 槽位桥接（在完整蓝牙配对、CCD 多屏、WASAPI Per-App 路由下维护成本急剧上升），还是允许用 Rust（`windows-rs`）或 MSVC 编译极薄的纯 C-ABI 后端 DLL 供 GTK4 前端调用。
5. **设置“接管 vs 跳转”清单与破坏性操作沙盒**：针对受 Win11 强保护/高风险项（如 `UserChoice` 默认应用 Hash、系统更新、BitLocker 等）划定“原生读写接管”与“优雅跳转 `ms-settings:*`”边界表；在 [tests/](../tests/) 扩充隔离目录树测试沙盒，对自写并发 `CopyFile2`、重解析点/OneDrive 占位符与 `$Recycle.Bin` 二进制写入做回归校验。

---

## 六、跨阶段产品化交付与长期克制边界（Non-Goals）

1. **工程化安装、静默自启与更新体系**：在 [package.sh](../package.sh) 便携压缩包基础上，长期补齐标准安装包（MSI / Inno Setup / WinGet）、基于 Windows 计划任务（Scheduled Task）的**无 UAC 弹窗静默提权开机自启**（替代当前启动时弹 UAC 的 `auto_elevate`），以及依托共享运行时 DLL 的增量自我更新器。
2. **长期克制清单（Non-Goals）**：坚持**零全局 DLL 注入**（不劫持反作弊、游戏全屏或强改普通第三方 Win32 软件内部控件）；不以无保障退路的方式强制篡改注册表 `Winlogon\Shell`；**保留并透传 Windows 原生 `Alt+Tab` 与 `Win+←/→/↑/↓` 窗口贴靠**（不以 GNOME 风格浮层或自研平铺器替代原生切换与分屏体验）；确保任意阶段均可秒级无损恢复原生 Windows 桌面。

---

## 七、非必需但有实用价值的低优先级可选项

> 本节记录**当前无须投入实现、但不排除未来闲暇时按需补充**的锦上添花项；不阻塞上述一至四阶段的任何里程碑。

1. **`PrintScreen` 全局截图 / 录屏自绘 UI**：当前快速设置与概览搜索已通过 `ms-screenclip:` 直接唤起 Windows 原生截图工具，日常功能完整；后续若追求全链路 GNOME 视觉统一，可再评估截获 `PrintScreen` 并自绘区域/窗口/全屏截图与录屏浮层。
