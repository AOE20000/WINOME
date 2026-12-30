// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "test-harness.h"

namespace winome_test {


static void test_worker_phases_0_to_3() {
  // --- Phase 0: Out-of-process worker protocol, SHM, and supervisor tests ---
  {
    // 1. Frame encode/decode (normal, multi-frame, partial, oversize error).
    std::string w1, w2;
    CHECK(winome::worker_frame_encode("{\"op\":\"ping\"}", &w1));
    CHECK(winome::worker_frame_encode("{\"ok\":true}", &w2));
    std::string stream = w1 + w2;
    std::string out1, out2;
    bool err = false;
    // Partial header/body yields 0 bytes consumed without error.
    CHECK(winome::worker_frame_decode_next(stream.data(), 3, &out1, &err) == 0);
    CHECK(!err);
    CHECK(winome::worker_frame_decode_next(stream.data(), w1.size() - 1, &out1, &err) == 0);
    CHECK(!err);
    const size_t c1 = winome::worker_frame_decode_next(stream.data(), stream.size(), &out1, &err);
    CHECK(c1 == w1.size() && !err && out1 == "{\"op\":\"ping\"}");
    const size_t c2 = winome::worker_frame_decode_next(
        stream.data() + c1, stream.size() - c1, &out2, &err);
    CHECK(c2 == w2.size() && !err && out2 == "{\"ok\":true}");

    // Oversized frame header flags error immediately.
    const uint8_t bad_hdr[4] = {0xFF, 0xFF, 0xFF, 0x7F};
    CHECK(winome::worker_frame_decode_next(
              reinterpret_cast<const char*>(bad_hdr), 4, &out1, &err) == 0);
    CHECK(err);

    // 2. Zero-dependency JSON helpers.
    const std::string sample =
        "{\"type\":\"resp\",\"id\":42,\"ok\":true,\"neg\":-7,\"rtt\":1.25,"
        "\"msg\":\"hi\\n\\\"winome\\\"\",\"data\":{\"nested\":[1,2]}}";
    std::string s_val, raw_val;
    uint64_t u_val = 0;
    int64_t i_val = 0;
    double d_val = 0.0;
    bool b_val = false;
    CHECK(winome::worker_json_get_string(sample, "type", &s_val) && s_val == "resp");
    CHECK(winome::worker_json_get_string(sample, "msg", &s_val) && s_val == "hi\n\"winome\"");
    CHECK(winome::worker_json_get_uint64(sample, "id", &u_val) && u_val == 42u);
    CHECK(winome::worker_json_get_int64(sample, "neg", &i_val) && i_val == -7);
    CHECK(winome::worker_json_get_double(sample, "rtt", &d_val) && std::fabs(d_val - 1.25) < 1e-6);
    CHECK(winome::worker_json_get_bool(sample, "ok", &b_val) && b_val);
    CHECK(winome::worker_json_get_raw(sample, "data", &raw_val) && raw_val == "{\"nested\":[1,2]}");

    // 3. Double-buffered Named Shared Memory roundtrip & unchanged-seq skip.
    const std::wstring shm_name =
        winome::worker_shm_name(GetCurrentProcessId(), "unit", "buf", 1);
    winome::WorkerShmDoubleBuffer writer;
    winome::WorkerShmDoubleBuffer reader;
    CHECK(writer.create(shm_name, 1024));
    CHECK(reader.open_read_only(shm_name));
    const std::vector<uint8_t> px1(16, 0xAB);
    uint64_t seq1 = 0;
    CHECK(writer.write(2, 2, 8, winome::WorkerPixelFormat::Rgba8,
                       px1.data(), static_cast<uint32_t>(px1.size()), 7, &seq1));
    CHECK(seq1 == 1);
    winome::WorkerShmFrame frame;
    uint64_t seen_seq = 0;
    bool unchanged = false;
    CHECK(reader.read(&frame, &seen_seq, &unchanged));
    CHECK(!unchanged && seen_seq == 1 && frame.width == 2 && frame.height == 2 &&
          frame.stride == 8 && frame.flags == 7 && frame.bytes == px1);
    // Reading again with same seen_seq skips copy cleanly.
    CHECK(!reader.read(&frame, &seen_seq, &unchanged));
    CHECK(unchanged);
    // Second write flips slot and advances seq.
    const std::vector<uint8_t> px2(16, 0x3C);
    uint64_t seq2 = 0;
    CHECK(writer.write(2, 2, 8, winome::WorkerPixelFormat::Bgra8,
                       px2.data(), static_cast<uint32_t>(px2.size()), 9, &seq2));
    CHECK(seq2 == 2);
    CHECK(reader.read(&frame, &seen_seq, &unchanged));
    CHECK(!unchanged && seen_seq == 2 &&
          frame.format == winome::WorkerPixelFormat::Bgra8 && frame.bytes == px2);
    reader.close();
    writer.close();

    // 4. End-to-end live winome-worker.exe tests (echo, events, SHM, crash
    //    auto-respawn, heartbeat hang-kill, and circuit-breaker trip/reset).
    const std::wstring worker_path = winome::resolve_worker_executable_path();
    CHECK(GetFileAttributesW(worker_path.c_str()) != INVALID_FILE_ATTRIBUTES);

    std::mutex ev_mu;
    std::condition_variable ev_cv;
    std::string last_ev_name, last_ev_data;

    std::mutex state_mu;
    std::vector<std::pair<winome::WorkerState, std::string>> state_log;

    winome::WorkerDomainConfig wcfg;
    wcfg.domain = "echo";
    wcfg.worker_exe_override = worker_path;
    wcfg.max_memory_mb = 64;
    wcfg.heartbeat_interval_ms = 120;
    wcfg.heartbeat_timeout_ms = 150;
    wcfg.max_missed_heartbeats = 2;
    wcfg.crash_trip_threshold = 3;
    wcfg.crash_trip_window_ms = 60000;
    wcfg.restart_backoff_base_ms = 50;
    wcfg.restart_backoff_max_ms = 200;
    wcfg.on_state_changed = [&](winome::WorkerState st, const std::string& detail) {
      std::lock_guard<std::mutex> lk(state_mu);
      state_log.emplace_back(st, detail);
    };
    wcfg.on_event = [&](const std::string& name, const std::string& data) {
      std::lock_guard<std::mutex> lk(ev_mu);
      last_ev_name = name;
      last_ev_data = data;
      ev_cv.notify_all();
    };

    winome::WorkerDomainClient client;
    CHECK(client.start(wcfg));
    CHECK(client.wait_until_running(4000));

    // Verify RPC echo + registry listing.
    std::string resp_data, resp_err;
    CHECK(client.request_sync("echo", "{\"msg\":\"hello-worker\"}", &resp_data, &resp_err, 2000));
    std::string echoed;
    CHECK(winome::worker_json_get_string(resp_data, "echo", &echoed) && echoed == "hello-worker");
    const std::string list_json = winome::worker_supervisor_list_json();
    CHECK(list_json.find("\"domain\":\"echo\"") != std::string::npos);

    // Slow primary-pipe RPC (>5x heartbeat interval) must NOT starve heartbeats
    // or trigger a false heartbeat_hang_timeout kill.
    const auto h_before_slow = client.health();
    CHECK(client.request_sync("echo", "{\"msg\":\"slow-ok\",\"sleep_ms\":750}",
                              &resp_data, &resp_err, 4000));
    CHECK(winome::worker_json_get_string(resp_data, "echo", &echoed) && echoed == "slow-ok");
    const auto h_after_slow = client.health();
    CHECK(h_after_slow.hang_kills == h_before_slow.hang_kills);
    CHECK(h_after_slow.generation == h_before_slow.generation);

    // Verify async event push from worker -> shell.
    CHECK(client.send_async("emit_event", "{\"event\":\"demo.tick\",\"value\":\"ok42\"}"));
    {
      std::unique_lock<std::mutex> lk(ev_mu);
      CHECK(ev_cv.wait_for(lk, std::chrono::milliseconds(2000),
                           [&] { return last_ev_name == "demo.tick"; }));
      std::string v;
      CHECK(winome::worker_json_get_string(last_ev_data, "value", &v) && v == "ok42");
    }

    // Verify cross-process SHM pixel transfer from worker -> shell.
    CHECK(client.request_sync("shm_write", "{\"width\":4,\"height\":4,\"fill\":119}",
                              &resp_data, &resp_err, 2000));
    std::string worker_shm_utf8;
    CHECK(winome::worker_json_get_string(resp_data, "shm_name", &worker_shm_utf8) &&
          !worker_shm_utf8.empty());
    std::wstring worker_shm_w(worker_shm_utf8.begin(), worker_shm_utf8.end());
    winome::WorkerShmDoubleBuffer cross_reader;
    CHECK(cross_reader.open_read_only(worker_shm_w));
    winome::WorkerShmFrame cross_frame;
    CHECK(cross_reader.read(&cross_frame));
    CHECK(cross_frame.width == 4 && cross_frame.height == 4 &&
          cross_frame.bytes.size() == 64 && cross_frame.bytes[0] == 119 &&
          cross_frame.bytes[63] == 119);
    cross_reader.close();

    // Verify automatic respawn after worker crash.
    const auto h_before_crash = client.health();
    CHECK(h_before_crash.pid != 0 && h_before_crash.generation == 1);
    (void)client.send_async("fault.crash", "{}");
    bool respawned_after_crash = false;
    for (int i = 0; i < 60; ++i) {
      Sleep(50);
      const auto h = client.health();
      if (h.state == winome::WorkerState::Running &&
          h.generation > h_before_crash.generation) {
        respawned_after_crash = true;
        break;
      }
    }
    CHECK(respawned_after_crash);
    CHECK(client.request_sync("echo", "{\"msg\":\"after-crash\"}", &resp_data, &resp_err, 2000));
    CHECK(winome::worker_json_get_string(resp_data, "echo", &echoed) && echoed == "after-crash");

    // Verify heartbeat hang detection kills frozen worker & respawns cleanly,
    // without emitting a duplicate empty-detail Restarting transition.
    {
      std::lock_guard<std::mutex> lk(state_mu);
      state_log.clear();
    }
    const auto h_before_hang = client.health();
    (void)client.send_async("fault.hang", "{}");
    bool recovered_from_hang = false;
    for (int i = 0; i < 80; ++i) {
      Sleep(50);
      const auto h = client.health();
      if (h.state == winome::WorkerState::Running &&
          h.generation > h_before_hang.generation && h.hang_kills >= 1) {
        recovered_from_hang = true;
        break;
      }
    }
    CHECK(recovered_from_hang);
    {
      std::lock_guard<std::mutex> lk(state_mu);
      int restarting_count = 0;
      bool had_empty_restarting = false;
      for (const auto& entry : state_log) {
        if (entry.first == winome::WorkerState::Restarting) {
          ++restarting_count;
          if (entry.second.empty())
            had_empty_restarting = true;
        }
      }
      CHECK(restarting_count == 1);
      CHECK(!had_empty_restarting);
    }
    CHECK(client.request_sync("echo", "{\"msg\":\"after-hang\"}", &resp_data, &resp_err, 2000));
    CHECK(winome::worker_json_get_string(resp_data, "echo", &echoed) && echoed == "after-hang");

    // Third fault inside 60s window trips the circuit breaker; reset_breaker() recovers.
    (void)client.send_async("fault.crash", "{}");
    bool tripped = false;
    for (int i = 0; i < 60; ++i) {
      Sleep(50);
      if (client.health().state == winome::WorkerState::Tripped) {
        tripped = true;
        break;
      }
    }
    CHECK(tripped);
    CHECK(client.reset_breaker());
    CHECK(client.wait_until_running(4000));
    CHECK(client.request_sync("echo", "{\"msg\":\"after-reset\"}", &resp_data, &resp_err, 2000));
    CHECK(winome::worker_json_get_string(resp_data, "echo", &echoed) && echoed == "after-reset");

    client.stop();
    CHECK(client.health().state == winome::WorkerState::Stopped);

    // Verify automatic circuit-breaker cooldown recovery when trip_cooldown_ms > 0.
    {
      winome::WorkerDomainConfig ccfg;
      ccfg.domain = "echo";
      ccfg.worker_exe_override = winome::resolve_worker_executable_path();
      ccfg.max_memory_mb = 64;
      ccfg.heartbeat_interval_ms = 200;
      ccfg.heartbeat_timeout_ms = 300;
      ccfg.max_missed_heartbeats = 2;
      ccfg.restart_backoff_base_ms = 50;
      ccfg.crash_trip_threshold = 1;
      ccfg.crash_trip_window_ms = 60000;
      ccfg.trip_cooldown_ms = 350;

      winome::WorkerDomainClient auto_client;
      CHECK(auto_client.start(ccfg));
      CHECK(auto_client.wait_until_running(4000));
      const auto h0 = auto_client.health();
      (void)auto_client.send_async("fault.crash", "{}");
      bool saw_tripped = false;
      bool auto_recovered = false;
      for (int i = 0; i < 100; ++i) {
        Sleep(40);
        const auto h = auto_client.health();
        if (h.state == winome::WorkerState::Tripped)
          saw_tripped = true;
        if (saw_tripped && h.state == winome::WorkerState::Running &&
            h.generation > h0.generation) {
          auto_recovered = true;
          break;
        }
      }
      CHECK(saw_tripped);
      CHECK(auto_recovered);
      std::string cd, ce, cecho;
      CHECK(auto_client.request_sync("echo", "{\"msg\":\"after-cooldown\"}",
                                     &cd, &ce, 2000));
      CHECK(winome::worker_json_get_string(cd, "echo", &cecho) &&
            cecho == "after-cooldown");
      auto_client.stop();
    }
  }

  // --- Phase 1: Out-of-process "system" worker domain & JSON array tests ---
  {
    std::vector<std::string> arr;
    CHECK(winome::worker_json_split_array("[]", &arr) && arr.empty());
    CHECK(winome::worker_json_split_array("[{\"a\":1},{\"b\":\"x,y\"},[2,3]]", &arr) &&
          arr.size() == 3 && arr[0] == "{\"a\":1}" &&
          arr[1] == "{\"b\":\"x,y\"}" && arr[2] == "[2,3]");

    std::mutex sys_mu;
    std::condition_variable sys_cv;
    bool got_status = false;
    bool got_notifs = false;
    std::string status_payload;

    winome::WorkerDomainConfig scfg;
    scfg.domain = "system";
    scfg.worker_exe_override = winome::resolve_worker_executable_path();
    scfg.max_memory_mb = 96;
    scfg.heartbeat_interval_ms = 500;
    scfg.heartbeat_timeout_ms = 1000;
    scfg.max_missed_heartbeats = 3;
    scfg.restart_backoff_base_ms = 80;
    scfg.on_event = [&](const std::string& name, const std::string& data) {
      std::lock_guard<std::mutex> lk(sys_mu);
      if (name == "system.status") {
        got_status = true;
        status_payload = data;
      } else if (name == "system.notifications") {
        got_notifs = true;
      }
      sys_cv.notify_all();
    };

    winome::WorkerDomainClient sys_client;
    CHECK(sys_client.start(scfg));
    CHECK(sys_client.wait_until_running(4000));
    {
      std::unique_lock<std::mutex> lk(sys_mu);
      CHECK(sys_cv.wait_for(lk, std::chrono::milliseconds(5000),
                            [&] { return got_status; }));
    }
    bool theme_ok = false;
    CHECK(winome::worker_json_get_bool(status_payload, "theme_ok", &theme_ok));

    std::string resp_data, resp_err;
    CHECK(sys_client.request_sync("system.refresh", "{}", &resp_data, &resp_err, 2000));

    // Crash the system worker and verify clean auto-respawn.
    const auto before = sys_client.health();
    (void)sys_client.send_async("fault.crash", "{}");
    bool respawned = false;
    for (int i = 0; i < 80; ++i) {
      Sleep(50);
      const auto h = sys_client.health();
      if (h.state == winome::WorkerState::Running && h.generation > before.generation) {
        respawned = true;
        break;
      }
    }
    CHECK(respawned);
    CHECK(sys_client.request_sync("system.refresh", "{}", &resp_data, &resp_err, 2000));
    sys_client.stop();
    CHECK(sys_client.health().state == winome::WorkerState::Stopped);
  }

  // --- Phase 2: Out-of-process "explorer" worker domain (VD + Systray) ---
  {
    winome::WorkerDomainConfig ecfg;
    ecfg.domain = "explorer";
    ecfg.worker_exe_override = winome::resolve_worker_executable_path();
    ecfg.max_memory_mb = 96;
    ecfg.heartbeat_interval_ms = 500;
    ecfg.heartbeat_timeout_ms = 1000;
    ecfg.max_missed_heartbeats = 3;
    ecfg.restart_backoff_base_ms = 80;

    winome::WorkerDomainClient exp_client;
    CHECK(exp_client.start(ecfg));
    CHECK(exp_client.wait_until_running(4000));

    std::string resp_data, resp_err;
    CHECK(exp_client.request_sync("systray.inspect", "{}", &resp_data, &resp_err, 3000));
    std::string tray_json;
    CHECK(winome::worker_json_get_string(resp_data, "json", &tray_json) &&
          !tray_json.empty());

    CHECK(exp_client.request_sync("vd.probe_now", "{}", &resp_data, &resp_err, 2000));

    // Crash the explorer worker and verify clean auto-respawn.
    const auto before = exp_client.health();
    (void)exp_client.send_async("fault.crash", "{}");
    bool respawned = false;
    for (int i = 0; i < 80; ++i) {
      Sleep(50);
      const auto h = exp_client.health();
      if (h.state == winome::WorkerState::Running && h.generation > before.generation) {
        respawned = true;
        break;
      }
    }
    CHECK(respawned);
    CHECK(exp_client.request_sync("systray.inspect", "{}", &resp_data, &resp_err, 3000));
    exp_client.stop();
    CHECK(exp_client.health().state == winome::WorkerState::Stopped);
  }

  // --- Phase 3: Out-of-process "media" worker domain (AppIndex + SHM icons + WGC) ---
  {
    std::mutex med_mu;
    std::condition_variable med_cv;
    bool got_apps = false;
    std::string apps_payload;

    winome::WorkerDomainConfig mcfg;
    mcfg.domain = "media";
    mcfg.worker_exe_override = winome::resolve_worker_executable_path();
    mcfg.max_memory_mb = 256;
    mcfg.heartbeat_interval_ms = 500;
    mcfg.heartbeat_timeout_ms = 1000;
    mcfg.max_missed_heartbeats = 3;
    mcfg.restart_backoff_base_ms = 80;
    mcfg.on_event = [&](const std::string& name, const std::string& data) {
      if (name == "media.app_index") {
        std::lock_guard<std::mutex> lk(med_mu);
        got_apps = true;
        apps_payload = data;
        med_cv.notify_all();
      }
    };

    winome::WorkerDomainClient med_client;
    CHECK(med_client.start(mcfg));
    CHECK(med_client.wait_until_running(4000));
    {
      std::unique_lock<std::mutex> lk(med_mu);
      CHECK(med_cv.wait_for(lk, std::chrono::milliseconds(8000),
                            [&] { return got_apps; }));
    }
    uint64_t rev = 0;
    CHECK(winome::worker_json_get_uint64(apps_payload, "revision", &rev) && rev >= 1);

    // Decode notepad.exe icon out-of-process and read raw BGRA pixels via SHM.
    std::string resp_data, resp_err;
    CHECK(med_client.request_sync(
        "media.decode_path_icon",
        "{\"path\":\"C:\\\\Windows\\\\System32\\\\notepad.exe\",\"size\":48}",
        &resp_data, &resp_err, 3000));
    bool dec_ok = false;
    std::string icon_shm_utf8;
    CHECK(winome::worker_json_get_bool(resp_data, "ok", &dec_ok) && dec_ok);
    CHECK(winome::worker_json_get_string(resp_data, "shm_name", &icon_shm_utf8) &&
          !icon_shm_utf8.empty());
    std::wstring icon_shm_w(icon_shm_utf8.begin(), icon_shm_utf8.end());
    winome::WorkerShmDoubleBuffer icon_reader;
    CHECK(icon_reader.open_read_only(icon_shm_w));
    winome::WorkerShmFrame icon_frame;
    CHECK(icon_reader.read(&icon_frame) && icon_frame.width > 0 &&
          icon_frame.height > 0 && !icon_frame.bytes.empty());
    icon_reader.close();

    // Crash the media worker and verify clean auto-respawn.
    const auto before = med_client.health();
    (void)med_client.send_async("fault.crash", "{}");
    bool respawned = false;
    for (int i = 0; i < 80; ++i) {
      Sleep(50);
      const auto h = med_client.health();
      if (h.state == winome::WorkerState::Running && h.generation > before.generation) {
        respawned = true;
        break;
      }
    }
    CHECK(respawned);
    CHECK(med_client.request_sync("media.ping", "{}", &resp_data, &resp_err, 2000) ||
          med_client.health().state == winome::WorkerState::Running);
    med_client.stop();
    CHECK(med_client.health().state == winome::WorkerState::Stopped);
  }

}

static void test_worker_phases_4_5_and_regressions() {
  // --- Phase 4: Worker CLI protocol & IPC dispatch tests ---
  {
    std::string req_json, err;
    auto build_ctl = [&](std::initializer_list<const char*> items) {
      std::vector<std::string> args;
      args.reserve(items.size());
      for (const char* s : items) args.emplace_back(s);
      return winome::ctl::ctl_build_request_json(args, &req_json, &err);
    };
    CHECK(build_ctl({"inspect", "workers"}));
    CHECK(req_json == "{\"cmd\":\"inspect.workers\"}");
    CHECK(build_ctl({"worker", "list"}));
    CHECK(req_json == "{\"cmd\":\"worker.list\"}");
    CHECK(build_ctl({"worker", "restart", "system"}));
    CHECK(req_json.find("\"cmd\":\"worker.restart\"") != std::string::npos &&
          req_json.find("\"name\":\"system\"") != std::string::npos);
    CHECK(build_ctl({"worker", "reset", "explorer"}));
    CHECK(req_json.find("\"cmd\":\"worker.reset\"") != std::string::npos);
    CHECK(build_ctl({"worker", "inject-hang", "media"}));
    CHECK(req_json.find("\"cmd\":\"worker.inject_hang\"") != std::string::npos);

    winome::IpcCallbacks ipc_cbs{};
    const std::string st_resp = winome::ipc_dispatch_request_json("{\"cmd\":\"status\"}", ipc_cbs);
    CHECK(st_resp.find("\"workers\":[") != std::string::npos);
    const std::string wk_resp = winome::ipc_dispatch_request_json("{\"cmd\":\"inspect.workers\"}", ipc_cbs);
    CHECK(wk_resp.find("\"ok\":true,\"result\":[") != std::string::npos);
  }

  // --- Phase 5: Cross-process reusable shared backend service tests ---
  {
    // 1. Naming & namespace sanitization helpers.
    CHECK(winome::worker_service_pipe_name("system") ==
          L"\\\\.\\pipe\\WINOME_Service_system");
    CHECK(winome::worker_service_pipe_name("system", "stage4_test") ==
          L"\\\\.\\pipe\\WINOME_Service_stage4_test_system");
    CHECK(winome::worker_service_mutex_name("media", "ns1") ==
          L"Local\\WINOME_ServiceMutex_ns1_media");

    const std::string sup_ns =
        "sup_" + std::to_string(GetCurrentProcessId());

    // 2. Host-supervised worker exposing a multi-client shared service pipe.
    std::atomic<int> host_events{0};
    winome::WorkerDomainConfig sup_cfg;
    sup_cfg.domain = "echo";
    sup_cfg.expose_shared_service = true;
    sup_cfg.service_namespace = sup_ns;
    sup_cfg.heartbeat_interval_ms = 500;
    sup_cfg.heartbeat_timeout_ms = 1000;
    sup_cfg.on_event = [&](const std::string& ev, const std::string&) {
      if (ev == "test.shared")
        host_events.fetch_add(1, std::memory_order_relaxed);
    };

    winome::WorkerDomainClient host;
    CHECK(host.start(sup_cfg));
    CHECK(host.wait_until_running(5000));
    const DWORD worker_pid = host.health().pid;
    CHECK(worker_pid != 0);

    std::atomic<int> c1_events{0};
    std::atomic<int> c2_events{0};
    std::string c1_last_val;
    std::mutex ev_mu;

    winome::WorkerServiceConnectOptions opt1;
    opt1.domain = "echo";
    opt1.service_namespace = sup_ns;
    opt1.connect_timeout_ms = 3000;
    opt1.on_event = [&](const std::string& ev, const std::string& data) {
      if (ev == "test.shared") {
        std::string v;
        (void)winome::worker_json_get_string(data, "value", &v);
        std::lock_guard<std::mutex> lk(ev_mu);
        c1_last_val = v;
        c1_events.fetch_add(1, std::memory_order_relaxed);
      }
    };

    winome::WorkerServiceConnectOptions opt2 = opt1;
    opt2.on_event = [&](const std::string& ev, const std::string&) {
      if (ev == "test.shared")
        c2_events.fetch_add(1, std::memory_order_relaxed);
    };

    winome::WorkerServiceClient svc1;
    winome::WorkerServiceClient svc2;
    std::string err;
    CHECK(svc1.connect(opt1, &err));
    CHECK(svc2.connect(opt2, &err));

    winome::WorkerServiceInfo info{};
    CHECK(svc1.query_info(&info, &err, 2000));
    CHECK(info.domain == "echo");
    CHECK(info.mode == "supervised");
    CHECK(info.pid == worker_pid);
    CHECK(info.clients >= 2);

    std::string d1, d2;
    CHECK(svc1.request_sync("echo", "{\"msg\":\"from-c1\"}", &d1, &err, 2000));
    CHECK(svc2.request_sync("echo", "{\"msg\":\"from-c2\"}", &d2, &err, 2000));
    CHECK(d1.find("from-c1") != std::string::npos);
    CHECK(d2.find("from-c2") != std::string::npos);

    // Security boundary: secondary clients cannot terminate/crash host worker.
    err.clear();
    CHECK(!svc1.request_sync("shutdown", "{}", nullptr, &err, 2000));
    CHECK(err == "forbidden_for_shared_client");
    err.clear();
    CHECK(!svc1.request_sync("fault.crash", "{}", nullptr, &err, 2000));
    CHECK(err == "forbidden_for_shared_client");
    CHECK(host.health().state == winome::WorkerState::Running);

    // Event pub/sub fan-out from host-supervised worker to both clients.
    CHECK(svc1.subscribe({"test.shared"}, &err, 2000));
    CHECK(svc2.subscribe({"*"}, &err, 2000));
    std::string emit_resp;
    CHECK(host.request_sync(
        "emit_event", "{\"event\":\"test.shared\",\"value\":\"fanout-1\"}",
        &emit_resp, &err, 2000));
    for (int i = 0; i < 40 && (c1_events.load() < 1 || c2_events.load() < 1); ++i)
      Sleep(25);
    CHECK(host_events.load() >= 1);
    CHECK(c1_events.load() == 1);
    CHECK(c2_events.load() == 1);
    {
      std::lock_guard<std::mutex> lk(ev_mu);
      CHECK(c1_last_val == "fanout-1");
    }

    // Unsubscribing c1 stops further events to c1 while c2 still receives them.
    CHECK(svc1.unsubscribe(&err, 2000));
    CHECK(host.request_sync(
        "emit_event", "{\"event\":\"test.shared\",\"value\":\"fanout-2\"}",
        &emit_resp, &err, 2000));
    for (int i = 0; i < 40 && c2_events.load() < 2; ++i)
      Sleep(25);
    Sleep(50);
    CHECK(c1_events.load() == 1);
    CHECK(c2_events.load() == 2);

    svc1.disconnect();
    svc2.disconnect();
    host.stop();
    CHECK(host.health().state == winome::WorkerState::Stopped);

    // 3. Standalone --serve mode (independent of winome.exe): auto-spawn once,
    // reuse across two independent clients, invoke real `system` backend op,
    // and cleanly shut down.
    const std::string sa_ns =
        "sa_" + std::to_string(GetCurrentProcessId());
    winome::WorkerServiceConnectOptions sa_opt1;
    sa_opt1.domain = "system";
    sa_opt1.service_namespace = sa_ns;
    sa_opt1.auto_spawn_standalone = true;
    sa_opt1.standalone_idle_exit_sec = 30;
    sa_opt1.connect_timeout_ms = 5000;

    winome::WorkerServiceClient sa1;
    CHECK(sa1.connect(sa_opt1, &err));
    winome::WorkerServiceInfo sa_info1{};
    CHECK(sa1.query_info(&sa_info1, &err, 2000));
    CHECK(sa_info1.domain == "system");
    CHECK(sa_info1.mode == "standalone");
    CHECK(sa_info1.pid > 0);
    CHECK(sa_info1.parent_pid == 0);

    std::string audio_json;
    CHECK(sa1.request_sync("audio.outputs", "{}", &audio_json, &err, 3000));
    CHECK(audio_json.find("\"devices\":[") != std::string::npos);

    // Second independent client attaches to the same running standalone worker.
    winome::WorkerServiceConnectOptions sa_opt2;
    sa_opt2.domain = "system";
    sa_opt2.service_namespace = sa_ns;
    sa_opt2.auto_spawn_standalone = false;
    sa_opt2.connect_timeout_ms = 3000;

    winome::WorkerServiceClient sa2;
    CHECK(sa2.connect(sa_opt2, &err));
    winome::WorkerServiceInfo sa_info2{};
    CHECK(sa2.query_info(&sa_info2, &err, 2000));
    CHECK(sa_info2.pid == sa_info1.pid);
    CHECK(sa_info2.clients >= 2);

    // Cleanly shut down standalone daemon so no background process lingers.
    std::string shut_resp;
    CHECK(sa1.request_sync("shutdown", "{}", &shut_resp, &err, 2000));
    sa2.disconnect();
    sa1.disconnect();
  }

  // --- Regression tests for 2026-12-02 test report (N1, P1-1) ---
  {
    // P1-1: overview-bench must end with two esc_os (APP_GRID -> PICKER -> HIDDEN)
    // so multi-repeat runs never invert phase.
    std::vector<std::string> bench_steps;
    std::string bench_err;
    CHECK(winome::ipc_expand_dev_test_steps("", "overview-bench", 450,
                                            &bench_steps, &bench_err));
    CHECK(bench_steps.size() == 7);
    if (bench_steps.size() == 7) {
      CHECK(bench_steps[0] == "win_tap_os");
      CHECK(bench_steps[2] == "win_tap_os");
      CHECK(bench_steps[4] == "esc_os");
      CHECK(bench_steps[6] == "esc_os");
    }

    // N1: background_apps_init() must NOT enter an infinite detached-thread
    // self-triggering refresh loop or leak Win32 Event handles while idle.
    DWORD handles_before = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handles_before);
    winome::background_apps_init();
    // Pump GLib main context for 700ms so any runaway g_idle_add loop would
    // fire dozens of times and leak >50 Event handles.
    const auto pump_end =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(700);
    while (std::chrono::steady_clock::now() < pump_end) {
      while (g_main_context_iteration(nullptr, FALSE)) {}
      Sleep(15);
    }
    DWORD handles_mid = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handles_mid);
    // Pump another 500ms after initial refresh settled; handle count must stay flat.
    const auto pump_end2 =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < pump_end2) {
      while (g_main_context_iteration(nullptr, FALSE)) {}
      Sleep(15);
    }
    DWORD handles_after = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handles_after);
    winome::background_apps_shutdown();
    const long long delta_steady =
        static_cast<long long>(handles_after) - static_cast<long long>(handles_mid);
    CHECK(delta_steady < 20);
    (void)handles_before;

    // Overview live-watch shell-cloak suppression: pure DWM_CLOAKED_SHELL (0x2)
    // flips after switching workspaces must not trigger spurious rebuilds, while
    // app cloak (0x1), minimize, monitor moves, or add/remove still trigger.
    const HWND h1 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1001));
    const HWND h2 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1002));
    const HMONITOR m1 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x2001));
    const HMONITOR m2 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x2002));
    std::vector<winome::OverviewWindowStamp> st_before = {
        {h1, m1, false, 0x0u},
        {h2, m1, false, 0x2u},
    };
    std::vector<winome::OverviewWindowStamp> st_after_ws_switch = {
        {h1, m1, false, 0x2u},
        {h2, m1, false, 0x0u},
    };
    CHECK(winome::overview_window_stamps_changed(st_before, st_after_ws_switch));
    CHECK(!winome::overview_window_stamps_changed_ignoring_shell_cloak(
        st_before, st_after_ws_switch));
    std::vector<winome::OverviewWindowStamp> st_app_cloak = {
        {h1, m1, false, 0x1u},
        {h2, m1, false, 0x2u},
    };
    CHECK(winome::overview_window_stamps_changed_ignoring_shell_cloak(
        st_before, st_app_cloak));
    std::vector<winome::OverviewWindowStamp> st_mon_move = {
        {h1, m2, false, 0x0u},
        {h2, m1, false, 0x2u},
    };
    CHECK(winome::overview_window_stamps_changed_ignoring_shell_cloak(
        st_before, st_mon_move));
  }

}

