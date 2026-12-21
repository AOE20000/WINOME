/* SPDX-License-Identifier: GPL-2.0-only
 * WINOME Official Website Application Controller
 * Coordinates Style A (Dark) <-> Style B (Light) Day/Night toggle,
 * seamless scroll-scrubbed Overview MG backdrop, live docs/*.md stream excerpts,
 * SPA hash routing (#/ vs #/docs/<path>#<anchor>), ZH/EN i18n, and GitHub Releases probe.
 */
(function () {
  "use strict";

  document.documentElement.classList.add("js");

  const EN = {
    page_title: "WINOME — A Native GNOME Shell Desktop for Windows",
    skip: "Skip to content",
    nav_overview: "Overview",
    nav_workspaces: "Workspaces",
    nav_sys: "System",
    nav_arch: "Safety",
    nav_ext: "Extensions",
    nav_start: "Quick Start",
    nav_docs: "Docs",
    nav_download: "Download",
    theme_to_light: "Switch to Light Mode",
    theme_to_dark: "Switch to Dark Mode",
    hero_badge: "Standalone Desktop · Not a Theme Pack · Windows 10 / 11",
    hero_title: 'Bring <span class="accent-text">GNOME Shell</span> straight to Windows.',
    hero_sub:
      "Not a skin pack, not a VM. Built with GTK4 & libadwaita directly on native Windows APIs—bringing Activities Overview, per-monitor workspaces, a 16-panel standalone GNOME Settings app, sandboxed extensions, notifications, and system tray.",
    trust_bar:
      "<span>No DLL Injection</span> <span>Medium-IL App Launch</span> <span>Process Isolation</span> <span>Auto Taskbar Restore</span>",
    cta_download: "Download Portable",
    cta_explore: "See How It Works ↓",
    cta_docs: "Documentation ↗",
    cta_prereq: "Before you download (permissions & requirements)",
    m1_u: "Monitor Modes",
    m1_l: "Independent / Primary Only / Sync All",
    m2_l: "Core binary (~26MB portable zip)",
    m3_u: "Hz",
    m3_l: "Matches each display's refresh rate",
    m4_u: "DLL Injection",
    m4_l: "Taskbar restored on exit, crash, or kill",
    metric_note:
      '"0 DLL Injection" means no code injected into system processes and no system files modified. WINOME temporarily hides the native taskbar while running (requires Administrator) and restores it via a separate watchdog on exit or crash.',
    ov_eyebrow: "01 · ACTIVITIES OVERVIEW",
    ov_title: "Tap Win to open your whole desktop",
    ov_lead:
      "Press Win once to reveal live window thumbnails, workspace pills, and the Dash. Press again to close, or start typing right away to search.",
    ov_f1_t: "Three states, interruptible anytime",
    ov_f1_d:
      "Hidden, Window Picker, and App Grid share one animation timeline you can reverse mid-flight. Double-tap Win within 550ms to jump straight to the App Grid.",
    ov_f2_t: "Just start typing to search",
    ov_f2_d:
      "No need to click a search bar. Type to match desktop apps, Store/UWP apps, open windows, and apps nested inside Start Menu folders.",
    ov_f3_t: "App Grid, Unread Badges & Jump Lists",
    ov_f3_d:
      "Reads pinned apps and Start Menu folders one-way into paged grid tiles with drag-to-folder creation, unread badges, and right-click Jump Lists—launching apps de-elevated at normal Medium IL.",
    ov_f4_t: "High-refresh feel & ground-truth slideshow wallpaper",
    ov_f4_d:
      "Uses GNOME Shell's 250ms transition curves across 60–360Hz displays and syncs Windows 11 slideshow wallpapers via <code>PaintDesktop</code> (atomically exported for plugins) so every monitor opens together without flicker.",
    ov_f5_t: "Keeps native Windows Snap & shortcuts",
    ov_f5_d:
      "Non-conflicting shortcuts go straight to Windows—keeping <code>Win+←/→/↑/↓</code> Snap &amp; Snap Assist, <code>Alt+Tab</code>, <code>Win+E</code>, <code>Win+V</code>, and <code>Win+Shift+S</code> untouched.",
    ov_f6_t: "Hardware multi-touch & touchpad gestures",
    ov_f6_d:
      "Reads touchscreen input directly via HID Digitizer and pointer frames to cleanly separate 1-finger window drags from 2-finger swipes—alongside Precision Touchpad gestures for workspaces, App Grid, and cross-screen peek.",
    ov_md_fallback:
      "Primary and secondary displays share one overview engine: desktops and window previews sync in a single pass and appear together, with search, drag-and-drop, Dash, and the paged App Grid on every screen.",
    jump_arch_ov: "Read Overview Architecture",
    jump_shortcuts: "View Shortcuts",
    ws_eyebrow: "02 · MULTI-MONITOR WORKSPACES",
    ws_title: "Every display runs a full GNOME desktop",
    ws_lead:
      "Windows forces all monitors to switch virtual desktops together. WINOME gives each display its own workspaces, top bar, hot corner, and overview—or syncs them when you want. Preview the three modes below:",
    mode_ind: "Independent",
    mode_pri: "Primary Only (Choose Screen)",
    mode_span: "Sync All",
    mode_desc_ind:
      "<strong>Independent (Default):</strong> Each monitor keeps its own workspace list, so switching Screen 1 leaves Screen 2 untouched.",
    mode_desc_pri:
      "<strong>Primary Only (Promote Secondary):</strong> Workspaces switch only on the Shell primary while other displays stay pinned. Picking this mode from a secondary display promotes it to primary, with optional Windows primary sync.",
    mode_desc_span:
      "<strong>Sync All:</strong> Every monitor switches in lockstep with Windows virtual desktops while keeping a full Dash and smooth workspace transitions on each screen.",
    ws_f1_t: "Full shell on every screen",
    ws_f1_d:
      "Each display gets its own top bar, top-left hot corner, and locally anchored popovers. Monitor hotplug, DPI scaling, and refresh-rate changes reflow automatically.",
    ws_f2_t: "Independent or linked overviews",
    ws_f2_d:
      "Open the overview on one monitor at a time or link all displays together in Settings. Every monitor keeps a full Dash in all modes.",
    ws_f3_t: "Cross-monitor peek & 4-way window flick",
    ws_f3_d:
      'Use <code>Shift + Scroll</code> or a 2-finger vertical touchscreen swipe in Overview to smoothly peek into another display\'s workspaces and click a window to pull it over. Dragging a window reveals neighboring-display pills (including "Activate on Screen") and supports 4-way inertia flicking across monitors.',
    ws_f4_t: "Software multi-workspace fallback & AppBar reservation",
    ws_f4_d:
      "If Windows Virtual Desktop COM fails or trips, WINOME falls back seamlessly to its built-in software multi-workspace engine instead of dropping to one desktop. A dedicated worker manages native <code>SHAppBarMessage</code> work-area reservation so secondary taskbars and fullscreen windows never bounce.",
    ws_md_fallback:
      "Hot-switch between Independent per-monitor workspaces, Primary Only (with dynamic promotion and optional Windows primary sync), and Sync All—keeping a full Dash on every screen.",
    jump_arch_ws: "Read Multi-Monitor Design",
    sys_eyebrow: "03 · SYSTEM CONTROL & NOTIFICATIONS",
    sys_title: "Notifications, tray, and device controls—all built in",
    sys_lead:
      "Click the clock for notifications, media controls, and calendar. On the right, your system tray and Quick Settings switch audio outputs, connect or disconnect paired Bluetooth devices, and control power, brightness, Wi-Fi, and light/dark themes—synced both ways with Windows.",
    sys_f1_t: "Two-column Date & Notification Center",
    sys_f1_d:
      "Clicking the clock opens a two-column popover: Windows notifications and SMTC media controls on the left, monthly calendar and world clock on the right, and a Do Not Disturb switch below.",
    sys_f2_t: "Stacked notifications, deep links & synced clear",
    sys_f2_d:
      "Per-app notifications stack neatly with one-click expand. Click any notification or action to jump straight to its app, dismiss items or groups in sync with Windows, and get live SMTC media card updates.",
    sys_f3_t: "Audio output switching & Bluetooth controls",
    sys_f3_d:
      "Expand the volume menu to switch playback devices in one click; open Bluetooth to see paired devices clearly labeled Connected or Paired and connect or disconnect directly.",
    sys_f4_t: "Hybrid self-hosted tray & Background Apps",
    sys_f4_d:
      "Merges a self-hosted <code>Shell_TrayWnd</code> with Explorer fallback icons for elevated/driver trays, 0ms native right-click menus, pinned icons, and color-coded attention alerts. Background Apps aggregates by process count with single-button progressive force-kill escalation.",
    sys_f5_t: "Quick Settings, IME, Win+X & zero-flash hardware OSD",
    sys_f5_d:
      "Two-column quick toggles for 3-level power modes, display brightness, Wi-Fi WPA3/password connect, DND/Night Light/Airplane, and Game Quiet Mode—plus a TSF multi-profile IME switcher, themed <code>Win+X</code> menu, and zero-flash Win11 hardware volume/brightness OSD suppression.",
    sys_f6_t: "Split light/dark & GNOME 9-color Adwaita accent",
    sys_f6_d:
      "Switch app and system themes independently without touching wallpaper slideshows. Following Windows accent snaps colors in OKLab space to the official 9-color GNOME/Adwaita palette, while standalone Settings defaults to crisp Adwaita Blue and syncs on opt-in.",
    sys_md_fallback:
      "Uses upstream GNOME Shell CSS as the single visual source of truth via the St engine and converter pipeline, while isolated backend domains push event-driven system updates back to the panel.",
    jump_theme_doc: "Read Theme & UI Pipeline",
    jump_sys_doc: "Read System Integration Docs",
    shot_alt:
      "WINOME live desktop screenshot showing top bar, Activities overview, workspaces, Dash and Quick Settings",
    shot_zoom: "Click to view full resolution ⤢",
    arch_eyebrow: "04 · SAFETY & ISOLATION",
    arch_title: "At worst, you get your Windows desktop right back",
    arch_lead:
      "WINOME separates the UI shell from background system services into isolated processes—no code injection, no system file edits. A standalone watchdog stays active and restores your native taskbar and workspaces on exit, crash, force-kill, or sign-out.",
    sf_1_t: "3-tier isolation, app de-elevation & zero injection",
    sf_1_d:
      "The shell, standalone Medium-IL Settings app, and three zero-GTK workers run isolated; launched apps de-elevate automatically via Explorer, plugins sit behind a kernel Job Object IPC fence, and nothing injects into <code>explorer.exe</code>.",
    sf_2_t: "Four exit paths, one recovery path",
    sf_2_d:
      "Records your native taskbar, multi-monitor work area, and hardware OSD state before hiding them. Normal exit, crash, Task Manager kill, or sign-out all restore them cleanly.",
    sf_3_t: "Standalone crash recovery dialog",
    sf_3_d:
      "On unexpected exit, the watchdog opens an independent native window with five recovery actions. Core modules are isolated so one failure degrades locally without bringing down the desktop.",
    sf_4_t: "One-click diagnostics bundle",
    sf_4_d:
      "From Settings or the crash dialog, package version info, Windows build, monitor topology, logs, config, and crash dumps into a desktop zip highlighted in Explorer.",
    sf_5_t: "Safe mode and rescue command",
    sf_5_d:
      "Run with <code>--safe-mode</code> to skip external plugins and window theming. If the taskbar stays hidden, run <code>--restore</code> or double-click <code>restore-taskbar.bat</code>.",
    sf_6_t: "All data stays on your machine",
    sf_6_d:
      "Configs, 5MB rotating logs, crash dumps, and plugins live in <code>%LOCALAPPDATA%\\WINOME</code>. No cloud account required—export or delete anytime.",
    crash_actions_label: "Five recovery actions in the crash dialog",
    crash_act_1: "Restore Taskbar",
    crash_act_2: "Safe Restart",
    crash_act_3: "Normal Restart",
    crash_act_4: "Export Diagnostics",
    crash_act_5: "Open Data Folder",
    arch_md_fallback:
      "Runs cleanly with no system file edits or <code>explorer.exe</code> injection. A zero-GTK watchdog monitors the shell and restores the native taskbar and work area on exit, crash, or termination.",
    jump_arch_main: "Read Safety & Recovery Design",
    jump_pitfalls: "Read Engineering Notes",
    jump_req: "Check Permissions & Requirements",
    map_eyebrow: "05 · CAPABILITY MAP",
    map_title: "Everything available in the current release",
    map_lead:
      "All 30 capabilities below are shipped in the current release. Select any card to open its documentation.",
    map_cta: "Open Docs Center",
    map_g1: "Desktop & Overview",
    map_g2: "Multi-Monitor & Workspaces",
    map_g3: "System Controls",
    map_g4: "Notifications & Tray",
    map_g5: "Isolation & Reliability",
    map_g6: "Settings & Portability",
    map_c01_t: "Dash Favorites, Badges & Jump Lists",
    map_c01_d: "Imports taskbar pins and supports unread badges, PWA identity, and right-click Jump Lists.",
    map_c02_t: "Unified OSD & Hardware OSD Suppression",
    map_c02_d: "Workspace, volume, and brightness OSD with zero-flash Win11 native hardware OSD suppression.",
    map_c03_t: "Native Snap & Blank Window Filter",
    map_c03_d: "Keeps Win+Arrow Snap intact and hides blank system windows.",
    map_c04_t: "Slideshow Truth & Live Wallpapers",
    map_c04_d: "<code>PaintDesktop</code> ground-truth slideshow sync plus Wallpaper Engine, Lively, and Sucrose support.",
    map_c28_t: "Hardware Multi-Touch & Touchpad Gestures",
    map_c28_d: "Direct HID Digitizer and pointer-frame touch engine separating 1-finger drags and 2-finger swipes.",
    map_c05_t: "Per-Monitor Bar, Hot Corner & AppBar",
    map_c05_d: "Independent top bar, fullscreen-aware hot corner, and off-thread <code>SHAppBarMessage</code> reservation.",
    map_c06_t: "Cross-Monitor Workspace Peek",
    map_c06_d: "<code>Shift+Scroll</code> or 2-finger vertical swipe peeks into another display; click any window to pull it over.",
    map_c07_t: "Cross-Monitor Drag & 4-Way Flick",
    map_c07_d: 'Dynamic remote workspace pills ("Activate on Screen") plus 4-way inertia flicking across monitors.',
    map_c08_t: "Workspace Pills & Software Fallback",
    map_c08_d: "Manage desktops from the strip with seamless Pure WINOME fallback on COM errors.",
    map_c09_t: "High-Refresh & Scaling Support",
    map_c09_d: "Auto-reflows on hotplug and adapts to per-monitor 60–360Hz refresh rate and DPI.",
    map_c10_t: "Three-Level Power Modes",
    map_c10_d: "Power Saver, Balanced, and Performance synced with Windows.",
    map_c11_t: "Audio Output & Brightness",
    map_c11_d: "One-click playback output switching plus laptop and external monitor brightness.",
    map_c12_t: "Wi-Fi & Direct Bluetooth",
    map_c12_d: "Wi-Fi WPA3/password prompts plus direct connect/disconnect for paired Bluetooth.",
    map_c13_t: "DND, Night Light, Airplane & Quiet Mode",
    map_c13_d: "Toggles sync live with Windows; fullscreen games engage Game Quiet Mode.",
    map_c14_t: "GNOME 9-Color Accent, IME & Win+X",
    map_c14_d: "OKLab-snapped 9-color Adwaita accent, TSF multi-profile IME switcher, and themed Win+X menu.",
    map_c15_t: "Two-Column Calendar & Stacked Notifications",
    map_c15_d: "Click the clock for grouped collapsible notifications, calendar, and world clock.",
    map_c16_t: "Live SMTC Media Controls",
    map_c16_d: "Play, pause, and skip tracks with post-skip refresh and automatic RPC reconnect.",
    map_c17_t: "Deep Links & Synced Clear",
    map_c17_d: "Click to open the source app; clearing items or groups syncs back to Windows.",
    map_c18_t: "Hybrid System Tray & Attention Tint",
    map_c18_d: "Self-hosted + Explorer fallback tray icons, top-bar pinning, color alerts, and zero-flash menus.",
    map_c19_t: "Process-Count Background Apps Drawer",
    map_c19_d: "Aggregates windowless background process trees by count with single-button escalating force-kill.",
    map_c20_t: "Isolation, De-elevation & Watchdog",
    map_c20_d: "Auto-recovering workers, Medium-IL child app launch, and guaranteed taskbar restore.",
    map_c21_t: "Crash & End-Session Dialogs",
    map_c21_d: "Standalone crash dialog plus 60s shutdown/restart confirmation.",
    map_c22_t: "One-Click Diagnostics Zip",
    map_c22_d: "Bundles version, monitor layout, logs, config, and crash dumps.",
    map_c23_t: "Reusable Background Services",
    map_c23_d: "Runs standalone and shares system services across processes.",
    map_c29_t: "Zero-Stutter Taskbar & Theme Sync",
    map_c29_d: "<code>SW_HIDE</code>-first suppression and 180ms low-priority theme debounce prevent wallpaper/fullscreen stutter.",
    map_c24_t: "Standalone GNOME Settings (16 Panels)",
    map_c24_d: "Medium-IL libadwaita app (~400ms Cairo+DComp startup) covering hardware, Extensions, and diagnostics.",
    map_c25_t: "Live Config Reload",
    map_c25_d: "Changes to <code>config.json</code> apply live without restarting.",
    map_c26_t: "Multilingual UI & Isolated Fonts",
    map_c26_d: "Follows system locale and fonts with optional Adwaita Sans and shared isolated font catalog.",
    map_c27_t: "Portable Distribution",
    map_c27_d: "Unzip to run; delete the folder to remove.",
    map_c30_t: "Plugin 2.0 & Collapsible QS Menus",
    map_c30_d: "Medium-IL sandbox, universal slots, 16 widgets, Quick Settings submenus, and full dev guide.",
    ext_eyebrow: "06 · EXTENSIBILITY & DEVELOPERS",
    ext_title: "Sandboxed extensions, DEV modules & developer tools",
    ext_lead:
      "Extensions run inside Medium-IL Win32 Job Object sandboxes with a kernel IPC fence, mounting declarative GNOME/Adwaita widgets across shell surfaces and subscribing to 11 readonly host events. Developer Mode unlocks disk DEV modules and CLI tooling.",
    ext_f1_t: "Universal slots & 16 declarative Adwaita widgets",
    ext_f1_d:
      "Uses language-agnostic <code>manifest.json</code> + stdio JSON (<strong>not</strong> Linux GNOME extensions) to mount 16 declarative widget types across TopBar, Quick Settings, Calendar, Overview Search, Context Menus, and Extension Preferences.",
    ext_f2_t: "Medium-IL sandbox, 11 host events & DEV modules",
    ext_f2_d:
      "Unified <code>plugins/</code> folder with one-click folder/ZIP import and live logs in Settings, 11 readonly host events (wallpaper, monitors, theme, fullscreen, lock, power, network, media…), plus per-extension authorized disk DEV modules and named CSS layers.",
    ext_f3_t: "Collapsible Quick Settings menus & middle/right click",
    ext_f3_d:
      "Extensions can declare native-style <code>quick_settings.menu</code> collapsible submenus, handle middle/right clicks on buttons, read the exported ground-truth wallpaper, and follow a complete developer handbook.",
    ext_f4_t: "Reusable cross-process background service",
    ext_f4_d:
      "<code>winome-worker.exe</code> runs standalone (<code>--serve</code>) and shares state queries and event subscriptions with <code>winome-settings.exe</code> and other clients over per-user named pipes, paired with a GUI-free client library and <code>winome-ctl service</code>.",
    ext_f5_t: "5-tab Looking Glass console",
    ext_f5_d:
      "Inspect commands, logs, GTK widgets, window order, and plugins in one console with named style layers and live <code>user-debug.css</code> reload—without claiming any global hotkey.",
    ext_f6_t: "CLI debugging & idle wakeup benchmark",
    ext_f6_d:
      "<code>winome-ctl</code> offers 36 inspection primitives, automated test runs, and cross-IL IPC gating; <code>tools/bench-idle-wakeups.ps1</code> measures background CPU wakeups at idle.",
    ext_md_fallback:
      "Developer Mode is off by default. When enabled, <code>winome-ctl</code>, Looking Glass, and disk DEV modules expose 36 <code>dev.*</code> primitives, named CSS layers, and automated test flows across input, windows, GTK trees, shell controls, and telemetry.",
    ext_build_note:
      "With MSYS2 (UCRT64 + GTK4 + libadwaita), <code>./build.sh release</code> outputs unified binaries under <code>build-release/bin/</code> and <code>./package.sh</code> creates the portable zip. Every doc below loads live from <code>docs/</code>.",
    jump_plugin_guide: "Read Plugin Dev Guide",
    jump_dev_channel: "Read Developer Channel",
    jump_plugin_sample: "View Sample Plugin ↗",
    jump_build: "Build & Packaging Guide",
    dl_arch: "System Architecture",
    dl_theme: "Theme & UI Pipeline",
    dl_plugin: "Plugin & Extension Guide",
    dl_dev: "Developer Channel & Primitives",
    dl_build: "Build & Portable Packaging",
    dl_pitfalls: "Engineering Notes & Pitfalls",
    dl_roadmap: "Release Milestones & Roadmap",
    dl_plan: "Long-Term Blueprint",
    dl_index: "Documentation Index",
    start_eyebrow: "07 · QUICK START & REQUIREMENTS",
    start_title: "Unzip to run. Delete to remove.",
    start_lead:
      "No installer, no extra runtimes. Extract the zip, run <code>winome.exe</code> as Administrator, and when you're done, quit and delete the folder.",
    req_os_l: "OS",
    req_os_v: "Windows 10 / Windows 11 (64-bit)",
    req_perm_l: "Permissions",
    req_perm_v:
      "Administrator required to hide the taskbar, manage elevated windows, and run full virtual desktops",
    req_vd_l: "Virtual Desktops",
    req_vd_v:
      "Native Win11 22621 / 24H2+ Virtual Desktop COM with automatic Pure WINOME software multi-workspace fallback on earlier builds or COM errors",
    req_size_l: "Size",
    req_size_v: "~25–26MB zip, ~73MB extracted (~4.8MB core binary)",
    req_install_l: "Install & Autostart",
    req_install_v: "Portable folder, no installer, no autostart by default",
    req_av_l: "SmartScreen",
    req_av_v:
      "SmartScreen or AV may prompt on first run; verify the GitHub Release source and checksum before proceeding",
    req_data_l: "Local Data",
    req_data_v:
      "Configs, logs, dumps, and plugins live in <code>%LOCALAPPDATA%\\WINOME</code> (not removed with the app folder)",
    step_1_t: "1. Download the zip",
    step_1_d: "Grab the latest <code>WINOME-win64-portable.zip</code> from GitHub Releases.",
    step_2_t: "2. Extract anywhere",
    step_2_d: "No system drive required—unpack into any folder you prefer.",
    step_3_t: "3. Run <code>winome.exe</code> as Admin",
    step_3_d: "Approve the UAC prompt; the top bar and background watchdog start automatically.",
    step_4_t: "4. Quit or uninstall",
    step_4_d:
      "Click <code>Quit WINOME</code> in the power menu to restore the taskbar. Delete the folder to uninstall, and remove <code>%LOCALAPPDATA%\\WINOME</code> for a full wipe.",
    k1: "Toggle Activities Overview",
    k2: "Double-tap within 550ms for App Grid",
    k3: "Open Windows Start Menu",
    k4: "Switch workspace on active display",
    k5: "Move window to adjacent workspace",
    k6: "Trigger Overview on any monitor",
    k6k: "↖ Top-Left Hot Corner",
    k7: "Native Snap & window switcher (handled natively by Windows)",
    k8: "Run dialog (Ctrl+Enter terminal) / themed Win+X menu",
    k9: "Peek into another monitor's workspaces",
    k9k: "Shift + Scroll · 2-Finger Vertical Swipe",
    k10: "Flick a window thumbnail to a neighboring monitor",
    k10k: "4-Way Flick in Overview",
    cmd_lang: "Rescue & Safe Mode",
    copy: "Copy",
    copied: "Copied",
    code_c1: "# Restore the native taskbar immediately (or double-click restore-taskbar.bat)",
    code_c2: "# Start in safe mode (skips external plugins and window theming)",
    q1: "Will WINOME break Windows or leave my taskbar missing?",
    a1: "No. It never modifies system files or injects into system processes—only hides the native taskbar while running. The watchdog restores it on exit, crash, or kill, with <code>restore-taskbar.bat</code> as manual fallback.",
    q2: "Why does it need Administrator rights, and what if I skip them?",
    a2: "Admin rights are needed to hide the taskbar, manage elevated windows across workspaces, and call full virtual desktop APIs (launched apps automatically de-elevate back to Medium IL). If un-elevated or if COM fails, WINOME falls back seamlessly to its software multi-workspace engine.",
    q3: "Does it require an account or collect personal data?",
    a3: "No account is required. Configs, logs, local diagnostics, and crash dumps stay on your machine under <code>%LOCALAPPDATA%\\WINOME</code>, where you can inspect, export, or delete them anytime.",
    q4: "How is this different from a GNOME theme or taskbar skin?",
    a4: "Theme packs only restyle Windows chrome. WINOME is a standalone desktop shell implementing Activities Overview, a paged App Grid, multi-monitor workspaces, a two-column notification center, audio/Bluetooth controls, and isolated plugins.",
    q5: "Which Windows versions are supported?",
    a5: "64-bit Windows 10 and Windows 11. Windows 11 22621 / 24H2+ uses native Virtual Desktop COM directly; earlier builds or restricted sessions automatically switch to WINOME's built-in software multi-workspace engine.",
    q6: "What happens if I pick Primary Only mode on a secondary display?",
    a6: "That display immediately becomes the Shell primary: workspace switches happen there while other monitors stay fixed, and every screen keeps its Dash. You can also opt to sync Windows' primary display.",
    q7: "Can I install Linux GNOME Shell extensions?",
    a7: "No. WINOME uses its own out-of-process plugin format (<code>manifest.json</code> + stdio JSON) in Medium-IL Job Object sandboxes. Import folders or ZIPs via Settings → Extensions, with universal UI slots, 16 widgets, Quick Settings collapsible menus, 11 host events, and optional DEV modules.",
    q8: "What if SmartScreen or my antivirus flags it on first launch?",
    a8: 'Unsigned open-source binaries often trigger SmartScreen. Confirm you downloaded from the official GitHub Releases page, check the hash, and choose "More info → Run anyway".',
    q9: "Does it use much CPU in the background or interfere with games?",
    a9: "System updates are event-driven inside isolated low-footprint workers, keeping idle CPU near 0%. Fullscreen games automatically hide that display's bar and hot corner while engaging Game Quiet Mode and Optimus/MPO quiet guards.",
    q10: "How do I uninstall completely, and does it enable autostart?",
    a10: "Autostart is off by default. Quit WINOME and delete its folder to uninstall; remove <code>%LOCALAPPDATA%\\WINOME</code> as well if you want to clear configs, logs, and plugins.",
    build_md_fallback:
      "To build from source, set up MSYS2 (UCRT64 + GTK4) and run <code>./build.sh release</code> at repo root for the ~4.8MB core, then <code>./package.sh</code> to create the portable zip.",
    cta_download2: "Download WINOME Portable",
    cta_docs2: "Open Full Docs Center →",
    cta_star: "GitHub Repository ↗",
    road_eyebrow: "08 · ROADMAP & BOUNDARIES",
    road_title: "What's next—and where we draw the line",
    road_lead:
      "WINOME is planned across four stages. Status tags reflect the repository's actual state—research items are never listed as shipped features.",
    road_s1_t: "Stage 1 · Desktop Shell, Shared Services & Extension Ecosystem",
    road_s1_status: "Core Complete · Polishing",
    road_s1_d:
      "Shell UI, Overview, 3-mode workspaces with Pure WINOME software fallback, cross-monitor peek & 4-way flick, hardware multi-touch, hybrid self-hosted tray, native AppBar work-area reservation, stacked notifications & audio/Bluetooth/Wi-Fi, GNOME 9-color accent, TSF IME & Win+X, Medium-IL de-elevation, Plugin 2.0, and shared background services are shipped; ongoing visual and interaction polish.",
    road_s2_t: "Stage 2 · Performance & Power Benchmarks",
    road_s2_status: "Core Complete · Tuning",
    road_s2_d:
      "3-domain worker isolation, event-driven updates, ~400ms Settings cold startup, <code>PaintDesktop</code> slideshow wallpaper sync, zero-flash Win11 hardware OSD suppression, zero-stutter taskbar/theme sync, 60–360Hz refresh adaptation, Optimus/MPO quiet guards, and idle wakeup benchmark scripts are live. Next up: 120Hz+ hardware testing and compiler optimization.",
    road_s3_t: "Stage 3 · GNOME Files (Nautilus)",
    road_s3_status: "Researched · Pending",
    road_s3_d:
      "Building on the GTK4 + libadwaita Win32 foundation proven in WINOME Settings, a standalone file manager designed to avoid Explorer's UI slowdowns. Technical research is documented; engineering has not started.",
    road_s4_t: "Stage 4 · Standalone GNOME Settings (16 Panels)",
    road_s4_status: "Shipped · Expanding",
    road_s4_d:
      "Standalone Medium-IL <code>winome-settings.exe</code> (GTK4 + libadwaita 1.10, ~400ms Cairo + DComp cold startup) ships with all 16 native panels—including Extensions & DEV Modules Manager, one-click diagnostics export, default Adwaita Blue with optional 9-color Windows accent sync, and live IPC—while continuing to deepen advanced hardware controls.",
    road_ng_title: "Non-Goals",
    road_ng1_t: "No global DLL injection",
    road_ng1_d:
      "Never hooks fullscreen games or anti-cheat, and never patches third-party Win32 internals.",
    road_ng2_t: "Preserve native Alt+Tab & Snap",
    road_ng2_d:
      "Keeps Windows native <code>Alt+Tab</code> and <code>Win+←/→/↑/↓</code> Snap intact instead of replacing them with custom tiling or task-switcher overlays.",
    road_ng3_t: "Strict reversibility & license boundaries",
    road_ng3_d:
      "Never forces <code>Winlogon\\Shell</code> registry edits, and never links incompatible GPL-3.0/AGPL-3.0 code into the <code>GPL-2.0-only</code> core.",
    road_md_fallback:
      "The long-term roadmap spans four stages: finishing the desktop shell and performance work first, then exploring standalone GNOME Files and Settings—always without global injection, keeping native Snap/Alt+Tab and clean restoration.",
    jump_roadmap: "Read Full Roadmap",
    jump_fm_research: "File Manager Research",
    jump_contribute: "Issues & Contributing ↗",
    footer_disclaimer:
      "WINOME is an independent open-source project inspired by GNOME Shell and is not affiliated with or endorsed by the GNOME Foundation. Licensed under GPL-2.0-only. Configs and logs stay locally on your device with no account required.",
    footer_docs: "Docs",
    footer_arch: "Architecture",
    footer_rel: "Releases",
    footer_privacy: "Privacy & Data",
    footer_notices: "Third-Party Notices",
    footer_issues: "Issues & Contributing",
    docs_home: "← Back to Home",
    docs_ssot: "Live from repo docs/",
    docs_gh: "View raw on GitHub ↗",
    docs_toc_title: "On This Page",
    drawer_expand: "Full View ⤢",
    rel_latest: "Latest release",
    rel_fallback: "Download WINOME-win64-portable.zip from GitHub Releases"
  };

  const ZH = {
    page_title: document.title,
    copy: "复制",
    copied: "已复制",
    theme_to_light: "切换至浅色模式",
    theme_to_dark: "切换至深色模式",
    mode_desc_ind:
      "<strong>每屏独立（默认）：</strong>每块显示器维护独立的工作区列表，屏幕 1 切换桌面不会打断屏幕 2 正在看的内容。",
    mode_desc_pri:
      "<strong>仅主屏（可指定当前屏）：</strong>只切换活动主屏的工作区，其余屏幕窗口保持静止；在副屏选中此模式时，该屏幕自动成为活动主屏（可选同步 Windows 系统主屏）。",
    mode_desc_span:
      "<strong>全局同步：</strong>所有屏幕跟随 Windows 原生虚拟桌面一起切换，每块屏底部仍保留完整 Dash 和工作区滑动动画。",
    rel_latest: "最新版本",
    rel_fallback: "前往 GitHub Releases 下载 WINOME-win64-portable.zip"
  };

  document.querySelectorAll("[data-i18n]").forEach((el) => {
    const k = el.getAttribute("data-i18n");
    if (!(k in ZH)) ZH[k] = el.innerHTML;
  });
  document.querySelectorAll("[data-i18n-alt]").forEach((el) => {
    ZH[el.getAttribute("data-i18n-alt")] = el.getAttribute("alt");
  });

  // ========================================================================
  // 1. DAY / NIGHT THEME (Style A Dark <-> Style B Light)
  // ========================================================================
  let theme = document.documentElement.getAttribute("data-theme") || "dark";
  const themeToggle = document.getElementById("themeToggle");
  const themeMeta = document.querySelector('meta[name="theme-color"]');

  // ========================================================================
  // 2. LANGUAGE STATE
  // ========================================================================
  let lang = "zh";
  try {
    const saved = localStorage.getItem("winome_lang");
    if (saved === "zh" || saved === "en") lang = saved;
    else if (navigator.language && !navigator.language.toLowerCase().startsWith("zh")) lang = "en";
  } catch (_) {}

  const dict = () => (lang === "zh" ? ZH : EN);
  let activeMode = "independent";
  let savedHomeScrollY = 0;

  // ========================================================================
  // 3. INIT OVERVIEW BACKDROP MG & LIVE DOCS PORTAL
  // ========================================================================
  const mgCanvas = document.getElementById("overviewMgCanvas");
  const mgBackdrop =
    mgCanvas && window.WinomeOverviewBackdrop ? new window.WinomeOverviewBackdrop(mgCanvas) : null;

  const docsPortal = window.WinomeDocsPortal
    ? new window.WinomeDocsPortal({
        onNavigate: (docPath, anchorHash) => navigateToDoc(docPath, anchorHash)
      })
    : null;

  function applyTheme(nextTheme, persist) {
    theme = nextTheme === "light" ? "light" : "dark";
    document.documentElement.setAttribute("data-theme", theme);
    if (themeMeta) themeMeta.setAttribute("content", theme === "light" ? "#f5f3ec" : "#0b0e14");
    if (mgBackdrop) mgBackdrop.setTheme(theme);
    if (themeToggle) {
      themeToggle.setAttribute(
        "title",
        theme === "dark" ? dict().theme_to_light : dict().theme_to_dark
      );
    }
    if (persist) {
      try {
        localStorage.setItem("winome_theme", theme);
      } catch (_) {}
    }
  }

  if (themeToggle) {
    themeToggle.addEventListener("click", () => {
      applyTheme(theme === "dark" ? "light" : "dark", true);
    });
  }
  applyTheme(theme, false);

  // ========================================================================
  // 4. MODE PILLS (LIVE INTERACTION WITH OVERVIEW MG)
  // ========================================================================
  const modeDescEl = document.getElementById("modeDesc");
  function updateModeDescription() {
    if (!modeDescEl) return;
    const d = dict();
    const key =
      activeMode === "primary"
        ? "mode_desc_pri"
        : activeMode === "span"
          ? "mode_desc_span"
          : "mode_desc_ind";
    modeDescEl.innerHTML = d[key] || ZH[key];
  }

  document.querySelectorAll("#modePills .mode-pill").forEach((pill) => {
    pill.addEventListener("click", () => {
      activeMode = pill.dataset.mode || "independent";
      document.querySelectorAll("#modePills .mode-pill").forEach((p) => {
        p.classList.toggle("active", p === pill);
      });
      updateModeDescription();
      if (mgBackdrop) mgBackdrop.setMode(activeMode);
    });
  });

  // ========================================================================
  // 5. ROUTING (#/ HOME STREAM vs #/docs/<path>#<anchor>)
  // ========================================================================
  const viewHome = document.getElementById("viewHome");
  const viewDocs = document.getElementById("viewDocs");
  const mobileDrawer = document.getElementById("mobileDrawer");
  const mobileMenuBtn = document.getElementById("mobileMenuBtn");
  const topDots = Array.from(document.querySelectorAll("#topActivitiesDots .dot"));
  const navItems = Array.from(document.querySelectorAll(".nav-links [data-nav]"));

  function setActivitiesDot(idx) {
    topDots.forEach((d, i) => d.classList.toggle("active", i === idx));
  }

  function setActiveNav(name) {
    navItems.forEach((el) => el.classList.toggle("active", el.dataset.nav === name));
  }

  function closeMobileMenu() {
    if (mobileDrawer) mobileDrawer.classList.remove("open");
    if (mobileMenuBtn) mobileMenuBtn.setAttribute("aria-expanded", "false");
  }

  if (mobileMenuBtn && mobileDrawer) {
    mobileMenuBtn.addEventListener("click", () => {
      const open = mobileDrawer.classList.toggle("open");
      mobileMenuBtn.setAttribute("aria-expanded", String(open));
    });
  }

  function showHome(sectionId, restoreScroll) {
    const wasDocs = viewDocs && !viewDocs.hidden;
    if (viewHome) viewHome.hidden = false;
    if (viewDocs) viewDocs.hidden = true;
    document.body.classList.remove("mode-docs");
    if (mgBackdrop) {
      mgBackdrop.setPaused(false);
      mgBackdrop.resize();
    }

    if (sectionId) {
      setActiveNav(sectionId);
      const target = document.getElementById(sectionId);
      if (target) {
        setTimeout(() => {
          target.scrollIntoView({ behavior: "smooth", block: "start" });
          updateEditorialFocus();
        }, 30);
        return;
      }
    }

    if (restoreScroll && wasDocs) {
      window.scrollTo({ top: savedHomeScrollY, behavior: "instant" });
    } else if (!sectionId) {
      window.scrollTo({ top: 0, behavior: "smooth" });
    }
    setTimeout(() => {
      updateEditorialFocus();
      if (mgBackdrop) mgBackdrop.updateScrollTarget();
    }, 40);
  }

  function showDocs(docPath, anchorHash) {
    if (docsPortal && docsPortal.isDrawerOpen()) {
      docsPortal.closeDrawer();
    }
    if (viewHome && !viewHome.hidden) {
      savedHomeScrollY = window.scrollY;
    }
    if (viewHome) viewHome.hidden = true;
    if (viewDocs) viewDocs.hidden = false;
    document.body.classList.add("mode-docs");
    if (mgBackdrop) mgBackdrop.setPaused(true);
    setActivitiesDot(4);
    setActiveNav("docs");
    if (docsPortal) docsPortal.loadDoc(docPath || "architecture.md", anchorHash);
  }

  function navigateToDoc(docPath, anchorHash) {
    const clean = docPath || "architecture.md";
    const hash = anchorHash ? `#/docs/${clean}#${anchorHash}` : `#/docs/${clean}`;
    if (location.hash !== hash) {
      history.pushState(null, "", hash);
    }
    showDocs(clean, anchorHash);
  }

  function handleRoute() {
    const h = location.hash || "#/";
    if (h.startsWith("#/docs/")) {
      const rest = h.slice("#/docs/".length);
      const [docPath, anchor] = rest.split("#");
      showDocs(docPath || "architecture.md", anchor || "");
      return;
    }
    if (h === "#/docs") {
      showDocs("architecture.md", "");
      return;
    }
    const sectionId = h.replace(/^#\/?/, "");
    if (sectionId && document.getElementById(sectionId)) {
      showHome(sectionId, false);
    } else {
      showHome(null, false);
    }
  }

  window.addEventListener("hashchange", handleRoute);
  window.addEventListener("popstate", handleRoute);

  document.addEventListener("click", (e) => {
    const docBtn = e.target.closest("[data-open-doc]");
    if (docBtn) {
      e.preventDefault();
      closeMobileMenu();
      const targetDoc = docBtn.dataset.openDoc || "architecture.md";
      const targetAnchor = docBtn.dataset.docAnchor || "";
      const isStreamTrigger =
        viewHome &&
        !viewHome.hidden &&
        (docBtn.classList.contains("doc-jump-btn") || docBtn.classList.contains("doc-mini-link"));
      if (isStreamTrigger && docsPortal) {
        docsPortal.openDrawer(targetDoc, targetAnchor);
      } else {
        navigateToDoc(targetDoc, targetAnchor);
      }
      return;
    }

    const navA = e.target.closest(".nav-links a[href^='#'], .mobile-drawer a[href^='#'], .cta-row a[href^='#']");
    if (navA) {
      const targetId = navA.getAttribute("href").slice(1);
      if (!targetId) return;
      closeMobileMenu();
      if (viewHome && viewHome.hidden) {
        e.preventDefault();
        history.pushState(null, "", `#${targetId}`);
        showHome(targetId, false);
      }
    }
  });

  const docsBackHome = document.getElementById("docsBackHome");
  if (docsBackHome) {
    docsBackHome.addEventListener("click", () => {
      history.pushState(null, "", "#/");
      showHome(null, true);
    });
  }

  const brandHome = document.getElementById("brandHomeLink");
  if (brandHome) {
    brandHome.addEventListener("click", (e) => {
      e.preventDefault();
      history.pushState(null, "", "#/");
      showHome(null, false);
    });
  }

  // ========================================================================
  // 6. SMOOTH EDITORIAL SCROLL FOCUS & ACTIVITIES DOT SYNC
  // ========================================================================
  const chapters = Array.from(document.querySelectorAll(".stream-chapter"));

  function updateEditorialFocus() {
    if (viewHome && viewHome.hidden) return;
    const vpCenter = window.scrollY + window.innerHeight * 0.48;
    let closest = chapters[0];
    let bestDist = Infinity;

    chapters.forEach((sec) => {
      const rect = sec.getBoundingClientRect();
      const secCenter = window.scrollY + rect.top + rect.height * 0.5;
      const dist = Math.abs(vpCenter - secCenter);
      const norm = dist / Math.max(window.innerHeight * 0.72, 420);
      const block = sec.querySelector(".editorial-block");
      if (block && !block.classList.contains("always-visible")) {
        const intersects = rect.bottom > window.innerHeight * 0.18 && rect.top < window.innerHeight * 0.82;
        block.classList.toggle("in-focus", norm < 1.6 || intersects);
      }
      if (dist < bestDist) {
        bestDist = dist;
        closest = sec;
      }
    });

    if (closest) {
      const dotIdx = Number(closest.dataset.dotIdx || 0);
      setActivitiesDot(dotIdx);
      if (closest.id && closest.id !== "top") {
        setActiveNav(closest.id);
      } else {
        setActiveNav("overview");
      }
    }
  }

  window.addEventListener("scroll", updateEditorialFocus, { passive: true });
  window.addEventListener("resize", updateEditorialFocus, { passive: true });
  updateEditorialFocus();

  // ========================================================================
  // 7. LANGUAGE SWITCHING (ZH <-> EN)
  // ========================================================================
  const langToggle = document.getElementById("langToggle");

  function applyLang(nextLang) {
    lang = nextLang === "en" ? "en" : "zh";
    try {
      localStorage.setItem("winome_lang", lang);
    } catch (_) {}

    const d = dict();
    document.documentElement.lang = lang === "zh" ? "zh-CN" : "en";
    document.title = d.page_title || ZH.page_title;

    document.querySelectorAll("[data-i18n]").forEach((el) => {
      const k = el.getAttribute("data-i18n");
      if (k in d) el.innerHTML = d[k];
    });
    document.querySelectorAll("[data-i18n-alt]").forEach((el) => {
      const k = el.getAttribute("data-i18n-alt");
      if (k in d) el.setAttribute("alt", d[k]);
    });

    if (langToggle) {
      langToggle.textContent = lang === "zh" ? "English" : "中文";
    }

    updateModeDescription();
    applyTheme(theme, false);
    if (mgBackdrop) mgBackdrop.setLang(lang);
    if (docsPortal) docsPortal.setLang(lang);
    renderReleaseMeta();
  }

  if (langToggle) {
    langToggle.addEventListener("click", () => {
      applyLang(lang === "zh" ? "en" : "zh");
    });
  }

  // ========================================================================
  // 8. COPY BUTTONS & SCREENSHOT LIGHTBOX
  // ========================================================================
  document.querySelectorAll("[data-copy-target]").forEach((btn) => {
    btn.addEventListener("click", async () => {
      const target = document.getElementById(btn.dataset.copyTarget);
      if (!target) return;
      const lines = (target.innerText || target.textContent || "")
        .split("\n")
        .filter((l) => !l.trim().startsWith("#") && l.trim().length > 0);
      try {
        await navigator.clipboard.writeText(lines.join("\n"));
        btn.textContent = dict().copied;
        setTimeout(() => {
          btn.textContent = dict().copy;
        }, 1500);
      } catch (_) {}
    });
  });

  const lightbox = document.getElementById("lightbox");
  const shotTrigger = document.getElementById("shotTrigger");
  const lightboxClose = document.getElementById("lightboxClose");

  function closeLightbox() {
    if (lightbox) lightbox.hidden = true;
  }

  if (shotTrigger && lightbox) {
    const openLb = () => {
      lightbox.hidden = false;
    };
    shotTrigger.addEventListener("click", openLb);
    shotTrigger.addEventListener("keydown", (e) => {
      if (e.key === "Enter" || e.key === " ") {
        e.preventDefault();
        openLb();
      }
    });
    if (lightboxClose) lightboxClose.addEventListener("click", closeLightbox);
    lightbox.addEventListener("click", (e) => {
      if (e.target === lightbox) closeLightbox();
    });
    document.addEventListener("keydown", (e) => {
      if (e.key === "Escape" && !lightbox.hidden) closeLightbox();
    });
  }

  // ========================================================================
  // 9. GITHUB RELEASES LIVE PROBE
  // ========================================================================
  let latestRelease = null;
  const releaseMetaEl = document.getElementById("releaseMeta");
  const brandVersionTag = document.getElementById("brandVersionTag");

  function renderReleaseMeta() {
    if (!releaseMetaEl) return;
    const d = dict();
    if (!latestRelease) {
      releaseMetaEl.textContent = d.rel_fallback;
      return;
    }
    const sizeText = latestRelease.sizeMB ? ` · ${latestRelease.sizeMB} MB` : "";
    releaseMetaEl.textContent = `${d.rel_latest}: ${latestRelease.tag} · ${latestRelease.assetName}${sizeText}`;
  }

  fetch("https://api.github.com/repos/AOE20000/WINOME/releases/latest", {
    headers: { Accept: "application/vnd.github+json" }
  })
    .then((r) => (r.ok ? r.json() : null))
    .then((rel) => {
      if (!rel || !rel.tag_name) return;
      const zip = Array.isArray(rel.assets)
        ? rel.assets.find((a) => /\.zip$/i.test(a.name))
        : null;
      latestRelease = {
        tag: rel.tag_name,
        url: (zip && zip.browser_download_url) || rel.html_url,
        assetName: (zip && zip.name) || "WINOME-win64-portable.zip",
        sizeMB: zip && zip.size ? (zip.size / (1024 * 1024)).toFixed(1) : null
      };
      if (brandVersionTag) brandVersionTag.textContent = rel.tag_name;
      if (latestRelease.url) {
        document.querySelectorAll(".js-download-link").forEach((a) => {
          a.href = latestRelease.url;
        });
      }
      renderReleaseMeta();
    })
    .catch(() => {});

  // ========================================================================
  // 10. BOOTSTRAP
  // ========================================================================
  applyLang(lang);
  if (docsPortal) {
    docsPortal.hydrateStreamExcerpts(viewHome);
  }
  handleRoute();
})();
