# 开发备忘、硬约束与已踩坑点

本文汇总开发过程中沉淀的不可退让硬约束、Win32/GTK4/CSS 踩坑记录及明确暂缓的功能评估结论。

---

## 1. 工程硬约束（已踩深坑，勿回退）

1. **VD COM 必须走裸 vtable 函数指针**：GCC `-O2` 会对纯虚接口做去虚拟化，将调用替换为 `__cxa_pure_virtual`，MinGW 链接器将该弱符号解析到非法地址导致运行时 `SIGSEGV`。
2. **VD COM 只在一个专用工作线程调用**：主线程等待完成并设置 `8s` 超时，超时后永久禁用 VD 模块并降级单工作区，绝不冻结 UI。
3. **VD 枚举必须先于查当前桌面**：Windows 11 22621 上直接先调 `GetCurrentDesktop` 会使 explorer 服务挂起。
4. **VD 槽位布局兼容 22621 与 24H2**：两者接口 IID 相同（`53F5CA0B`），24H2 在 slot 10 插入了新方法导致其后槽位全部 `+1`；仅使用偏移区前的稳定槽位（`GetDesktops` / `GetCurrentDesktop` / `SwitchDesktop` + `GetAt`），绝不直接调用 `find_desktop`。
5. **动画必须走帧时钟**：使用 `gtk_widget_add_tick_callback` 对齐 vblank，不用固定 16ms `g_timeout_add`。
6. **z-order 重排必须有漂移门控**：重断言前先用 `zorder_drifted()` 检查 `popover > panel > chrome > overview` 链，链路完整即跳过 `SetWindowPos`，避免无谓的 `WM_NCCALCSIZE` 往返。
7. **无 GTK 主题环境下控件自绘**：`GtkScale` 等依赖系统 GTK 主题的控件在本环境会退化失效，使用自绘（如 `WinomeQuickSlider`）而非尝试更换 GTK 主题。
8. **按钮必须关闭点击聚焦**：`gtk_widget_set_focus_on_click(FALSE)`，避免 `:focus` 与 `:hover` 共用高亮导致点击后高亮粘滞。
9. **高频路径重绘守卫**：图标刷新前检查名称是否变化（`set_icon_name_if_changed`）；纯透明度渐变帧跳过 `gtk_fixed_move`，避免触发无意义容器 relayout。
10. **启动关键路径避开 COM**：VD 首次枚举延后 1.5s–2s、壳层窗口 pin 延后 3s，防止低完整性下 explorer RPC 死锁卡住启动。
11. **异步超时任务禁止捕获栈引用**：带超时的后台任务（如 `winrt-bridge.cpp`、8s 超时的 `virtual-desktop.cpp`）若主线程先返回，栈引用立即悬空——状态/任务体必须使用 `std::shared_ptr` 托管。
12. **键盘钩子禁止同步调用 Explorer COM**：`WH_KEYBOARD_LL` 超时会触发 Windows 自动摘钩；`Win(+Shift)+PageUp/PageDown` 等跨桌面快捷键必须投递到持久化 `HotkeyWorker` 线程异步执行。
13. **避免已弃用 GTK4 纹理 API**：GTK 4.10+ 在 `warning_level=2` 下会对 `gdk_texture_new_for_pixbuf` 触发 `-Wdeprecated-declarations`，解码像素应直接使用 `gdk_pixbuf_get_pixels` + `g_bytes_new` + `gdk_memory_texture_new`。
14. **Plan 2B 宿主 / Worker DLL 导入防火墙**：`winome.exe` 严禁静态导入 `sqlite3`/`powrprof`/`wininet`/`bcrypt`/`wbem`/`hid.dll`，`winome-worker.exe` 严禁导入任何 GTK/GLib/Cairo/Pango/Fontconfig/Epoxy DLL；校验时需先用 `objdump -p ... | Select-String 'DLL Name:'` 过滤导入表，避免 C++ `__glibcxx` 符号误报。
15. **运行期 `SPI_SETWORKAREA` 必须传 `fWinIni = 0`**：运行期间若带 `SPIF_SENDCHANGE` 广播 `WM_SETTINGCHANGE`，会同步触发已隐藏的 `Shell_TrayWnd` 立即反手将工作区重置回 `(0,0,W,H)`，陷入 8 秒 `[workarea] backoff active` 乒乓风暴（仅在启动恢复与退出还原原生桌面时允许传 `SPIF_SENDCHANGE`）。
16. **GTK 主线程禁止同步调用 `SHAppBarMessage` 与 `vd::move_windows_batch`**：Explorer 切换幻灯片壁纸期间其主 UI 线程会持锁阻塞 1.0–1.4s；任何主线程同步 `SHAppBarMessage` 或同步等待 `MoveViewToDesktop` 都会直接将 WINOME 卡死 1 秒以上。任务栏重隐藏统一走 `NativeTaskbar::request_rehide_async()`（主线程仅做零阻塞 `ShowWindowAsync(SW_HIDE)`，唤醒后台 `keeper_thread_` 执行 `SHAppBarMessage` 与连发），`Independent` 模式切工作区窗口迁移统一走后台串行 FIFO 队列 `enqueue_batch_moves_async()`。

