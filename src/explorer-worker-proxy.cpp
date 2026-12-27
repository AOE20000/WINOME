// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shell-side proxy for the out-of-process "explorer" worker domain.
// Implements virtual-desktop.h and systray.h with zero COM/UIA inside winome.exe.

#include "explorer-worker-proxy.h"
#include "fullscreen-watcher.h"

#include "fullscreen-watcher.h"
#include "monitor-manager.h"
#include "native-taskbar.h"
#include "perf-metrics.h"
#include "systray.h"
#include "tray-host.h"
#include "virtual-desktop.h"
#include "worker-protocol.h"
#include "worker-shm.h"
#include "worker-supervisor.h"

#include <gtk/gtk.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace winome {
namespace {

struct VdListenerEntry {
  vd::DesktopChangedCallback cb = nullptr;
  void* user_data = nullptr;
};

struct TrayListenerEntry {
  SystrayChangedCallback cb = nullptr;
  void* user_data = nullptr;
};

struct ExplorerCache {
  std::mutex mu;
  bool initialized = false;

  // Virtual Desktop cached state (0ms read on GTK main thread).
  vd::DesktopSnapshot vd_snap{1, 0, false};
  std::vector<vd::DesktopInfo> vd_desktops;
  std::vector<VdListenerEntry> vd_listeners;
  std::atomic<bool> vd_idle_queued{false};

  // Systray cached state + SHM reader for RGBA icon blobs.
  std::vector<TrayIconEntry> tray_items;
  std::vector<TrayListenerEntry> tray_listeners;
  std::atomic<bool> tray_idle_queued{false};
  std::string tray_shm_name;
  WorkerShmDoubleBuffer tray_shm_reader;
  uint64_t tray_shm_seq = 0;

