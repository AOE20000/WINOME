# 主题管线、St 引擎与 UI 复刻规范

WINOME 以 sassc 编译后的上游样式表 [gnome-shell-dark.css](../src/theme/gnome-shell-dark.css) 作为唯一视觉真源，通过“运行时 St 查询 + 构建期 GTK4 转换”双管线驱动 UI。

---

## 1. 双 CSS 管线

<!-- excerpt:start -->
WINOME 直接以上游 GNOME Shell 样式表为视觉基准，结合构建期样式转换与运行时原生样式求值引擎，确保顶栏、快捷面板、日历通知中心与概览界面的间距、圆角和动效与原生 GNOME 保持一致。
<!-- excerpt:end -->

两份样式表通过 [winome.gresource.xml](../src/theme/winome.gresource.xml) 一并打入 GResource（前缀 `/org/winome/theme`）：

1. **原始版 `gnome-shell-dark.css`** → 供运行时 St 引擎查询；
2. **转换版 `gnome-shell-gtk4.css`** → 由 [convert-st-css.py](../tools/convert-st-css.py) 生成，供 GTK4 `GtkCssProvider` 加载（0 解析报错）。

### 运行时 St CSS 引擎（`st-compat/` + `src/st-engine.{h,cpp}`）

完整抽取 GNOME 的 libcroco + `st-theme-node` 样式求值引擎（去除 Clutter / Cogl 依赖），在运行时精确查询无法直接由 GTK4 CSS 表达的 St 专有属性（如 `icon-size`、`spacing`、`-natural-hpadding`、em 换算与父链级联继承）：

| 组件 | 来源 | 用途 |
|------|------|------|
| `st-compat/croco/` | libcroco | CSS 词法与语法解析（21 个 `.c` 文件，纯 GLib） |
| `st-theme.c` / `st-theme-node.c` | gnome-shell | 样式表加载、级联与属性求值（4892 行核心） |
| `st-shadow.c` / `st-border-image.c` / `st-icon-colors.c` | gnome-shell | St 派生数据类型 |
| `st-compat.h` / `st-compat-impl.c` | WINOME | `CoglColor` / `ClutterActorBox` shim 与极简 `StThemeContext` / `StSettings` |
| `src/st-engine.{h,cpp}` | WINOME | C++ 封装，支持复合选择器查询（例如 `#panel .panel-button .system-status-icon`） |

---

## 2. St → GTK4 转换规则与自检

### 核心转换规则（`tools/convert-st-css.py`）

| GNOME (St) | GTK4 等价处理 | 说明 |
|------------|--------------|------|
| `st-mix()` / `st-lighten()` / `st-darken()` / `st-transparentize()` | 委托 `st-css-eval` | 链接 `st-compat` 执行 St 原生 C 颜色数学，保证与 GNOME 逐字节一致，不在 Python 中重写 |
| `-st-accent-color` / `-st-accent-fg-color` | 委托 `st-css-eval` | 解析为 `#3584e4` / `#ffffff` |
| `box-shadow: inset 0 0 0 100px <c>` | 改写为 `background-color: <c>` | 规避 GTK4 大 spread 内阴影渲染 bug |
| `width` / `height` | `min-width` / `min-height` | St 的 `width`/`height` 语义为下限 |
| `max-width` / `max-height` | `max-width` / `max-height` | **必须单独映射到 `max-*`**；若误映射到 `min-*` 会丢失固定胶囊上限（例如 `.quick-toggle` 固定 12em 网格会垮掉） |
| `-natural-hpadding` | `padding-left` + `padding-right` | 展开为两条声明 |
| `:insensitive` | `:disabled` | 伪类重映射 |
| `:overview` / `:unlock-screen` / `:rtl` 等 | 整条规则丢弃 | 避免剥离伪类后误生效到默认态 |
| `:ltr` 与逗号分组中的可保留子选择器 | 按子选择器粒度过滤 | `_clean_subselector()` 与多行选择器续行保留有效 `:ltr` 与同组其余选择器 |
| `!important` | 剥离 | GTK4 对 `box-shadow` 等不支持 |
| 省略 `transition-property` 的计时规则 | `inject_transition_property()` 后处理补全 | St 省略时默认 `background-color`，GTK4 无默认值会导致 hover 硬跳变；按块补 `background-color, color, border-color, box-shadow` |

> ⚠️ 修改 `convert-st-css.py` 时的原则：`inject_transition_property()` 必须保持**纯文本输出后处理**，不要重构主解析循环；同时识别独立 `}` 行和挂在最后一条声明上的闭合括号（如 `padding: 9px 12px; }`），改动后需用 `diff` 确认只有新增行。

### 构建期与结构自检工具