---

## 2. Win32 API 踩坑

- **按需系统 DLL 必须动态加载**：`wlanapi.dll` 在无无线网卡的机器上不存在，静态链接会导致进程无法启动；用 `LoadLibraryW` + `GetProcAddress` 解析入口并做静默降级。
- **`GetProcAddress` 转换消除 `-Wcast-function-type`**：将 `FARPROC` 先转为 `void*` 再 `reinterpret_cast` 为目标函数指针，消除编译器警告。
- **动态解析签名无编译期校验**：`WlanOpenHandle` 只有 **4 个参数** `(DWORD, PVOID, PDWORD, PHANDLE)`；`WlanGetAvailableNetworkList` 第三参是保留位必须传 `0`（无 `*_ALL` 常量），出参为 `PWLAN_AVAILABLE_NETWORK_LIST`。签名或参数顺位写错不会在链接期报错，只会在运行时返回异常错误码。
- **802.11 SSID 原始字节解码**：`ucSSID` 不是 NUL 结尾文本，`uSSIDLength` 是字节数；中文 SSID 常为 UTF-8（4 个汉字占 12 字节），也有 Latin-1。应先校验 UTF-8，失败再按 Latin-1 展开，并预留 `97` 字节缓冲区（32 字节最坏展开 96 字节 + NUL）。
- **WLAN 同名 BSSID 去重与扫描缓存**：Windows 按 BSSID 返回多行，需按 SSID 合并保留最强信号；可见网络列表受 Windows 驱动扫描缓存影响，有时仅返回当前 AP 的若干 BSSID，每次打开菜单重新扫描即可。
- **PowrProf 方案与 Win11 Power Overlay Schemes**：现代 Windows 10（1809+）/ Windows 11 的传统 `powercfg /list` 往往仅保留「平衡」`381b4222…`（及随机化均衡 `b9a9a03a…`），真实的三档电源模式由 `powrprof.dll` 的覆盖方案 API（`PowerGetEffectiveOverlayScheme` / `PowerGetActualOverlayScheme` / `PowerSetActiveOverlayScheme`）控制，对应 GUID 为最佳能效 `961cc777…`、平衡 `00000000…`（必要时回退 `381b4222…`）、最佳性能 `ded574b5…`。若系统当前处于传统非平衡计划（如高性能 `8c5e7fda…` / 卓越性能 `e9a42b02…`），切换 Overlay 前须先将基础计划切回平衡；`PowerGetActiveScheme(HKEY, GUID**)` 返回的 GUID 需 `LocalFree`。
- **细粒度明暗主题与幻灯片壁纸保护**：明暗切换只能直接按需写入 `HKCU\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize` 下的 `AppsUseLightTheme` 与 `SystemUsesLightTheme`（值未变时不写、不广播 `ImmersiveColorSet`），严禁生成或应用 Windows `.theme` 文件，以免触发「未保存的主题」覆盖用户的幻灯片壁纸配置。
- **Win11 通知联动清除与深链元数据**：未打包进程调用 `IUserNotificationListener::ClearNotifications`（slot 12）在 Win11 上常静默空操作，必须先枚举在线通知并逐条调用 `RemoveNotification(id)`（slot 13）；同时 WinRT 接口不暴露 `<toast launch="...">` 与 `<action .../>`，需按通知 ID 关联只读拷贝的 `wpndatabase.db`（WAL 同步快照）补全协议链接与操作按钮，点击时优先协议 URI / `IApplicationActivationManager::ActivateApplication` / Win32 进程置前。
- **Win11 透明 GTK4 OSD 窗口防白色底框**：无边框透明顶层 `GtkWindow`（如 `ws-osd.cpp`）若未在 CSS 中显式声明 `window#<name> { background-color: transparent; }`，浅色应用模式下会被 GTK4 默认 `window.background` 绘出不透明白色矩形；同时须通过 `DwmSetWindowAttribute` 禁用 `DWMWA_NCRENDERING_POLICY`、`DWMWA_WINDOW_CORNER_PREFERENCE`（`DWMWCP_DONOTROUND`）与 `DWMWA_BORDER_COLOR`（`DWMWA_COLOR_NONE`），并在 Cairo 绘制入口无条件先执行 `CAIRO_OPERATOR_CLEAR`。
- **检查 Win32 `BOOL` 返回值**：`ExitWindowsEx`、`SetSuspendState` 等操作受会话权限与电源策略限制，务必检查返回状态。
- **UAC 清单与非提权 Named Pipe 访问**：`winome.exe` 清单声明 `requireAdministrator`，非提权终端直接运行 `winome.exe --status` 会被 UAC 阻拦；应使用不带 UAC 清单的 `winome-ctl.exe`，并配合服务端 `ipc_build_user_pipe_sddl()` 设置的 `D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;<USER_SID>)S:(ML;;NW;;;ME)` 让同用户 Medium-IL 进程免提权稳定连通 `\\.\pipe\WINOME_Shell_IPC`。
- **MinGW `<windows.h>` 低级键盘钩子常量**：MinGW 头文件未定义 `LLKHF_REPEAT`，判断键盘钩子自动连发必须像 `overview-trigger.cpp` 那样自行维护按键状态位（如 `g_alt_f2_down`）。
- **子进程线程 `wait_worker` 自销毁规则**：`plugin-host.cpp` 中若子进程自然崩溃退出而无外部停止方执行 `wait_thread.join()`，`wait_worker` 退出销毁最后一份 `shared_ptr<PluginRun>` 前必须在互斥锁下自行 `detach()` 未被接管的 `std::thread`，否则 C++ 会对仍处于 `joinable()` 的线程触发 `std::terminate()`。
- **优雅平滑重启单实例锁竞态**：触发 `Alt+F2 -> r` 重启时，新进程必须先经 `--after-pid <old_pid>` 等待旧实例释放 `Local\WINOME_Shell_SingleInstance` 后再抢锁，否则会被判定为重复实例而直接唤醒旧进程后自退。
- **Win32 拥有窗口（Owner-Owned）Z-Order 禁忌**：`g_chrome_hwnd` / `g_icon_hwnd` / `g_caption_hwnd` 以 `g_overview_hwnd` 为 Owner，不可先放子窗口再 `SetWindowPos(owner, child, ...)`，否则 Win32 强制重排并将面板压到概览下面（`contract=BROKEN`）；正确顺序为先置 `g_overview_hwnd` 于 `g_panel_hwnd` 之后，再用 `SWP_NOOWNERZORDER` 将各悬停 Chrome 窗夹在 `panel` 与 `overview` 之间。
- **VD 工作线程并发入队与退场 join**：`virtual-desktop.cpp` 原单槽位 `g_pending` 会在 `obs_worker` / `hotkey_worker` / UI 并发时覆盖丢单导致误触发 `8s` 假超时与永久 `Tripped`，须使用 FIFO `std::deque<Job>`；退出时 `ws_osd_shutdown()` 与 `ObserverState::~ObserverState()` 必须收拢 `worker` 线程，避免静态析构触发 `std::terminate()`。
- **UI 线程禁止同步调用 `ShellExecuteW` / `PangoWin32` 回退**：`app_index_launch` 与 `run-dialog` 外部启动必须在带 STA `CoInitializeEx` 的后台线程执行，否则 DDE/Shell 挂起会卡死 GTK 主循环并导致 `overview-trigger` 时序错乱；`fonts.cpp` 调用 `pango_cairo_font_map_set_default` 确保 GTK 内置 Tooltip / `GtkPopover` 不再回退到 `PangoWin32`（`pango_win32_font_logfont` 断言）；`GtkDrawingArea` 不可设置 `-1` 负 margin（会触发 `min 5 < 6` 布局警告）。
- **Win11 UIA 系统托盘防 20s–412s 级联超时**：`Shell_TrayWnd` 根窗 `FindAll(TreeScope_Descendants, TrueCondition)` 会遍历全部任务栏应用与多级子桥接且 Windows UIA 默认 `TransactionTimeout` 为 `20s`，若 IPC 线程同步 probe 并与后台轮询并发操作 `Shell_TrayWnd` 显隐/矩形会触发级联 COM 卡顿（实测高达 `412s`）并拖慢右键 10s。必须配置 `IUIAutomation2` 连接/事务超时（`800ms`/`1500ms`）、仅对 `DesktopWindowContentBridge` 子窗使用 `FindAllBuildCache` 批量取值、将用户动作与周期扫描拆分为双 MTA 线程（`shell_tray_mu` 串行保护），且 `systray_debug_inspect_json()` 仅非阻塞返回缓存状态与 `SendMessageTimeoutW` 子窗结果、`winome-ctl` 通过 `PeekNamedPipe` 限定回复超时。
- **Win11 概览幽灵系统窗口识别**：`TextInputHost.exe`（`Windows.UI.Core.CoreWindow` / `"Windows 输入体验"`）与 `explorer.exe` 无标题 cloaked `ApplicationFrameWindow` / `WorkerW` 均带 `WS_VISIBLE`、无 `WS_EX_TOOLWINDOW` 且由 VirtualDesktop API 判定在当前桌面可见，需通过 `host-utils` 默认黑名单（`overview_window_blacklist`）在概览、Dash 与应用运行点枚举阶段统一排除，避免误删真实 `CabinetWClass` 资源管理器与 `ApplicationFrameHost.exe` 托管 UWP 应用。
- **Win11 虚拟桌面 `SwitchDesktop` 覆盖幻灯片壁纸**：`explorer.exe` 在内存中按桌面缓存独立固定壁纸路径，即便删除注册表项，调用 `IVirtualDesktopManagerInternal::SwitchDesktop` 仍会强制把动态幻灯片壁纸（`BackgroundType == 2`）回退成静态图；单屏检测到幻灯片配置时自动升格至软件托管的 `Independent` 模式（常驻原生桌面 0，将非活动工作区窗口停泊在桌面 1）可彻底规避。
- **Windows Explorer `DWPOS_FILL` 顶部 1/3 纵向裁切与 `CachedImage` 严格时间戳**：对非 16:9 竖高图（如 `3000×1909`、`2500×2071` 映到 `1920×1080`），Explorer 采用精确顶部偏置 **1/3** 纵向裁切（`(mon_h - out_h) / 3.0`）而非 50% 居中，且总是先写 `TranscodedWallpaper`、约 2.1–2.5 秒后才写完 `Themes\CachedFiles\CachedImage_<W>_<H>_POS<pos>.jpg`。因此 `CachedImage` 必须严格校验 `cached_image_mtime >= transcoded_mtime`（不可加反向容差，否则刚切换壁纸时会误选旧壁纸的 `CachedImage` 导致“桌面 2、概览 1”），过渡期内优先读新 `TranscodedWallpaper` 并配合 1/3 裁切与桌面像素级对齐。
- **`TaskbarRehideTracker` 同波突发去重与自动恢复**：切换壁纸或主题时 Explorer 会在数十毫秒内对 `Shell_TrayWnd` 及多个 XAML 子窗连发 4+ 次 `EVENT_OBJECT_SHOW`；因 `ShowWindowAsync(SW_HIDE)` 异步生效，未去重会瞬间误触发永久 `CloakOnly` 锁死，使任务栏不再收到 `SW_HIDE` 而重现。必须对 `< 400ms` 同波事件去重，并为 `CloakOnly` 设置 30s 自动恢复与壁纸/主题变更复位。
- **快速切换工作区 `DWM_CLOAKED_SHELL` 异步滞后**：`MoveViewToDesktop` 后 Windows 约延迟 15–60ms 才置位 `DWM_CLOAKED_SHELL`，`IndependentWorkspaceModel::reconcile()` 若立刻把未 cloak 窗口归入新活动工作区会导致窗口跨区错配与工作区误增；必须引入 `800ms` 迁移宽限期并仅在 `is_foreground == true` 时拉回活动工作区。
- **Windows `AutoColorization = 1` 换壁纸时触发动画掉帧**：开启“自动从背景选取主题色”后，每次切壁纸都会修改 `DWM\AccentColor` 并触发 `on_theme_changed`。若在概览开合动画期间同步重载全局 `GtkCssProvider` 或轮询隐藏态快捷设置（Audio/WLAN/BT/Power/Brightness），会直接造成 100–600ms 掉帧；必须延迟主题 CSS 同步至概览动画结束，并仅刷新已映射可见的快捷设置面板。

