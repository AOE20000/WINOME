// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Out-of-process stdio JSON plugin host with Win32 Job Object isolation,
// capability ACLs, rate limiting, and crash-loop circuit breaker.

#include "plugin-host.h"

#include "config.h"
#include "debug-runtime.h"
#include "dev-modules.h"
#include "host-utils.h"
#include "i18n.h"
#include "json-lite.h"
#include "winome-i18n.h"

#include <windows.h>
#include <sddl.h>
#include <glib.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace winome {
namespace {

constexpr size_t kMaxPluginLineBytes = 65536;
constexpr DWORD kStopGraceMs = 350;

int64_t monotonic_ms() {
  return g_get_monotonic_time() / 1000;
}

std::string utf8_from_wide(const std::wstring& w) {
  if (w.empty())
    return {};
  int need = WideCharToMultiByte(CP_UTF8, 0, w.c_str(),
                                 static_cast<int>(w.size()),
                                 nullptr, 0, nullptr, nullptr);
  if (need <= 0)
    return {};
  std::string out(static_cast<size_t>(need), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                      &out[0], need, nullptr, nullptr);
  return out;
}

std::wstring wide_from_utf8(const std::string& s) {
  if (s.empty())
    return {};
  int need = MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                                 static_cast<int>(s.size()), nullptr, 0);
  if (need <= 0)
    return {};
  std::wstring out(static_cast<size_t>(need), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                      &out[0], need);
  return out;
}

std::string sanitize_utf8(const std::string& s) {
  if (s.empty())
    return {};
  if (g_utf8_validate(s.c_str(), static_cast<gssize>(s.size()), nullptr))
    return s;
  gchar* clean = g_utf8_make_valid(s.c_str(), static_cast<gssize>(s.size()));
  std::string out = clean ? clean : "";
  g_free(clean);
  return out;
}

void append_json_escaped(const std::string& s, std::string* out) {
  winome::append_json_quoted(s, out);
}

void skip_ws(const std::string& s, size_t* pos) {
  while (*pos < s.size() &&
         std::isspace(static_cast<unsigned char>(s[*pos]))) {
    ++(*pos);
  }
}

bool hex4_to_u16(const std::string& s, size_t pos, uint16_t* out) {
  if (pos + 4 > s.size())
    return false;
  uint16_t val = 0;
  for (size_t i = 0; i < 4; ++i) {
    char c = s[pos + i];
    uint16_t d = 0;
    if (c >= '0' && c <= '9') d = static_cast<uint16_t>(c - '0');
    else if (c >= 'a' && c <= 'f') d = static_cast<uint16_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') d = static_cast<uint16_t>(c - 'A' + 10);
    else return false;
    val = static_cast<uint16_t>((val << 4) | d);
  }
  *out = val;
  return true;
}

void append_utf8_codepoint(uint32_t cp, std::string* out) {
  if (cp <= 0x7F) {
    out->push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out->push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out->push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out->push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

bool parse_json_str(const std::string& s, size_t* pos, std::string* out) {
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '"')
    return false;
  ++(*pos);
  std::string res;
  while (*pos < s.size()) {
    char ch = s[(*pos)++];
    if (ch == '"') {
      *out = std::move(res);
      return true;
    }
    if (ch == '\\') {
      if (*pos >= s.size())
        return false;
      char esc = s[(*pos)++];
      switch (esc) {
        case '"':  res.push_back('"'); break;
        case '\\': res.push_back('\\'); break;
        case '/':  res.push_back('/'); break;
        case 'b':  res.push_back('\b'); break;
        case 'f':  res.push_back('\f'); break;
        case 'n':  res.push_back('\n'); break;
        case 'r':  res.push_back('\r'); break;
        case 't':  res.push_back('\t'); break;
        case 'u': {
          uint16_t w1 = 0;
          if (!hex4_to_u16(s, *pos, &w1))
            return false;
          *pos += 4;
          uint32_t cp = w1;
          if (w1 >= 0xD800 && w1 <= 0xDBFF &&
              *pos + 6 <= s.size() && s[*pos] == '\\' && s[*pos + 1] == 'u') {
            uint16_t w2 = 0;
            if (hex4_to_u16(s, *pos + 2, &w2) && w2 >= 0xDC00 && w2 <= 0xDFFF) {
              *pos += 6;
              cp = 0x10000 + (((static_cast<uint32_t>(w1 - 0xD800)) << 10) |
                              static_cast<uint32_t>(w2 - 0xDC00));
            }
          }
          append_utf8_codepoint(cp, &res);
          break;
        }
        default:   res.push_back(esc); break;
      }
    } else {
      res.push_back(ch);
    }
  }
  return false;
}

bool parse_json_int(const std::string& s, size_t* pos, int* out) {
  skip_ws(s, pos);
  size_t start = *pos;
  if (*pos < s.size() && (s[*pos] == '-' || s[*pos] == '+'))
    ++(*pos);
  size_t d0 = *pos;
  while (*pos < s.size() && std::isdigit(static_cast<unsigned char>(s[*pos])))
    ++(*pos);
  if (*pos == d0)
    return false;
  *out = std::atoi(s.substr(start, *pos - start).c_str());
  return true;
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

bool skip_val(const std::string& s, size_t* pos) {
  skip_ws(s, pos);
  if (*pos >= s.size())
    return false;
  char c = s[*pos];
  if (c == '"') {
    std::string dummy;
    return parse_json_str(s, pos, &dummy);
  }
  if (c == '{' || c == '[') {
    char open = c;
    char close = (c == '{') ? '}' : ']';
    int depth = 1;
    ++(*pos);
    while (*pos < s.size() && depth > 0) {
      if (s[*pos] == '"') {
        std::string dummy;
        if (!parse_json_str(s, pos, &dummy))
          return false;
        continue;
      }
      if (s[*pos] == open)
        ++depth;
      else if (s[*pos] == close)
        --depth;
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

bool parse_json_str_array(const std::string& s, size_t* pos,
                          std::vector<std::string>* out) {
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '[')
    return false;
  ++(*pos);
  std::vector<std::string> items;
  while (*pos < s.size()) {
    skip_ws(s, pos);
    if (*pos >= s.size())
      return false;
    if (s[*pos] == ']') {
      ++(*pos);
      *out = std::move(items);
      return true;
    }
    if (s[*pos] == ',') {
      ++(*pos);
      continue;
    }
    std::string val;
    if (!parse_json_str(s, pos, &val))
      return false;
    items.push_back(std::move(val));
  }
  return false;
}

bool is_safe_plugin_id(const std::string& id) {
  if (id.empty() || id.size() > 64)
    return false;
  if (id == "." || id == ".." || id.find("..") != std::string::npos)
    return false;
  for (unsigned char ch : id) {
    if (!(std::isalnum(ch) || ch == '.' || ch == '_' || ch == '-'))
      return false;
  }
  return true;
}

bool has_path_traversal(const std::string& path) {
  if (path.find('\0') != std::string::npos)
    return true;
  if (path == "..")
    return true;
  if (path.find("../") != std::string::npos ||
      path.find("..\\") != std::string::npos ||
      path.find("/..") != std::string::npos ||
      path.find("\\..") != std::string::npos) {
    return true;
  }
  return false;
}

std::wstring quote_win32_arg(const std::wstring& arg) {
  if (arg.empty())
    return L"\"\"";
  bool need_quotes = false;
  for (wchar_t c : arg) {
    if (c == L' ' || c == L'\t' || c == L'"') {
      need_quotes = true;
      break;
    }
  }
  if (!need_quotes)
    return arg;

  std::wstring out = L"\"";
  size_t bs = 0;
  for (wchar_t c : arg) {
    if (c == L'\\') {
      ++bs;
    } else if (c == L'"') {
      out.append(bs * 2 + 1, L'\\');
      out.push_back(L'"');
      bs = 0;
    } else {
      out.append(bs, L'\\');
      out.push_back(c);
      bs = 0;
    }
  }
  out.append(bs * 2, L'\\');
  out.push_back(L'"');
  return out;
}

std::wstring resolve_exec_path(const std::wstring& plugin_dir,
                               const std::string& exec_utf8) {
  const std::wstring raw = wide_from_utf8(exec_utf8);
  if (raw.empty())
    return {};
  const bool is_abs = (raw.size() >= 2 && raw[1] == L':') ||
                      raw[0] == L'\\' || raw[0] == L'/';
  if (!is_abs && !plugin_dir.empty()) {
    const std::wstring candidate = plugin_dir + L"\\" + raw;
    const DWORD attrs = GetFileAttributesW(candidate.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES &&
        (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
      return candidate;
    }
  }
  // PATH lookup for bare interpreter names (e.g. "pythonw.exe", "python", "node").
  if (!is_abs && raw.find(L'\\') == std::wstring::npos &&
      raw.find(L'/') == std::wstring::npos) {
    wchar_t found[MAX_PATH * 2] = {};
    const DWORD n = SearchPathW(nullptr, raw.c_str(), L".exe",
                                static_cast<DWORD>(sizeof(found) / sizeof(wchar_t)),
                                found, nullptr);
    if (n > 0 && n < sizeof(found) / sizeof(wchar_t))
      return std::wstring(found, n);
  }
  return raw;
}

DWORD query_current_process_il() {
  HANDLE tok = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) || tok == nullptr)
    return SECURITY_MANDATORY_MEDIUM_RID;
  DWORD needed = 0;
  GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &needed);
  DWORD rid = SECURITY_MANDATORY_MEDIUM_RID;
  if (needed > 0) {
    std::vector<uint8_t> buf(needed);
    if (GetTokenInformation(tok, TokenIntegrityLevel, buf.data(), needed, &needed)) {
      auto* tml = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
      if (tml->Label.Sid != nullptr) {
        const PUCHAR count = GetSidSubAuthorityCount(tml->Label.Sid);
        if (count != nullptr && *count > 0)
          rid = *GetSidSubAuthority(tml->Label.Sid, static_cast<DWORD>(*count - 1));
      }
    }
  }
  CloseHandle(tok);
  return rid;
}

// Builds a Medium-IL restricted primary token from our own elevated token so
// plugins launched by an elevated winome.exe NEVER inherit High IL privileges
// while still allowing CreateProcessAsUserW(..., bInheritHandles=TRUE, ...)
// for stdio pipes. Returns nullptr when current process is already <= Medium IL.
HANDLE create_medium_il_plugin_token() {
  if (query_current_process_il() <= SECURITY_MANDATORY_MEDIUM_RID)
    return nullptr;

  HANDLE self_tok = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(),
                        TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY |
                            TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
                        &self_tok) ||
      self_tok == nullptr) {
    return nullptr;
  }

  HANDLE restricted = nullptr;
  const BOOL ok_res = CreateRestrictedToken(
      self_tok, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0, nullptr,
      &restricted);
  CloseHandle(self_tok);
  if (!ok_res || restricted == nullptr)
    return nullptr;

  PSID med_sid = nullptr;
  if (ConvertStringSidToSidW(L"S-1-16-8192", &med_sid) && med_sid != nullptr) {
    TOKEN_MANDATORY_LABEL tml{};
    tml.Label.Attributes = SE_GROUP_INTEGRITY;
    tml.Label.Sid = med_sid;
    if (!SetTokenInformation(restricted, TokenIntegrityLevel, &tml,
                             sizeof(tml) + GetLengthSid(med_sid))) {
      CloseHandle(restricted);
      restricted = nullptr;
    }
    LocalFree(med_sid);
  } else {
    CloseHandle(restricted);
    restricted = nullptr;
  }
  return restricted;
}

struct ParsedPluginMsg {
  std::string type;
  std::string slot;
  std::string item_id;
  std::string req_id;
  std::string op;
  std::string command;
  std::string css;
  std::string topic;
  std::string module_id;
  std::string icon;
  std::string text;
  std::string label;
  std::string tooltip;
  std::string title;
  std::string subtitle;
  std::string body;
  std::string message;
  std::string level;
  std::string app_name;
  std::string keywords;
  std::string app_filter;
  std::map<std::string, std::string> args;
  int priority = 0;
  bool active = false;
  bool has_active = false;
};

bool parse_json_flat_args_map(const std::string& s,
                              size_t* pos,
                              std::map<std::string, std::string>* out) {
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '{')
    return false;
  ++(*pos);
  out->clear();
  while (*pos < s.size()) {
    skip_ws(s, pos);
    if (*pos >= s.size())
      return false;
    if (s[*pos] == '}') {
      ++(*pos);
      return true;
    }
    if (s[*pos] == ',') {
      ++(*pos);
      continue;
    }
    std::string k;
    if (!parse_json_str(s, pos, &k))
      return false;
    skip_ws(s, pos);
    if (*pos >= s.size() || s[*pos] != ':')
      return false;
    ++(*pos);
    skip_ws(s, pos);
    std::string v;
    if (*pos < s.size() && s[*pos] == '"') {
      if (!parse_json_str(s, pos, &v)) return false;
    } else if (s.compare(*pos, 4, "true") == 0) {
      *pos += 4;
      v = "true";
    } else if (s.compare(*pos, 5, "false") == 0) {
      *pos += 5;
      v = "false";
    } else {
      size_t start = *pos;
      while (*pos < s.size() && s[*pos] != ',' && s[*pos] != '}' &&
             !std::isspace(static_cast<unsigned char>(s[*pos]))) {
        ++(*pos);
      }
      v = s.substr(start, *pos - start);
    }
    (*out)[std::move(k)] = sanitize_utf8(v);
  }
  return false;
}

bool parse_plugin_message(const std::string& line, ParsedPluginMsg* out) {
  *out = ParsedPluginMsg{};
  size_t pos = 0;
  skip_ws(line, &pos);
  if (pos >= line.size() || line[pos] != '{')
    return false;
  ++pos;
  while (pos < line.size()) {
    skip_ws(line, &pos);
    if (pos >= line.size())
      return false;
    if (line[pos] == '}') {
      return !out->type.empty();
    }
    if (line[pos] == ',') {
      ++pos;
      continue;
    }
    std::string key;
    if (!parse_json_str(line, &pos, &key))
      return false;
    skip_ws(line, &pos);
    if (pos >= line.size() || line[pos] != ':')
      return false;
    ++pos;

    auto assign_str = [&](std::string* dst) {
      std::string v;
      if (!parse_json_str(line, &pos, &v))
        return false;
      *dst = sanitize_utf8(v);
      return true;
    };

    if (key == "type") {
      if (!assign_str(&out->type)) return false;
    } else if (key == "slot") {
      if (!assign_str(&out->slot)) return false;
    } else if (key == "item_id" || key == "id" || key == "action_id") {
      if (!assign_str(&out->item_id)) return false;
    } else if (key == "req_id") {
      if (!assign_str(&out->req_id)) return false;
    } else if (key == "op") {
      if (!assign_str(&out->op)) return false;
    } else if (key == "command") {
      if (!assign_str(&out->command)) return false;
    } else if (key == "css") {
      if (!assign_str(&out->css)) return false;
    } else if (key == "topic") {
      if (!assign_str(&out->topic)) return false;
    } else if (key == "module_id") {
      if (!assign_str(&out->module_id)) return false;
    } else if (key == "args") {
      if (!parse_json_flat_args_map(line, &pos, &out->args)) return false;
    } else if (key == "icon") {
      if (!assign_str(&out->icon)) return false;
    } else if (key == "text") {
      if (!assign_str(&out->text)) return false;
    } else if (key == "label") {
      if (!assign_str(&out->label)) return false;
    } else if (key == "tooltip") {
      if (!assign_str(&out->tooltip)) return false;
    } else if (key == "title") {
      if (!assign_str(&out->title)) return false;
    } else if (key == "subtitle") {
      if (!assign_str(&out->subtitle)) return false;
    } else if (key == "body") {
      if (!assign_str(&out->body)) return false;
    } else if (key == "message") {
      if (!assign_str(&out->message)) return false;
    } else if (key == "level") {
      if (!assign_str(&out->level)) return false;
    } else if (key == "app_name") {
      if (!assign_str(&out->app_name)) return false;
    } else if (key == "keywords") {
      if (!assign_str(&out->keywords)) return false;
    } else if (key == "app_filter") {
      if (!assign_str(&out->app_filter)) return false;
    } else if (key == "priority") {
      int pr = 0;
      if (!parse_json_int(line, &pos, &pr)) return false;
      out->priority = pr;
    } else if (key == "active") {
      bool b = false;
      if (!parse_json_bool(line, &pos, &b)) return false;
      out->active = b;
      out->has_active = true;
    } else {
      if (!skip_val(line, &pos)) return false;
    }
  }
  return false;
}

