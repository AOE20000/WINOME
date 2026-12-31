// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "overview-wallpaper.h"
#include "config.h"
#include "host-utils.h"
#include "monitor-manager.h"
#include "overview-layout.h"
#include "plugin-host.h"
#include "win32-string.h"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace winome {

namespace {

OverviewWallpaperHostCallbacks g_wp_host{};

bool
wp_is_initialized (void)
{
  return g_wp_host.is_initialized != nullptr && g_wp_host.is_initialized ();
}

std::shared_ptr<std::atomic<bool>>
wp_alive_token (void)
{
  return g_wp_host.alive_token != nullptr ? g_wp_host.alive_token ()
                                          : nullptr;
}

bool
wp_any_view_animating (void)
{
  return g_wp_host.any_view_animating != nullptr &&
         g_wp_host.any_view_animating ();
}

uint64_t
wp_next_gpu_surface_id (void)
{
  if (g_wp_host.next_gpu_surface_id != nullptr)
    return g_wp_host.next_gpu_surface_id ();
  static std::atomic<uint64_t> s_fallback_id{1};
  return s_fallback_id.fetch_add (1, std::memory_order_relaxed);
}

constexpr size_t kMaxWallpaperAssetLru = 6;
constexpr size_t kMaxWorkspaceWallpaperSlots = 32;


uint64_t g_wallpaper_lru_seq = 0;
std::vector<std::shared_ptr<WallpaperAsset>> g_wallpaper_assets;
std::vector<WorkspaceWallpaperSlot> g_workspace_wallpapers;
std::unordered_map<HMONITOR, std::wstring> g_monitor_ids;
std::shared_ptr<WallpaperAsset> g_fallback_wallpaper_asset;
winome::ResolvedWallpaper g_fallback_wallpaper_resolved;

bool g_has_emitted_wp_baseline = false;
std::wstring g_last_emitted_wp_path;
FILETIME g_last_emitted_wp_mtime{};
uint64_t g_last_emitted_wp_size = 0;
uint32_t g_last_emitted_wp_color = 0;
winome::WallpaperKind g_last_emitted_wp_kind = winome::WallpaperKind::SolidColor;

struct WallpaperStatSnap {
  bool exists = false;
  FILETIME mtime{};
  uint64_t size = 0;
  bool operator==(const WallpaperStatSnap &o) const {
    return exists == o.exists &&
           mtime.dwLowDateTime == o.mtime.dwLowDateTime &&
           mtime.dwHighDateTime == o.mtime.dwHighDateTime &&
           size == o.size;
  }
  bool operator!=(const WallpaperStatSnap &o) const { return !(*this == o); }
};

bool g_has_transcoded_stat_baseline = false;
WallpaperStatSnap g_last_transcoded_main_stat{};
WallpaperStatSnap g_last_transcoded_000_stat{};
WallpaperStatSnap g_last_cached_image_stat{};

static WallpaperStatSnap stat_file_snap (const std::wstring &path) {
  WallpaperStatSnap snap{};
  if (path.empty ())
    return snap;
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW (path.c_str (), GetFileExInfoStandard, &fad))
    return snap;
  if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
    return snap;
  snap.exists = true;
  snap.mtime = fad.ftLastWriteTime;
  snap.size = (static_cast<uint64_t> (fad.nFileSizeHigh) << 32) |
              fad.nFileSizeLow;
  return snap;
}

}  // namespace

// --- wallpaper ----------------------------------------------------------------

static std::wstring
monitor_rect_fallback_id (const RECT &rc)
{
  wchar_t buf[64]{};
  std::swprintf (buf, sizeof (buf) / sizeof (buf[0]), L"mon:%ld,%ld,%ld,%ld",
                 rc.left, rc.top, rc.right, rc.bottom);
  return buf;
}

static std::wstring
monitor_id_for_hmonitor (HMONITOR mon, const RECT &mon_rect)
{
  if (mon != nullptr) {
    auto it = g_monitor_ids.find (mon);
    if (it != g_monitor_ids.end () && !it->second.empty ())
      return it->second;
  }
  return monitor_rect_fallback_id (mon_rect);
}

static cairo_surface_t *
texture_to_cairo_rgb24_surface (GdkTexture *tex)
{
  if (tex == nullptr)
    return nullptr;
  const int w = gdk_texture_get_width (tex);
  const int h = gdk_texture_get_height (tex);
  if (w <= 0 || h <= 0)
    return nullptr;
  cairo_surface_t *surf =
      cairo_image_surface_create (CAIRO_FORMAT_RGB24, w, h);
  if (cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy (surf);
    return nullptr;
  }
  const int dst_stride = cairo_image_surface_get_stride (surf);
  unsigned char *dst = cairo_image_surface_get_data (surf);
  // gdk_texture_download() outputs B8G8R8A8_PREMULTIPLIED, which matches
  // little-endian CAIRO_FORMAT_RGB24 (B, G, R, X bytes per pixel).
  gdk_texture_download (tex, dst, static_cast<gsize> (dst_stride));
  cairo_surface_mark_dirty (surf);
  return surf;
}

void
clear_all_wallpaper_caches (void)
{
  g_workspace_wallpapers.clear ();
  g_wallpaper_assets.clear ();
  g_monitor_ids.clear ();
  g_fallback_wallpaper_asset.reset ();
  g_fallback_wallpaper_resolved = winome::ResolvedWallpaper{};
}

bool
has_warm_wallpaper_cache (void)
{
  return !g_workspace_wallpapers.empty () ||
         g_fallback_wallpaper_asset != nullptr;
}

static void
compute_wallpaper_target_size (int *out_w, int *out_h,
                               int *out_span_w = nullptr,
                               int *out_span_h = nullptr)
{
  int target_w = GetSystemMetrics (SM_CXSCREEN);
  int target_h = GetSystemMetrics (SM_CYSCREEN);
  bool has_bounds = false;
  RECT virt_bounds{};
  for (const auto &md : enumerate_monitors ()) {
    target_w = std::max<int> (target_w, md.monitor_rect.right - md.monitor_rect.left);
    target_h = std::max<int> (target_h, md.monitor_rect.bottom - md.monitor_rect.top);
    if (!has_bounds) {
      virt_bounds = md.monitor_rect;
      has_bounds = true;
    } else {
      virt_bounds.left = std::min (virt_bounds.left, md.monitor_rect.left);
      virt_bounds.top = std::min (virt_bounds.top, md.monitor_rect.top);
      virt_bounds.right = std::max (virt_bounds.right, md.monitor_rect.right);
      virt_bounds.bottom = std::max (virt_bounds.bottom, md.monitor_rect.bottom);
    }
  }
  const int safe_w = std::max (target_w, 1280);
  const int safe_h = std::max (target_h, 720);
  if (out_w != nullptr)
    *out_w = safe_w;
  if (out_h != nullptr)
    *out_h = safe_h;
  if (out_span_w != nullptr || out_span_h != nullptr) {
    int span_w = has_bounds ? (virt_bounds.right - virt_bounds.left)
                            : GetSystemMetrics (SM_CXVIRTUALSCREEN);
    int span_h = has_bounds ? (virt_bounds.bottom - virt_bounds.top)
                            : GetSystemMetrics (SM_CYVIRTUALSCREEN);
    if (out_span_w != nullptr)
      *out_span_w = std::max (span_w, safe_w);
    if (out_span_h != nullptr)
      *out_span_h = std::max (span_h, safe_h);
  }
}

static std::shared_ptr<WallpaperAsset>
find_cached_wallpaper_asset (const DecodedWallpaperKey &key)
{
  if (!key.valid)
    return nullptr;
  for (auto &asset : g_wallpaper_assets) {
    if (asset && asset->key == key) {
      asset->last_used_seq = ++g_wallpaper_lru_seq;
      return asset;
    }
  }
  return nullptr;
}

static bool
is_wallpaper_asset_in_active_use (const std::shared_ptr<WallpaperAsset> &asset)
{
  if (!asset)
    return false;
  if (g_fallback_wallpaper_asset == asset)
    return true;
  for (const auto &slot : g_workspace_wallpapers) {
    if (slot.asset == asset)
      return true;
  }
  return false;
}

