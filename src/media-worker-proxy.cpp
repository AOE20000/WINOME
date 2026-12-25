// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "media-worker-proxy.h"

#include "app-index.h"
#include "live-wallpaper.h"
#include "worker-protocol.h"
#include "worker-shm.h"
#include "worker-supervisor.h"

#include <gtk/gtk.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace winome {
namespace {

struct PendingRefreshCb {
  void (*cb)(void*) = nullptr;
  void* user_data = nullptr;
};

struct MediaProxyState {
  std::mutex mu;
  bool initialized = false;
  WorkerDomainClient client;

  // Pending app_index_refresh_async callbacks waiting for next media.app_index push.
  std::vector<PendingRefreshCb> pending_refresh_cbs;

  // Icon SHM reader (serialized across icon decode RPCs).
  std::mutex icon_mu;
  std::string icon_shm_name;
  WorkerShmDoubleBuffer icon_shm_reader;

  // Live wallpaper proxy state + double-buffered SHM readers + Stage B GPU mailbox.
  std::mutex lw_mu;
  std::atomic<bool> lw_running{false};
  LiveWallpaperFrameCb lw_cb = nullptr;
  LiveWallpaperGpuHandleCb lw_gpu_cb = nullptr;
  void* lw_ud = nullptr;
  std::string lw_full_shm_name;
  WorkerShmDoubleBuffer lw_full_reader;
  uint64_t lw_full_last_seq = 0;
  std::string lw_thumb_shm_name;
  WorkerShmDoubleBuffer lw_thumb_reader;
  uint64_t lw_thumb_last_seq = 0;
  std::atomic<bool> lw_idle_queued{false};
  std::string lw_pending_full_shm;
  std::string lw_pending_thumb_shm;
  uint64_t lw_pending_thumb_seq = 0;

