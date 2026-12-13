// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "worker-protocol.h"

#include <sddl.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace winome {
namespace {

bool hex4_to_u16(const std::string& s, size_t pos, uint16_t* out) {
  if (pos + 4 > s.size())
    return false;
  uint16_t val = 0;
  for (size_t i = 0; i < 4; ++i) {
    char c = s[pos + i];
    uint16_t d = 0;
    if (c >= '0' && c <= '9')
      d = static_cast<uint16_t>(c - '0');
    else if (c >= 'a' && c <= 'f')
      d = static_cast<uint16_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F')
      d = static_cast<uint16_t>(c - 'A' + 10);
    else
      return false;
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

void skip_ws(const std::string& s, size_t* pos) {
  while (*pos < s.size() &&
         std::isspace(static_cast<unsigned char>(s[*pos]))) {
    ++(*pos);
  }
}

bool parse_json_string_at(const std::string& s, size_t* pos, std::string* out) {
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '"')
    return false;
  ++(*pos);
  std::string res;
  while (*pos < s.size()) {
    char ch = s[(*pos)++];
    if (ch == '"') {
      if (out != nullptr)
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
          if (w1 >= 0xD800 && w1 <= 0xDBFF && *pos + 6 <= s.size() &&
              s[*pos] == '\\' && s[*pos + 1] == 'u') {
            uint16_t w2 = 0;
            if (hex4_to_u16(s, *pos + 2, &w2) && w2 >= 0xDC00 && w2 <= 0xDFFF) {
              *pos += 6;
              cp = 0x10000u +
                   ((static_cast<uint32_t>(w1 - 0xD800u)) << 10) +
                   static_cast<uint32_t>(w2 - 0xDC00u);
            }
          }
          append_utf8_codepoint(cp, &res);
          break;
        }
        default: res.push_back(esc); break;
      }
    } else {
      res.push_back(ch);
    }
  }
  return false;
}

