// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "test-harness.h"
#include "clock-format.h"
#include "hotkeys.h"

namespace winome_test {

void test_config_roundtrip() {
  winome::WinomeConfig def;
  CHECK(def.end_session_confirm == true);
  CHECK(def.overview_window_blacklist == true);
  CHECK(def.live_wallpaper_mode == "live");
  CHECK(def.dash_isolate_workspaces == false);
  CHECK(def.auto_elevate == true);
  CHECK(def.show_battery_percentage == false);
  CHECK(def.tray_location == "panel");
  CHECK(def.unify_dark_titlebars == false);
  CHECK(def.unify_rounded_corners == false);
  CHECK(def.follow_windows_accent == false);
  CHECK(def.shell_theme_mode == "dark");
  CHECK(def.font_profile == "system");
  CHECK(def.sync_windows_primary_display == false);
  CHECK(def.start_in_overview == true);
  CHECK(def.clock_show_date == true);
  CHECK(def.clock_show_weekday == false);

  winome::WinomeConfig src;
  src.language = "zh";
  src.clock_format = "24h";
  src.clock_date_format = "YYYY-MM-DD ddd";
  src.clock_show_date = false;
  src.clock_show_weekday = true;
  src.clock_show_seconds = true;
  src.show_battery_percentage = true;
  src.tray_location = "quick_settings";
  src.hot_corner_enabled = false;
  src.hot_corner_cooldown_ms = 1250;
  src.win_key_overview = false;
  src.start_in_overview = false;
  src.auto_elevate = false;
  src.overview_window_blacklist = false;
  src.live_wallpaper_mode = "off";
  src.dash_isolate_workspaces = true;
  src.multi_monitor_panels = false;
  src.sync_windows_primary_display = true;
  src.end_session_confirm = false;
  src.unify_dark_titlebars = true;
  src.unify_rounded_corners = true;
  src.follow_windows_accent = true;
  src.shell_theme_mode = "auto";
  src.font_profile = "adwaita";
  src.pinned_apps = {
    "C:\\Program Files\\\"Demo\"\\demo.exe",
    "notepad.exe",
    "\xE8\x85\xBE\xE8\xAE\xAF\xE4\xBC\x9A\xE8\xAE\xAE",  // UTF-8 Chinese
  };
  src.custom_shortcuts = {
    "run_dialog=<Super>space",
    "start_menu=disabled",
  };

  std::string json = winome::serialize_config(src);
  winome::WinomeConfig dst;
  CHECK(winome::parse_config(json, &dst));
  CHECK(dst.language == src.language);
  CHECK(dst.clock_format == src.clock_format);
  CHECK(dst.clock_date_format == src.clock_date_format);
  CHECK(dst.clock_show_date == src.clock_show_date);
  CHECK(dst.clock_show_weekday == src.clock_show_weekday);
  CHECK(dst.clock_show_seconds == src.clock_show_seconds);
  CHECK(dst.show_battery_percentage == src.show_battery_percentage);
  CHECK(dst.tray_location == src.tray_location);
  CHECK(dst.hot_corner_enabled == src.hot_corner_enabled);
  CHECK(dst.hot_corner_cooldown_ms == src.hot_corner_cooldown_ms);
  CHECK(dst.win_key_overview == src.win_key_overview);
  CHECK(dst.start_in_overview == src.start_in_overview);
  CHECK(dst.auto_elevate == src.auto_elevate);
  CHECK(dst.overview_window_blacklist == src.overview_window_blacklist);
  CHECK(dst.live_wallpaper_mode == src.live_wallpaper_mode);
  CHECK(dst.dash_isolate_workspaces == src.dash_isolate_workspaces);
  CHECK(dst.multi_monitor_panels == src.multi_monitor_panels);
  CHECK(dst.sync_windows_primary_display == src.sync_windows_primary_display);
  CHECK(dst.end_session_confirm == src.end_session_confirm);
  CHECK(dst.unify_dark_titlebars == src.unify_dark_titlebars);
  CHECK(dst.unify_rounded_corners == src.unify_rounded_corners);
  CHECK(dst.follow_windows_accent == src.follow_windows_accent);
  CHECK(dst.shell_theme_mode == src.shell_theme_mode);
  CHECK(dst.font_profile == src.font_profile);
  CHECK(dst.pinned_apps == src.pinned_apps);
  CHECK(dst.custom_shortcuts == src.custom_shortcuts);

  // Custom top-bar date format & GNOME shortcut binding helpers.
  {
    winome::ClockDateTimeParts dt{};
    dt.year = 2026;
    dt.month = 12;
    dt.day = 31;
    dt.weekday = 4;  // Thu
    dt.hour24 = 13;
    dt.minute = 5;
    dt.second = 9;
    CHECK(winome::format_top_bar_clock_text(dt, "", true, false, true, false, false) ==
          "Dec 31  13:05");
    CHECK(winome::format_top_bar_clock_text(dt, "YYYY-MM-DD", true, false, true, false, false) ==
          "2026-12-31 13:05");
    CHECK(winome::format_top_bar_clock_text(dt, "YYYY/MM/DD ddd", true, true, true, false, false) ==
          "2026/12/31 Thu 13:05");
    CHECK(winome::format_top_bar_clock_text(dt, "%Y-%m-%d %H:%M:%S", true, false, true, false, false) ==
          "2026-12-31 13:05:09");
    CHECK(winome::clock_date_format_has_seconds("%Y-%m-%d %H:%M:%S"));
    CHECK(winome::clock_date_format_has_seconds("YYYY-MM-DD HH:mm:ss"));
    CHECK(!winome::clock_date_format_has_seconds("YYYY-MM-DD"));
    CHECK(winome::sanitize_clock_date_format("  YYYY-MM-DD\r\n ") == "YYYY-MM-DD");
  }
  {
    winome::ShortcutBinding b{};
    CHECK(winome::parse_shortcut_accel("<Control><Alt>F2", &b));
    CHECK(b.mods == (winome::kShortcutModCtrl | winome::kShortcutModAlt));
    CHECK(b.vk == 0x71 /* VK_F2 */);
    CHECK(winome::format_shortcut_accel(b) == "<Control><Alt>F2");
    CHECK(winome::unpack_shortcut_binding(winome::pack_shortcut_binding(b)) == b);

    winome::ShortcutBinding sup{};
    CHECK(winome::parse_shortcut_accel("Super", &sup));
    CHECK(sup.is_bare_super());
    CHECK(winome::format_shortcut_accel(sup) == "Super");

    winome::ShortcutBinding dis{};
    CHECK(winome::parse_shortcut_accel("disabled", &dis));
    CHECK(dis.disabled && !dis.is_active());

    // Single bare letters without modifiers are rejected.
    winome::ShortcutBinding bad{};
    CHECK(!winome::parse_shortcut_accel("a", &bad));

    std::vector<std::string> overrides;
    winome::ShortcutBinding run_new{};
    CHECK(winome::parse_shortcut_accel("<Super>space", &run_new));
    winome::set_custom_shortcut_override(&overrides, winome::ShortcutAction::RunDialog, run_new);
    CHECK(winome::is_shortcut_modified(winome::ShortcutAction::RunDialog, overrides));
    CHECK(winome::resolve_effective_shortcut(winome::ShortcutAction::RunDialog, overrides) == run_new);
    const auto* conflict = winome::find_shortcut_conflict(
        overrides, run_new, winome::ShortcutAction::StartMenu);
    CHECK(conflict != nullptr && conflict->action == winome::ShortcutAction::RunDialog);

    // KV encode/decode roundtrip for IPC config.set.
    const std::string kv = winome::encode_custom_shortcuts_kv(overrides);
    CHECK(winome::decode_custom_shortcuts_kv(kv) == overrides);

    // Built-in PanicExit cannot be overridden or disabled.
    winome::set_custom_shortcut_override(&overrides, winome::ShortcutAction::PanicExit, dis);
    CHECK(winome::resolve_effective_shortcut(winome::ShortcutAction::PanicExit, overrides).is_active());
  }

  // Legacy removed "snapshot" mode auto-migrates to native DWM "live".
  {
    winome::WinomeConfig legacy;
    CHECK(winome::parse_config("{\"live_wallpaper_mode\":\"snapshot\"}", &legacy));
    CHECK(legacy.live_wallpaper_mode == "live");
  }

  // Legacy configs without new keys preserve safe defaults.
  winome::WinomeConfig legacy;
  CHECK(winome::parse_config("{\"language\":\"en\"}", &legacy));
  CHECK(legacy.end_session_confirm == true);
  CHECK(legacy.start_in_overview == true);
  CHECK(legacy.auto_elevate == true);
  CHECK(legacy.overview_window_blacklist == true);
  CHECK(legacy.live_wallpaper_mode == "live");
  CHECK(legacy.dash_isolate_workspaces == false);
  CHECK(legacy.clock_show_date == true);
  CHECK(legacy.clock_show_weekday == false);
  CHECK(legacy.sync_windows_primary_display == false);
  CHECK(legacy.unify_dark_titlebars == false);
  CHECK(legacy.unify_rounded_corners == false);
  CHECK(legacy.follow_windows_accent == false);
  CHECK(legacy.shell_theme_mode == "dark");
  CHECK(legacy.font_profile == "system");

  // Startup auto-elevation & relaunch command-line quoting helpers.
  CHECK(winome::should_attempt_auto_elevate(true, false, false));
  CHECK(!winome::should_attempt_auto_elevate(false, false, false));
  CHECK(!winome::should_attempt_auto_elevate(true, true, false));
  CHECK(!winome::should_attempt_auto_elevate(true, false, true));
  CHECK(winome::build_elevated_relaunch_args({}) == L"--no-elevate");
  CHECK(winome::build_elevated_relaunch_args({L"--no-elevate"}) ==
        L"--no-elevate");
  CHECK(winome::build_elevated_relaunch_args(
            {L"--safe-mode", L"C:\\My Folder\\arg\"x", L"--no-elevate"}) ==
        L"--safe-mode \"C:\\My Folder\\arg\\\"x\" --no-elevate");

  // GNOME-style default startup Overview policy & CLI overrides.
  CHECK(winome::should_open_overview_on_startup(true, false, false, false, false));
  CHECK(!winome::should_open_overview_on_startup(false, false, false, false, false));
  CHECK(winome::should_open_overview_on_startup(false, true, false, false, false));
  CHECK(!winome::should_open_overview_on_startup(true, true, true, false, false));
  CHECK(!winome::should_open_overview_on_startup(true, false, false, true, false));
  CHECK(!winome::should_open_overview_on_startup(true, false, false, false, true));
  CHECK(winome::should_open_overview_on_startup(true, true, false, true, true));

  // Bounded startup Overview readiness gate (VD + App Index).
  CHECK(!winome::should_wait_for_startup_overview_ready(true, true, 0, 800));
  CHECK(winome::should_wait_for_startup_overview_ready(false, true, 0, 800));
  CHECK(winome::should_wait_for_startup_overview_ready(true, false, 200, 800));
  CHECK(winome::should_wait_for_startup_overview_ready(false, false, 799, 800));
  CHECK(!winome::should_wait_for_startup_overview_ready(false, false, 800, 800));
  CHECK(!winome::should_wait_for_startup_overview_ready(true, false, 1200, 800));
}

void test_config_sanitization_and_unknown_keys() {
  winome::WinomeConfig out;
  CHECK(!winome::parse_config("", &out));
  CHECK(!winome::parse_config("not json", &out));

  const std::string json = R"({
    "future_obj": {"nested": [1, true, null, "x"]},
    "language": "../bad_locale!",
    "clock_format": "99h",
    "tray_location": "bottom_dock",
    "live_wallpaper_mode": "invalid_mode",
    "hot_corner_cooldown_ms": -50,
    "show_battery_percentage": true,
    "unknown_num": 42,
    "pinned_apps": ["a.exe", "b\\c.exe"]
  })";
  CHECK(winome::parse_config(json, &out));
  CHECK(out.language == "auto");
  CHECK(out.clock_format == "auto");
  CHECK(out.tray_location == "panel");
  CHECK(out.live_wallpaper_mode == "live");
  CHECK(out.hot_corner_cooldown_ms == 100);
  CHECK(out.show_battery_percentage == true);
  CHECK(out.pinned_apps.size() == 2);
  CHECK(out.pinned_apps[0] == "a.exe");
  CHECK(out.pinned_apps[1] == "b\\c.exe");

  // Valid custom BCP-47 external language packs must be preserved as-is.
  winome::WinomeConfig custom_lang;
  CHECK(winome::parse_config(R"({"language": "fr"})", &custom_lang));
  CHECK(custom_lang.language == "fr");
  CHECK(winome::parse_config(R"({"language": "pt-BR"})", &custom_lang));
  CHECK(custom_lang.language == "pt-BR");

  winome::WinomeConfig hi;
  CHECK(winome::parse_config(R"({"hot_corner_cooldown_ms": 99999})", &hi));
  CHECK(hi.hot_corner_cooldown_ms == 5000);
}