---

## 3. GTK4 浮层与事件机制踩坑

- **未挂入顶层窗口的控件永不显示**：`gtk_widget_set_visible(w, TRUE)` 对孤立 widget 无效；所有弹出层统一走 `shell-panel.cpp` 的自绘无边框顶层窗口（不用 `GtkPopover`，避免 Windows 下 grab 窗口导致 `:hover` 粘住）。
- **嵌套点击必须 `CAPTURE + CLAIM`**：在 `GtkToggleButton` 内部放置可点击子控件（如箭头图标）时，子控件手势默认在 BUBBLE 阶段触发，外层 toggle 仍会收到按下并翻转。必须设 `GTK_PHASE_CAPTURE` 并调用 `gtk_gesture_set_state(..., GTK_EVENT_SEQUENCE_CLAIMED)`。
- **GTK4 已移除 `gtk_widget_set_reactive`**：切勿照抄 GTK3 写法。
- **菜单锚点取外层胶囊**：计算二级菜单锚点矩形时应向上定位到外层 `GtkToggleButton` 再取 bounds，否则点击胶囊其他区域会被误判为“菜单外点击”而立刻关闭刚打开的菜单。
- **所有权与生命周期**：
  - 弹层被挂入窗口后由窗口容器管理引用，调用方不得再额外 `g_object_unref`；
  - 传递数组出参使用「指针 + 显式 count」（不用三重指针或哨兵启发式）；
  - 菜单回调所需上下文或条目数据应堆分配并绑定到菜单/面板销毁回调（如 `g_object_set_data_full`），避免传栈变量地址或 `static` 局部数组引起悬空指针或不可重入问题。