bool skip_json_value(const std::string& s, size_t* pos) {
  skip_ws(s, pos);
  if (*pos >= s.size())
    return false;
  char c = s[*pos];
  if (c == '"')
    return parse_json_string_at(s, pos, nullptr);
  if (c == '{' || c == '[') {
    char open = c;
    char close = (c == '{') ? '}' : ']';
    int depth = 1;
    ++(*pos);
    while (*pos < s.size() && depth > 0) {
      if (s[*pos] == '"') {
        if (!parse_json_string_at(s, pos, nullptr))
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
  size_t start = *pos;
  while (*pos < s.size() && s[*pos] != ',' && s[*pos] != '}' &&
         s[*pos] != ']' && !std::isspace(static_cast<unsigned char>(s[*pos]))) {
    ++(*pos);
  }
  return *pos > start;
}

// Finds a top-level key in a JSON object and returns the [val_start, val_end) span.
bool find_top_level_key(const std::string& json,
                        const char* target_key,
                        size_t* out_val_start,
                        size_t* out_val_end) {
  if (target_key == nullptr)
    return false;
  size_t pos = 0;
  skip_ws(json, &pos);
  if (pos >= json.size() || json[pos] != '{')
    return false;
  ++pos;
  while (pos < json.size()) {
    skip_ws(json, &pos);
    if (pos >= json.size() || json[pos] == '}')
      return false;
    if (json[pos] == ',') {
      ++pos;
      continue;
    }
    std::string key;
    if (!parse_json_string_at(json, &pos, &key))
      return false;
    skip_ws(json, &pos);
    if (pos >= json.size() || json[pos] != ':')
      return false;
    ++pos;
    skip_ws(json, &pos);
    size_t val_start = pos;
    if (!skip_json_value(json, &pos))
      return false;
    size_t val_end = pos;
    if (key == target_key) {
      *out_val_start = val_start;
      *out_val_end = val_end;
      return true;
    }
  }
  return false;
}

std::wstring sanitize_token_w(const std::string& s) {
  std::wstring out;
  out.reserve(s.size());
  for (unsigned char ch : s) {
    if (std::isalnum(ch) || ch == '_' || ch == '-')
      out.push_back(static_cast<wchar_t>(ch));
    else
      out.push_back(L'_');
  }
  return out.empty() ? L"default" : out;
}

bool wait_overlapped(HANDLE pipe,
                     OVERLAPPED* ov,
                     DWORD* out_transferred,
                     DWORD timeout_ms,
                     HANDLE cancel_event,
                     bool* out_timed_out) {
  if (out_timed_out != nullptr)
    *out_timed_out = false;

  HANDLE handles[2] = {ov->hEvent, cancel_event};
  const DWORD count = (cancel_event != nullptr) ? 2 : 1;
  const DWORD wait_rc =
      WaitForMultipleObjects(count, handles, FALSE, timeout_ms);
  if (wait_rc == WAIT_OBJECT_0) {
    return GetOverlappedResult(pipe, ov, out_transferred, FALSE) != FALSE;
  }

  // Timeout or cancel: ALWAYS cancel in-flight I/O and wait for completion so
  // the kernel never writes into our stack-allocated OVERLAPPED after return.
  CancelIoEx(pipe, ov);
  DWORD transferred = 0;
  if (GetOverlappedResult(pipe, ov, &transferred, TRUE)) {
    // I/O completed just before cancellation took effect; preserve the
    // transferred byte count so the byte stream never drops bytes mid-frame.
    if (out_transferred != nullptr)
      *out_transferred = transferred;
    return true;
  }
  if (wait_rc == WAIT_TIMEOUT && out_timed_out != nullptr)
    *out_timed_out = true;
  return false;
}

}  // namespace

bool worker_frame_encode(const std::string& payload, std::string* out_wire) {
  if (out_wire == nullptr || payload.size() > kMaxWorkerFrameBytes)
    return false;
  const uint32_t n = static_cast<uint32_t>(payload.size());
  out_wire->clear();
  out_wire->resize(4 + payload.size());
  (*out_wire)[0] = static_cast<char>(n & 0xFFu);
  (*out_wire)[1] = static_cast<char>((n >> 8) & 0xFFu);
  (*out_wire)[2] = static_cast<char>((n >> 16) & 0xFFu);
  (*out_wire)[3] = static_cast<char>((n >> 24) & 0xFFu);
  if (!payload.empty())
    std::memcpy(&(*out_wire)[4], payload.data(), payload.size());
  return true;
}

size_t worker_frame_decode_next(const char* data,
                                size_t len,
                                std::string* out_payload,
                                bool* out_error) {
  if (out_error != nullptr)
    *out_error = false;
  if (data == nullptr || len < 4)
    return 0;
  const uint32_t n =
      static_cast<uint32_t>(static_cast<unsigned char>(data[0])) |
      (static_cast<uint32_t>(static_cast<unsigned char>(data[1])) << 8) |
      (static_cast<uint32_t>(static_cast<unsigned char>(data[2])) << 16) |
      (static_cast<uint32_t>(static_cast<unsigned char>(data[3])) << 24);
  if (n > kMaxWorkerFrameBytes) {
    if (out_error != nullptr)
      *out_error = true;
    return 0;
  }
  if (len < 4u + static_cast<size_t>(n))
    return 0;
  if (out_payload != nullptr)
    out_payload->assign(data + 4, n);
  return 4u + static_cast<size_t>(n);
}

std::wstring worker_pipe_name(DWORD parent_pid,
                              const std::string& domain,
                              uint64_t generation) {
  return L"\\\\.\\pipe\\WINOME_Worker_" + std::to_wstring(parent_pid) + L"_" +
         sanitize_token_w(domain) + L"_" + std::to_wstring(generation);
}

std::wstring worker_shm_name(DWORD parent_pid,
                             const std::string& domain,
                             const std::string& slot,
                             uint64_t generation) {
  return L"Local\\WINOME_SHM_" + std::to_wstring(parent_pid) + L"_" +
         sanitize_token_w(domain) + L"_" + sanitize_token_w(slot) + L"_" +
         std::to_wstring(generation);
}

std::wstring worker_service_pipe_name(const std::string& domain,
                                      const std::string& ns) {
  std::wstring name = L"\\\\.\\pipe\\WINOME_Service_";
  if (!ns.empty())
    name += sanitize_token_w(ns) + L"_";
  name += sanitize_token_w(domain);
  return name;
}

std::wstring worker_service_mutex_name(const std::string& domain,
                                       const std::string& ns) {
  std::wstring name = L"Local\\WINOME_ServiceMutex_";
  if (!ns.empty())
    name += sanitize_token_w(ns) + L"_";
  name += sanitize_token_w(domain);
  return name;
}

std::wstring worker_build_user_dacl_sddl() {
  HANDLE token = nullptr;
  std::wstring user_sid;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed > 0) {
      std::vector<uint8_t> buf(needed);
      if (GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
        auto* tu = reinterpret_cast<TOKEN_USER*>(buf.data());
        LPWSTR sid_str = nullptr;
        if (ConvertSidToStringSidW(tu->User.Sid, &sid_str) && sid_str != nullptr) {
          user_sid = sid_str;
          LocalFree(sid_str);
        }
      }
    }
    CloseHandle(token);
  }
  std::wstring sddl = L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;IU)";
  if (!user_sid.empty())
    sddl += L"(A;;GA;;;" + user_sid + L")";
  else
    sddl += L"(A;;GA;;;AU)";
  return sddl;
}

