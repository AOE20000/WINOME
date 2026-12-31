// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "test-harness.h"
#include "overview-wallpaper.h"

namespace winome_test {

void test_wifi_ssid_decoding() {
  char out[129] = {};

  // Empty and hidden networks.
  winome_wifi_decode_ssid(nullptr, 0, out, sizeof(out));
  CHECK_STREQ(out, "");

  const guint8 zeros[6] = {0, 0, 0, 0, 0, 0};
  winome_wifi_decode_ssid(zeros, sizeof(zeros), out, sizeof(out));
  CHECK_STREQ(out, "");

  // Overlong (> 32 bytes) rejected.
  const guint8 overlong[33] = {
    '1','2','3','4','5','6','7','8','9','0',
    '1','2','3','4','5','6','7','8','9','0',
    '1','2','3','4','5','6','7','8','9','0',
    '1','2','3'
  };
  winome_wifi_decode_ssid(overlong, 33, out, sizeof(out));
  CHECK_STREQ(out, "");

  // Exact 32-byte IEEE 802.11 maximum SSID preserved.
  winome_wifi_decode_ssid(overlong, 32, out, sizeof(out));
  CHECK_STREQ(out, "12345678901234567890123456789012");

  // Valid UTF-8 Chinese SSID.
  const char* utf8_cn = "\xE5\xAE\xB6\xE9\x87\x8CWiFi";
  winome_wifi_decode_ssid(reinterpret_cast<const guint8*>(utf8_cn),
                          std::strlen(utf8_cn), out, sizeof(out));
  CHECK_STREQ(out, utf8_cn);

  // Non-UTF-8 Windows-1252 / Latin-1 ("Caf\xe9" -> "Café").
  const guint8 latin1[4] = {'C', 'a', 'f', 0xE9};
  winome_wifi_decode_ssid(latin1, 4, out, sizeof(out));
  CHECK_STREQ(out, "Caf\xC3\xA9");

  // Small buffer truncation never overflows and always NUL-terminates.
  char tiny[4] = {'x', 'x', 'x', 'x'};
  winome_wifi_decode_ssid(reinterpret_cast<const guint8*>("OfficeNet"),
                          9, tiny, sizeof(tiny));
  CHECK_STREQ(tiny, "Off");
}

void test_wifi_profile_xml() {
  char* wpa = winome_wifi_build_profile_xml("Café & \"Home\" <5G>", "p&w<d>1'", FALSE);
  CHECK(wpa != nullptr);
  if (wpa != nullptr) {
    CHECK(std::strstr(wpa, "<name>Café &amp; &quot;Home&quot; &lt;5G&gt;</name>") != nullptr);
    CHECK(std::strstr(wpa, "<authentication>WPA2PSK</authentication>") != nullptr);
    CHECK(std::strstr(wpa, "<encryption>AES</encryption>") != nullptr);
    CHECK(std::strstr(wpa, "<keyMaterial>p&amp;w&lt;d&gt;1&apos;</keyMaterial>") != nullptr);
    CHECK(std::strstr(wpa, "<hex>436166C3A920262022486F6D6522203C35473E</hex>") != nullptr);
    g_free(wpa);
  }

  char* open = winome_wifi_build_profile_xml("GuestWifi", "", TRUE);
  CHECK(open != nullptr);
  if (open != nullptr) {
    CHECK(std::strstr(open, "<authentication>open</authentication>") != nullptr);
    CHECK(std::strstr(open, "<encryption>none</encryption>") != nullptr);
    CHECK(std::strstr(open, "<sharedKey>") == nullptr);
    g_free(open);
  }

  CHECK(winome_wifi_build_profile_xml("", "secret", FALSE) == nullptr);
}

void test_notification_age_formatting() {
  const int64_t now = 1700000000;
  CHECK(winome::format_notification_age(now - 20, now, false) == "Just now");
  CHECK(winome::format_notification_age(now - 20, now, true) == "刚刚");
  CHECK(winome::format_notification_age(now - 300, now, false) == "5m");
  CHECK(winome::format_notification_age(now - 300, now, true) == "5 分钟前");
  CHECK(winome::format_notification_age(now - 7200, now, false) == "2h");
  CHECK(winome::format_notification_age(now - 7200, now, true) == "2 小时前");
  CHECK(winome::format_notification_age(now - 172800, now, false) == "2d");
  CHECK(winome::format_notification_age(now - 172800, now, true) == "2 天前");
}

void test_systray_filtering_and_fallback() {
  CHECK(winome::is_system_builtin_tray_item("Show hidden icons", ""));
  CHECK(winome::is_system_builtin_tray_item("显示隐藏的图标", ""));
  CHECK(winome::is_system_builtin_tray_item("Volume", "SystemTrayIcon"));
  CHECK(winome::is_system_builtin_tray_item("Battery status: 98% remaining", ""));
  CHECK(!winome::is_system_builtin_tray_item("BatteryMon Pro", ""));
  CHECK(!winome::is_system_builtin_tray_item("Steam - Updates", "NotifyItemIcon_1"));
  CHECK(!winome::is_system_builtin_tray_item("WeChat", ""));

  CHECK_STREQ(winome::tray_fallback_icon_name("NVIDIA Settings", ""),
              "video-display-symbolic");
  CHECK_STREQ(winome::tray_fallback_icon_name("Steam", ""),
              "applications-games-symbolic");
  CHECK_STREQ(winome::tray_fallback_icon_name("OneDrive - Personal", ""),
              "weather-overcast-symbolic");
  CHECK_STREQ(winome::tray_fallback_icon_name("Clash Verge", ""),
              "network-wired-symbolic");
  CHECK_STREQ(winome::tray_fallback_icon_name("Microsoft Pinyin IME", ""),
              "input-keyboard-symbolic");
  CHECK_STREQ(winome::tray_fallback_icon_name("Unknown Utility", ""),
              "application-x-executable-symbolic");
}

void test_monitor_manager_geometry() {
  RECT mon{1920, 0, 3840, 1080};
  RECT work = winome::compute_panel_work_area(mon, 32);
  CHECK(work.left == 1920);
  CHECK(work.top == 32);
  CHECK(work.right == 3840);
  CHECK(work.bottom == 1080);

  winome::MonitorDescriptor d1;
  d1.monitor_rect = mon;
  d1.dpi_x = 96;
  d1.dpi_y = 96;
  d1.is_primary = true;

  winome::MonitorDescriptor d2 = d1;
  std::vector<winome::MonitorDescriptor> a{d1};
  std::vector<winome::MonitorDescriptor> b{d2};
  CHECK(winome::same_monitor_topology(a, b));
  b[0].dpi_x = 144;
  CHECK(!winome::same_monitor_topology(a, b));

  auto live = winome::enumerate_monitors();
  CHECK(!live.empty());
  if (!live.empty())
    CHECK(live[0].is_primary);
}

void test_virtual_desktop_profiles() {
  auto win10 = winome::vd::vtable_slots_for_build(19045);
  CHECK(!win10.can_manage_desktops);
  CHECK(win10.create_desktop == -1);
  CHECK(win10.remove_desktop == -1);

  auto win11_23h2 = winome::vd::vtable_slots_for_build(22621);
  CHECK(win11_23h2.can_manage_desktops);
  CHECK(win11_23h2.move_view_to_desktop == 4);
  CHECK(win11_23h2.create_desktop == 10);
  CHECK(win11_23h2.remove_desktop == 12);

  auto win11_24h2 = winome::vd::vtable_slots_for_build(26100);
  CHECK(win11_24h2.can_manage_desktops);
  CHECK(win11_24h2.move_view_to_desktop == 4);
  CHECK(win11_24h2.create_desktop == 11);
  CHECK(win11_24h2.remove_desktop == 13);

  CHECK(winome::vd::windows_build_number() > 0);
}

void test_hot_corner_hit_test() {
  const RECT primary{0, 0, 1920, 1080};
  CHECK(winome::hot_corner_hit_test(0, 0, primary, 5));
  CHECK(winome::hot_corner_hit_test(5, 5, primary, 5));
  CHECK(!winome::hot_corner_hit_test(6, 0, primary, 5));
  CHECK(!winome::hot_corner_hit_test(0, 6, primary, 5));
  CHECK(!winome::hot_corner_hit_test(-1, 0, primary, 5));

  // Secondary monitor positioned left of primary still hits its own top-left.
  const RECT left_mon{-1920, 0, 0, 1080};
  CHECK(winome::hot_corner_hit_test(-1920, 0, left_mon, 5));
  CHECK(winome::hot_corner_hit_test(-1915, 5, left_mon, 5));
  CHECK(!winome::hot_corner_hit_test(-1914, 0, left_mon, 5));
  CHECK(!winome::hot_corner_hit_test(0, 0, left_mon, 5));

  const RECT invalid{10, 10, 10, 20};
  CHECK(!winome::hot_corner_hit_test(10, 10, invalid, 5));
  CHECK(!winome::hot_corner_hit_test(0, 0, primary, -1));
}

void test_end_session_formatting() {
  CHECK(winome::end_session_format_title(winome::EndSessionAction::Restart, false) ==
        "Restart");
  CHECK(winome::end_session_format_title(winome::EndSessionAction::PowerOff, false) ==
        "Power Off");
  CHECK(winome::end_session_format_title(winome::EndSessionAction::LogOut, false) ==
        "Log Out");
  CHECK(winome::end_session_format_title(winome::EndSessionAction::Restart, true) ==
        "重启");
  CHECK(winome::end_session_format_title(winome::EndSessionAction::PowerOff, true) ==
        "关机");
  CHECK(winome::end_session_format_title(winome::EndSessionAction::LogOut, true) ==
        "注销");

  CHECK(winome::end_session_confirm_label(winome::EndSessionAction::PowerOff, false) ==
        "Power Off");

  const std::string en_60 = winome::end_session_format_description(
      winome::EndSessionAction::PowerOff, 60, false);
  CHECK(en_60.find("60 seconds.") != std::string::npos);

  const std::string en_1 = winome::end_session_format_description(
      winome::EndSessionAction::Restart, 1, false);
  CHECK(en_1.find("1 second.") != std::string::npos);

  const std::string en_neg = winome::end_session_format_description(
      winome::EndSessionAction::LogOut, -5, false);
  CHECK(en_neg.find("0 seconds.") != std::string::npos);

  const std::string zh_desc = winome::end_session_format_description(
      winome::EndSessionAction::PowerOff, 12, true);
  CHECK(zh_desc.find("12 秒") != std::string::npos);

  // Upstream endSessionDialog.js _roundSecondsToInterval (10s steps, 1s under 10s).
  CHECK(winome::end_session_round_seconds(60, 60, 10) == 60);
  CHECK(winome::end_session_round_seconds(60, 59, 10) == 60);
  CHECK(winome::end_session_round_seconds(60, 51, 10) == 60);
  CHECK(winome::end_session_round_seconds(60, 50, 10) == 50);
  CHECK(winome::end_session_round_seconds(60, 41, 10) == 50);
  CHECK(winome::end_session_round_seconds(60, 11, 10) == 20);
  CHECK(winome::end_session_round_seconds(60, 10, 10) == 10);
  CHECK(winome::end_session_round_seconds(60, 9, 10) == 9);
  CHECK(winome::end_session_round_seconds(60, 1, 10) == 1);
  CHECK(winome::end_session_round_seconds(60, 0, 10) == 0);

  // User-aware Log Out title & description + Restart Alt Boot Options label.
  CHECK(winome::end_session_format_title_for_user(
            winome::EndSessionAction::LogOut, "Alice", false) ==
        "Log Out Alice");
  CHECK(winome::end_session_format_title_for_user(
            winome::EndSessionAction::LogOut, "Alice", true) ==
        "注销 Alice");
  CHECK(winome::end_session_format_title_for_user(
            winome::EndSessionAction::PowerOff, "Alice", false) ==
        "Power Off");
  CHECK(winome::end_session_format_description_for_user(
            winome::EndSessionAction::LogOut, "Alice", 50, false) ==
        "Alice will be logged out automatically in 50 seconds.");
  CHECK(winome::end_session_format_description_for_user(
            winome::EndSessionAction::LogOut, "Alice", 1, false) ==
        "Alice will be logged out automatically in 1 second.");
  CHECK(winome::end_session_format_description_for_user(
            winome::EndSessionAction::LogOut, "Alice", 30, true) ==
        "Alice 将在 30 秒后自动注销。");
  CHECK(winome::end_session_alt_confirm_label(
            winome::EndSessionAction::Restart, false) == "Boot Options");
  CHECK(winome::end_session_alt_confirm_label(
            winome::EndSessionAction::Restart, true) == "启动选项");
  CHECK(winome::end_session_alt_confirm_label(
            winome::EndSessionAction::PowerOff, false).empty());
}

void test_window_theming_hwnd_filter() {
  CHECK(winome::should_apply_dwm_theming_to_hwnd_info(
      L"Notepad", WS_OVERLAPPEDWINDOW, 0, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"Notepad", WS_OVERLAPPEDWINDOW, 0, false, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"Notepad", WS_OVERLAPPEDWINDOW, 0, true, true));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"Notepad", WS_CHILD | WS_CAPTION, 0, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"Notepad", WS_OVERLAPPEDWINDOW, WS_EX_TOOLWINDOW, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"#32768", WS_POPUP | WS_CAPTION, 0, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"Shell_TrayWnd", WS_OVERLAPPEDWINDOW, 0, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"WINOME_Panel", WS_OVERLAPPEDWINDOW, 0, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      L"gdkSurfaceToplevel", WS_OVERLAPPEDWINDOW, 0, true, false));
  CHECK(!winome::should_apply_dwm_theming_to_hwnd_info(
      nullptr, WS_OVERLAPPEDWINDOW, 0, true, false));
}

void test_vd_vtable_profiles_and_cache_trim() {
  const auto p23 = winome::vd::vtable_slots_for_build(22621);
  CHECK(p23.can_manage_desktops);

  const auto p24 = winome::vd::vtable_slots_for_build(26100);
  CHECK(p24.can_manage_desktops);

  const auto p_old = winome::vd::vtable_slots_for_build(19045);
  CHECK(!p_old.can_manage_desktops);

  int cb_hits = 0;
  winome::vd::DesktopChangedCallback dummy_cb = [](int, int, void* ud) {
    ++(*static_cast<int*>(ud));
  };
  winome::vd::add_change_listener(dummy_cb, &cb_hits);
  winome::vd::remove_change_listener(dummy_cb, &cb_hits);

  // Ensure cache trimming handles zero/bounds safely when cache is empty.
  winome::app_icon_cache_trim(16);
  winome::app_icon_cache_trim(0);
  winome::app_icon_cache_clear();
}

void test_run_dialog_helpers() {
  winome::RunCommandParts parts;
  CHECK(winome::split_run_command("notepad.exe C:\\temp\\foo.txt", &parts));
  CHECK(parts.executable == "notepad.exe");
  CHECK(parts.arguments == "C:\\temp\\foo.txt");

  CHECK(winome::split_run_command(
      "  \"C:\\Program Files\\My App\\app.exe\" --arg 1  ", &parts));
  CHECK(parts.executable == "C:\\Program Files\\My App\\app.exe");
  CHECK(parts.arguments == "--arg 1");

  CHECK(winome::split_run_command("ms-settings:display", &parts));
  CHECK(parts.executable == "ms-settings:display");
  CHECK(parts.arguments.empty());
  CHECK(!winome::split_run_command("   ", &parts));

  // Shell control/recovery commands (r / rt / debugexit / quit / restart /
  // reload / settings) are always unlocked regardless of developer_mode;
  // only Looking Glass (`lg`) remains gated on developer_mode == true.
  CHECK(winome::classify_run_internal_command("lg", false) ==
        winome::RunInternalAction::None);
  CHECK(winome::classify_run_internal_command("rt", false) ==
        winome::RunInternalAction::ReloadTheme);
  CHECK(winome::classify_run_internal_command("r", false) ==
        winome::RunInternalAction::RestartShell);
  CHECK(winome::classify_run_internal_command("debugexit", false) ==
        winome::RunInternalAction::DebugExit);

  CHECK(winome::classify_run_internal_command("lg", true) ==
        winome::RunInternalAction::OpenLookingGlass);
  CHECK(winome::classify_run_internal_command("rt", true) ==
        winome::RunInternalAction::ReloadTheme);
  CHECK(winome::classify_run_internal_command("r", true) ==
        winome::RunInternalAction::RestartShell);
  CHECK(winome::classify_run_internal_command("debugexit", true) ==
        winome::RunInternalAction::DebugExit);

  // Isolated out-of-process Alt+F2 helper CLI arg builder.
  CHECK(winome::build_run_dialog_helper_args(4242, true, false) ==
        L"--run-dialog --shell-pid 4242 --open");
  CHECK(winome::build_run_dialog_helper_args(4242, false, true) ==
        L"--run-dialog --shell-pid 4242 --safe-mode");

  // History deduplication & max cap.
  std::vector<std::string> hist;
  hist = winome::run_history_add_item(std::move(hist), "cmd", 3);
  hist = winome::run_history_add_item(std::move(hist), "notepad", 3);
  hist = winome::run_history_add_item(std::move(hist), "calc", 3);
  hist = winome::run_history_add_item(std::move(hist), "cmd", 3);
  CHECK(hist.size() == 3);
  CHECK(hist[0] == "notepad" && hist[2] == "cmd");
  hist = winome::run_history_add_item(std::move(hist), "mspaint", 3);
  CHECK(hist.size() == 3);
  CHECK(hist[0] == "calc" && hist[2] == "mspaint");

  // Prefix common completion.
  CHECK(winome::run_complete_prefix(
            "note", {"notepad.exe", "notepad++.exe"}) == "pad");
  CHECK(winome::run_complete_prefix(
            "calc", {"notepad.exe", "calc.exe"}) == ".exe");
  CHECK(winome::run_complete_prefix("zzz", {"notepad.exe"}).empty());

  // Internal command dispatch executes clean callback when developer_mode == true.
  winome::WinomeConfig prev_cfg = winome::get_config();
  winome::WinomeConfig dev_cfg = prev_cfg;
  dev_cfg.developer_mode = true;
  winome::update_config(dev_cfg);

  static bool s_lg_opened = false;
  static bool s_theme_reloaded = false;
  s_lg_opened = false;
  s_theme_reloaded = false;
  winome::RunDialogCallbacks rcbs{};
  rcbs.open_looking_glass = +[]() {
    s_lg_opened = true;
    return true;
  };
  rcbs.reload_theme = +[]() {
    s_theme_reloaded = true;
    return true;
  };
  std::string err;
  CHECK(winome::execute_run_command_string("lg", false, rcbs, &err));
  CHECK(s_lg_opened);
  CHECK(winome::execute_run_command_string("rt", false, rcbs, &err));
  CHECK(s_theme_reloaded);

  winome::update_config(prev_cfg);
}

void test_vd_async_and_breaker_recovery() {
  winome::vd::pin_window_async(nullptr);
  winome::capability_set(winome::SubsystemId::VirtualDesktop,
                         winome::CapabilityState::Tripped, "simulated stall");
  winome::vd::reset_circuit_breaker();
  const auto snap = winome::capability_snapshot_all();
  bool found_active = false;
  for (const auto& c : snap) {
    if (c.id == winome::SubsystemId::VirtualDesktop &&
        c.state == winome::CapabilityState::Active) {
      found_active = true;
    }
  }
  CHECK(found_active);

  // VdReconnectPolicy: exponential backoff on transient Explorer COM failures,
  // clean reset on recovery / TaskbarCreated.
  winome::vd::VdReconnectPolicy policy;
  CHECK(policy.can_attempt(1000));
  CHECK(policy.record_failure(1000) == 2000);
  CHECK(!policy.can_attempt(2999));
  CHECK(policy.can_attempt(3000));
  CHECK(policy.record_failure(3000) == 5000);
  CHECK(policy.record_failure(8000) == 15000);
  CHECK(policy.record_failure(23000) == 30000);
  CHECK(policy.record_failure(53000) == 30000);
  policy.record_success();
  CHECK(policy.ever_succeeded && policy.consecutive_failures == 0);
  CHECK(policy.can_attempt(0));
  CHECK(policy.record_failure(60000) == 2000);
  policy.reset_backoff();
  CHECK(policy.can_attempt(60001));

  // Brightness hardware absence should not report Degraded on desktop monitors.
  (void)winome::has_brightness_control();
  CHECK(winome::capability_get(winome::SubsystemId::Brightness).state ==
        winome::CapabilityState::Active);
}

void test_systray_v4_and_uia_candidates() {
  const auto v4_right = winome::build_tray_click_messages(
      WM_APP + 5, 77, 4, true, 123, 456);
  CHECK(v4_right.size() == 3);
  CHECK(v4_right[0].msg == WM_APP + 5);
  CHECK(v4_right[0].wparam == static_cast<uintptr_t>(MAKEWPARAM(123, 456)));
  CHECK(LOWORD(v4_right[0].lparam) == WM_RBUTTONDOWN);
  CHECK(HIWORD(v4_right[0].lparam) == 77);
  CHECK(LOWORD(v4_right[2].lparam) == WM_CONTEXTMENU);
  CHECK(HIWORD(v4_right[2].lparam) == 77);

  const auto v4_left = winome::build_tray_click_messages(
      WM_APP + 5, 42, 4, false, 10, 20);
  CHECK(v4_left.size() == 3);
  CHECK(LOWORD(v4_left[2].lparam) == (WM_USER + 0));
  CHECK(HIWORD(v4_left[2].lparam) == 42);

  const auto v3_right = winome::build_tray_click_messages(
      WM_APP + 1, 9, 3, true, 0, 0);
  CHECK(v3_right.size() == 3);
  CHECK(v3_right[0].wparam == 9);
  CHECK(v3_right[0].lparam == static_cast<intptr_t>(WM_RBUTTONDOWN));

  CHECK(winome::is_uia_tray_candidate("Steam", "", true));
  CHECK(!winome::is_uia_tray_candidate("Steam", "", false));
  CHECK(winome::is_uia_tray_candidate("FlClash", "NotifyItemIcon", false));
  CHECK(winome::is_uia_tray_candidate(" \xE6\x89\x93\xE5\xBC\x80 Chrome \xE4\xB8\xAD\xE7\x9A\x84 Gemini",
                                      "NotifyItemIcon", false));
  CHECK(!winome::is_uia_tray_candidate("\xE7\xBD\x91\xE7\xBB\x9C MISAKA_00002\nInternet \xE8\xAE\xBF\xE9\x97\xAE",
                                       "SystemTrayIcon", false));
  CHECK(!winome::is_uia_tray_candidate("\xE9\x9F\xB3\xE9\x87\x8F \xE5\x96\x87\xE5\x8F\xAD: 44%",
                                       "SystemTrayIcon", false));
  CHECK(!winome::is_uia_tray_candidate("\xE7\x94\xB5\xE6\xBA\x90 \xE7\x94\xB5\xE6\xB1\xA0\xE7\x8A\xB6\xE6\x80\x81: 0%",
                                       "SystemTrayIcon", false));
  CHECK(!winome::is_uia_tray_candidate("\xE9\x80\x9A\xE7\x9F\xA5 \xE6\xB2\xA1\xE6\x9C\x89\xE6\x96\xB0\xE9\x80\x9A\xE7\x9F\xA5",
                                       "SystemTrayIcon", false));
  CHECK(!winome::is_uia_tray_candidate("\xE8\xA7\xA6\xE6\x91\xB8\xE9\x94\xAE\xE7\x9B\x98",
                                       "SystemTrayIcon", false));
  CHECK(!winome::is_uia_tray_candidate("\xE6\x89\x98\xE7\x9B\x98\xE8\xBE\x93\xE5\x85\xA5\xE6\x8C\x87\xE7\xA4\xBA\xE5\x99\xA8 \xE4\xB8\xAD\xE6\x96\x87\xE6\xA8\xA1\xE5\xBC\x8F",
                                       "SystemTrayIcon", false));
  CHECK(winome::is_uia_tray_candidate("Clash Verge", "NotifyItemIcon_1", false));
  CHECK(!winome::is_uia_tray_candidate("Show Hidden Icons", "OverflowButton", true));

  const std::string tray_json = winome::systray_debug_inspect_json();
  CHECK(tray_json.find("\"items_count\"") != std::string::npos);
  CHECK(tray_json.find("\"stats\"") != std::string::npos);
  CHECK(tray_json.find("\"inspect_ms\"") != std::string::npos);
}