  WorkerDomainClient client;
};

ExplorerCache& ecache() {
  static ExplorerCache c;
  return c;
}

bool parse_guid_hex(const std::string& s, GUID* out) {
  if (out == nullptr)
    return false;
  *out = GUID{};
  unsigned long d1 = 0;
  unsigned int d2 = 0, d3 = 0;
  unsigned int b[8] = {};
  if (std::sscanf(s.c_str(),
                  "%8lx-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x",
                  &d1, &d2, &d3, &b[0], &b[1], &b[2], &b[3], &b[4], &b[5],
                  &b[6], &b[7]) != 11) {
    return false;
  }
  out->Data1 = static_cast<unsigned long>(d1);
  out->Data2 = static_cast<unsigned short>(d2);
  out->Data3 = static_cast<unsigned short>(d3);
  for (int i = 0; i < 8; ++i)
    out->Data4[i] = static_cast<unsigned char>(b[i]);
  return true;
}

std::vector<vd::DesktopInfo> parse_desktops_array(const std::string& arr_raw) {
  std::vector<vd::DesktopInfo> out;
  std::vector<std::string> items;
  if (!worker_json_split_array(arr_raw, &items))
    return out;
  out.reserve(items.size());
  for (const auto& item : items) {
    int64_t idx = 0;
    std::string gstr;
    (void)worker_json_get_int64(item, "index", &idx);
    (void)worker_json_get_string(item, "guid", &gstr);
    vd::DesktopInfo info{};
    info.index = static_cast<int>(idx);
    (void)parse_guid_hex(gstr, &info.id);
    out.push_back(info);
  }
  return out;
}

std::wstring utf8_to_wide_local(const std::string& s) {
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

gboolean idle_fire_vd_listeners(gpointer) {
  auto& c = ecache();
  c.vd_idle_queued.store(false, std::memory_order_release);
  vd::DesktopSnapshot snap{};
  std::vector<VdListenerEntry> copy;
  {
    std::lock_guard<std::mutex> lk(c.mu);
    snap = c.vd_snap;
    copy = c.vd_listeners;
  }
  for (const auto& e : copy) {
    if (e.cb != nullptr)
      e.cb(snap.count, snap.active_index, e.user_data);
  }
  return G_SOURCE_REMOVE;
}

gboolean idle_fire_tray_listeners(gpointer) {
  auto& c = ecache();
  c.tray_idle_queued.store(false, std::memory_order_release);
  std::vector<TrayListenerEntry> copy;
  {
    std::lock_guard<std::mutex> lk(c.mu);
    copy = c.tray_listeners;
  }
  for (const auto& e : copy) {
    if (e.cb != nullptr)
      e.cb(e.user_data);
  }
  return G_SOURCE_REMOVE;
}

void queue_vd_listeners() {
  auto& c = ecache();
  bool expected = false;
  if (c.vd_idle_queued.compare_exchange_strong(expected, true,
                                               std::memory_order_acq_rel)) {
    g_idle_add(idle_fire_vd_listeners, nullptr);
  }
}

void queue_tray_listeners() {
  auto& c = ecache();
  bool expected = false;
  if (c.tray_idle_queued.compare_exchange_strong(expected, true,
                                                 std::memory_order_acq_rel)) {
    g_idle_add(idle_fire_tray_listeners, nullptr);
  }
}

void apply_vd_snapshot_event(const std::string& data) {
  bool valid = false;
  int64_t count = 1, active = 0;
  (void)worker_json_get_bool(data, "valid", &valid);
  (void)worker_json_get_int64(data, "count", &count);
  (void)worker_json_get_int64(data, "active", &active);
  std::string arr_raw;
  std::vector<vd::DesktopInfo> dlist;
  if (worker_json_get_raw(data, "desktops", &arr_raw))
    dlist = parse_desktops_array(arr_raw);

  bool changed = false;
  {
    auto& c = ecache();
    std::lock_guard<std::mutex> lk(c.mu);
    changed = (c.vd_snap.valid != valid ||
               c.vd_snap.count != static_cast<int>(count) ||
               c.vd_snap.active_index != static_cast<int>(active));
    c.vd_snap.valid = valid;
    c.vd_snap.count = std::max(1, static_cast<int>(count));
    c.vd_snap.active_index = static_cast<int>(active);
    if (!dlist.empty() || !valid)
      c.vd_desktops = std::move(dlist);
  }
  if (changed)
    queue_vd_listeners();
}

void apply_systray_event(const std::string& data) {
  std::string shm_name;
  uint64_t shm_seq = 0;
  (void)worker_json_get_string(data, "shm_name", &shm_name);
  (void)worker_json_get_uint64(data, "shm_seq", &shm_seq);

  WorkerShmFrame shm_frame;
  bool have_shm = false;
  {
    auto& c = ecache();
    std::lock_guard<std::mutex> lk(c.mu);
    if (!shm_name.empty() && shm_seq > 0) {
      if (c.tray_shm_name != shm_name || !c.tray_shm_reader.is_open()) {
        c.tray_shm_reader.close();
        if (c.tray_shm_reader.open_read_only(utf8_to_wide_local(shm_name))) {
          c.tray_shm_name = shm_name;
          c.tray_shm_seq = 0;
        }
      }
      if (c.tray_shm_reader.is_open()) {
        uint64_t dummy_seq = 0;
        have_shm = c.tray_shm_reader.read(&shm_frame, &dummy_seq, nullptr);
        c.tray_shm_seq = shm_frame.seq;
      }
    }
  }

  std::vector<TrayIconEntry> parsed;
  std::string arr_raw;
  if (worker_json_get_raw(data, "items", &arr_raw)) {
    std::vector<std::string> items;
    if (worker_json_split_array(arr_raw, &items)) {
      parsed.reserve(items.size());
      for (const auto& item : items) {
        TrayIconEntry e{};
        uint64_t id = 0, target = 0, cb_msg = 0, u_id = 0, ver = 0;
        uint64_t px_off = 0, px_len = 0;
        int64_t surf = 0, iw = 0, ih = 0;
        bool is_uia = false;
        (void)worker_json_get_uint64(item, "id", &id);
        (void)worker_json_get_string(item, "title", &e.title);
        (void)worker_json_get_string(item, "app_hint", &e.app_hint);
        (void)worker_json_get_bool(item, "is_uia", &is_uia);
        (void)worker_json_get_int64(item, "surface", &surf);
        (void)worker_json_get_uint64(item, "target_hwnd", &target);
        (void)worker_json_get_uint64(item, "callback_msg", &cb_msg);
        (void)worker_json_get_uint64(item, "u_id", &u_id);
        (void)worker_json_get_uint64(item, "version", &ver);
        (void)worker_json_get_int64(item, "icon_w", &iw);
        (void)worker_json_get_int64(item, "icon_h", &ih);
        (void)worker_json_get_uint64(item, "px_off", &px_off);
        (void)worker_json_get_uint64(item, "px_len", &px_len);

        e.id = id;
        e.is_uia = is_uia;
        e.surface = static_cast<TraySurface>(surf);
        e.target_hwnd = static_cast<uintptr_t>(target);
        e.callback_msg = static_cast<uint32_t>(cb_msg);
        e.u_id = static_cast<uint32_t>(u_id);
        e.version = static_cast<uint32_t>(ver);
        e.icon_width = static_cast<int>(iw);
        e.icon_height = static_cast<int>(ih);

        if (have_shm && px_len > 0 &&
            px_off + px_len <= shm_frame.bytes.size()) {
          e.rgba_pixels.assign(
              shm_frame.bytes.begin() + static_cast<ptrdiff_t>(px_off),
              shm_frame.bytes.begin() +
                  static_cast<ptrdiff_t>(px_off + px_len));
        }
        parsed.push_back(std::move(e));
      }
    }
  }

  {
    auto& c = ecache();
    std::lock_guard<std::mutex> lk(c.mu);
    c.tray_items = std::move(parsed);
  }
  queue_tray_listeners();
}

gboolean idle_reassert_workarea_after_tray_op(gpointer) {
  reassert_panel_workarea_now();
  return G_SOURCE_REMOVE;
}

void apply_explorer_taskbar_op(const std::string& data) {
  std::string op;
  if (!worker_json_get_string(data, "op", &op))
    return;
  if (op == "suspend") {
    uint64_t ms = 0;
    if (worker_json_get_uint64(data, "ms", &ms)) {
      NativeTaskbar::suspend_keeper_ms(static_cast<DWORD>(ms));
      if (ms == 0) {
        // Tray probe/action finished: ensure Shell_TrayWnd is re-hidden
        // without tripping rapid-rehide CloakOnly fallback, and promptly
        // restore workarea if Explorer transiently reset it to (0,0,W,H).
        if (!NativeTaskbar::is_tray_overflow_open())
          NativeTaskbar::request_rehide_async(nullptr, false, false);
        g_idle_add(idle_reassert_workarea_after_tray_op, nullptr);
      }
    }
  } else if (op == "cloak") {
    bool cloaked = false;
    if (worker_json_get_bool(data, "cloaked", &cloaked))
      NativeTaskbar::set_primary_cloaked(cloaked);
  }
}

void apply_explorer_capability_event(const std::string& data) {
  int64_t id = -1, st = 0;
  std::string detail;
  if (!worker_json_get_int64(data, "id", &id) ||
      !worker_json_get_int64(data, "state", &st)) {
    return;
  }
  (void)worker_json_get_string(data, "detail", &detail);
  if (id >= 0 && id < static_cast<int64_t>(SubsystemId::Count) && st >= 0 &&
      st <= static_cast<int64_t>(CapabilityState::Tripped)) {
    const auto sub = static_cast<SubsystemId>(id);
    const auto state = static_cast<CapabilityState>(st);
    capability_set(sub, state, detail);
    if (sub == SubsystemId::VirtualDesktop) {
      if (state == CapabilityState::Tripped ||
          state == CapabilityState::Degraded) {
        auto& c = ecache();
        std::lock_guard<std::mutex> lk(c.mu);
        c.vd_snap.valid = false;
      }
      queue_vd_listeners();
    }
  }
}

void on_explorer_worker_event(const std::string& ev, const std::string& data) {
  if (ev == "explorer.vd_snapshot") {
    apply_vd_snapshot_event(data);
  } else if (ev == "explorer.systray") {
    apply_systray_event(data);
  } else if (ev == "explorer.taskbar_op") {
    apply_explorer_taskbar_op(data);
  } else if (ev == "system.capability") {
    apply_explorer_capability_event(data);
  }
}

void on_explorer_worker_state(WorkerState st, const std::string& detail) {
  if (st == WorkerState::Tripped) {
    capability_set(SubsystemId::VirtualDesktop, CapabilityState::Tripped,
                   "explorer worker tripped: " + detail);
    capability_set(SubsystemId::SysTray, CapabilityState::Tripped,
                   "explorer worker tripped: " + detail);
    {
      auto& c = ecache();
      std::lock_guard<std::mutex> lk(c.mu);
      c.vd_snap.valid = false;
    }
    queue_vd_listeners();
  } else if (st == WorkerState::Restarting) {
    g_print("[worker] explorer restarting (%s)\n", detail.c_str());
    auto& c = ecache();
    std::lock_guard<std::mutex> lk(c.mu);
    c.tray_shm_reader.close();
    c.tray_shm_name.clear();
  }
}

std::string lower_ascii_str(const std::string& s) {
  std::string out = s;
  for (char& ch : out)
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return out;
}

bool contains_any_str(const std::string& hay,
                      const char* const* needles,
                      size_t n) {
  for (size_t i = 0; i < n; ++i) {
    if (hay.find(needles[i]) != std::string::npos)
      return true;
  }
  return false;
}

}  // namespace

// --- Lifecycle ---------------------------------------------------------------

void explorer_worker_init() {
  auto& c = ecache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    if (c.initialized)
      return;
    c.initialized = true;
  }