std::wstring worker_build_user_sddl() {
  return worker_build_user_dacl_sddl() + L"S:(ML;;NW;;;ME)";
}

std::string worker_json_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 2);
  out.push_back('"');
  for (unsigned char ch : s) {
    switch (ch) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (ch < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
          out += buf;
        } else {
          out.push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

bool worker_json_get_raw(const std::string& json,
                         const char* key,
                         std::string* out) {
  size_t s = 0, e = 0;
  if (!find_top_level_key(json, key, &s, &e))
    return false;
  if (out != nullptr)
    *out = json.substr(s, e - s);
  return true;
}

bool worker_json_split_array(const std::string& array_json,
                             std::vector<std::string>* out_items) {
  if (out_items == nullptr)
    return false;
  out_items->clear();
  size_t pos = 0;
  skip_ws(array_json, &pos);
  if (pos >= array_json.size() || array_json[pos] != '[')
    return false;
  ++pos;
  while (pos < array_json.size()) {
    skip_ws(array_json, &pos);
    if (pos >= array_json.size())
      return false;
    if (array_json[pos] == ']')
      return true;
    const size_t start = pos;
    if (!skip_json_value(array_json, &pos))
      return false;
    out_items->push_back(array_json.substr(start, pos - start));
    skip_ws(array_json, &pos);
    if (pos < array_json.size() && array_json[pos] == ',') {
      ++pos;
      continue;
    }
    if (pos < array_json.size() && array_json[pos] == ']')
      return true;
    return false;
  }
  return false;
}

bool worker_json_get_string(const std::string& json,
                            const char* key,
                            std::string* out) {
  size_t s = 0, e = 0;
  if (!find_top_level_key(json, key, &s, &e))
    return false;
  size_t pos = s;
  return parse_json_string_at(json, &pos, out);
}

bool worker_json_get_int64(const std::string& json,
                           const char* key,
                           int64_t* out) {
  std::string raw;
  if (!worker_json_get_raw(json, key, &raw) || raw.empty())
    return false;
  char* endp = nullptr;
  long long v = std::strtoll(raw.c_str(), &endp, 10);
  if (endp == raw.c_str() || *endp != '\0')
    return false;
  if (out != nullptr)
    *out = static_cast<int64_t>(v);
  return true;
}

bool worker_json_get_uint64(const std::string& json,
                            const char* key,
                            uint64_t* out) {
  std::string raw;
  if (!worker_json_get_raw(json, key, &raw) || raw.empty() || raw[0] == '-')
    return false;
  char* endp = nullptr;
  unsigned long long v = std::strtoull(raw.c_str(), &endp, 10);
  if (endp == raw.c_str() || *endp != '\0')
    return false;
  if (out != nullptr)
    *out = static_cast<uint64_t>(v);
  return true;
}

bool worker_json_get_double(const std::string& json,
                            const char* key,
                            double* out) {
  std::string raw;
  if (!worker_json_get_raw(json, key, &raw) || raw.empty())
    return false;
  char* endp = nullptr;
  double v = std::strtod(raw.c_str(), &endp);
  if (endp == raw.c_str() || *endp != '\0')
    return false;
  if (out != nullptr)
    *out = v;
  return true;
}

bool worker_json_get_bool(const std::string& json,
                          const char* key,
                          bool* out) {
  std::string raw;
  if (!worker_json_get_raw(json, key, &raw))
    return false;
  if (raw == "true") {
    if (out != nullptr)
      *out = true;
    return true;
  }
  if (raw == "false") {
    if (out != nullptr)
      *out = false;
    return true;
  }
  return false;
}

// --- WorkerPipeChannel -------------------------------------------------------

WorkerPipeChannel::~WorkerPipeChannel() {
  close();
}

bool WorkerPipeChannel::create_server(const std::wstring& pipe_name) {
  close();

  auto create_pipe_with_sddl = [&](const std::wstring& sddl) -> HANDLE {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
      sa.lpSecurityDescriptor = sd;
    }
    HANDLE pipe = CreateNamedPipeW(
        pipe_name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
            PIPE_REJECT_REMOTE_CLIENTS,
        1, 65536, 65536, 0, sd ? &sa : nullptr);
    const DWORD err = (pipe == INVALID_HANDLE_VALUE) ? GetLastError() : 0;
    if (sd != nullptr)
      LocalFree(sd);
    if (pipe == INVALID_HANDLE_VALUE)
      SetLastError(err);
    return pipe;
  };

  HANDLE h = create_pipe_with_sddl(worker_build_user_sddl());
  if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PRIVILEGE_NOT_HELD) {
    h = create_pipe_with_sddl(worker_build_user_dacl_sddl());
  }

  if (h == INVALID_HANDLE_VALUE)
    return false;

  HANDLE rev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  HANDLE wev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (rev == nullptr || wev == nullptr) {
    if (rev != nullptr) CloseHandle(rev);
    if (wev != nullptr) CloseHandle(wev);
    CloseHandle(h);
    return false;
  }

  std::lock_guard<std::mutex> lk(state_mu_);
  pipe_ = h;
  read_event_ = rev;
  write_event_ = wev;
  is_server_ = true;
  return true;
}