1. **样式属性覆盖率门禁**（[check-st-css-coverage.py](../tools/check-st-css-coverage.py)，经 [convert-then-check.py](../tools/convert-then-check.py) 接入 Meson 构建步骤，失败即中止构建）：
   - `coverage`：上游属性必须全部落在 `RENAME` / `EXPAND` / `DROP` 或显式 `GTK4_NATIVE` 中（三张表直接正则读取 `convert-st-css.py`，禁止隐式透传）；
   - `pass-through`：声明为 GTK4 原生的属性必须真正进入输出；
   - `semantics`：同时设定 `min-width` + `max-width`（或 `min-height` + `max-height`）的规则不可丢失上限；
   - `transitions`：输出中所有带 `transition-duration` 的规则数不得超过带 `transition-property` 的规则数（采用**数量比较**而非存在性检查，防止面板硬编码或残留规则掩盖回归）。
   - 当前基线：`OK  83 upstream properties all accounted for; 50 reached the GTK4 stylesheet.`
2. **控件类名结构检查**（[check-widget-classes.py](../tools/check-widget-classes.py)）：
   - 交叉核对 `gnome-shell-gtk4.css` 中的作用域样式类与 C++ 源码中的 `gtk_widget_*_css_class` 调用，抓出「样式存在但代码未建节点」或「代码加了但样式表未定义的死类」。
   - 当前基线：`OK  147 styled classes; 78 created by the source; 0 optional, 63 styled-but-unused.`

---

## 3. Clutter 动效层（`src/easing.{h,cpp}`）

GTK4 没有内置动画框架（无 `GtkAnimation`），而上游广泛依赖 `Clutter.EaseFunction`：

- **曲线**：精确移植 Clutter `clutter-easing.c` 的 cubic-bezier 参数（默认 `ease_out_cubic = (0.215, 0.61, 0.355, 1.0)`；`ease_out_back = (0.34, 1.56, 0.64, 1.0)` 在 `t≈0.6` 过冲至 ~1.0966 后回落）。
- **求解**：Newton-Raphson + **二分法兜底**（`ease_out_back` 导数趋零会导致纯 Newton 停滞）。
- **驱动**：`gtk_widget_add_tick_callback` 对齐显示器 vblank，tween 状态随 widget 销毁释放。
- **上游时长常量**：`QUICK_SETTINGS_ANIMATION_TIME = 400`（`quickSettings.js:17`）、`BOXPOPOVER_ANIMATION_TIME = 150`（`boxpointer.js:14`）。
- **菜单两阶段串行居中展开/收起**（`quickSettings.js:464 / :500`）：
  - 在 `quick-settings.cpp` 中复刻 `QuickToggleMenu` 内联手风琴抽屉的两阶段展开与淡入（高度补间与内容显隐同步控制，呈现从中心向外展开的质感而非整块向下滑动）；
  - open：先做高度补间，完成后淡入；
  - close：先淡出（`opacity → 0`），完成后收起高度并隐藏窗口。
  - **不能在关动画前调 `gtk_widget_set_visible(FALSE)`**，否则窗口掉出 topmost 队形且淡出不可见；完成回调仅持 window 引用，不碰已随窗口销毁释放的 `PanelPopover`。

---

## 4. 顶栏与快速设置结构移植要点

### 顶栏（`src/shell-panel.cpp`）

- **控件树**：Activities = `.panel-button#panelActivities` 内含自定义 `WinomeActivitiesBtn`（不用 `GtkBox`，否则会被 `#panel .panel-button#panelActivities box` 规则施加多余 padding）；时钟 = `.panel-button.clock-display` 内含 `.clock` label；状态区 = `.panel-button` 内含 `.panel-status-indicators-box` + 图标。
- **点击去聚焦**：所有面板按钮必须调用 `gtk_widget_set_focus_on_click(FALSE)`，否则 GTK4 点击后保留 `:focus` 状态导致高亮“粘住”。

### 快速设置网格与二级菜单（`src/quick-settings.cpp`、`src/quick-settings-primitives.{h,cpp}`）

