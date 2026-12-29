# 开发备忘、硬约束与已踩坑点

本文汇总开发过程中沉淀的不可退让硬约束、Win32/GTK4/CSS 踩坑记录及明确暂缓的功能评估结论。

---

## 1. 工程硬约束（已踩深坑，勿回退）

1. **VD COM 必须走裸 vtable 函数指针**：GCC `-O2` 会对纯虚接口做去虚拟化，将调用替换为 `__cxa_pure_virtual`，MinGW 链接器将该弱符号解析到非法地址导致运行时 `SIGSEGV`。
2. **VD COM 只在一个专用工作线程调用**：主线程等待完成并设置 `8s` 超时，超时后熔断 VD COM 并自动无缝回退至 **Pure WINOME 软件多工作区引擎**（`src/workspace-manager.cpp`），绝不冻结 UI。
3. **VD 枚举必须先于查当前桌面**：Windows 11 22621 上直接先调 `GetCurrentDesktop` 会使 explorer 服务挂起。
4. **VD 槽位布局兼容 22621 与 24H2**：两者接口 IID 相同（`53F5CA0B`），24H2 在 slot 10 插入了新方法导致其后槽位全部 `+1`；仅使用偏移区前的稳定槽位（`GetDesktops` / `GetCurrentDesktop` / `SwitchDesktop` + `GetAt`），绝不直接调用 `find_desktop`。
5. **动画必须走帧时钟**：使用 `gtk_widget_add_tick_callback` 对齐 vblank，不用固定 16ms `g_timeout_add`。
6. **z-order 重排必须有漂移门控与单点仲裁**：壳层顶层窗口统一经 `ShellLayerManager`（`src/shell-layer-manager.cpp`）最小后缀 diff 编排，并配合 `overview-zorder.cpp` 的 `zorder_drifted()` 门控跳过完整链路的无谓 `SetWindowPos`，避免额外 `WM_NCCALCSIZE` 往返。
7. **无 GTK 主题环境下控件自绘**：`GtkScale` 等依赖系统 GTK 主题的控件在本环境会退化失效，使用自绘（如 `WinomeQuickSlider`）而非尝试更换 GTK 主题。
8. **按钮必须关闭点击聚焦**：`gtk_widget_set_focus_on_click(FALSE)`，避免 `:focus` 与 `:hover` 共用高亮导致点击后高亮粘滞。
9. **高频路径重绘守卫**：图标刷新前检查名称是否变化（`set_icon_name_if_changed`）；纯透明度渐变帧跳过 `gtk_fixed_move`，避免触发无意义容器 relayout。
10. **启动关键路径避开同步 COM，进程外 Worker 提前并行拉起**：`explorer`/`media`/`system` 三个进程外 Worker 在 `main()` 早于 GTK4/Fontconfig 启动，COM 探测完全在独立 `explorer-worker` 进程内以 0ms 延迟异步执行不阻塞主线程；壳层窗口跨桌面 pin 仍延后 3s 避开启动关键路径。
11. **异步超时任务禁止捕获栈引用**：带超时的后台任务（如 `winrt-bridge.cpp`、8s 超时的 `virtual-desktop.cpp`）若主线程先返回，栈引用立即悬空——状态/任务体必须使用 `std::shared_ptr` 托管。
12. **键盘钩子禁止同步调用 Explorer COM**：`WH_KEYBOARD_LL` 超时会触发 Windows 自动摘钩；`Win(+Shift)+PageUp/PageDown` 等跨桌面快捷键必须投递到持久化 `HotkeyWorker` 线程异步执行。
13. **避免已弃用 GTK4 纹理 API**：GTK 4.10+ 在 `warning_level=2` 下会对 `gdk_texture_new_for_pixbuf` 触发 `-Wdeprecated-declarations`，解码像素应直接使用 `gdk_pixbuf_get_pixels` + `g_bytes_new` + `gdk_memory_texture_new`。
14. **Plan 2B 宿主 / Worker DLL 导入防火墙**：`winome.exe` 严禁静态导入 `sqlite3`/`powrprof`/`wininet`/`bcrypt`/`wbem`/`hid.dll`，`winome-worker.exe` 严禁导入任何 GTK/GLib/Cairo/Pango/Fontconfig/Epoxy DLL；校验时需先用 `objdump -p ... | Select-String 'DLL Name:'` 过滤导入表，避免 C++ `__glibcxx` 符号误报。
15. **运行期 `SPI_SETWORKAREA` 必须传 `fWinIni = 0`，既有最大化窗口用定向异步重排，退出须核验残留顶栏工作区**：运行期间若带 `SPIF_SENDCHANGE` 广播 `WM_SETTINGCHANGE`，会同步触发已隐藏的 `Shell_TrayWnd` 立即反手将工作区重置回 `(0,0,W,H)`，陷入 8 秒 `[workarea] backoff active` 乒乓风暴（仅在启动恢复与退出还原原生桌面时允许传 `SPIF_SENDCHANGE`）；先于 WINOME 启动的既有标准最大化窗口通过 `refit_maximized_windows_for_monitor()` 逐窗发送 `SendNotifyMessageW(hwnd, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0)` + `SetWindowPos(..., SWP_ASYNCWINDOWPOS)`（绝不向 `HWND_BROADCAST`/`Shell_TrayWnd` 广播、不触碰无边框全屏窗）；退出时须先停止 `fullscreen-watcher` 再恢复工作区，且 `--watchdog` 需优先申请 `CREATE_BREAKAWAY_FROM_JOB | CREATE_NEW_PROCESS_GROUP` 并在恢复原生任务栏后执行 `verify_and_clear_lingering_top_workarea()` 清除残留 32px 顶部保留带。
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
- **Win11 透明 GTK4 OSD 窗口防白色底框**：无边框透明顶层 `GtkWindow`（如 `osd-window.cpp`）若未在 CSS 中显式声明 `window#<name> { background-color: transparent; }`，浅色应用模式下会被 GTK4 默认 `window.background` 绘出不透明白色矩形；同时须通过 `DwmSetWindowAttribute` 禁用 `DWMWA_NCRENDERING_POLICY`、`DWMWA_WINDOW_CORNER_PREFERENCE`（`DWMWCP_DONOTROUND`）与 `DWMWA_BORDER_COLOR`（`DWMWA_COLOR_NONE`），并在 Cairo 绘制入口无条件先执行 `CAIRO_OPERATOR_CLEAR`。
- **检查 Win32 `BOOL` 返回值**：`ExitWindowsEx`、`SetSuspendState` 等操作受会话权限与电源策略限制，务必检查返回状态。
- **UAC 清单与非提权 Named Pipe 访问**：`winome.exe` 清单声明 `requireAdministrator`，非提权终端直接运行 `winome.exe --status` 会被 UAC 阻拦；应使用不带 UAC 清单的 `winome-ctl.exe`，并配合服务端 `ipc_build_user_pipe_sddl()` 设置的 `D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;IU)(A;;GA;;;<USER_SID>)S:(ML;;NW;;;ME)` 让同用户 Medium-IL 进程免提权稳定连通 `\\.\pipe\WINOME_Shell_IPC`。
- **MinGW `<windows.h>` 低级键盘钩子常量**：MinGW 头文件未定义 `LLKHF_REPEAT`，判断键盘钩子自动连发必须像 `overview-trigger.cpp` 那样自行维护按键状态位（如 `g_alt_f2_down`）。
- **子进程线程 `wait_worker` 自销毁规则**：`plugin-host.cpp` 中若子进程自然崩溃退出而无外部停止方执行 `wait_thread.join()`，`wait_worker` 退出销毁最后一份 `shared_ptr<PluginRun>` 前必须在互斥锁下自行 `detach()` 未被接管的 `std::thread`，否则 C++ 会对仍处于 `joinable()` 的线程触发 `std::terminate()`。
- **优雅平滑重启单实例锁竞态**：触发 `Alt+F2 -> r` 重启时，新进程必须先经 `--after-pid <old_pid>` 等待旧实例释放 `Local\WINOME_Shell_SingleInstance` 后再抢锁，否则会被判定为重复实例而直接唤醒旧进程后自退。
- **Win32 拥有窗口（Owner-Owned）Z-Order 禁忌**：以 `OverviewView::m_hwnd` 为 Owner 的辅助顶层窗（如 `g_chrome_hwnd`、文件夹弹窗）不可先放子窗口再 `SetWindowPos(owner, child, ...)`，否则 Win32 强制重排并将面板压到概览下面（`contract=BROKEN`）；现统一由 `ShellLayerManager`（`src/shell-layer-manager.cpp`）与 `src/overview-zorder.cpp` 保持 `panel > L5 chrome/overlay > overview` 顺序，悬停图标/标题/Dash 标签/角标已合并进单个零 SwapChain GPU 浮层 `DCompOverviewChromeHost`（`src/overview-chrome.cpp`）。
- **VD 工作线程并发入队与退场 join**：`virtual-desktop.cpp` 原单槽位 `g_pending` 会在 `obs_worker` / `hotkey_worker` / UI 并发时覆盖丢单导致误触发 `8s` 假超时与永久 `Tripped`，须使用 FIFO `std::deque<Job>`；退出时 `osd_shutdown()` 与 `ObserverState::~ObserverState()` 必须收拢 `worker` 线程，避免静态析构触发 `std::terminate()`。
- **UI 线程禁止同步调用 `ShellExecuteW` / `PangoWin32` 回退**：`app_index_launch` 与 `run-dialog` 外部启动必须在带 STA `CoInitializeEx` 的后台线程执行，否则 DDE/Shell 挂起会卡死 GTK 主循环并导致 `overview-trigger` 时序错乱；`fonts/winome-fonts.cpp` 调用 `pango_cairo_font_map_set_default` 确保 GTK 内置 Tooltip / `GtkPopover` 不再回退到 `PangoWin32`（`pango_win32_font_logfont` 断言）；`GtkDrawingArea` 不可设置 `-1` 负 margin（会触发 `min 5 < 6` 布局警告）。
- **Win11 UIA 系统托盘防 20s–412s 级联超时**：`Shell_TrayWnd` 根窗 `FindAll(TreeScope_Descendants, TrueCondition)` 会遍历全部任务栏应用与多级子桥接且 Windows UIA 默认 `TransactionTimeout` 为 `20s`，若 IPC 线程同步 probe 并与后台轮询并发操作 `Shell_TrayWnd` 显隐/矩形会触发级联 COM 卡顿（实测高达 `412s`）并拖慢右键 10s。必须配置 `IUIAutomation2` 连接/事务超时（`800ms`/`1500ms`）、仅对 `DesktopWindowContentBridge` 子窗使用 `FindAllBuildCache` 批量取值、将用户动作与周期扫描拆分为双 MTA 线程（`shell_tray_mu` 串行保护），且 `systray_debug_inspect_json()` 仅非阻塞返回缓存状态与 `SendMessageTimeoutW` 子窗结果、`winome-ctl` 通过 `PeekNamedPipe` 限定回复超时。
- **Win11 概览幽灵系统窗口识别**：`TextInputHost.exe`（`Windows.UI.Core.CoreWindow` / `"Windows 输入体验"`）与 `explorer.exe` 无标题 cloaked `ApplicationFrameWindow` / `WorkerW` 均带 `WS_VISIBLE`、无 `WS_EX_TOOLWINDOW` 且由 VirtualDesktop API 判定在当前桌面可见，需通过 `host-utils` 默认黑名单（`overview_window_blacklist`）在概览、Dash 与应用运行点枚举阶段统一排除，避免误删真实 `CabinetWClass` 资源管理器与 `ApplicationFrameHost.exe` 托管 UWP 应用。
- **Win11 虚拟桌面 `SwitchDesktop` 覆盖幻灯片壁纸**：`explorer.exe` 在内存中按桌面缓存独立固定壁纸路径，即便删除注册表项，调用 `IVirtualDesktopManagerInternal::SwitchDesktop` 仍会强制把动态幻灯片壁纸（`BackgroundType == 2`）回退成静态图；单屏检测到幻灯片配置时自动升格至软件托管的 `Independent` 模式（常驻原生桌面 0，将非活动工作区窗口停泊在桌面 1）可彻底规避。
- **Windows Explorer `DWPOS_FILL` 顶部 1/3 纵向裁切与 `CachedImage` 严格时间戳**：对非 16:9 竖高图（如 `3000×1909`、`2500×2071` 映到 `1920×1080`），Explorer 采用精确顶部偏置 **1/3** 纵向裁切（`(mon_h - out_h) / 3.0`）而非 50% 居中，且总是先写 `TranscodedWallpaper`、约 2.1–2.5 秒后才写完 `Themes\CachedFiles\CachedImage_<W>_<H>_POS<pos>.jpg`。因此 `CachedImage` 必须严格校验 `cached_image_mtime >= transcoded_mtime`（不可加反向容差，否则刚切换壁纸时会误选旧壁纸的 `CachedImage` 导致“桌面 2、概览 1”），过渡期内优先读新 `TranscodedWallpaper` 并配合 1/3 裁切与桌面像素级对齐。
- **`TaskbarRehideTracker` 同波突发去重与自动恢复**：切换壁纸或主题时 Explorer 会在数十毫秒内对 `Shell_TrayWnd` 及多个 XAML 子窗连发 4+ 次 `EVENT_OBJECT_SHOW`；因 `ShowWindowAsync(SW_HIDE)` 异步生效，未去重会瞬间误触发永久 `CloakOnly` 锁死，使任务栏不再收到 `SW_HIDE` 而重现。必须对 `< 400ms` 同波事件去重，并为 `CloakOnly` 设置 30s 自动恢复与壁纸/主题变更复位。
- **快速切换工作区 `DWM_CLOAKED_SHELL` 异步滞后**：`MoveViewToDesktop` 后 Windows 约延迟 15–60ms 才置位 `DWM_CLOAKED_SHELL`，`IndependentWorkspaceModel::reconcile()` 若立刻把未 cloak 窗口归入新活动工作区会导致窗口跨区错配与工作区误增；必须引入 `800ms` 迁移宽限期并仅在 `is_foreground == true` 时拉回活动工作区。
- **Windows `AutoColorization = 1` 换壁纸时触发动画掉帧**：开启“自动从背景选取主题色”后，每次切壁纸都会修改 `DWM\AccentColor` 并触发 `on_theme_changed`。若在概览开合动画期间同步重载全局 `GtkCssProvider` 或轮询隐藏态快捷设置（Audio/WLAN/BT/Power/Brightness），会直接造成 100–600ms 掉帧；必须延迟主题 CSS 同步至概览动画结束，并仅刷新已映射可见的快捷设置面板。
- **未聚焦全屏遮挡、Optimus/MPO 后台全屏闪黑与启动负图标缓存污染**：仅依赖 `GetForegroundWindow()` 判断全屏会在多屏失焦、关闭 Overview/弹窗或全屏先于 WINOME 启动时被顶栏遮挡，必须按显示器自顶向下遍历可见窗口 Z-order；在双显卡 Optimus + Intel 核显 MPO 环境下，若后台驻留未最小化全屏 DirectX/Vulkan 游戏，WINOME 在概览关闭 250ms 动画中途抢跑 `SPI_SETWORKAREA` / `overview_restack()`、在 `finish_hide()` 先 `SetForegroundWindow(游戏)` 再经 80ms 去抖晚隐藏 DComp 顶栏，或在空闲态因通知 Toast 唤醒 `Shell_TrayWnd` 反复回写 `SPI_SETWORKAREA` 与 `SetWindowPos(HWND_TOPMOST)`，都会迫使核显 DWM 重配 MPO 平面并造成「焦点窗外闪黑 1–2 秒」。现已通过 `overview_is_visible()` / `overview_blocks_workarea_or_restack()` 封锁关闭动画全程、`finish_hide()` 激活前调用 `prehide_panel_for_fullscreen_target()` + `evaluate_fullscreen_state_immediate()`、`maintenance_tick`/`MOVESIZEEND` 先判全屏后重断言、`WorkareaAssertGuard::DeferBackgroundFullscreen` 暂缓后台全屏期被动工作区回写，以及空闲态 `zorder_drifted()` 忽略 `WS_EX_NOACTIVATE`/`WS_EX_TOOLWINDOW`/`WS_EX_TRANSPARENT` 浮层全面根治。此外在 `media-worker` 尚未推送首份 `media.app_index` 快照（`app_index_revision() == 0`）或尚未就绪前，严禁将瞬态 RPC 失败写入 `g_neg_icon_cache`，否则会永久污染程序坞与应用网格图标直至重启。
- **跨进程对 `Shell_TrayWnd` 调用 `DWMWA_CLOAK` 必然返回 `E_ACCESSDENIED`（`0x80070005`）**：Windows 10/11 不允许非 Explorer 进程给 `Shell_TrayWnd` 施加 DWM Cloak；因此托盘右键若先 `ShowWindowAsync(SW_SHOWNOACTIVATE)` 再指望 Cloak 遮盖，必然把任务栏直接显示在右键菜单下方。正确做法是对常驻 `Shell_TrayWnd` 托盘项的左右键均优先直接调用隐藏态 `DesktopWindowContentBridge` 的 UIA `Invoke()` / `IUIAutomationElement3::ShowContextMenu()`（实测 `Shell_TrayWnd` 为 `SW_HIDE` 时其 UIA 按钮仍为 `enabled=True, offscreen=False`），仅在回退路径短暂显露并在派发后立刻 `SW_HIDE`（应用右键菜单归目标应用进程所有，`SW_HIDE` 任务栏不会关闭菜单）；同时 `NativeTaskbar` 须区分 Windows 溢出托盘窗与第三方应用右键菜单，后者打开期间仍应立即 `SW_HIDE` 任何意外冒出的 `Shell_TrayWnd`。
- **独立 `winome-settings.exe` 禁止用二级 `AdwWindow` 承载扩展设置/日志弹层**：在 Windows 下对二级 `AdwWindow` 调用 `gtk_window_set_transient_for()` 并在关闭时销毁，极易导致 Windows 将主 `SettingsWindow` 丢到最大化应用下方造成“关子窗主窗消失”的假象；统一改用 `libadwaita 1.5+` 内嵌式 `AdwPreferencesDialog` / `AdwDialog`（`adw_dialog_present()`）彻底消除 Win32 二级顶层窗焦点/Z-order 异常。
- **高权限壳层拉起 Medium-IL 伴侣应用与 SmartScreen 规避**：`winome.exe`（High IL）直接用 `ShellExecuteExW` 启动 `winome-settings.exe` 或普通应用会导致子进程继承 High IL（或触发重复 SmartScreen 拦截）；启动普通应用应经 Explorer `IShellDispatch2` 降权（`deelevate_launched_apps`），启动同目录 `winome-settings.exe` 应通过获取 Explorer 进程令牌调用 `CreateProcessWithTokenW` 以 Medium IL 无 SmartScreen 弹窗拉起。
- **Windows Fontconfig 中文用户名 UTF-8 / `CP_ACP` 路径冲突、旧版 Cantarell 缺陷与静态库 GResource 手动注册**：MSYS2 UCRT64 的 `libfontconfig-1.dll` 内部文件 I/O 在未启用 UTF-8 清单的进程中按 `CP_ACP` 解析路径，而 `libexpat` 解析 XML `<cachedir>` 强制要求 UTF-8；且 Win11 NTFS 默认禁用 8.3 短文件名，导致 `%LOCALAPPDATA%` 含中文用户名时 `FcConfigAppFontAddFile` 直接静默失败（`bundled=0`）。`fonts/winome-fonts.cpp` 对非 ASCII 且无 8.3 短路径的默认目录自动回退至 `C:\Users\Public\.winome-cache`（纯 ASCII、隐藏、`INTERACTIVE:(OI)(CI)(M)` 对提权与普通权限进程均安全可读写），且仅纯 ASCII 路径写入 `<cachedir>`；静态库内嵌 GResource 须使用 `--manual-register` 并在初始化时以 `extern "C"` 显式调用 `winome_fonts_register_resource()`（`g_static_resource_init`），避免链接器丢弃静态构造函数或 `get_resource()` 返回 `NULL`。同时历史遗留的 2011 版 42KB `Cantarell-Regular-5.ttf` 元数据字重错误（`weight=100` 而非 `80`）会导致西文/数字排版异常，现已弃用并改为默认 Windows 原生字体（`font_profile="system"`）+ 可选官方 GNOME 48+ `Adwaita Sans` 51.0 可变字体（`font_profile="adwaita"`，SIL OFL-1.1），支持通过 `pango_fc_font_map_set_config` + `pango_fc_font_map_config_changed` 免重启热切换。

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
- **双 Win32 OpenGL Surface 串行 VSync 降帧**：当显式使用阻塞式 Win32 GL 后端（`GLRenderer`/`NglRenderer`）时，顶栏（Panel）与概览（Overview）作为两个独立 OpenGL 顶层窗口会在同一主线程串行等待两次 `wglSwapBuffers` VSync，将帧率锁死在 30fps（`33.3ms/帧`）；采用默认 `GskCairoRenderer + DirectComposition` 非阻塞合成管线即可保持全帧 60fps 同步过渡（若需回切 GL 后端可参考 `src/shell-panel.h` 中的 `should_push_panel_overview_progress()` 节流策略）。
- **GTK 4.22 / 4.24+ Win32 DirectComposition 环境变量分叉与 Cairo 全帧合成策略**：
  - **GTK 4.24（MR `!9593` / `914cb8dc`）移除 `GDK_WIN32_FORCE_DCOMP`，改为 `GDK_DEBUG=dcomp`**：若仅设置旧变量 `GDK_WIN32_FORCE_DCOMP=1`，GTK 4.24+ 会静默忽略而不创建 DirectComposition，导致 GL/Vulkan 无法挂载并退回非合成 Cairo 路径，概览开合实测掉帧从 `0.24%` 暴涨至 `45.42%`。`main.cpp` 现通过 `merge_gdk_debug_dcomp()` 同时注入 `GDK_DEBUG=dcomp`（在已有 `GDK_DEBUG` token 时自动合并，并尊重 `GDK_WIN32_FORCE_DCOMP=0/false` 或 `no-dcomp` 显式关闭）与 `GDK_WIN32_FORCE_DCOMP=1`，兼容 GTK 4.22 与 4.24+ 两个分支（实测均保持 `0.24%–0.96%` 掉帧、`16.7ms` 均帧耗时），因此 CI 无需锁死 GTK 4.22.4。
  - **`GskCairoRenderer` + `GSK_DEBUG=full-redraw`**：GTK 4.22+ 在 DirectComposition 启用且未指定 `GSK_RENDERER` 时默认选择 `GskGLRenderer`，其辅助 `GdkWin32GL` 副窗缺乏逐像素 Alpha 透明（导致圆角浮层出现黑角、冷开启 ~566ms 着色器卡顿与 `DWMWA_CLOAK` 风险）；改为 `GSK_RENDERER=cairo` 走 `DXGI_ALPHA_MODE_PREMULTIPLIED` 预乘合成链，并由 `merge_gsk_debug_full_redraw()` 在检测到 `GDK_WIN32_FORCE_DCOMP` 或 `GDK_DEBUG=dcomp|all` 时合并 `GSK_DEBUG=full-redraw`（规避 `ResizeBuffers` 后局部脏矩形触发 `DXGI_ERROR_INVALID_CALL` 永久冻结，尊重 `WINOME_ALLOW_PARTIAL_REDRAW=1`），配合 `overview-wallpaper.cpp` / `dcomp-wallpaper-layer.cpp` 后台预建 `CAIRO_FORMAT_RGB24` 壁纸表面与动画期 `CAIRO_FILTER_FAST` 实现 60fps 满帧；同时通过 `gtk_native_get_renderer()` 查询真实后端，切忌使用 `gsk_renderer_new_for_surface()` 做假探针。
