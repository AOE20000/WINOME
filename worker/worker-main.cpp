// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-GTK out-of-process worker executable (winome-worker.exe).
// Hosts isolated Windows content/system backend domains (echo, system,
// explorer, media) in two modes:
//   1. Host-supervised mode (--domain <d> --pipe <host_pipe> [--parent-pid <pid>]
//      [--service-pipe <shared_pipe>]): keeps WINOME's private supervised host
//      control channel and optionally exposes a multi-client per-user shared
//      service pipe for cross-process reuse (winome-ctl, Stage 3/4 processes).
//   2. Standalone shared service mode (--serve --domain <d> [--service-pipe <p>]
//      [--idle-exit-sec <N>]): runs independently of winome.exe as a reusable
//      per-user backend service with multi-client RPC + event pub/sub.

#include "domain-explorer.h"
#include "domain-handler.h"
#include "domain-media.h"
#include "domain-system.h"
#include "worker-protocol.h"
#include "worker-shims.h"
#include "worker-shm.h"
#include "winome-version.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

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

std::string wide_to_utf8(const std::wstring& w) {
  if (w.empty())
    return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                              nullptr, 0, nullptr, nullptr);
  if (n <= 0)
    return {};
  std::string out(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                      &out[0], n, nullptr, nullptr);
  return out;
}

int64_t steady_now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::wstring mutex_name_for_pipe(const std::wstring& pipe_name) {
  std::wstring out = L"Local\\WINOME_SrvLock_";
  for (wchar_t ch : pipe_name) {
    if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
        (ch >= L'0' && ch <= L'9') || ch == L'_' || ch == L'-') {
      out.push_back(ch);
    } else {
      out.push_back(L'_');
    }
  }
  return out;
}

std::string build_ping_data_json() {
  HANDLE proc = GetCurrentProcess();
  PROCESS_MEMORY_COUNTERS_EX pmc{};
  pmc.cb = sizeof(pmc);
  uint64_t priv_b = 0;
  uint64_t ws_b = 0;
  if (GetProcessMemoryInfo(proc, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                           sizeof(pmc))) {
    priv_b = pmc.PrivateUsage;
    ws_b = pmc.WorkingSetSize;
  }
  DWORD hcnt = 0;
  GetProcessHandleCount(proc, &hcnt);

  char buf[256];
  std::snprintf(
      buf, sizeof(buf),
      "{\"pid\":%lu,\"private_bytes\":%llu,\"working_set_bytes\":%llu,\"handles\":%lu}",
      static_cast<unsigned long>(GetCurrentProcessId()),
      static_cast<unsigned long long>(priv_b),
      static_cast<unsigned long long>(ws_b),
      static_cast<unsigned long>(hcnt));
  return buf;
}

class EchoDomainHandler final : public winome::IWorkerDomainHandler {
 public:
  EchoDomainHandler(DWORD parent_pid, uint64_t generation)
      : parent_pid_(parent_pid != 0 ? parent_pid : GetCurrentProcessId()),
        generation_(generation) {}

