<div align="center">

# WINOME

**运行在 Windows 10 / 11 上的 GNOME Shell 桌面环境**

基于 C++17 与 GTK4 构建，直接调用 Windows 原生虚拟桌面、音频、网络、蓝牙与通知接口，不注入系统进程。

[![Windows 10/11](https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-0078D4?style=flat-square&logo=windows)](https://github.com/AOE20000/WINOME/releases)
[![GTK4](https://img.shields.io/badge/UI-GTK4%20%2B%20St%20CSS-3584E4?style=flat-square&logo=gnome)](docs/theme-and-ui.md)
[![License: GPL-2.0-only](https://img.shields.io/badge/License-GPL--2.0--only-2EC27E?style=flat-square)](LICENSE)
[![Official Site](https://img.shields.io/badge/Website-aoe20000.github.io%2FWINOME-1C71D8?style=flat-square)](https://aoe20000.github.io/WINOME/)

[**项目官网**](https://aoe20000.github.io/WINOME/) · [**下载便携版**](https://github.com/AOE20000/WINOME/releases/latest) · [**开发文档**](docs/README.md) · [**长期规划**](docs/long-term-plan.md)

<br />

<img width="1920" height="1080" alt="WINOME 桌面与 Activities 概览实景" src="docs/最新状态.png" />

</div>

---

## 主要功能

- **Activities 概览、应用网格与 Jump List**：单按 `Win` 打开窗口总览，连按两次进入分页应用网格；支持即时搜索、拖拽整理应用文件夹、Dash 收藏栏（支持未读角标与右键 Jump List 快捷任务）、Windows 6 种壁纸适配模式，以及 Wallpaper Engine / Lively / Sucrose 等动态壁纸。
- **多显示器、三种工作区模式与纯软回退**：支持**每屏独立**、**仅主屏**和**全局同步**三种模式（使用幻灯片壁纸时自动保护；即使系统虚拟桌面 COM 接口异常或熔断，也会自动回退到纯 WINOME 软件多工作区引擎而非降级为单桌面）；支持跨屏跨工作区拖拽与四向甩动窗口、跨屏临时预览工作区（`Shift+滚轮` / 触摸屏双指滑动，点击直接拉回当前屏）与精准触控板/触屏多指手势。
- **顶栏系统控制、输入法、Win+X 与通知中心**：集成快速设置（音量与**音频输出设备切换**、屏幕亮度、Wi-Fi WPA3/密码连接、**已配对蓝牙一键连接/断开**、三档电源模式、明暗主题与 GNOME 9 色 Adwaita 风格 Windows 强调色跟随、勿扰/夜间/飞行模式与按进程数排序的后台应用列表）、双栏日历与富通知中心、顶栏输入法切换器、主题化 `Win+X` 菜单、自托管 + Explorer 混合系统托盘（支持托盘置顶固定、颜色提醒与零闪现右键菜单）、游戏静默模式与统一 OSD。
- **独立原生 GNOME 设置中心（`winome-settings.exe`）**：基于 GTK4 + `libadwaita` 构建的普通权限（Medium IL）独立设置应用，内置 **16 个原生面板**（网络、蓝牙、外观、多任务与桌面、通知、扩展与 DEV 模块管理、显示器、声音、电源、键盘、鼠标与触控板、应用、隐私与安全、日期与时间、区域与语言、系统诊断与关于），与运行中壳层双向实时同步并支持一键导出排障压缩包。
- **沙盒化扩展生态、通用 UI 槽位与 DEV 模块**：进程外插件运行在 Medium IL + Win32 Job Object 沙盒（内核级 IPC 防越权围栏），通过声明式 GNOME/Adwaita 组件接入顶栏、控制中心、日历、概览搜索、右键菜单与扩展偏好设置，订阅 11 类只读宿主事件；开发者模式下还支持与插件解耦的磁盘 DEV 模块及独立命名样式层。
- **零注入、普通权限启动应用与自动还原**：不向 `explorer.exe` 或其他程序注入 DLL，不修改系统文件；从概览/Dash/`Alt+F2` 启动的应用默认自动降权至普通用户权限（Medium IL）运行；后台采用零 GTK 三域隔离进程并由独立看门狗全程守护，无论正常退出、崩溃还是被强制结束，都会自动还原 Windows 原生任务栏。

> WINOME 保留 Windows 原生的 `Alt+Tab` 窗口切换和 `Win+←/→/↑/↓` 窗口贴靠（Snap Assist），不接管这些系统快捷键。

---

## 快速上手（普通用户）

1. 前往 [**GitHub Releases**](https://github.com/AOE20000/WINOME/releases/latest) 下载最新的 `WINOME-win64-portable.zip`。
2. 解压到任意目录（绿色便携版，已包含完整 GTK4 运行时与图标主题）。
3. **以管理员权限**运行 `winome.exe`（用于隐藏原生任务栏与管理窗口工作区）。

**数据位置与恢复方式：**
- 配置文件 `config.json`、日志与崩溃转储均保存在 `%LOCALAPPDATA%\WINOME\`。
- 若异常退出后系统任务栏未自动恢复，双击目录内的 `restore-taskbar.bat`（或运行 `winome.exe --restore`）即可还原；排查问题可使用 `winome.exe --safe-mode`。

---

## 常用快捷键

| 按键 / 手势 | 行为 |
|---|---|
| **`Win`**（单按） | 打开 / 关闭 Activities 窗口总览 |
| **`Win` × 2**（550ms 内双击） | 直接打开分页应用网格（App Grid） |
| **任意屏幕左上角热角** | 在对应显示器打开 / 关闭概览（全屏应用所在屏自动暂停） |
| **`Win + Tab`** | 打开 Windows 开始菜单 |
| **`Win + PgUp / PgDn`** | 切换上一个 / 下一个工作区 |
| **`Win + Shift + PgUp / PgDn`** | 将当前窗口移至相邻工作区并跟随切换 |
| **`Win + ← / → / ↑ / ↓`** / **`Alt + Tab`** | 保留 Windows 原生窗口贴靠、Snap Assist 与窗口切换 |
| **`Win + V / E / R / D / Shift+S` …** | 直接交由 Windows 处理（剪贴板、资源管理器、运行、截图等不冲突） |
| **`Alt + F2`** | 打开 GNOME 运行弹窗（静默校验目标并内联报错；`Ctrl+Enter` 启动终端置顶；开发者模式下支持 `lg` / `rt` / `r`） |
| **`Win + X`** | 打开 GNOME 风格电源与系统快捷菜单（可在设置中切换回原生菜单） |
| **`Ctrl + F`** / **`Esc`**（概览内） | 聚焦搜索框 / 逐级返回并关闭概览 |

---

## 从源码构建（开发者）

环境要求：Windows 10/11 x64 + **MSYS2 UCRT64**（GTK4、libadwaita、GCC、Meson、Ninja、sassc）。详细步骤与已知构建问题见 [docs/build-and-env.md](docs/build-and-env.md)。

```bash
./build.sh release                  # 生产构建（LTO + NDEBUG -> build-release/bin/）
./build.sh test                     # 默认测试构建（debugoptimized -> build/bin/，支持运行中时间戳版本自动热替换）
meson test -C build --print-errorlogs
./package.sh                        # 生成便携包（dist/WINOME-win64-portable.zip）
```

---

## 目录结构与文档导航

```text
.
├── src/            # GTK4 桌面外壳（winome.exe：顶栏、概览、弹窗、插件宿主、DEV 模块引擎与 IPC）
├── settings/       # 独立 GNOME 设置中心（winome-settings.exe：Medium IL，GTK4 + libadwaita，16 个原生面板与扩展管理器）
├── fonts/          # 独立跨进程隔离字体库（libwinome-fonts：默认 Windows 原生字体，内置可选 GNOME 48+ Adwaita Sans 实时切换与共享缓存）
├── i18n/           # 独立双语国际化静态库（libwinome-i18n，供外壳与独立设置进程共用）
├── worker/         # 独立后台进程（winome-worker.exe：系统状态、资源管理器交互、媒体索引与共享服务）
├── ctl/            # 非提权命令行工具（winome-ctl.exe：状态查看、调试指令与后台服务直连）
├── st-compat/      # GNOME St CSS 样式解析引擎
├── tests/          # 单元测试、独立设置冒烟/许可证门禁与 CSS 转换测试
├── tools/          # CSS 转换与检查脚本、版本号同步、热替换脚本与空闲唤醒率测试脚本
├── examples/       # 进程外插件示例（sysmon-sample）
├── docs/           # 技术文档与项目官网静态站点
├── extracted/      # 上游 GNOME Shell 样式与算法参考
├── build.sh        # 多方案构建脚本（release / test / debug，统一输出至 build*/bin/）
└── package.sh      # 便携版打包脚本
```

完整技术文档见 [**开发文档中心（docs/README.md）**](docs/README.md)：

| 文档 | 内容说明 |
|---|---|
| [docs/build-and-env.md](docs/build-and-env.md) | 搭建 MSYS2 UCRT64 环境、构建打包、版本号同步与空闲唤醒率测试 |
| [docs/architecture.md](docs/architecture.md) | 启动与自愈流程、后台进程隔离与共享服务、Activities 概览与多屏工作区设计 |
| [docs/theme-and-ui.md](docs/theme-and-ui.md) | 上游 GNOME 主题双 CSS 管线、构建期样式检查与动效规范 |
| [docs/dev-channel.md](docs/dev-channel.md) | 开发者模式、Looking Glass、`winome-ctl` 协议与自动化测试 |
| [docs/plugin-development.md](docs/plugin-development.md) | 第三方插件与扩展开发手册（槽位、组件、折叠菜单与宿主事件） |
| [docs/pitfalls.md](docs/pitfalls.md) | Win32 / GTK4 / GCC LTO 工程约束与踩坑记录 |
| [docs/roadmap.md](docs/roadmap.md) & [docs/long-term-plan.md](docs/long-term-plan.md) | P0–P5 交付记录与四阶段长期规划（Shell → 性能优化 → 文件管理器 → 设置中心） |

---

## 开源许可与致谢

- 本项目基于 **`GPL-2.0-only`** 开源，详见 [LICENSE](LICENSE) 与 [THIRD-PARTY-NOTICES](THIRD-PARTY-NOTICES)。
- 视觉样式与交互设计致敬并对照上游 [GNOME Shell](https://gitlab.gnome.org/GNOME/gnome-shell)；非阻塞任务栏抑制方案参考了 [Seelen-UI](https://github.com/eythaann/Seelen-UI)。