- **自定义 GObject 内嵌 C++ 成员必须显式 placement-new 与析构**：`g_object_new()` 只做零初始化（zero-init），不会调用 C++ 字段（如 `std::vector`、`std::string`）的构造函数或析构函数；必须在 `*_init()` 中对每个非平凡成员执行 placement `new`，并在 `*_finalize()` 中显式调用析构函数再串联 `parent_class->finalize`（参见 `app-grid.cpp` 与 `overview-dash.cpp`）。
- **WinRT `UserNotificationListener` 与无打包桌面策略 / `wpnapps.dll` 缺 `AddRef` 陷阱**：`winrt-bridge.cpp` 在独立 MTA 工作线程通过 `combase.dll` 动态加载并按裸 vtable 调用 WinRT 接口（遵循同款 GCC LTO 去虚拟化约束）；非商店打包宿主可能被系统策略拒绝通知监听访问，调用方必须检查 `access_allowed` 并静默降级，不得阻塞 UI。此外，Win11（Build 22621）`wpnapps.dll` 中 `NotificationVisual::get_Bindings`（vtable slot 8）直接返回内部 `m_bindings` 指针而未调用 `AddRef()`，若直接放入所有权型 `ComPtr` 会提前将引用计数释放归零并在释放 `IAsyncOperation` 时触发 `wpnapps.dll+0xA7B09` UAF / `0xC0000374` 堆损坏；已通过 `winrt_acquire_com_getter_safe()` 二次探测并在未递增引用计数时补一次 `AddRef()` 规避，同时兼顾后续已修复系统版本避免泄漏。
- **`WH_KEYBOARD_LL` 吞键后状态查询与原子序贯透传**：`WH_KEYBOARD_LL` 吞掉 `VK_LWIN`/`VK_RWIN` 后，`win32k` 不会置位 `GetAsyncKeyState(g_win_vk)`，因此在回注 `Win` 之前切忌用 `GetAsyncKeyState` 判定“Win 已松开”（否则按住 `Win` 超过数十毫秒即误重置导致 `Win+Tab`/`Win+V` 失效）；透传不冲突 `Win+<key>` 时还必须在单次 `SendInput(2, ...)` 中原子注入 `[Win DOWN, 组合键 DOWN]` 并吞掉原乱序 `keydown`，且纯修饰键（`Shift`/`Ctrl`/`Alt`）延迟到非修饰触发键才回注 `Win`，保证 `Win+V`、`Win+Shift+S`、`Win+Ctrl+Left/Right` 与 `Win+Shift+PageUp` 互不干扰。
- **双 Win32 OpenGL Surface 串行 VSync 降帧**：当显式使用阻塞式 Win32 GL 后端（`GLRenderer`/`NglRenderer`）时，顶栏（Panel）与概览（Overview）作为两个独立 OpenGL 顶层窗口会在同一主线程串行等待两次 `wglSwapBuffers` VSync，将帧率锁死在 30fps（`33.3ms/帧`）。`overview.cpp` 通过 `should_push_panel_overview_progress()` 识别当前渲染器：仅在阻塞式 GL 模式下按起止点与 `>= 0.45` 粗步长节流，而在默认 `GskCairoRenderer + DirectComposition` 非阻塞合成管线下保持全帧 60fps 同步过渡。
- **GTK 4.22+ Win32 DirectComposition 下 `GskGLRenderer` 无逐像素 Alpha 透明且易产生 `GdkWin32GL` 副窗幽灵层，应使用 `GDK_WIN32_FORCE_DCOMP=1` + `GSK_RENDERER=cairo` + `GSK_DEBUG=full-redraw` 配合 Cairo 壁纸表面缓存**：MSYS2 GTK 4.22.4 Win32 中，单独注入 `GDK_WIN32_FORCE_DCOMP=1` 会触发 `GskGLRenderer`，其通过 `IDCompositionDevice::CreateSurfaceFromHwnd` 绑定隐藏的 `GdkWin32GL` 子 `POPUP` HWND——该路径缺乏逐像素 Alpha 通道，导致无边框圆角窗口（`WINOME Popover`、`Overview Chrome`、Toast、OSD）外角变成实心黑框，伴随 ~566ms 冷开启着色器卡顿及 `DWMWA_CLOAK` 同步解遮罩锁死风险；而 `GskCairoRenderer` + `GDK_WIN32_FORCE_DCOMP=1` 走 `IDXGIFactory2::CreateSwapChainForComposition`（`DXGI_ALPHA_MODE_PREMULTIPLIED`），原生支持逐像素预乘 Alpha 透明且无 `GdkWin32GL` 副窗，配合 `overview.cpp` 缓存 `CAIRO_FORMAT_RGB24` 壁纸表面并在动画期间使用 `CAIRO_FILTER_FAST`，1080p 实测可达 60fps 满帧（`avg=16.67ms`、`max=18.76ms`）。此外，GTK 4.22.4 的 `gdkcairocontext-win32.c:285`（`gdk_win32_cairo_context_end_frame_dcomp`）在 `IDXGISwapChain3_ResizeBuffers()` 后（如展开控制中心 `QuickToggleMenu` 内联抽屉或缩放概览悬停 Chrome 时），若 `gsk_render_node_diff` 只产生局部脏矩形而未覆盖完整表面，会继续向 `Present1()` 传入 `DirtyRectsCount > 0`，触发永久性 `DXGI_ERROR_INVALID_CALL`（`-2005270527`）并冻结该窗口后续所有画面；`main.cpp` 默认注入上述三个环境变量（将 `full-redraw` 合并进 `GSK_DEBUG`，跳过局部 diff 保证每次全帧呈现；同时尊重外部显式覆盖及 `WINOME_ALLOW_PARTIAL_REDRAW=1`），并直接通过 `gtk_native_get_renderer()` 查询真实渲染后端，切忌使用 `gsk_renderer_new_for_surface()` 做假探针。
- **概览悬停辅助窗（`Chrome`/`Icon`/`Caption`）与顶栏必须在 `WM_WINDOWPOSCHANGING` 锁定几何并在绘制后解除 `DWMWA_CLOAK`**：GDK4 Win32 在 `gtk_widget_set_visible(win, TRUE)` 后的帧时钟阶段才延迟调用 `ShowWindow(SW_SHOWNORMAL)`，会以旧坐标/默认尺寸临时触发 `WM_WINDOWPOSCHANGING` 与 `WM_ACTIVATE`，使关闭按钮闪现错位残影并抖动概览焦点；顶栏在 `ShowWindow(SW_HIDE/SW_SHOWNOACTIVATE)` 恢复或会话解锁后若未重排 Z 序并触发 GTK DComp 重绘也会位置漂移或视觉不可见。已在 `overview.cpp` 为悬停浮窗锁定 `want_rect` 与首帧 `after-paint` 解遮罩，并在 `fullscreen-watcher.cpp` 为顶栏安装 `panel_subclass_wndproc` 锁定带区、解遮罩置顶并触发延迟重绘。
- **Windows Named Pipe `DisconnectNamedPipe` 丢弃未读数据与无界 `FlushFileBuffers` 死锁**：`WriteFile` 后若直接 `DisconnectNamedPipe`，内核会立刻丢弃客户端尚未读完的回复字节；而直接调用 `FlushFileBuffers` 在客户端挂起不读时会永久阻塞 IPC 线程。正确做法是在 `FILE_FLAG_OVERLAPPED` 管道上投递 1 字节异步 `ReadFile` 并等待至多 `300ms`（正常客户端读完 `CloseHandle` 会立刻以 `ERROR_BROKEN_PIPE` 唤醒），超时再 `CancelIo` + `DisconnectNamedPipe`。
- **分离线程严禁引用函数内 `static` 对象**：任何 `.detach()` 后台线程若捕获函数内局部 `static` 引用，在进程 `exit(0)` 销毁静态对象时会竞态崩溃或导致测试退出挂死（如 `winome-tests` 30s 超时）；必须改用堆分配的 `std::shared_ptr` 延长共享状态生命周期。

