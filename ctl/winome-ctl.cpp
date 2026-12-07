// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Un-elevated runtime control & live debugging CLI for WINOME.
// Connects directly to \\.\pipe\WINOME_Shell_IPC without requiring a UAC
// elevation prompt so developers and scripts can inspect/control the shell.

#include "ctl-protocol.h"
#include "winome-version.h"
#include "worker-service-client.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\WINOME_Shell_IPC";
constexpr size_t kMaxPayloadBytes = 4 * 1024 * 1024;
constexpr size_t kMaxIpcRequestBytes = 262144;

bool query_pipe(const std::string& req_json,
                std::string* out_resp,
                int timeout_ms = 2000,
                bool* out_timed_out = nullptr,
                DWORD* out_last_err = nullptr,
                bool* out_busy_timed_out = nullptr) {
  if (out_timed_out != nullptr)
    *out_timed_out = false;
  if (out_last_err != nullptr)
    *out_last_err = 0;
  if (out_busy_timed_out != nullptr)
    *out_busy_timed_out = false;
  if (out_resp == nullptr)
    return false;
  out_resp->clear();

  const ULONGLONG connect_deadline =
      GetTickCount64() + static_cast<ULONGLONG>(std::max(100, timeout_ms));
  HANDLE pipe = INVALID_HANDLE_VALUE;
  for (;;) {
    SetLastError(0);
    pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE,
                       0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (pipe != INVALID_HANDLE_VALUE)
      break;
    const DWORD err = GetLastError();
    if (err != ERROR_PIPE_BUSY) {
      if (out_last_err != nullptr)
        *out_last_err = err;
      return false;
    }
    const ULONGLONG now = GetTickCount64();
    if (now >= connect_deadline) {
      if (out_last_err != nullptr)
        *out_last_err = err;
      if (out_busy_timed_out != nullptr)
        *out_busy_timed_out = true;
      return false;
    }
    WaitNamedPipeW(kPipeName,
                   std::min<DWORD>(static_cast<DWORD>(connect_deadline - now), 100));
  }

  std::string framed = req_json;
  if (framed.empty() || framed.back() != '\n')
    framed.push_back('\n');

  size_t total_written = 0;
  while (total_written < framed.size()) {
    DWORD chunk = static_cast<DWORD>(
        std::min<size_t>(framed.size() - total_written, 65536));
    DWORD written = 0;
    SetLastError(0);
    BOOL wok = WriteFile(pipe, framed.data() + total_written, chunk,
                         &written, nullptr);
    if (!wok || written == 0) {
      if (out_last_err != nullptr)
        *out_last_err = GetLastError();
      CloseHandle(pipe);
      return false;
    }
    total_written += written;
  }

  // Bound waiting on server reply so IPC stalls never leave CLI silent forever.
  const ULONGLONG reply_deadline =
      GetTickCount64() + static_cast<ULONGLONG>(std::max(2000, timeout_ms * 2));
  char buf[4096];
  bool hit_nl = false;
  while (out_resp->size() < kMaxPayloadBytes && !hit_nl) {
    DWORD avail = 0;
    SetLastError(0);
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &avail, nullptr)) {
      const DWORD err = GetLastError();
      if (out_resp->empty() && out_last_err != nullptr)
        *out_last_err = err;
      if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED)
        break;
      break;
    }
    if (avail == 0) {
      if (GetTickCount64() >= reply_deadline) {
        if (out_timed_out != nullptr)
          *out_timed_out = true;
        break;
      }
      Sleep(10);
      continue;
    }
    const DWORD want = std::min<DWORD>(sizeof(buf), avail);
    DWORD got = 0;
    SetLastError(0);
    BOOL rok = ReadFile(pipe, buf, want, &got, nullptr);
    if (!rok || got == 0) {
      if (!rok && out_resp->empty() && out_last_err != nullptr)
        *out_last_err = GetLastError();
      break;
    }
    for (DWORD i = 0; i < got; ++i) {
      if (buf[i] == '\n') {
        hit_nl = true;
        break;
      }
      out_resp->push_back(buf[i]);
    }
  }

  CloseHandle(pipe);
  return !out_resp->empty();
}

