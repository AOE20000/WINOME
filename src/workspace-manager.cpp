// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Multi-monitor workspace manager runtime (Independent / PrimaryOnly / Span).

#include "workspace-manager.h"

#include "config.h"
#include "host-utils.h"
#include "monitor-manager.h"
#include "native-taskbar.h"
#include "perf-metrics.h"

#include <dwmapi.h>
#include <glib.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

namespace winome {
namespace ws {
namespace {

struct ListenerEntry {
  WorkspaceChangedCallback cb = nullptr;
  void* user_data = nullptr;
};

struct DispatchEvent {
  HMONITOR monitor = nullptr;
  int count = 1;
  int active = 0;
};

struct RuntimeState {
  std::mutex mu;
  bool initialized = false;
  MultiMonitorWorkspaceMode active_mode = MultiMonitorWorkspaceMode::Span;
  std::atomic<MultiMonitorWorkspaceMode> active_mode_atomic{
      MultiMonitorWorkspaceMode::Span};
  WorkspaceBackend active_backend = WorkspaceBackend::NativeCom;
  std::atomic<WorkspaceBackend> active_backend_atomic{
      WorkspaceBackend::NativeCom};
  int monitor_count = 1;
  HMONITOR last_primary_monitor = nullptr;
  IndependentWorkspaceModel model;
  std::vector<vd::DesktopInfo> cached_native_desktops;
  bool parking_desktop_ready = false;
  std::unordered_set<HWND> software_hidden_hwnds;
  std::unordered_set<HWND> auto_pinned_secondary;
  std::vector<ListenerEntry> listeners;
  guint primary_only_sync_timer = 0;
  std::atomic<bool> internal_vd_op{false};
  std::atomic<bool> defer_dynamic_prune{false};
  std::mutex move_queue_mu;
  std::condition_variable move_queue_cv;
  std::deque<std::vector<BatchMoveIntent>> move_queue;
  int pending_native_switch_target = -1;
  bool move_worker_stop = false;
  std::thread move_worker_thread;
};

RuntimeState g_ws;

uintptr_t mon_key(HMONITOR m) {
  return reinterpret_cast<uintptr_t>(m);
}

uintptr_t hwnd_key(HWND h) {
  return reinterpret_cast<uintptr_t>(h);
}

bool is_manageable_user_window(HWND hwnd,
                               bool use_blacklist,
                               bool allow_software_hidden,
                               DWORD* out_cloaked = nullptr,
                               RECT* out_rect = nullptr) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0 || pid == GetCurrentProcessId())
    return false;
  if (!IsWindowVisible(hwnd) && !allow_software_hidden)
    return false;
  LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  if ((ex & WS_EX_TOOLWINDOW) != 0)
    return false;
  if ((ex & WS_EX_APPWINDOW) == 0 && GetWindow(hwnd, GW_OWNER) != nullptr)
    return false;
  if (is_overview_default_blacklisted_hwnd(hwnd, use_blacklist))
    return false;

  DWORD cloaked = 0;
  DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
  // Ignore app-cloaked (suspended UWP) and inherited-cloaked windows.
  if ((cloaked & (0x1u | 0x4u)) != 0)
    return false;

  RECT r{};
  if (IsIconic(hwnd)) {
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(hwnd, &wp))
      return false;
    r = wp.rcNormalPosition;
  } else if (!SUCCEEDED(DwmGetWindowAttribute(
                 hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) {
    if (!GetWindowRect(hwnd, &r))
      return false;
  }
  if (r.right <= r.left || r.bottom <= r.top)
    return false;
  if (out_cloaked != nullptr)
    *out_cloaked = cloaked;
  if (out_rect != nullptr)
    *out_rect = r;
  return true;
}

HMONITOR monitor_of_window(HWND hwnd) {
  RECT r{};
  if (IsIconic(hwnd)) {
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (GetWindowPlacement(hwnd, &wp))
      r = wp.rcNormalPosition;
  } else if (!SUCCEEDED(DwmGetWindowAttribute(
                 hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) {
    GetWindowRect(hwnd, &r);
  }
  if (r.right > r.left && r.bottom > r.top) {
    HMONITOR m = MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST);
    if (m != nullptr)
      return m;
  }
  return MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
}

struct EnumLiveCtx {
  bool use_blacklist = true;
  bool filter_untracked_shell_cloaked = false;
  HWND fg_hwnd = nullptr;
  std::unordered_set<uintptr_t> tracked_hwnds;
  std::unordered_set<HWND> software_hidden;
  std::vector<LiveWindowSnapshot>* out = nullptr;
};

BOOL CALLBACK enum_live_windows_proc(HWND hwnd, LPARAM lp) {
  auto* ctx = reinterpret_cast<EnumLiveCtx*>(lp);
  const bool is_sw_hidden =
      (ctx->software_hidden.find(hwnd) != ctx->software_hidden.end());
  DWORD cloaked = 0;
  RECT rect{};
  if (!is_manageable_user_window(hwnd, ctx->use_blacklist, is_sw_hidden,
                                 &cloaked, &rect)) {
    return TRUE;
  }
  const bool shell_cloaked = (cloaked & 0x2u /* DWM_CLOAKED_SHELL */) != 0;
  const bool parked =
      shell_cloaked || (is_sw_hidden && !IsWindowVisible(hwnd));
  const uintptr_t key = hwnd_key(hwnd);
  if (shell_cloaked && !is_sw_hidden && ctx->filter_untracked_shell_cloaked &&
      ctx->tracked_hwnds.find(key) == ctx->tracked_hwnds.end()) {
    return TRUE;
  }
  HMONITOR mon = MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST);
  if (mon == nullptr)
    mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  if (mon == nullptr)
    return TRUE;
  LiveWindowSnapshot snap{};
  snap.hwnd = key;
  snap.monitor = mon_key(mon);
  snap.on_parking_desktop = parked;
  snap.is_foreground = (hwnd == ctx->fg_hwnd);
  ctx->out->push_back(snap);
  return TRUE;
}

std::vector<LiveWindowSnapshot> enumerate_live_windows(
    bool filter_untracked_shell_cloaked = true) {
  std::vector<LiveWindowSnapshot> out;
  EnumLiveCtx ctx{};
  ctx.use_blacklist = get_config().overview_window_blacklist;
  ctx.filter_untracked_shell_cloaked = filter_untracked_shell_cloaked;
  ctx.fg_hwnd = GetForegroundWindow();
  ctx.out = &out;
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    if (filter_untracked_shell_cloaked)
      ctx.tracked_hwnds = g_ws.model.tracked_hwnds_snapshot();
    ctx.software_hidden = g_ws.software_hidden_hwnds;
  }
  EnumWindows(enum_live_windows_proc, reinterpret_cast<LPARAM>(&ctx));
  return out;
}

std::wstring software_hidden_recovery_path() {
  const std::wstring dir = app_data_dir();
  if (dir.empty())
    return {};
  return dir + L"\\ws-hidden-recovery.dat";
}

void persist_software_hidden_recovery_snapshot(
    const std::unordered_set<HWND>& hidden) {
  const std::wstring path = software_hidden_recovery_path();
  if (path.empty())
    return;
  if (hidden.empty()) {
    DeleteFileW(path.c_str());
    return;
  }
  std::vector<std::pair<uintptr_t, uint32_t>> entries;
  entries.reserve(hidden.size());
  for (HWND h : hidden) {
    if (h == nullptr || !IsWindow(h))
      continue;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != 0)
      entries.emplace_back(reinterpret_cast<uintptr_t>(h), static_cast<uint32_t>(pid));
  }
  if (entries.empty()) {
    DeleteFileW(path.c_str());
    return;
  }
  const std::string data = serialize_software_hidden_recovery(entries);
  HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    CloseHandle(f);
  }
}

