// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Overview multi-monitor & per-workspace wallpaper cache, decoder, PaintDesktop
// fallback capture, and background refresh pipeline extracted from overview.cpp
// (Item #65).

#pragma once

#include "virtual-desktop.h"
#include "wallpaper-resolver.h"

#include <cairo.h>
#include <gtk/gtk.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace winome {

struct DecodedWallpaperKey {
  std::wstring path;
  FILETIME mtime{};
  uint64_t size = 0;
  int target_w = 0;
  int target_h = 0;
  bool valid = false;

  bool operator== (const DecodedWallpaperKey &o) const {
    return valid == o.valid && path == o.path &&
           mtime.dwLowDateTime == o.mtime.dwLowDateTime &&
           mtime.dwHighDateTime == o.mtime.dwHighDateTime &&
           size == o.size && target_w == o.target_w && target_h == o.target_h;
  }
};

struct WallpaperAsset {
  DecodedWallpaperKey key;
  GdkTexture *full_tex = nullptr;
  GdkTexture *thumb_tex = nullptr;
  cairo_surface_t *full_cairo = nullptr;
  int source_w = 0;  // Unscaled original pixel dimensions (for Center/Tile)
  int source_h = 0;
  uint64_t gpu_surface_id = 0;
  uint64_t last_used_seq = 0;

  ~WallpaperAsset () {
    if (full_cairo != nullptr) {
      cairo_surface_destroy (full_cairo);
      full_cairo = nullptr;
    }
    g_clear_object (&full_tex);
    g_clear_object (&thumb_tex);
  }
};

struct WorkspaceWallpaperKey {
  std::wstring desktop_guid;
  std::wstring monitor_id;

  bool operator== (const WorkspaceWallpaperKey &o) const {
    return desktop_guid == o.desktop_guid && monitor_id == o.monitor_id;
  }
};

struct WorkspaceWallpaperSlot {
  WorkspaceWallpaperKey key;
  winome::ResolvedWallpaper resolved;
  std::shared_ptr<WallpaperAsset> asset;
  uint64_t last_used_seq = 0;
};

struct AsyncMonitorProbeSpec {
  HMONITOR monitor = nullptr;
  RECT monitor_rect{};
  std::vector<GUID> guids;
  int active_index = 0;
};

struct OverviewWallpaperHostCallbacks {
  bool (*is_initialized) (void) = nullptr;
  std::shared_ptr<std::atomic<bool>> (*alive_token) (void) = nullptr;
  void (*collect_probe_targets) (std::vector<AsyncMonitorProbeSpec> *out_specs) = nullptr;
  void (*sync_all_open_views) (bool redraw_all) = nullptr;
  bool (*any_view_animating) (void) = nullptr;
  uint64_t (*next_gpu_surface_id) (void) = nullptr;
};

void overview_wallpaper_set_host_callbacks (
    const OverviewWallpaperHostCallbacks &cbs);
void overview_wallpaper_shutdown (void);

void clear_all_wallpaper_caches (void);
bool has_warm_wallpaper_cache (void);
void prune_unused_wallpaper_assets (size_t max_unused);

bool has_exact_workspace_wallpaper_slot (const GUID &desktop_guid,
                                         HMONITOR monitor,
                                         const RECT &mon_rect);
const WorkspaceWallpaperSlot *lookup_workspace_wallpaper_slot (
    const GUID &desktop_guid, HMONITOR monitor, const RECT &mon_rect);

void load_wallpapers_sync_for_monitor (
    HMONITOR monitor, const RECT &mon_rect,
    const std::vector<vd::DesktopInfo> &desktops, int active_index);
void start_workspace_wallpapers_refresh_async (bool force_decode,
                                               bool only_if_changed);
void schedule_open_wallpaper_validate_async (guint delay_ms);
void start_wallpaper_prewarm_async (void);

// Pure helper (unit-tested in winome-tests): prevent secondary monitors from
// overwriting the primary fallback wallpaper asset once a primary fallback
// exists (avoids flashing Monitor 2's wallpaper on Monitor 1 during hot-unplug).
inline bool should_update_primary_fallback_wallpaper(
    bool is_primary, bool has_existing_fallback) {
  return is_primary || !has_existing_fallback;
}

void overview_wallpaper_prune_disconnected_monitors (
    const std::vector<HMONITOR> &live_monitors);

gint64 overview_wallpaper_last_validated_us (void);
void overview_wallpaper_check_files_stat_changed (void);

const std::shared_ptr<WallpaperAsset> &overview_fallback_wallpaper_asset (void);
const winome::ResolvedWallpaper &overview_fallback_wallpaper_resolved (void);

}  // namespace winome
