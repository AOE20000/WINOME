# WINOME 开发文档中心

本目录集中维护 WINOME 的架构设计、构建说明、主题管线、调试协议、踩坑记录与演进规划，同时承载项目官网静态站点（`index.html`）。

## 文档导航

| 文档 | 内容说明 |
|------|----------|
| [build-and-env.md](build-and-env.md) | MSYS2 UCRT64 开发环境、`build.sh` 三方案构建、版本同步、ETW/WPR 基准脚本与已知构建问题 |
| [architecture.md](architecture.md) | 宿主启动流程、三域 Worker 与跨进程共享服务、任务栏隐藏、顶栏/弹出窗、Activities 概览、虚拟桌面 COM、数据源与性能基线 |
| [dev-channel.md](dev-channel.md) | 开发者模式调试总手册：`winome-ctl` IPC 协议、错误分类、`dev.*`（37 个帮助清单原语 + `shell.osd`）、`test.*` 与 `service` 子命令 |
| [plugin-development.md](plugin-development.md) | 第三方插件与扩展开发手册：Medium-IL 沙盒边界、`manifest.json`、全部 UI 槽位、16 种组件、快速设置折叠菜单/中右键与宿主事件总线 |
| [theme-and-ui.md](theme-and-ui.md) | 双 CSS 管线（`st-compat` + `convert-st-css.py`）、构建期自检、Clutter 动效层与快速设置菜单规范 |
| [pitfalls.md](pitfalls.md) | 工程硬约束、Win32/GTK4/GCC LTO 踩坑汇总、样式排查方法论与已评估暂缓项 |
| [roadmap.md](roadmap.md) | 生产级完善开发计划（P0–P5 六阶段路线图、验收标准与已交付汇总） |
| [long-term-plan.md](long-term-plan.md) | 长期演进规划（Shell 完善、性能优化、文件管理器与系统设置中心四阶段方案） |
| [file-manager-research.md](file-manager-research.md) | Nautilus / Windows 原生文件管理方案调研参考 |

## 项目开发约定

