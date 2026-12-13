// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "worker-supervisor.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <sstream>

namespace winome {
namespace {

int64_t steady_now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty())
    return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                              nullptr, 0);
  if (n <= 0)
    return {};
  std::wstring out(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                      &out[0], n);
  return out;
}

bool file_exists_w(const std::wstring& path) {
  if (path.empty())
    return false;
  DWORD attrs = GetFileAttributesW(path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring dir_of_w(const std::wstring& path) {
  const size_t pos = path.find_last_of(L"\\/");
  if (pos == std::wstring::npos)
    return {};
  return path.substr(0, pos);
}

std::wstring quote_arg_w(const std::wstring& s) {
  std::wstring out = L"\"";
  for (wchar_t ch : s) {
    if (ch == L'"')
      out += L"\\\"";
    else
      out.push_back(ch);
  }
  out.push_back(L'"');
  return out;
}

struct Registry {
  std::mutex mu;
  std::unordered_map<std::string, WorkerDomainClient*> clients;
};

Registry& global_registry() {
  // Immortal singleton so static WorkerDomainClient destructors running during
  // process exit never lock a destroyed mutex (prevents std::terminate on exit).
  static Registry* r = new Registry();
  return *r;
}

}  // namespace

const char* worker_state_name(WorkerState s) {
  switch (s) {
    case WorkerState::Stopped:    return "stopped";
    case WorkerState::Starting:   return "starting";
    case WorkerState::Running:    return "running";
    case WorkerState::Restarting: return "restarting";
    case WorkerState::Tripped:    return "tripped";
  }
  return "unknown";
}

std::wstring resolve_worker_executable_path() {
  wchar_t exe_buf[MAX_PATH] = {};
  const DWORD len = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
  if (len == 0 || len >= MAX_PATH)
    return L"winome-worker.exe";

  const std::wstring exe_dir = dir_of_w(std::wstring(exe_buf, len));
  const std::wstring sibling = exe_dir + L"\\winome-worker.exe";
  const bool has_sibling = file_exists_w(sibling);

  // Meson dev/test layouts: build/src/winome.exe or build/tests/winome-tests.exe
  // -> build/worker/winome-worker.exe. If both exist, prefer the newer binary
  // so an incremental ninja build can never accidentally launch a stale copy.
  const std::wstring parent = dir_of_w(exe_dir);
  std::wstring meson_worker;
  bool has_meson = false;
  if (!parent.empty()) {
    meson_worker = parent + L"\\worker\\winome-worker.exe";
    has_meson = file_exists_w(meson_worker);
  }

  if (has_sibling && has_meson) {
    WIN32_FILE_ATTRIBUTE_DATA sib_attr{};
    WIN32_FILE_ATTRIBUTE_DATA mes_attr{};
    if (GetFileAttributesExW(sibling.c_str(), GetFileExInfoStandard, &sib_attr) &&
        GetFileAttributesExW(meson_worker.c_str(), GetFileExInfoStandard, &mes_attr)) {
      if (CompareFileTime(&mes_attr.ftLastWriteTime, &sib_attr.ftLastWriteTime) > 0)
        return meson_worker;
    }
    return sibling;
  }
  if (has_sibling)
    return sibling;
  if (has_meson)
    return meson_worker;

  return sibling;
}

// --- RunSession --------------------------------------------------------------

WorkerDomainClient::RunSession::~RunSession() {
  if (process != nullptr) {
    CloseHandle(process);
    process = nullptr;
  }
  if (job != nullptr) {
    CloseHandle(job);
    job = nullptr;
  }
  if (stop_event != nullptr) {
    CloseHandle(stop_event);
    stop_event = nullptr;
  }
  if (broken_event != nullptr) {
    CloseHandle(broken_event);
    broken_event = nullptr;
  }
}

bool WorkerDomainClient::RunSession::enqueue_frame(std::string frame) {
  {
    std::lock_guard<std::mutex> lk(send_mu);
    if (send_closed || send_queue.size() >= kMaxSendQueue)
      return false;
    send_queue.push_back(std::move(frame));
  }
  send_cv.notify_one();
  return true;
}

void WorkerDomainClient::RunSession::cancel_all_rpcs(const std::string& reason) {
  std::unordered_map<uint64_t, std::shared_ptr<PendingRpc>> copy;
  {
    std::lock_guard<std::mutex> lk(rpc_mu);
    copy.swap(pending_rpcs);
  }
  for (auto& kv : copy) {
    auto& rpc = kv.second;
    std::lock_guard<std::mutex> rlk(rpc->mu);
    rpc->ok = false;
    rpc->error = reason;
    rpc->done = true;
    rpc->cv.notify_all();
  }
}

// --- WorkerDomainClient ------------------------------------------------------

WorkerDomainClient::~WorkerDomainClient() {
  try {
    stop();
  } catch (...) {
  }
}

bool WorkerDomainClient::start(const WorkerDomainConfig& cfg) {
  stop();
  if (cfg.domain.empty())
    return false;

  cfg_ = cfg;
  stop_requested_.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(mu_);
    health_ = WorkerHealthSnapshot{};
    health_.domain = cfg_.domain;
    health_.state = WorkerState::Starting;
    manual_restart_requested_ = false;
    breaker_reset_requested_ = false;
    crash_timestamps_ms_.clear();
  }

  worker_supervisor_register(cfg_.domain, this);
  registered_.store(true, std::memory_order_release);
  supervisor_thread_ = std::thread(&WorkerDomainClient::supervisor_loop, this);
  return true;
}

