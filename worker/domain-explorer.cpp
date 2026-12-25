// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "domain-explorer.h"

#include "systray.h"
#include "virtual-desktop.h"
#include "worker-shims.h"
#include "worker-shm.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace winome {
namespace {

std::string guid_to_hex(const GUID& g) {
  char buf[40];
  std::snprintf(
      buf, sizeof(buf),
      "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
      static_cast<unsigned long>(g.Data1), g.Data2, g.Data3,
      g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
      g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
  return buf;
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

std::string serialize_desktops_array(const std::vector<vd::DesktopInfo>& list) {
  std::string out = "[";
  for (size_t i = 0; i < list.size(); ++i) {
    if (i > 0)
      out.push_back(',');
    out += "{\"index\":" + std::to_string(list[i].index) +
           ",\"guid\":" + worker_json_escape(guid_to_hex(list[i].id)) + "}";
  }
  out.push_back(']');
  return out;
}

class ExplorerDomainHandler final : public IWorkerDomainHandler {
 public:
  ExplorerDomainHandler(DWORD parent_pid, uint64_t generation)
      : parent_pid_(parent_pid), generation_(generation) {}

  ~ExplorerDomainHandler() override { stop(); }

  void start(WorkerPipeChannel* pipe) override {
    pipe_ = pipe;
    stop_flag_.store(false, std::memory_order_release);

    // Pre-create 1 MB double-buffered SHM blob for systray RGBA icon bitmaps.
    const std::wstring shm_w =
        worker_shm_name(parent_pid_, "explorer", "tray", generation_);
    if (tray_shm_.create(shm_w, 1024u * 1024u))
      tray_shm_name_utf8_ = wide_to_utf8(shm_w);

    // Register VD listener on the message-pumping deferred thread so
    // SetWinEventHook(EVENT_SYSTEM_DESKTOPSWITCH) receives WinEvents.
    worker_deferred_run_sync([this]() {
      vd::add_change_listener(on_vd_changed_cb, this);
    });

    // Systray UIA probing is now lazy (only initialized if legacy overflow or
    // explicit worker systray ops are requested) because winome.exe hosts its
    // own Shell_TrayWnd receiver and keeps Explorer's taskbar completely asleep.
  }

  void stop() override {
    if (stop_flag_.exchange(true, std::memory_order_acq_rel))
      return;

    if (systray_started_.exchange(false, std::memory_order_acq_rel)) {
      systray_remove_listener(on_systray_changed_cb, this);
      systray_shutdown();
    }

    worker_deferred_run_sync([this]() {
      vd::remove_change_listener(on_vd_changed_cb, this);
    });
    vd::shutdown();
    tray_shm_.close();
    pipe_ = nullptr;
  }

  bool handle_op(const std::string& op,
                 const std::string& params_json,
                 WorkerPipeChannel* pipe,
                 std::string* out_data_json,
                 std::string* out_err) override {
    (void)pipe;

    // --- Virtual Desktop ops -------------------------------------------------
    if (op == "vd.probe_now") {
      vd::probe_now_async();
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "vd.notify_hint") {
      vd::notify_change_hint_async();
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "vd.reset_breaker") {
      vd::reset_circuit_breaker();
      vd::probe_now_async();
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "vd.switch_to") {
      int64_t idx = 0;
      (void)worker_json_get_int64(params_json, "index", &idx);
      const bool ok = vd::switch_to(static_cast<int>(idx));
      if (ok) {
        // Fast path: vd::switch_to() already updated the cached active index
        // and scheduled debounced reconciliation. Avoid an extra synchronous
        // COM query_desktops_and_windows_batch() round-trip on every switch so
        // rapid Win+PgUp/PgDn switching never stalls behind serial COM queries.
        const auto snap = vd::cached_snapshot();
        const int cnt = std::max(1, snap.count);
        const int act = std::clamp(static_cast<int>(idx), 0, cnt - 1);
        *out_data_json = "{\"ok\":true,\"valid\":" +
                         std::string(snap.valid ? "true" : "false") +
                         ",\"count\":" + std::to_string(cnt) +
                         ",\"active\":" + std::to_string(act) + "}";
      } else {
        *out_data_json = "{\"ok\":false}";
      }
      return true;
    }
    if (op == "vd.pin_window") {
      uint64_t h = 0;
      (void)worker_json_get_uint64(params_json, "hwnd", &h);
      const bool ok = vd::pin_window(reinterpret_cast<HWND>(static_cast<uintptr_t>(h)));
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "vd.pin_window_async") {
      uint64_t h = 0;
      (void)worker_json_get_uint64(params_json, "hwnd", &h);
      vd::pin_window_async(reinterpret_cast<HWND>(static_cast<uintptr_t>(h)));
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "vd.unpin_window") {
      uint64_t h = 0;
      (void)worker_json_get_uint64(params_json, "hwnd", &h);
      const bool ok = vd::unpin_window(reinterpret_cast<HWND>(static_cast<uintptr_t>(h)));
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "vd.unpin_window_async") {
      uint64_t h = 0;
      (void)worker_json_get_uint64(params_json, "hwnd", &h);
      vd::unpin_window_async(reinterpret_cast<HWND>(static_cast<uintptr_t>(h)));
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "vd.move_window") {
      uint64_t h = 0;
      int64_t idx = 0;
      (void)worker_json_get_uint64(params_json, "hwnd", &h);
      (void)worker_json_get_int64(params_json, "index", &idx);
      const bool ok = vd::move_window_to_desktop(
          reinterpret_cast<HWND>(static_cast<uintptr_t>(h)),
          static_cast<int>(idx));
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "vd.window_desktop_index") {
      uint64_t h = 0;
      (void)worker_json_get_uint64(params_json, "hwnd", &h);
      const int idx = vd::window_desktop_index(
          reinterpret_cast<HWND>(static_cast<uintptr_t>(h)));
      *out_data_json = "{\"index\":" + std::to_string(idx) + "}";
      return true;
    }
    if (op == "vd.window_on_current") {
      uint64_t h = 0;
      (void)worker_json_get_uint64(params_json, "hwnd", &h);
      const bool on_cur = vd::window_on_current(
          reinterpret_cast<HWND>(static_cast<uintptr_t>(h)));
      *out_data_json = std::string("{\"on_current\":") +
                       (on_cur ? "true}" : "false}");
      return true;
    }
    if (op == "vd.create_desktop") {
      const bool ok = vd::create_desktop();
      if (ok) {
        *out_data_json = build_fresh_vd_mutation_reply(true);
      } else {
        *out_data_json = "{\"ok\":false}";
      }
      return true;
    }
    if (op == "vd.remove_desktop") {
      int64_t idx = 0;
      (void)worker_json_get_int64(params_json, "index", &idx);
      const bool ok = vd::remove_desktop(static_cast<int>(idx));
      if (ok) {
        *out_data_json = build_fresh_vd_mutation_reply(true);
      } else {
        *out_data_json = "{\"ok\":false}";
      }
      return true;
    }
    if (op == "vd.query_batch") {
      std::vector<HWND> hwnds;
      std::string arr_raw;
      if (worker_json_get_raw(params_json, "hwnds", &arr_raw)) {
        std::vector<std::string> items;
        if (worker_json_split_array(arr_raw, &items)) {
          hwnds.reserve(items.size());
          for (const auto& s : items) {
            const uint64_t v = std::strtoull(s.c_str(), nullptr, 10);
            hwnds.push_back(reinterpret_cast<HWND>(static_cast<uintptr_t>(v)));
          }
        }
      }
      std::vector<vd::DesktopInfo> dlist;
      int active = -1;
      std::vector<int> win_indices;
      const bool ok = vd::query_desktops_and_windows_batch(
          hwnds, &dlist, &active, &win_indices);
      std::string out = "{\"ok\":";
      out += ok ? "true" : "false";
      out += ",\"active\":" + std::to_string(active);
      out += ",\"desktops\":" + serialize_desktops_array(dlist);
      out += ",\"window_desktops\":[";
      for (size_t i = 0; i < win_indices.size(); ++i) {
        if (i > 0) out.push_back(',');
        out += std::to_string(win_indices[i]);
      }
      out += "]}";
      *out_data_json = std::move(out);
      return true;
    }
    if (op == "vd.move_batch") {
      std::vector<vd::WindowMoveOp> moves;
      std::string arr_raw;
      if (worker_json_get_raw(params_json, "moves", &arr_raw)) {
        std::vector<std::string> items;
        if (worker_json_split_array(arr_raw, &items)) {
          moves.reserve(items.size());
          for (const auto& item : items) {
            uint64_t h = 0;
            int64_t t = 0;
            (void)worker_json_get_uint64(item, "hwnd", &h);
            (void)worker_json_get_int64(item, "target", &t);
            moves.push_back(vd::WindowMoveOp{
                reinterpret_cast<HWND>(static_cast<uintptr_t>(h)),
                static_cast<int>(t)});
          }
        }
      }
      const auto res = vd::move_windows_batch(moves);
      std::string out = "{\"results\":[";
      for (size_t i = 0; i < res.size(); ++i) {
        if (i > 0) out.push_back(',');
        out += res[i] ? "true" : "false";
      }
      out += "]}";
      *out_data_json = std::move(out);
      return true;
    }

    // --- System Tray ops (lazy fallback when explicitly requested) -----------
    if (op == "systray.refresh") {
      ensure_systray_started();
      bool force = false;
      (void)worker_json_get_bool(params_json, "force", &force);
      systray_refresh_async(force);
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "systray.activate") {
      ensure_systray_started();
      uint64_t id = 0;
      bool right_click = false;
      int64_t sx = 0, sy = 0;
      (void)worker_json_get_uint64(params_json, "id", &id);
      (void)worker_json_get_bool(params_json, "right", &right_click);
      (void)worker_json_get_int64(params_json, "x", &sx);
      (void)worker_json_get_int64(params_json, "y", &sy);
      systray_activate_item(id, right_click, static_cast<int>(sx),
                            static_cast<int>(sy));
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "systray.toggle_overflow") {
      ensure_systray_started();
      systray_toggle_native_overflow();
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "systray.inspect") {
      ensure_systray_started();
      const std::string raw = systray_debug_inspect_json();
      *out_data_json = "{\"json\":" + worker_json_escape(raw) + "}";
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

    *out_err = "unknown_explorer_op:" + op;
    return false;
  }

 private:
  static void on_vd_changed_cb(int /*count*/, int /*active*/, void* ud) {
    auto* self = static_cast<ExplorerDomainHandler*>(ud);
    if (self != nullptr)
      self->push_vd_snapshot();
  }

  static void on_systray_changed_cb(void* ud) {
    auto* self = static_cast<ExplorerDomainHandler*>(ud);
    if (self != nullptr)
      self->push_systray_snapshot();
  }

  std::string build_fresh_vd_mutation_reply(bool ok) {
    std::vector<vd::DesktopInfo> dlist;
    int active = -1;
    std::vector<int> dummy_wins;
    const bool queried =
        vd::query_desktops_and_windows_batch({}, &dlist, &active, &dummy_wins);
    if (queried && !dlist.empty()) {
      {
        std::lock_guard<std::mutex> lk(vd_cache_mu_);
        cached_desktops_ = dlist;
      }
      const int cnt = static_cast<int>(dlist.size());
      const int act = std::clamp(active, 0, cnt - 1);
      const std::string desks_json = serialize_desktops_array(dlist);
      std::string ev_data = "{\"valid\":true,\"count\":" + std::to_string(cnt) +
                            ",\"active\":" + std::to_string(act) +
                            ",\"desktops\":" + desks_json + "}";
      if (!stop_flag_.load(std::memory_order_acquire) && pipe_ != nullptr &&
          pipe_->is_open()) {
        pipe_->write_frame(
            "{\"type\":\"event\",\"event\":\"explorer.vd_snapshot\",\"data\":" +
                ev_data + "}",
            1000);
      }
      return std::string("{\"ok\":") + (ok ? "true" : "false") +
             ",\"valid\":true,\"count\":" + std::to_string(cnt) +
             ",\"active\":" + std::to_string(act) +
             ",\"desktops\":" + desks_json + "}";
    }
    push_vd_snapshot();
    return std::string("{\"ok\":") + (ok ? "true}" : "false}");
  }

  void push_vd_snapshot() {
    if (stop_flag_.load(std::memory_order_acquire) || pipe_ == nullptr ||
        !pipe_->is_open()) {
      return;
    }
    const auto snap = vd::cached_snapshot();
    std::vector<vd::DesktopInfo> dlist;
    if (snap.valid) {
      bool need_query = false;
      {
        std::lock_guard<std::mutex> lk(vd_cache_mu_);
        if (!cached_desktops_.empty() &&
            static_cast<int>(cached_desktops_.size()) == snap.count) {
          dlist = cached_desktops_;
        } else {
          need_query = true;
        }
      }
      if (need_query) {
        dlist = vd::desktops();
        if (!dlist.empty()) {
          std::lock_guard<std::mutex> lk(vd_cache_mu_);
          cached_desktops_ = dlist;
        }
      }
    }
    const int effective_count =
        !dlist.empty() ? static_cast<int>(dlist.size()) : snap.count;
    const int effective_active =
        (effective_count > 0 && snap.active_index >= 0)
            ? std::min(snap.active_index, effective_count - 1)
            : snap.active_index;
    std::string data = "{\"valid\":";
    data += snap.valid ? "true" : "false";
    data += ",\"count\":" + std::to_string(effective_count);
    data += ",\"active\":" + std::to_string(effective_active);
    data += ",\"desktops\":" + serialize_desktops_array(dlist);
    data += "}";
    pipe_->write_frame(
        "{\"type\":\"event\",\"event\":\"explorer.vd_snapshot\",\"data\":" +
            data + "}",
        1000);
  }

  void push_systray_snapshot() {
    if (stop_flag_.load(std::memory_order_acquire) || pipe_ == nullptr ||
        !pipe_->is_open()) {
      return;
    }
    const auto items = systray_get_items();

    // Pack all icon RGBA buffers contiguously into the SHM double buffer.
    std::vector<uint8_t> blob;
    std::vector<uint32_t> offsets(items.size(), 0);
    std::vector<uint32_t> lengths(items.size(), 0);
    for (size_t i = 0; i < items.size(); ++i) {
      const auto& px = items[i].rgba_pixels;
      if (!px.empty() && blob.size() + px.size() <= tray_shm_.slot_capacity()) {
        offsets[i] = static_cast<uint32_t>(blob.size());
        lengths[i] = static_cast<uint32_t>(px.size());
        blob.insert(blob.end(), px.begin(), px.end());
      }
    }

    uint64_t shm_seq = 0;
    if (tray_shm_.is_open() && !blob.empty()) {
      std::lock_guard<std::mutex> lk(shm_mu_);
      (void)tray_shm_.write(static_cast<uint32_t>(blob.size()), 1,
                            static_cast<uint32_t>(blob.size()),
                            WorkerPixelFormat::RawBlob, blob.data(),
                            static_cast<uint32_t>(blob.size()), 0, &shm_seq);
    }

    std::string data = "{\"shm_name\":" +
                       worker_json_escape(tray_shm_name_utf8_) +
                       ",\"shm_seq\":" + std::to_string(shm_seq) +
                       ",\"items\":[";
    for (size_t i = 0; i < items.size(); ++i) {
      if (i > 0)
        data.push_back(',');
      const auto& it = items[i];
      data += "{\"id\":" + std::to_string(it.id) +
              ",\"title\":" + worker_json_escape(it.title) +
              ",\"app_hint\":" + worker_json_escape(it.app_hint) +
              ",\"is_uia\":" + (it.is_uia ? "true" : "false") +
              ",\"surface\":" + std::to_string(static_cast<int>(it.surface)) +
              ",\"target_hwnd\":" +
              std::to_string(static_cast<uint64_t>(it.target_hwnd)) +
              ",\"callback_msg\":" + std::to_string(it.callback_msg) +
              ",\"u_id\":" + std::to_string(it.u_id) +
              ",\"version\":" + std::to_string(it.version) +
              ",\"icon_w\":" + std::to_string(it.icon_width) +
              ",\"icon_h\":" + std::to_string(it.icon_height) +
              ",\"px_off\":" + std::to_string(offsets[i]) +
              ",\"px_len\":" + std::to_string(lengths[i]) + "}";
    }
    data += "]}";
    pipe_->write_frame(
        "{\"type\":\"event\",\"event\":\"explorer.systray\",\"data\":" + data +
            "}",
        1500);
  }

  void ensure_systray_started() {
    if (!systray_started_.exchange(true, std::memory_order_acq_rel)) {
      systray_add_listener(on_systray_changed_cb, this);
      systray_init();
    }
  }

  DWORD parent_pid_ = 0;
  uint64_t generation_ = 0;
  WorkerPipeChannel* pipe_ = nullptr;
  std::atomic<bool> stop_flag_{false};
  std::atomic<bool> systray_started_{false};

  std::mutex shm_mu_;
  std::mutex vd_cache_mu_;
  std::vector<vd::DesktopInfo> cached_desktops_;
  WorkerShmDoubleBuffer tray_shm_;
  std::string tray_shm_name_utf8_;
};

}  // namespace

std::unique_ptr<IWorkerDomainHandler> create_explorer_domain_handler(
    DWORD parent_pid,
    uint64_t generation) {
  return std::make_unique<ExplorerDomainHandler>(parent_pid, generation);
}

}  // namespace winome
