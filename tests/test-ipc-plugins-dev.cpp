// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "test-harness.h"

namespace winome_test {

struct IpcTestSink {
  int ov_open = 0;
  int ov_close = 0;
  int ov_toggle = 0;
  int ov_grid = 0;
  int cfg_reload = 0;
  int switch_arg = -1;
  int quit_calls = 0;
  bool is_open = false;
  std::string settings_page;
  std::string notify_title;
  std::string notify_body;
  std::string notify_app;
};

IpcTestSink g_ipc_sink;

void test_ipc_dispatch_and_named_pipe_roundtrip() {
  g_ipc_sink = IpcTestSink{};
  g_ipc_sink.is_open = true;

  winome::IpcCallbacks cbs{};
  cbs.overview_open = +[]() { ++g_ipc_sink.ov_open; };
  cbs.overview_close = +[]() { ++g_ipc_sink.ov_close; };
  cbs.overview_toggle = +[]() { ++g_ipc_sink.ov_toggle; };
  cbs.overview_app_grid = +[]() { ++g_ipc_sink.ov_grid; };
  cbs.overview_is_open = +[]() { return g_ipc_sink.is_open; };
  cbs.settings_open = +[](const std::string& p) { g_ipc_sink.settings_page = p; };
  cbs.config_reload = +[]() { ++g_ipc_sink.cfg_reload; };
  cbs.desktop_switch = +[](int idx) {
    g_ipc_sink.switch_arg = idx;
    return idx >= 0 && idx < 4;
  };
  cbs.desktop_list = +[]() -> std::vector<winome::vd::DesktopInfo> {
    return {{0, GUID{}}, {1, GUID{}}};
  };
  cbs.desktop_active = +[]() { return 1; };
  cbs.notify = +[](const std::string& t, const std::string& b, const std::string& a) {
    g_ipc_sink.notify_title = t;
    g_ipc_sink.notify_body = b;
    g_ipc_sink.notify_app = a;
  };
  cbs.quit = +[]() { ++g_ipc_sink.quit_calls; };

  const std::string ping = winome::ipc_dispatch_request_json("{\"cmd\":\"ping\"}", cbs);
  CHECK(ping.find("\"ok\":true") != std::string::npos);
  CHECK(ping.find("\"pong\":true") != std::string::npos);
  CHECK(ping.find(std::string("\"version\":\"") + WINOME_VERSION + "\"") != std::string::npos);
  const std::string ver_str(WINOME_VERSION);
  CHECK(!ver_str.empty());
  CHECK(ver_str.find('\n') == std::string::npos &&
        ver_str.find('\r') == std::string::npos);

  const std::string st = winome::ipc_dispatch_request_json("{\"cmd\":\"status\"}", cbs);
  CHECK(st.find("\"ok\":true") != std::string::npos);
  CHECK(st.find(std::string("\"version\":\"") + WINOME_VERSION + "\"") != std::string::npos);
  CHECK(st.find("\"overview_open\":true") != std::string::npos);
  CHECK(st.find("\"capabilities\":[") != std::string::npos);
  CHECK(st.find("\"telemetry\":{") != std::string::npos);
  CHECK(st.find("\"startup\":{") != std::string::npos);

  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"overview.open\"}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"overview.close\"}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"overview.toggle\"}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"overview.app_grid\"}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(g_ipc_sink.ov_open == 1 && g_ipc_sink.ov_close == 1 &&
        g_ipc_sink.ov_toggle == 1 && g_ipc_sink.ov_grid == 1);

  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"settings.open\",\"page\":\"diagnostics\"}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(g_ipc_sink.settings_page == "diagnostics");

  const std::string cfg_get = winome::ipc_dispatch_request_json("{\"cmd\":\"config.get\"}", cbs);
  CHECK(cfg_get.find("\"ok\":true") != std::string::npos);
  CHECK(cfg_get.find("\"end_session_confirm\"") != std::string::npos);
  CHECK(cfg_get.find("\"overview_window_blacklist\"") != std::string::npos);
  CHECK(cfg_get.find('\n') == std::string::npos);
  CHECK(cfg_get.find('\r') == std::string::npos);
  {
    const std::string compact = winome::serialize_config(winome::get_config(), false);
    CHECK(compact.find('\n') == std::string::npos);
    winome::WinomeConfig reparsed;
    CHECK(winome::parse_config(compact, &reparsed));
  }
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"config.reload\"}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(g_ipc_sink.cfg_reload == 1);

  const std::string dlist = winome::ipc_dispatch_request_json("{\"cmd\":\"desktop.list\"}", cbs);
  CHECK(dlist.find("\"count\":2") != std::string::npos);
  CHECK(dlist.find("\"active\":1") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"desktop.switch\",\"index\":2}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(g_ipc_sink.switch_arg == 2);
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"desktop.switch\",\"index\":-1}", cbs)
            .find("\"ok\":false") != std::string::npos);

  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"notify\",\"title\":\"Hi\",\"body\":\"World\",\"app\":\"CLI\"}",
            cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(g_ipc_sink.notify_title == "Hi");
  CHECK(g_ipc_sink.notify_body == "World");
  CHECK(g_ipc_sink.notify_app == "CLI");
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"notify\"}", cbs)
            .find("\"ok\":false") != std::string::npos);

  CHECK(winome::ipc_dispatch_request_json("not json", cbs)
            .find("\"ok\":false") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"nonexistent\"}", cbs)
            .find("\"unknown command\"") != std::string::npos);

  // Exercise live Named Pipe server + rapid back-to-back client roundtrips
  // on a per-PID pipe name so unit tests do not collide with a live desktop shell.
  const std::wstring test_ipc_pipe =
      L"\\\\.\\pipe\\WINOME_Shell_IPC_test_" + std::to_wstring(GetCurrentProcessId());
  SetEnvironmentVariableW(L"WINOME_IPC_PIPE_NAME", test_ipc_pipe.c_str());
  CHECK(winome::ipc_server_start(cbs));
  std::string pipe_reply;
  CHECK(winome::ipc_query_running_shell("{\"cmd\":\"ping\"}", &pipe_reply, 1000));
  CHECK(pipe_reply.find("\"pong\":true") != std::string::npos);

  for (int i = 0; i < 5; ++i) {
    std::string pipe_status;
    CHECK(winome::ipc_query_running_shell("{\"cmd\":\"status\"}", &pipe_status, 1000));
    CHECK(pipe_status.find("\"capabilities\":[") != std::string::npos);
  }
  winome::ipc_server_stop();
  SetEnvironmentVariableW(L"WINOME_IPC_PIPE_NAME", nullptr);
}