void WorkerDomainClient::stop() {
  stop_requested_.store(true, std::memory_order_release);
  std::shared_ptr<RunSession> sess;
  {
    std::lock_guard<std::mutex> lk(mu_);
    sess = active_session_;
  }
  if (sess && sess->stop_event != nullptr) {
    // Ask worker nicely first before signaling stop_event.
    sess->enqueue_frame("{\"type\":\"req\",\"id\":0,\"op\":\"shutdown\",\"params\":{}}");
    SetEvent(sess->stop_event);
    sess->send_cv.notify_all();
  }
  state_cv_.notify_all();

  if (supervisor_thread_.joinable())
    supervisor_thread_.join();

  if (registered_.exchange(false, std::memory_order_acq_rel) &&
      !cfg_.domain.empty()) {
    worker_supervisor_unregister(cfg_.domain, this);
  }

  {
    std::lock_guard<std::mutex> lk(mu_);
    health_.state = WorkerState::Stopped;
    health_.pid = 0;
    active_session_.reset();
  }
  state_cv_.notify_all();
}

bool WorkerDomainClient::wait_until_running(int timeout_ms) const {
  std::unique_lock<std::mutex> lk(mu_);
  return state_cv_.wait_for(
      lk, std::chrono::milliseconds(timeout_ms), [&] {
        return health_.state == WorkerState::Running ||
               health_.state == WorkerState::Tripped ||
               stop_requested_.load(std::memory_order_acquire);
      }) && health_.state == WorkerState::Running;
}

bool WorkerDomainClient::send_async(const std::string& op,
                                    const std::string& params_json) {
  std::shared_ptr<RunSession> sess;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (health_.state != WorkerState::Running)
      return false;
    sess = active_session_;
  }
  if (!sess)
    return false;

  const uint64_t id = next_req_id_.fetch_add(1, std::memory_order_relaxed);
  std::string frame = "{\"type\":\"req\",\"id\":" + std::to_string(id) +
                      ",\"op\":" + worker_json_escape(op) +
                      ",\"async\":true,\"params\":" +
                      (params_json.empty() ? "{}" : params_json) + "}";
  return sess->enqueue_frame(std::move(frame));
}

bool WorkerDomainClient::request_sync(const std::string& op,
                                      const std::string& params_json,
                                      std::string* out_data_json,
                                      std::string* out_err,
                                      int timeout_ms) {
  std::shared_ptr<RunSession> sess;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (health_.state != WorkerState::Running) {
      if (out_err != nullptr)
        *out_err = "worker_not_running";
      return false;
    }
    sess = active_session_;
  }
  if (!sess) {
    if (out_err != nullptr)
      *out_err = "no_active_session";
    return false;
  }
  return request_on_session(sess, op, params_json, out_data_json, out_err,
                            timeout_ms);
}