void test_config_persistence_and_i18n(ScopedTempConfigDir* /*temp_dir*/) {
  int notify_count = 0;
  winome::ConfigListener cb = [](void* ud) {
    ++(*static_cast<int*>(ud));
  };
  winome::add_config_listener(cb, &notify_count);

  winome::WinomeConfig zh_cfg = winome::get_config();
  zh_cfg.language = "zh";
  zh_cfg.clock_show_seconds = true;
  CHECK(winome::update_config(zh_cfg));
  CHECK(notify_count == 1);
  CHECK_STREQ(winome::current_language(), "zh");
  CHECK(winome::is_zh());
  CHECK_STREQ(winome::tr("Settings", "设置"), "设置");

  winome::WinomeConfig en_cfg = zh_cfg;
  en_cfg.language = "en";
  CHECK(winome::update_config(en_cfg));
  CHECK(notify_count == 2);
  CHECK_STREQ(winome::current_language(), "en");
  CHECK(!winome::is_zh());
  CHECK_STREQ(winome::tr("Settings", "设置"), "Settings");

  CHECK(winome::reload_config());
  CHECK(notify_count == 3);
  CHECK(winome::get_config().language == "en");
  CHECK(winome::get_config().clock_show_seconds == true);

  winome::remove_config_listener(cb, &notify_count);
}

void test_config_listener_updates() {
  int notifications = 0;
  auto listener = [](void* ud) {
    int* n = static_cast<int*>(ud);
    ++(*n);
  };
  winome::add_config_listener(listener, &notifications);
  winome::WinomeConfig updated = winome::get_config();
  updated.show_battery_percentage = !updated.show_battery_percentage;
  updated.clock_show_seconds = !updated.clock_show_seconds;
  winome::update_config(updated);
  CHECK(notifications >= 1);
  CHECK(winome::get_config().show_battery_percentage == updated.show_battery_percentage);
  winome::remove_config_listener(listener, &notifications);
}

void test_st_engine_theme_metrics() {
  const char* candidates[] = {
    "../src/theme/gnome-shell-dark.css",
    "../../src/theme/gnome-shell-dark.css",
    "src/theme/gnome-shell-dark.css",
  };
  const char* css_path = nullptr;
  for (const char* p : candidates) {
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
      css_path = p;
      break;
    }
  }
  CHECK(css_path != nullptr);
  if (!css_path)
    return;

  winome::StEngine engine;
  CHECK(engine.load_stylesheet(css_path));

  auto check_len = [&](const char* id, const char* cls, const char* prop,
                       double expected) {
    winome::StEngine::Node node(engine, nullptr, id, cls, "");
    double v = -1.0;
    CHECK(node.lookup_length(prop, &v));
    CHECK(std::abs(v - expected) < 0.5);
  };

  check_len("panel", "", "height", 32.0);
  check_len("", "quick-settings-grid", "spacing-rows", 12.0);
  check_len("", "quick-settings-grid", "spacing-columns", 12.0);
  check_len("", "slider", "-barlevel-height", 4.0);
  check_len("", "window-close", "width", 32.0);
  check_len("", "window-close", "height", 32.0);
  check_len("", "workspace-switcher", "spacing", 12.0);

  {
    winome::StEngine::Node node(engine, nullptr, "", "popup-menu-content", "");
    std::string color;
    CHECK(node.lookup_color("background-color", &color));
    CHECK(color == "#36363a");
  }

  // Upstream GNOME 42+ panel popovers float without a BoxPointer arrow triangle:
  // .popup-menu-boxpointer only provides -arrow-rise spacing (no fill/border/base).
  {
    winome::StEngine::Node bp(engine, nullptr, "", "popup-menu-boxpointer", "");
    double rise = -1.0;
    CHECK(bp.lookup_length("-arrow-rise", &rise));
    CHECK(std::abs(rise - 6.0) < 0.5);
    std::string arrow_bg;
    double arrow_bw = -1.0;
    CHECK(!bp.lookup_color("-arrow-background-color", &arrow_bg));
    CHECK(!bp.lookup_length("-arrow-border-width", &arrow_bw));
  }
}