  bool handle_op(const std::string& op,
                 const std::string& params_json,
                 winome::WorkerPipeChannel* pipe,
                 std::string* out_data_json,
                 std::string* out_err) override {
    if (op == "echo") {
      int64_t sleep_ms = 0;
      if (winome::worker_json_get_int64(params_json, "sleep_ms", &sleep_ms) &&
          sleep_ms > 0) {
        Sleep(static_cast<DWORD>(std::min<int64_t>(sleep_ms, 10000)));
      }
      std::string msg;
      (void)winome::worker_json_get_string(params_json, "msg", &msg);
      *out_data_json =
          "{\"echo\":" + winome::worker_json_escape(msg) +
          ",\"pid\":" + std::to_string(GetCurrentProcessId()) +
          ",\"generation\":" + std::to_string(generation_) + "}";
      return true;
    }
    if (op == "emit_event") {
      std::string ev = "test.event";
      std::string val;
      (void)winome::worker_json_get_string(params_json, "event", &ev);
      (void)winome::worker_json_get_string(params_json, "value", &val);
      const std::string frame =
          "{\"type\":\"event\",\"event\":" + winome::worker_json_escape(ev) +
          ",\"data\":{\"value\":" + winome::worker_json_escape(val) + "}}";
      if (pipe != nullptr)
        pipe->write_frame(frame, 1000);
      *out_data_json = "{\"emitted\":true}";
      return true;
    }
    if (op == "shm_write") {
      int64_t w = 2, h = 2, fill = 0x5A;
      (void)winome::worker_json_get_int64(params_json, "width", &w);
      (void)winome::worker_json_get_int64(params_json, "height", &h);
      (void)winome::worker_json_get_int64(params_json, "fill", &fill);
      if (w <= 0 || h <= 0 || w > 1024 || h > 1024) {
        *out_err = "invalid_dimensions";
        return false;
      }
      const uint32_t stride = static_cast<uint32_t>(w) * 4u;
      const uint32_t bytes = stride * static_cast<uint32_t>(h);
      if (!shm_.is_open() || shm_.slot_capacity() < bytes) {
        const std::wstring name =
            winome::worker_shm_name(parent_pid_, "echo", "frame", generation_);
        if (!shm_.create(name, std::max<uint32_t>(bytes, 4096u))) {
          *out_err = "shm_create_failed";
          return false;
        }
        shm_name_utf8_ = wide_to_utf8(name);
      }
      std::vector<uint8_t> pixels(bytes, static_cast<uint8_t>(fill & 0xFF));
      uint64_t seq = 0;
      if (!shm_.write(static_cast<uint32_t>(w), static_cast<uint32_t>(h),
                      stride, winome::WorkerPixelFormat::Rgba8, pixels.data(),
                      bytes, 0, &seq)) {
        *out_err = "shm_write_failed";
        return false;
      }
      *out_data_json =
          "{\"shm_name\":" + winome::worker_json_escape(shm_name_utf8_) +
          ",\"seq\":" + std::to_string(seq) +
          ",\"bytes\":" + std::to_string(bytes) + "}";
      return true;
    }
    if (op == "fault.crash") {
      TerminateProcess(GetCurrentProcess(), 0xC0000005u);
      return false;
    }
    if (op == "fault.hang") {
      while (true)
        Sleep(1000);
    }
    *out_err = "unknown_op:" + op;
    return false;
  }

 private:
  DWORD parent_pid_ = 0;
  uint64_t generation_ = 0;
  winome::WorkerShmDoubleBuffer shm_;
  std::string shm_name_utf8_;
};

std::unique_ptr<winome::IWorkerDomainHandler> create_domain_handler(
    const std::string& domain,
    DWORD parent_pid,
    uint64_t generation) {
  const DWORD effective_owner = (parent_pid != 0) ? parent_pid : GetCurrentProcessId();
  if (domain == "echo")
    return std::make_unique<EchoDomainHandler>(effective_owner, generation);
  if (domain == "system")
    return winome::create_system_domain_handler();
  if (domain == "explorer")
    return winome::create_explorer_domain_handler(effective_owner, generation);
  if (domain == "media")
    return winome::create_media_domain_handler(effective_owner, generation);
  return nullptr;
}

// Multi-client shared service hub enabling independent processes (winome-ctl,
// future Stage 3/4 apps) to share one running domain backend without duplicating
// Win32/COM/WinRT monitors.
class WorkerServiceHub {
 public:
  struct ClientSession {
    static constexpr size_t kMaxSendQueue = 128;

    std::unique_ptr<winome::WorkerPipeChannel> pipe;
    std::mutex sub_mu;
    bool subscribe_all = false;
    std::vector<std::string> subscribed_events;

    std::mutex send_mu;
    std::condition_variable send_cv;
    std::deque<std::string> send_queue;
    bool send_closed = false;

    std::atomic<bool> done{false};
    std::thread reader_thread;
    std::thread writer_thread;

    bool enqueue(std::string frame) {
      {
        std::lock_guard<std::mutex> lk(send_mu);
        if (send_closed || send_queue.size() >= kMaxSendQueue)
          return false;
        send_queue.push_back(std::move(frame));
      }
      send_cv.notify_one();
      return true;
    }

    void close_send() {
      {
        std::lock_guard<std::mutex> lk(send_mu);
        send_closed = true;
      }
      send_cv.notify_all();
    }

    bool matches_event(const std::string& event_name) {
      std::lock_guard<std::mutex> lk(sub_mu);
      if (subscribe_all)
        return true;
      for (const auto& ev : subscribed_events) {
        if (ev == event_name)
          return true;
      }
      return false;
    }
  };

