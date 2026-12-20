// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "domain-media.h"

#include "app-index.h"
#include "host-utils.h"
#include "live-wallpaper.h"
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

std::string wide_to_utf8_local(const std::wstring& w) {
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

std::string serialize_pinned_item(const StartMenuPinnedItem& p) {
  std::string out = "{\"kind\":" + std::to_string(static_cast<int>(p.kind)) +
                    ",\"value\":" + worker_json_escape(p.value) +
                    ",\"children\":[";
  for (size_t i = 0; i < p.children.size(); ++i) {
    if (i > 0) out.push_back(',');
    out += serialize_pinned_item(p.children[i]);
  }
  out += "]}";
  return out;
}

std::string serialize_app_entry(const AppEntry& e) {
  std::string out = "{\"id\":" + worker_json_escape(e.id);
  out += ",\"name\":" + worker_json_escape(e.name);
  out += ",\"name_lower\":" + worker_json_escape(e.name_lower);
  out += ",\"target_lower\":" + worker_json_escape(e.target_lower);
  out += ",\"launch_path\":" + worker_json_escape(wide_to_utf8_local(e.launch_path));
  out += ",\"target_exe\":" + worker_json_escape(wide_to_utf8_local(e.target_exe));
  out += ",\"icon_path\":" + worker_json_escape(wide_to_utf8_local(e.icon_path));
  out += ",\"icon_index\":" + std::to_string(e.icon_index);
  out += ",\"aumid\":" + worker_json_escape(wide_to_utf8_local(e.aumid));
  out += ",\"launch_url\":" + worker_json_escape(e.launch_url);
  out += ",\"is_uwp\":" + std::string(e.is_uwp ? "true" : "false");
  out += ",\"folder_name\":" + worker_json_escape(e.folder_name);
  out += ",\"folder_order\":" + std::to_string(e.folder_order);
  out += ",\"item_order\":" + std::to_string(e.item_order);
  out += ",\"from_user_programs\":" +
         std::string(e.from_user_programs ? "true" : "false");
  out.push_back('}');
  return out;
}

std::wstring app_index_cache_path() {
  wchar_t override_dir[MAX_PATH] = {};
  const DWORD len =
      GetEnvironmentVariableW(L"WINOME_CONFIG_DIR", override_dir, MAX_PATH);
  if (len > 0 && len < MAX_PATH) {
    CreateDirectoryW(override_dir, nullptr);
    return std::wstring(override_dir) + L"\\app-index-cache.json";
  }
  const std::wstring dir = app_data_dir();
  if (dir.empty())
    return {};
  return dir + L"\\app-index-cache.json";
}

std::string read_app_index_cache() {
  const std::wstring path = app_index_cache_path();
  if (path.empty())
    return {};
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE)
    return {};
  LARGE_INTEGER sz{};
  std::string out;
  if (GetFileSizeEx(f, &sz) && sz.QuadPart >= 24 &&
      sz.QuadPart <= 4LL * 1024 * 1024) {
    out.resize(static_cast<size_t>(sz.QuadPart));
    DWORD got = 0;
    if (!ReadFile(f, out.data(), static_cast<DWORD>(sz.QuadPart), &got,
                  nullptr) ||
        got != static_cast<DWORD>(sz.QuadPart)) {
      out.clear();
    }
  }
  CloseHandle(f);
  if (out.empty() || out.front() != '{' || out.back() != '}' ||
      out.find("\"entries\":[") == std::string::npos) {
    return {};
  }
  return out;
}

void write_app_index_cache_atomic(const std::string& data) {
  if (data.size() < 24 || data.size() > 4u * 1024u * 1024u)
    return;
  const std::wstring path = app_index_cache_path();
  if (path.empty())
    return;
  const std::wstring tmp = path + L".tmp";
  HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE)
    return;
  DWORD written = 0;
  const bool ok =
      WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &written,
                nullptr) &&
      written == static_cast<DWORD>(data.size());
  CloseHandle(f);
  if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
    DeleteFileW(tmp.c_str());
}

class MediaDomainHandler final : public IWorkerDomainHandler {
 public:
  MediaDomainHandler(DWORD parent_pid, uint64_t generation)
      : parent_pid_(parent_pid), generation_(generation) {}

