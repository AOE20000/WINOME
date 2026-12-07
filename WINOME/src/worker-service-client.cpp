// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "worker-service-client.h"

#include <algorithm>
#include <chrono>
#include <vector>

namespace winome {
namespace {

std::wstring utf8_to_wide_sc(const std::string& s) {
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

bool file_exists_sc(const std::wstring& path) {
  if (path.empty())
    return false;
  const DWORD attrs = GetFileAttributesW(path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring dir_of_sc(const std::wstring& path) {
  const size_t pos = path.find_last_of(L"\\/");
  if (pos == std::wstring::npos)
    return {};
  return path.substr(0, pos);
}

std::wstring quote_arg_sc(const std::wstring& s) {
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

bool spawn_standalone_worker(const std::wstring& worker_exe,
                             const std::string& domain,
                             const std::wstring& service_pipe,
                             int idle_exit_sec,
                             std::string* out_err) {
  if (!file_exists_sc(worker_exe)) {
    if (out_err != nullptr)
      *out_err = "worker_exe_not_found";
    return false;
  }

  std::wstring cmd = quote_arg_sc(worker_exe) + L" --serve --domain " +
                     utf8_to_wide_sc(domain) + L" --service-pipe " +
                     quote_arg_sc(service_pipe);
  if (idle_exit_sec > 0)
    cmd += L" --idle-exit-sec " + std::to_wstring(idle_exit_sec);

  std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
  cmd_mut.push_back(L'\0');

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  const DWORD flags = CREATE_NO_WINDOW | DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
  if (!CreateProcessW(worker_exe.c_str(), cmd_mut.data(), nullptr, nullptr,
                      FALSE, flags, nullptr, nullptr, &si, &pi)) {
    if (out_err != nullptr)
      *out_err = "spawn_failed_" + std::to_string(GetLastError());
    return false;
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}

}  // namespace

std::wstring resolve_service_worker_executable_path() {
  wchar_t exe_buf[MAX_PATH] = {};
  const DWORD len = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
  if (len == 0 || len >= MAX_PATH)
    return L"winome-worker.exe";

  const std::wstring exe_dir = dir_of_sc(std::wstring(exe_buf, len));
  const std::wstring sibling = exe_dir + L"\\winome-worker.exe";
  const bool has_sibling = file_exists_sc(sibling);

  const std::wstring parent = dir_of_sc(exe_dir);
  std::wstring meson_worker;
  bool has_meson = false;
  if (!parent.empty()) {
    meson_worker = parent + L"\\worker\\winome-worker.exe";
    has_meson = file_exists_sc(meson_worker);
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

WorkerServiceClient::~WorkerServiceClient() {
  disconnect();
}

bool WorkerServiceClient::connect(const WorkerServiceConnectOptions& opts,
                                  std::string* out_err) {
  disconnect();
  if (opts.domain.empty()) {
    if (out_err != nullptr)
      *out_err = "missing_domain";
    return false;
  }

  const std::wstring pipe_name =
      opts.service_pipe_override.empty()
          ? worker_service_pipe_name(opts.domain, opts.service_namespace)
          : opts.service_pipe_override;

  stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (stop_event_ == nullptr) {
    if (out_err != nullptr)
      *out_err = "event_create_failed";
    return false;
  }

  const DWORD fast_timeout =
      opts.auto_spawn_standalone ? 250u : static_cast<DWORD>(std::max(opts.connect_timeout_ms, 200));
  bool ok = pipe_.connect_client(pipe_name, fast_timeout, stop_event_);
  if (!ok && opts.auto_spawn_standalone) {
    const std::wstring worker_exe =
        opts.worker_exe_override.empty()
            ? resolve_service_worker_executable_path()
            : opts.worker_exe_override;
    std::string spawn_err;
    if (!spawn_standalone_worker(worker_exe, opts.domain, pipe_name,
                                 opts.standalone_idle_exit_sec, &spawn_err)) {
      CloseHandle(stop_event_);
      stop_event_ = nullptr;
      if (out_err != nullptr)
        *out_err = spawn_err;
      return false;
    }
    ok = pipe_.connect_client(
        pipe_name,
        static_cast<DWORD>(std::max(opts.connect_timeout_ms, 1000)),
        stop_event_);
  }

  if (!ok) {
    CloseHandle(stop_event_);
    stop_event_ = nullptr;
    if (out_err != nullptr)
      *out_err = "connect_failed";
    return false;
  }

  {
    std::lock_guard<std::mutex> lk(state_mu_);
    on_event_ = opts.on_event;
    connected_ = true;
  }
  {
    std::lock_guard<std::mutex> lk(send_mu_);
    send_queue_.clear();
    send_closed_ = false;
  }
  stopping_.store(false, std::memory_order_release);

  reader_thread_ = std::thread(&WorkerServiceClient::reader_loop, this);
  writer_thread_ = std::thread(&WorkerServiceClient::writer_loop, this);
  return true;
}

void WorkerServiceClient::disconnect() {
  stopping_.store(true, std::memory_order_release);
  if (stop_event_ != nullptr)
    SetEvent(stop_event_);
  {
    std::lock_guard<std::mutex> lk(send_mu_);
    send_closed_ = true;
  }
  send_cv_.notify_all();
  pipe_.close();

  if (reader_thread_.joinable())
    reader_thread_.join();
  if (writer_thread_.joinable())
    writer_thread_.join();

  cancel_all_rpcs("disconnected");

  {
    std::lock_guard<std::mutex> lk(state_mu_);
    connected_ = false;
    on_event_ = nullptr;
  }
  if (stop_event_ != nullptr) {
    CloseHandle(stop_event_);
    stop_event_ = nullptr;
  }
}

bool WorkerServiceClient::is_connected() const {
  std::lock_guard<std::mutex> lk(state_mu_);
  return connected_ && pipe_.is_open();
}

bool WorkerServiceClient::enqueue_frame(std::string frame) {
  {
    std::lock_guard<std::mutex> lk(send_mu_);
    if (send_closed_ || send_queue_.size() >= kMaxSendQueue)
      return false;
    send_queue_.push_back(std::move(frame));
  }
  send_cv_.notify_one();
  return true;
}

void WorkerServiceClient::cancel_all_rpcs(const std::string& reason) {
  std::unordered_map<uint64_t, std::shared_ptr<PendingRpc>> copy;
  {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    copy.swap(pending_rpcs_);
  }
  for (auto& kv : copy) {
    auto& rpc = kv.second;
    std::lock_guard<std::mutex> rlk(rpc->mu);
    if (!rpc->done) {
      rpc->done = true;
      rpc->ok = false;
      rpc->error = reason;
      rpc->cv.notify_all();
    }
  }
}

bool WorkerServiceClient::send_async(const std::string& op,
                                     const std::string& params_json) {
  if (!is_connected())
    return false;
  const uint64_t id = next_rpc_id_.fetch_add(1, std::memory_order_relaxed);
  const std::string p = params_json.empty() ? "{}" : params_json;
  const std::string frame = "{\"type\":\"req\",\"id\":" + std::to_string(id) +
                            ",\"op\":" + worker_json_escape(op) +
                            ",\"async\":true,\"params\":" + p + "}";
  return enqueue_frame(frame);
}

bool WorkerServiceClient::request_sync(const std::string& op,
                                       const std::string& params_json,
                                       std::string* out_data_json,
                                       std::string* out_err,
                                       int timeout_ms) {
  if (!is_connected()) {
    if (out_err != nullptr)
      *out_err = "not_connected";
    return false;
  }

  const uint64_t id = next_rpc_id_.fetch_add(1, std::memory_order_relaxed);
  auto rpc = std::make_shared<PendingRpc>();
  {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    pending_rpcs_[id] = rpc;
  }

  const std::string p = params_json.empty() ? "{}" : params_json;
  const std::string frame = "{\"type\":\"req\",\"id\":" + std::to_string(id) +
                            ",\"op\":" + worker_json_escape(op) +
                            ",\"params\":" + p + "}";
  if (!enqueue_frame(frame)) {
    std::lock_guard<std::mutex> lk(rpc_mu_);
    pending_rpcs_.erase(id);
    if (out_err != nullptr)
      *out_err = "send_queue_full";
    return false;
  }

  std::unique_lock<std::mutex> rlk(rpc->mu);
  const bool finished = rpc->cv.wait_for(
      rlk, std::chrono::milliseconds(std::max(timeout_ms, 50)),
      [&]() { return rpc->done; });
  if (!finished) {
    rlk.unlock();
    std::lock_guard<std::mutex> lk(rpc_mu_);
    pending_rpcs_.erase(id);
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

bool WorkerServiceClient::subscribe(const std::vector<std::string>& events,
                                    std::string* out_err,
                                    int timeout_ms) {
  std::string params = "{\"events\":[";
  for (size_t i = 0; i < events.size(); ++i) {
    if (i > 0)
      params.push_back(',');
    params += worker_json_escape(events[i]);
  }
  params += "]}";
  return request_sync("service.subscribe", params, nullptr, out_err, timeout_ms);
}

bool WorkerServiceClient::unsubscribe(std::string* out_err, int timeout_ms) {
  return request_sync("service.unsubscribe", "{}", nullptr, out_err, timeout_ms);
}

bool WorkerServiceClient::query_info(WorkerServiceInfo* out_info,
                                     std::string* out_err,
                                     int timeout_ms) {
  std::string data;
  if (!request_sync("service.info", "{}", &data, out_err, timeout_ms))
    return false;
  if (out_info != nullptr) {
    WorkerServiceInfo info{};
    (void)worker_json_get_string(data, "domain", &info.domain);
    (void)worker_json_get_string(data, "mode", &info.mode);
    (void)worker_json_get_string(data, "version", &info.version);
    (void)worker_json_get_string(data, "service_pipe", &info.service_pipe);
    (void)worker_json_get_uint64(data, "pid", &info.pid);
    (void)worker_json_get_uint64(data, "parent_pid", &info.parent_pid);
    (void)worker_json_get_uint64(data, "generation", &info.generation);
    (void)worker_json_get_uint64(data, "clients", &info.clients);
    *out_info = std::move(info);
  }
  return true;
}

void WorkerServiceClient::reader_loop() {
  while (!stopping_.load(std::memory_order_acquire)) {
    std::string payload;
    bool timed_out = false;
    if (!pipe_.read_frame(&payload, 500, stop_event_, &timed_out)) {
      if (timed_out)
        continue;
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
        std::lock_guard<std::mutex> lk(rpc_mu_);
        auto it = pending_rpcs_.find(id);
        if (it != pending_rpcs_.end()) {
          rpc = std::move(it->second);
          pending_rpcs_.erase(it);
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
        std::lock_guard<std::mutex> lk(state_mu_);
        cb = on_event_;
      }
      if (cb)
        cb(ev_name, data_raw);
    }
  }

  {
    std::lock_guard<std::mutex> lk(state_mu_);
    connected_ = false;
  }
  cancel_all_rpcs("pipe_closed");
}

void WorkerServiceClient::writer_loop() {
  while (true) {
    std::string frame;
    {
      std::unique_lock<std::mutex> lk(send_mu_);
      send_cv_.wait(lk, [&]() { return send_closed_ || !send_queue_.empty(); });
      if (send_queue_.empty()) {
        if (send_closed_)
          break;
        continue;
      }
      frame = std::move(send_queue_.front());
      send_queue_.pop_front();
    }
    if (!pipe_.write_frame(frame, 2000, stop_event_)) {
      pipe_.close();
      break;
    }
  }
}

}  // namespace winome
