<div align="center">

# WINOME

**使用 GTK4 原生构建的 WINDOWS GNOME 桌面环境**

<img width="1920" height="1080" alt="WINOME 桌面与 Activities 概览实景" src="docs/最新状态.png" />

</div>

---

## 常用快捷方式

| 按键 / 手势 | 行为 |
|---|---|
| **`Win / 左上角热角`** | 打开 / 打开 GNOME 概览 |
| **`Win` × 2**（550ms 内双击） | 打开 应用网格 |
| **`Win + Tab / Ctrl + ESC`** | 打开 Windows 开始菜单 |
| **`Win + PgUp / PgDn`** | 切换上一个 / 下一个工作区 |
| **`Win + Shift + PgUp / PgDn`** | 将当前窗口移至相邻工作区并跟随切换 |
| **`Alt + F2`** | 打开 GNOME 运行弹窗（`Ctrl+Enter` 启动终端置顶；开发者模式下支持 `lg` / `rt` / `r`） |
| **`Win + X`** | 打开 GNOME 风格电源与系统快捷菜单（可在设置中切换回原生菜单） |
| **`Shift + 滚轮 / 双指滑动`**（概览内） | 预览多屏工作区，点击窗口移动到当前屏幕 |
---

## 从源码构建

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
├── settings/       # GNOME 设置（winome-settings.exe：Medium IL，GTK4 + libadwaita）
├── fonts/          # 跨进程隔离字体库（libwinome-fonts：默认 Windows 原生字体，可选 Adwaita Sans）
├── i18n/           # 国际化静态库（libwinome-i18n，供外壳与设置共用）
├── worker/         # 后台进程（winome-worker.exe：系统状态、资源管理器交互、媒体索引与共享服务）
├── ctl/            # 命令行工具（winome-ctl.exe：状态查看、调试指令与后台服务直连）
├── st-compat/      # GNOME St CSS 样式解析引擎
├── tests/          # 单元测试、独立设置冒烟/许可证门禁与 CSS 转换测试
├── tools/          # CSS 转换与检查脚本、版本号同步、热替换脚本与空闲唤醒率测试脚本
├── examples/       # 插件示例（sysmon-sample）
├── docs/           # 技术文档与项目官网静态站点
├── extracted/      # 上游 GNOME Shell 样式与算法参考
├── build.sh        # 多方案构建脚本（release / test / debug，统一输出至 build*/bin/）
└── package.sh      # 便携版打包脚本
```

完整文档见 [**docs/README.md**](docs/README.md)：

| 文档 | 内容说明 |
|---|---|
| [docs/build-and-env.md](docs/build-and-env.md) | 搭建 MSYS2 UCRT64 环境、构建打包、版本号同步与空闲唤醒率测试 |
| [docs/architecture.md](docs/architecture.md) | 启动与自愈流程、后台进程隔离与共享服务、Activities 概览与多屏工作区设计 |
| [docs/theme-and-ui.md](docs/theme-and-ui.md) | 上游 GNOME 主题双 CSS 管线、构建期样式检查与动效规范 |
| [docs/dev-channel.md](docs/dev-channel.md) | 开发者模式、Looking Glass、`winome-ctl` 协议与自动化测试 |
| [docs/plugin-development.md](docs/plugin-development.md) | 第三方插件与扩展开发手册（槽位、组件、折叠菜单与宿主事件） |
| [docs/pitfalls.md](docs/pitfalls.md) | Win32 / GTK4 / GCC LTO 工程约束与踩坑记录 |
| [docs/long-term-plan.md](docs/long-term-plan.md) | 长期规划 |

---

## 开源许可与致谢

- 本项目基于 **`GPL-2.0-only`** 开源，详见 [LICENSE](LICENSE) 与 [THIRD-PARTY-NOTICES](THIRD-PARTY-NOTICES)。

- [GNOME  Shell](https://gitlab.gnome.org/GNOME/gnome-shell)
- [Seelen-UI](https://github.com/eythaann/Seelen-UI)。
- [WinRust](https://github.com/Lemxy/WinRust)