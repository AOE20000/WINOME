// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Lightweight JSON config serializer/parser and atomic file persistence.

#include "config.h"
#include "clock-format.h"
#include "host-utils.h"
#include "hotkeys.h"
#include "winome-i18n.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace winome {
namespace {

struct ListenerEntry {
  ConfigListener fn;
  void* user_data;
};

WinomeConfig g_config;
bool g_loaded = false;
std::vector<ListenerEntry> g_listeners;
std::atomic<bool> g_safe_mode{false};
std::atomic<uint64_t> g_config_generation{1};

std::wstring config_file_path() {
  wchar_t override_dir[MAX_PATH] = {};
  DWORD len = GetEnvironmentVariableW(L"WINOME_CONFIG_DIR", override_dir, MAX_PATH);
  if (len > 0 && len < MAX_PATH) {
    CreateDirectoryW(override_dir, nullptr);
    return std::wstring(override_dir) + L"\\config.json";
  }

  std::wstring dir = app_data_dir();
  if (dir.empty())
    return {};
  return dir + L"\\config.json";
}

void append_escaped_json_string(const std::string& s, std::string* out) {
  out->push_back('"');
  for (unsigned char ch : s) {
    switch (ch) {
      case '"':  *out += "\\\""; break;
      case '\\': *out += "\\\\"; break;
      case '\b': *out += "\\b"; break;
      case '\f': *out += "\\f"; break;
      case '\n': *out += "\\n"; break;
      case '\r': *out += "\\r"; break;
      case '\t': *out += "\\t"; break;
      default:
        if (ch < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", ch);
          *out += buf;
        } else {
          out->push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  out->push_back('"');
}

void skip_ws(const std::string& s, size_t* pos) {
  while (*pos < s.size() &&
         std::isspace(static_cast<unsigned char>(s[*pos])))
    ++(*pos);
}

bool parse_json_string(const std::string& s, size_t* pos, std::string* out) {
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '"')
    return false;
  ++(*pos);
  std::string result;
  while (*pos < s.size()) {
    char ch = s[(*pos)++];
    if (ch == '"') {
      *out = std::move(result);
      return true;
    }
    if (ch == '\\') {
      if (*pos >= s.size())
        return false;
      char esc = s[(*pos)++];
      switch (esc) {
        case '"':  result.push_back('"'); break;
        case '\\': result.push_back('\\'); break;
        case '/':  result.push_back('/'); break;
        case 'b':  result.push_back('\b'); break;
        case 'f':  result.push_back('\f'); break;
        case 'n':  result.push_back('\n'); break;
        case 'r':  result.push_back('\r'); break;
        case 't':  result.push_back('\t'); break;
        case 'u':
          if (*pos + 4 <= s.size()) {
            unsigned int code = 0;
            bool ok = true;
            for (int i = 0; i < 4; ++i) {
              char h = s[*pos + static_cast<size_t>(i)];
              code <<= 4;
              if (h >= '0' && h <= '9') code |= static_cast<unsigned int>(h - '0');
              else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned int>(h - 'a' + 10);
              else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned int>(h - 'A' + 10);
              else { ok = false; break; }
            }
            if (!ok)
              return false;
            *pos += 4;
            if (code < 0x80)
              result.push_back(static_cast<char>(code));
            else if (code < 0x800) {
              result.push_back(static_cast<char>(0xC0 | (code >> 6)));
              result.push_back(static_cast<char>(0x80 | (code & 0x3F)));
            } else {
              result.push_back(static_cast<char>(0xE0 | (code >> 12)));
              result.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
              result.push_back(static_cast<char>(0x80 | (code & 0x3F)));
            }
          } else {
            return false;
          }
          break;
        default:
          return false;
      }
    } else {
      result.push_back(ch);
    }
  }
  return false;
}

bool parse_json_bool(const std::string& s, size_t* pos, bool* out) {
  skip_ws(s, pos);
  if (s.compare(*pos, 4, "true") == 0) {
    *pos += 4;
    *out = true;
    return true;
  }
  if (s.compare(*pos, 5, "false") == 0) {
    *pos += 5;
    *out = false;
    return true;
  }
  return false;
}

bool parse_json_int(const std::string& s, size_t* pos, int* out) {
  skip_ws(s, pos);
  size_t start = *pos;
  if (*pos < s.size() && (s[*pos] == '-' || s[*pos] == '+'))
    ++(*pos);
  size_t digits_start = *pos;
  while (*pos < s.size() && std::isdigit(static_cast<unsigned char>(s[*pos])))
    ++(*pos);
  if (*pos == digits_start)
    return false;
  *out = std::atoi(s.substr(start, *pos - start).c_str());
  return true;
}

bool parse_json_string_array(const std::string& s, size_t* pos,
                             std::vector<std::string>* out) {
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '[')
    return false;
  ++(*pos);
  std::vector<std::string> items;
  skip_ws(s, pos);
  if (*pos < s.size() && s[*pos] == ']') {
    ++(*pos);
    *out = std::move(items);
    return true;
  }
  for (;;) {
    std::string item;
    if (!parse_json_string(s, pos, &item))
      return false;
    items.push_back(std::move(item));
    skip_ws(s, pos);
    if (*pos < s.size() && s[*pos] == ',') {
      ++(*pos);
      continue;
    }
    if (*pos < s.size() && s[*pos] == ']') {
      ++(*pos);
      *out = std::move(items);
      return true;
    }
    return false;
  }
}

bool skip_json_value(const std::string& s, size_t* pos);

bool skip_json_container(const std::string& s, size_t* pos,
                         char open_ch, char close_ch) {
  if (*pos >= s.size() || s[*pos] != open_ch)
    return false;
  ++(*pos);
  int depth = 1;
  while (*pos < s.size() && depth > 0) {
    if (s[*pos] == '"') {
      std::string dummy;
      if (!parse_json_string(s, pos, &dummy))
        return false;
      continue;
    }
    if (s[*pos] == open_ch)
      ++depth;
    else if (s[*pos] == close_ch)
      --depth;
    ++(*pos);
  }
  return depth == 0;
}

bool skip_json_value(const std::string& s, size_t* pos) {
  skip_ws(s, pos);
  if (*pos >= s.size())
    return false;
  char ch = s[*pos];
  if (ch == '"') {
    std::string dummy;
    return parse_json_string(s, pos, &dummy);
  }
  if (ch == '{')
    return skip_json_container(s, pos, '{', '}');
  if (ch == '[')
    return skip_json_container(s, pos, '[', ']');
  if (ch == 't' || ch == 'f') {
    bool dummy = false;
    return parse_json_bool(s, pos, &dummy);
  }
  if (s.compare(*pos, 4, "null") == 0) {
    *pos += 4;
    return true;
  }
  while (*pos < s.size()) {
    char c = s[*pos];
    if (std::isdigit(static_cast<unsigned char>(c)) || c == '-' || c == '+' ||
        c == '.' || c == 'e' || c == 'E') {
      ++(*pos);
    } else {
      break;
    }
  }
  return true;
}

void sanitize_config(WinomeConfig* cfg) {
  if (!winome::i18n::is_supported_config_language(cfg->language))
    cfg->language = "auto";
  if (cfg->clock_format != "auto" && cfg->clock_format != "24h" &&
      cfg->clock_format != "12h")
    cfg->clock_format = "auto";
  cfg->clock_date_format = sanitize_clock_date_format(cfg->clock_date_format);
  if (cfg->tray_location != "panel" && cfg->tray_location != "quick_settings")
    cfg->tray_location = "panel";
  if (cfg->live_wallpaper_mode != "live" &&
      cfg->live_wallpaper_mode != "off")
    cfg->live_wallpaper_mode = "live";
  if (cfg->multi_monitor_workspace_mode != "independent" &&
      cfg->multi_monitor_workspace_mode != "primary_only" &&
      cfg->multi_monitor_workspace_mode != "span")
    cfg->multi_monitor_workspace_mode = "independent";
  if (cfg->font_profile != "system" && cfg->font_profile != "adwaita")
    cfg->font_profile = "system";
  cfg->hot_corner_cooldown_ms = std::clamp(cfg->hot_corner_cooldown_ms, 100, 5000);
  cfg->animation_speed_percent = std::clamp(cfg->animation_speed_percent, 25, 400);
  cfg->custom_shortcuts = sanitize_custom_shortcuts(cfg->custom_shortcuts);
}

bool read_file_utf8(const std::wstring& path, std::string* out) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                            nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return false;

  LARGE_INTEGER sz{};
  bool ok = false;
  if (GetFileSizeEx(file, &sz) && sz.QuadPart >= 0 && sz.QuadPart <= 1048576) {
    std::string buf(static_cast<size_t>(sz.QuadPart), '\0');
    DWORD read_bytes = 0;
    if (sz.QuadPart == 0 ||
        (ReadFile(file, buf.data(), static_cast<DWORD>(sz.QuadPart),
                  &read_bytes, nullptr) &&
         read_bytes == static_cast<DWORD>(sz.QuadPart))) {
      *out = std::move(buf);
      ok = true;
    }
  }
  CloseHandle(file);
  return ok;
}

bool write_file_atomic(const std::wstring& path, const std::string& content) {
  std::wstring tmp = path + L".tmp";
  HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return false;

  DWORD written = 0;
  bool ok = WriteFile(file, content.data(),
                      static_cast<DWORD>(content.size()), &written, nullptr) &&
            written == static_cast<DWORD>(content.size());
  CloseHandle(file);
  if (!ok) {
    DeleteFileW(tmp.c_str());
    return false;
  }
  if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(tmp.c_str());
    return false;
  }
  return true;
}

