// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-GTK out-of-process worker supervisor managing winome-worker.exe domain
// instances with Win32 Job Object limits, heartbeat hang detection, automatic
// exponential-backoff respawn, and crash-loop circuit breaking.

#pragma once

#include "worker-protocol.h"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace winome {

enum class WorkerState {
  Stopped = 0,
  Starting,
  Running,
  Restarting,
  Tripped,
};

const char* worker_state_name(WorkerState s);

// Resolves winome-worker.exe adjacent to the current executable (or ../bin/
// when running unit tests from build/tests).
std::wstring resolve_worker_executable_path();

struct WorkerDomainConfig {
  std::string domain;
  std::wstring worker_exe_override;  // optional; defaults to resolve_worker_executable_path()
  uint64_t max_memory_mb = 96;
  int heartbeat_interval_ms = 2000;
  int heartbeat_timeout_ms = 1500;
  int max_missed_heartbeats = 3;
  int crash_trip_threshold = 3;
  int64_t crash_trip_window_ms = 60000;
  int restart_backoff_base_ms = 200;
  int restart_backoff_max_ms = 4000;
  int connect_timeout_ms = 8000;
  // When > 0, automatically exit Tripped state after this cooldown and attempt
  // recovery instead of remaining permanently tripped until manual reset.
  int trip_cooldown_ms = 0;

  // When true, the supervised worker also exposes a multi-client per-user
  // shared service pipe (\\.\pipe\WINOME_Service_<domain>, or namespaced via
  // @service_namespace) so independent processes can reuse this domain without
  // duplicating Win32/COM/WinRT monitors.
  bool expose_shared_service = false;
  std::string service_namespace;

  // Invoked on the worker reader thread when the worker pushes an async event.
  std::function<void(const std::string& event_name,
                     const std::string& payload_json)>
      on_event;

  // Invoked on supervisor transitions (Active/Restarting/Tripped/Stopped).
  std::function<void(WorkerState state, const std::string& detail)>
      on_state_changed;
};

struct WorkerHealthSnapshot {
  std::string domain;
  WorkerState state = WorkerState::Stopped;
  DWORD pid = 0;
  uint64_t generation = 0;
  uint32_t restart_count = 0;
  uint32_t hang_kills = 0;
  uint32_t missed_heartbeats = 0;
  double last_rtt_ms = 0.0;
  uint64_t worker_private_bytes = 0;
  uint64_t worker_working_set_bytes = 0;
  uint32_t worker_handles = 0;
  std::string last_error;
};

class WorkerDomainClient {
 public:
  WorkerDomainClient() = default;
  ~WorkerDomainClient();

  WorkerDomainClient(const WorkerDomainClient&) = delete;
  WorkerDomainClient& operator=(const WorkerDomainClient&) = delete;

  // Starts the supervisor thread asynchronously (non-blocking).
  bool start(const WorkerDomainConfig& cfg);

  // Stops the worker gracefully (with Job Object hard cleanup) and joins all threads.
  void stop();

  // Waits until state == Running or timeout expires.
  bool wait_until_running(int timeout_ms = 4000) const;

  // Fire-and-forget non-blocking command enqueue (safe on GTK main thread).
  bool send_async(const std::string& op,
                  const std::string& params_json = "{}");

  // Synchronous request/response with bounded timeout (intended for background
  // threads, IPC handlers, or tests — never call on the GTK main thread).
  bool request_sync(const std::string& op,
                    const std::string& params_json,
                    std::string* out_data_json,
                    std::string* out_err = nullptr,
                    int timeout_ms = 1500);

  // Requests an immediate clean restart without tripping the crash breaker.
  bool restart(const std::string& reason = "manual");

  // Resets a Tripped circuit breaker and resumes spawning the worker.
  bool reset_breaker();

  WorkerHealthSnapshot health() const;
  std::string domain() const;

 private:
  struct PendingRpc {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    std::string data_json;
    std::string error;
  };

  struct RunSession {
    uint64_t generation = 0;
    WorkerPipeChannel pipe;
    HANDLE job = nullptr;
    HANDLE process = nullptr;
    HANDLE stop_event = nullptr;
    HANDLE broken_event = nullptr;
    DWORD pid = 0;

    std::mutex send_mu;
    std::condition_variable send_cv;
    std::deque<std::string> send_queue;
    bool send_closed = false;

    std::mutex rpc_mu;
    std::unordered_map<uint64_t, std::shared_ptr<PendingRpc>> pending_rpcs;

    std::thread reader_thread;
    std::thread writer_thread;

    static constexpr size_t kMaxSendQueue = 256;

    ~RunSession();
    bool enqueue_frame(std::string frame);
    void cancel_all_rpcs(const std::string& reason);
  };

  void supervisor_loop();
  void reader_loop(std::shared_ptr<RunSession> session);
  void writer_loop(std::shared_ptr<RunSession> session);
  bool request_on_session(const std::shared_ptr<RunSession>& session,
                          const std::string& op,
                          const std::string& params_json,
                          std::string* out_data_json,
                          std::string* out_err,
                          int timeout_ms);
  void set_state(WorkerState st, const std::string& detail);
  bool record_crash_and_check_trip(int64_t now_ms);

  WorkerDomainConfig cfg_;
  std::atomic<bool> stop_requested_{false};
  std::atomic<bool> registered_{false};
  std::atomic<uint64_t> next_req_id_{1};

  mutable std::mutex mu_;
  mutable std::condition_variable state_cv_;
  WorkerHealthSnapshot health_;
  std::shared_ptr<RunSession> active_session_;
  bool manual_restart_requested_ = false;
  bool breaker_reset_requested_ = false;
  std::string manual_restart_reason_;
  std::vector<int64_t> crash_timestamps_ms_;

  std::thread supervisor_thread_;
};

// --- Global supervisor registry for diagnostics / IPC / shutdown -------------

void worker_supervisor_register(const std::string& domain,
                                WorkerDomainClient* client);
void worker_supervisor_unregister(const std::string& domain,
                                  WorkerDomainClient* client);
std::vector<WorkerHealthSnapshot> worker_supervisor_snapshot_all();
std::string worker_supervisor_list_json();
bool worker_supervisor_restart(const std::string& domain,
                               const std::string& reason = "ipc");
bool worker_supervisor_reset(const std::string& domain);
bool worker_supervisor_inject_fault(const std::string& domain,
                                    const std::string& fault_op);

}  // namespace winome