void test_perf_metrics_and_isolated_fontmap() {
  winome::FrameTimeTracker tracker(20000);
  tracker.record_frame_time_us(1000000);
  tracker.record_frame_time_us(1016000);  // 16ms
  tracker.record_frame_time_us(1032000);  // 16ms
  tracker.record_frame_time_us(1062000);  // 30ms -> dropped
  tracker.record_frame_time_us(1500000);  // gap >250ms -> ignored
  tracker.record_frame_time_us(1510000);  // 10ms
  auto fstats = tracker.snapshot();
  CHECK(fstats.frames == 4);
  CHECK(fstats.dropped_frames == 1);
  CHECK(fstats.max_frame_ms >= 29.5 && fstats.max_frame_ms <= 30.5);

  // Refresh-rate sanitization & adaptive frame budget calibration (60Hz..360Hz).
  CHECK(winome::sanitize_refresh_rate_hz(0.0) == 60.0);
  CHECK(winome::sanitize_refresh_rate_hz(-120.0) == 60.0);
  CHECK(winome::sanitize_refresh_rate_hz(10.0) == 60.0);
  CHECK(winome::sanitize_refresh_rate_hz(2000.0) == 60.0);
  CHECK(winome::sanitize_refresh_rate_hz(std::numeric_limits<double>::quiet_NaN()) == 60.0);
  CHECK(winome::resolve_effective_refresh_hz(144.0, 60.0) == 144.0);
  CHECK(winome::resolve_effective_refresh_hz(0.0, 120.0) == 120.0);
  CHECK(winome::resolve_effective_refresh_hz(0.0, 0.0) == 60.0);

  const auto b60 = winome::compute_frame_budget_for_refresh_hz(60.0);
  CHECK(b60.frame_budget_us == 16667);
  CHECK(b60.drop_threshold_us == 20000);
  const auto b75 = winome::compute_frame_budget_for_refresh_hz(75.0);
  CHECK(b75.frame_budget_us == 13333);
  CHECK(b75.drop_threshold_us == 16000);
  const auto b120 = winome::compute_frame_budget_for_refresh_hz(120.0);
  CHECK(b120.frame_budget_us == 8333);
  CHECK(b120.drop_threshold_us == 10000);
  const auto b144 = winome::compute_frame_budget_for_refresh_hz(144.0);
  CHECK(b144.frame_budget_us == 6944);
  CHECK(b144.drop_threshold_us == 8333);
  const auto b165 = winome::compute_frame_budget_for_refresh_hz(165.0);
  CHECK(b165.frame_budget_us == 6061);
  CHECK(b165.drop_threshold_us == 7273);
  const auto b240 = winome::compute_frame_budget_for_refresh_hz(240.0);
  CHECK(b240.frame_budget_us == 4167);
  CHECK(b240.drop_threshold_us == 5167);
  CHECK(b240.drop_threshold_us < b240.frame_budget_us * 2);
  const auto b360 = winome::compute_frame_budget_for_refresh_hz(360.0);
  CHECK(b360.frame_budget_us == 2778);
  CHECK(b360.drop_threshold_us == 3778);
  CHECK(b360.drop_threshold_us < b360.frame_budget_us * 2);

  // Synthetic 120Hz stream: a 16.6ms hitch (1 missed VSync) must be caught as
  // dropped even though it was below the legacy 20ms hardcoded threshold.
  {
    auto t120 = winome::FrameTimeTracker::for_refresh_rate_hz(120.0);
    t120.record_frame_time_us(1000000);
    t120.record_frame_time_us(1008333);  // 8.33ms ok
    t120.record_frame_time_us(1017800);  // 9.47ms ok (<10ms)
    t120.record_frame_time_us(1034400);  // 16.60ms -> dropped @ 120Hz!
    const auto s120 = t120.snapshot();
    CHECK(s120.frames == 3);
    CHECK(s120.dropped_frames == 1);
    CHECK(s120.target_refresh_hz == 120.0);
    CHECK(s120.drop_threshold_ms >= 9.95 && s120.drop_threshold_ms <= 10.05);
  }

  // Synthetic 144Hz & 240Hz streams + mixed-Hz multi-monitor topology diff.
  {
    auto t144 = winome::FrameTimeTracker::for_refresh_rate_hz(144.0);
    t144.record_frame_time_us(2000000);
    t144.record_frame_time_us(2006944);  // 6.94ms ok
    t144.record_frame_time_us(2020833);  // 13.89ms -> dropped @ 144Hz
    const auto s144 = t144.snapshot();
    CHECK(s144.frames == 2);
    CHECK(s144.dropped_frames == 1);
    CHECK(s144.target_refresh_hz == 144.0);

    auto t240 = winome::FrameTimeTracker::for_refresh_rate_hz(240.0);
    t240.record_frame_time_us(3000000);
    t240.record_frame_time_us(3004200);  // 4.20ms ok
    t240.record_frame_time_us(3009000);  // 4.80ms ok (within 5.17ms jitter headroom)
    t240.record_frame_time_us(3017400);  // 8.40ms -> dropped @ 240Hz
    const auto s240 = t240.snapshot();
    CHECK(s240.frames == 3);
    CHECK(s240.dropped_frames == 1);

    // Refresh-rate change on an otherwise unchanged monitor breaks topology equality.
    std::vector<winome::MonitorDescriptor> topo_a(2);
    topo_a[0].is_primary = true;
    topo_a[0].dpi_x = 120;
    topo_a[0].dpi_y = 120;
    topo_a[0].refresh_hz = 60.0;
    topo_a[0].monitor_rect = RECT{0, 0, 2560, 1440};
    topo_a[1].is_primary = false;
    topo_a[1].dpi_x = 96;
    topo_a[1].dpi_y = 96;
    topo_a[1].refresh_hz = 60.0;
    topo_a[1].monitor_rect = RECT{2560, 0, 4480, 1080};
    auto topo_b = topo_a;
    CHECK(winome::same_monitor_topology(topo_a, topo_b));
    topo_b[0].refresh_hz = 144.0;
    CHECK(!winome::same_monitor_topology(topo_a, topo_b));

    const double live_hz = winome::monitor_manager_refresh_rate_hz(nullptr);
    CHECK(live_hz >= 24.0 && live_hz <= 1000.0);
  }

  winome::capability_set(winome::SubsystemId::Wlan, winome::CapabilityState::Active, "test-wlan");
  winome::capability_record_failure(winome::SubsystemId::SysTray, "fail-1", 2);
  CHECK(winome::capability_get(winome::SubsystemId::SysTray).state ==
        winome::CapabilityState::Degraded);
  winome::capability_record_failure(winome::SubsystemId::SysTray, "fail-2", 2);
  CHECK(winome::capability_get(winome::SubsystemId::SysTray).state ==
        winome::CapabilityState::Tripped);

  // Verify overview_init phase spelling and expanded startup breakdowns.
  winome::perf_record_phase_ms("overview_init", 42.5);
  winome::perf_record_phase_ms("theming", 3.25);
  winome::perf_record_phase_ms("plugins", 18.0);
  winome::perf_record_phase_ms("recovery", 1.5);
  winome::perf_record_phase_ms("activate", 95.0);
  const auto st = winome::perf_get_startup_timings();
  CHECK(st.overview_init_ms >= 42.4 && st.overview_init_ms <= 42.6);
  CHECK(st.theming_ms >= 3.2 && st.theming_ms <= 3.3);
  CHECK(st.plugins_ms >= 17.9 && st.plugins_ms <= 18.1);
  CHECK(st.recovery_ms >= 1.4 && st.recovery_ms <= 1.6);
  CHECK(st.gtk_activate_ms >= 94.9 && st.gtk_activate_ms <= 95.1);

  auto mem = winome::perf_sample_process_telemetry();
  CHECK(mem.private_bytes > 0);
  CHECK(mem.working_set_bytes > 0);

  // Verify isolated Fontconfig map (`libwinome-fonts`) defaults to Windows
  // native typography (`system`), supports live switching to GNOME 48+
  // `Adwaita Sans` (`adwaita`, 2 bundled variable TTFs), and resolves Latin +
  // CJK + Monospace without missing glyphs.
  {
    CHECK(winome::fonts::parse_font_profile("system") ==
          winome::fonts::FontProfile::System);
    CHECK(winome::fonts::parse_font_profile("adwaita") ==
          winome::fonts::FontProfile::Adwaita);
    CHECK(winome::fonts::parse_font_profile("gnome48") ==
          winome::fonts::FontProfile::Adwaita);
    CHECK(winome::fonts::parse_font_profile("unknown") ==
          winome::fonts::FontProfile::System);

    const std::string xml_sys = winome::fonts::build_isolated_fontconfig_xml(
        "C:\\Temp\\fc&cache", winome::fonts::FontProfile::System);
    CHECK(xml_sys.find("<cachedir>C:\\Temp\\fc&amp;cache</cachedir>") !=
          std::string::npos);
    CHECK(xml_sys.find("<family>Microsoft YaHei UI</family>") !=
          std::string::npos);
    CHECK(xml_sys.find("<family>monospace</family>") != std::string::npos);
    CHECK(xml_sys.find("<dir>") == std::string::npos);

    const std::string xml_adw = winome::fonts::build_isolated_fontconfig_xml(
        "C:\\Temp\\fc", winome::fonts::FontProfile::Adwaita);
    CHECK(xml_adw.find("<family>Adwaita Sans</family>") != std::string::npos);
    CHECK(xml_adw.find("<dir>") == std::string::npos);

    CHECK(winome::fonts::should_skip_materialized_font(12345, 12345));
    CHECK(!winome::fonts::should_skip_materialized_font(12344, 12345));
    CHECK(!winome::fonts::should_skip_materialized_font(0, 0));
    CHECK(winome::fonts::is_pure_ascii_path("C:\\Users\\Public\\.winome-cache"));
    CHECK(!winome::fonts::is_pure_ascii_path("C:\\Users\\\xE5\xBE\xA1\\WINOME"));
    CHECK(!winome::fonts::is_pure_ascii_path(""));
  }

  PangoFontMap* fmap = winome::bundled_font_map();
  CHECK(fmap != nullptr);
  const winome::fonts::FontInitStats font_stats = winome::fonts::get_stats();
  CHECK(font_stats.initialized);
  CHECK(font_stats.isolated_mode);
  CHECK(font_stats.profile == winome::fonts::FontProfile::System);
  CHECK(font_stats.bundled_files_loaded == 0);
  CHECK(font_stats.total_files_loaded >= 4);
  CHECK(font_stats.fontset_entries > 0 && font_stats.fontset_entries <= 64);

  // Live switch to GNOME 48+ Adwaita Sans and verify 2 bundled variable fonts
  // load cleanly, then switch back to System default.
  CHECK(winome::fonts::set_font_profile(winome::fonts::FontProfile::Adwaita));
  const winome::fonts::FontInitStats adw_stats = winome::fonts::get_stats();
  CHECK(adw_stats.isolated_mode);
  CHECK(adw_stats.profile == winome::fonts::FontProfile::Adwaita);
  CHECK(adw_stats.bundled_files_loaded == 2);
  CHECK(adw_stats.fontset_entries > 0 && adw_stats.fontset_entries <= 64);
  CHECK(winome::fonts::set_font_profile(winome::fonts::FontProfile::System));
  if (fmap != nullptr) {
    PangoContext* pctx = pango_font_map_create_context(fmap);
    CHECK(pctx != nullptr);
    if (pctx != nullptr) {
      PangoLayout* layout = pango_layout_new(pctx);
      PangoFontDescription* desc =
          pango_font_description_from_string("Cantarell, Sans 11");
      pango_layout_set_font_description(layout, desc);
      pango_layout_set_text(
          layout, "Activities 概览 繁體中文 設定 Quick Settings 12:34", -1);
      CHECK(pango_layout_get_unknown_glyphs_count(layout) == 0);
      pango_font_description_free(desc);
      g_object_unref(layout);
      g_object_unref(pctx);
    }
  }

  // Cross-process concurrency & shared cache test: spawn two standalone
  // `winome-font-probe.exe` processes simultaneously pointing at one fresh
  // shared directory to verify atomic TTF materialization + zero shell coupling.
  {
    wchar_t exe_buf[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    std::wstring exe_dir(exe_buf, n);
    const size_t sep = exe_dir.find_last_of(L"\\/");
    if (sep != std::wstring::npos)
      exe_dir.resize(sep);
    const std::wstring probe_exe = exe_dir + L"\\winome-font-probe.exe";
    if (GetFileAttributesW(probe_exe.c_str()) != INVALID_FILE_ATTRIBUTES) {
      wchar_t tmp_root[MAX_PATH] = {};
      GetTempPathW(MAX_PATH, tmp_root);
      const std::wstring shared_dir =
          std::wstring(tmp_root) + L"winome-font-shared-" +
          std::to_wstring(GetCurrentProcessId());
      CreateDirectoryW(shared_dir.c_str(), nullptr);

      auto spawn_probe = [&](const std::wstring& err_path) -> HANDLE {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE err_file = CreateFileW(
            err_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                    OPEN_EXISTING, 0, nullptr);
        HANDLE nul_out = CreateFileW(L"NUL", GENERIC_WRITE,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                     OPEN_EXISTING, 0, nullptr);

        std::wstring cmd = L"\"" + probe_exe + L"\" --profile adwaita --data-dir \"" +
                           shared_dir + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        bool inherit = false;
        if (err_file != INVALID_HANDLE_VALUE &&
            nul_in != INVALID_HANDLE_VALUE &&
            nul_out != INVALID_HANDLE_VALUE) {
          si.dwFlags = STARTF_USESTDHANDLES;
          si.hStdInput = nul_in;
          si.hStdOutput = nul_out;
          si.hStdError = err_file;
          inherit = true;
        }
        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr,
                                 inherit ? TRUE : FALSE, CREATE_NO_WINDOW,
                                 nullptr, nullptr, &si, &pi);
        if (err_file != INVALID_HANDLE_VALUE) CloseHandle(err_file);
        if (nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);
        if (nul_out != INVALID_HANDLE_VALUE) CloseHandle(nul_out);
        if (!ok) {
          return nullptr;
        }
        CloseHandle(pi.hThread);
        return pi.hProcess;
      };

      const std::wstring err1_path = shared_dir + L"\\probe1.err";
      const std::wstring err2_path = shared_dir + L"\\probe2.err";
      HANDLE p1 = spawn_probe(err1_path);
      HANDLE p2 = spawn_probe(err2_path);
      CHECK(p1 != nullptr && p2 != nullptr);
      if (p1 != nullptr && p2 != nullptr) {
        HANDLE procs[2] = {p1, p2};
        CHECK(WaitForMultipleObjects(2, procs, TRUE, 15000) == WAIT_OBJECT_0);
        DWORD ec1 = 99, ec2 = 99;
        const bool ok1 = GetExitCodeProcess(p1, &ec1) != FALSE && ec1 == 0;
        const bool ok2 = GetExitCodeProcess(p2, &ec2) != FALSE && ec2 == 0;
        auto dump_probe_err = [](const char* tag, DWORD ec,
                                 const std::wstring& path) {
          std::fprintf(stderr, "font-probe %s exited with code %lu\n", tag,
                       static_cast<unsigned long>(ec));
          HANDLE f = CreateFileW(path.c_str(), GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
          if (f != INVALID_HANDLE_VALUE) {
            char buf[2048];
            DWORD got = 0;
            if (ReadFile(f, buf, sizeof(buf) - 1, &got, nullptr) && got > 0) {
              buf[got] = '\0';
              std::fprintf(stderr, "font-probe %s stderr:\n%s\n", tag, buf);
            }
            CloseHandle(f);
          }
        };
        if (!ok1) dump_probe_err("p1", ec1, err1_path);
        if (!ok2) dump_probe_err("p2", ec2, err2_path);
        CHECK(ok1);
        CHECK(ok2);
      }
      if (p1 != nullptr) CloseHandle(p1);
      if (p2 != nullptr) CloseHandle(p2);
      DeleteFileW(err1_path.c_str());
      DeleteFileW(err2_path.c_str());

      // Verify shared cache subdirectories were created cleanly.
      const std::wstring fonts_sub = shared_dir + L"\\fonts";
      const std::wstring fc_sub = shared_dir + L"\\fontconfig-cache";
      CHECK(GetFileAttributesW(fonts_sub.c_str()) != INVALID_FILE_ATTRIBUTES);
      CHECK(GetFileAttributesW(fc_sub.c_str()) != INVALID_FILE_ATTRIBUTES);

      // Clean up temporary directory files.
      auto wipe_dir = [](const std::wstring& d) {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
          do {
            if (std::wcscmp(fd.cFileName, L".") != 0 &&
                std::wcscmp(fd.cFileName, L"..") != 0) {
              DeleteFileW((d + L"\\" + fd.cFileName).c_str());
            }
          } while (FindNextFileW(h, &fd));
          FindClose(h);
        }
        RemoveDirectoryW(d.c_str());
      };
      wipe_dir(fonts_sub);
      wipe_dir(fc_sub);
      RemoveDirectoryW(shared_dir.c_str());
    }
  }
}