void notify_listeners() {
  std::vector<ListenerEntry> snapshot = g_listeners;
  for (const ListenerEntry& entry : snapshot) {
    if (entry.fn != nullptr)
      entry.fn(entry.user_data);
  }
}

void ensure_loaded() {
  if (g_loaded)
    return;
  g_loaded = true;
  std::wstring path = config_file_path();
  std::string content;
  if (!path.empty() && read_file_utf8(path, &content)) {
    WinomeConfig parsed;
    if (parse_config(content, &parsed)) {
      g_config = std::move(parsed);
      return;
    }
  }
  // Persist default config on first run so users can discover/edit config.json.
  if (!path.empty())
    write_file_atomic(path, serialize_config(g_config));
}

}  // namespace

std::string serialize_config(const WinomeConfig& cfg, bool pretty) {
  const char* nl = pretty ? "\n" : "";
  const char* ind = pretty ? "  " : "";
  const char* sp = pretty ? " " : "";
  std::string out;
  out.reserve(512);
  out += "{";
  out += nl;
  out += ind;
  out += "\"language\":";
  out += sp;
  append_escaped_json_string(cfg.language, &out);
  out += ",";
  out += nl;
  out += ind;
  out += "\"clock_format\":";
  out += sp;
  append_escaped_json_string(cfg.clock_format, &out);
  out += ",";
  out += nl;
  out += ind;
  out += "\"clock_date_format\":";
  out += sp;
  append_escaped_json_string(cfg.clock_date_format, &out);
  out += ",";
  out += nl;
  out += ind;
  out += "\"clock_show_date\":";
  out += sp;
  out += cfg.clock_show_date ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"clock_show_weekday\":";
  out += sp;
  out += cfg.clock_show_weekday ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"clock_show_seconds\":";
  out += sp;
  out += cfg.clock_show_seconds ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"show_battery_percentage\":";
  out += sp;
  out += cfg.show_battery_percentage ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"tray_location\":";
  out += sp;
  append_escaped_json_string(cfg.tray_location, &out);
  out += ",";
  out += nl;
  out += ind;
  out += "\"hot_corner_enabled\":";
  out += sp;
  out += cfg.hot_corner_enabled ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"hot_corner_cooldown_ms\":";
  out += sp;
  out += std::to_string(cfg.hot_corner_cooldown_ms);
  out += ",";
  out += nl;
  out += ind;
  out += "\"win_key_overview\":";
  out += sp;
  out += cfg.win_key_overview ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"start_in_overview\":";
  out += sp;
  out += cfg.start_in_overview ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"auto_elevate\":";
  out += sp;
  out += cfg.auto_elevate ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"deelevate_launched_apps\":";
  out += sp;
  out += cfg.deelevate_launched_apps ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"overview_window_blacklist\":";
  out += sp;
  out += cfg.overview_window_blacklist ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"live_wallpaper_mode\":";
  out += sp;
  append_escaped_json_string(cfg.live_wallpaper_mode, &out);
  out += ",";
  out += nl;
  out += ind;
  out += "\"dash_isolate_workspaces\":";
  out += sp;
  out += cfg.dash_isolate_workspaces ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"multi_monitor_panels\":";
  out += sp;
  out += cfg.multi_monitor_panels ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"multi_monitor_workspace_mode\":";
  out += sp;
  append_escaped_json_string(cfg.multi_monitor_workspace_mode, &out);
  out += ",";
  out += nl;
  out += ind;
  out += "\"multi_monitor_overview_linked\":";
  out += sp;
  out += cfg.multi_monitor_overview_linked ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"sync_windows_primary_display\":";
  out += sp;
  out += cfg.sync_windows_primary_display ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"end_session_confirm\":";
  out += sp;
  out += cfg.end_session_confirm ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"unify_dark_titlebars\":";
  out += sp;
  out += cfg.unify_dark_titlebars ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"unify_rounded_corners\":";
  out += sp;
  out += cfg.unify_rounded_corners ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"follow_windows_accent\":";
  out += sp;
  out += cfg.follow_windows_accent ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"shell_theme_mode\":";
  out += sp;
  append_escaped_json_string(cfg.shell_theme_mode, &out);
  out += ",";
  out += nl;
  out += ind;
  out += "\"font_profile\":";
  out += sp;
  append_escaped_json_string(cfg.font_profile, &out);
  out += ",";
  out += nl;
  out += ind;
  out += "\"auto_time_sync\":";
  out += sp;
  out += cfg.auto_time_sync ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"custom_win_x_menu\":";
  out += sp;
  out += cfg.custom_win_x_menu ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"show_app_unread_badges\":";
  out += sp;
  out += cfg.show_app_unread_badges ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"parse_title_unread_badges\":";
  out += sp;
  out += cfg.parse_title_unread_badges ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"show_ime_indicator\":";
  out += sp;
  out += cfg.show_ime_indicator ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"touch_gestures_enabled\":";
  out += sp;
  out += cfg.touch_gestures_enabled ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"allow_windows_snap_bar\":";
  out += sp;
  out += cfg.allow_windows_snap_bar ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"animations_enabled\":";
  out += sp;
  out += cfg.animations_enabled ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"animation_speed_percent\":";
  out += sp;
  out += std::to_string(cfg.animation_speed_percent);
  out += ",";
  out += nl;
  out += ind;
  out += "\"game_quiet_mode\":";
  out += sp;
  out += cfg.game_quiet_mode ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"developer_mode\":";
  out += sp;
  out += cfg.developer_mode ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"taskbar_pins_imported\":";
  out += sp;
  out += cfg.taskbar_pins_imported ? "true" : "false";
  out += ",";
  out += nl;
  out += ind;
  out += "\"pinned_apps\":";
  out += sp;
  out += "[";
  for (size_t i = 0; i < cfg.pinned_apps.size(); ++i) {
    if (i > 0) {
      out += ",";
      out += sp;
    }
    append_escaped_json_string(cfg.pinned_apps[i], &out);
  }
  out += "],";
  out += nl;
  out += ind;
  out += "\"pinned_tray_icons\":";
  out += sp;
  out += "[";
  for (size_t i = 0; i < cfg.pinned_tray_icons.size(); ++i) {
    if (i > 0) {
      out += ",";
      out += sp;
    }
    append_escaped_json_string(cfg.pinned_tray_icons[i], &out);
  }
  out += "],";
  out += nl;
  out += ind;
  out += "\"enabled_plugins\":";
  out += sp;
  out += "[";
  for (size_t i = 0; i < cfg.enabled_plugins.size(); ++i) {
    if (i > 0) {
      out += ",";
      out += sp;
    }
    append_escaped_json_string(cfg.enabled_plugins[i], &out);
  }
  out += "],";
  out += nl;
  out += ind;
  out += "\"disabled_plugins\":";
  out += sp;
  out += "[";
  for (size_t i = 0; i < cfg.disabled_plugins.size(); ++i) {
    if (i > 0) {
      out += ",";
      out += sp;
    }
    append_escaped_json_string(cfg.disabled_plugins[i], &out);
  }
  out += "],";
  out += nl;
  out += ind;
  out += "\"dev_allowed_plugins\":";
  out += sp;
  out += "[";
  for (size_t i = 0; i < cfg.dev_allowed_plugins.size(); ++i) {
    if (i > 0) {
      out += ",";
      out += sp;
    }
    append_escaped_json_string(cfg.dev_allowed_plugins[i], &out);
  }
  out += "],";
  out += nl;
  out += ind;
  out += "\"custom_shortcuts\":";
  out += sp;
  out += "[";
  for (size_t i = 0; i < cfg.custom_shortcuts.size(); ++i) {
    if (i > 0) {
      out += ",";
      out += sp;
    }
    append_escaped_json_string(cfg.custom_shortcuts[i], &out);
  }
  out += "]";
  out += nl;
  out += "}";
  if (pretty)
    out += "\n";
  return out;
}

