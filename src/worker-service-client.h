// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-GTK reusable cross-process client SDK for WINOME's out-of-process
// backend domains (system, explorer, media, echo). Intended to be linked by
// winome-ctl and future independent Stage 3/4 executables (winome-files,
// winome-settings) so they share one running backend domain instead of
// duplicating Win32/COM/WinRT monitors.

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

// Resolves winome-worker.exe adjacent to the current executable (or ../bin/
// when running unit tests from build/tests). Pure Win32, zero GTK/GLib dependencies.
std::wstring resolve_service_worker_executable_path();

struct WorkerServiceConnectOptions {
  std::string domain;                    // "system", "explorer", "media", "echo"
  std::string service_namespace;         // optional; non-empty isolates tests
  std::wstring service_pipe_override;    // optional explicit pipe path
  std::wstring worker_exe_override;      // optional explicit winome-worker.exe
  bool auto_spawn_standalone = false;    // launch `winome-worker --serve` if absent
  int standalone_idle_exit_sec = 60;     // auto-exit idle standalone daemon (0 = stay)
  int connect_timeout_ms = 2500;

  // Invoked on the client reader thread whenever a subscribed domain event arrives.
  std::function<void(const std::string& event_name,
                     const std::string& data_json)>
      on_event;
};

struct WorkerServiceInfo {
  std::string domain;
  std::string mode;          // "supervised" or "standalone"
  std::string version;
  std::string service_pipe;
  uint64_t pid = 0;
  uint64_t parent_pid = 0;
  uint64_t generation = 0;
  uint64_t clients = 0;
};

class WorkerServiceClient {
 public:
  WorkerServiceClient() = default;
  ~WorkerServiceClient();

  WorkerServiceClient(const WorkerServiceClient&) = delete;
  WorkerServiceClient& operator=(const WorkerServiceClient&) = delete;

  // Connects to a running shared domain service pipe (or spawns a standalone
  // `winome-worker.exe --serve` instance if @opts.auto_spawn_standalone is true).
  bool connect(const WorkerServiceConnectOptions& opts,
               std::string* out_err = nullptr);

  // Gracefully disconnects and joins reader/writer threads.
  void disconnect();

  bool is_connected() const;

  // Synchronous RPC with bounded timeout.
  bool request_sync(const std::string& op,
                    const std::string& params_json,
                    std::string* out_data_json,
                    std::string* out_err = nullptr,
                    int timeout_ms = 3000);

  // Fire-and-forget async command enqueue.
  bool send_async(const std::string& op,
                  const std::string& params_json = "{}");

  // Subscribe to async domain events (pass {"*"} for all events of the domain).
  bool subscribe(const std::vector<std::string>& events,
                 std::string* out_err = nullptr,
                 int timeout_ms = 2000);

  bool unsubscribe(std::string* out_err = nullptr, int timeout_ms = 2000);

  // Queries `service.info` metadata from the connected domain worker.
  bool query_info(WorkerServiceInfo* out_info,
                  std::string* out_err = nullptr,
                  int timeout_ms = 2000);

 private:
  struct PendingRpc {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    std::string data_json;
    std::string error;
  };

  bool enqueue_frame(std::string frame);
  void cancel_all_rpcs(const std::string& reason);
  void reader_loop();
  void writer_loop();

  mutable std::mutex state_mu_;
  bool connected_ = false;
  std::atomic<bool> stopping_{false};
  std::atomic<uint64_t> next_rpc_id_{1};

  WorkerPipeChannel pipe_;
  HANDLE stop_event_ = nullptr;
  std::function<void(const std::string&, const std::string&)> on_event_;

  std::mutex send_mu_;
  std::condition_variable send_cv_;
  std::deque<std::string> send_queue_;
  bool send_closed_ = false;
  static constexpr size_t kMaxSendQueue = 256;

  std::mutex rpc_mu_;
  std::unordered_map<uint64_t, std::shared_ptr<PendingRpc>> pending_rpcs_;

  std::thread reader_thread_;
  std::thread writer_thread_;
};

}  // namespace winome
