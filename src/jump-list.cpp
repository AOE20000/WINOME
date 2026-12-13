// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-injection Windows Jump List parser reading AutomaticDestinations and
// CustomDestinations files in read-only share mode.

#include "jump-list.h"

#include "config.h"
#include "host-utils.h"

#include <objbase.h>
#include <objidl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace winome {
namespace {

std::string wide_to_utf8_jl(const std::wstring& w) {
  if (w.empty())
    return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(),
                                    static_cast<int>(w.size()), nullptr, 0,
                                    nullptr, nullptr);
  if (n <= 0)
    return {};
  std::string out(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                      &out[0], n, nullptr, nullptr);
  return out;
}

std::wstring utf8_to_wide_jl(const std::string& s) {
  if (s.empty())
    return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                                    static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0)
    return {};
  std::wstring out(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                      &out[0], n);
  return out;
}

bool starts_with_ci(const std::wstring& s, const wchar_t* prefix) {
  const size_t plen = wcslen(prefix);
  if (s.size() < plen)
    return false;
  return _wcsnicmp(s.c_str(), prefix, plen) == 0 &&
         (s.size() == plen || s[plen] == L'\\' || s[plen] == L'/');
}

std::wstring replace_known_prefix(const std::wstring& path,
                                  const wchar_t* env_var,
                                  const wchar_t* fallback_prefix,
                                  const wchar_t* guid_str) {
  wchar_t env_buf[MAX_PATH] = {};
  std::wstring base;
  if (env_var != nullptr) {
    const DWORD n = GetEnvironmentVariableW(env_var, env_buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
      base.assign(env_buf, n);
  }
  if (base.empty() && fallback_prefix != nullptr)
    base = fallback_prefix;
  if (base.empty())
    return {};
  if (!starts_with_ci(path, base.c_str()))
    return {};
  return std::wstring(guid_str) + path.substr(base.size());
}

std::string stem_label_from_path(const std::wstring& path) {
  if (path.empty())
    return {};
  const size_t slash = path.find_last_of(L"\\/");
  std::wstring name = (slash == std::wstring::npos) ? path : path.substr(slash + 1);
  if (name.empty() && slash != std::wstring::npos && slash > 0) {
    const size_t prev = path.find_last_of(L"\\/", slash - 1);
    name = (prev == std::wstring::npos)
               ? path.substr(0, slash)
               : path.substr(prev + 1, slash - prev - 1);
  }
  return wide_to_utf8_jl(name);
}

bool extract_entry_from_shell_link_stream(IStream* stream,
                                          bool is_task,
                                          JumpListEntry* out) {
  if (stream == nullptr || out == nullptr)
    return false;
  IShellLinkW* sl = nullptr;
  if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IShellLinkW, reinterpret_cast<void**>(&sl))) ||
      sl == nullptr) {
    return false;
  }
  IPersistStream* ps = nullptr;
  bool ok = false;
  if (SUCCEEDED(sl->QueryInterface(IID_IPersistStream,
                                   reinterpret_cast<void**>(&ps))) &&
      ps != nullptr) {
    if (SUCCEEDED(ps->Load(stream))) {
      wchar_t target[MAX_PATH * 2] = {};
      wchar_t args[1024] = {};
      wchar_t desc[256] = {};
      (void)sl->GetPath(target, MAX_PATH * 2, nullptr, SLGP_RAWPATH);
      (void)sl->GetArguments(args, 1024);
      (void)sl->GetDescription(desc, 256);

      if (target[0] != L'\0') {
        out->target_path = target;
        out->arguments = args;
        out->is_task = is_task;
        if (desc[0] != L'\0' && desc[0] != L'@')
          out->title = wide_to_utf8_jl(desc);
        if (out->title.empty())
          out->title = stem_label_from_path(out->target_path);
        ok = !out->title.empty();
      }
    }
    ps->Release();
  }
  sl->Release();
  return ok;
}