bool parse_config(const std::string& json, WinomeConfig* out) {
  if (out == nullptr)
    return false;
  WinomeConfig cfg;
  size_t pos = 0;
  skip_ws(json, &pos);
  if (pos >= json.size() || json[pos] != '{')
    return false;
  ++pos;
  skip_ws(json, &pos);
  if (pos < json.size() && json[pos] == '}') {
    sanitize_config(&cfg);
    *out = std::move(cfg);
    return true;
  }

  for (;;) {
    std::string key;
    if (!parse_json_string(json, &pos, &key))
      return false;
    skip_ws(json, &pos);
    if (pos >= json.size() || json[pos] != ':')
      return false;
    ++pos;

    bool ok = true;
    if (key == "language")
      ok = parse_json_string(json, &pos, &cfg.language);
    else if (key == "clock_format")
      ok = parse_json_string(json, &pos, &cfg.clock_format);
    else if (key == "clock_date_format")
      ok = parse_json_string(json, &pos, &cfg.clock_date_format);
    else if (key == "clock_show_date")
      ok = parse_json_bool(json, &pos, &cfg.clock_show_date);
    else if (key == "clock_show_weekday")
      ok = parse_json_bool(json, &pos, &cfg.clock_show_weekday);
    else if (key == "clock_show_seconds")
      ok = parse_json_bool(json, &pos, &cfg.clock_show_seconds);
    else if (key == "show_battery_percentage")
      ok = parse_json_bool(json, &pos, &cfg.show_battery_percentage);
    else if (key == "tray_location")
      ok = parse_json_string(json, &pos, &cfg.tray_location);
    else if (key == "hot_corner_enabled")
      ok = parse_json_bool(json, &pos, &cfg.hot_corner_enabled);
    else if (key == "hot_corner_cooldown_ms")
      ok = parse_json_int(json, &pos, &cfg.hot_corner_cooldown_ms);
    else if (key == "win_key_overview")
      ok = parse_json_bool(json, &pos, &cfg.win_key_overview);
    else if (key == "start_in_overview")
      ok = parse_json_bool(json, &pos, &cfg.start_in_overview);
    else if (key == "auto_elevate")
      ok = parse_json_bool(json, &pos, &cfg.auto_elevate);
    else if (key == "deelevate_launched_apps")
      ok = parse_json_bool(json, &pos, &cfg.deelevate_launched_apps);
    else if (key == "overview_window_blacklist")
      ok = parse_json_bool(json, &pos, &cfg.overview_window_blacklist);
    else if (key == "live_wallpaper_mode")
      ok = parse_json_string(json, &pos, &cfg.live_wallpaper_mode);
    else if (key == "dash_isolate_workspaces")
      ok = parse_json_bool(json, &pos, &cfg.dash_isolate_workspaces);
    else if (key == "multi_monitor_panels")
      ok = parse_json_bool(json, &pos, &cfg.multi_monitor_panels);
    else if (key == "multi_monitor_workspace_mode")
      ok = parse_json_string(json, &pos, &cfg.multi_monitor_workspace_mode);
    else if (key == "multi_monitor_overview_linked")
      ok = parse_json_bool(json, &pos, &cfg.multi_monitor_overview_linked);
    else if (key == "sync_windows_primary_display")
      ok = parse_json_bool(json, &pos, &cfg.sync_windows_primary_display);
    else if (key == "end_session_confirm")
      ok = parse_json_bool(json, &pos, &cfg.end_session_confirm);
    else if (key == "unify_dark_titlebars")
      ok = parse_json_bool(json, &pos, &cfg.unify_dark_titlebars);
    else if (key == "unify_rounded_corners")
      ok = parse_json_bool(json, &pos, &cfg.unify_rounded_corners);
    else if (key == "follow_windows_accent")
      ok = parse_json_bool(json, &pos, &cfg.follow_windows_accent);
    else if (key == "shell_theme_mode")
      ok = parse_json_string(json, &pos, &cfg.shell_theme_mode);
    else if (key == "font_profile")
      ok = parse_json_string(json, &pos, &cfg.font_profile);
    else if (key == "auto_time_sync")
      ok = parse_json_bool(json, &pos, &cfg.auto_time_sync);
    else if (key == "custom_win_x_menu")
      ok = parse_json_bool(json, &pos, &cfg.custom_win_x_menu);
    else if (key == "show_app_unread_badges")
      ok = parse_json_bool(json, &pos, &cfg.show_app_unread_badges);
    else if (key == "parse_title_unread_badges")
      ok = parse_json_bool(json, &pos, &cfg.parse_title_unread_badges);
    else if (key == "show_ime_indicator")
      ok = parse_json_bool(json, &pos, &cfg.show_ime_indicator);
    else if (key == "touch_gestures_enabled")
      ok = parse_json_bool(json, &pos, &cfg.touch_gestures_enabled);
    else if (key == "animations_enabled")
      ok = parse_json_bool(json, &pos, &cfg.animations_enabled);
    else if (key == "animation_speed_percent")
      ok = parse_json_int(json, &pos, &cfg.animation_speed_percent);
    else if (key == "allow_windows_snap_bar")
      ok = parse_json_bool(json, &pos, &cfg.allow_windows_snap_bar);
    else if (key == "game_quiet_mode")
      ok = parse_json_bool(json, &pos, &cfg.game_quiet_mode);
    else if (key == "developer_mode")
      ok = parse_json_bool(json, &pos, &cfg.developer_mode);
    else if (key == "taskbar_pins_imported")
      ok = parse_json_bool(json, &pos, &cfg.taskbar_pins_imported);
    else if (key == "pinned_apps")
      ok = parse_json_string_array(json, &pos, &cfg.pinned_apps);
    else if (key == "pinned_tray_icons")
      ok = parse_json_string_array(json, &pos, &cfg.pinned_tray_icons);
    else if (key == "enabled_plugins")
      ok = parse_json_string_array(json, &pos, &cfg.enabled_plugins);
    else if (key == "disabled_plugins")
      ok = parse_json_string_array(json, &pos, &cfg.disabled_plugins);
    else if (key == "dev_allowed_plugins")
      ok = parse_json_string_array(json, &pos, &cfg.dev_allowed_plugins);
    else if (key == "custom_shortcuts")
      ok = parse_json_string_array(json, &pos, &cfg.custom_shortcuts);
    else
      ok = skip_json_value(json, &pos);

    if (!ok)
      return false;

    skip_ws(json, &pos);
    if (pos < json.size() && json[pos] == ',') {
      ++pos;
      continue;
    }
    if (pos < json.size() && json[pos] == '}') {
      ++pos;
      break;
    }
    return false;
  }

  sanitize_config(&cfg);
  *out = std::move(cfg);
  return true;
}