void test_crash_recovery_snapshot_and_state() {
  // Config safe mode + developer_mode + disabled_plugins serialization check.
  CHECK(!winome::is_safe_mode());
  winome::set_safe_mode(true);
  CHECK(winome::is_safe_mode());
  winome::set_safe_mode(false);
  CHECK(!winome::is_safe_mode());

  winome::WinomeConfig cfg;
  cfg.developer_mode = true;
  cfg.enabled_plugins = {"com.example.cpu", "sample-weather"};
  cfg.disabled_plugins = {"legacy-disabled"};
  const std::string cjson = winome::serialize_config(cfg);
  winome::WinomeConfig cback;
  CHECK(winome::parse_config(cjson, &cback));
  CHECK(cback.developer_mode == true);
  CHECK(cback.enabled_plugins == cfg.enabled_plugins);
  CHECK(cback.disabled_plugins == cfg.disabled_plugins);

  // Versioned JSON recovery snapshot roundtrip.
  winome::RecoverySnapshot snap;
  snap.valid = true;
  snap.taskbar_state = 1;  // ABS_AUTOHIDE
  snap.primary_work = RECT{0, 0, 2560, 1400};
  const std::string sraw = winome::serialize_recovery_snapshot(snap);
  winome::RecoverySnapshot sout;
  CHECK(winome::parse_recovery_snapshot(sraw, &sout));
  CHECK(sout.valid);
  CHECK(sout.taskbar_state == 1);
  CHECK(sout.primary_work.right == 2560 && sout.primary_work.bottom == 1400);

  // Legacy raw 16-byte RECT backward compatibility.
  RECT legacy_rc{10, 20, 1920, 1040};
  std::string legacy_raw(reinterpret_cast<const char*>(&legacy_rc),
                         sizeof(legacy_rc));
  winome::RecoverySnapshot lout;
  CHECK(winome::parse_recovery_snapshot(legacy_raw, &lout));
  CHECK(lout.valid);
  CHECK(lout.primary_work.left == 10 && lout.primary_work.bottom == 1040);

  // Invalid recovery payload cleanly rejected.
  winome::RecoverySnapshot bad_snap;
  CHECK(!winome::parse_recovery_snapshot("corrupt", &bad_snap));

  // CrashState roundtrip & emergency raw writer + log tail reader.
  winome::CrashState cs;
  cs.reason = "CRT Fatal Signal (22)";
  cs.exit_code = 150;
  cs.pid = 4321;
  cs.timestamp_utc = "2026-11-16T13:10:00Z";
  cs.minidump_path = "C:\\Users\\Test\\crashes\\dump.dmp";
  cs.log_tail = "line1\nline2\n";
  cs.taskbar_restored = true;
  cs.safe_mode = true;
  const std::string cs_json = winome::serialize_crash_state(cs);
  winome::CrashState cs_out;
  CHECK(winome::parse_crash_state(cs_json, &cs_out));
  CHECK(cs_out.reason == cs.reason);
  CHECK(cs_out.exit_code == 150);
  CHECK(cs_out.pid == 4321);
  CHECK(cs_out.taskbar_restored);
  CHECK(cs_out.safe_mode);

  wchar_t tmp_dir[MAX_PATH] = {};
  if (GetTempPathW(MAX_PATH, tmp_dir) > 0) {
    const std::wstring crash_file = std::wstring(tmp_dir) + L"winome_test_crash.json";
    winome::write_crash_state_emergency_file(
        crash_file.c_str(), "Win32 Unhandled Exception \"0xC0000005\"",
        0xC0000005u, 9999u, "C:\\dumps\\test.dmp", true);
    HANDLE h = CreateFileW(crash_file.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    if (h != INVALID_HANDLE_VALUE) {
      char buf[2048] = {};
      DWORD got = 0;
      CHECK(ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr));
      CloseHandle(h);
      winome::CrashState em;
      CHECK(winome::parse_crash_state(std::string(buf, got), &em));
      CHECK(em.exit_code == 0xC0000005u);
      CHECK(em.pid == 9999u);
      CHECK(em.safe_mode);
      CHECK(em.minidump_path == "C:\\dumps\\test.dmp");
    }
    DeleteFileW(crash_file.c_str());

    const std::wstring log_file = std::wstring(tmp_dir) + L"winome_test_tail.log";
    HANDLE lf = CreateFileW(log_file.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lf != INVALID_HANDLE_VALUE) {
      std::string lines;
      for (int i = 0; i < 40; ++i)
        lines += "entry line " + std::to_string(i) + "\n";
      DWORD w = 0;
      WriteFile(lf, lines.data(), static_cast<DWORD>(lines.size()), &w, nullptr);
      CloseHandle(lf);
      const std::string tail = winome::read_log_tail_utf8(log_file, 120);
      CHECK(!tail.empty());
      CHECK(tail.find("entry line 39") != std::string::npos);
      CHECK(tail.find("entry line 0\n") == std::string::npos);
      DeleteFileW(log_file.c_str());
    }
  }

  // Post-exit native UI verification snapshot serialization & audit evaluator.
  {
    winome::ExitVerifySnapshot vsnap;
    vsnap.valid = true;
    vsnap.taskbar_managed = true;
    vsnap.expected_taskbar_state = 2;  // ABS_ALWAYSONTOP
    vsnap.primary_monitor = RECT{0, 0, 1920, 1080};
    vsnap.extra_monitors = {RECT{-9, 1080, 1527, 3128}};
    vsnap.parked_workspaces = false;
    const std::string vjson = winome::serialize_exit_verify_snapshot(vsnap);
    winome::ExitVerifySnapshot vout;
    CHECK(winome::parse_exit_verify_snapshot(vjson, &vout));
    CHECK(vout.valid && vout.taskbar_managed && vout.expected_taskbar_state == 2);
    CHECK(vout.primary_monitor.right == 1920 && vout.primary_monitor.bottom == 1080);
    CHECK(vout.extra_monitors.size() == 1 && vout.extra_monitors[0].top == 1080);

    // 1. All native UI states match expected settings (non-autohide).
    winome::NativeUiAuditFacts ok_facts{};
    ok_facts.taskbar_managed = true;
    ok_facts.expected_taskbar_autohide = false;
    ok_facts.taskbar_found = true;
    ok_facts.actual_taskbar_autohide = false;
    const auto r_ok = winome::evaluate_native_ui_audit(ok_facts, true);
    CHECK(r_ok.all_ok() && r_ok.mismatch_count() == 0 && r_ok.items.size() == 5);

    // 2. Taskbar auto-hide drifted ON when user expected non-autohide.
    winome::NativeUiAuditFacts ah_drift = ok_facts;
    ah_drift.actual_taskbar_autohide = true;
    const auto r_ah = winome::evaluate_native_ui_audit(ah_drift, true);
    CHECK(!r_ah.all_ok() && r_ah.mismatch_count() == 1);
    CHECK(r_ah.items[0].id == "taskbar_autohide" && !r_ah.items[0].ok);
    CHECK(r_ah.items[1].ok);

    // 3. Original user setting WAS auto-hide: actual auto-hide ON matches cleanly.
    winome::NativeUiAuditFacts ah_wanted = ok_facts;
    ah_wanted.expected_taskbar_autohide = true;
    ah_wanted.actual_taskbar_autohide = true;
    ah_wanted.primary_taskbar_offscreen = true;  // expected when autohide is on
    const auto r_ah_ok = winome::evaluate_native_ui_audit(ah_wanted, false);
    CHECK(r_ah_ok.all_ok() && r_ah_ok.mismatch_count() == 0);

    // 4. Unmanaged taskbar ignores taskbar autohide/visibility but still audits
    //    workarea strips, shell flyouts, and native notification interception.
    winome::NativeUiAuditFacts unm{};
    unm.taskbar_managed = false;
    unm.taskbar_found = false;
    unm.lingering_workarea_monitors = 1;
    unm.lingering_top_strip_px = 32;
    unm.suppressed_flyout_windows = 1;
    unm.suppressed_notification_windows = 2;
    const auto r_unm = winome::evaluate_native_ui_audit(unm, true);
    CHECK(!r_unm.all_ok() && r_unm.mismatch_count() == 3);
    CHECK(r_unm.items[0].ok && r_unm.items[1].ok);
    CHECK(!r_unm.items[2].ok && !r_unm.items[3].ok && !r_unm.items[4].ok);
  }
}