static void
insert_cached_wallpaper_asset (const std::shared_ptr<WallpaperAsset> &asset)
{
  if (!asset || !asset->key.valid)
    return;
  asset->last_used_seq = ++g_wallpaper_lru_seq;
  for (auto &existing : g_wallpaper_assets) {
    if (existing && existing->key == asset->key) {
      existing = asset;
      return;
    }
  }
  // Never evict assets that are actively referenced by current monitor /
  // virtual-desktop slots (e.g. multi-monitor setups with distinct wallpapers
  // per monitor and per desktop); only evict unreferenced historical entries.
  while (g_wallpaper_assets.size () >= kMaxWallpaperAssetLru) {
    auto oldest_unused = g_wallpaper_assets.end ();
    uint64_t oldest_seq = UINT64_MAX;
    for (auto it = g_wallpaper_assets.begin (); it != g_wallpaper_assets.end ();
         ++it) {
      if (!(*it) || !is_wallpaper_asset_in_active_use (*it)) {
        const uint64_t seq = (*it) ? (*it)->last_used_seq : 0;
        if (oldest_unused == g_wallpaper_assets.end () || seq < oldest_seq) {
          oldest_unused = it;
          oldest_seq = seq;
        }
      }
    }
    if (oldest_unused == g_wallpaper_assets.end ())
      break;
    g_wallpaper_assets.erase (oldest_unused);
  }
  g_wallpaper_assets.push_back (asset);
}

// Reclaim historical wallpaper assets (e.g. from Windows desktop slideshow
// rotations) that are no longer referenced by any workspace slot or fallback,
// retaining at most @max_unused recently used unreferenced assets.
void
prune_unused_wallpaper_assets (size_t max_unused)
{
  if (g_wallpaper_assets.empty ())
    return;
  std::vector<size_t> unused_indices;
  unused_indices.reserve (g_wallpaper_assets.size ());
  for (size_t i = 0; i < g_wallpaper_assets.size (); ++i) {
    if (!g_wallpaper_assets[i] ||
        !is_wallpaper_asset_in_active_use (g_wallpaper_assets[i])) {
      unused_indices.push_back (i);
    }
  }
  if (unused_indices.size () <= max_unused)
    return;
  std::sort (unused_indices.begin (), unused_indices.end (),
             [] (size_t a, size_t b) {
               const uint64_t sa =
                   g_wallpaper_assets[a] ? g_wallpaper_assets[a]->last_used_seq : 0;
               const uint64_t sb =
                   g_wallpaper_assets[b] ? g_wallpaper_assets[b]->last_used_seq : 0;
               return sa < sb;
             });
  const size_t to_remove = unused_indices.size () - max_unused;
  for (size_t i = 0; i < to_remove; ++i)
    g_wallpaper_assets[unused_indices[i]].reset ();
  g_wallpaper_assets.erase (
      std::remove_if (g_wallpaper_assets.begin (), g_wallpaper_assets.end (),
                      [] (const std::shared_ptr<WallpaperAsset> &a) {
                        return !a;
                      }),
      g_wallpaper_assets.end ());
}

static bool
upsert_workspace_wallpaper_slot (const WorkspaceWallpaperKey &wkey,
                                 const winome::ResolvedWallpaper &resolved,
                                 const std::shared_ptr<WallpaperAsset> &asset)
{
  const uint64_t seq = ++g_wallpaper_lru_seq;
  for (auto &slot : g_workspace_wallpapers) {
    if (slot.key == wkey) {
      const bool changed =
          slot.resolved.kind != resolved.kind ||
          slot.resolved.fit != resolved.fit ||
          slot.resolved.path != resolved.path ||
          slot.resolved.color_rgb != resolved.color_rgb ||
          slot.asset != asset;
      slot.resolved = resolved;
      slot.asset = asset;
      slot.last_used_seq = seq;
      return changed;
    }
  }
  while (g_workspace_wallpapers.size () >= kMaxWorkspaceWallpaperSlots) {
    auto oldest = std::min_element (
        g_workspace_wallpapers.begin (), g_workspace_wallpapers.end (),
        [] (const WorkspaceWallpaperSlot &a,
            const WorkspaceWallpaperSlot &b) {
          return a.last_used_seq < b.last_used_seq;
        });
    g_workspace_wallpapers.erase (oldest);
  }
  g_workspace_wallpapers.push_back (
      WorkspaceWallpaperSlot{wkey, resolved, asset, seq});
  return true;
}

bool
has_exact_workspace_wallpaper_slot (const GUID &desktop_guid,
                                    HMONITOR mon,
                                    const RECT &mon_rect)
{
  const std::wstring mon_id = monitor_id_for_hmonitor (mon, mon_rect);
  const std::wstring guid_str = winome::format_guid_braced_upper (desktop_guid);
  for (const auto &slot : g_workspace_wallpapers) {
    if (slot.key.desktop_guid == guid_str && slot.key.monitor_id == mon_id)
      return true;
  }
  return false;
}

const WorkspaceWallpaperSlot *
lookup_workspace_wallpaper_slot (const GUID &desktop_guid,
                                 HMONITOR mon,
                                 const RECT &mon_rect)
{
  const std::wstring mon_id = monitor_id_for_hmonitor (mon, mon_rect);
  const std::wstring guid_str = winome::format_guid_braced_upper (desktop_guid);
  for (auto &slot : g_workspace_wallpapers) {
    if (slot.key.desktop_guid == guid_str && slot.key.monitor_id == mon_id) {
      slot.last_used_seq = ++g_wallpaper_lru_seq;
      if (slot.asset)
        slot.asset->last_used_seq = slot.last_used_seq;
      return &slot;
    }
  }
  if (winome::is_non_null_guid (desktop_guid)) {
    const std::wstring zero_guid = winome::format_guid_braced_upper (GUID{});
    for (auto &slot : g_workspace_wallpapers) {
      if (slot.key.desktop_guid == zero_guid && slot.key.monitor_id == mon_id) {
        slot.last_used_seq = ++g_wallpaper_lru_seq;
        if (slot.asset)
          slot.asset->last_used_seq = slot.last_used_seq;
        return &slot;
      }
    }
  }
  // Newly created virtual desktops (both native and synthetic Independent-mode
  // GUIDs) inherit the monitor's current wallpaper until Windows writes a
  // per-desktop override; fall back to the most recently used cached slot on
  // this same monitor so thumbnail pills and workspace cards never flash black.
  WorkspaceWallpaperSlot *best_same_mon = nullptr;
  for (auto &slot : g_workspace_wallpapers) {
    if (slot.key.monitor_id == mon_id &&
        (best_same_mon == nullptr ||
         slot.last_used_seq > best_same_mon->last_used_seq)) {
      best_same_mon = &slot;
    }
  }
  if (best_same_mon != nullptr) {
    if (best_same_mon->asset)
      best_same_mon->asset->last_used_seq = ++g_wallpaper_lru_seq;
    return best_same_mon;
  }
  return nullptr;
}

struct DecodedWallpaperBytes {
  DecodedWallpaperKey key;
  GBytes *full_bytes = nullptr;
  int full_w = 0;
  int full_h = 0;
  int source_w = 0;  // Unscaled original image width before decode downscale
  int source_h = 0;  // Unscaled original image height before decode downscale
  gsize full_stride = 0;
  GBytes *thumb_bytes = nullptr;
  int thumb_w = 0;
  int thumb_h = 0;
  gsize thumb_stride = 0;
  cairo_surface_t *full_cairo = nullptr;
  bool fallback_from_gfile = false;
  std::string utf8_path;

  ~DecodedWallpaperBytes () {
    if (full_bytes != nullptr)
      g_bytes_unref (full_bytes);
    if (thumb_bytes != nullptr)
      g_bytes_unref (thumb_bytes);
    if (full_cairo != nullptr)
      cairo_surface_destroy (full_cairo);
  }
};

