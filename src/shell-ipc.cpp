// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Bidirectional Named Pipe IPC server and JSON dispatcher for WINOME shell.

#include "shell-ipc.h"

#include "app-index.h"
#include "clock-format.h"
#include "config.h"
#include "debug-runtime.h"
#include "dev-modules.h"
#include "hotkeys.h"
#include "json-lite.h"
#include "perf-metrics.h"
#include "plugin-host.h"
#include "run-dialog.h"
#include "systray.h"
#include "winome-version.h"
#include "worker-supervisor.h"

#include <windows.h>
#include <sddl.h>
#include <glib.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace winome {
namespace {

constexpr size_t kMaxIpcPayloadBytes = 262144;
constexpr size_t kMaxShellEventRing = 64;

std::mutex g_shell_event_mu;
std::vector<ShellIpcEvent> g_shell_events;
std::atomic<uint64_t> g_shell_event_seq{0};
std::atomic<uint64_t> g_shell_config_rev{0};
std::atomic<uint64_t> g_shell_plugins_rev{0};
std::atomic<uint64_t> g_shell_ui_slots_rev{0};
std::atomic<uint64_t> g_shell_theme_rev{0};

void append_json_escaped(const std::string& s, std::string* out) {
  winome::append_json_quoted(s, out);
}

void skip_ws(const std::string& s, size_t* pos) {
  while (*pos < s.size() &&
         std::isspace(static_cast<unsigned char>(s[*pos]))) {
    ++(*pos);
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
         !std::isspace(static_cast<unsigned char>(s[*pos]))) {
    ++(*pos);
  }
  return true;
}

struct ParsedRequest {
  std::string cmd;
  std::string page;
  std::string title;
  std::string body;
  std::string app;
  std::string name;
  std::string slot;
  std::string widget_id;
  std::string value;
  std::string value_json;
  std::string tag;
  std::string action;
  std::string steps;
  std::string preset;
  std::string op;
  std::map<std::string, std::string> args;
  std::vector<DevOpRequest> batch_ops;
  std::string batch_ops_shorthand;
  bool capture_logs = false;
  bool stop_on_error = false;
  bool summary_only = false;
  bool has_value = false;
  bool has_index = false;
  bool has_wait_ms = false;
  bool has_gap_ms = false;
  bool has_settle_ms = false;
  bool has_repeat = false;
  int index = -1;
  int count = 0;
  int wait_ms = 450;
  int gap_ms = -1;
  int settle_ms = 500;
  int repeat = 1;
};

bool parse_json_scalar_as_string(const std::string& s, size_t* pos, std::string* out) {
  skip_ws(s, pos);
  if (*pos >= s.size())
    return false;
  if (s[*pos] == '"')
    return parse_json_str(s, pos, out);
  if (s.compare(*pos, 4, "true") == 0) {
    *pos += 4;
    *out = "true";
    return true;
  }
  if (s.compare(*pos, 5, "false") == 0) {
    *pos += 5;
    *out = "false";
    return true;
  }
  size_t start = *pos;
  if (s[*pos] == '-' || s[*pos] == '+')
    ++(*pos);
  size_t digits = *pos;
  while (*pos < s.size() &&
         (std::isdigit(static_cast<unsigned char>(s[*pos])) || s[*pos] == '.')) {
    ++(*pos);
  }
  if (*pos == digits)
    return false;
  *out = s.substr(start, *pos - start);
  return true;
}

bool parse_json_string_map(const std::string& s,
                           size_t* pos,
                           std::map<std::string, std::string>* out) {
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '{')
    return false;
  ++(*pos);
  skip_ws(s, pos);
  if (*pos < s.size() && s[*pos] == '}') {
    ++(*pos);
    return true;
  }
  for (;;) {
    std::string k;
    if (!parse_json_str(s, pos, &k))
      return false;
    skip_ws(s, pos);
    if (*pos >= s.size() || s[*pos] != ':')
      return false;
    ++(*pos);
    std::string v;
    if (!parse_json_scalar_as_string(s, pos, &v))
      return false;
    (*out)[std::move(k)] = std::move(v);
    skip_ws(s, pos);
    if (*pos < s.size() && s[*pos] == ',') {
      ++(*pos);
      continue;
    }
    if (*pos < s.size() && s[*pos] == '}') {
      ++(*pos);
      return true;
    }
    return false;
  }
}

bool parse_json_dev_ops_array(const std::string& s,
                              size_t* pos,
                              std::vector<DevOpRequest>* out) {
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '[')
    return false;
  ++(*pos);
  skip_ws(s, pos);
  if (*pos < s.size() && s[*pos] == ']') {
    ++(*pos);
    return true;
  }
  for (;;) {
    skip_ws(s, pos);
    if (*pos >= s.size())
      return false;
    DevOpRequest item;
    if (s[*pos] == '"') {
      std::string sh;
      if (!parse_json_str(s, pos, &sh))
        return false;
      if (!dev_parse_op_shorthand(sh, &item))
        return false;
    } else if (s[*pos] == '{') {
      ++(*pos);
      skip_ws(s, pos);
      while (*pos < s.size() && s[*pos] != '}') {
        std::string k;
        if (!parse_json_str(s, pos, &k))
          return false;
        skip_ws(s, pos);
        if (*pos >= s.size() || s[*pos] != ':')
          return false;
        ++(*pos);
        if (k == "op") {
          if (!parse_json_str(s, pos, &item.op))
            return false;
        } else if (k == "args") {
          if (!parse_json_string_map(s, pos, &item.args))
            return false;
        } else {
          std::string v;
          if (parse_json_scalar_as_string(s, pos, &v))
            item.args[std::move(k)] = std::move(v);
          else if (!skip_val(s, pos))
            return false;
        }
        skip_ws(s, pos);
        if (*pos < s.size() && s[*pos] == ',')
          ++(*pos);
      }
      if (*pos >= s.size() || s[*pos] != '}')
        return false;
      ++(*pos);
    } else {
      return false;
    }
    if (!item.op.empty())
      out->push_back(std::move(item));
    skip_ws(s, pos);
    if (*pos < s.size() && s[*pos] == ',') {
      ++(*pos);
      continue;
    }
    if (*pos < s.size() && s[*pos] == ']') {
      ++(*pos);
      return true;
    }
    return false;
  }
}

bool parse_flat_request(const std::string& json, ParsedRequest* out) {
  if (out == nullptr)
    return false;
  *out = ParsedRequest{};
  size_t pos = 0;
  skip_ws(json, &pos);
  if (pos >= json.size() || json[pos] != '{')
    return false;
  ++pos;
  skip_ws(json, &pos);
  if (pos < json.size() && json[pos] == '}')
    return true;

  for (;;) {
    std::string key;
    if (!parse_json_str(json, &pos, &key))
      return false;
    skip_ws(json, &pos);
    if (pos >= json.size() || json[pos] != ':')
      return false;
    ++pos;

    bool ok = true;
    if (key == "cmd") {
      ok = parse_json_str(json, &pos, &out->cmd);
    } else if (key == "page") {
      ok = parse_json_str(json, &pos, &out->page);
    } else if (key == "title") {
      ok = parse_json_str(json, &pos, &out->title);
    } else if (key == "body") {
      ok = parse_json_str(json, &pos, &out->body);
    } else if (key == "app") {
      ok = parse_json_str(json, &pos, &out->app);
    } else if (key == "name") {
      ok = parse_json_str(json, &pos, &out->name);
    } else if (key == "slot") {
      ok = parse_json_str(json, &pos, &out->slot);
    } else if (key == "widget_id") {
      ok = parse_json_str(json, &pos, &out->widget_id);
    } else if (key == "value_json") {
      ok = parse_json_str(json, &pos, &out->value_json);
    } else if (key == "tag") {
      ok = parse_json_str(json, &pos, &out->tag);
    } else if (key == "action") {
      ok = parse_json_str(json, &pos, &out->action);
    } else if (key == "steps") {
      ok = parse_json_str(json, &pos, &out->steps);
    } else if (key == "preset") {
      ok = parse_json_str(json, &pos, &out->preset);
    } else if (key == "op") {
      ok = parse_json_str(json, &pos, &out->op);
    } else if (key == "args") {
      ok = parse_json_string_map(json, &pos, &out->args);
    } else if (key == "ops") {
      skip_ws(json, &pos);
      if (pos < json.size() && json[pos] == '[')
        ok = parse_json_dev_ops_array(json, &pos, &out->batch_ops);
      else
        ok = parse_json_str(json, &pos, &out->batch_ops_shorthand);
    } else if (key == "capture_logs") {
      std::string b;
      ok = parse_json_scalar_as_string(json, &pos, &b);
      out->capture_logs = (b == "true" || b == "1");
    } else if (key == "stop_on_error") {
      std::string b;
      ok = parse_json_scalar_as_string(json, &pos, &b);
      out->stop_on_error = (b == "true" || b == "1");
    } else if (key == "summary_only") {
      std::string b;
      ok = parse_json_scalar_as_string(json, &pos, &b);
      out->summary_only = (b == "true" || b == "1");
    } else if (key == "value") {
      ok = parse_json_scalar_as_string(json, &pos, &out->value);
      out->has_value = ok;
    } else if (key == "index") {
      ok = parse_json_int(json, &pos, &out->index);
      out->has_index = ok;
    } else if (key == "count") {
      ok = parse_json_int(json, &pos, &out->count);
    } else if (key == "wait_ms") {
      ok = parse_json_int(json, &pos, &out->wait_ms);
      out->has_wait_ms = ok;
    } else if (key == "gap_ms") {
      ok = parse_json_int(json, &pos, &out->gap_ms);
      out->has_gap_ms = ok;
    } else if (key == "settle_ms") {
      ok = parse_json_int(json, &pos, &out->settle_ms);
      out->has_settle_ms = ok;
    } else if (key == "repeat") {
      ok = parse_json_int(json, &pos, &out->repeat);
      out->has_repeat = ok;
    } else {
      ok = skip_val(json, &pos);
    }
    if (!ok)
      return false;

    skip_ws(json, &pos);
    if (pos < json.size() && json[pos] == ',') {
      ++pos;
      continue;
    }
    if (pos < json.size() && json[pos] == '}') {
      return true;
    }
    return false;
  }
}

std::string json_error(const std::string& msg) {
  std::string out = "{\"ok\":false,\"error\":";
  append_json_escaped(msg, &out);
  out += "}";
  return out;
}