bool WorkerDomainClient::request_on_session(
    const std::shared_ptr<RunSession>& session,
    const std::string& op,
    const std::string& params_json,
    std::string* out_data_json,
    std::string* out_err,
    int timeout_ms) {
  if (!session) {
    if (out_err != nullptr)
      *out_err = "no_session";
    return false;
  }

  const uint64_t id = next_req_id_.fetch_add(1, std::memory_order_relaxed);
  auto rpc = std::make_shared<PendingRpc>();
  {
    std::lock_guard<std::mutex> lk(session->rpc_mu);
    session->pending_rpcs[id] = rpc;
  }

  std::string frame = "{\"type\":\"req\",\"id\":" + std::to_string(id) +
                      ",\"op\":" + worker_json_escape(op) +
                      ",\"params\":" +
                      (params_json.empty() ? "{}" : params_json) + "}";
  if (!session->enqueue_frame(std::move(frame))) {
    std::lock_guard<std::mutex> lk(session->rpc_mu);
    session->pending_rpcs.erase(id);
    if (out_err != nullptr)
      *out_err = "send_queue_full_or_closed";
    return false;
  }

  std::unique_lock<std::mutex> rlk(rpc->mu);
  const bool finished = rpc->cv.wait_for(
      rlk, std::chrono::milliseconds(timeout_ms), [&] { return rpc->done; });

  if (!finished) {
    {
      std::lock_guard<std::mutex> lk(session->rpc_mu);
      session->pending_rpcs.erase(id);
    }
    if (out_err != nullptr)
      *out_err = "timeout";
    return false;
  }

  if (rpc->ok) {
    if (out_data_json != nullptr)
      *out_data_json = rpc->data_json;
    return true;
  }
  if (out_err != nullptr)
    *out_err = rpc->error.empty() ? "worker_error" : rpc->error;
  return false;
}

bool WorkerDomainClient::restart(const std::string& reason) {
  std::shared_ptr<RunSession> sess;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (stop_requested_.load(std::memory_order_acquire))
      return false;
    manual_restart_requested_ = true;
    manual_restart_reason_ = reason;
    sess = active_session_;
  }
  if (sess && sess->broken_event != nullptr)
    SetEvent(sess->broken_event);
  state_cv_.notify_all();
  return true;
}

bool WorkerDomainClient::reset_breaker() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    crash_timestamps_ms_.clear();
    breaker_reset_requested_ = true;
    health_.missed_heartbeats = 0;
    if (health_.state == WorkerState::Tripped)
      health_.state = WorkerState::Restarting;
  }
  state_cv_.notify_all();
  return true;
}

WorkerHealthSnapshot WorkerDomainClient::health() const {
  std::lock_guard<std::mutex> lk(mu_);
  return health_;
}

std::string WorkerDomainClient::domain() const {
  std::lock_guard<std::mutex> lk(mu_);
  return health_.domain;
}

void WorkerDomainClient::set_state(WorkerState st, const std::string& detail) {
  std::function<void(WorkerState, const std::string&)> cb;
  bool notify_cb = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    const bool state_changed = (health_.state != st);
    const bool detail_changed =
        !detail.empty() && (health_.last_error != detail);
    health_.state = st;
    if (!detail.empty())
      health_.last_error = detail;
    if (state_changed || detail_changed) {
      cb = cfg_.on_state_changed;
      notify_cb = static_cast<bool>(cb);
    }
  }
  state_cv_.notify_all();
  if (notify_cb)
    cb(st, detail);
}

bool WorkerDomainClient::record_crash_and_check_trip(int64_t now_ms) {
  std::lock_guard<std::mutex> lk(mu_);
  const int64_t cutoff = now_ms - cfg_.crash_trip_window_ms;
  crash_timestamps_ms_.erase(
      std::remove_if(crash_timestamps_ms_.begin(), crash_timestamps_ms_.end(),
                     [cutoff](int64_t ts) { return ts < cutoff; }),
      crash_timestamps_ms_.end());
  crash_timestamps_ms_.push_back(now_ms);
  return cfg_.crash_trip_threshold > 0 &&
         static_cast<int>(crash_timestamps_ms_.size()) >=
             cfg_.crash_trip_threshold;
}

