# WINOME 生产级完善开发计划（v0.1 → v1.0）

本计划记录 WINOME 从初期“可运行的单屏 UI 复刻原型（v0.1）”推进至“可日常使用、崩溃安全、多屏可用、功能完整且可合规打包分发”的 Windows 桌面外壳（Shell）的六阶段演进路线（P0–P5）。

> [!NOTE]
> 本文记录的 **P0–P5 生产化核心阶段已全部完成**（含许可证 `GPL-2.0-only` 合规统一、`--watchdog` / `recovery.dat` / `--restore` 任务栏安全自愈、多屏/事件驱动、Activities 概览与自包含便携打包），随后已在 `v0.4.x` 演进至零 GTK 三域进程外 Worker 架构与双分支 DirectComposition 60fps 渲染。早期 v0.1 实施前草稿已精简归档，各模块现行实现见 [architecture.md](architecture.md)，后续四阶段演进规划见 [long-term-plan.md](long-term-plan.md)。

---

## 1. 初期原型审计基线与当前解决状态

下表对照记录 `v0.1` 初期源码审计发现的结构性短板及其在 P0–P5 落地后的当前状态：

| 维度 | v0.1 初期原型现状 | 潜在生产风险 | 当前解决状态 |
|------|-------------------|--------------|--------------|
| **系统安全与自愈** | 初期 `main.cpp` 仅在正常 `on_shutdown` 恢复 `SPI_SETWORKAREA` 与调用 `NativeTaskbar::restore()` | 进程异常退出时原生任务栏与工作区残留占用 | **已解决（P0）**：已接入 `--watchdog` 看门狗、`recovery.dat` 快照、异常捕获、`--restore` / `restore-taskbar.bat` 与纯 Win32 崩溃恢复窗 |
| **许可证合规** | 早期原型中 `fonts.h` / `fonts.cpp` 曾标有 `AGPL-3.0-or-later`，与整体 `GPL-2.0-only` 冲突 | 不兼容许可证阻塞二进制公开发行 | **已解决（P0）**：已基于 Fontconfig/Pango API 独立重构并将全仓库源码统一对齐 `GPL-2.0-only` / `MIT` |
| **目录与权限兼容** | 早期字体释放到程序同级目录、日志无上限追加 `%TEMP%\winome.log` | 只读安装目录写失败、日志无限膨胀 | **已解决（P0）**：配置、字体与 `5MB` 轮转日志统一迁至 `%LOCALAPPDATA%\WINOME\`（兼容 CJK 用户名路径） |
| **硬件控制与快速设置** | 早期 `quick-settings.cpp` 开关回调与亮度/电源权限未接通 | 面板控件空转或静态占位 | **已解决（P1）**：音量/静音、WMI/DXVA2 亮度、Wlan 枚举与密码连接、WinRT 蓝牙、深色主题/勿扰/夜间/飞行模式均已闭环 |
| **系统托盘** | 隐藏原生 `Shell_TrayWnd` 后无第三方托盘替代展示 | 常驻软件图标不可见/不可交互 | **已解决（P1）**：`systray.cpp` 混合兼容传统 `ToolbarWindow32` 与 Win11 XAML 托盘并支持右键菜单 |
| **日历与通知中心** | 早期 `calendar.cpp` 仅含月历网格，无通知与媒体控制 | 丢失 Toast 通知与媒体控制入口 | **已解决（P2）**：双栏 DateMenu 集成 SMTC 媒体卡片、Windows 通知列表、勿扰联动与桌面通知横幅 |
| **概览核心能力** | 早期概览搜索未接线，“显示应用”跳转开始菜单，虚拟桌面能力不完整 | 无法搜应用、固定应用或跨桌面拖拽 | **已解决（P4）**：集成实时搜索、宿主分页 `AppGrid`、`start2.bin` 同步、Dash Favorites、跨桌面拖拽与 Win11 22621/24H2+ 兼容 |
| **多显示器与响应模型** | 早期按单屏实现，依赖 `50ms`–`400ms` 轮询与阻塞式鼠标钩子 | 多屏不可用、高唤醒与主线程卡顿风险 | **已解决（P3）**：支持多屏独立面板/DPI、全屏按屏隔离及 WASAPI/Wlan/WinEvent/钩子线程事件驱动 |
| **测试、配置与打包** | 早期无配置、无 i18n、无单测 CI 与独立运行时打包 | 缺乏回归保障且依赖开发者环境 | **已解决（P5）**：`config.json` 热重载、GTK4 设置窗、`i18n.cpp`、`meson test`、GitHub Actions CI 与自包含便携包已落地 |

---

## 2. 阶段规划总览

```mermaid
flowchart LR
  P0["P0: 合规与系统自愈基线"] --> P1["P1: 系统控制与托盘/WinRT桥接"]
  P1 --> P2["P2: 通知中心与DateMenu完整化"]
  P0 --> P3["P3: 多屏与事件驱动重构"]
  P1 --> P4["P4: Activities 概览完整工作流"]
  P2 --> P5["P5: 配置、自动化测试与生产打包"]
  P3 --> P5
  P4 --> P5