void test_winrt_safe_com_getter_and_notifications() {
  struct MockVtbl {
    HRESULT (STDMETHODCALLTYPE* QueryInterface)(void*, REFIID, void**);
    ULONG (STDMETHODCALLTYPE* AddRef)(void*);
    ULONG (STDMETHODCALLTYPE* Release)(void*);
  };
  struct MockChild {
    const MockVtbl* vtbl = nullptr;
    ULONG refs = 1;
    int* destroy_count = nullptr;
  };
  static const MockVtbl kChildVtbl = {
      +[](void* self, REFIID, void** out) -> HRESULT {
        auto* c = static_cast<MockChild*>(self);
        ++c->refs;
        *out = self;
        return S_OK;
      },
      +[](void* self) -> ULONG {
        return ++static_cast<MockChild*>(self)->refs;
      },
      +[](void* self) -> ULONG {
        auto* c = static_cast<MockChild*>(self);
        const ULONG r = --c->refs;
        if (r == 0) {
          if (c->destroy_count != nullptr)
            ++(*c->destroy_count);
          delete c;
        }
        return r;
      },
  };

  struct MockOwnerVtbl {
    HRESULT (STDMETHODCALLTYPE* QueryInterface)(void*, REFIID, void**);
    ULONG (STDMETHODCALLTYPE* AddRef)(void*);
    ULONG (STDMETHODCALLTYPE* Release)(void*);
    HRESULT (STDMETHODCALLTYPE* GetChild)(void*, void**);
  };
  enum class GetterMode { BorrowedNoAddRef, AddRefedShared, FreshPerCall };
  struct MockOwner {
    const MockOwnerVtbl* vtbl = nullptr;
    GetterMode mode = GetterMode::BorrowedNoAddRef;
    MockChild* child = nullptr;
    int* child_destroys = nullptr;
  };
  static const MockOwnerVtbl kOwnerVtbl = {
      +[](void*, REFIID, void** out) -> HRESULT {
        if (out != nullptr) *out = nullptr;
        return E_NOINTERFACE;
      },
      +[](void*) -> ULONG { return 1; },
      +[](void*) -> ULONG { return 1; },
      +[](void* self, void** out) -> HRESULT {
        auto* o = static_cast<MockOwner*>(self);
        if (o->mode == GetterMode::FreshPerCall) {
          *out = new MockChild{&kChildVtbl, 1, o->child_destroys};
          return S_OK;
        }
        if (o->mode == GetterMode::AddRefedShared)
          ++o->child->refs;
        *out = o->child;
        return S_OK;
      },
  };

  // Case 1: Buggy getter omitting AddRef() must compensate and prevent premature free.
  int destroys1 = 0;
  auto* child1 = new MockChild{&kChildVtbl, 1, &destroys1};
  MockOwner owner1{&kOwnerVtbl, GetterMode::BorrowedNoAddRef, child1, &destroys1};
  void* got1 = nullptr;
  bool comp1 = false;
  CHECK(SUCCEEDED(winome::winrt_acquire_com_getter_safe(&owner1, 3, &got1, &comp1)));
  CHECK(got1 == child1);
  CHECK(comp1);
  CHECK(child1->refs == 2);
  CHECK(kChildVtbl.Release(got1) == 1);
  CHECK(destroys1 == 0);
  CHECK(kChildVtbl.Release(child1) == 0);
  CHECK(destroys1 == 1);

  // Case 2: Standard getter calling AddRef() must NOT double-AddRef / leak.
  int destroys2 = 0;
  auto* child2 = new MockChild{&kChildVtbl, 1, &destroys2};
  MockOwner owner2{&kOwnerVtbl, GetterMode::AddRefedShared, child2, &destroys2};
  void* got2 = nullptr;
  bool comp2 = true;
  CHECK(SUCCEEDED(winome::winrt_acquire_com_getter_safe(&owner2, 3, &got2, &comp2)));
  CHECK(got2 == child2);
  CHECK(!comp2);
  CHECK(child2->refs == 2);
  CHECK(kChildVtbl.Release(got2) == 1);
  CHECK(destroys2 == 0);
  CHECK(kChildVtbl.Release(child2) == 0);
  CHECK(destroys2 == 1);

  // Case 3: Getter creating fresh object per call cleans up probe copy without leak.
  int destroys3 = 0;
  MockOwner owner3{&kOwnerVtbl, GetterMode::FreshPerCall, nullptr, &destroys3};
  void* got3 = nullptr;
  bool comp3 = true;
  CHECK(SUCCEEDED(winome::winrt_acquire_com_getter_safe(&owner3, 3, &got3, &comp3)));
  CHECK(got3 != nullptr);
  CHECK(!comp3);
  CHECK(destroys3 == 1);  // second probe instance released immediately
  CHECK(static_cast<MockChild*>(got3)->refs == 1);
  CHECK(kChildVtbl.Release(got3) == 0);
  CHECK(destroys3 == 2);

  // Live WinRT notification poll regression check under concurrent 104-byte heap noise.
  for (int i = 0; i < 8; ++i) {
    std::vector<winome::WinomeSystemNotification> notifs;
    bool allowed = false;
    (void)winome::winrt_get_notifications(&notifs, &allowed);
    for (int k = 0; k < 16; ++k) {
      void* p = HeapAlloc(GetProcessHeap(), 0, 104);
      if (p != nullptr)
        HeapFree(GetProcessHeap(), 0, p);
    }
  }
  winome::winrt_shutdown();
}

void test_win_hotkey_passthrough_classification() {
  using winome::WinKeyComboAction;

  // Plain Win+Tab remaps to Start Menu; modified Tab combos pass through.
  CHECK(winome::classify_win_key_combo(VK_TAB, false, false, false, false, false) ==
        WinKeyComboAction::StartMenu);
  CHECK(winome::classify_win_key_combo(VK_TAB, false, false, true, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_TAB, false, true, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_TAB, true, false, false, true, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_TAB, false, false, false, false, true) ==
        WinKeyComboAction::PassthroughCombo);

  // Non-conflicting Windows shortcuts (e.g. Win+Arrows Snap, Win+V clipboard, Win+E, Win+R, Win+Shift+S).
  CHECK(winome::classify_win_key_combo(VK_LEFT, false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_RIGHT, false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_UP, false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_DOWN, false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo('V', false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo('E', false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo('R', false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo('S', false, false, true, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo('L', false, false, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);

  // Modifiers pass through without prematurely re-injecting Win so chords like
  // Win+Shift+PageUp never leak Win and Win+Shift+S / Win+Ctrl+Left compose cleanly.
  CHECK(winome::classify_win_key_combo(VK_LSHIFT, false, false, false, false, false) ==
        WinKeyComboAction::ModifierPassthrough);
  CHECK(winome::classify_win_key_combo(VK_LCONTROL, false, false, false, false, false) ==
        WinKeyComboAction::ModifierPassthrough);
  CHECK(winome::classify_win_key_combo(VK_LMENU, true, false, false, true, false) ==
        WinKeyComboAction::ModifierPassthrough);
  CHECK(winome::is_win_combo_modifier_vk(VK_RSHIFT));
  CHECK(winome::is_win_combo_modifier_vk(VK_RCONTROL));
  CHECK(winome::is_win_combo_modifier_vk(VK_RMENU));
  CHECK(!winome::is_win_combo_modifier_vk('V'));

  // WINOME workspace switching shortcuts: Win(+Shift)+PageUp/PageDown.
  CHECK(winome::classify_win_key_combo(VK_PRIOR, false, false, false, false, false) ==
        WinKeyComboAction::WorkspacePrev);
  CHECK(winome::classify_win_key_combo(VK_NEXT, false, false, true, false, false) ==
        WinKeyComboAction::WorkspaceNext);
  // Win+Ctrl+PageUp / Win+Alt+PageUp do not conflict with WINOME workspaces.
  CHECK(winome::classify_win_key_combo(VK_PRIOR, false, true, false, false, false) ==
        WinKeyComboAction::PassthroughCombo);
  CHECK(winome::classify_win_key_combo(VK_NEXT, true, false, false, true, false) ==
        WinKeyComboAction::PassthroughCombo);

  // Native Virtual Desktop hotkeys pass through with VD sync hint.
  CHECK(winome::classify_win_key_combo(VK_LEFT, false, true, false, false, false) ==
        WinKeyComboAction::PassthroughWithVdHint);
  CHECK(winome::classify_win_key_combo(VK_RIGHT, false, true, false, false, false) ==
        WinKeyComboAction::PassthroughWithVdHint);
  CHECK(winome::classify_win_key_combo('D', false, true, false, false, false) ==
        WinKeyComboAction::PassthroughWithVdHint);
  CHECK(winome::classify_win_key_combo(VK_F4, false, true, false, false, false) ==
        WinKeyComboAction::PassthroughWithVdHint);

  // In-process resolution for Win+Ctrl+{Left,Right,D,F4}.
  using winome::VdComboInProcessAction;
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_LEFT, false, false, false, false, true, true) ==
        VdComboInProcessAction::SwitchPrev);
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_RIGHT, false, false, false, true, false, false) ==
        VdComboInProcessAction::SwitchNext);
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_LEFT, false, false, false, false, false, true) ==
        VdComboInProcessAction::Passthrough);

  CHECK(winome::resolve_vd_combo_in_process_action(
            'D', false, false, false, false, true, true) ==
        VdComboInProcessAction::CreateAndSwitch);
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_F4, false, false, false, false, true, true) ==
        VdComboInProcessAction::RemoveCurrent);
  CHECK(winome::resolve_vd_combo_in_process_action(
            'D', false, false, false, false, true, false) ==
        VdComboInProcessAction::Passthrough);
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_F4, false, false, false, false, true, false) ==
        VdComboInProcessAction::Passthrough);
  CHECK(winome::resolve_vd_combo_in_process_action(
            'D', false, false, false, true, false, false) ==
        VdComboInProcessAction::CreateAndSwitch);
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_F4, false, false, false, true, false, false) ==
        VdComboInProcessAction::RemoveCurrent);

  // Extra modifiers or already-injected Win fall back to Passthrough.
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_LEFT, true, false, false, true, true, true) ==
        VdComboInProcessAction::Passthrough);
  CHECK(winome::resolve_vd_combo_in_process_action(
            'D', false, true, false, true, true, true) ==
        VdComboInProcessAction::Passthrough);
  CHECK(winome::resolve_vd_combo_in_process_action(
            VK_RIGHT, false, false, true, true, true, true) ==
        VdComboInProcessAction::Passthrough);

  // Zero-injection Win key release masking decision and atomic INPUT sequence.
  CHECK(winome::should_mask_win_key_release(true, false));
  CHECK(winome::should_mask_win_key_release(false, true));
  CHECK(winome::should_mask_win_key_release(true, true));
  CHECK(!winome::should_mask_win_key_release(false, false));

  const ULONG_PTR kExtra = 0x574E4F31u;
  const auto mask_inputs = winome::make_start_menu_mask_release_inputs(VK_LWIN, kExtra);
  CHECK(mask_inputs.size() == 3);
  CHECK(mask_inputs[0].type == INPUT_KEYBOARD);
  CHECK(mask_inputs[0].ki.wVk == winome::kStartMenuMaskVk);
  CHECK((mask_inputs[0].ki.dwFlags & KEYEVENTF_KEYUP) == 0);
  CHECK(mask_inputs[0].ki.dwExtraInfo == kExtra);
  CHECK(mask_inputs[1].type == INPUT_KEYBOARD);
  CHECK(mask_inputs[1].ki.wVk == winome::kStartMenuMaskVk);
  CHECK((mask_inputs[1].ki.dwFlags & KEYEVENTF_KEYUP) != 0);
  CHECK(mask_inputs[1].ki.dwExtraInfo == kExtra);
  CHECK(mask_inputs[2].type == INPUT_KEYBOARD);
  CHECK(mask_inputs[2].ki.wVk == VK_LWIN);
  CHECK((mask_inputs[2].ki.dwFlags & (KEYEVENTF_KEYUP | KEYEVENTF_EXTENDEDKEY)) ==
        (KEYEVENTF_KEYUP | KEYEVENTF_EXTENDEDKEY));
  CHECK(mask_inputs[2].ki.dwExtraInfo == kExtra);

  // XamlExplorerHostIslandWindow preservation: keep fullscreen Alt+Tab / Task View
  // and half-screen Windows 11 Snap Assist, while suppressing small OSDs and narrow flyouts.
  const RECT mon{0, 0, 1920, 1080};
  CHECK(winome::should_preserve_xaml_island_rect(RECT{0, 0, 1920, 1080}, mon));
  CHECK(winome::should_preserve_xaml_island_rect(RECT{960, 32, 1920, 1080}, mon));
  CHECK(winome::should_preserve_xaml_island_rect(RECT{0, 540, 1920, 1080}, mon));
  CHECK(!winome::should_preserve_xaml_island_rect(RECT{860, 960, 1060, 1020}, mon));
  CHECK(!winome::should_preserve_xaml_island_rect(RECT{1520, 340, 1900, 1040}, mon));
  CHECK(!winome::should_preserve_xaml_island_rect(RECT{0, 0, 0, 0}, mon));
}

