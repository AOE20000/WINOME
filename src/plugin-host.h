// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Out-of-process stdio JSON plugin host with Win32 Job Object isolation,
// capability ACLs, rate limiting, and crash-loop circuit breaker.

#pragma once

#include "dev-channel.h"
#include "plugin-ui-schema.h"

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace winome {

enum class PluginState {
  Stopped = 0,
  Starting,
  Running,
  Tripped,
  Disabled,
};

struct PluginManifest {
  std::string id;
  std::string name;
  std::string version = "0.0.0";
  std::string description;
  std::string author;
  std::string homepage;
  std::string exec;
  std::vector<std::string> args;
  std::vector<std::string> capabilities;
  int max_memory_mb = 64;
  bool enabled = true;
  std::wstring dir;
};

struct PluginTopBarSpec {
  std::string key;        // "<plugin_id>" or "<plugin_id>:<slot>"
  std::string plugin_id;
  std::string slot;
  std::string icon;
  std::string text;
  std::string tooltip;
};

struct PluginQuickToggleSpec {
  std::string key;        // "<plugin_id>" or "<plugin_id>:<slot>"
  std::string plugin_id;
  std::string slot;
  std::string icon;
  std::string title;
  std::string subtitle;
  bool active = false;
};

struct PluginHostCallbacks {
  void (*topbar_upsert)(const PluginTopBarSpec& spec) = nullptr;
  void (*topbar_remove)(const std::string& plugin_id,
                        const std::string& key) = nullptr;
  void (*quicktoggle_upsert)(const PluginQuickToggleSpec& spec) = nullptr;
  void (*quicktoggle_remove)(const std::string& plugin_id,
                             const std::string& key) = nullptr;
  void (*notify)(const std::string& title,
                 const std::string& body,
                 const std::string& app_name) = nullptr;
  void (*plugins_changed)() = nullptr;
  void (*ui_slots_changed)() = nullptr;
  void (*dialog_show)(const PluginDialogSpec& spec) = nullptr;
  DevShellOpCallback dev_shell_op;
};

// Rate limiter bounding incoming messages per monotonic time window.
class PluginRateLimiter {
 public:
  PluginRateLimiter(int max_messages = 30, int64_t window_ms = 1000);
  bool allow(int64_t now_ms);
  void reset();
  uint64_t dropped_count() const { return dropped_; }

 private:
  int max_messages_;
  int64_t window_ms_;
  int64_t window_start_ms_ = 0;
  int count_in_window_ = 0;
  uint64_t dropped_ = 0;
};

// Crash tracker implementing N crashes in W ms circuit-breaker semantics.
class PluginCrashTracker {
 public:
  PluginCrashTracker(int threshold = 3, int64_t window_ms = 60000);
  // Record crash at now_ms; returns true when breaker should trip.
  bool record_crash(int64_t now_ms);
  int recent_count(int64_t now_ms);
  void reset();

 private:
  int threshold_;
  int64_t window_ms_;
  std::vector<int64_t> timestamps_;
};

const char* plugin_state_name(PluginState s);
bool plugin_has_capability(const PluginManifest& m, const char* cap);
// Returns true if manifest declares "dev" or any "dev:<prefix>" capability.
bool plugin_declares_dev_capability(const PluginManifest& m);
// Pure check: verifies whether @m permits DEV op @op under manifest scopes
// ("dev" = all ops, "dev:<prefix>" = prefix match, e.g. "dev:win.").
bool plugin_manifest_allows_dev_op(const PluginManifest& m,
                                   const std::string& op);
// Returns private per-plugin persistent data directory (%LOCALAPPDATA%\WINOME\plugin-data\<id>).
std::wstring plugin_data_directory(const std::string& plugin_id);

bool parse_plugin_manifest(const std::string& json_text,
                           const std::wstring& plugin_dir,
                           PluginManifest* out,
                           std::string* out_err);

std::wstring plugin_host_directory();
void plugin_scan_directory(const std::wstring& root_dir,
                           std::vector<PluginManifest>* out_manifests,
                           std::vector<std::string>* out_errors);

void plugin_host_init(const PluginHostCallbacks& cbs);
void plugin_host_shutdown();
bool plugin_host_reload(std::string* out_err = nullptr);

// Control operations: start, stop, restart, enable, disable, reset, reload, ping.
bool plugin_host_action(const std::string& op,
                        const std::string& plugin_id,
                        std::string* out_err);

std::string plugin_host_list_json();

// Outbound shell -> plugin events sent over child stdin.
void plugin_host_emit_topbar_click(const std::string& plugin_id,
                                   const std::string& slot);
void plugin_host_emit_quicktoggle(const std::string& plugin_id,
                                  const std::string& slot,
                                  bool active);
void plugin_host_emit_quicktoggle_action(const std::string& plugin_id,
                                         const std::string& slot,
                                         const std::string& action);
void plugin_host_emit_desktop_changed(int count, int active);
void plugin_host_emit_overview_changed(const std::string& state);
void plugin_host_emit_overview_search_changed(const std::string& query);
void plugin_host_emit_popover_changed(const std::string& popover_name);
void plugin_host_set_wallpaper_context(const std::string& path_utf8);
// Pure coalescing/throttling policy for outbound wallpaper.changed plugin
// events: suppresses animated live-wallpaper snapshot (active-wallpaper.png)
// churn on every Overview open and coalesces rapid Windows wallpaper bursts.
inline bool should_throttle_wallpaper_event(const std::string& prev_path,
                                            const std::string& next_path,
                                            int64_t elapsed_ms,
                                            int64_t same_snapshot_cooldown_ms = 10000,
                                            int64_t burst_cooldown_ms = 1200) {
  if (prev_path.empty() || elapsed_ms < 0)
    return false;
  auto is_live_snapshot_path = [](const std::string& p) {
    const size_t sep = p.find_last_of("\\/");
    const char* base =
        (sep == std::string::npos) ? p.c_str() : (p.c_str() + sep + 1);
    return _stricmp(base, "active-wallpaper.png") == 0;
  };
  if (_stricmp(prev_path.c_str(), next_path.c_str()) == 0) {
    const int64_t limit = is_live_snapshot_path(next_path)
                              ? same_snapshot_cooldown_ms
                              : burst_cooldown_ms;
    return elapsed_ms < limit;
  }
  return elapsed_ms < burst_cooldown_ms;
}
void plugin_host_emit_wallpaper_changed(const std::string& monitor_id,
                                        const std::string& path_utf8,
                                        uint32_t color_rgb);
void plugin_host_emit_monitors_changed(int count,
                                       int primary_w,
                                       int primary_h,
                                       int panel_height);
void plugin_host_emit_theme_changed(const std::string& mode,
                                    bool follow_accent,
                                    uint32_t accent_rgb);
void plugin_host_emit_fullscreen_changed(bool active,
                                         bool game_quiet,
                                         const std::string& process_name);
void plugin_host_emit_session_lock_changed(bool locked);
bool plugin_host_has_window_read_subscribers();
void plugin_host_emit_foreground_changed(uintptr_t hwnd,
                                         uint32_t pid,
                                         const std::string& process_name,
                                         const std::string& class_name,
                                         const std::string& title,
                                         bool maximized);
void plugin_host_emit_power_changed(bool has_battery,
                                    int percent,
                                    bool charging,
                                    const std::string& power_mode);
void plugin_host_emit_network_changed(bool connected,
                                      bool wifi_enabled,
                                      bool wifi_connected,
                                      const std::string& name,
                                      int signal);
void plugin_host_emit_media_changed(bool active,
                                    bool playing,
                                    const std::string& title,
                                    const std::string& artist,
                                    const std::string& album,
                                    const std::string& app_id);

// Universal declarative UI slots, search providers, and context menus (P5-3/P5-4).
std::vector<PluginUiSlotSpec> plugin_host_snapshot_ui_slots(
    const std::string& slot_filter = {});
std::string plugin_host_ui_slots_json(const std::string& slot_filter = {});
bool plugin_host_emit_ui_event(const std::string& plugin_id,
                               const std::string& slot,
                               const std::string& widget_id,
                               const std::string& event_type,
                               const std::string& value_json);

std::vector<PluginSearchItemSpec> plugin_host_snapshot_search_items();
// Snapshot dynamic real-time search results submitted by plugins via
// {"type":"search.results","query":"...","items":[...]} matching @query.
std::vector<PluginSearchItemSpec> plugin_host_snapshot_dynamic_search_items(
    const std::string& query);
// Pure JSON parser for plugin {"type":"search.results",...} frames.
bool parse_plugin_search_results_json(
    const std::string& json_line,
    std::string* out_query,
    std::vector<PluginSearchItemSpec>* out_items);
void plugin_host_emit_search_activate(const std::string& plugin_id,
                                      const std::string& item_id);

std::vector<PluginContextActionSpec> plugin_host_get_context_actions(
    const std::string& slot,
    const std::string& app_id,
    const std::string& app_name);
void plugin_host_emit_context_action(const std::string& plugin_id,
                                     const std::string& slot,
                                     const std::string& action_id,
                                     const std::string& app_id,
                                     const std::string& app_name);

std::vector<std::string> plugin_host_get_recent_logs(
    const std::string& plugin_id);

// Kernel-backed Win32 Job Object fence check: returns true if @hproc / @pid
// belongs to ANY active plugin or any child/grandchild process spawned by a
// plugin (e.g. a plugin attempting to spawn winome-ctl.exe).
bool plugin_host_is_process_in_any_plugin_job(HANDLE hproc,
                                              DWORD pid,
                                              std::string* out_plugin_id = nullptr);

// Appends a host-generated diagnostic/security line to a plugin's recent log ring.
void plugin_host_append_recent_log(const std::string& plugin_id,
                                   const std::string& line);

}  // namespace winome