void print_usage() {
  std::puts(
      "Usage: winome-ctl <command> [args...]\n"
      "\n"
      "Commands:\n"
      "  ping                                  Verify connection to WINOME IPC server\n"
      "  status [--watch [ms]]                 Print runtime telemetry & circuit breakers\n"
      "  logs [--tail N] [--follow] [--tag T]  Fetch or stream live shell logs\n"
      "  overview <open|close|toggle|grid>     Control Activities Overview state\n"
      "  desktop <list|create|switch I|remove I> Query or manage virtual desktops\n"
      "  inspect <windows|panel|tray|appgrid|workers>  Inspect runtime surfaces & workers\n"
      "  worker <list|restart|reset <domain>>          Inspect or recover backend workers\n"
      "  flags [get | set <name> <true|false>] Inspect or toggle debug trace flags\n"
      "  subsystem <trip|recover> <Name>       Test/recover subsystem circuit breakers\n"
      "  config <get|reload|set <k> <v>>       Query, reload, or mutate live config\n"
      "  plugins <list|start|stop|restart|enable|disable|reset <id>>\n"
      "  theme reload                          Hot-reload GNOME CSS / StEngine metrics\n"
      "  run <command...>                      Execute command via WINOME shell host\n"
      "  settings [page]                       Open Settings (diagnostics, appearance, ...)\n"
      "  lg                                    Open Looking Glass console (requires Dev Mode)\n"
      "  notify <title> [body]                 Trigger shell toast notification\n"
      "  test trigger <act> [--wait ms] [--tag T]\n"
      "                                        [Dev] Trigger single action & return logs\n"
      "  test run (--steps CSV | --preset P) [--gap ms] [--settle ms] [--repeat N] [--tag T]\n"
      "                                        [Dev] Run action sequence & return aggregated report\n"
      "  test begin [--tag T] / test end       [Dev] Aggregate logs across multiple triggers\n"
      "  dev help                              [Dev] List all universal debug channel ops\n"
      "  dev op <op> [k=v ...] [--wait ms] [--logs] [--tag T]\n"
      "                                        [Dev] Execute any input/win/gtk/shell/perf op\n"
      "  dev batch (--ops \"op1; op2\" | --json '[...]' | --file <path> | --stdin)\n"
      "            [--logs] [--stop-on-error] [--summary-only] [--tag T]\n"
      "                                        [Dev] Execute multi-step op pipeline (also reads piped stdin)\n"
      "  cmd <json|cmd_name>                   Send raw JSON request to IPC server\n"
      "  service <domain> <op> [json] [--spawn] [--ns N] [--timeout ms]\n"
      "                                        Call shared winome-worker domain directly\n"
      "                                        (domains: system|explorer|media|echo; op 'info' -> service.info)\n"
      "  --version / version                   Print winome-ctl build version\n"
      "  quit                                  Gracefully exit WINOME\n");
}

bool extract_uint64_field(const std::string& json, const char* key, uint64_t* out) {
  std::string pat = std::string("\"") + key + "\":";
  size_t pos = json.find(pat);
  if (pos == std::string::npos)
    return false;
  pos += pat.size();
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t'))
    ++pos;
  if (pos >= json.size() || json[pos] < '0' || json[pos] > '9')
    return false;
  *out = std::strtoull(json.c_str() + pos, nullptr, 10);
  return true;
}