---

## 4. 样式复刻与排查方法论

1. **做浮层前先查主题 CSS**：[gnome-shell-dark.css](../WINOME/src/theme/gnome-shell-dark.css) 已自带 `.popup-menu`、`.quick-toggle-menu`、`.popup-menu-item`、`.header` 等完整规则，通常只需对齐上游 JS 节点树与类名，无需手写补充 CSS。
2. **优先静态对照查证**：比对上游 `.scss` + 上游 `.js` 节点结构 + 产物 `gnome-shell-gtk4.css`，比运行时盲探更准确。
3. **验证探针有效性**：切勿用 `gtk_style_context_lookup_color` 检测 `:checked` 等状态伪类——它在标准对照组（`GtkToggleButton` + `button.quick-toggle:checked`）上同样返回失败。当探针在对照组上失效时，应立即否定探针而非据此修改业务逻辑。
4. **验证构建期检查器有效性**：每次为 `check-st-css-coverage.py` 或 `check-widget-classes.py` 添加规则时，必须通过**人为注入已知缺陷**确认脚本确实报错；仅靠“绿灯通过”不能证明检查有效，同时注意增量构建不会重跑未修改的规则，必要时删除产物强行重编。
5. **GUI exe 输出行为**：由于工程启用了 `win_subsystem: 'windows'`，在 bash 下直接运行无法把 stdout 落盘到控制台，诊断输出默认按 `5MB` 上限轮转追加写入 `%LOCALAPPDATA%\WINOME\winome.log`（旧日志保留为 `winome.prev.log`）。

