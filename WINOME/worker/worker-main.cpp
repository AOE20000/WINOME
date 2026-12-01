// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-GTK out-of-process worker executable (winome-worker.exe).
// Hosts isolated Windows content/system backend domains (echo, system,
// explorer, media) communicating with winome.exe via persistent Overlapped
// Named Pipe + Named Shared Memory.

#include "worker-protocol.h"
#include "worker-shm.h"
#include "winome-version.h"

#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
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

class IWorkerDomainHandler {
 public:
  virtual ~IWorkerDomainHandler() = default;
  virtual bool handle_op(const std::string& op,
                         const std::string& params_json,
                         winome::WorkerPipeChannel* pipe,
                         std::string* out_data_json,
                         std::string* out_err) = 0;
};

// Built-in verification domain used by automated unit/integration tests and
// developer-mode fault-injection drills.
class EchoDomainHandler : public IWorkerDomainHandler {
 public:
  EchoDomainHandler(DWORD parent_pid, uint64_t generation)
      : parent_pid_(parent_pid), generation_(generation) {}

  bool handle_op(const std::string& op,
                 const std::string& params_json,
                 winome::WorkerPipeChannel* pipe,
                 std::string* out_data_json,
                 std::string* out_err) override {
    if (op == "echo") {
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
        shm_name_utf8_.clear();
        int n = WideCharToMultiByte(CP_UTF8, 0, name.c_str(),
                                    static_cast<int>(name.size()), nullptr, 0,
                                    nullptr, nullptr);
        if (n > 0) {
          shm_name_utf8_.resize(static_cast<size_t>(n));
          WideCharToMultiByte(CP_UTF8, 0, name.c_str(),
                              static_cast<int>(name.size()),
                              &shm_name_utf8_[0], n, nullptr, nullptr);
        }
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
      // Simulate an unrecoverable fatal crash without popping Windows WER UI.
      TerminateProcess(GetCurrentProcess(), 0xC0000005u);
      return false;
    }
    if (op == "fault.hang") {
      // Block the main dispatcher loop so heartbeat probes time out and the
      // supervisor exercises its hang-kill + respawn path.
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

std::unique_ptr<IWorkerDomainHandler> create_domain_handler(
    const std::string& domain,
    DWORD parent_pid,
    uint64_t generation) {
  if (domain == "echo")
    return std::make_unique<EchoDomainHandler>(parent_pid, generation);
  return nullptr;
}

}  // namespace

int main(int argc, char** argv) {
  // Suppress Windows crash/error dialogs so worker faults exit immediately
  // and let WorkerSupervisor respawn cleanly.
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX |
               SEM_NOOPENFILEERRORBOX);

  std::string domain;
  std::string pipe_utf8;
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
    if (arg == "--domain" && i + 1 < argc) {
      domain = argv[++i];
    } else if (arg == "--pipe" && i + 1 < argc) {
      pipe_utf8 = argv[++i];
    } else if (arg == "--parent-pid" && i + 1 < argc) {
      parent_pid = static_cast<DWORD>(std::strtoul(argv[++i], nullptr, 10));
    } else if (arg == "--generation" && i + 1 < argc) {
      generation = std::strtoull(argv[++i], nullptr, 10);
    }
  }

  if (domain.empty() || pipe_utf8.empty())
    return 2;

  auto handler = create_domain_handler(domain, parent_pid, generation);
  if (!handler)
    return 3;

  HANDLE stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (stop_event == nullptr)
    return 4;

  // Independent parent-PID watchdog: even if the domain dispatcher hangs,
  // exiting the parent shell terminates this worker immediately.
  std::atomic<bool> exiting{false};
  std::thread parent_watcher;
  if (parent_pid != 0) {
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
  if (!pipe.connect_client(utf8_to_wide(pipe_utf8), 5000, stop_event)) {
    exiting.store(true, std::memory_order_release);
    SetEvent(stop_event);
    if (parent_watcher.joinable())
      parent_watcher.join();
    CloseHandle(stop_event);
    return 5;
  }

  while (!exiting.load(std::memory_order_acquire)) {
    std::string payload;
    bool timed_out = false;
    if (!pipe.read_frame(&payload, 500, stop_event, &timed_out)) {
      if (timed_out)
        continue;
      break;
    }

    std::string type;
    if (!winome::worker_json_get_string(payload, "type", &type) ||
        type != "req") {
      continue;
    }

    uint64_t id = 0;
    (void)winome::worker_json_get_uint64(payload, "id", &id);
    std::string op;
    if (!winome::worker_json_get_string(payload, "op", &op))
      continue;
    bool is_async = false;
    (void)winome::worker_json_get_bool(payload, "async", &is_async);
    std::string params_raw = "{}";
    (void)winome::worker_json_get_raw(payload, "params", &params_raw);

    if (op == "shutdown") {
      if (!is_async && id != 0) {
        pipe.write_frame("{\"type\":\"resp\",\"id\":" + std::to_string(id) +
                             ",\"ok\":true,\"data\":{\"shutdown\":true}}",
                         500, stop_event);
      }
      break;
    }

    if (op == "ping") {
      if (!is_async) {
        pipe.write_frame("{\"type\":\"resp\",\"id\":" + std::to_string(id) +
                             ",\"ok\":true,\"data\":" + build_ping_data_json() +
                             "}",
                         1000, stop_event);
      }
      continue;
    }

    std::string data_json = "{}";
    std::string err;
    const bool ok =
        handler->handle_op(op, params_raw, &pipe, &data_json, &err);
    if (!is_async) {
      std::string resp;
      if (ok) {
        resp = "{\"type\":\"resp\",\"id\":" + std::to_string(id) +
               ",\"ok\":true,\"data\":" +
               (data_json.empty() ? "{}" : data_json) + "}";
      } else {
        resp = "{\"type\":\"resp\",\"id\":" + std::to_string(id) +
               ",\"ok\":false,\"error\":" + winome::worker_json_escape(err) +
               "}";
      }
      if (!pipe.write_frame(resp, 2000, stop_event))
        break;
    }
  }

  exiting.store(true, std::memory_order_release);
  SetEvent(stop_event);
  pipe.close();
  if (parent_watcher.joinable())
    parent_watcher.join();
  CloseHandle(stop_event);
  return 0;
}