void WorkerDomainClient::writer_loop(std::shared_ptr<RunSession> session) {
  while (true) {
    std::string frame;
    {
      std::unique_lock<std::mutex> lk(session->send_mu);
      session->send_cv.wait(lk, [&] {
        return session->send_closed || !session->send_queue.empty();
      });
      if (session->send_queue.empty()) {
        if (session->send_closed)
          break;
        continue;
      }
      frame = std::move(session->send_queue.front());
      session->send_queue.pop_front();
    }
    if (!session->pipe.write_frame(frame, 2000, session->stop_event)) {
      if (session->broken_event != nullptr)
        SetEvent(session->broken_event);
      break;
    }
  }
}

void WorkerDomainClient::reader_loop(std::shared_ptr<RunSession> session) {
  while (!stop_requested_.load(std::memory_order_acquire)) {
    std::string payload;
    bool timed_out = false;
    if (!session->pipe.read_frame(&payload, 250, session->stop_event,
                                  &timed_out)) {
      if (timed_out)
        continue;
      if (session->broken_event != nullptr)
        SetEvent(session->broken_event);
      break;
    }

    std::string type;
    if (!worker_json_get_string(payload, "type", &type))
      continue;

    if (type == "resp") {
      uint64_t id = 0;
      if (!worker_json_get_uint64(payload, "id", &id))
        continue;
      std::shared_ptr<PendingRpc> rpc;
      {
        std::lock_guard<std::mutex> lk(session->rpc_mu);
        auto it = session->pending_rpcs.find(id);
        if (it != session->pending_rpcs.end()) {
          rpc = it->second;
          session->pending_rpcs.erase(it);
        }
      }
      if (rpc) {
        bool ok = false;
        (void)worker_json_get_bool(payload, "ok", &ok);
        std::string data_raw;
        (void)worker_json_get_raw(payload, "data", &data_raw);
        std::string err_str;
        (void)worker_json_get_string(payload, "error", &err_str);
        std::lock_guard<std::mutex> rlk(rpc->mu);
        rpc->ok = ok;
        rpc->data_json = std::move(data_raw);
        rpc->error = std::move(err_str);
        rpc->done = true;
        rpc->cv.notify_all();
      }
    } else if (type == "event") {
      std::string ev_name;
      if (!worker_json_get_string(payload, "event", &ev_name))
        continue;
      std::string data_raw = "{}";
      (void)worker_json_get_raw(payload, "data", &data_raw);
      std::function<void(const std::string&, const std::string&)> cb;
      {
        std::lock_guard<std::mutex> lk(mu_);
        cb = cfg_.on_event;
      }
      if (cb)
        cb(ev_name, data_raw);
    }
  }
}