int handle_logs_command(const std::vector<std::string>& args) {
  bool follow = false;
  int tail = 50;
  std::string tag = "all";
  for (size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "--follow" || args[i] == "-f") {
      follow = true;
    } else if (args[i] == "--tail" && i + 1 < args.size()) {
      tail = std::max(1, std::atoi(args[++i].c_str()));
    } else if (args[i] == "--tag" && i + 1 < args.size()) {
      tag = args[++i];
    }
  }

  uint64_t after_seq = 0;
  for (;;) {
    std::string req = "{\"cmd\":\"logs.tail\",\"index\":";
    req += std::to_string(after_seq);
    req += ",\"count\":";
    req += std::to_string(after_seq == 0 ? tail : 200);
    req += ",\"tag\":";
    winome::ctl::append_json_str(tag, &req);
    req += "}";

    std::string resp;
    DWORD last_err = 0;
    bool timed_out = false;
    bool busy_timed_out = false;
    if (!query_pipe(req, &resp, 2000, &timed_out, &last_err, &busy_timed_out)) {
      const char* kind =
          winome::ctl::ctl_classify_pipe_error(last_err, timed_out, busy_timed_out);
      std::fprintf(stderr, "winome-ctl: %s (gle=%lu) on %ls\n",
                   kind, static_cast<unsigned long>(last_err), kPipeName);
      return 1;
    }
    if (!follow) {
      std::printf("%s\n", resp.c_str());
      return 0;
    }

    if (resp.find("\"entries\":[]") == std::string::npos) {
      std::printf("%s\n", resp.c_str());
      std::fflush(stdout);
    }
    uint64_t next_seq = after_seq;
    if (extract_uint64_field(resp, "latest_seq", &next_seq) && next_seq > after_seq)
      after_seq = next_seq;
    Sleep(250);
  }
}

int handle_status_watch(const std::vector<std::string>& args) {
  int interval_ms = 500;
  bool watch = false;
  for (size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "--watch" || args[i] == "-w") {
      watch = true;
      if (i + 1 < args.size() && args[i + 1][0] >= '0' && args[i + 1][0] <= '9')
        interval_ms = std::max(100, std::atoi(args[++i].c_str()));
    }
  }
  for (;;) {
    std::string resp;
    DWORD last_err = 0;
    bool timed_out = false;
    bool busy_timed_out = false;
    if (!query_pipe("{\"cmd\":\"status\"}", &resp, 2000,
                    &timed_out, &last_err, &busy_timed_out)) {
      const char* kind =
          winome::ctl::ctl_classify_pipe_error(last_err, timed_out, busy_timed_out);
      std::fprintf(stderr, "{\"ok\":false,\"error\":\"%s\",\"gle\":%lu}\n",
                   kind, static_cast<unsigned long>(last_err));
      return 1;
    }
    std::printf("%s\n", resp.c_str());
    std::fflush(stdout);
    if (!watch)
      return 0;
    Sleep(static_cast<DWORD>(interval_ms));
  }
}

int handle_service_command(const std::vector<std::string>& args) {
  if (args.size() < 3) {
    std::fprintf(stderr,
                 "winome-ctl: usage: winome-ctl service <domain> <op> "
                 "[json_params] [--spawn] [--ns <ns>] [--timeout <ms>]\n");
    return 2;
  }
  const std::string& domain = args[1];
  std::string op = args[2];
  if (op == "info")
    op = "service.info";

  std::string params_json = "{}";
  bool auto_spawn = false;
  std::string ns;
  int timeout_ms = 3000;
  int idle_exit_sec = 30;
  for (size_t i = 3; i < args.size(); ++i) {
    if (args[i] == "--spawn") {
      auto_spawn = true;
    } else if (args[i] == "--ns" && i + 1 < args.size()) {
      ns = args[++i];
    } else if (args[i] == "--timeout" && i + 1 < args.size()) {
      timeout_ms = std::max(200, std::atoi(args[++i].c_str()));
    } else if (args[i] == "--idle-exit-sec" && i + 1 < args.size()) {
      idle_exit_sec = std::max(0, std::atoi(args[++i].c_str()));
    } else if (!args[i].empty() && args[i][0] == '{') {
      params_json = args[i];
    }
  }

  winome::WorkerServiceConnectOptions opts;
  opts.domain = domain;
  opts.service_namespace = ns;
  opts.auto_spawn_standalone = auto_spawn;
  opts.standalone_idle_exit_sec = idle_exit_sec;
  opts.connect_timeout_ms = std::min(timeout_ms, 5000);

  winome::WorkerServiceClient client;
  std::string err;
  if (!client.connect(opts, &err)) {
    std::fprintf(stderr, "{\"ok\":false,\"error\":%s}\n",
                 winome::worker_json_escape(err).c_str());
    return 1;
  }

  std::string data_json;
  const bool ok =
      client.request_sync(op, params_json, &data_json, &err, timeout_ms);
  client.disconnect();
  if (ok) {
    std::printf("{\"ok\":true,\"data\":%s}\n",
                data_json.empty() ? "{}" : data_json.c_str());
    std::fflush(stdout);
    return 0;
  }
  std::fprintf(stderr, "{\"ok\":false,\"error\":%s}\n",
               winome::worker_json_escape(err).c_str());
  std::fflush(stderr);
  return 1;
}