static void test_roadmap_phases_0_to_5() {
  // Phase 0 (P0-1 ~ P0-5): Safety, Cast/Snap Assist, InitiateShutdownW,
  // File Explorer LaunchTo, Panic Exit & Alt+F2 core commands.
  {
    // P0-1: SC_CLOSE blocking policy on hardened shell overlays.
    CHECK(winome::should_block_overlay_syscommand(SC_MINIMIZE, true));
    CHECK(winome::should_block_overlay_syscommand(SC_MAXIMIZE, false));
    CHECK(winome::should_block_overlay_syscommand(SC_CLOSE, true));
    CHECK(!winome::should_block_overlay_syscommand(SC_CLOSE, false));
    CHECK(!winome::should_block_overlay_syscommand(SC_MOVE, true));

    // P0-2: Selective ShellExperienceHost suppression & Snap Assist geometry.
    CHECK(winome::is_native_toast_notification_title(L"New notification"));
    CHECK(winome::is_native_toast_notification_title(L"新通知"));
    CHECK(winome::is_native_toast_notification_title(L"ToastNotification"));
    CHECK(!winome::is_native_toast_notification_title(L"Notification Center"));
    CHECK(!winome::is_native_toast_notification_title(L"Quick settings"));
    CHECK(!winome::is_native_toast_notification_title(L"Start"));
    CHECK(!winome::is_native_toast_notification_title(L"Cast"));
    CHECK(!winome::is_native_toast_notification_title(L""));
    CHECK(winome::is_suppressed_shell_experience_title(L"New notification"));
    CHECK(winome::is_suppressed_shell_experience_title(L"新通知"));
    CHECK(winome::is_suppressed_shell_experience_title(L"Notification Center"));
    CHECK(winome::is_suppressed_shell_experience_title(L"通知中心"));
    CHECK(!winome::is_suppressed_shell_experience_title(L"Cast"));
    CHECK(!winome::is_suppressed_shell_experience_title(L"Connect"));
    CHECK(!winome::is_suppressed_shell_experience_title(L"Project"));
    CHECK(!winome::is_suppressed_shell_experience_title(L"投放"));
    CHECK(!winome::is_suppressed_shell_experience_title(L"无线显示器"));
    CHECK(!winome::is_suppressed_shell_experience_title(L""));
    const RECT mon{0, 0, 1920, 1080};
    // Quarter-screen and 3-column Snap Assist preserved.
    CHECK(winome::should_preserve_xaml_island_rect(RECT{960, 540, 1920, 1080}, mon));
    CHECK(winome::should_preserve_xaml_island_rect(RECT{1280, 32, 1920, 1080}, mon));
    // Compact OSD pill and narrow bottom-right flyout remain suppressed.
    CHECK(!winome::should_preserve_xaml_island_rect(RECT{860, 960, 1060, 1020}, mon));
    CHECK(!winome::should_preserve_xaml_island_rect(RECT{1520, 340, 1900, 1040}, mon));

    // P0-3: InitiateShutdownW flags (ARSO + Fast Startup Hybrid + Updates, no default FORCE).
    const DWORD sd_normal =
        winome::build_initiate_shutdown_flags(false, true, true, false, false);
    CHECK((sd_normal & winome::kShutdownPowerOff) != 0);
    CHECK((sd_normal & winome::kShutdownRestartApps) != 0);
    CHECK((sd_normal & winome::kShutdownHybrid) != 0);
    CHECK((sd_normal & winome::kShutdownInstallUpdates) == 0);
    CHECK((sd_normal & (winome::kShutdownForceSelf | winome::kShutdownForceOthers)) == 0);

    const DWORD rb_update =
        winome::build_initiate_shutdown_flags(true, true, true, true, false);
    CHECK((rb_update & winome::kShutdownRestart) != 0);
    CHECK((rb_update & winome::kShutdownRestartApps) != 0);
    CHECK((rb_update & winome::kShutdownHybrid) == 0);
    CHECK((rb_update & winome::kShutdownInstallUpdates) != 0);
    CHECK((rb_update & winome::kShutdownForceSelf) == 0);

    const DWORD sd_force =
        winome::build_initiate_shutdown_flags(false, false, false, false, true);
    CHECK((sd_force & winome::kShutdownForceSelf) != 0);
    CHECK((sd_force & winome::kShutdownForceOthers) != 0);
    CHECK(!winome::end_session_format_title(
               winome::EndSessionAction::UpdateAndRestart, true).empty());
    CHECK(!winome::end_session_format_description(
               winome::EndSessionAction::UpdateAndPowerOff, 30, false).empty());

    // P0-4: File Explorer default LaunchTo resolution.
    CHECK(winome::is_default_file_explorer_launch(L"explorer.exe", L"", L"", L""));
    CHECK(winome::is_default_file_explorer_launch(
        L"C:\\Users\\u\\AppData\\Roaming\\Microsoft\\Windows\\Start Menu\\Programs\\System Tools\\File Explorer.lnk",
        L"C:\\Windows\\explorer.exe", L"", L""));
    CHECK(winome::is_default_file_explorer_launch(
        L"something", L"", L"Microsoft.Windows.Explorer", L""));
    CHECK(!winome::is_default_file_explorer_launch(
        L"explorer.exe", L"", L"", L"/select,\"C:\\foo.txt\""));
    CHECK(!winome::is_default_file_explorer_launch(L"notepad.exe", L"", L"", L""));
    CHECK(winome::explorer_launch_target_for_launch_to(1) == L"shell:MyComputerFolder");
    CHECK(winome::explorer_launch_target_for_launch_to(2) ==
          L"shell:::{f874310e-b6b7-47dc-bc84-b9e6b38f5903}");
    CHECK(winome::explorer_launch_target_for_launch_to(3) == L"shell:Downloads");
    CHECK(winome::explorer_launch_target_for_launch_to(99) ==
          L"shell:AppsFolder\\Microsoft.Windows.Explorer");

    // P0-5: Ctrl+Win+Alt+K panic exit chord & Alt+F2 always-on core commands.
    CHECK(winome::is_panic_exit_hotkey('K', true, true, true, false));
    CHECK(!winome::is_panic_exit_hotkey('K', true, true, true, true));
    CHECK(!winome::is_panic_exit_hotkey('K', true, false, true, false));
    CHECK(!winome::is_panic_exit_hotkey('Q', true, true, true, false));
    CHECK(winome::classify_run_internal_command("quit", false) ==
          winome::RunInternalAction::DebugExit);
    CHECK(winome::classify_run_internal_command("restart", false) ==
          winome::RunInternalAction::RestartShell);
    CHECK(winome::classify_run_internal_command("reload", false) ==
          winome::RunInternalAction::ReloadTheme);
    CHECK(winome::classify_run_internal_command("settings", false) ==
          winome::RunInternalAction::OpenSettings);
  }

  // Phase 1 (P1-0 ~ P1-4): libwinome-i18n, Notifications (ms-resource/images/
  // inline-reply), PWA identity/relaunch icons, Wi-Fi band/gen/WPA3, Systray.
  {
    // P1-0: libwinome-i18n locale normalization, dynamic custom catalogs & hot reload.
    CHECK(winome::i18n::normalize_locale_tag("zh-TW") == "zh-TW");
    CHECK(winome::i18n::normalize_locale_tag("zh-Hant-HK") == "zh-TW");
    CHECK(winome::i18n::normalize_locale_tag("zh-CN") == "zh-CN");
    CHECK(winome::i18n::normalize_locale_tag("ja-JP") == "ja");
    CHECK(winome::i18n::normalize_locale_tag("ko-KR") == "ko");
    CHECK(winome::i18n::normalize_locale_tag("en-US") == "en");
    CHECK(winome::i18n::normalize_locale_tag("fr") == "fr");
    CHECK(winome::i18n::normalize_locale_tag("pt_br") == "pt-BR");
    CHECK(winome::i18n::is_supported_config_language("fr"));
    CHECK(winome::i18n::is_supported_config_language("pt-BR"));
    CHECK(!winome::i18n::is_supported_config_language("../evil"));
    winome::i18n::set_active_locale("zh-TW");
    CHECK_STREQ(winome::i18n::translate("Settings", "设置"), "設定");
    winome::i18n::set_active_locale("ja");
    CHECK_STREQ(winome::i18n::translate("Power Off", "关机"), "電源オフ");
    winome::i18n::set_active_locale("ko");
    CHECK_STREQ(winome::i18n::translate("Settings", "设置"), "설정");
    CHECK(winome::i18n::load_catalog_json_string(
        "ja", "{\"Custom Phase1 Key\":\"カスタムテスト\"}"));
    winome::i18n::set_active_locale("ja");
    CHECK_STREQ(winome::i18n::translate("Custom Phase1 Key", "自定义"),
                "カスタムテスト");

    // Dynamic custom language pack with `_meta` + external English override.
    CHECK(winome::i18n::load_catalog_json_string(
        "fr",
        "{\"_meta\":{\"name\":\"Fran\xC3\xA7" "ais\",\"english_name\":\"French\"},"
        "\"System Tray\":\"Zone de notification\"}"));
    winome::i18n::set_active_locale("fr");
    CHECK_STREQ(winome::i18n::translate("System Tray", "系统托盘"),
                "Zone de notification");
    // Unmapped key in custom language cleanly falls back to English.
    CHECK_STREQ(winome::i18n::translate("Untranslated Key", "未翻译"),
                "Untranslated Key");
    CHECK(winome::i18n::locale_display_name("fr") == "Fran\xC3\xA7" "ais");
    bool saw_fr = false;
    for (const auto& info : winome::i18n::list_available_locales()) {
      if (info.code == "fr" && info.has_external && !info.builtin)
        saw_fr = true;
    }
    CHECK(saw_fr);

    // Reload resets in-memory test-injected packs cleanly and bumps generation.
    const uint64_t gen_before = winome::i18n::catalog_generation();
    (void)winome::i18n::reload_external_locales();
    CHECK(winome::i18n::catalog_generation() > gen_before);

    // Shared UI glossary & `{{...}}` extension token resolution:
    // Both English (`{{Rounded Corners}}`) and Chinese (`{{圆角}}`) keys resolve
    // across all languages, plus inline fallback `{{English|中文}}` and escape `\{{`.
    winome::i18n::set_active_locale("en");
    CHECK(winome::i18n::resolve_text_tokens("{{Rounded Corners}}") == "Rounded Corners");
    CHECK(winome::i18n::resolve_text_tokens("{{\xE5\x9C\x86\xE8\xA7\x92}}") == "Rounded Corners");
    CHECK(winome::i18n::resolve_text_tokens("{{Blur Radius}} (px)") == "Blur Radius (px)");
    CHECK(winome::i18n::resolve_text_tokens("{{Custom Knob|\xE8\x87\xAA\xE5\xAE\x9A\xE4\xB9\x89\xE6\x97\x8B\xE9\x92\xAE}}") == "Custom Knob");
    CHECK(winome::i18n::resolve_text_tokens("\\{{Literal}}") == "{{Literal}}");

    winome::i18n::set_active_locale("zh-CN");
    CHECK(winome::i18n::resolve_text_tokens("{{Rounded Corners}}") == "\xE5\x9C\x86\xE8\xA7\x92");
    CHECK(winome::i18n::resolve_text_tokens("{{Settings}}") == "\xE8\xAE\xBE\xE7\xBD\xAE");
    CHECK(winome::i18n::resolve_text_tokens("{{Custom Knob|\xE8\x87\xAA\xE5\xAE\x9A\xE4\xB9\x89\xE6\x97\x8B\xE9\x92\xAE}}") ==
          "\xE8\x87\xAA\xE5\xAE\x9A\xE4\xB9\x89\xE6\x97\x8B\xE9\x92\xAE");

    winome::i18n::set_active_locale("ja");
    CHECK(winome::i18n::resolve_text_tokens("{{\xE5\x9C\x86\xE8\xA7\x92}}") == "\xE8\xA7\x92\xE4\xB8\xB8");
    CHECK(winome::i18n::resolve_text_tokens("{{Corner Radius|\xE5\x9C\x86\xE8\xA7\x92\xE5\x8D\x8A\xE5\xBE\x84}}") ==
          "\xE8\xA7\x92\xE4\xB8\xB8\xE3\x81\xAE\xE5\x8D\x8A\xE5\xBE\x84");

    winome::i18n::set_active_locale("ko");
    CHECK(winome::i18n::resolve_text_tokens("{{Rounded Corners}}") ==
          "\xEB\x91\xA5\xEA\xB7\xBC \xEB\xAA\xA8\xEC\x84\x9C\xEB\xA6\xAC");

    // External override JSON also overrides shared glossary terms!
    CHECK(winome::i18n::load_catalog_json_string(
        "fr", "{\"Rounded Corners\":\"Coins arrondis\"}"));
    winome::i18n::set_active_locale("fr");
    CHECK(winome::i18n::resolve_text_tokens("{{\xE5\x9C\x86\xE8\xA7\x92}}") == "Coins arrondis");
    (void)winome::i18n::reload_external_locales();
    winome::i18n::set_active_locale("auto");

    // P1-1: ms-resource resolution, image sanitization, and full XML parsing.
    CHECK(winome::resolve_ms_resource_label("ms-resource:dismiss") == "Dismiss");
    CHECK(winome::resolve_ms_resource_label("ms-resource://Resources/snooze") == "Snooze");
    CHECK(winome::resolve_toast_image_src("https://evil.example/a.png").empty());
    CHECK(winome::resolve_toast_image_src("file:///C:/Users/Test%20User/a.png") ==
          "C:\\Users\\Test User\\a.png");
    winome::WinomeSystemNotification parsed{};
    const std::string rich_xml =
        "<toast launch=\"arg1\"><visual><binding template=\"ToastGeneric\">"
        "<text>Alice</text><text>Hello there</text>"
        "<image placement=\"appLogoOverride\" src=\"file:///C:/tmp/avatar.png\"/>"
        "<image placement=\"hero\" src=\"file:///C:/tmp/photo.jpg\"/>"
        "</binding></visual><actions>"
        "<input id=\"tbReply\" type=\"text\" placeHolderContent=\"Reply here\"/>"
        "<action content=\"ms-resource:send\" arguments=\"act=reply\" activationType=\"background\"/>"
        "<action content=\"ms-resource:dismiss\" arguments=\"act=dismiss\"/>"
        "</actions></toast>";
    CHECK(winome::parse_wpn_toast_xml_full(rich_xml, &parsed));
    CHECK(parsed.image_logo_path == "C:\\tmp\\avatar.png");
    CHECK(parsed.image_hero_path == "C:\\tmp\\photo.jpg");
    CHECK(parsed.input_id == "tbReply");
    CHECK(parsed.input_placeholder == "Reply here");
    CHECK(parsed.actions.size() == 2);
    CHECK(parsed.actions[0].label == "Send");
    CHECK(parsed.actions[1].label == "Dismiss");

    // P1-2: PWA --app-id extraction, identity detection, and RelaunchIcon parsing.
    CHECK(winome::extract_pwa_app_id(
              L"--profile-directory=Default --app-id=cinhimbnkkaeohfgghhklpknlkffjgod") ==
          L"cinhimbnkkaeohfgghhklpknlkffjgod");
    CHECK(winome::is_pwa_window_identity(L"Chrome._crx_abcdef", L"", L"C:\\chrome.exe"));
    CHECK(winome::is_pwa_window_identity(L"", L"chrome.exe --app-id=abc123", L"C:\\chrome.exe"));
    CHECK(winome::is_pwa_window_identity(L"", L"", L"C:\\Program Files\\Google\\Chrome\\Application\\chrome_proxy.exe"));
    CHECK(!winome::is_pwa_window_identity(L"Chrome", L"", L"C:\\chrome.exe"));
    CHECK(winome::parse_relaunch_icon_path(L"\"C:\\Apps\\icon.ico\",0") ==
          L"C:\\Apps\\icon.ico");

    // P1-3: Wi-Fi band, PHY generation, and WPA3-SAE profile XML.
    CHECK_STREQ(winome_wifi_band_label(2437000), "2.4 GHz");
    CHECK_STREQ(winome_wifi_band_label(5180000), "5 GHz");
    CHECK_STREQ(winome_wifi_band_label(6175000), "6 GHz");
    CHECK_STREQ(winome_wifi_band_label(0), "");
    CHECK(winome_wifi_phy_to_gen(7) == 4);
    CHECK(winome_wifi_phy_to_gen(8) == 5);
    CHECK(winome_wifi_phy_to_gen(9) == 6);
    CHECK(winome_wifi_phy_to_gen(10) == 7);
    gchar* wpa3_xml =
        winome_wifi_build_profile_xml_ex("TestNet6E", "Secret123!", FALSE, TRUE);
    CHECK(wpa3_xml != nullptr);
    if (wpa3_xml != nullptr) {
      CHECK(std::string(wpa3_xml).find("<authentication>WPA3SAE</authentication>") !=
            std::string::npos);
      CHECK(std::string(wpa3_xml).find("<PMF>required</PMF>") != std::string::npos);
      g_free(wpa3_xml);
    }

    // P1-4: Locale-independent UIA AutomationId system tray filtering.
    CHECK(winome::is_system_builtin_tray_item("Any Localized Label", "Chevron"));
    CHECK(winome::is_system_builtin_tray_item("Any Localized Label", "ControlCenter"));
    CHECK(winome::is_system_builtin_tray_item("Any Localized Label", "InputIndicator"));
    CHECK(!winome::is_system_builtin_tray_item("Clash Verge", "NotifyIcon_123"));
  }

  // Phase 2A: auto_time_sync config default/roundtrip, config_generation,
  // and unified GNOME Settings panel router.
  {
    winome::WinomeConfig def_cfg{};
    CHECK(!def_cfg.auto_time_sync);  // #11 strictly default OFF
    def_cfg.auto_time_sync = true;
    const std::string json = winome::serialize_config(def_cfg, false);
    CHECK(json.find("\"auto_time_sync\":true") != std::string::npos);
    winome::WinomeConfig parsed{};
    CHECK(winome::parse_config(json, &parsed));
    CHECK(parsed.auto_time_sync);

    const uint64_t g0 = winome::config_generation();
    CHECK(g0 >= 1);

    // Unified Settings panel router: GNOME panels -> winome-settings,
    // Windows-only system pages -> direct ms-settings:.
    auto r_app = winome::resolve_settings_panel_route("ms-settings:colors");
    CHECK(r_app.use_winome_settings && r_app.winome_panel == "appearance");
    auto r_wifi = winome::resolve_settings_panel_route("ms-settings:network-wifi");
    CHECK(r_wifi.use_winome_settings && r_wifi.winome_panel == "wifi");
    auto r_bt = winome::resolve_settings_panel_route("bluetooth");
    CHECK(r_bt.use_winome_settings && r_bt.winome_panel == "bluetooth");
    auto r_snd = winome::resolve_settings_panel_route("sound");
    CHECK(r_snd.use_winome_settings && r_snd.winome_panel == "sound");
    auto r_pwr = winome::resolve_settings_panel_route("powersleep");
    CHECK(r_pwr.use_winome_settings && r_pwr.winome_panel == "power");
    auto r_sys = winome::resolve_settings_panel_route("winome:settings:diagnostics");
    CHECK(r_sys.use_winome_settings && r_sys.winome_panel == "system");
    auto r_upd = winome::resolve_settings_panel_route("ms-settings:windowsupdate");
    CHECK(!r_upd.use_winome_settings && r_upd.ms_settings_uri == "ms-settings:windowsupdate");
    auto r_stg = winome::resolve_settings_panel_route("storagesense");
    CHECK(!r_stg.use_winome_settings && r_stg.ms_settings_uri == "ms-settings:storagesense");
  }

  // Phase 2B: new config defaults/roundtrip, #17 title unread parser,
  // #10 IME indicator label formatting, #6 Run Dialog calculator evaluator.
  {
    winome::WinomeConfig cfg2b{};
    CHECK(!cfg2b.custom_win_x_menu);         // opt-in default OFF
    CHECK(cfg2b.show_app_unread_badges);     // default ON
    CHECK(!cfg2b.parse_title_unread_badges); // opt-in default OFF
    CHECK(cfg2b.show_ime_indicator);         // default ON
    cfg2b.custom_win_x_menu = true;
    cfg2b.show_app_unread_badges = false;
    cfg2b.parse_title_unread_badges = true;
    cfg2b.show_ime_indicator = false;
    const std::string j2b = winome::serialize_config(cfg2b, false);
    winome::WinomeConfig p2b{};
    CHECK(winome::parse_config(j2b, &p2b));
    CHECK(p2b.custom_win_x_menu);
    CHECK(!p2b.show_app_unread_badges);
    CHECK(p2b.parse_title_unread_badges);
    CHECK(!p2b.show_ime_indicator);

    // #17 Title unread counter extraction.
    CHECK(winome::extract_title_unread_count("(3) Discord") == 3);
    CHECK(winome::extract_title_unread_count("[12] Slack") == 12);
    CHECK(winome::extract_title_unread_count("(99+) WeChat") == 99);
    CHECK(winome::extract_title_unread_count("(2026) Notes") == 0);
    CHECK(winome::extract_title_unread_count("Google Chrome") == 0);
    CHECK(winome::extract_title_unread_count("(0) Empty") == 0);

    // #10 Top-bar IME short label formatting.
    CHECK(winome::format_ime_short_label(0x0409u, false) == "EN");
    CHECK(winome::format_ime_short_label(0x0804u, true) == "\xE4\xB8\xAD");
    CHECK(winome::format_ime_short_label(0x0804u, false) == "\xE8\x8B\xB1");
    CHECK(winome::format_ime_short_label(0x0411u, true) == "\xE3\x81\x82");
    CHECK(winome::format_ime_short_label(0x0412u, true) == "\xED\x95\x9C");

    // #6 Alt+F2 Run Dialog quick calculator.
    std::string cres;
    CHECK(winome::evaluate_run_calculator("= 128 * 32", &cres) && cres == "4096");
    CHECK(winome::evaluate_run_calculator("(1920 - 64) / 2", &cres) && cres == "928");
    CHECK(winome::evaluate_run_calculator("2^10", &cres) && cres == "1024");
    CHECK(!winome::evaluate_run_calculator("notepad.exe", &cres));
    CHECK(!winome::evaluate_run_calculator("10 / 0", &cres));
  }

  // Phase 3: touch_gestures / game_quiet_mode / pinned_tray_icons config,
  // #5/#1990 Jump List CRC-64 AppID hash & KnownFolder normalization,
  // #9 Game/Anti-Cheat process matching.
  {
    winome::WinomeConfig cfg3{};
    CHECK(cfg3.touch_gestures_enabled);
    CHECK(cfg3.game_quiet_mode);
    CHECK(cfg3.pinned_tray_icons.empty());
    cfg3.touch_gestures_enabled = false;
    cfg3.game_quiet_mode = false;
    cfg3.pinned_tray_icons = {"Clash Verge", "WeChat"};
    const std::string j3 = winome::serialize_config(cfg3, false);
    winome::WinomeConfig p3{};
    CHECK(winome::parse_config(j3, &p3));
    CHECK(!p3.touch_gestures_enabled);
    CHECK(!p3.game_quiet_mode);
    CHECK(p3.pinned_tray_icons.size() == 2);
    CHECK(p3.pinned_tray_icons[0] == "Clash Verge");
    CHECK(p3.pinned_tray_icons[1] == "WeChat");

    // #5/#1990 Jump List KnownFolder normalization & CRC-64 hash.
    const std::wstring np = winome::jump_list_normalize_known_folder_path(
        L"C:\\Windows\\System32\\notepad.exe");
    CHECK(np == L"{1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}\\notepad.exe");
    const std::string h1 = winome::jump_list_compute_app_id_hash(np);
    const std::string h2 = winome::jump_list_compute_app_id_hash(
        L"{1ac14e77-02e7-4e5d-b744-2eb1ae5198b7}\\NOTEPAD.EXE");
    CHECK(h1.size() == 16);
    CHECK(h1 == h2);  // case-insensitive uppercase UTF-16LE CRC-64
    CHECK(h1 == "9b9cdc69c1c24e2b");  // official Windows Notepad Jump List AppID

    // #9 Anti-cheat & game process matching.
    CHECK(winome::is_anticheat_or_game_process_name(L"C:\\Program Files\\Riot Vanguard\\vgtray.exe"));
    CHECK(winome::is_anticheat_or_game_process_name(L"EasyAntiCheat_EOS.exe"));
    CHECK(winome::is_anticheat_or_game_process_name(L"SGuard64.exe"));
    CHECK(winome::is_anticheat_or_game_process_name(L"WorldOfWarships64.exe"));
    CHECK(!winome::is_anticheat_or_game_process_name(L"C:\\Windows\\notepad.exe"));
    CHECK(!winome::is_anticheat_or_game_process_name(L"chrome.exe"));
  }

  // Phase 4 (#8): Medium-IL child launch de-elevation policy & config roundtrip.
  {
    winome::WinomeConfig cfg4{};
    CHECK(cfg4.deelevate_launched_apps);  // default ON for safe Medium-IL launches
    cfg4.deelevate_launched_apps = false;
    const std::string j4 = winome::serialize_config(cfg4, false);
    CHECK(j4.find("\"deelevate_launched_apps\":false") != std::string::npos);
    winome::WinomeConfig p4{};
    CHECK(winome::parse_config(j4, &p4));
    CHECK(!p4.deelevate_launched_apps);

    // Exhaustive truth table for should_deelevate_launch(elevated, as_admin, cfg).
    CHECK(winome::should_deelevate_launch(true, false, true));
    CHECK(!winome::should_deelevate_launch(true, true, true));
    CHECK(!winome::should_deelevate_launch(true, false, false));
    CHECK(!winome::should_deelevate_launch(true, true, false));
    CHECK(!winome::should_deelevate_launch(false, false, true));
    CHECK(!winome::should_deelevate_launch(false, true, true));
    CHECK(!winome::should_deelevate_launch(false, false, false));
    CHECK(!winome::should_deelevate_launch(false, true, false));

    // Empty path guard returns false cleanly.
    CHECK(!winome::shell_execute_deelevated(L""));
  }

  // Phase 5 (P5-1): IPC run.exec, privileged config.set & cross-IL security hardening.
  {
    const winome::WinomeConfig saved_cfg = winome::get_config();
    static bool s_run_exec_invoked = false;
    static std::string s_run_exec_arg;
    static bool s_plugin_invoked = false;
    static bool s_cfg_invoked = false;
    s_run_exec_invoked = false;
    s_run_exec_arg.clear();
    s_plugin_invoked = false;
    s_cfg_invoked = false;

    winome::IpcCallbacks sec_cbs{};
    sec_cbs.run_exec = +[](const std::string& cmd, std::string*) -> bool {
      s_run_exec_invoked = true;
      s_run_exec_arg = cmd;
      return true;
    };
    sec_cbs.plugin_action = +[](const std::string&, const std::string&, std::string*) -> bool {
      s_plugin_invoked = true;
      return true;
    };
    sec_cbs.config_set = +[](const std::string&, const std::string&) -> bool {
      s_cfg_invoked = true;
      return true;
    };

    winome::IpcClientTrust low_untrusted{};
    low_untrusted.client_pid = 4242;
    low_untrusted.client_il = 0x2000;
    low_untrusted.server_il = 0x3000;
    low_untrusted.same_or_higher_il = false;
    low_untrusted.is_trusted_settings_app = false;

    winome::IpcClientTrust trusted_settings = low_untrusted;
    trusted_settings.is_trusted_settings_app = true;

    winome::IpcClientTrust same_il{};
    same_il.client_pid = 4243;
    same_il.client_il = 0x3000;
    same_il.server_il = 0x3000;
    same_il.same_or_higher_il = true;
    same_il.is_trusted_settings_app = false;

    CHECK(winome::ipc_is_privileged_config_key("developer_mode"));
    CHECK(winome::ipc_is_privileged_config_key("deelevate_launched_apps"));
    CHECK(winome::ipc_is_privileged_config_key("auto_elevate"));
    CHECK(!winome::ipc_is_privileged_config_key("clock_show_seconds"));

    // 1. developer_mode=false MUST block ALL run.exec (even internal or same-IL).
    {
      winome::WinomeConfig c = saved_cfg;
      c.developer_mode = false;
      winome::update_config(c);
      const std::string r1 = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"run.exec\",\"name\":\"cmd.exe\"}", sec_cbs, &same_il);
      CHECK(r1.find("\"ok\":false") != std::string::npos);
      CHECK(r1.find("developer_mode") != std::string::npos);
      CHECK(!s_run_exec_invoked);

      const std::string r2 = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"run.exec\",\"name\":\"rt\"}", sec_cbs, &same_il);
      CHECK(r2.find("\"ok\":false") != std::string::npos);
      CHECK(!s_run_exec_invoked);
    }

    // 2. developer_mode=true: external commands MUST ALWAYS be forbidden via IPC;
    //    lower-IL clients MUST be rejected even for internal commands.
    {
      winome::WinomeConfig c = saved_cfg;
      c.developer_mode = true;
      winome::update_config(c);

      const std::string r_ext = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"run.exec\",\"name\":\"winome-ctl.exe status\"}", sec_cbs, &same_il);
      CHECK(r_ext.find("run.exec_external_forbidden") != std::string::npos);
      CHECK(!s_run_exec_invoked);

      const std::string r_low = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"run.exec\",\"name\":\"rt\"}", sec_cbs, &low_untrusted);
      CHECK(r_low.find("run.exec_il_denied") != std::string::npos);
      CHECK(!s_run_exec_invoked);

      const std::string r_ok = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"run.exec\",\"name\":\"rt\"}", sec_cbs, &same_il);
      CHECK(r_ok.find("\"ok\":true") != std::string::npos);
      CHECK(s_run_exec_invoked && s_run_exec_arg == "rt");

      // Cross-IL dev/fault commands rejected for untrusted Medium-IL clients.
      CHECK(winome::ipc_dispatch_request_json(
                "{\"cmd\":\"worker.inject_crash\",\"name\":\"system\"}", sec_cbs,
                &low_untrusted)
                .find("privileged_dev_denied") != std::string::npos);
      CHECK(winome::ipc_dispatch_request_json(
                "{\"cmd\":\"dev.op\",\"op\":\"shell.ping\"}", sec_cbs,
                &low_untrusted)
                .find("privileged_dev_denied") != std::string::npos);
      CHECK(winome::ipc_dispatch_request_json(
                "{\"cmd\":\"test.trigger\",\"action\":\"overview_open\"}", sec_cbs,
                &low_untrusted)
                .find("privileged_dev_denied") != std::string::npos);
    }

    // 3. Privileged config keys & plugin actions: blocked for arbitrary lower-IL,
    //    allowed for trusted sibling winome-settings.exe and same-IL clients.
    {
      s_cfg_invoked = false;
      const std::string r_deny = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"config.set\",\"name\":\"developer_mode\",\"value\":true}",
          sec_cbs, &low_untrusted);
      CHECK(r_deny.find("privileged_config_denied") != std::string::npos);
      CHECK(!s_cfg_invoked);

      const std::string r_deny2 = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"config.set\",\"name\":\"deelevate_launched_apps\",\"value\":false}",
          sec_cbs, &low_untrusted);
      CHECK(r_deny2.find("privileged_config_denied") != std::string::npos);
      CHECK(!s_cfg_invoked);

      // Non-privileged UI config key still allowed for Medium-IL clients.
      const std::string r_ui = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"config.set\",\"name\":\"clock_show_seconds\",\"value\":true}",
          sec_cbs, &low_untrusted);
      CHECK(r_ui.find("\"ok\":true") != std::string::npos && s_cfg_invoked);

      // Trusted sibling winome-settings.exe IS permitted to toggle privileged keys
      // and manage extensions.
      s_cfg_invoked = false;
      const std::string r_set = winome::ipc_dispatch_request_json(
          "{\"cmd\":\"config.set\",\"name\":\"developer_mode\",\"value\":true}",
          sec_cbs, &trusted_settings);
      CHECK(r_set.find("\"ok\":true") != std::string::npos && s_cfg_invoked);

      s_plugin_invoked = false;
      CHECK(winome::ipc_dispatch_request_json(
                "{\"cmd\":\"plugin.start\",\"name\":\"demo\"}", sec_cbs,
                &low_untrusted)
                .find("plugin_action_denied") != std::string::npos);
      CHECK(!s_plugin_invoked);
      CHECK(winome::ipc_dispatch_request_json(
                "{\"cmd\":\"plugin.start\",\"name\":\"demo\"}", sec_cbs,
                &trusted_settings)
                .find("\"ok\":true") != std::string::npos);
      CHECK(s_plugin_invoked);
    }

    winome::update_config(saved_cfg);
  }

}