void restore_all_software_hidden_windows() {
  std::vector<HWND> to_show;
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    to_show.assign(g_ws.software_hidden_hwnds.begin(),
                   g_ws.software_hidden_hwnds.end());
    g_ws.software_hidden_hwnds.clear();
  }
  for (HWND h : to_show) {
    if (h != nullptr && IsWindow(h))
      ShowWindowAsync(h, SW_SHOWNOACTIVATE);
  }
  const std::wstring path = software_hidden_recovery_path();
  if (!path.empty())
    DeleteFileW(path.c_str());
}

void execute_software_batch_moves(const std::vector<BatchMoveIntent>& intents) {
  if (intents.empty())
    return;
  std::vector<HWND> live_top_down;
  std::unordered_set<HWND> hidden_snapshot;
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    for (const auto& m : intents) {
      HWND h = reinterpret_cast<HWND>(m.hwnd);
      if (h == nullptr || !IsWindow(h))
        continue;
      if (m.native_desktop == IndependentWorkspaceModel::kParkingDesktop) {
        if (ShowWindowAsync(h, SW_HIDE) != FALSE)
          g_ws.software_hidden_hwnds.insert(h);
        else
          g_ws.model.mark_sticky(m.hwnd);
      } else {
        g_ws.software_hidden_hwnds.erase(h);
        ShowWindowAsync(h, SW_SHOWNOACTIVATE);
      }
    }
    for (auto it = g_ws.software_hidden_hwnds.begin();
         it != g_ws.software_hidden_hwnds.end();) {
      if (*it == nullptr || !IsWindow(*it))
        it = g_ws.software_hidden_hwnds.erase(it);
      else
        ++it;
    }
    hidden_snapshot = g_ws.software_hidden_hwnds;
  }
  persist_software_hidden_recovery_snapshot(hidden_snapshot);

  for (size_t i = intents.size(); i > 0; --i) {
    const size_t idx = i - 1;
    if (intents[idx].native_desktop != IndependentWorkspaceModel::kLiveDesktop)
      continue;
    HWND h = reinterpret_cast<HWND>(intents[idx].hwnd);
    if (h == nullptr || !IsWindow(h) || IsIconic(h))
      continue;
    if ((GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0)
      continue;
    live_top_down.push_back(h);
  }
  HWND prev_after = HWND_TOP;
  for (HWND h : live_top_down) {
    SetWindowPos(h, prev_after, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                     SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
    prev_after = h;
  }
}

void schedule_post_switch_taskbar_rehide() {
  // Never block the GTK UI thread on synchronous SHAppBarMessage during
  // workspace switches (especially while Explorer is busy changing wallpaper):
  // immediately post ShowWindowAsync(SW_HIDE) and wake keeper_thread_ for an
  // off-thread auto-hide + short bounce-back burst.
  NativeTaskbar::request_rehide_async(nullptr, true, false);
}

gboolean dispatch_change_idle(gpointer data) {
  auto* ev = static_cast<DispatchEvent*>(data);
  if (ev == nullptr)
    return G_SOURCE_REMOVE;

  std::vector<ListenerEntry> snapshot;
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    snapshot = g_ws.listeners;
  }
  for (const auto& l : snapshot) {
    if (l.cb != nullptr)
      l.cb(ev->monitor, ev->count, ev->active, l.user_data);
  }
  delete ev;
  return G_SOURCE_REMOVE;
}

void emit_change(HMONITOR mon, int count, int active) {
  auto* ev = new DispatchEvent{mon, std::max(count, 1), std::max(active, 0)};
  g_main_context_invoke(nullptr, dispatch_change_idle, ev);
}

void execute_batch_moves(const std::vector<BatchMoveIntent>& intents) {
  if (intents.empty())
    return;
  if (g_ws.active_backend_atomic.load(std::memory_order_acquire) ==
      WorkspaceBackend::PureWinomeSoftware) {
    execute_software_batch_moves(intents);
    return;
  }
  std::vector<vd::WindowMoveOp> ops;
  ops.reserve(intents.size());
  for (const auto& m : intents) {
    ops.push_back(vd::WindowMoveOp{
        reinterpret_cast<HWND>(m.hwnd), m.native_desktop});
  }
  g_ws.internal_vd_op.store(true, std::memory_order_release);
  std::vector<bool> ok = vd::move_windows_batch(ops);
  g_ws.internal_vd_op.store(false, std::memory_order_release);

  if (ok.empty() && !ops.empty()) {
    {
      std::lock_guard<std::mutex> lk(g_ws.mu);
      g_ws.parking_desktop_ready = false;
      g_ws.active_backend = WorkspaceBackend::PureWinomeSoftware;
      g_ws.active_backend_atomic.store(WorkspaceBackend::PureWinomeSoftware,
                                       std::memory_order_release);
    }
    g_print("[ws] native VD COM failed mid-switch -> failover to Pure WINOME software engine\n");
    execute_software_batch_moves(intents);
    return;
  }

  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    for (size_t i = 0; i < intents.size() && i < ok.size(); ++i) {
      if (!ok[i] && intents[i].native_desktop == IndependentWorkspaceModel::kParkingDesktop) {
        // Window refused MoveViewToDesktop (e.g. elevated/protected); treat as
        // sticky on this monitor so it never glitches or gets lost.
        g_ws.model.mark_sticky(intents[i].hwnd);
      }
    }
  }

  // Re-assert top-down Z-order for windows just brought onto kLiveDesktop so
  // Explorer's sequential MoveViewToDesktop calls cannot leave windows
  // scrambled. intents stores live-desktop windows back-to-front, so iterating
  // in reverse places the frontmost/promoted window at HWND_TOP first and
  // chains lower windows behind it (never flashing lower windows on top).
  std::vector<HWND> live_top_down;
  for (size_t i = intents.size(); i > 0; --i) {
    const size_t idx = i - 1;
    if (intents[idx].native_desktop != IndependentWorkspaceModel::kLiveDesktop)
      continue;
    if (idx < ok.size() && !ok[idx])
      continue;
    HWND h = reinterpret_cast<HWND>(intents[idx].hwnd);
    if (h == nullptr || !IsWindow(h) || !IsWindowVisible(h) || IsIconic(h))
      continue;
    if ((GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0)
      continue;
    live_top_down.push_back(h);
  }
  HWND prev_after = HWND_TOP;
  for (HWND h : live_top_down) {
    SetWindowPos(h, prev_after, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                     SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
    prev_after = h;
  }
}

void move_worker_loop() {
  for (;;) {
    std::vector<BatchMoveIntent> batch;
    int native_switch_target = -1;
    {
      std::unique_lock<std::mutex> lk(g_ws.move_queue_mu);
      g_ws.move_queue_cv.wait(lk, []() {
        return g_ws.move_worker_stop || !g_ws.move_queue.empty() ||
               g_ws.pending_native_switch_target >= 0;
      });
      if (g_ws.move_worker_stop && g_ws.move_queue.empty() &&
          g_ws.pending_native_switch_target < 0) {
        break;
      }
      if (g_ws.pending_native_switch_target >= 0) {
        native_switch_target = g_ws.pending_native_switch_target;
        g_ws.pending_native_switch_target = -1;
      } else if (!g_ws.move_queue.empty()) {
        batch = std::move(g_ws.move_queue.front());
        g_ws.move_queue.pop_front();
      }
    }
    if (native_switch_target >= 0)
      vd::switch_to(native_switch_target);
    if (!batch.empty())
      execute_batch_moves(batch);
  }
}

void enqueue_native_switch_async(int target_index) {
  if (target_index < 0)
    return;
  {
    std::lock_guard<std::mutex> lk(g_ws.move_queue_mu);
    if (!g_ws.move_worker_thread.joinable()) {
      g_ws.move_worker_stop = false;
      g_ws.move_worker_thread = std::thread(move_worker_loop);
    }
    g_ws.pending_native_switch_target = target_index;
  }
  g_ws.move_queue_cv.notify_one();
}

void enqueue_batch_moves_async(std::vector<BatchMoveIntent> intents) {
  if (intents.empty())
    return;
  {
    std::lock_guard<std::mutex> lk(g_ws.move_queue_mu);
    if (!g_ws.move_worker_thread.joinable()) {
      g_ws.move_worker_stop = false;
      g_ws.move_worker_thread = std::thread(move_worker_loop);
    }
    // Coalesce all pending batches with @intents (latest destination per HWND
    // wins) so rapid touchscreen workspace switching never builds a growing
    // Explorer VD COM backlog.
    if (g_ws.move_queue.empty()) {
      g_ws.move_queue.push_back(std::move(intents));
    } else {
      std::vector<BatchMoveIntent> merged = std::move(g_ws.move_queue.front());
      g_ws.move_queue.pop_front();
      while (!g_ws.move_queue.empty()) {
        merged = coalesce_batch_move_intents(merged, g_ws.move_queue.front());
        g_ws.move_queue.pop_front();
      }
      merged = coalesce_batch_move_intents(merged, intents);
      if (!merged.empty())
        g_ws.move_queue.push_back(std::move(merged));
    }
  }
  g_ws.move_queue_cv.notify_one();
}

void stop_move_worker_and_drain() {
  std::thread worker;
  {
    std::lock_guard<std::mutex> lk(g_ws.move_queue_mu);
    g_ws.move_worker_stop = true;
    g_ws.move_queue.clear();
    g_ws.pending_native_switch_target = -1;
    worker = std::move(g_ws.move_worker_thread);
  }
  g_ws.move_queue_cv.notify_all();
  if (worker.joinable())
    worker.join();
}

bool ensure_parking_desktop_ready(bool force_check = false) {
  if (!force_check) {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    if (g_ws.parking_desktop_ready)
      return true;
  }
  if (!vd::available())
    return false;
  std::vector<vd::DesktopInfo> native = vd::desktops();
  int n = static_cast<int>(native.size());
  if (n < 2) {
    g_ws.internal_vd_op.store(true, std::memory_order_release);
    const bool created = vd::create_desktop();
    g_ws.internal_vd_op.store(false, std::memory_order_release);
    if (!created)
      return false;
    native = vd::desktops();
    n = static_cast<int>(native.size());
  }
  if (n < 2)
    return false;
  if (vd::current_index() != 0) {
    g_ws.internal_vd_op.store(true, std::memory_order_release);
    vd::switch_to(0);
    g_ws.internal_vd_op.store(false, std::memory_order_release);
  }
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    g_ws.cached_native_desktops = std::move(native);
    g_ws.parking_desktop_ready = true;
  }
  return true;
}