void test_diagnostics_zip_export() {
  wchar_t tmp_base[MAX_PATH] = {};
  CHECK(GetTempPathW(MAX_PATH, tmp_base) > 0);
  std::wstring root = std::wstring(tmp_base) + L"winome-diag-test-" +
                      std::to_wstring(GetCurrentProcessId());
  std::wstring crashes = root + L"\\crashes";
  CreateDirectoryW(root.c_str(), nullptr);
  CreateDirectoryW(crashes.c_str(), nullptr);

  auto write_raw = [](const std::wstring& path, const std::string& content) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
      DWORD w = 0;
      WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &w, nullptr);
      CloseHandle(h);
    }
  };

  std::string sample_log;
  for (int i = 0; i < 40; ++i)
    sample_log += "[2026-11-24 23:30:00.000] [ws] independent switch ok line=" +
                  std::to_string(i) + "\n";
  write_raw(root + L"\\winome.log", sample_log);
  write_raw(root + L"\\config.json", "{\"language\":\"zh\",\"multi_monitor_workspace_mode\":\"independent\"}\n");
  write_raw(root + L"\\last-crash.json", "{\"reason\":\"test\"}\n");
  write_raw(crashes + L"\\dump-1.dmp", std::string(512, 'A'));
  write_raw(crashes + L"\\dump-2.dmp", std::string(512, 'B'));
  write_raw(crashes + L"\\dump-3.dmp", std::string(512, 'C'));

  const std::wstring zip_path = root + L"\\out.zip";
  winome::DiagnosticsExportOptions opts{};
  opts.data_dir = root;
  opts.output_zip_path = zip_path;
  opts.extra_summary_text = "UnitTestSummary=1";
  opts.extra_files.push_back({"debug/extra.txt", "hello-extra-payload"});
  opts.max_crash_dumps = 2;
  opts.flush_stdio = false;

  const auto res = winome::export_diagnostics_bundle(opts);
  CHECK(res.ok);
  // Expect: winome.log, config.json, last-crash.json, 2 dumps, debug/extra.txt, system-info.txt = 7 entries.
  CHECK(res.file_count == 7);
  CHECK(res.uncompressed_bytes > 0);
  CHECK(res.compressed_bytes > 0);
  CHECK(res.compressed_bytes < res.uncompressed_bytes);

  // Read back zip bytes and verify PKZIP Local File Headers, EOCD, CRC32 & raw Deflate round-trip.
  std::vector<uint8_t> raw;
  {
    HANDLE h = CreateFileW(zip_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    if (h != INVALID_HANDLE_VALUE) {
      LARGE_INTEGER sz{};
      GetFileSizeEx(h, &sz);
      raw.resize(static_cast<size_t>(sz.QuadPart));
      DWORD got = 0;
      ReadFile(h, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr);
      CloseHandle(h);
    }
  }
  CHECK(raw.size() > 64);

  auto rd16 = [&](size_t off) -> uint16_t {
    return static_cast<uint16_t>(raw[off] | (raw[off + 1] << 8));
  };
  auto rd32 = [&](size_t off) -> uint32_t {
    return static_cast<uint32_t>(raw[off]) |
           (static_cast<uint32_t>(raw[off + 1]) << 8) |
           (static_cast<uint32_t>(raw[off + 2]) << 16) |
           (static_cast<uint32_t>(raw[off + 3]) << 24);
  };

  // Verify EOCD at end of archive.
  CHECK(rd32(raw.size() - 22) == 0x06054b50u);
  CHECK(rd16(raw.size() - 12) == 7u);

  // Walk Local File Headers and inflate logs/winome.log + system-info.txt.
  size_t pos = 0;
  int found_entries = 0;
  int dump_entries = 0;
  bool verified_log = false;
  bool verified_sysinfo = false;
  while (pos + 30 <= raw.size() && rd32(pos) == 0x04034b50u) {
    const uint16_t method = rd16(pos + 8);
    const uint32_t expected_crc = rd32(pos + 14);
    const uint32_t comp_sz = rd32(pos + 18);
    const uint32_t uncomp_sz = rd32(pos + 22);
    const uint16_t name_len = rd16(pos + 26);
    const uint16_t extra_len = rd16(pos + 28);
    const std::string name(reinterpret_cast<const char*>(raw.data() + pos + 30),
                           name_len);
    const size_t data_off = pos + 30 + name_len + extra_len;
    CHECK(data_off + comp_sz <= raw.size());

    std::string decoded;
    if (method == 0) {
      decoded.assign(reinterpret_cast<const char*>(raw.data() + data_off), comp_sz);
    } else {
      CHECK(method == 8);
      decoded.resize(uncomp_sz);
      z_stream zs{};
      CHECK(inflateInit2(&zs, -MAX_WBITS) == Z_OK);
      zs.next_in = const_cast<Bytef*>(raw.data() + data_off);
      zs.avail_in = comp_sz;
      zs.next_out = reinterpret_cast<Bytef*>(decoded.data());
      zs.avail_out = uncomp_sz;
      CHECK(inflate(&zs, Z_FINISH) == Z_STREAM_END);
      inflateEnd(&zs);
    }
    const uint32_t actual_crc = static_cast<uint32_t>(
        crc32(crc32(0L, Z_NULL, 0),
              reinterpret_cast<const Bytef*>(decoded.data()),
              static_cast<uInt>(decoded.size())));
    CHECK(actual_crc == expected_crc);

    if (name == "logs/winome.log") {
      CHECK(decoded == sample_log);
      verified_log = true;
    } else if (name == "system-info.txt") {
      CHECK(decoded.find("UnitTestSummary=1") != std::string::npos);
      CHECK(decoded.find(WINOME_VERSION) != std::string::npos);
      verified_sysinfo = true;
    } else if (name.rfind("crashes/", 0) == 0 && name.find(".dmp") != std::string::npos) {
      ++dump_entries;
    }

    pos = data_off + comp_sz;
    ++found_entries;
  }
  CHECK(found_entries == 7);
  CHECK(dump_entries == 2);
  CHECK(verified_log);
  CHECK(verified_sysinfo);

  DeleteFileW(zip_path.c_str());
  DeleteFileW((root + L"\\winome.log").c_str());
  DeleteFileW((root + L"\\config.json").c_str());
  DeleteFileW((root + L"\\last-crash.json").c_str());
  DeleteFileW((crashes + L"\\dump-1.dmp").c_str());
  DeleteFileW((crashes + L"\\dump-2.dmp").c_str());
  DeleteFileW((crashes + L"\\dump-3.dmp").c_str());
  RemoveDirectoryW(crashes.c_str());
  RemoveDirectoryW(root.c_str());
}