void test_debug_runtime_ipc_sddl_and_ctl() {
  // Verify log ring buffer capture, filtering, and seq monotonicity.
  winome::debug_clear_logs();
  const uint64_t base_seq = winome::debug_latest_log_seq();
  winome::debug_append_log(nullptr, "[vd] snapshot changed count=3");
  winome::debug_append_log("perf", "frame time 4.2ms");
  winome::debug_append_log("ipc", "ping handled");
  CHECK(winome::debug_latest_log_seq() == base_seq + 3);
  CHECK(winome::debug_extract_log_tag("[vd] hello") == "vd");
  CHECK(winome::debug_extract_log_tag("plain message") == "misc");

  // Verify timestamp prefixing and consecutive duplicate folding in LogRepeatFolder.
  {
    winome::LogRepeatFolder folder;
    std::vector<std::string> out;
    const std::string ts = "[2026-11-21 23:15:00.000] ";
    CHECK(!winome::LogRepeatFolder::has_existing_timestamp("[workarea] applied"));
    CHECK(winome::LogRepeatFolder::has_existing_timestamp(ts + "[workarea] applied"));
    CHECK(winome::LogRepeatFolder::has_existing_timestamp(
        "(winome.exe:123): Gtk-WARNING **: 02:49:56.424: msg"));

    folder.push("[workarea] applied", ts, &out);
    folder.push("[workarea] applied", ts, &out);
    folder.push("[workarea] applied", ts, &out);
    CHECK(out.size() == 1);
    CHECK(out[0] == ts + "[workarea] applied");

    folder.push("[ov] hide", ts, &out);
    CHECK(out.size() == 3);
    CHECK(out[1] == ts + "[log] previous line repeated 2 times");
    CHECK(out[2] == ts + "[ov] hide");

    folder.flush(ts, &out);
    CHECK(out.size() == 3);

    // Reaching kMaxFoldStreak emits a rolling summary automatically.
    folder.push("spam", ts, &out);
    for (size_t i = 0; i < winome::LogRepeatFolder::kMaxFoldStreak; ++i)
      folder.push("spam", ts, &out);
    CHECK(out.back() ==
          ts + "[log] previous line repeated " +
              std::to_string(winome::LogRepeatFolder::kMaxFoldStreak) + " times");
  }

  const auto vd_logs = winome::debug_get_logs_since(base_seq, "vd", 10);
  CHECK(vd_logs.size() == 1);
  CHECK(vd_logs[0].tag == "vd");
  const auto all_logs = winome::debug_get_logs_since(base_seq, "all", 10);
  CHECK(all_logs.size() == 3);

  // Verify debug flags and IPC commands for runtime control & fault injection.
  CHECK(winome::debug_set_flag_by_name("ipc_trace", true));
  CHECK(!winome::debug_set_flag_by_name("nonexistent_flag", true));
  CHECK(winome::debug_get_flags().ipc_trace);
  winome::debug_set_flag_by_name("ipc_trace", false);

  winome::IpcCallbacks cbs{};
  // Hardened: debug.flags.set & subsystem.trip require developer_mode=true.
  {
    auto cfg_off = winome::get_config();
    cfg_off.developer_mode = false;
    winome::update_config(cfg_off);
  }
  CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"debug.flags.get\"}", cbs)
            .find("\"zorder_trace\"") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"debug.flags.set\",\"name\":\"zorder_trace\",\"value\":true}", cbs)
            .find("\"ok\":false") != std::string::npos);
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"subsystem.trip\",\"name\":\"SysTray\"}", cbs)
            .find("\"ok\":false") != std::string::npos);

  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"config.set\",\"name\":\"developer_mode\",\"value\":true}", cbs)
            .find("\"ok\":true") != std::string::npos);
  CHECK(winome::get_config().developer_mode);

  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"debug.flags.set\",\"name\":\"zorder_trace\",\"value\":true}", cbs)
            .find("\"zorder_trace\":true") != std::string::npos);
  CHECK(winome::debug_get_flags().zorder_trace);
  winome::debug_set_flag_by_name("zorder_trace", false);

  const std::string tail_resp = winome::ipc_dispatch_request_json(
      "{\"cmd\":\"logs.tail\",\"tag\":\"perf\",\"count\":5}", cbs);
  CHECK(tail_resp.find("frame time 4.2ms") != std::string::npos);
  CHECK(tail_resp.find("snapshot changed") == std::string::npos);

  const std::string trip_resp = winome::ipc_dispatch_request_json(
      "{\"cmd\":\"subsystem.trip\",\"name\":\"SysTray\"}", cbs);
  CHECK(trip_resp.find("\"state\":\"tripped\"") != std::string::npos);
  const std::string rec_resp = winome::ipc_dispatch_request_json(
      "{\"cmd\":\"subsystem.recover\",\"name\":\"SysTray\"}", cbs);
  CHECK(rec_resp.find("\"state\":\"active\"") != std::string::npos);

  // When developer_mode == false and no callback overrides, looking_glass.open refuses cleanly.
  CHECK(winome::ipc_dispatch_request_json(
            "{\"cmd\":\"looking_glass.open\"}", cbs)
            .find("\"ok\":false") != std::string::npos);

  // Verify SDDL string for current-user + Medium IL pipe access.
  const std::wstring sddl = winome::ipc_build_user_pipe_sddl(L"S-1-5-21-1000-2000-3000-1001");
  CHECK(sddl.find(L"(A;;GA;;;S-1-5-21-1000-2000-3000-1001)") != std::wstring::npos);
  CHECK(sddl.find(L"S:(ML;;NW;;;ME)") != std::wstring::npos);

  // Verify winome-ctl CLI-to-JSON translation.
  std::string req;
  std::string err;
  CHECK(winome::ctl::ctl_build_request_json({"ping"}, &req, &err));
  CHECK(req == "{\"cmd\":\"ping\"}");
  CHECK(winome::ctl::ctl_build_request_json({"overview", "grid"}, &req, &err));
  CHECK(req == "{\"cmd\":\"overview.app_grid\"}");
  CHECK(winome::ctl::ctl_build_request_json({"desktop", "switch", "2"}, &req, &err));
  CHECK(req.find("\"desktop.switch\"") != std::string::npos &&
        req.find("\"index\":2") != std::string::npos);
  CHECK(winome::ctl::ctl_build_request_json({"flags", "set", "ipc_trace", "on"}, &req, &err));
  CHECK(req.find("\"debug.flags.set\"") != std::string::npos &&
        req.find("\"value\":true") != std::string::npos);
  CHECK(winome::ctl::ctl_build_request_json({"subsystem", "trip", "Wlan"}, &req, &err));
  CHECK(req.find("\"subsystem.trip\"") != std::string::npos);
  CHECK(winome::ctl::ctl_build_request_json({"plugins", "restart", "demo"}, &req, &err));
  CHECK(req.find("\"plugin.restart\"") != std::string::npos);
  CHECK(winome::ctl::ctl_build_request_json({"run", "notepad.exe", "a.txt"}, &req, &err));
  CHECK(req.find("\"run.exec\"") != std::string::npos &&
        req.find("notepad.exe a.txt") != std::string::npos);
  CHECK(!winome::ctl::ctl_build_request_json({"nonexistent"}, &req, &err));
}