struct PluginRun : std::enable_shared_from_this<PluginRun> {
  std::string plugin_id;
  uint64_t generation = 0;

  std::mutex job_mutex;
  HANDLE hJob = nullptr;
  HANDLE hProcess = nullptr;
  HANDLE hProcessExitedEvent = nullptr;
  DWORD pid = 0;

  std::mutex stdin_mutex;
  HANDLE stdin_w = nullptr;
  HANDLE stdout_r = nullptr;
  HANDLE stderr_r = nullptr;

  std::atomic<bool> stop_requested{false};
  std::condition_variable stdin_cv;
  std::deque<std::string> stdin_queue;
  bool stdin_closed = false;
  std::thread stdin_thread;
  std::mutex wait_state_mutex;
  std::thread stdout_thread;
  std::thread stderr_thread;
  std::thread wait_thread;

  static constexpr size_t kMaxStdinQueue = 128;

  ~PluginRun() {
    if (hProcessExitedEvent != nullptr) {
      CloseHandle(hProcessExitedEvent);
      hProcessExitedEvent = nullptr;
    }
  }

  // Non-blocking enqueue so a hung plugin filling its 4 KB pipe buffer can
  // never freeze the GTK main thread or deadlock stdout_thread.
  bool write_line(const std::string& line) {
    std::string buf = line;
    if (buf.empty() || buf.back() != '\n')
      buf.push_back('\n');
    {
      std::lock_guard<std::mutex> lock(stdin_mutex);
      if (stdin_closed || stdin_w == nullptr || stdin_queue.size() >= kMaxStdinQueue)
        return false;
      stdin_queue.push_back(std::move(buf));
    }
    stdin_cv.notify_one();
    return true;
  }

  void close_stdin_locked() {
    stdin_closed = true;
    stdin_cv.notify_all();
  }

  void stdin_writer_loop() {
    for (;;) {
      std::string msg;
      HANDLE pipe = nullptr;
      {
        std::unique_lock<std::mutex> lock(stdin_mutex);
        stdin_cv.wait(lock, [this] {
          return stdin_closed || !stdin_queue.empty();
        });
        if (!stdin_queue.empty()) {
          msg = std::move(stdin_queue.front());
          stdin_queue.pop_front();
          pipe = stdin_w;
        } else if (stdin_closed) {
          if (stdin_w != nullptr) {
            CloseHandle(stdin_w);
            stdin_w = nullptr;
          }
          break;
        }
      }
      if (pipe == nullptr)
        break;
      const char* ptr = msg.data();
      size_t rem = msg.size();
      bool ok = true;
      while (rem > 0) {
        DWORD written = 0;
        if (!WriteFile(pipe, ptr, static_cast<DWORD>(rem), &written, nullptr) ||
            written == 0) {
          ok = false;
          break;
        }
        ptr += written;
        rem -= written;
      }
      if (!ok) {
        std::lock_guard<std::mutex> lock(stdin_mutex);
        stdin_closed = true;
        stdin_queue.clear();
        if (stdin_w != nullptr) {
          CloseHandle(stdin_w);
          stdin_w = nullptr;
        }
        break;
      }
    }
  }
};

struct PluginRecord {
  PluginManifest manifest;
  PluginState state = PluginState::Stopped;
  PluginCrashTracker crash_tracker;
  PluginRateLimiter rate_limiter;
  std::shared_ptr<PluginRun> current_run;
  uint64_t generation = 0;
  DWORD pid = 0;
  bool deelevated = false;
  int crash_count = 0;
  int64_t last_msg_ms = 0;
  std::string last_error;
  std::vector<std::string> owned_topbar_keys;
  std::vector<std::string> owned_quicktoggle_keys;
  std::vector<PluginUiSlotSpec> owned_ui_slots;
  std::vector<PluginSearchItemSpec> owned_search_items;
  std::string dynamic_search_query;
  std::vector<PluginSearchItemSpec> dynamic_search_items;
  std::vector<PluginContextActionSpec> owned_context_actions;
  std::deque<std::string> recent_logs;
};

constexpr size_t kMaxRecentPluginLogs = 40;

void append_recent_plugin_log_locked(PluginRecord* rec, const std::string& msg) {
  if (rec == nullptr || msg.empty())
    return;
  if (rec->recent_logs.size() >= kMaxRecentPluginLogs)
    rec->recent_logs.pop_front();
  rec->recent_logs.push_back(msg);
}

bool plugin_allows_slot_locked(const PluginManifest& m, const std::string& slot) {
  if (plugin_has_capability(m, "ui.slots"))
    return true;
  const std::string req = required_capability_for_slot(slot);
  return plugin_has_capability(m, req.c_str());
}

std::mutex g_mu;
std::vector<PluginRecord> g_plugins;
std::string g_current_wallpaper_path_utf8;
std::string g_current_overview_state = "hidden";
std::string g_current_search_query;
std::string g_current_popover_name = "none";
int g_current_desktop_count = 1;
int g_current_desktop_active = 0;
std::string g_last_emitted_wp_event_path;
int64_t g_last_emitted_wp_event_ms = 0;
struct PendingWallpaperEvent {
  bool valid = false;
  std::string monitor_id;
  std::string path_utf8;
  uint32_t color_rgb = 0;
};
PendingWallpaperEvent g_pending_wp_event;
guint g_wp_debounce_timer = 0;
PluginHostCallbacks g_cbs {};
std::atomic<uint64_t> g_epoch{1};
std::atomic<DWORD> g_host_main_tid{0};
bool g_initialized = false;
bool g_shutting_down = false;
std::mutex g_worker_mu;
std::condition_variable g_worker_cv;
int g_active_workers = 0;

struct ActiveWorkerGuard {
  ~ActiveWorkerGuard() {
    std::lock_guard<std::mutex> lock(g_worker_mu);
    if (g_active_workers > 0)
      --g_active_workers;
    g_worker_cv.notify_all();
  }
};

bool is_enabled_in_config(const std::string& id) {
  const auto& en = get_config().enabled_plugins;
  return std::find(en.begin(), en.end(), id) != en.end();
}

bool is_dev_allowed_in_config(const std::string& id) {
  const auto& allowed = get_config().dev_allowed_plugins;
  return std::find(allowed.begin(), allowed.end(), id) != allowed.end();
}

template <typename Fn>
void run_on_host_main_sync(Fn&& fn, int timeout_ms = 2500) {
  const DWORD main_tid = g_host_main_tid.load(std::memory_order_acquire);
  if (main_tid == 0 || GetCurrentThreadId() == main_tid ||
      g_main_context_is_owner(g_main_context_default())) {
    fn();
    return;
  }
  struct SyncBox {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    Fn func;
    explicit SyncBox(Fn&& f) : func(std::forward<Fn>(f)) {}
  };
  auto box = std::make_shared<SyncBox>(std::forward<Fn>(fn));
  auto* holder = new std::shared_ptr<SyncBox>(box);
  g_main_context_invoke_full(
      g_main_context_default(), G_PRIORITY_HIGH_IDLE,
      +[](gpointer ud) -> gboolean {
        auto* ptr = static_cast<std::shared_ptr<SyncBox>*>(ud);
        auto b = *ptr;
        delete ptr;
        if (b) {
          b->func();
          std::lock_guard<std::mutex> lk(b->mu);
          b->done = true;
          b->cv.notify_all();
        }
        return G_SOURCE_REMOVE;
      },
      holder, nullptr);
  std::unique_lock<std::mutex> lk(box->mu);
  box->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                   [&] { return box->done; });
}

void set_dev_allowed_in_config(const std::string& id, bool allow) {
  // Never call update_config() on the IPC thread or while holding g_mu:
  // ConfigListeners directly mutate GTK4/Pango widgets and must execute on
  // the GTK main thread.
  run_on_host_main_sync([id, allow]() {
    WinomeConfig cfg = get_config();
    auto it = std::find(cfg.dev_allowed_plugins.begin(),
                        cfg.dev_allowed_plugins.end(), id);
    if (allow) {
      if (it == cfg.dev_allowed_plugins.end()) {
        cfg.dev_allowed_plugins.push_back(id);
        update_config(cfg);
      }
    } else {
      if (it != cfg.dev_allowed_plugins.end()) {
        cfg.dev_allowed_plugins.erase(it);
        update_config(cfg);
      }
    }
  });
}

void set_enabled_in_config(const std::string& id, bool enabled) {
  // Marshal update_config() to the GTK main thread (and never hold g_mu).
  run_on_host_main_sync([id, enabled]() {
    WinomeConfig cfg = get_config();
    bool changed = false;
    auto it = std::find(cfg.enabled_plugins.begin(),
                        cfg.enabled_plugins.end(), id);
    if (enabled) {
      if (it == cfg.enabled_plugins.end()) {
        cfg.enabled_plugins.push_back(id);
        changed = true;
      }
      auto dit = std::find(cfg.disabled_plugins.begin(),
                           cfg.disabled_plugins.end(), id);
      if (dit != cfg.disabled_plugins.end()) {
        cfg.disabled_plugins.erase(dit);
        changed = true;
      }
    } else {
      if (it != cfg.enabled_plugins.end()) {
        cfg.enabled_plugins.erase(it);
        changed = true;
      }
    }
    if (changed)
      update_config(cfg);
  });
}

std::string make_slot_key(const std::string& plugin_id,
                          const std::string& slot) {
  return slot.empty() ? plugin_id : (plugin_id + ":" + slot);
}

void track_key(std::vector<std::string>* vec, const std::string& key) {
  if (std::find(vec->begin(), vec->end(), key) == vec->end())
    vec->push_back(key);
}

void untrack_key(std::vector<std::string>* vec, const std::string& key) {
  vec->erase(std::remove(vec->begin(), vec->end(), key), vec->end());
}

// Schedule UI callbacks on the GLib main loop safely from worker threads.
void schedule_plugins_changed() {
  const uint64_t epoch = g_epoch.load();
  auto fn = g_cbs.plugins_changed;
  if (fn == nullptr)
    return;
  g_idle_add(
      +[](gpointer p) -> gboolean {
        const auto ep = reinterpret_cast<uintptr_t>(p);
        if (ep == static_cast<uintptr_t>(g_epoch.load()) &&
            !g_shutting_down && g_cbs.plugins_changed != nullptr) {
          g_cbs.plugins_changed();
        }
        return G_SOURCE_REMOVE;
      },
      reinterpret_cast<gpointer>(static_cast<uintptr_t>(epoch)));
}

void schedule_topbar_upsert(const PluginTopBarSpec& spec) {
  if (g_cbs.topbar_upsert == nullptr)
    return;
  struct Payload {
    uint64_t epoch;
    PluginTopBarSpec spec;
  };
  auto* pay = new Payload{g_epoch.load(), spec};
  g_idle_add(
      +[](gpointer p) -> gboolean {
        std::unique_ptr<Payload> d(static_cast<Payload*>(p));
        if (d->epoch == g_epoch.load() && !g_shutting_down &&
            g_cbs.topbar_upsert != nullptr) {
          g_cbs.topbar_upsert(d->spec);
        }
        return G_SOURCE_REMOVE;
      },
      pay);
}

void schedule_topbar_remove(const std::string& plugin_id,
                            const std::string& key) {
  if (g_cbs.topbar_remove == nullptr)
    return;
  struct Payload {
    uint64_t epoch;
    std::string plugin_id;
    std::string key;
  };
  auto* pay = new Payload{g_epoch.load(), plugin_id, key};
  g_idle_add(
      +[](gpointer p) -> gboolean {
        std::unique_ptr<Payload> d(static_cast<Payload*>(p));
        if (d->epoch == g_epoch.load() && !g_shutting_down &&
            g_cbs.topbar_remove != nullptr) {
          g_cbs.topbar_remove(d->plugin_id, d->key);
        }
        return G_SOURCE_REMOVE;
      },
      pay);
}

void schedule_quicktoggle_upsert(const PluginQuickToggleSpec& spec) {
  if (g_cbs.quicktoggle_upsert == nullptr)
    return;
  struct Payload {
    uint64_t epoch;
    PluginQuickToggleSpec spec;
  };
  auto* pay = new Payload{g_epoch.load(), spec};
  g_idle_add(
      +[](gpointer p) -> gboolean {
        std::unique_ptr<Payload> d(static_cast<Payload*>(p));
        if (d->epoch == g_epoch.load() && !g_shutting_down &&
            g_cbs.quicktoggle_upsert != nullptr) {
          g_cbs.quicktoggle_upsert(d->spec);
        }
        return G_SOURCE_REMOVE;
      },
      pay);
}

void schedule_quicktoggle_remove(const std::string& plugin_id,
                                 const std::string& key) {
  if (g_cbs.quicktoggle_remove == nullptr)
    return;
  struct Payload {
    uint64_t epoch;
    std::string plugin_id;
    std::string key;
  };
  auto* pay = new Payload{g_epoch.load(), plugin_id, key};
  g_idle_add(
      +[](gpointer p) -> gboolean {
        std::unique_ptr<Payload> d(static_cast<Payload*>(p));
        if (d->epoch == g_epoch.load() && !g_shutting_down &&
            g_cbs.quicktoggle_remove != nullptr) {
          g_cbs.quicktoggle_remove(d->plugin_id, d->key);
        }
        return G_SOURCE_REMOVE;
      },
      pay);
}

void schedule_notify(const std::string& title,
                     const std::string& body,
                     const std::string& app_name) {
  if (g_cbs.notify == nullptr)
    return;
  struct Payload {
    uint64_t epoch;
    std::string title;
    std::string body;
    std::string app_name;
  };
  auto* pay = new Payload{g_epoch.load(), title, body, app_name};
  g_idle_add(
      +[](gpointer p) -> gboolean {
        std::unique_ptr<Payload> d(static_cast<Payload*>(p));
        if (d->epoch == g_epoch.load() && !g_shutting_down &&
            g_cbs.notify != nullptr) {
          g_cbs.notify(d->title, d->body, d->app_name);
        }
        return G_SOURCE_REMOVE;
      },
      pay);
}

void schedule_ui_slots_changed() {
  const uint64_t epoch = g_epoch.load();
  if (g_cbs.ui_slots_changed == nullptr)
    return;
  g_idle_add(
      +[](gpointer p) -> gboolean {
        const auto ep = reinterpret_cast<uintptr_t>(p);
        if (ep == static_cast<uintptr_t>(g_epoch.load()) &&
            !g_shutting_down && g_cbs.ui_slots_changed != nullptr) {
          g_cbs.ui_slots_changed();
        }
        return G_SOURCE_REMOVE;
      },
      reinterpret_cast<gpointer>(static_cast<uintptr_t>(epoch)));
}

void schedule_dialog_show(const PluginDialogSpec& spec) {
  if (g_cbs.dialog_show == nullptr)
    return;
  struct Payload {
    uint64_t epoch;
    PluginDialogSpec spec;
  };
  auto* pay = new Payload{g_epoch.load(), spec};
  g_idle_add(
      +[](gpointer p) -> gboolean {
        std::unique_ptr<Payload> d(static_cast<Payload*>(p));
        if (d->epoch == g_epoch.load() && !g_shutting_down &&
            g_cbs.dialog_show != nullptr) {
          g_cbs.dialog_show(d->spec);
        }
        return G_SOURCE_REMOVE;
      },
      pay);
}

void emit_clear_slots_async(const std::string& plugin_id,
                            const std::vector<std::string>& tb_keys,
                            const std::vector<std::string>& qs_keys) {
  for (const auto& k : tb_keys)
    schedule_topbar_remove(plugin_id, k);
  for (const auto& k : qs_keys)
    schedule_quicktoggle_remove(plugin_id, k);
  schedule_ui_slots_changed();
}

