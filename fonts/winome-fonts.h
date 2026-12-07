// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Cross-process reusable isolated Fontconfig + Windows native / GNOME 48+
// Adwaita Sans PangoFontMap library (`libwinome-fonts`).
//
// Designed for zero coupling to GNOME Shell internals so winome.exe and future
// standalone GTK4/libadwaita processes (Stage 3 Files, Stage 4 Settings) share
// one isolated Fontconfig cache without ever crawling C:\Windows\Fonts.

#pragma once

#include <pango/pango.h>

#include <cstdint>
#include <string>
#include <vector>

typedef struct _GtkWidget GtkWidget;

namespace winome::fonts {

enum class FontProfile {
  // Windows native UI typography (Microsoft YaHei UI / Segoe UI + curated
  // CJK/Symbol/Emoji/Consolas fallbacks). Default for natural Windows look.
  System = 0,
  // Official GNOME 48+ UI font (Adwaita Sans variable font, OFL-1.1) paired
  // with curated Windows CJK/Symbol/Emoji/Consolas fallbacks.
  Adwaita = 1,
};

struct FontInitOptions {
  // Active UI typography profile (defaults to Windows native System).
  FontProfile profile = FontProfile::System;

  // Optional override for the shared data directory (defaults to
  // %WINOME_FONTS_DATA_DIR%, then pure-ASCII %LOCALAPPDATA%\WINOME or
  // C:\Users\Public\.winome-cache on non-ASCII profiles without 8.3 names).
  std::string data_dir_override;

  // Optional extra font files (.ttf/.ttc/.otf) to register in the isolated
  // FcConfig alongside the active profile's fonts.
  std::vector<std::string> extra_font_files;

  // Install the created PangoCairoFontMap as the process-wide Pango default.
  // Call BEFORE g_application_run() / gtk_init() so GTK4 never falls back to
  // PangoWin32 (which crawls C:\Windows\Fonts).
  bool set_as_default = true;
};

struct FontInitStats {
  bool initialized = false;
  bool isolated_mode = false;
  FontProfile profile = FontProfile::System;
  int bundled_files_loaded = 0;
  int system_fallback_files_loaded = 0;
  int extra_files_loaded = 0;
  int total_files_loaded = 0;
  int fontset_entries = 0;
  double init_ms = 0.0;
  std::string fonts_dir;
  std::string fc_cache_dir;
};

// Parse/format profile names ("system" | "adwaita"). Unknown values normalize
// safely to FontProfile::System.
FontProfile parse_font_profile(const std::string& name);
const char* font_profile_name(FontProfile profile);

// Initialize (once per process) and return the isolated FreeType/Fontconfig
// PangoFontMap. Subsequent calls return the cached map immediately.
PangoFontMap* init_isolated_font_map(const FontInitOptions& opts = {});

// Convenience wrapper that initializes with default options on first call.
PangoFontMap* isolated_font_map();

// Live-switch the active font profile on the process-wide isolated PangoFontMap
// (rebuilds FcConfig in-place and notifies Pango, requiring no restart).
// Returns true if the active profile changed (or initialized).
bool set_font_profile(FontProfile profile);

// Explicitly attach the isolated font map to a GTK4 toplevel or popover widget.
void apply_to_widget(GtkWidget* widget);

// Return initialization statistics for telemetry and automated diagnostics.
FontInitStats get_stats();

// Pure helpers exposed for unit testing and cross-process validation.
std::string build_isolated_fontconfig_xml(
    const std::string& fc_cache_dir_ascii,
    FontProfile profile = FontProfile::System);
std::string resolve_shared_data_dir_ascii(const std::string& override_dir = {});
bool is_pure_ascii_path(const std::string& path);
bool should_skip_materialized_font(uint64_t existing_size,
                                   uint64_t expected_size);

}  // namespace winome::fonts
