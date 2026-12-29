# 开发环境与构建指南 (Windows / MSYS2 UCRT64)

WINOME 在 Windows 下使用 MSYS2（UCRT64 工具链 + GTK4）进行开发与构建。下文路径示例以 `<MSYS2_ROOT>`（默认通常为 `C:\msys64`，可按实际安装盘符调整）表示 MSYS2 安装根目录。

## 参考工具链版本

| 工具 | 参考版本（随 MSYS2 UCRT64 滚动跟踪） | UCRT64 路径 |
|------|----------|-------------|
| GTK4 | 4.22.4 / 4.24.2+（无需锁版，双分支均支持 DComp） | `<MSYS2_ROOT>\ucrt64` |
| libadwaita | 1.10.0+（供独立 `winome-settings.exe` 使用） | `<MSYS2_ROOT>\ucrt64` |
| GCC | 16.2.0 | `<MSYS2_ROOT>\ucrt64\bin\gcc.exe` |
| Meson | 1.12.1 | `<MSYS2_ROOT>\ucrt64\bin\meson.exe` |
| Ninja | 1.13.2 | `<MSYS2_ROOT>\ucrt64\bin\ninja.exe` |
| pkg-config | 3.0.11 | `<MSYS2_ROOT>\ucrt64\bin\pkg-config.exe` |
| Python 3 | 3.12+ | `<MSYS2_ROOT>\ucrt64\bin\python3.exe` |

### 推荐环境变量

- `MSYS2_ROOT=<MSYS2_ROOT>`（如 `C:\msys64`）
- `MSYSTEM=UCRT64`
- `XDG_DATA_DIRS=<MSYS2_ROOT>\ucrt64\share`

### 依赖包安装

```bash
pacman -S mingw-w64-ucrt-x86_64-gtk4 mingw-w64-ucrt-x86_64-libadwaita \
          mingw-w64-ucrt-x86_64-pkgconf mingw-w64-ucrt-x86_64-meson \
          mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-gcc \
          mingw-w64-ucrt-x86_64-python mingw-w64-ucrt-x86_64-libepoxy \
          mingw-w64-ucrt-x86_64-librsvg mingw-w64-ucrt-x86_64-sqlite3 \
          mingw-w64-ucrt-x86_64-adwaita-icon-theme mingw-w64-ucrt-x86_64-make
```

### 调用方式

推荐在 MSYS2 UCRT64 终端内开发（`<MSYS2_ROOT>\msys2.exe` 或 `msys2_shell.cmd -ucrt64`）。

在 PowerShell 中调用时，`gcc` 直调可能无法定位 `cc1`，请使用 bash 包装（将 `<MSYS2_ROOT>` 替换为实际路径，例如 `C:\msys64`）：

```powershell
C:\msys64\usr\bin\bash.exe -lc 'export PATH=/ucrt64/bin:$PATH && ...'
```

---

## 构建方案（`build.sh`）

<!-- excerpt:start -->
如果你想从源码编译或参与开发，只需准备 Windows 下的 MSYS2（UCRT64 + GTK4）环境，运行仓库根目录的 `./build.sh release` 即可一键编译约 6.2 MB 的发布版主程序，并可通过 `./package.sh` 直接打出完整绿色便携包。
<!-- excerpt:end -->

仓库根目录即 Meson 主工程目录，统一使用根目录的交互式构建脚本 [build.sh](../build.sh)：

```bash
./build.sh                  # 交互式菜单（支持按 v 设置版本号）
./build.sh release          # 生产：release + LTO + NDEBUG -> build-release/bin/
./build.sh release --no-package # 跳过便携包目录同步（CI 单独打包时使用）
./build.sh release -v 0.5.0 # 手动指定版本号（也可通过环境变量 WINOME_VERSION=0.5.0）
./build.sh test             # 测试：debugoptimized         -> build/bin/（若运行中为时间戳版本，自动优雅关闭、重编并热重启）
./build.sh debug            # 调试：-O0 -g                 -> build-debug/bin/
./build.sh run              # 运行最近构建的 winome.exe
./build.sh clean            # 清理全部构建目录
```