static cairo_surface_t *
pixbuf_to_cairo_rgb24_surface (GdkPixbuf *pb, uint32_t fallback_rgb)
{
  if (pb == nullptr)
    return nullptr;
  const int n_channels = gdk_pixbuf_get_n_channels (pb);
  const int bps = gdk_pixbuf_get_bits_per_sample (pb);
  const int rowstride = gdk_pixbuf_get_rowstride (pb);
  const int pw = gdk_pixbuf_get_width (pb);
  const int ph = gdk_pixbuf_get_height (pb);
  if (pw <= 0 || ph <= 0 || bps != 8 || (n_channels != 3 && n_channels != 4))
    return nullptr;
  const gsize src_line_bytes =
      static_cast<gsize> (pw) * static_cast<gsize> (n_channels);
  const gsize pix_bytes = gdk_pixbuf_get_byte_length (pb);
  const gsize required_src =
      static_cast<gsize> (ph - 1) * static_cast<gsize> (rowstride) +
      src_line_bytes;
  if (static_cast<gsize> (rowstride) < src_line_bytes ||
      pix_bytes < required_src) {
    return nullptr;
  }
  cairo_surface_t *surf =
      cairo_image_surface_create (CAIRO_FORMAT_RGB24, pw, ph);
  if (cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy (surf);
    return nullptr;
  }
  const int dst_stride = cairo_image_surface_get_stride (surf);
  unsigned char *dst = cairo_image_surface_get_data (surf);
  const guint8 *src = gdk_pixbuf_read_pixels (pb);
  if (n_channels == 3) {
    for (int y = 0; y < ph; ++y) {
      const guint8 *srow =
          src + static_cast<gsize> (y) * static_cast<gsize> (rowstride);
      unsigned char *drow =
          dst + static_cast<gsize> (y) * static_cast<gsize> (dst_stride);
      for (int x = 0; x < pw; ++x) {
        drow[x * 4 + 0] = srow[x * 3 + 2];  // B
        drow[x * 4 + 1] = srow[x * 3 + 1];  // G
        drow[x * 4 + 2] = srow[x * 3 + 0];  // R
        drow[x * 4 + 3] = 0xFFu;
      }
    }
  } else {
    const unsigned bg_r = (fallback_rgb >> 16) & 0xffu;
    const unsigned bg_g = (fallback_rgb >> 8) & 0xffu;
    const unsigned bg_b = (fallback_rgb >> 0) & 0xffu;
    for (int y = 0; y < ph; ++y) {
      const guint8 *srow =
          src + static_cast<gsize> (y) * static_cast<gsize> (rowstride);
      unsigned char *drow =
          dst + static_cast<gsize> (y) * static_cast<gsize> (dst_stride);
      for (int x = 0; x < pw; ++x) {
        const unsigned a = srow[x * 4 + 3];
        if (a == 255u) {
          drow[x * 4 + 0] = srow[x * 4 + 2];  // B
          drow[x * 4 + 1] = srow[x * 4 + 1];  // G
          drow[x * 4 + 2] = srow[x * 4 + 0];  // R
        } else {
          const unsigned inv = 255u - a;
          drow[x * 4 + 0] =
              static_cast<unsigned char> ((srow[x * 4 + 2] * a + bg_b * inv) / 255u);
          drow[x * 4 + 1] =
              static_cast<unsigned char> ((srow[x * 4 + 1] * a + bg_g * inv) / 255u);
          drow[x * 4 + 2] =
              static_cast<unsigned char> ((srow[x * 4 + 0] * a + bg_r * inv) / 255u);
        }
        drow[x * 4 + 3] = 0xFFu;
      }
    }
  }
  cairo_surface_mark_dirty (surf);
  return surf;
}

static bool
pixbuf_to_opaque_rgb_bytes (GdkPixbuf *pb, uint32_t fallback_rgb,
                            GBytes **out_bytes, int *out_w, int *out_h,
                            gsize *out_stride)
{
  if (pb == nullptr || out_bytes == nullptr || out_w == nullptr ||
      out_h == nullptr || out_stride == nullptr)
    return false;
  const int n_channels = gdk_pixbuf_get_n_channels (pb);
  const int bps = gdk_pixbuf_get_bits_per_sample (pb);
  const int rowstride = gdk_pixbuf_get_rowstride (pb);
  const int pw = gdk_pixbuf_get_width (pb);
  const int ph = gdk_pixbuf_get_height (pb);
  if (pw <= 0 || ph <= 0 || bps != 8 || (n_channels != 3 && n_channels != 4))
    return false;
  const gsize src_line_bytes =
      static_cast<gsize> (pw) * static_cast<gsize> (n_channels);
  const gsize pix_bytes = gdk_pixbuf_get_byte_length (pb);
  const gsize required_src =
      static_cast<gsize> (ph - 1) * static_cast<gsize> (rowstride) +
      src_line_bytes;
  if (static_cast<gsize> (rowstride) < src_line_bytes ||
      pix_bytes < required_src) {
    return false;
  }
  const gsize dst_stride = static_cast<gsize> (pw) * 3u;
  guint8 *packed = static_cast<guint8 *> (
      g_try_malloc_n (static_cast<gsize> (ph), dst_stride));
  if (packed == nullptr)
    return false;

  const guint8 *src = gdk_pixbuf_read_pixels (pb);
  if (n_channels == 3) {
    for (int y = 0; y < ph; ++y) {
      std::memcpy (packed + static_cast<gsize> (y) * dst_stride,
                   src + static_cast<gsize> (y) * static_cast<gsize> (rowstride),
                   dst_stride);
    }
  } else {
    const unsigned bg_r = (fallback_rgb >> 16) & 0xffu;
    const unsigned bg_g = (fallback_rgb >> 8) & 0xffu;
    const unsigned bg_b = (fallback_rgb >> 0) & 0xffu;
    for (int y = 0; y < ph; ++y) {
      const guint8 *srow =
          src + static_cast<gsize> (y) * static_cast<gsize> (rowstride);
      guint8 *drow = packed + static_cast<gsize> (y) * dst_stride;
      for (int x = 0; x < pw; ++x) {
        const unsigned a = srow[x * 4 + 3];
        if (a == 255u) {
          drow[x * 3 + 0] = srow[x * 4 + 0];
          drow[x * 3 + 1] = srow[x * 4 + 1];
          drow[x * 3 + 2] = srow[x * 4 + 2];
        } else {
          const unsigned inv = 255u - a;
          drow[x * 3 + 0] =
              static_cast<guint8> ((srow[x * 4 + 0] * a + bg_r * inv) / 255u);
          drow[x * 3 + 1] =
              static_cast<guint8> ((srow[x * 4 + 1] * a + bg_g * inv) / 255u);
          drow[x * 3 + 2] =
              static_cast<guint8> ((srow[x * 4 + 2] * a + bg_b * inv) / 255u);
        }
      }
    }
  }
  *out_bytes = g_bytes_new_take (packed, static_cast<gsize> (ph) * dst_stride);
  *out_w = pw;
  *out_h = ph;
  *out_stride = dst_stride;
  return true;
}

static std::wstring
active_wallpaper_snapshot_path_wide (void)
{
  const std::wstring dir = winome::app_data_dir ();
  if (dir.empty ())
    return {};
  return dir + L"\\active-wallpaper.png";
}

static cairo_status_t
cairo_write_win32_file_cb (void *closure,
                           const unsigned char *data,
                           unsigned int length)
{
  HANDLE h = static_cast<HANDLE> (closure);
  if (h == INVALID_HANDLE_VALUE || h == nullptr)
    return CAIRO_STATUS_WRITE_ERROR;
  DWORD total = 0;
  while (total < length) {
    DWORD written = 0;
    if (!WriteFile (h, data + total, length - total, &written, nullptr) ||
        written == 0) {
      return CAIRO_STATUS_WRITE_ERROR;
    }
    total += written;
  }
  return CAIRO_STATUS_SUCCESS;
}

static bool
write_cairo_surface_png_atomic_wide (cairo_surface_t *surf,
                                     const std::wstring &dest_w)
{
  if (surf == nullptr || dest_w.empty ())
    return false;
  const std::wstring tmp_w = dest_w + L".tmp";
  HANDLE h = CreateFileW (tmp_w.c_str (), GENERIC_WRITE, FILE_SHARE_READ,
                          nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                          nullptr);
  if (h == INVALID_HANDLE_VALUE)
    return false;
  const cairo_status_t st =
      cairo_surface_write_to_png_stream (surf, cairo_write_win32_file_cb, h);
  CloseHandle (h);
  if (st != CAIRO_STATUS_SUCCESS) {
    DeleteFileW (tmp_w.c_str ());
    return false;
  }
  for (int attempt = 0; attempt < 4; ++attempt) {
    if (MoveFileExW (tmp_w.c_str (), dest_w.c_str (),
                     MOVEFILE_REPLACE_EXISTING)) {
      return true;
    }
    Sleep (25);
  }
  DeleteFileW (tmp_w.c_str ());
  return false;
}

