// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-CPU third-party live wallpaper engine detector for native DWM thumbnail
// compositing inside the Activities Overview.
//
// When a third-party live wallpaper engine (Wallpaper Engine, Lively Wallpaper,
// Sucrose, etc.) hosts a render window inside WorkerW / Progman (or as a
// borderless HWND_BOTTOM window), this module locates its top-level HWND so
// DCompWallpaperLayer can mirror it directly via DwmRegisterThumbnail at native
// refresh rate with zero CPU or frame-capture overhead. When disabled or when
// no live wallpaper engine is running, Overview uses static GPU wallpaper
// textures seamlessly.

#pragma once

#include <windows.h>

#include <string>

namespace winome {

struct LiveWallpaperTarget {
  bool active = false;
  HWND engine_child_hwnd = nullptr;
  HWND capture_hwnd = nullptr;
  RECT host_rect{};
  RECT child_rect{};
  std::wstring process_name;
};

// Pure helpers (unit-tested in winome-tests).
// Normalizes config live_wallpaper_mode into "live" (DWM thumbnail enabled) or
// "off" (static wallpaper fallback); legacy "snapshot" migrates cleanly to "live".
std::string sanitize_live_wallpaper_mode(const std::string& mode);

bool is_live_wallpaper_candidate(const std::wstring& class_name,
                                 const std::wstring& process_basename,
                                 const RECT& child_rect,
                                 const RECT& monitor_rect,
                                 bool visible);

// Probe Progman / WorkerW / HWND_BOTTOM for a visible third-party wallpaper
// engine covering @monitor_rect. Short-TTL cached and safe on the GTK thread.
LiveWallpaperTarget live_wallpaper_detect_target(const RECT& monitor_rect);

}  // namespace winome