void send_hello_to_run(const std::shared_ptr<PluginRun>& run,
                       const PluginManifest& m) {
  const std::wstring ddir = plugin_data_directory(m.id);
  if (!ddir.empty())
    CreateDirectoryW(ddir.c_str(), nullptr);
  const bool dev_ok = get_config().developer_mode && !is_safe_mode() &&
                      plugin_declares_dev_capability(m) &&
                      is_dev_allowed_in_config(m.id);
  std::string msg = "{\"type\":\"hello\",\"protocol\":2,\"plugin_id\":";
  append_json_escaped(m.id, &msg);
  msg += ",\"developer_mode\":";
  msg += (get_config().developer_mode ? "true" : "false");
  msg += ",\"dev_allowed\":";
  msg += (dev_ok ? "true" : "false");
  msg += ",\"data_dir\":";
  append_json_escaped(utf8_from_wide(ddir), &msg);
  msg += ",\"capabilities\":[";
  for (size_t i = 0; i < m.capabilities.size(); ++i) {
    if (i > 0) msg.push_back(',');
    append_json_escaped(m.capabilities[i], &msg);
  }
  msg += "]}";
  run->write_line(msg);
}

void send_error_to_run(const std::shared_ptr<PluginRun>& run,
                       const std::string& code,
                       const std::string& op) {
  std::string msg = "{\"type\":\"error\",\"code\":";
  append_json_escaped(code, &msg);
  msg += ",\"op\":";
  append_json_escaped(op, &msg);
  msg.push_back('}');
  run->write_line(msg);
}

void handle_plugin_line(const std::shared_ptr<PluginRun>& run,
                        const std::string& line) {
  if (line.empty())
    return;
  if (line.size() > kMaxPluginLineBytes) {
    debug_append_log(("plugin:" + run->plugin_id).c_str(),
                     "dropped oversized message (>64KB)");
    send_error_to_run(run, "payload_too_large", "line");
    return;
  }

  ParsedPluginMsg msg;
  if (!parse_plugin_message(line, &msg)) {
    debug_append_log(("plugin:" + run->plugin_id).c_str(),
                     "invalid json line: " + sanitize_utf8(line.substr(0, 120)));
    return;
  }

  const int64_t now = monotonic_ms();
  const std::string log_tag = "plugin:" + run->plugin_id;

  bool rate_limited = false;
  bool cap_denied = false;
  bool state_changed = false;
  std::string denied_op;

  PluginTopBarSpec tb_upsert {};
  bool do_tb_upsert = false;
  std::string tb_remove_key;
  bool do_tb_remove = false;

  PluginQuickToggleSpec qs_upsert {};
  bool do_qs_upsert = false;
  std::string qs_remove_key;
  bool do_qs_remove = false;

  std::string notify_title;
  std::string notify_body;
  std::string notify_app;
  bool do_notify = false;
  bool ui_slots_dirty = false;
  PluginDialogSpec dialog_spec {};
  bool do_dialog = false;

  // Deferred DEV broker / readonly query operations (executed outside g_mu).
  bool do_ready_dev_modules = false;
  bool ready_dev_authorized = false;
  bool do_dev_invoke = false;
  DevOpRequest dev_invoke_req {};
  std::string dev_req_id;
  DevShellOpCallback dev_shell_cb_copy;
  bool do_dev_style_upsert = false;
  bool do_dev_style_remove = false;
  std::string dev_style_layer;
  std::string dev_style_css;
  bool do_dev_mod_save = false;
  DevModuleSpec dev_mod_spec {};
  bool do_dev_mod_run = false;
  bool do_dev_mod_stop = false;
  bool do_dev_mod_delete = false;
  std::string dev_mod_id;
  bool do_query_context = false;
  std::string query_req_id;
  std::string query_data_dir;
  bool query_dev_allowed = false;

  {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_shutting_down)
      return;
    PluginRecord* rec = nullptr;
    for (auto& p : g_plugins) {
      if (p.manifest.id == run->plugin_id) {
        rec = &p;
        break;
      }
    }
    if (rec == nullptr || rec->generation != run->generation)
      return;

    if (!rec->rate_limiter.allow(now)) {
      rate_limited = true;
    } else {
      rec->last_msg_ms = now;
      if (msg.type == "ready") {
        if (rec->state == PluginState::Starting) {
          rec->state = PluginState::Running;
          rec->last_error.clear();
          state_changed = true;
        }
        do_ready_dev_modules = true;
        ready_dev_authorized = get_config().developer_mode && !is_safe_mode() &&
                               plugin_declares_dev_capability(rec->manifest) &&
                               is_dev_allowed_in_config(rec->manifest.id);
      } else if (msg.type == "pong") {
        // Last message timestamp updated above.
      } else if (msg.type == "log") {
        const std::string txt = msg.message.empty() ? msg.text : msg.message;
        const std::string formatted =
            (msg.level.empty() ? "" : "[" + msg.level + "] ") + txt;
        append_recent_plugin_log_locked(rec, formatted);
        debug_append_log(log_tag.c_str(), formatted);
      } else if (msg.type == "ui.slot.upsert") {
        PluginUiSlotSpec slot_spec;
        std::string parse_err;
        if (!parse_plugin_ui_slot_json(line, &slot_spec, &parse_err) ||
            !is_valid_plugin_slot(slot_spec.slot)) {
          rec->last_error = "invalid ui.slot.upsert: " +
                            (parse_err.empty() ? slot_spec.slot : parse_err);
          append_recent_plugin_log_locked(rec, rec->last_error);
        } else if (!plugin_allows_slot_locked(rec->manifest, slot_spec.slot)) {
          cap_denied = true;
          denied_op = msg.type + ":" + slot_spec.slot;
          rec->last_error = "capability denied: " +
                            required_capability_for_slot(slot_spec.slot);
        } else {
          if (rec->state == PluginState::Starting) {
            rec->state = PluginState::Running;
            state_changed = true;
          }
          slot_spec.plugin_id = rec->manifest.id;
          slot_spec.key = make_plugin_ui_slot_key(
              rec->manifest.id, slot_spec.slot, slot_spec.item_id);
          bool replaced = false;
          for (auto& existing : rec->owned_ui_slots) {
            if (existing.key == slot_spec.key) {
              existing = std::move(slot_spec);
              replaced = true;
              break;
            }
          }
          if (!replaced)
            rec->owned_ui_slots.push_back(std::move(slot_spec));
          ui_slots_dirty = true;
        }
      } else if (msg.type == "ui.slot.remove") {
        if (msg.slot.empty() || !is_valid_plugin_slot(msg.slot)) {
          rec->last_error = "invalid ui.slot.remove slot";
        } else if (!plugin_allows_slot_locked(rec->manifest, msg.slot)) {
          cap_denied = true;
          denied_op = msg.type + ":" + msg.slot;
        } else {
          const size_t before = rec->owned_ui_slots.size();
          if (msg.item_id.empty()) {
            rec->owned_ui_slots.erase(
                std::remove_if(rec->owned_ui_slots.begin(),
                               rec->owned_ui_slots.end(),
                               [&](const PluginUiSlotSpec& s) {
                                 return s.slot == msg.slot;
                               }),
                rec->owned_ui_slots.end());
          } else {
            const std::string key = make_plugin_ui_slot_key(
                rec->manifest.id, msg.slot, msg.item_id);
            rec->owned_ui_slots.erase(
                std::remove_if(rec->owned_ui_slots.begin(),
                               rec->owned_ui_slots.end(),
                               [&](const PluginUiSlotSpec& s) {
                                 return s.key == key;
                               }),
                rec->owned_ui_slots.end());
          }
          if (rec->owned_ui_slots.size() != before)
            ui_slots_dirty = true;
        }
      } else if (msg.type == "ui.dialog.show") {
        if (!plugin_has_capability(rec->manifest, "ui.slots") &&
            !plugin_has_capability(rec->manifest, "ui.dialog")) {
          cap_denied = true;
          denied_op = msg.type;
          rec->last_error = "capability denied: ui.dialog";
        } else if (parse_plugin_dialog_json(line, &dialog_spec)) {
          dialog_spec.plugin_id = rec->manifest.id;
          do_dialog = true;
        }
      } else if (msg.type == "search.upsert") {
        if (!plugin_allows_slot_locked(rec->manifest, "overview.search")) {
          cap_denied = true;
          denied_op = msg.type;
          rec->last_error = "capability denied: search";
        } else if (!msg.item_id.empty() && !msg.title.empty()) {
          if (rec->state == PluginState::Starting) {
            rec->state = PluginState::Running;
            state_changed = true;
          }
          PluginSearchItemSpec item;
          item.plugin_id = rec->manifest.id;
          item.item_id = msg.item_id;
          item.title = msg.title;
          item.subtitle = msg.subtitle;
          item.icon = msg.icon.empty() ? "application-x-addon-symbolic" : msg.icon;
          item.keywords = msg.keywords;
          item.priority = msg.priority;
          bool replaced = false;
          for (auto& ex : rec->owned_search_items) {
            if (ex.item_id == item.item_id) {
              ex = std::move(item);
              replaced = true;
              break;
            }
          }
          if (!replaced && rec->owned_search_items.size() < 64)
            rec->owned_search_items.push_back(std::move(item));
          ui_slots_dirty = true;
        }
      } else if (msg.type == "search.remove") {
        if (!plugin_allows_slot_locked(rec->manifest, "overview.search")) {
          cap_denied = true;
          denied_op = msg.type;
        } else {
          rec->owned_search_items.erase(
              std::remove_if(rec->owned_search_items.begin(),
                             rec->owned_search_items.end(),
                             [&](const PluginSearchItemSpec& it) {
                               return it.item_id == msg.item_id;
                             }),
              rec->owned_search_items.end());
          ui_slots_dirty = true;
        }
      } else if (msg.type == "search.clear") {
        if (!plugin_allows_slot_locked(rec->manifest, "overview.search")) {
          cap_denied = true;
          denied_op = msg.type;
        } else {
          rec->owned_search_items.clear();
          rec->dynamic_search_query.clear();
          rec->dynamic_search_items.clear();
          ui_slots_dirty = true;
        }
      } else if (msg.type == "search.results") {
        if (!plugin_allows_slot_locked(rec->manifest, "overview.search") &&
            !plugin_has_capability(rec->manifest, "search.query")) {
          cap_denied = true;
          denied_op = msg.type;
          rec->last_error = "capability denied: search.query";
        } else {
          std::string res_query;
          std::vector<PluginSearchItemSpec> res_items;
          if (parse_plugin_search_results_json(line, &res_query, &res_items)) {
            if (rec->state == PluginState::Starting) {
              rec->state = PluginState::Running;
              state_changed = true;
            }
            for (auto& it : res_items)
              it.plugin_id = rec->manifest.id;
            rec->dynamic_search_query = std::move(res_query);
            rec->dynamic_search_items = std::move(res_items);
            ui_slots_dirty = true;
          }
        }
      } else if (msg.type == "context_menu.upsert") {
        const std::string slot = msg.slot.empty() ? "dash.context_menu" : msg.slot;
        const bool allowed_ctx_slot =
            (slot == "dash.context_menu" || slot == "app_grid.context_menu" ||
             slot == "winx.menu" || slot == "overview.window_menu" ||
             slot == "background_apps.actions" || slot == "run.providers");
        if (!allowed_ctx_slot) {
          rec->last_error = "invalid context_menu slot: " + slot;
        } else if (!plugin_allows_slot_locked(rec->manifest, slot)) {
          cap_denied = true;
          denied_op = msg.type + ":" + slot;
          rec->last_error = "capability denied: context_menu";
        } else if (!msg.item_id.empty() && !msg.title.empty()) {
          if (rec->state == PluginState::Starting) {
            rec->state = PluginState::Running;
            state_changed = true;
          }
          PluginContextActionSpec act;
          act.plugin_id = rec->manifest.id;
          act.slot = slot;
          act.action_id = msg.item_id;
          act.title = msg.title;
          act.icon = msg.icon;
          act.app_filter = msg.app_filter;
          bool replaced = false;
          for (auto& ex : rec->owned_context_actions) {
            if (ex.slot == act.slot && ex.action_id == act.action_id) {
              ex = std::move(act);
              replaced = true;
              break;
            }
          }
          if (!replaced && rec->owned_context_actions.size() < 32)
            rec->owned_context_actions.push_back(std::move(act));
          ui_slots_dirty = true;
        }
      } else if (msg.type == "context_menu.remove") {
        const std::string slot = msg.slot.empty() ? "dash.context_menu" : msg.slot;
        if (!plugin_allows_slot_locked(rec->manifest, slot)) {
          cap_denied = true;
          denied_op = msg.type + ":" + slot;
        } else {
          rec->owned_context_actions.erase(
              std::remove_if(rec->owned_context_actions.begin(),
                             rec->owned_context_actions.end(),
                             [&](const PluginContextActionSpec& a) {
                               return a.slot == slot &&
                                      (msg.item_id.empty() ||
                                       a.action_id == msg.item_id);
                             }),
              rec->owned_context_actions.end());
          ui_slots_dirty = true;
        }
      } else if (msg.type == "topbar.upsert") {
        if (!plugin_has_capability(rec->manifest, "topbar")) {
          cap_denied = true;
          denied_op = msg.type;
          rec->last_error = "capability denied: topbar";
        } else {
          if (rec->state == PluginState::Starting) {
            rec->state = PluginState::Running;
            state_changed = true;
          }
          tb_upsert.plugin_id = rec->manifest.id;
          tb_upsert.slot = msg.slot;
          tb_upsert.key = make_slot_key(rec->manifest.id, msg.slot);
          tb_upsert.icon = msg.icon;
          tb_upsert.text = msg.text.empty() ? msg.label : msg.text;
          tb_upsert.tooltip = msg.tooltip;
          track_key(&rec->owned_topbar_keys, tb_upsert.key);
          do_tb_upsert = true;
        }
      } else if (msg.type == "topbar.remove") {
        if (!plugin_has_capability(rec->manifest, "topbar")) {
          cap_denied = true;
          denied_op = msg.type;
        } else {
          tb_remove_key = make_slot_key(rec->manifest.id, msg.slot);
          untrack_key(&rec->owned_topbar_keys, tb_remove_key);
          do_tb_remove = true;
        }
      } else if (msg.type == "quicksettings.upsert") {
        if (!plugin_has_capability(rec->manifest, "quicksettings")) {
          cap_denied = true;
          denied_op = msg.type;
          rec->last_error = "capability denied: quicksettings";
        } else {
          if (rec->state == PluginState::Starting) {
            rec->state = PluginState::Running;
            state_changed = true;
          }
          qs_upsert.plugin_id = rec->manifest.id;
          qs_upsert.slot = msg.slot;
          qs_upsert.key = make_slot_key(rec->manifest.id, msg.slot);
          qs_upsert.icon = msg.icon.empty() ? "application-x-addon-symbolic" : msg.icon;
          qs_upsert.title = msg.title.empty() ? rec->manifest.name : msg.title;
          qs_upsert.subtitle = msg.subtitle;
          qs_upsert.active = msg.has_active ? msg.active : false;
          track_key(&rec->owned_quicktoggle_keys, qs_upsert.key);
          do_qs_upsert = true;
        }
      } else if (msg.type == "quicksettings.remove") {
        if (!plugin_has_capability(rec->manifest, "quicksettings")) {
          cap_denied = true;
          denied_op = msg.type;
        } else {
          qs_remove_key = make_slot_key(rec->manifest.id, msg.slot);
          untrack_key(&rec->owned_quicktoggle_keys, qs_remove_key);
          do_qs_remove = true;
        }
      } else if (msg.type == "query") {
        if (msg.topic == "shell.context" || msg.topic == "shell.state.get" ||
            msg.topic.empty()) {
          do_query_context = true;
          query_req_id = msg.req_id;
          query_data_dir = utf8_from_wide(plugin_data_directory(rec->manifest.id));
          query_dev_allowed =
              is_dev_allowed_in_config(rec->manifest.id) &&
              plugin_declares_dev_capability(rec->manifest);
        } else {
          rec->last_error = "unknown query topic: " + msg.topic;
        }
      } else if (msg.type == "dev.invoke") {
        DevOpRequest req_parsed;
        std::string parse_err;
        bool parsed_ok = false;
        if (!msg.command.empty()) {
          parsed_ok = dev_parse_op_shorthand(msg.command, &req_parsed, &parse_err);
        } else if (!msg.op.empty()) {
          req_parsed.op = msg.op;
          req_parsed.args = msg.args;
          parsed_ok = true;
        }
        if (!parsed_ok || req_parsed.op.empty()) {
          rec->last_error = "invalid dev.invoke payload: " + parse_err;
          append_recent_plugin_log_locked(rec, rec->last_error);
        } else if (!get_config().developer_mode || is_safe_mode() ||
                   !is_dev_allowed_in_config(rec->manifest.id) ||
                   !plugin_manifest_allows_dev_op(rec->manifest, req_parsed.op)) {
          cap_denied = true;
          denied_op = "dev.invoke:" + req_parsed.op;
          rec->last_error = "dev access denied (requires developer_mode + plugin DEV grant + matching capability)";
          append_recent_plugin_log_locked(rec, rec->last_error);
        } else {
          // Namespace plugin-issued gtk.css calls so they never clobber user-debug or other plugins.
          if (req_parsed.op == "gtk.css") {
            const std::string pfx = "plugin:" + rec->manifest.id + ":";
            auto it = req_parsed.args.find("layer");
            if (it == req_parsed.args.end() || it->second.empty())
              req_parsed.args["layer"] = pfx + "default";
            else if (it->second.rfind(pfx, 0) != 0)
              it->second = pfx + it->second;
          }
          do_dev_invoke = true;
          dev_invoke_req = std::move(req_parsed);
          dev_req_id = msg.req_id;
          dev_shell_cb_copy = g_cbs.dev_shell_op;
          append_recent_plugin_log_locked(rec, "[dev.invoke] " + dev_invoke_req.op);
        }
      } else if (msg.type == "dev.style.upsert") {
        if (!get_config().developer_mode || is_safe_mode() ||
            !is_dev_allowed_in_config(rec->manifest.id) ||
            !plugin_manifest_allows_dev_op(rec->manifest, "gtk.css")) {
          cap_denied = true;
          denied_op = msg.type;
          rec->last_error = "dev.style denied (requires developer_mode + plugin DEV grant)";
        } else {
          const std::string lid = msg.item_id.empty() ? "default" : msg.item_id;
          dev_style_layer = "plugin:" + rec->manifest.id + ":" + lid;
          dev_style_css = msg.css;
          do_dev_style_upsert = true;
          dev_req_id = msg.req_id;
        }
      } else if (msg.type == "dev.style.remove") {
        if (!get_config().developer_mode || is_safe_mode() ||
            !is_dev_allowed_in_config(rec->manifest.id) ||
            !plugin_manifest_allows_dev_op(rec->manifest, "gtk.css")) {
          cap_denied = true;
          denied_op = msg.type;
        } else {
          const std::string lid = msg.item_id.empty() ? "default" : msg.item_id;
          dev_style_layer = "plugin:" + rec->manifest.id + ":" + lid;
          do_dev_style_remove = true;
          dev_req_id = msg.req_id;
        }
      } else if (msg.type == "dev.module.save") {
        if (!get_config().developer_mode || is_safe_mode() ||
            !is_dev_allowed_in_config(rec->manifest.id) ||
            !plugin_declares_dev_capability(rec->manifest)) {
          cap_denied = true;
          denied_op = msg.type;
          rec->last_error = "dev.module.save denied (requires developer_mode + plugin DEV grant)";
        } else {
          std::string perr;
          if (!parse_dev_module_json(line, &dev_mod_spec, &perr)) {
            rec->last_error = "invalid dev.module.save: " + perr;
            append_recent_plugin_log_locked(rec, rec->last_error);
          } else {
            do_dev_mod_save = true;
            dev_req_id = msg.req_id;
          }
        }
      } else if (msg.type == "dev.module.run") {
        if (!get_config().developer_mode || is_safe_mode() ||
            !is_dev_allowed_in_config(rec->manifest.id) ||
            !plugin_declares_dev_capability(rec->manifest)) {
          cap_denied = true;
          denied_op = msg.type;
        } else {
          dev_mod_id = !msg.module_id.empty() ? msg.module_id : msg.item_id;
          do_dev_mod_run = !dev_mod_id.empty();
          dev_req_id = msg.req_id;
        }
      } else if (msg.type == "dev.module.stop") {
        if (!get_config().developer_mode || is_safe_mode() ||
            !is_dev_allowed_in_config(rec->manifest.id) ||
            !plugin_declares_dev_capability(rec->manifest)) {
          cap_denied = true;
          denied_op = msg.type;
        } else {
          dev_mod_id = !msg.module_id.empty() ? msg.module_id : msg.item_id;
          do_dev_mod_stop = !dev_mod_id.empty();
          dev_req_id = msg.req_id;
        }
      } else if (msg.type == "dev.module.delete") {
        if (!get_config().developer_mode || is_safe_mode() ||
            !is_dev_allowed_in_config(rec->manifest.id) ||
            !plugin_declares_dev_capability(rec->manifest)) {
          cap_denied = true;
          denied_op = msg.type;
        } else {
          dev_mod_id = !msg.module_id.empty() ? msg.module_id : msg.item_id;
          do_dev_mod_delete = !dev_mod_id.empty();
          dev_req_id = msg.req_id;
        }
      } else if (msg.type == "notify") {
        if (!plugin_has_capability(rec->manifest, "notify")) {
          cap_denied = true;
          denied_op = msg.type;
          rec->last_error = "capability denied: notify";
        } else {
          notify_title = msg.title.empty() ? rec->manifest.name : msg.title;
          notify_body = msg.body.empty() ? msg.text : msg.body;
          notify_app = msg.app_name.empty() ? rec->manifest.name : msg.app_name;
          do_notify = true;
        }
      } else {
        debug_append_log(log_tag.c_str(), "unknown msg type: " + msg.type);
      }
    }
  }

  if (rate_limited) {
    const std::string w = "[host] rate limit exceeded (>30 msg/s), message dropped";
    debug_append_log(log_tag.c_str(), w);
    plugin_host_append_recent_log(run->plugin_id, w);
    send_error_to_run(run, "rate_limited", msg.type);
    return;
  }
  if (cap_denied) {
    const std::string w = "[host] capability denied for op: " + denied_op;
    debug_append_log(log_tag.c_str(), w);
    plugin_host_append_recent_log(run->plugin_id, w);
    send_error_to_run(run, "capability_denied", denied_op);
  }
  if (do_tb_upsert) schedule_topbar_upsert(tb_upsert);
  if (do_tb_remove) schedule_topbar_remove(run->plugin_id, tb_remove_key);
  if (do_qs_upsert) schedule_quicktoggle_upsert(qs_upsert);
  if (do_qs_remove) schedule_quicktoggle_remove(run->plugin_id, qs_remove_key);
  if (do_notify) schedule_notify(notify_title, notify_body, notify_app);
  if (do_dialog) schedule_dialog_show(dialog_spec);
  if (ui_slots_dirty) schedule_ui_slots_changed();
  if (state_changed) schedule_plugins_changed();
  if (do_ready_dev_modules)
    dev_modules_on_plugin_started(run->plugin_id, ready_dev_authorized);

  if (do_query_context) {
    const auto cfg = get_config();
    std::string wp_path_copy;
    std::string ov_state_copy;
    std::string search_query_copy;
    std::string popover_copy;
    int desk_count_copy = 1;
    int desk_active_copy = 0;
    {
      std::lock_guard<std::mutex> lock(g_mu);
      wp_path_copy = g_current_wallpaper_path_utf8;
      ov_state_copy = g_current_overview_state;
      search_query_copy = g_current_search_query;
      popover_copy = g_current_popover_name;
      desk_count_copy = g_current_desktop_count;
      desk_active_copy = g_current_desktop_active;
    }
    std::string reply = "{\"type\":\"query.result\",\"req_id\":";
    append_json_escaped(query_req_id, &reply);
    reply += ",\"topic\":\"shell.context\",\"result\":{\"developer_mode\":";
    reply += (cfg.developer_mode ? "true" : "false");
    reply += ",\"safe_mode\":";
    reply += (is_safe_mode() ? "true" : "false");
    reply += ",\"theme_mode\":";
    append_json_escaped(cfg.shell_theme_mode, &reply);
    reply += ",\"language\":";
    append_json_escaped(cfg.language, &reply);
    reply += ",\"data_dir\":";
    append_json_escaped(query_data_dir, &reply);
    reply += ",\"dev_allowed\":";
    reply += (query_dev_allowed ? "true" : "false");
    reply += ",\"wallpaper_path\":";
    append_json_escaped(wp_path_copy, &reply);
    reply += ",\"overview_state\":";
    append_json_escaped(ov_state_copy, &reply);
    reply += ",\"search_query\":";
    append_json_escaped(search_query_copy, &reply);
    reply += ",\"active_popover\":";
    append_json_escaped(popover_copy, &reply);
    reply += ",\"desktop_count\":";
    reply += std::to_string(desk_count_copy);
    reply += ",\"desktop_active\":";
    reply += std::to_string(desk_active_copy);
    reply += "}}";
    run->write_line(reply);
  }
  if (do_dev_invoke) {
    debug_append_log(log_tag.c_str(), "dev.invoke op=" + dev_invoke_req.op);
    const std::string res = dev_channel_exec_op(
        dev_invoke_req, 0, false, "", dev_shell_cb_copy);
    std::string reply = "{\"type\":\"dev.result\",\"req_id\":";
    append_json_escaped(dev_req_id, &reply);
    reply += ",\"op\":";
    append_json_escaped(dev_invoke_req.op, &reply);
    reply += ",\"response\":";
    reply += res;
    reply.push_back('}');
    run->write_line(reply);
  }
  if (do_dev_style_upsert) {
    std::string serr;
    const bool ok = dev_style_upsert(dev_style_layer, dev_style_css, &serr);
    std::string reply = "{\"type\":\"dev.result\",\"req_id\":";
    append_json_escaped(dev_req_id, &reply);
    reply += ",\"op\":\"dev.style.upsert\",\"ok\":";
    reply += (ok ? "true" : "false");
    if (!ok && !serr.empty()) {
      reply += ",\"error\":";
      append_json_escaped(serr, &reply);
    }
    reply.push_back('}');
    run->write_line(reply);
  }
  if (do_dev_style_remove) {
    const bool removed = dev_style_remove(dev_style_layer);
    std::string reply = "{\"type\":\"dev.result\",\"req_id\":";
    append_json_escaped(dev_req_id, &reply);
    reply += ",\"op\":\"dev.style.remove\",\"ok\":true,\"removed\":";
    reply += (removed ? "true}" : "false}");
    run->write_line(reply);
  }
  if (do_dev_mod_save) {
    std::string merr;
    const bool ok = dev_modules_save_and_reload(dev_mod_spec, run->plugin_id, &merr);
    std::string reply = "{\"type\":\"dev.result\",\"req_id\":";
    append_json_escaped(dev_req_id, &reply);
    reply += ",\"op\":\"dev.module.save\",\"ok\":";
    reply += (ok ? "true" : "false");
    if (!ok && !merr.empty()) {
      reply += ",\"error\":";
      append_json_escaped(merr, &reply);
    }
    reply.push_back('}');
    run->write_line(reply);
  }
  if (do_dev_mod_run) {
    std::string mres;
    std::string merr;
    const bool ok = dev_modules_run(dev_mod_id, run->plugin_id, &mres, &merr);
    std::string reply = "{\"type\":\"dev.result\",\"req_id\":";
    append_json_escaped(dev_req_id, &reply);
    reply += ",\"op\":\"dev.module.run\",\"ok\":";
    reply += (ok ? "true" : "false");
    if (!mres.empty()) {
      reply += ",\"response\":";
      reply += mres;
    } else if (!merr.empty()) {
      reply += ",\"error\":";
      append_json_escaped(merr, &reply);
    }
    reply.push_back('}');
    run->write_line(reply);
  }
  if (do_dev_mod_stop) {
    std::string merr;
    const bool ok = dev_modules_stop(dev_mod_id, run->plugin_id, &merr);
    std::string reply = "{\"type\":\"dev.result\",\"req_id\":";
    append_json_escaped(dev_req_id, &reply);
    reply += ",\"op\":\"dev.module.stop\",\"ok\":";
    reply += (ok ? "true" : "false");
    if (!ok && !merr.empty()) {
      reply += ",\"error\":";
      append_json_escaped(merr, &reply);
    }
    reply.push_back('}');
    run->write_line(reply);
  }
  if (do_dev_mod_delete) {
    std::string merr;
    const bool ok = dev_modules_delete(dev_mod_id, run->plugin_id, &merr);
    std::string reply = "{\"type\":\"dev.result\",\"req_id\":";
    append_json_escaped(dev_req_id, &reply);
    reply += ",\"op\":\"dev.module.delete\",\"ok\":";
    reply += (ok ? "true" : "false");
    if (!ok && !merr.empty()) {
      reply += ",\"error\":";
      append_json_escaped(merr, &reply);
    }
    reply.push_back('}');
    run->write_line(reply);
  }
}