  WorkerDomainConfig cfg;
  cfg.domain = "explorer";
  cfg.expose_shared_service = true;
  cfg.max_memory_mb = 96;
  cfg.heartbeat_interval_ms = 2000;
  cfg.heartbeat_timeout_ms = 3000;
  cfg.max_missed_heartbeats = 4;
  cfg.connect_timeout_ms = 8000;
  cfg.crash_trip_threshold = 3;
  cfg.crash_trip_window_ms = 60000;
  cfg.trip_cooldown_ms = 30000;
  cfg.on_event = on_explorer_worker_event;
  cfg.on_state_changed = on_explorer_worker_state;
  c.client.start(cfg);
}

void explorer_worker_shutdown() {
  auto& c = ecache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    if (!c.initialized)
      return;
    c.initialized = false;
    c.vd_listeners.clear();
    c.tray_listeners.clear();
    c.tray_shm_reader.close();
    c.tray_shm_name.clear();
  }
  c.client.stop();
}

// --- virtual-desktop.h proxy implementation ----------------------------------

namespace vd {

VtableProfile vtable_slots_for_build(uint32_t build_number) {
  VtableProfile p;
  if (build_number >= 26100) {
    p.move_view_to_desktop = 4;
    p.create_desktop = 11;
    p.move_desktop = 12;
    p.remove_desktop = 13;
    p.can_manage_desktops = true;
  } else if (build_number >= 22621) {
    p.move_view_to_desktop = 4;
    p.create_desktop = 10;
    p.move_desktop = 11;
    p.remove_desktop = 12;
    p.can_manage_desktops = true;
  }
  return p;
}

uint32_t windows_build_number(void) {
  using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOEXW*);
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (ntdll == nullptr)
    return 0;
  auto fn = reinterpret_cast<RtlGetVersionFn>(
      reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")));
  if (fn == nullptr)
    return 0;
  OSVERSIONINFOEXW vi{};
  vi.dwOSVersionInfoSize = sizeof(vi);
  if (fn(&vi) != 0)
    return 0;
  return static_cast<uint32_t>(vi.dwBuildNumber);
}

bool available(void) {
  auto& c = ecache();
  std::lock_guard<std::mutex> lk(c.mu);
  return c.vd_snap.valid && c.vd_snap.count >= 1;
}

int count(void) {
  auto& c = ecache();
  std::lock_guard<std::mutex> lk(c.mu);
  return c.vd_snap.valid ? std::max(1, c.vd_snap.count) : 1;
}

int current_index(void) {
  auto& c = ecache();
  std::lock_guard<std::mutex> lk(c.mu);
  return c.vd_snap.valid ? c.vd_snap.active_index : -1;
}

std::vector<DesktopInfo> desktops(void) {
  auto& c = ecache();
  std::lock_guard<std::mutex> lk(c.mu);
  if (!c.vd_desktops.empty())
    return c.vd_desktops;
  std::vector<DesktopInfo> fallback;
  if (c.vd_snap.valid) {
    for (int i = 0; i < c.vd_snap.count; ++i)
      fallback.push_back(DesktopInfo{i, GUID{}});
  }
  return fallback;
}

int window_desktop_index(HWND hwnd) {
  if (hwnd == nullptr)
    return -1;
  std::string resp;
  const std::string params =
      "{\"hwnd\":" +
      std::to_string(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd))) +
      "}";
  if (!ecache().client.request_sync("vd.window_desktop_index", params, &resp,
                                    nullptr, 1500)) {
    return -1;
  }
  int64_t idx = -1;
  (void)worker_json_get_int64(resp, "index", &idx);
  return static_cast<int>(idx);
}