  ~MediaDomainHandler() override { stop(); }

  void start(WorkerPipeChannel* pipe) override {
    pipe_ = pipe;
    stop_flag_.store(false, std::memory_order_release);

    // Pre-create 1 MB SHM buffer for decoded app icons (up to 256x256x4 = 256KB).
    const std::wstring icon_shm_w =
        worker_shm_name(parent_pid_, "media", "icon", generation_);
    if (icon_shm_.create(icon_shm_w, 1024u * 1024u))
      icon_shm_name_utf8_ = wide_to_utf8_local(icon_shm_w);

    // Pre-create 1 MB SHM buffer for live wallpaper thumbnails (<=320x180x4).
    const std::wstring thumb_shm_w =
        worker_shm_name(parent_pid_, "media", "lw_thumb", generation_);
    if (lw_thumb_shm_.create(thumb_shm_w, 1024u * 1024u))
      lw_thumb_shm_name_utf8_ = wide_to_utf8_local(thumb_shm_w);

    app_index_set_on_snapshot_changed(on_app_index_changed_cb, this);
    // Push last cached Start Menu / UWP snapshot immediately (< 2ms) so the
    // shell can prewarm Dash favorites and App Grid icons while GTK4 boots,
    // while the live Start Menu rescan runs quietly in the background.
    if (pipe_ != nullptr && pipe_->is_open()) {
      const std::string cached = read_app_index_cache();
      if (!cached.empty()) {
        std::lock_guard<std::mutex> plk(push_mu_);
        if (pipe_ != nullptr && pipe_->is_open()) {
          pipe_->write_frame(
              "{\"type\":\"event\",\"event\":\"media.app_index\",\"data\":" +
                  cached + "}",
              2500);
        }
      }
    }
    app_index_refresh_async(nullptr, nullptr);
  }

  void stop() override {
    if (stop_flag_.exchange(true, std::memory_order_acq_rel))
      return;

    app_index_set_on_snapshot_changed(nullptr, nullptr);
    app_index_stop_watch();
    live_wallpaper_stop();

    {
      std::lock_guard<std::mutex> plk(push_mu_);
      pipe_ = nullptr;
    }
    {
      std::lock_guard<std::mutex> lk(shm_mu_);
      icon_shm_.close();
      lw_full_shm_.close();
      lw_thumb_shm_.close();
    }
  }