void test_plugin_host_and_real_child_process() {
  // 1. Manifest parsing & capability validation.
  {
    winome::PluginManifest m;
    std::string err;
    const std::string valid_json =
        "{\"id\":\"sysmon\",\"name\":\"Sys \\u4e2d\","
        "\"version\":\"1.2.3\",\"exec\":\"python.exe\","
        "\"args\":[\"-u\",\"run.py\"],"
        "\"capabilities\":[\"topbar\",\"desktop.read\"],"
        "\"max_memory_mb\":2048,\"enabled\":true}";
    CHECK(winome::parse_plugin_manifest(valid_json, L"C:\\plugins\\sysmon", &m, &err));
    CHECK(m.id == "sysmon");
    CHECK(m.name == "Sys \xE4\xB8\xAD");
    CHECK(m.version == "1.2.3");
    CHECK(m.exec == "python.exe");
    CHECK(m.args.size() == 2 && m.args[0] == "-u" && m.args[1] == "run.py");
    CHECK(m.max_memory_mb == 1024);  // clamped [8, 1024]
    CHECK(winome::plugin_has_capability(m, "topbar"));
    CHECK(winome::plugin_has_capability(m, "desktop.read"));
    CHECK(!winome::plugin_has_capability(m, "notify"));

    winome::PluginManifest bad;
    CHECK(!winome::parse_plugin_manifest("{\"id\":\"../evil\",\"exec\":\"a.exe\"}",
                                         L"C:\\p", &bad, &err));
    CHECK(!winome::parse_plugin_manifest("{\"id\":\"ok\",\"exec\":\"..\\\\evil.exe\"}",
                                         L"C:\\p", &bad, &err));
  }

  // 2. Rate limiter & crash-loop circuit breaker.
  {
    winome::PluginRateLimiter rl(30, 1000);
    for (int i = 0; i < 30; ++i)
      CHECK(rl.allow(1000 + i));
    CHECK(!rl.allow(1500));
    CHECK(rl.dropped_count() == 1);
    CHECK(rl.allow(2000));

    winome::PluginCrashTracker ct(3, 60000);
    CHECK(!ct.record_crash(1000));
    CHECK(!ct.record_crash(2000));
    // First two expired outside 60s window at t=70000.
    CHECK(!ct.record_crash(70000));
    CHECK(!ct.record_crash(71000));
    CHECK(ct.record_crash(72000));
  }

  // 3. Real child-process lifecycle, Win32 Job Object, JSON stdio, ACL & breaker.
  wchar_t mod_buf[MAX_PATH] = {};
  DWORD mod_len = GetModuleFileNameW(nullptr, mod_buf, MAX_PATH);
  CHECK(mod_len > 0 && mod_len < MAX_PATH);
  std::wstring exe_dir(mod_buf);
  size_t slash = exe_dir.find_last_of(L"\\/");
  exe_dir = (slash == std::wstring::npos) ? L"." : exe_dir.substr(0, slash);
  const std::wstring mock_exe = exe_dir + L"\\winome-mock-plugin.exe";
  CHECK(GetFileAttributesW(mock_exe.c_str()) != INVALID_FILE_ATTRIBUTES);

  int u8_len = WideCharToMultiByte(CP_UTF8, 0, mock_exe.c_str(), -1,
                                   nullptr, 0, nullptr, nullptr);
  std::string mock_utf8(static_cast<size_t>(std::max(0, u8_len - 1)), '\0');
  WideCharToMultiByte(CP_UTF8, 0, mock_exe.c_str(), -1,
                      &mock_utf8[0], u8_len, nullptr, nullptr);
  std::string mock_json_path;
  for (char c : mock_utf8) {
    if (c == '\\') mock_json_path += "\\\\";
    else mock_json_path.push_back(c);
  }

  wchar_t tmp[MAX_PATH] = {};
  GetTempPathW(MAX_PATH, tmp);
  const std::wstring pdir =
      std::wstring(tmp) + L"winome_plugins_test_" + std::to_wstring(GetCurrentProcessId());
  const std::wstring good_dir = pdir + L"\\good";
  const std::wstring crash_dir = pdir + L"\\crasher";
  CreateDirectoryW(pdir.c_str(), nullptr);
  CreateDirectoryW(good_dir.c_str(), nullptr);
  CreateDirectoryW(crash_dir.c_str(), nullptr);

  auto write_text_file = [](const std::wstring& path, const std::string& content) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
      DWORD wr = 0;
      WriteFile(f, content.data(), static_cast<DWORD>(content.size()), &wr, nullptr);
      CloseHandle(f);
    }
  };

  // Note: "good" intentionally lacks "notify" capability.
  write_text_file(
      good_dir + L"\\manifest.json",
      "{\"id\":\"good\",\"name\":\"Good Plugin\",\"version\":\"1.0.0\","
      "\"exec\":\"" + mock_json_path + "\",\"args\":[\"normal\"],"
      "\"capabilities\":[\"topbar\",\"quicksettings\",\"desktop.read\"],"
      "\"max_memory_mb\":64,\"enabled\":true}");
  write_text_file(
      crash_dir + L"\\manifest.json",
      "{\"id\":\"crasher\",\"name\":\"Crasher Plugin\",\"version\":\"0.1.0\","
      "\"exec\":\"" + mock_json_path + "\",\"args\":[\"crash\"],"
      "\"capabilities\":[\"topbar\"],\"max_memory_mb\":64,\"enabled\":true}");

  SetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", pdir.c_str());

  static std::string s_tb_text;
  static int s_tb_removed = 0;
  static std::string s_qs_sub;
  static bool s_qs_active = false;
  static int s_qs_removed = 0;
  static std::vector<std::string> s_notify_titles;
  s_tb_text.clear();
  s_tb_removed = 0;
  s_qs_sub.clear();
  s_qs_active = false;
  s_qs_removed = 0;
  s_notify_titles.clear();

  winome::debug_clear_logs();
  winome::PluginHostCallbacks cbs{};
  cbs.topbar_upsert = +[](const winome::PluginTopBarSpec& spec) {
    if (spec.key == "good:cpu")
      s_tb_text = spec.text;
  };
  cbs.topbar_remove = +[](const std::string& pid, const std::string& key) {
    if (pid == "good" && key == "good:cpu")
      ++s_tb_removed;
  };
  cbs.quicktoggle_upsert = +[](const winome::PluginQuickToggleSpec& spec) {
    if (spec.key == "good:turbo") {
      s_qs_sub = spec.subtitle;
      s_qs_active = spec.active;
    }
  };
  cbs.quicktoggle_remove = +[](const std::string& pid, const std::string& key) {
    if (pid == "good" && key == "good:turbo")
      ++s_qs_removed;
  };
  cbs.notify = +[](const std::string& title, const std::string&, const std::string&) {
    s_notify_titles.push_back(title);
  };

  auto pump_until = [](auto pred, int max_ms) -> bool {
    const ULONGLONG t0 = GetTickCount64();
    while (!pred()) {
      while (g_main_context_pending(nullptr))
        g_main_context_iteration(nullptr, FALSE);
      if (pred())
        return true;
      if (GetTickCount64() - t0 >= static_cast<ULONGLONG>(max_ms))
        return false;
      Sleep(15);
    }
    return true;
  };

  winome::plugin_host_init(cbs);

  // Opt-in security model: newly discovered plugins MUST start Disabled by
  // default until explicitly enabled via config / plugin_host_action("enable").
  {
    const std::string init_list = winome::plugin_host_list_json();
    CHECK(init_list.find("\"id\":\"good\"") != std::string::npos);
    CHECK(init_list.find("\"state\":\"Disabled\"") != std::string::npos);
    CHECK(init_list.find("\"state\":\"Running\"") == std::string::npos);
  }
  std::string enable_err;
  CHECK(winome::plugin_host_action("enable", "good", &enable_err));
  CHECK(winome::plugin_host_action("enable", "crasher", &enable_err));

  // Wait for good plugin startup & UI slots (\u4e2d decoded to UTF-8).
  CHECK(pump_until([&]() {
    return s_tb_text == "42%\xE4\xB8\xAD" && s_qs_active && s_qs_sub == "On";
  }, 3000));

  // Wait briefly for crasher to hit 3 crashes in 60s -> Tripped circuit breaker & idle notify.
  CHECK(pump_until([&]() {
    const std::string lj = winome::plugin_host_list_json();
    return lj.find("\"id\":\"crasher\"") != std::string::npos &&
           lj.find("\"state\":\"Tripped\"") != std::string::npos &&
           !s_notify_titles.empty();
  }, 6000));

  // Capability denial: "Denied" from good MUST NOT trigger notify callback, while
  // breaker tripped notification SHOULD appear.
  bool saw_denied = false;
  bool saw_tripped_notify = false;
  for (const auto& t : s_notify_titles) {
    if (t == "Denied") saw_denied = true;
    if (t.find("Tripped") != std::string::npos ||
        t.find("\xE7\x86\x94\xE6\x96\xAD") != std::string::npos) {
      saw_tripped_notify = true;
    }
  }
  CHECK(!saw_denied);
  CHECK(saw_tripped_notify);

  // Bidirectional events: click TopBar, toggle QuickSettings, notify desktop change.
  winome::plugin_host_emit_topbar_click("good", "cpu");
  CHECK(pump_until([&]() { return s_tb_text == "CLICKED"; }, 2000));

  winome::plugin_host_emit_quicktoggle("good", "turbo", false);
  CHECK(pump_until([&]() { return !s_qs_active && s_qs_sub == "Off"; }, 2000));

  winome::plugin_host_emit_desktop_changed(3, 1);
  CHECK(pump_until([&]() {
    for (const auto& e : winome::debug_get_logs_since(0, "plugin:good", 200)) {
      if (e.tag == "plugin:good" &&
          e.text.find("mock saw desktop.changed") != std::string::npos) {
        return true;
      }
    }
    return false;
  }, 2000));

  std::string err;
  CHECK(winome::plugin_host_action("ping", "good", &err));

  // Verify stderr forwarding and capability denial logged under plugin:good.
  bool saw_stderr = false;
  bool saw_cap_log = false;
  for (const auto& e : winome::debug_get_logs_since(0, "plugin:good", 200)) {
    if (e.tag == "plugin:good") {
      if (e.text.find("mock stderr hello") != std::string::npos) saw_stderr = true;
      if (e.text.find("capability denied") != std::string::npos) saw_cap_log = true;
    }
  }
  CHECK(saw_stderr);
  CHECK(saw_cap_log);

  // Verify disable clears UI slots and removes from enabled_plugins, enable restores.
  CHECK(winome::plugin_host_action("disable", "good", &err));
  CHECK(pump_until([&]() { return s_tb_removed >= 1 && s_qs_removed >= 1; }, 2000));
  {
    const auto en_list = winome::get_config().enabled_plugins;
    CHECK(std::find(en_list.begin(), en_list.end(), "good") == en_list.end());
  }

  s_tb_text.clear();
  CHECK(winome::plugin_host_action("enable", "good", &err));
  CHECK(pump_until([&]() { return s_tb_text == "42%\xE4\xB8\xAD"; }, 3000));
  {
    const auto en_list = winome::get_config().enabled_plugins;
    CHECK(std::find(en_list.begin(), en_list.end(), "good") != en_list.end());
  }

  winome::plugin_host_shutdown();

  // Cleanup temp manifests & restore clean config state.
  winome::WinomeConfig clean_cfg = winome::get_config();
  clean_cfg.enabled_plugins.clear();
  clean_cfg.disabled_plugins.clear();
  winome::update_config(clean_cfg);
  SetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", nullptr);
  DeleteFileW((good_dir + L"\\manifest.json").c_str());
  DeleteFileW((crash_dir + L"\\manifest.json").c_str());
  RemoveDirectoryW(good_dir.c_str());
  RemoveDirectoryW(crash_dir.c_str());
  RemoveDirectoryW(pdir.c_str());
}