std::string format_guid_string(const GUID& g) {
  char buf[48];
  std::snprintf(buf, sizeof(buf),
                "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                static_cast<unsigned long>(g.Data1), g.Data2, g.Data3,
                g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
                g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
  return buf;
}

std::string build_status_json(const IpcCallbacks& cbs) {
  const StartupTimings st = perf_get_startup_timings();
  const ProcessTelemetry tel = perf_sample_process_telemetry();
  const FrameTimeTracker::Stats frames = perf_get_overview_frame_stats();
  const auto caps = capability_snapshot_all();
  const vd::DesktopSnapshot ds = vd::cached_snapshot();
  const bool ov_open = cbs.overview_is_open ? cbs.overview_is_open() : false;
  const DebugFlags df = debug_get_flags();

  char num[256];
  std::string out = std::string("{\"ok\":true,\"result\":{\"version\":\"") +
                    WINOME_VERSION + "\",";
  const unsigned long shell_pid = static_cast<unsigned long>(GetCurrentProcessId());
  const unsigned long wd_pid =
      static_cast<unsigned long>(cbs.watchdog_pid ? cbs.watchdog_pid() : 0UL);
  std::snprintf(num, sizeof(num), "\"pid\":%lu,\"watchdog_pid\":%lu,",
                shell_pid, wd_pid);
  out += num;
  out += ov_open ? "\"overview_open\":true," : "\"overview_open\":false,";
  out += is_safe_mode() ? "\"safe_mode\":true," : "\"safe_mode\":false,";
  out += get_config().developer_mode ? "\"developer_mode\":true,"
                                     : "\"developer_mode\":false,";
  out += "\"log_seq\":" + std::to_string(debug_latest_log_seq()) + ",";
  out += "\"debug_flags\":" + debug_flags_to_json(df) + ",";

  std::snprintf(num, sizeof(num),
                "\"desktops\":{\"valid\":%s,\"count\":%d,\"active\":%d},",
                ds.valid ? "true" : "false", ds.count, ds.active_index);
  out += num;

  std::snprintf(
      num, sizeof(num),
      "\"startup\":{\"total_ms\":%.1f,\"fontmap_ms\":%.1f,\"panel_ms\":%.1f,"
      "\"overview_init_ms\":%.1f,\"ipc_ms\":%.1f,"
      "\"fonts_loaded_files\":%d,\"fonts_family_count\":%d},",
      st.total_startup_ms, st.fontmap_ms, st.panel_ms, st.overview_init_ms,
      st.ipc_ms, st.fonts_loaded_files, st.fonts_family_count);
  out += num;

  std::snprintf(
      num, sizeof(num),
      "\"telemetry\":{\"working_set_bytes\":%llu,\"private_bytes\":%llu,"
      "\"gdi_objects\":%lu,\"user_objects\":%lu},",
      static_cast<unsigned long long>(tel.working_set_bytes),
      static_cast<unsigned long long>(tel.private_bytes),
      static_cast<unsigned long>(tel.gdi_objects),
      static_cast<unsigned long>(tel.user_objects));
  out += num;

  std::snprintf(
      num, sizeof(num),
      "\"overview_frames\":{\"frames\":%llu,\"dropped\":%llu,"
      "\"avg_ms\":%.2f,\"p95_ms\":%.2f,\"max_ms\":%.2f,"
      "\"refresh_hz\":%.2f,\"budget_ms\":%.2f,\"drop_threshold_ms\":%.2f},",
      static_cast<unsigned long long>(frames.frames),
      static_cast<unsigned long long>(frames.dropped_frames),
      frames.avg_frame_ms, frames.p95_frame_ms, frames.max_frame_ms,
      frames.target_refresh_hz, frames.frame_budget_ms,
      frames.drop_threshold_ms);
  out += num;
  std::snprintf(num, sizeof(num), "\"config_generation\":%llu,",
                static_cast<unsigned long long>(config_generation()));
  out += num;
  out += "\"workers\":" + worker_supervisor_list_json() + ",";

  out += "\"capabilities\":[";
  for (size_t i = 0; i < caps.size(); ++i) {
    if (i > 0)
      out += ",";
    const CapabilityStatus& c = caps[i];
    out += "{\"name\":";
    append_json_escaped(c.name ? c.name : "", &out);
    out += ",\"state\":";
    append_json_escaped(capability_state_label(c.state), &out);
    std::snprintf(num, sizeof(num), ",\"failures\":%lu,\"detail\":",
                  static_cast<unsigned long>(c.failure_count));
    out += num;
    append_json_escaped(c.detail, &out);
    out += "}";
  }
  out += "]}}";
  return out;
}

struct ServerState {
  std::mutex mu;
  IpcCallbacks cbs;
  std::thread thread;
  HANDLE stop_event = nullptr;
  HANDLE ready_event = nullptr;
  std::atomic<bool> running{false};
};

ServerState g_ipc;

bool read_pipe_message(HANDLE pipe, HANDLE stop_event, std::string* out) {
  out->clear();
  HANDLE read_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (read_ev == nullptr)
    return false;

  char buf[4096];
  bool done = false;
  while (!done && out->size() < kMaxIpcPayloadBytes) {
    ResetEvent(read_ev);
    OVERLAPPED ov{};
    ov.hEvent = read_ev;
    DWORD got = 0;
    BOOL ok = ReadFile(pipe, buf, sizeof(buf), &got, &ov);
    if (!ok) {
      DWORD err = GetLastError();
      if (err == ERROR_IO_PENDING) {
        HANDLE waits[2] = {read_ev, stop_event};
        DWORD w = WaitForMultipleObjects(2, waits, FALSE, 2000);
        if (w != WAIT_OBJECT_0) {
          // ALWAYS wait for cancelled overlapped I/O to settle before stack
          // `ov` / `buf` unwind and `read_ev` is closed.
          CancelIoEx(pipe, &ov);
          if (!GetOverlappedResult(pipe, &ov, &got, TRUE)) {
            CloseHandle(read_ev);
            return false;
          }
        } else if (!GetOverlappedResult(pipe, &ov, &got, FALSE)) {
          err = GetLastError();
          if (err == ERROR_BROKEN_PIPE)
            break;
          CloseHandle(read_ev);
          return !out->empty();
        }
      } else if (err == ERROR_BROKEN_PIPE) {
        break;
      } else {
        CloseHandle(read_ev);
        return false;
      }
    }
    if (got == 0)
      break;
    for (DWORD i = 0; i < got; ++i) {
      if (buf[i] == '\n') {
        done = true;
        break;
      }
      out->push_back(buf[i]);
    }
  }
  CloseHandle(read_ev);
  return !out->empty();
}

void write_pipe_reply(HANDLE pipe, HANDLE stop_event, const std::string& payload) {
  // IPC replies are newline-delimited frames; sanitize any stray raw line
  // breaks so multi-line formatting never truncates a client read.
  std::string framed;
  framed.reserve(payload.size() + 1);
  for (char c : payload) {
    if (c == '\r')
      continue;
    framed.push_back(c == '\n' ? ' ' : c);
  }
  framed.push_back('\n');

  HANDLE write_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (write_ev == nullptr)
    return;
  size_t offset = 0;
  while (offset < framed.size()) {
    ResetEvent(write_ev);
    OVERLAPPED ov{};
    ov.hEvent = write_ev;
    const DWORD chunk = static_cast<DWORD>(
        std::min<size_t>(framed.size() - offset, 65536));
    DWORD written = 0;
    BOOL ok = WriteFile(pipe, framed.data() + offset, chunk, &written, &ov);
    if (!ok) {
      if (GetLastError() == ERROR_IO_PENDING) {
        HANDLE waits[2] = {write_ev, stop_event};
        const DWORD cnt = (stop_event != nullptr) ? 2 : 1;
        if (WaitForMultipleObjects(cnt, waits, FALSE, 5000) == WAIT_OBJECT_0) {
          if (!GetOverlappedResult(pipe, &ov, &written, FALSE) || written == 0)
            break;
        } else {
          CancelIoEx(pipe, &ov);
          if (!GetOverlappedResult(pipe, &ov, &written, TRUE) || written == 0)
            break;
        }
      } else {
        break;
      }
    }
    if (written == 0)
      break;
    offset += written;
  }
  CloseHandle(write_ev);
}

class PipeSecurity {
 public:
  PipeSecurity() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
      return;
    DWORD need = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &need);
    if (need > 0 && need < 4096) {
      std::vector<BYTE> buf(need);
      if (GetTokenInformation(tok, TokenUser, buf.data(), need, &need)) {
        auto* tu = reinterpret_cast<TOKEN_USER*>(buf.data());
        LPWSTR sid_str = nullptr;
        if (ConvertSidToStringSidW(tu->User.Sid, &sid_str) && sid_str != nullptr) {
          const std::wstring sddl = ipc_build_user_pipe_sddl(sid_str);
          if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                  sddl.c_str(), SDDL_REVISION_1, &sd_full_, nullptr)) {
            sa_full_.nLength = sizeof(sa_full_);
            sa_full_.lpSecurityDescriptor = sd_full_;
            sa_full_.bInheritHandle = FALSE;
          }
          const std::wstring dacl_only =
              std::wstring(L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;") + sid_str + L")";
          if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                  dacl_only.c_str(), SDDL_REVISION_1, &sd_dacl_, nullptr)) {
            sa_dacl_.nLength = sizeof(sa_dacl_);
            sa_dacl_.lpSecurityDescriptor = sd_dacl_;
            sa_dacl_.bInheritHandle = FALSE;
          }
          LocalFree(sid_str);
        }
      }
    }
    CloseHandle(tok);
  }

  ~PipeSecurity() {
    if (sd_full_ != nullptr)
      LocalFree(sd_full_);
    if (sd_dacl_ != nullptr)
      LocalFree(sd_dacl_);
  }

  LPSECURITY_ATTRIBUTES primary_sa() {
    if (sd_full_ != nullptr)
      return &sa_full_;
    if (sd_dacl_ != nullptr)
      return &sa_dacl_;
    return nullptr;
  }

  LPSECURITY_ATTRIBUTES fallback_sa() {
    if (sd_dacl_ != nullptr)
      return &sa_dacl_;
    return nullptr;
  }

 private:
  PSECURITY_DESCRIPTOR sd_full_ = nullptr;
  PSECURITY_DESCRIPTOR sd_dacl_ = nullptr;
  SECURITY_ATTRIBUTES sa_full_{};
  SECURITY_ATTRIBUTES sa_dacl_{};
};

std::wstring resolve_shell_pipe_name() {
  wchar_t env_buf[256] = {};
  const DWORD n = GetEnvironmentVariableW(L"WINOME_IPC_PIPE_NAME", env_buf, 256);
  if (n > 0 && n < 256)
    return std::wstring(env_buf, n);
  return std::wstring(kShellPipeName);
}

HANDLE create_pipe_instance(PipeSecurity* sec) {
  const std::wstring pipe_name = resolve_shell_pipe_name();
  auto make_pipe = [&pipe_name](LPSECURITY_ATTRIBUTES sa) {
    return CreateNamedPipeW(
        pipe_name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        4,
        65536,
        65536,
        1000,
        sa);
  };

  if (sec != nullptr && sec->primary_sa() != nullptr) {
    HANDLE h = make_pipe(sec->primary_sa());
    if (h != INVALID_HANDLE_VALUE)
      return h;
    if (sec->fallback_sa() != nullptr) {
      h = make_pipe(sec->fallback_sa());
      if (h != INVALID_HANDLE_VALUE)
        return h;
    }
  }
  return make_pipe(nullptr);
}

