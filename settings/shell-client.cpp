// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "shell-client.h"

#include "diagnostics-export.h"
#include "clock-format.h"
#include "host-utils.h"
#include "hotkeys.h"

#include <objbase.h>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>

namespace winome::settings {
namespace {

constexpr wchar_t kDefaultShellPipeName[] = L"\\\\.\\pipe\\WINOME_Shell_IPC";
constexpr size_t kMaxRespBytes = 2 * 1024 * 1024;
std::string g_last_ipc_error;

std::wstring resolve_shell_pipe_name() {
  wchar_t buf[256] = {};
  const DWORD n = GetEnvironmentVariableW(L"WINOME_IPC_PIPE_NAME", buf, 256);
  if (n > 0 && n < 256)
    return std::wstring(buf, n);
  return kDefaultShellPipeName;
}

void append_json_escaped(const std::string& s, std::string* out) {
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
          char esc[8];
          std::snprintf(esc, sizeof(esc), "\\u%04x", ch);
          *out += esc;
        } else {
          out->push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  out->push_back('"');
}

// Extracts the JSON object payload of `"result":{...}` from a shell IPC reply.
bool extract_result_object(const std::string& resp, std::string* out_obj) {
  if (out_obj == nullptr)
    return false;
  out_obj->clear();
  if (resp.find("\"ok\":true") == std::string::npos)
    return false;
  const size_t key_pos = resp.find("\"result\":");
  if (key_pos == std::string::npos)
    return false;
  size_t i = key_pos + 9;
  while (i < resp.size() && std::isspace(static_cast<unsigned char>(resp[i])))
    ++i;
  if (i >= resp.size() || resp[i] != '{')
    return false;
  int depth = 0;
  bool in_str = false;
  bool esc = false;
  const size_t start = i;
  for (; i < resp.size(); ++i) {
    const char c = resp[i];
    if (in_str) {
      if (esc) {
        esc = false;
      } else if (c == '\\') {
        esc = true;
      } else if (c == '"') {
        in_str = false;
      }
      continue;
    }
    if (c == '"') {
      in_str = true;
    } else if (c == '{') {
      ++depth;
    } else if (c == '}') {
      --depth;
      if (depth == 0) {
        *out_obj = resp.substr(start, i - start + 1);
        return true;
      }
    }
  }
  return false;
}

bool parse_bool_val(const std::string& val, bool* out) {
  if (val == "true" || val == "1" || val == "yes" || val == "on") {
    *out = true;
    return true;
  }
  if (val == "false" || val == "0" || val == "no" || val == "off") {
    *out = false;
    return true;
  }
  return false;
}

bool apply_local_kv(WinomeConfig* cfg,
                    const std::string& key,
                    const std::string& val) {
  if (cfg == nullptr)
    return false;
  bool b = false;
  if (key == "language") {
    if (val == "auto" || val == "zh" || val == "en" || val == "zh-CN" ||
        val == "zh-TW" || val == "ja" || val == "ko") {
      cfg->language = val;
      return true;
    }
    return false;
  }
  if (key == "shell_theme_mode") {
    if (val == "dark" || val == "light" || val == "auto") {
      cfg->shell_theme_mode = val;
      return true;
    }
    return false;
  }
  if (key == "font_profile") {
    if (val == "system" || val == "adwaita") {
      cfg->font_profile = val;
      return true;
    }
    return false;
  }
  if (key == "clock_format") {
    if (val == "auto" || val == "24h" || val == "12h") {
      cfg->clock_format = val;
      return true;
    }
    return false;
  }
  if (key == "clock_date_format") {
    cfg->clock_date_format = sanitize_clock_date_format(val);
    return true;
  }
  if (key == "custom_shortcuts") {
    cfg->custom_shortcuts = decode_custom_shortcuts_kv(val);
    return true;
  }
  if (key == "tray_location") {
    if (val == "panel" || val == "quick_settings") {
      cfg->tray_location = val;
      return true;
    }
    return false;
  }
  if (key == "live_wallpaper_mode") {
    if (val == "off" || val == "false" || val == "0") {
      cfg->live_wallpaper_mode = "off";
      return true;
    }
    if (val == "live" || val == "snapshot" || val == "true" || val == "1") {
      cfg->live_wallpaper_mode = "live";
      return true;
    }
    return false;
  }
  if (key == "multi_monitor_workspace_mode") {
    if (val == "independent" || val == "primary_only" || val == "span") {
      cfg->multi_monitor_workspace_mode = val;
      return true;
    }
    return false;
  }
  if (key == "hot_corner_cooldown_ms") {
    cfg->hot_corner_cooldown_ms =
        std::clamp(std::atoi(val.c_str()), 100, 5000);
    return true;
  }
  if (!parse_bool_val(val, &b))
    return false;
  if (key == "clock_show_date")               { cfg->clock_show_date = b; return true; }
  if (key == "clock_show_weekday")            { cfg->clock_show_weekday = b; return true; }
  if (key == "clock_show_seconds")            { cfg->clock_show_seconds = b; return true; }
  if (key == "show_battery_percentage")       { cfg->show_battery_percentage = b; return true; }
  if (key == "hot_corner_enabled")            { cfg->hot_corner_enabled = b; return true; }
  if (key == "win_key_overview")              { cfg->win_key_overview = b; return true; }
  if (key == "start_in_overview")             { cfg->start_in_overview = b; return true; }
  if (key == "auto_elevate")                  { cfg->auto_elevate = b; return true; }
  if (key == "deelevate_launched_apps")       { cfg->deelevate_launched_apps = b; return true; }
  if (key == "overview_window_blacklist")     { cfg->overview_window_blacklist = b; return true; }
  if (key == "dash_isolate_workspaces")       { cfg->dash_isolate_workspaces = b; return true; }
  if (key == "multi_monitor_panels")          { cfg->multi_monitor_panels = b; return true; }
  if (key == "multi_monitor_overview_linked") { cfg->multi_monitor_overview_linked = b; return true; }
  if (key == "sync_windows_primary_display")  { cfg->sync_windows_primary_display = b; return true; }
  if (key == "end_session_confirm")           { cfg->end_session_confirm = b; return true; }
  if (key == "unify_dark_titlebars")          { cfg->unify_dark_titlebars = b; return true; }
  if (key == "unify_rounded_corners")         { cfg->unify_rounded_corners = b; return true; }
  if (key == "follow_windows_accent")         { cfg->follow_windows_accent = b; return true; }
  if (key == "auto_time_sync")                { cfg->auto_time_sync = b; return true; }
  if (key == "custom_win_x_menu")             { cfg->custom_win_x_menu = b; return true; }
  if (key == "show_app_unread_badges")        { cfg->show_app_unread_badges = b; return true; }
  if (key == "parse_title_unread_badges")     { cfg->parse_title_unread_badges = b; return true; }
  if (key == "show_ime_indicator")            { cfg->show_ime_indicator = b; return true; }
  if (key == "touch_gestures_enabled")        { cfg->touch_gestures_enabled = b; return true; }
  if (key == "allow_windows_snap_bar")        { cfg->allow_windows_snap_bar = b; return true; }
  if (key == "game_quiet_mode")               { cfg->game_quiet_mode = b; return true; }
  if (key == "developer_mode")                { cfg->developer_mode = b; return true; }
  return false;
}

}  // namespace

std::string shell_ipc_last_error() {
  return g_last_ipc_error;
}

bool shell_ipc_query(const std::string& req_json,
                     std::string* out_resp,
                     int timeout_ms) {
  if (out_resp == nullptr)
    return false;
  out_resp->clear();
  g_last_ipc_error.clear();

  const std::wstring pipe_name = resolve_shell_pipe_name();
  for (int attempt = 0; attempt < 2; ++attempt) {
    out_resp->clear();
    const ULONGLONG deadline =
        GetTickCount64() + static_cast<ULONGLONG>(std::max(150, timeout_ms));
    HANDLE pipe = INVALID_HANDLE_VALUE;
    DWORD last_err = 0;
    for (;;) {
      SetLastError(0);
      pipe = CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE,
                         0, nullptr, OPEN_EXISTING, 0, nullptr);
      if (pipe != INVALID_HANDLE_VALUE)
        break;
      last_err = GetLastError();
      if (last_err != ERROR_PIPE_BUSY) {
        g_last_ipc_error = "CreateFileW_failed_gle=" + std::to_string(last_err);
        return false;
      }
      const ULONGLONG now = GetTickCount64();
      if (now >= deadline) {
        g_last_ipc_error = "pipe_busy_timeout";
        return false;
      }
      WaitNamedPipeW(pipe_name.c_str(),
                     std::min<DWORD>(static_cast<DWORD>(deadline - now), 100));
    }

    std::string framed = req_json;
    if (framed.empty() || framed.back() != '\n')
      framed.push_back('\n');

    bool write_ok = true;
    size_t written_total = 0;
    while (written_total < framed.size()) {
      DWORD chunk = static_cast<DWORD>(
          std::min<size_t>(framed.size() - written_total, 65536));
      DWORD written = 0;
      if (!WriteFile(pipe, framed.data() + written_total, chunk, &written, nullptr) ||
          written == 0) {
        last_err = GetLastError();
        g_last_ipc_error = "WriteFile_failed_gle=" + std::to_string(last_err);
        write_ok = false;
        break;
      }
      written_total += written;
    }
    if (!write_ok) {
      CloseHandle(pipe);
      if (attempt == 0 && (last_err == ERROR_BROKEN_PIPE || last_err == ERROR_NO_DATA)) {
        Sleep(30);
        continue;
      }
      return false;
    }

    const ULONGLONG reply_deadline =
        GetTickCount64() + static_cast<ULONGLONG>(std::max(2000, timeout_ms * 2));
    char buf[4096];
    bool hit_nl = false;
    while (out_resp->size() < kMaxRespBytes && !hit_nl) {
      DWORD avail = 0;
      if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &avail, nullptr)) {
        const DWORD perr = GetLastError();
        // Drain any trailing bytes still in the pipe buffer before broken pipe.
        DWORD got = 0;
        if (ReadFile(pipe, buf, sizeof(buf), &got, nullptr) && got > 0) {
          for (DWORD i = 0; i < got; ++i) {
            if (buf[i] == '\n') { hit_nl = true; break; }
            if (buf[i] != '\r') out_resp->push_back(buf[i]);
          }
        }
        if (out_resp->empty())
          g_last_ipc_error = "PeekNamedPipe_failed_gle=" + std::to_string(perr);
        break;
      }
      if (avail == 0) {
        if (GetTickCount64() >= reply_deadline) {
          g_last_ipc_error = "reply_timeout";
          break;
        }
        Sleep(5);
        continue;
      }
      const DWORD want = std::min<DWORD>(sizeof(buf), avail);
      DWORD got = 0;
      if (!ReadFile(pipe, buf, want, &got, nullptr) || got == 0)
        break;
      for (DWORD i = 0; i < got; ++i) {
        if (buf[i] == '\n') {
          hit_nl = true;
          break;
        }
        if (buf[i] != '\r')
          out_resp->push_back(buf[i]);
      }
    }

    CloseHandle(pipe);
    if (!out_resp->empty()) {
      g_last_ipc_error.clear();
      return true;
    }
    if (attempt == 0)
      Sleep(30);
  }
  return false;
}