void WorkerDomainClient::supervisor_loop() {
  uint64_t gen = 0;
  int consecutive_failures = 0;
  std::string pending_restart_reason;

  while (!stop_requested_.load(std::memory_order_acquire)) {
    ++gen;
    if (gen == 1) {
      set_state(WorkerState::Starting, {});
    } else {
      std::string reason = std::move(pending_restart_reason);
      pending_restart_reason.clear();
      set_state(WorkerState::Restarting, reason);
    }

    auto session = std::make_shared<RunSession>();
    session->generation = gen;
    session->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    session->broken_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    const DWORD self_pid = GetCurrentProcessId();
    const std::wstring pipe_name = worker_pipe_name(self_pid, cfg_.domain, gen);
    const std::wstring worker_exe = cfg_.worker_exe_override.empty()
                                        ? resolve_worker_executable_path()
                                        : cfg_.worker_exe_override;

    std::string fail_reason;
    bool launched = false;

    if (session->stop_event == nullptr || session->broken_event == nullptr) {
      fail_reason = "event_create_failed";
    } else if (!file_exists_w(worker_exe)) {
      fail_reason = "worker_exe_not_found";
    } else if (!session->pipe.create_server(pipe_name)) {
      fail_reason = "pipe_create_failed";
    } else {
      session->job = CreateJobObjectW(nullptr, nullptr);
      if (session->job != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (cfg_.max_memory_mb > 0) {
          jeli.BasicLimitInformation.LimitFlags |=
              JOB_OBJECT_LIMIT_PROCESS_MEMORY;
          jeli.ProcessMemoryLimit =
              static_cast<SIZE_T>(cfg_.max_memory_mb) * 1024u * 1024u;
        }
        SetInformationJobObject(session->job,
                                JobObjectExtendedLimitInformation, &jeli,
                                sizeof(jeli));
      }

      std::wstring cmdline = quote_arg_w(worker_exe) + L" --domain " +
                             utf8_to_wide(cfg_.domain) + L" --parent-pid " +
                             std::to_wstring(self_pid) + L" --pipe " +
                             quote_arg_w(pipe_name) + L" --generation " +
                             std::to_wstring(gen);
      if (cfg_.expose_shared_service) {
        const std::wstring svc_pipe =
            worker_service_pipe_name(cfg_.domain, cfg_.service_namespace);
        cmdline += L" --service-pipe " + quote_arg_w(svc_pipe);
      }
      std::vector<wchar_t> cmd_mut(cmdline.begin(), cmdline.end());
      cmd_mut.push_back(L'\0');

      STARTUPINFOW si{};
      si.cb = sizeof(si);
      PROCESS_INFORMATION pi{};
      const DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
      if (CreateProcessW(worker_exe.c_str(), cmd_mut.data(), nullptr, nullptr,
                         FALSE, flags, nullptr, nullptr, &si, &pi)) {
        if (session->job != nullptr)
          AssignProcessToJobObject(session->job, pi.hProcess);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        session->process = pi.hProcess;
        session->pid = pi.dwProcessId;
        launched = true;
      } else {
        fail_reason =
            "create_process_failed_" + std::to_string(GetLastError());
      }
    }

    bool connected = false;
    if (launched) {
      connected = session->pipe.accept_client(
          static_cast<DWORD>(std::max(cfg_.connect_timeout_ms, 500)),
          session->stop_event);
      if (!connected)
        fail_reason = "connect_timeout";
    }

    bool manual_restart = false;
    if (connected && !stop_requested_.load(std::memory_order_acquire)) {
      {
        std::lock_guard<std::mutex> lk(mu_);
        active_session_ = session;
        health_.pid = session->pid;
        health_.generation = gen;
        health_.missed_heartbeats = 0;
        health_.last_error.clear();
        if (gen > 1)
          ++health_.restart_count;
      }

      session->reader_thread =
          std::thread(&WorkerDomainClient::reader_loop, this, session);
      session->writer_thread =
          std::thread(&WorkerDomainClient::writer_loop, this, session);

      consecutive_failures = 0;
      set_state(WorkerState::Running, {});

      // Heartbeat & health watchdog loop.
      const int hb_interval = std::max(cfg_.heartbeat_interval_ms, 50);
      const int hb_timeout = std::max(cfg_.heartbeat_timeout_ms, 50);
      const int max_missed = std::max(cfg_.max_missed_heartbeats, 1);

      while (!stop_requested_.load(std::memory_order_acquire)) {
        HANDLE waits[3] = {session->process, session->broken_event,
                           session->stop_event};
        const DWORD rc = WaitForMultipleObjects(
            3, waits, FALSE, static_cast<DWORD>(hb_interval));
        if (rc == WAIT_OBJECT_0) {
          DWORD ec = 0;
          GetExitCodeProcess(session->process, &ec);
          fail_reason = "process_exited_" + std::to_string(ec);
          break;
        }
        if (rc == WAIT_OBJECT_0 + 1 || rc == WAIT_OBJECT_0 + 2) {
          std::lock_guard<std::mutex> lk(mu_);
          if (manual_restart_requested_) {
            manual_restart = true;
            manual_restart_requested_ = false;
            fail_reason = "manual_restart:" + manual_restart_reason_;
          } else {
            fail_reason = "pipe_broken";
          }
          break;
        }

        // Send heartbeat ping and measure RTT + worker resource telemetry.
        const auto t0 = std::chrono::steady_clock::now();
        std::string pong_data;
        std::string ping_err;
        const bool ok = request_on_session(session, "ping", "{}", &pong_data,
                                           &ping_err, hb_timeout);
        if (stop_requested_.load(std::memory_order_acquire))
          break;

        if (ok) {
          const double rtt =
              std::chrono::duration<double, std::milli>(
                  std::chrono::steady_clock::now() - t0)
                  .count();
          uint64_t priv_b = 0;
          uint64_t ws_b = 0;
          uint64_t hcnt = 0;
          (void)worker_json_get_uint64(pong_data, "private_bytes", &priv_b);
          (void)worker_json_get_uint64(pong_data, "working_set_bytes", &ws_b);
          (void)worker_json_get_uint64(pong_data, "handles", &hcnt);
          std::lock_guard<std::mutex> lk(mu_);
          health_.missed_heartbeats = 0;
          health_.last_rtt_ms = rtt;
          health_.worker_private_bytes = priv_b;
          health_.worker_working_set_bytes = ws_b;
          health_.worker_handles = static_cast<uint32_t>(hcnt);
        } else {
          // Check if worker exited or manual restart fired during ping wait.
          if (WaitForSingleObject(session->process, 0) == WAIT_OBJECT_0) {
            DWORD ec = 0;
            GetExitCodeProcess(session->process, &ec);
            fail_reason = "process_exited_" + std::to_string(ec);
            break;
          }
          {
            std::lock_guard<std::mutex> lk(mu_);
            if (manual_restart_requested_) {
              manual_restart = true;
              manual_restart_requested_ = false;
              fail_reason = "manual_restart:" + manual_restart_reason_;
              break;
            }
          }
          uint32_t missed = 0;
          {
            std::lock_guard<std::mutex> lk(mu_);
            ++health_.missed_heartbeats;
            missed = health_.missed_heartbeats;
          }
          if (static_cast<int>(missed) >= max_missed) {
            {
              std::lock_guard<std::mutex> lk(mu_);
              ++health_.hang_kills;
            }
            fail_reason = "heartbeat_hang_timeout";
            break;
          }
        }
      }
    }

    // Teardown this session cleanly (graceful shutdown when stopping, hard kill
    // via Job Object if hung or failed).
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (active_session_ == session)
        active_session_.reset();
    }

    if (stop_requested_.load(std::memory_order_acquire) && session->process != nullptr) {
      WaitForSingleObject(session->process, 350);
    }

    if (session->stop_event != nullptr)
      SetEvent(session->stop_event);
    {
      std::lock_guard<std::mutex> slk(session->send_mu);
      session->send_closed = true;
    }
    session->send_cv.notify_all();
    session->pipe.close();
    session->cancel_all_rpcs(fail_reason.empty() ? "session_closed"
                                                 : fail_reason);

    if (session->reader_thread.joinable())
      session->reader_thread.join();
    if (session->writer_thread.joinable())
      session->writer_thread.join();

    if (session->job != nullptr) {
      TerminateJobObject(session->job, 1);
    } else if (session->process != nullptr &&
               WaitForSingleObject(session->process, 0) == WAIT_TIMEOUT) {
      TerminateProcess(session->process, 1);
    }
    if (session->process != nullptr)
      WaitForSingleObject(session->process, 1000);

    {
      std::lock_guard<std::mutex> lk(mu_);
      health_.pid = 0;
    }

    if (stop_requested_.load(std::memory_order_acquire))
      break;

    if (manual_restart) {
      pending_restart_reason = fail_reason;
      continue;
    }

    ++consecutive_failures;
    const bool tripped = record_crash_and_check_trip(steady_now_ms());
    if (tripped) {
      set_state(WorkerState::Tripped, fail_reason);
      std::unique_lock<std::mutex> lk(mu_);
      state_cv_.wait(lk, [&] {
        return stop_requested_.load(std::memory_order_acquire) ||
               breaker_reset_requested_ || manual_restart_requested_;
      });
      breaker_reset_requested_ = false;
      manual_restart_requested_ = false;
      consecutive_failures = 0;
      continue;
    }

    set_state(WorkerState::Restarting, fail_reason);
    const int shift = std::min(consecutive_failures - 1, 5);
    const int delay_ms = std::min(cfg_.restart_backoff_base_ms << shift,
                                  cfg_.restart_backoff_max_ms);
    std::unique_lock<std::mutex> lk(mu_);
    state_cv_.wait_for(lk, std::chrono::milliseconds(delay_ms), [&] {
      return stop_requested_.load(std::memory_order_acquire) ||
             manual_restart_requested_ || breaker_reset_requested_;
    });
    manual_restart_requested_ = false;
    breaker_reset_requested_ = false;
  }
}