void unpin_all_auto_pinned_locked(std::vector<HWND>* out_to_unpin) {
  for (HWND h : g_ws.auto_pinned_secondary) {
    if (h != nullptr && IsWindow(h))
      out_to_unpin->push_back(h);
  }
  g_ws.auto_pinned_secondary.clear();
}

void sync_primary_only_secondary_pins() {
  const auto monitors = enumerate_monitors();
  if (monitors.size() <= 1 || !vd::cached_snapshot().valid)
    return;
  HMONITOR primary = monitor_manager_primary_monitor();
  if (primary == nullptr)
    primary = monitors.front().hmonitor;
  const auto live = enumerate_live_windows();

  std::vector<HWND> to_pin;
  std::vector<HWND> to_unpin;
  std::unordered_set<HWND> live_set;
  live_set.reserve(live.size());

  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    if (g_ws.active_mode != MultiMonitorWorkspaceMode::PrimaryOnly)
      return;

    for (const auto& w : live) {
      HWND h = reinterpret_cast<HWND>(w.hwnd);
      HMONITOR m = reinterpret_cast<HMONITOR>(w.monitor);
      live_set.insert(h);
      if (m != primary) {
        if (g_ws.auto_pinned_secondary.insert(h).second)
          to_pin.push_back(h);
      } else {
        auto it = g_ws.auto_pinned_secondary.find(h);
        if (it != g_ws.auto_pinned_secondary.end()) {
          g_ws.auto_pinned_secondary.erase(it);
          to_unpin.push_back(h);
        }
      }
    }
    for (auto it = g_ws.auto_pinned_secondary.begin();
         it != g_ws.auto_pinned_secondary.end();) {
      if (live_set.find(*it) == live_set.end())
        it = g_ws.auto_pinned_secondary.erase(it);
      else
        ++it;
    }
  }

  for (HWND h : to_pin)
    vd::pin_window_async(h);
  for (HWND h : to_unpin)
    vd::unpin_window_async(h);
}

gboolean primary_only_sync_tick(gpointer G_GNUC_UNUSED data) {
  if (perf_is_shell_animating())
    return G_SOURCE_CONTINUE;
  sync_primary_only_secondary_pins();
  return G_SOURCE_CONTINUE;
}

void stop_primary_only_timer_locked() {
  if (g_ws.primary_only_sync_timer != 0) {
    g_source_remove(g_ws.primary_only_sync_timer);
    g_ws.primary_only_sync_timer = 0;
  }
}

bool is_windows_slideshow_configured() {
  DWORD bg_type = 0;
  DWORD sz = sizeof(bg_type);
  if (RegGetValueW(
          HKEY_CURRENT_USER,
          L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers",
          L"BackgroundType", RRF_RT_REG_DWORD, nullptr, &bg_type, &sz) ==
      ERROR_SUCCESS) {
    return bg_type == 2;
  }
  return false;
}

std::atomic<bool> g_deferred_transition_queued{false};

void apply_mode_transition();

gboolean deferred_mode_transition_cb(gpointer G_GNUC_UNUSED data) {
  g_deferred_transition_queued.store(false, std::memory_order_release);
  bool ready = false;
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    ready = g_ws.initialized;
  }
  if (ready)
    apply_mode_transition();
  return G_SOURCE_REMOVE;
}