bool start_connect(HANDLE pipe, HANDLE ev, OVERLAPPED* ov, bool* out_pending) {
  ResetEvent(ev);
  *ov = OVERLAPPED{};
  ov->hEvent = ev;
  BOOL connected = ConnectNamedPipe(pipe, ov);
  if (connected) {
    *out_pending = false;
    return true;
  }
  const DWORD err = GetLastError();
  if (err == ERROR_IO_PENDING) {
    *out_pending = true;
    return true;
  }
  if (err == ERROR_PIPE_CONNECTED) {
    *out_pending = false;
    return true;
  }
  *out_pending = false;
  return false;
}

DWORD query_process_integrity_level(HANDLE hproc) {
  if (hproc == nullptr)
    return 0;
  HANDLE tok = nullptr;
  if (!OpenProcessToken(hproc, TOKEN_QUERY, &tok) || tok == nullptr)
    return 0;
  DWORD len = 0;
  GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &len);
  DWORD il = 0;
  if (len > 0 && len < 4096) {
    std::vector<BYTE> buf(len);
    if (GetTokenInformation(tok, TokenIntegrityLevel, buf.data(), len, &len)) {
      auto* til = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
      if (til->Label.Sid != nullptr && IsValidSid(til->Label.Sid)) {
        const UCHAR count = *GetSidSubAuthorityCount(til->Label.Sid);
        if (count > 0)
          il = *GetSidSubAuthority(til->Label.Sid, count - 1);
      }
    }
  }
  CloseHandle(tok);
  return il;
}

std::wstring expected_sibling_settings_exe_path() {
  wchar_t self_buf[MAX_PATH] = {};
  const DWORD n = GetModuleFileNameW(nullptr, self_buf, MAX_PATH);
  if (n == 0 || n >= MAX_PATH)
    return {};
  std::wstring p(self_buf, n);
  const size_t sl = p.find_last_of(L"\\/");
  if (sl == std::wstring::npos)
    return {};
  p.resize(sl);
  p += L"\\winome-settings.exe";
  return p;
}

IpcClientTrust query_pipe_client_trust(HANDLE pipe) {
  IpcClientTrust trust{};
  trust.server_il = query_process_integrity_level(GetCurrentProcess());
  trust.same_or_higher_il = false;
  trust.is_trusted_settings_app = false;

  ULONG pid = 0;
  if (!GetNamedPipeClientProcessId(pipe, &pid) || pid == 0)
    return trust;
  trust.client_pid = pid;
  if (pid == GetCurrentProcessId()) {
    trust.client_il = trust.server_il;
    trust.same_or_higher_il = true;
    return trust;
  }

  HANDLE hproc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (hproc == nullptr)
    return trust;

  // Kernel-backed Win32 Job Object fence: catches any plugin AND any child /
  // grandchild process spawned by a plugin (including winome-ctl.exe).
  if (plugin_host_is_process_in_any_plugin_job(hproc, pid, &trust.plugin_id)) {
    trust.is_plugin_process = true;
    trust.same_or_higher_il = false;
    trust.is_trusted_settings_app = false;
    CloseHandle(hproc);
    return trust;
  }

  trust.client_il = query_process_integrity_level(hproc);
  trust.same_or_higher_il =
      (trust.client_il != 0 && trust.client_il >= trust.server_il);

  wchar_t img_buf[1024] = {};
  DWORD img_len = 1024;
  if (QueryFullProcessImageNameW(hproc, 0, img_buf, &img_len) && img_len > 0) {
    const std::wstring expected = expected_sibling_settings_exe_path();
    if (!expected.empty() &&
        _wcsicmp(std::wstring(img_buf, img_len).c_str(), expected.c_str()) == 0) {
      trust.is_trusted_settings_app = true;
    }
  }
  CloseHandle(hproc);
  return trust;
}

struct PipeSlot {
  HANDLE pipe = INVALID_HANDLE_VALUE;
  HANDLE ev = nullptr;
  OVERLAPPED ov{};
  bool armed = false;
  bool pending = false;
};

void server_thread_main(HANDLE stop_ev, HANDLE ready_ev) {
  PipeSecurity pipe_sec;
  PipeSlot slots[2]{};
  slots[0].ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  slots[1].ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (slots[0].ev == nullptr || slots[1].ev == nullptr) {
    if (slots[0].ev != nullptr)
      CloseHandle(slots[0].ev);
    if (slots[1].ev != nullptr)
      CloseHandle(slots[1].ev);
    capability_set(SubsystemId::IpcServer, CapabilityState::Tripped,
                   "Failed to create IPC overlapped event");
    if (ready_ev != nullptr)
      SetEvent(ready_ev);
    return;
  }

  int cur_idx = 0;
  bool signaled_ready = false;

  while (g_ipc.running.load(std::memory_order_acquire)) {
    PipeSlot& s = slots[cur_idx];
    PipeSlot& next = slots[1 - cur_idx];

    if (s.pipe == INVALID_HANDLE_VALUE) {
      s.pipe = create_pipe_instance(&pipe_sec);
      s.armed = false;
      s.pending = false;
      if (s.pipe == INVALID_HANDLE_VALUE) {
        capability_record_failure(SubsystemId::IpcServer,
                                  "CreateNamedPipeW failed");
        if (WaitForSingleObject(stop_ev, 500) == WAIT_OBJECT_0)
          break;
        continue;
      }
    }

    if (!s.armed) {
      if (!start_connect(s.pipe, s.ev, &s.ov, &s.pending)) {
        CloseHandle(s.pipe);
        s.pipe = INVALID_HANDLE_VALUE;
        if (WaitForSingleObject(stop_ev, 50) == WAIT_OBJECT_0)
          break;
        continue;
      }
      s.armed = true;
    }

    capability_set(SubsystemId::IpcServer, CapabilityState::Active);
    if (!signaled_ready) {
      signaled_ready = true;
      if (ready_ev != nullptr)
        SetEvent(ready_ev);
    }

    if (s.pending) {
      HANDLE waits[2] = {s.ev, stop_ev};
      DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
      if (w != WAIT_OBJECT_0)
        break;
      DWORD dummy = 0;
      if (!GetOverlappedResult(s.pipe, &s.ov, &dummy, FALSE)) {
        CancelIoEx(s.pipe, &s.ov);
        GetOverlappedResult(s.pipe, &s.ov, &dummy, TRUE);
        CloseHandle(s.pipe);
        s.pipe = INVALID_HANDLE_VALUE;
        s.armed = false;
        s.pending = false;
        continue;
      }
    }

    if (!g_ipc.running.load(std::memory_order_acquire))
      break;

    // Pre-create and arm the standby listening instance at a stable OVERLAPPED
    // address BEFORE replying and disconnecting s.pipe, eliminating gaps.
    if (next.pipe == INVALID_HANDLE_VALUE) {
      next.pipe = create_pipe_instance(&pipe_sec);
      next.armed = false;
      next.pending = false;
      if (next.pipe != INVALID_HANDLE_VALUE) {
        if (start_connect(next.pipe, next.ev, &next.ov, &next.pending)) {
          next.armed = true;
        } else {
          CloseHandle(next.pipe);
          next.pipe = INVALID_HANDLE_VALUE;
        }
      }
    }

    std::string req;
    if (read_pipe_message(s.pipe, stop_ev, &req)) {
      IpcCallbacks cbs_copy;
      {
        std::lock_guard<std::mutex> lock(g_ipc.mu);
        cbs_copy = g_ipc.cbs;
      }
      IpcClientTrust client_trust = query_pipe_client_trust(s.pipe);
      std::string reply;
      try {
        reply = ipc_dispatch_request_json(req, cbs_copy, &client_trust);
      } catch (const std::exception& ex) {
        reply = json_error(std::string("ipc_exception: ") + ex.what());
      } catch (...) {
        reply = json_error("ipc_exception");
      }
      write_pipe_reply(s.pipe, stop_ev, reply);
      // Bounded graceful drain: wait up to 300ms for the client to finish
      // reading and close its handle before DisconnectNamedPipe discards any
      // unread bytes from the kernel pipe buffer (avoids both data loss and
      // unbounded FlushFileBuffers stalls from hung clients).
      char eof_byte = 0;
      OVERLAPPED drain_ov{};
      ResetEvent(s.ev);
      drain_ov.hEvent = s.ev;
      DWORD got_eof = 0;
      if (!ReadFile(s.pipe, &eof_byte, 1, &got_eof, &drain_ov) &&
          GetLastError() == ERROR_IO_PENDING) {
        HANDLE waits[2] = {s.ev, stop_ev};
        if (WaitForMultipleObjects(2, waits, FALSE, 300) != WAIT_OBJECT_0) {
          CancelIoEx(s.pipe, &drain_ov);
          GetOverlappedResult(s.pipe, &drain_ov, &got_eof, TRUE);
        } else {
          GetOverlappedResult(s.pipe, &drain_ov, &got_eof, FALSE);
        }
      }
    }
    DisconnectNamedPipe(s.pipe);
    CloseHandle(s.pipe);
    s.pipe = INVALID_HANDLE_VALUE;
    s.armed = false;
    s.pending = false;

    cur_idx = 1 - cur_idx;
  }

  for (PipeSlot& slot : slots) {
    if (slot.pipe != INVALID_HANDLE_VALUE) {
      CancelIoEx(slot.pipe, nullptr);
      if (slot.pending) {
        DWORD dummy = 0;
        GetOverlappedResult(slot.pipe, &slot.ov, &dummy, TRUE);
      }
      DisconnectNamedPipe(slot.pipe);
      CloseHandle(slot.pipe);
      slot.pipe = INVALID_HANDLE_VALUE;
    }
    if (slot.ev != nullptr)
      CloseHandle(slot.ev);
  }
}

bool find_subsystem_by_name(const std::string& name, SubsystemId* out_id) {
  if (out_id == nullptr || name.empty())
    return false;
  for (size_t i = 0; i < static_cast<size_t>(SubsystemId::Count); ++i) {
    auto id = static_cast<SubsystemId>(i);
    const char* sname = capability_name(id);
    if (sname != nullptr && _stricmp(sname, name.c_str()) == 0) {
      *out_id = id;
      return true;
    }
  }
  return false;
}