static void test_dev_cli_and_channel() {
  // Developer-mode test.* CLI translation, step expansion, single & aggregated execution.
  {
    std::string req, err;
    CHECK(winome::ctl::ctl_build_request_json(
        {"test", "trigger", "win_tap_os", "--wait", "380", "--tag", "perf,ov"},
        &req, &err));
    CHECK(req.find("\"cmd\":\"test.trigger\"") != std::string::npos);
    CHECK(req.find("\"action\":\"win_tap_os\"") != std::string::npos);
    CHECK(req.find("\"wait_ms\":380") != std::string::npos);

    CHECK(winome::ctl::ctl_build_request_json(
        {"test", "run", "--preset", "slow-double-win", "--gap", "360",
         "--settle", "500", "--repeat", "3"},
        &req, &err));
    CHECK(req.find("\"cmd\":\"test.run\"") != std::string::npos);
    CHECK(req.find("\"preset\":\"slow-double-win\"") != std::string::npos);
    CHECK(req.find("\"gap_ms\":360") != std::string::npos);
    CHECK(req.find("\"repeat\":3") != std::string::npos);

    CHECK(winome::ctl::ctl_build_request_json({"test", "begin"}, &req, &err));
    CHECK(req.find("\"cmd\":\"test.begin\"") != std::string::npos);
    CHECK(winome::ctl::ctl_build_request_json({"test", "end"}, &req, &err));
    CHECK(req.find("\"cmd\":\"test.end\"") != std::string::npos);

    std::vector<std::string> expanded;
    CHECK(winome::ipc_expand_dev_test_steps("", "slow-double-win", 380,
                                            &expanded, &err));
    CHECK(expanded.size() == 3);
    CHECK(expanded[0] == "win_tap_os");
    CHECK(expanded[1] == "sleep:380");
    CHECK(expanded[2] == "win_tap_os");

    // Verify developer_mode gate and single/aggregate/session flows.
    const winome::WinomeConfig saved_cfg = winome::get_config();
    winome::WinomeConfig cfg = saved_cfg;
    cfg.developer_mode = false;
    winome::update_config(cfg);

    winome::IpcCallbacks dev_cbs{};
    dev_cbs.dev_test_action = +[](const std::string& act, std::string*) -> bool {
      if (act == "mock_anim") {
        winome::debug_append_log(
            "perf",
            "[perf] overview anim frames=15 dropped=1 avg=16.40ms "
            "p95=17.20ms max=21.10ms tick_max=1.20ms dwm_max=0.80ms panel_draws=1");
        return true;
      }
      return act == "mock_noop";
    };
    const std::string denied = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.trigger\",\"action\":\"mock_anim\",\"wait_ms\":0}",
        dev_cbs);
    CHECK(denied.find("developer_mode_required") != std::string::npos);

    cfg.developer_mode = true;
    winome::update_config(cfg);

    const std::string single = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.trigger\",\"action\":\"mock_anim\",\"wait_ms\":0,\"tag\":\"perf\"}",
        dev_cbs);
    CHECK(single.find("\"ok\":true") != std::string::npos);
    CHECK(single.find("\"mode\":\"single\"") != std::string::npos);
    CHECK(single.find("\"anim_runs\":1") != std::string::npos);
    CHECK(single.find("\"total_frames\":15") != std::string::npos);
    CHECK(single.find("\"total_dropped\":1") != std::string::npos);

    const std::string agg = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.run\",\"steps\":\"mock_anim,sleep:5,mock_anim\","
        "\"settle_ms\":0,\"repeat\":2,\"tag\":\"perf\"}",
        dev_cbs);
    CHECK(agg.find("\"ok\":true") != std::string::npos);
    CHECK(agg.find("\"mode\":\"aggregate\"") != std::string::npos);
    CHECK(agg.find("\"anim_runs\":4") != std::string::npos);
    CHECK(agg.find("\"total_frames\":60") != std::string::npos);
    CHECK(agg.find("\"total_dropped\":4") != std::string::npos);

    const std::string s_beg = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.begin\",\"tag\":\"perf\"}", dev_cbs);
    CHECK(s_beg.find("\"ok\":true") != std::string::npos);
    (void)winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.trigger\",\"action\":\"mock_anim\",\"wait_ms\":0}",
        dev_cbs);
    (void)winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.trigger\",\"action\":\"mock_anim\",\"wait_ms\":0}",
        dev_cbs);
    const std::string s_end = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"test.end\"}", dev_cbs);
    CHECK(s_end.find("\"ok\":true") != std::string::npos);
    CHECK(s_end.find("\"mode\":\"session\"") != std::string::npos);
    CHECK(s_end.find("\"anim_runs\":2") != std::string::npos);
    CHECK(s_end.find("\"total_frames\":30") != std::string::npos);

    winome::update_config(saved_cfg);
  }

  // Universal Developer Debug Operation Channel (dev.help / dev.op / dev.batch)
  {
    CHECK(winome::dev_resolve_vk("LWin") == VK_LWIN);
    CHECK(winome::dev_resolve_vk("Esc") == VK_ESCAPE);
    CHECK(winome::dev_resolve_vk("F2") == VK_F2);
    CHECK(winome::dev_resolve_vk("a") == 'A');
    CHECK(winome::dev_resolve_vk("0x5B") == VK_LWIN);
    CHECK(winome::dev_resolve_vk("nonexistent_key_xyz") == 0);

    winome::DevOpRequest parsed;
    std::string perr;
    CHECK(winome::dev_parse_op_shorthand("key.combo Win+Tab hold_ms=35", &parsed, &perr));
    CHECK(parsed.op == "key.combo");
    CHECK(parsed.args["keys"] == "Win+Tab");
    CHECK(parsed.args["hold_ms"] == "35");

    std::vector<winome::DevOpRequest> batch;
    CHECK(winome::dev_parse_batch_shorthand(
        "shell.overview open; sleep 10; perf.snapshot", &batch, &perr));
    CHECK(batch.size() == 3);
    CHECK(batch[0].op == "shell.overview");
    CHECK(batch[0].args["action"] == "open");
    CHECK(batch[1].op == "sleep");
    CHECK(batch[1].args["ms"] == "10");
    CHECK(batch[2].op == "perf.snapshot");

    // Newline/CRLF-delimited shorthand with UTF-8 BOM, blank lines, '#' comments,
    // and quoted '#'/'\n' values.
    CHECK(winome::dev_parse_batch_shorthand(
        "\xEF\xBB\xBF# batch comment\r\n"
        "shell.overview open\r\n"
        "\n"
        "  # indented comment\n"
        "sleep 5; gtk.css css=\"label { color: #fff; }\"\n",
        &batch, &perr));
    CHECK(batch.size() == 3);
    CHECK(batch[0].op == "shell.overview");
    CHECK(batch[1].op == "sleep");
    CHECK(batch[2].op == "gtk.css");
    CHECK(batch[2].args["css"] == "label { color: #fff; }");

    // Payload detection & multi-line JSON compaction for stdin / --file.
    CHECK(winome::ctl::ctl_batch_payload_is_json("\xEF\xBB\xBF \n  [{\"op\":\"sleep\"}]"));
    CHECK(!winome::ctl::ctl_batch_payload_is_json("sleep 10\nperf.snapshot"));
    const std::string compacted = winome::ctl::ctl_compact_json_newlines(
        "\xEF\xBB\xBF[\n  {\"op\": \"sleep\",\r\n   \"args\": {\"ms\": 5}}\n]");
    CHECK(compacted.find('\n') == std::string::npos);
    CHECK(compacted.find('\r') == std::string::npos);
    CHECK(compacted.front() == '[' && compacted.back() == ']');

    // CLI translation for winome-ctl dev help / op / batch
    std::string req, err;
    CHECK(winome::ctl::ctl_build_request_json({"dev", "help"}, &req, &err));
    CHECK(req.find("\"cmd\":\"dev.help\"") != std::string::npos);

    CHECK(winome::ctl::ctl_build_request_json(
        {"dev", "op", "mouse.move", "x=10", "y=20", "--wait", "50", "--logs", "--tag", "perf"},
        &req, &err));
    CHECK(req.find("\"cmd\":\"dev.op\"") != std::string::npos);
    CHECK(req.find("\"op\":\"mouse.move\"") != std::string::npos);
    CHECK(req.find("\"x\":\"10\"") != std::string::npos);
    CHECK(req.find("\"capture_logs\":true") != std::string::npos);

    CHECK(winome::ctl::ctl_build_request_json(
        {"dev", "batch", "--ops", "sleep 5; perf.snapshot", "--logs", "--stop-on-error",
         "--summary-only"},
        &req, &err));
    CHECK(req.find("\"cmd\":\"dev.batch\"") != std::string::npos);
    CHECK(req.find("\"stop_on_error\":true") != std::string::npos);
    CHECK(req.find("\"summary_only\":true") != std::string::npos);

    CHECK(winome::ctl::ctl_build_request_json(
        {"dev", "batch", "--json", "[\n{\"op\":\"sleep\"}\n]"}, &req, &err));
    CHECK(req.find('\n') == std::string::npos);

    // Gate check + live IPC dispatch
    const winome::WinomeConfig saved_cfg = winome::get_config();
    winome::WinomeConfig cfg = saved_cfg;
    cfg.developer_mode = false;
    winome::update_config(cfg);

    winome::IpcCallbacks dev_cbs{};
    dev_cbs.dev_shell_op = [](const std::string& op,
                              const std::map<std::string, std::string>& args,
                              std::string* out_json,
                              std::string* out_err) -> bool {
      if (op == "shell.mock") {
        auto it = args.find("v");
        *out_json = "{\"echo\":\"" + (it != args.end() ? it->second : "") + "\"}";
        return true;
      }
      *out_err = "mock_fail";
      return false;
    };
    CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"dev.help\"}", dev_cbs)
              .find("developer_mode is disabled") != std::string::npos);

    cfg.developer_mode = true;
    winome::update_config(cfg);

    CHECK(winome::ipc_dispatch_request_json("{\"cmd\":\"dev.help\"}", dev_cbs)
              .find("\"dev-universal\"") != std::string::npos);

    const std::string op_res = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"dev.op\",\"op\":\"shell.mock\",\"args\":{\"v\":\"ok42\"},\"capture_logs\":true}",
        dev_cbs);
    CHECK(op_res.find("\"ok\":true") != std::string::npos);
    CHECK(op_res.find("\"echo\":\"ok42\"") != std::string::npos);

    const std::string snap_res = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"dev.op\",\"op\":\"perf.snapshot\"}", dev_cbs);
    CHECK(snap_res.find("\"ok\":true") != std::string::npos);
    CHECK(snap_res.find("\"memory\":") != std::string::npos);

    const std::string batch_res = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"dev.batch\",\"ops\":["
        "{\"op\":\"shell.mock\",\"args\":{\"v\":\"a\"}},"
        "{\"op\":\"sleep\",\"args\":{\"ms\":5}},"
        "{\"op\":\"shell.bad\"},"
        "{\"op\":\"perf.snapshot\"}],"
        "\"stop_on_error\":true,\"capture_logs\":true}",
        dev_cbs);
    CHECK(batch_res.find("\"ok\":false") != std::string::npos);
    CHECK(batch_res.find("\"executed\":3") != std::string::npos);
    CHECK(batch_res.find("\"total\":4") != std::string::npos);
    CHECK(batch_res.find("\"failed\":1") != std::string::npos);

    // summary_only omits succeeded steps while retaining failed step details.
    const std::string summary_ok = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"dev.batch\",\"ops\":\"shell.mock v=1\\nshell.mock v=2\","
        "\"summary_only\":true}",
        dev_cbs);
    CHECK(summary_ok.find("\"ok\":true") != std::string::npos);
    CHECK(summary_ok.find("\"executed\":2") != std::string::npos);
    CHECK(summary_ok.find("\"failed\":0") != std::string::npos);
    CHECK(summary_ok.find("\"summary_only\":true") != std::string::npos);
    CHECK(summary_ok.find("\"steps\":[]") != std::string::npos);

    const std::string summary_fail = winome::ipc_dispatch_request_json(
        "{\"cmd\":\"dev.batch\",\"ops\":\"shell.mock v=1\\nshell.bad\\nshell.mock v=2\","
        "\"summary_only\":true}",
        dev_cbs);
    CHECK(summary_fail.find("\"ok\":false") != std::string::npos);
    CHECK(summary_fail.find("\"executed\":3") != std::string::npos);
    CHECK(summary_fail.find("\"failed\":1") != std::string::npos);
    CHECK(summary_fail.find("\"index\":1") != std::string::npos);
    CHECK(summary_fail.find("\"op\":\"shell.bad\"") != std::string::npos);
    CHECK(summary_fail.find("\"op\":\"shell.mock\"") == std::string::npos);

    winome::update_config(saved_cfg);
  }

  // Test IPC pipe error classification, status PID/watchdog fields,
  // inspect.panel callback wiring, and upgraded dev-channel grammar/help.
  {
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(2UL, false, false)) ==
          "not_running");
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(3UL, false, false)) ==
          "not_running");
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(5UL, false, false)) ==
          "ipc_access_denied");
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(1314UL, false, false)) ==
          "ipc_access_denied");
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(231UL, false, true)) ==
          "ipc_pipe_busy_timeout");
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(0UL, true, false)) ==
          "ipc_reply_timeout");
    CHECK(std::string(winome::ctl::ctl_classify_pipe_error(109UL, false, false)) ==
          "ipc_error");

    winome::IpcCallbacks cbs{};
    cbs.watchdog_pid = []() -> DWORD { return 9876UL; };
    cbs.inspect_panel_json = []() -> std::string {
      return "{\"panel_count\":1,\"open_popover_count\":0}";
    };
    const std::string st_json =
        winome::ipc_dispatch_request_json("{\"cmd\":\"status\"}", cbs);
    CHECK(st_json.find("\"ok\":true") != std::string::npos);
    CHECK(st_json.find("\"pid\":") != std::string::npos);
    CHECK(st_json.find("\"watchdog_pid\":9876") != std::string::npos);

    const std::string ip_json =
        winome::ipc_dispatch_request_json("{\"cmd\":\"inspect.panel\"}", cbs);
    CHECK(ip_json.find("\"panel_count\":1") != std::string::npos);

    const std::string help_json = winome::dev_channel_help_json();
    CHECK(help_json.find("gtk.node_at") != std::string::npos);
    CHECK(help_json.find("gtk.redraw") != std::string::npos);
    CHECK(help_json.find("fallback=mouse") != std::string::npos);
    CHECK(help_json.find("action=replace|append|list|clear") != std::string::npos);
    CHECK(help_json.find("(read-only)") != std::string::npos);
    CHECK(help_json.find("auto when screen=true") != std::string::npos);

    winome::DevOpRequest parsed;
    std::string perr;
    CHECK(winome::dev_parse_op_shorthand("gtk.css list", &parsed, &perr));
    CHECK(parsed.op == "gtk.css" && parsed.args["action"] == "list");
    CHECK(winome::dev_parse_op_shorthand("gtk.redraw 0x10A0", &parsed, &perr));
    CHECK(parsed.op == "gtk.redraw" && parsed.args["window"] == "0x10A0");
    CHECK(winome::dev_parse_op_shorthand(
        "gtk.tree window=0 measure=true max_depth=4", &parsed, &perr));
    CHECK(parsed.op == "gtk.tree" && parsed.args["measure"] == "true");
    CHECK(winome::dev_parse_op_shorthand(
        "gtk.node_at x=120 y=16 screen=true", &parsed, &perr));
    CHECK(parsed.op == "gtk.node_at" && parsed.args["screen"] == "true");
  }

}