// Captures the live ground-truth desktop wallpaper painted by Windows' own
// win32k/Progman via PaintDesktop(HDC). This guarantees Overview and
// wallpaper.changed plugins always match what the user actually sees on their
// desktop — even when Windows 11 Slideshow updates TranscodedWallpaper /
// IDesktopWallpaper in the background without updating the live desktop.
template <typename KeyAvailPred>
static bool
capture_paint_desktop_bytes (const RECT &mon_rect,
                             int target_w,
                             int target_h,
                             bool write_snapshot_png,
                             KeyAvailPred &&key_already_available,
                             std::wstring *out_snapshot_path,
                             DecodedWallpaperKey *out_key,
                             std::unique_ptr<DecodedWallpaperBytes> *out_bytes)
{
  if (out_key == nullptr || out_bytes == nullptr)
    return false;
  out_bytes->reset ();
  if (out_snapshot_path != nullptr)
    out_snapshot_path->clear ();

  const int mw = static_cast<int> (mon_rect.right - mon_rect.left);
  const int mh = static_cast<int> (mon_rect.bottom - mon_rect.top);
  if (mw < 64 || mh < 64 || mw > 16384 || mh > 16384)
    return false;

  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof (BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = mw;
  bmi.bmiHeader.biHeight = -mh;  // top-down BGRA32
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;

  HDC mem_dc = CreateCompatibleDC (nullptr);
  if (mem_dc == nullptr)
    return false;
  void *bits = nullptr;
  HBITMAP dib =
      CreateDIBSection (mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (dib == nullptr || bits == nullptr) {
    if (dib != nullptr)
      DeleteObject (dib);
    DeleteDC (mem_dc);
    return false;
  }

  // Pre-fill DIB with a non-GDI sentinel (alpha=0xA5) before PaintDesktop so
  // we can detect unpainted boundary strips (e.g. Win32k PaintDesktop clipping
  // negative virtual-screen coordinates like mon_rect.left < 0 on secondary
  // monitors) with zero false positives even on solid-black wallpapers.
  constexpr uint32_t kPaintDesktopSentinel = 0xA5FF00FFu;
  auto *px_mut = static_cast<uint32_t *> (bits);
  const size_t total_px = static_cast<size_t> (mw) * static_cast<size_t> (mh);
  std::fill (px_mut, px_mut + total_px, kPaintDesktopSentinel);

  HGDIOBJ old_bmp = SelectObject (mem_dc, dib);
  SetViewportOrgEx (mem_dc, -mon_rect.left, -mon_rect.top, nullptr);
  SetBrushOrgEx (mem_dc, -mon_rect.left, -mon_rect.top, nullptr);
  const BOOL painted = PaintDesktop (mem_dc);
  GdiFlush ();

  if (!painted) {
    SelectObject (mem_dc, old_bmp);
    DeleteObject (dib);
    DeleteDC (mem_dc);
    return false;
  }

  // Validate boundary edges & interior against unpainted sentinel / all-zero
  // capture (locked/secure desktop or negative-origin clipping) so file-decode
  // fallback seamlessly prevents blank left/top seams.
  const auto *px = static_cast<const uint32_t *> (bits);
  if (!winome::validate_paint_desktop_capture (px, mw, mh,
                                               kPaintDesktopSentinel)) {
    SelectObject (mem_dc, old_bmp);
    DeleteObject (dib);
    DeleteDC (mem_dc);
    return false;
  }

  // Compute 64-bit FNV-1a fingerprint on a 40x40 grid.
  uint64_t hash = 14695981039346656037ULL;
  const int step_x = std::max (1, mw / 40);
  const int step_y = std::max (1, mh / 40);
  for (int y = step_y / 2; y < mh; y += step_y) {
    const uint32_t *row = px + static_cast<size_t> (y) * static_cast<size_t> (mw);
    for (int x = step_x / 2; x < mw; x += step_x) {
      const uint32_t rgb = row[x] & 0x00FFFFFFu;
      hash ^= static_cast<uint64_t> (rgb);
      hash *= 1099511628211ULL;
    }
  }

  std::wstring snap_path;
  if (write_snapshot_png)
    snap_path = active_wallpaper_snapshot_path_wide ();

  DecodedWallpaperKey dkey{};
  if (!snap_path.empty ()) {
    dkey.path = snap_path;
  } else {
    wchar_t tag[96]{};
    std::swprintf (tag, sizeof (tag) / sizeof (tag[0]),
                   L"<paint-desktop>:%ld,%ld,%dx%d", mon_rect.left,
                   mon_rect.top, mw, mh);
    dkey.path = tag;
  }
  dkey.mtime.dwLowDateTime = static_cast<DWORD> (hash & 0xFFFFFFFFULL);
  dkey.mtime.dwHighDateTime = static_cast<DWORD> ((hash >> 32) & 0xFFFFFFFFULL);
  dkey.size = hash;
  dkey.target_w = target_w;
  dkey.target_h = target_h;
  dkey.valid = true;

  const bool snap_exists =
      snap_path.empty () || stat_file_snap (snap_path).exists;
  if (snap_exists && key_already_available (dkey)) {
    SelectObject (mem_dc, old_bmp);
    DeleteObject (dib);
    DeleteDC (mem_dc);
    *out_key = std::move (dkey);
    if (out_snapshot_path != nullptr)
      *out_snapshot_path = std::move (snap_path);
    return true;
  }

  int scaled_w = mw;
  int scaled_h = mh;
  winome::compute_wallpaper_decode_dimensions (mw, mh, target_w, target_h,
                                               &scaled_w, &scaled_h);
  cairo_surface_t *src_surf = cairo_image_surface_create_for_data (
      static_cast<unsigned char *> (bits), CAIRO_FORMAT_RGB24, mw, mh, mw * 4);
  cairo_surface_t *full_cairo =
      cairo_image_surface_create (CAIRO_FORMAT_RGB24, scaled_w, scaled_h);
  if (src_surf == nullptr || cairo_surface_status (src_surf) != CAIRO_STATUS_SUCCESS ||
      full_cairo == nullptr || cairo_surface_status (full_cairo) != CAIRO_STATUS_SUCCESS) {
    if (src_surf != nullptr)
      cairo_surface_destroy (src_surf);
    if (full_cairo != nullptr)
      cairo_surface_destroy (full_cairo);
    SelectObject (mem_dc, old_bmp);
    DeleteObject (dib);
    DeleteDC (mem_dc);
    return false;
  }

  {
    cairo_t *cr = cairo_create (full_cairo);
    if (scaled_w != mw || scaled_h != mh) {
      cairo_scale (cr, static_cast<double> (scaled_w) / mw,
                   static_cast<double> (scaled_h) / mh);
    }
    cairo_set_source_surface (cr, src_surf, 0.0, 0.0);
    cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_BILINEAR);
    cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint (cr);
    cairo_destroy (cr);
    cairo_surface_flush (full_cairo);
  }

  // Write the primary monitor's exact desktop snapshot to active-wallpaper.png
  // so plugins (e.g. overview-blur) render the exact same image & crop.
  if (write_snapshot_png && !snap_path.empty ()) {
    if (!write_cairo_surface_png_atomic_wide (src_surf, snap_path))
      snap_path.clear ();
  }

  cairo_surface_destroy (src_surf);
  SelectObject (mem_dc, old_bmp);
  DeleteObject (dib);
  DeleteDC (mem_dc);

  // Build compact <= 320x180 24bpp RGB thumbnail directly from full_cairo.
  auto out = std::make_unique<DecodedWallpaperBytes> ();
  out->key = dkey;
  out->source_w = mw;
  out->source_h = mh;
  out->full_cairo = full_cairo;
  const double ts = std::min ({320.0 / scaled_w, 180.0 / scaled_h, 1.0});
  const int tw = std::max (1, static_cast<int> (std::lround (scaled_w * ts)));
  const int th = std::max (1, static_cast<int> (std::lround (scaled_h * ts)));
  cairo_surface_t *thumb_surf =
      cairo_image_surface_create (CAIRO_FORMAT_RGB24, tw, th);
  if (thumb_surf != nullptr &&
      cairo_surface_status (thumb_surf) == CAIRO_STATUS_SUCCESS) {
    cairo_t *tcr = cairo_create (thumb_surf);
    cairo_scale (tcr, static_cast<double> (tw) / scaled_w,
                 static_cast<double> (th) / scaled_h);
    cairo_set_source_surface (tcr, full_cairo, 0.0, 0.0);
    cairo_pattern_set_filter (cairo_get_source (tcr), CAIRO_FILTER_BILINEAR);
    cairo_set_operator (tcr, CAIRO_OPERATOR_SOURCE);
    cairo_paint (tcr);
    cairo_destroy (tcr);
    cairo_surface_flush (thumb_surf);

    const gsize tstride = static_cast<gsize> (tw) * 3u;
    guint8 *packed = static_cast<guint8 *> (
        g_try_malloc (static_cast<gsize> (th) * tstride));
    if (packed != nullptr) {
      const unsigned char *sdata = cairo_image_surface_get_data (thumb_surf);
      const int sstride = cairo_image_surface_get_stride (thumb_surf);
      for (int y = 0; y < th; ++y) {
        const auto *srow = reinterpret_cast<const uint32_t *> (
            sdata + static_cast<size_t> (y) * static_cast<size_t> (sstride));
        guint8 *drow = packed + static_cast<size_t> (y) * tstride;
        for (int x = 0; x < tw; ++x) {
          const uint32_t p = srow[x];
          drow[x * 3 + 0] = static_cast<guint8> ((p >> 16) & 0xFFu);
          drow[x * 3 + 1] = static_cast<guint8> ((p >> 8) & 0xFFu);
          drow[x * 3 + 2] = static_cast<guint8> (p & 0xFFu);
        }
      }
      out->thumb_bytes =
          g_bytes_new_take (packed, static_cast<gsize> (th) * tstride);
      out->thumb_w = tw;
      out->thumb_h = th;
      out->thumb_stride = tstride;
    }
    cairo_surface_destroy (thumb_surf);
  }

  *out_key = std::move (dkey);
  *out_bytes = std::move (out);
  if (out_snapshot_path != nullptr)
    *out_snapshot_path = std::move (snap_path);
  return true;
}

static DecodedWallpaperKey
stat_wallpaper_key (const std::wstring &path, int target_w, int target_h)
{
  DecodedWallpaperKey key{};
  if (path.empty ())
    return key;
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW (path.c_str (), GetFileExInfoStandard, &fad))
    return key;
  if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
    return key;
  key.path = path;
  key.mtime = fad.ftLastWriteTime;
  key.size = (static_cast<uint64_t> (fad.nFileSizeHigh) << 32) |
             fad.nFileSizeLow;
  key.target_w = target_w;
  key.target_h = target_h;
  key.valid = (key.size > 0);
  return key;
}

