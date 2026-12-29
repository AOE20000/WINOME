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
    page_title: "WINOME — GNOME Shell for Windows",
    skip: "Skip to content",
    nav_overview: "Overview",
    nav_workspaces: "Workspaces",
    nav_sys: "Top Bar",
    nav_arch: "Safety",
    nav_ext: "Plugins",
    nav_start: "Install",
    nav_docs: "Docs",
    nav_download: "Download",
    theme_to_light: "Switch to Light Mode",
    theme_to_dark: "Switch to Dark Mode",
    hero_badge: "Windows 10 / 11 · GPL-2.0 Open Source",
    hero_title: "GNOME Shell, running on Windows",
    hero_sub:
      "A Windows desktop shell built with GTK4 and libadwaita. Press Win for Activities Overview, switch workspaces independently on each display, and keep notifications, calendar, and Quick Settings in the top bar. Hides the taskbar while running and restores it on exit.",
    cta_download: "Download Portable",
    cta_explore: "Keep scrolling",
    cta_docs: "Docs",
    cta_prereq: "Before you download (permissions & requirements)",
    m1_v: "Per-monitor workspaces",
    m1_l: "Independent, primary-only, or synced",
    m2_v: "No system edits",
    m2_l: "No DLL injection; restores taskbar on exit",
    m3_v: "Native shortcuts intact",
    m3_l: "Keeps Alt+Tab and Win+Arrow Snap",
    m4_v: "Portable zip",
    m4_l: "No autostart; delete the folder to remove",
    ov_eyebrow: "01 — Activities Overview",
    ov_title: "Press Win once and every window spreads out",
    ov_lead:
      "Tap Win to show live windows, workspaces, and the Dash on the active screen. Double-tap Win for the App Grid, or just start typing to search.",
    ov_f1_t: "Type right away to search",
    ov_f1_d:
      "Start typing as soon as Overview opens to match desktop apps, Store apps, open windows, and Start Menu entries.",
    ov_f2_t: "Synced Start Menu & App Grid",
    ov_f2_d:
      "Imports pinned apps and folders from your Start Menu and taskbar, with source-icon zoom folders, live reorder nudge, unread badges, and Jump Lists; on touchscreens, swipe directly over icons to flip pages and long-press to drag.",
    ov_f3_t: "Keeps Windows shortcuts & Snap",
    ov_f3_d:
      "Non-conflicting system keys pass straight to Windows—<code>Win+Arrows</code>, <code>Alt+Tab</code>, <code>Win+V</code>, <code>Win+Shift+S</code>, and Win11's optional top Snap Layouts bar work as usual.",
    ov_f4_t: "1:1 touch gestures & live wallpapers",
    ov_f4_d:
      "Unified VBlank animation and velocity-preserving spring driver across Precision Touchpad, 3/2-finger swipes, bottom-edge Overview scrub, top-left corner inward swipe, and live wallpapers like Wallpaper Engine & Lively.",
    jump_arch_ov: "Overview design doc",
    jump_shortcuts: "Shortcuts",
    ws_eyebrow: "02 — Multi-monitor Workspaces",
    ws_title: "Each monitor switches its own workspaces",
    ws_lead:
      "Windows switches every monitor at once. WINOME gives each screen its own workspaces by default, or syncs them whenever you prefer. Preview the three modes:",
    mode_ind: "Independent",
    mode_pri: "Primary Only",
    mode_span: "Sync All",
    mode_desc_ind:
      "<strong>Independent (default):</strong> Each display has its own workspaces, so switching Screen 1 leaves Screen 2 untouched.",
    mode_desc_pri:
      "<strong>Primary Only:</strong> Switches only the active primary display while other screens stay put. Picking this on a secondary monitor promotes it to primary.",
    mode_desc_span:
      "<strong>Sync All:</strong> Every monitor switches together with Windows virtual desktops while keeping a Dash on each screen.",
    ws_f1_t: "Per-display scaling, bar & Dash",
    ws_f1_d:
      "Independent per-monitor fractional DPI and tablet-mode scaling with a top bar, hot corner, and Dash on every screen; apps launched from a secondary tray open on that screen.",
    ws_f2_t: "1:1 cross-display peek & drag",
    ws_f2_d:
      "Use <code>Shift + Scroll</code> (or a 2-finger 1:1 vertical swipe with live mid-flight re-grab) in Overview to peek another screen's workspaces, or drag and flick windows across monitors.",
    ws_f3_t: "Works across Windows versions",
    ws_f3_d:
      "Uses native virtual desktops on Win11 and automatically switches to built-in workspaces on Win10 or when system APIs are unavailable.",
    jump_arch_ws: "Multi-monitor design doc",
    sys_eyebrow: "03 — Top Bar & Notifications",
    sys_title: "Notifications, tray and Quick Settings in one bar",
    sys_lead:
      "Click the clock for notifications, calendar, and media playback. On the right, your system tray and Quick Settings stay synced both ways with Windows.",
    sys_f1_t: "Calendar, notifications & media",
    sys_f1_d:
      "Notifications group by app, open the source app on click, and clear in sync with Windows; pause or skip tracks directly from the panel.",
    sys_f2_t: "Audio, Bluetooth, rotation & toggles",
    sys_f2_d:
      "Switch audio outputs, connect Bluetooth devices, adjust brightness and power modes, and rotate any display (0°/90°/180°/270°) directly from Quick Settings alongside Wi-Fi, DND, and Night Light.",
    sys_f3_t: "System tray & background apps",
    sys_f3_d:
      "Keeps your full system tray with native right-click menus, pinning, and secondary-screen window routing, plus a one-click background app manager.",
    sys_f4_t: "Standalone Settings & live sync",
    sys_f4_d:
      "Includes a native GTK4 Settings app that stays live-synced with the top bar for displays, appearance, touch, and plugins; toggle app and system dark mode separately.",
    shot_alt:
      "WINOME desktop screenshot showing top bar, Activities overview, workspaces, Dash and Quick Settings",
    shot_zoom: "Click for full size ⤢",
    jump_theme_doc: "Theme & UI docs",
    jump_sys_doc: "System integration",
    arch_eyebrow: "04 — Safety & Restore",
    arch_title: "At worst, you get your Windows desktop right back",
    arch_lead:
      "No system file edits and no injection into <code>explorer.exe</code>. WINOME temporarily hides the taskbar under a separate watchdog—normal exit, crash, force-kill, or sign-out all restore it.",
    sf_1_t: "Launched apps stay un-elevated",
    sf_1_d:
      "Hiding the taskbar needs Administrator rights, but apps you open from WINOME automatically drop back to standard user privileges.",
    sf_2_t: "Out-of-process Alt+F2 & crash recovery",
    sf_2_d:
      "The <code>Alt+F2</code> Run Dialog runs in its own isolated process so you can always summon it and type <code>r</code> to restart even if the main shell stalls; the watchdog also handles unexpected exits.",
    sf_3_t: "Stays out of fullscreen games",
    sf_3_d:
      "Fullscreen games automatically hide that display's bar and hot corner and silence popups so nothing steals focus.",
    sf_4_t: "Everything stays local",
    sf_4_d:
      "No account, no telemetry. Configs, logs, and plugins live in <code>%LOCALAPPDATA%\\WINOME</code>—inspect or delete anytime.",
    jump_arch_main: "Safety & recovery design",
    jump_pitfalls: "Engineering notes",
    ext_eyebrow: "05 — Plugins & Development",
    ext_title: "Write your own plugins",
    ext_lead:
      "Not compatible with Linux GNOME Shell extensions. WINOME uses its own language-agnostic out-of-process plugins—declared via <code>manifest.json</code>, talking JSON over stdio inside a sandbox.",
    ext_f1_t: "Sandboxed plugins & native widgets",
    ext_f1_d:
      "Add native Adwaita widgets to the top bar, Quick Settings, calendar, or Overview search and subscribe to wallpaper, theme, and media events. Import folders or ZIPs in Settings → Extensions.",
    ext_f2_t: "Built-in debugging tools",
    ext_f2_d:
      "Enable Developer Mode to inspect widgets, hot-reload CSS, or stream logs with Looking Glass (<code>Alt+F2</code> → <code>lg</code>) and <code>winome-ctl</code>.",
    ext_f3_t: "Build from source",
    ext_f3_d:
      "With MSYS2 (UCRT64 + GTK4 + libadwaita), run <code>./build.sh release</code> to compile and <code>./package.sh</code> to package the portable zip.",
    jump_plugin_guide: "Plugin guide",
    jump_dev_channel: "Developer channel",
    jump_plugin_sample: "Sample plugin ↗",
    dl_arch: "Architecture",
    dl_theme: "Theme & UI",
    dl_plugin: "Plugin Guide",
    dl_dev: "Debug Primitives",
    dl_build: "Build & Package",
    dl_index: "All Docs",
    start_eyebrow: "06 — Install & Requirements",
    start_title: "Unzip to run. Delete to remove.",
    start_lead:
      "No installer, no autostart. Extract the zip and run <code>winome.exe</code> as Administrator; quit and delete the folder whenever you're done.",
    req_os_l: "OS",
    req_os_v: "Windows 10 / 11 (64-bit)",
    req_perm_l: "Permissions",
    req_perm_v: "Administrator required to hide the taskbar and manage elevated windows",
    req_vd_l: "Workspaces",
    req_vd_v: "Native virtual desktops on Win10 17763+ / Win11; automatic built-in fallback when unavailable",
    req_av_l: "SmartScreen",
    req_av_v:
      'Unsigned open-source binary; if SmartScreen prompts on first run, verify the GitHub Release and choose "Run anyway"',
    req_data_l: "Local data",
    req_data_v: "Configs, logs, and plugins live in <code>%LOCALAPPDATA%\\WINOME</code>",
    step_1_t: "1. Download",
    step_1_d: "Grab the latest <code>WINOME-win64-portable.zip</code>.",
    step_2_t: "2. Extract",
    step_2_d: "Unpack anywhere—no extra runtimes needed.",
    step_3_t: "3. Run",
    step_3_d: "Launch <code>winome.exe</code> as Administrator.",
    step_4_t: "4. Quit or remove",
    step_4_d: "Click <code>Quit WINOME</code> in the power menu; delete the folder to uninstall.",
    k1: "Toggle Activities Overview",
    k2: "Open App Grid",
    k3: "Open Windows Start Menu",
    k4: "Switch workspace (+ Shift with window)",
    k5: "Peek another monitor's workspaces",
    k5k: "Shift + Scroll",
    k6: "Trigger Overview (pointer / touch)",
    k6k: "↖ Hot corner · Bottom / Top-left swipe",
    k7: "Isolated Run Dialog (type r to restart)",
    cmd_lang: "Rescue & Safe Mode",
    copy: "Copy",
    copied: "Copied",
    code_c1: "# Restore the taskbar immediately (or double-click restore-taskbar.bat)",
    code_c2: "# Start in safe mode (skips plugins and custom theming)",
    q1: "Will it break Windows or lose my taskbar?",
    a1: "No. WINOME edits no system files and injects no code. The watchdog restores the taskbar on exit, crash, or kill, with <code>restore-taskbar.bat</code> as fallback.",
    q2: "Why does it need Administrator rights?",
    a2: "Hiding the native taskbar and managing elevated windows across workspaces require Administrator rights; apps you launch from WINOME drop back to standard privileges.",
    q3: "Can I install Linux GNOME Shell extensions?",
    a3: "No. WINOME uses its own out-of-process plugin format—import a folder or ZIP in Settings → Extensions.",
    q4: "How do I uninstall completely?",
    a4: "Quit WINOME and delete its folder. Remove <code>%LOCALAPPDATA%\\WINOME</code> too if you want to clear configs and plugins.",
    cta_download2: "Download WINOME Portable",
    cta_docs2: "Open Docs →",
    cta_star: "GitHub ↗",
    road_eyebrow: "07 — Roadmap",
    road_title: "Progress & boundaries",
    road_lead:
      "Only lists what is actively built; items still in research are not counted as shipped.",
    road_s1_t: "Stage 1 · Desktop Shell & Plugins",
    road_s1_status: "Core Done",
    road_s1_d:
      "Top bar, Overview, multi-monitor workspaces, notifications, tray, and sandboxed plugins are working; ongoing polish.",
    road_s2_t: "Stage 2 · Performance & Power",
    road_s2_status: "Tuning",
    road_s2_d:
      "Process isolation, event-driven updates, and high-refresh support are in place; high-refresh stress testing next.",
    road_s3_t: "Stage 3 · GNOME Files",
    road_s3_status: "Research Only",
    road_s3_d:
      "Planned standalone GTK4 file manager. Research notes are archived; implementation has not started.",
    road_s4_t: "Stage 4 · Standalone GNOME Settings",
    road_s4_status: "Core Done",
    road_s4_d:
      "Standalone GTK4 Settings ships 16 panels (including extensions and diagnostics export); expanding hardware controls.",
    road_ng_title: "Non-Goals",
    road_ng1_t: "No global DLL injection",
    road_ng1_d: "Never hooks games or anti-cheat, and never patches third-party apps.",
    road_ng2_t: "No replacing native Alt+Tab or Snap",
    road_ng2_d: "Keeps Windows' own window switcher and Snap instead of rebuilding them.",
    road_ng3_t: "No modifying Winlogon\\Shell",
    road_ng3_d: "Never replaces the registry shell entry or mixes in GPL-2.0-incompatible code.",
    jump_roadmap: "Full roadmap",
    jump_fm_research: "File manager research",
    jump_contribute: "Issues & feedback ↗",
    footer_disclaimer:
      "WINOME is an independent open-source project inspired by GNOME Shell, not affiliated with the GNOME Foundation. Licensed under GPL-2.0-only.",
    footer_docs: "Docs",
    footer_arch: "Architecture",
    footer_rel: "Releases",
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
      "<strong>每屏独立（默认）：</strong>每块显示器维护各自的工作区，屏幕 1 切换桌面不会打断屏幕 2 正在看的内容。",
    mode_desc_pri:
      "<strong>仅主屏：</strong>只切换主屏的工作区，其他屏幕窗口保持不动；在副屏选中此模式时，该屏幕会成为当前活动主屏。",
    mode_desc_span:
      "<strong>全局同步：</strong>所有屏幕跟随 Windows 虚拟桌面一起切换，每块屏底部仍保留完整 Dash。",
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
    // The top bar is solid black in both themes, so the browser chrome matches it.
    if (themeMeta) themeMeta.setAttribute("content", "#000000");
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