bool query_desktops_and_windows_batch(const std::vector<HWND>& hwnds,
                                      std::vector<DesktopInfo>* out_desktops,
                                      int* out_active_index,
                                      std::vector<int>* out_window_desktops) {
  std::string params = "{\"hwnds\":[";
  for (size_t i = 0; i < hwnds.size(); ++i) {
    if (i > 0) params.push_back(',');
    params += std::to_string(
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnds[i])));
  }
  params += "]}";

  std::string resp;
  if (!ecache().client.request_sync("vd.query_batch", params, &resp, nullptr,
                                    600)) {
    // Graceful degradation when explorer worker is restarting or tripped:
    // fall back to last known cached desktops (or a synthetic single desktop)
    // so Overview never collapses to desktops=0 active=-1.
    std::vector<DesktopInfo> fb_desktops;
    int fb_active = 0;
    {
      auto& c = ecache();
      std::lock_guard<std::mutex> lk(c.mu);
      if (!c.vd_desktops.empty()) {
        fb_desktops = c.vd_desktops;
        fb_active = std::clamp(c.vd_snap.active_index, 0,
                               static_cast<int>(fb_desktops.size()) - 1);
      } else if (c.vd_snap.valid && c.vd_snap.count >= 1) {
        fb_desktops.reserve(static_cast<size_t>(c.vd_snap.count));
        for (int i = 0; i < c.vd_snap.count; ++i)
          fb_desktops.push_back(DesktopInfo{i, GUID{}});
        fb_active = std::clamp(c.vd_snap.active_index, 0, c.vd_snap.count - 1);
      } else {
        fb_desktops.push_back(DesktopInfo{0, GUID{}});
        fb_active = 0;
      }
    }
    if (out_desktops != nullptr) *out_desktops = std::move(fb_desktops);
    if (out_active_index != nullptr) *out_active_index = fb_active;
    if (out_window_desktops != nullptr)
      out_window_desktops->assign(hwnds.size(), fb_active);
    return false;
  }

  bool ok = false;
  int64_t active = -1;
  (void)worker_json_get_bool(resp, "ok", &ok);
  (void)worker_json_get_int64(resp, "active", &active);

  std::vector<DesktopInfo> dlist;
  std::string d_raw;
  if (worker_json_get_raw(resp, "desktops", &d_raw))
    dlist = parse_desktops_array(d_raw);

  std::vector<int> win_idx(hwnds.size(), -1);
  std::string w_raw;
  if (worker_json_get_raw(resp, "window_desktops", &w_raw)) {
    std::vector<std::string> items;
    if (worker_json_split_array(w_raw, &items)) {
      const size_t n = std::min(items.size(), win_idx.size());
      for (size_t i = 0; i < n; ++i)
        win_idx[i] = std::atoi(items[i].c_str());
    }
  }

  if (ok) {
    bool changed = false;
    {
      auto& c = ecache();
      std::lock_guard<std::mutex> lk(c.mu);
      const bool new_valid = !dlist.empty();
      const int new_count = std::max(1, static_cast<int>(dlist.size()));
      const int new_active = static_cast<int>(active);
      changed = (c.vd_snap.valid != new_valid ||
                 c.vd_snap.count != new_count ||
                 c.vd_snap.active_index != new_active);
      c.vd_snap.valid = new_valid;
      c.vd_snap.count = new_count;
      c.vd_snap.active_index = new_active;
      c.vd_desktops = dlist;
    }
    if (changed)
      queue_vd_listeners();
  }

  if (out_desktops != nullptr) *out_desktops = std::move(dlist);
  if (out_active_index != nullptr) *out_active_index = static_cast<int>(active);
  if (out_window_desktops != nullptr) *out_window_desktops = std::move(win_idx);
  return ok;
}