// --- Global supervisor registry ----------------------------------------------

void worker_supervisor_register(const std::string& domain,
                                WorkerDomainClient* client) {
  auto& r = global_registry();
  std::lock_guard<std::mutex> lk(r.mu);
  r.clients[domain] = client;
}

void worker_supervisor_unregister(const std::string& domain,
                                  WorkerDomainClient* client) {
  auto& r = global_registry();
  std::lock_guard<std::mutex> lk(r.mu);
  auto it = r.clients.find(domain);
  if (it != r.clients.end() && it->second == client)
    r.clients.erase(it);
}

std::vector<WorkerHealthSnapshot> worker_supervisor_snapshot_all() {
  std::vector<WorkerDomainClient*> ptrs;
  {
    auto& r = global_registry();
    std::lock_guard<std::mutex> lk(r.mu);
    ptrs.reserve(r.clients.size());
    for (const auto& kv : r.clients)
      ptrs.push_back(kv.second);
  }
  std::vector<WorkerHealthSnapshot> out;
  out.reserve(ptrs.size());
  for (WorkerDomainClient* c : ptrs) {
    if (c != nullptr)
      out.push_back(c->health());
  }
  std::sort(out.begin(), out.end(),
            [](const WorkerHealthSnapshot& a, const WorkerHealthSnapshot& b) {
              return a.domain < b.domain;
            });
  return out;
}