---

## 5. WinRT 桥接与设备环境说明

- **蓝牙 / SMTC / 通知真实数据源（已落地）**：针对 UCRT64 缺少 `ucrt64/include/winrt` 头文件的问题，`winrt-bridge.cpp` 通过运行时加载 `combase.dll`（`RoGetActivationFactory` / `WindowsCreateString`）与裸 COM/WinRT vtable 指针在后台 MTA 线程访问 `Windows.Devices.Radios.Radio`、SMTC 与 `UserNotificationListener`，无需引入 C++/WinRT 编译依赖即可工作；若系统策略禁用未打包进程访问通知监听，按 `access_allowed == false` 安静降级。
- **无线与硬件可选依赖**：Wi-Fi 枚举与连接依赖目标主机存在真实无线网卡及系统 `wlanapi.dll`，蓝牙依赖蓝牙适配器与系统 Radio 接口；无相应硬件的台式机/虚拟机将按能力探针静默降级，不影响其余界面功能。

---

## 6. 构建环境与依赖版本踩坑

本节源于 2026-12 一次「自动构建与本地构建表现不一致」的排查。结论是：**同一份源码、不同的 GTK 版本，会产出行为完全不同的二进制**。相关基线文件为仓库根目录 [toolchain-baseline.txt](../toolchain-baseline.txt)。

### 6.1 GTK 4.24.x 的 Win32 输入法 use-after-free（!10411）