static std::unique_ptr<DecodedWallpaperBytes>
decode_wallpaper_file_bytes (const DecodedWallpaperKey &key,
                             uint32_t fallback_rgb)
{
  if (!key.valid)
    return nullptr;
  const std::string utf8 = wide_to_utf8 (key.path);
  if (utf8.empty ())
    return nullptr;

  int img_w = 0, img_h = 0;
  GdkPixbuf *base_pb = nullptr;
  for (int attempt = 0; attempt < 2 && base_pb == nullptr; ++attempt) {
    if (attempt > 0)
      Sleep (30);
    if (gdk_pixbuf_get_file_info (utf8.c_str (), &img_w, &img_h) != nullptr &&
        img_w > 0 && img_h > 0) {
      int scaled_w = img_w;
      int scaled_h = img_h;
      winome::compute_wallpaper_decode_dimensions (
          img_w, img_h, key.target_w, key.target_h, &scaled_w, &scaled_h);
      if (scaled_w < img_w || scaled_h < img_h) {
        base_pb = gdk_pixbuf_new_from_file_at_scale (utf8.c_str (), scaled_w,
                                                     scaled_h, FALSE, nullptr);
      } else {
        base_pb = gdk_pixbuf_new_from_file (utf8.c_str (), nullptr);
      }
    }
  }

  auto out = std::make_unique<DecodedWallpaperBytes> ();
  out->key = key;
  out->source_w = img_w;
  out->source_h = img_h;
  if (base_pb == nullptr) {
    out->fallback_from_gfile = true;
    out->utf8_path = utf8;
    return out;
  }

  // Pre-build the CAIRO_FORMAT_RGB24 image surface directly from GdkPixbuf off
  // the GTK main thread so we never allocate or retain a duplicate full-size
  // 24bpp GdkTexture alongside full_cairo (saving ~43% wallpaper RAM).
  out->full_cairo = pixbuf_to_cairo_rgb24_surface (base_pb, fallback_rgb);
  bool ok = (out->full_cairo != nullptr);
  if (!ok) {
    ok = pixbuf_to_opaque_rgb_bytes (base_pb, fallback_rgb, &out->full_bytes,
                                     &out->full_w, &out->full_h,
                                     &out->full_stride);
  }
  if (ok) {
    const int bw = gdk_pixbuf_get_width (base_pb);
    const int bh = gdk_pixbuf_get_height (base_pb);
    if (bw > 0 && bh > 0) {
      double ts = std::min ({320.0 / bw, 180.0 / bh, 1.0});
      int tw = std::max (1, static_cast<int> (std::lround (bw * ts)));
      int th = std::max (1, static_cast<int> (std::lround (bh * ts)));
      GdkPixbuf *tpb =
          (tw < bw || th < bh)
              ? gdk_pixbuf_scale_simple (base_pb, tw, th, GDK_INTERP_BILINEAR)
              : g_object_ref (base_pb);
      if (tpb != nullptr) {
        pixbuf_to_opaque_rgb_bytes (tpb, fallback_rgb, &out->thumb_bytes,
                                    &out->thumb_w, &out->thumb_h,
                                    &out->thumb_stride);
        g_object_unref (tpb);
      }
    }
  }
  g_object_unref (base_pb);
  if (!ok)
    return nullptr;
  return out;
}

static std::shared_ptr<WallpaperAsset>
materialize_wallpaper_asset (DecodedWallpaperBytes &bytes)
{
  GdkTexture *full_tex = nullptr;
  GdkTexture *thumb_tex = nullptr;
  cairo_surface_t *full_cairo = nullptr;

  if (bytes.thumb_bytes != nullptr && bytes.thumb_w > 0 && bytes.thumb_h > 0) {
    thumb_tex = gdk_memory_texture_new (
        bytes.thumb_w, bytes.thumb_h, GDK_MEMORY_R8G8B8, bytes.thumb_bytes,
        bytes.thumb_stride);
  }

  if (bytes.full_cairo != nullptr) {
    full_cairo = bytes.full_cairo;
    bytes.full_cairo = nullptr;
  } else if (bytes.full_bytes != nullptr && bytes.full_w > 0 && bytes.full_h > 0) {
    full_tex = gdk_memory_texture_new (bytes.full_w, bytes.full_h,
                                       GDK_MEMORY_R8G8B8, bytes.full_bytes,
                                       bytes.full_stride);
  } else if (bytes.fallback_from_gfile && !bytes.utf8_path.empty ()) {
    GFile *file = g_file_new_for_path (bytes.utf8_path.c_str ());
    full_tex = gdk_texture_new_from_file (file, nullptr);
    g_object_unref (file);
  }

  if (full_cairo == nullptr && full_tex != nullptr) {
    full_cairo = texture_to_cairo_rgb24_surface (full_tex);
    // Keep full_tex only if Cairo conversion failed or if no thumbnail exists
    // yet for the workspace thumbnail strip.
    if (full_cairo != nullptr && thumb_tex != nullptr)
      g_clear_object (&full_tex);
  }

  if (full_cairo == nullptr && full_tex == nullptr) {
    g_clear_object (&thumb_tex);
    return nullptr;
  }

  auto asset = std::make_shared<WallpaperAsset> ();
  asset->key = bytes.key;
  asset->full_tex = full_tex;
  asset->thumb_tex = thumb_tex;
  asset->full_cairo = full_cairo;
  if (bytes.source_w > 0 && bytes.source_h > 0) {
    asset->source_w = bytes.source_w;
    asset->source_h = bytes.source_h;
  } else if (full_cairo != nullptr) {
    asset->source_w = cairo_image_surface_get_width (full_cairo);
    asset->source_h = cairo_image_surface_get_height (full_cairo);
  } else if (full_tex != nullptr) {
    asset->source_w = gdk_texture_get_width (full_tex);
    asset->source_h = gdk_texture_get_height (full_tex);
  }
  asset->gpu_surface_id =
      wp_next_gpu_surface_id ();
  insert_cached_wallpaper_asset (asset);
  return asset;
}

static gint64 g_wallpaper_last_validated_us = 0;