  WorkerServiceHub(std::string domain,
                   std::string mode,
                   DWORD parent_pid,
                   uint64_t generation,
                   std::wstring service_pipe_w,
                   winome::IWorkerDomainHandler* handler,
                   winome::WorkerPipeChannel* primary_pipe,
                   HANDLE stop_event,
                   std::atomic<bool>* exiting,
                   bool allow_client_shutdown,
                   int idle_exit_sec)
      : domain_(std::move(domain)),
        mode_(std::move(mode)),
        parent_pid_(parent_pid),
        generation_(generation),
        service_pipe_w_(std::move(service_pipe_w)),
        service_pipe_utf8_(wide_to_utf8(service_pipe_w_)),
        handler_(handler),
        primary_pipe_(primary_pipe),
        stop_event_(stop_event),
        exiting_(exiting),
        allow_client_shutdown_(allow_client_shutdown),
        idle_exit_sec_(idle_exit_sec),
        last_activity_ms_(steady_now_ms()) {}

  ~WorkerServiceHub() { stop(); }

  std::string build_service_info_json() {
    size_t active_clients = 0;
    {
      std::lock_guard<std::mutex> lk(clients_mu_);
      for (const auto& s : clients_) {
        if (s && !s->done.load(std::memory_order_acquire))
          ++active_clients;
      }
    }
    char num[192];
    std::snprintf(
        num, sizeof(num),
        "\"pid\":%lu,\"parent_pid\":%lu,\"generation\":%llu,\"clients\":%zu",
        static_cast<unsigned long>(GetCurrentProcessId()),
        static_cast<unsigned long>(parent_pid_),
        static_cast<unsigned long long>(generation_),
        active_clients);
    return std::string("{\"domain\":") + winome::worker_json_escape(domain_) +
           ",\"mode\":" + winome::worker_json_escape(mode_) +
           ",\"version\":" + winome::worker_json_escape(WINOME_VERSION) +
           ",\"service_pipe\":" + winome::worker_json_escape(service_pipe_utf8_) +
           "," + num + "}";
  }