void test_workarea_clamp_guard_and_fullscreen_hysteresis() {
  const RECT mon{0, 0, 1920, 1080};

  // Panel height sanitization rejects 0, negative, and bloated values.
  CHECK(winome::clamp_panel_height_for_monitor(mon, 32, 32) == 32);
  CHECK(winome::clamp_panel_height_for_monitor(mon, 0, 32) == 32);
  CHECK(winome::clamp_panel_height_for_monitor(mon, -50, 32) == 32);
  CHECK(winome::clamp_panel_height_for_monitor(mon, 600, 32) == 32);
  CHECK(winome::clamp_panel_height_for_monitor(mon, 1080, 32) == 32);
  CHECK(winome::clamp_panel_height_for_monitor(RECT{0, 0, 0, 0}, 32, 32) == 0);

  const RECT panel_rc = winome::compute_primary_panel_rect(mon, 32);
  CHECK(panel_rc.left == 0);
  CHECK(panel_rc.top == 0);
  CHECK(panel_rc.right == 1920);
  CHECK(panel_rc.bottom == 32);

  // Post-exit workarea repair: clears lingering top 32px strip while preserving
  // Explorer's restored bottom/side taskbar band (and leaves top-docked native
  // taskbars untouched).
  {
    RECT fixed{};
    CHECK(winome::compute_repaired_workarea_after_exit(
        mon, RECT{0, 32, 1920, 1032}, false, &fixed));
    CHECK(fixed.left == 0 && fixed.top == 0 && fixed.right == 1920 &&
          fixed.bottom == 1032);

    CHECK(winome::compute_repaired_workarea_after_exit(
        mon, RECT{0, 32, 1920, 1080}, false, &fixed));
    CHECK(fixed.left == 0 && fixed.top == 0 && fixed.right == 1920 &&
          fixed.bottom == 1080);

    CHECK(winome::compute_repaired_workarea_after_exit(
        mon, RECT{64, 32, 1920, 1080}, false, &fixed));
    CHECK(fixed.left == 64 && fixed.top == 0 && fixed.right == 1920 &&
          fixed.bottom == 1080);

    CHECK(!winome::compute_repaired_workarea_after_exit(
        mon, RECT{0, 0, 1920, 1032}, false, &fixed));
    CHECK(!winome::compute_repaired_workarea_after_exit(
        mon, RECT{0, 48, 1920, 1080}, true, &fixed));

    CHECK(winome::compute_repaired_workarea_after_exit(
        mon, RECT{0, 0, 0, 0}, false, &fixed));
    CHECK(fixed.left == 0 && fixed.top == 0 && fixed.right == 1920 &&
          fixed.bottom == 1080);
  }

  // WorkareaAssertGuard: skips unchanged, skips hidden, skips mid-drag, and backs off loops.
  winome::WorkareaAssertGuard guard;
  const RECT want{0, 32, 1920, 1080};
  const RECT reset{0, 0, 1920, 1080};

  CHECK(guard.evaluate(1000, want, want, true, false, false) ==
        winome::WorkareaAssertAction::SkipUnchanged);
  CHECK(guard.evaluate(1100, want, reset, true, true, false) ==
        winome::WorkareaAssertAction::SkipHidden);
  CHECK(guard.pending_after_defer);
  CHECK(guard.evaluate(1200, want, reset, true, false, true) ==
        winome::WorkareaAssertAction::SkipInMoveSize);
  CHECK(guard.evaluate(1300, want, reset, false, false, false) ==
        winome::WorkareaAssertAction::SkipInvalidMonitor);

  // Burst protection: applies at >=120ms intervals up to 8 times in 3s, then backs off 1s.
  CHECK(guard.evaluate(2000, want, reset, true, false, false) ==
        winome::WorkareaAssertAction::Apply);
  CHECK(guard.evaluate(2050, want, reset, true, false, false) ==
        winome::WorkareaAssertAction::DeferCooldown);
  for (int k = 1; k < winome::WorkareaAssertGuard::kMaxBurstApplies; ++k) {
    CHECK(guard.evaluate(2000 + k * 150, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::Apply);
  }
  CHECK(guard.evaluate(2000 + winome::WorkareaAssertGuard::kMaxBurstApplies * 150,
                       want, reset, true, false, false) ==
        winome::WorkareaAssertAction::DeferBackoff);
  // Once 1s backoff expires and workarea stays matching across the window, burst counter clears.
  CHECK(guard.evaluate(6500, want, want, true, false, false) ==
        winome::WorkareaAssertAction::SkipUnchanged);
  CHECK(guard.evaluate(6700, want, reset, true, false, false) ==
        winome::WorkareaAssertAction::Apply);
  // Lifting workarea top enters 600ms settle grace so async window resize never
  // triggers false zoomed fullscreen hides.
  CHECK(guard.in_settle_grace(6700));
  CHECK(guard.in_settle_grace(7299));
  CHECK(!guard.in_settle_grace(7300));

  // Fullscreen bounds check: rejects near-edge undersized windows & unreserved zoomed windows.
  const RECT reserved_wa{0, 32, 1920, 1080};
  const RECT unreserved_wa{0, 0, 1920, 1080};
  // Normal window near screen edge (6px inset, e.g. from DWM shadow without extended frame).
  CHECK(!winome::is_fullscreen_bounds_for_monitor(
      RECT{5, 0, 1915, 1075}, mon, reserved_wa, false));
  // Genuine fullscreen covering full monitor.
  CHECK(winome::is_fullscreen_bounds_for_monitor(
      RECT{0, 0, 1920, 1080}, mon, reserved_wa, false));
  // Normal maximized window stops at reserved workarea top (32) -> NOT fullscreen.
  CHECK(!winome::is_fullscreen_bounds_for_monitor(
      RECT{0, 32, 1920, 1080}, mon, reserved_wa, true));
  // Zoomed window when workarea top was reset to 0 -> still NOT fullscreen.
  CHECK(!winome::is_fullscreen_bounds_for_monitor(
      RECT{0, 0, 1920, 1080}, mon, unreserved_wa, true));
  // Decorated maximized window (WS_CAPTION + IsZoomed) even if touching top=0 -> NOT fullscreen.
  CHECK(!winome::is_fullscreen_bounds_for_monitor(
      RECT{0, 0, 1920, 1080}, mon, reserved_wa, true, 2, true, false));
  // Undecorated zoomed window during post-workarea settle grace -> NOT fullscreen yet.
  CHECK(!winome::is_fullscreen_bounds_for_monitor(
      RECT{0, 0, 1920, 1080}, mon, reserved_wa, true, 2, false, true));
  // Zoomed borderless fullscreen explicitly extending above reserved top (32 -> 0) -> fullscreen.
  CHECK(winome::is_fullscreen_bounds_for_monitor(
      RECT{0, 0, 1920, 1080}, mon, reserved_wa, true));

  // FullscreenHysteresisTracker: holds during transient overlays & 160ms unhide debounce.
  winome::FullscreenHysteresisTracker tracker;
  HMONITOR fake_mon = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1234));

  winome::FullscreenEvalInput in{};
  in.now_ms = 1000;
  in.raw_fullscreen_mon = fake_mon;
  auto res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == fake_mon);

  // Transient null/IME/owned popup while fullscreen window still covers monitor -> stays hidden!
  in = {};
  in.now_ms = 1200;
  in.currently_hidden = true;
  in.fg_is_transient_or_null = true;
  in.tracked_fs_still_covering = true;
  in.tracked_fs_mon = fake_mon;
  res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == fake_mon);
  CHECK(!res.schedule_unhide_timer);

  // Brief non-fullscreen transition -> holds during 160ms debounce, then unhides cleanly.
  in = {};
  in.now_ms = 2000;
  in.currently_hidden = true;
  in.tracked_fs_mon = fake_mon;
  res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == fake_mon);
  CHECK(res.schedule_unhide_timer);
  CHECK(res.unhide_delay_ms == 160);

  in.now_ms = 2100;
  res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == fake_mon);

  in.now_ms = 2160;
  res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == nullptr);

  // Opening Overview always unhides immediately (0ms).
  in = {};
  in.now_ms = 3000;
  in.currently_hidden = true;
  in.overview_open = true;
  in.tracked_fs_mon = fake_mon;
  res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == nullptr);
  CHECK(res.cancel_unhide_timer);

  // Opening a top-bar Popover unhides immediately and never allows fullscreen re-hide.
  in = {};
  in.now_ms = 3500;
  in.currently_hidden = true;
  in.popover_open = true;
  in.raw_fullscreen_mon = fake_mon;
  in.tracked_fs_mon = fake_mon;
  res = tracker.step(in);
  CHECK(res.effective_fullscreen_mon == nullptr);
  CHECK(res.cancel_unhide_timer);
  CHECK(res.cancel_hide_timer);

  // Runtime enter-fullscreen debounce (80ms) suppresses transient 1-frame flash hides.
  winome::FullscreenHysteresisTracker debounced_tracker(80);
  in = {};
  in.now_ms = 4000;
  in.raw_fullscreen_mon = fake_mon;
  res = debounced_tracker.step(in);
  CHECK(res.effective_fullscreen_mon == nullptr);
  CHECK(res.schedule_hide_timer);
  CHECK(res.hide_delay_ms == 80);

  // If transient fullscreen vanishes at 40ms, panel never blinked hidden.
  in = {};
  in.now_ms = 4040;
  res = debounced_tracker.step(in);
  CHECK(res.effective_fullscreen_mon == nullptr);
  CHECK(res.cancel_hide_timer);

  // Sustained fullscreen for >=80ms hides cleanly.
  in = {};
  in.now_ms = 5000;
  in.raw_fullscreen_mon = fake_mon;
  res = debounced_tracker.step(in);
  CHECK(res.effective_fullscreen_mon == nullptr);
  in.now_ms = 5080;
  res = debounced_tracker.step(in);
  CHECK(res.effective_fullscreen_mon == fake_mon);

  // Escalating workarea backoff: repeated overwrites probe once after each
  // backoff and double backoff duration up to 8s, resetting on SkipUnchanged.
  {
    winome::WorkareaAssertGuard esc;
    int64_t t = 1000;
    for (int k = 0; k < winome::WorkareaAssertGuard::kMaxBurstApplies; ++k) {
      CHECK(esc.evaluate(t, want, reset, true, false, false) ==
            winome::WorkareaAssertAction::Apply);
      t += 150;
    }
    // Exceeding kMaxBurstApplies triggers kBackoffDurationMs backoff (consecutive_backoff_count = 1).
    const int64_t base_backoff = winome::WorkareaAssertGuard::kBackoffDurationMs;
    CHECK(esc.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::DeferBackoff);
    CHECK(esc.backoff_until_ms == t + base_backoff);
    // Waking right after backoff allows 1 probe apply.
    t += base_backoff + 20;
    CHECK(esc.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::Apply);
    // Immediate overwrite 220ms later escalates backoff to 2 * kBackoffDurationMs.
    t += 220;
    CHECK(esc.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::DeferBackoff);
    CHECK(esc.backoff_until_ms == t + base_backoff * 2);
    CHECK(esc.remaining_defer_ms(t) >= base_backoff * 2);
    // Once workarea sticks past backoff + stable reset, escalation resets cleanly.
    t += base_backoff * 2 + winome::WorkareaAssertGuard::kStableResetMs;
    CHECK(esc.evaluate(t, want, want, true, false, false) ==
          winome::WorkareaAssertAction::SkipUnchanged);
    CHECK(esc.consecutive_backoff_count == 0);
  }

  // Standard vs borderless fullscreen frame style classification.
  {
    CHECK(winome::has_standard_maximized_frame_style(WS_OVERLAPPEDWINDOW));
    CHECK(winome::has_standard_maximized_frame_style(WS_CAPTION));
    // Custom-chrome maximized window without WS_CAPTION but with resize frame + max box.
    CHECK(winome::has_standard_maximized_frame_style(WS_THICKFRAME | WS_MAXIMIZEBOX));
    // Borderless fullscreen popup window has neither WS_CAPTION nor resizable frame.
    CHECK(!winome::has_standard_maximized_frame_style(WS_POPUP | WS_VISIBLE));
  }

  // Per-monitor hysteresis isolation: hiding monitor 2 does not bypass monitor 1's debounce.
  {
    winome::FullscreenHysteresisTracker mon1_tracker(80);
    winome::FullscreenHysteresisTracker mon2_tracker(80);
    HMONITOR fake_mon2 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x5678));

    winome::FullscreenEvalInput in2{};
    in2.now_ms = 1000;
    in2.raw_fullscreen_mon = fake_mon2;
    CHECK(mon2_tracker.step(in2).effective_fullscreen_mon == nullptr);
    in2.now_ms = 1080;
    CHECK(mon2_tracker.step(in2).effective_fullscreen_mon == fake_mon2);

    // Monitor 1 starts visible even though Monitor 2 is hidden -> still waits 80ms.
    winome::FullscreenEvalInput in1{};
    in1.now_ms = 1100;
    in1.currently_hidden = false;
    in1.raw_fullscreen_mon = fake_mon;
    auto r1 = mon1_tracker.step(in1);
    CHECK(r1.effective_fullscreen_mon == nullptr);
    CHECK(r1.schedule_hide_timer);
    CHECK(r1.hide_delay_ms == 80);
  }

  // Stage 1: Per-monitor DPI physical height scaling (matches GTK4 Win32 scale).
  {
    CHECK(winome::compute_panel_scale_for_dpi(96) == 1);
    CHECK(winome::compute_panel_scale_for_dpi(120) == 1);
    CHECK(winome::compute_panel_scale_for_dpi(144) == 1);
    CHECK(winome::compute_panel_scale_for_dpi(192) == 2);
    CHECK(winome::compute_panel_scale_for_dpi(288) == 3);
    CHECK(winome::compute_panel_scale_for_dpi(0) == 1);
    CHECK(winome::compute_panel_physical_height_for_dpi(32, 96) == 32);
    CHECK(winome::compute_panel_physical_height_for_dpi(32, 192) == 64);
    CHECK(winome::compute_panel_physical_height_for_dpi(32, 288) == 96);
    CHECK(winome::clamp_panel_height_for_monitor(RECT{0, 0, 3840, 2160}, 96, 32) == 96);
  }

  // Stage 1: frame_overhang & incremental maximized refit (WinRust placement.rs).
  {
    const RECT old_w{0, 0, 1920, 1032};
    const RECT new_w{0, 32, 1920, 1080};
    LONG fx = 0, fy = 0;
    // Standard WS_THICKFRAME window overhanging old_w by 8px keeps (8, 8).
    winome::compute_maximized_frame_overhang(
        RECT{-8, -8, 1928, 1040}, old_w, 8, 8, true, &fx, &fy);
    CHECK(fx == 8 && fy == 8);
    // Frameless / custom-inset window sitting inside old_w gets (0, 0).
    winome::compute_maximized_frame_overhang(
        RECT{0, 0, 1920, 1032}, old_w, 8, 8, true, &fx, &fy);
    CHECK(fx == 0 && fy == 0);
    // Non-thickframe window gets (0, 0) even if touching outside.
    winome::compute_maximized_frame_overhang(
        RECT{-8, -8, 1928, 1040}, old_w, 8, 8, false, &fx, &fy);
    CHECK(fx == 0 && fy == 0);

    // Incremental refit: top bar takes 32px, hidden taskbar releases bottom 48px.
    const RECT refit = winome::compute_incremental_maximized_refit_rect(
        RECT{-8, -8, 1928, 1040}, old_w, new_w, 8, 8, false);
    CHECK(refit.left == -8 && refit.top == 24 && refit.right == 1928 &&
          refit.bottom == 1088);

    // refit_all=true right after WM_DISPLAYCHANGE aligns all 4 edges.
    const RECT refit_all = winome::compute_incremental_maximized_refit_rect(
        RECT{100, 100, 1800, 900}, new_w, new_w, 8, 8, true);
    CHECK(refit_all.left == -8 && refit_all.top == 24 &&
          refit_all.right == 1928 && refit_all.bottom == 1088);

    // Captionless F11 fullscreen window (WS_THICKFRAME | WS_MAXIMIZEBOX, no
    // WS_CAPTION) covering the monitor must ALWAYS be skipped by refit.
    CHECK(winome::is_zoomed_fullscreen_skip_refit(
        mon, mon, WS_THICKFRAME | WS_MAXIMIZEBOX | WS_MAXIMIZE));
    // Standard WS_CAPTION maximized window touching monitor top is NOT skipped.
    CHECK(!winome::is_zoomed_fullscreen_skip_refit(
        mon, mon, WS_OVERLAPPEDWINDOW | WS_MAXIMIZE));
    // Non-covering captionless window is NOT skipped.
    CHECK(!winome::is_zoomed_fullscreen_skip_refit(
        RECT{0, 32, 1920, 1080}, mon, WS_THICKFRAME | WS_MAXIMIZEBOX));
  }

  // Stage 1: fit_normal (rcNormalPosition workspace clamp, WinRust #268).
  {
    const RECT work_top{0, 32, 1920, 1080};
    const RECT ws = winome::compute_workspace_rect_for_placement(work_top, mon);
    CHECK(ws.left == 0 && ws.top == 0 && ws.right == 1920 && ws.bottom == 1048);

    RECT clamped{};
    // Window whose saved normal position was full 1920x1080 (spills past bottom
    // of 1048 workspace height) gets shrunk into [0, 0, 1920, 1048].
    CHECK(winome::clamp_normal_placement_rect(
        RECT{0, 0, 1920, 1080}, work_top, mon, &clamped));
    CHECK(clamped.left == 0 && clamped.top == 0 && clamped.right == 1920 &&
          clamped.bottom == 1048);

    // Window positioned off the top/left edge (-12, -20) gets pushed inside.
    CHECK(winome::clamp_normal_placement_rect(
        RECT{-12, -20, 800, 600}, work_top, mon, &clamped));
    CHECK(clamped.left == 0 && clamped.top == 0 && clamped.right == 812 &&
          clamped.bottom == 620);

    // Already inside workspace -> unchanged (returns false).
    CHECK(!winome::clamp_normal_placement_rect(
        RECT{100, 100, 900, 700}, work_top, mon, &clamped));
  }

  // Stage 1: fit_restored (oversized restored window clamp, WinRust #268).
  {
    const RECT work_top{0, 32, 1920, 1080};
    RECT target{};
    // Framed window stuck at monitor + 16px border (1936 x 1096) -> clamp to work.
    CHECK(winome::compute_oversized_restored_clamp(
        RECT{-8, -8, 1928, 1088}, mon, work_top, true, &target));
    CHECK(target.left == 0 && target.top == 32 && target.right == 1920 &&
          target.bottom == 1080);
    // Unframed window -> untouched.
    CHECK(!winome::compute_oversized_restored_clamp(
        RECT{-8, -8, 1928, 1088}, mon, work_top, false, &target));
    // Normal restored window -> untouched.
    CHECK(!winome::compute_oversized_restored_clamp(
        RECT{100, 100, 1100, 800}, mon, work_top, true, &target));
    // Multi-monitor spanning window (much larger than mon+32) -> untouched.
    CHECK(!winome::compute_oversized_restored_clamp(
        RECT{0, 0, 3000, 1096}, mon, work_top, true, &target));
  }

  // Stage 1: Secondary monitor workarea reclaims hidden taskbar bottom strip
  // and multi-monitor drift detector catches secondary-only loss (#601).
  {
    const RECT sec_mon{1920, 0, 3840, 1080};
    const RECT sec_with_bottom_tb{1920, 0, 3840, 1032};
    const RECT sec_reclaimed = winome::compute_desired_secondary_workarea_rect(
        sec_mon, sec_with_bottom_tb, 32, false);
    CHECK(sec_reclaimed.left == 1920 && sec_reclaimed.top == 32 &&
          sec_reclaimed.right == 3840 && sec_reclaimed.bottom == 1080);
    const RECT sec_preserved = winome::compute_desired_secondary_workarea_rect(
        sec_mon, sec_with_bottom_tb, 32, true);
    CHECK(sec_preserved.left == 1920 && sec_preserved.top == 32 &&
          sec_preserved.right == 3840 && sec_preserved.bottom == 1032);

    winome::MonitorWorkareaCheck checks[2] = {
        {RECT{0, 32, 1920, 1080}, RECT{0, 32, 1920, 1080}, false},
        {RECT{1920, 32, 3840, 1080}, RECT{1920, 0, 3840, 1080}, false},
    };
    CHECK(winome::has_any_monitor_workarea_drifted(checks, 2));
    checks[1].current_work = RECT{1920, 32, 3840, 1080};
    CHECK(!winome::has_any_monitor_workarea_drifted(checks, 2));
  }

  // Stage 2: AppBar sane_edge & deduplication state (WinRust #106 & LAST_APPBAR).
  {
    CHECK(winome::sanitize_appbar_edge_offset(0, 1080) == 0);
    CHECK(winome::sanitize_appbar_edge_offset(40, 1080) == 40);
    CHECK(winome::sanitize_appbar_edge_offset(270, 1080) == 270);
    CHECK(winome::sanitize_appbar_edge_offset(271, 1080) == 0);  // > mon_h/4
    CHECK(winome::sanitize_appbar_edge_offset(-10, 1080) == 0);

    // Corrupt Explorer ABM_QUERYPOS reply pushing top bar to middle of screen.
    const RECT sane_band = winome::compute_appbar_top_band(
        mon, RECT{0, 540, 1920, 572}, 32);
    CHECK(sane_band.left == 0 && sane_band.top == 0 &&
          sane_band.right == 1920 && sane_band.bottom == 32);

    // Valid small offset (e.g. another 30px top AppBar) preserved cleanly.
    const RECT stacked_band = winome::compute_appbar_top_band(
        mon, RECT{0, 30, 1920, 62}, 32);
    CHECK(stacked_band.left == 0 && stacked_band.top == 30 &&
          stacked_band.right == 1920 && stacked_band.bottom == 62);

    winome::AppBarDedupState dedup;
    CHECK(dedup.should_send_setpos(ABE_TOP, sane_band));
    CHECK(!dedup.should_send_setpos(ABE_TOP, sane_band));  // deduplicated
    CHECK(dedup.should_send_setpos(ABE_TOP, stacked_band));
    dedup.registered = true;
    dedup.reset_for_explorer_restart();
    CHECK(!dedup.registered);
    CHECK(dedup.should_send_setpos(ABE_TOP, stacked_band));

    // Multi-monitor AppBar targets: negative-origin secondary monitor (e.g.
    // below primary at left=-9, top=1080) preserves exact virtual coordinates,
    // filters invalid rects, deduplicates identical monitor rects, and detects
    // strip/topology diffs cleanly.
    const RECT neg_sec{-9, 1080, 2039, 2616};
    const RECT neg_sec_band = winome::compute_appbar_top_band(
        neg_sec, RECT{-9, 1080, 2039, 1112}, 32);
    CHECK(neg_sec_band.left == -9 && neg_sec_band.top == 1080 &&
          neg_sec_band.right == 2039 && neg_sec_band.bottom == 1112);
    // Corrupt ABM_QUERYPOS reply snapping negative-origin secondary bar to
    // primary origin (top=0 -> offset=-1080) sanitizes back to neg_sec.top.
    const RECT neg_sec_clamped = winome::compute_appbar_top_band(
        neg_sec, RECT{0, 0, 1920, 32}, 32);
    CHECK(neg_sec_clamped.left == -9 && neg_sec_clamped.top == 1080 &&
          neg_sec_clamped.right == 2039 && neg_sec_clamped.bottom == 1112);

    const std::vector<winome::AppBarBandTarget> raw_targets = {
        {mon, 32},
        {RECT{0, 0, 0, 0}, 32},
        {neg_sec, 0},
        {neg_sec, 32},
        {mon, 40},  // duplicate monitor rect -> filtered
    };
    const auto norm = winome::normalize_appbar_band_targets(raw_targets);
    CHECK(norm.size() == 2);
    CHECK(norm[0].monitor_rect.left == 0 && norm[0].strip_height == 32);
    CHECK(norm[1].monitor_rect.left == -9 && norm[1].monitor_rect.top == 1080 &&
          norm[1].strip_height == 32);
    CHECK(winome::same_appbar_band_targets(
        norm, {{mon, 32}, {neg_sec, 32}}));
    CHECK(!winome::same_appbar_band_targets(
        norm, {{mon, 32}, {neg_sec, 48}}));
    CHECK(!winome::same_appbar_band_targets(norm, {{mon, 32}}));
  }

  // Self-hosted Shell_TrayWnd protocol helpers (WinRust tray.rs / tray_icon.rs).
  {
    // Blinking icon frame rules (#622).
    CHECK(winome::classify_tray_icon_frame(true, true, false) ==
          winome::TrayIconFrameAction::Clear);
    CHECK(winome::classify_tray_icon_frame(false, true, false) ==
          winome::TrayIconFrameAction::Keep);
    CHECK(winome::classify_tray_icon_frame(true, false, true) ==
          winome::TrayIconFrameAction::Show);
    CHECK(winome::classify_tray_icon_frame(true, false, false) ==
          winome::TrayIconFrameAction::Keep);

    // Built-in Explorer volume/network/power GUID filter.
    std::array<uint8_t, 16> vol_guid = {0x73, 0xAE, 0x20, 0x78, 0xE3, 0x23,
                                        0x29, 0x42, 0x82, 0xC1, 0xE4, 0x1C,
                                        0xB6, 0x7D, 0x5B, 0x9C};
    std::array<uint8_t, 16> net_guid = vol_guid;
    net_guid[0] = 0x74;
    std::array<uint8_t, 16> pwr_guid = vol_guid;
    pwr_guid[0] = 0x75;
    std::array<uint8_t, 16> other_guid = vol_guid;
    other_guid[0] = 0x76;
    CHECK(winome::is_explorer_builtin_tray_guid(vol_guid));
    CHECK(winome::is_explorer_builtin_tray_guid(net_guid));
    CHECK(winome::is_explorer_builtin_tray_guid(pwr_guid));
    CHECK(!winome::is_explorer_builtin_tray_guid(other_guid));

    // WM_COPYDATA (dwData=1) strict length check & parsing.
    std::vector<uint8_t> short_buf(100, 0);
    winome::ParsedTrayCopyData parsed{};
    CHECK(!winome::parse_tray_copydata(short_buf.data(), short_buf.size(), &parsed));

    std::vector<uint8_t> buf(964, 0);
    auto write_u32 = [&](size_t off, uint32_t v) {
      buf[off + 0] = static_cast<uint8_t>(v & 0xFFu);
      buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
      buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
      buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    };
    write_u32(4, winome::kTrayNimAdd);
    write_u32(12, 0x00123456u);
    write_u32(16, 42u);
    write_u32(20, winome::kTrayNifMessage | winome::kTrayNifIcon |
                      winome::kTrayNifTip | winome::kTrayNifState |
                      winome::kTrayNifGuid);
    write_u32(24, WM_APP + 7);
    write_u32(28, 0x00ABCDEFu);
    const wchar_t* sample_tip = L"WeChat";
    for (size_t i = 0; sample_tip[i] != L'\0'; ++i) {
      buf[32 + i * 2] = static_cast<uint8_t>(sample_tip[i] & 0xFF);
      buf[32 + i * 2 + 1] = static_cast<uint8_t>((sample_tip[i] >> 8) & 0xFF);
    }
    write_u32(288, 1u);
    write_u32(292, 1u);
    write_u32(808, 4u);
    std::memcpy(buf.data() + 944, other_guid.data(), 16);

    CHECK(winome::parse_tray_copydata(buf.data(), buf.size(), &parsed));
    CHECK(parsed.op == winome::kTrayNimAdd);
    CHECK(parsed.hwnd == 0x00123456u);
    CHECK(parsed.uid == 42u);
    CHECK(parsed.callback_msg == WM_APP + 7);
    CHECK(parsed.raw_hicon == 0x00ABCDEFu);
    CHECK(parsed.tip_wide == L"WeChat");
    CHECK(parsed.state == 1u && parsed.state_mask == 1u);
    CHECK(parsed.version == 4u);
    CHECK(parsed.has_guid && parsed.guid == other_guid);

    // WM_COPYDATA (dwData=3) Shell_NotifyIconGetRect parsing & packing.
    std::vector<uint8_t> qbuf(40, 0);
    qbuf[4] = 1;  // op=1 (left/top)
    qbuf[16] = 0x56; qbuf[17] = 0x34; qbuf[18] = 0x12;
    qbuf[20] = 42;
    winome::ParsedIconRectQuery rq{};
    CHECK(winome::parse_icon_rect_query(qbuf.data(), qbuf.size(), &rq));
    CHECK(rq.op == 1 && rq.hwnd == 0x00123456u && rq.uid == 42u && !rq.has_guid);
    LRESULT packed_pos = 0;
    LRESULT packed_sz = 0;
    CHECK(winome::pack_icon_rect_lresult(1, RECT{1600, 4, 1624, 28}, &packed_pos));
    CHECK(winome::pack_icon_rect_lresult(2, RECT{1600, 4, 1624, 28}, &packed_sz));
    CHECK((static_cast<uint32_t>(packed_pos) & 0xFFFFu) == 1600u);
    CHECK(((static_cast<uint32_t>(packed_pos) >> 16) & 0xFFFFu) == 4u);
    CHECK((static_cast<uint32_t>(packed_sz) & 0xFFFFu) == 24u);
    CHECK(((static_cast<uint32_t>(packed_sz) >> 16) & 0xFFFFu) == 24u);

    // WM_COPYDATA (dwData=0) AppBar request parsing (x64 & WoW64).
    std::vector<uint8_t> ab64(0x40, 0);
    ab64[0x28] = ABM_GETTASKBARPOS;
    ab64[0x30] = 0x78; ab64[0x31] = 0x56;
    ab64[0x38] = 0x34; ab64[0x39] = 0x12;
    winome::ParsedAppBarRequest abr{};
    CHECK(winome::parse_appbar_copydata(ab64.data(), ab64.size(), &abr));
    CHECK(abr.dw_message == ABM_GETTASKBARPOS && abr.shared_handle == 0x5678u &&
          abr.pid == 0x1234u);

    // Click message builder (v4 right click + v3 double left click).
    const auto rmsgs = winome::build_tray_host_click_messages(
        WM_APP + 1, 9, 4, true, false, 1500, 20);
    CHECK(rmsgs.size() == 3);
    CHECK((rmsgs[0].wparam & 0xFFFFu) == 1500u);
    CHECK(((rmsgs[0].wparam >> 16) & 0xFFFFu) == 20u);
    CHECK((rmsgs[2].lparam & 0xFFFFu) == WM_CONTEXTMENU);
    CHECK(((rmsgs[2].lparam >> 16) & 0xFFFFu) == 9u);

    const auto dmsgs = winome::build_tray_host_click_messages(
        WM_APP + 1, 9, 3, false, true, 1500, 20);
    CHECK(dmsgs.size() == 4);
    CHECK(dmsgs[2].lparam == 0x0400);  // NIN_SELECT
    CHECK(dmsgs[3].lparam == WM_LBUTTONDBLCLK);

    // ITaskbarList TaskbandHWND skip-set (DeleteTab / AddTab).
    winome::TrayTaskbandSkipSet skips;
    auto alive_fn = [](uintptr_t h) { return h == 0x1001u || h == 0x1002u; };
    CHECK(skips.apply(2, 0x1001u, alive_fn));
    CHECK(skips.contains(0x1001u));
    CHECK(!skips.apply(2, 0x1001u, alive_fn));
    CHECK(skips.apply(1, 0x1001u, alive_fn));
    CHECK(!skips.contains(0x1001u));
  }

  // Stage 1 P0 tests: Dash per-monitor workspace isolation (Item 36), deferred
  // dynamic workspace prune flag (Item 33), and 150ms overview scroll cooldown (Item 38).
  {
    // Screen 2 window on ws 0 must be excluded from Screen 1 Dash when isolated.
    CHECK(!winome::should_include_dash_window_on_monitor(
        true, true, false, true, 0, 0, true, 0));
    // Same-monitor window on ws 0 is included.
    CHECK(winome::should_include_dash_window_on_monitor(
        true, true, true, true, 0, 0, true, 0));
    // Non-isolated Dash includes other-monitor windows.
    CHECK(winome::should_include_dash_window_on_monitor(
        false, false, false, true, 0, 0, true, 0));

    // Deferred dynamic workspace prune toggle.
    winome::ws::set_defer_dynamic_prune(true);
    CHECK(winome::ws::is_defer_dynamic_prune());
    winome::ws::set_defer_dynamic_prune(false);
    CHECK(!winome::ws::is_defer_dynamic_prune());

    // 150ms overview scroll cooldown matches App Grid.
    double accum = 0.0;
    CHECK(winome::resolve_workspace_scroll_step(1.0, 200000, &accum, 150000, 150000) == 1);
    CHECK(winome::resolve_workspace_scroll_step(1.0, 80000, &accum, 150000, 150000) == 0);
    CHECK(winome::resolve_workspace_scroll_step(1.0, 150000, &accum, 150000, 150000) == 1);
  }
}

void test_hook_watchdog_and_lockfree_ring() {
  // Lock-free SPSC ring FIFO, full backpressure, wraparound, and clear.
  winome::AtomicTriggerRing<int, 4> ring;
  int v = -1;
  CHECK(!ring.try_pop(&v));
  CHECK(ring.try_push(10));
  CHECK(ring.try_push(20));
  CHECK(ring.try_push(30));
  CHECK(!ring.try_push(40));  // capacity 4 holds 3 items (1 slot distinguishes full)
  CHECK(ring.try_pop(&v) && v == 10);
  CHECK(ring.try_push(40));
  CHECK(ring.try_pop(&v) && v == 20);
  CHECK(ring.try_pop(&v) && v == 30);
  CHECK(ring.try_pop(&v) && v == 40);
  CHECK(!ring.try_pop(&v));
  CHECK(ring.try_push(99));
  ring.clear();
  CHECK(!ring.try_pop(&v));

  // Freshly held keys (< threshold) do not trigger watchdog reset or reinstall.
  winome::HookWatchdogInput in{};
  in.now_tick = 5000;
  in.win_down = true;
  in.win_last_keydown_tick = 4500;
  auto out = winome::evaluate_hook_watchdog(in);
  CHECK(!out.reset_win);
  CHECK(!out.safe_to_reinstall);

  // Stuck un-injected Win keydown (> 2500ms without keyup/auto-repeat) resets & allows reinstall.
  in.now_tick = 7100;
  out = winome::evaluate_hook_watchdog(in);
  CHECK(out.reset_win);
  CHECK(out.safe_to_reinstall);

  // Stuck injected Win key whose physical key is released (> 200ms) resets cleanly.
  in = {};
  in.now_tick = 8500;
  in.win_down = true;
  in.win_injected = true;
  in.win_physically_down = false;
  in.win_inject_tick = 8200;
  out = winome::evaluate_hook_watchdog(in);
  CHECK(out.reset_win);
  CHECK(out.safe_to_reinstall);

  // Physically held injected Win key stays active.
  in.win_physically_down = true;
  out = winome::evaluate_hook_watchdog(in);
  CHECK(!out.reset_win);
  CHECK(!out.safe_to_reinstall);

  // Stuck Esc / Alt+F2 / Win+Tab swallowed flags (> 1500ms) recover cleanly instead of
  // locking out the periodic WH_KEYBOARD_LL watchdog forever.
  in = {};
  in.now_tick = 12000;
  in.esc_swallowed = true;
  in.esc_swallow_tick = 10000;
  in.alt_f2_down = true;
  in.alt_f2_tick = 10000;
  in.swallowed_combo_vk = VK_TAB;
  in.combo_swallow_tick = 10000;
  out = winome::evaluate_hook_watchdog(in);
  CHECK(out.clear_esc);
  CHECK(out.clear_alt_f2);
  CHECK(out.clear_combo);
  CHECK(out.safe_to_reinstall);

  // Healthy active low-level hooks should not be churned; silent/missing hooks reinstall.
  CHECK(winome::should_reinstall_ll_hook(false, 10000, 9990, 9900, 4000, 2500));
  CHECK(!winome::should_reinstall_ll_hook(true, 10000, 9000, 5000, 4000, 2500));
  CHECK(winome::should_reinstall_ll_hook(true, 15000, 9000, 5000, 4000, 2500));
  CHECK(!winome::should_reinstall_ll_hook(true, 15000, 9000, 14000, 4000, 2500));
  CHECK(winome::should_reinstall_ll_hook(true, 10000, 0, 5000, 4000, 2500));

  // Only visible, uncloaked Start/Search host windows count as open Start Menu.
  CHECK(winome::is_start_menu_window_active(true, 0, true, true));
  CHECK(!winome::is_start_menu_window_active(true, 1, true, true));
  CHECK(!winome::is_start_menu_window_active(true, 2, true, true));
  CHECK(!winome::is_start_menu_window_active(false, 0, true, true));
  CHECK(!winome::is_start_menu_window_active(true, 0, false, true));
  CHECK(!winome::is_start_menu_window_active(true, 0, true, false));
}

void test_panel_overview_and_workspace_dots() {
  // 1. Upstream GNOME width-multiplier tiers.
  CHECK(std::fabs(winome::workspace_dot_width_multiplier(1) - 3.625) < 1e-6);
  CHECK(std::fabs(winome::workspace_dot_width_multiplier(2) - 3.625) < 1e-6);
  CHECK(std::fabs(winome::workspace_dot_width_multiplier(3) - 3.25) < 1e-6);
  CHECK(std::fabs(winome::workspace_dot_width_multiplier(5) - 3.25) < 1e-6);
  CHECK(std::fabs(winome::workspace_dot_width_multiplier(6) - 2.75) < 1e-6);

  // 2. Continuous morphing preserves invariant total width (zero layout jitter).
  for (int count : {2, 3, 6}) {
    double base_total = 0.0;
    auto m0 = winome::compute_workspace_dot_metrics(count, 0.0, 8, 5, &base_total);
    CHECK(static_cast<int>(m0.size()) == count);
    CHECK(std::fabs(m0[0].expansion - 1.0) < 1e-6);
    CHECK(std::fabs(m0[0].opacity - 1.0) < 1e-6);
    CHECK(std::fabs(m0[0].draw_h - 8.0) < 1e-6);
    CHECK(std::fabs(m0[1].expansion - 0.0) < 1e-6);
    CHECK(std::fabs(m0[1].opacity - 0.5) < 1e-6);
    CHECK(std::fabs(m0[1].draw_h - 6.0) < 1e-6);  // 8 * 0.75

    for (double pos : {0.25, 0.5, 0.75, 1.0, static_cast<double>(count - 1)}) {
      double cur_total = 0.0;
      auto mc = winome::compute_workspace_dot_metrics(count, pos, 8, 5, &cur_total);
      CHECK(std::fabs(cur_total - base_total) < 1e-6);
    }
  }

  // Midpoint between workspace 0 and 1: symmetric expansion/opacity/size.
  {
    auto mid = winome::compute_workspace_dot_metrics(2, 0.5, 8, 5);
    CHECK(std::fabs(mid[0].expansion - 0.5) < 1e-6);
    CHECK(std::fabs(mid[1].expansion - 0.5) < 1e-6);
    CHECK(std::fabs(mid[0].opacity - 0.75) < 1e-6);
    CHECK(std::fabs(mid[1].opacity - 0.75) < 1e-6);
    CHECK(std::fabs(mid[0].slot_w - mid[1].slot_w) < 1e-6);
  }

  // 3. Top bar backdrop (#000000 <-> #222226) and #panelActivities pill alpha.
  {
    double r = 0, g = 0, b = 0, a = 0;
    // Desktop resting.
    winome::compute_panel_overview_colors(0.0, 0.0, false, &r, &g, &b, &a);
    CHECK(std::fabs(r) < 1e-6 && std::fabs(g) < 1e-6 && std::fabs(b) < 1e-6);
    CHECK(std::fabs(a - 0.0) < 1e-6);

    // Desktop hovered.
    winome::compute_panel_overview_colors(0.0, 1.0, false, &r, &g, &b, &a);
    CHECK(std::fabs(a - 0.17) < 1e-6);

    // Overview resting (#222226 = 34,34,38; alpha = 0.28).
    winome::compute_panel_overview_colors(1.0, 0.0, false, &r, &g, &b, &a);
    CHECK(std::fabs(r - 34.0 / 255.0) < 1e-6);
    CHECK(std::fabs(g - 34.0 / 255.0) < 1e-6);
    CHECK(std::fabs(b - 38.0 / 255.0) < 1e-6);
    CHECK(std::fabs(a - 0.28) < 1e-6);

    // Overview hovered (alpha = 0.32).
    winome::compute_panel_overview_colors(1.0, 1.0, false, &r, &g, &b, &a);
    CHECK(std::fabs(a - 0.32) < 1e-6);

    // Mid-transition (p=0.5, no hover): smooth midpoint.
    winome::compute_panel_overview_colors(0.5, 0.0, false, &r, &g, &b, &a);
    CHECK(std::fabs(r - 17.0 / 255.0) < 1e-6);
    CHECK(std::fabs(b - 19.0 / 255.0) < 1e-6);
    CHECK(std::fabs(a - 0.14) < 1e-6);
  }

  // 4. Lockstep panel progress cadence (60fps on Cairo/DComp, coarse on blocking GL).
  {
    // Non-blocking renderer (default GskCairoRenderer + DComp): smooth per-frame.
    CHECK(winome::should_push_panel_overview_progress(0.05, 0.0, true, 0.032, false));
    CHECK(winome::should_push_panel_overview_progress(0.15, 0.05, false, 0.10, false));
    CHECK(winome::should_push_panel_overview_progress(0.32, 0.35, false, 0.08, false));
    CHECK(!winome::should_push_panel_overview_progress(1.0, 1.0, true, 0.032, false));
    CHECK(!winome::should_push_panel_overview_progress(1.0, 1.0, false, 1.0, false));
    CHECK(winome::should_push_panel_overview_progress(1.0, 0.99995, false, 1.0, false));

    // Blocking GL swap renderer: push frame 0, skip small mid-steps, push >=0.45 and end.
    CHECK(winome::should_push_panel_overview_progress(0.05, 0.0, true, 0.032, true));
    CHECK(!winome::should_push_panel_overview_progress(0.20, 0.05, false, 0.15, true));
    CHECK(winome::should_push_panel_overview_progress(0.52, 0.05, false, 0.35, true));
    CHECK(winome::should_push_panel_overview_progress(1.0, 0.90, false, 1.0, true));
  }
}