void apply_mode_transition() {
  const auto monitors = enumerate_monitors();
  const int mon_count = static_cast<int>(monitors.size());
  const MultiMonitorWorkspaceMode desired_cfg =
      parse_workspace_mode(get_config().multi_monitor_workspace_mode);
  const bool slideshow_mode = is_windows_slideshow_configured();
  const bool vd_ok = vd::available() && !vd::is_circuit_breaker_tripped();
  MultiMonitorWorkspaceMode target = resolve_effective_workspace_mode(
      desired_cfg, mon_count, vd_ok, slideshow_mode);
  WorkspaceBackend target_backend = WorkspaceBackend::NativeCom;

  bool already_indep_native = false;
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    already_indep_native =
        (g_ws.active_mode == MultiMonitorWorkspaceMode::Independent &&
         g_ws.active_backend == WorkspaceBackend::NativeCom &&
         g_ws.parking_desktop_ready);
  }
  if (!vd_ok) {
    target = MultiMonitorWorkspaceMode::Independent;
    target_backend = WorkspaceBackend::PureWinomeSoftware;
  } else if (target == MultiMonitorWorkspaceMode::Independent) {
    if (!already_indep_native && !ensure_parking_desktop_ready(true)) {
      g_print("[ws] native parking desktop unavailable -> activating Pure WINOME software engine\n");
      target_backend = WorkspaceBackend::PureWinomeSoftware;
    }
  }

  std::vector<BatchMoveIntent> restore_moves;
  std::vector<HWND> to_unpin;
  bool need_restore_sw_hidden = false;
  bool changed = false;
  const HMONITOR cur_primary = monitor_manager_primary_monitor();
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    g_ws.monitor_count = std::max(mon_count, 1);
    const MultiMonitorWorkspaceMode prev = g_ws.active_mode;
    const WorkspaceBackend prev_backend = g_ws.active_backend;
    const bool primary_changed =
        (target == MultiMonitorWorkspaceMode::PrimaryOnly &&
         g_ws.last_primary_monitor != cur_primary);
    g_ws.last_primary_monitor = cur_primary;
    if (prev != target || prev_backend != target_backend) {
      changed = true;
      if (prev_backend == WorkspaceBackend::PureWinomeSoftware &&
          target_backend != WorkspaceBackend::PureWinomeSoftware) {
        need_restore_sw_hidden = true;
      }
      if (prev == MultiMonitorWorkspaceMode::Independent &&
          (target != MultiMonitorWorkspaceMode::Independent ||
           prev_backend != target_backend)) {
        if (prev_backend == WorkspaceBackend::NativeCom)
          restore_moves = g_ws.model.build_restore_all_to_live_moves();
        g_ws.model.clear();
      }
      if (prev == MultiMonitorWorkspaceMode::PrimaryOnly) {
        stop_primary_only_timer_locked();
        unpin_all_auto_pinned_locked(&to_unpin);
      }
      g_ws.active_mode = target;
      g_ws.active_mode_atomic.store(target, std::memory_order_release);
      g_ws.active_backend = target_backend;
      g_ws.active_backend_atomic.store(target_backend, std::memory_order_release);
      if (target == MultiMonitorWorkspaceMode::Independent) {
        for (const auto& m : monitors)
          g_ws.model.ensure_monitor(mon_key(m.hmonitor));
      } else if (target == MultiMonitorWorkspaceMode::PrimaryOnly &&
                 g_ws.primary_only_sync_timer == 0) {
        g_ws.primary_only_sync_timer =
            g_timeout_add(3000, primary_only_sync_tick, nullptr);
      }
    } else if (target == MultiMonitorWorkspaceMode::Independent) {
      for (const auto& m : monitors)
        g_ws.model.ensure_monitor(mon_key(m.hmonitor));
    } else if (primary_changed) {
      changed = true;
    }
  }

  if (need_restore_sw_hidden)
    restore_all_software_hidden_windows();
  if (!restore_moves.empty())
    enqueue_batch_moves_async(std::move(restore_moves));
  for (HWND h : to_unpin)
    vd::unpin_window_async(h);

  if (target == MultiMonitorWorkspaceMode::Independent) {
    const auto live = enumerate_live_windows();
    const uint64_t now_ms = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_ws.mu);
    g_ws.model.reconcile(live, now_ms);
  } else if (target == MultiMonitorWorkspaceMode::PrimaryOnly) {
    sync_primary_only_secondary_pins();
  }

  if (changed) {
    g_print("[ws] workspace mode -> %s backend=%s (monitors=%d vd_ok=%d)\n",
            workspace_mode_to_string(target),
            workspace_backend_to_string(target_backend), mon_count,
            vd_ok ? 1 : 0);
    for (const auto& m : monitors) {
      emit_change(m.hmonitor, count_for_monitor(m.hmonitor),
                  active_for_monitor(m.hmonitor));
    }
  }
}

void on_ws_config_changed(void* data) {
  (void)data;
  const WinomeConfig& cfg = get_config();
  static bool initialized = false;
  static std::string last_mode;
  static bool last_sync_primary = false;
  if (initialized &&
      cfg.multi_monitor_workspace_mode == last_mode &&
      cfg.sync_windows_primary_display == last_sync_primary) {
    return;
  }
  initialized = true;
  last_mode = cfg.multi_monitor_workspace_mode;
  last_sync_primary = cfg.sync_windows_primary_display;
  apply_mode_transition();
}

// Handles native Windows virtual desktop switches:
//  - In Independent mode: if Windows jumped onto Parking Desktop 1 (e.g. user
//    clicked a tray icon or notification for a parked app), automatically
//    switch that app's monitor to its workspace and return Windows to Desktop 0.
//  - In PrimaryOnly / Span modes: forward updates to WINOME workspace listeners.
void on_native_vd_changed(int count, int active_index, void* data) {
  (void)data;
  if (g_ws.internal_vd_op.load(std::memory_order_acquire))
    return;

  MultiMonitorWorkspaceMode mode;
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    mode = g_ws.active_mode;
  }

  if (mode == MultiMonitorWorkspaceMode::Independent) {
    if (active_backend() == WorkspaceBackend::PureWinomeSoftware) {
      if (count >= 1 && !vd::is_circuit_breaker_tripped() &&
          !g_deferred_transition_queued.exchange(true, std::memory_order_acq_rel)) {
        g_idle_add(deferred_mode_transition_cb, nullptr);
      }
      return;
    }
    if (count < 2) {
      std::lock_guard<std::mutex> lk(g_ws.mu);
      g_ws.parking_desktop_ready = false;
    }
    if (active_index != IndependentWorkspaceModel::kLiveDesktop) {
      HWND fg = GetForegroundWindow();
      WindowPlacement wp{};
      bool found = false;
      std::vector<BatchMoveIntent> moves;
      int new_count = 2;
      int new_active = 0;
      {
        std::lock_guard<std::mutex> lk(g_ws.mu);
        found = (fg != nullptr) && g_ws.model.find_window(hwnd_key(fg), &wp);
        if (found) {
          moves = g_ws.model.switch_monitor(wp.monitor, wp.workspace,
                                            GetTickCount64());
          const auto st = g_ws.model.state_for(wp.monitor);
          new_count = st.count;
          new_active = st.active;
        }
      }
      if (!moves.empty())
        enqueue_batch_moves_async(std::move(moves));

      enqueue_native_switch_async(IndependentWorkspaceModel::kLiveDesktop);

      if (found) {
        g_print("[ws] auto-followed parked window %p -> mon=%p ws=%d\n",
                static_cast<void*>(fg),
                reinterpret_cast<void*>(wp.monitor), new_active);
        emit_change(reinterpret_cast<HMONITOR>(wp.monitor), new_count, new_active);
        if (IsWindow(fg)) {
          AllowSetForegroundWindow(ASFW_ANY);
          SetForegroundWindow(fg);
        }
      }
    }
    return;
  }

  if (mode == MultiMonitorWorkspaceMode::PrimaryOnly) {
    emit_change(monitor_manager_primary_monitor(), count, active_index);
    sync_primary_only_secondary_pins();
    return;
  }

  // Span mode: if VD COM just came online and single-/multi-monitor policy now
  // wants Independent (e.g. startup raced before VD connect, or Slideshow is
  // active on single-monitor), promote asynchronously outside the VD callback.
  {
    const MultiMonitorWorkspaceMode desired = resolve_effective_workspace_mode(
        parse_workspace_mode(get_config().multi_monitor_workspace_mode),
        g_ws.monitor_count, true, is_windows_slideshow_configured());
    if (desired != MultiMonitorWorkspaceMode::Span &&
        !g_deferred_transition_queued.exchange(true, std::memory_order_acq_rel)) {
      g_idle_add(deferred_mode_transition_cb, nullptr);
    }
  }

  // Span mode: notify all monitors (monitor == nullptr).
  emit_change(nullptr, count, active_index);
}

