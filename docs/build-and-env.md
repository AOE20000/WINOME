# 开发环境与构建指南 (Windows / MSYS2 UCRT64)

WINOME 在 Windows 下使用 MSYS2（UCRT64 工具链 + GTK4）进行开发与构建。下文路径示例以 `<MSYS2_ROOT>`（默认通常为 `C:\msys64`，可按实际安装盘符调整）表示 MSYS2 安装根目录。

## 参考工具链版本

| 工具 | 参考版本 | UCRT64 路径 |
|------|----------|-------------|
| GTK4 | 4.22.4 | `<MSYS2_ROOT>\ucrt64` |
| GLib | 2.90.2 | `<MSYS2_ROOT>\ucrt64` |
| GCC | 16.2.0 | `<MSYS2_ROOT>\ucrt64\bin\gcc.exe` |
| Meson | 1.12.1 | `<MSYS2_ROOT>\ucrt64\bin\meson.exe` |
| Ninja | 1.13.2 | `<MSYS2_ROOT>\ucrt64\bin\ninja.exe` |
| pkg-config | 3.0.11 | `<MSYS2_ROOT>\ucrt64\bin\pkg-config.exe` |
| sassc | 3.6.2 | `<MSYS2_ROOT>\ucrt64\bin\sassc.exe` |

权威清单是仓库根目录的 `toolchain-baseline.txt`（逐包精确版本）。校验当前环境是否匹配：

```bash
WINOME/tools/check-toolchain-baseline.sh          # 不匹配则 exit 1
WINOME/tools/check-toolchain-baseline.sh --print  # 升级后重新生成基线
```

CI 与 Release 两个 workflow 都会在编译前执行该校验。**这不是形式主义**：`msys2/setup-msys2` 的 `update: false` 并不锁定版本，只是跳过 `pacman -Syu`、沿用 runner 镜像里缓存的包，因此 GTK 版本会随 GitHub 刷新镜像而静默漂移。