void test_p1_p2_theming_accent_and_vd_abi() {
  // P1: Accent CSS generation, selector coverage, and WCAG contrast threshold.
  const std::string blue_css = winome_shell_build_accent_override_css(0x1A5FB4u);
  CHECK(blue_css.find("rgb(26, 95, 180)") != std::string::npos);
  CHECK(blue_css.find("rgb(44, 113, 198)") != std::string::npos);
  CHECK(blue_css.find("rgb(10, 79, 164)") != std::string::npos);
  CHECK(blue_css.find("color: #ffffff;") != std::string::npos);
  CHECK(blue_css.find(".quick-toggle:checked") != std::string::npos);
  CHECK(blue_css.find(".quick-toggle-has-menu .quick-toggle-menu-button:checked") !=
        std::string::npos);
  CHECK(blue_css.find(".quick-menu-toggle") == std::string::npos);
  CHECK(blue_css.find(".quick-toggle-has-menu:checked .quick-toggle-separator") !=
        std::string::npos);
  // Checked split-button separator must be an opaque accent-mixed rgb(...)
  // matching st-mix(fg, accent, 30%), never a translucent rgba(...) that bleeds
  // the dark popover background through as an unthemed gray seam.
  CHECK(blue_css.find(
            ".quick-toggle-has-menu:checked .quick-toggle-separator {\n"
            "  background-color: rgb(95, 143, 203);\n}") != std::string::npos);
  CHECK(blue_css.find("rgba(255, 255, 255, 0.30)") == std::string::npos);
  CHECK(blue_css.find(".quick-toggle-menu .header .icon.active") !=
        std::string::npos);
  CHECK(blue_css.find("@define-color winome_accent_color rgb(26, 95, 180);") !=
        std::string::npos);
  CHECK(blue_css.find("@define-color winome_focus_ring rgba(") !=
        std::string::npos);
  CHECK(blue_css.find("@define-color winome_focus_ring_strong rgba(26, 95, 180, 0.850);") !=
        std::string::npos);
  CHECK(blue_css.find("@define-color winome_focus_ring_subtle rgba(26, 95, 180, 0.350);") !=
        std::string::npos);
  CHECK(blue_css.find(".icon-button:focus") != std::string::npos);
  CHECK(blue_css.find(".calendar .calendar-day.calendar-today") !=
        std::string::npos);
  CHECK(blue_css.find(".workspace-thumbnail-indicator") != std::string::npos);
  CHECK(blue_css.find(".app-grid-drop-indicator") != std::string::npos);
  // GTK4 CSS does not support `!important`; verify it never leaks into dynamic
  // accent CSS and that GtkCssProvider parses the generated rules cleanly.
  CHECK(blue_css.find("!important") == std::string::npos);
  {
    GtkCssProvider* provider = gtk_css_provider_new();
    int parse_errors = 0;
    g_signal_connect(
        provider, "parsing-error",
        G_CALLBACK(+[](GtkCssProvider*, GtkCssSection*, const GError*,
                       gpointer ud) { ++(*static_cast<int*>(ud)); }),
        &parse_errors);
    gtk_css_provider_load_from_string(provider, blue_css.c_str());
    CHECK(parse_errors == 0);
    g_object_unref(provider);
  }

  const std::string bright_css = winome_shell_build_accent_override_css(0xF6D32Du);
  CHECK(bright_css.find("rgb(246, 211, 45)") != std::string::npos);
  CHECK(bright_css.find("color: #1c1c1f;") != std::string::npos);
  CHECK(bright_css.find(
            ".quick-toggle-has-menu:checked .quick-toggle-separator {\n"
            "  background-color: rgb(181, 156, 41);\n}") != std::string::npos);

  // Dark auto-colorized accents (#282055 / #5C1C18) are lifted in dark mode
  // while preserving hue so active pills & sliders stay clearly visible.
  const uint32_t lifted_indigo =
      winome_shell_adapt_accent_for_theme(0x282055u, /*light_mode=*/false);
  const int li_r = static_cast<int>((lifted_indigo >> 16) & 0xFFu);
  const int li_g = static_cast<int>((lifted_indigo >> 8) & 0xFFu);
  const int li_b = static_cast<int>(lifted_indigo & 0xFFu);
  CHECK(li_b > li_r && li_r > li_g);  // preserves indigo hue
  CHECK(li_b >= 150);                 // lifted well above dark #2d2d30 surface
  const uint32_t lifted_crimson =
      winome_shell_adapt_accent_for_theme(0x5C1C18u, /*light_mode=*/false);
  const int lc_r = static_cast<int>((lifted_crimson >> 16) & 0xFFu);
  const int lc_g = static_cast<int>((lifted_crimson >> 8) & 0xFFu);
  const int lc_b = static_cast<int>(lifted_crimson & 0xFFu);
  CHECK(lc_r > lc_g && lc_r > lc_b);  // preserves crimson hue
  CHECK(lc_r >= 170);                 // legible on dark surface
  // Mid-tone accent (#E74856) remains faithful in dark mode.
  CHECK(winome_shell_adapt_accent_for_theme(0xE74856u, false) == 0xE74856u);

  // P2.1: External window titlebar dark-mode policy across dark/light/auto.
  CHECK(!winome::resolve_window_theming_dark_mode(false, "dark", false));
  CHECK(!winome::resolve_window_theming_dark_mode(false, "auto", false));
  CHECK(winome::resolve_window_theming_dark_mode(true, "dark", false));
  CHECK(winome::resolve_window_theming_dark_mode(true, "dark", true));
  CHECK(!winome::resolve_window_theming_dark_mode(true, "light", false));
  CHECK(!winome::resolve_window_theming_dark_mode(true, "light", true));
  CHECK(winome::resolve_window_theming_dark_mode(true, "auto", false));
  CHECK(!winome::resolve_window_theming_dark_mode(true, "auto", true));

  // P2.2: Multi-version Windows 10 & Windows 11 Virtual Desktop COM ABI selection.
  const auto c24 = winome::vd::com_abi_candidates_for_build(26100);
  CHECK(c24.size() == 1);
  CHECK(std::string(c24[0].name) == "win11-24h2");
  CHECK(!c24[0].has_hmonitor_param);
  CHECK(c24[0].get_desktops == 7);
  CHECK(c24[0].switch_desktop == 9);
  CHECK(c24[0].create_desktop == 11);
  CHECK(c24[0].remove_desktop == 13);
  CHECK(c24[0].can_manage_desktops);

  const auto c23 = winome::vd::com_abi_candidates_for_build(22631);
  CHECK(c23.size() == 2);
  CHECK(std::string(c23[0].name) == "win11-23h2");
  CHECK(!c23[0].has_hmonitor_param);
  CHECK(c23[0].create_desktop == 10);
  CHECK(c23[0].remove_desktop == 12);
  CHECK(std::string(c23[1].name) == "win11-21h2");
  CHECK(c23[1].has_hmonitor_param);
  CHECK(c23[1].get_desktops == 8);
  CHECK(c23[1].switch_desktop == 10);
  CHECK(c23[1].remove_desktop == 13);

  const auto c21 = winome::vd::com_abi_candidates_for_build(22000);
  CHECK(c21.size() == 2);
  CHECK(std::string(c21[0].name) == "win11-21h2");
  CHECK(c21[0].has_hmonitor_param);
  CHECK(std::string(c21[1].name) == "win11-23h2");

  const auto c10 = winome::vd::com_abi_candidates_for_build(19045);
  CHECK(c10.size() == 1);
  CHECK(std::string(c10[0].name) == "win10");
  CHECK(!c10[0].has_hmonitor_param);
  CHECK(c10[0].move_desktop == -1);
  CHECK(c10[0].create_desktop == 10);
  CHECK(c10[0].remove_desktop == 11);
  CHECK(c10[0].can_manage_desktops);

  const auto c_unknown = winome::vd::com_abi_candidates_for_build(0);
  CHECK(c_unknown.size() == 3);
  for (const auto& prof : c_unknown)
    CHECK(!prof.can_manage_desktops);

  const auto c_ancient = winome::vd::com_abi_candidates_for_build(14393);
  CHECK(c_ancient.empty());

  // Slideshow restoration policy after virtual desktop switches.
  CHECK(winome::vd::should_restore_slideshow_after_switch(true, 2, false));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(true, 2, true));
  CHECK(winome::vd::should_restore_slideshow_after_switch(true, 2, true, true));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(false, 2, false));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(false, 2, true, true));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(true, 0, false));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(true, 0, true, true));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(true, 1, false));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(true, 3, false));
  CHECK(!winome::vd::should_restore_slideshow_after_switch(true, -1, false));

  // Plan A + Phase 5 (P5-2): Single-monitor Independent workspace policy,
  // auto Slideshow promotion, AND Pure WINOME Software fallback whenever native
  // Windows VD COM is unavailable or tripped (never disable virtual desktops!).
  using winome::ws::MultiMonitorWorkspaceMode;
  using winome::ws::WorkspaceBackend;
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::Independent, 1, false, true) ==
        MultiMonitorWorkspaceMode::Independent);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::Span, 1, false, false) ==
        MultiMonitorWorkspaceMode::Independent);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::PrimaryOnly, 2, false, false) ==
        MultiMonitorWorkspaceMode::Independent);
  CHECK(winome::ws::resolve_effective_workspace_backend(false, false) ==
        WorkspaceBackend::PureWinomeSoftware);
  CHECK(winome::ws::resolve_effective_workspace_backend(false, true) ==
        WorkspaceBackend::PureWinomeSoftware);
  CHECK(winome::ws::resolve_effective_workspace_backend(true, false) ==
        WorkspaceBackend::PureWinomeSoftware);
  CHECK(winome::ws::resolve_effective_workspace_backend(true, true) ==
        WorkspaceBackend::NativeCom);
  {
    const std::vector<std::pair<uintptr_t, uint32_t>> entries = {
        {0x001204A8ull, 4321u},
        {0x0000ABCDull, 9876u},
        {0ull, 111u},
    };
    const std::string raw =
        winome::ws::serialize_software_hidden_recovery(entries) + "badline\n0 99\n";
    const auto parsed = winome::ws::parse_software_hidden_recovery(raw);
    CHECK(parsed.size() == 2);
    CHECK(parsed[0].first == 0x001204A8ull && parsed[0].second == 4321u);
    CHECK(parsed[1].first == 0x0000ABCDull && parsed[1].second == 9876u);
  }
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::Independent, 1, true, false) ==
        MultiMonitorWorkspaceMode::Independent);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::Span, 1, true, false) ==
        MultiMonitorWorkspaceMode::Span);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::Span, 1, true, true) ==
        MultiMonitorWorkspaceMode::Independent);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::PrimaryOnly, 1, true, true) ==
        MultiMonitorWorkspaceMode::Independent);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::PrimaryOnly, 2, true, true) ==
        MultiMonitorWorkspaceMode::PrimaryOnly);
  CHECK(winome::ws::resolve_effective_workspace_mode(
            MultiMonitorWorkspaceMode::Span, 2, true, true) ==
        MultiMonitorWorkspaceMode::Span);

  // Slideshow inactive desktop must ignore stale per-desktop Wallpaper strings.
  {
    winome::WallpaperProbeInputs ss{};
    ss.background_type = 2;
    ss.slideshow_active = true;
    ss.is_active_desktop = false;
    ss.per_desktop_path = L"C:\\stale\\fixed_old.jpg";
    ss.per_desktop_exists = true;
    ss.active_per_desktop_path = L"";
    ss.any_distinct_per_desktop = true;
    ss.slideshow_current_path = L"C:\\slides\\live_slide.jpg";
    ss.slideshow_current_exists = true;
    ss.slideshow_current_mtime = 200000000ULL;
    const auto rw = winome::select_wallpaper_from_probe(ss);
    CHECK(rw.kind == winome::WallpaperKind::Image);
    CHECK(rw.path == L"C:\\slides\\live_slide.jpg");
    CHECK(!rw.per_desktop);

    // When COM monitor_path exists in Slideshow mode, BOTH active and inactive
    // desktops must pick monitor_path consistently (no monitor_path <->
    // TranscodedWallpaper jump when switching workspaces).
    ss.monitor_path = L"C:\\slides\\photo_cur.jpg";
    ss.monitor_path_exists = true;
    ss.monitor_mtime = 100000000ULL;
    ss.spi_path = ss.monitor_path;
    ss.spi_path_exists = true;
    ss.transcoded_path = L"C:\\AppData\\TranscodedWallpaper";
    ss.transcoded_exists = true;
    ss.transcoded_mtime = 900000000ULL;
    ss.is_active_desktop = true;
    const auto rw_act = winome::select_wallpaper_from_probe(ss);
    ss.is_active_desktop = false;
    const auto rw_inact = winome::select_wallpaper_from_probe(ss);
    CHECK(rw_act.path == L"C:\\slides\\photo_cur.jpg");
    CHECK(rw_inact.path == L"C:\\slides\\photo_cur.jpg");
  }

  // IndependentWorkspaceModel: sticky windows must not hold open a phantom
  // workspace and push min-2 dynamic workspaces to 3.
  {
    winome::ws::IndependentWorkspaceModel m;
    m.ensure_monitor(100);
    m.reconcile({
        {1, 100, false},  // real window on WS 0
        {2, 100, true},   // window on WS 1
    });
    m.mark_sticky(2);
    m.sync_dynamic(100);
    CHECK(m.state_for(100).count == 2);
    CHECK(m.state_for(100).active == 0);
  }

  // P1/P2 IPC config.set validation for follow_windows_accent & shell_theme_mode.
  winome::IpcCallbacks empty_cbs;
  const std::string r_acc = winome::ipc_dispatch_request_json(
      "{\"cmd\":\"config.set\",\"name\":\"follow_windows_accent\",\"value\":\"true\"}",
      empty_cbs);
  CHECK(r_acc.find("\"ok\":true") != std::string::npos);
  CHECK(winome::get_config().follow_windows_accent == true);
  const std::string r_mode = winome::ipc_dispatch_request_json(
      "{\"cmd\":\"config.set\",\"name\":\"shell_theme_mode\",\"value\":\"light\"}",
      empty_cbs);
  CHECK(r_mode.find("\"ok\":true") != std::string::npos);
  CHECK(winome::get_config().shell_theme_mode == "light");
  const std::string r_bad = winome::ipc_dispatch_request_json(
      "{\"cmd\":\"config.set\",\"name\":\"shell_theme_mode\",\"value\":\"neon\"}",
      empty_cbs);
  CHECK(r_bad.find("\"ok\":false") != std::string::npos);
  // Restore defaults for subsequent tests.
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"config.set\",\"name\":\"follow_windows_accent\",\"value\":\"false\"}",
            empty_cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"config.set\",\"name\":\"shell_theme_mode\",\"value\":\"dark\"}",
            empty_cbs)
            .find("\"ok\":true") != std::string::npos);
}


void run_core_config_tests(ScopedTempConfigDir* temp_dir) {
  test_config_roundtrip();
  test_config_sanitization_and_unknown_keys();
  test_config_persistence_and_i18n(temp_dir);
  test_config_listener_updates();
  test_st_engine_theme_metrics();
  test_perf_metrics_and_isolated_fontmap();
  test_crash_recovery_snapshot_and_state();
  test_p1_p2_theming_accent_and_vd_abi();
  test_diagnostics_zip_export();
}

}  // namespace winome_test