- **概览悬停辅助窗（`g_chrome_window`）与顶栏必须在 `WM_WINDOWPOSCHANGING` 锁定几何并在绘制后解除 `DWMWA_CLOAK`**：GDK4 Win32 在 `gtk_widget_set_visible(win, TRUE)` 后的帧时钟阶段才延迟调用 `ShowWindow(SW_SHOWNORMAL)`，会以旧坐标/默认尺寸临时触发 `WM_WINDOWPOSCHANGING` 与 `WM_ACTIVATE`，使关闭按钮闪现错位残影并抖动概览焦点；顶栏在 `ShowWindow(SW_HIDE/SW_SHOWNOACTIVATE)` 恢复或会话解锁后若未重排 Z 序并触发 GTK DComp 重绘也会位置漂移或视觉不可见。已在 `src/overview-chrome.cpp` 为 `g_chrome_window` 锁定 `want_rect` 与首帧 `after-paint` 解遮罩（原 `Icon`/`Caption` 已合入 `DCompOverviewChromeHost` 彻底消除 GTK 窗口闪动），并在 `fullscreen-watcher.cpp` 为顶栏安装 `panel_subclass_wndproc` 锁定带区、解遮罩置顶并触发延迟重绘。
- **Windows Named Pipe `DisconnectNamedPipe` 丢弃未读数据与无界 `FlushFileBuffers` 死锁**：`WriteFile` 后若直接 `DisconnectNamedPipe`，内核会立刻丢弃客户端尚未读完的回复字节；而直接调用 `FlushFileBuffers` 在客户端挂起不读时会永久阻塞 IPC 线程。正确做法是在 `FILE_FLAG_OVERLAPPED` 管道上投递 1 字节异步 `ReadFile` 并等待至多 `300ms`（正常客户端读完 `CloseHandle` 会立刻以 `ERROR_BROKEN_PIPE` 唤醒），超时再 `CancelIo` + `DisconnectNamedPipe`。
- **分离线程严禁引用函数内 `static` 对象**：任何 `.detach()` 后台线程若捕获函数内局部 `static` 引用，在进程 `exit(0)` 销毁静态对象时会竞态崩溃或导致测试退出挂死（如 `winome-tests` 30s 超时）；必须改用堆分配的 `std::shared_ptr` 延长共享状态生命周期。
- **GTK 4.18+ 在 Windows 上尝试拉起 XDG Portal 导致 13–16s 启动挂死**：GTK 4.18+ 默认尝试经 `gdbus.exe` 连接 XDG Desktop Portal，在 Windows 环境下会阻塞主线程长达 13–16 秒。`src/main.cpp` 与 `settings/main.cpp` 必须在 `gtk_init()` / `g_application_run()` 前显式关闭 Windows 下的 XDG Portal 探测。
- **跨线程同步派发到 GTK 主循环（`run_on_gtk_main_sync`）严禁在栈上存放共享状态**：当工作线程等待 `g_idle_add` 回调超时返回后，若回调仍晚到并在主线程解引用调用方栈上的状态结构，会直接引发 Stack UAF `SIGSEGV`。`src/dev-channel.cpp` 已改为 `std::shared_ptr` 托管四态状态机（`Pending` / `Running` / `Done` / `Cancelled`），超时仅原子置 `Cancelled` 并安全放弃写回。
- **原生任务栏恢复与崩溃自愈顺序（先解裁切/解隐藏再 `ABM_SETSTATE`）**：隐藏原生任务栏时使用了 `0×0` `SetWindowRgn` 裁切与 `DWMWA_CLOAK`，恢复时必须先清除裁剪区域并同步 `SW_SHOW`，再对可见的 `Shell_TrayWnd` 调用 `ABM_SETSTATE`（否则 Win11 Explorer 退出自动隐藏后仍停留在空区域或未滑回屏幕）；同时进程内崩溃信号处理器严禁同步调用 `SHAppBarMessage`（此时进程自建 `TrayHost` 可能仍存在引发自锁），应仅做无锁解裁切与显窗，由独立 `--watchdog` 进程在目标退出后执行完整 `ABM_SETSTATE` 与全屏工作区还原。
- **副屏运行期工作区恢复禁传 `SPIF_SENDCHANGE`**：运行期切屏或副屏全屏退出时，若对 `SPI_SETWORKAREA` 传入 `SPIF_SENDCHANGE`，任意挂起顶层窗都会阻塞调用方数秒；仅允许在进程退出清理阶段按需传 `SPIF_SENDCHANGE`，运行期一律传 `0` 并走非阻塞按屏限流的异步定向通知。