void read_pipe_lines(HANDLE pipe, bool is_stderr,
                     std::shared_ptr<PluginRun> run) {
  std::string buf;
  char chunk[4096];
  bool overflow = false;
  const std::string tag = "plugin:" + run->plugin_id;

  for (;;) {
    DWORD got = 0;
    if (!ReadFile(pipe, chunk, sizeof(chunk), &got, nullptr) || got == 0)
      break;
    for (DWORD i = 0; i < got; ++i) {
      char c = chunk[i];
      if (c == '\r')
        continue;
      if (c == '\n') {
        if (overflow) {
          debug_append_log(tag.c_str(), "oversized stream line truncated");
          plugin_host_append_recent_log(run->plugin_id,
                                        "[host] oversized stream line truncated");
          overflow = false;
        } else if (!buf.empty()) {
          if (is_stderr) {
            const std::string line_s = "[stderr] " + sanitize_utf8(buf);
            debug_append_log(tag.c_str(), line_s);
            plugin_host_append_recent_log(run->plugin_id, line_s);
          } else {
            handle_plugin_line(run, buf);
          }
        }
        buf.clear();
      } else if (!overflow) {
        if (buf.size() < kMaxPluginLineBytes + 16)
          buf.push_back(c);
        else
          overflow = true;
      }
    }
  }

  if (!overflow && !buf.empty()) {
    if (is_stderr) {
      const std::string line_s = "[stderr] " + sanitize_utf8(buf);
      debug_append_log(tag.c_str(), line_s);
      plugin_host_append_recent_log(run->plugin_id, line_s);
    } else {
      handle_plugin_line(run, buf);
    }
  }
}

void on_run_unexpected_exit(const std::string& plugin_id,
                            uint64_t generation,
                            DWORD exit_code);

void wait_worker(std::shared_ptr<PluginRun> run) {
  ActiveWorkerGuard worker_guard;
  WaitForSingleObject(run->hProcess, INFINITE);
  DWORD exit_code = 0;
  GetExitCodeProcess(run->hProcess, &exit_code);
  SetEvent(run->hProcessExitedEvent);

  {
    std::lock_guard<std::mutex> jlock(run->job_mutex);
    if (run->hJob != nullptr) {
      TerminateJobObject(run->hJob, 0);
      CloseHandle(run->hJob);
      run->hJob = nullptr;
    }
  }
  {
    std::lock_guard<std::mutex> slock(run->stdin_mutex);
    run->close_stdin_locked();
  }

  if (run->stdin_thread.joinable())
    run->stdin_thread.join();
  if (run->stdout_thread.joinable())
    run->stdout_thread.join();
  if (run->stderr_thread.joinable())
    run->stderr_thread.join();

  if (run->stdout_r != nullptr) {
    CloseHandle(run->stdout_r);
    run->stdout_r = nullptr;
  }
  if (run->stderr_r != nullptr) {
    CloseHandle(run->stderr_r);
    run->stderr_r = nullptr;
  }
  if (run->hProcess != nullptr) {
    CloseHandle(run->hProcess);
    run->hProcess = nullptr;
  }

  if (!run->stop_requested.load())
    on_run_unexpected_exit(run->plugin_id, run->generation, exit_code);

  // If no external stopper moved wait_thread to join it, detach before returning
  // so destroying the last shared_ptr<PluginRun> never destroys a joinable thread.
  {
    std::lock_guard<std::mutex> wlock(run->wait_state_mutex);
    if (run->wait_thread.joinable())
      run->wait_thread.detach();
  }
}