bool load_effective_config(WinomeConfig* out_cfg, bool* out_shell_online) {
  if (out_cfg == nullptr)
    return false;
  if (out_shell_online != nullptr)
    *out_shell_online = false;

  std::string resp;
  if (shell_ipc_query("{\"cmd\":\"config.get\"}", &resp, 1500)) {
    std::string cfg_json;
    if (extract_result_object(resp, &cfg_json)) {
      WinomeConfig parsed;
      if (parse_config(cfg_json, &parsed)) {
        *out_cfg = parsed;
        if (out_shell_online != nullptr)
          *out_shell_online = true;
        return true;
      }
      g_last_ipc_error = "parse_config_failed";
    } else {
      g_last_ipc_error = "extract_result_failed";
    }
  }

  // Standalone fallback: read local %LOCALAPPDATA%\WINOME\config.json.
  reload_config();
  *out_cfg = get_config();
  return true;
}

bool apply_config_key(WinomeConfig* cfg,
                      const std::string& key,
                      const std::string& value,
                      bool* out_applied_via_ipc,
                      std::string* out_err) {
  if (out_applied_via_ipc != nullptr)
    *out_applied_via_ipc = false;
  if (out_err != nullptr)
    out_err->clear();

  std::string req = "{\"cmd\":\"config.set\",\"name\":";
  append_json_escaped(key, &req);
  req += ",\"value\":";
  append_json_escaped(value, &req);
  req += "}";

  std::string resp;
  if (shell_ipc_query(req, &resp, 1500)) {
    if (resp.find("\"ok\":true") != std::string::npos) {
      apply_local_kv(cfg, key, value);
      if (out_applied_via_ipc != nullptr)
        *out_applied_via_ipc = true;
      return true;
    }
    if (out_err != nullptr)
      *out_err = resp;
    return false;
  }

  // Shell offline: apply locally and write config.json directly.
  if (!apply_local_kv(cfg, key, value)) {
    if (out_err != nullptr)
      *out_err = "Unsupported config key or value: " + key;
    return false;
  }
  if (!update_config(*cfg)) {
    if (out_err != nullptr)
      *out_err = "Failed to persist config.json";
    return false;
  }
  return true;
}

