// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Windows 10/11 wallpaper resolver supporting:
//  - Per-virtual-desktop wallpapers (HKCU\...\VirtualDesktops\Desktops\{GUID}\Wallpaper)
//  - Multi-monitor wallpapers via IDesktopWallpaper::GetWallpaper(monitorID)
//  - Slideshow (BackgroundType=2), Windows Spotlight (BackgroundType=3),
//    and Solid Color (BackgroundType=1)
//  - Long paths (> MAX_PATH) and TranscodedWallpaper fallback

#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace winome {

enum class WallpaperKind {
  Image,
  SolidColor,
};

enum class WallpaperFit {
  Fill = 0,
  Fit,
  Stretch,
  Tile,
  Center,
  Span,
};

struct ResolvedWallpaper {
  WallpaperKind kind = WallpaperKind::SolidColor;
  WallpaperFit fit = WallpaperFit::Fill;
  std::wstring path;       // Full file path when kind == Image
  uint32_t color_rgb = 0;  // 0x00RRGGBB solid/fallback desktop color
  bool per_desktop = false;
};

struct WallpaperProbeInputs {
  int background_type = -1;  // -1 unknown, 0 picture, 1 solid, 2 slideshow, 3 spotlight
  WallpaperFit fit = WallpaperFit::Fill;
  bool slideshow_active = false;
  bool is_active_desktop = true;
  std::wstring per_desktop_path;
  bool per_desktop_exists = false;
  std::wstring active_per_desktop_path;
  bool any_distinct_per_desktop = false;
  std::wstring monitor_path;
  bool monitor_path_exists = false;
  uint64_t monitor_mtime = 0;
  std::wstring slideshow_current_path;
  bool slideshow_current_exists = false;
  uint64_t slideshow_current_mtime = 0;
  std::wstring spi_path;
  bool spi_path_exists = false;
  uint64_t spi_mtime = 0;
  std::wstring transcoded_path;
  bool transcoded_exists = false;
  uint64_t transcoded_mtime = 0;
  std::wstring cached_image_path;
  bool cached_image_exists = false;
  uint64_t cached_image_mtime = 0;
  bool single_monitor = true;
  uint32_t solid_color_rgb = 0;
};

// Pure helpers (unit-tested):
std::wstring format_guid_braced_upper(const GUID& guid);
bool is_non_null_guid(const GUID& guid);
uint32_t parse_desktop_color_rgb(const wchar_t* rgb_text, DWORD sys_color_bgr);
WallpaperFit parse_wallpaper_fit_from_registry(const wchar_t* wallpaper_style,
                                               const wchar_t* tile_wallpaper);
ResolvedWallpaper select_wallpaper_from_probe(const WallpaperProbeInputs& in);

// Live Win32 batch probe for a monitor and its list of virtual desktop GUIDs.
// Always returns one ResolvedWallpaper per entry in @desktop_guids (or 1 entry
// if @desktop_guids is empty). Optional @out_monitor_id receives a stable
// monitor device key (IDesktopWallpaper device path or rect fallback).
// Safe from the main thread or a worker thread.
std::vector<ResolvedWallpaper> resolve_workspace_wallpapers(
    const RECT& monitor_rect,
    const std::vector<GUID>& desktop_guids,
    int active_index,
    std::wstring* out_monitor_id = nullptr);

// Convenience single-desktop probe.
ResolvedWallpaper resolve_active_monitor_wallpaper(const RECT& monitor_rect,
                                                   const GUID* desktop_guid);

}  // namespace winome