bool window_on_current(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  std::string resp;
  const std::string params =
      "{\"hwnd\":" +
      std::to_string(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd))) +
      "}";
  if (!ecache().client.request_sync("vd.window_on_current", params, &resp,
                                    nullptr, 1500)) {
    return false;
  }
  bool on_cur = false;
  (void)worker_json_get_bool(resp, "on_current", &on_cur);
  return on_cur;
}

bool switch_to(int index) {
  std::string resp;
  if (!ecache().client.request_sync(
          "vd.switch_to", "{\"index\":" + std::to_string(index) + "}", &resp,
          nullptr, 1500)) {
    return false;
  }
  bool ok = false;
  (void)worker_json_get_bool(resp, "ok", &ok);
  if (ok) {
    bool has_valid = false;
    bool has_desktops = false;
    {
      std::string d_raw;
      has_desktops = worker_json_get_raw(resp, "desktops", &d_raw);
    }
    if (worker_json_get_bool(resp, "valid", &has_valid) && has_valid &&
        has_desktops) {
      apply_vd_snapshot_event(resp);
    } else {
      bool changed = false;
      {
        auto& c = ecache();
        std::lock_guard<std::mutex> lk(c.mu);
        int64_t cnt = c.vd_snap.count;
        int64_t act = index;
        (void)worker_json_get_int64(resp, "count", &cnt);
        (void)worker_json_get_int64(resp, "active", &act);
        if (c.vd_snap.valid && cnt > 0) {
          const int clamped = std::clamp(static_cast<int>(act), 0,
                                         static_cast<int>(cnt) - 1);
          changed = (c.vd_snap.active_index != clamped ||
                     c.vd_snap.count != static_cast<int>(cnt));
          c.vd_snap.count = static_cast<int>(cnt);
          c.vd_snap.active_index = clamped;
        }
      }
      if (changed)
        queue_vd_listeners();
    }
  }
  return ok;
}

bool pin_window(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  std::string resp;
  const std::string params =
      "{\"hwnd\":" +
      std::to_string(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd))) +
      "}";
  if (!ecache().client.request_sync("vd.pin_window", params, &resp, nullptr,
                                    1500)) {
    return false;
  }
  bool ok = false;
  (void)worker_json_get_bool(resp, "ok", &ok);
  return ok;
}

void pin_window_async(HWND hwnd) {
  if (hwnd == nullptr)
    return;
  const std::string params =
      "{\"hwnd\":" +
      std::to_string(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd))) +
      "}";
  (void)ecache().client.send_async("vd.pin_window_async", params);
}

void reset_circuit_breaker(void) {
  (void)ecache().client.reset_breaker();
  (void)ecache().client.send_async("vd.reset_breaker", "{}");
}

bool is_circuit_breaker_tripped(void) {
  const auto cap = capability_get(SubsystemId::VirtualDesktop);
  return cap.state == CapabilityState::Tripped;
}

void shutdown(void) {
  // Managed by explorer_worker_shutdown().
}

bool unpin_window(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  std::string resp;
  const std::string params =
      "{\"hwnd\":" +
      std::to_string(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd))) +
      "}";
  if (!ecache().client.request_sync("vd.unpin_window", params, &resp, nullptr,
                                    1500)) {
    return false;
  }
  bool ok = false;
  (void)worker_json_get_bool(resp, "ok", &ok);
  return ok;
}

void unpin_window_async(HWND hwnd) {
  if (hwnd == nullptr)
    return;
  const std::string params =
      "{\"hwnd\":" +
      std::to_string(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd))) +
      "}";
  (void)ecache().client.send_async("vd.unpin_window_async", params);
}

bool move_window_to_desktop(HWND hwnd, int target_index) {
  if (hwnd == nullptr)
    return false;
  std::string resp;
  const std::string params =
      "{\"hwnd\":" +
      std::to_string(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd))) +
      ",\"index\":" + std::to_string(target_index) + "}";
  if (!ecache().client.request_sync("vd.move_window", params, &resp, nullptr,
                                    1500)) {
    return false;
  }
  bool ok = false;
  (void)worker_json_get_bool(resp, "ok", &ok);
  return ok;
}