void test_wpn_notifications_and_wifi_bt_sorting() {
  // 1. WPN toast XML parsing + entity decoding + attribution skip.
  {
    const std::string xml =
        "<toast><visual><binding template=\"ToastGeneric\">"
        "<text>Antigravity &amp; Build</text>"
        "<text>Done &lt;OK&gt; &#x4E2D;&#65;</text>"
        "<text placement=\"attribution\">via Windows</text>"
        "<text>Line 2 &quot;ready&quot;</text>"
        "</binding></visual></toast>";
    std::string title, body;
    CHECK(winome::parse_wpn_toast_xml(xml, &title, &body));
    CHECK(title == "Antigravity & Build");
    CHECK(body == "Done <OK> \xE4\xB8\xAD" "A\nLine 2 \"ready\"");

    std::string empty_t, empty_b;
    CHECK(!winome::parse_wpn_toast_xml("<toast><visual/></toast>", &empty_t, &empty_b));
  }

  // 2. WPN handler PrimaryId -> friendly app name formatting.
  {
    CHECK(winome::friendly_app_name_from_wpn_id("electron.app.Antigravity") == "Antigravity");
    CHECK(winome::friendly_app_name_from_wpn_id(
              "Microsoft.OutlookForWindows_8wekyb3d8bbwe!Microsoft.OutlookforWindows") ==
          "Outlook");
    CHECK(winome::friendly_app_name_from_wpn_id("C:\\Program Files\\WeChat\\WeChat.exe") ==
          "WeChat");
    CHECK(winome::friendly_app_name_from_wpn_id("") == "Windows");
  }

  // 3. Wi-Fi network sorting: connected first, then signal descending, then SSID.
  {
    WinomeWifiNetwork nets[4] = {};
    std::strcpy(nets[0].ssid, "Bravo");
    nets[0].signal_quality = 80;
    nets[0].connected = FALSE;

    std::strcpy(nets[1].ssid, "Alpha");
    nets[1].signal_quality = 80;
    nets[1].connected = FALSE;

    std::strcpy(nets[2].ssid, "WeakHome");
    nets[2].signal_quality = 45;
    nets[2].connected = TRUE;

    std::strcpy(nets[3].ssid, "StrongCafe");
    nets[3].signal_quality = 95;
    nets[3].connected = FALSE;

    winome_wifi_sort_networks(nets, 4);
    CHECK(std::strcmp(nets[0].ssid, "WeakHome") == 0);
    CHECK(std::strcmp(nets[1].ssid, "StrongCafe") == 0);
    CHECK(std::strcmp(nets[2].ssid, "Alpha") == 0);
    CHECK(std::strcmp(nets[3].ssid, "Bravo") == 0);
  }

  // 4. Bluetooth device sorting: connected first, then paired, then nearby.
  {
    winome::BluetoothDevice devs[4] = {};
    std::strcpy(devs[0].name, "Nearby Speaker");
    devs[0].connected = false;
    devs[0].paired = false;

    std::strcpy(devs[1].name, "Paired Keyboard");
    devs[1].connected = false;
    devs[1].paired = true;

    std::strcpy(devs[2].name, "AirPods");
    devs[2].connected = true;
    devs[2].paired = true;

    std::strcpy(devs[3].name, "Alpha Mouse");
    devs[3].connected = false;
    devs[3].paired = true;

    winome::sort_bluetooth_devices(devs, 4);
    CHECK(std::strcmp(devs[0].name, "AirPods") == 0);
    CHECK(std::strcmp(devs[1].name, "Alpha Mouse") == 0);
    CHECK(std::strcmp(devs[2].name, "Paired Keyboard") == 0);
    CHECK(std::strcmp(devs[3].name, "Nearby Speaker") == 0);
  }

  // 5. Audio output device sorting: default first, then case-insensitive name order.
  {
    winome::AudioOutputDevice outs[4] = {};
    std::strcpy(outs[0].id, "id-2");
    std::strcpy(outs[0].name, "USB DAC");
    outs[0].is_default = false;

    std::strcpy(outs[1].id, "id-3");
    std::strcpy(outs[1].name, "bluetooth headphones");
    outs[1].is_default = false;

    std::strcpy(outs[2].id, "id-1");
    std::strcpy(outs[2].name, "Speakers (Realtek)");
    outs[2].is_default = true;

    std::strcpy(outs[3].id, "id-4");
    std::strcpy(outs[3].name, "HDMI Monitor");
    outs[3].is_default = false;

    winome::sort_audio_output_devices(outs, 4);
    CHECK(std::strcmp(outs[0].id, "id-1") == 0);
    CHECK(std::strcmp(outs[1].id, "id-3") == 0);
    CHECK(std::strcmp(outs[2].id, "id-4") == 0);
    CHECK(std::strcmp(outs[3].id, "id-2") == 0);
  }

  // 6. Bluetooth address formatting + invalid argument guards + live audio endpoint smoke test.
  {
    char formatted[32] = {};
    winome::format_bluetooth_address(0x001122AABBCCULL, formatted, sizeof(formatted), true);
    CHECK(std::strcmp(formatted, "00:11:22:AA:BB:CC") == 0);
    winome::format_bluetooth_address(0x001122AABBCCULL, formatted, sizeof(formatted), false);
    CHECK(std::strcmp(formatted, "001122AABBCC") == 0);

    CHECK(winome::is_bluetooth_device_paired(true, true, false));
    CHECK(winome::is_bluetooth_device_paired(true, false, false));
    CHECK(winome::is_bluetooth_device_paired(false, false, true));
    CHECK(!winome::is_bluetooth_device_paired(false, true, false));
    CHECK(!winome::is_bluetooth_device_paired(false, false, false));

    CHECK(!winome::set_default_audio_output_device(nullptr));
    CHECK(!winome::set_default_audio_output_device(""));
    CHECK(!winome::set_bluetooth_device_connected(0, true));
    CHECK(!winome::set_bluetooth_device_connected(0, false));

    winome::AudioOutputDevice live[16] = {};
    int count = winome::get_audio_output_devices(live, 16);
    CHECK(count >= 0 && count <= 16);
    int default_count = 0;
    for (int i = 0; i < count; ++i) {
      CHECK(live[i].id[0] != '\0');
      CHECK(live[i].name[0] != '\0');
      if (live[i].is_default) ++default_count;
    }
    CHECK(default_count <= 1);
  }
}

void test_power_modes_overlay_and_legacy() {
  const char* kBalanced = "381b4222-f694-41f0-9685-ff5bb260df2e";
  const char* kBalancedRand = "b9a9a03a-5b6d-40a4-8656-132d3c462975";
  const char* kLegacySaver = "a1841308-3541-4fab-bc81-f71556f20b4a";
  const char* kLegacyPerf = "8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c";
  const char* kLegacyUltimate = "e9a42b02-d5df-448d-aa00-03f14749eb61";
  const char* kOverlaySaver = "961cc777-2547-4f9d-8174-7d86181b8a7a";
  const char* kOverlayNull = "00000000-0000-0000-0000-000000000000";
  const char* kOverlayBetterPerf = "3af9b8d9-7c97-431d-ad78-34a85fe439fb";
  const char* kOverlayBestPerf = "ded574b5-45a0-4f42-8737-46345c09c238";

  // 1. Modern Windows 10/11 Balanced base + overlay power modes.
  CHECK(winome_power_mode_from_guid_strings(kBalanced, kOverlaySaver) ==
        WINOME_POWER_SAVER);
  CHECK(winome_power_mode_from_guid_strings(kBalanced, kOverlayNull) ==
        WINOME_POWER_BALANCED);
  CHECK(winome_power_mode_from_guid_strings(kBalanced, kBalanced) ==
        WINOME_POWER_BALANCED);
  CHECK(winome_power_mode_from_guid_strings(kBalanced, kOverlayBestPerf) ==
        WINOME_POWER_PERFORMANCE);
  CHECK(winome_power_mode_from_guid_strings(kBalanced, kOverlayBetterPerf) ==
        WINOME_POWER_PERFORMANCE);
  CHECK(winome_power_mode_from_guid_strings(kBalancedRand, kOverlayBestPerf) ==
        WINOME_POWER_PERFORMANCE);
  CHECK(winome_power_mode_from_guid_strings(kBalanced, nullptr) ==
        WINOME_POWER_BALANCED);

  // 2. Explicit legacy non-Balanced schemes override null/balanced overlay.
  CHECK(winome_power_mode_from_guid_strings(kLegacySaver, kOverlayNull) ==
        WINOME_POWER_SAVER);
  CHECK(winome_power_mode_from_guid_strings(kLegacyPerf, kOverlayNull) ==
        WINOME_POWER_PERFORMANCE);
  CHECK(winome_power_mode_from_guid_strings(kLegacyUltimate, nullptr) ==
        WINOME_POWER_PERFORMANCE);

  // 3. Invalid base GUID returns sentinel; unknown OEM GUID falls back safely.
  CHECK(winome_power_mode_from_guid_strings("not-a-guid", kOverlayNull) ==
        WINOME_POWER_MODE_COUNT);
  CHECK(winome_power_mode_from_guid_strings(
            "11111111-2222-3333-4444-555555555555", nullptr) ==
        WINOME_POWER_BALANCED);

  // 4. Read-only host sanity: active mode is valid and all 3 modes have icons.
  WinomePowerMode active = winome_power_get_active();
  CHECK(active < WINOME_POWER_MODE_COUNT);
  CHECK(winome_power_mode_available(WINOME_POWER_BALANCED) == TRUE);
  CHECK(std::strcmp(winome_power_mode_icon(WINOME_POWER_SAVER),
                    "power-profile-power-saver-symbolic") == 0);
  CHECK(std::strcmp(winome_power_mode_icon(WINOME_POWER_BALANCED),
                    "power-profile-balanced-symbolic") == 0);
  CHECK(std::strcmp(winome_power_mode_icon(WINOME_POWER_PERFORMANCE),
                    "power-profile-performance-symbolic") == 0);
}

void test_notification_activation_xml_and_theme_modes() {
  // 1. Protocol toast XML parsing.
  {
    const std::string xml =
        "<toast launch=\"ms-settings:windowsupdate\" activationType=\"protocol\">"
        "<visual><binding template=\"ToastGeneric\">"
        "<text>Windows Update</text>"
        "<text>Restart required</text>"
        "</binding></visual></toast>";
    winome::WinomeSystemNotification parsed;
    CHECK(winome::parse_wpn_toast_xml_full(xml, &parsed));
    CHECK(parsed.title == "Windows Update");
    CHECK(parsed.body == "Restart required");
    CHECK(parsed.launch_args == "ms-settings:windowsupdate");
    CHECK(parsed.activation_type == "protocol");
    CHECK(parsed.url == "ms-settings:windowsupdate");
    CHECK(parsed.actions.empty());
  }

  // 2. Foreground toast with action buttons, entity unescaping, and filtering.
  {
    const std::string xml =
        "<toast launch=\"action=view&amp;id=42\" activationType=\"foreground\">"
        "<visual><binding template=\"ToastGeneric\">"
        "<text>Mail</text>"
        "<text>Check https://example.com/msg?a=1&amp;b=2.</text>"
        "</binding></visual>"
        "<actions>"
        "<action content=\"Open Link\" arguments=\"https://example.com/open\" activationType=\"protocol\"/>"
        "<action content=\"Reply\" arguments=\"reply=42\" activationType=\"foreground\"/>"
        "<action content=\"Snooze\" arguments=\"snooze\" activationType=\"system\"/>"
        "<action content=\"Settings\" arguments=\"cfg\" placement=\"contextMenu\"/>"
        "</actions></toast>";
    winome::WinomeSystemNotification parsed;
    CHECK(winome::parse_wpn_toast_xml_full(xml, &parsed));
    CHECK(parsed.launch_args == "action=view&id=42");
    CHECK(parsed.activation_type == "foreground");
    CHECK(parsed.url == "https://example.com/msg?a=1&b=2");
    CHECK(parsed.actions.size() == 2);
    CHECK(parsed.actions[0].label == "Open Link");
    CHECK(parsed.actions[0].arguments == "https://example.com/open");
    CHECK(parsed.actions[0].activation_type == "protocol");
    CHECK(parsed.actions[1].label == "Reply");
    CHECK(parsed.actions[1].arguments == "reply=42");
    CHECK(parsed.actions[1].activation_type == "foreground");
  }

  // 3. Protocol URI validation blocks unsafe schemes and non-URI launch args.
  CHECK(winome::is_safe_protocol_uri("https://gnome.org", ""));
  CHECK(winome::is_safe_protocol_uri("ms-settings:colors", ""));
  CHECK(winome::is_safe_protocol_uri("vscode://file/test", ""));
  CHECK(winome::is_safe_protocol_uri("myapp:open?id=1", "protocol"));
  CHECK(!winome::is_safe_protocol_uri("file:///C:/Windows/win.ini", "protocol"));
  CHECK(!winome::is_safe_protocol_uri("javascript:alert(1)", "protocol"));
  CHECK(!winome::is_safe_protocol_uri("powershell:calc", "protocol"));
  CHECK(!winome::is_safe_protocol_uri("conversationId=9813", "foreground"));

  // 4. Fine-grained App / System dark mode query works read-only.
  bool apps_dark = false;
  bool sys_dark = false;
  CHECK(winome::get_theme_modes(&apps_dark, &sys_dark));
}

void test_multi_monitor_interaction_helpers() {
  // 1. Multi-monitor hot-corner hit testing (primary, right-extended, left-negative).
  const winome::HotCornerMonitor mons[3] = {
      {reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1)), RECT{0, 0, 1920, 1080}},
      {reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x2)), RECT{1920, 0, 3840, 1080}},
      {reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x3)), RECT{-1920, 100, 0, 1180}},
  };
  CHECK(winome::hot_corner_hit_test_monitors(0, 0, mons, 3, 5) == 0);
  CHECK(winome::hot_corner_hit_test_monitors(5, 5, mons, 3, 5) == 0);
  CHECK(winome::hot_corner_hit_test_monitors(6, 5, mons, 3, 5) == -1);
  CHECK(winome::hot_corner_hit_test_monitors(1920, 0, mons, 3, 5) == 1);
  CHECK(winome::hot_corner_hit_test_monitors(1924, 4, mons, 3, 5) == 1);
  CHECK(winome::hot_corner_hit_test_monitors(1926, 0, mons, 3, 5) == -1);
  CHECK(winome::hot_corner_hit_test_monitors(-1920, 100, mons, 3, 5) == 2);
  CHECK(winome::hot_corner_hit_test_monitors(-1915, 105, mons, 3, 5) == 2);
  CHECK(winome::hot_corner_hit_test_monitors(-1920, 99, mons, 3, 5) == -1);
  CHECK(winome::hot_corner_hit_test_monitors(0, 0, nullptr, 0, 5) == -1);

  // 2. Active monitor selection by pointer coordinates.
  const std::vector<RECT> rects = {
      RECT{0, 0, 1920, 1080},
      RECT{1920, 0, 3840, 1080},
      RECT{-1920, 100, 0, 1180},
  };
  CHECK(winome::select_monitor_index_for_point(rects, 500, 500) == 0);
  CHECK(winome::select_monitor_index_for_point(rects, 2500, 300) == 1);
  CHECK(winome::select_monitor_index_for_point(rects, -500, 600) == 2);
  CHECK(winome::select_monitor_index_for_point(rects, -500, 50) == -1);

  // 3. Popover positioning clamps inside secondary monitors (never snaps to primary).
  {
    const RECT right_mon{1920, 0, 3840, 1080};
    const RECT clock_anchor{2800, 0, 2960, 32};
    const POINT cal = winome::clamp_popover_origin_to_monitor(
        right_mon, 32, clock_anchor, 640, 420, true, 2, 12, 8);
    CHECK(cal.x == (2800 + 2960) / 2 - 320);
    CHECK(cal.y == 34);
    CHECK(cal.x >= right_mon.left + 8 && cal.x + 640 <= right_mon.right - 8);

    const RECT qs_anchor{3700, 0, 3840, 32};
    const POINT qs = winome::clamp_popover_origin_to_monitor(
        right_mon, 32, qs_anchor, 400, 500, false, 2, 12, 8);
    CHECK(qs.x == 3840 - 400 - 12);
    CHECK(qs.y == 34);
  }
  {
    const RECT left_mon{-1920, 0, 0, 1080};
    const RECT clock_anchor{-1020, 0, -900, 32};
    const POINT cal = winome::clamp_popover_origin_to_monitor(
        left_mon, 32, clock_anchor, 640, 420, true, 2, 12, 8);
    CHECK(cal.x == (-1020 + -900) / 2 - 320);
    CHECK(cal.y == 34);
    CHECK(cal.x >= left_mon.left + 8 && cal.x + 640 <= left_mon.right - 8);

    const POINT qs = winome::clamp_popover_origin_to_monitor(
        left_mon, 32, RECT{-120, 0, 0, 32}, 400, 500, false, 2, 12, 8);
    CHECK(qs.x == 0 - 400 - 12);
    CHECK(qs.y == 34);
  }

  // 4. Modal/Run dialog centering on extended monitor workareas.
  {
    const RECT ext_wa{1920, 32, 3840, 1080};
    const POINT centered = winome::center_rect_in_bounds(ext_wa, 420, 220, 0.5);
    CHECK(centered.x == 1920 + (1920 - 420) / 2);
    CHECK(centered.y == 32 + (1048 - 220) / 2);

    const POINT upper_third =
        winome::center_rect_in_bounds(ext_wa, 500, 140, 1.0 / 3.0);
    CHECK(upper_third.x == 1920 + (1920 - 500) / 2);
    CHECK(upper_third.y == 32 + static_cast<int>((1048 - 140) * (1.0 / 3.0)));
  }
}

