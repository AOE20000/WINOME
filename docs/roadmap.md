# WINOME 生产级完善开发计划（v0.1 → v1.0）

本计划记录 WINOME 从初期“可运行的单屏 UI 复刻原型（v0.1）”推进至“可日常使用、崩溃安全、多屏可用、功能闭环且可合规打包分发”的 Windows 桌面外壳（Shell）的六阶段演进路线（P0–P5）。

> [!NOTE]
> 本文记录的 **P0–P5 生产化核心阶段已全部完成**（含许可证 `GPL-2.0-only` 合规统一、`--watchdog` / `recovery.dat` / `--restore` 任务栏安全自愈、多屏/事件驱动、Activities 概览与自包含便携打包），随后已在 `v0.4.x` 演进至零 GTK 三域进程外 Worker 架构与双分支 DirectComposition 60fps 渲染。早期 v0.1 实施前草稿已精简收口，各模块现行实现见 [architecture.md](architecture.md)，后续四阶段演进规划见 [long-term-plan.md](long-term-plan.md)。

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
  P0["P0: 合规与系统自愈基线"] --> P1["P1: 控制闭环与托盘/WinRT桥接"]
  P1 --> P2["P2: 通知中心与DateMenu完整化"]
  P0 --> P3["P3: 多屏与事件驱动重构"]
  P1 --> P4["P4: Activities概览完全体"]
  P2 --> P5["P5: 配置、自动化测试与生产打包"]
  P3 --> P5
  P4 --> P5
```

| 阶段 | 核心目标 | 状态 | 里程碑出口（Milestone Gate） |
|------|----------|------|------------------------------|
| **P0** | 消除发布级法律阻塞与系统桌面卡死/状态残留风险 | 已完成（Phase 1–3） | 许可证彻底对齐 GPL-2.0；看门狗/`--restore`/MiniDump 自愈；单实例与 `%LOCALAPPDATA%\WINOME\` 安全路径就绪 |
| **P1** | 打通常用系统硬件控制与第三方托盘可用性 | 已完成（Phase 4–5） | 快速设置亮度/Wlan 密码连接/蓝牙与音量静音闭环；`systray.cpp` 系统托盘可用；`winrt-bridge.cpp` 落地 |
| **P2** | 补全顶栏中央日期弹出窗与桌面通知体验 | 已完成（Phase 4） | 接通 Windows 通知抓取、勿扰联动、顶部通知横幅与 SMTC 媒体控制卡片；状态实时同步 |
| **P3** | 支持生产级多显示器与低功耗事件驱动底座 | 已完成（Phase 6） | 多屏独立面板/DPI 与会话热响应；`WlanRegisterNotification` 与 WASAPI 事件回调；独立屏全屏隐现 |
| **P4** | 补齐 GNOME 概览核心工作流（搜索、应用网格、桌面管理） | 已完成（Phase 7） | 键盘直搜应用与窗口；分页应用网格；Dash Favorites 持久化与右键菜单/LRU 缓存；跨桌面拖拽、中键关闭与 Win11 22621/24H2+ 兼容 |
| **P5** | 工程化交付、回归保障与终端用户安装包 | 已完成（Phase 3/8） | `config.json` 与 GTK4 设置窗、`i18n.cpp`、`meson test` 单元测试、GitHub Actions CI（`.github/workflows/ci.yml`）与 `WINOME/package.sh` 自包含便携打包 |

> 注：以上 P0–P5 阶段已全部落地并通过自动化测试；后续围绕 UI 深度复刻（内置 GNOME symbolic 图标、`QuickToggleMenu` 居中展开抽屉、WinRT 蓝牙/通知、`FOLDERID_AppsFolder` UWP 应用与 `AppGrid` 三态切换/高清图标）亦已交付（详见 [theme-and-ui.md](theme-and-ui.md#5-全壳-ui-组件与视觉对齐现状)）。下一周期长期演进方向请参阅 [long-term-plan.md](long-term-plan.md)。

---

## 3. 阶段执行回顾与版本里程碑

1. **先稳后扩原则**：项目按 **P0（合规与系统自愈）→ P1（控制闭环与托盘）→ P2（通知与 DateMenu）→ P3（多屏与事件驱动）→ P4（Activities 概览完全体）→ P5（测试、CI 与便携打包）** 顺序依次收口交付，随后在 v0.4 周期推进多域进程外 Worker 隔离（Plan 2B）与 GNOME 视觉/交互细节对齐。
2. **关键架构演进节点**：
   - **P1 阶段**：通过进程内动态 `combase.dll` + 裸 vtable 桥接完成 WinRT 能力落地，并重写 `fonts.{h,cpp}` 完成 `GPL-2.0-only` 合规闭环；
   - **v0.4.0 阶段（Plan 2B）**：演进为 **GTK4 薄外壳（`winome.exe`）+ 零 GTK 三域进程外后端（`winome-worker.exe`：`system` / `explorer` / `media`）**，通过 Overlapped Named Pipe + 双缓冲共享内存隔离所有高抖动原生后端，并建立宿主/Worker DLL 导入防火墙门禁。
3. **版本演进里程碑**：
   - **v0.1 – v0.2**：完成单屏顶栏、St CSS 管线、合规与崩溃自愈、硬件控制/托盘/通知、多屏独立工作区引擎与事件驱动底座；
   - **v0.3.1 – v0.3.2**：落地控制中心「后台应用（Background Apps）」折叠栏、Developer Mode 通用调试通道（`dev.*` / `test.*`）、Looking Glass 与统一构建版本号校验（`check-version-sync.sh`）；
   - **v0.4.0 – v0.4.1**：完成零 GTK 三域进程外 Worker 隔离、统一置顶 `osd-window`（工作区 + 纯状态驱动媒体/音量/WMI 亮度 OSD）、以及完全对齐上游 `IconGrid` 的 GNOME 级应用网格（独立排布、完整拖拽建文件夹、分页文件夹弹窗、悬停标签防拉伸与底部防裁切）；
   - **v0.4.2 – v0.4.6**：补齐 `recovery.dat` v2 多屏工作区与停泊窗口自愈、6 种 Windows 壁纸适配模式与 Explorer 1/3 裁切 / `CachedImage` 零跳变管线、单屏幻灯片壁纸自动升格 `Independent` 工作区（含异步 FIFO 队列与 800ms DWM cloak 宽限期）、动态系统主题色/明暗模式跟随（`follow_windows_accent` / `shell_theme_mode`，概览动画期间零阻塞延迟同步）、Win10/Win11 多版本 VD COM ABI 适配与非阻塞异步任务栏抑制；定位并修复 GTK 4.24（MR `!9593`）改用 `GDK_DEBUG=dcomp` 引发的掉帧，实现 GTK 4.22 / 4.24+ 双分支 60fps 兼容并移除 CI 锁版机制；同时落地 Dash 与 App Grid 双向拖拽、重设计会话确认弹窗并加固 CI/Release 检查。后续演进规划参见 [long-term-plan.md](long-term-plan.md)。