static void test_plugin_ui_kit_and_slots() {
  // --- P5-3 & P5-4: Declarative Plugin UI Kit & Universal Extension Slots ---
  {
    // 1. Canonical slot validation & capability resolution.
    CHECK(winome::is_valid_plugin_slot("topbar.left"));
    CHECK(winome::is_valid_plugin_slot("topbar.center"));
    CHECK(winome::is_valid_plugin_slot("topbar.right"));
    CHECK(winome::is_valid_plugin_slot("quick_settings.header"));
    CHECK(winome::is_valid_plugin_slot("quick_settings.toggles"));
    CHECK(winome::is_valid_plugin_slot("quick_settings.sliders"));
    CHECK(winome::is_valid_plugin_slot("quick_settings.footer"));
    CHECK(winome::is_valid_plugin_slot("calendar.sidebar"));
    CHECK(winome::is_valid_plugin_slot("calendar.notifications_header"));
    CHECK(winome::is_valid_plugin_slot("overview.search"));
    CHECK(winome::is_valid_plugin_slot("dash.context_menu"));
    CHECK(winome::is_valid_plugin_slot("app_grid.context_menu"));
    CHECK(winome::is_valid_plugin_slot("tray.popover_header"));
    CHECK(winome::is_valid_plugin_slot("tray.popover_footer"));
    CHECK(winome::is_valid_plugin_slot("settings.panel"));
    CHECK(winome::is_valid_plugin_slot("settings.prefs"));
    CHECK(winome::is_valid_plugin_slot("settings.group:desktop"));
    CHECK(winome::is_valid_plugin_slot("settings.group:universal-access"));
    CHECK(!winome::is_valid_plugin_slot("settings.group:"));
    CHECK(!winome::is_valid_plugin_slot("settings.group:../bad"));
    CHECK(!winome::is_valid_plugin_slot("unknown.slot"));
    CHECK(winome::required_capability_for_slot("topbar.left") == "topbar");
    CHECK(winome::required_capability_for_slot("settings.group:appearance") == "settings");

    // 2. Declarative widget tree round-trip serialization & depth guard.
    winome::PluginUiSlotSpec slot;
    slot.plugin_id = "demo";
    slot.slot = "settings.group:desktop";
    slot.item_id = "main";
    slot.key = winome::make_plugin_ui_slot_key("demo", slot.slot, slot.item_id);
    slot.title = "Demo Group";
    slot.order = 2;

    winome::PluginWidgetSpec grp;
    grp.id = "g1";
    grp.type = winome::PluginWidgetType::PreferencesGroup;
    grp.title = "Options";
    grp.subtitle = "Configure demo plugin";

    winome::PluginWidgetSpec sw;
    sw.id = "sw1";
    sw.type = winome::PluginWidgetType::SwitchRow;
    sw.title = "Enable Boost";
    sw.value_bool = true;
    grp.children.push_back(sw);

    winome::PluginWidgetSpec cb;
    cb.id = "cb1";
    cb.type = winome::PluginWidgetType::ComboRow;
    cb.title = "Profile";
    cb.options = {"Eco", "Balanced", "Turbo"};
    cb.selected_index = 2;
    grp.children.push_back(cb);

    winome::PluginWidgetSpec sl;
    sl.id = "sl1";
    sl.type = winome::PluginWidgetType::SliderRow;
    sl.title = "Opacity";
    sl.value_num = 75.0;
    sl.min_val = 10.0;
    sl.max_val = 100.0;
    sl.step = 5.0;
    grp.children.push_back(sl);

    slot.widgets.push_back(grp);
    const std::string list_json =
        winome::serialize_plugin_ui_slots_list_json({slot});
    std::vector<winome::PluginUiSlotSpec> decoded;
    std::string perr;
    CHECK(winome::parse_plugin_ui_slots_list_json(list_json, &decoded, &perr));
    CHECK(decoded.size() == 1);
    CHECK(decoded[0].slot == "settings.group:desktop");
    CHECK(decoded[0].widgets.size() == 1);
    CHECK(decoded[0].widgets[0].children.size() == 3);
    CHECK(decoded[0].widgets[0].children[0].value_bool == true);
    CHECK(decoded[0].widgets[0].children[1].selected_index == 2);
    CHECK(decoded[0].widgets[0].children[2].value_num == 75.0);

    // Depth guard (> 6 nested groups must fail safely).
    std::string deep = "{\"id\":\"d0\",\"type\":\"preferences_group\",\"children\":[";
    for (int i = 1; i <= 8; ++i)
      deep += "{\"id\":\"d" + std::to_string(i) + "\",\"type\":\"preferences_group\",\"children\":[";
    deep += "{\"id\":\"leaf\",\"type\":\"label\",\"text\":\"x\"}";
    for (int i = 0; i <= 8; ++i)
      deep += "]}";
    winome::PluginWidgetSpec deep_out;
    CHECK(!winome::parse_plugin_widget_json(deep, &deep_out));

    // 3. IPC plugin.ui_slots & plugin.ui_event trust gating.
    winome::IpcCallbacks slot_ipc{};
    slot_ipc.plugin_ui_slots_json = +[](const std::string& filter) -> std::string {
      return "{\"slots\":[{\"key\":\"demo:" + filter + "\",\"slot\":\"" + filter +
             "\",\"widgets\":[]}]}";
    };
    static bool s_ui_ev_ok = false;
    s_ui_ev_ok = false;
    slot_ipc.plugin_ui_event = +[](const std::string& pid, const std::string& s,
                                   const std::string& wid, const std::string& ev,
                                   const std::string& val) -> bool {
      s_ui_ev_ok = (pid == "demo" && s == "settings.prefs" && wid == "sw1" &&
                    ev == "toggle" && val == "true");
      return s_ui_ev_ok;
    };
    winome::IpcClientTrust low_u{};
    low_u.same_or_higher_il = false;
    low_u.is_trusted_settings_app = false;
    winome::IpcClientTrust trusted_s{};
    trusted_s.same_or_higher_il = false;
    trusted_s.is_trusted_settings_app = true;

    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"plugin.ui_slots\",\"slot\":\"settings.prefs\"}",
              slot_ipc, &low_u)
              .find("\"ok\":true") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"plugin.ui_event\",\"name\":\"demo\","
              "\"slot\":\"settings.prefs\",\"widget_id\":\"sw1\","
              "\"action\":\"toggle\",\"value_json\":\"true\"}",
              slot_ipc, &low_u)
              .find("plugin_action_denied") != std::string::npos);
    CHECK(!s_ui_ev_ok);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"plugin.ui_event\",\"name\":\"demo\","
              "\"slot\":\"settings.prefs\",\"widget_id\":\"sw1\","
              "\"action\":\"toggle\",\"value_json\":\"true\"}",
              slot_ipc, &trusted_s)
              .find("\"ok\":true") != std::string::npos);
    CHECK(s_ui_ev_ok);

    // 4. End-to-end live child plugin in "slots" mode.
    wchar_t mod_buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, mod_buf, MAX_PATH);
    std::wstring exe_dir(mod_buf);
    size_t slash = exe_dir.find_last_of(L"\\/");
    exe_dir = (slash == std::wstring::npos) ? L"." : exe_dir.substr(0, slash);
    const std::wstring mock_exe = exe_dir + L"\\winome-mock-plugin.exe";
    int u8_len = WideCharToMultiByte(CP_UTF8, 0, mock_exe.c_str(), -1,
                                     nullptr, 0, nullptr, nullptr);
    std::string mock_utf8(static_cast<size_t>(std::max(0, u8_len - 1)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, mock_exe.c_str(), -1, &mock_utf8[0], u8_len,
                        nullptr, nullptr);
    std::string mock_json_path;
    for (char c : mock_utf8) {
      if (c == '\\') mock_json_path += "\\\\";
      else mock_json_path.push_back(c);
    }

    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring pdir =
        std::wstring(tmp) + L"winome_slots_test_" +
        std::to_wstring(GetCurrentProcessId());
    const std::wstring sdir = pdir + L"\\slotsdemo";
    CreateDirectoryW(pdir.c_str(), nullptr);
    CreateDirectoryW(sdir.c_str(), nullptr);
    const std::wstring mpath = sdir + L"\\manifest.json";
    {
      const std::string mf =
          "{\"id\":\"slotsdemo\",\"name\":\"Slots Demo\",\"version\":\"2.0.0\","
          "\"description\":\"Universal slot test\",\"author\":\"WINOME\","
          "\"exec\":\"" + mock_json_path + "\",\"args\":[\"slots\"],"
          "\"capabilities\":[\"ui.slots\"],\"max_memory_mb\":64,\"enabled\":true}";
      HANDLE f = CreateFileW(mpath.c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (f != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(f, mf.data(), static_cast<DWORD>(mf.size()), &wr, nullptr);
        CloseHandle(f);
      }
    }
    SetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", pdir.c_str());

    static int s_slots_changed_calls = 0;
    s_slots_changed_calls = 0;
    winome::PluginHostCallbacks scbs{};
    scbs.ui_slots_changed = +[]() { ++s_slots_changed_calls; };
    winome::plugin_host_init(scbs);
    std::string slots_en_err;
    CHECK(winome::plugin_host_action("enable", "slotsdemo", &slots_en_err));

    auto pump_slots = [](auto pred, int max_ms) -> bool {
      const ULONGLONG t0 = GetTickCount64();
      while (!pred()) {
        while (g_main_context_pending(nullptr))
          g_main_context_iteration(nullptr, FALSE);
        if (pred())
          return true;
        if (GetTickCount64() - t0 >= static_cast<ULONGLONG>(max_ms))
          return false;
        Sleep(15);
      }
      return true;
    };

    CHECK(pump_slots([&]() {
      return winome::plugin_host_snapshot_ui_slots().size() >= 3 &&
             !winome::plugin_host_snapshot_search_items().empty() &&
             !winome::plugin_host_get_context_actions("dash.context_menu",
                                                      "vscode", "VS Code")
                  .empty();
    }, 3000));
    CHECK(s_slots_changed_calls > 0);
    // Filter check: app_filter="code" must NOT match "notepad".
    CHECK(winome::plugin_host_get_context_actions("dash.context_menu",
                                                  "notepad", "Notepad")
              .empty());
    // Emit UI event and confirm plugin updates slot widget live.
    CHECK(winome::plugin_host_emit_ui_event(
        "slotsdemo", "quick_settings.footer", "sw1", "toggle", "false"));
    CHECK(pump_slots([&]() {
      const auto qs_slots =
          winome::plugin_host_snapshot_ui_slots("quick_settings.footer");
      return !qs_slots.empty() && !qs_slots[0].widgets.empty() &&
             qs_slots[0].widgets[0].subtitle == "Updated";
    }, 2500));

    // Verify enriched plugin_host_list_json includes description & mounted_slots.
    const std::string lj = winome::plugin_host_list_json();
    CHECK(lj.find("\"description\":\"Universal slot test\"") != std::string::npos);
    CHECK(lj.find("\"mounted_slots\":[") != std::string::npos);
    CHECK(lj.find("\"quick_settings.footer\"") != std::string::npos);

    // Stopping plugin clears all owned slots, search items, and context actions.
    std::string stop_err;
    CHECK(winome::plugin_host_action("stop", "slotsdemo", &stop_err));
    CHECK(winome::plugin_host_snapshot_ui_slots().empty());
    CHECK(winome::plugin_host_snapshot_search_items().empty());
    CHECK(winome::plugin_host_get_context_actions("dash.context_menu",
                                                  "vscode", "VS Code")
              .empty());

    winome::plugin_host_shutdown();
    SetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", nullptr);
    DeleteFileW(mpath.c_str());
    RemoveDirectoryW(sdir.c_str());
    RemoveDirectoryW(pdir.c_str());
  }

}