void test_independent_per_monitor_workspace_engine() {
  // 1. Config roundtrip & sanitization for multi_monitor_workspace_mode.
  {
    winome::WinomeConfig cfg;
    CHECK(cfg.multi_monitor_workspace_mode == "independent");
    cfg.multi_monitor_workspace_mode = "primary_only";
    winome::WinomeConfig parsed;
    CHECK(winome::parse_config(winome::serialize_config(cfg), &parsed));
    CHECK(parsed.multi_monitor_workspace_mode == "primary_only");

    cfg.multi_monitor_workspace_mode = "span";
    CHECK(winome::parse_config(winome::serialize_config(cfg), &parsed));
    CHECK(parsed.multi_monitor_workspace_mode == "span");

    winome::WinomeConfig bad;
    CHECK(winome::parse_config("{\"multi_monitor_workspace_mode\":\"bogus\"}", &bad));
    CHECK(bad.multi_monitor_workspace_mode == "independent");
  }

  // 2. Core IndependentWorkspaceModel: Monitor 1 switching 1A -> 1B NEVER touches Monitor 2!
  constexpr uintptr_t kMon1 = 0x101;
  constexpr uintptr_t kMon2 = 0x202;
  constexpr uintptr_t kWin1A = 0xA001;
  constexpr uintptr_t kWin1B = 0xA002;
  constexpr uintptr_t kWin2A = 0xB001;
  constexpr uintptr_t kWin2B = 0xB002;

  winome::ws::IndependentWorkspaceModel model;
  model.ensure_monitor(kMon1);
  model.ensure_monitor(kMon2);
  model.reconcile({
      {kWin1A, kMon1, false},
      {kWin2A, kMon2, false},
  });
  CHECK(model.state_for(kMon1).active == 0 && model.state_for(kMon1).count == 2);
  CHECK(model.state_for(kMon2).active == 0 && model.state_for(kMon2).count == 2);

  // Place kWin1B on Monitor 1 workspace 1 (1B) and kWin2B on Monitor 2 workspace 1 (2B).
  auto mv1 = model.move_window(kWin1B, kMon1, 1);
  CHECK(mv1.size() == 1 && mv1[0].hwnd == kWin1B && mv1[0].native_desktop == 1);
  CHECK(model.state_for(kMon1).count == 3);  // dynamic trailing empty ws appended on Mon1
  CHECK(model.state_for(kMon2).count == 2);  // Mon2 untouched!

  auto mv2 = model.move_window(kWin2B, kMon2, 1);
  CHECK(mv2.size() == 1 && mv2[0].hwnd == kWin2B && mv2[0].native_desktop == 1);
  CHECK(model.state_for(kMon2).count == 3);

  // Switch Monitor 1: 1A (0) -> 1B (1). Must ONLY move kWin1A -> park(1) and kWin1B -> live(0).
  auto sw1 = model.switch_monitor(kMon1, 1);
  CHECK(model.state_for(kMon1).active == 1);
  CHECK(model.state_for(kMon2).active == 0);  // Monitor 2 stays on 2A!
  bool saw_1a_park = false, saw_1b_live = false, saw_mon2_touched = false;
  for (const auto& m : sw1) {
    if (m.hwnd == kWin1A && m.native_desktop == 1) saw_1a_park = true;
    if (m.hwnd == kWin1B && m.native_desktop == 0) saw_1b_live = true;
    if (m.hwnd == kWin2A || m.hwnd == kWin2B) saw_mon2_touched = true;
  }
  CHECK(saw_1a_park && saw_1b_live && !saw_mon2_touched);

  // Switch Monitor 2: 2A (0) -> 2B (1). Monitor 1 must stay on 1B and be untouched.
  auto sw2 = model.switch_monitor(kMon2, 1);
  CHECK(model.state_for(kMon1).active == 1);
  CHECK(model.state_for(kMon2).active == 1);
  bool saw_2a_park = false, saw_2b_live = false, saw_mon1_touched = false;
  for (const auto& m : sw2) {
    if (m.hwnd == kWin2A && m.native_desktop == 1) saw_2a_park = true;
    if (m.hwnd == kWin2B && m.native_desktop == 0) saw_2b_live = true;
    if (m.hwnd == kWin1A || m.hwnd == kWin1B) saw_mon1_touched = true;
  }
  CHECK(saw_2a_park && saw_2b_live && !saw_mon1_touched);

  // Reconcile dragging live window kWin1B from Monitor 1 onto Monitor 2:
  // adopts Monitor 2's active workspace (1).
  model.reconcile({
      {kWin1A, kMon1, true},
      {kWin1B, kMon2, false},
      {kWin2A, kMon2, true},
      {kWin2B, kMon2, false},
  });
  winome::ws::WindowPlacement wp{};
  CHECK(model.find_window(kWin1B, &wp) && wp.monitor == kMon2 && wp.workspace == 1);

  // Deterministic two-phase Z-order switch_monitor:
  // Phase 1 parks all outgoing workspace windows first; Phase 2 unparks
  // incoming workspace windows strictly back-to-front by z_order_ranks, with
  // @promote_hwnd forced last (topmost) regardless of unordered_map hash order.
  {
    winome::ws::IndependentWorkspaceModel zm;
    zm.ensure_monitor(kMon1);
    const uintptr_t out1 = 0x9001, out2 = 0x9002;
    const uintptr_t in_front = 0x9101, in_mid = 0x9102, in_back = 0x9103;
    zm.reconcile({{out1, kMon1, false}, {out2, kMon1, false}});
    zm.move_window(in_front, kMon1, 1);
    zm.move_window(in_mid, kMon1, 1);
    zm.move_window(in_back, kMon1, 1);

    std::unordered_map<uintptr_t, int> ranks = {
        {in_front, 0},
        {in_mid, 1},
        {in_back, 2},
    };
    auto m_z = zm.switch_monitor(kMon1, 1, 2000, &ranks, 0);
    CHECK(m_z.size() == 5);
    // First two must be outgoing parks (kParkingDesktop == 1).
    CHECK(m_z[0].native_desktop == winome::ws::IndependentWorkspaceModel::kParkingDesktop);
    CHECK(m_z[1].native_desktop == winome::ws::IndependentWorkspaceModel::kParkingDesktop);
    // Last three must be incoming kLiveDesktop (0) in back-to-front order.
    CHECK(m_z[2].native_desktop == winome::ws::IndependentWorkspaceModel::kLiveDesktop &&
          m_z[2].hwnd == in_back);
    CHECK(m_z[3].native_desktop == winome::ws::IndependentWorkspaceModel::kLiveDesktop &&
          m_z[3].hwnd == in_mid);
    CHECK(m_z[4].native_desktop == winome::ws::IndependentWorkspaceModel::kLiveDesktop &&
          m_z[4].hwnd == in_front);

    // Switch back to ws0 then to ws1 with promote_hwnd = in_back:
    // in_back must be moved VERY LAST (topmost), while in_mid still precedes in_front.
    (void)zm.switch_monitor(kMon1, 0, 2100);
    auto m_prom = zm.switch_monitor(kMon1, 1, 2200, &ranks, in_back);
    CHECK(m_prom.size() == 5);
    CHECK(m_prom[0].native_desktop == winome::ws::IndependentWorkspaceModel::kParkingDesktop);
    CHECK(m_prom[1].native_desktop == winome::ws::IndependentWorkspaceModel::kParkingDesktop);
    CHECK(m_prom[2].hwnd == in_mid);
    CHECK(m_prom[3].hwnd == in_front);
    CHECK(m_prom[4].hwnd == in_back);
  }

  // Rapid workspace-switch DWM cloak race protection:
  // After switch_monitor(kMon1, 1, t=1000) parks kWin1A (ws=0), Windows
  // applies DWM_CLOAKED_SHELL asynchronously (~15-60ms). A reconcile() call
  // with on_parking_desktop=false and is_foreground=false must NOT steal
  // kWin1A onto ws=1 (neither during the 800ms grace nor after it while
  // backgrounded), preventing bogus workspace 3 creation. Only an explicit
  // foreground activation after grace brings kWin1A onto the active workspace.
  {
    winome::ws::IndependentWorkspaceModel race_model;
    race_model.ensure_monitor(kMon1);
    race_model.reconcile({{kWin1A, kMon1, false, true}}, 1000);
    CHECK(race_model.state_for(kMon1).active == 0 &&
          race_model.state_for(kMon1).count == 2);

    auto moves = race_model.switch_monitor(kMon1, 1, 1000);
    CHECK(moves.size() == 1 && moves[0].hwnd == kWin1A &&
          moves[0].native_desktop == 1);
    CHECK(race_model.state_for(kMon1).active == 1);

    // 100ms later (inside 800ms grace), DWM still reports uncloaked even if
    // foreground transiently lags: must stay on workspace 0, count stays 2.
    race_model.reconcile({{kWin1A, kMon1, false, true}}, 1100);
    CHECK(race_model.window_workspace(kWin1A, kMon1) == 0);
    CHECK(race_model.state_for(kMon1).count == 2);

    // 1000ms later (after grace), background uncloaked sample must STILL NOT
    // steal kWin1A onto workspace 1.
    race_model.reconcile({{kWin1A, kMon1, false, false}}, 2000);
    CHECK(race_model.window_workspace(kWin1A, kMon1) == 0);
    CHECK(race_model.state_for(kMon1).count == 2);

    // After grace + user actually focuses kWin1A (is_foreground=true), pull it
    // onto active workspace 1.
    race_model.reconcile({{kWin1A, kMon1, false, true}}, 2000);
    CHECK(race_model.window_workspace(kWin1A, kMon1) == 1);
  }

  // Shutdown restore plan returns ALL parked windows (kWin1A and kWin2A) to Live Stage (0).
  auto restore = model.build_restore_all_to_live_moves();
  CHECK(restore.size() == 2);
  bool r_1a = false, r_2a = false;
  for (const auto& m : restore) {
    CHECK(m.native_desktop == 0);
    if (m.hwnd == kWin1A) r_1a = true;
    if (m.hwnd == kWin2A) r_2a = true;
  }
  CHECK(r_1a && r_2a);

  // 3. Simultaneous Secondary Overview geometry (1-workspace & multi-workspace).
  {
    const auto g1 = winome::compute_secondary_overview_geometry(1920, 1080, 32, 1, 1);
    CHECK(g1.full_box.left == 0 && g1.full_box.top == 32 &&
          g1.full_box.right == 1920 && g1.full_box.bottom == 1080);
    CHECK(g1.pill_rects.empty());
    CHECK(g1.picker_box.left > 0 && g1.picker_box.right < 1920);
    CHECK(g1.picker_box.top > 32 && g1.picker_box.bottom < 1080);
    const double expected_aspect = 1920.0 / 1048.0;
    const double actual_aspect =
        static_cast<double>(g1.picker_box.right - g1.picker_box.left) /
        static_cast<double>(g1.picker_box.bottom - g1.picker_box.top);
    CHECK(std::fabs(actual_aspect - expected_aspect) < 0.03);

    const auto g3 = winome::compute_secondary_overview_geometry(2560, 1440, 48, 2, 3);
    CHECK(g3.pill_rects.size() == 3);
    CHECK(g3.pill_rects[0].right < g3.pill_rects[1].left);
    CHECK(g3.pill_rects[1].right < g3.pill_rects[2].left);
    CHECK(g3.pill_rects[0].bottom < g3.picker_box.top);
    const RECT left_nb = winome::compute_secondary_workspace_box(g3, 0, 1);
    const RECT mid_nb = winome::compute_secondary_workspace_box(g3, 1, 1);
    const RECT right_nb = winome::compute_secondary_workspace_box(g3, 2, 1);
    CHECK(left_nb.right < mid_nb.left);
    CHECK(right_nb.left > mid_nb.right);
  }

  // 4. Multi-monitor Overview linked vs unlinked simultaneous dispatch & config.
  {
    winome::WinomeConfig cfg;
    CHECK(cfg.multi_monitor_overview_linked == false);  // default: unlinked simultaneous
    cfg.multi_monitor_overview_linked = true;
    winome::WinomeConfig parsed;
    CHECK(winome::parse_config(winome::serialize_config(cfg), &parsed));
    CHECK(parsed.multi_monitor_overview_linked == true);

    using Act = winome::OverviewDispatchAction;
    // Unlinked (default): open Mon1 -> OpenMain; open Mon2 while Mon1 open -> OpenSecondary!
    CHECK(winome::decide_multi_monitor_overview_action(
              false, false, kMon1, false, 0, false, false) == Act::OpenMain);
    CHECK(winome::decide_multi_monitor_overview_action(
              false, false, kMon2, true, kMon1, false, false) == Act::OpenSecondary);
    // Unlinked: toggle Mon2 while both open -> CloseSecondaryOnly (Mon1 stays open!).
    CHECK(winome::decide_multi_monitor_overview_action(
              false, true, kMon2, true, kMon1, true, true) == Act::CloseSecondaryOnly);
    // Unlinked: toggle Mon1 while both open -> CloseMainOnly (Mon2 stays open!).
    CHECK(winome::decide_multi_monitor_overview_action(
              false, true, kMon1, true, kMon1, false, true) == Act::CloseMainOnly);
    // Unlinked: open Mon1 again while Mon2 secondary still open -> OpenMain on Mon1!
    CHECK(winome::decide_multi_monitor_overview_action(
              false, true, kMon1, false, 0, false, true) == Act::OpenMain);
    // Linked (optional): open Mon1 -> OpenLinkedAll; toggle Mon2 -> CloseAll!
    CHECK(winome::decide_multi_monitor_overview_action(
              true, false, kMon1, false, 0, false, false) == Act::OpenLinkedAll);
    CHECK(winome::decide_multi_monitor_overview_action(
              true, true, kMon2, true, kMon1, true, true) == Act::CloseAll);
    CHECK(winome::decide_multi_monitor_overview_action(
              true, false, kMon2, true, kMon1, true, true) == Act::None);

    // CloseAll secondary-closing guard (never strands unlinked/orphan hosts):
    CHECK(winome::should_close_secondary_on_close_all(false, true, true));
    CHECK(winome::should_close_secondary_on_close_all(false, false, true));
    CHECK(winome::should_close_secondary_on_close_all(true, false, true));
    CHECK(!winome::should_close_secondary_on_close_all(true, true, true));
    CHECK(!winome::should_close_secondary_on_close_all(false, true, false));

    // Secondary Overview shows its own bottom Dash in Independent and Span modes.
    CHECK(winome::should_secondary_overview_show_dash(
        winome::ws::MultiMonitorWorkspaceMode::Independent));
    CHECK(!winome::should_secondary_overview_show_dash(
        winome::ws::MultiMonitorWorkspaceMode::PrimaryOnly));
    CHECK(winome::should_secondary_overview_show_dash(
        winome::ws::MultiMonitorWorkspaceMode::Span));

    const auto sec_no_dash = winome::compute_secondary_overview_geometry(
        1920, 1080, 32, 1, 2, 0);
    const auto sec_with_dash = winome::compute_secondary_overview_geometry(
        1920, 1080, 32, 1, 2, 100);
    CHECK(sec_with_dash.picker_box.bottom <= 1080 - 114);
    CHECK(sec_with_dash.picker_box.bottom < sec_no_dash.picker_box.bottom);
  }

  // 4b. Unified per-monitor Overview role, unified dispatch & OS primary sync math.
  {
    using Mode = winome::ws::MultiMonitorWorkspaceMode;
    // Search & App Grid are ALWAYS enabled on every monitor in every mode.
    // Dash & multi-workspace are enabled everywhere EXCEPT non-primary in PrimaryOnly.
    const auto r_ind_p = winome::resolve_monitor_overview_role(Mode::Independent, true);
    const auto r_ind_s = winome::resolve_monitor_overview_role(Mode::Independent, false);
    CHECK(r_ind_p.show_search && r_ind_p.allow_app_grid && r_ind_p.show_dash && r_ind_p.multi_workspace);
    CHECK(r_ind_s.show_search && r_ind_s.allow_app_grid && r_ind_s.show_dash && r_ind_s.multi_workspace);

    const auto r_span_p = winome::resolve_monitor_overview_role(Mode::Span, true);
    const auto r_span_s = winome::resolve_monitor_overview_role(Mode::Span, false);
    CHECK(r_span_p.show_search && r_span_p.allow_app_grid && r_span_p.show_dash && r_span_p.multi_workspace);
    CHECK(r_span_s.show_search && r_span_s.allow_app_grid && r_span_s.show_dash && r_span_s.multi_workspace);

    const auto r_po_p = winome::resolve_monitor_overview_role(Mode::PrimaryOnly, true);
    const auto r_po_s = winome::resolve_monitor_overview_role(Mode::PrimaryOnly, false);
    CHECK(r_po_p.show_search && r_po_p.allow_app_grid && r_po_p.show_dash && r_po_p.multi_workspace);
    CHECK(r_po_s.show_search && r_po_s.allow_app_grid && !r_po_s.show_dash && !r_po_s.multi_workspace);

    using UAct = winome::UnifiedOverviewAction;
    // Unlinked simultaneous: each monitor toggles independently without closing others.
    CHECK(winome::decide_unified_overview_action(false, false, false, false) == UAct::OpenMonitor);
    CHECK(winome::decide_unified_overview_action(false, false, false, true) == UAct::OpenMonitor);
    CHECK(winome::decide_unified_overview_action(false, false, true, true) == UAct::None);
    CHECK(winome::decide_unified_overview_action(false, true, false, true) == UAct::OpenMonitor);
    CHECK(winome::decide_unified_overview_action(false, true, true, true) == UAct::CloseMonitor);
    // Linked: opens all monitors together and closes all together.
    CHECK(winome::decide_unified_overview_action(true, false, false, false) == UAct::OpenAllLinked);
    CHECK(winome::decide_unified_overview_action(true, false, true, true) == UAct::None);
    CHECK(winome::decide_unified_overview_action(true, true, false, false) == UAct::OpenAllLinked);
    CHECK(winome::decide_unified_overview_action(true, true, true, true) == UAct::CloseAll);
    CHECK(winome::decide_unified_overview_action(true, true, false, true) == UAct::CloseAll);

    // Windows OS primary display coordinate re-origin math:
    // Case 1: 2 monitors side-by-side (Mon1 at 0,0; Mon2 at +1920,0) -> promote Mon2.
    std::vector<winome::DisplayPositionSpec> two_right = {
        {L"\\\\.\\DISPLAY1", 0, 0, 1920, 1080, true},
        {L"\\\\.\\DISPLAY2", 1920, 0, 1920, 1080, false},
    };
    CHECK(winome::compute_os_primary_display_positions(&two_right, L"\\\\.\\DISPLAY2"));
    CHECK(two_right[0].device_name == L"\\\\.\\DISPLAY1" && two_right[0].x == -1920 && two_right[0].y == 0 && !two_right[0].is_primary);
    CHECK(two_right[1].device_name == L"\\\\.\\DISPLAY2" && two_right[1].x == 0 && two_right[1].y == 0 && two_right[1].is_primary);

    // Case 2: 2 monitors with left-negative secondary (-2560, 120) -> promote Mon2.
    std::vector<winome::DisplayPositionSpec> two_left = {
        {L"\\\\.\\DISPLAY1", 0, 0, 1920, 1080, true},
        {L"\\\\.\\DISPLAY2", -2560, 120, 2560, 1440, false},
    };
    CHECK(winome::compute_os_primary_display_positions(&two_left, L"\\\\.\\DISPLAY2"));
    CHECK(two_left[0].x == 2560 && two_left[0].y == -120 && !two_left[0].is_primary);
    CHECK(two_left[1].x == 0 && two_left[1].y == 0 && two_left[1].is_primary);

    // Case 3: 3 monitors L-shaped -> promote DISPLAY3, exact relative offsets preserved.
    std::vector<winome::DisplayPositionSpec> three_l = {
        {L"\\\\.\\DISPLAY1", 0, 0, 1920, 1080, true},
        {L"\\\\.\\DISPLAY2", 1920, 0, 1920, 1080, false},
        {L"\\\\.\\DISPLAY3", 1920, -1080, 1920, 1080, false},
    };
    CHECK(winome::compute_os_primary_display_positions(&three_l, L"\\\\.\\DISPLAY3"));
    CHECK(three_l[0].x == -1920 && three_l[0].y == 1080 && !three_l[0].is_primary);
    CHECK(three_l[1].x == 0 && three_l[1].y == 1080 && !three_l[1].is_primary);
    CHECK(three_l[2].x == 0 && three_l[2].y == 0 && three_l[2].is_primary);

    // Unknown device returns false cleanly.
    CHECK(!winome::compute_os_primary_display_positions(&three_l, L"\\\\.\\DISPLAY99"));
    CHECK(!winome::compute_os_primary_display_positions(&three_l, L""));

    // Stale desktop echo guard: suppresses delayed pre-switch poll echoing
    // `from` within 350ms, but NEVER blocks genuine switches to another desktop
    // or switches after the grace window (fixing Span + linked overview desync).
    CHECK(winome::should_ignore_stale_desktop_echo(0, 0, 1, 150000));
    CHECK(winome::should_ignore_stale_desktop_echo(1, 1, 2, 349999));
    CHECK(!winome::should_ignore_stale_desktop_echo(2, 0, 1, 100000));
    CHECK(!winome::should_ignore_stale_desktop_echo(0, 0, 1, 350000));
    CHECK(!winome::should_ignore_stale_desktop_echo(0, 0, 1, 650000));
    CHECK(!winome::should_ignore_stale_desktop_echo(0, -1, -1, 50000));
    CHECK(!winome::should_ignore_stale_desktop_echo(1, 1, 1, 50000));

    // Snappy discrete wheel vs accumulated smooth touchpad workspace scroll:
    double accum = 0.0;
    // Discrete wheel notch responds immediately after 35ms (was 150ms).
    CHECK(winome::resolve_workspace_scroll_step(1.0, 40000, &accum) == 1);
    CHECK(winome::resolve_workspace_scroll_step(-1.0, 50000, &accum) == -1);
    // Microswitch bounce <35ms is suppressed.
    CHECK(winome::resolve_workspace_scroll_step(1.0, 20000, &accum) == 0);
    // Smooth touchpad accumulates fractional deltas and cools down for 90ms.
    accum = 0.0;
    CHECK(winome::resolve_workspace_scroll_step(0.4, 200000, &accum) == 0);
    CHECK(winome::resolve_workspace_scroll_step(0.4, 100000, &accum) == 0);
    CHECK(winome::resolve_workspace_scroll_step(0.3, 100000, &accum) == 1);
    // Inertia tail within 90ms after a smooth step is ignored.
    CHECK(winome::resolve_workspace_scroll_step(0.5, 40000, &accum) == 0);
    // Direction reversal resets stale accumulator cleanly.
    accum = 0.6;
    CHECK(winome::resolve_workspace_scroll_step(-0.6, 120000, &accum) == 0);
    CHECK(winome::resolve_workspace_scroll_step(-0.5, 120000, &accum) == -1);
    // Custom 150ms cooldown (used by top-panel Activities and App Grid paging).
    CHECK(winome::resolve_workspace_scroll_step(1.0, 100000, &accum, 150000, 150000) == 0);
    CHECK(winome::resolve_workspace_scroll_step(1.0, 160000, &accum, 150000, 150000) == 1);
  }

  // 5. Cross-monitor window drop geometry & IndependentWorkspaceModel transfer.
  {
    const RECT mon1_rc{0, 0, 1920, 1080};
    const RECT mon2_work{-1920, 32, 0, 1080};  // left-side monitor with negative X + panel
    const RECT src_win{200, 140, 1000, 740};   // 800x600 window on Mon1

    // 5a. Drop onto closed-overview monitor at exact cursor drop point (clamped inside workarea).
    const RECT at_pt = winome::ws::compute_cross_monitor_window_rect(
        src_win, mon1_rc, mon2_work, POINT{-1850, 40}, true);
    CHECK(at_pt.left >= mon2_work.left);
    CHECK(at_pt.top >= mon2_work.top);
    CHECK(at_pt.right <= mon2_work.right);
    CHECK(at_pt.bottom <= mon2_work.bottom);
    CHECK((at_pt.right - at_pt.left) == 800);
    CHECK((at_pt.bottom - at_pt.top) == 600);

    // 5b. Drop onto open-overview monitor (proportional mapping, oversized window shrinks to fit).
    const RECT huge_win{0, 0, 3000, 2000};
    const RECT small_work{1920, 32, 3200, 752};  // 1280x720 below panel
    const RECT mapped = winome::ws::compute_cross_monitor_window_rect(
        huge_win, mon1_rc, small_work, POINT{2500, 400}, false);
    CHECK(mapped.left >= small_work.left && mapped.right <= small_work.right);
    CHECK(mapped.top >= small_work.top && mapped.bottom <= small_work.bottom);
    CHECK((mapped.right - mapped.left) <= 1280);
    CHECK((mapped.bottom - mapped.top) <= 720);

    // 5c. IndependentWorkspaceModel cross-monitor move (Screen 1 ws B -> Screen 2 ws A).
    winome::ws::IndependentWorkspaceModel xm;
    constexpr uintptr_t kW1Base = 0x5100;
    constexpr uintptr_t kW1 = 0x5101;
    constexpr uintptr_t kW1Keep = 0x5102;
    constexpr uintptr_t kW2 = 0x5201;
    xm.reconcile({{kW1Base, kMon1, false},
                  {kW1, kMon1, false},
                  {kW1Keep, kMon1, false},
                  {kW2, kMon2, false}});
    // Keep kW1Base on Mon1 ws 0 (A), put kW1 + kW1Keep on Mon1 ws 1 (B, active).
    xm.move_window(kW1, kMon1, 1);
    xm.move_window(kW1Keep, kMon1, 1);
    xm.switch_monitor(kMon1, 1);
    CHECK(xm.state_for(kMon1).active == 1);
    CHECK(xm.state_for(kMon2).active == 0);
    // Drag kW1 from Mon1 ws 1 directly into Mon2 ws 0 (Mon2's active workspace):
    const auto xmoves = xm.move_window(kW1, kMon2, 0);
    CHECK(xm.window_workspace(kW1, kMon2) == 0);
    // Mon2 ws 0 is active, so kW1 must be on Live Stage (native desktop 0).
    CHECK(xmoves.size() == 1 && xmoves[0].hwnd == kW1 &&
          xmoves[0].native_desktop == 0);
    // Mon1 still has kW1Base on ws 0 and kW1Keep on ws 1, so Mon1 stays on active = 1.
    CHECK(xm.state_for(kMon1).active == 1);
    // Drag kW1 from Mon2 ws 0 into Mon1 ws 0 while Mon1 active is 1 -> parked (desktop 1).
    const auto xmoves2 = xm.move_window(kW1, kMon1, 0);
    CHECK(xm.window_workspace(kW1, kMon1) == 0);
    CHECK(xmoves2.size() == 1 && xmoves2[0].hwnd == kW1 &&
          xmoves2[0].native_desktop == 1);
    // Dragging the last remaining window kW1Keep out of Mon1 ws 1 -> Mon2 ws 0
    // prunes Mon1's extra trailing workspace (count 3 -> 2: ws 0 occupied + ws 1 empty).
    CHECK(xm.state_for(kMon1).count == 3);
    xm.move_window(kW1Keep, kMon2, 0);
    CHECK(xm.state_for(kMon1).count == 2);
  }
}

namespace {
constexpr const wchar_t* kTestGuardProp = L"WINOME_TestGuardOrigProc";
int g_test_guard_calls = 0;

LRESULT CALLBACK test_guarded_subclass_proc(HWND hwnd,
                                            UINT msg,
                                            WPARAM wParam,
                                            LPARAM lParam) {
  ++g_test_guard_calls;
  WNDPROC orig = reinterpret_cast<WNDPROC>(GetPropW(hwnd, kTestGuardProp));
  if (msg == WM_NCDESTROY) {
    RemovePropW(hwnd, kTestGuardProp);
    if (orig != nullptr) {
      if (GetWindowLongPtrW(hwnd, GWLP_WNDPROC) ==
          reinterpret_cast<LONG_PTR>(test_guarded_subclass_proc)) {
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
      }
      return CallWindowProcW(orig, hwnd, msg, wParam, lParam);
    }
  }
  return orig != nullptr ? CallWindowProcW(orig, hwnd, msg, wParam, lParam)
                         : DefWindowProcW(hwnd, msg, wParam, lParam);
}

void install_guarded_test_subclass(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd) ||
      GetPropW(hwnd, kTestGuardProp) != nullptr) {
    return;
  }
  WNDPROC cur = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd, GWLP_WNDPROC));
  if (cur != nullptr && cur != test_guarded_subclass_proc) {
    SetPropW(hwnd, kTestGuardProp, reinterpret_cast<HANDLE>(cur));
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                      reinterpret_cast<LONG_PTR>(test_guarded_subclass_proc));
  }
}
}  // namespace

void test_overlay_wndproc_chaining_no_recursion() {
  HWND hwnd = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"winome-test-overlay",
      WS_POPUP | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_THICKFRAME, 0, 0, 64, 64,
      nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  CHECK(hwnd != nullptr);
  if (hwnd == nullptr)
    return;

  // Apply harden_shell_overlay_hwnd + guarded secondary subclass twice (mirroring
  // on_realize + relayout): the second pass must be an idempotent no-op with zero cycle.
  winome::harden_shell_overlay_hwnd(hwnd);
  install_guarded_test_subclass(hwnd);
  winome::harden_shell_overlay_hwnd(hwnd);
  install_guarded_test_subclass(hwnd);

  g_test_guard_calls = 0;
  const LRESULT len = SendMessageW(hwnd, WM_GETTEXTLENGTH, 0, 0);
  CHECK(len >= 0);
  CHECK(g_test_guard_calls == 1);

  // SC_MINIMIZE must be swallowed cleanly without recursion.
  g_test_guard_calls = 0;
  const LRESULT min_res = SendMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
  CHECK(min_res == 0);
  CHECK(IsIconic(hwnd) == FALSE);
  CHECK(g_test_guard_calls == 1);

  CHECK(DestroyWindow(hwnd) != FALSE);
}

void test_popover_occupies_top_band() {
  // Active open popover always occupies the topmost band.
  CHECK(winome::popover_occupies_top_band(true, false, false));
  CHECK(winome::popover_occupies_top_band(true, false, true));
  CHECK(winome::popover_occupies_top_band(true, true, true));

  // Mid-fade popover still visible must stay above panel/overview so clicking
  // empty space in Overview does not let Overview bury the fading menu.
  CHECK(winome::popover_occupies_top_band(false, true, true));

  // Hidden fading or idle popovers do not occupy the top band.
  CHECK(!winome::popover_occupies_top_band(false, true, false));
  CHECK(!winome::popover_occupies_top_band(false, false, true));
  CHECK(!winome::popover_occupies_top_band(false, false, false));
}