bool apply_config_kv_default(const std::string& key, const std::string& val) {
  auto parse_bool_str = [&](bool* b) {
    if (val == "true" || val == "1" || val == "on") {
      *b = true;
      return true;
    }
    if (val == "false" || val == "0" || val == "off") {
      *b = false;
      return true;
    }
    return false;
  };

  WinomeConfig cfg = get_config();
  bool ok = false;
  if (key == "developer_mode")
    ok = parse_bool_str(&cfg.developer_mode);
  else if (key == "hot_corner_enabled")
    ok = parse_bool_str(&cfg.hot_corner_enabled);
  else if (key == "win_key_overview")
    ok = parse_bool_str(&cfg.win_key_overview);
  else if (key == "start_in_overview")
    ok = parse_bool_str(&cfg.start_in_overview);
  else if (key == "auto_elevate")
    ok = parse_bool_str(&cfg.auto_elevate);
  else if (key == "deelevate_launched_apps")
    ok = parse_bool_str(&cfg.deelevate_launched_apps);
  else if (key == "overview_window_blacklist")
    ok = parse_bool_str(&cfg.overview_window_blacklist);
  else if (key == "dash_isolate_workspaces")
    ok = parse_bool_str(&cfg.dash_isolate_workspaces);
  else if (key == "multi_monitor_panels")
    ok = parse_bool_str(&cfg.multi_monitor_panels);
  else if (key == "multi_monitor_overview_linked")
    ok = parse_bool_str(&cfg.multi_monitor_overview_linked);
  else if (key == "sync_windows_primary_display")
    ok = parse_bool_str(&cfg.sync_windows_primary_display);
  else if (key == "end_session_confirm")
    ok = parse_bool_str(&cfg.end_session_confirm);
  else if (key == "unify_dark_titlebars")
    ok = parse_bool_str(&cfg.unify_dark_titlebars);
  else if (key == "unify_rounded_corners")
    ok = parse_bool_str(&cfg.unify_rounded_corners);
  else if (key == "follow_windows_accent")
    ok = parse_bool_str(&cfg.follow_windows_accent);
  else if (key == "shell_theme_mode") {
    if (val == "dark" || val == "light" || val == "auto") {
      cfg.shell_theme_mode = val;
      ok = true;
    }
  } else if (key == "tray_location") {
    if (val == "panel" || val == "quick_settings") {
      cfg.tray_location = val;
      ok = true;
    }
  } else if (key == "clock_show_date")
    ok = parse_bool_str(&cfg.clock_show_date);
  else if (key == "clock_show_weekday")
    ok = parse_bool_str(&cfg.clock_show_weekday);
  else if (key == "clock_show_seconds")
    ok = parse_bool_str(&cfg.clock_show_seconds);
  else if (key == "show_battery_percentage")
    ok = parse_bool_str(&cfg.show_battery_percentage);
  else if (key == "auto_time_sync")
    ok = parse_bool_str(&cfg.auto_time_sync);
  else if (key == "custom_win_x_menu")
    ok = parse_bool_str(&cfg.custom_win_x_menu);
  else if (key == "show_app_unread_badges")
    ok = parse_bool_str(&cfg.show_app_unread_badges);
  else if (key == "parse_title_unread_badges")
    ok = parse_bool_str(&cfg.parse_title_unread_badges);
  else if (key == "show_ime_indicator")
    ok = parse_bool_str(&cfg.show_ime_indicator);
  else if (key == "touch_gestures_enabled")
    ok = parse_bool_str(&cfg.touch_gestures_enabled);
  else if (key == "allow_windows_snap_bar")
    ok = parse_bool_str(&cfg.allow_windows_snap_bar);
  else if (key == "game_quiet_mode")
    ok = parse_bool_str(&cfg.game_quiet_mode);
  else if (key == "hot_corner_cooldown_ms") {
    cfg.hot_corner_cooldown_ms = std::atoi(val.c_str());
    ok = true;
  } else if (key == "language") {
    cfg.language = val;
    ok = true;
  } else if (key == "clock_format") {
    cfg.clock_format = val;
    ok = true;
  } else if (key == "clock_date_format") {
    cfg.clock_date_format = sanitize_clock_date_format(val);
    ok = true;
  } else if (key == "custom_shortcuts") {
    cfg.custom_shortcuts = decode_custom_shortcuts_kv(val);
    ok = true;
  } else if (key == "live_wallpaper_mode") {
    cfg.live_wallpaper_mode = val;
    ok = true;
  } else if (key == "multi_monitor_workspace_mode") {
    cfg.multi_monitor_workspace_mode = val;
    ok = true;
  } else if (key == "font_profile") {
    cfg.font_profile = val;
    ok = true;
  }
  if (!ok)
    return false;
  update_config(cfg);
  return true;
}

}  // namespace

bool ipc_expand_dev_test_steps(const std::string& steps_csv,
                               const std::string& preset,
                               int gap_ms,
                               std::vector<std::string>* out_steps,
                               std::string* out_err) {
  if (out_steps == nullptr)
    return false;
  out_steps->clear();
  if (out_err != nullptr)
    out_err->clear();

  if (!steps_csv.empty()) {
    size_t pos = 0;
    while (pos < steps_csv.size()) {
      size_t comma = steps_csv.find(',', pos);
      const size_t end = (comma == std::string::npos) ? steps_csv.size() : comma;
      size_t s = pos;
      while (s < end && std::isspace(static_cast<unsigned char>(steps_csv[s]))) ++s;
      size_t e = end;
      while (e > s && std::isspace(static_cast<unsigned char>(steps_csv[e - 1]))) --e;
      if (e > s)
        out_steps->push_back(steps_csv.substr(s, e - s));
      if (comma == std::string::npos)
        break;
      pos = comma + 1;
    }
    if (out_steps->empty()) {
      if (out_err != nullptr)
        *out_err = "empty steps list";
      return false;
    }
    return true;
  }

  if (preset == "slow-double-win") {
    const int g = std::clamp(gap_ms >= 0 ? gap_ms : 380, 20, 5000);
    *out_steps = {"win_tap_os", "sleep:" + std::to_string(g), "win_tap_os"};
    return true;
  }
  if (preset == "slow-double-win-internal") {
    const int g = std::clamp(gap_ms >= 0 ? gap_ms : 380, 20, 5000);
    *out_steps = {"win_tap", "sleep:" + std::to_string(g), "win_tap"};
    return true;
  }
  if (preset == "fast-double-win") {
    const int g = std::clamp(gap_ms >= 0 ? gap_ms : 120, 20, 5000);
    *out_steps = {"win_tap_os", "sleep:" + std::to_string(g), "win_tap_os"};
    return true;
  }
  if (preset == "overview-cycle") {
    const int g = std::clamp(gap_ms >= 0 ? gap_ms : 500, 50, 5000);
    *out_steps = {"win_tap_os", "sleep:" + std::to_string(g), "win_tap_os"};
    return true;
  }
  if (preset == "overview-bench") {
    const int g = std::clamp(gap_ms >= 0 ? gap_ms : 450, 50, 5000);
    // Win -> WINDOW_PICKER -> Win -> APP_GRID -> Esc -> WINDOW_PICKER -> Esc -> HIDDEN
    // Ensures multi-repeat runs always end cleanly closed without phase inversion.
    *out_steps = {"win_tap_os", "sleep:" + std::to_string(g),
                  "win_tap_os", "sleep:" + std::to_string(g),
                  "esc_os",     "sleep:" + std::to_string(g),
                  "esc_os"};
    return true;
  }

  if (out_err != nullptr) {
    *out_err = preset.empty()
                   ? "test.run requires steps or preset"
                   : ("unknown test preset: " + preset);
  }
  return false;
}

std::wstring ipc_build_user_pipe_sddl(const wchar_t* user_sid_str) {
  if (user_sid_str == nullptr || user_sid_str[0] == L'\0')
    return {};
  std::wstring sddl = L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;IU)(A;;GA;;;";
  sddl += user_sid_str;
  sddl += L")S:(ML;;NW;;;ME)";
  return sddl;
}

bool ipc_is_privileged_config_key(const std::string& key) {
  return key == "developer_mode" ||
         key == "deelevate_launched_apps" ||
         key == "auto_elevate";
}