void
load_wallpapers_sync_for_monitor (HMONITOR monitor,
                                  const RECT &mon_rect,
                                  const std::vector<vd::DesktopInfo> &desktops,
                                  int active_index)
{
  int target_w = 0, target_h = 0, span_w = 0, span_h = 0;
  compute_wallpaper_target_size (&target_w, &target_h, &span_w, &span_h);

  std::vector<GUID> guids;
  if (desktops.empty ()) {
    guids.push_back (GUID{});
  } else {
    guids.reserve (desktops.size ());
    for (const auto &d : desktops)
      guids.push_back (d.id);
  }

  std::wstring mon_id;
  std::vector<winome::ResolvedWallpaper> resolved =
      winome::resolve_workspace_wallpapers (mon_rect, guids, active_index,
                                            &mon_id);
  if (monitor != nullptr && !mon_id.empty ())
    g_monitor_ids[monitor] = mon_id;

  const int safe_active =
      (active_index >= 0 && active_index < static_cast<int> (resolved.size ()))
          ? active_index
          : 0;

  // Ground-truth live desktop capture for the active desktop (and any
  // non-per-desktop shared workspaces on this monitor).
  const HMONITOR primary_mon = winome::monitor_manager_primary_monitor ();
  const bool is_primary =
      (primary_mon == nullptr || monitor == nullptr || monitor == primary_mon);
  bool have_paint_desktop = false;
  DecodedWallpaperKey pd_key{};
  std::shared_ptr<WallpaperAsset> pd_asset;
  std::wstring pd_snap_path;
  if (safe_active < static_cast<int> (resolved.size ()) &&
      resolved[safe_active].kind == winome::WallpaperKind::Image) {
    std::unique_ptr<DecodedWallpaperBytes> pd_bytes;
    auto cache_hit = [&] (const DecodedWallpaperKey &k) -> bool {
      pd_asset = find_cached_wallpaper_asset (k);
      return pd_asset != nullptr;
    };
    if (capture_paint_desktop_bytes (mon_rect, target_w, target_h, is_primary,
                                     cache_hit, &pd_snap_path, &pd_key,
                                     &pd_bytes)) {
      if (!pd_asset && pd_bytes)
        pd_asset = materialize_wallpaper_asset (*pd_bytes);
      have_paint_desktop = (pd_asset != nullptr);
    }
  }

  for (size_t i = 0; i < resolved.size () && i < guids.size (); ++i) {
    auto rw = resolved[i];
    std::shared_ptr<WallpaperAsset> asset;
    if (have_paint_desktop && rw.kind == winome::WallpaperKind::Image &&
        (static_cast<int> (i) == safe_active || !rw.per_desktop)) {
      rw.fit = winome::WallpaperFit::Fill;
      if (is_primary && !pd_snap_path.empty ())
        rw.path = pd_snap_path;
      asset = pd_asset;
    } else if (rw.kind == winome::WallpaperKind::Image && !rw.path.empty ()) {
      const int req_w =
          (rw.fit == winome::WallpaperFit::Span) ? span_w : target_w;
      const int req_h =
          (rw.fit == winome::WallpaperFit::Span) ? span_h : target_h;
      DecodedWallpaperKey dkey = stat_wallpaper_key (rw.path, req_w, req_h);
      asset = find_cached_wallpaper_asset (dkey);
      if (!asset && dkey.valid) {
        if (auto bytes = decode_wallpaper_file_bytes (dkey, rw.color_rgb))
          asset = materialize_wallpaper_asset (*bytes);
      }
    }
    const WorkspaceWallpaperKey wkey{
        winome::format_guid_braced_upper (guids[i]), mon_id};
    upsert_workspace_wallpaper_slot (wkey, rw, asset);
    if (static_cast<int> (i) == safe_active) {
      if (should_update_primary_fallback_wallpaper (
              is_primary, g_fallback_wallpaper_asset != nullptr)) {
        g_fallback_wallpaper_asset = asset;
        g_fallback_wallpaper_resolved = rw;
      }
      if (is_primary) {
        const bool has_stat = (asset && asset->key.valid);
        const FILETIME cur_mtime = has_stat ? asset->key.mtime : FILETIME{};
        const uint64_t cur_size = has_stat ? asset->key.size : 0;
        const bool wp_diff =
            !g_has_emitted_wp_baseline ||
            rw.kind != g_last_emitted_wp_kind ||
            rw.path != g_last_emitted_wp_path ||
            rw.color_rgb != g_last_emitted_wp_color ||
            (has_stat &&
             (cur_mtime.dwLowDateTime != g_last_emitted_wp_mtime.dwLowDateTime ||
              cur_mtime.dwHighDateTime != g_last_emitted_wp_mtime.dwHighDateTime ||
              cur_size != g_last_emitted_wp_size));
        const bool was_initialized = g_has_emitted_wp_baseline;
        g_has_emitted_wp_baseline = true;
        g_last_emitted_wp_kind = rw.kind;
        g_last_emitted_wp_path = rw.path;
        g_last_emitted_wp_color = rw.color_rgb;
        g_last_emitted_wp_mtime = cur_mtime;
        g_last_emitted_wp_size = cur_size;
        const std::string wp_utf8 = wide_to_utf8 (rw.path);
        if (!was_initialized) {
          winome::plugin_host_set_wallpaper_context (wp_utf8);
        } else if (wp_diff) {
          winome::plugin_host_emit_wallpaper_changed (
              wide_to_utf8 (mon_id), wp_utf8, rw.color_rgb);
        }
      }
    }
  }
  prune_unused_wallpaper_assets (1);
  g_wallpaper_last_validated_us = g_get_monotonic_time ();
}


struct AsyncMonitorResolvedBatch {
  HMONITOR monitor = nullptr;
  std::wstring monitor_id;
  std::vector<GUID> guids;
  std::vector<winome::ResolvedWallpaper> resolved;
  std::vector<DecodedWallpaperKey> asset_keys;
  int active_index = 0;
};

struct AsyncWallpaperBatchResult {
  std::shared_ptr<std::atomic<bool>> alive;
  uint64_t seq = 0;
  uint64_t topology_gen = 0;
  bool force_decode = false;
  bool only_if_changed = false;
  std::vector<std::unique_ptr<DecodedWallpaperBytes>> decoded;
  std::vector<AsyncMonitorResolvedBatch> monitors;
};

static std::atomic<bool> g_wallpaper_refresh_in_flight{false};
static std::atomic<bool> g_wallpaper_refresh_pending{false};
static std::atomic<bool> g_wallpaper_refresh_pending_force{false};
static std::atomic<bool> g_wallpaper_refresh_pending_only_changed{true};
static std::atomic<uint64_t> g_wallpaper_batch_next_seq{0};
static uint64_t g_wallpaper_batch_committed_seq = 0;
static guint g_wallpaper_open_validate_timer = 0;
static guint g_wallpaper_sync_defer_timer = 0;
static bool g_wallpaper_sync_defer_redraw = false;


static gboolean
deferred_open_wallpaper_validate_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_wallpaper_open_validate_timer = 0;
  if (!wp_is_initialized ())
    return G_SOURCE_REMOVE;
  if (wp_any_view_animating ()) {
    g_wallpaper_open_validate_timer = g_timeout_add_full (
        G_PRIORITY_LOW, 120, deferred_open_wallpaper_validate_cb, nullptr,
        nullptr);
    return G_SOURCE_REMOVE;
  }
  const bool p_force =
      g_wallpaper_refresh_pending_force.exchange (false, std::memory_order_acq_rel);
  const bool p_only_changed = g_wallpaper_refresh_pending_only_changed.exchange (
      true, std::memory_order_acq_rel);
  g_wallpaper_refresh_pending.store (false, std::memory_order_release);
  start_workspace_wallpapers_refresh_async (p_force, p_only_changed);
  return G_SOURCE_REMOVE;
}

void
schedule_open_wallpaper_validate_async (guint delay_ms)
{
  if (!wp_is_initialized () || g_wallpaper_open_validate_timer != 0)
    return;
  g_wallpaper_open_validate_timer = g_timeout_add_full (
      G_PRIORITY_LOW, delay_ms, deferred_open_wallpaper_validate_cb, nullptr,
      nullptr);
}

static gboolean
deferred_wallpaper_sync_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_wallpaper_sync_defer_timer = 0;
  if (!wp_is_initialized ())
    return G_SOURCE_REMOVE;
  if (wp_any_view_animating ()) {
    g_wallpaper_sync_defer_timer = g_timeout_add_full (
        G_PRIORITY_LOW, 60, deferred_wallpaper_sync_cb, nullptr, nullptr);
    return G_SOURCE_REMOVE;
  }
  const bool redraw = g_wallpaper_sync_defer_redraw;
  g_wallpaper_sync_defer_redraw = false;
  if (g_wp_host.sync_all_open_views != nullptr)
    g_wp_host.sync_all_open_views (redraw);
  return G_SOURCE_REMOVE;
}