  std::atomic<bool> lw_gpu_idle_queued{false};
  HANDLE lw_pending_gpu_handle = nullptr;
  int lw_pending_gpu_w = 0;
  int lw_pending_gpu_h = 0;
  uint64_t lw_pending_gpu_seq = 0;
  bool lw_pending_gpu_clear = false;
};

MediaProxyState& mstate() {
  static MediaProxyState s;
  return s;
}

std::wstring utf8_to_wide_m(const std::string& s) {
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

std::string wide_to_utf8_m(const std::wstring& w) {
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

std::wstring lower_wide(std::wstring s) {
  for (wchar_t& c : s)
    c = static_cast<wchar_t>(towlower(c));
  return s;
}

std::wstring query_hwnd_process_basename_m(HWND hwnd) {
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0)
    return {};
  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (proc == nullptr)
    return {};
  wchar_t buf[MAX_PATH] = {};
  DWORD len = MAX_PATH;
  std::wstring out;
  if (QueryFullProcessImageNameW(proc, 0, buf, &len) && len > 0) {
    std::wstring full(buf, len);
    const size_t sep = full.find_last_of(L"\\/");
    out = (sep != std::wstring::npos) ? full.substr(sep + 1) : full;
  }
  CloseHandle(proc);
  return out;
}

StartMenuPinnedItem parse_pinned_item_json(const std::string& raw) {
  StartMenuPinnedItem p;
  int64_t k = 0;
  (void)worker_json_get_int64(raw, "kind", &k);
  p.kind = static_cast<StartMenuPinnedItem::Kind>(k);
  (void)worker_json_get_string(raw, "value", &p.value);
  std::string arr_raw;
  if (worker_json_get_raw(raw, "children", &arr_raw)) {
    std::vector<std::string> items;
    if (worker_json_split_array(arr_raw, &items)) {
      p.children.reserve(items.size());
      for (const auto& item : items)
        p.children.push_back(parse_pinned_item_json(item));
    }
  }
  return p;
}

gboolean idle_dispatch_refresh_cbs(gpointer ud) {
  auto* list = static_cast<std::vector<PendingRefreshCb>*>(ud);
  if (list != nullptr) {
    for (const auto& item : *list) {
      if (item.cb != nullptr)
        item.cb(item.user_data);
    }
    delete list;
  }
  return G_SOURCE_REMOVE;
}

void apply_app_index_event(const std::string& data) {
  std::vector<AppEntry> entries;
  std::string entries_raw;
  if (worker_json_get_raw(data, "entries", &entries_raw)) {
    std::vector<std::string> items;
    if (worker_json_split_array(entries_raw, &items)) {
      entries.reserve(items.size());
      for (const auto& item : items) {
        AppEntry e;
        std::string lp, te, ip, au;
        int64_t icon_idx = 0, fo = -1, io = 0;
        bool is_uwp = false, from_user = false;
        (void)worker_json_get_string(item, "id", &e.id);
        (void)worker_json_get_string(item, "name", &e.name);
        (void)worker_json_get_string(item, "name_lower", &e.name_lower);
        (void)worker_json_get_string(item, "target_lower", &e.target_lower);
        (void)worker_json_get_string(item, "launch_path", &lp);
        (void)worker_json_get_string(item, "target_exe", &te);
        (void)worker_json_get_string(item, "icon_path", &ip);
        (void)worker_json_get_int64(item, "icon_index", &icon_idx);
        (void)worker_json_get_string(item, "aumid", &au);
        (void)worker_json_get_string(item, "launch_url", &e.launch_url);
        (void)worker_json_get_bool(item, "is_uwp", &is_uwp);
        (void)worker_json_get_string(item, "folder_name", &e.folder_name);
        (void)worker_json_get_int64(item, "folder_order", &fo);
        (void)worker_json_get_int64(item, "item_order", &io);
        (void)worker_json_get_bool(item, "from_user_programs", &from_user);
        e.launch_path = utf8_to_wide_m(lp);
        e.target_exe = utf8_to_wide_m(te);
        e.icon_path = utf8_to_wide_m(ip);
        e.icon_index = static_cast<int>(icon_idx);
        e.aumid = utf8_to_wide_m(au);
        e.is_uwp = is_uwp;
        e.folder_order = static_cast<int>(fo);
        e.item_order = static_cast<int>(io);
        e.from_user_programs = from_user;
        entries.push_back(std::move(e));
      }
    }
  }

  std::vector<StartMenuPinnedItem> pinned;
  std::string pinned_raw;
  if (worker_json_get_raw(data, "pinned", &pinned_raw)) {
    std::vector<std::string> items;
    if (worker_json_split_array(pinned_raw, &items)) {
      pinned.reserve(items.size());
      for (const auto& item : items)
        pinned.push_back(parse_pinned_item_json(item));
    }
  }

  app_index_apply_remote_snapshot(std::move(entries), std::move(pinned));

  std::vector<PendingRefreshCb> cbs;
  {
    auto& s = mstate();
    std::lock_guard<std::mutex> lk(s.mu);
    cbs.swap(s.pending_refresh_cbs);
  }
  if (!cbs.empty()) {
    g_idle_add(idle_dispatch_refresh_cbs,
               new std::vector<PendingRefreshCb>(std::move(cbs)));
  }
}

gboolean idle_deliver_live_frame(gpointer) {
  auto& s = mstate();
  s.lw_idle_queued.store(false, std::memory_order_release);

  LiveWallpaperFrameCb cb = nullptr;
  void* ud = nullptr;
  WorkerShmFrame full_f;
  WorkerShmFrame thumb_f;
  bool got_full = false;
  bool got_thumb = false;

  {
    std::lock_guard<std::mutex> lk(s.lw_mu);
    if (!s.lw_running.load(std::memory_order_acquire) || s.lw_cb == nullptr)
      return G_SOURCE_REMOVE;
    cb = s.lw_cb;
    ud = s.lw_ud;

    if (!s.lw_pending_full_shm.empty()) {
      if (s.lw_full_shm_name != s.lw_pending_full_shm ||
          !s.lw_full_reader.is_open()) {
        s.lw_full_reader.close();
        if (s.lw_full_reader.open_read_only(
                utf8_to_wide_m(s.lw_pending_full_shm))) {
          s.lw_full_shm_name = s.lw_pending_full_shm;
          s.lw_full_last_seq = 0;
        }
      }
      if (s.lw_full_reader.is_open())
        got_full = s.lw_full_reader.read(&full_f, &s.lw_full_last_seq, nullptr);
    }

    if (!s.lw_pending_thumb_shm.empty() && s.lw_pending_thumb_seq > 0) {
      if (s.lw_thumb_shm_name != s.lw_pending_thumb_shm ||
          !s.lw_thumb_reader.is_open()) {
        s.lw_thumb_reader.close();
        if (s.lw_thumb_reader.open_read_only(
                utf8_to_wide_m(s.lw_pending_thumb_shm))) {
          s.lw_thumb_shm_name = s.lw_pending_thumb_shm;
          s.lw_thumb_last_seq = 0;
        }
      }
      if (s.lw_thumb_reader.is_open()) {
        got_thumb =
            s.lw_thumb_reader.read(&thumb_f, &s.lw_thumb_last_seq, nullptr);
      }
    }
  }

  const bool valid_full =
      (got_full && full_f.width > 0 && full_f.height > 0 && !full_f.bytes.empty());
  const bool valid_thumb =
      (got_thumb && thumb_f.width > 0 && thumb_f.height > 0 && !thumb_f.bytes.empty());
  if (!valid_full && !valid_thumb)
    return G_SOURCE_REMOVE;

  GdkTexture* full_tex = nullptr;
  if (valid_full) {
    GBytes* fb = g_bytes_new(full_f.bytes.data(), full_f.bytes.size());
    full_tex = gdk_memory_texture_new(
        static_cast<int>(full_f.width), static_cast<int>(full_f.height),
        GDK_MEMORY_B8G8R8X8, fb, full_f.stride);
    g_bytes_unref(fb);
  }

  GdkTexture* thumb_tex = nullptr;
  if (valid_thumb) {
    GBytes* tb = g_bytes_new(thumb_f.bytes.data(), thumb_f.bytes.size());
    thumb_tex = gdk_memory_texture_new(
        static_cast<int>(thumb_f.width), static_cast<int>(thumb_f.height),
        GDK_MEMORY_B8G8R8X8, tb, thumb_f.stride);
    g_bytes_unref(tb);
  }

  if (full_tex != nullptr || thumb_tex != nullptr)
    cb(full_tex, thumb_tex, ud);
  if (full_tex != nullptr)
    g_object_unref(full_tex);
  if (thumb_tex != nullptr)
    g_object_unref(thumb_tex);
  return G_SOURCE_REMOVE;
}

gboolean idle_deliver_live_gpu(gpointer) {
  auto& s = mstate();
  s.lw_gpu_idle_queued.store(false, std::memory_order_release);

  LiveWallpaperGpuHandleCb cb = nullptr;
  void* ud = nullptr;
  HANDLE local_h = nullptr;
  int w = 0;
  int h = 0;
  uint64_t seq = 0;
  bool clear = false;
  bool running = false;
  {
    std::lock_guard<std::mutex> lk(s.lw_mu);
    cb = s.lw_gpu_cb;
    ud = s.lw_ud;
    running = s.lw_running.load(std::memory_order_acquire);
    local_h = s.lw_pending_gpu_handle;
    s.lw_pending_gpu_handle = nullptr;
    w = s.lw_pending_gpu_w;
    h = s.lw_pending_gpu_h;
    seq = s.lw_pending_gpu_seq;
    clear = s.lw_pending_gpu_clear;
    s.lw_pending_gpu_clear = false;
  }

  if (clear) {
    if (local_h != nullptr)
      CloseHandle(local_h);
    if (cb != nullptr)
      cb(nullptr, 0, 0, 0, ud);
    return G_SOURCE_REMOVE;
  }
  if (!running || cb == nullptr) {
    if (local_h != nullptr)
      CloseHandle(local_h);
    return G_SOURCE_REMOVE;
  }
  if (local_h != nullptr)
    cb(local_h, w, h, seq, ud);
  return G_SOURCE_REMOVE;
}

void apply_live_gpu_event(const std::string& data) {
  uint64_t remote_h_u64 = 0;
  uint64_t worker_pid_u64 = 0;
  int64_t w = 0;
  int64_t h = 0;
  uint64_t seq = 0;
  (void)worker_json_get_uint64(data, "handle", &remote_h_u64);
  (void)worker_json_get_uint64(data, "worker_pid", &worker_pid_u64);
  (void)worker_json_get_int64(data, "w", &w);
  (void)worker_json_get_int64(data, "h", &h);
  (void)worker_json_get_uint64(data, "seq", &seq);
  if (remote_h_u64 == 0 || worker_pid_u64 == 0 || w <= 0 || h <= 0)
    return;

  auto& s = mstate();
  if (!s.lw_running.load(std::memory_order_acquire))
    return;

  HANDLE wproc = OpenProcess(PROCESS_DUP_HANDLE, FALSE,
                             static_cast<DWORD>(worker_pid_u64));
  if (wproc == nullptr)
    return;
  HANDLE local_h = nullptr;
  const BOOL dup_ok = DuplicateHandle(
      wproc, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(remote_h_u64)),
      GetCurrentProcess(), &local_h, 0, FALSE, DUPLICATE_SAME_ACCESS);
  CloseHandle(wproc);
  if (!dup_ok || local_h == nullptr)
    return;

  {
    std::lock_guard<std::mutex> lk(s.lw_mu);
    if (!s.lw_running.load(std::memory_order_acquire) ||
        s.lw_gpu_cb == nullptr) {
      CloseHandle(local_h);
      return;
    }
    if (s.lw_pending_gpu_handle != nullptr)
      CloseHandle(s.lw_pending_gpu_handle);
    s.lw_pending_gpu_handle = local_h;
    s.lw_pending_gpu_w = static_cast<int>(w);
    s.lw_pending_gpu_h = static_cast<int>(h);
    s.lw_pending_gpu_seq = seq;
    s.lw_pending_gpu_clear = false;
  }
  bool expected = false;
  if (s.lw_gpu_idle_queued.compare_exchange_strong(expected, true,
                                                   std::memory_order_acq_rel)) {
    g_idle_add_full(G_PRIORITY_HIGH_IDLE, idle_deliver_live_gpu, nullptr,
                    nullptr);
  }
}

void apply_live_frame_event(const std::string& data) {
  std::string full_shm, thumb_shm;
  uint64_t thumb_seq = 0;
  (void)worker_json_get_string(data, "full_shm", &full_shm);
  (void)worker_json_get_string(data, "thumb_shm", &thumb_shm);
  (void)worker_json_get_uint64(data, "thumb_seq", &thumb_seq);
  if (full_shm.empty() && (thumb_shm.empty() || thumb_seq == 0))
    return;

  auto& s = mstate();
  {
    std::lock_guard<std::mutex> lk(s.lw_mu);
    if (!s.lw_running.load(std::memory_order_acquire))
      return;
    if (!full_shm.empty())
      s.lw_pending_full_shm = std::move(full_shm);
    if (!thumb_shm.empty() && thumb_seq > 0) {
      s.lw_pending_thumb_shm = std::move(thumb_shm);
      s.lw_pending_thumb_seq = thumb_seq;
    }
  }
  bool expected = false;
  if (s.lw_idle_queued.compare_exchange_strong(expected, true,
                                               std::memory_order_acq_rel)) {
    g_idle_add_full(G_PRIORITY_LOW, idle_deliver_live_frame, nullptr, nullptr);
  }
}

void on_media_worker_event(const std::string& ev, const std::string& data) {
  if (ev == "media.app_index") {
    apply_app_index_event(data);
  } else if (ev == "media.live_frame") {
    apply_live_frame_event(data);
  } else if (ev == "media.live_gpu") {
    apply_live_gpu_event(data);
  }
}

void on_media_worker_state(WorkerState st, const std::string& detail) {
  if (st == WorkerState::Running) {
    app_icon_neg_cache_clear();
  } else if (st == WorkerState::Restarting || st == WorkerState::Tripped) {
    g_print("[worker] media state=%s (%s)\n", worker_state_name(st),
            detail.c_str());
    auto& s = mstate();
    {
      std::lock_guard<std::mutex> lk(s.icon_mu);
      s.icon_shm_reader.close();
      s.icon_shm_name.clear();
    }
    bool notify_gpu_clear = false;
    {
      std::lock_guard<std::mutex> lk(s.lw_mu);
      s.lw_full_reader.close();
      s.lw_full_shm_name.clear();
      s.lw_thumb_reader.close();
      s.lw_thumb_shm_name.clear();
      if (s.lw_pending_gpu_handle != nullptr) {
        CloseHandle(s.lw_pending_gpu_handle);
        s.lw_pending_gpu_handle = nullptr;
      }
      if (s.lw_gpu_cb != nullptr) {
        s.lw_pending_gpu_clear = true;
        notify_gpu_clear = true;
      }
      s.lw_running.store(false, std::memory_order_release);
    }
    if (notify_gpu_clear) {
      bool expected = false;
      if (s.lw_gpu_idle_queued.compare_exchange_strong(
              expected, true, std::memory_order_acq_rel)) {
        g_idle_add_full(G_PRIORITY_HIGH_IDLE, idle_deliver_live_gpu, nullptr,
                        nullptr);
      }
    }
  }
}

// --- Remote hooks for app-index.cpp ------------------------------------------

void remote_app_refresh(void (*on_ready)(void*), void* user_data) {
  auto& s = mstate();
  // If media-worker already delivered an initial snapshot during early boot,
  // fire on_ready immediately without triggering a redundant Start Menu scan.
  if (on_ready != nullptr && app_index_revision() > 0) {
    auto* list = new std::vector<PendingRefreshCb>{PendingRefreshCb{on_ready, user_data}};
    g_idle_add(idle_dispatch_refresh_cbs, list);
    return;
  }
  if (on_ready != nullptr) {
    std::lock_guard<std::mutex> lk(s.mu);
    s.pending_refresh_cbs.push_back(PendingRefreshCb{on_ready, user_data});
  }
  (void)s.client.send_async("media.app_refresh", "{}");
}

bool read_decoded_icon_from_resp(const std::string& resp,
                                 RawDecodedIcon* out) {
  bool ok = false;
  if (!worker_json_get_bool(resp, "ok", &ok) || !ok)
    return false;
  std::string shm_name;
  int64_t w = 0, h = 0;
  bool unpremul = false;
  (void)worker_json_get_string(resp, "shm_name", &shm_name);
  (void)worker_json_get_int64(resp, "w", &w);
  (void)worker_json_get_int64(resp, "h", &h);
  (void)worker_json_get_bool(resp, "unpremul", &unpremul);
  if (shm_name.empty() || w <= 0 || h <= 0)
    return false;

  auto& s = mstate();
  WorkerShmFrame frame;
  {
    if (s.icon_shm_name != shm_name || !s.icon_shm_reader.is_open()) {
      s.icon_shm_reader.close();
      if (!s.icon_shm_reader.open_read_only(utf8_to_wide_m(shm_name)))
        return false;
      s.icon_shm_name = shm_name;
    }
    if (!s.icon_shm_reader.read(&frame, nullptr, nullptr) ||
        frame.bytes.empty()) {
      return false;
    }
  }
  out->width = static_cast<int>(w);
  out->height = static_cast<int>(h);
  out->unpremultiplied = unpremul;
  out->bytes = g_bytes_new(frame.bytes.data(), frame.bytes.size());
  return out->bytes != nullptr;
}

RawDecodedIcon remote_decode_entry_icon(const AppEntry& entry, int size) {
  RawDecodedIcon raw;
  raw.id = entry.id;
  raw.size = size;
  if (size <= 0)
    return raw;

  auto& s = mstate();
  std::lock_guard<std::mutex> lk(s.icon_mu);
  const std::string params =
      "{\"id\":" + worker_json_escape(entry.id) +
      ",\"launch_path\":" +
      worker_json_escape(wide_to_utf8_m(entry.launch_path)) +
      ",\"target_exe\":" +
      worker_json_escape(wide_to_utf8_m(entry.target_exe)) +
      ",\"icon_path\":" + worker_json_escape(wide_to_utf8_m(entry.icon_path)) +
      ",\"icon_index\":" + std::to_string(entry.icon_index) +
      ",\"aumid\":" + worker_json_escape(wide_to_utf8_m(entry.aumid)) +
      ",\"is_uwp\":" + (entry.is_uwp ? "true" : "false") +
      ",\"size\":" + std::to_string(size) + "}";
  std::string resp;
  if (!s.client.request_sync("media.decode_entry_icon", params, &resp, nullptr,
                             2000)) {
    return raw;
  }
  if (!read_decoded_icon_from_resp(resp, &raw))
    app_icon_raw_clear(raw);
  return raw;
}

bool remote_decode_path_icon(const std::wstring& path,
                             int size,
                             RawDecodedIcon* out) {
  if (path.empty() || size <= 0 || out == nullptr)
    return false;
  auto& s = mstate();
  std::lock_guard<std::mutex> lk(s.icon_mu);
  const std::string params =
      "{\"path\":" + worker_json_escape(wide_to_utf8_m(path)) +
      ",\"size\":" + std::to_string(size) + "}";
  std::string resp;
  if (!s.client.request_sync("media.decode_path_icon", params, &resp, nullptr,
                             2000)) {
    return false;
  }
  return read_decoded_icon_from_resp(resp, out);
}

}  // namespace