std::string ipc_dispatch_request_json(const std::string& req_json,
                                      const IpcCallbacks& cbs,
                                      const IpcClientTrust* trust) {
  const bool caller_is_plugin =
      (trust != nullptr && trust->is_plugin_process);
  const bool caller_same_or_higher_il =
      caller_is_plugin ? false
                       : ((trust == nullptr) ? true : trust->same_or_higher_il);
  const bool caller_can_admin_settings =
      !caller_is_plugin &&
      (caller_same_or_higher_il ||
       (trust != nullptr && trust->is_trusted_settings_app));

  ParsedRequest req;
  if (!parse_flat_request(req_json, &req) || req.cmd.empty())
    return json_error("invalid JSON request or missing cmd");

  // Kernel Job-Object fence: plugins and their spawned children (e.g. winome-ctl)
  // MUST NEVER bypass plugin-host ACLs via WINOME_Shell_IPC!
  if (caller_is_plugin && req.cmd != "ping" && req.cmd != "status") {
    const std::string warn =
        "[security] blocked direct ctl IPC bypass (cmd=" + req.cmd +
        "); plugins must use stdio protocol";
    if (!trust->plugin_id.empty()) {
      debug_append_log(("plugin:" + trust->plugin_id).c_str(), warn);
      plugin_host_append_recent_log(trust->plugin_id, warn);
    }
    return json_error(
        "plugin_ipc_bypass_denied: plugins and child processes must use stdio protocol");
  }

  if (debug_get_flags().ipc_trace && req.cmd != "logs.tail")
    debug_append_log("ipc", std::string("[ipc] cmd=") + req.cmd);

  if (req.cmd == "ping") {
    return std::string("{\"ok\":true,\"result\":{\"pong\":true,\"version\":\"") +
           WINOME_VERSION + "\"}}";
  }
  if (req.cmd == "status") {
    return build_status_json(cbs);
  }
  if (req.cmd == "events.poll") {
    const uint64_t after_seq =
        req.index > 0 ? static_cast<uint64_t>(req.index) : 0;
    const size_t limit =
        req.count > 0 ? static_cast<size_t>(std::min(req.count, 64)) : 32;
    const uint64_t latest = ipc_shell_event_latest_seq();
    const auto evs = ipc_get_shell_events_since(after_seq, limit);
    char hdr[256];
    std::snprintf(
        hdr, sizeof(hdr),
        "{\"ok\":true,\"result\":{\"seq\":%llu,\"config_rev\":%llu,"
        "\"plugins_rev\":%llu,\"ui_slots_rev\":%llu,\"theme_rev\":%llu,"
        "\"events\":[",
        static_cast<unsigned long long>(latest),
        static_cast<unsigned long long>(
            g_shell_config_rev.load(std::memory_order_acquire)),
        static_cast<unsigned long long>(
            g_shell_plugins_rev.load(std::memory_order_acquire)),
        static_cast<unsigned long long>(
            g_shell_ui_slots_rev.load(std::memory_order_acquire)),
        static_cast<unsigned long long>(
            g_shell_theme_rev.load(std::memory_order_acquire)));
    std::string out(hdr);
    for (size_t i = 0; i < evs.size(); ++i) {
      if (i > 0)
        out.push_back(',');
      char sbuf[48];
      std::snprintf(sbuf, sizeof(sbuf), "{\"seq\":%llu,\"topic\":",
                    static_cast<unsigned long long>(evs[i].seq));
      out += sbuf;
      append_json_escaped(evs[i].topic, &out);
      out += ",\"detail\":";
      append_json_escaped(evs[i].detail, &out);
      out.push_back('}');
    }
    out += "]}}";
    return out;
  }
  if (req.cmd == "logs.tail") {
    const uint64_t after_seq =
        req.index > 0 ? static_cast<uint64_t>(req.index) : 0;
    const size_t limit =
        req.count > 0 ? static_cast<size_t>(std::min(req.count, 512)) : 50;
    const auto entries = debug_get_logs_since(after_seq, req.tag, limit);
    return std::string("{\"ok\":true,\"result\":") +
           debug_logs_to_json(entries) + "}";
  }
  if (req.cmd == "logs.clear") {
    if (!caller_same_or_higher_il)
      return json_error("privileged_dev_denied: requires same or higher integrity level");
    debug_clear_logs();
    return "{\"ok\":true}";
  }
  if (req.cmd == "debug.flags.get") {
    return std::string("{\"ok\":true,\"result\":") +
           debug_flags_to_json(debug_get_flags()) + "}";
  }
  if (req.cmd == "debug.flags.set") {
    if (!get_config().developer_mode)
      return json_error("debug.flags.set requires developer_mode=true");
    if (!caller_same_or_higher_il)
      return json_error("privileged_dev_denied: requires same or higher integrity level");
    if (req.name.empty() || !req.has_value)
      return json_error("debug.flags.set requires name and value");
    const bool b =
        (req.value == "true" || req.value == "1" || req.value == "on");
    if (!debug_set_flag_by_name(req.name, b))
      return json_error("unknown debug flag");
    return std::string("{\"ok\":true,\"result\":") +
           debug_flags_to_json(debug_get_flags()) + "}";
  }
  if (req.cmd == "subsystem.trip" || req.cmd == "subsystem.recover") {
    if (!caller_same_or_higher_il)
      return json_error("privileged_dev_denied: requires same or higher integrity level");
    if (req.cmd == "subsystem.trip" && !get_config().developer_mode)
      return json_error("subsystem.trip requires developer_mode=true");
    SubsystemId id{};
    if (!find_subsystem_by_name(req.name, &id))
      return json_error("unknown subsystem name");
    if (req.cmd == "subsystem.trip")
      capability_record_failure(id, "manual-ipc-trip", 1);
    else
      capability_set(id, CapabilityState::Active, "manual-ipc-recover");
    const CapabilityStatus st = capability_get(id);
    std::string out = "{\"ok\":true,\"result\":{\"name\":";
    append_json_escaped(st.name ? st.name : "", &out);
    out += ",\"state\":";
    append_json_escaped(capability_state_label(st.state), &out);
    out += ",\"detail\":";
    append_json_escaped(st.detail, &out);
    out += "}}";
    return out;
  }
  if (req.cmd == "inspect.windows") {
    const auto wins = debug_inspect_windows();
    return std::string("{\"ok\":true,\"result\":") +
           debug_windows_to_json(wins) + "}";
  }
  if (req.cmd == "inspect.tray") {
    return std::string("{\"ok\":true,\"result\":") +
           systray_debug_inspect_json() + "}";
  }
  if (req.cmd == "inspect.appgrid") {
    return std::string("{\"ok\":true,\"result\":") +
           app_index_debug_dump_json() + "}";
  }
  if (req.cmd == "inspect.panel") {
    if (cbs.inspect_panel_json)
      return std::string("{\"ok\":true,\"result\":") +
             cbs.inspect_panel_json() + "}";
    char buf[192];
    std::snprintf(buf, sizeof(buf),
                  "{\"ok\":true,\"result\":{\"safe_mode\":%s,\"developer_mode\":%s}}",
                  is_safe_mode() ? "true" : "false",
                  get_config().developer_mode ? "true" : "false");
    return buf;
  }
  if (req.cmd == "inspect.workers" || req.cmd == "worker.list") {
    return std::string("{\"ok\":true,\"result\":") +
           worker_supervisor_list_json() + "}";
  }
  if (req.cmd == "worker.restart") {
    if (!caller_can_admin_settings)
      return json_error("privileged_admin_denied: requires elevated client or WINOME Settings");
    if (req.name.empty())
      return json_error("worker.restart requires domain in name");
    const bool ok = worker_supervisor_restart(req.name, "ipc");
    return ok ? "{\"ok\":true}"
              : json_error("unknown or inactive worker domain: " + req.name);
  }
  if (req.cmd == "worker.reset") {
    if (!caller_can_admin_settings)
      return json_error("privileged_admin_denied: requires elevated client or WINOME Settings");
    if (req.name.empty())
      return json_error("worker.reset requires domain in name");
    const bool ok = worker_supervisor_reset(req.name);
    return ok ? "{\"ok\":true}"
              : json_error("unknown or inactive worker domain: " + req.name);
  }
  if (req.cmd == "worker.inject_crash" || req.cmd == "worker.inject_hang") {
    if (!get_config().developer_mode)
      return json_error("worker fault injection requires developer_mode=true");
    if (!caller_same_or_higher_il)
      return json_error("privileged_dev_denied: requires same or higher integrity level");
    if (req.name.empty())
      return json_error("worker fault injection requires domain in name");
    const std::string op =
        (req.cmd == "worker.inject_crash") ? "fault.crash" : "fault.hang";
    const bool ok = worker_supervisor_inject_fault(req.name, op);
    return ok ? "{\"ok\":true}"
              : json_error("failed to inject fault on worker: " + req.name);
  }
  if (req.cmd == "theme.reload") {
    if (!caller_can_admin_settings)
      return json_error("privileged_admin_denied: requires elevated client or WINOME Settings");
    const bool ok = cbs.theme_reload ? cbs.theme_reload() : false;
    if (ok)
      ipc_publish_shell_event("theme.changed");
    return ok ? "{\"ok\":true}" : json_error("theme reload unavailable");
  }
  if (req.cmd == "locales.reload") {
    if (!caller_can_admin_settings)
      return json_error("privileged_admin_denied: requires elevated client or WINOME Settings");
    const bool ok = cbs.locales_reload ? cbs.locales_reload() : false;
    if (ok)
      ipc_publish_shell_event("config.changed", "locales.reload");
    return ok ? "{\"ok\":true}" : json_error("locales reload unavailable");
  }
  if (req.cmd == "diagnostics.export") {
    if (cbs.diagnostics_export_json == nullptr)
      return json_error("diagnostics export unavailable");
    return cbs.diagnostics_export_json();
  }
  if (req.cmd == "looking_glass.open") {
    if (!caller_can_admin_settings)
      return json_error("privileged_admin_denied: requires elevated client or WINOME Settings");
    const bool ok = cbs.looking_glass_open ? cbs.looking_glass_open() : false;
    return ok ? "{\"ok\":true}"
              : json_error("enable developer_mode in Settings first");
  }
  if (req.cmd == "looking_glass.close") {
    if (!caller_can_admin_settings)
      return json_error("privileged_admin_denied: requires elevated client or WINOME Settings");
    const bool ok = cbs.looking_glass_close ? cbs.looking_glass_close() : false;
    return ok ? "{\"ok\":true}" : "{\"ok\":true}";
  }
  if (req.cmd == "run.exec") {
    if (req.name.empty())
      return json_error("run.exec requires non-empty name command");
    if (!get_config().developer_mode)
      return json_error("run.exec requires developer_mode=true");
    if (!caller_same_or_higher_il)
      return json_error("run.exec_il_denied: requires same or higher integrity level");
    std::string trimmed = req.name;
    while (!trimmed.empty() &&
           std::isspace(static_cast<unsigned char>(trimmed.front()))) {
      trimmed.erase(trimmed.begin());
    }
    while (!trimmed.empty() &&
           std::isspace(static_cast<unsigned char>(trimmed.back()))) {
      trimmed.pop_back();
    }
    if (classify_run_internal_command(trimmed, true) == RunInternalAction::None) {
      return json_error(
          "run.exec_external_forbidden: IPC run.exec only permits internal shell commands");
    }
    std::string err;
    const bool ok = cbs.run_exec ? cbs.run_exec(trimmed, &err) : false;
    if (ok)
      return "{\"ok\":true}";
    return json_error(err.empty() ? "command execution unavailable" : err);
  }
  if (req.cmd == "plugin.list") {
    const std::string body =
        cbs.plugin_list_json ? cbs.plugin_list_json() : "{\"plugins\":[]}";
    return std::string("{\"ok\":true,\"result\":") + body + "}";
  }
  if (req.cmd == "plugin.ui_slots") {
    const std::string body =
        cbs.plugin_ui_slots_json ? cbs.plugin_ui_slots_json(req.slot)
                                 : "{\"slots\":[]}";
    return std::string("{\"ok\":true,\"result\":") + body + "}";
  }
  if (req.cmd == "plugin.ui_event") {
    if (!caller_can_admin_settings) {
      return json_error(
          "plugin_action_denied: requires elevated client or WINOME Settings");
    }
    if (req.name.empty() || req.slot.empty() || req.widget_id.empty()) {
      return json_error(
          "plugin.ui_event requires name, slot, and widget_id");
    }
    const std::string ev = req.action.empty() ? "click" : req.action;
    std::string val_json = req.value_json;
    if (val_json.empty()) {
      if (req.has_value) {
        append_json_escaped(req.value, &val_json);
      } else {
        val_json = "null";
      }
    }
    const bool ok =
        cbs.plugin_ui_event
            ? cbs.plugin_ui_event(req.name, req.slot, req.widget_id, ev, val_json)
            : false;
    return ok ? "{\"ok\":true}" : json_error("plugin ui_event delivery failed");
  }
  if (req.cmd == "plugin.start" || req.cmd == "plugin.stop" ||
      req.cmd == "plugin.restart" || req.cmd == "plugin.enable" ||
      req.cmd == "plugin.disable" || req.cmd == "plugin.reset" ||
      req.cmd == "plugin.reload" || req.cmd == "plugin.dev_allow" ||
      req.cmd == "plugin.dev_revoke") {
    if (!caller_can_admin_settings)
      return json_error("plugin_action_denied: requires elevated client or WINOME Settings");
    const std::string op = req.cmd.substr(7);
    if (op != "reload" && req.name.empty())
      return json_error("plugin command requires plugin id in name");
    std::string err;
    const bool ok =
        cbs.plugin_action ? cbs.plugin_action(op, req.name, &err) : false;
    if (ok)
      ipc_publish_shell_event("plugins.changed", req.name);
    return ok ? "{\"ok\":true}"
              : json_error(err.empty() ? "plugin action unavailable" : err);
  }
  if (req.cmd == "dev.style.list") {
    return std::string("{\"ok\":true,\"result\":") + dev_style_list_json() + "}";
  }
  if (req.cmd == "dev.style.clear") {
    if (!caller_can_admin_settings)
      return json_error("dev_module_denied: requires elevated client or WINOME Settings");
    if (!req.name.empty())
      dev_style_remove(req.name);
    else
      dev_style_clear_all();
    return "{\"ok\":true}";
  }
  if (req.cmd == "dev.module.list") {
    return std::string("{\"ok\":true,\"result\":") + dev_modules_list_json() + "}";
  }
  if (req.cmd == "dev.module.reload") {
    if (!caller_can_admin_settings)
      return json_error("dev_module_denied: requires elevated client or WINOME Settings");
    std::string err;
    const bool ok = dev_modules_reload(&err);
    return ok ? "{\"ok\":true}" : json_error(err);
  }
  if (req.cmd == "dev.module.save") {
    if (!caller_can_admin_settings)
      return json_error("dev_module_denied: requires elevated client or WINOME Settings");
    DevModuleSpec spec;
    std::string err;
    const std::string payload = !req.body.empty() ? req.body : req_json;
    if (!parse_dev_module_json(payload, &spec, &err))
      return json_error(err.empty() ? "invalid dev module JSON" : err);
    if (!dev_modules_save_and_reload(spec, "", &err))
      return json_error(err.empty() ? "failed saving dev module" : err);
    return "{\"ok\":true}";
  }
  if (req.cmd == "dev.module.run") {
    if (!caller_can_admin_settings)
      return json_error("dev_module_denied: requires elevated client or WINOME Settings");
    if (req.name.empty())
      return json_error("dev.module.run requires module id in name");
    std::string res_json;
    std::string err;
    const bool ok = dev_modules_run(req.name, "", &res_json, &err);
    if (ok) {
      return std::string("{\"ok\":true,\"result\":") +
             (res_json.empty() ? "{}" : res_json) + "}";
    }
    return json_error(err.empty() ? "dev module execution failed" : err);
  }
  if (req.cmd == "dev.module.stop") {
    if (!caller_can_admin_settings)
      return json_error("dev_module_denied: requires elevated client or WINOME Settings");
    if (req.name.empty())
      return json_error("dev.module.stop requires module id in name");
    std::string err;
    const bool ok = dev_modules_stop(req.name, "", &err);
    return ok ? "{\"ok\":true}" : json_error(err);
  }
  if (req.cmd == "dev.module.enable" || req.cmd == "dev.module.disable") {
    if (!caller_can_admin_settings)
      return json_error("dev_module_denied: requires elevated client or WINOME Settings");
    if (req.name.empty())
      return json_error(req.cmd + " requires module id in name");
    std::string err;
    const bool ok = dev_modules_set_enabled(
        req.name, req.cmd == "dev.module.enable", "", &err);
    return ok ? "{\"ok\":true}" : json_error(err);
  }
  if (req.cmd == "dev.module.delete") {
    if (!caller_can_admin_settings)
      return json_error("dev_module_denied: requires elevated client or WINOME Settings");
    if (req.name.empty())
      return json_error("dev.module.delete requires module id in name");
    std::string err;
    const bool ok = dev_modules_delete(req.name, "", &err);
    return ok ? "{\"ok\":true}" : json_error(err);
  }
  if (req.cmd == "overview.open") {
    if (cbs.overview_open)
      cbs.overview_open();
    return "{\"ok\":true}";
  }
  if (req.cmd == "overview.close") {
    if (cbs.overview_close)
      cbs.overview_close();
    return "{\"ok\":true}";
  }
  if (req.cmd == "overview.toggle") {
    if (cbs.overview_toggle)
      cbs.overview_toggle();
    return "{\"ok\":true}";
  }
  if (req.cmd == "overview.app_grid") {
    if (cbs.overview_app_grid)
      cbs.overview_app_grid();
    return "{\"ok\":true}";
  }
  if (req.cmd == "settings.open") {
    if (cbs.settings_open)
      cbs.settings_open(req.page);
    return "{\"ok\":true}";
  }
  if (req.cmd == "config.get") {
    std::string out = "{\"ok\":true,\"result\":";
    out += serialize_config(get_config(), false);
    if (!out.empty() && out.back() == '\n')
      out.pop_back();
    out += "}";
    return out;
  }
  if (req.cmd == "config.set") {
    if (req.name.empty() || !req.has_value)
      return json_error("config.set requires name and value");
    if (ipc_is_privileged_config_key(req.name) && !caller_can_admin_settings) {
      return json_error(
          "privileged_config_denied: requires elevated client or WINOME Settings");
    }
    const bool ok = cbs.config_set ? cbs.config_set(req.name, req.value)
                                   : apply_config_kv_default(req.name, req.value);
    if (ok)
      ipc_publish_shell_event("config.changed", req.name);
    return ok ? "{\"ok\":true}" : json_error("invalid config key or value");
  }
  if (req.cmd == "config.reload") {
    if (!caller_can_admin_settings)
      return json_error("privileged_admin_denied: requires elevated client or WINOME Settings");
    if (cbs.config_reload)
      cbs.config_reload();
    else
      reload_config();
    ipc_publish_shell_event("config.changed", "reload");
    return "{\"ok\":true}";
  }
  if (req.cmd == "desktop.list") {
    std::vector<vd::DesktopInfo> list =
        cbs.desktop_list ? cbs.desktop_list() : std::vector<vd::DesktopInfo>{};
    const int active = cbs.desktop_active ? cbs.desktop_active() : -1;
    char buf[64];
    std::snprintf(buf, sizeof(buf),
                  "{\"ok\":true,\"result\":{\"count\":%d,\"active\":%d,\"desktops\":[",
                  static_cast<int>(list.size()), active);
    std::string out = buf;
    for (size_t i = 0; i < list.size(); ++i) {
      if (i > 0)
        out += ",";
      std::snprintf(buf, sizeof(buf), "{\"index\":%d,\"id\":", list[i].index);
      out += buf;
      append_json_escaped(format_guid_string(list[i].id), &out);
      out += "}";
    }
    out += "]}}";
    return out;
  }
  if (req.cmd == "desktop.switch") {
    if (!req.has_index || req.index < 0)
      return json_error("desktop.switch requires non-negative index");
    const bool ok = cbs.desktop_switch ? cbs.desktop_switch(req.index) : false;
    return ok ? "{\"ok\":true}" : json_error("desktop switch failed");
  }
  if (req.cmd == "desktop.create") {
    const bool ok = cbs.desktop_create ? cbs.desktop_create() : false;
    return ok ? "{\"ok\":true}" : json_error("desktop create failed");
  }
  if (req.cmd == "desktop.remove") {
    if (!req.has_index || req.index < 0)
      return json_error("desktop.remove requires non-negative index");
    const bool ok = cbs.desktop_remove ? cbs.desktop_remove(req.index) : false;
    return ok ? "{\"ok\":true}" : json_error("desktop remove failed");
  }
  if (req.cmd == "notify") {
    if (req.title.empty())
      return json_error("notify requires non-empty title");
    if (cbs.notify)
      cbs.notify(req.title, req.body, req.app);
    return "{\"ok\":true}";
  }
  if (req.cmd == "test.trigger" || req.cmd == "test.run" ||
      req.cmd == "test.begin" || req.cmd == "test.end") {
    if (!get_config().developer_mode)
      return json_error("developer_mode_required");
    if (!caller_same_or_higher_il)
      return json_error("privileged_dev_denied: requires same or higher integrity level");

    struct DevTestAnimSummary {
      int anim_runs = 0;
      uint64_t total_frames = 0;
      uint64_t total_dropped = 0;
      double weighted_frame_ms_sum = 0.0;
      double worst_p95_ms = 0.0;
      double worst_max_ms = 0.0;
      double worst_tick_max_ms = 0.0;
      double worst_dwm_max_ms = 0.0;
    };

    auto parse_kv_double = [](const std::string& line, const char* key,
                              double* out) -> bool {
      const size_t p = line.find(key);
      if (p == std::string::npos)
        return false;
      *out = std::strtod(line.c_str() + p + std::strlen(key), nullptr);
      return true;
    };
    auto parse_kv_u64 = [](const std::string& line, const char* key,
                           uint64_t* out) -> bool {
      const size_t p = line.find(key);
      if (p == std::string::npos)
        return false;
      *out = std::strtoull(line.c_str() + p + std::strlen(key), nullptr, 10);
      return true;
    };

    auto summarize_anim_logs = [&](const std::vector<DebugLogEntry>& logs) {
      DevTestAnimSummary s;
      for (const auto& e : logs) {
        if (e.text.find("[perf] overview anim ") == std::string::npos)
          continue;
        uint64_t frames = 0, dropped = 0;
        double avg = 0.0, p95 = 0.0, mx = 0.0, tmax = 0.0, dmax = 0.0;
        if (!parse_kv_u64(e.text, "frames=", &frames))
          continue;
        parse_kv_u64(e.text, "dropped=", &dropped);
        parse_kv_double(e.text, "avg=", &avg);
        parse_kv_double(e.text, "p95=", &p95);
        parse_kv_double(e.text, "max=", &mx);
        parse_kv_double(e.text, "tick_max=", &tmax);
        parse_kv_double(e.text, "dwm_max=", &dmax);
        ++s.anim_runs;
        s.total_frames += frames;
        s.total_dropped += dropped;
        s.weighted_frame_ms_sum += avg * static_cast<double>(frames);
        if (p95 > s.worst_p95_ms) s.worst_p95_ms = p95;
        if (mx > s.worst_max_ms) s.worst_max_ms = mx;
        if (tmax > s.worst_tick_max_ms) s.worst_tick_max_ms = tmax;
        if (dmax > s.worst_dwm_max_ms) s.worst_dwm_max_ms = dmax;
      }
      return s;
    };

    auto append_logs_array = [](const std::vector<DebugLogEntry>& logs,
                                int64_t t0_us,
                                std::string* out) {
      *out += "[";
      char num[64];
      for (size_t i = 0; i < logs.size(); ++i) {
        if (i > 0) *out += ",";
        const double rel_ms =
            static_cast<double>(logs[i].monotonic_us - t0_us) / 1000.0;
        std::snprintf(num, sizeof(num), "{\"seq\":%llu,\"t_ms\":%.2f,\"tag\":",
                      static_cast<unsigned long long>(logs[i].seq), rel_ms);
        *out += num;
        append_json_escaped(logs[i].tag, out);
        *out += ",\"text\":";
        append_json_escaped(logs[i].text, out);
        *out += "}";
      }
      *out += "]";
    };

    auto append_summary_obj = [&](const DevTestAnimSummary& anim,
                                  const ProcessTelemetry& mem0,
                                  const ProcessTelemetry& mem1,
                                  size_t log_count,
                                  std::string* out) {
      const double avg_ms = anim.total_frames > 0
                                ? anim.weighted_frame_ms_sum /
                                      static_cast<double>(anim.total_frames)
                                : 0.0;
      const double drop_pct =
          anim.total_frames > 0
              ? (100.0 * static_cast<double>(anim.total_dropped) /
                 static_cast<double>(anim.total_frames))
              : 0.0;
      const int64_t d_priv_kb =
          (static_cast<int64_t>(mem1.private_bytes) -
           static_cast<int64_t>(mem0.private_bytes)) / 1024;
      const int64_t d_gdi =
          static_cast<int64_t>(mem1.gdi_objects) -
          static_cast<int64_t>(mem0.gdi_objects);
      const int64_t d_user =
          static_cast<int64_t>(mem1.user_objects) -
          static_cast<int64_t>(mem0.user_objects);
      char buf[512];
      std::snprintf(
          buf, sizeof(buf),
          "{\"anim_runs\":%d,\"total_frames\":%llu,\"total_dropped\":%llu,"
          "\"drop_rate_pct\":%.1f,\"avg_frame_ms\":%.2f,\"worst_p95_ms\":%.2f,"
          "\"worst_max_ms\":%.2f,\"worst_tick_max_ms\":%.2f,"
          "\"worst_dwm_max_ms\":%.2f,\"delta_private_kb\":%lld,"
          "\"delta_gdi\":%lld,\"delta_user\":%lld,\"log_count\":%zu}",
          anim.anim_runs,
          static_cast<unsigned long long>(anim.total_frames),
          static_cast<unsigned long long>(anim.total_dropped),
          drop_pct, avg_ms, anim.worst_p95_ms, anim.worst_max_ms,
          anim.worst_tick_max_ms, anim.worst_dwm_max_ms,
          static_cast<long long>(d_priv_kb),
          static_cast<long long>(d_gdi),
          static_cast<long long>(d_user),
          log_count);
      *out += buf;
    };

    auto exec_single_action = [&](const std::string& act, std::string* err) -> bool {
      if (act.rfind("sleep:", 0) == 0) {
        const int ms = std::clamp(std::atoi(act.c_str() + 6), 0, 10000);
        if (ms > 0)
          Sleep(static_cast<DWORD>(ms));
        return true;
      }
      if (cbs.dev_test_action)
        return cbs.dev_test_action(act, err);
      if (act == "overview_open" && cbs.overview_open) {
        cbs.overview_open();
        return true;
      }
      if (act == "overview_close" && cbs.overview_close) {
        cbs.overview_close();
        return true;
      }
      if (act == "overview_toggle" && cbs.overview_toggle) {
        cbs.overview_toggle();
        return true;
      }
      if ((act == "overview_grid" || act == "overview_app_grid") &&
          cbs.overview_app_grid) {
        cbs.overview_app_grid();
        return true;
      }
      if (err != nullptr)
        *err = "dev_test_action handler unavailable for: " + act;
      return false;
    };

    struct DevTestStepRecord {
      int step_idx = 0;
      int repeat_idx = 0;
      std::string action;
      double elapsed_ms = 0.0;
      bool ok = true;
      std::string error;
      bool ov_before = false;
      bool ov_after = false;
      uint64_t seq_before = 0;
      uint64_t seq_after = 0;
      std::vector<DebugLogEntry> logs;
    };

    struct DevTestSessionState {
      std::mutex mu;
      bool active = false;
      uint64_t session_id = 0;
      int64_t t0_us = 0;
      uint64_t seq_before = 0;
      std::string default_tag;
      ProcessTelemetry mem_before{};
      std::vector<DevTestStepRecord> steps;
    };
    static DevTestSessionState g_dev_session;

    auto append_steps_array = [&](const std::vector<DevTestStepRecord>& steps,
                                  int64_t base_t0_us,
                                  std::string* out) {
      *out += "[";
      char buf[256];
      for (size_t i = 0; i < steps.size(); ++i) {
        if (i > 0) *out += ",";
        const auto& st = steps[i];
        std::snprintf(
            buf, sizeof(buf),
            "{\"step\":%d,\"repeat\":%d,\"ok\":%s,\"elapsed_ms\":%.2f,"
            "\"overview_open_before\":%s,\"overview_open_after\":%s,"
            "\"seq_before\":%llu,\"seq_after\":%llu,\"action\":",
            st.step_idx, st.repeat_idx, st.ok ? "true" : "false", st.elapsed_ms,
            st.ov_before ? "true" : "false", st.ov_after ? "true" : "false",
            static_cast<unsigned long long>(st.seq_before),
            static_cast<unsigned long long>(st.seq_after));
        *out += buf;
        append_json_escaped(st.action, out);
        if (!st.error.empty()) {
          *out += ",\"error\":";
          append_json_escaped(st.error, out);
        }
        *out += ",\"logs\":";
        append_logs_array(st.logs, base_t0_us, out);
        *out += "}";
      }
      *out += "]";
    };

    if (req.cmd == "test.begin") {
      std::lock_guard<std::mutex> lk(g_dev_session.mu);
      g_dev_session.active = true;
      ++g_dev_session.session_id;
      g_dev_session.t0_us = g_get_monotonic_time();
      g_dev_session.seq_before = debug_latest_log_seq();
      g_dev_session.default_tag = req.tag;
      g_dev_session.mem_before = perf_sample_process_telemetry();
      g_dev_session.steps.clear();
      char buf[160];
      std::snprintf(buf, sizeof(buf),
                    "{\"ok\":true,\"result\":{\"session_id\":%llu,\"seq_before\":%llu}}",
                    static_cast<unsigned long long>(g_dev_session.session_id),
                    static_cast<unsigned long long>(g_dev_session.seq_before));
      return buf;
    }

    if (req.cmd == "test.end") {
      uint64_t sid = 0, seq0 = 0;
      int64_t t0 = 0;
      std::string tag_filter;
      ProcessTelemetry mem0{};
      std::vector<DevTestStepRecord> steps;
      {
        std::lock_guard<std::mutex> lk(g_dev_session.mu);
        if (!g_dev_session.active)
          return json_error("no active dev test session; call test.begin first");
        g_dev_session.active = false;
        sid = g_dev_session.session_id;
        seq0 = g_dev_session.seq_before;
        t0 = g_dev_session.t0_us;
        tag_filter = !req.tag.empty() ? req.tag : g_dev_session.default_tag;
        mem0 = g_dev_session.mem_before;
        steps = std::move(g_dev_session.steps);
        g_dev_session.steps.clear();
      }
      const uint64_t seq1 = debug_latest_log_seq();
      const uint64_t oldest = debug_oldest_log_seq();
      const bool truncated = (seq0 > 0 && oldest > seq0 + 1);
      const ProcessTelemetry mem1 = perf_sample_process_telemetry();
      const auto all_logs = debug_get_logs_since(seq0, tag_filter, 2048);
      const auto perf_logs = debug_get_logs_since(seq0, "perf", 2048);
      const DevTestAnimSummary anim = summarize_anim_logs(perf_logs);
      const double elapsed_ms =
          static_cast<double>(g_get_monotonic_time() - t0) / 1000.0;

      char head[256];
      std::snprintf(
          head, sizeof(head),
          "{\"ok\":true,\"result\":{\"mode\":\"session\",\"session_id\":%llu,"
          "\"total_steps\":%zu,\"elapsed_ms\":%.2f,\"seq_before\":%llu,"
          "\"seq_after\":%llu,\"logs_truncated\":%s,\"summary\":",
          static_cast<unsigned long long>(sid), steps.size(), elapsed_ms,
          static_cast<unsigned long long>(seq0),
          static_cast<unsigned long long>(seq1),
          truncated ? "true" : "false");
      std::string out = head;
      append_summary_obj(anim, mem0, mem1, all_logs.size(), &out);
      out += ",\"steps\":";
      append_steps_array(steps, t0, &out);
      out += ",\"all_logs\":";
      append_logs_array(all_logs, t0, &out);
      out += "}}";
      return out;
    }

    if (req.cmd == "test.trigger") {
      const std::string action = !req.action.empty() ? req.action : req.name;
      if (action.empty())
        return json_error("test.trigger requires action");
      const int wait_ms = std::clamp(req.has_wait_ms ? req.wait_ms : 450, 0, 10000);
      const int64_t t0 = g_get_monotonic_time();
      const uint64_t seq0 = debug_latest_log_seq();
      const bool ov0 = cbs.overview_is_open ? cbs.overview_is_open() : false;
      const ProcessTelemetry mem0 = perf_sample_process_telemetry();

      std::string act_err;
      const bool act_ok = exec_single_action(action, &act_err);
      if (act_ok && wait_ms > 0)
        Sleep(static_cast<DWORD>(wait_ms));

      const uint64_t seq1 = debug_latest_log_seq();
      const uint64_t oldest = debug_oldest_log_seq();
      const bool truncated = (seq0 > 0 && oldest > seq0 + 1);
      const bool ov1 = cbs.overview_is_open ? cbs.overview_is_open() : false;
      const ProcessTelemetry mem1 = perf_sample_process_telemetry();
      const double elapsed_ms =
          static_cast<double>(g_get_monotonic_time() - t0) / 1000.0;
      const auto logs = debug_get_logs_since(seq0, req.tag, 2048);
      const auto perf_logs = debug_get_logs_since(seq0, "perf", 2048);
      const DevTestAnimSummary anim = summarize_anim_logs(perf_logs);

      {
        std::lock_guard<std::mutex> lk(g_dev_session.mu);
        if (g_dev_session.active) {
          DevTestStepRecord rec;
          rec.step_idx = static_cast<int>(g_dev_session.steps.size());
          rec.repeat_idx = 0;
          rec.action = action;
          rec.elapsed_ms = elapsed_ms;
          rec.ok = act_ok;
          rec.error = act_err;
          rec.ov_before = ov0;
          rec.ov_after = ov1;
          rec.seq_before = seq0;
          rec.seq_after = seq1;
          rec.logs = logs;
          g_dev_session.steps.push_back(std::move(rec));
        }
      }

      if (!act_ok)
        return json_error(act_err.empty() ? "dev test action failed" : act_err);

      char head[320];
      std::snprintf(
          head, sizeof(head),
          "{\"ok\":true,\"result\":{\"mode\":\"single\",\"elapsed_ms\":%.2f,"
          "\"overview_open_before\":%s,\"overview_open_after\":%s,"
          "\"seq_before\":%llu,\"seq_after\":%llu,\"logs_truncated\":%s,\"action\":",
          elapsed_ms, ov0 ? "true" : "false", ov1 ? "true" : "false",
          static_cast<unsigned long long>(seq0),
          static_cast<unsigned long long>(seq1),
          truncated ? "true" : "false");
      std::string out = head;
      append_json_escaped(action, &out);
      out += ",\"summary\":";
      append_summary_obj(anim, mem0, mem1, logs.size(), &out);
      out += ",\"logs\":";
      append_logs_array(logs, t0, &out);
      out += "}}";
      return out;
    }

    // test.run — continuous/timed sequence with aggregated return.
    std::vector<std::string> plan;
    std::string plan_err;
    if (!ipc_expand_dev_test_steps(req.steps, req.preset, req.gap_ms, &plan,
                                   &plan_err)) {
      return json_error(plan_err.empty() ? "invalid test.run plan" : plan_err);
    }
    const int repeat = std::clamp(req.has_repeat ? req.repeat : 1, 1, 50);
    const int settle_ms =
        std::clamp(req.has_settle_ms ? req.settle_ms : 500, 0, 10000);

    const int64_t t0 = g_get_monotonic_time();
    const uint64_t seq0 = debug_latest_log_seq();
    const ProcessTelemetry mem0 = perf_sample_process_telemetry();

    std::vector<DevTestStepRecord> step_records;
    step_records.reserve(plan.size() * static_cast<size_t>(repeat));
    int global_step = 0;
    for (int r = 0; r < repeat; ++r) {
      for (size_t i = 0; i < plan.size(); ++i) {
        DevTestStepRecord rec;
        rec.step_idx = global_step++;
        rec.repeat_idx = r;
        rec.action = plan[i];
        rec.seq_before = debug_latest_log_seq();
        rec.ov_before = cbs.overview_is_open ? cbs.overview_is_open() : false;
        const int64_t st_t0 = g_get_monotonic_time();
        rec.ok = exec_single_action(rec.action, &rec.error);
        const bool is_last_of_iter = (i + 1 == plan.size());
        if (rec.ok && is_last_of_iter && settle_ms > 0)
          Sleep(static_cast<DWORD>(settle_ms));
        rec.elapsed_ms =
            static_cast<double>(g_get_monotonic_time() - st_t0) / 1000.0;
        rec.seq_after = debug_latest_log_seq();
        rec.ov_after = cbs.overview_is_open ? cbs.overview_is_open() : false;
        rec.logs = debug_get_logs_since(rec.seq_before, req.tag, 512);
        step_records.push_back(std::move(rec));
      }
    }

    const uint64_t seq1 = debug_latest_log_seq();
    const uint64_t oldest = debug_oldest_log_seq();
    const bool truncated = (seq0 > 0 && oldest > seq0 + 1);
    const ProcessTelemetry mem1 = perf_sample_process_telemetry();
    const double total_elapsed_ms =
        static_cast<double>(g_get_monotonic_time() - t0) / 1000.0;
    const auto all_logs = debug_get_logs_since(seq0, req.tag, 2048);
    const auto perf_logs = debug_get_logs_since(seq0, "perf", 2048);
    const DevTestAnimSummary anim = summarize_anim_logs(perf_logs);

    char head[320];
    std::snprintf(
        head, sizeof(head),
        "{\"ok\":true,\"result\":{\"mode\":\"aggregate\",\"repeat\":%d,"
        "\"total_steps\":%zu,\"elapsed_ms\":%.2f,\"seq_before\":%llu,"
        "\"seq_after\":%llu,\"logs_truncated\":%s,\"preset\":",
        repeat, step_records.size(), total_elapsed_ms,
        static_cast<unsigned long long>(seq0),
        static_cast<unsigned long long>(seq1),
        truncated ? "true" : "false");
    std::string out = head;
    append_json_escaped(req.preset, &out);
    out += ",\"summary\":";
    append_summary_obj(anim, mem0, mem1, all_logs.size(), &out);
    out += ",\"steps\":";
    append_steps_array(step_records, t0, &out);
    out += ",\"all_logs\":";
    append_logs_array(all_logs, t0, &out);
    out += "}}";
    return out;
  }
  if (req.cmd == "dev.help") {
    if (!get_config().developer_mode)
      return json_error("developer_mode is disabled");
    return dev_channel_help_json();
  }
  if (req.cmd == "dev.op") {
    if (!get_config().developer_mode)
      return json_error("developer_mode is disabled");
    if (!caller_same_or_higher_il)
      return json_error("privileged_dev_denied: requires same or higher integrity level");
    DevOpRequest dreq;
    if (!req.op.empty()) {
      dreq.op = req.op;
      dreq.args = req.args;
    } else if (!req.action.empty()) {
      std::string perr;
      if (!dev_parse_op_shorthand(req.action, &dreq, &perr))
        return json_error(perr.empty() ? "invalid dev.op shorthand" : perr);
    } else {
      return json_error("dev.op requires op");
    }
    const int wait_ms = req.has_wait_ms ? req.wait_ms : 0;
    return dev_channel_exec_op(dreq, wait_ms, req.capture_logs, req.tag,
                               cbs.dev_shell_op);
  }
  if (req.cmd == "dev.batch") {
    if (!get_config().developer_mode)
      return json_error("developer_mode is disabled");
    if (!caller_same_or_higher_il)
      return json_error("privileged_dev_denied: requires same or higher integrity level");
    std::vector<DevOpRequest> ops = req.batch_ops;
    if (ops.empty() && !req.batch_ops_shorthand.empty()) {
      std::string perr;
      if (!dev_parse_batch_shorthand(req.batch_ops_shorthand, &ops, &perr))
        return json_error(perr.empty() ? "invalid dev.batch ops" : perr);
    }
    if (ops.empty())
      return json_error("dev.batch requires ops array or shorthand string");
    return dev_channel_exec_batch(ops, req.capture_logs, req.tag,
                                  req.stop_on_error, cbs.dev_shell_op,
                                  req.summary_only);
  }
  if (req.cmd == "quit") {
    if (!caller_can_admin_settings)
      return json_error("privileged_admin_denied: requires elevated client or WINOME Settings");
    if (cbs.quit)
      cbs.quit();
    return "{\"ok\":true}";
  }

  return json_error("unknown command");
}

