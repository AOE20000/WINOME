// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "worker-shims.h"

#include "glib-compat.h"
#include "native-taskbar.h"
#include "perf-metrics.h"

#include <windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace winome {
namespace {

struct TimerEntry {
  guint id = 0;
  guint interval_ms = 0;
  int64_t next_due_ms = 0;
  GSourceFunc fn = nullptr;
  gpointer data = nullptr;
};

struct SyncCall {
  std::mutex mu;
  std::condition_variable cv;
  bool done = false;
  std::function<void()> fn;
};

int64_t steady_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct DeferredDispatcher {
  std::mutex mu;
  HANDLE wake_event = nullptr;
  guint next_id = 1;
  std::deque<TimerEntry> idles;
  std::vector<TimerEntry> timers;
  std::deque<std::shared_ptr<SyncCall>> sync_calls;
  bool running = false;
  bool stop = false;
  DWORD thread_id = 0;
  std::thread worker;
};

DeferredDispatcher& deferred() {
  static DeferredDispatcher d;
  return d;
}

void wake_deferred_locked(DeferredDispatcher& d) {
  if (d.wake_event != nullptr)
    SetEvent(d.wake_event);
}

void deferred_thread_main() {
  auto& d = deferred();
  {
    std::lock_guard<std::mutex> lk(d.mu);
    d.thread_id = GetCurrentThreadId();
  }

  // Ensure a Win32 message queue exists for SetWinEventHook(WINEVENT_OUTOFCONTEXT).
  MSG msg{};
  PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);

  for (;;) {
    // 1. Pump all pending Win32 messages (WinEvent hooks, etc.).
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }

    // 2. Drain synchronous calls.
    for (;;) {
      std::shared_ptr<SyncCall> sc;
      {
        std::lock_guard<std::mutex> lk(d.mu);
        if (d.sync_calls.empty())
          break;
        sc = std::move(d.sync_calls.front());
        d.sync_calls.pop_front();
      }
      if (sc && sc->fn)
        sc->fn();
      if (sc) {
        std::lock_guard<std::mutex> slk(sc->mu);
        sc->done = true;
        sc->cv.notify_all();
      }
    }

    // 3. Drain queued idle callbacks.
    for (;;) {
      TimerEntry task;
      {
        std::lock_guard<std::mutex> lk(d.mu);
        if (d.idles.empty())
          break;
        task = d.idles.front();
        d.idles.pop_front();
      }
      if (task.fn != nullptr)
        (void)task.fn(task.data);
    }

    // 4. Fire due timers and compute next wait timeout.
    DWORD wait_ms = 500;
    for (;;) {
      TimerEntry due;
      bool found = false;
      const int64_t now = steady_ms();
      {
        std::lock_guard<std::mutex> lk(d.mu);
        if (d.stop)
          return;
        int64_t earliest = now + 500;
        for (auto it = d.timers.begin(); it != d.timers.end(); ++it) {
          if (it->next_due_ms <= now) {
            due = *it;
            d.timers.erase(it);
            found = true;
            break;
          }
          if (it->next_due_ms < earliest)
            earliest = it->next_due_ms;
        }
        if (!found) {
          if (!d.idles.empty() || !d.sync_calls.empty()) {
            wait_ms = 0;
          } else {
            const int64_t diff = earliest - now;
            wait_ms = static_cast<DWORD>(std::clamp<int64_t>(diff, 1, 500));
            ResetEvent(d.wake_event);
          }
        }
      }
      if (!found)
        break;

      const gboolean keep = (due.fn != nullptr) ? due.fn(due.data) : FALSE;
      if (keep != FALSE) {
        std::lock_guard<std::mutex> lk(d.mu);
        if (!d.stop) {
          due.next_due_ms = steady_ms() + static_cast<int64_t>(due.interval_ms);
          d.timers.push_back(due);
        }
      }
    }

    if (wait_ms > 0) {
      HANDLE h = d.wake_event;
      MsgWaitForMultipleObjects(1, &h, FALSE, wait_ms, QS_ALLINPUT);
    }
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

void emit_taskbar_op_event(const std::string& data_json) {
  WorkerPipeChannel* pipe = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_perf_mu);
    pipe = g_perf_pipe;
  }
  if (pipe == nullptr || !pipe->is_open())
    return;
  pipe->write_frame(
      "{\"type\":\"event\",\"event\":\"explorer.taskbar_op\",\"data\":" +
          data_json + "}",
      500);
}

}  // namespace

void worker_deferred_start() {
  auto& d = deferred();
  std::lock_guard<std::mutex> lk(d.mu);
  if (d.running)
    return;
  d.wake_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  d.stop = false;
  d.running = true;
  d.worker = std::thread(deferred_thread_main);
}

void worker_deferred_stop() {
  auto& d = deferred();
  std::thread t;
  HANDLE wake = nullptr;
  {
    std::lock_guard<std::mutex> lk(d.mu);
    if (!d.running)
      return;
    d.stop = true;
    d.idles.clear();
    d.timers.clear();
    d.running = false;
    wake = d.wake_event;
    if (wake != nullptr)
      SetEvent(wake);
    t = std::move(d.worker);
  }
  if (t.joinable())
    t.join();
  {
    std::lock_guard<std::mutex> lk(d.mu);
    if (d.wake_event != nullptr) {
      CloseHandle(d.wake_event);
      d.wake_event = nullptr;
    }
    d.thread_id = 0;
  }
}