bool request_shell_theme_reload() {
  std::string resp;
  return shell_ipc_query("{\"cmd\":\"theme.reload\"}", &resp, 1500) &&
         resp.find("\"ok\":true") != std::string::npos;
}

bool request_shell_locales_reload() {
  std::string resp;
  return shell_ipc_query("{\"cmd\":\"locales.reload\"}", &resp, 1500) &&
         resp.find("\"ok\":true") != std::string::npos;
}

bool request_shell_looking_glass_open() {
  std::string resp;
  return shell_ipc_query("{\"cmd\":\"looking_glass.open\"}", &resp, 1500) &&
         resp.find("\"ok\":true") != std::string::npos;
}

bool query_shell_status(std::string* out_status_json) {
  std::string resp;
  if (!shell_ipc_query("{\"cmd\":\"status\"}", &resp, 800))
    return false;
  if (out_status_json != nullptr)
    *out_status_json = resp;
  return resp.find("\"ok\":true") != std::string::npos;
}

DiagnosticsExportUiSummary request_diagnostics_bundle_export() {
  DiagnosticsExportUiSummary out;

  auto extract_json_str_field = [](const std::string& json,
                                   const char* key) -> std::string {
    const std::string pat = std::string("\"") + key + "\":\"";
    const size_t pos = json.find(pat);
    if (pos == std::string::npos)
      return {};
    size_t i = pos + pat.size();
    std::string val;
    while (i < json.size()) {
      char c = json[i++];
      if (c == '"')
        break;
      if (c == '\\' && i < json.size()) {
        char e = json[i++];
        switch (e) {
          case '"':  val.push_back('"'); break;
          case '\\': val.push_back('\\'); break;
          case '/':  val.push_back('/'); break;
          case 'n':  val.push_back('\n'); break;
          case 'r':  val.push_back('\r'); break;
          case 't':  val.push_back('\t'); break;
          default:   val.push_back(e); break;
        }
      } else {
        val.push_back(c);
      }
    }
    return val;
  };
  auto extract_json_u64_field = [](const std::string& json,
                                   const char* key) -> uint64_t {
    const std::string pat = std::string("\"") + key + "\":";
    const size_t pos = json.find(pat);
    if (pos == std::string::npos)
      return 0;
    size_t i = pos + pat.size();
    while (i < json.size() && std::isspace(static_cast<unsigned char>(json[i])))
      ++i;
    uint64_t v = 0;
    while (i < json.size() && std::isdigit(static_cast<unsigned char>(json[i]))) {
      v = v * 10 + static_cast<uint64_t>(json[i] - '0');
      ++i;
    }
    return v;
  };

  // Prefer live shell IPC so the bundle captures active perf telemetry,
  // subsystem capabilities, worker snapshots, live logs, and Z-order state.
  std::string resp;
  if (shell_ipc_query("{\"cmd\":\"diagnostics.export\"}", &resp, 20000)) {
    out.via_shell_ipc = true;
    if (resp.find("\"ok\":true") != std::string::npos) {
      out.ok = true;
      out.zip_path_utf8 = extract_json_str_field(resp, "zip_path");
      out.file_count =
          static_cast<size_t>(extract_json_u64_field(resp, "file_count"));
      out.compressed_bytes = extract_json_u64_field(resp, "compressed_bytes");
      return out;
    }
    out.error = extract_json_str_field(resp, "error");
    if (out.error.empty())
      out.error = resp;
    return out;
  }

  // Offline fallback: export logs, config.json, crash dumps and monitor/OS
  // summary directly from winome-settings.exe even when winome.exe is stopped.
  const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  winome::DiagnosticsExportOptions opts{};
  opts.extra_summary_text =
      "Export Mode    : offline (winome-settings standalone)\n"
      "Shell IPC Err  : " +
      (g_last_ipc_error.empty() ? std::string("offline") : g_last_ipc_error) +
      "\n";
  opts.flush_stdio = false;
  winome::DiagnosticsExportResult res = winome::export_diagnostics_bundle(opts);
  if (res.ok)
    winome::reveal_file_in_explorer(res.zip_path);
  if (SUCCEEDED(hr_co))
    CoUninitialize();

  out.ok = res.ok;
  out.file_count = res.file_count;
  out.compressed_bytes = res.compressed_bytes;
  out.error = res.error;
  if (!res.zip_path.empty()) {
    const int need = WideCharToMultiByte(
        CP_UTF8, 0, res.zip_path.data(), static_cast<int>(res.zip_path.size()),
        nullptr, 0, nullptr, nullptr);
    if (need > 0) {
      out.zip_path_utf8.resize(static_cast<size_t>(need));
      WideCharToMultiByte(CP_UTF8, 0, res.zip_path.data(),
                          static_cast<int>(res.zip_path.size()),
                          out.zip_path_utf8.data(), need, nullptr, nullptr);
    }
  }
  return out;
}