bool WorkerPipeChannel::create_server_multi(const std::wstring& pipe_name,
                                            DWORD max_instances) {
  close();

  const DWORD clamped_instances =
      (max_instances == 0) ? 1u : max_instances;
  auto create_pipe_with_sddl = [&](const std::wstring& sddl) -> HANDLE {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
      sa.lpSecurityDescriptor = sd;
    }
    HANDLE pipe = CreateNamedPipeW(
        pipe_name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
            PIPE_REJECT_REMOTE_CLIENTS,
        clamped_instances, 65536, 65536, 0, sd ? &sa : nullptr);
    const DWORD err = (pipe == INVALID_HANDLE_VALUE) ? GetLastError() : 0;
    if (sd != nullptr)
      LocalFree(sd);
    if (pipe == INVALID_HANDLE_VALUE)
      SetLastError(err);
    return pipe;
  };

  HANDLE h = create_pipe_with_sddl(worker_build_user_sddl());
  if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PRIVILEGE_NOT_HELD) {
    h = create_pipe_with_sddl(worker_build_user_dacl_sddl());
  }

  if (h == INVALID_HANDLE_VALUE)
    return false;

  HANDLE rev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  HANDLE wev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (rev == nullptr || wev == nullptr) {
    if (rev != nullptr) CloseHandle(rev);
    if (wev != nullptr) CloseHandle(wev);
    CloseHandle(h);
    return false;
  }

  std::lock_guard<std::mutex> lk(state_mu_);
  pipe_ = h;
  read_event_ = rev;
  write_event_ = wev;
  is_server_ = true;
  return true;
}

bool WorkerPipeChannel::accept_client(DWORD timeout_ms, HANDLE cancel_event) {
  HANDLE pipe = INVALID_HANDLE_VALUE;
  HANDLE rev = nullptr;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    if (pipe_ == INVALID_HANDLE_VALUE || !is_server_)
      return false;
    pipe = pipe_;
    rev = read_event_;
  }

  ResetEvent(rev);
  OVERLAPPED ov{};
  ov.hEvent = rev;
  if (ConnectNamedPipe(pipe, &ov))
    return true;
  DWORD err = GetLastError();
  if (err == ERROR_PIPE_CONNECTED)
    return true;
  if (err != ERROR_IO_PENDING)
    return false;

  DWORD transferred = 0;
  return wait_overlapped(pipe, &ov, &transferred, timeout_ms, cancel_event,
                         nullptr);
}