void stop_run_blocking(std::shared_ptr<PluginRun> run) {
  if (!run)
    return;
  run->stop_requested.store(true);
  run->write_line("{\"type\":\"shutdown\"}");
  {
    std::lock_guard<std::mutex> slock(run->stdin_mutex);
    run->close_stdin_locked();
  }

  if (run->hProcessExitedEvent != nullptr &&
      WaitForSingleObject(run->hProcessExitedEvent, kStopGraceMs) == WAIT_TIMEOUT) {
    std::lock_guard<std::mutex> jlock(run->job_mutex);
    if (run->hJob != nullptr) {
      TerminateJobObject(run->hJob, 0);
      CloseHandle(run->hJob);
      run->hJob = nullptr;
    }
  }
  std::thread t;
  {
    std::lock_guard<std::mutex> wlock(run->wait_state_mutex);
    t = std::move(run->wait_thread);
  }
  if (t.joinable())
    t.join();
}

bool launch_plugin_locked(PluginRecord* rec, std::string* out_err) {
  if (rec->manifest.exec.empty()) {
    if (out_err) *out_err = "empty exec path";
    return false;
  }

  SECURITY_ATTRIBUTES sa {};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE stdin_r = nullptr, stdin_w = nullptr;
  HANDLE stdout_r = nullptr, stdout_w = nullptr;
  HANDLE stderr_r = nullptr, stderr_w = nullptr;

  auto close_pipe_pair = [](HANDLE* a, HANDLE* b) {
    if (*a != nullptr) { CloseHandle(*a); *a = nullptr; }
    if (*b != nullptr) { CloseHandle(*b); *b = nullptr; }
  };

  if (!CreatePipe(&stdin_r, &stdin_w, &sa, 0) ||
      !CreatePipe(&stdout_r, &stdout_w, &sa, 0) ||
      !CreatePipe(&stderr_r, &stderr_w, &sa, 0)) {
    close_pipe_pair(&stdin_r, &stdin_w);
    close_pipe_pair(&stdout_r, &stdout_w);
    close_pipe_pair(&stderr_r, &stderr_w);
    if (out_err) *out_err = "CreatePipe failed";
    return false;
  }

  SetHandleInformation(stdin_w, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(stdout_r, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(stderr_r, HANDLE_FLAG_INHERIT, 0);

  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info {};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (rec->manifest.max_memory_mb > 0) {
      info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
      info.ProcessMemoryLimit =
          static_cast<SIZE_T>(rec->manifest.max_memory_mb) * 1024ULL * 1024ULL;
    }
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                 &info, sizeof(info))) {
      info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      info.ProcessMemoryLimit = 0;
      SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                              &info, sizeof(info));
    }
  }

  const std::wstring exe_w = resolve_exec_path(rec->manifest.dir, rec->manifest.exec);
  std::wstring cmdline = quote_win32_arg(exe_w);
  for (const auto& a : rec->manifest.args) {
    cmdline.push_back(L' ');
    cmdline += quote_win32_arg(wide_from_utf8(a));
  }
  std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
  cmd_buf.push_back(L'\0');

  STARTUPINFOW si {};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = stdin_r;
  si.hStdOutput = stdout_w;
  si.hStdError = stderr_w;

  PROCESS_INFORMATION pi {};
  const wchar_t* cwd = rec->manifest.dir.empty() ? nullptr : rec->manifest.dir.c_str();
  constexpr DWORD kCreateFlags =
      CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;

  // Always launch plugin child processes at Medium IL when winome.exe is
  // elevated so third-party plugins NEVER inherit High IL admin privileges.
  HANDLE med_tok = create_medium_il_plugin_token();
  BOOL ok = FALSE;
  bool launched_deelevated = false;
  if (med_tok != nullptr) {
    ok = CreateProcessAsUserW(
        med_tok,
        nullptr,
        cmd_buf.data(),
        nullptr,
        nullptr,
        TRUE,
        kCreateFlags,
        nullptr,
        cwd,
        &si,
        &pi);
    CloseHandle(med_tok);
    if (ok) {
      launched_deelevated = true;
    } else {
      debug_append_log(("plugin:" + rec->manifest.id).c_str(),
                       "CreateProcessAsUserW Medium-IL launch failed (err=" +
                           std::to_string(GetLastError()) +
                           "); falling back to CreateProcessW");
    }
  }
  if (!ok) {
    ok = CreateProcessW(
        nullptr,
        cmd_buf.data(),
        nullptr,
        nullptr,
        TRUE,
        kCreateFlags,
        nullptr,
        cwd,
        &si,
        &pi);
  }

  // Close child ends immediately in parent process.
  CloseHandle(stdin_r);
  CloseHandle(stdout_w);
  CloseHandle(stderr_w);

  if (!ok) {
    DWORD gle = GetLastError();
    if (job != nullptr) CloseHandle(job);
    CloseHandle(stdin_w);
    CloseHandle(stdout_r);
    CloseHandle(stderr_r);
    char buf[128];
    std::snprintf(buf, sizeof(buf), "CreateProcessW failed (err=%lu)",
                  static_cast<unsigned long>(gle));
    rec->last_error = buf;
    rec->state = PluginState::Stopped;
    rec->deelevated = false;
    if (out_err) *out_err = buf;
    return false;
  }

  if (job != nullptr)
    AssignProcessToJobObject(job, pi.hProcess);

  HANDLE exited_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);

  rec->generation += 1;
  rec->pid = pi.dwProcessId;
  rec->deelevated = launched_deelevated;
  append_recent_plugin_log_locked(
      rec, "[host] started pid=" + std::to_string(pi.dwProcessId) +
               " sandbox=" + (launched_deelevated ? "Medium-IL" : "Inherited"));
  rec->state = PluginState::Starting;
  rec->rate_limiter.reset();
  rec->last_error.clear();

  auto run = std::make_shared<PluginRun>();
  run->plugin_id = rec->manifest.id;
  run->generation = rec->generation;
  run->hJob = job;
  run->hProcess = pi.hProcess;
  run->hProcessExitedEvent = exited_ev;
  run->pid = pi.dwProcessId;
  run->stdin_w = stdin_w;
  run->stdout_r = stdout_r;
  run->stderr_r = stderr_r;
  rec->current_run = run;

  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);

  send_hello_to_run(run, rec->manifest);

  {
    std::lock_guard<std::mutex> wlock(g_worker_mu);
    ++g_active_workers;
  }
  {
    std::lock_guard<std::mutex> lock_ws(run->wait_state_mutex);
    run->stdin_thread = std::thread([run]() { run->stdin_writer_loop(); });
    run->stdout_thread = std::thread(read_pipe_lines, run->stdout_r, false, run);
    run->stderr_thread = std::thread(read_pipe_lines, run->stderr_r, true, run);
    run->wait_thread = std::thread(wait_worker, run);
  }

  debug_append_log(("plugin:" + rec->manifest.id).c_str(),
                   "started pid=" + std::to_string(run->pid));
  return true;
}

void on_run_unexpected_exit(const std::string& plugin_id,
                            uint64_t generation,
                            DWORD exit_code) {
  std::vector<std::string> tb_clear;
  std::vector<std::string> qs_clear;
  bool tripped = false;
  bool should_restart = false;
  int backoff_ms = 500;
  uint64_t epoch = 0;

  {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_shutting_down)
      return;
    PluginRecord* rec = nullptr;
    for (auto& p : g_plugins) {
      if (p.manifest.id == plugin_id) {
        rec = &p;
        break;
      }
    }
    if (rec == nullptr || rec->generation != generation)
      return;

    rec->current_run.reset();
    rec->pid = 0;
    tb_clear.swap(rec->owned_topbar_keys);
    qs_clear.swap(rec->owned_quicktoggle_keys);
    rec->owned_ui_slots.clear();
    rec->owned_search_items.clear();
    rec->owned_context_actions.clear();

    if (rec->state == PluginState::Disabled) {
      schedule_plugins_changed();
      emit_clear_slots_async(plugin_id, tb_clear, qs_clear);
      return;
    }

    const int64_t now = monotonic_ms();
    tripped = rec->crash_tracker.record_crash(now);
    rec->crash_count = rec->crash_tracker.recent_count(now);

    if (tripped) {
      rec->state = PluginState::Tripped;
      rec->last_error = "tripped after 3 crashes in 60s (exit=" +
                        std::to_string(static_cast<unsigned long>(exit_code)) + ")";
    } else {
      rec->state = PluginState::Stopped;
      rec->last_error = "exited unexpectedly (code=" +
                        std::to_string(static_cast<unsigned long>(exit_code)) + ")";
      should_restart = true;
      if (rec->crash_count >= 2)
        backoff_ms = 1200;
      epoch = g_epoch.load();
    }
  }

  emit_clear_slots_async(plugin_id, tb_clear, qs_clear);
  dev_style_remove_by_prefix("plugin:" + plugin_id + ":");
  dev_modules_on_plugin_stopped(plugin_id);
  debug_append_log(("plugin:" + plugin_id).c_str(),
                   tripped ? "circuit breaker tripped (3 crashes in 60s)"
                           : "unexpected exit; scheduling restart");

  if (tripped) {
    schedule_notify(
        tr("Plugin Tripped", "插件已熔断"),
        plugin_id + tr(" crashed 3 times within 60s and was stopped.",
                       " 在 60 秒内连续崩溃 3 次，已被安全熔断。"),
        "WINOME Plugins");
  } else if (should_restart) {
    struct RestartReq {
      uint64_t epoch;
      std::string plugin_id;
      uint64_t generation;
    };
    auto* req = new RestartReq{epoch, plugin_id, generation};
    g_timeout_add(
        static_cast<guint>(backoff_ms),
        +[](gpointer p) -> gboolean {
          std::unique_ptr<RestartReq> r(static_cast<RestartReq*>(p));
          if (r->epoch != g_epoch.load() || g_shutting_down)
            return G_SOURCE_REMOVE;
          std::shared_ptr<PluginRun> dummy;
          bool ok = false;
          {
            std::lock_guard<std::mutex> lock(g_mu);
            if (!g_shutting_down) {
              for (auto& rec : g_plugins) {
                if (rec.manifest.id == r->plugin_id &&
                    rec.generation == r->generation &&
                    rec.state == PluginState::Stopped &&
                    rec.manifest.enabled &&
                    is_enabled_in_config(rec.manifest.id)) {
                  std::string err;
                  ok = launch_plugin_locked(&rec, &err);
                  break;
                }
              }
            }
          }
          if (ok)
            schedule_plugins_changed();
          return G_SOURCE_REMOVE;
        },
        req);
  }
  schedule_plugins_changed();
}

std::string read_file_utf8(const std::wstring& path) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE)
    return {};
  LARGE_INTEGER sz {};
  std::string out;
  if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 1048576) {
    out.resize(static_cast<size_t>(sz.QuadPart));
    DWORD got = 0;
    if (!ReadFile(f, &out[0], static_cast<DWORD>(out.size()), &got, nullptr))
      out.clear();
    else
      out.resize(got);
  }
  CloseHandle(f);
  return out;
}

}  // namespace

PluginRateLimiter::PluginRateLimiter(int max_messages, int64_t window_ms)
    : max_messages_(max_messages > 0 ? max_messages : 30),
      window_ms_(window_ms > 0 ? window_ms : 1000) {}

bool PluginRateLimiter::allow(int64_t now_ms) {
  if (window_start_ms_ == 0 || (now_ms - window_start_ms_) >= window_ms_) {
    window_start_ms_ = now_ms;
    count_in_window_ = 0;
  }
  if (count_in_window_ >= max_messages_) {
    ++dropped_;
    return false;
  }
  ++count_in_window_;
  return true;
}

void PluginRateLimiter::reset() {
  window_start_ms_ = 0;
  count_in_window_ = 0;
  dropped_ = 0;
}

PluginCrashTracker::PluginCrashTracker(int threshold, int64_t window_ms)
    : threshold_(threshold > 0 ? threshold : 3),
      window_ms_(window_ms > 0 ? window_ms : 60000) {}

bool PluginCrashTracker::record_crash(int64_t now_ms) {
  timestamps_.push_back(now_ms);
  const int count = recent_count(now_ms);
  return count >= threshold_;
}

int PluginCrashTracker::recent_count(int64_t now_ms) {
  timestamps_.erase(
      std::remove_if(timestamps_.begin(), timestamps_.end(),
                     [&](int64_t ts) { return (now_ms - ts) > window_ms_; }),
      timestamps_.end());
  return static_cast<int>(timestamps_.size());
}

void PluginCrashTracker::reset() {
  timestamps_.clear();
}

const char* plugin_state_name(PluginState s) {
  switch (s) {
    case PluginState::Stopped:  return "Stopped";
    case PluginState::Starting: return "Starting";
    case PluginState::Running:  return "Running";
    case PluginState::Tripped:  return "Tripped";
    case PluginState::Disabled: return "Disabled";
  }
  return "Unknown";
}

bool plugin_has_capability(const PluginManifest& m, const char* cap) {
  if (cap == nullptr)
    return false;
  for (const auto& c : m.capabilities) {
    if (c == cap)
      return true;
  }
  return false;
}

bool plugin_declares_dev_capability(const PluginManifest& m) {
  for (const auto& c : m.capabilities) {
    if (c == "dev" || c.rfind("dev:", 0) == 0)
      return true;
  }
  return false;
}

bool plugin_manifest_allows_dev_op(const PluginManifest& m,
                                   const std::string& op) {
  if (op.empty())
    return false;
  for (const auto& c : m.capabilities) {
    if (c == "dev" || c == "dev:*")
      return true;
    if (c.rfind("dev:", 0) == 0) {
      std::string scope = c.substr(4);
      if (scope.empty())
        continue;
      if (scope.back() == '*') {
        scope.pop_back();
        if (!scope.empty() && op.rfind(scope, 0) == 0)
          return true;
      } else if (op == scope ||
                 (scope.back() == '.' && op.rfind(scope, 0) == 0)) {
        return true;
      }
    }
  }
  return false;
}

std::wstring plugin_data_directory(const std::string& plugin_id) {
  if (!is_safe_plugin_id(plugin_id))
    return {};
  wchar_t ov[MAX_PATH] = {};
  const DWORD len = GetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", ov, MAX_PATH);
  std::wstring root;
  if (len > 0 && len < MAX_PATH) {
    root = std::wstring(ov, len) + L"\\.data";
  } else {
    const std::wstring base = app_data_dir();
    if (base.empty())
      return {};
    root = base + L"\\plugin-data";
  }
  CreateDirectoryW(root.c_str(), nullptr);
  return root + L"\\" + wide_from_utf8(plugin_id);
}

bool parse_plugin_manifest(const std::string& json_text,
                           const std::wstring& plugin_dir,
                           PluginManifest* out,
                           std::string* out_err) {
  if (out == nullptr)
    return false;
  *out = PluginManifest{};
  out->dir = plugin_dir;

  size_t pos = 0;
  skip_ws(json_text, &pos);
  if (pos >= json_text.size() || json_text[pos] != '{') {
    if (out_err) *out_err = "manifest root must be a JSON object";
    return false;
  }
  ++pos;

  while (pos < json_text.size()) {
    skip_ws(json_text, &pos);
    if (pos >= json_text.size()) {
      if (out_err) *out_err = "unterminated manifest JSON";
      return false;
    }
    if (json_text[pos] == '}') {
      break;
    }
    if (json_text[pos] == ',') {
      ++pos;
      continue;
    }

    std::string key;
    if (!parse_json_str(json_text, &pos, &key)) {
      if (out_err) *out_err = "invalid manifest key";
      return false;
    }
    skip_ws(json_text, &pos);
    if (pos >= json_text.size() || json_text[pos] != ':') {
      if (out_err) *out_err = "expected ':' after key";
      return false;
    }
    ++pos;

    if (key == "id") {
      if (!parse_json_str(json_text, &pos, &out->id)) {
        if (out_err) *out_err = "invalid id string";
        return false;
      }
    } else if (key == "name") {
      if (!parse_json_str(json_text, &pos, &out->name)) {
        if (out_err) *out_err = "invalid name string";
        return false;
      }
    } else if (key == "version") {
      if (!parse_json_str(json_text, &pos, &out->version)) {
        if (out_err) *out_err = "invalid version string";
        return false;
      }
    } else if (key == "description") {
      if (!parse_json_str(json_text, &pos, &out->description)) {
        if (out_err) *out_err = "invalid description string";
        return false;
      }
    } else if (key == "author") {
      if (!parse_json_str(json_text, &pos, &out->author)) {
        if (out_err) *out_err = "invalid author string";
        return false;
      }
    } else if (key == "homepage" || key == "url") {
      if (!parse_json_str(json_text, &pos, &out->homepage)) {
        if (out_err) *out_err = "invalid homepage string";
        return false;
      }
    } else if (key == "exec") {
      if (!parse_json_str(json_text, &pos, &out->exec)) {
        if (out_err) *out_err = "invalid exec string";
        return false;
      }
    } else if (key == "args") {
      if (!parse_json_str_array(json_text, &pos, &out->args)) {
        if (out_err) *out_err = "invalid args array";
        return false;
      }
    } else if (key == "capabilities") {
      if (!parse_json_str_array(json_text, &pos, &out->capabilities)) {
        if (out_err) *out_err = "invalid capabilities array";
        return false;
      }
    } else if (key == "max_memory_mb") {
      int mem = 64;
      if (!parse_json_int(json_text, &pos, &mem)) {
        if (out_err) *out_err = "invalid max_memory_mb integer";
        return false;
      }
      out->max_memory_mb = std::clamp(mem, 8, 1024);
    } else if (key == "enabled") {
      if (!parse_json_bool(json_text, &pos, &out->enabled)) {
        if (out_err) *out_err = "invalid enabled boolean";
        return false;
      }
    } else {
      if (!skip_val(json_text, &pos)) {
        if (out_err) *out_err = "invalid field value";
        return false;
      }
    }
  }

  if (!is_safe_plugin_id(out->id)) {
    if (out_err) *out_err = "missing or invalid plugin id";
    return false;
  }
  if (out->exec.empty() || has_path_traversal(out->exec)) {
    if (out_err) *out_err = "missing or unsafe exec field";
    return false;
  }
  if (out->name.empty())
    out->name = out->id;
  return true;
}