bool is_stdin_redirected() {
  HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
  if (h == nullptr || h == INVALID_HANDLE_VALUE)
    return false;
  const DWORD type = GetFileType(h);
  if (type == FILE_TYPE_PIPE || type == FILE_TYPE_DISK)
    return true;
  if (type == FILE_TYPE_CHAR) {
    DWORD mode = 0;
    return GetConsoleMode(h, &mode) == FALSE;
  }
  return false;
}

bool read_handle_bounded(HANDLE h,
                         size_t max_bytes,
                         std::string* out,
                         bool* out_too_large,
                         std::string* out_err) {
  out->clear();
  if (out_too_large != nullptr)
    *out_too_large = false;
  char buf[8192];
  for (;;) {
    DWORD got = 0;
    if (!ReadFile(h, buf, sizeof(buf), &got, nullptr)) {
      const DWORD err = GetLastError();
      if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF)
        break;
      if (out_err != nullptr)
        *out_err = "failed to read input (gle=" + std::to_string(err) + ")";
      return false;
    }
    if (got == 0)
      break;
    if (out->size() + got > max_bytes) {
      if (out_too_large != nullptr)
        *out_too_large = true;
      if (out_err != nullptr) {
        *out_err = "dev batch input exceeds 256 KB IPC limit; split into smaller chunks";
      }
      return false;
    }
    out->append(buf, got);
  }
  return true;
}

bool read_file_utf8_bounded(const std::string& path_utf8,
                            size_t max_bytes,
                            std::string* out,
                            std::string* out_err) {
  if (path_utf8.empty()) {
    if (out_err != nullptr)
      *out_err = "--file requires a file path";
    return false;
  }
  UINT cp = CP_UTF8;
  DWORD flags = MB_ERR_INVALID_CHARS;
  int wlen = MultiByteToWideChar(
      cp, flags, path_utf8.c_str(), static_cast<int>(path_utf8.size()),
      nullptr, 0);
  if (wlen <= 0) {
    cp = CP_ACP;
    flags = 0;
    wlen = MultiByteToWideChar(
        cp, flags, path_utf8.c_str(), static_cast<int>(path_utf8.size()),
        nullptr, 0);
  }
  if (wlen <= 0) {
    if (out_err != nullptr)
      *out_err = "invalid file path encoding";
    return false;
  }
  std::wstring wpath(static_cast<size_t>(wlen), L'\0');
  MultiByteToWideChar(cp, flags, path_utf8.c_str(),
                      static_cast<int>(path_utf8.size()), &wpath[0], wlen);
  HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    if (out_err != nullptr) {
      *out_err = "failed to open --file '" + path_utf8 + "' (gle=" +
                 std::to_string(GetLastError()) + ")";
    }
    return false;
  }
  bool too_large = false;
  const bool ok = read_handle_bounded(h, max_bytes, out, &too_large, out_err);
  CloseHandle(h);
  return ok;
}