- **症状**：日志中出现成片的 `Gtk-CRITICAL **: gtk_im_context_ime_message_filter: assertion 'GTK_IS_IM_CONTEXT_IME (data)' failed`，随后进程在 `libgtk-4-1.dll` 的**同一固定地址**崩溃（`0xC0000005`，本机为 `+0x2D3BD9`）。崩溃前最后一条日志通常是 `[pop] raise#0`（点开快速设置弹层）或 `[ov-live] watch stop`。
- **根因（上游）**：`GtkIMContextIME` 在 `focus_in()` 里用**裸 `context_ime` 指针**注册 display 级的 Win32 消息过滤器，却只在 `focus_out()` 移除、`dispose()` 从不清除。上下文在仍聚焦时被销毁，display 中便留下悬空的 `filter->data`，下一条 Win32 消息（点击或切换输入语言的 `WM_INPUTLANGCHANGE`）在 `gtk_im_context_ime_message_filter()` 内解引用已释放内存。
- **回归来源**：提交 `6eb5c1b7`（"gtk/imcontextime: Peek at the surface when required"，MR !9958）改写了 `set_client_widget()`，丢掉了原本会触发的 `focus_out()`。该提交落于 2026-06-27，**只进入 `gtk-4-24` 与 `main` 分支**。
- **修复**：MR [!10411](https://gitlab.gnome.org/GNOME/gtk/-/merge_requests/10411)，backport 提交 `30727f8a`（`Part-of: !10582`），随 **GTK 4.24.2** 发布。4.24.0 / 4.24.1 **不含**此修复，仍带 UAF。
- **受影响版本边界（重要）**：缺陷**只存在于 4.24.x 的 4.24.0–4.24.1**。`4.22.4` 发布于 2026-04-29，早于回归提交，其 `dispose()` 仍走 `set_client_widget(context, NULL)` → `surface == NULL` → `focus_out()` → `gdk_win32_display_remove_filter()` 的正确路径，**从未存在此 UAF**。实测 8 个 4.22.4 会话、6777 行日志，IME 断言与 fatal 均为 0。因此回退到 4.22.4 **不需要**任何 WINOME 侧的 IME 规避代码。
- **判定要点**：该缺陷**与构建方案无关**。本地 `release + LTO + NDEBUG` 构建跑两天零崩溃，而 CI 的 `debugoptimized` 构建必崩——差异只在 GTK 版本。排查时不要先去查 LTO、NDEBUG 或 `assert()`（本工程 `src/**` 中 `NDEBUG`/`g_assert`/`assert(` 出现次数均为 0，`g_print` 是普通运行时调用，不受 NDEBUG 影响）。

### 6.2 `msys2/setup-msys2` 的 `update: false` 不锁定任何版本

- **误解**：以为 `update: false` 等于「使用稳定版本」。
- **实际**：它只是跳过 `pacman -Syu`，直接从 **runner 镜像缓存**安装包。因此 GTK 版本会随 GitHub 刷新镜像而静默漂移——本机上 CI 拿到 GTK 4.24.1，而开发者本地（MSYS2 装于数月前且从未更新）停在 4.22.4。
- **对策**：`update: true` 让环境真正收敛到当前 MSYS2 仓库；再用 [toolchain-baseline.txt](../toolchain-baseline.txt) + `WINOME/tools/check-toolchain-baseline.sh` 做硬门控。校验分两级：
  - **runtime**（GTK/GLib/Pango/Cairo/GDK-Pixbuf/Graphene/HarfBuzz/FreeType/Fontconfig/libepoxy/librsvg/Adwaita/GStreamer/sqlite）：链接进壳层，决定二进制行为，**不匹配即失败**；
  - **build**（gcc/binutils/meson/ninja/pkgconf/python）：补丁版本变动不改变运行时行为，**只记录不拦截**——若一并设为致命，镜像每次刷新都会红线，人很快就会学会忽略它。

### 6.3 从 Minidump 反查崩溃归属库的版本

日志不足以定位「到底是哪个 GTK」时，minidump 的模块表是权威来源。手工解析 MDMP：

- 文件头 `0x00` 为 `MDMP` 魔数，`0x08` 处为 stream 数量，`0x0C` 处为 stream 目录偏移；
- 目录每项 12 字节：`Type`(4) + `DataSize`(4) + `Rva`(4)；
- `ModuleListStream` 的 `Type = 4`，条目 **108 字节**，其中 `VS_FIXEDFILEINFO` 位于**条目起始 + 24（0x18）**——此处易错，偏移写 `0x34` 会读出一片 `(none)`；
- `VS_FIXEDFILEINFO` 签名 `0xFEEF04BD`，`dwFileVersionMS` 在 +8、`dwFileVersionLS` 在 +12；
- 同时记录 `SizeOfImage`、`TimeDateStamp`、`CheckSum`，可与候选 DLL 逐项比对确认。

本次即靠 `SizeOfImage = 12529664` / `CheckSum = 0x00C0A8E5` / `TimeDateStamp = 0x6ABFE9FD` 三项，确认 4 个 dump 全部来自 CI 的 GTK 4.24.1，而非本地的 4.22.4。

### 6.4 便携包必须自带依赖版本清单

此前判断「这个包用的是哪个 GTK」只能靠解析 minidump，代价极高。现在 [package.sh](../WINOME/package.sh) 会在包内生成 `DEPENDENCIES.txt`：关键库的 PE `FileVersion` + 全部 DLL 的字节数与 SHA256。

- 读取 PE 版本时，无版本资源的 DLL 会被 PowerShell 报成 `0.0.0.0`，**必须显式过滤**并标注为 `(no version resource)`，否则会误以为版本号真的是 0；
- 该清单是排查依据而非正确性闸门，PowerShell 不可用时应降级为空值而非让打包失败。

### 6.5 CRLF 会让逐行解析的校验脚本全线误报

- **症状**：CI 上 22 个包**全部**报漂移，包括 gcc、ninja 这些不可能同时变更的包；本地却全绿。
- **根因**：Git 在 Windows 上以 CRLF 检出文本文件，`read -r pkg want` 读到的 `want` 实际是 `"4.24.2-1\r"`，永远不等于 `pacman -Q` 输出的纯 LF 值。日志会呈现为版本号被换行截断的样子：

  ```
  [DRIFT] ...-gtk4: baseline 4.24.2-1
  , live 4.24.2-1
  ```

- **对策**：读取后剥离 `\r`（`want="${want%$'\r'}"`），并用 [.gitattributes](../.gitattributes) 对 `*.sh`、`toolchain-baseline.txt` 强制 `eol=lf`（`*.bat`/`*.cmd` 保持 CRLF 便于记事本编辑）。
- **教训**：只要脚本在 Windows CI 上按行解析仓库内文本文件，就必须考虑 CRLF；「本地通过」不能证明其在 runner 上也通过。

### 6.6 验证 CI 改动必须真实跑一次，且要能读到失败原因

- 门控脚本本身也有 bug（6.2 的过严分级、6.5 的 CRLF），两者都**只在真实 CI 上暴露**，本地怎么测都是绿的。
- 因此：校验失败时**必须打印实际环境的完整版本清单**，否则排查只能依赖下载 job 日志（需要 `repo` 权限，`gh run view --log` 可用；REST 的 logs 端点要求 admin）。
- 工作流改动建议用覆盖 tag 的方式端到端验证一次，而不是只做 YAML 语法检查。

### 6.7 GTK 4.24 的 frameclock 重构导致本工程掉帧 5 倍（性能回归）

这是升级到 4.24.2 修掉 6.1 的 UAF 后暴露出来的**反向代价**，必须和 6.1 一起读。

- **现象**：Overview 开合动画的平均帧耗时从 16.67 ms 涨到 22–23 ms，掉帧率从 0% 涨到 27–33%，`p95` 抖动到 35–50 ms。主观感受是「动画不跟手」，但功能全部正常。
- **不是本工程的锅**：同期 `tick_max` 从 0.17 ms **降到** 0.08 ms，`dwm_max` 稳定在 1 ms 量级——我们自己的绘制代码没有变慢，变慢的是 GTK 的帧调度。
- **A/B 实测**（同一二进制、同一台机器、同一套 `winome-ctl overview open/close` 操作序列，仅切换 `libgtk-4-1.dll`）：

  | 配置 | 掉帧率 | 平均帧 | p95 |
  |---|---|---|---|
  | GTK 4.22.4 + `full-redraw` | **0.00%** | **16.67 ms** | 16.71 ms |
  | GTK 4.24.2 + `partial-redraw` | 27.60% | 22.00 ms | — |
  | GTK 4.24.2 + `full-redraw` | 33.33% | 23.15 ms | — |

  16.67 ms 正是 `1000/60`，即 4.22.4 能做到**完美 60fps 锁帧**；4.24.2 连一帧不掉的窗口都做不到。
- **根因**：GTK 4.23 起对 frameclock 做了系列重构（`!10005`、`!10029`、`!10035`、`!10108`、`!10141`、`!10361`），目标是提升精度、减少掉帧；但在本工程 **cairo + `GDK_WIN32_FORCE_DCOMP=1` + `GSK_DEBUG=full-redraw`** 的 Windows 组合下适得其反。
- **`full-redraw` 不是主因**：关掉它只能把 33.3% 降到 27.6%（-5.7 个百分点），而换回 4.22.4 能降到 0%。因此**不要**为了性能删掉 `full-redraw`——它是为了规避 GTK 4.22.4 的 DXGI dirty-rect 冻结缺陷（`gdkcairocontext-win32.c:285`，`ResizeBuffers()` 后 `Present1()` 要求 `DirtyRectsCount == 0`），而 4.24 分支并无针对该缺陷的修复，贸然关闭会换来随机冻结。
- **当前取舍**：4.22.4 = 完美帧率且无 UAF（6.1 已证），4.24.2 = 有 UAF 修复但掉帧 5 倍。**本工程选择 4.22.4**，因为它同时满足性能与稳定性。
- **方法论教训**：升级依赖修一个 bug 时，必须同时测**性能基线**，否则会用一个新的、更隐蔽的回归换掉旧的崩溃。本工程用 `[perf] overview anim frames=... dropped=...` 这行日志作为基线探针，升级前后各跑一轮即可发现。