static void test_shell_workarea_and_panel_inline() {
  // Quick Settings secondary-monitor workspace mode visibility & cycling.
  CHECK(!winome::ws::should_show_quick_settings_ws_mode_toggle(0));
  CHECK(!winome::ws::should_show_quick_settings_ws_mode_toggle(1));
  CHECK(winome::ws::should_show_quick_settings_ws_mode_toggle(2));
  CHECK(winome::ws::should_show_quick_settings_ws_mode_toggle(3));
  CHECK(winome::ws::next_multi_monitor_workspace_mode("independent") ==
        "primary_only");
  CHECK(winome::ws::next_multi_monitor_workspace_mode("primary_only") ==
        "span");
  CHECK(winome::ws::next_multi_monitor_workspace_mode("span") ==
        "independent");
  CHECK(winome::ws::next_multi_monitor_workspace_mode("") == "independent");
  CHECK(winome::ws::next_multi_monitor_workspace_mode("unknown") ==
        "independent");

  // Native taskbar ABM_SETSTATE guard (avoids Explorer's duplicate-AppBar popup)
  // and edge owner classification (distinguishes stale Explorer
  // Shell_SecondaryTrayWnd slots from third-party auto-hide AppBars).
  CHECK(winome::should_send_taskbar_autohide_state(true, false, false));
  CHECK(!winome::should_send_taskbar_autohide_state(false, false, false));
  CHECK(!winome::should_send_taskbar_autohide_state(true, true, false));
  CHECK(!winome::should_send_taskbar_autohide_state(true, false, true));
  CHECK(!winome::should_send_taskbar_autohide_state(true, false, false, false, false));
  CHECK(!winome::should_send_taskbar_autohide_state(true, false, false, true, true));

  CHECK(winome::classify_autohide_edge_owner(false, false, false) ==
        winome::AutoHideEdgeOwnerKind::None);
  CHECK(winome::classify_autohide_edge_owner(true, true, false) ==
        winome::AutoHideEdgeOwnerKind::PrimaryTaskbar);
  CHECK(winome::classify_autohide_edge_owner(true, false, true) ==
        winome::AutoHideEdgeOwnerKind::ExplorerSecondaryTaskbar);
  CHECK(winome::classify_autohide_edge_owner(true, false, false) ==
        winome::AutoHideEdgeOwnerKind::ThirdPartyAppBar);
  CHECK(winome::should_clear_stale_secondary_autohide_bar(
      false, winome::AutoHideEdgeOwnerKind::ExplorerSecondaryTaskbar));
  CHECK(!winome::should_clear_stale_secondary_autohide_bar(
      true, winome::AutoHideEdgeOwnerKind::ExplorerSecondaryTaskbar));
  CHECK(!winome::should_clear_stale_secondary_autohide_bar(
      false, winome::AutoHideEdgeOwnerKind::ThirdPartyAppBar));
  CHECK(!winome::should_clear_stale_secondary_autohide_bar(
      false, winome::AutoHideEdgeOwnerKind::PrimaryTaskbar));

  // Overlay style hardening preserves non-frame bits and clears min/max/thickframe.
  const LONG_PTR stripped = winome::strip_overlay_minimize_styles(
      static_cast<LONG_PTR>(WS_POPUP | WS_VISIBLE | WS_CLIPSIBLINGS |
                            WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_THICKFRAME));
  CHECK((stripped & WS_MINIMIZEBOX) == 0);
  CHECK((stripped & WS_MAXIMIZEBOX) == 0);
  CHECK((stripped & WS_THICKFRAME) == 0);
  CHECK((stripped & WS_POPUP) != 0);
  CHECK((stripped & WS_VISIBLE) != 0);
  CHECK((stripped & WS_CLIPSIBLINGS) != 0);

  // Launched app placement on secondary monitor centers & clamps to target work area.
  const RECT sec_work{-150, 1112, 2190, 2160};
  const RECT centered = winome::compute_launched_window_rect(
      RECT{100, 100, 900, 700}, sec_work);
  CHECK(centered.right - centered.left == 800);
  CHECK(centered.bottom - centered.top == 600);
  CHECK(centered.left == 620);
  CHECK(centered.top == 1336);
  const RECT clamped = winome::compute_launched_window_rect(
      RECT{0, 0, 3000, 2000}, sec_work);
  CHECK(clamped.left == -150);
  CHECK(clamped.top == 1112);
  CHECK(clamped.right == 2190);
  CHECK(clamped.bottom == 2160);
  const RECT def_sz = winome::compute_launched_window_rect(RECT{0, 0, 0, 0}, sec_work);
  CHECK(def_sz.right - def_sz.left == (2340 * 3) / 4);
  CHECK(def_sz.bottom - def_sz.top == (1048 * 3) / 4);
  // Test sanitize_gdk_gl_backing_windows detaches owner, drops topmost,
  // re-cloaks, and enforces click-through/non-activatable styles on GdkWin32GL.
  {
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc_owner{};
    wc_owner.cbSize = sizeof(wc_owner);
    wc_owner.lpfnWndProc = DefWindowProcW;
    wc_owner.hInstance = hinst;
    wc_owner.lpszClassName = L"WinomeSanitizeOwnerTest";
    const ATOM owner_atom = RegisterClassExW(&wc_owner);

    WNDCLASSEXW wc_gl{};
    wc_gl.cbSize = sizeof(wc_gl);
    wc_gl.lpfnWndProc = DefWindowProcW;
    wc_gl.hInstance = hinst;
    wc_gl.lpszClassName = L"GdkWin32GL";
    const ATOM gl_atom = RegisterClassExW(&wc_gl);

    HWND owner = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"WinomeSanitizeOwnerTest", L"Owner",
        WS_POPUP, 0, 0, 120, 120, nullptr, nullptr, hinst, nullptr);
    HWND gl = CreateWindowExW(
        0, L"GdkWin32GL", L"", WS_POPUP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
        0, 0, 120, 120, owner, nullptr, hinst, nullptr);
    CHECK(owner != nullptr);
    CHECK(gl != nullptr);
    if (owner != nullptr && gl != nullptr) {
      BOOL cloak_true = TRUE;
      BOOL cloak_false = FALSE;
      DwmSetWindowAttribute(gl, DWMWA_CLOAK, &cloak_true, sizeof(cloak_true));
      ShowWindow(gl, SW_SHOWNOACTIVATE);
      // Simulate Overview cloaking owner, showing, uncloaking owner, and
      // promoting owner to topmost (which uncloaks/promotes owned popup).
      DwmSetWindowAttribute(owner, DWMWA_CLOAK, &cloak_true, sizeof(cloak_true));
      ShowWindow(owner, SW_SHOWNOACTIVATE);
      DwmSetWindowAttribute(owner, DWMWA_CLOAK, &cloak_false, sizeof(cloak_false));
      SetWindowPos(owner, HWND_TOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

      winome::sanitize_gdk_gl_backing_windows();

      CHECK(GetWindowLongPtrW(gl, GWLP_HWNDPARENT) == 0);
      const LONG_PTR ex = GetWindowLongPtrW(gl, GWL_EXSTYLE);
      CHECK((ex & WS_EX_TOPMOST) == 0);
      CHECK((ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) ==
            (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT));
      DWORD cloaked_after = 0;
      DwmGetWindowAttribute(gl, DWMWA_CLOAKED, &cloaked_after,
                            sizeof(cloaked_after));
      CHECK(cloaked_after != 0);

      // Subsequent owner cloak->uncloak must no longer touch detached GL HWND.
      DwmSetWindowAttribute(owner, DWMWA_CLOAK, &cloak_true, sizeof(cloak_true));
      DwmSetWindowAttribute(owner, DWMWA_CLOAK, &cloak_false, sizeof(cloak_false));
      DWORD cloaked_persist = 0;
      DwmGetWindowAttribute(gl, DWMWA_CLOAKED, &cloaked_persist,
                            sizeof(cloaked_persist));
      CHECK(cloaked_persist != 0);
    }
    if (gl != nullptr)
      DestroyWindow(gl);
    if (owner != nullptr)
      DestroyWindow(owner);
    if (gl_atom != 0)
      UnregisterClassW(L"GdkWin32GL", hinst);
    if (owner_atom != 0)
      UnregisterClassW(L"WinomeSanitizeOwnerTest", hinst);
  }

  // Test compute_panel_band_clamp blocks GDK panel position/height drifts
  // such as (0,52 1920x32) and (0,0 1920x41) while allowing valid placements.
  {
    const RECT primary_mon{0, 0, 1920, 1080};
    RECT want{};
    CHECK(!winome::compute_panel_band_clamp(
        RECT{0, 0, 1920, 32}, primary_mon, 32, true, false, &want));
    CHECK(winome::compute_panel_band_clamp(
        RECT{0, 52, 1920, 84}, primary_mon, 32, true, false, &want));
    CHECK(want.left == 0 && want.top == 0 && want.right == 1920 && want.bottom == 32);
    CHECK(winome::compute_panel_band_clamp(
        RECT{0, 0, 1920, 41}, primary_mon, 32, true, false, &want));
    CHECK(want.left == 0 && want.top == 0 && want.right == 1920 && want.bottom == 32);
    CHECK(winome::compute_panel_band_clamp(
        RECT{0, 0, 0, 0}, primary_mon, 32, false, false, &want));
    CHECK(want.left == 0 && want.top == 0 && want.right == 1920 && want.bottom == 32);
    // Secondary monitor top-bar move permitted when caller verified it matches.
    CHECK(!winome::compute_panel_band_clamp(
        RECT{1920, 0, 3840, 32}, primary_mon, 32, true, true, &want));

    // Pure Z-order SetWindowPos (SWP_NOMOVE | SWP_NOSIZE) must resolve to the
    // existing panel rect and avoid spurious move/resize clamps when un-drifted.
    RECT eff{};
    CHECK(winome::resolve_panel_windowpos_rect(
        RECT{0, 0, 1920, 32}, true, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE, &eff));
    CHECK(eff.left == 0 && eff.top == 0 && eff.right == 1920 && eff.bottom == 32);
    CHECK(!winome::compute_panel_band_clamp(
        eff, primary_mon, 32, true, false, &want));

    // Real drift on SWP_NOMOVE | SWP_NOSIZE still triggers clamp repair.
    CHECK(winome::resolve_panel_windowpos_rect(
        RECT{0, 52, 1920, 84}, true, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE, &eff));
    CHECK(eff.left == 0 && eff.top == 52 && eff.right == 1920 && eff.bottom == 84);
    CHECK(winome::compute_panel_band_clamp(
        eff, primary_mon, 32, true, false, &want));
    CHECK(want.left == 0 && want.top == 0 && want.right == 1920 && want.bottom == 32);

    // SWP_NOMOVE with a bad size clamps to 32px.
    CHECK(winome::resolve_panel_windowpos_rect(
        RECT{0, 0, 1920, 32}, true, 0, 0, 1920, 41, SWP_NOMOVE, &eff));
    CHECK(eff.left == 0 && eff.top == 0 && eff.right == 1920 && eff.bottom == 41);
    CHECK(winome::compute_panel_band_clamp(
        eff, primary_mon, 32, true, false, &want));
    CHECK(want.left == 0 && want.top == 0 && want.right == 1920 && want.bottom == 32);

    // Missing current rect fails cleanly.
    CHECK(!winome::resolve_panel_windowpos_rect(
        RECT{}, false, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE, &eff));

    // System Z-order overlay class filter skips OS higher-band chrome, not apps.
    CHECK(winome::is_system_zorder_overlay_class(L"Shell_TrayWnd"));
    CHECK(winome::is_system_zorder_overlay_class(L"IME"));
    CHECK(winome::is_system_zorder_overlay_class(L"MSCTFIME UI"));
    CHECK(winome::is_system_zorder_overlay_class(L"tooltips_class32"));
    CHECK(winome::is_system_zorder_overlay_class(L"Windows.UI.Core.CoreWindow"));
    CHECK(winome::is_system_zorder_overlay_class(L"XamlExplorerHostIslandWindow"));
    CHECK(!winome::is_system_zorder_overlay_class(L"Chrome_WidgetWin_1"));
    CHECK(!winome::is_system_zorder_overlay_class(L"CabinetWClass"));
    CHECK(!winome::is_system_zorder_overlay_class(nullptr));
    CHECK(!winome::is_system_zorder_overlay_class(L""));
  }

  // Test merge_gdk_debug_dcomp (GTK >= 4.24 DirectComposition opt-in) &
  // merge_gsk_debug_full_redraw (GTK 4.22.4 / 4.24+ DComp Present1 workaround)
  {
    CHECK(winome::merge_gdk_debug_dcomp(nullptr, nullptr) == "dcomp");
    CHECK(winome::merge_gdk_debug_dcomp("", nullptr) == "dcomp");
    CHECK(winome::merge_gdk_debug_dcomp("events", nullptr) == "events,dcomp");
    CHECK(winome::merge_gdk_debug_dcomp("dcomp", nullptr) == "dcomp");
    CHECK(winome::merge_gdk_debug_dcomp("events:dcomp", nullptr) == "events:dcomp");
    CHECK(winome::merge_gdk_debug_dcomp("all", nullptr) == "all");
    CHECK(winome::merge_gdk_debug_dcomp("no-dcomp", nullptr) == "no-dcomp");
    CHECK(winome::merge_gdk_debug_dcomp(nullptr, "0") == "");
    CHECK(winome::merge_gdk_debug_dcomp("events", "false") == "events");

    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "cairo", "1") ==
          "full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw("", "cairo", "1") ==
          "full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw("profile", "cairo", "1") ==
          "profile,full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw("full-redraw", "cairo", "1") ==
          "full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw(
              "profile,full-redraw", "cairo", "1") == "profile,full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw("all", "cairo", "1") == "all");
    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "gl", "1") == "");
    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "cairo", "0") == "");
    CHECK(winome::merge_gsk_debug_full_redraw("profile", "cairo", "false") ==
          "profile");
    // GTK >= 4.24 signals DComp via GDK_DEBUG=dcomp (even without legacy flag).
    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "cairo", nullptr,
                                              "dcomp") == "full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "cairo", "0", "dcomp") ==
          "full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw("profile", "cairo", nullptr,
                                              "events:dcomp") ==
          "profile,full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "cairo", nullptr,
                                              "all") == "full-redraw");
    CHECK(winome::merge_gsk_debug_full_redraw(nullptr, "cairo", nullptr,
                                              "no-dcomp") == "");
    CHECK(winome::merge_gsk_debug_full_redraw("profile", "cairo", nullptr,
                                              "events") == "profile");
  }

  // Test Wi-Fi non-blocking AP snapshot cache (empty, populated copy, clear)
  {
    winome_wifi_set_cached_networks_for_test(nullptr, 0);
    WinomeWifiNetwork* out = nullptr;
    guint out_count = 99;
    CHECK(!winome_wifi_get_cached_networks(&out, &out_count));
    CHECK(out == nullptr && out_count == 0);

    WinomeWifiNetwork seed[2]{};
    std::snprintf(seed[0].ssid, sizeof(seed[0].ssid), "HomeNet");
    seed[0].signal_quality = 88;
    seed[0].connected = TRUE;
    seed[0].secured = TRUE;
    seed[0].connectable = TRUE;
    std::snprintf(seed[1].ssid, sizeof(seed[1].ssid), "CafeGuest");
    seed[1].signal_quality = 54;
    seed[1].connected = FALSE;
    seed[1].secured = FALSE;
    seed[1].connectable = TRUE;

    winome_wifi_set_cached_networks_for_test(seed, 2);
    CHECK(winome_wifi_get_cached_networks(&out, &out_count));
    CHECK(out != nullptr && out_count == 2);
    CHECK(std::strcmp(out[0].ssid, "HomeNet") == 0 && out[0].signal_quality == 88);
    CHECK(std::strcmp(out[1].ssid, "CafeGuest") == 0 && out[1].signal_quality == 54);
    winome_wifi_free_networks(out);
    out = nullptr;

    winome_wifi_set_cached_networks_for_test(nullptr, 0);
    CHECK(!winome_wifi_get_cached_networks(&out, &out_count));
    CHECK(out == nullptr && out_count == 0);
  }

  // Background Apps + Tray App merge, dedupe, and localization helpers.
  {
    std::string detail;
    CHECK(winome::compact_tray_title_and_detail("Clash Verge - Tun On\nProxy", "clash-verge", &detail) == "Clash Verge");
    CHECK(detail == "Tun On Proxy");
    CHECK(winome::compact_tray_title_and_detail("Steam", "steam", &detail) == "Steam");
    CHECK(detail.empty());

    CHECK(winome::format_background_app_subtitle(
              winome::BackgroundAppKind::TrayApp, "Ready", true) ==
          "\xE6\x89\x98\xE7\x9B\x98\xE5\xBA\x94\xE7\x94\xA8 \xC2\xB7 Ready");
    CHECK(winome::format_background_app_subtitle(
              winome::BackgroundAppKind::BackgroundApp, "", true) ==
          "\xE5\x90\x8E\xE5\x8F\xB0\xE5\xBA\x94\xE7\x94\xA8");
    CHECK(winome::format_background_apps_toggle_title(3, false) ==
          "3 Background Apps");
    CHECK(winome::format_background_apps_toggle_title(1, false) ==
          "1 Background App");
    CHECK(winome::format_background_apps_header_subtitle(2, 1, false) ==
          "2 tray \xC2\xB7 1 background");

    CHECK(winome::is_ignored_background_exe("explorer.exe"));
    CHECK(winome::is_ignored_background_exe("winome.exe"));
    CHECK(winome::is_ignored_background_exe("msedgewebview2.exe"));
    CHECK(!winome::is_ignored_background_exe("spotify.exe"));

    std::vector<winome::TrayIconEntry> tray_items;
    winome::TrayIconEntry t1;
    t1.id = 101;
    t1.title = "Steam - Online";
    t1.app_hint = "steam";
    t1.target_hwnd = 0x1111;
    tray_items.push_back(t1);

    std::unordered_map<uint64_t, winome::TrayOwnerMeta> owners;
    owners[101] = winome::TrayOwnerMeta{2001, "steam.exe", ""};

    std::vector<winome::AppEntry> installed;
    winome::AppEntry steam;
    steam.id = "steam.exe";
    steam.name = "Steam";
    steam.name_lower = "steam";
    steam.target_lower = "steam.exe";
    installed.push_back(steam);

    winome::AppEntry spotify;
    spotify.id = "spotify.exe";
    spotify.name = "Spotify";
    spotify.name_lower = "spotify";
    spotify.target_lower = "spotify.exe";
    installed.push_back(spotify);

    winome::AppEntry code;
    code.id = "code.exe";
    code.name = "VS Code";
    code.name_lower = "vs code";
    code.target_lower = "code.exe";
    installed.push_back(code);

    std::vector<winome::RawProcessInfo> procs = {
        {1000, "winome.exe", 0, ""},       // self PID ignored
        {1001, "explorer.exe", 0, ""},     // ignored system shell
        {2001, "steam.exe", 0, ""},        // owned by tray -> deduped from BG apps
        {2002, "spotify.exe", 0, ""},      // background process 1
        {2003, "spotify.exe", 0, ""},      // background process 2 (multi-PID grouped)
        {2004, "code.exe", 0, ""},         // has visible window -> excluded
    };

    std::vector<winome::RunningWindow> windows;
    winome::RunningWindow code_win;
    code_win.canonical_id = "code.exe";
    code_win.exe_norm = "code.exe";
    code_win.exe_base_lower = "code.exe";
    windows.push_back(code_win);

    // include_tray=true: Steam as TrayApp, Spotify as single grouped BackgroundApp.
    const auto merged = winome::merge_background_and_tray_apps(
        tray_items, owners, installed, procs, windows, true, 1000);
    CHECK(merged.size() == 2);
    CHECK(merged[0].kind == winome::BackgroundAppKind::TrayApp);
    CHECK(merged[0].title == "Steam");
    CHECK(merged[0].detail == "Online");
    CHECK(merged[0].app_id == "steam.exe");
    CHECK(merged[1].kind == winome::BackgroundAppKind::BackgroundApp);
    CHECK(merged[1].title == "Spotify");
    CHECK(merged[1].pids.size() == 2);

    // include_tray=false: Tray items hidden from QS, Steam still not duplicated as BG.
    const auto bg_only = winome::merge_background_and_tray_apps(
        tray_items, owners, installed, procs, windows, false, 1000);
    CHECK(bg_only.size() == 1);
    CHECK(bg_only[0].kind == winome::BackgroundAppKind::BackgroundApp);
    CHECK(bg_only[0].title == "Spotify");
  }

  // Test fullscreen-panel Overview open/uncloak synchronization helpers.
  {
    CHECK(!winome::overview_view_requires_panel_visible(false, false));
    CHECK(winome::overview_view_requires_panel_visible(false, true));
    CHECK(winome::overview_view_requires_panel_visible(true, false));
    CHECK(winome::overview_view_requires_panel_visible(true, true));

    // Uncloak not armed: never complete regardless of paint/timer flags.
    CHECK(!winome::should_complete_overview_uncloak(false, false, false, false));
    CHECK(!winome::should_complete_overview_uncloak(false, true, false, false));
    CHECK(!winome::should_complete_overview_uncloak(false, true, false, true));

    // Armed: wait until BOTH Overview painted and panel finished unhide paint.
    CHECK(!winome::should_complete_overview_uncloak(true, false, false, false));
    CHECK(!winome::should_complete_overview_uncloak(true, true, true, false));
    CHECK(!winome::should_complete_overview_uncloak(true, false, true, false));
    CHECK(winome::should_complete_overview_uncloak(true, true, false, false));

    // Fallback timer overrides incomplete paints when armed.
    CHECK(winome::should_complete_overview_uncloak(true, false, true, true));
    CHECK(winome::should_complete_overview_uncloak(true, true, true, true));
  }

  // Test Show Desktop (Win+D / Win+M) class classification & immediate unhide gate.
  {
    CHECK(winome::is_desktop_or_taskbar_focus_class(L"Progman"));
    CHECK(winome::is_desktop_or_taskbar_focus_class(L"WorkerW"));
    CHECK(winome::is_desktop_or_taskbar_focus_class(L"SHELLDLL_DefView"));
    CHECK(winome::is_desktop_or_taskbar_focus_class(L"SysListView32"));
    CHECK(winome::is_desktop_or_taskbar_focus_class(L"Shell_TrayWnd"));
    CHECK(winome::is_desktop_or_taskbar_focus_class(L"Shell_SecondaryTrayWnd"));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(L"IME"));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(L"MSCTFIME UI"));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(L"tooltips_class32"));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(L"ForegroundStaging"));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(L"Chrome_WidgetWin_1"));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(nullptr));
    CHECK(!winome::is_desktop_or_taskbar_focus_class(L""));

    winome::FullscreenHysteresisTracker sd_tracker;
    HMONITOR sd_mon = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x9ABC));
    winome::FullscreenEvalInput sd_in{};
    sd_in.now_ms = 1000;
    sd_in.currently_hidden = true;
    sd_in.tracked_fs_mon = sd_mon;
    sd_in.fg_is_transient_or_null = true;
    sd_in.tracked_fs_still_covering = true;
    sd_in.immediate_unhide = true;
    auto sd_res = sd_tracker.step(sd_in);
    CHECK(sd_res.effective_fullscreen_mon == nullptr);
    CHECK(sd_res.cancel_unhide_timer);
    CHECK(!sd_res.schedule_unhide_timer);

    // Locked session and active raw fullscreen still keep the panel hidden.
    sd_in.session_locked = true;
    CHECK(sd_tracker.step(sd_in).hide_all_locked);
    sd_in.session_locked = false;
    sd_in.raw_fullscreen_mon = sd_mon;
    CHECK(sd_tracker.step(sd_in).effective_fullscreen_mon == sd_mon);
  }

  // Test WorkareaAssertGuard stability window across quick 220ms trailing checks
  // and full exponential backoff escalation (1s -> 2s -> 4s -> 8s).
  {
    const RECT want{0, 32, 1920, 1080};
    const RECT reset{0, 0, 1920, 1080};
    winome::WorkareaAssertGuard storm;
    int64_t t = 10000;
    for (int k = 0; k < winome::WorkareaAssertGuard::kMaxBurstApplies; ++k) {
      CHECK(storm.evaluate(t, want, reset, true, false, false) ==
            winome::WorkareaAssertAction::Apply);
      t += 150;
    }
    // Exceeding kMaxBurstApplies enters kBackoffDurationMs backoff (consecutive_backoff_count = 1).
    const int64_t b0 = winome::WorkareaAssertGuard::kBackoffDurationMs;
    const int64_t b1 = std::min(b0 * 2, winome::WorkareaAssertGuard::kMaxBackoffDurationMs);
    const int64_t b2 = std::min(b0 * 4, winome::WorkareaAssertGuard::kMaxBackoffDurationMs);
    const int64_t b3 = std::min(b0 * 8, winome::WorkareaAssertGuard::kMaxBackoffDurationMs);
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::DeferBackoff);
    CHECK(storm.consecutive_backoff_count == 1);
    CHECK(storm.backoff_until_ms == t + b0);

    // Wake after first backoff -> probe Apply.
    t += b0 + 25;
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::Apply);

    // 220ms trailing check sees matching workarea before Explorer's ~480ms reset:
    // MUST NOT clear consecutive_backoff_count!
    CHECK(storm.evaluate(t + 220, want, want, true, false, false) ==
          winome::WorkareaAssertAction::SkipUnchanged);
    CHECK(storm.consecutive_backoff_count == 1);

    // Explorer overwrites at 486ms -> escalates to 2x, 4x, 8x (capped at kMaxBackoffDurationMs).
    t += 486;
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::DeferBackoff);
    CHECK(storm.consecutive_backoff_count == 2);
    CHECK(storm.backoff_until_ms == t + b1);

    t += b1 + 25;
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::Apply);
    t += 486;
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::DeferBackoff);
    CHECK(storm.consecutive_backoff_count == 3);
    CHECK(storm.backoff_until_ms == t + b2);

    t += b2 + 25;
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::Apply);
    t += 486;
    CHECK(storm.evaluate(t, want, reset, true, false, false) ==
          winome::WorkareaAssertAction::DeferBackoff);
    CHECK(storm.consecutive_backoff_count == 4);
    CHECK(storm.backoff_until_ms == t + b3);

    // Only once backoff expires AND workarea stays matching >= kStableResetMs
    // does escalation reset cleanly.
    t += b3 + winome::WorkareaAssertGuard::kStableResetMs;
    CHECK(storm.evaluate(t, want, want, true, false, false) ==
          winome::WorkareaAssertAction::SkipUnchanged);
    CHECK(storm.consecutive_backoff_count == 0);
  }

  // Test TaskbarRehideTracker rapid re-show detection & DWM cloak fallback.
  {
    winome::TaskbarRehideTracker rt;
    // Spaced re-shows (>10s apart) always apply normal SW_HIDE.
    CHECK(rt.on_visible_detected(1000) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(rt.on_visible_detected(12000) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(!rt.cloak_fallback);

    // 3 rapid re-shows within 10s return ApplyHide; 4th triggers CloakOnly.
    CHECK(rt.on_visible_detected(13500) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(rt.on_visible_detected(15000) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(!rt.cloak_fallback);
    CHECK(rt.on_visible_detected(16500) == winome::TaskbarRehideAction::CloakOnly);
    CHECK(rt.cloak_fallback);
    CHECK(rt.on_visible_detected(30000) == winome::TaskbarRehideAction::CloakOnly);

    // After kCloakFallbackExpiryMs (30s) without reset, tracker auto-recovers
    // back to ApplyHide so taskbar suppression is never permanently disabled.
    CHECK(rt.on_visible_detected(46600) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(!rt.cloak_fallback);

    // Same-burst child show events (<400ms apart, e.g. wallpaper/theme update
    // firing 10 Shell_TrayWnd + XAML child EVENT_OBJECT_SHOW notifications in
    // 50ms) are deduplicated and must NEVER trip CloakOnly.
    rt.reset();
    for (uint64_t t = 50000; t < 50100; t += 10) {
      CHECK(rt.on_visible_detected(t) == winome::TaskbarRehideAction::ApplyHide);
      CHECK(!rt.cloak_fallback);
    }

    rt.reset();
    CHECK(!rt.cloak_fallback);
    CHECK(rt.on_visible_detected(31000) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(rt.in_workarea_settle_cooldown(31100));
    CHECK(!rt.in_workarea_settle_cooldown(31400));

    // Uncloak during CloakOnly keeps CloakOnly and enters autohide cooldown.
    CHECK(rt.on_visible_detected(32000) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(rt.on_visible_detected(33000) == winome::TaskbarRehideAction::ApplyHide);
    CHECK(rt.on_visible_detected(34000) == winome::TaskbarRehideAction::CloakOnly);
    CHECK(!rt.should_assert_autohide(34500));
    CHECK(rt.on_uncloaked_detected(36000) == winome::TaskbarRehideAction::CloakOnly);
    CHECK(rt.in_workarea_settle_cooldown(36150));
    CHECK(!rt.should_assert_autohide(36150));
    CHECK(rt.should_assert_autohide(41000));
  }

  // Test compute_desired_workarea_rect edge preservation during Explorer contention.
  {
    const RECT full_mon{0, 0, 1920, 1080};
    const RECT explorer_wa{0, 0, 1920, 1032};
    const RECT full_claim =
        winome::compute_desired_workarea_rect(full_mon, explorer_wa, 32, false);
    CHECK(full_claim.left == 0 && full_claim.top == 32 &&
          full_claim.right == 1920 && full_claim.bottom == 1080);

    const RECT preserved =
        winome::compute_desired_workarea_rect(full_mon, explorer_wa, 32, true);
    CHECK(preserved.left == 0 && preserved.top == 32 &&
          preserved.right == 1920 && preserved.bottom == 1032);
  }

  // Test non-blocking DDC/CI probe cadence & injected IME window class filtering.
  {
    constexpr int64_t kSec = 1000LL * 1000;
    // In-flight probe always suppresses overlapping worker probes.
    CHECK(!winome::dxva2_cache_needs_probe(false, false, false, 0, true));
    CHECK(!winome::dxva2_cache_needs_probe(true, true, true, 60 * kSec, true));
    // Unprobed or monitor change triggers probe immediately.
    CHECK(winome::dxva2_cache_needs_probe(false, false, true, 0, false));
    CHECK(winome::dxva2_cache_needs_probe(true, false, false, 10 * kSec, false));
    // Unsupported desktop monitors wait 300s before re-probing.
    CHECK(!winome::dxva2_cache_needs_probe(true, false, true, 60 * kSec, false));
    CHECK(!winome::dxva2_cache_needs_probe(true, false, true, 299 * kSec, false));
    CHECK(winome::dxva2_cache_needs_probe(true, false, true, 300 * kSec, false));
    // Supported DDC/CI monitors refresh asynchronously every 5s.
    CHECK(!winome::dxva2_cache_needs_probe(true, true, true, 4 * kSec, false));
    CHECK(winome::dxva2_cache_needs_probe(true, true, true, 5 * kSec, false));

    // Only WINOME's own GTK/control classes count as WINOME shell windows.
    CHECK(winome::is_winome_shell_window_class(L"gdkSurfaceToplevel"));
    CHECK(winome::is_winome_shell_window_class(L"gdkSurfacePopup"));
    CHECK(winome::is_winome_shell_window_class(L"WINOME_ControlWindow"));
    CHECK(!winome::is_winome_shell_window_class(L"SoPY_Status"));
    CHECK(!winome::is_winome_shell_window_class(L"IME"));
    CHECK(!winome::is_winome_shell_window_class(L"MSCTFIME UI"));
    CHECK(!winome::is_winome_shell_window_class(L"tooltips_class32"));
    CHECK(!winome::is_winome_shell_window_class(L"OleMainThreadWndClass"));
    CHECK(!winome::is_winome_shell_window_class(L"Chrome_WidgetWin_1"));
    CHECK(!winome::is_winome_shell_window_class(nullptr));
    CHECK(!winome::is_winome_shell_window_class(L""));
    CHECK(winome::is_system_zorder_overlay_class(L"SoPY_Status"));
  }

}

static void test_media_osd_and_flyouts_inline() {
  // --- Media OSD (gnome-shell osdWindow.js / barLevel.js), Win11 flyout
  //     restore classification, and WMI hardware brightness backend ---
  {
    // 1. GNOME Shell volume icon thresholds & mute semantics.
    CHECK(std::strcmp(winome::osd_volume_icon_name(0.0, false),
                      "audio-volume-muted-symbolic") == 0);
    CHECK(std::strcmp(winome::osd_volume_icon_name(0.6, true),
                      "audio-volume-muted-symbolic") == 0);
    CHECK(std::strcmp(winome::osd_volume_icon_name(0.15, false),
                      "audio-volume-low-symbolic") == 0);
    CHECK(std::strcmp(winome::osd_volume_icon_name(0.50, false),
                      "audio-volume-medium-symbolic") == 0);
    CHECK(std::strcmp(winome::osd_volume_icon_name(0.90, false),
                      "audio-volume-high-symbolic") == 0);
    CHECK(std::strcmp(winome::osd_volume_icon_name(1.25, false),
                      "audio-volume-overamplified-symbolic") == 0);

    CHECK(std::fabs(winome::osd_effective_volume_level(0.75, true) - 0.0) < 1e-6);
    CHECK(std::fabs(winome::osd_effective_volume_level(0.75, false) - 0.75) < 1e-6);
    CHECK(std::fabs(winome::osd_effective_volume_level(1.5, false, 1.0) - 1.0) < 1e-6);

    // 2. BarLevel active fill geometry (radius = height/2 = 3px on 160x6px bar).
    CHECK(std::fabs(winome::osd_bar_fill_end_x(160.0, 6.0, 0.0) - 0.0) < 1e-6);
    CHECK(std::fabs(winome::osd_bar_fill_end_x(160.0, 6.0, 0.5) - 80.0) < 1e-6);
    CHECK(std::fabs(winome::osd_bar_fill_end_x(160.0, 6.0, 1.0) - 157.0) < 1e-6);

    // 3. Quick Settings local-write OSD suppression window.
    CHECK(!winome::osd_should_suppress_local_write(1000000, 0));
    CHECK(winome::osd_should_suppress_local_write(1200000, 1000000));
    CHECK(!winome::osd_should_suppress_local_write(1700000, 1000000));

    // 4. Win11 XAML Islands child window classification & hardware OSD rect.
    CHECK(winome::is_xaml_island_child_class(
        L"Windows.UI.Composition.DesktopWindowContentBridge"));
    CHECK(winome::is_xaml_island_child_class(
        L"windows.ui.input.inputsite.windowclass"));
    CHECK(!winome::is_xaml_island_child_class(L"XamlExplorerHostIslandWindow"));
    CHECK(!winome::is_xaml_island_child_class(nullptr));

    const RECT mon_1080 = {0, 0, 1920, 1080};
    const RECT osd_pill = {840, 930, 1080, 1000};
    const RECT quick_settings_corner = {1520, 560, 1900, 1040};
    const RECT fullscreen_tv = {0, 0, 1920, 1080};
    CHECK(winome::is_hardware_osd_flyout_rect(osd_pill, mon_1080));
    CHECK(!winome::is_hardware_osd_flyout_rect(quick_settings_corner, mon_1080));
    CHECK(!winome::is_hardware_osd_flyout_rect(fullscreen_tv, mon_1080));
    const RECT parked_osd = {-32000, -32000, -31760, -31930};
    const RECT left_monitor_osd = {-1080, 930, -840, 1000};
    CHECK(winome::is_offscreen_parked_rect(parked_osd));
    CHECK(!winome::is_offscreen_parked_rect(osd_pill));
    CHECK(!winome::is_offscreen_parked_rect(left_monitor_osd));

    // Group dismissal removes all items in one generation increment and does
    // not touch other notification groups.
    winome::notify_shell("GroupA-1", "Body 1", "TestGroupA");
    winome::notify_shell("GroupA-2", "Body 2", "TestGroupA");
    winome::notify_shell("GroupB-1", "Body 3", "TestGroupB");
    const uint64_t gen_before = winome::notifications_generation();
    std::string gkey_owned = "TestGroupA";
    winome::notifications_dismiss_group(gkey_owned);
    CHECK(winome::notifications_generation() == gen_before + 1);
    const auto remaining = winome::notifications_get_all();
    bool saw_a = false;
    bool saw_b = false;
    for (const auto& n : remaining) {
      if (n.app_name == "TestGroupA") saw_a = true;
      if (n.app_name == "TestGroupB") saw_b = true;
    }
    CHECK(!saw_a);
    CHECK(saw_b);
    winome::notifications_dismiss_group("TestGroupB");

    // Rapid workspace move hotkey coalescing.
    CHECK(winome::coalesce_workspace_move_target(0, 4, +3) == 3);
    CHECK(winome::coalesce_workspace_move_target(0, 4, +10) == 3);
    CHECK(winome::coalesce_workspace_move_target(2, 4, -5) == 0);
    CHECK(winome::coalesce_workspace_move_target(1, 4, 0) == 1);
    CHECK(winome::coalesce_workspace_move_target(-1, 4, +1) == -1);
    CHECK(winome::coalesce_workspace_move_target(0, 0, +1) == -1);

    // First workspace switch after startup / after closing Overview must show.
    {
      int tracked = -1;
      // Initial startup snapshot seeds tracked index without showing OSD.
      CHECK(!winome::osd_evaluate_workspace_transition(&tracked, 2, 0, false));
      CHECK(tracked == 0);
      // Very first switch outside Overview shows immediately.
      CHECK(winome::osd_evaluate_workspace_transition(&tracked, 2, 1, false));
      CHECK(tracked == 1);
      // Switch inside Overview suppresses OSD while keeping tracked index synced.
      CHECK(!winome::osd_evaluate_workspace_transition(&tracked, 2, 0, true));
      CHECK(tracked == 0);
      // Very first switch after closing Overview shows immediately (not swallowed).
      CHECK(winome::osd_evaluate_workspace_transition(&tracked, 2, 1, false));
      CHECK(tracked == 1);
      // Redundant duplicate notification for same workspace does not re-show.
      CHECK(!winome::osd_evaluate_workspace_transition(&tracked, 2, 1, false));
    }

    // 5. Brightness read (LCD / WMI / DXVA2) & clean watcher teardown.
    double cur_b = -1.0;
    const bool got_b = winome::get_brightness(&cur_b);
    if (got_b) {
      CHECK(cur_b >= 0.0 && cur_b <= 1.0);
      double nb_b = -1.0;
      CHECK(winome::get_brightness_nonblocking(&nb_b));
      CHECK(nb_b >= 0.0 && nb_b <= 1.0);
    }
    winome::stop_brightness_worker();

    // 6. DWM thumbnail border crop & viewport clipping (exact window rect match).
    {
      // Maximized Win11 window: 8px invisible frame on all 4 sides.
      RECT src{};
      CHECK(winome::compute_dwm_thumbnail_source_rect(
          RECT{-8, 24, 1928, 1088}, RECT{0, 32, 1920, 1080}, SIZE{1936, 1064}, &src));
      CHECK(src.left == 8 && src.top == 8 && src.right == 1928 && src.bottom == 1056);

      // Restored Win11 window: 7px invisible resize border on L/R/B only.
      CHECK(winome::compute_dwm_thumbnail_source_rect(
          RECT{93, 100, 1407, 907}, RECT{100, 100, 1400, 900}, SIZE{1314, 807}, &src));
      CHECK(src.left == 7 && src.top == 0 && src.right == 1307 && src.bottom == 800);

      // Borderless fullscreen: zero border margins -> full source rect.
      CHECK(winome::compute_dwm_thumbnail_source_rect(
          RECT{0, 0, 1920, 1080}, RECT{0, 0, 1920, 1080}, SIZE{1920, 1080}, &src));
      CHECK(src.left == 0 && src.top == 0 && src.right == 1920 && src.bottom == 1080);

      // Win11 case where DwmQueryThumbnailSourceSize reports ext_w x ext_h
      // while DWM_TNP_RECTSOURCE is still anchored at GetWindowRect (0, 0):
      // must map ext_rect relative to win_rect so left shadow is skipped and
      // right rounded corner is preserved (not shifted right & clipped!).
      CHECK(winome::compute_dwm_thumbnail_source_rect(
          RECT{-8, 24, 1928, 1088}, RECT{0, 32, 1920, 1080}, SIZE{1920, 1048}, &src));
      CHECK(src.left == 8 && src.top == 8 && src.right == 1928 && src.bottom == 1056);

      CHECK(winome::compute_dwm_thumbnail_source_rect(
          RECT{196, 182, 1649, 1039}, RECT{203, 182, 1642, 1032}, SIZE{1439, 850}, &src));
      CHECK(src.left == 7 && src.top == 0 && src.right == 1446 && src.bottom == 850);

      // Fullscreen window extending behind 32px top panel (dest.top = -32):
      // viewport clip keeps 1:1 scale without negative rcDestination.
      RECT cdest{}, csrc{};
      CHECK(winome::clip_dwm_thumbnail_to_viewport(
          RECT{0, -32, 1920, 1048}, RECT{0, 0, 1920, 1080}, 1920, 1048, &cdest, &csrc));
      CHECK(cdest.left == 0 && cdest.top == 0 && cdest.right == 1920 && cdest.bottom == 1048);
      CHECK(csrc.left == 0 && csrc.top == 32 && csrc.right == 1920 && csrc.bottom == 1080);

      // Completely off-screen workspace slot clips out cleanly.
      CHECK(!winome::clip_dwm_thumbnail_to_viewport(
          RECT{-1920, 0, -100, 1048}, RECT{0, 0, 1820, 1048}, 1920, 1048, &cdest, &csrc));

      // Drag resilience: rebuilds defer whenever a slot press/drag is active,
      // and mouse drags whose GTK gesture is cancelled while primary button is
      // still physically held continue via VBlank cursor polling.
      CHECK(!winome::should_defer_overview_rebuild_for_drag(false, -1));
      CHECK(winome::should_defer_overview_rebuild_for_drag(false, 0));
      CHECK(winome::should_defer_overview_rebuild_for_drag(true, 2));
      CHECK(winome::should_continue_drag_via_button_poll(true, true, true, false));
      CHECK(!winome::should_continue_drag_via_button_poll(false, true, true, false));
      CHECK(!winome::should_continue_drag_via_button_poll(true, false, true, false));
      CHECK(!winome::should_continue_drag_via_button_poll(true, true, false, false));
      CHECK(!winome::should_continue_drag_via_button_poll(true, true, true, true));
    }

    // 7. Per-monitor Z-order fullscreen resolution (unfocused / pre-existing
    //    fullscreen) & pre-existing maximized window workarea refit helpers.
    {
      const HMONITOR mon_a = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1001));
      const HMONITOR mon_b = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x2002));

      // Empty / null inputs never report fullscreen.
      CHECK(!winome::resolve_monitor_fullscreen_from_zorder(mon_a, nullptr, 0));
      CHECK(!winome::resolve_monitor_fullscreen_from_zorder(nullptr, nullptr, 0));

      // Unfocused fullscreen window on mon_a while normal focused window sits
      // at the top of Z-order on mon_b: mon_a must hide, mon_b must stay visible.
      const winome::ZOrderFullscreenCandidate dual_items[] = {
          {mon_b, false, false},  // focused normal window on mon_b
          {mon_a, false, true},   // unfocused fullscreen window on mon_a
          {mon_b, false, true},   // buried fullscreen window beneath normal on mon_b
      };
      CHECK(winome::resolve_monitor_fullscreen_index_from_zorder(
                mon_a, dual_items, 3) == 1);
      CHECK(winome::resolve_monitor_fullscreen_from_zorder(mon_a, dual_items, 3));
      CHECK(!winome::resolve_monitor_fullscreen_from_zorder(mon_b, dual_items, 3));

      // Normal window above fullscreen window on the same monitor unblocks panel.
      const winome::ZOrderFullscreenCandidate obstructed_items[] = {
          {mon_a, false, false},
          {mon_a, false, true},
      };
      CHECK(!winome::resolve_monitor_fullscreen_from_zorder(
          mon_a, obstructed_items, 2));

      // Raised desktop view (Win+D) above fullscreen window unblocks all monitors.
      const winome::ZOrderFullscreenCandidate desktop_raised_items[] = {
          {nullptr, true, false},
          {mon_a, false, true},
      };
      CHECK(!winome::resolve_monitor_fullscreen_from_zorder(
          mon_a, desktop_raised_items, 2));

      // Immediate hide on startup skips the 80ms hide debounce.
      winome::FullscreenHysteresisTracker h_imm(80);
      winome::FullscreenEvalInput in_imm{};
      in_imm.now_ms = 1000;
      in_imm.raw_fullscreen_mon = mon_a;
      in_imm.immediate_hide = true;
      const auto res_imm = h_imm.step(in_imm);
      CHECK(res_imm.effective_fullscreen_mon == mon_a);
      CHECK(!res_imm.schedule_hide_timer);

      // Normal runtime fullscreen entry still respects hide debounce.
      winome::FullscreenHysteresisTracker h_deb(80);
      winome::FullscreenEvalInput in_deb{};
      in_deb.now_ms = 1000;
      in_deb.raw_fullscreen_mon = mon_a;
      in_deb.immediate_hide = false;
      const auto res_deb = h_deb.step(in_deb);
      CHECK(res_deb.effective_fullscreen_mon == nullptr);
      CHECK(res_deb.schedule_hide_timer);

      // Pre-existing maximized window refit checks.
      const RECT mon_rect{0, 0, 1920, 1080};
      const RECT new_work{0, 32, 1920, 1080};
      const RECT old_max_frame{0, 0, 1920, 1032};
      const RECT old_max_raw{-8, -8, 1928, 1040};

      // Stale pre-existing maximized standard window must be refitted.
      CHECK(winome::should_refit_maximized_window_to_workarea(
          old_max_frame, mon_rect, new_work, true, true));
      const RECT refit_raw = winome::compute_maximized_refit_raw_rect(
          old_max_raw, old_max_frame, new_work);
      CHECK(refit_raw.left == -8 && refit_raw.top == 24 &&
            refit_raw.right == 1928 && refit_raw.bottom == 1088);

      // Window with top already at 32 but stale bottom taskbar gap (1032) refits.
      CHECK(winome::should_refit_maximized_window_to_workarea(
          RECT{0, 32, 1920, 1032}, mon_rect, new_work, true, true));

      // Already-fitted maximized window is left untouched.
      CHECK(!winome::should_refit_maximized_window_to_workarea(
          RECT{0, 32, 1920, 1080}, mon_rect, new_work, true, true));

      // Borderless fullscreen (no standard frame) and non-zoomed windows are
      // never touched by maximized refit.
      CHECK(!winome::should_refit_maximized_window_to_workarea(
          mon_rect, mon_rect, new_work, true, false));
      CHECK(!winome::should_refit_maximized_window_to_workarea(
          old_max_frame, mon_rect, new_work, false, true));
      CHECK(!winome::should_refit_maximized_window_to_workarea(
          old_max_frame, mon_rect, mon_rect, true, true));

      // Clamps extreme or inverted border differences to [0, 20].
      const RECT clamped_raw = winome::compute_maximized_refit_raw_rect(
          RECT{-50, 10, 1980, 1020}, RECT{0, 0, 1920, 1032}, new_work);
      CHECK(clamped_raw.left == -20 && clamped_raw.top == 32 &&
            clamped_raw.right == 1940 && clamped_raw.bottom == 1080);

      // Per-edge padded incremental refit: UWP/WinUI/custom-chrome maximized
      // windows with pad_t == 0 (while pad_l/r/b == 11 on 150% DPI) must align
      // raw.top directly to work.top rather than sliding 11px under the top bar.
      const RECT sec_mon{-9, 1080, 1527, 3128};
      const RECT sec_work{-9, 1128, 1527, 3128};
      const RECT uwp_raw{-20, 1080, 1538, 3139};
      const RECT uwp_refit = winome::compute_incremental_maximized_refit_rect_padded(
          uwp_raw, sec_mon, sec_work, 11, 0, 11, 11, false);
      CHECK(uwp_refit.left == -20 && uwp_refit.top == 1128 &&
            uwp_refit.right == 1538 && uwp_refit.bottom == 3139);

      // Non-maximized snapped/arranged & trapped-titlebar window clamping:
      // 1) Chrome snapped to top half of portrait secondary monitor (-9,1080..2104)
      //    with DWM borders (9,0,9,9) trims top to work.top (1128) while keeping
      //    exact bottom seam (2104) with the tiled bottom-half window.
      RECT nonmax_out{};
      CHECK(winome::compute_non_maximized_workarea_clamp(
          RECT{-18, 1080, 1536, 2113}, RECT{-9, 1080, 1527, 2104},
          sec_mon, sec_work, /*is_arranged=*/true, /*framed=*/true, &nonmax_out));
      CHECK(nonmax_out.left == -18 && nonmax_out.top == 1128 &&
            nonmax_out.right == 1536 && nonmax_out.bottom == 2113);

      // 2) Left-half snapped window on primary monitor trims top from 0 -> 32.
      CHECK(winome::compute_non_maximized_workarea_clamp(
          RECT{-8, 0, 968, 1088}, RECT{0, 0, 960, 1080},
          mon_rect, new_work, /*is_arranged=*/true, /*framed=*/true, &nonmax_out));
      CHECK(nonmax_out.left == -8 && nonmax_out.top == 32 &&
            nonmax_out.right == 968 && nonmax_out.bottom == 1088);

      // 3) Floating framed window whose titlebar landed under the top bar shifts down.
      CHECK(winome::compute_non_maximized_workarea_clamp(
          RECT{92, 10, 908, 618}, RECT{100, 10, 900, 610},
          mon_rect, new_work, /*is_arranged=*/false, /*framed=*/true, &nonmax_out));
      CHECK(nonmax_out.left == 92 && nonmax_out.top == 32 &&
            nonmax_out.right == 908 && nonmax_out.bottom == 640);

      // 4) Cross-monitor window spanning upward onto stacked monitor above is untouched.
      CHECK(!winome::compute_non_maximized_workarea_clamp(
          RECT{100, 600, 1000, 1600}, RECT{108, 600, 992, 1592},
          sec_mon, sec_work, /*is_arranged=*/false, /*framed=*/true, &nonmax_out));

      // 5) Frameless, full-monitor non-arranged, and already-below windows are untouched.
      CHECK(!winome::compute_non_maximized_workarea_clamp(
          RECT{-18, 1080, 1536, 2113}, RECT{-9, 1080, 1527, 2104},
          sec_mon, sec_work, /*is_arranged=*/true, /*framed=*/false, &nonmax_out));
      CHECK(!winome::compute_non_maximized_workarea_clamp(
          sec_mon, sec_mon, sec_mon, sec_work, /*is_arranged=*/false,
          /*framed=*/true, &nonmax_out));
      CHECK(!winome::compute_non_maximized_workarea_clamp(
          RECT{-18, 1128, 1536, 2113}, RECT{-9, 1128, 1527, 2104},
          sec_mon, sec_work, /*is_arranged=*/true, /*framed=*/true, &nonmax_out));

      // Overview close animation must keep workarea/restack gate closed until
      // the window is actually unmapped, even after logical active/open flips
      // to false at the start of the 250ms close transition.
      CHECK(!winome::overview_blocks_workarea_or_restack(false, false, false, false));
      CHECK(winome::overview_blocks_workarea_or_restack(true, false, false, false));
      CHECK(winome::overview_blocks_workarea_or_restack(false, true, false, false));
      CHECK(winome::overview_blocks_workarea_or_restack(false, false, true, false));
      CHECK(winome::overview_blocks_workarea_or_restack(false, false, false, true));
      CHECK(winome::overview_view_requires_panel_visible(false, false, true));

      // Background unminimized fullscreen DX/borderless window detection:
      // accepts non-zoomed non-decorated fullscreen covering monitor, rejects
      // normal maximized desktop windows and partial rects.
      CHECK(winome::is_background_fullscreen_candidate(
          mon_rect, mon_rect, false, false));
      CHECK(winome::is_background_fullscreen_candidate(
          RECT{1, 1, 1919, 1079}, mon_rect, false, false));
      CHECK(!winome::is_background_fullscreen_candidate(
          mon_rect, mon_rect, true, false));
      CHECK(!winome::is_background_fullscreen_candidate(
          mon_rect, mon_rect, false, true));
      CHECK(!winome::is_background_fullscreen_candidate(
          RECT{0, 32, 1920, 1080}, mon_rect, false, false));

      // WorkareaAssertGuard with background fullscreen window present:
      // allows initial apply once (startup), then defers subsequent Explorer
      // resets (e.g. Toast waking Shell_TrayWnd) until the background game
      // minimizes or closes, preventing DWM MPO plane-0 black flashes.
      winome::WorkareaAssertGuard bg_guard;
      CHECK(bg_guard.evaluate(1000, new_work, mon_rect, true, false, false,
                              true) == winome::WorkareaAssertAction::Apply);
      CHECK(bg_guard.evaluate(5000, new_work, mon_rect, true, false, false,
                              true) ==
            winome::WorkareaAssertAction::DeferBackgroundFullscreen);
      CHECK(bg_guard.pending_after_defer);
      // Unchanged workarea still resolves cleanly while game is in background.
      CHECK(bg_guard.evaluate(6000, new_work, new_work, true, false, false,
                              true) ==
            winome::WorkareaAssertAction::SkipUnchanged);
      // Once background fullscreen window leaves (minimized/closed), guard
      // immediately allows restoring the workarea.
      CHECK(bg_guard.evaluate(7000, new_work, mon_rect, true, false, false,
                              false) == winome::WorkareaAssertAction::Apply);

      // Slow sustained contention (e.g. external reset every ~2.5s across
      // virtual desktops) must trigger exponential backoff instead of looping
      // forever while slipping past the 3s burst window.
      winome::WorkareaAssertGuard slow_guard;
      int64_t st = 10000;
      for (int k = 0; k < winome::WorkareaAssertGuard::kMaxSustainedApplies; ++k) {
        CHECK(slow_guard.evaluate(st, new_work, mon_rect, true, false, false,
                                  false) == winome::WorkareaAssertAction::Apply);
        st += 2400;
      }
      CHECK(slow_guard.evaluate(st, new_work, mon_rect, true, false, false,
                                false) ==
            winome::WorkareaAssertAction::DeferBackoff);
      CHECK(slow_guard.consecutive_backoff_count == 1);
      // After backoff elapses and workarea stays stable for >= kStableResetMs,
      // sustained contention counters reset cleanly.
      CHECK(slow_guard.evaluate(st + 4000, new_work, new_work, true, false,
                                false, false) ==
            winome::WorkareaAssertAction::SkipUnchanged);
      CHECK(slow_guard.consecutive_backoff_count == 0);
      CHECK(slow_guard.sustained_count == 0);

      // MaximizedRefitGuard: allows SkipUnchanged refits for out-of-bounds
      // maximized windows (e.g. uncloaked after desktop switch or Chromium
      // snapping back to y=0), enforces min gap and cooldown on stubborn apps,
      // isolates separate HWNDs, and clears cooldowns on real workarea changes.
      winome::MaximizedRefitGuard refit_guard;
      HWND h_a = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x507B4));
      HWND h_b = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x608C8));
      CHECK(!refit_guard.allow_refit(nullptr, 1000, false));
      CHECK(refit_guard.allow_refit(h_a, 1000, false));
      // Too soon (< kMinGapMs): rejected.
      CHECK(!refit_guard.allow_refit(h_a, 1050, false));
      // Second and third attempts within 2s window succeed.
      CHECK(refit_guard.allow_refit(h_a, 1200, false));
      CHECK(refit_guard.allow_refit(h_a, 1400, false));
      // Fourth attempt inside 2s window trips 10s cooldown.
      CHECK(!refit_guard.allow_refit(h_a, 1600, false));
      CHECK(!refit_guard.allow_refit(h_a, 5000, false));
      // Separate HWND is unaffected by h_a's cooldown.
      CHECK(refit_guard.allow_refit(h_b, 1600, false));
      // After 10s cooldown elapses, h_a is allowed again.
      CHECK(refit_guard.allow_refit(h_a, 11600, false));
      // Real SPI_SETWORKAREA transition clears all cooldowns immediately.
      CHECK(refit_guard.allow_refit(h_a, 11800, false));
      CHECK(refit_guard.allow_refit(h_a, 12000, false));
      CHECK(!refit_guard.allow_refit(h_a, 12200, false));
      refit_guard.note_workarea_changed();
      CHECK(refit_guard.allow_refit(h_a, 12250, true));
    }

    // Wallpaper decode dimension bounding: preserves aspect ratio for 16:9 and
    // extreme tall/wide images while bounding total decoded pixels <= 1.5x
    // display area so single wallpapers never balloon to 25-40MB surfaces.
    {
      int w = 0, h = 0;
      CHECK(winome::compute_wallpaper_decode_dimensions(3840, 2160, 1920, 1080,
                                                        &w, &h));
      CHECK(w == 1920 && h == 1080);

      // Small image is never upscaled.
      CHECK(winome::compute_wallpaper_decode_dimensions(1280, 720, 1920, 1080,
                                                        &w, &h));
      CHECK(w == 1280 && h == 720);

      // Tall portrait image (2400x4800 on 1920x1080): cover alone would decode
      // 1920x3840 (29.5MB); pixel cap bounds it to <= 1.5x 1080p (~3.11M px)
      // while preserving ~1:2 aspect ratio.
      CHECK(winome::compute_wallpaper_decode_dimensions(2400, 4800, 1920, 1080,
                                                        &w, &h));
      CHECK(static_cast<int64_t>(w) * static_cast<int64_t>(h) <=
            (1920LL * 1080LL * 3) / 2);
      CHECK(std::fabs((static_cast<double>(h) / static_cast<double>(w)) - 2.0) <
            0.02);

      // Ultra-wide panorama (7680x1080 on single 1920x1080): bounded within
      // pixel cap and preserves aspect ratio.
      CHECK(winome::compute_wallpaper_decode_dimensions(7680, 1080, 1920, 1080,
                                                        &w, &h));
      CHECK(static_cast<int64_t>(w) * static_cast<int64_t>(h) <=
            (1920LL * 1080LL * 3) / 2);
      CHECK(std::fabs((static_cast<double>(w) / static_cast<double>(h)) -
                      (7680.0 / 1080.0)) < 0.05);

      // Multi-monitor Span (dual 1920x1080 = 3840x1080 virtual desktop):
      // preserves full native 3840x1080 resolution without downscaling.
      CHECK(winome::compute_wallpaper_decode_dimensions(3840, 1080, 3840, 1080,
                                                        &w, &h));
      CHECK(w == 3840 && h == 1080);

      // Triple-monitor Span (5760x1080 virtual desktop) with 8K source:
      // downscales to exact 5760x1080 target instead of crushing to 1-monitor cap.
      CHECK(winome::compute_wallpaper_decode_dimensions(7680, 1440, 5760, 1080,
                                                        &w, &h));
      CHECK(w == 5760 && h == 1080);
    }

    // Panel popover cloak-until-first-paint uncloak gate & WM_WINDOWPOSCHANGING clamp:
    // prevents 1-frame stale/unpainted/wrong-rect flashes on Quick Settings & Date Menu.
    {
      CHECK(!winome::should_complete_popover_open_uncloak(false, true, true, true));
      CHECK(!winome::should_complete_popover_open_uncloak(true, false, false, false));
      CHECK(!winome::should_complete_popover_open_uncloak(true, true, false, false));
      CHECK(!winome::should_complete_popover_open_uncloak(true, false, true, false));
      CHECK(winome::should_complete_popover_open_uncloak(true, true, true, false));
      CHECK(winome::should_complete_popover_open_uncloak(true, false, false, true));

      // Clamps GDK's deferred map/resize requests to the anchor-derived rect.
      WINDOWPOS wp{};
      wp.x = 100;
      wp.y = 200;
      wp.cx = 500;
      wp.cy = 700;
      wp.flags = 0;
      CHECK(winome::clamp_popover_windowpos(true, false, true, 1494, 34, 414, 484,
                                            false, &wp));
      CHECK(wp.x == 1494 && wp.y == 34 && wp.cx == 414 && wp.cy == 484);

      // While cloaked for open, enforces rect even if caller passed SWP_NOMOVE|SWP_NOSIZE.
      WINDOWPOS wp_cloaked{};
      wp_cloaked.flags = SWP_NOMOVE | SWP_NOSIZE;
      CHECK(winome::clamp_popover_windowpos(true, false, true, 1494, 34, 414, 484,
                                            true, &wp_cloaked));
      CHECK(wp_cloaked.x == 1494 && wp_cloaked.y == 34 &&
            wp_cloaked.cx == 414 && wp_cloaked.cy == 484 &&
            (wp_cloaked.flags & (SWP_NOMOVE | SWP_NOSIZE)) == 0);

      // Steady-state Z-order-only raise (SWP_NOMOVE|SWP_NOSIZE) is left untouched.
      WINDOWPOS wp_zonly{};
      wp_zonly.flags = SWP_NOMOVE | SWP_NOSIZE;
      CHECK(!winome::clamp_popover_windowpos(true, false, true, 1494, 34, 414, 484,
                                             false, &wp_zonly));

      // Hide / closed / fading-out passes are never clamped.
      WINDOWPOS wp_hide{};
      wp_hide.flags = SWP_HIDEWINDOW;
      CHECK(!winome::clamp_popover_windowpos(true, false, true, 1494, 34, 414, 484,
                                             true, &wp_hide));
      WINDOWPOS wp_fade{};
      wp_fade.flags = 0;
      CHECK(!winome::clamp_popover_windowpos(true, true, true, 1494, 34, 414, 484,
                                             false, &wp_fade));
    }

    // Post-wake / unlock quiet window on WorkareaAssertGuard:
    // uses elevated coalescing delay and higher initial backoff inside the
    // 3-minute quiet window, then returns to normal coalescing afterward.
    {
      winome::WorkareaAssertGuard wake_guard;
      const RECT new_work{0, 32, 1920, 1080};
      const RECT mon_rect{0, 0, 1920, 1080};
      CHECK(!wake_guard.in_resume_quiet_window(10000));
      CHECK(wake_guard.coalesce_delay_ms(10000) ==
            winome::WorkareaAssertGuard::kIdleCoalesceDelayMs);
      CHECK(!wake_guard.should_preserve_external_edges(false));
      CHECK(wake_guard.should_preserve_external_edges(true));
      wake_guard.note_resume_or_unlock(10000);
      CHECK(wake_guard.in_resume_quiet_window(10000));
      CHECK(wake_guard.coalesce_delay_ms(50000) ==
            winome::WorkareaAssertGuard::kResumeCoalesceDelayMs);
      // 3 applies inside 60s sustained window trigger post-wake 4s backoff.
      CHECK(wake_guard.evaluate(11000, new_work, mon_rect, true, false, false,
                                false) == winome::WorkareaAssertAction::Apply);
      CHECK(wake_guard.evaluate(25000, new_work, mon_rect, true, false, false,
                                false) == winome::WorkareaAssertAction::Apply);
      CHECK(wake_guard.evaluate(40000, new_work, mon_rect, true, false, false,
                                false) == winome::WorkareaAssertAction::Apply);
      CHECK(wake_guard.evaluate(55000, new_work, mon_rect, true, false, false,
                                false) ==
            winome::WorkareaAssertAction::DeferBackoff);
      CHECK(wake_guard.backoff_until_ms >=
            55000 + winome::WorkareaAssertGuard::kResumeBackoffDurationMs);
      // First transient backoff does NOT release bottom edge yet (threshold >= 2).
      CHECK(!wake_guard.should_preserve_external_edges(false));
      CHECK(!wake_guard.in_resume_quiet_window(
          10000 + winome::WorkareaAssertGuard::kResumeQuietWindowMs + 1));
      // Conflict state (consecutive_backoff_count > 0) escalates coalesce to 900ms.
      CHECK(wake_guard.coalesce_delay_ms(
                10000 + winome::WorkareaAssertGuard::kResumeQuietWindowMs + 1) ==
            winome::WorkareaAssertGuard::kNormalCoalesceDelayMs);
      wake_guard.consecutive_backoff_count = 2;
      CHECK(wake_guard.should_preserve_external_edges(false));
    }

    // WorkareaAssertGuard: topology change (new primary monitor rect) and
    // explicit TaskbarCreated/display reset clear backoff/sustained counters
    // while keeping resume quiet window intact.
    {
      winome::WorkareaAssertGuard topo_guard;
      const RECT work_1080{0, 32, 1920, 1080};
      const RECT mon_1080{0, 0, 1920, 1080};
      const RECT work_2k{0, 32, 2048, 1536};
      const RECT mon_2k{0, 0, 2048, 1536};
      topo_guard.note_resume_or_unlock(1000);
      int64_t t = 2000;
      for (int k = 0; k < winome::WorkareaAssertGuard::kMaxBurstApplies; ++k) {
        CHECK(topo_guard.evaluate(t, work_1080, mon_1080, true, false, false) ==
              winome::WorkareaAssertAction::Apply);
        t += 150;
      }
      CHECK(topo_guard.evaluate(t, work_1080, mon_1080, true, false, false) ==
            winome::WorkareaAssertAction::DeferBackoff);
      CHECK(topo_guard.consecutive_backoff_count == 1);
      // Switching primary monitor to 2048x1536 immediately clears old backoff.
      CHECK(topo_guard.evaluate(t + 100, work_2k, mon_2k, true, false, false) ==
            winome::WorkareaAssertAction::Apply);
      CHECK(topo_guard.consecutive_backoff_count == 0);
      CHECK(topo_guard.in_resume_quiet_window(t + 100));
      // Explicit shell reset (TaskbarCreated) also clears backoff without
      // discarding resume quiet window.
      topo_guard.consecutive_backoff_count = 2;
      topo_guard.backoff_until_ms = t + 9000;
      topo_guard.note_topology_or_shell_reset();
      CHECK(topo_guard.consecutive_backoff_count == 0);
      CHECK(topo_guard.backoff_until_ms == 0);
      CHECK(topo_guard.in_resume_quiet_window(t + 100));
    }

    // Dual-monitor secondary overview Cairo pacing: never skips focused view,
    // single-monitor view, first_frame, or final t >= 1.0 frame; skips
    // intermediate <30ms frames on non-focused concurrent view.
    {
      CHECK(!winome::should_pace_secondary_overview_cairo_frame(
          true, 2, false, 0.5, 116667, 100000, 0, 2073600));
      CHECK(!winome::should_pace_secondary_overview_cairo_frame(
          false, 1, false, 0.5, 116667, 100000, 0, 2073600));
      CHECK(!winome::should_pace_secondary_overview_cairo_frame(
          false, 2, true, 0.0, 116667, 100000, 0, 3145728));
      CHECK(!winome::should_pace_secondary_overview_cairo_frame(
          false, 2, false, 1.0, 116667, 100000, 0, 3145728));
      // Secondary concurrent view skips at least 1 tick even if elapsed >= 30ms
      // (preventing slow-frame positive feedback), then paints smoothly at ~30Hz.
      CHECK(winome::should_pace_secondary_overview_cairo_frame(
          false, 2, false, 0.5, 145000, 100000, 0, 2073600));
      CHECK(!winome::should_pace_secondary_overview_cairo_frame(
          false, 2, false, 0.5, 133333, 100000, 1, 2073600));
      CHECK(winome::should_pace_secondary_overview_cairo_frame(
          false, 2, false, 0.5, 180000, 100000, 0, 3145728));
      CHECK(winome::should_pace_secondary_overview_cairo_frame(
          false, 2, false, 0.5, 120000, 100000, 1, 3145728));
      CHECK(!winome::should_pace_secondary_overview_cairo_frame(
          false, 2, false, 0.5, 133333, 100000, 1, 3145728));

      // Startup overview readiness waits for wallpaper cache as well as VD + AppIndex.
      CHECK(winome::should_wait_for_startup_overview_ready(true, true, 100, 1200, false));
      CHECK(!winome::should_wait_for_startup_overview_ready(true, true, 100, 1200, true));
      CHECK(!winome::should_wait_for_startup_overview_ready(true, true, 1250, 1200, false));
    }

    // Overview trigger backlog coalescing: drops stale queued triggers after a
    // main-loop stall, cancels 2-toggle pairs, collapses 3+ mashed toggles to 1,
    // and always preserves CloseAll.
    {
      using winome::OverviewQueueOp;
      using winome::OverviewQueuedEvent;
      constexpr int64_t kNow = 10LL * 1000LL * 1000LL;
      // Stale toggle/open (>1.5s old) is dropped; stale CloseAll is preserved.
      std::vector<OverviewQueuedEvent> stale_batch = {
          {OverviewQueueOp::Toggle, 1, "win-key", nullptr, kNow - 3000000LL},
          {OverviewQueueOp::Open, 2, "hot-corner", nullptr, kNow - 2000000LL},
      };
      CHECK(winome::coalesce_overview_event_batch(stale_batch, kNow).empty());

      std::vector<OverviewQueuedEvent> stale_close = {
          {OverviewQueueOp::CloseAll, 3, "escape", nullptr, kNow - 5000000LL},
      };
      auto out_close = winome::coalesce_overview_event_batch(stale_close, kNow);
      CHECK(out_close.size() == 1 && out_close[0].op == OverviewQueueOp::CloseAll);

      // Fresh 2-toggle pair on the same monitor cancels out completely.
      std::vector<OverviewQueuedEvent> pair_batch = {
          {OverviewQueueOp::Toggle, 4, "win-key", nullptr, kNow - 200000LL},
          {OverviewQueueOp::Toggle, 5, "win-key", nullptr, kNow - 100000LL},
      };
      CHECK(winome::coalesce_overview_event_batch(pair_batch, kNow).empty());

      // 3 mashed fresh toggles on the same monitor collapse to 1 (keeps freshest seq).
      HMONITOR mon_a = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x11));
      std::vector<OverviewQueuedEvent> mash_batch = {
          {OverviewQueueOp::Toggle, 6, "win-key", mon_a, kNow - 300000LL},
          {OverviewQueueOp::Toggle, 7, "win-key", mon_a, kNow - 200000LL},
          {OverviewQueueOp::Toggle, 8, "win-key", mon_a, kNow - 100000LL},
      };
      auto out_mash = winome::coalesce_overview_event_batch(mash_batch, kNow);
      CHECK(out_mash.size() == 1 && out_mash[0].op == OverviewQueueOp::Toggle &&
            out_mash[0].monitor == mon_a && out_mash[0].seq == 8);
    }

    // Capability circuit-breaker integrity: recording failure on an Active
    // subsystem must transition it to Degraded (not leave it Active), and
    // Degraded fallback must NOT reset failure_count before tripping.
    {
      winome::capability_set(winome::SubsystemId::WinRtNotifications,
                             winome::CapabilityState::Active, "test-init");
      winome::capability_record_failure(winome::SubsystemId::WinRtNotifications,
                                        "timeout-1", 3);
      auto c1 = winome::capability_get(winome::SubsystemId::WinRtNotifications);
      CHECK(c1.state == winome::CapabilityState::Degraded && c1.failure_count == 1);
      // Read-only fallback sets Degraded, preserving failure_count.
      winome::capability_set(winome::SubsystemId::WinRtNotifications,
                             winome::CapabilityState::Degraded,
                             "WPN database read-only fallback");
      auto c1b = winome::capability_get(winome::SubsystemId::WinRtNotifications);
      CHECK(c1b.state == winome::CapabilityState::Degraded && c1b.failure_count == 1);
      winome::capability_record_failure(winome::SubsystemId::WinRtNotifications,
                                        "timeout-2", 3);
      winome::capability_record_failure(winome::SubsystemId::WinRtNotifications,
                                        "timeout-3", 3);
      auto c3 = winome::capability_get(winome::SubsystemId::WinRtNotifications);
      CHECK(c3.state == winome::CapabilityState::Tripped && c3.failure_count == 3);
    }
  }

}

