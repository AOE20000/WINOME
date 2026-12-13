// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "shell-client.h"

#include "diagnostics-export.h"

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
  if (key == "tray_location") {
    if (val == "panel" || val == "quick_settings") {
      cfg->tray_location = val;
      return true;
    }
    return false;
  }
  if (key == "live_wallpaper_mode") {
    if (val == "live" || val == "snapshot" || val == "off") {
      cfg->live_wallpaper_mode = val;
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
  return s;
}

}  // namespace winome::settings