HMONITOR resolve_monitor(HMONITOR mon) {
  if (mon != nullptr)
    return mon;
  return monitor_manager_active_monitor();
}

}  // namespace

void init() {
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    if (g_ws.initialized)
      return;
    g_ws.initialized = true;
  }
  add_config_listener(on_ws_config_changed, nullptr);
  vd::add_change_listener(on_native_vd_changed, nullptr);
  apply_mode_transition();
}

void shutdown() {
  std::vector<BatchMoveIntent> restore_moves;
  std::vector<HWND> to_unpin;
  bool was_indep_native = false;
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    if (!g_ws.initialized)
      return;
    g_ws.initialized = false;
    stop_primary_only_timer_locked();
    g_ws.parking_desktop_ready = false;
    g_ws.cached_native_desktops.clear();
    was_indep_native =
        (g_ws.active_mode == MultiMonitorWorkspaceMode::Independent &&
         g_ws.active_backend == WorkspaceBackend::NativeCom);
    if (was_indep_native) {
      restore_moves = g_ws.model.build_restore_all_to_live_moves();
    }
    g_ws.model.clear();
    unpin_all_auto_pinned_locked(&to_unpin);
    g_ws.active_mode = MultiMonitorWorkspaceMode::Span;
    g_ws.active_mode_atomic.store(MultiMonitorWorkspaceMode::Span,
                                  std::memory_order_release);
    g_ws.active_backend = WorkspaceBackend::NativeCom;
    g_ws.active_backend_atomic.store(WorkspaceBackend::NativeCom,
                                     std::memory_order_release);
    g_ws.listeners.clear();
  }

  remove_config_listener(on_ws_config_changed, nullptr);
  vd::remove_change_listener(on_native_vd_changed, nullptr);
  stop_move_worker_and_drain();

  restore_all_software_hidden_windows();
  if (!restore_moves.empty()) {
    g_print("[ws] shutdown: restoring %zu parked windows to desktop 0\n",
            restore_moves.size());
    execute_batch_moves(restore_moves);
  }
  if (was_indep_native && vd::available() && vd::current_index() != 0)
    vd::switch_to(0);
  for (HWND h : to_unpin)
    vd::unpin_window(h);
}

void on_monitors_changed() {
  bool ready = false;
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    ready = g_ws.initialized;
  }
  if (ready)
    apply_mode_transition();
}

void on_wallpaper_mode_changed() {
  bool ready = false;
  int mon_count = 1;
  MultiMonitorWorkspaceMode cur_mode = MultiMonitorWorkspaceMode::Span;
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    ready = g_ws.initialized;
    mon_count = std::max(g_ws.monitor_count, 1);
    cur_mode = g_ws.active_mode;
  }
  if (!ready)
    return;
  // Fast zero-COM path: on normal slideshow ticks the mode is unchanged, so
  // never trigger synchronous VD probes or EnumWindows during wallpaper swaps.
  const MultiMonitorWorkspaceMode desired = resolve_effective_workspace_mode(
      parse_workspace_mode(get_config().multi_monitor_workspace_mode),
      mon_count, vd::cached_snapshot().valid || cur_mode == MultiMonitorWorkspaceMode::Independent,
      is_windows_slideshow_configured());
  if (desired != cur_mode)
    apply_mode_transition();
}

MultiMonitorWorkspaceMode effective_mode() {
  return g_ws.active_mode_atomic.load(std::memory_order_acquire);
}

WorkspaceBackend active_backend() {
  return g_ws.active_backend_atomic.load(std::memory_order_acquire);
}

bool is_independent_active() {
  return effective_mode() == MultiMonitorWorkspaceMode::Independent;
}

bool is_pure_winome_fallback_active() {
  return is_independent_active() &&
         active_backend() == WorkspaceBackend::PureWinomeSoftware;
}

bool is_software_hidden(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  std::lock_guard<std::mutex> lk(g_ws.mu);
  return g_ws.software_hidden_hwnds.find(hwnd) != g_ws.software_hidden_hwnds.end();
}

void on_vd_availability_changed() {
  bool ready = false;
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    ready = g_ws.initialized;
  }
  if (ready && !g_deferred_transition_queued.exchange(true, std::memory_order_acq_rel)) {
    g_idle_add(deferred_mode_transition_cb, nullptr);
  }
}

bool has_parked_windows() {
  std::lock_guard<std::mutex> lk(g_ws.mu);
  if (!g_ws.software_hidden_hwnds.empty())
    return true;
  if (g_ws.active_mode != MultiMonitorWorkspaceMode::Independent)
    return false;
  return !g_ws.model.build_restore_all_to_live_moves().empty();
}

void rescue_parked_windows_on_recovery() {
  const std::wstring sw_path = software_hidden_recovery_path();
  if (!sw_path.empty()) {
    HANDLE f = CreateFileW(sw_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
      LARGE_INTEGER sz{};
      std::string raw;
      if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 262144) {
        raw.resize(static_cast<size_t>(sz.QuadPart));
        DWORD got = 0;
        if (ReadFile(f, raw.data(), static_cast<DWORD>(sz.QuadPart), &got, nullptr))
          raw.resize(got);
        else
          raw.clear();
      }
      CloseHandle(f);
      const auto entries = parse_software_hidden_recovery(raw);
      size_t rescued = 0;
      for (const auto& kv : entries) {
        HWND h = reinterpret_cast<HWND>(kv.first);
        if (h == nullptr || !IsWindow(h))
          continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid == kv.second) {
          ShowWindowAsync(h, SW_SHOWNOACTIVATE);
          ++rescued;
        }
      }
      if (rescued > 0) {
        g_print("[ws] recovery: unhid %zu software-parked windows from previous crash\n",
                rescued);
      }
      DeleteFileW(sw_path.c_str());
    }
  }

  if (!vd::available())
    return;
  const int desktop_count = vd::count();
  if (desktop_count < 2)
    return;
  std::vector<HWND> all_windows;
  EnumWindows(
      [](HWND hwnd, LPARAM lp) -> BOOL {
        auto* out = reinterpret_cast<std::vector<HWND>*>(lp);
        if (hwnd == nullptr || !IsWindow(hwnd) || !IsWindowVisible(hwnd))
          return TRUE;
        const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((style & WS_CHILD) != 0 || (ex & WS_EX_TOOLWINDOW) != 0)
          return TRUE;
        if (GetWindow(hwnd, GW_OWNER) != nullptr &&
            (ex & WS_EX_APPWINDOW) == 0) {
          return TRUE;
        }
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0 || pid == GetCurrentProcessId())
          return TRUE;
        if (is_overview_default_blacklisted_hwnd(hwnd, true))
          return TRUE;
        out->push_back(hwnd);
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&all_windows));
  if (all_windows.empty())
    return;
  constexpr int kLive = IndependentWorkspaceModel::kLiveDesktop;
  constexpr int kPark = IndependentWorkspaceModel::kParkingDesktop;
  std::vector<vd::WindowMoveOp> stranded;
  for (HWND h : all_windows) {
    if (vd::window_desktop_index(h) == kPark)
      stranded.push_back(vd::WindowMoveOp{h, kLive});
  }
  if (!stranded.empty()) {
    g_print("[ws] recovery: rescuing %zu stranded windows from parking desktop\n",
            stranded.size());
    vd::move_windows_batch(stranded);
  }
  if (vd::current_index() == kPark)
    vd::switch_to(kLive);
}