void test_monitor_unplug_topology_and_fallback() {
  // 1) Topology convergence checks monitor count, HMONITOR identity, DPI,
  //    geometry, device name, and tablet mode.
  winome::MonitorDescriptor m1{};
  m1.hmonitor = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1001));
  m1.monitor_rect = RECT{0, 0, 1920, 1080};
  m1.dpi_x = 96;
  m1.dpi_y = 96;
  m1.is_primary = true;
  m1.device_name = L"\\\\.\\DISPLAY1";

  winome::MonitorDescriptor m2{};
  m2.hmonitor = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1002));
  m2.monitor_rect = RECT{-9, 1080, 1527, 3128};
  m2.dpi_x = 144;
  m2.dpi_y = 144;
  m2.is_primary = false;
  m2.device_name = L"\\\\.\\DISPLAY2";

  std::vector<winome::MonitorDescriptor> dual = {m1, m2};
  std::vector<winome::MonitorDescriptor> single = {m1};
  CHECK(winome::monitor_topology_converged(dual, dual, false, false));
  CHECK(!winome::monitor_topology_converged(dual, single, false, false));
  CHECK(!winome::monitor_topology_converged(single, single, true, false));

  // Transient DPI drift (Monitor 1 briefly reporting Monitor 2's 144 DPI) must
  // NOT report converged against the settled 96 DPI sample.
  winome::MonitorDescriptor m1_transient = m1;
  m1_transient.dpi_x = 144;
  m1_transient.dpi_y = 144;
  std::vector<winome::MonitorDescriptor> single_transient = {m1_transient};
  CHECK(!winome::monitor_topology_converged(single_transient, single, false, false));

  // 2) Secondary monitor must NEVER overwrite an existing primary fallback
  //    wallpaper asset (Item #74).
  CHECK(winome::should_update_primary_fallback_wallpaper(true, false));
  CHECK(winome::should_update_primary_fallback_wallpaper(true, true));
  CHECK(winome::should_update_primary_fallback_wallpaper(false, false));
  CHECK(!winome::should_update_primary_fallback_wallpaper(false, true));

  // 3) Settled Monitor 1 (96 DPI, desktop mode) must evaluate to exact 1.0x
  //    residual scale and 32px physical panel height even after unplugging a
  //    150% DPI external touch display.
  const winome::MonitorUiScale s1 =
      winome::compute_monitor_ui_scale(96, 1, false);
  CHECK(std::fabs(s1.residual_scale - 1.0) < 0.001);
  CHECK(winome::compute_fractional_panel_height_px(32, s1) == 32);

  // 4) Hot-corner exit hysteresis: staying in corner past cooldown and leaving
  //    with boundary micro-jitter (5->6->5) must NOT re-trigger until cursor
  //    exits the wider 32px exit barrier.
  winome::HotCornerMonitor hc_mons[1] = {
      {m1.hmonitor, RECT{0, 0, 1920, 1080}},
  };
  bool trig = false;
  int st = winome::hot_corner_step_state(0, 0, hc_mons, 1, -1, 5, 32, &trig);
  CHECK(st == 0 && trig);
  // Unclamped negative WH_MOUSE_LL edge overshoot (-2, -1) while resting in
  // the top-left corner MUST clamp to (0, 0) and stay latched (never reset to
  // -1 so leaving later via (1, 1) does not re-trigger and close Overview!).
  st = winome::hot_corner_step_state(-2, -1, hc_mons, 1, st, 5, 32, &trig);
  CHECK(st == 0 && !trig);
  st = winome::hot_corner_step_state(1, 1, hc_mons, 1, st, 5, 32, &trig);
  CHECK(st == 0 && !trig);
  // Move to (6, 2) -> still inside 32px exit zone, stays latched, no trigger.
  st = winome::hot_corner_step_state(6, 2, hc_mons, 1, st, 5, 32, &trig);
  CHECK(st == 0 && !trig);
  // Bounce back to (4, 3) -> still latched, MUST NOT re-trigger & close Overview!
  st = winome::hot_corner_step_state(4, 3, hc_mons, 1, st, 5, 32, &trig);
  CHECK(st == 0 && !trig);
  // Clearly exit past 32px -> unlatches to -1, no trigger.
  st = winome::hot_corner_step_state(40, 2, hc_mons, 1, st, 5, 32, &trig);
  CHECK(st == -1 && !trig);
  // Deliberate return to (0, 0) -> triggers toggle cleanly.
  st = winome::hot_corner_step_state(0, 0, hc_mons, 1, st, 5, 32, &trig);
  CHECK(st == 0 && trig);

  // 5) Spontaneous Volume/Brightness OSD suppression during startup grace,
  //    display hot-unplug, and audio device topology changes (IMMNotificationClient).
  const int64_t t0 = 100000000LL;
  CHECK(winome::osd_should_suppress_spontaneous_event(t0 + 500000, t0, 0, 0));
  CHECK(!winome::osd_should_suppress_spontaneous_event(t0 + 3000000, t0, 0, 0));
  CHECK(winome::osd_should_suppress_spontaneous_event(
      t0 + 5000000, t0, t0 + 4500000, 0));
  CHECK(!winome::osd_should_suppress_spontaneous_event(
      t0 + 7500000, t0, t0 + 4500000, 0));
  CHECK(winome::osd_should_suppress_spontaneous_event(
      t0 + 9000000, t0, 0, t0 + 8500000));
  CHECK(!winome::osd_should_suppress_spontaneous_event(
      t0 + 12000000, t0, 0, t0 + 8500000));

  // 6) Taskbar ABM_SETSTATE(ABS_AUTOHIDE) post-clear edge re-probe guard.
  CHECK(winome::should_apply_autohide_after_edge_reprobe(
      false, false, false, false));
  CHECK(!winome::should_apply_autohide_after_edge_reprobe(
      true, false, false, false));
  CHECK(!winome::should_apply_autohide_after_edge_reprobe(
      false, true, false, false));
  CHECK(!winome::should_apply_autohide_after_edge_reprobe(
      false, false, true, false));
  CHECK(!winome::should_apply_autohide_after_edge_reprobe(
      false, false, false, true));
}