std::string wide_to_utf8_sc(const std::wstring& w) {
  if (w.empty())
    return {};
  const int need = WideCharToMultiByte(
      CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr,
      nullptr);
  if (need <= 0)
    return {};
  std::string out(static_cast<size_t>(need), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                      out.data(), need, nullptr, nullptr);
  return out;
}

std::wstring default_plugins_dir_wide() {
  wchar_t ov[MAX_PATH] = {};
  const DWORD n = GetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", ov, MAX_PATH);
  if (n > 0 && n < MAX_PATH)
    return std::wstring(ov, n);
  const std::wstring base = winome::app_data_dir();
  if (base.empty())
    return {};
  return base + L"\\plugins";
}

void skip_ws_sc(const std::string& s, size_t* pos) {
  while (*pos < s.size() && std::isspace(static_cast<unsigned char>(s[*pos])))
    ++(*pos);
}

bool parse_json_str_sc(const std::string& s, size_t* pos, std::string* out) {
  skip_ws_sc(s, pos);
  if (*pos >= s.size() || s[*pos] != '"')
    return false;
  ++(*pos);
  std::string res;
  while (*pos < s.size()) {
    const char ch = s[(*pos)++];
    if (ch == '"') {
      *out = std::move(res);
      return true;
    }
    if (ch == '\\') {
      if (*pos >= s.size())
        return false;
      const char esc = s[(*pos)++];
      switch (esc) {
        case '"': res.push_back('"'); break;
        case '\\': res.push_back('\\'); break;
        case '/': res.push_back('/'); break;
        case 'b': res.push_back('\b'); break;
        case 'f': res.push_back('\f'); break;
        case 'n': res.push_back('\n'); break;
        case 'r': res.push_back('\r'); break;
        case 't': res.push_back('\t'); break;
        default: res.push_back(esc); break;
      }
    } else {
      res.push_back(ch);
    }
  }
  return false;
}