std::wstring plugin_host_directory() {
  wchar_t override_dir[MAX_PATH] = {};
  DWORD len = GetEnvironmentVariableW(L"WINOME_PLUGINS_DIR",
                                      override_dir, MAX_PATH);
  if (len > 0 && len < MAX_PATH)
    return std::wstring(override_dir);
  const std::wstring base = app_data_dir();
  if (base.empty())
    return {};
  return base + L"\\plugins";
}

void plugin_scan_directory(const std::wstring& root_dir,
                           std::vector<PluginManifest>* out_manifests,
                           std::vector<std::string>* out_errors) {
  if (out_manifests == nullptr)
    return;
  out_manifests->clear();
  if (root_dir.empty())
    return;

  CreateDirectoryW(root_dir.c_str(), nullptr);
  WIN32_FIND_DATAW fd {};
  HANDLE hFind = FindFirstFileW((root_dir + L"\\*").c_str(), &fd);
  if (hFind == INVALID_HANDLE_VALUE)
    return;

  do {
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
      continue;
    const std::wstring entry = fd.cFileName;
    if (entry == L"." || entry == L"..")
      continue;

    const std::wstring pdir = root_dir + L"\\" + entry;
    const std::wstring mpath = pdir + L"\\manifest.json";
    if (GetFileAttributesW(mpath.c_str()) == INVALID_FILE_ATTRIBUTES)
      continue;

    const std::string raw = read_file_utf8(mpath);
    // Standalone DEV module folders inside the unified plugins/ root use
    // "kind": "winome.dev-module" (no "exec") and are owned by dev-modules.
    if (raw.find("\"winome.dev-module\"") != std::string::npos &&
        raw.find("\"exec\"") == std::string::npos) {
      continue;
    }
    PluginManifest m;
    std::string err;
    if (!parse_plugin_manifest(raw, pdir, &m, &err)) {
      if (out_errors)
        out_errors->push_back(utf8_from_wide(entry) + ": " + err);
      continue;
    }

    bool dup = false;
    for (const auto& existing : *out_manifests) {
      if (existing.id == m.id) {
        dup = true;
        break;
      }
    }
    if (!dup)
      out_manifests->push_back(std::move(m));
    else if (out_errors)
      out_errors->push_back(m.id + ": duplicate plugin id skipped");
  } while (FindNextFileW(hFind, &fd));

  FindClose(hFind);
  std::sort(out_manifests->begin(), out_manifests->end(),
            [](const PluginManifest& a, const PluginManifest& b) {
              return a.id < b.id;
            });
}

void plugin_host_init(const PluginHostCallbacks& cbs) {
  {
    std::lock_guard<std::mutex> lock(g_mu);
    g_shutting_down = false;
    g_host_main_tid.store(GetCurrentThreadId(), std::memory_order_release);
    g_epoch.fetch_add(1);
    g_cbs = cbs;
    g_initialized = true;
  }

  std::string err;
  plugin_host_reload(&err);
}

void plugin_host_shutdown() {
  std::vector<std::shared_ptr<PluginRun>> to_stop;
  std::vector<std::pair<std::string, std::string>> tb_clear;
  std::vector<std::pair<std::string, std::string>> qs_clear;
  PluginHostCallbacks cbs {};

  {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_initialized && g_plugins.empty())
      return;
    g_shutting_down = true;
    g_epoch.fetch_add(1);
    cbs = g_cbs;
    for (auto& rec : g_plugins) {
      if (rec.current_run) {
        to_stop.push_back(std::move(rec.current_run));
        rec.current_run.reset();
      }
      rec.pid = 0;
      rec.state = PluginState::Stopped;
      for (const auto& k : rec.owned_topbar_keys)
        tb_clear.emplace_back(rec.manifest.id, k);
      for (const auto& k : rec.owned_quicktoggle_keys)
        qs_clear.emplace_back(rec.manifest.id, k);
      rec.owned_topbar_keys.clear();
      rec.owned_quicktoggle_keys.clear();
      rec.owned_ui_slots.clear();
      rec.owned_search_items.clear();
      rec.dynamic_search_query.clear();
      rec.dynamic_search_items.clear();
      rec.owned_context_actions.clear();
    }
    g_plugins.clear();
    g_initialized = false;
    g_pending_wp_event = PendingWallpaperEvent{};
    if (g_wp_debounce_timer != 0) {
      g_source_remove(g_wp_debounce_timer);
      g_wp_debounce_timer = 0;
    }
  }

  for (auto& run : to_stop) {
    stop_run_blocking(run);
    dev_style_remove_by_prefix("plugin:" + run->plugin_id + ":");
    dev_modules_on_plugin_stopped(run->plugin_id);
  }

  {
    std::unique_lock<std::mutex> wlock(g_worker_mu);
    g_worker_cv.wait(wlock, [] { return g_active_workers == 0; });
  }

  for (const auto& kv : tb_clear) {
    if (cbs.topbar_remove)
      cbs.topbar_remove(kv.first, kv.second);
  }
  for (const auto& kv : qs_clear) {
    if (cbs.quicktoggle_remove)
      cbs.quicktoggle_remove(kv.first, kv.second);
  }
}

bool plugin_host_reload(std::string* out_err) {
  if (out_err) out_err->clear();

  std::vector<PluginManifest> discovered;
  std::vector<std::string> scan_errors;
  plugin_scan_directory(plugin_host_directory(), &discovered, &scan_errors);
  for (const auto& se : scan_errors)
    debug_append_log("plugin", "manifest scan error: " + se);

  std::vector<std::shared_ptr<PluginRun>> old_runs;
  std::vector<std::pair<std::string, std::string>> old_tb;
  std::vector<std::pair<std::string, std::string>> old_qs;

  {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_shutting_down) {
      if (out_err) *out_err = "plugin host shutting down";
      return false;
    }
    for (auto& rec : g_plugins) {
      if (rec.current_run) {
        old_runs.push_back(std::move(rec.current_run));
        rec.current_run.reset();
      }
      rec.generation += 1;
      for (const auto& k : rec.owned_topbar_keys)
        old_tb.emplace_back(rec.manifest.id, k);
      for (const auto& k : rec.owned_quicktoggle_keys)
        old_qs.emplace_back(rec.manifest.id, k);
    }
    g_plugins.clear();
  }

  for (auto& r : old_runs) {
    stop_run_blocking(r);
    dev_style_remove_by_prefix("plugin:" + r->plugin_id + ":");
    dev_modules_on_plugin_stopped(r->plugin_id);
  }
  for (const auto& kv : old_tb)
    schedule_topbar_remove(kv.first, kv.second);
  for (const auto& kv : old_qs)
    schedule_quicktoggle_remove(kv.first, kv.second);
  schedule_ui_slots_changed();

  {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_shutting_down)
      return false;
    const bool safe = is_safe_mode();
    for (auto& m : discovered) {
      PluginRecord rec;
      rec.manifest = std::move(m);
      const bool disabled = !rec.manifest.enabled ||
                            !is_enabled_in_config(rec.manifest.id);
      if (safe) {
        rec.state = PluginState::Disabled;
        rec.last_error = "disabled in safe mode";
      } else if (disabled) {
        rec.state = PluginState::Disabled;
      } else {
        std::string launch_err;
        launch_plugin_locked(&rec, &launch_err);
      }
      g_plugins.push_back(std::move(rec));
    }
  }

  schedule_plugins_changed();
  dev_modules_reload(nullptr);
  return true;
}

void dispatch_async_stop_and_cleanup(std::string plugin_id,
                                     uint64_t expected_gen,
                                     std::shared_ptr<PluginRun> to_stop,
                                     bool only_if_dev_revoked) {
  {
    std::lock_guard<std::mutex> wlock(g_worker_mu);
    ++g_active_workers;
  }
  std::thread([plugin_id = std::move(plugin_id), expected_gen,
               to_stop = std::move(to_stop), only_if_dev_revoked]() {
    ActiveWorkerGuard worker_guard;
    if (to_stop)
      stop_run_blocking(to_stop);

    bool should_clean = true;
    {
      std::lock_guard<std::mutex> lock(g_mu);
      if (g_shutting_down) {
        should_clean = false;
      } else if (expected_gen != 0) {
        for (const auto& rec : g_plugins) {
          if (rec.manifest.id == plugin_id) {
            if (rec.generation != expected_gen)
              should_clean = false;
            break;
          }
        }
      }
    }
    if (should_clean && only_if_dev_revoked && is_dev_allowed_in_config(plugin_id))
      should_clean = false;

    if (should_clean) {
      dev_style_remove_by_prefix("plugin:" + plugin_id + ":");
      dev_modules_on_plugin_stopped(plugin_id);
    }
  }).detach();
}

bool plugin_host_action(const std::string& op,
                        const std::string& plugin_id,
                        std::string* out_err) {
  if (out_err) out_err->clear();

  if (op == "reload")
    return plugin_host_reload(out_err);

  if (plugin_id.empty()) {
    if (out_err) *out_err = "missing plugin id";
    return false;
  }

  std::shared_ptr<PluginRun> to_stop;
  std::shared_ptr<PluginRun> ping_run;
  std::shared_ptr<PluginRun> dev_notify_run;
  std::vector<std::string> tb_clear;
  std::vector<std::string> qs_clear;
  bool need_start = false;
  bool ok = true;
  int config_disable_delta = 0;  // +1 => disable, -1 => enable
  int config_dev_delta = 0;      // +1 => allow,   -1 => revoke
  uint64_t stopped_gen = 0;

  {
    std::lock_guard<std::mutex> lock(g_mu);
    PluginRecord* rec = nullptr;
    for (auto& p : g_plugins) {
      if (p.manifest.id == plugin_id) {
        rec = &p;
        break;
      }
    }
    if (rec == nullptr) {
      if (out_err) *out_err = "unknown plugin: " + plugin_id;
      return false;
    }

    if (op == "ping") {
      if (rec->current_run &&
          (rec->state == PluginState::Running || rec->state == PluginState::Starting)) {
        ping_run = rec->current_run;
      } else {
        if (out_err) *out_err = "plugin is not running";
        return false;
      }
    } else if (op == "stop") {
      rec->generation += 1;
      stopped_gen = rec->generation;
      to_stop = std::move(rec->current_run);
      rec->current_run.reset();
      rec->pid = 0;
      rec->state = PluginState::Stopped;
      tb_clear.swap(rec->owned_topbar_keys);
      qs_clear.swap(rec->owned_quicktoggle_keys);
      rec->owned_ui_slots.clear();
      rec->owned_search_items.clear();
      rec->dynamic_search_query.clear();
      rec->dynamic_search_items.clear();
      rec->owned_context_actions.clear();
    } else if (op == "disable") {
      config_disable_delta = +1;
      rec->generation += 1;
      stopped_gen = rec->generation;
      to_stop = std::move(rec->current_run);
      rec->current_run.reset();
      rec->pid = 0;
      rec->state = PluginState::Disabled;
      tb_clear.swap(rec->owned_topbar_keys);
      qs_clear.swap(rec->owned_quicktoggle_keys);
      rec->owned_ui_slots.clear();
      rec->owned_search_items.clear();
      rec->dynamic_search_query.clear();
      rec->dynamic_search_items.clear();
      rec->owned_context_actions.clear();
    } else if (op == "enable") {
      config_disable_delta = -1;
      rec->crash_tracker.reset();
      rec->crash_count = 0;
      rec->last_error.clear();
      if (is_safe_mode()) {
        rec->state = PluginState::Disabled;
        rec->last_error = "safe mode active";
      } else {
        rec->generation += 1;
        stopped_gen = rec->generation;
        to_stop = std::move(rec->current_run);
        rec->current_run.reset();
        tb_clear.swap(rec->owned_topbar_keys);
        qs_clear.swap(rec->owned_quicktoggle_keys);
        rec->owned_ui_slots.clear();
        rec->owned_search_items.clear();
        rec->owned_context_actions.clear();
        need_start = true;
      }
    } else if (op == "start" || op == "restart" || op == "reset") {
      if (is_safe_mode()) {
        if (out_err) *out_err = "cannot start plugins in safe mode";
        return false;
      }
      if (op == "reset" || op == "restart") {
        rec->crash_tracker.reset();
        rec->crash_count = 0;
        rec->last_error.clear();
      }
      if (rec->state == PluginState::Tripped && op == "start") {
        if (out_err) *out_err = "plugin tripped; use reset or restart";
        return false;
      }
      if (rec->state == PluginState::Disabled) {
        if (out_err) *out_err = "plugin disabled; use enable first";
        return false;
      }
      rec->generation += 1;
      stopped_gen = rec->generation;
      to_stop = std::move(rec->current_run);
      rec->current_run.reset();
      rec->pid = 0;
      tb_clear.swap(rec->owned_topbar_keys);
      qs_clear.swap(rec->owned_quicktoggle_keys);
      rec->owned_ui_slots.clear();
      rec->owned_search_items.clear();
      rec->dynamic_search_query.clear();
      rec->dynamic_search_items.clear();
      rec->owned_context_actions.clear();
      need_start = true;
    } else if (op == "dev_allow") {
      config_dev_delta = +1;
      if (rec->current_run &&
          (rec->state == PluginState::Running || rec->state == PluginState::Starting)) {
        dev_notify_run = rec->current_run;
      }
    } else if (op == "dev_revoke") {
      config_dev_delta = -1;
      if (rec->current_run &&
          (rec->state == PluginState::Running || rec->state == PluginState::Starting)) {
        dev_notify_run = rec->current_run;
      }
    } else {
      if (out_err) *out_err = "unsupported plugin op: " + op;
      return false;
    }
  }

  // Persist config mutations OUTSIDE g_mu and marshaled onto the GTK main thread
  // BEFORE notifying the plugin process so its immediate DEV requests never race
  // ahead of is_dev_allowed_in_config().
  if (config_disable_delta > 0)
    set_enabled_in_config(plugin_id, false);
  else if (config_disable_delta < 0)
    set_enabled_in_config(plugin_id, true);
  if (config_dev_delta > 0)
    set_dev_allowed_in_config(plugin_id, true);
  else if (config_dev_delta < 0)
    set_dev_allowed_in_config(plugin_id, false);

  if (op == "dev_allow") {
    if (dev_notify_run) {
      dev_notify_run->write_line(
          "{\"type\":\"event\",\"event\":\"dev.permission_changed\",\"dev_allowed\":true}");
    }
    schedule_plugins_changed();
    return true;
  }
  if (op == "dev_revoke") {
    dev_style_remove_by_prefix("plugin:" + plugin_id + ":");
    dev_modules_on_plugin_stopped(plugin_id);
    if (dev_notify_run) {
      dev_notify_run->write_line(
          "{\"type\":\"event\",\"event\":\"dev.permission_changed\",\"dev_allowed\":false}");
    }
    schedule_plugins_changed();
    return true;
  }

  if (ping_run) {
    const bool sent = ping_run->write_line("{\"type\":\"ping\"}");
    if (!sent && out_err)
      *out_err = "failed writing ping to plugin stdin";
    return sent;
  }

  if (op == "disable") {
    emit_clear_slots_async(plugin_id, tb_clear, qs_clear);
    dispatch_async_stop_and_cleanup(plugin_id, stopped_gen, std::move(to_stop), false);
    schedule_plugins_changed();
    return true;
  }

  if (to_stop) {
    stop_run_blocking(to_stop);
    dev_style_remove_by_prefix("plugin:" + plugin_id + ":");
    dev_modules_on_plugin_stopped(plugin_id);
  }
  emit_clear_slots_async(plugin_id, tb_clear, qs_clear);

  if (need_start) {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_shutting_down) {
      for (auto& rec : g_plugins) {
        if (rec.manifest.id == plugin_id) {
          ok = launch_plugin_locked(&rec, out_err);
          break;
        }
      }
    }
  }

  schedule_plugins_changed();
  return ok;
}