1. **技术路线**：在 Windows 上用原生 Win32/COM 能力支撑的 GNOME Shell UI 复刻。采用 **GTK4 薄外壳 `winome.exe` + 独立 Medium-IL 原生设置中心 `winome-settings.exe`（GTK4 + libadwaita）+ 零 GTK 多域进程外后端 `winome-worker.exe`**（`system` / `explorer` / `media` 三域，支持跨进程共享 `WINOME_Service_<domain>` 与零 GTK 客户端库 `libwinome-service-client`）隔离架构，无注入、无核心 UI DLL；核心模块按 `upstream/gnome-shell` 逐组件移植，`upstream/` 与 `extracted/` 用作开发参考（部分任务栏隐藏与体验设计参考了 `Seelen-UI`）。
2. **注释与文档语言**：源码注释使用英文；技术散文与开发文档使用中文。
3. **模块职责边界**：
   - 概览（含统一多屏同时概览、GPU 壁纸/装饰合成）、壁纸解析与动态壁纸同步、应用索引与分页网格 → `src/overview*.cpp`（共享 `src/overview-internal.h`）、`dcomp-wallpaper-layer.{h,cpp}`、`wallpaper-resolver.cpp`、`live-wallpaper.cpp`、`app-index.cpp`、`app-grid-layout.{h,cpp}`、`app-grid.cpp`
   - 顶栏（含自定义日期格式 `clock-format.h`）、输入法切换器、主题化 `Win+X` 菜单、工作区保留与弹出窗窗口壳 → `src/shell-panel.cpp`；全局自定义快捷键注册表与钩子 → `src/hotkeys.h`、`src/overview-trigger.cpp`；全局主题/浅色覆写与动态系统强调色 → `src/shell-theme.{h,cpp}`
   - 跨模块壳层共用基座（窗口层级仲裁、多屏模态遮罩、右键菜单、长按→拖拽状态机、全壳触摸兼容与分数缩放） → `src/shell-layer-manager.{h,cpp}`、`shell-modal-lightbox.{h,cpp}`、`shell-context-menu.h`、`shell-long-press-drag.h`、`shell-touch-compat.{h,cpp}`、`ui-scale.{h,cpp}` 及基础工具头 `win32-string.h` / `json-lite.h` / `cairo-utils.h` / `gtk-win32-utils.h`
   - 统一置顶 OSD（工作区切换 + 纯状态驱动媒体/音量/亮度 OSD） → `src/osd-window.cpp`
   - 多显示器拓扑、全屏、游戏静默模式、锁屏与壁纸/主题注册表监测 → `src/monitor-manager.cpp`、`fullscreen-watcher.cpp`
   - 零 GTK 三域进程外后端、跨进程共享服务与外壳代理 → `worker/`、`src/worker-*.cpp`、`src/*-worker-proxy.cpp`
   - 快速设置面板与可复用 UI 原语套件、后台应用折叠栏（按进程数排序、单按钮失败升级强杀进程树）、混合系统托盘（自托管 `Shell_TrayWnd` + Explorer 回退补全）与独立 `AppBar` 工作区保留/非阻塞任务栏抑制 → `src/quick-settings.cpp`、`quick-settings-primitives.{h,cpp}`、`background-apps.cpp`、`tray-host.cpp`、`systray.cpp`、`appbar-worker.cpp`、`native-taskbar.cpp`、`win-event-hook.cpp`
   - 日历、富通知中心、应用未读角标、Jump List 解析与媒体卡片 → `src/calendar.cpp`、`notifications.cpp`、`winrt-bridge.cpp`、`jump-list.cpp`
   - 多屏/单屏独立工作区引擎、纯 WINOME 软件多工作区回退与多版本虚拟桌面 COM → `src/workspace-manager.cpp`、`virtual-desktop.cpp`
   - 系统数据源 → `src/system-status.cpp`、`wifi-networks.cpp`、`power-modes.cpp`
   - 配置、共享国际化库与独立原生 GNOME 设置中心（16 面板 + 扩展管理器） → `src/config.cpp`、`i18n/`、`settings/`（`winome-settings.exe`）、`src/settings-window.cpp`（路由与兜底）
   - 宿主通信（含 Job Object IPC 围栏与跨 IL 权限门控）、遥测/安全、崩溃弹窗、一键排障压缩包导出、调试台/Dev 通道、磁盘 DEV 模块引擎、运行弹窗与声明式插件宿主机（通用槽位 + 13 类只读宿主事件总线） → `src/shell-ipc.cpp`、`dev-channel.cpp`、`dev-modules.cpp`、`dev-modules-store.cpp`、`perf-metrics.cpp`、`crash-dialog.cpp`、`diagnostics-export.cpp`、`debug-runtime.cpp`、`looking-glass.cpp`、`run-dialog.cpp`、`plugin-host.cpp`、`plugin-ui-schema.cpp`、`plugin-ui-gtk.cpp` 及非提权控制端 `ctl/winome-ctl.cpp`
   - 会话确认弹窗、Medium-IL 子进程降权启动与 DWM 窗口统一样式 → `src/end-session-dialog.cpp`、`host-utils.cpp`、`window-theming.cpp`
4. **构建清单同步**：新增源码文件必须同步加入 [src/meson.build](../src/meson.build)、[settings/meson.build](../settings/meson.build) 或 [worker/meson.build](../worker/meson.build)；引入新的 Win32 系统库须同步添加 `cc.find_library(...)` 并满足宿主/设置/Worker 三向 DLL 导入隔离检查与 `settings-license-guard`（`GPL-2.0-only`）门禁。
5. **状态清单单一事实源**：阶段交付与里程碑状态统一维护在 [roadmap.md](roadmap.md) 与 [long-term-plan.md](long-term-plan.md)，避免多处文档各自维护导致漂移。
6. **数据刷新模型**：WASAPI 音量、`WlanRegisterNotification` Wi-Fi、显示器/DPI/工作区（`SPI_SETWORKAREA`）、最小化结束（`EVENT_SYSTEM_MINIMIZEEND`）、壁纸/主题注册表与 `Themes` 递归监听以及热角（`WH_MOUSE_LL`，全屏隐藏时自动卸钩）均采用事件驱动回调；虚拟桌面通过单一共享 WinEvent + 快捷键提示 + `15s` 安全校对器广播同步；通知中心后台可 join 工作线程按活动/闲置自适应间隔（`2s`/`12s`）同步；全屏巡检与 z-order 兜底周期放宽至 `10s`。