> **统一运行产物目录与自动热替换**：所有运行时可执行文件（`winome.exe`、`winome-worker.exe`、`winome-settings.exe`、`winome-ctl.exe`）统一输出到 `build*/bin/`（与便携包同级结构一致，确保壳层直启同目录 `winome-settings.exe` 与 `winome-worker.exe`）。本地执行 `./build.sh` 时，[tools/dev-hotswap.py](../tools/dev-hotswap.py) 会自动检测运行中的时间戳版本 `winome.exe`，在构建前优雅停止释放文件锁，构建完成后自动经 Explorer 交接重启新版本。

**版本号同步机制**：
- **本地默认（无固定版本号）**：未指定 `-v` / `--version` 或 `WINOME_VERSION` 时，由 `tools/resolve-version.py` 自动生成当前时间戳（`YYYYMMDD-HHMMSS`），因此本地每次构建都会得到新的构建号。
- **手动指定**：通过 `./build.sh <方案> -v <version>`、`./package.sh --version <version>` 或 `meson setup -Dwinome_version=<version>` 传入，允许任意语义化/自定义版本（可选前导 `v` 自动剥离，例如 `v0.4.0` → `0.4.0`）。
- **GitHub 自动注入**：`.github/workflows/ci.yml` 在分支/PR 构建时解析一次时间戳写入 `WINOME_VERSION`，测试与发布两套构建共用同一版本；`v*` 标签触发 `.github/workflows/release.yml` 时，工作流会 checkout 该标签、剥离 `v` 前缀并把标签版本注入 `WINOME_VERSION`；`workflow_dispatch` 也可手动传入 `tag`。
- **全链路同步位置**：`winome-version.h`、`winome.exe` / `winome-worker.exe` / `winome-settings.exe` / `winome-ctl.exe` 的 Win32 PE `VERSIONINFO` 资源、`--version` CLI 输出、IPC `ping` / `status` JSON、`Settings -> System -> About`、排障压缩包 `system-info.txt` 以及便携包 `VERSION.txt` / `README.txt`。
- **自动校验**：`package.sh`（`./build.sh release` 的打包步骤）在生成 zip 前会自动调用 `tools/check-version-sync.sh <version>`，逐项比对头文件、全部 4 个 EXE（`winome.exe` / `winome-ctl.exe` / `winome-worker.exe` / `winome-settings.exe`）的 PE 资源与 `--version` CLI 输出及便携包元数据；CI 的两个 workflow 在打包后也执行同一脚本，任意位置不一致即失败。也可手动运行：
  ```bash
  bash tools/check-version-sync.sh 0.4.0
  bash tools/check-version-sync.sh 20261129-041103
  ```

| 方案 | 配置 | 构建目录 | 实测产物基线 | 说明 |
|------|------|----------|--------------|------|
| `release` | `release` + LTO + `NDEBUG` | `build-release/` | ~6.2MB | 最小体积、最快指令 |
| `test` | `debugoptimized` | `build/` | ~85MB | 项目默认，保留 `g_print` 诊断日志、断言与完整调试符号 |
| `debug` | `debug` (`-O0 -g`) | `build-debug/` | — | GDB 友好 |

三方案使用**独立构建目录**，切换互不触发重编；LTO 安全（COM 接口走运行时 `vcall` 裸函数指针，链接器无法去虚拟化）。

### 官网版本注入（GitHub Pages）

线上站点 `https://aoe20000.github.io/WINOME/` 的顶栏版本标签（`docs/index.html` 中的 `#brandVersionTag`）与构建版本使用同一套解析逻辑：