bool WorkerPipeChannel::connect_client(const std::wstring& pipe_name,
                                       DWORD timeout_ms,
                                       HANDLE cancel_event) {
  close();
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

  HANDLE h = INVALID_HANDLE_VALUE;
  while (true) {
    if (cancel_event != nullptr &&
        WaitForSingleObject(cancel_event, 0) == WAIT_OBJECT_0) {
      return false;
    }
    h = CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                    OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (h != INVALID_HANDLE_VALUE)
      break;
    const DWORD err = GetLastError();
    if (err != ERROR_PIPE_BUSY && err != ERROR_FILE_NOT_FOUND)
      return false;
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline)
      return false;
    const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - now)
                            .count();
    const DWORD step =
        static_cast<DWORD>(std::min<long long>(rem_ms, 50));
    if (err == ERROR_PIPE_BUSY) {
      WaitNamedPipeW(pipe_name.c_str(), step);
    } else if (cancel_event != nullptr) {
      if (WaitForSingleObject(cancel_event, step) == WAIT_OBJECT_0)
        return false;
    } else {
      Sleep(step);
    }
  }

  HANDLE rev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  HANDLE wev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (rev == nullptr || wev == nullptr) {
    if (rev != nullptr) CloseHandle(rev);
    if (wev != nullptr) CloseHandle(wev);
    CloseHandle(h);
    return false;
  }

  std::lock_guard<std::mutex> lk(state_mu_);
  pipe_ = h;
  read_event_ = rev;
  write_event_ = wev;
  is_server_ = false;
  return true;
}

void WorkerPipeChannel::set_event_broadcast_cb(
    std::function<void(const std::string&)> cb,
    bool virtual_sink) {
  std::lock_guard<std::mutex> lk(state_mu_);
  event_broadcast_cb_ = std::move(cb);
  virtual_sink_ = virtual_sink && static_cast<bool>(event_broadcast_cb_);
}

bool WorkerPipeChannel::is_open() const {
  std::lock_guard<std::mutex> lk(state_mu_);
  return pipe_ != INVALID_HANDLE_VALUE || virtual_sink_;
}

bool WorkerPipeChannel::read_exact(void* dst,
                                   size_t bytes,
                                   DWORD timeout_ms,
                                   HANDLE cancel_event,
                                   bool* out_timed_out) {
  if (out_timed_out != nullptr)
    *out_timed_out = false;
  HANDLE pipe = INVALID_HANDLE_VALUE;
  HANDLE rev = nullptr;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    pipe = pipe_;
    rev = read_event_;
  }
  if (pipe == INVALID_HANDLE_VALUE || rev == nullptr)
    return false;

  auto* out = static_cast<uint8_t*>(dst);
  size_t done = 0;
  const auto deadline =
      (timeout_ms == INFINITE)
          ? std::chrono::steady_clock::time_point::max()
          : (std::chrono::steady_clock::now() +
             std::chrono::milliseconds(timeout_ms));

  while (done < bytes) {
    DWORD step_timeout = INFINITE;
    if (timeout_ms != INFINITE) {
      auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        if (out_timed_out != nullptr && done == 0)
          *out_timed_out = true;
        return false;
      }
      step_timeout = static_cast<DWORD>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count());
      if (step_timeout == 0)
        step_timeout = 1;
    }

    ResetEvent(rev);
    OVERLAPPED ov{};
    ov.hEvent = rev;
    DWORD got = 0;
    const DWORD want = static_cast<DWORD>(
        std::min<size_t>(bytes - done, 65536u));
    if (!ReadFile(pipe, out + done, want, &got, &ov)) {
      const DWORD err = GetLastError();
      if (err != ERROR_IO_PENDING)
        return false;
      bool timed_out = false;
      if (!wait_overlapped(pipe, &ov, &got, step_timeout, cancel_event,
                           &timed_out)) {
        if (timed_out && done == 0 && out_timed_out != nullptr)
          *out_timed_out = true;
        return false;
      }
    }
    if (got == 0)
      return false;
    done += got;
  }
  return true;
}