bool parse_json_bool_sc(const std::string& s, size_t* pos, bool* out) {
  skip_ws_sc(s, pos);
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

bool parse_json_int_sc(const std::string& s, size_t* pos, int64_t* out) {
  skip_ws_sc(s, pos);
  const size_t start = *pos;
  if (*pos < s.size() && (s[*pos] == '-' || s[*pos] == '+'))
    ++(*pos);
  const size_t d0 = *pos;
  while (*pos < s.size() && std::isdigit(static_cast<unsigned char>(s[*pos])))
    ++(*pos);
  if (*pos == d0)
    return false;
  *out = std::strtoll(s.substr(start, *pos - start).c_str(), nullptr, 10);
  return true;
}

bool skip_json_val_sc(const std::string& s, size_t* pos) {
  skip_ws_sc(s, pos);
  if (*pos >= s.size())
    return false;
  const char c = s[*pos];
  if (c == '"') {
    std::string dummy;
    return parse_json_str_sc(s, pos, &dummy);
  }
  if (c == '{' || c == '[') {
    const char open = c;
    const char close = (c == '{') ? '}' : ']';
    int depth = 1;
    ++(*pos);
    while (*pos < s.size() && depth > 0) {
      if (s[*pos] == '"') {
        std::string dummy;
        if (!parse_json_str_sc(s, pos, &dummy))
          return false;
        continue;
      }
      if (s[*pos] == open) ++depth;
      else if (s[*pos] == close) --depth;
      ++(*pos);
    }
    return depth == 0;
  }
  while (*pos < s.size() && s[*pos] != ',' && s[*pos] != '}' &&
         s[*pos] != ']' && !std::isspace(static_cast<unsigned char>(s[*pos]))) {
    ++(*pos);
  }
  return true;
}

bool parse_json_str_array_sc(const std::string& s,
                             size_t* pos,
                             std::vector<std::string>* out) {
  skip_ws_sc(s, pos);
  if (*pos >= s.size() || s[*pos] != '[')
    return false;
  ++(*pos);
  out->clear();
  while (*pos < s.size()) {
    skip_ws_sc(s, pos);
    if (*pos >= s.size())
      return false;
    if (s[*pos] == ']') {
      ++(*pos);
      return true;
    }
    if (s[*pos] == ',') {
      ++(*pos);
      continue;
    }
    std::string val;
    if (!parse_json_str_sc(s, pos, &val))
      return false;
    out->push_back(std::move(val));
  }
  return false;
}

bool parse_plugin_entry_obj(const std::string& s,
                            size_t* pos,
                            PluginListEntry* out) {
  *out = PluginListEntry{};
  skip_ws_sc(s, pos);
  if (*pos >= s.size() || s[*pos] != '{')
    return false;
  ++(*pos);
  while (*pos < s.size()) {
    skip_ws_sc(s, pos);
    if (*pos >= s.size())
      return false;
    if (s[*pos] == '}') {
      ++(*pos);
      if (out->name.empty())
        out->name = out->id;
      return !out->id.empty();
    }
    if (s[*pos] == ',') {
      ++(*pos);
      continue;
    }
    std::string key;
    if (!parse_json_str_sc(s, pos, &key))
      return false;
    skip_ws_sc(s, pos);
    if (*pos >= s.size() || s[*pos] != ':')
      return false;
    ++(*pos);
    if (key == "id") {
      if (!parse_json_str_sc(s, pos, &out->id)) return false;
    } else if (key == "name") {
      if (!parse_json_str_sc(s, pos, &out->name)) return false;
    } else if (key == "version") {
      if (!parse_json_str_sc(s, pos, &out->version)) return false;
    } else if (key == "description") {
      if (!parse_json_str_sc(s, pos, &out->description)) return false;
    } else if (key == "author") {
      if (!parse_json_str_sc(s, pos, &out->author)) return false;
    } else if (key == "homepage" || key == "url") {
      if (!parse_json_str_sc(s, pos, &out->homepage)) return false;
    } else if (key == "dir") {
      if (!parse_json_str_sc(s, pos, &out->dir_utf8)) return false;
    } else if (key == "state") {
      if (!parse_json_str_sc(s, pos, &out->state)) return false;
    } else if (key == "last_error") {
      if (!parse_json_str_sc(s, pos, &out->last_error)) return false;
    } else if (key == "enabled") {
      if (!parse_json_bool_sc(s, pos, &out->enabled)) return false;
    } else if (key == "deelevated") {
      if (!parse_json_bool_sc(s, pos, &out->deelevated)) return false;
    } else if (key == "declares_dev") {
      if (!parse_json_bool_sc(s, pos, &out->declares_dev)) return false;
    } else if (key == "dev_allowed") {
      if (!parse_json_bool_sc(s, pos, &out->dev_allowed)) return false;
    } else if (key == "pid") {
      int64_t v = 0;
      if (!parse_json_int_sc(s, pos, &v)) return false;
      out->pid = static_cast<uint32_t>(std::max<int64_t>(0, v));
    } else if (key == "crash_count") {
      int64_t v = 0;
      if (!parse_json_int_sc(s, pos, &v)) return false;
      out->crash_count = static_cast<int>(v);
    } else if (key == "max_memory_mb") {
      int64_t v = 64;
      if (!parse_json_int_sc(s, pos, &v)) return false;
      out->max_memory_mb = static_cast<int>(v);
    } else if (key == "capabilities") {
      if (!parse_json_str_array_sc(s, pos, &out->capabilities)) return false;
    } else if (key == "mounted_slots") {
      if (!parse_json_str_array_sc(s, pos, &out->mounted_slots)) return false;
    } else if (key == "recent_logs") {
      if (!parse_json_str_array_sc(s, pos, &out->recent_logs)) return false;
    } else {
      if (!skip_json_val_sc(s, pos)) return false;
    }
  }
  return false;
}

bool parse_plugin_list_result(const std::string& obj, PluginListSnapshot* out) {
  size_t pos = 0;
  skip_ws_sc(obj, &pos);
  if (pos >= obj.size() || obj[pos] != '{')
    return false;
  ++pos;
  while (pos < obj.size()) {
    skip_ws_sc(obj, &pos);
    if (pos >= obj.size())
      break;
    if (obj[pos] == '}')
      return true;
    if (obj[pos] == ',') {
      ++pos;
      continue;
    }
    std::string key;
    if (!parse_json_str_sc(obj, &pos, &key))
      return false;
    skip_ws_sc(obj, &pos);
    if (pos >= obj.size() || obj[pos] != ':')
      return false;
    ++pos;
    if (key == "safe_mode") {
      if (!parse_json_bool_sc(obj, &pos, &out->safe_mode)) return false;
    } else if (key == "plugins_dir") {
      if (!parse_json_str_sc(obj, &pos, &out->plugins_dir_utf8)) return false;
    } else if (key == "plugins") {
      skip_ws_sc(obj, &pos);
      if (pos >= obj.size() || obj[pos] != '[')
        return false;
      ++pos;
      while (pos < obj.size()) {
        skip_ws_sc(obj, &pos);
        if (pos >= obj.size())
          return false;
        if (obj[pos] == ']') {
          ++pos;
          break;
        }
        if (obj[pos] == ',') {
          ++pos;
          continue;
        }
        PluginListEntry entry;
        if (!parse_plugin_entry_obj(obj, &pos, &entry))
          return false;
        out->plugins.push_back(std::move(entry));
      }
    } else {
      if (!skip_json_val_sc(obj, &pos)) return false;
    }
  }
  return true;
}

std::string read_small_file_utf8(const std::wstring& path) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE)
    return {};
  LARGE_INTEGER sz{};
  std::string out;
  if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 524288) {
    out.resize(static_cast<size_t>(sz.QuadPart));
    DWORD got = 0;
    if (ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr))
      out.resize(got);
    else
      out.clear();
  }
  CloseHandle(f);
  return out;
}

bool query_plugins_list(const WinomeConfig& cfg, PluginListSnapshot* out) {
  if (out == nullptr)
    return false;
  *out = PluginListSnapshot{};

  std::string resp;
  std::string res_obj;
  if (shell_ipc_query("{\"cmd\":\"plugin.list\"}", &resp, 1800) &&
      extract_result_object(resp, &res_obj) &&
      parse_plugin_list_result(res_obj, out)) {
    out->via_ipc = true;
    if (out->plugins_dir_utf8.empty())
      out->plugins_dir_utf8 = wide_to_utf8_sc(default_plugins_dir_wide());
    return true;
  }

  // Offline fallback: scan %LOCALAPPDATA%\WINOME\plugins\*\manifest.json.
  const std::wstring root = default_plugins_dir_wide();
  out->plugins_dir_utf8 = wide_to_utf8_sc(root);
  if (root.empty())
    return false;
  CreateDirectoryW(root.c_str(), nullptr);

  WIN32_FIND_DATAW fd{};
  HANDLE hFind = FindFirstFileW((root + L"\\*").c_str(), &fd);
  if (hFind == INVALID_HANDLE_VALUE)
    return true;
  do {
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
      continue;
    const std::wstring entry_name = fd.cFileName;
    if (entry_name == L"." || entry_name == L"..")
      continue;
    const std::wstring pdir = root + L"\\" + entry_name;
    const std::string raw = read_small_file_utf8(pdir + L"\\manifest.json");
    if (raw.empty())
      continue;
    // Skip standalone DEV module folders living in the unified plugins/ root.
    if (raw.find("\"winome.dev-module\"") != std::string::npos &&
        raw.find("\"exec\"") == std::string::npos) {
      continue;
    }
    if (raw.find("\"exec\"") == std::string::npos)
      continue;
    size_t pos = 0;
    PluginListEntry item;
    if (!parse_plugin_entry_obj(raw, &pos, &item))
      continue;
    item.dir_utf8 = wide_to_utf8_sc(pdir);
    const bool cfg_enabled =
        std::find(cfg.enabled_plugins.begin(), cfg.enabled_plugins.end(),
                  item.id) != cfg.enabled_plugins.end();
    item.enabled = item.enabled && cfg_enabled;
    for (const auto& cap : item.capabilities) {
      if (cap == "dev" || cap.rfind("dev:", 0) == 0) {
        item.declares_dev = true;
        break;
      }
    }
    item.dev_allowed =
        std::find(cfg.dev_allowed_plugins.begin(),
                  cfg.dev_allowed_plugins.end(), item.id) !=
        cfg.dev_allowed_plugins.end();
    item.state = item.enabled ? "Offline" : "Disabled";
    out->plugins.push_back(std::move(item));
  } while (FindNextFileW(hFind, &fd));
  FindClose(hFind);
  std::sort(out->plugins.begin(), out->plugins.end(),
            [](const PluginListEntry& a, const PluginListEntry& b) {
              return a.id < b.id;
            });
  return true;
}