static gboolean
on_async_wallpaper_batch_ready (gpointer user_data)
{
  std::unique_ptr<AsyncWallpaperBatchResult> res (
      static_cast<AsyncWallpaperBatchResult *> (user_data));
  const bool alive = res->alive && res->alive->load (std::memory_order_acquire);
  if (alive && wp_is_initialized () && wp_any_view_animating ()) {
    // Never materialize textures, run plugin wallpaper callbacks, or trigger
    // DComp GPU uploads mid-animation (e.g. during a Windows slideshow tick).
    // Re-queue at low priority so the new wallpaper commits cleanly right after
    // the animation settles.
    g_timeout_add_full (G_PRIORITY_LOW, 60, on_async_wallpaper_batch_ready,
                        res.release (), nullptr);
    return G_SOURCE_REMOVE;
  }
  if (alive && wp_is_initialized () &&
      res->topology_gen != 0 &&
      res->topology_gen != winome::monitor_manager_topology_generation ()) {
    // Discard stale wallpaper batch started before a display hot-plug/unplug
    // so Monitor 2's wallpaper can never leak back onto the new topology.
    start_workspace_wallpapers_refresh_async (false, false);
    return G_SOURCE_REMOVE;
  }
  if (alive && wp_is_initialized () &&
      res->seq >= g_wallpaper_batch_committed_seq) {
    if (res->seq > g_wallpaper_batch_committed_seq)
      g_wallpaper_batch_committed_seq = res->seq;
    g_wallpaper_last_validated_us = g_get_monotonic_time ();
    std::vector<std::shared_ptr<WallpaperAsset>> newly_materialized;
    newly_materialized.reserve (res->decoded.size ());
    for (const auto &item : res->decoded) {
      if (!item)
        continue;
      if (auto asset = materialize_wallpaper_asset (*item))
        newly_materialized.push_back (std::move (asset));
    }

    auto resolve_asset_for_key =
        [&] (const DecodedWallpaperKey &dkey) -> std::shared_ptr<WallpaperAsset> {
      if (!dkey.valid)
        return nullptr;
      for (const auto &asset : newly_materialized) {
        if (asset && asset->key == dkey)
          return asset;
      }
      return find_cached_wallpaper_asset (dkey);
    };

    bool any_changed = false;
    bool have_primary_wp = false;
    std::wstring primary_wp_mon_id;
    winome::ResolvedWallpaper primary_wp_resolved{};
    DecodedWallpaperKey primary_wp_dkey{};
    const HMONITOR primary_mon = winome::monitor_manager_primary_monitor ();
    std::vector<WorkspaceWallpaperKey> live_slot_keys;
    for (const auto &mb : res->monitors) {
      if (mb.monitor != nullptr && !mb.monitor_id.empty ())
        g_monitor_ids[mb.monitor] = mb.monitor_id;
      const int safe_active =
          (mb.active_index >= 0 &&
           mb.active_index < static_cast<int> (mb.resolved.size ()))
              ? mb.active_index
              : 0;
      for (size_t i = 0; i < mb.resolved.size () && i < mb.guids.size (); ++i) {
        const auto &rw = mb.resolved[i];
        std::shared_ptr<WallpaperAsset> asset;
        if (rw.kind == winome::WallpaperKind::Image &&
            i < mb.asset_keys.size ()) {
          asset = resolve_asset_for_key (mb.asset_keys[i]);
        }
        const WorkspaceWallpaperKey wkey{
            winome::format_guid_braced_upper (mb.guids[i]), mb.monitor_id};
        live_slot_keys.push_back (wkey);
        if (upsert_workspace_wallpaper_slot (wkey, rw, asset))
          any_changed = true;
        if (static_cast<int> (i) == safe_active) {
          const bool is_primary_mon =
              (primary_mon == nullptr || mb.monitor == nullptr ||
               mb.monitor == primary_mon || res->monitors.size () == 1);
          if (should_update_primary_fallback_wallpaper (
                  is_primary_mon, g_fallback_wallpaper_asset != nullptr)) {
            g_fallback_wallpaper_asset = asset;
            g_fallback_wallpaper_resolved = rw;
          }
          if (!have_primary_wp || is_primary_mon) {
            have_primary_wp = true;
            primary_wp_mon_id = mb.monitor_id;
            primary_wp_resolved = rw;
            if (i < mb.asset_keys.size ())
              primary_wp_dkey = mb.asset_keys[i];
            else
              primary_wp_dkey = DecodedWallpaperKey{};
          }
        }
      }
    }
    if (have_primary_wp) {
      const bool wp_diff =
          !g_has_emitted_wp_baseline ||
          primary_wp_resolved.kind != g_last_emitted_wp_kind ||
          primary_wp_resolved.path != g_last_emitted_wp_path ||
          primary_wp_resolved.color_rgb != g_last_emitted_wp_color ||
          (primary_wp_dkey.valid &&
           (primary_wp_dkey.mtime.dwLowDateTime !=
                g_last_emitted_wp_mtime.dwLowDateTime ||
            primary_wp_dkey.mtime.dwHighDateTime !=
                g_last_emitted_wp_mtime.dwHighDateTime ||
            primary_wp_dkey.size != g_last_emitted_wp_size));
      const bool was_initialized = g_has_emitted_wp_baseline;
      g_has_emitted_wp_baseline = true;
      g_last_emitted_wp_kind = primary_wp_resolved.kind;
      g_last_emitted_wp_path = primary_wp_resolved.path;
      g_last_emitted_wp_color = primary_wp_resolved.color_rgb;
      if (primary_wp_dkey.valid) {
        g_last_emitted_wp_mtime = primary_wp_dkey.mtime;
        g_last_emitted_wp_size = primary_wp_dkey.size;
      } else {
        g_last_emitted_wp_mtime = FILETIME{};
        g_last_emitted_wp_size = 0;
      }
      const std::string wp_utf8 =
          wide_to_utf8 (primary_wp_resolved.path);
      if (!was_initialized) {
        winome::plugin_host_set_wallpaper_context (wp_utf8);
      } else if (wp_diff) {
        winome::plugin_host_emit_wallpaper_changed (
            wide_to_utf8 (primary_wp_mon_id), wp_utf8,
            primary_wp_resolved.color_rgb);
      }
    }
    // Drop slots for disconnected monitors or removed virtual desktops so
    // their wallpaper assets do not remain pinned in RAM indefinitely.
    if (!live_slot_keys.empty ()) {
      g_workspace_wallpapers.erase (
          std::remove_if (
              g_workspace_wallpapers.begin (), g_workspace_wallpapers.end (),
              [&] (const WorkspaceWallpaperSlot &slot) {
                for (const auto &lk : live_slot_keys) {
                  if (slot.key == lk)
                    return false;
                }
                return true;
              }),
          g_workspace_wallpapers.end ());
    }
    prune_unused_wallpaper_assets (1);

    if (any_changed || !res->only_if_changed) {
      const bool redraw = any_changed || !res->only_if_changed;
      if (wp_any_view_animating ()) {
        g_wallpaper_sync_defer_redraw = g_wallpaper_sync_defer_redraw || redraw;
        if (g_wallpaper_sync_defer_timer == 0) {
          g_wallpaper_sync_defer_timer = g_timeout_add_full (
              G_PRIORITY_LOW, 60, deferred_wallpaper_sync_cb, nullptr, nullptr);
        }
      } else {
        if (g_wp_host.sync_all_open_views != nullptr)
    g_wp_host.sync_all_open_views (redraw);
      }
    }
  }

  if (alive && wp_is_initialized () &&
      g_wallpaper_refresh_pending.exchange (false, std::memory_order_acq_rel)) {
    const bool p_force =
        g_wallpaper_refresh_pending_force.exchange (false, std::memory_order_acq_rel);
    const bool p_only_changed = g_wallpaper_refresh_pending_only_changed.exchange (
        true, std::memory_order_acq_rel);
    start_workspace_wallpapers_refresh_async (p_force, p_only_changed);
  }
  return G_SOURCE_REMOVE;
}