---

## 4. 样式复刻与排查方法论

1. **做浮层前先查主题 CSS**：[gnome-shell-dark.css](../src/theme/gnome-shell-dark.css) 已自带 `.popup-menu`、`.quick-toggle-menu`、`.popup-menu-item`、`.header` 等完整规则，通常只需对齐上游 JS 节点树与类名，无需手写补充 CSS。
2. **优先静态对照查证**：比对上游 `.scss` + 上游 `.js` 节点结构 + 产物 `gnome-shell-gtk4.css`，比运行时盲探更准确。
3. **验证探针有效性**：切勿用 `gtk_style_context_lookup_color` 检测 `:checked` 等状态伪类——它在标准对照组（`GtkToggleButton` + `button.quick-toggle:checked`）上同样返回失败。当探针在对照组上失效时，应立即否定探针而非据此修改业务逻辑。
4. **验证构建期检查器有效性**：每次为 `check-st-css-coverage.py` 或 `check-widget-classes.py` 添加规则时，必须通过**人为注入已知缺陷**确认脚本确实报错；仅靠“绿灯通过”不能证明检查有效，同时注意增量构建不会重跑未修改的规则，必要时删除产物强行重编。
5. **GUI exe 输出行为**：由于工程启用了 `win_subsystem: 'windows'`，在 bash 下直接运行无法把 stdout 落盘到控制台，诊断输出默认按 `5MB` 上限轮转追加写入 `%LOCALAPPDATA%\WINOME\winome.log`（旧日志保留为 `winome.prev.log`）。

---

## 5. WinRT 桥接与设备环境说明

- **蓝牙 / SMTC / 通知真实数据源（已落地）**：针对 UCRT64 缺少 `ucrt64/include/winrt` 头文件的问题，`winrt-bridge.cpp` 通过运行时加载 `combase.dll`（`RoGetActivationFactory` / `WindowsCreateString`）与裸 COM/WinRT vtable 指针在后台 MTA 线程访问 `Windows.Devices.Radios.Radio`、SMTC 与 `UserNotificationListener`，无需引入 C++/WinRT 编译依赖即可工作；若系统策略禁用未打包进程访问通知监听，按 `access_allowed == false` 安静降级。
- **无线与硬件可选依赖**：Wi-Fi 枚举与连接依赖目标主机存在真实无线网卡及系统 `wlanapi.dll`，蓝牙依赖蓝牙适配器与系统 Radio 接口；无相应硬件的台式机/虚拟机将按能力探针静默降级，不影响其余界面功能。