void move_window_to_desktop_async(HWND hwnd, int target_index) {
  if (hwnd == nullptr)
    return;
  const std::string params =
      "{\"hwnd\":" +
      std::to_string(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd))) +
      ",\"index\":" + std::to_string(target_index) + "}";
  (void)ecache().client.send_async("vd.move_window", params);
}

std::vector<bool> move_windows_batch(const std::vector<WindowMoveOp>& moves) {
  if (moves.empty())
    return {};
  std::string params = "{\"moves\":[";
  for (size_t i = 0; i < moves.size(); ++i) {
    if (i > 0) params.push_back(',');
    params += "{\"hwnd\":" +
              std::to_string(static_cast<uint64_t>(
                  reinterpret_cast<uintptr_t>(moves[i].hwnd))) +
              ",\"target\":" + std::to_string(moves[i].target_index) + "}";
  }
  params += "]}";

  std::string resp;
  if (!ecache().client.request_sync("vd.move_batch", params, &resp, nullptr,
                                    2500)) {
    return {};
  }
  std::vector<bool> out;
  std::string arr_raw;
  if (worker_json_get_raw(resp, "results", &arr_raw)) {
    std::vector<std::string> items;
    if (worker_json_split_array(arr_raw, &items)) {
      out.reserve(items.size());
      for (const auto& s : items)
        out.push_back(s == "true");
    }
  }
  return out;
}

bool create_desktop(void) {
  std::string resp;
  if (!ecache().client.request_sync("vd.create_desktop", "{}", &resp, nullptr,
                                    1800)) {
    return false;
  }
  bool ok = false;
  (void)worker_json_get_bool(resp, "ok", &ok);
  if (ok) {
    bool has_valid = false;
    if (worker_json_get_bool(resp, "valid", &has_valid) && has_valid)
      apply_vd_snapshot_event(resp);
  }
  return ok;
}

bool remove_desktop(int index) {
  std::string resp;
  if (!ecache().client.request_sync(
          "vd.remove_desktop", "{\"index\":" + std::to_string(index) + "}",
          &resp, nullptr, 1800)) {
    return false;
  }
  bool ok = false;
  (void)worker_json_get_bool(resp, "ok", &ok);
  if (ok) {
    bool has_valid = false;
    if (worker_json_get_bool(resp, "valid", &has_valid) && has_valid)
      apply_vd_snapshot_event(resp);
  }
  return ok;
}

DesktopSnapshot cached_snapshot(void) {
  auto& c = ecache();
  std::lock_guard<std::mutex> lk(c.mu);
  return c.vd_snap;
}

void add_change_listener(DesktopChangedCallback cb, void* user_data) {
  if (cb == nullptr)
    return;
  DesktopSnapshot imm{};
  bool deliver = false;
  {
    auto& c = ecache();
    std::lock_guard<std::mutex> lk(c.mu);
    for (const auto& e : c.vd_listeners) {
      if (e.cb == cb && e.user_data == user_data)
        return;
    }
    c.vd_listeners.push_back(VdListenerEntry{cb, user_data});
    if (c.vd_snap.valid) {
      imm = c.vd_snap;
      deliver = true;
    }
  }
  if (deliver)
    cb(imm.count, imm.active_index, user_data);
}

void remove_change_listener(DesktopChangedCallback cb, void* user_data) {
  auto& c = ecache();
  std::lock_guard<std::mutex> lk(c.mu);
  c.vd_listeners.erase(
      std::remove_if(c.vd_listeners.begin(), c.vd_listeners.end(),
                     [&](const VdListenerEntry& e) {
                       return e.cb == cb && e.user_data == user_data;
                     }),
      c.vd_listeners.end());
}

void notify_change_hint_async(void) {
  (void)ecache().client.send_async("vd.notify_hint", "{}");
}

void probe_now_async(void) {
  (void)ecache().client.send_async("vd.probe_now", "{}");
}

}  // namespace vd

// --- systray.h proxy implementation ------------------------------------------

namespace {

void on_tray_host_changed_bridge(void* /*ud*/) {
  queue_tray_listeners();
}

}  // namespace

void systray_init() {
  explorer_worker_init();
  tray_host_init();
  tray_host_add_listener(on_tray_host_changed_bridge, nullptr);
  // Kick off a silent background Explorer tray scan so pre-existing or
  // elevated driver tray icons that never respond to TaskbarCreated (e.g.
  // Realtek/B&O Play Audio Control) are supplemented alongside tray-host.
  (void)ecache().client.send_async("systray.refresh", "{\"force\":false}");
  queue_tray_listeners();
}

void systray_shutdown() {
  tray_host_remove_listener(on_tray_host_changed_bridge, nullptr);
  // Do not broadcast TaskbarCreated yet here: main.cpp broadcasts it right
  // after NativeTaskbar::restore() so Explorer catches every icon cleanly.
  tray_host_shutdown(false);
}