  bool handle_op(const std::string& op,
                 const std::string& params_json,
                 WorkerPipeChannel* pipe,
                 std::string* out_data_json,
                 std::string* out_err) override {
    (void)pipe;

    // --- App Index ops -------------------------------------------------------
    if (op == "media.app_refresh") {
      app_index_refresh_async(nullptr, nullptr);
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "media.app_snapshot") {
      push_app_index_snapshot();
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "media.decode_entry_icon") {
      AppEntry entry;
      std::string launch_p, target_p, icon_p, aumid_s;
      int64_t icon_idx = 0, size = 64;
      bool is_uwp = false;
      (void)worker_json_get_string(params_json, "id", &entry.id);
      (void)worker_json_get_string(params_json, "launch_path", &launch_p);
      (void)worker_json_get_string(params_json, "target_exe", &target_p);
      (void)worker_json_get_string(params_json, "icon_path", &icon_p);
      (void)worker_json_get_int64(params_json, "icon_index", &icon_idx);
      (void)worker_json_get_string(params_json, "aumid", &aumid_s);
      (void)worker_json_get_bool(params_json, "is_uwp", &is_uwp);
      (void)worker_json_get_int64(params_json, "size", &size);
      entry.launch_path = utf8_to_wide_local(launch_p);
      entry.target_exe = utf8_to_wide_local(target_p);
      entry.icon_path = utf8_to_wide_local(icon_p);
      entry.icon_index = static_cast<int>(icon_idx);
      entry.aumid = utf8_to_wide_local(aumid_s);
      entry.is_uwp = is_uwp;

      RawDecodedIcon raw = app_icon_decode_entry_raw(entry, static_cast<int>(size));
      return pack_raw_icon_response(raw, out_data_json);
    }
    if (op == "media.decode_path_icon") {
      std::string path_s;
      int64_t size = 64;
      (void)worker_json_get_string(params_json, "path", &path_s);
      (void)worker_json_get_int64(params_json, "size", &size);
      RawDecodedIcon raw;
      const bool ok = app_icon_decode_path_raw_worker(
          utf8_to_wide_local(path_s), static_cast<int>(size), &raw);
      if (!ok) {
        app_icon_raw_clear(raw);
        *out_data_json = "{\"ok\":false}";
        return true;
      }
      return pack_raw_icon_response(raw, out_data_json);
    }

    // --- Live Wallpaper (WGC + D3D11) ops ------------------------------------
    if (op == "media.lw_start") {
      LiveWallpaperTarget tgt;
      uint64_t child_h = 0, cap_h = 0;
      int64_t hl = 0, ht = 0, hr = 0, hb = 0;
      int64_t cl = 0, ct = 0, cr = 0, cb = 0;
      int64_t ml = 0, mt = 0, mr = 0, mb = 0;
      bool live_stream = true;
      bool prefer_gpu = false;
      std::string proc_name;
      (void)worker_json_get_uint64(params_json, "child_hwnd", &child_h);
      (void)worker_json_get_uint64(params_json, "capture_hwnd", &cap_h);
      (void)worker_json_get_int64(params_json, "hl", &hl);
      (void)worker_json_get_int64(params_json, "ht", &ht);
      (void)worker_json_get_int64(params_json, "hr", &hr);
      (void)worker_json_get_int64(params_json, "hb", &hb);
      (void)worker_json_get_int64(params_json, "cl", &cl);
      (void)worker_json_get_int64(params_json, "ct", &ct);
      (void)worker_json_get_int64(params_json, "cr", &cr);
      (void)worker_json_get_int64(params_json, "cb", &cb);
      (void)worker_json_get_int64(params_json, "ml", &ml);
      (void)worker_json_get_int64(params_json, "mt", &mt);
      (void)worker_json_get_int64(params_json, "mr", &mr);
      (void)worker_json_get_int64(params_json, "mb", &mb);
      (void)worker_json_get_bool(params_json, "live_stream", &live_stream);
      (void)worker_json_get_bool(params_json, "prefer_gpu", &prefer_gpu);
      (void)worker_json_get_string(params_json, "proc", &proc_name);

      tgt.active = (cap_h != 0);
      tgt.engine_child_hwnd =
          reinterpret_cast<HWND>(static_cast<uintptr_t>(child_h));
      tgt.capture_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(cap_h));
      tgt.host_rect = RECT{static_cast<LONG>(hl), static_cast<LONG>(ht),
                           static_cast<LONG>(hr), static_cast<LONG>(hb)};
      tgt.child_rect = RECT{static_cast<LONG>(cl), static_cast<LONG>(ct),
                            static_cast<LONG>(cr), static_cast<LONG>(cb)};
      tgt.process_name = utf8_to_wide_local(proc_name);
      const RECT mon_rc{static_cast<LONG>(ml), static_cast<LONG>(mt),
                        static_cast<LONG>(mr), static_cast<LONG>(mb)};

      const bool ok = live_wallpaper_start_raw(
          tgt, mon_rc, live_stream, on_live_raw_frame_cb, this, prefer_gpu,
          prefer_gpu ? on_live_gpu_surface_cb : nullptr);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "media.lw_pause") {
      bool paused = false;
      (void)worker_json_get_bool(params_json, "paused", &paused);
      live_wallpaper_set_paused(paused);
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "media.lw_stop") {
      live_wallpaper_stop();
      *out_data_json = "{\"ok\":true}";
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

    *out_err = "unknown_media_op:" + op;
    return false;
  }