int count_for_monitor(HMONITOR mon) {
  const MultiMonitorWorkspaceMode mode = effective_mode();
  mon = resolve_monitor(mon);
  if (mode == MultiMonitorWorkspaceMode::Independent) {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    g_ws.model.ensure_monitor(mon_key(mon));
    return g_ws.model.state_for(mon_key(mon)).count;
  }
  if (mode == MultiMonitorWorkspaceMode::PrimaryOnly &&
      mon != monitor_manager_primary_monitor()) {
    return 1;
  }
  const auto snap = vd::cached_snapshot();
  return snap.valid ? std::max(snap.count, 1) : std::max(vd::count(), 1);
}

int active_for_monitor(HMONITOR mon) {
  const MultiMonitorWorkspaceMode mode = effective_mode();
  mon = resolve_monitor(mon);
  if (mode == MultiMonitorWorkspaceMode::Independent) {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    g_ws.model.ensure_monitor(mon_key(mon));
    return g_ws.model.state_for(mon_key(mon)).active;
  }
  if (mode == MultiMonitorWorkspaceMode::PrimaryOnly &&
      mon != monitor_manager_primary_monitor()) {
    return 0;
  }
  const auto snap = vd::cached_snapshot();
  const int idx = snap.valid ? snap.active_index : vd::current_index();
  return idx >= 0 ? idx : 0;
}

std::vector<vd::DesktopInfo> desktops_for_monitor(HMONITOR mon) {
  const MultiMonitorWorkspaceMode mode = effective_mode();
  mon = resolve_monitor(mon);
  if (mode == MultiMonitorWorkspaceMode::Independent) {
    const int n = count_for_monitor(mon);
    std::vector<vd::DesktopInfo> native;
    {
      std::lock_guard<std::mutex> lk(g_ws.mu);
      native = g_ws.cached_native_desktops;
    }
    std::vector<vd::DesktopInfo> out;
    out.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
      vd::DesktopInfo di{};
      di.index = i;
      if (static_cast<size_t>(i) < native.size()) {
        // Reuse cached real Windows virtual desktop GUIDs (zero main-thread COM
        // RPCs) so per-desktop wallpaper entries resolve without stalling UI.
        di.id = native[static_cast<size_t>(i)].id;
      } else {
        di.id.Data1 = static_cast<unsigned long>(i + 1);
        di.id.Data2 = static_cast<unsigned short>(mon_key(mon) & 0xFFFFu);
      }
      out.push_back(di);
    }
    return out;
  }
  if (mode == MultiMonitorWorkspaceMode::PrimaryOnly &&
      mon != monitor_manager_primary_monitor()) {
    vd::DesktopInfo di{};
    di.index = 0;
    return {di};
  }
  return vd::desktops();
}

bool switch_to(HMONITOR mon, int target_index, HWND promote_hwnd) {
  const MultiMonitorWorkspaceMode mode = effective_mode();
  mon = resolve_monitor(mon);

  if (mode == MultiMonitorWorkspaceMode::Independent) {
    if (!is_pure_winome_fallback_active() && !ensure_parking_desktop_ready()) {
      std::lock_guard<std::mutex> lk(g_ws.mu);
      g_ws.active_backend = WorkspaceBackend::PureWinomeSoftware;
      g_ws.active_backend_atomic.store(WorkspaceBackend::PureWinomeSoftware,
                                       std::memory_order_release);
      g_print("[ws] switch_to: parking desktop unavailable -> Pure WINOME software engine\n");
    }
    const auto live = enumerate_live_windows();
    std::unordered_map<uintptr_t, int> z_ranks;
    z_ranks.reserve(live.size());
    for (size_t i = 0; i < live.size(); ++i)
      z_ranks[live[i].hwnd] = static_cast<int>(i);
    const uint64_t now_ms = GetTickCount64();
    std::vector<BatchMoveIntent> moves;
    MonitorWorkspaceState st{};
    int old_active = 0;
    {
      std::lock_guard<std::mutex> lk(g_ws.mu);
      g_ws.model.reconcile(live, now_ms);
      g_ws.model.ensure_monitor(mon_key(mon));
      old_active = g_ws.model.state_for(mon_key(mon)).active;
      moves = g_ws.model.switch_monitor(
          mon_key(mon), target_index, now_ms, &z_ranks,
          reinterpret_cast<uintptr_t>(promote_hwnd));
      if (!g_ws.defer_dynamic_prune.load(std::memory_order_acquire))
        g_ws.model.sync_dynamic(mon_key(mon));
      st = g_ws.model.state_for(mon_key(mon));
    }
    if (st.active == old_active && moves.empty())
      return false;
    const size_t move_count = moves.size();
    enqueue_batch_moves_async(std::move(moves));
    schedule_post_switch_taskbar_rehide();
    g_print("[ws] independent switch mon=%p %d -> %d (count=%d moves=%zu)\n",
            static_cast<void*>(mon), old_active, st.active, st.count,
            move_count);
    emit_change(mon, st.count, st.active);
    return true;
  }

  if (mode == MultiMonitorWorkspaceMode::PrimaryOnly &&
      mon != monitor_manager_primary_monitor()) {
    return false;
  }

  return vd::switch_to(target_index);
}

bool switch_to_async(HMONITOR mon, int target_index) {
  const MultiMonitorWorkspaceMode mode = effective_mode();
  mon = resolve_monitor(mon);
  if (mode == MultiMonitorWorkspaceMode::Independent)
    return switch_to(mon, target_index, nullptr);
  if (mode == MultiMonitorWorkspaceMode::PrimaryOnly &&
      mon != monitor_manager_primary_monitor()) {
    return false;
  }
  if (target_index < 0)
    return false;
  enqueue_native_switch_async(target_index);
  return true;
}

bool create_workspace(HMONITOR mon) {
  const MultiMonitorWorkspaceMode mode = effective_mode();
  mon = resolve_monitor(mon);
  if (mode == MultiMonitorWorkspaceMode::Independent) {
    MonitorWorkspaceState st{};
    {
      std::lock_guard<std::mutex> lk(g_ws.mu);
      g_ws.model.create_workspace(mon_key(mon));
      st = g_ws.model.state_for(mon_key(mon));
    }
    emit_change(mon, st.count, st.active);
    return true;
  }
  if (mode == MultiMonitorWorkspaceMode::PrimaryOnly &&
      mon != monitor_manager_primary_monitor()) {
    return false;
  }
  return vd::create_desktop();
}

int insert_workspace(HMONITOR mon, int insert_index) {
  const MultiMonitorWorkspaceMode mode = effective_mode();
  mon = resolve_monitor(mon);
  if (mode == MultiMonitorWorkspaceMode::Independent) {
    int inserted = -1;
    MonitorWorkspaceState st{};
    {
      std::lock_guard<std::mutex> lk(g_ws.mu);
      inserted = g_ws.model.insert_workspace(mon_key(mon), insert_index);
      st = g_ws.model.state_for(mon_key(mon));
    }
    emit_change(mon, st.count, st.active);
    return inserted;
  }
  if (mode == MultiMonitorWorkspaceMode::PrimaryOnly &&
      mon != monitor_manager_primary_monitor()) {
    return -1;
  }
  if (!vd::create_desktop())
    return -1;
  const int n = vd::count();
  return n > 0 ? (n - 1) : -1;
}