// --- Lifecycle ---------------------------------------------------------------

void media_worker_init() {
  auto& s = mstate();
  {
    std::lock_guard<std::mutex> lk(s.mu);
    if (s.initialized)
      return;
    s.initialized = true;
  }

  app_index_set_remote_hooks(remote_app_refresh, remote_decode_entry_icon,
                             remote_decode_path_icon);

  WorkerDomainConfig cfg;
  cfg.domain = "media";
  cfg.expose_shared_service = true;
  cfg.max_memory_mb = 256;  // Room for WGC double-buffered 4K frames + icon scan
  cfg.heartbeat_interval_ms = 2000;
  cfg.heartbeat_timeout_ms = 3000;
  cfg.max_missed_heartbeats = 4;
  cfg.connect_timeout_ms = 8000;
  cfg.crash_trip_threshold = 3;
  cfg.crash_trip_window_ms = 60000;
  cfg.trip_cooldown_ms = 30000;
  cfg.on_event = on_media_worker_event;
  cfg.on_state_changed = on_media_worker_state;
  s.client.start(cfg);
}

void media_worker_shutdown() {
  live_wallpaper_stop();
  app_index_set_remote_hooks(nullptr, nullptr, nullptr);

  auto& s = mstate();
  {
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.initialized)
      return;
    s.initialized = false;
    s.pending_refresh_cbs.clear();
  }
  s.client.stop();
  {
    std::lock_guard<std::mutex> lk(s.icon_mu);
    s.icon_shm_reader.close();
    s.icon_shm_name.clear();
  }
  {
    std::lock_guard<std::mutex> lk(s.lw_mu);
    s.lw_full_reader.close();
    s.lw_thumb_reader.close();
  }
}