bool resolve_dev_batch_input(std::vector<std::string>* args,
                             std::string* out_err) {
  if (args == nullptr || args->size() < 2 || (*args)[0] != "dev" ||
      (*args)[1] != "batch") {
    return true;
  }

  bool has_inline = false;
  bool explicit_stdin = false;
  std::string file_path;
  std::vector<std::string> filtered;
  filtered.reserve(args->size() + 2);
  filtered.push_back((*args)[0]);
  filtered.push_back((*args)[1]);

  for (size_t i = 2; i < args->size(); ++i) {
    const std::string& a = (*args)[i];
    if (a == "--ops" || a == "--json") {
      has_inline = true;
      filtered.push_back(a);
      if (i + 1 < args->size())
        filtered.push_back((*args)[++i]);
    } else if (a == "--tag") {
      filtered.push_back(a);
      if (i + 1 < args->size())
        filtered.push_back((*args)[++i]);
    } else if (a == "--logs" || a == "--stop-on-error" ||
               a == "--summary-only") {
      filtered.push_back(a);
    } else if (a == "--stdin") {
      explicit_stdin = true;
    } else if (a == "--file") {
      if (i + 1 >= args->size()) {
        if (out_err != nullptr)
          *out_err = "--file requires a file path";
        return false;
      }
      file_path = (*args)[++i];
    } else {
      has_inline = true;
      filtered.push_back(a);
    }
  }

  if (has_inline)
    return true;

  std::string payload;
  if (!file_path.empty()) {
    if (!read_file_utf8_bounded(file_path, kMaxIpcRequestBytes, &payload,
                                out_err)) {
      return false;
    }
  } else if (explicit_stdin || is_stdin_redirected()) {
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    if (hin == nullptr || hin == INVALID_HANDLE_VALUE) {
      if (out_err != nullptr)
        *out_err = "stdin handle unavailable";
      return false;
    }
    bool too_large = false;
    if (!read_handle_bounded(hin, kMaxIpcRequestBytes, &payload, &too_large,
                             out_err)) {
      return false;
    }
  } else {
    return true;  // Let ctl_build_request_json emit standard usage error.
  }

  const bool non_ws = payload.find_first_not_of(" \t\r\n") != std::string::npos;
  if (!non_ws) {
    if (out_err != nullptr)
      *out_err = "dev batch input is empty";
    return false;
  }

  filtered.push_back(
      winome::ctl::ctl_batch_payload_is_json(payload) ? "--json" : "--ops");
  filtered.push_back(std::move(payload));
  *args = std::move(filtered);
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  SetConsoleOutputCP(CP_UTF8);
  if (argc < 2) {
    print_usage();
    return 1;
  }

  std::vector<std::string> args;
  args.reserve(static_cast<size_t>(argc - 1));
  for (int i = 1; i < argc; ++i)
    args.emplace_back(argv[i]);

  if (args[0] == "-h" || args[0] == "--help" || args[0] == "help") {
    print_usage();
    return 0;
  }
  if (args[0] == "-v" || args[0] == "--version" || args[0] == "version") {
    std::printf("%s\n", WINOME_VERSION);
    return 0;
  }
  if (args[0] == "logs")
    return handle_logs_command(args);
  if (args[0] == "status")
    return handle_status_watch(args);
  if (args[0] == "service")
    return handle_service_command(args);

  std::string req;
  std::string err;
  if (!resolve_dev_batch_input(&args, &err) ||
      !winome::ctl::ctl_build_request_json(args, &req, &err)) {
    std::fprintf(stderr, "winome-ctl: %s\n", err.c_str());
    return 2;
  }
  if (req.size() + 1 > kMaxIpcRequestBytes) {
    std::fprintf(
        stderr,
        "winome-ctl: request exceeds %zu KB IPC payload limit (%zu bytes); "
        "split batch into smaller chunks\n",
        kMaxIpcRequestBytes / 1024, req.size());
    return 2;
  }

  std::string resp;
  bool timed_out = false;
  DWORD last_err = 0;
  bool busy_timed_out = false;
  // Multi-step developer test sequences (test run / trigger) can legitimately
  // span many seconds; scale client reply timeout accordingly.
  const int pipe_timeout_ms =
      (args[0] == "test" || args[0] == "dev") ? 60000 : 3000;
  if (!query_pipe(req, &resp, pipe_timeout_ms,
                  &timed_out, &last_err, &busy_timed_out)) {
    const char* kind =
        winome::ctl::ctl_classify_pipe_error(last_err, timed_out, busy_timed_out);
    std::fprintf(stderr, "{\"ok\":false,\"error\":\"%s\",\"gle\":%lu}\n",
                 kind, static_cast<unsigned long>(last_err));
    std::fflush(stderr);
    return 1;
  }

  std::printf("%s\n", resp.c_str());
  std::fflush(stdout);
  return (resp.find("\"ok\":true") != std::string::npos) ? 0 : 1;
}