- **网格顺序与 `colSpan`**（对齐 `panel.js:381-405`）：`N_QUICK_SETTINGS_COLUMNS = 2`。前 3 行（系统项、音量滑块、亮度滑块）占满 2 列；之后 11 个半行内置开关按网络、蓝牙、电源模式、夜间模式、深色主题、勿扰模式、副屏工作区、键盘、飞行模式、投屏（Cast）、屏幕旋转依次排列，维持固定 `12em` 胶囊视觉分组；末尾固定挂载跨 2 列的 `.background-apps-quick-toggle`（「后台应用」折叠入口，无后台/托盘项且抽屉收起时自动隐藏，与 `tray_location` 联动）。
- **自绘滑块 `WinomeQuickSlider`（`src/quick-settings-primitives.{h,cpp}`）**：无完整 GTK 主题环境下，`GtkScale` 会退化为 2×2px 且难以拖动，故直接继承 `GTK_TYPE_WIDGET` 实现 `snapshot` 自绘 accent 进度条与圆形手柄，并通过统一 `shell-touch-compat` 的 `attach_touch_1d_drag()` 覆盖整个 `.slider-bin` 热区，兼容鼠标/触屏点选、跟手拖拽与滚轮调节。
- **`:checked` 状态误判排查结论**：早先曾怀疑 `:checked` 规则被转换器丢弃，后经源码与产物 CSS 对照确认 `.quick-toggle:checked { color: #fff; background-color: #3584e4 }` 与 `GTK_STATE_FLAG_CHECKED` 一切正常；此前“看着不像”的真正原因是二级菜单缺失 `.header` 以及 `max-width` 映射丢失。
- **二级菜单结构（`QuickToggleMenu`）**：
  - 顶部 `.header` 网格（`winome_quick_menu_header_new()`）：24px `.icon` 圆形徽章（`999px` 圆角，激活加 `.active` 蓝色填充）+ `.title` + `.subtitle`；
  - 菜单容器自身携带 `.quick-toggle-menu`（`@extend %card`，`#47474c` 底、24px 圆角），行条目（`.popup-menu-item`）直接作为其子节点——**严禁再套 `.popup-menu-content` 或外层卡片**，否则出现双层圆角边框；
  - 胶囊内 `>` 箭头手势设为 `GTK_PHASE_CAPTURE` 并在 `pressed` 中 `gtk_gesture_set_state(..., GTK_EVENT_SEQUENCE_CLAIMED)`，阻止点击冒泡翻转外层 `GtkToggleButton`。
- **`BoxPointer._reposition()` 定位**（对齐 `boxpointer.js:480`）：
  ```text
  margin = 4 * arrow_border_radius + arrow_border_width + arrow_base  // 4*22 + 1 + 20 = 109
  resX   = anchorCenterX - (margin / 2 + (natWidth - margin) * 0.5)
  resX   = clamp(resX, workarea.x + arrow_rise, workarea.x + workarea.width - (arrow_rise + natWidth))
  resY   = anchorBottom + boxpointer_gap                              // + 4px
  ```
  不能简单按锚点右缘对齐，否则多出的 `margin/2`（约 54px）会让菜单整体左偏。


## 5. 全壳 UI 组件与视觉对齐现状

- **CSS 转换恢复与 Adwaita 隔离（`tools/convert-st-css.py`）**：
  - `_clean_subselector()` 按逗号分组子选择器粒度保留 `:ltr` 与同类有效子选择器，修复 `main()` 多行选择器续行误丢弃问题（回归用例见 `tests/test-css-converter.py`）；全套上游 St 属性已有 `50 / 83` 进入转换后 GTK4 样式表。
  - `GTK4_BUTTON_OVERRIDE` 补全 Adwaita 按钮样式重置、`.page-indicator` 重置、`switch.toggle-switch` 与 `> slider` 样式、`.quick-settings-popover-window` 与 `.winome-overview` 内嵌滚动条样式，以及 `.winome-overview popover.background`、`window#winomeToastWindow` 透明与 `.quick-toggle-menu { margin-top: 0; }`（保证 `BoxPointer` 箭头紧贴弹出面板）；`tools/check-widget-classes.py` 纳入 `toggle-switch` 可选前缀。
- **内置图标、统一字体注入与 `StEngine` 运行时指标**：
  - [winome.gresource.xml](../src/theme/winome.gresource.xml) 内置 13 个上游 GNOME symbolic SVG（`carousel-arrow-*`、`cog-wheel`、`dark-mode`、`group-collapse`、`notification-expand`、`ornament-check`、`preview-close`、`screenshooter`、`background-app-ghost`、`check`、`message-indicator`、`no-notifications`）及 `calendar-today.svg`、`workspace-placeholder.svg`。
  - 壳层顶层窗口（`shell-panel.cpp`、`notifications.cpp`、`shell-modal-lightbox.cpp`、`settings-window.cpp`、`osd-window.cpp`、`overview-view-lifecycle.cpp` 的 `OverviewView::m_window` 与 `overview-chrome.cpp` 的 `g_chrome_window`）统一调用 `winome::install_bundled_fonts()`，并全量接入 `StEngine::get()` 解析主题指标（`tests/test-core-config.cpp` 通过 `test_st_engine_theme_metrics()` 校验）；`shell-panel.cpp` 按 GNOME 42+ `BoxPointer._drawBorder()` 规则在显式定义 `-arrow-background-color` 或 `-arrow-border-width > 0` 时绘制指示角，默认保持纯圆角悬浮卡片外观。