// --- live-wallpaper.h proxy implementation (ZERO D3D11/WGC in winome.exe) ----

std::string sanitize_live_wallpaper_mode(const std::string& mode) {
  std::string m = mode;
  for (char& c : m)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (m == "off" || m == "snapshot" || m == "live")
    return m;
  return "live";
}

bool is_live_wallpaper_candidate(const std::wstring& class_name,
                                 const std::wstring& process_basename,
                                 const RECT& child_rect,
                                 const RECT& monitor_rect,
                                 bool visible) {
  if (!visible)
    return false;
  const std::wstring cls = lower_wide(class_name);
  if (cls == L"shelldll_defview" || cls == L"syslistview32" ||
      cls == L"folderview" || cls == L"workerw" || cls == L"progman") {
    return false;
  }
  const std::wstring proc = lower_wide(process_basename);
  if (proc == L"explorer.exe" || proc == L"winome.exe")
    return false;

  const LONG mon_w = monitor_rect.right - monitor_rect.left;
  const LONG mon_h = monitor_rect.bottom - monitor_rect.top;
  if (mon_w <= 0 || mon_h <= 0)
    return false;

  const LONG ix1 = std::max(child_rect.left, monitor_rect.left);
  const LONG iy1 = std::max(child_rect.top, monitor_rect.top);
  const LONG ix2 = std::min(child_rect.right, monitor_rect.right);
  const LONG iy2 = std::min(child_rect.bottom, monitor_rect.bottom);
  if (ix2 <= ix1 || iy2 <= iy1)
    return false;

  const double overlap =
      static_cast<double>(static_cast<long long>(ix2 - ix1) * (iy2 - iy1));
  const double mon_area =
      static_cast<double>(static_cast<long long>(mon_w) * mon_h);
  return overlap >= mon_area * 0.50;
}