static void test_diagnostics_mirror_mpo_and_stages_2_to_5() {
  // Diagnostics-bundle regression tests:
  // (1) Explorer / shell: URI de-elevation target classification & args,
  // (2) wallpaper.changed live-snapshot throttling & burst coalescing.
  {
    CHECK(winome::is_explorer_or_shell_target(L"explorer.exe"));
    CHECK(winome::is_explorer_or_shell_target(L"C:\\Windows\\EXPLORER.EXE"));
    CHECK(winome::is_explorer_or_shell_target(L"shell:MyComputerFolder"));
    CHECK(winome::is_explorer_or_shell_target(
        L"shell:::{f874310e-b6b7-47dc-bc84-b9e6b38f5903}"));
    CHECK(winome::is_explorer_or_shell_target(
        L"shell:AppsFolder\\Microsoft.Windows.Explorer"));
    CHECK(!winome::is_explorer_or_shell_target(L"C:\\Program Files\\Google\\Chrome\\chrome.exe"));
    CHECK(!winome::is_explorer_or_shell_target(L""));

    CHECK(winome::build_explorer_deelevated_args(L"shell:MyComputerFolder", L"") ==
          L"shell:MyComputerFolder");
    CHECK(winome::build_explorer_deelevated_args(
              L"shell:::{f874310e-b6b7-47dc-bc84-b9e6b38f5903}", L"") ==
          L"shell:::{f874310e-b6b7-47dc-bc84-b9e6b38f5903}");
    CHECK(winome::build_explorer_deelevated_args(
              L"explorer.exe", L"/select,\"C:\\test\\a.exe\"") ==
          L"/select,\"C:\\test\\a.exe\"");

    // First emit is never throttled.
    CHECK(!winome::should_throttle_wallpaper_event(
        "", "C:\\Users\\a\\AppData\\Local\\WINOME\\active-wallpaper.png", -1));
    // Repeated active-wallpaper.png live snapshots throttle for 10s.
    CHECK(winome::should_throttle_wallpaper_event(
        "C:\\Users\\a\\AppData\\Local\\WINOME\\active-wallpaper.png",
        "C:\\Users\\a\\AppData\\Local\\WINOME\\active-wallpaper.png", 3000));
    CHECK(!winome::should_throttle_wallpaper_event(
        "C:\\Users\\a\\AppData\\Local\\WINOME\\active-wallpaper.png",
        "C:\\Users\\a\\AppData\\Local\\WINOME\\active-wallpaper.png", 10500));
    // Rapid different-path bursts (< 1200ms) coalesce, then settle cleanly.
    CHECK(winome::should_throttle_wallpaper_event(
        "C:\\Themes\\CachedImage.jpg", "C:\\Themes\\TranscodedWallpaper", 350));
    CHECK(!winome::should_throttle_wallpaper_event(
        "C:\\Themes\\CachedImage.jpg", "C:\\Themes\\TranscodedWallpaper", 1500));

    // DirectComposition GPU wallpaper card transform & corner-radius helpers.
    const auto tf = winome::compute_dcomp_wallpaper_transform(
        100.0f, 50.0f, 1566.0f, 1150.0f, 2048, 1536);
    CHECK(std::fabs(tf.sx - (1566.0f / 2048.0f)) < 1e-4f);
    CHECK(std::fabs(tf.sy - (1150.0f / 1536.0f)) < 1e-4f);
    CHECK(std::fabs(tf.tx - 100.0f) < 1e-4f);
    CHECK(std::fabs(tf.ty - 50.0f) < 1e-4f);
    CHECK(winome::clamp_dcomp_corner_radius(0.2f, 1000.0f, 800.0f) == 0.0f);
    CHECK(winome::clamp_dcomp_corner_radius(24.0f, 1000.0f, 800.0f) == 24.0f);
    CHECK(winome::clamp_dcomp_corner_radius(60.0f, 80.0f, 40.0f) == 20.0f);

    // Overview GTK HWND Z-order clamp: whenever the DComp overlay is visible &
    // topmost, m_hwnd must never jump above own_dcomp (even on click/focus).
    HWND fake_dcomp = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1001));
    HWND fake_panel = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x2002));
    bool overridden = false;
    CHECK(winome::resolve_overview_dcomp_insert_after(
              HWND_TOP, fake_dcomp, true, &overridden) == fake_dcomp);
    CHECK(overridden);
    CHECK(winome::resolve_overview_dcomp_insert_after(
              fake_panel, fake_dcomp, true, &overridden) == fake_dcomp);
    CHECK(overridden);
    CHECK(winome::resolve_overview_dcomp_insert_after(
              fake_dcomp, fake_dcomp, true, &overridden) == fake_dcomp);
    CHECK(!overridden);
    CHECK(winome::resolve_overview_dcomp_insert_after(
              fake_panel, fake_dcomp, false, &overridden) == fake_panel);
    CHECK(!overridden);

    // Self-driving top-panel Overview color transition state machine:
    // smooth open, idempotent re-targets, seamless mid-flight reversal, snap.
    {
      winome::PanelOverviewTransition tr;
      CHECK(!tr.animating);
      CHECK(tr.current == 0.0);

      // Open 0 -> 1 over 250ms; duplicate set_target(1.0) is a strict no-op.
      CHECK(tr.set_target(1.0, 250, 1000000));
      CHECK(tr.animating);
      CHECK(!tr.set_target(1.0, 250, 1020000));

      // First tick anchors start_us to frame_time - half_frame (even after 80ms setup delay).
      CHECK(tr.advance(1080000, 8000));
      CHECK(tr.current > 0.01 && tr.current < 0.15);
      const double p1 = tr.current;
      // Mid-way (125ms later): monotonic progress.
      CHECK(tr.advance(1205000, 8000));
      CHECK(tr.current > p1 && tr.current < 0.99);
      const double mid = tr.current;

      // Mid-flight reversal back to 0.0 starts seamlessly from @mid with zero jump.
      CHECK(tr.set_target(0.0, 250, 1205000));
      CHECK(tr.animating);
      CHECK(std::fabs(tr.current - mid) < 1e-9);
      CHECK(tr.duration_us < 250000);
      CHECK(tr.advance(1205000, 8000));
      CHECK(tr.current < mid && tr.current > 0.0);

      // Finish closing cleanly at exact 0.0.
      CHECK(!tr.advance(1500000, 8000));
      CHECK(!tr.animating);
      CHECK(tr.current == 0.0);

      // Immediate snap (duration = 0).
      CHECK(tr.set_target(1.0, 0, 1600000));
      CHECK(!tr.animating);
      CHECK(tr.current == 1.0);
      CHECK(!tr.set_target(1.0, 250, 1605000));
    }

    // Dual-monitor WorkerW DWM live-wallpaper source crop math (with panel inset).
    {
      const RECT host_rc{-9, 0, 2039, 2616};
      const RECT mon1{0, 0, 1920, 1080};
      const RECT mon2{-9, 1080, 2039, 2616};
      const RECT src1 = winome::compute_dwm_live_wallpaper_source_rect(
          host_rc, mon1, 2048, 2616, 32);
      CHECK(src1.left == 9);
      CHECK(src1.top == 32);
      CHECK(src1.right == 1929);
      CHECK(src1.bottom == 1080);

      const RECT src2 = winome::compute_dwm_live_wallpaper_source_rect(
          host_rc, mon2, 2048, 2616, 32);
      CHECK(src2.left == 0);
      CHECK(src2.top == 1112);
      CHECK(src2.right == 2048);
      CHECK(src2.bottom == 2616);

      // Proportional occlusion crop inside a workspace thumbnail pill's sub-source.
      const RECT full_pill{100, 50, 300, 150};
      const RECT top_half{100, 50, 300, 100};
      const RECT sub1 = winome::remap_dwm_sub_source_rect(src1, full_pill, top_half);
      CHECK(sub1.left == 9);
      CHECK(sub1.top == 32);
      CHECK(sub1.right == 1929);
      CHECK(sub1.bottom == 556);
    }

    // Real end-to-end Stage B zero-copy GPU composition surface smoke test
    // (runs on hardware GPU hosts; gracefully skips on headless software CI).
    {
      winome::DCompWallpaperLayer layer;
      RECT rc{0, 0, 320, 180};
      if (layer.ensure_created(rc)) {
        HMODULE d3d_mod = LoadLibraryW(L"d3d11.dll");
        HMODULE dcomp_mod = LoadLibraryW(L"dcomp.dll");
        using CreateD3DFn = HRESULT(WINAPI*)(
            IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
            const D3D_FEATURE_LEVEL*, UINT, UINT,
            ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
        using CreateSurfHandleFn = HRESULT(WINAPI*)(
            DWORD, SECURITY_ATTRIBUTES*, HANDLE*);
        auto create_d3d = d3d_mod
            ? reinterpret_cast<CreateD3DFn>(reinterpret_cast<void*>(
                  GetProcAddress(d3d_mod, "D3D11CreateDevice")))
            : nullptr;
        auto create_sh = dcomp_mod
            ? reinterpret_cast<CreateSurfHandleFn>(reinterpret_cast<void*>(
                  GetProcAddress(dcomp_mod, "DCompositionCreateSurfaceHandle")))
            : nullptr;
        if (create_d3d != nullptr && create_sh != nullptr) {
          ID3D11Device* dev = nullptr;
          ID3D11DeviceContext* ctx = nullptr;
          const D3D_FEATURE_LEVEL fls[] = {
              D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
              D3D_FEATURE_LEVEL_10_1};
          if (SUCCEEDED(create_d3d(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 3,
                                   D3D11_SDK_VERSION, &dev, nullptr, &ctx)) &&
              dev != nullptr) {
            static const IID kIidDxgiDev = {
                0x54ec77fa, 0x1377, 0x44e6,
                {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
            static const IID kIidDxgiAdp = {
                0x2411e7e1, 0x12ac, 0x4ccf,
                {0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0}};
            static const IID kIidDxgiFacMedia = {
                0x41e7d1f2, 0xa591, 0x4f7b,
                {0xa2, 0xe5, 0xfa, 0x9c, 0x84, 0x3e, 0x1c, 0x12}};
            IDXGIDevice* dxgi_dev = nullptr;
            IDXGIAdapter* adp = nullptr;
            IDXGIFactoryMedia* fac_media = nullptr;
            if (SUCCEEDED(dev->QueryInterface(
                    kIidDxgiDev, reinterpret_cast<void**>(&dxgi_dev))) &&
                dxgi_dev != nullptr &&
                SUCCEEDED(dxgi_dev->GetParent(
                    kIidDxgiAdp, reinterpret_cast<void**>(&adp))) &&
                adp != nullptr &&
                SUCCEEDED(adp->GetParent(
                    kIidDxgiFacMedia, reinterpret_cast<void**>(&fac_media))) &&
                fac_media != nullptr) {
              HANDLE worker_h = nullptr;
              CHECK(SUCCEEDED(create_sh(COMPOSITIONOBJECT_ALL_ACCESS, nullptr,
                                        &worker_h)));
              CHECK(worker_h != nullptr);
              if (worker_h != nullptr) {
                DXGI_SWAP_CHAIN_DESC1 scd{};
                scd.Width = 320;
                scd.Height = 180;
                scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                scd.SampleDesc.Count = 1;
                scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                scd.BufferCount = 2;
                scd.Scaling = DXGI_SCALING_STRETCH;
                scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
                IDXGISwapChain1* sc = nullptr;
                HRESULT hr = fac_media->CreateSwapChainForCompositionSurfaceHandle(
                    dev, worker_h, &scd, nullptr, &sc);
                if (FAILED(hr) || sc == nullptr) {
                  scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
                  hr = fac_media->CreateSwapChainForCompositionSurfaceHandle(
                      dev, worker_h, &scd, nullptr, &sc);
                }
                CHECK(SUCCEEDED(hr) && sc != nullptr);
                if (sc != nullptr) {
                  CHECK(SUCCEEDED(sc->Present(0, 0)));
                  HANDLE dup_h = nullptr;
                  CHECK(DuplicateHandle(GetCurrentProcess(), worker_h,
                                        GetCurrentProcess(), &dup_h, 0, FALSE,
                                        DUPLICATE_SAME_ACCESS) != FALSE);
                  CHECK(layer.set_live_gpu_surface(dup_h, 320, 180, 1));
                  CHECK(layer.has_live_gpu_surface());

                  winome::DCompCardDesc card{};
                  card.left = 10.0f;
                  card.top = 10.0f;
                  card.right = 310.0f;
                  card.bottom = 170.0f;
                  card.radius_px = 24.0f;
                  card.draw_x = 10.0f;
                  card.draw_y = 10.0f;
                  card.draw_w = 300.0f;
                  card.draw_h = 160.0f;
                  card.is_live = true;
                  card.use_live_gpu_surface = true;
                  CHECK(layer.update_cards({card}));
                  layer.clear_live_gpu_surface();
                  CHECK(!layer.has_live_gpu_surface());
                  sc->Release();
                }
                CloseHandle(worker_h);
              }
            }
            if (fac_media) fac_media->Release();
            if (adp) adp->Release();
            if (dxgi_dev) dxgi_dev->Release();
            if (ctx) ctx->Release();
            dev->Release();
          }
        }
        // Native DWM live-wallpaper host + antialiased corner mask test (if a
        // live wallpaper engine is active on the current desktop, test against
        // its real WorkerW; otherwise skip cleanly).
        {
          RECT mon1{0, 0, 1920, 1080};
          auto live_tgt = winome::live_wallpaper_detect_target(mon1);
          if (live_tgt.active && live_tgt.capture_hwnd != nullptr) {
            winome::DCompCardDesc lcard{};
            lcard.left = 20.0f;
            lcard.top = 20.0f;
            lcard.right = 300.0f;
            lcard.bottom = 160.0f;
            lcard.radius_px = 24.0f;
            lcard.backdrop_rgb = 0x222226u;
            lcard.live_dwm_hwnd = live_tgt.capture_hwnd;
            lcard.live_dwm_host_rect = live_tgt.host_rect;
            lcard.live_dwm_monitor_rect = mon1;
            lcard.live_dwm_panel_height = 32;
            CHECK(layer.update_cards({lcard}));
            CHECK(layer.has_live_dwm_wallpaper());
            CHECK(layer.live_hwnd() != nullptr);
            layer.clear_live_dwm_wallpaper();
            CHECK(!layer.has_live_dwm_wallpaper());
          }
        }
        layer.destroy();
        winome::dcomp_wallpaper_shutdown();
      }
    }
  }

  // Test GDI-redirected top-panel presentation mirror sync decisions (immune
  // to DWM/Intel MPO WS_EX_NOREDIRECTIONBITMAP plane dropouts on secondary monitors).
  {
    CHECK(winome::is_winome_shell_window_class(L"WINOME_PanelMirror"));

    const winome::PanelMirrorRect sec_rect{-9, 1080, 2039, 1112};
    const winome::PanelMirrorRect empty_rect{0, 0, 0, 0};

    // Unpainted mirror must never show prematurely (zero startup flash).
    auto p0 = winome::compute_panel_mirror_sync_plan(
        true, false, sec_rect, false, true, sec_rect, true, false);
    CHECK(!p0.should_show && !p0.should_hide && !p0.needs_set_window_pos);

    // First painted frame while panel is visible -> show & place atomically.
    auto p1 = winome::compute_panel_mirror_sync_plan(
        true, false, sec_rect, false, false, empty_rect, false, true);
    CHECK(p1.should_show && !p1.should_hide && p1.needs_set_window_pos);

    // Steady-state visible, topmost, exact rect, directly above panel -> zero SWP churn.
    auto p2 = winome::compute_panel_mirror_sync_plan(
        true, false, sec_rect, true, true, sec_rect, true, true);
    CHECK(!p2.should_show && !p2.should_hide && !p2.needs_set_window_pos);

    // Panel moved/resized (e.g. display change) -> needs reposition.
    const winome::PanelMirrorRect moved_rect{0, 1080, 2560, 1112};
    auto p3 = winome::compute_panel_mirror_sync_plan(
        true, false, moved_rect, true, true, sec_rect, true, true);
    CHECK(!p3.should_show && !p3.should_hide && p3.needs_set_window_pos);

    // Panel jumped above mirror (lost directly-above invariant) -> restack.
    auto p4 = winome::compute_panel_mirror_sync_plan(
        true, false, sec_rect, true, true, sec_rect, false, true);
    CHECK(!p4.should_show && !p4.should_hide && p4.needs_set_window_pos);

    // Fullscreen hide or DWM cloak -> hide mirror immediately.
    auto p5 = winome::compute_panel_mirror_sync_plan(
        false, false, sec_rect, true, true, sec_rect, true, true);
    CHECK(!p5.should_show && p5.should_hide && !p5.needs_set_window_pos);

    auto p6 = winome::compute_panel_mirror_sync_plan(
        true, true, sec_rect, true, true, sec_rect, true, true);
    CHECK(!p6.should_show && p6.should_hide && !p6.needs_set_window_pos);
  }

  // Test DWM MPO registry helper predicates and reg.exe argument builders.
  {
    CHECK(!winome::is_dwm_mpo_disabled_from_reg_value(false, REG_DWORD, 5u));
    CHECK(!winome::is_dwm_mpo_disabled_from_reg_value(true, REG_SZ, 5u));
    CHECK(!winome::is_dwm_mpo_disabled_from_reg_value(true, REG_DWORD, 0u));
    CHECK(winome::is_dwm_mpo_disabled_from_reg_value(true, REG_DWORD, 5u));

    const std::wstring add_args = winome::build_dwm_mpo_reg_exe_args(true);
    CHECK(add_args.find(L"add ") == 0);
    CHECK(add_args.find(L"OverlayTestMode") != std::wstring::npos);
    CHECK(add_args.find(L"/d 5") != std::wstring::npos);
    CHECK(add_args.find(L"/reg:64") != std::wstring::npos);

    const std::wstring del_args = winome::build_dwm_mpo_reg_exe_args(false);
    CHECK(del_args.find(L"delete ") == 0);
    CHECK(del_args.find(L"OverlayTestMode") != std::wstring::npos);
    CHECK(del_args.find(L"/reg:64") != std::wstring::npos);
  }

  // Stage 2 tests: Jump List indirect string & display title priority (#6),
  // and Overview touchscreen swipe recognizer (#39).
  {
    CHECK(winome::jump_list_resolve_indirect_string(L"  New Tab  ") == L"New Tab");
    CHECK(winome::jump_list_resolve_indirect_string(L"@nonexistent_winome_dll_999.dll,-1").empty());
    // Real Windows shell32 resource string must resolve cleanly instead of being dropped.
    const std::wstring sys_res =
        winome::jump_list_resolve_indirect_string(L"@%SystemRoot%\\system32\\shell32.dll,-21799");
    CHECK(!sys_res.empty() && sys_res[0] != L'@');

    CHECK(winome::jump_list_select_display_title(
              L"New Incognito Window", L"Fallback Desc", L"PIDL Name",
              L"C:\\Apps\\chrome.exe") == "New Incognito Window");
    CHECK(winome::jump_list_select_display_title(
              L"@nonexistent_winome_dll_999.dll,-1", L"Open Folder",
              L"PIDL Name", L"C:\\Apps\\explorer.exe") == "Open Folder");
    CHECK(winome::jump_list_select_display_title(
              L"", L"@nonexistent_winome_dll_999.dll,-1", L"Downloads",
              L"C:\\Users\\Alice\\Downloads") == "Downloads");
    CHECK(winome::jump_list_select_display_title(
              L"", L"", L"", L"C:\\Docs\\notes.txt") == "notes.txt");

    using Act = winome::OverviewTouchSwipeAction;
    CHECK(winome::resolve_overview_touch_swipe(-120.0, 10.0, 1, false) ==
          Act::WorkspaceNext);
    CHECK(winome::resolve_overview_touch_swipe(120.0, -15.0, 1, false) ==
          Act::WorkspacePrev);
    CHECK(winome::resolve_overview_touch_swipe(-120.0, 5.0, 1, true) ==
          Act::AppGridNextPage);
    CHECK(winome::resolve_overview_touch_swipe(120.0, 5.0, 1, true) ==
          Act::AppGridPrevPage);
    CHECK(winome::resolve_overview_touch_swipe(10.0, -120.0, 1, false) ==
          Act::OpenAppGrid);
    CHECK(winome::resolve_overview_touch_swipe(10.0, 120.0, 1, true) ==
          Act::CloseAppGrid);
    CHECK(winome::resolve_overview_touch_swipe(10.0, 120.0, 1, false) ==
          Act::DismissOverview);
    // Below DPI-scaled threshold or ambiguous diagonal -> None.
    CHECK(winome::resolve_overview_touch_swipe(-90.0, 0.0, 2, false) ==
          Act::None);
    CHECK(winome::resolve_overview_touch_swipe(-100.0, -90.0, 1, false) ==
          Act::None);
  }

  // Stage 3 tests: workspace thumbnail threshold (#9), process-tree bottom-up
  // kill ordering (#11), Taskband FavoritesResolve ShellLink scanner (#7), and
  // taskbar_pins_imported config roundtrip.
  {
    // Dynamic workspaces: hidden for 1 or 2 desktops (1 active + 1 trailing empty),
    // shown for >= 3 or during active window drag.
    CHECK(!winome::should_show_overview_workspace_thumbs(true, 1, true, false));
    CHECK(!winome::should_show_overview_workspace_thumbs(true, 2, true, false));
    CHECK(winome::should_show_overview_workspace_thumbs(true, 3, true, false));
    CHECK(winome::should_show_overview_workspace_thumbs(true, 2, true, true));
    // Fixed workspaces: shown as soon as >= 2 desktops.
    CHECK(!winome::should_show_overview_workspace_thumbs(true, 1, false, false));
    CHECK(winome::should_show_overview_workspace_thumbs(true, 2, false, false));
    CHECK(!winome::should_show_overview_workspace_thumbs(false, 4, true, true));

    // Process tree bottom-up ordering (grandchildren before children before root) + cycle safety.
    std::vector<winome::ProcessTreeNode> nodes = {
        {100, 1},
        {200, 100},
        {201, 100},
        {300, 200},
        {400, 999},  // unrelated process
    };
    const auto tree = winome::collect_process_tree_bottom_up({100}, nodes);
    CHECK(tree.size() == 4);
    CHECK(tree[0] == 300);  // deepest child first
    CHECK(tree[1] == 200);
    CHECK(tree[2] == 201);
    CHECK(tree[3] == 100);  // root last
    // Cycle safety: 500 -> 501 -> 500 must terminate cleanly.
    const auto cyc = winome::collect_process_tree_bottom_up(
        {500}, {{500, 501}, {501, 500}});
    CHECK(cyc.size() == 2);

    // Embedded ShellLink header scanner for Taskband\FavoritesResolve (#7).
    std::vector<uint8_t> blob(220, 0);
    static constexpr uint8_t kSig[20] = {
        0x4C, 0x00, 0x00, 0x00,
        0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46,
    };
    std::memcpy(blob.data() + 12, kSig, 20);
    std::memcpy(blob.data() + 110, kSig, 20);
    const auto offs = winome::extract_shell_link_header_offsets(blob.data(), blob.size());
    CHECK(offs.size() == 2 && offs[0] == 12 && offs[1] == 110);

    // Config serialization roundtrip for taskbar_pins_imported.
    winome::WinomeConfig c_in;
    c_in.taskbar_pins_imported = true;
    const std::string serialized = winome::serialize_config(c_in, false);
    winome::WinomeConfig c_out;
    CHECK(winome::parse_config(serialized, &c_out));
    CHECK(c_out.taskbar_pins_imported);
  }

  // Stage 4 tests: extended plugin slots (#0), quick_settings.menu:<slot> (#17),
  // capability mapping, and security boundary verification (#4/#18).
  {
    CHECK(winome::is_valid_plugin_slot("quick_settings.menu:vpn"));
    CHECK(winome::is_valid_plugin_slot("quick_settings.menu:default"));
    CHECK(!winome::is_valid_plugin_slot("quick_settings.menu:../bad"));
    CHECK(winome::is_valid_plugin_slot("calendar.events"));
    CHECK(winome::is_valid_plugin_slot("winx.menu"));
    CHECK(winome::is_valid_plugin_slot("overview.window_menu"));
    CHECK(winome::is_valid_plugin_slot("run.providers"));
    CHECK(winome::is_valid_plugin_slot("background_apps.actions"));

    CHECK(winome::required_capability_for_slot("quick_settings.menu:vpn") ==
          "quicksettings");
    CHECK(winome::required_capability_for_slot("calendar.events") == "calendar");
    CHECK(winome::required_capability_for_slot("winx.menu") == "context_menu");
    CHECK(winome::required_capability_for_slot("overview.window_menu") ==
          "context_menu");
    CHECK(winome::required_capability_for_slot("run.providers") == "search");
    CHECK(winome::required_capability_for_slot("background_apps.actions") ==
          "quicksettings");
  }

  // Stage 5 tests: 4-way flick-to-monitor geometry, horizontal Up=Left /
  // Down=Right mapping, workspace conflict guard, and peek vertical slide dir.
  {
    const RECT center{0, 0, 1920, 1080};
    const RECT top{0, -1080, 1920, 0};
    const RECT bottom{0, 1080, 1920, 2160};
    const RECT left{-1920, 0, 0, 1080};
    const RECT right{1920, 0, 3840, 1080};
    HMONITOR h_top = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1001));
    HMONITOR h_bot = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1002));
    HMONITOR h_left = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1003));
    HMONITOR h_right = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x1004));

    // 1. 5-monitor cross arrangement: exact physical 4-way match.
    std::vector<winome::FlickMonitorCandidate> cross = {
        {h_top, top}, {h_bot, bottom}, {h_left, left}, {h_right, right},
    };
    CHECK(winome::resolve_flick_target_monitor(center, cross, 0.0, -2000.0, 1) == h_top);
    CHECK(winome::resolve_flick_target_monitor(center, cross, 0.0, 2000.0, 1) == h_bot);
    CHECK(winome::resolve_flick_target_monitor(center, cross, -2000.0, 0.0, 1) == h_left);
    CHECK(winome::resolve_flick_target_monitor(center, cross, 2000.0, 0.0, 1) == h_right);

    // 2. 5-monitor horizontal strip: Up -> Left neighbor, Down -> Right neighbor.
    const RECT far_left{-3840, 0, -1920, 1080};
    const RECT far_right{3840, 0, 5760, 1080};
    HMONITOR h_fl = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x2001));
    HMONITOR h_fr = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(0x2002));
    std::vector<winome::FlickMonitorCandidate> horiz_row = {
        {h_fl, far_left}, {h_left, left}, {h_right, right}, {h_fr, far_right},
    };
    CHECK(winome::resolve_flick_target_monitor(center, horiz_row, 0.0, -2000.0, 1) == h_left);
    CHECK(winome::resolve_flick_target_monitor(center, horiz_row, 0.0, 2000.0, 1) == h_right);

    // 3. Workspace conflict guard: if a workspace exists to the left/right,
    //    horizontal flick in that direction is disabled (returns nullptr),
    //    while Up/Down still works!
    CHECK(winome::resolve_flick_target_monitor(center, horiz_row, -2000.0, 0.0, 1, true, false) == nullptr);
    CHECK(winome::resolve_flick_target_monitor(center, horiz_row, 2000.0, 0.0, 1, false, true) == nullptr);
    CHECK(winome::resolve_flick_target_monitor(center, horiz_row, 0.0, -2000.0, 1, true, true) == h_left);
    CHECK(winome::resolve_flick_target_monitor(center, horiz_row, 0.0, 2000.0, 1, true, true) == h_right);

    // 4. Higher velocity threshold (less sensitive): 1200 px/s must NOT fire.
    CHECK(winome::resolve_flick_target_monitor(center, cross, 1200.0, 0.0, 1) == nullptr);
    CHECK(winome::resolve_flick_target_monitor(center, cross, 2000.0, 0.0, 2) == nullptr);

    // 5. Remote peek vertical slide direction: Above/Left -> +1 (slide DOWN),
    //    Below/Right -> -1 (slide UP).
    CHECK(winome::resolve_monitor_peek_slide_dir(center, top) == +1);
    CHECK(winome::resolve_monitor_peek_slide_dir(center, left) == +1);
    CHECK(winome::resolve_monitor_peek_slide_dir(center, bottom) == -1);
    CHECK(winome::resolve_monitor_peek_slide_dir(center, right) == -1);

    // 6. Two-finger vertical swipe switches remote monitor peek; horizontal
    //    switches workspace or App Grid page.
    CHECK(winome::resolve_overview_two_finger_swipe(0.0, -120.0, 1, false) ==
          winome::OverviewTouchSwipeAction::MonitorPeekNext);
    CHECK(winome::resolve_overview_two_finger_swipe(0.0, 120.0, 1, false) ==
          winome::OverviewTouchSwipeAction::MonitorPeekPrev);
    CHECK(winome::resolve_overview_two_finger_swipe(-120.0, 0.0, 1, false) ==
          winome::OverviewTouchSwipeAction::WorkspaceNext);
    CHECK(winome::resolve_overview_two_finger_swipe(120.0, 0.0, 1, true) ==
          winome::OverviewTouchSwipeAction::AppGridPrevPage);
  }

}

void run_worker_and_phase_tests() {
  test_worker_phases_0_to_3();
  test_worker_phases_4_5_and_regressions();
  test_roadmap_phases_0_to_5();
  test_diagnostics_mirror_mpo_and_stages_2_to_5();
}

}  // namespace winome_test