std::string worker_supervisor_list_json() {
  const auto list = worker_supervisor_snapshot_all();
  std::string out = "[";
  for (size_t i = 0; i < list.size(); ++i) {
    const auto& w = list[i];
    if (i > 0)
      out.push_back(',');
    char num[192];
    std::snprintf(
        num, sizeof(num),
        "\"pid\":%lu,\"generation\":%llu,\"restart_count\":%u,"
        "\"hang_kills\":%u,\"missed_heartbeats\":%u,\"last_rtt_ms\":%.2f,"
        "\"private_bytes\":%llu,\"working_set_bytes\":%llu,\"handles\":%u",
        static_cast<unsigned long>(w.pid),
        static_cast<unsigned long long>(w.generation),
        w.restart_count, w.hang_kills, w.missed_heartbeats, w.last_rtt_ms,
        static_cast<unsigned long long>(w.worker_private_bytes),
        static_cast<unsigned long long>(w.worker_working_set_bytes),
        w.worker_handles);
    out += "{\"domain\":" + worker_json_escape(w.domain) +
           ",\"state\":" + worker_json_escape(worker_state_name(w.state)) +
           "," + num +
           ",\"last_error\":" + worker_json_escape(w.last_error) + "}";
  }
  out.push_back(']');
  return out;
}

bool worker_supervisor_restart(const std::string& domain,
                               const std::string& reason) {
  WorkerDomainClient* target = nullptr;
  {
    auto& r = global_registry();
    std::lock_guard<std::mutex> lk(r.mu);
    auto it = r.clients.find(domain);
    if (it != r.clients.end())
      target = it->second;
  }
  return target != nullptr && target->restart(reason);
}

bool worker_supervisor_reset(const std::string& domain) {
  WorkerDomainClient* target = nullptr;
  {
    auto& r = global_registry();
    std::lock_guard<std::mutex> lk(r.mu);
    auto it = r.clients.find(domain);
    if (it != r.clients.end())
      target = it->second;
  }
  return target != nullptr && target->reset_breaker();
}

bool worker_supervisor_inject_fault(const std::string& domain,
                                    const std::string& fault_op) {
  if (fault_op != "fault.crash" && fault_op != "fault.hang")
    return false;
  WorkerDomainClient* target = nullptr;
  {
    auto& r = global_registry();
    std::lock_guard<std::mutex> lk(r.mu);
    auto it = r.clients.find(domain);
    if (it != r.clients.end())
      target = it->second;
  }
  return target != nullptr && target->send_async(fault_op, "{}");
}

}  // namespace winome