RECT compute_wgc_crop_rect(const RECT& host_rect,
                           const RECT& monitor_rect,
                           int tex_w,
                           int tex_h) {
  RECT out{0, 0, 0, 0};
  if (tex_w <= 0 || tex_h <= 0)
    return out;
  const int host_w = static_cast<int>(host_rect.right - host_rect.left);
  const int host_h = static_cast<int>(host_rect.bottom - host_rect.top);
  if (host_w <= 0 || host_h <= 0) {
    out.right = tex_w;
    out.bottom = tex_h;
    return out;
  }
  const double sx = static_cast<double>(tex_w) / static_cast<double>(host_w);
  const double sy = static_cast<double>(tex_h) / static_cast<double>(host_h);
  const int l = std::clamp(
      static_cast<int>(std::lround((monitor_rect.left - host_rect.left) * sx)),
      0, tex_w - 1);
  const int t = std::clamp(
      static_cast<int>(std::lround((monitor_rect.top - host_rect.top) * sy)),
      0, tex_h - 1);
  const int r = std::clamp(
      static_cast<int>(std::lround((monitor_rect.right - host_rect.left) * sx)),
      l + 1, tex_w);
  const int b = std::clamp(
      static_cast<int>(std::lround((monitor_rect.bottom - host_rect.top) * sy)),
      t + 1, tex_h);
  out.left = l;
  out.top = t;
  out.right = r;
  out.bottom = b;
  return out;
}