bool query_plugin_live_logs(const std::string& plugin_id,
                            std::vector<std::string>* out_lines,
                            std::string* out_last_error,
                            bool* out_via_ipc) {
  if (out_lines) out_lines->clear();
  if (out_last_error) out_last_error->clear();
  if (out_via_ipc) *out_via_ipc = false;
  if (plugin_id.empty())
    return false;

  bool connected = false;
  std::vector<std::string> ring_lines;
  {
    std::string req = "{\"cmd\":\"logs.tail\",\"tag\":";
    append_json_escaped(std::string("plugin:") + plugin_id, &req);
    req += ",\"count\":200}";
    std::string resp;
    std::string res_obj;
    if (shell_ipc_query(req, &resp, 1800) &&
        extract_result_object(resp, &res_obj)) {
      connected = true;
      size_t pos = res_obj.find("\"entries\"");
      if (pos != std::string::npos) {
        pos = res_obj.find('[', pos);
        if (pos != std::string::npos) {
          ++pos;
          while (pos < res_obj.size()) {
            skip_ws_sc(res_obj, &pos);
            if (pos >= res_obj.size() || res_obj[pos] == ']')
              break;
            if (res_obj[pos] == ',') {
              ++pos;
              continue;
            }
            if (res_obj[pos] != '{')
              break;
            ++pos;
            std::string entry_text;
            while (pos < res_obj.size()) {
              skip_ws_sc(res_obj, &pos);
              if (pos >= res_obj.size())
                break;
              if (res_obj[pos] == '}') {
                ++pos;
                break;
              }
              if (res_obj[pos] == ',') {
                ++pos;
                continue;
              }
              std::string k;
              if (!parse_json_str_sc(res_obj, &pos, &k))
                break;
              skip_ws_sc(res_obj, &pos);
              if (pos >= res_obj.size() || res_obj[pos] != ':')
                break;
              ++pos;
              if (k == "text") {
                parse_json_str_sc(res_obj, &pos, &entry_text);
              } else {
                if (!skip_json_val_sc(res_obj, &pos))
                  break;
              }
            }
            if (!entry_text.empty())
              ring_lines.push_back(std::move(entry_text));
          }
        }
      }
    }
  }

  // Also fetch live plugin.list for latest last_error and recent_logs fallback.
  std::vector<std::string> recent_lines;
  {
    std::string resp;
    std::string res_obj;
    PluginListSnapshot snap;
    if (shell_ipc_query("{\"cmd\":\"plugin.list\"}", &resp, 1800) &&
        extract_result_object(resp, &res_obj) &&
        parse_plugin_list_result(res_obj, &snap)) {
      connected = true;
      for (const auto& p : snap.plugins) {
        if (p.id == plugin_id) {
          if (out_last_error) *out_last_error = p.last_error;
          recent_lines = p.recent_logs;
          break;
        }
      }
    }
  }

  if (out_via_ipc) *out_via_ipc = connected;
  if (out_lines) {
    if (!ring_lines.empty())
      *out_lines = std::move(ring_lines);
    else
      *out_lines = std::move(recent_lines);
  }
  return connected;
}