uint64_t ipc_publish_shell_event(const std::string& topic,
                                 const std::string& detail) {
  if (topic.empty())
    return ipc_shell_event_latest_seq();
  const uint64_t seq =
      g_shell_event_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
  if (topic == "config.changed")
    g_shell_config_rev.fetch_add(1, std::memory_order_acq_rel);
  else if (topic == "plugins.changed")
    g_shell_plugins_rev.fetch_add(1, std::memory_order_acq_rel);
  else if (topic == "ui_slots.changed")
    g_shell_ui_slots_rev.fetch_add(1, std::memory_order_acq_rel);
  else if (topic == "theme.changed")
    g_shell_theme_rev.fetch_add(1, std::memory_order_acq_rel);

  {
    std::lock_guard<std::mutex> lk(g_shell_event_mu);
    if (g_shell_events.size() >= kMaxShellEventRing)
      g_shell_events.erase(g_shell_events.begin());
    g_shell_events.push_back(ShellIpcEvent{seq, topic, detail});
  }

  // Non-blocking push wake to any running winome-settings.exe instance
  // (High-IL -> Medium-IL PostMessageW is allowed by UIPI and never stalls).
  if (HWND settings_hwnd =
          FindWindowW(kSettingsSingleInstanceClassName, nullptr)) {
    PostMessageW(settings_hwnd, kShellSettingsEventMsg,
                 static_cast<WPARAM>(seq), 0);
  }
  return seq;
}