LiveWallpaperTarget live_wallpaper_detect_target(const RECT& monitor_rect) {
  struct NegCacheEntry {
    RECT rect{};
    ULONGLONG ms = 0;
  };
  static NegCacheEntry s_neg_cache[8]{};
  const ULONGLONG now_ms = GetTickCount64();
  for (const auto& entry : s_neg_cache) {
    if (entry.ms != 0 && (now_ms - entry.ms) < 2000 &&
        EqualRect(&entry.rect, &monitor_rect)) {
      return LiveWallpaperTarget{};
    }
  }

  LiveWallpaperTarget best;
  long long best_area = 0;

  auto inspect_children = [&](HWND container, auto&& self_ref, int depth) -> void {
    if (container == nullptr || depth > 2)
      return;
    for (HWND child = GetWindow(container, GW_CHILD); child != nullptr;
         child = GetWindow(child, GW_HWNDNEXT)) {
      wchar_t cls[128] = {};
      GetClassNameW(child, cls, 128);
      if (_wcsicmp(cls, L"WorkerW") == 0) {
        self_ref(child, self_ref, depth + 1);
        continue;
      }
      // Fast-path skip standard Windows desktop shell children before calling
      // OpenProcess / QueryFullProcessImageNameW on every Overview open.
      if (_wcsicmp(cls, L"SHELLDLL_DefView") == 0 ||
          _wcsicmp(cls, L"SysListView32") == 0 ||
          _wcsicmp(cls, L"FolderView") == 0 ||
          _wcsicmp(cls, L"Static") == 0) {
        continue;
      }
      if (!IsWindowVisible(child))
        continue;
      RECT rc{};
      if (!GetWindowRect(child, &rc))
        continue;
      const std::wstring proc = query_hwnd_process_basename_m(child);
      if (!is_live_wallpaper_candidate(cls, proc, rc, monitor_rect, true))
        continue;

      const LONG ix1 = std::max(rc.left, monitor_rect.left);
      const LONG iy1 = std::max(rc.top, monitor_rect.top);
      const LONG ix2 = std::min(rc.right, monitor_rect.right);
      const LONG iy2 = std::min(rc.bottom, monitor_rect.bottom);
      const long long area =
          static_cast<long long>(ix2 - ix1) * static_cast<long long>(iy2 - iy1);
      if (area > best_area) {
        HWND root = GetAncestor(child, GA_ROOT);
        if (root == nullptr)
          root = container;
        RECT host_rc{};
        if (!GetWindowRect(root, &host_rc))
          host_rc = monitor_rect;
        best_area = area;
        best.active = true;
        best.engine_child_hwnd = child;
        best.capture_hwnd = root;
        best.host_rect = host_rc;
        best.child_rect = rc;
        best.process_name = proc;
      }
    }
  };

  if (HWND progman = FindWindowW(L"Progman", nullptr))
    inspect_children(progman, inspect_children, 0);
  for (HWND ww = FindWindowExW(nullptr, nullptr, L"WorkerW", nullptr);
       ww != nullptr; ww = FindWindowExW(nullptr, ww, L"WorkerW", nullptr)) {
    inspect_children(ww, inspect_children, 0);
  }
  if (!best.active) {
    NegCacheEntry* slot = &s_neg_cache[0];
    for (auto& entry : s_neg_cache) {
      if (EqualRect(&entry.rect, &monitor_rect)) {
        slot = &entry;
        break;
      }
      if (entry.ms < slot->ms)
        slot = &entry;
    }
    slot->rect = monitor_rect;
    slot->ms = now_ms;
  } else {
    for (auto& entry : s_neg_cache) {
      if (EqualRect(&entry.rect, &monitor_rect))
        entry.ms = 0;
    }
  }
  return best;
}