std::string plugin_host_list_json() {
  std::lock_guard<std::mutex> lock(g_mu);
  std::string out = "{\"safe_mode\":";
  out += (is_safe_mode() ? "true" : "false");
  out += ",\"plugins_dir\":";
  append_json_escaped(utf8_from_wide(plugin_host_directory()), &out);
  out += ",\"plugins\":[";
  for (size_t i = 0; i < g_plugins.size(); ++i) {
    const auto& p = g_plugins[i];
    if (i > 0) out.push_back(',');
    out += "{\"id\":";
    append_json_escaped(p.manifest.id, &out);
    out += ",\"name\":";
    append_json_escaped(p.manifest.name, &out);
    out += ",\"version\":";
    append_json_escaped(p.manifest.version, &out);
    out += ",\"description\":";
    append_json_escaped(p.manifest.description, &out);
    out += ",\"author\":";
    append_json_escaped(p.manifest.author, &out);
    out += ",\"homepage\":";
    append_json_escaped(p.manifest.homepage, &out);
    out += ",\"dir\":";
    append_json_escaped(utf8_from_wide(p.manifest.dir), &out);
    out += ",\"state\":";
    append_json_escaped(plugin_state_name(p.state), &out);
    out += ",\"enabled\":";
    out += ((p.manifest.enabled && is_enabled_in_config(p.manifest.id))
                ? "true"
                : "false");
    out += ",\"pid\":" + std::to_string(static_cast<unsigned long>(p.pid));
    out += ",\"deelevated\":";
    out += (p.deelevated ? "true" : "false");
    out += ",\"declares_dev\":";
    out += (plugin_declares_dev_capability(p.manifest) ? "true" : "false");
    out += ",\"dev_allowed\":";
    out += (is_dev_allowed_in_config(p.manifest.id) ? "true" : "false");
    out += ",\"data_dir\":";
    append_json_escaped(utf8_from_wide(plugin_data_directory(p.manifest.id)), &out);
    out += ",\"crash_count\":" + std::to_string(p.crash_count);
    out += ",\"max_memory_mb\":" + std::to_string(p.manifest.max_memory_mb);
    out += ",\"last_error\":";
    append_json_escaped(p.last_error, &out);
    out += ",\"capabilities\":[";
    for (size_t j = 0; j < p.manifest.capabilities.size(); ++j) {
      if (j > 0) out.push_back(',');
      append_json_escaped(p.manifest.capabilities[j], &out);
    }
    out += "],\"mounted_slots\":[";
    std::vector<std::string> slot_names;
    auto push_unique_slot = [&](const std::string& sn) {
      if (std::find(slot_names.begin(), slot_names.end(), sn) == slot_names.end())
        slot_names.push_back(sn);
    };
    if (!p.owned_topbar_keys.empty()) push_unique_slot("topbar.right");
    if (!p.owned_quicktoggle_keys.empty()) push_unique_slot("quick_settings.toggles");
    for (const auto& s : p.owned_ui_slots) push_unique_slot(s.slot);
    if (!p.owned_search_items.empty()) push_unique_slot("overview.search");
    for (const auto& a : p.owned_context_actions) push_unique_slot(a.slot);
    for (size_t j = 0; j < slot_names.size(); ++j) {
      if (j > 0) out.push_back(',');
      append_json_escaped(slot_names[j], &out);
    }
    out += "],\"recent_logs\":[";
    for (size_t j = 0; j < p.recent_logs.size(); ++j) {
      if (j > 0) out.push_back(',');
      append_json_escaped(p.recent_logs[j], &out);
    }
    out += "]}";
  }
  out += "]}";
  return out;
}

void plugin_host_emit_topbar_click(const std::string& plugin_id,
                                   const std::string& slot) {
  std::shared_ptr<PluginRun> run;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.manifest.id == plugin_id) {
        run = p.current_run;
        break;
      }
    }
  }
  if (!run)
    return;
  std::string msg = "{\"type\":\"event\",\"event\":\"topbar.click\",\"slot\":";
  append_json_escaped(slot, &msg);
  msg.push_back('}');
  run->write_line(msg);
}

void plugin_host_emit_quicktoggle(const std::string& plugin_id,
                                  const std::string& slot,
                                  bool active) {
  std::shared_ptr<PluginRun> run;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.manifest.id == plugin_id) {
        run = p.current_run;
        break;
      }
    }
  }
  if (!run)
    return;
  std::string msg = "{\"type\":\"event\",\"event\":\"quicksettings.toggle\",\"slot\":";
  append_json_escaped(slot, &msg);
  msg += ",\"active\":";
  msg += (active ? "true}" : "false}");
  run->write_line(msg);
}

void plugin_host_emit_quicktoggle_action(const std::string& plugin_id,
                                         const std::string& slot,
                                         const std::string& action) {
  std::shared_ptr<PluginRun> run;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.manifest.id == plugin_id) {
        run = p.current_run;
        break;
      }
    }
  }
  if (!run)
    return;
  std::string msg = "{\"type\":\"event\",\"event\":\"quicksettings.action\",\"slot\":";
  append_json_escaped(slot, &msg);
  msg += ",\"action\":";
  append_json_escaped(action, &msg);
  msg.push_back('}');
  run->write_line(msg);
}

void plugin_host_emit_desktop_changed(int count, int active) {
  std::vector<std::shared_ptr<PluginRun>> targets;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    g_current_desktop_count = count;
    g_current_desktop_active = active;
    for (const auto& p : g_plugins) {
      if (p.current_run && plugin_has_capability(p.manifest, "desktop.read"))
        targets.push_back(p.current_run);
    }
  }
  if (targets.empty())
    return;
  const std::string msg =
      "{\"type\":\"event\",\"event\":\"desktop.changed\",\"count\":" +
      std::to_string(count) + ",\"active\":" + std::to_string(active) + "}";
  for (auto& run : targets)
    run->write_line(msg);
  dev_modules_fire_trigger("desktop_changed");
}

void plugin_host_emit_overview_changed(const std::string& state) {
  std::vector<std::shared_ptr<PluginRun>> targets;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    g_current_overview_state = state;
    if (state == "hidden")
      g_current_search_query.clear();
    for (const auto& p : g_plugins) {
      if (p.current_run &&
          (plugin_has_capability(p.manifest, "shell.events") ||
           plugin_has_capability(p.manifest, "overview.read"))) {
        targets.push_back(p.current_run);
      }
    }
  }
  if (!targets.empty()) {
    std::string msg = "{\"type\":\"event\",\"event\":\"overview.changed\",\"state\":";
    append_json_escaped(state, &msg);
    msg.push_back('}');
    for (auto& run : targets)
      run->write_line(msg);
  }
  if (state == "window_picker" || state == "app_grid")
    dev_modules_fire_trigger("overview_open");
}

void plugin_host_emit_overview_search_changed(const std::string& query) {
  std::vector<std::shared_ptr<PluginRun>> targets;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_current_search_query == query)
      return;
    g_current_search_query = query;
    if (query.empty()) {
      for (auto& p : g_plugins) {
        p.dynamic_search_query.clear();
        p.dynamic_search_items.clear();
      }
    }
    for (const auto& p : g_plugins) {
      if (p.current_run &&
          (plugin_has_capability(p.manifest, "search.query") ||
           plugin_has_capability(p.manifest, "search") ||
           plugin_has_capability(p.manifest, "shell.events"))) {
        targets.push_back(p.current_run);
      }
    }
  }
  if (targets.empty())
    return;
  std::string msg = "{\"type\":\"event\",\"event\":\"overview.search_changed\",\"query\":";
  append_json_escaped(query, &msg);
  msg.push_back('}');
  for (auto& run : targets)
    run->write_line(msg);
}

void plugin_host_emit_popover_changed(const std::string& popover_name) {
  std::vector<std::shared_ptr<PluginRun>> targets;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_current_popover_name == popover_name)
      return;
    g_current_popover_name = popover_name;
    for (const auto& p : g_plugins) {
      if (p.current_run && plugin_has_capability(p.manifest, "shell.events"))
        targets.push_back(p.current_run);
    }
  }
  if (targets.empty())
    return;
  std::string msg = "{\"type\":\"event\",\"event\":\"popover.changed\",\"popover\":";
  append_json_escaped(popover_name, &msg);
  msg.push_back('}');
  for (auto& run : targets)
    run->write_line(msg);
}

void plugin_host_set_wallpaper_context(const std::string& path_utf8) {
  std::lock_guard<std::mutex> lock(g_mu);
  g_current_wallpaper_path_utf8 = path_utf8;
}

void emit_wallpaper_changed_now(const std::string& monitor_id,
                                const std::string& path_utf8,
                                uint32_t color_rgb) {
  std::vector<std::shared_ptr<PluginRun>> targets;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    g_current_wallpaper_path_utf8 = path_utf8;
    g_last_emitted_wp_event_path = path_utf8;
    g_last_emitted_wp_event_ms = monotonic_ms();
    for (const auto& p : g_plugins) {
      if (p.current_run &&
          (plugin_has_capability(p.manifest, "shell.events") ||
           plugin_has_capability(p.manifest, "wallpaper.read"))) {
        targets.push_back(p.current_run);
      }
    }
  }
  if (!targets.empty()) {
    char hex_buf[16];
    std::snprintf(hex_buf, sizeof(hex_buf), "#%06x",
                  static_cast<unsigned>(color_rgb & 0xFFFFFFu));
    std::string msg = "{\"type\":\"event\",\"event\":\"wallpaper.changed\",\"monitor_id\":";
    append_json_escaped(monitor_id, &msg);
    msg += ",\"path\":";
    append_json_escaped(path_utf8, &msg);
    msg += ",\"color\":";
    append_json_escaped(hex_buf, &msg);
    msg.push_back('}');
    for (auto& run : targets)
      run->write_line(msg);
  }
  dev_modules_fire_trigger("wallpaper_changed");
}

void plugin_host_emit_wallpaper_changed(const std::string& monitor_id,
                                        const std::string& path_utf8,
                                        uint32_t color_rgb) {
  bool emit_now = false;
  bool schedule_trailing = false;
  uint64_t epoch = 0;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    g_current_wallpaper_path_utf8 = path_utf8;
    const int64_t now = monotonic_ms();
    const int64_t elapsed =
        g_last_emitted_wp_event_ms > 0 ? (now - g_last_emitted_wp_event_ms) : -1;
    if (!should_throttle_wallpaper_event(g_last_emitted_wp_event_path,
                                         path_utf8, elapsed)) {
      g_pending_wp_event = PendingWallpaperEvent{};
      if (g_wp_debounce_timer != 0) {
        g_source_remove(g_wp_debounce_timer);
        g_wp_debounce_timer = 0;
      }
      emit_now = true;
    } else if (_stricmp(g_last_emitted_wp_event_path.c_str(),
                        path_utf8.c_str()) != 0) {
      // Different path arrived during a burst (e.g. CachedImage ->
      // TranscodedWallpaper): coalesce and deliver the final settled path
      // once the burst subsides.
      g_pending_wp_event = PendingWallpaperEvent{true, monitor_id, path_utf8, color_rgb};
      if (g_wp_debounce_timer == 0 && !g_shutting_down) {
        epoch = g_epoch.load();
        schedule_trailing = true;
      }
    }
  }
  if (emit_now) {
    emit_wallpaper_changed_now(monitor_id, path_utf8, color_rgb);
    return;
  }
  if (schedule_trailing) {
    const guint tid = g_timeout_add(
        1200,
        +[](gpointer ud) -> gboolean {
          const auto ep = reinterpret_cast<uintptr_t>(ud);
          PendingWallpaperEvent ev{};
          {
            std::lock_guard<std::mutex> lock(g_mu);
            g_wp_debounce_timer = 0;
            if (ep != static_cast<uintptr_t>(g_epoch.load()) ||
                g_shutting_down || !g_pending_wp_event.valid) {
              g_pending_wp_event = PendingWallpaperEvent{};
              return G_SOURCE_REMOVE;
            }
            ev = std::move(g_pending_wp_event);
            g_pending_wp_event = PendingWallpaperEvent{};
          }
          emit_wallpaper_changed_now(ev.monitor_id, ev.path_utf8, ev.color_rgb);
          return G_SOURCE_REMOVE;
        },
        reinterpret_cast<gpointer>(static_cast<uintptr_t>(epoch)));
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_shutting_down) {
      g_source_remove(tid);
    } else {
      g_wp_debounce_timer = tid;
    }
  }
}

void plugin_host_emit_monitors_changed(int count,
                                       int primary_w,
                                       int primary_h,
                                       int panel_height) {
  std::vector<std::shared_ptr<PluginRun>> targets;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.current_run &&
          (plugin_has_capability(p.manifest, "shell.events") ||
           plugin_has_capability(p.manifest, "monitors.read"))) {
        targets.push_back(p.current_run);
      }
    }
  }
  if (targets.empty())
    return;
  const std::string msg =
      "{\"type\":\"event\",\"event\":\"monitors.changed\",\"count\":" +
      std::to_string(count) + ",\"primary_width\":" + std::to_string(primary_w) +
      ",\"primary_height\":" + std::to_string(primary_h) +
      ",\"panel_height\":" + std::to_string(panel_height) + "}";
  for (auto& run : targets)
    run->write_line(msg);
}

void plugin_host_emit_theme_changed(const std::string& mode,
                                    bool follow_accent,
                                    uint32_t accent_rgb) {
  std::vector<std::shared_ptr<PluginRun>> targets;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.current_run &&
          (plugin_has_capability(p.manifest, "shell.events") ||
           plugin_has_capability(p.manifest, "theme.read"))) {
        targets.push_back(p.current_run);
      }
    }
  }
  if (!targets.empty()) {
    char hex_buf[16] = {};
    if (follow_accent) {
      std::snprintf(hex_buf, sizeof(hex_buf), "#%06x",
                    static_cast<unsigned>(accent_rgb & 0xFFFFFFu));
    }
    std::string msg = "{\"type\":\"event\",\"event\":\"theme.changed\",\"mode\":";
    append_json_escaped(mode, &msg);
    msg += ",\"follow_accent\":";
    msg += (follow_accent ? "true" : "false");
    msg += ",\"accent\":";
    append_json_escaped(hex_buf, &msg);
    msg.push_back('}');
    for (auto& run : targets)
      run->write_line(msg);
  }
  dev_modules_fire_trigger("theme_changed");
}

void plugin_host_emit_fullscreen_changed(bool active,
                                         bool game_quiet,
                                         const std::string& process_name) {
  std::vector<std::shared_ptr<PluginRun>> targets;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.current_run &&
          (plugin_has_capability(p.manifest, "shell.events") ||
           plugin_has_capability(p.manifest, "fullscreen.read"))) {
        targets.push_back(p.current_run);
      }
    }
  }
  if (!targets.empty()) {
    std::string msg = "{\"type\":\"event\",\"event\":\"fullscreen.changed\",\"active\":";
    msg += (active ? "true" : "false");
    msg += ",\"game_quiet\":";
    msg += (game_quiet ? "true" : "false");
    msg += ",\"process_name\":";
    append_json_escaped(process_name, &msg);
    msg.push_back('}');
    for (auto& run : targets)
      run->write_line(msg);
  }
  dev_modules_fire_trigger("fullscreen_changed");
}