void
start_workspace_wallpapers_refresh_async (bool force_decode,
                                          bool only_if_changed)
{
  auto alive = wp_alive_token ();
  if (!alive)
    return;
  if (wp_any_view_animating ()) {
    if (force_decode)
      g_wallpaper_refresh_pending_force.store (true, std::memory_order_release);
    if (!only_if_changed)
      g_wallpaper_refresh_pending_only_changed.store (false, std::memory_order_release);
    g_wallpaper_refresh_pending.store (true, std::memory_order_release);
    schedule_open_wallpaper_validate_async (120);
    return;
  }
  if (g_wallpaper_refresh_in_flight.exchange (true, std::memory_order_acq_rel)) {
    if (force_decode)
      g_wallpaper_refresh_pending_force.store (true, std::memory_order_release);
    if (!only_if_changed)
      g_wallpaper_refresh_pending_only_changed.store (false, std::memory_order_release);
    g_wallpaper_refresh_pending.store (true, std::memory_order_release);
    return;
  }

  std::vector<AsyncMonitorProbeSpec> specs;
  if (g_wp_host.collect_probe_targets != nullptr)
    g_wp_host.collect_probe_targets (&specs);
  if (specs.empty ()) {
    g_wallpaper_refresh_in_flight.store (false, std::memory_order_release);
    return;
  }

  int target_w = 0, target_h = 0, span_w = 0, span_h = 0;
  compute_wallpaper_target_size (&target_w, &target_h, &span_w, &span_h);

  std::vector<DecodedWallpaperKey> cached_keys;
  if (!force_decode) {
    cached_keys.reserve (g_wallpaper_assets.size ());
    for (const auto &asset : g_wallpaper_assets) {
      if (asset && asset->key.valid)
        cached_keys.push_back (asset->key);
    }
  }

  const HMONITOR primary_mon_hint = winome::monitor_manager_primary_monitor ();
  const uint64_t start_topology_gen =
      winome::monitor_manager_topology_generation ();
  
  std::thread ([alive, specs = std::move (specs),
                cached_keys = std::move (cached_keys), primary_mon_hint,
                start_topology_gen, target_w, target_h, span_w, span_h,
                force_decode, only_if_changed] () mutable {
    struct RefreshResetGuard {
      ~RefreshResetGuard () {
        g_wallpaper_refresh_in_flight.store (false, std::memory_order_release);
      }
    } reset_guard;
    // Run wallpaper decode/downscale below normal priority so it never steals
    // CPU slices from the 60fps GTK Overview animation thread.
    SetThreadPriority (GetCurrentThread (), THREAD_PRIORITY_BELOW_NORMAL);
    if (!alive->load (std::memory_order_acquire))
      return;

    auto batch = std::make_unique<AsyncWallpaperBatchResult> ();
    batch->alive = alive;
    batch->seq = g_wallpaper_batch_next_seq.fetch_add (1, std::memory_order_acq_rel) + 1;
    batch->topology_gen = start_topology_gen;
    batch->force_decode = force_decode;
    batch->only_if_changed = only_if_changed;

    auto key_already_available = [&] (const DecodedWallpaperKey &k) -> bool {
      if (!force_decode) {
        for (const auto &ck : cached_keys) {
          if (ck == k)
            return true;
        }
      }
      for (const auto &db : batch->decoded) {
        if (db && db->key == k)
          return true;
      }
      return false;
    };

    for (const auto &sp : specs) {
      if (!alive->load (std::memory_order_acquire))
        return;
      std::vector<GUID> query_guids = sp.guids;
      if (query_guids.empty ())
        query_guids.push_back (GUID{});

      AsyncMonitorResolvedBatch mb;
      mb.monitor = sp.monitor;
      mb.guids = query_guids;
      mb.active_index = sp.active_index;
      mb.resolved = winome::resolve_workspace_wallpapers (
          sp.monitor_rect, query_guids, sp.active_index, &mb.monitor_id);
      mb.asset_keys.resize (mb.resolved.size ());

      const int safe_active =
          (sp.active_index >= 0 &&
           sp.active_index < static_cast<int> (mb.resolved.size ()))
              ? sp.active_index
              : 0;
      const bool is_primary =
          (primary_mon_hint == nullptr || sp.monitor == nullptr ||
           sp.monitor == primary_mon_hint || specs.size () == 1);

      bool have_paint_desktop = false;
      DecodedWallpaperKey pd_key{};
      std::wstring pd_snap_path;
      if (safe_active < static_cast<int> (mb.resolved.size ()) &&
          mb.resolved[safe_active].kind == winome::WallpaperKind::Image) {
        std::unique_ptr<DecodedWallpaperBytes> pd_bytes;
        if (capture_paint_desktop_bytes (sp.monitor_rect, target_w, target_h,
                                         is_primary, key_already_available,
                                         &pd_snap_path, &pd_key, &pd_bytes)) {
          have_paint_desktop = true;
          if (pd_bytes)
            batch->decoded.push_back (std::move (pd_bytes));
        }
      }

      for (size_t i = 0; i < mb.resolved.size (); ++i) {
        auto &rw = mb.resolved[i];
        if (rw.kind != winome::WallpaperKind::Image)
          continue;
        if (have_paint_desktop &&
            (static_cast<int> (i) == safe_active || !rw.per_desktop)) {
          rw.fit = winome::WallpaperFit::Fill;
          if (is_primary && !pd_snap_path.empty ())
            rw.path = pd_snap_path;
          mb.asset_keys[i] = pd_key;
          continue;
        }
        if (rw.path.empty ())
          continue;
        const int req_w =
            (rw.fit == winome::WallpaperFit::Span) ? span_w : target_w;
        const int req_h =
            (rw.fit == winome::WallpaperFit::Span) ? span_h : target_h;
        DecodedWallpaperKey dkey =
            stat_wallpaper_key (rw.path, req_w, req_h);
        if (!dkey.valid)
          continue;
        mb.asset_keys[i] = dkey;
        if (!key_already_available (dkey)) {
          if (auto bytes = decode_wallpaper_file_bytes (dkey, rw.color_rgb))
            batch->decoded.push_back (std::move (bytes));
        }
      }
      batch->monitors.push_back (std::move (mb));
    }

    if (!alive->load (std::memory_order_acquire))
      return;
    g_idle_add_full (G_PRIORITY_LOW, on_async_wallpaper_batch_ready,
                     batch.release (), nullptr);
  }).detach ();
}

void
start_wallpaper_prewarm_async (void)
{
  if (has_warm_wallpaper_cache ())
    return;
  start_workspace_wallpapers_refresh_async (false, false);
}




void
overview_wallpaper_set_host_callbacks (
    const OverviewWallpaperHostCallbacks &cbs)
{
  g_wp_host = cbs;
}

void
overview_wallpaper_shutdown (void)
{
  if (g_wallpaper_open_validate_timer != 0) {
    g_source_remove (g_wallpaper_open_validate_timer);
    g_wallpaper_open_validate_timer = 0;
  }
  if (g_wallpaper_sync_defer_timer != 0) {
    g_source_remove (g_wallpaper_sync_defer_timer);
    g_wallpaper_sync_defer_timer = 0;
  }
  g_wallpaper_sync_defer_redraw = false;
  g_wallpaper_last_validated_us = 0;
  clear_all_wallpaper_caches ();
}

gint64
overview_wallpaper_last_validated_us (void)
{
  return g_wallpaper_last_validated_us;
}

const std::shared_ptr<WallpaperAsset> &
overview_fallback_wallpaper_asset (void)
{
  return g_fallback_wallpaper_asset;
}

const winome::ResolvedWallpaper &
overview_fallback_wallpaper_resolved (void)
{
  return g_fallback_wallpaper_resolved;
}

void
overview_wallpaper_prune_disconnected_monitors (
    const std::vector<HMONITOR> &live_monitors)
{
  for (auto it = g_monitor_ids.begin (); it != g_monitor_ids.end ();) {
    const bool keep =
        std::find (live_monitors.begin (), live_monitors.end (), it->first) !=
        live_monitors.end ();
    if (!keep)
      it = g_monitor_ids.erase (it);
    else
      ++it;
  }
}

void
overview_wallpaper_check_files_stat_changed (void)
{
  if (!wp_alive_token () || !wp_is_initialized () || wp_any_view_animating () ||
      g_wallpaper_refresh_in_flight.load (std::memory_order_acquire)) {
    return;
  }

  static std::wstring s_themes_base;
  static std::wstring s_transcoded_main;
  static std::wstring s_transcoded_000;
  static std::wstring s_cached_image;
  static int s_cached_sw = 0;
  static int s_cached_sh = 0;
  static bool s_paths_init = false;
  if (!s_paths_init) {
    s_paths_init = true;
    wchar_t appdata[MAX_PATH] = {};
    const DWORD len = GetEnvironmentVariableW (L"APPDATA", appdata, MAX_PATH);
    if (len > 0 && len < MAX_PATH - 48) {
      s_themes_base =
          std::wstring (appdata) + L"\\Microsoft\\Windows\\Themes\\";
      s_transcoded_main = s_themes_base + L"TranscodedWallpaper";
      s_transcoded_000 = s_themes_base + L"Transcoded_000";
    }
  }
  const int cur_sw = GetSystemMetrics (SM_CXSCREEN);
  const int cur_sh = GetSystemMetrics (SM_CYSCREEN);
  if (!s_themes_base.empty () && cur_sw > 0 && cur_sh > 0 &&
      (cur_sw != s_cached_sw || cur_sh != s_cached_sh)) {
    s_cached_sw = cur_sw;
    s_cached_sh = cur_sh;
    wchar_t ci[96]{};
    std::swprintf (ci, sizeof (ci) / sizeof (ci[0]),
                   L"CachedFiles\\CachedImage_%d_%d_POS4.jpg", cur_sw, cur_sh);
    s_cached_image = s_themes_base + ci;
  }

  const WallpaperStatSnap main_snap = stat_file_snap (s_transcoded_main);
  const WallpaperStatSnap t000_snap = stat_file_snap (s_transcoded_000);
  const WallpaperStatSnap ci_snap = stat_file_snap (s_cached_image);
  if (!g_has_transcoded_stat_baseline) {
    g_has_transcoded_stat_baseline = true;
    g_last_transcoded_main_stat = main_snap;
    g_last_transcoded_000_stat = t000_snap;
    g_last_cached_image_stat = ci_snap;
    return;
  }

  bool changed = (main_snap != g_last_transcoded_main_stat) ||
                 (t000_snap != g_last_transcoded_000_stat) ||
                 (ci_snap != g_last_cached_image_stat);
  g_last_transcoded_main_stat = main_snap;
  g_last_transcoded_000_stat = t000_snap;
  g_last_cached_image_stat = ci_snap;

  if (!changed && g_has_emitted_wp_baseline &&
      !g_last_emitted_wp_path.empty ()) {
    const WallpaperStatSnap wp_snap = stat_file_snap (g_last_emitted_wp_path);
    if (wp_snap.exists &&
        (wp_snap.mtime.dwLowDateTime != g_last_emitted_wp_mtime.dwLowDateTime ||
         wp_snap.mtime.dwHighDateTime != g_last_emitted_wp_mtime.dwHighDateTime ||
         wp_snap.size != g_last_emitted_wp_size)) {
      changed = true;
    }
  }

  if (changed)
    start_workspace_wallpapers_refresh_async (false, true);
}

}  // namespace winome