> **为什么必须锁 GTK 版本**
>
> 2026-12 曾出现「自动构建与本地构建表现不一致」：CI 用的是 runner 镜像里的 GTK 4.24.1，本地是 4.22.4。GTK 4.24.0 / 4.24.1 带一个 Win32 输入法 use-after-free（[GNOME/gtk!10411](https://gitlab.gnome.org/GNOME/gtk/-/merge_requests/10411)）：display 级的 IME 消息过滤器在 `focus_in()` 里以裸 `GtkIMContextIME` 指针注册，却只在 `focus_out()` 移除、`dispose()` 从不清除。上下文在聚焦状态下被销毁后，下一条 Win32 消息就会解引用已释放内存。
>
> 症状：日志中成片 `gtk_im_context_ime_message_filter: assertion 'GTK_IS_IM_CONTEXT_IME (data)' failed`，随后在 `libgtk-4-1.dll` 的固定地址崩溃（`0xC0000005`）。同一份源码，本地构建（GTK 4.22.4）完全正常，CI 构建（GTK 4.24.1）必崩——**与 `test`/`release`、LTO、NDEBUG 全都无关**。
>
> 该回归由 `6eb5c1b7`（2026-06-27）引入，只进入 `gtk-4-24` 与 `main` 分支。**GTK 4.22.4 发布于 2026-04-29，早于该提交，从未存在此缺陷**——实测 8 个 4.22.4 会话、6777 行日志，IME 断言与 fatal 均为 0。
>
> **基线最终定在 4.22.4，而不是修好崩溃的 4.24.2**，因为 4.24.2 引入了严重的帧调度回归。同一二进制、同一台机器、同一套 overview 开合序列实测：
>
> | 配置 | 掉帧率 | 平均帧 |
> |------|--------|--------|
> | GTK 4.22.4 + `full-redraw` | **0.00%** | **16.67 ms**（完美 60fps） |
> | GTK 4.24.2 + `partial-redraw` | 27.60% | 22.00 ms |
> | GTK 4.24.2 + `full-redraw` | 33.33% | 23.15 ms |
>
> 原因是 GTK 4.23 起的 frameclock 重构在本工程的 cairo + `GDK_WIN32_FORCE_DCOMP=1` + `full-redraw` 组合下适得其反；我们自身的绘制耗时并未变差（`tick_max` 反而下降）。4.22.4 同时满足「无崩溃」与「满帧」，因此是当前唯一正确选择。细节见 [pitfalls.md](pitfalls.md) 第 6.7 节。
>
> ⚠️ **不要为了性能删除 `GSK_DEBUG=full-redraw`**：它规避的是另一个 DXGI dirty-rect 冻结缺陷（`gdkcairocontext-win32.c:285`），4.24 分支至今未修，关掉会换来随机冻结。
>
> 便携包内附 `DEPENDENCIES.txt`，记录实际打包进去的 GTK/GLib 等库版本与全部 DLL 的 SHA256——出问题时先看这个文件，不必再从 minidump 的模块表反查。

### 推荐环境变量

- `MSYS2_ROOT=<MSYS2_ROOT>`（如 `C:\msys64`）
- `MSYSTEM=UCRT64`
- `XDG_DATA_DIRS=<MSYS2_ROOT>\ucrt64\share`

### 依赖包安装

```bash
pacman -S mingw-w64-ucrt-x86_64-gtk4 mingw-w64-ucrt-x86_64-pkgconf \
          mingw-w64-ucrt-x86_64-meson mingw-w64-ucrt-x86_64-ninja \
          mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-libepoxy \
          mingw-w64-ucrt-x86_64-librsvg mingw-w64-ucrt-x86_64-sqlite3 \
          mingw-w64-ucrt-x86_64-adwaita-icon-theme \
          mingw-w64-ucrt-x86_64-make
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
如果你想从源码编译或参与开发，只需准备 Windows 下的 MSYS2（UCRT64 + GTK4）环境，运行仓库根目录的 `./build.sh release` 即可一键编译约 4.8 MB 的发布版程序，并可通过 `./WINOME/package.sh` 直接打出完整绿色便携包。
<!-- excerpt:end -->

WINOME 主工程在 `WINOME/` 目录下，统一使用仓库根目录的交互式构建脚本 [build.sh](../build.sh)：

```bash
./build.sh                  # 交互式菜单（支持按 v 设置版本号）
./build.sh release          # 生产：release + LTO + NDEBUG -> WINOME/build-release/
./build.sh release -v 0.4.0 # 手动指定版本号（也可通过环境变量 WINOME_VERSION=0.4.0）
./build.sh test             # 测试：debugoptimized         -> WINOME/build/
./build.sh debug            # 调试：-O0 -g                 -> WINOME/build-debug/
./build.sh run              # 运行最近构建的 winome.exe
./build.sh clean            # 清理全部构建目录
```

**版本号同步机制**：
- **本地默认（无固定版本号）**：未指定 `-v` / `--version` 或 `WINOME_VERSION` 时，由 `WINOME/tools/resolve-version.py` 自动生成当前时间戳（`YYYYMMDD-HHMMSS`），因此本地每次构建都会得到新的构建号。
- **手动指定**：通过 `./build.sh <方案> -v <version>`、`./WINOME/package.sh --version <version>` 或 `meson setup -Dwinome_version=<version>` 传入，允许任意语义化/自定义版本（可选前导 `v` 自动剥离，例如 `v0.4.0` → `0.4.0`）。
- **GitHub 自动注入**：`.github/workflows/ci.yml` 在分支/PR 构建时解析一次时间戳写入 `WINOME_VERSION`，测试与发布两套构建共用同一版本；`v*` 标签触发 `.github/workflows/release.yml` 时，工作流会 checkout 该标签、剥离 `v` 前缀并把标签版本注入 `WINOME_VERSION`；`workflow_dispatch` 也可手动传入 `tag`。
- **全链路同步位置**：`winome-version.h`、`winome.exe` 与 `winome-ctl.exe` 的 Win32 PE `VERSIONINFO` 资源（FileVersion/ProductVersion 数值与字符串）、`winome.exe --version` / `winome-ctl.exe --version`、IPC `ping` / `status` JSON、`Settings -> About`、排障压缩包 `system-info.txt` 以及便携包 `VERSION.txt` / `README.txt`。
- **自动校验**：`WINOME/package.sh`（`./build.sh release` 的打包步骤）在生成 zip 前会自动调用 `WINOME/tools/check-version-sync.sh <version>`，逐项比对头文件、两个 EXE 的 PE 资源、两个 CLI 输出与便携包元数据；CI 的两个 workflow 在打包后也执行同一脚本，任意位置不一致即失败。也可手动运行：
  ```bash
  bash WINOME/tools/check-version-sync.sh 0.4.0
  bash WINOME/tools/check-version-sync.sh 20261129-041103
  ```

| 方案 | 配置 | 构建目录 | 实测产物基线 | 说明 |
|------|------|----------|--------------|------|
| `release` | `release` + LTO + `NDEBUG` | `WINOME/build-release/` | ~4.8MB | 最小体积、最快指令 |
| `test` | `debugoptimized` | `WINOME/build/` | ~43MB | 项目默认，保留 `g_print` 诊断日志与断言 |
| `debug` | `debug` (`-O0 -g`) | `WINOME/build-debug/` | — | GDB 友好 |

三方案使用**独立构建目录**，切换互不触发重编；LTO 安全（COM 接口走运行时 `vcall` 裸函数指针，链接器无法去虚拟化）。

### 官网版本注入（GitHub Pages）

线上站点 `https://aoe20000.github.io/WINOME/` 的顶栏版本标签（`docs/index.html` 中的 `#brandVersionTag`）与构建版本使用同一套解析逻辑：

- **部署时注入**：[.github/workflows/pages.yml](../.github/workflows/pages.yml) 先把 `docs/` 复制到 `_site/`，再调用 [.github/scripts/inject-site-version.py](../.github/scripts/inject-site-version.py) 把标签改写为 `v<version>`；`docs/index.html` 中的静态值仅作为分支 Pages / 本地直接打开的兜底。
- **版本来源**：`release: published` 事件取 `github.event.release.tag_name`；`v*` 标签推送取 `github.ref_name`；`docs/**` 推送或手动触发时取 `git describe --tags --abbrev=0`（最近可达标签）。以上都交给 `resolve-version.py` 去 `v` 前缀后处理，仓库没有标签时显示 `dev`。
- **触发时机**：`docs/**` 变更推送到 `main`、`v*` 标签推送（发布主路径）、GitHub Release 发布、`workflow_dispatch` 手动触发。注意：由 `GITHUB_TOKEN` 自动创建的 Release 不会再触发下游工作流，因此站点版本跟随发布的主路径是标签推送。
- **一次性设置**：仓库 `Settings -> Pages -> Build and deployment -> Source` 需要选择 **GitHub Actions**（尚未启用 Pages 时先启用）；同时 `Settings -> Environments -> github-pages -> Deployment branches and tags` 需要允许 `main` 分支与 `v*` 标签，否则标签触发的部署会被环境保护规则拒绝。若仍是分支部署，工作流会检测到并在日志中给出 notice 后跳过部署（不会失败）；切换后手动运行一次该工作流即可发布。
- **本地预览注入效果**：
  ```bash
  cp -R docs /tmp/winome-site
  python3 .github/scripts/inject-site-version.py /tmp/winome-site/index.html v0.4.0
  ```

### 单元测试、样式检查与便携打包

```bash
# 运行单元测试（winome:unit-tests）与 CSS 转换测试（winome:css-converter）
meson test -C WINOME/build --print-errorlogs
meson test -C WINOME/build-release --print-errorlogs

# 检查 GTK4 CSS 控件类覆盖率（注意 CSS 文件在前、源码列表在后）
python3 WINOME/tools/check-widget-classes.py WINOME/build/src/theme/gnome-shell-gtk4.css WINOME/src/*.cpp

# 打包自包含便携目录与 zip 安装包（输出至 WINOME/dist/）
./WINOME/package.sh            # 会先执行 ./build.sh release
./WINOME/package.sh --no-build # 直接复用现有 release 产物
```

`WINOME/package.sh` 会自动收集 `winome.exe`、GLib 辅助程序（`gdbus.exe`、`gspawn-win64-helper*.exe`）、`ldd` 递归闭包分析出的 `/ucrt64/bin/*.dll`、`gdk-pixbuf` loaders（含 `pixbufloader_svg.dll`）与 `loaders.cache`、`gschemas.compiled`、`Adwaita` symbolic/scalable 图标、`etc/fonts/`、许可声明与 `restore-taskbar.bat` 急救脚本，输出到 `WINOME/dist/WINOME-portable/` 与 `WINOME/dist/WINOME-win64-portable.zip`。

自动化流水线配置见 [.github/workflows/ci.yml](../.github/workflows/ci.yml)，在 `windows-latest` + `msys2/setup-msys2@v2`（`UCRT64`）上依次执行 `test` 构建、单元测试、样式类检查、`release` 构建与发布版打包验证。

### 手动调用 Meson / Ninja

手动构建（等价于 `test` 方案，且需显式带上 ASCII 临时目录环境变量）：

```bash
export PATH=/ucrt64/bin:$PATH
export TMP='C:\tmp_winome' TEMP='C:\tmp_winome' TMPDIR='C:\tmp_winome'
mkdir -p /c/tmp_winome
cd WINOME
meson setup build
ninja -C build
./build/src/winome.exe   # 需管理员权限运行
```

> Meson 1.12 下若执行 `meson setup --reconfigure`，必须先 `cd WINOME` 并传相对 builddir（如 `build`）；传绝对路径可能将 builddir 误判为 sourcedir 而失败。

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

- **说明**：`WINOME/src/overview-dash.cpp` 的 `window_exe_path()` 曾因 `return L""` 在完整 LTO 内联链下触发 `-Wstringop-overread`（单文件编译不复现），已改为 `return {}` 消除。