void parse_automatic_destinations_file(const std::wstring& file_path,
                                       size_t max_items,
                                       std::vector<JumpListEntry>* out,
                                       std::unordered_set<std::wstring>* seen) {
  if (GetFileAttributesW(file_path.c_str()) == INVALID_FILE_ATTRIBUTES)
    return;
  IStorage* stg = nullptr;
  const HRESULT hr = StgOpenStorageEx(
      file_path.c_str(), STGM_READ | STGM_SHARE_DENY_NONE, STGFMT_STORAGE, 0,
      nullptr, nullptr, IID_IStorage, reinterpret_cast<void**>(&stg));
  if (FAILED(hr) || stg == nullptr)
    return;

  IEnumSTATSTG* en = nullptr;
  if (SUCCEEDED(stg->EnumElements(0, nullptr, 0, &en)) && en != nullptr) {
    STATSTG stat{};
    while (out->size() < max_items && en->Next(1, &stat, nullptr) == S_OK) {
      if (stat.pwcsName != nullptr) {
        if (stat.type == STGTY_STREAM &&
            _wcsicmp(stat.pwcsName, L"DestList") != 0 &&
            stat.cbSize.QuadPart > 76 && stat.cbSize.QuadPart < 512 * 1024) {
          IStream* stream = nullptr;
          if (SUCCEEDED(stg->OpenStream(stat.pwcsName, nullptr,
                                        STGM_READ | STGM_SHARE_EXCLUSIVE, 0,
                                        &stream)) &&
              stream != nullptr) {
            JumpListEntry entry;
            if (extract_entry_from_shell_link_stream(stream, false, &entry)) {
              std::wstring dedup = entry.target_path + L"|" + entry.arguments;
              std::transform(dedup.begin(), dedup.end(), dedup.begin(),
                             [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
              if (seen->insert(dedup).second)
                out->push_back(std::move(entry));
            }
            stream->Release();
          }
        }
        CoTaskMemFree(stat.pwcsName);
      }
    }
    en->Release();
  }
  stg->Release();
}

void parse_custom_destinations_file(const std::wstring& file_path,
                                    size_t max_items,
                                    std::vector<JumpListEntry>* out,
                                    std::unordered_set<std::wstring>* seen) {
  HANDLE f = CreateFileW(file_path.c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE)
    return;
  LARGE_INTEGER sz{};
  if (!GetFileSizeEx(f, &sz) || sz.QuadPart < 80 || sz.QuadPart > 2 * 1024 * 1024) {
    CloseHandle(f);
    return;
  }
  std::vector<BYTE> buf(static_cast<size_t>(sz.QuadPart));
  DWORD got = 0;
  const BOOL ok = ReadFile(f, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr);
  CloseHandle(f);
  if (!ok || got < 80)
    return;

  // ShellLinkHeader signature: HeaderSize=0x0000004C + CLSID_ShellLink.
  static constexpr BYTE kLnkSig[20] = {
      0x4C, 0x00, 0x00, 0x00,
      0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
      0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46,
  };
  for (size_t pos = 0; pos + sizeof(kLnkSig) < got && out->size() < max_items; ++pos) {
    if (memcmp(buf.data() + pos, kLnkSig, sizeof(kLnkSig)) != 0)
      continue;
    IStream* mem = SHCreateMemStream(buf.data() + pos, static_cast<UINT>(got - pos));
    if (mem != nullptr) {
      JumpListEntry entry;
      if (extract_entry_from_shell_link_stream(mem, true, &entry)) {
        std::wstring dedup = entry.target_path + L"|" + entry.arguments;
        std::transform(dedup.begin(), dedup.end(), dedup.begin(),
                       [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
        if (seen->insert(dedup).second)
          out->push_back(std::move(entry));
      }
      mem->Release();
    }
    pos += 76;
  }
}

struct CachedJumpList {
  ULONGLONG fetched_ms = 0;
  std::vector<JumpListEntry> items;
};

std::mutex g_jl_mu;
std::unordered_map<std::string, CachedJumpList> g_jl_cache;

}  // namespace

std::wstring jump_list_normalize_known_folder_path(const std::wstring& path) {
  if (path.empty())
    return {};
  std::wstring norm = path;
  std::replace(norm.begin(), norm.end(), L'/', L'\\');

  // Check more-specific prefixes first (Program Files (x86) before Program Files,
  // System32 before Windows).
  std::wstring r;
  r = replace_known_prefix(norm, L"ProgramFiles(x86)",
                           L"C:\\Program Files (x86)",
                           L"{7C5A40EF-A0FB-4BFC-874A-C0F2E0B9FA8E}");
  if (!r.empty()) return r;
  r = replace_known_prefix(norm, L"ProgramW6432",
                           L"C:\\Program Files",
                           L"{6D809377-6AF0-444B-8957-A3773F02200E}");
  if (!r.empty()) return r;
  r = replace_known_prefix(norm, nullptr,
                           L"C:\\Windows\\System32",
                           L"{1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}");
  if (!r.empty()) return r;
  r = replace_known_prefix(norm, L"SystemRoot",
                           L"C:\\Windows",
                           L"{F38BF404-1D43-42F2-9305-67DE0B28FC23}");
  if (!r.empty()) return r;
  return norm;
}

std::string jump_list_compute_app_id_hash(const std::wstring& app_id) {
  if (app_id.empty())
    return {};
  // Documented Windows Jump List CRC-64 (reflected polynomial 0x92C64265D32139A4)
  // over UTF-16LE bytes of the uppercased AppID string.
  static uint64_t table[256] = {};
  static bool init = false;
  if (!init) {
    constexpr uint64_t kPoly = 0x92C64265D32139A4ULL;
    for (uint64_t i = 0; i < 256; ++i) {
      uint64_t crc = i;
      for (int b = 0; b < 8; ++b)
        crc = (crc & 1ULL) ? ((crc >> 1) ^ kPoly) : (crc >> 1);
      table[i] = crc;
    }
    init = true;
  }

  uint64_t crc = 0xFFFFFFFFFFFFFFFFULL;
  for (wchar_t raw_ch : app_id) {
    const uint16_t ch = static_cast<uint16_t>(towupper(raw_ch));
    const uint8_t lo = static_cast<uint8_t>(ch & 0xFFu);
    const uint8_t hi = static_cast<uint8_t>((ch >> 8) & 0xFFu);
    crc = table[(crc ^ lo) & 0xFFu] ^ (crc >> 8);
    crc = table[(crc ^ hi) & 0xFFu] ^ (crc >> 8);
  }
  char hex[20];
  std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(crc));
  return hex;
}

std::vector<JumpListEntry> jump_list_query_for_app(const std::string& app_id,
                                                   const std::wstring& exe_path,
                                                   size_t max_items) {
  if (max_items == 0)
    return {};
  const std::string cache_key = app_id + "|" + wide_to_utf8_jl(exe_path);
  const ULONGLONG now = GetTickCount64();
  {
    std::lock_guard<std::mutex> lk(g_jl_mu);
    auto it = g_jl_cache.find(cache_key);
    if (it != g_jl_cache.end() && now >= it->second.fetched_ms &&
        (now - it->second.fetched_ms) < 30000ULL) {
      return it->second.items;
    }
  }

  wchar_t appdata[MAX_PATH] = {};
  const DWORD n = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
  if (n == 0 || n >= MAX_PATH)
    return {};
  const std::wstring recent_dir =
      std::wstring(appdata, n) + L"\\Microsoft\\Windows\\Recent";

  std::vector<std::string> candidate_hashes;
  auto push_hash = [&](const std::wstring& id) {
    if (id.empty())
      return;
    const std::string h = jump_list_compute_app_id_hash(id);
    if (!h.empty() && std::find(candidate_hashes.begin(),
                                candidate_hashes.end(), h) == candidate_hashes.end()) {
      candidate_hashes.push_back(h);
    }
  };

  if (!app_id.empty())
    push_hash(utf8_to_wide_jl(app_id));
  if (!exe_path.empty()) {
    push_hash(jump_list_normalize_known_folder_path(exe_path));
    push_hash(exe_path);
  }

  std::vector<JumpListEntry> out;
  std::unordered_set<std::wstring> seen;
  HRESULT hr_com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  for (const auto& h : candidate_hashes) {
    if (out.size() >= max_items)
      break;
    const std::wstring wh = utf8_to_wide_jl(h);
    parse_custom_destinations_file(
        recent_dir + L"\\CustomDestinations\\" + wh + L".customDestinations-ms",
        max_items, &out, &seen);
    if (out.size() < max_items) {
      parse_automatic_destinations_file(
          recent_dir + L"\\AutomaticDestinations\\" + wh +
              L".automaticDestinations-ms",
          max_items, &out, &seen);
    }
  }
  if (SUCCEEDED(hr_com))
    CoUninitialize();

  {
    std::lock_guard<std::mutex> lk(g_jl_mu);
    g_jl_cache[cache_key] = CachedJumpList{now, out};
  }
  return out;
}

bool jump_list_launch_entry(const JumpListEntry& entry) {
  if (entry.target_path.empty())
    return false;
  if (should_deelevate_launch(is_process_elevated(), false,
                              get_config().deelevate_launched_apps)) {
    if (shell_execute_deelevated(entry.target_path, entry.arguments, L"",
                                 SW_SHOWNORMAL)) {
      return true;
    }
  }
  SHELLEXECUTEINFOW sei{};
  sei.cbSize = sizeof(sei);
  sei.fMask = SEE_MASK_FLAG_NO_UI;
  sei.lpVerb = L"open";
  sei.lpFile = entry.target_path.c_str();
  sei.lpParameters = entry.arguments.empty() ? nullptr : entry.arguments.c_str();
  sei.nShow = SW_SHOWNORMAL;
  return ShellExecuteExW(&sei) != FALSE;
}

}  // namespace winome