bool remove_workspace(HMONITOR mon, int index) {
  const MultiMonitorWorkspaceMode mode = effective_mode();
  mon = resolve_monitor(mon);
  if (mode == MultiMonitorWorkspaceMode::Independent) {
    std::vector<BatchMoveIntent> moves;
    MonitorWorkspaceState st{};
    {
      std::lock_guard<std::mutex> lk(g_ws.mu);
      moves = g_ws.model.remove_workspace(mon_key(mon), index);
      g_ws.model.sync_dynamic(mon_key(mon));
      st = g_ws.model.state_for(mon_key(mon));
    }
    execute_batch_moves(moves);
    emit_change(mon, st.count, st.active);
    return true;
  }
  if (mode == MultiMonitorWorkspaceMode::PrimaryOnly &&
      mon != monitor_manager_primary_monitor()) {
    return false;
  }
  return vd::remove_desktop(index);
}

int window_workspace(HWND hwnd, HMONITOR mon_hint) {
  if (hwnd == nullptr)
    return -1;
  const MultiMonitorWorkspaceMode mode = effective_mode();
  if (mode == MultiMonitorWorkspaceMode::Independent) {
    HMONITOR m = mon_hint != nullptr ? mon_hint : monitor_of_window(hwnd);
    std::lock_guard<std::mutex> lk(g_ws.mu);
    return g_ws.model.window_workspace(hwnd_key(hwnd), mon_key(m));
  }
  if (mode == MultiMonitorWorkspaceMode::PrimaryOnly) {
    HMONITOR m = mon_hint != nullptr ? mon_hint : monitor_of_window(hwnd);
    if (m != monitor_manager_primary_monitor())
      return 0;
  }
  return vd::window_desktop_index(hwnd);
}

bool window_on_active_workspace(HWND hwnd, HMONITOR mon_hint) {
  if (hwnd == nullptr)
    return false;
  const MultiMonitorWorkspaceMode mode = effective_mode();
  if (mode == MultiMonitorWorkspaceMode::Independent) {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    if (g_ws.model.is_sticky(hwnd_key(hwnd)))
      return true;
    WindowPlacement wp{};
    if (!g_ws.model.find_window(hwnd_key(hwnd), &wp))
      return true;
    return wp.workspace == g_ws.model.state_for(wp.monitor).active;
  }
  if (mode == MultiMonitorWorkspaceMode::PrimaryOnly) {
    HMONITOR m = mon_hint != nullptr ? mon_hint : monitor_of_window(hwnd);
    if (m != monitor_manager_primary_monitor())
      return true;
  }
  return vd::window_on_current(hwnd);
}

bool move_window_to_workspace(HWND hwnd, HMONITOR mon, int target_index) {
  if (hwnd == nullptr || target_index < 0)
    return false;
  const MultiMonitorWorkspaceMode mode = effective_mode();
  mon = resolve_monitor(mon != nullptr ? mon : monitor_of_window(hwnd));

  if (mode == MultiMonitorWorkspaceMode::Independent) {
    if (!is_pure_winome_fallback_active() && !ensure_parking_desktop_ready()) {
      std::lock_guard<std::mutex> lk(g_ws.mu);
      g_ws.active_backend = WorkspaceBackend::PureWinomeSoftware;
      g_ws.active_backend_atomic.store(WorkspaceBackend::PureWinomeSoftware,
                                       std::memory_order_release);
      g_print("[ws] move_window: parking desktop unavailable -> Pure WINOME software engine\n");
    }
    const auto live = enumerate_live_windows();
    std::vector<BatchMoveIntent> moves;
    MonitorWorkspaceState st{};
    HMONITOR prev_mon = nullptr;
    MonitorWorkspaceState prev_st{};
    {
      std::lock_guard<std::mutex> lk(g_ws.mu);
      WindowPlacement wp{};
      if (g_ws.model.find_window(hwnd_key(hwnd), &wp))
        prev_mon = reinterpret_cast<HMONITOR>(wp.monitor);
      g_ws.model.reconcile(live, GetTickCount64());
      moves = g_ws.model.move_window(hwnd_key(hwnd), mon_key(mon), target_index,
                                     GetTickCount64());
      st = g_ws.model.state_for(mon_key(mon));
      if (prev_mon != nullptr && prev_mon != mon) {
        g_ws.model.sync_dynamic(mon_key(prev_mon));
        prev_st = g_ws.model.state_for(mon_key(prev_mon));
      }
    }
    enqueue_batch_moves_async(std::move(moves));
    emit_change(mon, st.count, st.active);
    if (prev_mon != nullptr && prev_mon != mon)
      emit_change(prev_mon, prev_st.count, prev_st.active);
    return true;
  }

  if (mode == MultiMonitorWorkspaceMode::PrimaryOnly) {
    if (mon != monitor_manager_primary_monitor()) {
      std::lock_guard<std::mutex> lk(g_ws.mu);
      g_ws.auto_pinned_secondary.insert(hwnd);
      vd::pin_window_async(hwnd);
      return true;
    }
    bool need_unpin = false;
    {
      std::lock_guard<std::mutex> lk(g_ws.mu);
      need_unpin = (g_ws.auto_pinned_secondary.erase(hwnd) > 0);
    }
    if (need_unpin)
      vd::unpin_window_async(hwnd);
    return vd::move_window_to_desktop(hwnd, target_index);
  }
  return vd::move_window_to_desktop(hwnd, target_index);
}

bool window_belongs_to_monitor(HWND hwnd, HMONITOR mon) {
  if (hwnd == nullptr || mon == nullptr)
    return true;
  if (effective_mode() == MultiMonitorWorkspaceMode::Independent) {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    WindowPlacement wp{};
    if (g_ws.model.find_window(hwnd_key(hwnd), &wp) && wp.monitor != 0)
      return wp.monitor == mon_key(mon);
  }
  HMONITOR cur_mon = monitor_of_window(hwnd);
  return cur_mon == nullptr || cur_mon == mon;
}

HMONITOR window_model_monitor(HWND hwnd) {
  if (hwnd == nullptr)
    return nullptr;
  if (effective_mode() != MultiMonitorWorkspaceMode::Independent)
    return nullptr;
  std::lock_guard<std::mutex> lk(g_ws.mu);
  WindowPlacement wp{};
  if (g_ws.model.find_window(hwnd_key(hwnd), &wp) && wp.monitor != 0)
    return reinterpret_cast<HMONITOR>(wp.monitor);
  return nullptr;
}

bool is_window_in_move_grace(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  std::lock_guard<std::mutex> lk(g_ws.mu);
  return g_ws.model.is_in_move_grace(hwnd_key(hwnd), GetTickCount64());
}

void set_defer_dynamic_prune(bool defer) {
  g_ws.defer_dynamic_prune.store(defer, std::memory_order_release);
}

bool is_defer_dynamic_prune() {
  return g_ws.defer_dynamic_prune.load(std::memory_order_acquire);
}