bool WorkerPipeChannel::write_exact(const void* src,
                                    size_t bytes,
                                    DWORD timeout_ms,
                                    HANDLE cancel_event) {
  std::lock_guard<std::mutex> wlk(write_mu_);
  HANDLE pipe = INVALID_HANDLE_VALUE;
  HANDLE wev = nullptr;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    pipe = pipe_;
    wev = write_event_;
  }
  if (pipe == INVALID_HANDLE_VALUE || wev == nullptr)
    return false;

  const auto* in = static_cast<const uint8_t*>(src);
  size_t done = 0;
  const auto deadline =
      (timeout_ms == INFINITE)
          ? std::chrono::steady_clock::time_point::max()
          : (std::chrono::steady_clock::now() +
             std::chrono::milliseconds(timeout_ms));

  while (done < bytes) {
    DWORD step_timeout = INFINITE;
    if (timeout_ms != INFINITE) {
      auto now = std::chrono::steady_clock::now();
      if (now >= deadline)
        return false;
      step_timeout = static_cast<DWORD>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count());
      if (step_timeout == 0)
        step_timeout = 1;
    }

    ResetEvent(wev);
    OVERLAPPED ov{};
    ov.hEvent = wev;
    DWORD written = 0;
    const DWORD chunk = static_cast<DWORD>(
        std::min<size_t>(bytes - done, 65536u));
    if (!WriteFile(pipe, in + done, chunk, &written, &ov)) {
      const DWORD err = GetLastError();
      if (err != ERROR_IO_PENDING)
        return false;
      if (!wait_overlapped(pipe, &ov, &written, step_timeout, cancel_event,
                           nullptr)) {
        return false;
      }
    }
    if (written == 0)
      return false;
    done += written;
  }
  return true;
}

bool WorkerPipeChannel::read_frame(std::string* out_payload,
                                   DWORD timeout_ms,
                                   HANDLE cancel_event,
                                   bool* out_timed_out) {
  if (out_timed_out != nullptr)
    *out_timed_out = false;
  uint8_t hdr[4] = {};
  if (!read_exact(hdr, 4, timeout_ms, cancel_event, out_timed_out))
    return false;
  const uint32_t len =
      static_cast<uint32_t>(hdr[0]) |
      (static_cast<uint32_t>(hdr[1]) << 8) |
      (static_cast<uint32_t>(hdr[2]) << 16) |
      (static_cast<uint32_t>(hdr[3]) << 24);
  if (len > kMaxWorkerFrameBytes)
    return false;
  std::string payload(len, '\0');
  if (len > 0) {
    const DWORD body_timeout = (timeout_ms == INFINITE) ? INFINITE
                                                        : std::max<DWORD>(timeout_ms, 2000);
    if (!read_exact(&payload[0], len, body_timeout, cancel_event, nullptr))
      return false;
  }
  if (out_payload != nullptr)
    *out_payload = std::move(payload);
  return true;
}

bool WorkerPipeChannel::write_frame(const std::string& payload,
                                    DWORD timeout_ms,
                                    HANDLE cancel_event) {
  std::function<void(const std::string&)> bcast;
  bool has_pipe = false;
  bool virtual_only = false;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    bcast = event_broadcast_cb_;
    has_pipe = (pipe_ != INVALID_HANDLE_VALUE);
    virtual_only = (!has_pipe && virtual_sink_);
  }

  if (bcast && payload.find("\"type\":\"event\"") != std::string::npos)
    bcast(payload);

  if (virtual_only)
    return true;
  if (!has_pipe)
    return false;

  std::string wire;
  if (!worker_frame_encode(payload, &wire))
    return false;
  return write_exact(wire.data(), wire.size(), timeout_ms, cancel_event);
}

void WorkerPipeChannel::close() {
  HANDLE pipe = INVALID_HANDLE_VALUE;
  HANDLE rev = nullptr;
  HANDLE wev = nullptr;
  bool srv = false;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    pipe = pipe_;
    rev = read_event_;
    wev = write_event_;
    srv = is_server_;
    pipe_ = INVALID_HANDLE_VALUE;
    read_event_ = nullptr;
    write_event_ = nullptr;
    is_server_ = false;
    virtual_sink_ = false;
  }
  if (pipe != INVALID_HANDLE_VALUE) {
    CancelIoEx(pipe, nullptr);
    if (srv)
      DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
  }
  if (rev != nullptr)
    CloseHandle(rev);
  if (wev != nullptr)
    CloseHandle(wev);
}

}  // namespace winome
