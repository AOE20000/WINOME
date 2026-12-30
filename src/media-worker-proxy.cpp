// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "media-worker-proxy.h"

#include "app-index.h"
#include "worker-protocol.h"
#include "worker-shm.h"
#include "worker-supervisor.h"

#include <gtk/gtk.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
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

void on_media_worker_event(const std::string& ev, const std::string& data) {
  if (ev == "media.app_index") {
    apply_app_index_event(data);
  }
}

void on_media_worker_state(WorkerState st, const std::string& detail) {
  if (st == WorkerState::Running) {
    app_icon_neg_cache_clear();
  } else if (st == WorkerState::Restarting || st == WorkerState::Tripped) {
    g_print("[worker] media state=%s (%s)\n", worker_state_name(st),
            detail.c_str());
    auto& s = mstate();
    std::lock_guard<std::mutex> lk(s.icon_mu);
    s.icon_shm_reader.close();
    s.icon_shm_name.clear();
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
}

}  // namespace winome