  // Serialized request dispatch shared by both the primary host pipe and all
  // concurrent shared-service clients. Returns false if shutdown was triggered.
  bool handle_request(const std::string& payload,
                      bool is_shared_client,
                      const std::function<bool(const std::string&)>& send_reply,
                      ClientSession* session = nullptr) {
    std::string type;
    if (!winome::worker_json_get_string(payload, "type", &type) ||
        type != "req") {
      return true;
    }

    uint64_t id = 0;
    (void)winome::worker_json_get_uint64(payload, "id", &id);
    std::string op;
    if (!winome::worker_json_get_string(payload, "op", &op))
      return true;
    bool is_async = false;
    (void)winome::worker_json_get_bool(payload, "async", &is_async);
    std::string params_raw = "{}";
    (void)winome::worker_json_get_raw(payload, "params", &params_raw);

    last_activity_ms_.store(steady_now_ms(), std::memory_order_release);

    auto reply_ok = [&](const std::string& data_json) -> bool {
      if (is_async)
        return true;
      return send_reply("{\"type\":\"resp\",\"id\":" + std::to_string(id) +
                        ",\"ok\":true,\"data\":" +
                        (data_json.empty() ? "{}" : data_json) + "}");
    };
    auto reply_err = [&](const std::string& err) -> bool {
      if (is_async)
        return true;
      return send_reply("{\"type\":\"resp\",\"id\":" + std::to_string(id) +
                        ",\"ok\":false,\"error\":" +
                        winome::worker_json_escape(err) + "}");
    };

    if (op == "shutdown") {
      if (is_shared_client && !allow_client_shutdown_)
        return reply_err("forbidden_for_shared_client");
      if (!is_async && id != 0) {
        const std::string ack = "{\"type\":\"resp\",\"id\":" +
                                std::to_string(id) +
                                ",\"ok\":true,\"data\":{\"shutdown\":true}}";
        if (session != nullptr && session->pipe) {
          // Flush shutdown ack synchronously and allow the client's reader to
          // drain the pipe buffer before DisconnectNamedPipe discards unread bytes.
          (void)session->pipe->write_frame(ack, 500, nullptr);
          Sleep(20);
        } else {
          (void)send_reply(ack);
        }
      }
      exiting_->store(true, std::memory_order_release);
      SetEvent(stop_event_);
      return false;
    }

    if (is_shared_client && (op == "fault.crash" || op == "fault.hang"))
      return reply_err("forbidden_for_shared_client");

    if (op == "fault.hang") {
      // Deliberately simulate an unresponsive worker for heartbeat watchdog tests.
      fault_hung_.store(true, std::memory_order_release);
      return true;
    }

    if (op == "ping") {
      if (fault_hung_.load(std::memory_order_acquire))
        return true;
      const int64_t since = op_in_flight_since_ms_.load(std::memory_order_acquire);
      if (since > 0 && (steady_now_ms() - since) >= kMaxOpStallBeforeHangMs)
        return true;
      return reply_ok(build_ping_data_json());
    }

    if (op == "service.info")
      return reply_ok(build_service_info_json());

    if (op == "service.subscribe") {
      if (session == nullptr)
        return reply_ok("{\"subscribed\":true,\"primary\":true}");
      std::string arr_raw;
      bool sub_all = false;
      std::vector<std::string> evs;
      if (winome::worker_json_get_raw(params_raw, "events", &arr_raw)) {
        std::vector<std::string> items;
        if (winome::worker_json_split_array(arr_raw, &items)) {
          for (const auto& raw_item : items) {
            std::string ev_name;
            if (winome::worker_json_get_string("{\"v\":" + raw_item + "}", "v",
                                               &ev_name) &&
                !ev_name.empty()) {
              if (ev_name == "*")
                sub_all = true;
              else
                evs.push_back(std::move(ev_name));
            }
          }
        }
      } else {
        sub_all = true;
      }
      {
        std::lock_guard<std::mutex> lk(session->sub_mu);
        session->subscribe_all = sub_all;
        session->subscribed_events = std::move(evs);
      }
      return reply_ok("{\"subscribed\":true,\"all\":" +
                      std::string(sub_all ? "true" : "false") + "}");
    }

    if (op == "service.unsubscribe") {
      if (session != nullptr) {
        std::lock_guard<std::mutex> lk(session->sub_mu);
        session->subscribe_all = false;
        session->subscribed_events.clear();
      }
      return reply_ok("{\"subscribed\":false}");
    }

    std::string data_json = "{}";
    std::string err;
    bool ok = false;
    {
      std::lock_guard<std::mutex> lk(op_mu_);
      op_in_flight_since_ms_.store(steady_now_ms(), std::memory_order_release);
      ok = handler_->handle_op(op, params_raw, primary_pipe_, &data_json, &err);
      op_in_flight_since_ms_.store(0, std::memory_order_release);
    }
    return ok ? reply_ok(data_json) : reply_err(err);
  }

  // Classify control-plane ops that must never be head-of-line blocked by slow
  // domain RPCs (Bluetooth inquiry, Wi-Fi scans, WinRT queries) on the primary
  // pipe reader thread.
  static bool is_control_op(const std::string& payload) {
    std::string type;
    if (!winome::worker_json_get_string(payload, "type", &type) ||
        type != "req") {
      return true;
    }
    std::string op;
    if (!winome::worker_json_get_string(payload, "op", &op))
      return true;
    return op == "ping" || op == "shutdown" || op == "service.info" ||
           op == "service.subscribe" || op == "service.unsubscribe" ||
           op == "fault.hang";
  }

  void broadcast_event(const std::string& frame) {
    std::string ev_name;
    if (!winome::worker_json_get_string(frame, "event", &ev_name) ||
        ev_name.empty()) {
      return;
    }
    std::vector<std::shared_ptr<ClientSession>> targets;
    {
      std::lock_guard<std::mutex> lk(clients_mu_);
      targets.reserve(clients_.size());
      for (const auto& s : clients_) {
        if (s && !s->done.load(std::memory_order_acquire))
          targets.push_back(s);
      }
    }
    for (const auto& s : targets) {
      if (s->matches_event(ev_name))
        (void)s->enqueue(frame);
    }
  }

  void start_accept_loop() {
    if (service_pipe_w_.empty())
      return;
    accept_thread_ = std::thread(&WorkerServiceHub::accept_loop, this);
  }