const WinomeConfig& get_config() {
  ensure_loaded();
  return g_config;
}

uint64_t config_generation() {
  return g_config_generation.load(std::memory_order_acquire);
}

bool update_config(const WinomeConfig& cfg) {
  ensure_loaded();
  g_config = cfg;
  sanitize_config(&g_config);
  g_config_generation.fetch_add(1, std::memory_order_acq_rel);
  std::wstring path = config_file_path();
  bool ok = !path.empty() && write_file_atomic(path, serialize_config(g_config));
  notify_listeners();
  return ok;
}

bool reload_config() {
  const bool was_loaded = g_loaded;
  g_loaded = true;
  std::wstring path = config_file_path();
  std::string content;
  if (path.empty() || !read_file_utf8(path, &content))
    return false;
  WinomeConfig parsed;
  if (!parse_config(content, &parsed))
    return false;
  // Runtime privilege latch: prevent an unprivileged disk edit + config.reload
  // side-door from silently escalating developer_mode, adding dev_allowed_plugins,
  // or disabling de-elevation while WINOME is running.
  if (was_loaded) {
    if (!g_config.developer_mode && parsed.developer_mode)
      parsed.developer_mode = false;
    if (g_config.deelevate_launched_apps && !parsed.deelevate_launched_apps)
      parsed.deelevate_launched_apps = true;
    // Only keep dev_allowed_plugins that were already granted in-memory.
    std::vector<std::string> latched_dev;
    for (const auto& id : parsed.dev_allowed_plugins) {
      if (std::find(g_config.dev_allowed_plugins.begin(),
                    g_config.dev_allowed_plugins.end(), id) !=
          g_config.dev_allowed_plugins.end()) {
        latched_dev.push_back(id);
      }
    }
    parsed.dev_allowed_plugins = std::move(latched_dev);
  }
  g_config = std::move(parsed);
  g_config_generation.fetch_add(1, std::memory_order_acq_rel);
  notify_listeners();
  return true;
}

void add_config_listener(ConfigListener listener, void* user_data) {
  if (listener == nullptr)
    return;
  g_listeners.push_back(ListenerEntry{listener, user_data});
}

void remove_config_listener(ConfigListener listener, void* user_data) {
  g_listeners.erase(
      std::remove_if(g_listeners.begin(), g_listeners.end(),
                     [listener, user_data](const ListenerEntry& e) {
                       return e.fn == listener && e.user_data == user_data;
                     }),
      g_listeners.end());
}

void notify_config_listeners() {
  notify_listeners();
}

bool is_safe_mode() {
  return g_safe_mode.load(std::memory_order_acquire);
}

void set_safe_mode(bool safe) {
  g_safe_mode.store(safe, std::memory_order_release);
}

}  // namespace winome