uint64_t ipc_shell_event_latest_seq() {
  return g_shell_event_seq.load(std::memory_order_acquire);
}

std::vector<ShellIpcEvent> ipc_get_shell_events_since(uint64_t after_seq,
                                                      size_t limit) {
  std::vector<ShellIpcEvent> out;
  std::lock_guard<std::mutex> lk(g_shell_event_mu);
  for (const auto& ev : g_shell_events) {
    if (ev.seq <= after_seq)
      continue;
    out.push_back(ev);
    if (limit > 0 && out.size() >= limit)
      break;
  }
  return out;
}

void ipc_clear_shell_events_for_test() {
  std::lock_guard<std::mutex> lk(g_shell_event_mu);
  g_shell_events.clear();
  g_shell_event_seq.store(0, std::memory_order_release);
  g_shell_config_rev.store(0, std::memory_order_release);
  g_shell_plugins_rev.store(0, std::memory_order_release);
  g_shell_ui_slots_rev.store(0, std::memory_order_release);
  g_shell_theme_rev.store(0, std::memory_order_release);
}

bool ipc_server_start(const IpcCallbacks& cbs) {
  HANDLE ready_ev = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_ipc.mu);
    if (g_ipc.running.load(std::memory_order_acquire))
      return true;
    g_ipc.cbs = cbs;
    g_ipc.stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_ipc.ready_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_ipc.stop_event == nullptr || g_ipc.ready_event == nullptr) {
      if (g_ipc.stop_event != nullptr) {
        CloseHandle(g_ipc.stop_event);
        g_ipc.stop_event = nullptr;
      }
      if (g_ipc.ready_event != nullptr) {
        CloseHandle(g_ipc.ready_event);
        g_ipc.ready_event = nullptr;
      }
      capability_set(SubsystemId::IpcServer, CapabilityState::Tripped,
                     "CreateEventW failed for IPC stop/ready event");
      return false;
    }
    ready_ev = g_ipc.ready_event;
    HANDLE stop_ev = g_ipc.stop_event;
    g_ipc.running.store(true, std::memory_order_release);
    g_ipc.thread = std::thread(server_thread_main, stop_ev, ready_ev);
  }
  if (ready_ev != nullptr)
    WaitForSingleObject(ready_ev, 1000);
  return true;
}