bool request_plugin_action(WinomeConfig* cfg,
                           const std::string& op,
                           const std::string& plugin_id,
                           bool* out_via_ipc,
                           std::string* out_err) {
  if (out_via_ipc) *out_via_ipc = false;
  if (out_err) out_err->clear();

  std::string req = "{\"cmd\":\"plugin." + op + "\"";
  if (!plugin_id.empty()) {
    req += ",\"name\":";
    append_json_escaped(plugin_id, &req);
  }
  req.push_back('}');

  std::string resp;
  if (shell_ipc_query(req, &resp, 3000)) {
    if (out_via_ipc) *out_via_ipc = true;
    if (resp.find("\"ok\":true") != std::string::npos) {
      if (cfg != nullptr && (op == "enable" || op == "disable")) {
        auto it = std::find(cfg->enabled_plugins.begin(),
                            cfg->enabled_plugins.end(), plugin_id);
        if (op == "enable" && it == cfg->enabled_plugins.end())
          cfg->enabled_plugins.push_back(plugin_id);
        else if (op == "disable" && it != cfg->enabled_plugins.end())
          cfg->enabled_plugins.erase(it);
      } else if (cfg != nullptr && (op == "dev_allow" || op == "dev_revoke")) {
        auto it = std::find(cfg->dev_allowed_plugins.begin(),
                            cfg->dev_allowed_plugins.end(), plugin_id);
        if (op == "dev_allow" && it == cfg->dev_allowed_plugins.end())
          cfg->dev_allowed_plugins.push_back(plugin_id);
        else if (op == "dev_revoke" && it != cfg->dev_allowed_plugins.end())
          cfg->dev_allowed_plugins.erase(it);
      }
      return true;
    }
    if (out_err) {
      const size_t kpos = resp.find("\"error\":");
      if (kpos != std::string::npos) {
        size_t p = kpos + 8;
        std::string extracted;
        if (parse_json_str_sc(resp, &p, &extracted))
          *out_err = std::move(extracted);
      }
      if (out_err->empty())
        *out_err = resp;
    }
    return false;
  }

  // Offline fallback for enable / disable / dev_allow / dev_revoke.
  if (cfg != nullptr && !plugin_id.empty() &&
      (op == "enable" || op == "disable" || op == "dev_allow" ||
       op == "dev_revoke")) {
    if (op == "enable" || op == "disable") {
      auto it = std::find(cfg->enabled_plugins.begin(),
                          cfg->enabled_plugins.end(), plugin_id);
      if (op == "enable") {
        if (it == cfg->enabled_plugins.end())
          cfg->enabled_plugins.push_back(plugin_id);
      } else if (it != cfg->enabled_plugins.end()) {
        cfg->enabled_plugins.erase(it);
      }
    } else {
      auto it = std::find(cfg->dev_allowed_plugins.begin(),
                          cfg->dev_allowed_plugins.end(), plugin_id);
      if (op == "dev_allow") {
        if (it == cfg->dev_allowed_plugins.end())
          cfg->dev_allowed_plugins.push_back(plugin_id);
      } else if (it != cfg->dev_allowed_plugins.end()) {
        cfg->dev_allowed_plugins.erase(it);
      }
    }
    winome::update_config(*cfg);
    return true;
  }

  if (out_err)
    *out_err = "WINOME Shell is offline";
  return false;
}

bool query_plugin_ui_slots(std::vector<PluginUiSlotSpec>* out,
                           const std::string& slot_filter) {
  if (out == nullptr)
    return false;
  out->clear();
  std::string req = "{\"cmd\":\"plugin.ui_slots\"";
  if (!slot_filter.empty()) {
    req += ",\"slot\":";
    append_json_escaped(slot_filter, &req);
  }
  req.push_back('}');
  std::string resp;
  std::string res_obj;
  if (!shell_ipc_query(req, &resp, 1500) ||
      !extract_result_object(resp, &res_obj)) {
    return false;
  }
  return winome::parse_plugin_ui_slots_list_json(res_obj, out);
}

bool query_dev_modules_list(const WinomeConfig& cfg, DevModulesSnapshot* out) {
  if (out == nullptr)
    return false;
  *out = DevModulesSnapshot{};
  out->developer_mode = cfg.developer_mode;
  out->modules_dir_utf8 = wide_to_utf8_sc(winome::dev_modules_directory());

  std::string resp;
  std::string res_obj;
  if (shell_ipc_query("{\"cmd\":\"dev.module.list\"}", &resp, 1800) &&
      extract_result_object(resp, &res_obj)) {
    size_t pos = 0;
    skip_ws_sc(res_obj, &pos);
    if (pos < res_obj.size() && res_obj[pos] == '{') {
      ++pos;
      while (pos < res_obj.size()) {
        skip_ws_sc(res_obj, &pos);
        if (pos >= res_obj.size() || res_obj[pos] == '}') break;
        if (res_obj[pos] == ',') { ++pos; continue; }
        std::string key;
        if (!parse_json_str_sc(res_obj, &pos, &key)) break;
        skip_ws_sc(res_obj, &pos);
        if (pos >= res_obj.size() || res_obj[pos] != ':') break;
        ++pos;
        if (key == "developer_mode") {
          parse_json_bool_sc(res_obj, &pos, &out->developer_mode);
        } else if (key == "modules_dir") {
          parse_json_str_sc(res_obj, &pos, &out->modules_dir_utf8);
        } else if (key == "modules") {
          skip_ws_sc(res_obj, &pos);
          if (pos < res_obj.size() && res_obj[pos] == '[') {
            ++pos;
            while (pos < res_obj.size()) {
              skip_ws_sc(res_obj, &pos);
              if (pos >= res_obj.size() || res_obj[pos] == ']') {
                if (pos < res_obj.size()) ++pos;
                break;
              }
              if (res_obj[pos] == ',') { ++pos; continue; }
              const size_t obj_start = pos;
              if (!skip_json_val_sc(res_obj, &pos)) break;
              const std::string item_json =
                  res_obj.substr(obj_start, pos - obj_start);
              DevModuleListEntry entry;
              if (winome::parse_dev_module_json(item_json, &entry.spec)) {
                size_t p2 = item_json.find("\"active\":");
                if (p2 != std::string::npos) {
                  p2 += 9;
                  parse_json_bool_sc(item_json, &p2, &entry.active);
                }
                size_t p3 = item_json.find("\"run_count\":");
                if (p3 != std::string::npos) {
                  p3 += 12;
                  int64_t rc = 0;
                  if (parse_json_int_sc(item_json, &p3, &rc) && rc > 0)
                    entry.run_count = static_cast<uint64_t>(rc);
                }
                size_t p4 = item_json.find("\"last_error\":");
                if (p4 != std::string::npos) {
                  p4 += 13;
                  parse_json_str_sc(item_json, &p4, &entry.last_error);
                }
                size_t p5 = item_json.find("\"bundled_in_plugin\":");
                if (p5 != std::string::npos) {
                  p5 += 20;
                  parse_json_bool_sc(item_json, &p5,
                                     &entry.spec.bundled_in_plugin);
                }
                size_t p6 = item_json.find("\"source_path\":");
                if (p6 != std::string::npos) {
                  p6 += 14;
                  parse_json_str_sc(item_json, &p6,
                                    &entry.spec.source_path_utf8);
                }
                out->modules.push_back(std::move(entry));
              }
            }
          }
        } else {
          if (!skip_json_val_sc(res_obj, &pos)) break;
        }
      }
      out->via_ipc = true;
      return true;
    }
  }

  // Offline fallback: scan unified %LOCALAPPDATA%\WINOME\plugins\ directory.
  for (auto& spec : winome::dev_modules_scan_disk()) {
    DevModuleListEntry e;
    e.spec = std::move(spec);
    out->modules.push_back(std::move(e));
  }
  return true;
}

