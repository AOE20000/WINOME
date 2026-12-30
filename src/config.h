// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Persistent JSON user configuration stored under %LOCALAPPDATA%\WINOME\config.json.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace winome {

struct WinomeConfig {
  std::string language = "auto";      // "auto", "zh", "en"
  std::string clock_format = "auto";  // "auto", "24h", "12h"
  std::string clock_date_format;      // empty = GNOME default; custom tokens (e.g. "YYYY-MM-DD", "M月D日 ddd", "%Y/%m/%d")
  bool clock_show_date = true;        // #44 GNOME default: show date alongside time in top bar
  bool clock_show_weekday = false;    // #44 optional weekday alongside date in top bar
  bool clock_show_seconds = false;
  bool show_battery_percentage = false;
  std::string tray_location = "panel";  // "panel", "quick_settings"
  bool hot_corner_enabled = true;
  int hot_corner_cooldown_ms = 500;
  bool win_key_overview = true;
  bool start_in_overview = true;  // GNOME 40+ default: start directly in Activities Overview
  bool auto_elevate = true;
  bool deelevate_launched_apps = true;    // #8 launch child apps at Medium IL via Explorer IShellDispatch2
  bool overview_window_blacklist = true;
  std::string live_wallpaper_mode = "live";  // "live" (DWM thumbnail) or "off" (static fallback)
  bool dash_isolate_workspaces = false;  // false = all workspaces, true = active workspace only
  bool multi_monitor_panels = true;
  std::string multi_monitor_workspace_mode = "independent";  // "independent", "primary_only", "span"
  bool multi_monitor_overview_linked = false;  // false = allow simultaneous unlinked; true = linked open/close across all monitors
  bool sync_windows_primary_display = false;   // opt-in: also promote Shell Primary to Windows OS primary display
  bool end_session_confirm = true;
  bool unify_dark_titlebars = false;
  bool unify_rounded_corners = false;
  bool follow_windows_accent = false;
  std::string shell_theme_mode = "dark";  // "dark", "light", "auto"
  std::string font_profile = "system";    // "system" (Windows native), "adwaita" (GNOME 48+ Adwaita Sans)
  bool auto_time_sync = false;            // opt-in NTP resync on startup & resume (default OFF)
  bool custom_win_x_menu = false;         // opt-in GNOME Win+X power user menu (default OFF)
  bool show_app_unread_badges = true;     // zero-injection unread count badges on Dash & App Grid
  bool parse_title_unread_badges = false; // opt-in "(N)" window title unread parsing
  bool show_ime_indicator = true;         // top-bar input method indicator & switcher
  bool touch_gestures_enabled = true;     // #23 touchscreen swipe gestures & touch-friendly controls
  bool animations_enabled = true;         // global shell animation toggle (false = instant transitions)
  int animation_speed_percent = 100;      // global shell animation speed multiplier (25..400, 100 = 1.0x)
  bool allow_windows_snap_bar = true;     // allow Win11 top-center Snap Layouts bar when dragging windows
  bool game_quiet_mode = true;            // #9 auto-quiet polling when fullscreen game/anti-cheat runs
  bool developer_mode = false;
  bool taskbar_pins_imported = false;
  std::vector<std::string> pinned_apps;
  std::vector<std::string> pinned_tray_icons;  // #2 tray items pinned inline on top bar
  std::vector<std::string> enabled_plugins;    // opt-in whitelist: newly detected plugins stay disabled until enabled
  std::vector<std::string> disabled_plugins;   // legacy field kept for backward-compatible parsing
  std::vector<std::string> dev_allowed_plugins;
  std::vector<std::string> custom_shortcuts;   // "action_id=<Accel>" overrides (empty = all defaults)
};

// Runtime-only Safe Mode flag (enabled via --safe-mode; disables third-party
// plugins and opt-in DWM window theming for emergency recovery without
// overwriting user preferences in config.json).
bool is_safe_mode();
void set_safe_mode(bool safe);

using ConfigListener = void (*)(void* user_data);

// Return the active runtime configuration (loads from disk on first access).
const WinomeConfig& get_config();

// Monotonically increasing generation counter bumped on every config change.
uint64_t config_generation();

// Replace runtime configuration in memory, persist to disk, and notify
// listeners. Returns false if writing to disk failed (memory state still updates).
bool update_config(const WinomeConfig& cfg);

// Reload configuration from disk and notify listeners on change.
bool reload_config();

// Register a callback invoked (on caller thread) when configuration changes.
void add_config_listener(ConfigListener listener, void* user_data);
void remove_config_listener(ConfigListener listener, void* user_data);

// Re-invoke all registered config listeners without modifying config.json
// (e.g. after hot-reloading external locale packs).
void notify_config_listeners();

// Pure serialization/parsing helpers exposed for automated unit testing.
std::string serialize_config(const WinomeConfig& cfg, bool pretty = true);
bool parse_config(const std::string& json, WinomeConfig* out);

}  // namespace winome