void worker_deferred_run_sync(std::function<void()> fn) {
  if (!fn)
    return;
  auto& d = deferred();
  DWORD tid = 0;
  {
    std::lock_guard<std::mutex> lk(d.mu);
    if (!d.running || d.stop) {
      fn();
      return;
    }
    tid = d.thread_id;
  }
  if (tid != 0 && tid == GetCurrentThreadId()) {
    fn();
    return;
  }
  auto sc = std::make_shared<SyncCall>();
  sc->fn = std::move(fn);
  {
    std::lock_guard<std::mutex> lk(d.mu);
    if (!d.running || d.stop)
      return;
    d.sync_calls.push_back(sc);
    wake_deferred_locked(d);
  }
  std::unique_lock<std::mutex> slk(sc->mu);
  sc->cv.wait_for(slk, std::chrono::milliseconds(5000),
                  [&] { return sc->done; });
}

guint worker_deferred_post(GSourceFunc fn, gpointer data) {
  if (fn == nullptr)
    return 0;
  auto& d = deferred();
  std::lock_guard<std::mutex> lk(d.mu);
  if (!d.running || d.stop)
    return 0;
  const guint id = d.next_id++;
  if (d.next_id == 0)
    d.next_id = 1;
  if (d.idles.size() < 256) {
    d.idles.push_back(TimerEntry{id, 0, 0, fn, data});
    wake_deferred_locked(d);
  }
  return id;
}

guint worker_deferred_timeout_add(guint interval_ms,
                                  GSourceFunc fn,
                                  gpointer data) {
  if (fn == nullptr)
    return 0;
  auto& d = deferred();
  std::lock_guard<std::mutex> lk(d.mu);
  if (!d.running || d.stop)
    return 0;
  const guint id = d.next_id++;
  if (d.next_id == 0)
    d.next_id = 1;
  const int64_t due = steady_ms() + static_cast<int64_t>(interval_ms);
  d.timers.push_back(TimerEntry{id, interval_ms, due, fn, data});
  wake_deferred_locked(d);
  return id;
}

gboolean worker_deferred_source_remove(guint id) {
  if (id == 0)
    return FALSE;
  auto& d = deferred();
  std::lock_guard<std::mutex> lk(d.mu);
  for (auto it = d.timers.begin(); it != d.timers.end(); ++it) {
    if (it->id == id) {
      d.timers.erase(it);
      return TRUE;
    }
  }
  for (auto it = d.idles.begin(); it != d.idles.end(); ++it) {
    if (it->id == id) {
      d.idles.erase(it);
      return TRUE;
    }
  }
  return FALSE;
}

void worker_perf_set_pipe(WorkerPipeChannel* pipe) {
  std::lock_guard<std::mutex> lk(g_perf_mu);
  g_perf_pipe = pipe;
}

// --- NativeTaskbar minimal shims used by systray.cpp inside explorer worker --

namespace {

HWND find_explorer_shell_tray_in_worker() {
  HWND cur = nullptr;
  while ((cur = FindWindowExW(nullptr, cur, L"Shell_TrayWnd", nullptr)) !=
         nullptr) {
    DWORD pid = 0;
    GetWindowThreadProcessId(cur, &pid);
    if (pid == 0)
      continue;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr)
      continue;
    wchar_t path[MAX_PATH] = {};
    DWORD len = MAX_PATH;
    bool is_exp = false;
    if (QueryFullProcessImageNameW(proc, 0, path, &len) != 0 && len > 0) {
      const wchar_t* base = wcsrchr(path, L'\\');
      base = (base != nullptr) ? (base + 1) : path;
      is_exp = (_wcsicmp(base, L"explorer.exe") == 0);
    }
    CloseHandle(proc);
    if (is_exp)
      return cur;
  }
  return nullptr;
}

}  // namespace

void NativeTaskbar::set_primary_cloaked(bool cloaked) {
  if (HWND primary = find_explorer_shell_tray_in_worker()) {
    BOOL val = cloaked ? TRUE : FALSE;
    DwmSetWindowAttribute(primary, DWMWA_CLOAK, &val, sizeof(val));
  }
  emit_taskbar_op_event(cloaked ? "{\"op\":\"cloak\",\"cloaked\":true}"
                                : "{\"op\":\"cloak\",\"cloaked\":false}");
}

void NativeTaskbar::suspend_keeper_ms(DWORD ms) {
  emit_taskbar_op_event("{\"op\":\"suspend\",\"ms\":" +
                        std::to_string(static_cast<unsigned long>(ms)) + "}");
}

bool NativeTaskbar::is_tray_overflow_open() {
  static constexpr const wchar_t* kOverflowClasses[] = {
      L"TopLevelWindowForOverflowXamlIsland",
      L"NotifyIconOverflowWindow",
  };
  for (const wchar_t* cls : kOverflowClasses) {
    if (HWND ov = FindWindowW(cls, nullptr)) {
      if (IsWindowVisible(ov) != FALSE) {
        BOOL cloaked = FALSE;
        DwmGetWindowAttribute(ov, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
        if (!cloaked) {
          RECT rc{};
          if (GetWindowRect(ov, &rc) && (rc.right - rc.left) > 8 &&
              (rc.bottom - rc.top) > 8) {
            return true;
          }
        }
      }
    }
  }
  if (HWND menu = FindWindowW(L"#32768", nullptr)) {
    if (IsWindowVisible(menu) != FALSE)
      return true;
  }
  return false;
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
  else if (c.state == CapabilityState::Unknown ||
           c.state == CapabilityState::Active)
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