void run_shell_and_system_tests() {
  test_wifi_ssid_decoding();
  test_wifi_profile_xml();
  test_notification_age_formatting();
  test_systray_filtering_and_fallback();
  test_monitor_manager_geometry();
  test_virtual_desktop_profiles();
  test_hot_corner_hit_test();
  test_end_session_formatting();
  test_window_theming_hwnd_filter();
  test_vd_vtable_profiles_and_cache_trim();
  test_run_dialog_helpers();
  test_vd_async_and_breaker_recovery();
  test_systray_v4_and_uia_candidates();
  test_winrt_safe_com_getter_and_notifications();
  test_win_hotkey_passthrough_classification();
  test_popover_occupies_top_band();
  test_workarea_clamp_guard_and_fullscreen_hysteresis();
  test_hook_watchdog_and_lockfree_ring();
  test_panel_overview_and_workspace_dots();
  test_wpn_notifications_and_wifi_bt_sorting();
  test_power_modes_overlay_and_legacy();
  test_notification_activation_xml_and_theme_modes();
  test_multi_monitor_interaction_helpers();
  test_overlay_wndproc_chaining_no_recursion();
  test_independent_per_monitor_workspace_engine();
  test_shell_workarea_and_panel_inline();
  test_media_osd_and_flyouts_inline();
  test_monitor_unplug_topology_and_fallback();
}

}  // namespace winome_test