```

| 阶段 | 核心目标 | 状态 | 里程碑出口（Milestone Gate） |
|------|----------|------|------------------------------|
| **P0** | 消除发布级法律阻塞与系统桌面卡死/状态残留风险 | 已完成（Phase 1–3） | 许可证彻底对齐 GPL-2.0；看门狗/`--restore`/MiniDump 自愈；单实例与 `%LOCALAPPDATA%\WINOME\` 安全路径就绪 |
| **P1** | 打通常用系统硬件控制与第三方托盘可用性 | 已完成（Phase 4–5） | 快速设置亮度/Wlan 密码连接/蓝牙与音量静音闭环；`systray.cpp` 系统托盘可用；`winrt-bridge.cpp` 落地 |
| **P2** | 补全顶栏中央日期弹出窗与桌面通知体验 | 已完成（Phase 4） | 接通 Windows 通知抓取、勿扰联动、顶部通知横幅与 SMTC 媒体控制卡片；状态实时同步 |
| **P3** | 支持生产级多显示器与低功耗事件驱动架构 | 已完成（Phase 6） | 多屏独立面板/DPI 与会话热响应；`WlanRegisterNotification` 与 WASAPI 事件回调；独立屏全屏隐现 |
| **P4** | 补齐 GNOME 概览核心工作流（搜索、应用网格、桌面管理） | 已完成（Phase 7） | 键盘直搜应用与窗口；分页应用网格；Dash Favorites 持久化与右键菜单/LRU 缓存；跨桌面拖拽、中键关闭与 Win11 22621/24H2+ 兼容 |
| **P5** | 工程化交付、回归保障与终端用户安装包 | 已完成（Phase 3/8） | `config.json` 与 GTK4 设置窗、`i18n.cpp`、`meson test` 单元测试、GitHub Actions CI（`.github/workflows/ci.yml`）与 `package.sh` 自包含便携打包 |

> 注：以上 P0–P5 阶段已全部落地并通过自动化测试；后续围绕 UI 深度复刻（内置 GNOME symbolic 图标、`QuickToggleMenu` 居中展开抽屉、WinRT 蓝牙/通知、`FOLDERID_AppsFolder` UWP 应用与 `AppGrid` 三态切换/高清图标）亦已交付（详见 [theme-and-ui.md](theme-and-ui.md#5-全壳-ui-组件与视觉对齐现状)）。下一周期长期演进方向请参阅 [long-term-plan.md](long-term-plan.md)。

---

## 3. 阶段执行回顾与版本里程碑

1. **先稳后扩原则**：项目按 **P0（合规与系统自愈）→ P1（系统控制与托盘）→ P2（通知与 DateMenu）→ P3（多屏与事件驱动）→ P4（Activities 概览完整工作流）→ P5（测试、CI 与便携打包）** 顺序依次交付，随后在 v0.4 周期推进多域进程外 Worker 隔离与 GNOME 视觉/交互细节对齐。
2. **关键架构演进节点**：
   - **P1 阶段**：通过进程内动态 `combase.dll` + 裸 vtable 桥接完成 WinRT 能力落地，并重写 `fonts.{h,cpp}` 统一为 `GPL-2.0-only` 许可；
   - **v0.4.0 阶段**：演进为 **GTK4 薄外壳（`winome.exe`）+ 零 GTK 三域进程外后端（`winome-worker.exe`：`system` / `explorer` / `media`）**，通过 Overlapped Named Pipe + 双缓冲共享内存隔离原生后端，并建立宿主/Worker DLL 导入隔离门禁。
3. **版本演进里程碑**：
   - **v0.1 – v0.2**：完成单屏顶栏、St CSS 管线、合规与崩溃自愈、硬件控制/托盘/通知、多屏独立工作区引擎与事件驱动架构；
   - **v0.3.1 – v0.3.2**：落地控制中心「后台应用（Background Apps）」折叠栏、Developer Mode 通用调试通道（`dev.*` / `test.*`）、Looking Glass 与统一构建版本号校验（`check-version-sync.sh`）；
   - **v0.4.0 – v0.4.1**：完成零 GTK 三域进程外 Worker 隔离、统一置顶 `osd-window`（工作区 + 纯状态驱动媒体/音量/WMI 亮度 OSD）、以及完全对齐上游 `IconGrid` 的 GNOME 级应用网格（独立排布、完整拖拽建文件夹、分页文件夹弹窗、悬停标签防拉伸与底部防裁切）；
   - **v0.4.2 – v0.4.11**：补齐 `recovery.dat` v2 多屏工作区与停泊窗口自愈、6 种 Windows 壁纸适配模式与 Explorer 1/3 裁切 / `CachedImage` 零跳变管线、单屏幻灯片壁纸自动升格 `Independent` 工作区（含异步 FIFO 队列与 800ms DWM cloak 宽限期）、动态系统主题色/明暗模式跟随、Win10/Win11 多版本 VD COM ABI 适配、非阻塞异步任务栏抑制、GTK 4.22 / 4.24+ 双分支 60fps DComp 合成、Dash ↔ App Grid 双向拖拽、会话确认弹窗、独立静态字体库 `libwinome-fonts`（默认系统字体 + 可选 GNOME 48+ Adwaita Sans）、跨进程共享服务 `WINOME_Service_<domain>` 与 `libwinome-service-client`，以及运行 4 天实机日志审计与 Optimus/MPO 后台全屏闪黑根治；
   - **v0.5.0-Beta（原生 GNOME 设置中心、安全加固与下一代插件/DEV 模块生态）**：
     - **独立原生 GNOME 设置中心（`winome-settings.exe`）**：落地 Medium-IL GTK4 + `libadwaita 1.10` 独立设置应用，提供 **16 个原生面板**（含扩展与 DEV 模块管理器、系统诊断与一键导出排障压缩包）、共享 `libwinome-i18n` / `libwinome-fonts`、去 SmartScreen 的 `CreateProcessWithTokenW` 拉起与单实例前置激活、独立 `settings-license-guard` / `settings-smoke` 门禁及统一 `build*/bin/` 构建目录与 `./build.sh` 时间戳自动热替换；
     - **体验与硬件补齐**：落地 Medium-IL 子进程降权启动（`IShellDispatch2`）、Jump List 解析、应用未读角标、PWA 精准识别、Wi-Fi WPA3/BSS 详情、顶栏 GNOME 输入法切换器、主题化 `Win+X` 菜单、游戏静默模式、托盘图标固定、精准触控板/触屏手势、`Alt+F2` 静默预检内联报错、`Ctrl+Enter` 终端置顶、自动时间同步开关，以及隐藏态 `Shell_TrayWnd` UIA `ShowContextMenu()` 零任务栏闪现托盘右键与自适应 Windows 强调色（含设置窗 libadwaita 同步）；
     - **虚拟桌面纯软回退与 IPC 安全加固**：虚拟桌面 COM 熔断时自动回退至 **Pure WINOME 软件多工作区引擎**而非降级单桌面；封堵 `run.exec` 跨 IL 提权漏洞并按调用方权限/信任身份门控所有管理与 DEV IPC；
     - **插件 2.0 生态与解耦 DEV 模块（Phase 6 / 6.5）**：统一 `%LOCALAPPDATA%\WINOME\plugins\` 目录结构（支持文件夹/ZIP 一键导入与实时日志查看器），落成 Medium-IL 沙盒 + 内核级 Win32 Job Object IPC 围栏与 `reload_config()` 运行期提权锁存；扩展声明式 GNOME/Adwaita 组件库至全壳通用槽位（顶栏、控制中心、日历、概览搜索、右键菜单、扩展设置页）；上线 13 类标准只读宿主事件总线（含工作区/概览/搜索/弹窗/壁纸/屏幕/主题/全屏/锁屏/前景/电源/网络/媒体）及可独立或随插件绑定的磁盘 DEV 模块（独立命名样式层、触发器、一键手动执行与停止清理 `dev.module.stop`）。
   - **v0.5.1（设置冷启动提速、真值壁纸同步、硬件 OSD 零闪出与通知中心体验修复）**：
     - **设置应用冷启动深度提速**：`winome-settings.exe` 切换 Cairo + DComp 渲染与 `<5ms` Win32 `WM_COPYDATA` 单实例快速路径，并行非阻塞拉起 IPC / Worker / 插件槽位，并在 `libwinome-fonts` 中通过 `FcConfigSetCurrent()` 共享隔离字体表（消除 Fontconfig stderr 报错，主程序冷启动从 3.2–7.9s 降至 ~400ms，`winome.exe` 字体初始化亦由 155ms 降至 ~33ms）；
     - **Windows 11 幻灯片真值壁纸同步**：概览壁纸管线引入 `PaintDesktop(HDC)` 桌面真值捕获并原子导出 `%LOCALAPPDATA%\WINOME\active-wallpaper.png` 供插件（如 `overview-blur v2.0.1`）共享，配合 Themes 目录韧性监听与 `CachedImage` 定期校核，彻底消除幻灯片预缓存导致的概览与模糊背景不同步；
     - **Win11 硬件音量/亮度 OSD 零闪出压制**：对 `explorer.exe` 底部居中硬件 OSD `XamlExplorerHostIslandWindow` 采用同步 `DWMWA_CLOAK` + `0×0` `SetWindowRgn` + 离屏停靠并保留 `WS_VISIBLE`（避免长按 F7/F8/F2 连发时反复 `SW_HIDE` 引发 30Hz 重现竞态），结合新建候选窗定位拦截与 `WH_KEYBOARD_LL` 提前唤醒，退出时完整还原；
     - **通知中心堆叠分组与媒体控件实时刷新**：重构堆叠通知分组卡片、深浅色样式与折叠态可点击堆叠提示条，修复点击回调同步自毁及分组清除 UAF；打通 `system.notifications` 推送即时唤醒、`winrt.media_control` 后 250ms/750ms 延迟稳态复查、SMTC RPC 断连自动重建与弹窗尺寸/重绘同步。
   - **v0.5.2 – v0.6.3+（原生工作区预留、混合系统托盘、多屏触屏/触控板手势、插件全槽位与稳定性加固）**：
     - **任务栏抑制、工作区预留与恢复加固**：引入独立 `appbar-worker.cpp` 托管 `SHAppBarMessage` 原生工作区预留并按显示器边界校核全屏状态，随后补齐常态 `200ms` 合并、连续退避 ≥2 次触发外部边缘礼让、副屏按 `HMONITOR` 独立通知限流与前台切换顺手修正 `fit_normal`；恢复原生任务栏改为先解 `0×0` 裁切与隐藏再执行 `ABM_SETSTATE`，并在 `--watchdog`/`--restore` 清除全屏残留工作区；
     - **混合系统托盘、Explorer 离线感知与后台应用重构**：采用 `tray-host` 托管与 Explorer 回退图标融合策略（63-bit ID 隔离、`cb=0` 回退、`.tray-attention` 语义着色），并增加 2s 防抖顶栏非侵入式 Explorer 离线提示与重启入口；控制中心后台应用按进程数降序聚合显示（`后台应用 · N 个进程`），关闭操作统一为单按钮渐进升级颜色区分；
     - **多屏概览交互、触控/触控板手势与原生键盘兼容**：支持跨显示器非循环工作区预览（Shift + 滚轮 / 触屏双指滑动）、4 向甩动跨屏迁移与概览卡片右键/长按「移至屏幕 N」；新增 Raw Input 精准触控板三指手势（`touchpad-gestures.cpp`）与全局桌面/概览 Raw HID 触摸屏多指及顶底边缘手势，同时在概览中豁免 `TextInputHost.exe`/`TabTip.exe` 失焦并支持触控点搜索框调 `ITipInvocation::Toggle` 唤起原生触摸键盘；Jump List 补齐 `.automaticDestinations-ms` `DestList` v1/v3/v4 固定项优先与 `FILETIME` MRU 排序；
     - **插件全槽位与实时搜索回填**：接通 `winx.menu`、`overview.window_menu`、`run.providers` 与 `background_apps.actions` 全部扩展槽位，并上线 `overview.search_changed` → `search.results` 异步动态结果回填；
     - **稳定性与启动/多屏瓶颈根治（`dd38728`）**：禁用 Windows 下 GTK 4.18+ XDG Portal 消除 13–16s `gdbus.exe` 冷启动卡顿；为 `dev-channel` `run_on_gtk_main_sync` 引入四态状态机消除超时栈 UAF 崩溃；将运行期 VD `unpin`/批量迁移迁出 GTK 主线程、取消副屏运行期 `SPIF_SENDCHANGE` 同步阻塞、优化 `Independent` 多屏概览单次共享快照与 Worker 冷启动超时自动恢复；
     - **GNOME 9 色 Adwaita 强调色统一**：壳体在 OKLab 色彩空间将 Windows 系统主题色吸附至 9 个原生 GNOME/Adwaita 调色板色系，`winome-settings.exe` 默认保持标准 Adwaita Blue。
   - **最新开发进展（全壳层级治理、统一动画/触控管线与进程外 `Alt+F2`）**：
     - **全壳层级单点仲裁与每屏整体缩放**：落成 `ShellLayerManager`（L1–L6 统一层级治理与 `DCompOverviewChromeHost` 单窗 L5 GPU 合并浮层）、`WinomeUiScaleBin`（每屏独立分数 DPI + 平板模式自动整体缩放）及控制中心按屏一键系统方向旋转、副屏托盘开窗归位与时间戳构建一键重编重启按钮；
     - **统一动画驱动与 1:1 全面屏触控**：抽离 `anim-driver.h`（`AnimPolicy` 全局动画开关/速率倍率 + `RetargetableSpring` 速度继承弹簧 + `VBlankSwipeSmoother`）与 `SwipeTrackerEngine`，全线打通概览/工作区/跨屏预览半空接管/应用网格 VBlank 翻页、应用网格触摸单指直接翻页 + 280ms 长按拖拽、底边 1:1 开关概览与左上角向内斜滑打开概览及原生边缘弹窗抑制，并支持在设置中可选保留 Win11 顶部 Snap Layouts 拖动栏；
     - **独立进程外 `Alt+F2` 与概览稳健切窗**：将 `Alt+F2` 运行窗口独立至 `--run-dialog` 子进程（主壳卡死仍可唤出并自救重启，`r`/`rt`/`debugexit` 取消开发者模式限制）；修复动态壁纸退出概览/打断预览时的覆盖闪烁与非联动副屏实时窗口同步；根治概览切窗偶发回退至切换前窗口的前景锁竞态；
     - **概览 60fps 深度稳帧、原生 DWM 动态壁纸与设置中心增强**：移除失效的 WGC/帧捕获动态壁纸链路并简化为单个「动态壁纸（DWM 缩略图）」开关；根治静态壁纸幻灯片轮换/强调色变更卡顿（`window_theming_sync_all` 后台化 + 交互/动画期避让且保留概览主页静置实时换色）、启动应用后立刻重开概览掉帧与新窗越层、程序坞动态区切窗重排及原生 Windows 通知弹窗拦截失效；设置中心新增**自定义顶栏日期格式**（预设 + 自定义占位符实时预览）与对齐 GNOME UI 的**WINOME 快捷键管理**（分类检索、键帽录制、冲突替换、禁用与一键重置，实时驱动 `WH_KEYBOARD_LL`）。后续演进规划参见 [long-term-plan.md](long-term-plan.md)。