  void stop() {
    if (stopped_.exchange(true, std::memory_order_acq_rel))
      return;
    if (accept_thread_.joinable())
      accept_thread_.join();

    std::vector<std::shared_ptr<ClientSession>> copy;
    {
      std::lock_guard<std::mutex> lk(clients_mu_);
      copy.swap(clients_);
    }
    for (auto& s : copy) {
      if (!s)
        continue;
      s->close_send();
      if (s->pipe)
        s->pipe->close();
      if (s->reader_thread.joinable())
        s->reader_thread.join();
      if (s->writer_thread.joinable())
        s->writer_thread.join();
    }
  }

 private:
  void reap_finished_clients() {
    std::vector<std::shared_ptr<ClientSession>> dead;
    {
      std::lock_guard<std::mutex> lk(clients_mu_);
      for (auto it = clients_.begin(); it != clients_.end();) {
        if (!(*it) || (*it)->done.load(std::memory_order_acquire)) {
          dead.push_back(std::move(*it));
          it = clients_.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (auto& s : dead) {
      if (!s)
        continue;
      s->close_send();
      if (s->pipe)
        s->pipe->close();
      if (s->reader_thread.joinable())
        s->reader_thread.join();
      if (s->writer_thread.joinable())
        s->writer_thread.join();
    }
  }

  size_t active_client_count() {
    std::lock_guard<std::mutex> lk(clients_mu_);
    size_t n = 0;
    for (const auto& s : clients_) {
      if (s && !s->done.load(std::memory_order_acquire))
        ++n;
    }
    return n;
  }

  void accept_loop() {
    while (!exiting_->load(std::memory_order_acquire)) {
      reap_finished_clients();

      if (idle_exit_sec_ > 0 && active_client_count() == 0) {
        const int64_t idle_ms =
            steady_now_ms() - last_activity_ms_.load(std::memory_order_acquire);
        if (idle_ms >= static_cast<int64_t>(idle_exit_sec_) * 1000LL) {
          exiting_->store(true, std::memory_order_release);
          SetEvent(stop_event_);
          break;
        }
      }

      auto pipe = std::make_unique<winome::WorkerPipeChannel>();
      if (!pipe->create_server_multi(service_pipe_w_)) {
        if (WaitForSingleObject(stop_event_, 200) == WAIT_OBJECT_0)
          break;
        continue;
      }

      if (!pipe->accept_client(500, stop_event_)) {
        pipe->close();
        continue;
      }

      if (exiting_->load(std::memory_order_acquire)) {
        pipe->close();
        break;
      }

      auto session = std::make_shared<ClientSession>();
      session->pipe = std::move(pipe);
      last_activity_ms_.store(steady_now_ms(), std::memory_order_release);

      {
        std::lock_guard<std::mutex> lk(clients_mu_);
        clients_.push_back(session);
      }

      session->writer_thread = std::thread([this, session]() {
        while (true) {
          std::string frame;
          {
            std::unique_lock<std::mutex> lk(session->send_mu);
            session->send_cv.wait(lk, [&]() {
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
          if (!session->pipe->write_frame(frame, 2000, stop_event_)) {
            session->close_send();
            session->pipe->close();
            break;
          }
        }
      });

      session->reader_thread = std::thread([this, session]() {
        while (!exiting_->load(std::memory_order_acquire)) {
          std::string payload;
          bool timed_out = false;
          if (!session->pipe->read_frame(&payload, 500, stop_event_,
                                         &timed_out)) {
            if (timed_out)
              continue;
            break;
          }
          const bool keep_running = handle_request(
              payload, /*is_shared_client=*/true,
              [&session](const std::string& resp) {
                return session->enqueue(resp);
              },
              session.get());
          if (!keep_running)
            break;
        }
        session->close_send();
        session->pipe->close();
        last_activity_ms_.store(steady_now_ms(), std::memory_order_release);
        session->done.store(true, std::memory_order_release);
      });
    }
  }

  std::string domain_;
  std::string mode_;
  DWORD parent_pid_ = 0;
  uint64_t generation_ = 1;
  std::wstring service_pipe_w_;
  std::string service_pipe_utf8_;
  winome::IWorkerDomainHandler* handler_ = nullptr;
  winome::WorkerPipeChannel* primary_pipe_ = nullptr;
  HANDLE stop_event_ = nullptr;
  std::atomic<bool>* exiting_ = nullptr;
  bool allow_client_shutdown_ = false;
  int idle_exit_sec_ = 0;
  std::atomic<int64_t> last_activity_ms_{0};
  static constexpr int64_t kMaxOpStallBeforeHangMs = 45000;
  std::atomic<bool> fault_hung_{false};
  std::atomic<int64_t> op_in_flight_since_ms_{0};
  std::atomic<bool> stopped_{false};
  std::mutex op_mu_;
  std::mutex clients_mu_;
  std::vector<std::shared_ptr<ClientSession>> clients_;
  std::thread accept_thread_;
};

}  // namespace

int main(int argc, char** argv) {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX |
               SEM_NOOPENFILEERRORBOX);

  std::string domain;
  std::string pipe_utf8;
  std::string service_pipe_utf8;
  bool serve_mode = false;
  int idle_exit_sec = 0;
  DWORD parent_pid = 0;
  uint64_t generation = 1;

  for (int i = 1; i < argc; ++i) {
    const std::string arg(argv[i]);
    if (arg == "--version" || arg == "-V") {
      if (GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_UNKNOWN &&
          AttachConsole(ATTACH_PARENT_PROCESS)) {
        std::freopen("CONOUT$", "w", stdout);
      }
      std::printf("%s\n", WINOME_VERSION);
      std::fflush(stdout);
      return 0;
    }
    if (arg == "--serve") {
      serve_mode = true;
    } else if (arg == "--domain" && i + 1 < argc) {
      domain = argv[++i];
    } else if (arg == "--pipe" && i + 1 < argc) {
      pipe_utf8 = argv[++i];
    } else if (arg == "--service-pipe" && i + 1 < argc) {
      service_pipe_utf8 = argv[++i];
    } else if (arg == "--idle-exit-sec" && i + 1 < argc) {
      idle_exit_sec = std::max(0, std::atoi(argv[++i]));
    } else if (arg == "--parent-pid" && i + 1 < argc) {
      parent_pid = static_cast<DWORD>(std::strtoul(argv[++i], nullptr, 10));
    } else if (arg == "--generation" && i + 1 < argc) {
      generation = std::strtoull(argv[++i], nullptr, 10);
    }
  }

  if (domain.empty())
    return 2;
  if (!serve_mode && pipe_utf8.empty())
    return 2;

  std::wstring service_pipe_w;
  if (!service_pipe_utf8.empty()) {
    service_pipe_w = utf8_to_wide(service_pipe_utf8);
  } else if (serve_mode) {
    service_pipe_w = winome::worker_service_pipe_name(domain);
  }

  // In standalone --serve mode, enforce single-owner per service pipe so
  // concurrent auto-spawns cleanly converge onto the existing service process.
  HANDLE service_mutex = nullptr;
  if (serve_mode && !service_pipe_w.empty()) {
    const std::wstring mtx_name = mutex_name_for_pipe(service_pipe_w);
    service_mutex = CreateMutexW(nullptr, TRUE, mtx_name.c_str());
    if (service_mutex != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
      CloseHandle(service_mutex);
      return 0;
    }
  }

  auto handler = create_domain_handler(domain, parent_pid, generation);
  if (!handler) {
    if (service_mutex != nullptr)
      CloseHandle(service_mutex);
    return 3;
  }

  HANDLE stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (stop_event == nullptr) {
    if (service_mutex != nullptr)
      CloseHandle(service_mutex);
    return 4;
  }

  std::atomic<bool> exiting{false};
  std::thread parent_watcher;
  if (!serve_mode && parent_pid != 0) {
    HANDLE parent_proc = OpenProcess(SYNCHRONIZE, FALSE, parent_pid);
    if (parent_proc != nullptr) {
      parent_watcher = std::thread([parent_proc, stop_event, &exiting]() {
        HANDLE waits[2] = {parent_proc, stop_event};
        const DWORD rc = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        CloseHandle(parent_proc);
        if (rc == WAIT_OBJECT_0 && !exiting.load(std::memory_order_acquire)) {
          SetEvent(stop_event);
          TerminateProcess(GetCurrentProcess(), 0);
        }
      });
    }
  }

  winome::WorkerPipeChannel pipe;
  if (!serve_mode) {
    if (!pipe.connect_client(utf8_to_wide(pipe_utf8), 5000, stop_event)) {
      exiting.store(true, std::memory_order_release);
      SetEvent(stop_event);
      if (parent_watcher.joinable())
        parent_watcher.join();
      CloseHandle(stop_event);
      if (service_mutex != nullptr)
        CloseHandle(service_mutex);
      return 5;
    }
  }

  WorkerServiceHub hub(domain, serve_mode ? "standalone" : "supervised",
                       parent_pid, generation, service_pipe_w, handler.get(),
                       &pipe, stop_event, &exiting,
                       /*allow_client_shutdown=*/serve_mode,
                       serve_mode ? idle_exit_sec : 0);

  if (!service_pipe_w.empty()) {
    pipe.set_event_broadcast_cb(
        [&hub](const std::string& frame) { hub.broadcast_event(frame); },
        /*virtual_sink=*/serve_mode);
  }

  winome::worker_deferred_start();
  winome::worker_perf_set_pipe(&pipe);
  handler->start(&pipe);
  hub.start_accept_loop();

  if (serve_mode) {
    while (!exiting.load(std::memory_order_acquire)) {
      if (WaitForSingleObject(stop_event, 500) == WAIT_OBJECT_0)
        break;
    }
  } else {
    // Decouple domain RPC execution from the primary pipe reader loop so slow
    // blocking operations (e.g. Bluetooth inquiry/connect, Wi-Fi scan) never
    // head-of-line block heartbeat "ping" frames and trigger false
    // heartbeat_hang_timeout kills. Control ops run inline on the reader loop;
    // genuine deadlocks (>45s) still stall ping and trigger recovery.
    std::mutex primary_q_mu;
    std::condition_variable primary_q_cv;
    std::deque<std::string> primary_q;
    bool primary_q_closed = false;

    std::thread primary_op_thread([&]() {
      while (true) {
        std::string req_payload;
        {
          std::unique_lock<std::mutex> lk(primary_q_mu);
          primary_q_cv.wait(lk, [&]() {
            return primary_q_closed || !primary_q.empty() ||
                   exiting.load(std::memory_order_acquire);
          });
          if (primary_q.empty()) {
            if (primary_q_closed || exiting.load(std::memory_order_acquire))
              break;
            continue;
          }
          req_payload = std::move(primary_q.front());
          primary_q.pop_front();
        }
        if (exiting.load(std::memory_order_acquire))
          break;
        const bool keep_running = hub.handle_request(
            req_payload, /*is_shared_client=*/false,
            [&pipe, stop_event](const std::string& resp) {
              return pipe.write_frame(resp, 2000, stop_event);
            });
        if (!keep_running)
          break;
      }
    });

    while (!exiting.load(std::memory_order_acquire)) {
      std::string payload;
      bool timed_out = false;
      if (!pipe.read_frame(&payload, 500, stop_event, &timed_out)) {
        if (timed_out)
          continue;
        break;
      }
      if (WorkerServiceHub::is_control_op(payload)) {
        const bool keep_running = hub.handle_request(
            payload, /*is_shared_client=*/false,
            [&pipe, stop_event](const std::string& resp) {
              return pipe.write_frame(resp, 2000, stop_event);
            });
        if (!keep_running)
          break;
      } else {
        {
          std::lock_guard<std::mutex> lk(primary_q_mu);
          primary_q.push_back(std::move(payload));
        }
        primary_q_cv.notify_one();
      }
    }

    exiting.store(true, std::memory_order_release);
    SetEvent(stop_event);
    {
      std::lock_guard<std::mutex> lk(primary_q_mu);
      primary_q_closed = true;
    }
    primary_q_cv.notify_all();
    if (primary_op_thread.joinable())
      primary_op_thread.join();
  }

  exiting.store(true, std::memory_order_release);
  SetEvent(stop_event);
  hub.stop();
  handler->stop();
  winome::worker_perf_set_pipe(nullptr);
  winome::worker_deferred_stop();
  pipe.close();

  if (parent_watcher.joinable())
    parent_watcher.join();
  CloseHandle(stop_event);
  if (service_mutex != nullptr)
    CloseHandle(service_mutex);
  return 0;
}