 private:
  bool pack_raw_icon_response(RawDecodedIcon& raw, std::string* out_data_json) {
    if (raw.bytes == nullptr || raw.width <= 0 || raw.height <= 0) {
      app_icon_raw_clear(raw);
      *out_data_json = "{\"ok\":false}";
      return true;
    }
    gsize byte_len = 0;
    const void* ptr = g_bytes_get_data(raw.bytes, &byte_len);
    if (ptr == nullptr || byte_len == 0 ||
        byte_len > icon_shm_.slot_capacity()) {
      app_icon_raw_clear(raw);
      *out_data_json = "{\"ok\":false}";
      return true;
    }

    uint64_t seq = 0;
    bool wrote = false;
    {
      std::lock_guard<std::mutex> lk(shm_mu_);
      wrote = icon_shm_.write(
          static_cast<uint32_t>(raw.width), static_cast<uint32_t>(raw.height),
          static_cast<uint32_t>(raw.width) * 4u,
          raw.unpremultiplied ? WorkerPixelFormat::Bgra8
                              : WorkerPixelFormat::Bgra8Premul,
          ptr, static_cast<uint32_t>(byte_len), raw.unpremultiplied ? 1u : 0u,
          &seq);
    }
    const int w = raw.width;
    const int h = raw.height;
    const bool unpremul = raw.unpremultiplied;
    app_icon_raw_clear(raw);
    if (!wrote) {
      *out_data_json = "{\"ok\":false}";
      return true;
    }
    char buf[160];
    std::snprintf(buf, sizeof(buf),
                  "{\"ok\":true,\"w\":%d,\"h\":%d,\"unpremul\":%s,\"seq\":%llu,",
                  w, h, unpremul ? "true" : "false",
                  static_cast<unsigned long long>(seq));
    *out_data_json = std::string(buf) + "\"shm_name\":" +
                     worker_json_escape(icon_shm_name_utf8_) + "}";
    return true;
  }

  static void on_app_index_changed_cb(void* ud) {
    auto* self = static_cast<MediaDomainHandler*>(ud);
    if (self != nullptr)
      self->push_app_index_snapshot();
  }

  void push_app_index_snapshot() {
    std::lock_guard<std::mutex> plk(push_mu_);
    if (stop_flag_.load(std::memory_order_acquire) || pipe_ == nullptr ||
        !pipe_->is_open()) {
      return;
    }
    const auto entries = app_index_get_all();
    const auto pinned = app_index_get_pinned_layout();

    std::string data = "{\"revision\":" + std::to_string(app_index_revision()) +
                       ",\"entries\":[";
    for (size_t i = 0; i < entries.size(); ++i) {
      if (i > 0) data.push_back(',');
      data += serialize_app_entry(entries[i]);
    }
    data += "],\"pinned\":[";
    for (size_t i = 0; i < pinned.size(); ++i) {
      if (i > 0) data.push_back(',');
      data += serialize_pinned_item(pinned[i]);
    }
    data += "]}";
    if (!entries.empty())
      write_app_index_cache_atomic(data);
    pipe_->write_frame(
        "{\"type\":\"event\",\"event\":\"media.app_index\",\"data\":" + data +
            "}",
        2500);
  }

  static void on_live_gpu_surface_cb(HANDLE surface_handle,
                                     int width,
                                     int height,
                                     uint64_t seq,
                                     void* ud) {
    auto* self = static_cast<MediaDomainHandler*>(ud);
    if (self == nullptr || surface_handle == nullptr || width <= 0 ||
        height <= 0 || self->stop_flag_.load(std::memory_order_acquire) ||
        self->pipe_ == nullptr || !self->pipe_->is_open()) {
      return;
    }
    char buf[256];
    std::snprintf(
        buf, sizeof(buf),
        "{\"type\":\"event\",\"event\":\"media.live_gpu\",\"data\":{"
        "\"handle\":%llu,\"worker_pid\":%lu,\"w\":%d,\"h\":%d,\"seq\":%llu}}",
        static_cast<unsigned long long>(
            reinterpret_cast<uintptr_t>(surface_handle)),
        static_cast<unsigned long>(GetCurrentProcessId()), width, height,
        static_cast<unsigned long long>(seq));
    self->pipe_->write_frame(buf, 500);
  }

