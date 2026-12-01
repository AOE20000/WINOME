// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "worker-shims.h"

#include "glib-compat.h"
#include "perf-metrics.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace winome {
namespace {

struct DeferredTask {
  GSourceFunc fn = nullptr;
  gpointer data = nullptr;
};

struct DeferredDispatcher {
  std::mutex mu;
  std::condition_variable cv;
  std::deque<DeferredTask> queue;
  bool running = false;
  bool stop = false;
  std::thread worker;
};

DeferredDispatcher& deferred() {
  static DeferredDispatcher d;
  return d;
}

void deferred_thread_main() {
  auto& d = deferred();
  for (;;) {
    DeferredTask task;
    {
      std::unique_lock<std::mutex> lk(d.mu);
      d.cv.wait(lk, [&] { return d.stop || !d.queue.empty(); });
      if (d.stop && d.queue.empty())
        break;
      task = d.queue.front();
      d.queue.pop_front();
    }
    if (task.fn != nullptr)
      task.fn(task.data);
  }
}

std::mutex g_perf_mu;
WorkerPipeChannel* g_perf_pipe = nullptr;
CapabilityStatus g_caps[static_cast<size_t>(SubsystemId::Count)]{};

void emit_capability_event_locked(const CapabilityStatus& st) {
  if (g_perf_pipe == nullptr || !g_perf_pipe->is_open())
    return;
  const std::string frame =
      "{\"type\":\"event\",\"event\":\"system.capability\",\"data\":{"
      "\"id\":" + std::to_string(static_cast<int>(st.id)) +
      ",\"state\":" + std::to_string(static_cast<int>(st.state)) +
      ",\"failures\":" + std::to_string(st.failure_count) +
      ",\"detail\":" + worker_json_escape(st.detail) + "}}";
  g_perf_pipe->write_frame(frame, 500);
}

}  // namespace

void worker_deferred_start() {
  auto& d = deferred();
  std::lock_guard<std::mutex> lk(d.mu);
  if (d.running)
    return;
  d.stop = false;
  d.running = true;
  d.worker = std::thread(deferred_thread_main);
}

void worker_deferred_stop() {
  auto& d = deferred();
  std::thread t;
  {
    std::lock_guard<std::mutex> lk(d.mu);
    if (!d.running)
      return;
    d.stop = true;
    d.queue.clear();
    d.running = false;
    t = std::move(d.worker);
  }
  d.cv.notify_all();
  if (t.joinable())
    t.join();
}

void worker_deferred_post(GSourceFunc fn, gpointer data) {
  if (fn == nullptr)
    return;
  auto& d = deferred();
  {
    std::lock_guard<std::mutex> lk(d.mu);
    if (!d.running || d.stop)
      return;
    if (d.queue.size() < 256)
      d.queue.push_back(DeferredTask{fn, data});
  }
  d.cv.notify_one();
}

void worker_perf_set_pipe(WorkerPipeChannel* pipe) {
  std::lock_guard<std::mutex> lk(g_perf_mu);
  g_perf_pipe = pipe;
}

// --- perf-metrics.h capability shims for worker process ----------------------

const char* capability_name(SubsystemId id) {
  switch (id) {
    case SubsystemId::VirtualDesktop:     return "VirtualDesktop";
    case SubsystemId::SysTray:            return "SysTray";
    case SubsystemId::WinRtBluetooth:     return "WinRtBluetooth";
    case SubsystemId::WinRtSmtc:          return "WinRtSmtc";
    case SubsystemId::WinRtNotifications: return "WinRtNotifications";
    case SubsystemId::Brightness:         return "Brightness";
    case SubsystemId::Wlan:               return "Wlan";
    case SubsystemId::Fonts:              return "Fonts";
    case SubsystemId::IpcServer:          return "IpcServer";
    case SubsystemId::Count:              return "Unknown";
  }
  return "Unknown";
}

const char* capability_state_label(CapabilityState state) {
  switch (state) {
    case CapabilityState::Unknown:  return "unknown";
    case CapabilityState::Active:   return "active";
    case CapabilityState::Degraded: return "degraded";
    case CapabilityState::Tripped:  return "tripped";
  }
  return "unknown";
}

void capability_set(SubsystemId id,
                    CapabilityState state,
                    const std::string& detail) {
  const size_t idx = static_cast<size_t>(id);
  if (idx >= static_cast<size_t>(SubsystemId::Count))
    return;
  std::lock_guard<std::mutex> lk(g_perf_mu);
  auto& c = g_caps[idx];
  c.id = id;
  c.name = capability_name(id);
  const bool changed = (c.state != state || c.detail != detail);
  c.state = state;
  if (state == CapabilityState::Active)
    c.failure_count = 0;
  c.detail = detail;
  if (changed)
    emit_capability_event_locked(c);
}

void capability_record_failure(SubsystemId id,
                               const std::string& detail,
                               uint32_t trip_threshold) {
  const size_t idx = static_cast<size_t>(id);
  if (idx >= static_cast<size_t>(SubsystemId::Count))
    return;
  std::lock_guard<std::mutex> lk(g_perf_mu);
  auto& c = g_caps[idx];
  c.id = id;
  c.name = capability_name(id);
  ++c.failure_count;
  c.detail = detail;
  if (trip_threshold > 0 && c.failure_count >= trip_threshold)
    c.state = CapabilityState::Tripped;
  else if (c.state == CapabilityState::Unknown)
    c.state = CapabilityState::Degraded;
  emit_capability_event_locked(c);
}

CapabilityStatus capability_get(SubsystemId id) {
  const size_t idx = static_cast<size_t>(id);
  if (idx >= static_cast<size_t>(SubsystemId::Count))
    return CapabilityStatus{};
  std::lock_guard<std::mutex> lk(g_perf_mu);
  return g_caps[idx];
}

std::vector<CapabilityStatus> capability_snapshot_all() {
  std::lock_guard<std::mutex> lk(g_perf_mu);
  return std::vector<CapabilityStatus>(
      g_caps, g_caps + static_cast<size_t>(SubsystemId::Count));
}

void capability_log_summary() {}

}  // namespace winome