bool live_wallpaper_start(const LiveWallpaperTarget& target,
                          const RECT& monitor_rect,
                          bool live_stream,
                          LiveWallpaperFrameCb on_frame,
                          void* user_data,
                          bool prefer_gpu_surface,
                          LiveWallpaperGpuHandleCb on_gpu_handle) {
  if (!target.active || target.capture_hwnd == nullptr ||
      (on_frame == nullptr && on_gpu_handle == nullptr)) {
    live_wallpaper_stop();
    return false;
  }

  auto& s = mstate();
  {
    std::lock_guard<std::mutex> lk(s.lw_mu);
    s.lw_cb = on_frame;
    s.lw_gpu_cb = on_gpu_handle;
    s.lw_ud = user_data;
    s.lw_pending_gpu_clear = false;
    s.lw_running.store(true, std::memory_order_release);
  }

  const bool want_gpu =
      (live_stream && prefer_gpu_surface && on_gpu_handle != nullptr);
  char buf[544];
  std::snprintf(
      buf, sizeof(buf),
      "{\"child_hwnd\":%llu,\"capture_hwnd\":%llu,"
      "\"hl\":%ld,\"ht\":%ld,\"hr\":%ld,\"hb\":%ld,"
      "\"cl\":%ld,\"ct\":%ld,\"cr\":%ld,\"cb\":%ld,"
      "\"ml\":%ld,\"mt\":%ld,\"mr\":%ld,\"mb\":%ld,"
      "\"live_stream\":%s,\"prefer_gpu\":%s,",
      static_cast<unsigned long long>(
          reinterpret_cast<uintptr_t>(target.engine_child_hwnd)),
      static_cast<unsigned long long>(
          reinterpret_cast<uintptr_t>(target.capture_hwnd)),
      target.host_rect.left, target.host_rect.top, target.host_rect.right,
      target.host_rect.bottom, target.child_rect.left, target.child_rect.top,
      target.child_rect.right, target.child_rect.bottom, monitor_rect.left,
      monitor_rect.top, monitor_rect.right, monitor_rect.bottom,
      live_stream ? "true" : "false", want_gpu ? "true" : "false");
  const std::string params =
      std::string(buf) + "\"proc\":" +
      worker_json_escape(wide_to_utf8_m(target.process_name)) + "}";
  return s.client.send_async("media.lw_start", params);
}

void live_wallpaper_set_paused(bool paused) {
  (void)mstate().client.send_async(
      "media.lw_pause", paused ? "{\"paused\":true}" : "{\"paused\":false}");
}

void live_wallpaper_stop() {
  auto& s = mstate();
  {
    std::lock_guard<std::mutex> lk(s.lw_mu);
    s.lw_running.store(false, std::memory_order_release);
    s.lw_cb = nullptr;
    s.lw_gpu_cb = nullptr;
    s.lw_ud = nullptr;
    if (s.lw_pending_gpu_handle != nullptr) {
      CloseHandle(s.lw_pending_gpu_handle);
      s.lw_pending_gpu_handle = nullptr;
    }
    s.lw_pending_gpu_clear = false;
  }
  (void)s.client.send_async("media.lw_stop", "{}");
}

bool live_wallpaper_is_running() {
  return mstate().lw_running.load(std::memory_order_acquire);
}

}  // namespace winome