  static void on_live_raw_frame_cb(const uint8_t* full_bgrx,
                                   size_t full_bytes,
                                   int full_w,
                                   int full_h,
                                   size_t full_stride,
                                   const uint8_t* thumb_bgrx,
                                   size_t thumb_bytes,
                                   int thumb_w,
                                   int thumb_h,
                                   size_t thumb_stride,
                                   void* ud) {
    auto* self = static_cast<MediaDomainHandler*>(ud);
    if (self == nullptr || self->stop_flag_.load(std::memory_order_acquire) ||
        self->pipe_ == nullptr || !self->pipe_->is_open()) {
      return;
    }
    const bool has_full =
        (full_bgrx != nullptr && full_bytes > 0 && full_w > 0 && full_h > 0);
    const bool has_thumb =
        (thumb_bgrx != nullptr && thumb_bytes > 0 && thumb_w > 0 && thumb_h > 0);
    if (!has_full && !has_thumb)
      return;

    uint64_t full_seq = 0;
    uint64_t thumb_seq = 0;
    std::string full_name;
    std::string thumb_name;
    {
      std::lock_guard<std::mutex> lk(self->shm_mu_);
      if (has_full) {
        if (!self->lw_full_shm_.is_open() ||
            self->lw_full_shm_.slot_capacity() < full_bytes) {
          const uint32_t cap = std::max<uint32_t>(
              static_cast<uint32_t>(full_bytes), 4u * 1024u * 1024u);
          ++self->lw_full_epoch_;
          const std::wstring name_w = worker_shm_name(
              self->parent_pid_, "media",
              "lw_full_" + std::to_string(self->lw_full_epoch_),
              self->generation_);
          if (!self->lw_full_shm_.create(name_w, cap))
            return;
          self->lw_full_shm_name_utf8_ = wide_to_utf8_local(name_w);
        }
        if (!self->lw_full_shm_.write(
                static_cast<uint32_t>(full_w), static_cast<uint32_t>(full_h),
                static_cast<uint32_t>(full_stride), WorkerPixelFormat::Bgrx8,
                full_bgrx, static_cast<uint32_t>(full_bytes), 0, &full_seq)) {
          return;
        }
        full_name = self->lw_full_shm_name_utf8_;
      }
      if (has_thumb && self->lw_thumb_shm_.is_open() &&
          thumb_bytes <= self->lw_thumb_shm_.slot_capacity()) {
        if (self->lw_thumb_shm_.write(
                static_cast<uint32_t>(thumb_w), static_cast<uint32_t>(thumb_h),
                static_cast<uint32_t>(thumb_stride), WorkerPixelFormat::Bgrx8,
                thumb_bgrx, static_cast<uint32_t>(thumb_bytes), 0,
                &thumb_seq)) {
          thumb_name = self->lw_thumb_shm_name_utf8_;
        }
      }
    }
    if (full_name.empty() && thumb_name.empty())
      return;

    const std::string frame =
        "{\"type\":\"event\",\"event\":\"media.live_frame\",\"data\":{"
        "\"full_shm\":" + worker_json_escape(full_name) +
        ",\"full_seq\":" + std::to_string(full_seq) +
        ",\"thumb_shm\":" + worker_json_escape(thumb_name) +
        ",\"thumb_seq\":" + std::to_string(thumb_seq) + "}}";
    self->pipe_->write_frame(frame, 500);
  }

  DWORD parent_pid_ = 0;
  uint64_t generation_ = 0;
  std::mutex push_mu_;
  WorkerPipeChannel* pipe_ = nullptr;
  std::atomic<bool> stop_flag_{false};

  std::mutex shm_mu_;
  WorkerShmDoubleBuffer icon_shm_;
  std::string icon_shm_name_utf8_;
  WorkerShmDoubleBuffer lw_full_shm_;
  std::string lw_full_shm_name_utf8_;
  uint32_t lw_full_epoch_ = 0;
  WorkerShmDoubleBuffer lw_thumb_shm_;
  std::string lw_thumb_shm_name_utf8_;
};

}  // namespace

std::unique_ptr<IWorkerDomainHandler> create_media_domain_handler(
    DWORD parent_pid,
    uint64_t generation) {
  return std::make_unique<MediaDomainHandler>(parent_pid, generation);
}

}  // namespace winome