- **核心交互弹窗与扩展 UI 组件**：
  - **Quick Settings 与通知**：电源子菜单含 `Quit WINOME`，底部挂载 `.background-apps-quick-toggle` 与 `.background-app-item` 折叠抽屉；Wi-Fi 加密接入使用 `.modal-dialog` 模态密码弹窗（`modal-dialog-linked-button`）；`calendar.cpp` 选中日期应用 `GTK_STATE_FLAG_SELECTED`，`dnd_switch` 启用 `toggle-switch` 与 `set_focus_on_click(FALSE)`。
  - **GNOME 级应用网格（`src/app-grid.cpp`）**：完全对齐上游 `IconGrid` 瓦片尺寸、内边距、溢出级联与底部防裁切；接入 `WinomeAppIcon`（`GSK_SCALING_FILTER_TRILINEAR`）、完整拖拽排序与合建文件夹（`.overview-tile.app-folder` 2×2 预览）、独立分页居中 `.app-folder-dialog`、固定瓦片槽位隔离悬停标签展开（消除网格拉伸）、Dash ↔ App Grid 双向拖拽、右键 AppMenu popover、零重载缓存与双击 Win 键平滑切入 `APP_GRID`。
  - **统一置顶 OSD（`src/osd-window.{h,cpp}`）**：合并工作区切换指示器与纯状态驱动 GNOME 媒体/音量/WMI 亮度 OSD 为单一透明胶囊顶层窗（白色 symbolic 图标着色 + 0%/100% 边界反馈）。
  - **动态壳层主题、GNOME 9 色 Adwaita 强调色映射与独立设置同步（`src/shell-theme.{h,cpp}`、`settings/settings-window.cpp`、`src/window-theming.cpp`）**：支持 `shell_theme_mode`（`dark` / `light` / `auto`）与 `follow_windows_accent`（默认关闭）。开启跟随时，主壳通过 `winome_shell_snap_accent_to_gnome_palette()` 在 OKLab 感知空间将 Windows `AccentColor` 映射至 GNOME / `libadwaita 1.6+` 官方 9 色 Adwaita 调色板（Blue `#3584e4` / Teal `#2190a4` / Green `#3a944a` / Yellow `#c88800` / Orange `#ed5b00` / Red `#e62d42` / Pink `#d56199` / Purple `#9141ac` / Slate `#6f8396`），动态 CSS 完整覆盖 `.quick-toggle:checked`、分体箭头、焦点描边、子抽屉图标、`.calendar-today`、概览缩略图/Dash 高亮及 `WinomeQuickSlider`；独立设置窗口 `winome-settings.exe` 默认锁定 Adwaita 蓝（不跟随 Windows 强调色），开启跟随后直接交由 `libadwaita` 原生 9 色映射，确保主壳与设置视觉完全统一；托盘与后台应用闪烁提醒统一通过 `.tray-attention` 颜色高亮呈现。
  - **全 6 种壁纸适配与零跳变裁切（`src/overview-layout.cpp`、`src/wallpaper-resolver.cpp`）**：支持 `Fill`/`Fit`/`Stretch`/`Tile`/`Center`/`Span` 六种 Windows 壁纸适配模式，`Fill` 纵向裁切对齐 Explorer 顶部 1/3 锚点并优先直读最新预合成 `CachedImage_<W>_<H>_POS<pos>.jpg`。
  - **顶栏输入法切换器、主题化 `Win+X` 与原生 GNOME 设置中心**：顶栏提供 GNOME 风格语言/输入法切换器（`show_ime_indicator`）及主题化 `PanelPopover` 版 `Win+X` 系统快捷菜单（`custom_win_x_menu`）；独立设置应用 `winome-settings.exe` 基于 `AdwNavigationSplitView` + 响应式 `AdwBreakpoint` + `AdwPreferencesDialog` / `AdwDialog` 内嵌弹层提供 16 个原生面板与扩展/DEV 模块管理。
  - **运维、会话与通用声明式扩展界面**：60 秒倒计时会话确认弹窗（`src/end-session-dialog.{h,cpp}`）、纯 Win32 零 GTK 依赖崩溃恢复弹窗（`src/crash-dialog.{h,cpp}`）、Looking Glass 6 页开发者控制台（`src/looking-glass.{h,cpp}`）、`Alt+F2` 运行弹窗（`src/run-dialog.{h,cpp}`，支持静默目标预检并内联提示错误）以及覆盖顶栏、控制中心（头/网格/底）、日历、概览搜索、右键菜单与扩展偏好页的全壳通用声明式 GNOME/Adwaita 扩展槽位（`src/plugin-ui-schema.cpp`、`src/plugin-ui-gtk.cpp`、`settings/plugin-ui-adw.cpp`）。