- **部署时注入**：[.github/workflows/pages.yml](../.github/workflows/pages.yml) 先把 `docs/` 复制到 `_site/`，再调用 [.github/scripts/inject-site-version.py](../.github/scripts/inject-site-version.py) 把标签改写为 `v<version>`；`docs/index.html` 中的静态值仅作为分支 Pages / 本地直接打开的兜底。
- **版本来源**：`release: published` 事件取 `github.event.release.tag_name`；`v*` 标签推送取 `github.ref_name`；`docs/**` 推送或手动触发时优先取 `git tag -l 'v*' --sort=-v:refname | head -n 1`（按语义版本号最高 `v*` 标签，为空时再回退 `git describe --tags --abbrev=0`）。以上都交给 `resolve-version.py` 去 `v` 前缀后处理，仓库没有标签时显示 `dev`。
- **触发时机**：`docs/**` 变更推送到 `main`、`v*` 标签推送（发布主路径）、GitHub Release 发布、`workflow_dispatch` 手动触发。注意：由 `GITHUB_TOKEN` 自动创建的 Release 不会再触发下游工作流，因此站点版本跟随发布的主路径是标签推送。
- **一次性设置**：仓库 `Settings -> Pages -> Build and deployment -> Source` 需要选择 **GitHub Actions**（尚未启用 Pages 时先启用）；同时 `Settings -> Environments -> github-pages -> Deployment branches and tags` 需要允许 `main` 分支与 `v*` 标签，否则标签触发的部署会被环境保护规则拒绝。若仍是分支部署，工作流会检测到并在日志中给出 notice 后跳过部署（不会失败）；切换后手动运行一次该工作流即可发布。
- **本地预览注入效果**：
  ```bash
  cp -R docs /tmp/winome-site
  python3 .github/scripts/inject-site-version.py /tmp/winome-site/index.html v0.4.0
  ```

### 单元测试、样式检查与便携打包

```bash
# 运行全部 7 项测试（version-resolver / font-lib-standalone / dev-hotswap / settings-license-guard / settings-smoke / css-converter / unit-tests）
meson test -C build --print-errorlogs
meson test -C build-release --print-errorlogs

# 检查 GTK4 CSS 控件类覆盖率（注意 CSS 文件在前、源码列表在后）
python3 tools/check-widget-classes.py build/src/theme/gnome-shell-gtk4.css src/*.cpp

# 打包自包含便携目录与 zip 安装包（输出至 dist/）
./package.sh            # 会先执行 ./build.sh release
./package.sh --no-build # 直接复用现有 release 产物
```

#### ETW / WPR 空闲唤醒率外部基准脚本

[tools/bench-idle-wakeups.ps1](../tools/bench-idle-wakeups.ps1) 配合自定义 WPR 配置 [tools/winome-idle-wakeup.wprp](../tools/winome-idle-wakeup.wprp) 用于量化静置状态下 `winome.exe` 与三域 `winome-worker.exe` 的线程上下文切换（唤醒/秒）、CPU 占比、内存与 GDI/USER 句柄增量：

```powershell
# 自动模式：管理员权限下使用系统内置 wpr.exe + tracerpt.exe 采集内核 CSwitch/ReadyThread ETW，
# 非管理员环境自动回退至 Win32_PerfRawData_PerfProc_Thread 累计上下文切换计数器
powershell -ExecutionPolicy Bypass -File tools\bench-idle-wakeups.ps1 -DurationSec 30 -OutJson bench.json

# 显式指定 Verbose 模式（含堆栈与 DWM/Win32k 帧节拍事件，保留 .etl 供 WPA 分析，需管理员权限）
powershell -ExecutionPolicy Bypass -File tools\bench-idle-wakeups.ps1 -Mode etw -ProfileDetail Verbose -KeepEtl
```

`package.sh` 会自动收集 `winome.exe`、`winome-worker.exe`、`winome-settings.exe`、`winome-ctl.exe`、GLib 辅助程序（`gdbus.exe`、`gspawn-win64-helper*.exe`）、`ldd` 递归闭包分析出的 `/ucrt64/bin/*.dll`（含 `libadwaita-1-0.dll`）、`gdk-pixbuf` loaders（含 `pixbufloader_svg.dll`）与 `loaders.cache`、`gschemas.compiled`、`Adwaita` symbolic/scalable 图标、`etc/fonts/`、许可声明与 `restore-taskbar.bat` 急救脚本，输出到 `dist/WINOME-portable/` 与 `dist/WINOME-win64-portable.zip`。

自动化流水线配置见 [.github/workflows/ci.yml](../.github/workflows/ci.yml) 与 [.github/workflows/release.yml](../.github/workflows/release.yml)，两者共享同一个可复用工作流 [.github/workflows/_build-win64.yml](../.github/workflows/_build-win64.yml)，在 `windows-latest` + `msys2/setup-msys2@v2`（`UCRT64`、`update: true` 滚动跟踪，不锁 GTK 旧版并在 Step Summary 输出实际解析的工具链版本）上依次执行 `test` 构建、单元测试、样式类检查、`release --no-package` 构建、双向 Plan 2B DLL 导入防火墙、校验和生成与发布版打包验证；`release.yml` 仅在独立的 `publish-release` 任务中声明 `contents: write` 权限并发布 GitHub Release。