void systray_refresh_async(bool force) {
  if (!force && fullscreen_watcher_is_game_quiet_active())
    return;
  if (tray_host_is_active())
    tray_host_refresh_async(force);
  if (force)
    NativeTaskbar::suspend_keeper_ms(2000);
  (void)ecache().client.send_async(
      "systray.refresh", force ? "{\"force\":true}" : "{\"force\":false}");
}

std::vector<TrayIconEntry> systray_get_items() {
  std::vector<TrayIconEntry> explorer_items;
  {
    auto& c = ecache();
    std::lock_guard<std::mutex> lk(c.mu);
    explorer_items = c.tray_items;
  }
  if (tray_host_is_active()) {
    return merge_tray_host_and_explorer_items(tray_host_get_items(),
                                              explorer_items);
  }
  return explorer_items;
}

void systray_activate_item(uint64_t id,
                           bool right_click,
                           int screen_x,
                           int screen_y) {
  POINT click_pt{screen_x, screen_y};
  if (click_pt.x == 0 && click_pt.y == 0)
    GetCursorPos(&click_pt);
  HMONITOR target_mon = MonitorFromPoint(click_pt, MONITOR_DEFAULTTONEAREST);

  uint64_t worker_id = id & kTrayIdMask;
  DWORD target_pid = 0;
  if (tray_host_is_active() && (id & kExplorerFallbackTrayIdBit) == 0) {
    target_pid = tray_host_item_pid(id);
  }
  if (target_pid == 0) {
    auto& c = ecache();
    std::lock_guard<std::mutex> lk(c.mu);
    for (const auto& item : c.tray_items) {
      if (normalize_tray_raw_id(item.id) == worker_id || item.id == worker_id) {
        if (item.target_hwnd != 0) {
          HWND th = reinterpret_cast<HWND>(item.target_hwnd);
          if (IsWindow(th))
            GetWindowThreadProcessId(th, &target_pid);
        }
        break;
      }
    }
  }
  // Relocate newly surfaced, restored, or foreground-raised app windows onto
  // the monitor where the tray icon was clicked (#63).
  watch_window_activation_for_monitor(
      target_mon, target_pid, /*allow_existing_foreground=*/!right_click,
      right_click ? 6000 : 5000);

  if (tray_host_is_active() && (id & kExplorerFallbackTrayIdBit) == 0) {
    // Self-hosted Shell_TrayWnd fast path: 0ms native PostMessageW directly to
    // the app callback window without ever waking Explorer's hidden taskbar.
    if (tray_host_activate_item(id, right_click, screen_x, screen_y))
      return;

    // Fallback: if tray-host could not deliver (e.g. cb_msg == 0 on a
    // NIM_MODIFY-only icon or UIPI PostMessageW denial), look up the matching
    // icon in Explorer's cache and forward through explorer-worker.
    uint64_t matched_worker_id = 0;
    const auto host_items = tray_host_get_items();
    for (const auto& h : host_items) {
      if (h.id != id)
        continue;
      const std::string ht = normalize_tray_merge_token(h.app_hint);
      const std::string tt = normalize_tray_merge_token(h.title);
      auto& c = ecache();
      std::lock_guard<std::mutex> lk(c.mu);
      for (const auto& ex : c.tray_items) {
        const std::string ex_ht = normalize_tray_merge_token(ex.app_hint);
        const std::string ex_tt = normalize_tray_merge_token(ex.title);
        const bool same_hwnd =
            (h.target_hwnd != 0 && ex.target_hwnd == h.target_hwnd);
        const bool same_hint =
            (!ht.empty() && (ht == ex_ht || ht == ex_tt));
        const bool same_title =
            (!tt.empty() && (tt == ex_ht || tt == ex_tt));
        if (same_hwnd || same_hint || same_title) {
          matched_worker_id = ex.id;
          break;
        }
      }
      break;
    }
    if (matched_worker_id == 0)
      return;
    worker_id = matched_worker_id;
  }
  // Explorer-worker fallback path (used when TrayHost is inactive OR for
  // elevated/pre-existing Explorer-owned tray icons tagged with
  // kExplorerFallbackTrayIdBit).
  bool may_show_shell_tray = false;
  {
    auto& c = ecache();
    std::lock_guard<std::mutex> lk(c.mu);
    TraySurface surf = TraySurface::Unknown;
    for (const auto& item : c.tray_items) {
      if (normalize_tray_raw_id(item.id) == worker_id || item.id == worker_id) {
        worker_id = item.id;
        surf = item.surface;
        break;
      }
    }
    may_show_shell_tray = (surf == TraySurface::XamlOverflow ||
                           surf == TraySurface::ClassicOverflow ||
                           surf == TraySurface::Unknown);
  }
  if (may_show_shell_tray) {
    NativeTaskbar::suspend_keeper_ms(2500);
  }

  char buf[160];
  std::snprintf(buf, sizeof(buf),
                "{\"id\":%llu,\"right\":%s,\"x\":%d,\"y\":%d}",
                static_cast<unsigned long long>(worker_id),
                right_click ? "true" : "false", screen_x, screen_y);
  (void)ecache().client.send_async("systray.activate", buf);
}