bool request_dev_module_save(const DevModuleSpec& spec,
                             bool* out_via_ipc,
                             std::string* out_err) {
  if (out_via_ipc) *out_via_ipc = false;
  if (out_err) out_err->clear();

  const std::string body = winome::serialize_dev_module_json(spec, false);
  std::string req = "{\"cmd\":\"dev.module.save\",\"body\":";
  append_json_escaped(body, &req);
  req.push_back('}');

  std::string resp;
  if (shell_ipc_query(req, &resp, 2500)) {
    if (out_via_ipc) *out_via_ipc = true;
    if (resp.find("\"ok\":true") != std::string::npos)
      return true;
    if (out_err) {
      const size_t kpos = resp.find("\"error\":");
      if (kpos != std::string::npos) {
        size_t p = kpos + 8;
        parse_json_str_sc(resp, &p, out_err);
      }
      if (out_err->empty()) *out_err = resp;
    }
    return false;
  }

  return winome::dev_module_save_to_disk(spec, out_err);
}

bool request_dev_module_action(const std::string& op,
                               const std::string& module_id,
                               bool* out_via_ipc,
                               std::string* out_err) {
  if (out_via_ipc) *out_via_ipc = false;
  if (out_err) out_err->clear();

  std::string req = "{\"cmd\":\"dev.module." + op + "\"";
  if (!module_id.empty()) {
    req += ",\"name\":";
    append_json_escaped(module_id, &req);
  }
  req.push_back('}');

  std::string resp;
  if (shell_ipc_query(req, &resp, 3000)) {
    if (out_via_ipc) *out_via_ipc = true;
    if (resp.find("\"ok\":true") != std::string::npos)
      return true;
    if (out_err) {
      const size_t kpos = resp.find("\"error\":");
      if (kpos != std::string::npos) {
        size_t p = kpos + 8;
        parse_json_str_sc(resp, &p, out_err);
      }
      if (out_err->empty()) *out_err = resp;
    }
    return false;
  }

  // Offline disk fallback for enable / disable / delete.
  if (op == "delete" && !module_id.empty()) {
    std::string src_path;
    bool standalone = true;
    for (const auto& spec : winome::dev_modules_scan_disk()) {
      if (spec.id == module_id) {
        src_path = spec.source_path_utf8;
        standalone = spec.owner_plugin.empty() && !spec.bundled_in_plugin;
        break;
      }
    }
    return winome::dev_module_delete_from_disk(module_id, out_err, {},
                                               src_path, standalone);
  }
  if ((op == "enable" || op == "disable") && !module_id.empty()) {
    for (auto spec : winome::dev_modules_scan_disk()) {
      if (spec.id == module_id) {
        spec.enabled = (op == "enable");
        return winome::dev_module_save_to_disk(spec, out_err);
      }
    }
    if (out_err) *out_err = "unknown dev module";
    return false;
  }
  if (out_err) *out_err = "WINOME Shell is offline";
  return false;
}

bool send_plugin_ui_event(const std::string& plugin_id,
                          const std::string& slot,
                          const std::string& widget_id,
                          const std::string& event_type,
                          const std::string& value_json) {
  std::string req = "{\"cmd\":\"plugin.ui_event\",\"name\":";
  append_json_escaped(plugin_id, &req);
  req += ",\"slot\":";
  append_json_escaped(slot, &req);
  req += ",\"widget_id\":";
  append_json_escaped(widget_id, &req);
  req += ",\"action\":";
  append_json_escaped(event_type, &req);
  req += ",\"value_json\":";
  append_json_escaped(value_json.empty() ? "null" : value_json, &req);
  req.push_back('}');
  std::string resp;
  return shell_ipc_query(req, &resp, 1500) &&
         resp.find("\"ok\":true") != std::string::npos;
}

bool poll_shell_events(uint64_t after_seq, ShellEventsPollResult* out) {
  if (out == nullptr)
    return false;
  char req[96];
  std::snprintf(req, sizeof(req), "{\"cmd\":\"events.poll\",\"index\":%llu}",
                static_cast<unsigned long long>(after_seq));
  std::string resp;
  if (!shell_ipc_query(req, &resp, 450))
    return false;
  return parse_shell_events_poll_json(resp, out);
}

std::string normalize_panel_id(const std::string& raw) {
  std::string s;
  s.reserve(raw.size());
  for (unsigned char ch : raw) {
    if (ch == ' ' || ch == '_')
      s.push_back('-');
    else
      s.push_back(static_cast<char>(std::tolower(ch)));
  }
  if (s.empty() || s == "default")
    return "appearance";
  if (s == "behavior" || s == "developer" || s == "shell" || s == "workspaces")
    return "multitasking";
  if (s == "about" || s == "diagnostics" || s == "datetime" ||
      s == "dateandtime" || s == "region" || s == "regionlanguage" ||
      s == "language")
    return "system";
  if (s == "background" || s == "personalization" || s == "colors" ||
      s == "theme")
    return "appearance";
  if (s == "network" || s == "network-wifi")
    return "wifi";
  if (s == "bt")
    return "bluetooth";
  if (s == "displays" || s == "nightlight")
    return "display";
  if (s == "audio")
    return "sound";
  if (s == "powersleep" || s == "battery")
    return "power";
  if (s == "typing" || s == "ime")
    return "keyboard";
  if (s == "mousetouchpad" || s == "touchpad")
    return "mouse";
  if (s == "apps" || s == "appsfeatures")
    return "applications";
  if (s == "easeofaccess" || s == "accessibility")
    return "universal-access";
  if (s == "extension" || s == "plugins" || s == "plugin" || s == "addons")
    return "extensions";
  return s;
}

}  // namespace winome::settings