### 手动调用 Meson / Ninja

手动构建（等价于 `test` 方案，且需显式带上 ASCII 临时目录环境变量）：

```bash
export PATH=/ucrt64/bin:$PATH
export TMP='C:\tmp_winome' TEMP='C:\tmp_winome' TMPDIR='C:\tmp_winome'
mkdir -p /c/tmp_winome
meson setup build
ninja -C build
./build/bin/winome.exe   # 需管理员权限运行
```

> Meson 1.12 下若执行 `meson setup --reconfigure`，必须在仓库根目录传相对 builddir（如 `build`）；传绝对路径可能将 builddir 误判为 sourcedir 而失败。

---

## 已知构建问题与对策

### 1. `gcc-ar` 覆盖静态库静默失败

- **现象**：`ninja` 报 `FAILED: [code=1] st-compat/libstcompat.a`，没有任何 stderr 输出，构建立即中止。
- **原因**：在中文用户名路径环境下，`gcc-ar` 覆盖已存在的 `libstcompat.a` 时静默返回 1（逐个 `.obj` 归档均成功，仅覆盖目标 `.a` 时失败；正常归档约 1.4MB，损坏时常见仅十余 KB）。
- **对策**：`build.sh` 每次执行 `ninja` 前通过 `clean_stale_static_lib()` 仅在 `st-compat/libstcompat.a` 异常偏小（< 4 KB，正常 thin archive 约 14 KB）或头部损坏，或 `st-compat` 源码/对象比其更新时才自动删除重建，从而避免无改动时触发整个主题 CSS 与资源链重编；手动执行 `ninja` 遇到同样报错时先执行 `rm build*/st-compat/libstcompat.a` 再重编。

### 2. LTO 链接临时路径失败与并行 LTO（仅 `release` 方案）

- **现象**：
  ```text
  lto1.exe: fatal error: could not open symbol resolution file: No such file or directory
  lto-wrapper.exe: fatal error: cc returned 1 exit status
  ```
- **原因**：LTO 链接时 GCC 将临时目录原样传给原生 `collect2.exe` / `lto1.exe`，后者按 **Win32 路径**解析。MSYS 风格的 `/tmp` 在中文用户名下无法解析。该问题仅影响 `b_lto=true` 的 `release` 方案，`test`（`debugoptimized`）不走 LTO。
- **对策**：`TMP` / `TEMP` / `TMPDIR` 必须设为 **Windows 绝对 ASCII 路径**。若仅单盘或非 `E:` 环境使用 `./build.sh`，请通过 `WINOME_TMP` 覆盖（脚本默认指向 `E:\tmp_winome`）：
  ```bash
  WINOME_TMP='C:\tmp_winome' ./build.sh release
  ```
- **并行 LTO 说明**：`build.sh release` 已通过 `-Db_lto_threads` 启用多线程 LTO（GCC 传参 `-flto=<nproc>`），但 MinGW GCC 的 `lto-wrapper.exe` 依赖 `PATH` 上存在 `mingw32-make` 或 `make` 才能并发执行 LTRANS 阶段；未安装 `mingw-w64-ucrt-x86_64-make` 时会退回串行编译并提示 `using serial compilation of ... LTRANS jobs`。

### 3. 链接失败伪像：运行中进程占用 `winome.exe`

- **现象**：`collect2.exe: error: ld returned 1 exit status`，且没有任何 undefined symbol。
- **原因**：正在运行的 `winome.exe` 实例锁住了输出文件。
- **对策**：重新链接前先退出正在运行的 `winome.exe`。

### 4. GCC 全程序 LTO `-Wstringop-overread` 误报

- **说明**：`src/overview-dash.cpp` 的 `window_exe_path()` 曾因 `return L""` 在完整 LTO 内联链下触发 `-Wstringop-overread`（单文件编译不复现），已改为 `return {}` 消除。