void systray_toggle_native_overflow() {
  if (!NativeTaskbar::is_tray_overflow_open()) {
    NativeTaskbar::set_primary_cloaked(true);
    NativeTaskbar::suspend_keeper_ms(2500);
  }
  (void)ecache().client.send_async("systray.toggle_overflow", "{}");
}

void systray_add_listener(SystrayChangedCallback cb, void* user_data) {
  if (cb == nullptr)
    return;
  auto& c = ecache();
  std::lock_guard<std::mutex> lk(c.mu);
  for (const auto& e : c.tray_listeners) {
    if (e.cb == cb && e.user_data == user_data)
      return;
  }
  c.tray_listeners.push_back(TrayListenerEntry{cb, user_data});
}

void systray_remove_listener(SystrayChangedCallback cb, void* user_data) {
  auto& c = ecache();
  std::lock_guard<std::mutex> lk(c.mu);
  c.tray_listeners.erase(
      std::remove_if(c.tray_listeners.begin(), c.tray_listeners.end(),
                     [&](const TrayListenerEntry& e) {
                       return e.cb == cb && e.user_data == user_data;
                     }),
      c.tray_listeners.end());
}

GdkTexture* systray_create_texture(const TrayIconEntry& entry) {
  if (entry.icon_width <= 0 || entry.icon_height <= 0)
    return nullptr;
  const size_t expected = static_cast<size_t>(entry.icon_width) *
                          static_cast<size_t>(entry.icon_height) * 4u;
  if (entry.rgba_pixels.size() != expected)
    return nullptr;
  GBytes* bytes =
      g_bytes_new(entry.rgba_pixels.data(), entry.rgba_pixels.size());
  GdkTexture* tex = gdk_memory_texture_new(
      entry.icon_width, entry.icon_height, GDK_MEMORY_R8G8B8A8, bytes,
      static_cast<gsize>(entry.icon_width) * 4u);
  g_bytes_unref(bytes);
  return tex;
}

std::string systray_debug_inspect_json() {
  if (tray_host_is_active())
    return tray_host_debug_inspect_json();
  std::string resp;
  if (!ecache().client.request_sync("systray.inspect", "{}", &resp, nullptr,
                                    1800)) {
    return "{\"error\":\"explorer_worker_unavailable\"}";
  }
  std::string inner;
  if (worker_json_get_string(resp, "json", &inner) && !inner.empty())
    return inner;
  return "{}";
}

const char* tray_fallback_icon_name(const std::string& title,
                                    const std::string& app_hint) {
  const std::string key = lower_ascii_str(title + " " + app_hint);

  static constexpr const char* kDisplay[] = {"nvidia", "radeon", "amd", "intel",
                                             "display", "显卡"};
  if (contains_any_str(key, kDisplay, sizeof(kDisplay) / sizeof(kDisplay[0])))
    return "video-display-symbolic";

  static constexpr const char* kGames[] = {"steam", "epic", "ubisoft", "xbox",
                                           "game"};
  if (contains_any_str(key, kGames, sizeof(kGames) / sizeof(kGames[0])))
    return "applications-games-symbolic";

  static constexpr const char* kCloud[] = {"onedrive", "dropbox", "icloud",
                                           "cloud", "sync", "网盘"};
  if (contains_any_str(key, kCloud, sizeof(kCloud) / sizeof(kCloud[0])))
    return "weather-overcast-symbolic";

  static constexpr const char* kIme[] = {"ime", "input", "keyboard", "输入法",
                                         "拼音", "五笔"};
  if (contains_any_str(key, kIme, sizeof(kIme) / sizeof(kIme[0])))
    return "input-keyboard-symbolic";

  static constexpr const char* kNetwork[] = {"clash", "v2ray", "vpn", "proxy",
                                             "wireguard", "tailscale"};
  if (contains_any_str(key, kNetwork, sizeof(kNetwork) / sizeof(kNetwork[0])))
    return "network-wired-symbolic";

  static constexpr const char* kAudio[] = {"spotify", "music", "audio",
                                           "realtek", "nahimic", "音乐"};
  if (contains_any_str(key, kAudio, sizeof(kAudio) / sizeof(kAudio[0])))
    return "audio-x-generic-symbolic";

  static constexpr const char* kChat[] = {"wechat", "weixin", "qq", "telegram",
                                          "discord", "slack", "teams", "微信"};
  if (contains_any_str(key, kChat, sizeof(kChat) / sizeof(kChat[0])))
    return "user-available-symbolic";

  static constexpr const char* kSec[] = {"defender", "security", "安全",
                                         "bitlocker", "kaspersky"};
  if (contains_any_str(key, kSec, sizeof(kSec) / sizeof(kSec[0])))
    return "security-high-symbolic";

  return "application-x-executable-symbolic";
}

}  // namespace winome