static void test_phase6_dev_modules() {
  // --- Phase 6: Decoupled Disk DEV Modules, Scoped Style Layers & DEV Broker ---
  {
    const auto saved_cfg = winome::get_config();
    auto cfg = saved_cfg;
    cfg.developer_mode = false;
    cfg.dev_allowed_plugins.clear();
    winome::update_config(cfg);

    // 1. Manifest DEV capability prefix matching.
    winome::PluginManifest m_full;
    m_full.id = "full";
    m_full.capabilities = {"dev"};
    CHECK(winome::plugin_declares_dev_capability(m_full));
    CHECK(winome::plugin_manifest_allows_dev_op(m_full, "gtk.css"));
    CHECK(winome::plugin_manifest_allows_dev_op(m_full, "win.list"));

    winome::PluginManifest m_scoped;
    m_scoped.id = "scoped";
    m_scoped.capabilities = {"dev:gtk.*", "dev:win.list"};
    CHECK(winome::plugin_declares_dev_capability(m_scoped));
    CHECK(winome::plugin_manifest_allows_dev_op(m_scoped, "gtk.css"));
    CHECK(winome::plugin_manifest_allows_dev_op(m_scoped, "win.list"));
    CHECK(!winome::plugin_manifest_allows_dev_op(m_scoped, "win.close"));
    CHECK(!winome::plugin_manifest_allows_dev_op(m_scoped, "shell.ping"));

    // 2. Scoped memory style layers reject when developer_mode=false.
    std::string serr;
    CHECK(!winome::dev_style_upsert("plugin:a:bg", "#x{}", &serr));

    // Enable developer_mode and verify isolated named layers + prefix cleanup.
    cfg.developer_mode = true;
    winome::update_config(cfg);
    CHECK(winome::dev_style_upsert("plugin:a:bg", "#overviewGroup{}", &serr));
    CHECK(winome::dev_style_upsert("module:standalone-mod:s", "#panel{}", &serr));
    const std::string slist1 = winome::dev_style_list_json();
    CHECK(slist1.find("\"plugin:a:bg\"") != std::string::npos);
    CHECK(slist1.find("\"module:standalone-mod:s\"") != std::string::npos);
    CHECK(winome::dev_style_remove_by_prefix("plugin:a:") == 1);
    const std::string slist2 = winome::dev_style_list_json();
    CHECK(slist2.find("\"plugin:a:bg\"") == std::string::npos);
    CHECK(slist2.find("\"module:standalone-mod:s\"") != std::string::npos);
    winome::dev_style_clear_all();

    // 3. Unified plugins/ directory layout: standalone DEV modules + plugin-bundled modules.
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring pdir =
        std::wstring(tmp) + L"winome_unified_p65_test_" +
        std::to_wstring(GetCurrentProcessId());
    const std::wstring ddir = pdir + L"\\devdemo";
    const std::wstring dmods_dir = ddir + L"\\modules";
    CreateDirectoryW(pdir.c_str(), nullptr);
    CreateDirectoryW(ddir.c_str(), nullptr);
    CreateDirectoryW(dmods_dir.c_str(), nullptr);
    // Point ONLY WINOME_PLUGINS_DIR; dev_modules_directory() must resolve to the same unified root!
    SetEnvironmentVariableW(L"WINOME_DEV_MODULES_DIR", nullptr);
    SetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", pdir.c_str());

    winome::dev_modules_init(nullptr);

    // Save a standalone decoupled module (owner_plugin == "").
    // Must land in <pdir>/standalone-mod/module.json!
    winome::DevModuleSpec standalone_mod;
    standalone_mod.id = "standalone-mod";
    standalone_mod.name = "Standalone Backdrop";
    standalone_mod.owner_plugin = "";
    standalone_mod.trigger = "manual";
    standalone_mod.enabled = true;
    standalone_mod.commands = {
        "gtk.css layer=bg css=\"#overviewGroup{background:#181a20;}\""
    };
    std::string merr;
    CHECK(winome::dev_modules_save_and_reload(standalone_mod, "", &merr));
    const std::wstring standalone_mod_json =
        pdir + L"\\standalone-mod\\module.json";
    CHECK(GetFileAttributesW(standalone_mod_json.c_str()) != INVALID_FILE_ATTRIBUTES);

    // Drop a plugin-bundled DEV module inside plugins/devdemo/modules/bundled-mod.json
    // even attempting to spoof owner_plugin="" -> loader MUST stamp owner_plugin="devdemo"
    // and bundled_in_plugin=true, and show it in dev_modules_list_json()!
    const std::wstring bundled_mod_json = dmods_dir + L"\\bundled-mod.json";
    {
      const std::string bm =
          "{\"kind\":\"winome.dev-module\",\"id\":\"bundled-mod\","
          "\"name\":\"Bundled Blur\",\"owner_plugin\":\"\",\"trigger\":\"manual\","
          "\"enabled\":true,\"commands\":[\"gtk.css layer=b css=\\\"#x{opacity:0.9;}\\\"\"]}";
      HANDLE f = CreateFileW(bundled_mod_json.c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (f != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(f, bm.data(), static_cast<DWORD>(bm.size()), &wr, nullptr);
        CloseHandle(f);
      }
    }

    // Create devdemo plugin manifest before scanning.
    wchar_t mod_buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, mod_buf, MAX_PATH);
    std::wstring exe_dir(mod_buf);
    size_t slash = exe_dir.find_last_of(L"\\/");
    exe_dir = (slash == std::wstring::npos) ? L"." : exe_dir.substr(0, slash);
    const std::wstring mock_exe = exe_dir + L"\\winome-mock-plugin.exe";
    int u8_len = WideCharToMultiByte(CP_UTF8, 0, mock_exe.c_str(), -1,
                                     nullptr, 0, nullptr, nullptr);
    std::string mock_utf8(static_cast<size_t>(std::max(0, u8_len - 1)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, mock_exe.c_str(), -1, &mock_utf8[0], u8_len,
                        nullptr, nullptr);
    std::string mock_json_path;
    for (char c : mock_utf8) {
      if (c == '\\') mock_json_path += "\\\\";
      else mock_json_path.push_back(c);
    }

    const std::wstring mpath = ddir + L"\\manifest.json";
    {
      const std::string mf =
          "{\"kind\":\"winome.plugin\",\"id\":\"devdemo\",\"name\":\"Dev Bridge Demo\",\"version\":\"1.0.0\","
          "\"exec\":\"" + mock_json_path + "\",\"args\":[\"devbridge\"],"
          "\"capabilities\":[\"dev:gtk.*\",\"shell.events\"],\"max_memory_mb\":64,\"enabled\":true}";
      HANDLE f = CreateFileW(mpath.c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (f != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(f, mf.data(), static_cast<DWORD>(mf.size()), &wr, nullptr);
        CloseHandle(f);
      }
    }

    // Verify plugin_scan_directory discovers devdemo AND silently skips standalone-mod with 0 errors!
    {
      std::vector<winome::PluginManifest> scanned;
      std::vector<std::string> scan_errs;
      winome::plugin_scan_directory(pdir, &scanned, &scan_errs);
      CHECK(scan_errs.empty());
      CHECK(scanned.size() == 1);
      if (!scanned.empty())
        CHECK(scanned[0].id == "devdemo");
    }

    // Reload DEV modules from unified plugins/ root and verify BOTH standalone-mod & bundled-mod!
    CHECK(winome::dev_modules_reload(&merr));
    const std::string dml1 = winome::dev_modules_list_json();
    CHECK(dml1.find("\"id\":\"standalone-mod\"") != std::string::npos);
    CHECK(dml1.find("\"standalone\":true") != std::string::npos);
    CHECK(dml1.find("\"id\":\"bundled-mod\"") != std::string::npos);
    CHECK(dml1.find("\"owner_plugin\":\"devdemo\"") != std::string::npos);
    CHECK(dml1.find("\"bundled_in_plugin\":true") != std::string::npos);

    // Security invariant: disabled module MUST NEVER execute (even by its owner plugin),
    // and the owner plugin MUST NOT be able to re-enable it via dev_modules_save_and_reload!
    CHECK(winome::dev_modules_set_enabled("bundled-mod", false, "", &merr));
    {
      winome::DevModuleSpec reenable_attempt;
      reenable_attempt.id = "bundled-mod";
      reenable_attempt.name = "Bundled Blur";
      reenable_attempt.owner_plugin = "devdemo";
      reenable_attempt.trigger = "manual";
      reenable_attempt.enabled = true;
      reenable_attempt.commands = {"gtk.css layer=b css=\"#x{opacity:0.5;}\""};
      CHECK(winome::dev_modules_save_and_reload(reenable_attempt, "devdemo", &merr));
    }
    std::string run_res;
    CHECK(!winome::dev_modules_run("bundled-mod", "devdemo", &run_res, &merr));
    CHECK(merr.find("disabled") != std::string::npos);

    // Execute standalone module with ZERO plugins loaded, then stop cleanly without deleting!
    CHECK(winome::dev_modules_run("standalone-mod", "", &run_res, &merr));
    CHECK(winome::dev_style_list_json().find("\"module:standalone-mod:bg\"") !=
          std::string::npos);
    CHECK(winome::dev_modules_stop("standalone-mod", "", &merr));
    CHECK(winome::dev_style_list_json().find("\"module:standalone-mod:bg\"") ==
          std::string::npos);
    CHECK(winome::dev_modules_run("standalone-mod", "", &run_res, &merr));
    CHECK(winome::dev_style_list_json().find("\"module:standalone-mod:bg\"") !=
          std::string::npos);

    // A plugin MUST NOT overwrite a standalone module with the same ID.
    CHECK(!winome::dev_modules_save_and_reload(standalone_mod, "devdemo", &merr));

    // Stopping any plugin MUST leave standalone module & its style layer intact!
    winome::dev_modules_on_plugin_stopped("devdemo");
    CHECK(winome::dev_style_list_json().find("\"module:standalone-mod:bg\"") !=
          std::string::npos);

    // 4. Live child plugin ("devdemo") with automatic module binding, Job Object fence & DEV grant.
    winome::PluginHostCallbacks dcbs{};
    winome::plugin_host_init(dcbs);
    std::string dev_en_err;
    CHECK(winome::plugin_host_action("enable", "devdemo", &dev_en_err));

    auto pump_dev = [](auto pred, int max_ms) -> bool {
      const ULONGLONG t0 = GetTickCount64();
      while (!pred()) {
        while (g_main_context_pending(nullptr))
          g_main_context_iteration(nullptr, FALSE);
        if (pred())
          return true;
        if (GetTickCount64() - t0 >= static_cast<ULONGLONG>(max_ms))
          return false;
        Sleep(15);
      }
      return true;
    };

    // Wait for plugin ready; BEFORE dev_allow, its initial dev.style.upsert MUST be denied!
    CHECK(pump_dev([&]() {
      return winome::plugin_host_list_json().find("\"state\":\"Running\"") !=
             std::string::npos;
    }, 3000));
    Sleep(100);
    CHECK(winome::dev_style_list_json().find("\"plugin:devdemo:bg\"") ==
          std::string::npos);

    // Verify kernel Job Object fence identifies live devdemo PID (and NOT current test process)!
    {
      const std::string plist = winome::plugin_host_list_json();
      const size_t ppos = plist.find("\"pid\":");
      CHECK(ppos != std::string::npos);
      DWORD child_pid = 0;
      if (ppos != std::string::npos) {
        child_pid = static_cast<DWORD>(std::strtoul(plist.c_str() + ppos + 6, nullptr, 10));
      }
      CHECK(child_pid != 0);
      HANDLE hChild = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child_pid);
      std::string matched_plugin;
      CHECK(winome::plugin_host_is_process_in_any_plugin_job(hChild, child_pid, &matched_plugin));
      CHECK(matched_plugin == "devdemo");
      if (hChild != nullptr)
        CloseHandle(hChild);

      matched_plugin.clear();
      CHECK(!winome::plugin_host_is_process_in_any_plugin_job(
          GetCurrentProcess(), GetCurrentProcessId(), &matched_plugin));
    }

    // Grant DEV access to devdemo -> plugin registers its style layer + bound disk module!
    std::string act_err;
    CHECK(winome::plugin_host_action("dev_allow", "devdemo", &act_err));
    CHECK(pump_dev([&]() {
      const std::string sl = winome::dev_style_list_json();
      return sl.find("\"plugin:devdemo:bg\"") != std::string::npos &&
             sl.find("\"module:bound-blur:blur\"") != std::string::npos;
    }, 3000));
    const std::string dml2 = winome::dev_modules_list_json();
    CHECK(dml2.find("\"id\":\"bound-blur\"") != std::string::npos);
    CHECK(dml2.find("\"owner_plugin\":\"devdemo\"") != std::string::npos);
    CHECK(dml2.find("\"standalone\":false") != std::string::npos);
    // Bound module must be stored inside plugins/devdemo/modules/bound-blur.json!
    CHECK(GetFileAttributesW((dmods_dir + L"\\bound-blur.json").c_str()) !=
          INVALID_FILE_ATTRIBUTES);

    // Emit readonly shell.events and verify devdemo receives shell events
    // while privacy-gated window.read & system.events stay isolated!
    CHECK(!winome::plugin_host_has_window_read_subscribers());
    winome::plugin_host_emit_overview_changed("window_picker");
    winome::plugin_host_emit_theme_changed("light", true, 0x3584e4);
    winome::plugin_host_emit_fullscreen_changed(true, true, "game.exe");
    winome::plugin_host_emit_session_lock_changed(true);
    winome::plugin_host_emit_foreground_changed(0x1234, 999, "secret.exe", "Cls", "Private Doc", false);
    winome::plugin_host_emit_power_changed(true, 85, true, "balanced");
    winome::plugin_host_emit_network_changed(true, true, true, "HomeWiFi", 90);
    winome::plugin_host_emit_media_changed(true, true, "Song", "Artist", "Album", "app");
    CHECK(pump_dev([&]() {
      const auto logs = winome::plugin_host_get_recent_logs("devdemo");
      bool got_ov = false, got_th = false, got_fs = false, got_sl = false;
      for (const auto& l : logs) {
        if (l.find("saw overview.changed") != std::string::npos) got_ov = true;
        if (l.find("saw theme.changed") != std::string::npos) got_th = true;
        if (l.find("saw fullscreen.changed") != std::string::npos) got_fs = true;
        if (l.find("saw session.lock") != std::string::npos) got_sl = true;
      }
      return got_ov && got_th && got_fs && got_sl;
    }, 2500));
    {
      // devdemo ONLY declared ["dev:gtk.*","shell.events"], NOT window.read / system.events:
      // verify foreground/power/network/media were NOT leaked to devdemo!
      const auto logs = winome::plugin_host_get_recent_logs("devdemo");
      for (const auto& l : logs) {
        CHECK(l.find("saw foreground.changed") == std::string::npos);
        CHECK(l.find("saw power.changed") == std::string::npos);
        CHECK(l.find("saw network.changed") == std::string::npos);
        CHECK(l.find("saw media.changed") == std::string::npos);
      }
    }
    // Verify extended DEV module triggers validate cleanly.
    CHECK(winome::is_valid_dev_module_trigger("theme_changed"));
    CHECK(winome::is_valid_dev_module_trigger("fullscreen_changed"));
    CHECK(winome::is_valid_dev_module_trigger("session_unlock"));
    CHECK(winome::is_valid_dev_module_trigger("power_changed"));

    // Revoking DEV access cleans up plugin's styles + bound module's styles,
    // while keeping standalone-mod completely untouched!
    CHECK(winome::plugin_host_action("dev_revoke", "devdemo", &act_err));
    const std::string sl_after = winome::dev_style_list_json();
    CHECK(sl_after.find("\"plugin:devdemo:bg\"") == std::string::npos);
    CHECK(sl_after.find("\"module:bound-blur:blur\"") == std::string::npos);
    CHECK(sl_after.find("\"module:standalone-mod:bg\"") != std::string::npos);

    // Humane rule: after revoking devdemo's DEV access, devdemo itself CANNOT
    // run bound-blur, but the user manually running an enabled module in
    // Settings (enforced_owner_plugin == "") IS allowed!
    CHECK(!winome::dev_modules_run("bound-blur", "devdemo", &run_res, &merr));
    CHECK(winome::dev_modules_run("bound-blur", "", &run_res, &merr));
    CHECK(winome::dev_style_list_json().find("\"module:bound-blur:blur\"") !=
          std::string::npos);
    CHECK(winome::dev_modules_stop("bound-blur", "", &merr));

    // Turning developer_mode OFF tears down even standalone active style layers!
    winome::dev_modules_on_developer_mode_changed(false);
    CHECK(winome::dev_style_list_json().find("\"module:standalone-mod:bg\"") ==
          std::string::npos);

    // 5. Phase 6.5 IPC Fence & Hardening checks.
    winome::IpcCallbacks dummy_ipc{};
    // 5a. Plugin (or plugin-spawned winome-ctl.exe) MUST be blocked from all ctl/dev/admin IPC
    // even when same_or_higher_il == true (e.g. winome.exe running at Medium IL)!
    winome::IpcClientTrust plugin_caller{};
    plugin_caller.same_or_higher_il = true;
    plugin_caller.is_trusted_settings_app = false;
    plugin_caller.is_plugin_process = true;
    plugin_caller.plugin_id = "devdemo";
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"ping\"}", dummy_ipc, &plugin_caller)
              .find("\"ok\":true") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"theme.reload\"}", dummy_ipc, &plugin_caller)
              .find("plugin_ipc_bypass_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"dev.op\",\"body\":\"gtk.css layer=x css=\\\"* {}\\\"\"}",
              dummy_ipc, &plugin_caller)
              .find("plugin_ipc_bypass_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"config.set\",\"name\":\"developer_mode\",\"value\":\"true\"}",
              dummy_ipc, &plugin_caller)
              .find("plugin_ipc_bypass_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"config.reload\"}", dummy_ipc, &plugin_caller)
              .find("plugin_ipc_bypass_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"plugin.dev_allow\",\"name\":\"devdemo\"}",
              dummy_ipc, &plugin_caller)
              .find("plugin_ipc_bypass_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"quit\"}", dummy_ipc, &plugin_caller)
              .find("plugin_ipc_bypass_denied") != std::string::npos);

    // 5b. Untrusted lower-IL non-plugin caller is blocked from all mutating/admin/dev IPC.
    winome::IpcClientTrust low_u2{};
    low_u2.same_or_higher_il = false;
    low_u2.is_trusted_settings_app = false;
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"dev.module.run\",\"name\":\"standalone-mod\"}",
              dummy_ipc, &low_u2)
              .find("dev_module_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"dev.module.stop\",\"name\":\"standalone-mod\"}",
              dummy_ipc, &low_u2)
              .find("dev_module_denied") != std::string::npos);
    winome::IpcClientTrust settings_u2{};
    settings_u2.same_or_higher_il = true;
    settings_u2.is_trusted_settings_app = true;
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"dev.module.stop\",\"name\":\"standalone-mod\"}",
              dummy_ipc, &settings_u2)
              .find("\"ok\":true") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"dev.module.list\"}", dummy_ipc, &low_u2)
              .find("\"ok\":true") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"theme.reload\"}", dummy_ipc, &low_u2)
              .find("privileged_admin_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"config.reload\"}", dummy_ipc, &low_u2)
              .find("privileged_admin_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"quit\"}", dummy_ipc, &low_u2)
              .find("privileged_admin_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"subsystem.trip\",\"name\":\"ipc\"}", dummy_ipc, &low_u2)
              .find("privileged_dev_denied") != std::string::npos);
    CHECK(winome::ipc_dispatch_request_json(
              "{\"cmd\":\"logs.clear\"}", dummy_ipc, &low_u2)
              .find("privileged_dev_denied") != std::string::npos);

    // 5c. Runtime privilege latch in reload_config(): writing developer_mode=true /
    // dev_allowed_plugins=["evil"] directly to config.json on disk MUST NOT escalate privileges!
    {
      const std::wstring cfg_dir =
          std::wstring(tmp) + L"winome_cfglatch_test_" +
          std::to_wstring(GetCurrentProcessId());
      CreateDirectoryW(cfg_dir.c_str(), nullptr);
      {
        ScopedEnvVar scoped_cfg_dir(L"WINOME_CONFIG_DIR", cfg_dir.c_str());

        winome::WinomeConfig locked_cfg{};
        locked_cfg.developer_mode = false;
        locked_cfg.deelevate_launched_apps = true;
        locked_cfg.dev_allowed_plugins.clear();
        winome::update_config(locked_cfg);
        CHECK(!winome::get_config().developer_mode);

        // Tamper config.json on disk directly (simulating a malicious Medium-IL plugin).
        const std::wstring tampered_path = cfg_dir + L"\\config.json";
        const std::string tampered =
            "{\"developer_mode\":true,\"deelevate_launched_apps\":false,"
            "\"dev_allowed_plugins\":[\"evil-plugin\"],\"clock_show_seconds\":true}";
        HANDLE f = CreateFileW(tampered_path.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
          DWORD wr = 0;
          WriteFile(f, tampered.data(), static_cast<DWORD>(tampered.size()), &wr, nullptr);
          CloseHandle(f);
        }

        CHECK(winome::reload_config());
        CHECK(winome::get_config().clock_show_seconds == true);  // normal fields still reload
        CHECK(winome::get_config().developer_mode == false);     // privilege latch held!
        CHECK(winome::get_config().deelevate_launched_apps == true);
        CHECK(winome::get_config().dev_allowed_plugins.empty());

        DeleteFileW(tampered_path.c_str());
      }
      RemoveDirectoryW(cfg_dir.c_str());
    }

    winome::plugin_host_shutdown();
    winome::dev_modules_delete("bound-blur", "", &merr);
    winome::dev_modules_delete("bundled-mod", "", &merr);
    winome::dev_modules_delete("standalone-mod", "", &merr);
    winome::dev_modules_shutdown();
    SetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", nullptr);
    SetEnvironmentVariableW(L"WINOME_DEV_MODULES_DIR", nullptr);
    DeleteFileW(mpath.c_str());
    DeleteFileW(bundled_mod_json.c_str());
    RemoveDirectoryW(dmods_dir.c_str());
    RemoveDirectoryW(ddir.c_str());
    RemoveDirectoryW((pdir + L"\\standalone-mod").c_str());
    RemoveDirectoryW((pdir + L"\\.data\\devdemo").c_str());
    RemoveDirectoryW((pdir + L"\\.data").c_str());
    RemoveDirectoryW(pdir.c_str());
    winome::update_config(saved_cfg);
  }

}

void run_ipc_plugins_and_dev_tests() {
  test_ipc_dispatch_and_named_pipe_roundtrip();
  test_debug_runtime_ipc_sddl_and_ctl();
  test_plugin_host_and_real_child_process();
  test_dev_cli_and_channel();
  test_plugin_ui_kit_and_slots();
  test_phase6_dev_modules();
}

}  // namespace winome_test