void ipc_server_stop() {
  std::thread to_join;
  HANDLE stop_ev = nullptr;
  HANDLE ready_ev = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_ipc.mu);
    if (!g_ipc.running.exchange(false, std::memory_order_acq_rel))
      return;
    to_join = std::move(g_ipc.thread);
    stop_ev = g_ipc.stop_event;
    g_ipc.stop_event = nullptr;
    ready_ev = g_ipc.ready_event;
    g_ipc.ready_event = nullptr;
  }
  if (stop_ev != nullptr)
    SetEvent(stop_ev);
  if (to_join.joinable())
    to_join.join();
  if (stop_ev != nullptr)
    CloseHandle(stop_ev);
  if (ready_ev != nullptr)
    CloseHandle(ready_ev);
}

bool ipc_query_running_shell(const std::string& req_json,
                             std::string* out_resp,
                             int timeout_ms) {
  if (out_resp == nullptr)
    return false;
  out_resp->clear();

  const std::wstring pipe_name = resolve_shell_pipe_name();
  const DWORD total_wait = static_cast<DWORD>(std::max(100, timeout_ms));
  const ULONGLONG deadline = GetTickCount64() + total_wait;
  HANDLE pipe = INVALID_HANDLE_VALUE;
  for (;;) {
    pipe = CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE,
                       0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (pipe != INVALID_HANDLE_VALUE)
      break;

    const DWORD err = GetLastError();
    if (err != ERROR_PIPE_BUSY)
      return false;

    const ULONGLONG now = GetTickCount64();
    if (now >= deadline)
      return false;
    const DWORD rem = static_cast<DWORD>(deadline - now);
    WaitNamedPipeW(pipe_name.c_str(), std::min<DWORD>(rem, 100));
  }

  std::string framed = req_json;
  if (framed.empty() || framed.back() != '\n')
    framed.push_back('\n');

  DWORD written = 0;
  BOOL write_ok = WriteFile(pipe, framed.data(),
                            static_cast<DWORD>(framed.size()), &written, nullptr);
  if (!write_ok || written != framed.size()) {
    CloseHandle(pipe);
    return false;
  }

  char buf[4096];
  while (out_resp->size() < kMaxIpcPayloadBytes) {
    DWORD got = 0;
    BOOL rok = ReadFile(pipe, buf, sizeof(buf), &got, nullptr);
    if (!rok || got == 0)
      break;
    bool hit_nl = false;
    for (DWORD i = 0; i < got; ++i) {
      if (buf[i] == '\n') {
        hit_nl = true;
        break;
      }
      out_resp->push_back(buf[i]);
    }
    if (hit_nl)
      break;
  }

  CloseHandle(pipe);
  return !out_resp->empty();
}

}  // namespace winome