void plugin_host_emit_session_lock_changed(bool locked) {
  std::vector<std::shared_ptr<PluginRun>> targets;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.current_run &&
          (plugin_has_capability(p.manifest, "shell.events") ||
           plugin_has_capability(p.manifest, "session.read"))) {
        targets.push_back(p.current_run);
      }
    }
  }
  if (!targets.empty()) {
    const std::string msg =
        std::string("{\"type\":\"event\",\"event\":\"session.lock\",\"locked\":") +
        (locked ? "true}" : "false}");
    for (auto& run : targets)
      run->write_line(msg);
  }
  if (!locked)
    dev_modules_fire_trigger("session_unlock");
}

bool plugin_host_has_window_read_subscribers() {
  std::lock_guard<std::mutex> lock(g_mu);
  for (const auto& p : g_plugins) {
    if (p.current_run && plugin_has_capability(p.manifest, "window.read"))
      return true;
  }
  return false;
}

void plugin_host_emit_foreground_changed(uintptr_t hwnd,
                                         uint32_t pid,
                                         const std::string& process_name,
                                         const std::string& class_name,
                                         const std::string& title,
                                         bool maximized) {
  std::vector<std::shared_ptr<PluginRun>> targets;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.current_run && plugin_has_capability(p.manifest, "window.read"))
        targets.push_back(p.current_run);
    }
  }
  if (targets.empty())
    return;
  char hwnd_buf[32];
  std::snprintf(hwnd_buf, sizeof(hwnd_buf), "0x%llX",
                static_cast<unsigned long long>(hwnd));
  std::string msg = "{\"type\":\"event\",\"event\":\"foreground.changed\",\"hwnd\":";
  append_json_escaped(hwnd_buf, &msg);
  msg += ",\"pid\":" + std::to_string(pid);
  msg += ",\"process_name\":";
  append_json_escaped(process_name, &msg);
  msg += ",\"class_name\":";
  append_json_escaped(class_name, &msg);
  msg += ",\"title\":";
  append_json_escaped(title, &msg);
  msg += ",\"maximized\":";
  msg += (maximized ? "true}" : "false}");
  for (auto& run : targets)
    run->write_line(msg);
}

void plugin_host_emit_power_changed(bool has_battery,
                                    int percent,
                                    bool charging,
                                    const std::string& power_mode) {
  std::vector<std::shared_ptr<PluginRun>> targets;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.current_run &&
          (plugin_has_capability(p.manifest, "system.events") ||
           plugin_has_capability(p.manifest, "power.read"))) {
        targets.push_back(p.current_run);
      }
    }
  }
  if (!targets.empty()) {
    std::string msg = "{\"type\":\"event\",\"event\":\"power.changed\",\"has_battery\":";
    msg += (has_battery ? "true" : "false");
    msg += ",\"percent\":" + std::to_string(percent);
    msg += ",\"charging\":";
    msg += (charging ? "true" : "false");
    msg += ",\"power_mode\":";
    append_json_escaped(power_mode, &msg);
    msg.push_back('}');
    for (auto& run : targets)
      run->write_line(msg);
  }
  dev_modules_fire_trigger("power_changed");
}

void plugin_host_emit_network_changed(bool connected,
                                      bool wifi_enabled,
                                      bool wifi_connected,
                                      const std::string& name,
                                      int signal) {
  std::vector<std::shared_ptr<PluginRun>> targets;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.current_run &&
          (plugin_has_capability(p.manifest, "system.events") ||
           plugin_has_capability(p.manifest, "network.read"))) {
        targets.push_back(p.current_run);
      }
    }
  }
  if (targets.empty())
    return;
  std::string msg = "{\"type\":\"event\",\"event\":\"network.changed\",\"connected\":";
  msg += (connected ? "true" : "false");
  msg += ",\"wifi_enabled\":";
  msg += (wifi_enabled ? "true" : "false");
  msg += ",\"wifi_connected\":";
  msg += (wifi_connected ? "true" : "false");
  msg += ",\"name\":";
  append_json_escaped(name, &msg);
  msg += ",\"signal\":" + std::to_string(signal) + "}";
  for (auto& run : targets)
    run->write_line(msg);
}

void plugin_host_emit_media_changed(bool active,
                                    bool playing,
                                    const std::string& title,
                                    const std::string& artist,
                                    const std::string& album,
                                    const std::string& app_id) {
  std::vector<std::shared_ptr<PluginRun>> targets;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.current_run &&
          (plugin_has_capability(p.manifest, "system.events") ||
           plugin_has_capability(p.manifest, "media.read"))) {
        targets.push_back(p.current_run);
      }
    }
  }
  if (targets.empty())
    return;
  std::string msg = "{\"type\":\"event\",\"event\":\"media.changed\",\"active\":";
  msg += (active ? "true" : "false");
  msg += ",\"playing\":";
  msg += (playing ? "true" : "false");
  msg += ",\"title\":";
  append_json_escaped(title, &msg);
  msg += ",\"artist\":";
  append_json_escaped(artist, &msg);
  msg += ",\"album\":";
  append_json_escaped(album, &msg);
  msg += ",\"app_id\":";
  append_json_escaped(app_id, &msg);
  msg.push_back('}');
  for (auto& run : targets)
    run->write_line(msg);
}

std::vector<PluginUiSlotSpec> plugin_host_snapshot_ui_slots(
    const std::string& slot_filter) {
  std::lock_guard<std::mutex> lock(g_mu);
  std::vector<PluginUiSlotSpec> out;
  for (const auto& p : g_plugins) {
    if (p.state != PluginState::Running && p.state != PluginState::Starting)
      continue;
    for (const auto& s : p.owned_ui_slots) {
      if (!slot_filter.empty() && s.slot != slot_filter)
        continue;
      out.push_back(s);
    }
  }
  std::sort(out.begin(), out.end(),
            [](const PluginUiSlotSpec& a, const PluginUiSlotSpec& b) {
              if (a.slot != b.slot) return a.slot < b.slot;
              if (a.order != b.order) return a.order < b.order;
              return a.key < b.key;
            });
  return out;
}

std::string plugin_host_ui_slots_json(const std::string& slot_filter) {
  return serialize_plugin_ui_slots_list_json(
      plugin_host_snapshot_ui_slots(slot_filter));
}

bool plugin_host_emit_ui_event(const std::string& plugin_id,
                               const std::string& slot,
                               const std::string& widget_id,
                               const std::string& event_type,
                               const std::string& value_json) {
  std::shared_ptr<PluginRun> run;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.manifest.id == plugin_id) {
        run = p.current_run;
        break;
      }
    }
  }
  if (!run)
    return false;
  std::string msg = "{\"type\":\"event\",\"event\":\"ui.event\",\"slot\":";
  append_json_escaped(slot, &msg);
  msg += ",\"widget_id\":";
  append_json_escaped(widget_id, &msg);
  msg += ",\"action\":";
  append_json_escaped(event_type, &msg);
  msg += ",\"value\":";
  msg += (value_json.empty() ? "null" : value_json);
  msg.push_back('}');
  return run->write_line(msg);
}

bool parse_plugin_search_results_json(
    const std::string& json_line,
    std::string* out_query,
    std::vector<PluginSearchItemSpec>* out_items) {
  if (out_query == nullptr || out_items == nullptr)
    return false;
  out_query->clear();
  out_items->clear();

  size_t pos = 0;
  skip_ws(json_line, &pos);
  if (pos >= json_line.size() || json_line[pos] != '{')
    return false;
  ++pos;

  bool saw_items = false;
  while (pos < json_line.size()) {
    skip_ws(json_line, &pos);
    if (pos >= json_line.size())
      return false;
    if (json_line[pos] == '}') {
      ++pos;
      return saw_items;
    }
    if (json_line[pos] == ',') {
      ++pos;
      continue;
    }
    std::string key;
    if (!parse_json_str(json_line, &pos, &key))
      return false;
    skip_ws(json_line, &pos);
    if (pos >= json_line.size() || json_line[pos] != ':')
      return false;
    ++pos;
    skip_ws(json_line, &pos);

    if (key == "query") {
      if (!parse_json_str(json_line, &pos, out_query))
        return false;
    } else if (key == "items") {
      if (pos >= json_line.size() || json_line[pos] != '[')
        return false;
      ++pos;
      saw_items = true;
      while (pos < json_line.size()) {
        skip_ws(json_line, &pos);
        if (pos >= json_line.size())
          return false;
        if (json_line[pos] == ']') {
          ++pos;
          break;
        }
        if (json_line[pos] == ',') {
          ++pos;
          continue;
        }
        if (json_line[pos] != '{')
          return false;
        ++pos;
        PluginSearchItemSpec item;
        while (pos < json_line.size()) {
          skip_ws(json_line, &pos);
          if (pos >= json_line.size())
            return false;
          if (json_line[pos] == '}') {
            ++pos;
            break;
          }
          if (json_line[pos] == ',') {
            ++pos;
            continue;
          }
          std::string ik;
          if (!parse_json_str(json_line, &pos, &ik))
            return false;
          skip_ws(json_line, &pos);
          if (pos >= json_line.size() || json_line[pos] != ':')
            return false;
          ++pos;
          skip_ws(json_line, &pos);
          if (ik == "id" || ik == "item_id") {
            if (!parse_json_str(json_line, &pos, &item.item_id))
              return false;
          } else if (ik == "title") {
            if (!parse_json_str(json_line, &pos, &item.title))
              return false;
          } else if (ik == "subtitle") {
            if (!parse_json_str(json_line, &pos, &item.subtitle))
              return false;
          } else if (ik == "icon") {
            if (!parse_json_str(json_line, &pos, &item.icon))
              return false;
          } else if (ik == "keywords") {
            if (!parse_json_str(json_line, &pos, &item.keywords))
              return false;
          } else if (ik == "priority" || ik == "score") {
            if (!parse_json_int(json_line, &pos, &item.priority))
              return false;
          } else {
            if (!skip_val(json_line, &pos))
              return false;
          }
        }
        if (!item.item_id.empty() && !item.title.empty() &&
            out_items->size() < 32) {
          if (item.icon.empty())
            item.icon = "application-x-addon-symbolic";
          out_items->push_back(std::move(item));
        }
      }
    } else {
      if (!skip_val(json_line, &pos))
        return false;
    }
  }
  return false;
}

std::vector<PluginSearchItemSpec> plugin_host_snapshot_search_items() {
  std::lock_guard<std::mutex> lock(g_mu);
  std::vector<PluginSearchItemSpec> out;
  for (const auto& p : g_plugins) {
    if (p.state != PluginState::Running && p.state != PluginState::Starting)
      continue;
    for (const auto& item : p.owned_search_items)
      out.push_back(item);
  }
  (void)current_locale();
  for (auto& item : out) {
    item.title = i18n::resolve_text_tokens(item.title);
    item.subtitle = i18n::resolve_text_tokens(item.subtitle);
  }
  std::sort(out.begin(), out.end(),
            [](const PluginSearchItemSpec& a, const PluginSearchItemSpec& b) {
              if (a.priority != b.priority) return a.priority > b.priority;
              return a.title < b.title;
            });
  return out;
}

std::vector<PluginSearchItemSpec> plugin_host_snapshot_dynamic_search_items(
    const std::string& query) {
  std::lock_guard<std::mutex> lock(g_mu);
  std::vector<PluginSearchItemSpec> out;
  if (query.empty())
    return out;
  for (const auto& p : g_plugins) {
    if (p.state != PluginState::Running && p.state != PluginState::Starting)
      continue;
    if (p.dynamic_search_items.empty())
      continue;
    if (!p.dynamic_search_query.empty() && p.dynamic_search_query != query)
      continue;
    for (const auto& item : p.dynamic_search_items)
      out.push_back(item);
  }
  (void)current_locale();
  for (auto& item : out) {
    item.title = i18n::resolve_text_tokens(item.title);
    item.subtitle = i18n::resolve_text_tokens(item.subtitle);
  }
  std::sort(out.begin(), out.end(),
            [](const PluginSearchItemSpec& a, const PluginSearchItemSpec& b) {
              if (a.priority != b.priority) return a.priority > b.priority;
              return a.title < b.title;
            });
  return out;
}

void plugin_host_emit_search_activate(const std::string& plugin_id,
                                      const std::string& item_id) {
  std::shared_ptr<PluginRun> run;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.manifest.id == plugin_id) {
        run = p.current_run;
        break;
      }
    }
  }
  if (!run)
    return;
  std::string msg = "{\"type\":\"event\",\"event\":\"search.activate\",\"item_id\":";
  append_json_escaped(item_id, &msg);
  msg.push_back('}');
  run->write_line(msg);
}

std::vector<PluginContextActionSpec> plugin_host_get_context_actions(
    const std::string& slot,
    const std::string& app_id,
    const std::string& app_name) {
  auto lower_copy = [](const std::string& s) {
    std::string r = s;
    for (char& c : r)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return r;
  };
  const std::string id_l = lower_copy(app_id);
  const std::string name_l = lower_copy(app_name);

  std::lock_guard<std::mutex> lock(g_mu);
  std::vector<PluginContextActionSpec> out;
  for (const auto& p : g_plugins) {
    if (p.state != PluginState::Running && p.state != PluginState::Starting)
      continue;
    for (const auto& act : p.owned_context_actions) {
      if (act.slot != slot)
        continue;
      if (!act.app_filter.empty()) {
        const std::string f = lower_copy(act.app_filter);
        if (id_l.find(f) == std::string::npos &&
            name_l.find(f) == std::string::npos) {
          continue;
        }
      }
      PluginContextActionSpec resolved = act;
      (void)current_locale();
      resolved.title = i18n::resolve_text_tokens(act.title);
      out.push_back(std::move(resolved));
    }
  }
  return out;
}

void plugin_host_emit_context_action(const std::string& plugin_id,
                                     const std::string& slot,
                                     const std::string& action_id,
                                     const std::string& app_id,
                                     const std::string& app_name) {
  std::shared_ptr<PluginRun> run;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.manifest.id == plugin_id) {
        run = p.current_run;
        break;
      }
    }
  }
  if (!run)
    return;
  std::string msg =
      "{\"type\":\"event\",\"event\":\"context_menu.activate\",\"slot\":";
  append_json_escaped(slot, &msg);
  msg += ",\"action_id\":";
  append_json_escaped(action_id, &msg);
  msg += ",\"app_id\":";
  append_json_escaped(app_id, &msg);
  msg += ",\"app_name\":";
  append_json_escaped(app_name, &msg);
  msg.push_back('}');
  run->write_line(msg);
}

std::vector<std::string> plugin_host_get_recent_logs(
    const std::string& plugin_id) {
  std::lock_guard<std::mutex> lock(g_mu);
  for (const auto& p : g_plugins) {
    if (p.manifest.id == plugin_id) {
      return std::vector<std::string>(p.recent_logs.begin(),
                                      p.recent_logs.end());
    }
  }
  return {};
}

void plugin_host_append_recent_log(const std::string& plugin_id,
                                   const std::string& line) {
  if (plugin_id.empty() || line.empty())
    return;
  std::lock_guard<std::mutex> lock(g_mu);
  for (auto& p : g_plugins) {
    if (p.manifest.id == plugin_id) {
      append_recent_plugin_log_locked(&p, line);
      break;
    }
  }
}

bool plugin_host_is_process_in_any_plugin_job(HANDLE hproc,
                                              DWORD pid,
                                              std::string* out_plugin_id) {
  std::vector<std::pair<std::string, std::shared_ptr<PluginRun>>> runs;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& p : g_plugins) {
      if (p.current_run)
        runs.emplace_back(p.manifest.id, p.current_run);
      else if (pid != 0 && p.pid == pid) {
        if (out_plugin_id) *out_plugin_id = p.manifest.id;
        return true;
      }
    }
  }
  for (const auto& kv : runs) {
    if (pid != 0 && kv.second->pid == pid) {
      if (out_plugin_id) *out_plugin_id = kv.first;
      return true;
    }
    if (hproc != nullptr) {
      std::lock_guard<std::mutex> jlock(kv.second->job_mutex);
      if (kv.second->hJob != nullptr) {
        BOOL in_job = FALSE;
        if (IsProcessInJob(hproc, kv.second->hJob, &in_job) && in_job) {
          if (out_plugin_id) *out_plugin_id = kv.first;
          return true;
        }
      }
    }
  }
  return false;
}

}  // namespace winome