bool transfer_window_to_monitor_workspace(HWND hwnd,
                                          HMONITOR dst_mon,
                                          int dst_ws,
                                          POINT drop_pt,
                                          bool use_drop_point) {
  if (hwnd == nullptr || !IsWindow(hwnd) || dst_mon == nullptr)
    return false;
  // Never issue Win32 placement/show calls on a hung window from the GTK UI
  // thread — synchronous window messages would freeze WINOME (Item 37).
  if (IsHungAppWindow(hwnd) != FALSE) {
    g_print("[ws] skip cross-monitor transfer for hung hwnd=%p\n",
            static_cast<void*>(hwnd));
    return false;
  }

  MONITORINFO dst_mi{};
  dst_mi.cbSize = sizeof(dst_mi);
  if (!GetMonitorInfoW(dst_mon, &dst_mi))
    return false;

  RECT dst_work = dst_mi.rcWork;
  HWND dst_panel = monitor_manager_panel_for_monitor(dst_mon);
  if (dst_panel != nullptr && IsWindowVisible(dst_panel)) {
    RECT pr{};
    if (GetWindowRect(dst_panel, &pr) && pr.bottom > dst_work.top)
      dst_work.top = pr.bottom;
  }

  HMONITOR src_mon = monitor_of_window(hwnd);
  const bool cross_mon = (src_mon != dst_mon);
  if (cross_mon) {
    MONITORINFO src_mi{};
    src_mi.cbSize = sizeof(src_mi);
    RECT src_mon_rect = dst_mi.rcMonitor;
    if (src_mon != nullptr && GetMonitorInfoW(src_mon, &src_mi))
      src_mon_rect = src_mi.rcMonitor;

    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    const bool have_wp = GetWindowPlacement(hwnd, &wp) != FALSE;
    const bool was_iconic = IsIconic(hwnd) != FALSE;
    const bool was_zoomed = IsZoomed(hwnd) != FALSE;

    RECT src_win{};
    if (was_iconic || was_zoomed) {
      if (have_wp)
        src_win = wp.rcNormalPosition;
      else
        GetWindowRect(hwnd, &src_win);
    } else if (!GetWindowRect(hwnd, &src_win)) {
      src_win = RECT{0, 0, 960, 640};
    }

    const RECT dst_rect = compute_cross_monitor_window_rect(
        src_win, src_mon_rect, dst_work, drop_pt, use_drop_point);

    if (was_iconic && have_wp) {
      wp.rcNormalPosition = dst_rect;
      wp.flags |= WPF_ASYNCWINDOWPLACEMENT;
      SetWindowPlacement(hwnd, &wp);
    } else if (was_zoomed) {
      // Non-blocking restore -> move -> re-maximize sequence so a slow or
      // suddenly hung app can never stall the GTK main thread (Item 37).
      ShowWindowAsync(hwnd, SW_RESTORE);
      SetWindowPos(hwnd, nullptr, dst_rect.left, dst_rect.top,
                   dst_rect.right - dst_rect.left,
                   dst_rect.bottom - dst_rect.top,
                   SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
      g_timeout_add(
          75,
          [](gpointer ud) -> gboolean {
            HWND target = static_cast<HWND>(ud);
            if (target != nullptr && IsWindow(target) &&
                !IsHungAppWindow(target) && !IsIconic(target)) {
              ShowWindowAsync(target, SW_MAXIMIZE);
            }
            return G_SOURCE_REMOVE;
          },
          hwnd);
    } else {
      SetWindowPos(hwnd, nullptr, dst_rect.left, dst_rect.top,
                   dst_rect.right - dst_rect.left,
                   dst_rect.bottom - dst_rect.top,
                   SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    }
  } else if (!IsIconic(hwnd) && !IsZoomed(hwnd)) {
    // If Windows already dragged >50% of a live window onto dst_mon, ensure
    // it does not remain overhanging outside dst_work (e.g. onto the source
    // monitor or underneath the top panel).
    RECT cur{};
    if (GetWindowRect(hwnd, &cur)) {
      const bool overhangs =
          cur.left < dst_work.left || cur.top < dst_work.top ||
          cur.right > dst_work.right || cur.bottom > dst_work.bottom;
      if (overhangs) {
        const RECT clamped = compute_cross_monitor_window_rect(
            cur, dst_mi.rcMonitor, dst_work, drop_pt, use_drop_point);
        SetWindowPos(hwnd, nullptr, clamped.left, clamped.top,
                     clamped.right - clamped.left,
                     clamped.bottom - clamped.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
      }
    }
  }

  const int target_ws =
      (dst_ws >= 0) ? dst_ws : active_for_monitor(dst_mon);
  bool ok = move_window_to_workspace(hwnd, dst_mon, target_ws);
  if (!ok && cross_mon) {
    // Even if native VD move wasn't needed (e.g. same native desktop in Span),
    // the cross-monitor reposition itself succeeded.
    ok = true;
  }
  g_print("[ws] transfer hwnd=%p mon %p -> %p ws=%d (drop=%ld,%ld ok=%d)\n",
          static_cast<void*>(hwnd), static_cast<void*>(src_mon),
          static_cast<void*>(dst_mon), target_ws, drop_pt.x, drop_pt.y,
          ok ? 1 : 0);
  return ok;
}

bool sync_dynamic_workspaces(HMONITOR mon) {
  const MultiMonitorWorkspaceMode mode = effective_mode();
  mon = resolve_monitor(mon);
  if (mode == MultiMonitorWorkspaceMode::Independent) {
    const auto live = enumerate_live_windows();
    bool changed = false;
    MonitorWorkspaceState st{};
    {
      std::lock_guard<std::mutex> lk(g_ws.mu);
      g_ws.model.reconcile(live, GetTickCount64());
      changed = g_ws.model.sync_dynamic(mon_key(mon));
      st = g_ws.model.state_for(mon_key(mon));
    }
    if (changed)
      emit_change(mon, st.count, st.active);
    return changed;
  }
  return false;
}

bool sync_dynamic_workspaces_all() {
  const MultiMonitorWorkspaceMode mode = effective_mode();
  if (mode != MultiMonitorWorkspaceMode::Independent)
    return false;
  const auto monitors = enumerate_monitors();
  const auto live = enumerate_live_windows();
  struct PendingEmit {
    HMONITOR mon;
    int count;
    int active;
  };
  std::vector<PendingEmit> emits;
  bool any_changed = false;
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    g_ws.model.reconcile(live, GetTickCount64());
    for (const auto& m : monitors) {
      if (g_ws.model.sync_dynamic(mon_key(m.hmonitor))) {
        any_changed = true;
        const auto st = g_ws.model.state_for(mon_key(m.hmonitor));
        emits.push_back(PendingEmit{m.hmonitor, st.count, st.active});
      }
    }
  }
  for (const auto& e : emits)
    emit_change(e.mon, e.count, e.active);
  return any_changed;
}

bool can_manage_workspaces() {
  if (is_independent_active())
    return true;
  return vd::vtable_slots_for_build(vd::windows_build_number())
      .can_manage_desktops;
}

void add_change_listener(WorkspaceChangedCallback cb, void* user_data) {
  if (cb == nullptr)
    return;
  {
    std::lock_guard<std::mutex> lk(g_ws.mu);
    for (const auto& e : g_ws.listeners) {
      if (e.cb == cb && e.user_data == user_data)
        return;
    }
    g_ws.listeners.push_back(ListenerEntry{cb, user_data});
  }
}

void remove_change_listener(WorkspaceChangedCallback cb, void* user_data) {
  std::lock_guard<std::mutex> lk(g_ws.mu);
  g_ws.listeners.erase(
      std::remove_if(g_ws.listeners.begin(), g_ws.listeners.end(),
                     [cb, user_data](const ListenerEntry& e) {
                       return e.cb == cb && e.user_data == user_data;
                     }),
      g_ws.listeners.end());
}

}  // namespace ws
}  // namespace winome
