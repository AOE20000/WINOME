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
#include <propsys.h>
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
#include <thread>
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

// PKEY_Title = {F29F85E0-4FF9-1068-AB91-08002B27B3D9}, 2
const PROPERTYKEY kPkeyTitle = {
    {0xF29F85E0u, 0x4FF9u, 0x1068u,
     {0xAB, 0x91, 0x08, 0x00, 0x2B, 0x27, 0xB3, 0xD9}},
    2};

// PKEY_AppUserModel_IsDestListSeparator =
// {9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3}, 6
const PROPERTYKEY kPkeyIsDestListSeparator = {
    {0x9F4C2855u, 0x9F79u, 0x4B39u,
     {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
    6};

std::wstring trim_ws_wide(std::wstring s) {
  auto is_sp = [](wchar_t c) { return iswspace(c) != 0; };
  while (!s.empty() && is_sp(s.front()))
    s.erase(s.begin());
  while (!s.empty() && is_sp(s.back()))
    s.pop_back();
  return s;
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
      bool is_separator = false;
      std::wstring prop_title;
      IPropertyStore* store = nullptr;
      if (SUCCEEDED(sl->QueryInterface(IID_IPropertyStore,
                                       reinterpret_cast<void**>(&store))) &&
          store != nullptr) {
        PROPVARIANT pv_sep;
        PropVariantInit(&pv_sep);
        if (SUCCEEDED(store->GetValue(kPkeyIsDestListSeparator, &pv_sep))) {
          if (pv_sep.vt == VT_BOOL && pv_sep.boolVal != VARIANT_FALSE)
            is_separator = true;
          PropVariantClear(&pv_sep);
        }
        if (!is_separator) {
          PROPVARIANT pv_title;
          PropVariantInit(&pv_title);
          if (SUCCEEDED(store->GetValue(kPkeyTitle, &pv_title))) {
            if (pv_title.vt == VT_LPWSTR && pv_title.pwszVal != nullptr)
              prop_title = pv_title.pwszVal;
            else if (pv_title.vt == VT_BSTR && pv_title.bstrVal != nullptr)
              prop_title = pv_title.bstrVal;
            PropVariantClear(&pv_title);
          }
        }
        store->Release();
      }

      if (!is_separator) {
        wchar_t target[MAX_PATH * 2] = {};
        wchar_t args[2048] = {};
        wchar_t desc[512] = {};
        (void)sl->GetPath(target, MAX_PATH * 2, nullptr, SLGP_RAWPATH);
        if (target[0] == L'\0')
          (void)sl->GetPath(target, MAX_PATH * 2, nullptr, 0);
        (void)sl->GetArguments(args, 2048);
        (void)sl->GetDescription(desc, 512);

        std::wstring pidl_display;
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(sl->GetIDList(&pidl)) && pidl != nullptr) {
          PWSTR disp = nullptr;
          if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_NORMALDISPLAY, &disp)) &&
              disp != nullptr) {
            pidl_display = disp;
            CoTaskMemFree(disp);
          }
          if (target[0] == L'\0') {
            PWSTR fpath = nullptr;
            if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_FILESYSPATH, &fpath)) &&
                fpath != nullptr) {
              wcsncpy(target, fpath, MAX_PATH * 2 - 1);
              target[MAX_PATH * 2 - 1] = L'\0';
              CoTaskMemFree(fpath);
            } else if (SUCCEEDED(SHGetNameFromIDList(
                           pidl, SIGDN_DESKTOPABSOLUTEPARSING, &fpath)) &&
                       fpath != nullptr) {
              wcsncpy(target, fpath, MAX_PATH * 2 - 1);
              target[MAX_PATH * 2 - 1] = L'\0';
              CoTaskMemFree(fpath);
            }
          }
          CoTaskMemFree(pidl);
        }

        if (target[0] != L'\0') {
          out->target_path = target;
          out->arguments = args;
          out->is_task = is_task;
          out->title = jump_list_select_display_title(
              prop_title, desc, pidl_display, out->target_path);
          ok = !out->title.empty();
        }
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

  std::unordered_set<std::wstring> tried_streams;

  auto try_open_entry_stream = [&](const wchar_t* stream_name, bool is_pinned) {
    if (stream_name == nullptr || out->size() >= max_items)
      return;
    std::wstring key(stream_name);
    std::transform(key.begin(), key.end(), key.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    if (!tried_streams.insert(key).second)
      return;
    IStream* stream = nullptr;
    if (SUCCEEDED(stg->OpenStream(stream_name, nullptr,
                                  STGM_READ | STGM_SHARE_EXCLUSIVE, 0,
                                  &stream)) &&
        stream != nullptr) {
      JumpListEntry entry;
      if (extract_entry_from_shell_link_stream(stream, false, &entry)) {
        entry.is_pinned = is_pinned;
        std::wstring dedup = entry.target_path + L"|" + entry.arguments;
        std::transform(dedup.begin(), dedup.end(), dedup.begin(),
                       [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
        if (seen->insert(dedup).second)
          out->push_back(std::move(entry));
      }
      stream->Release();
    }
  };

  // Prefer DestList ordering (pinned entries first, then MRU by FILETIME desc).
  IStream* dest_stream = nullptr;
  if (SUCCEEDED(stg->OpenStream(L"DestList", nullptr,
                                STGM_READ | STGM_SHARE_EXCLUSIVE, 0,
                                &dest_stream)) &&
      dest_stream != nullptr) {
    STATSTG dstat{};
    if (SUCCEEDED(dest_stream->Stat(&dstat, STATFLAG_NONAME)) &&
        dstat.cbSize.QuadPart >= 32 &&
        dstat.cbSize.QuadPart <= 2 * 1024 * 1024) {
      std::vector<uint8_t> dbuf(static_cast<size_t>(dstat.cbSize.QuadPart));
      ULONG got = 0;
      if (SUCCEEDED(dest_stream->Read(
              dbuf.data(), static_cast<ULONG>(dbuf.size()), &got)) &&
          got >= 32) {
        const auto dest_entries = jump_list_parse_destlist(dbuf.data(), got);
        for (const auto& de : dest_entries) {
          if (out->size() >= max_items)
            break;
          wchar_t sname[32] = {};
          std::swprintf(sname, 32, L"%llx",
                        static_cast<unsigned long long>(de.entry_id));
          try_open_entry_stream(sname, de.pin_status >= 0);
        }
      }
    }
    dest_stream->Release();
  }

  // Fallback: scan any remaining streams not indexed by DestList.
  if (out->size() < max_items) {
    IEnumSTATSTG* en = nullptr;
    if (SUCCEEDED(stg->EnumElements(0, nullptr, 0, &en)) && en != nullptr) {
      STATSTG stat{};
      while (out->size() < max_items && en->Next(1, &stat, nullptr) == S_OK) {
        if (stat.pwcsName != nullptr) {
          if (stat.type == STGTY_STREAM &&
              _wcsicmp(stat.pwcsName, L"DestList") != 0 &&
              stat.cbSize.QuadPart > 76 && stat.cbSize.QuadPart < 512 * 1024) {
            try_open_entry_stream(stat.pwcsName, false);
          }
          CoTaskMemFree(stat.pwcsName);
        }
      }
      en->Release();
    }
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

bool bytes_contain_ascii_ci(const std::vector<BYTE>& hay,
                            const std::string& needle) {
  if (needle.empty() || hay.size() < needle.size())
    return false;
  const char f0 = static_cast<char>(tolower(static_cast<unsigned char>(needle[0])));
  const char f1 = static_cast<char>(toupper(static_cast<unsigned char>(needle[0])));
  const size_t limit = hay.size() - needle.size();
  for (size_t i = 0; i <= limit; ++i) {
    const char c = static_cast<char>(hay[i]);
    if (c != f0 && c != f1)
      continue;
    bool match = true;
    for (size_t j = 1; j < needle.size(); ++j) {
      if (tolower(hay[i + j]) !=
          tolower(static_cast<unsigned char>(needle[j]))) {
        match = false;
        break;
      }
    }
    if (match)
      return true;
  }
  return false;
}

bool bytes_contain_utf16_ci(const std::vector<BYTE>& hay,
                            const std::wstring& needle) {
  const size_t nbytes = needle.size() * 2;
  if (needle.empty() || hay.size() < nbytes)
    return false;
  const wchar_t f0 = static_cast<wchar_t>(towlower(needle[0]));
  const wchar_t f1 = static_cast<wchar_t>(towupper(needle[0]));
  const size_t limit = hay.size() - nbytes;
  for (size_t i = 0; i <= limit; ++i) {
    const wchar_t c = static_cast<wchar_t>(hay[i] | (hay[i + 1] << 8));
    if (c != f0 && c != f1)
      continue;
    bool match = true;
    for (size_t j = 1; j < needle.size(); ++j) {
      const wchar_t cj = static_cast<wchar_t>(
          hay[i + j * 2] | (hay[i + j * 2 + 1] << 8));
      if (towlower(cj) != towlower(needle[j])) {
        match = false;
        break;
      }
    }
    if (match)
      return true;
  }
  return false;
}

void scan_custom_destinations_by_exe_fallback(
    const std::wstring& custom_dir,
    const std::wstring& exe_path,
    size_t max_items,
    std::vector<JumpListEntry>* out,
    std::unordered_set<std::wstring>* seen) {
  if (exe_path.empty() || out == nullptr || out->size() >= max_items)
    return;
  std::wstring exe_lower = exe_path;
  std::replace(exe_lower.begin(), exe_lower.end(), L'/', L'\\');
  std::transform(exe_lower.begin(), exe_lower.end(), exe_lower.begin(),
                 [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
  const size_t slash = exe_lower.find_last_of(L'\\');
  std::wstring stem = (slash == std::wstring::npos) ? exe_lower
                                                    : exe_lower.substr(slash + 1);
  if (stem.size() > 4 && stem.rfind(L".exe") == stem.size() - 4)
    stem.resize(stem.size() - 4);
  if (stem.size() < 2)
    return;
  const std::string stem_ascii = wide_to_utf8_jl(stem);

  struct FileCandidate {
    ULONGLONG mtime = 0;
    std::wstring path;
  };
  std::vector<FileCandidate> files;
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW((custom_dir + L"\\*.customDestinations-ms").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE)
    return;
  do {
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
      continue;
    ULARGE_INTEGER ui{};
    ui.LowPart = fd.ftLastWriteTime.dwLowDateTime;
    ui.HighPart = fd.ftLastWriteTime.dwHighDateTime;
    files.push_back(FileCandidate{ui.QuadPart, custom_dir + L"\\" + fd.cFileName});
  } while (FindNextFileW(h, &fd));
  FindClose(h);

  std::sort(files.begin(), files.end(),
            [](const FileCandidate& a, const FileCandidate& b) {
              return a.mtime > b.mtime;
            });
  if (files.size() > 32)
    files.resize(32);

  for (const auto& cand : files) {
    HANDLE f = CreateFileW(cand.path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
      continue;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart < 80 || sz.QuadPart > 2 * 1024 * 1024) {
      CloseHandle(f);
      continue;
    }
    std::vector<BYTE> buf(static_cast<size_t>(sz.QuadPart));
    DWORD got = 0;
    const BOOL ok = ReadFile(f, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr);
    CloseHandle(f);
    if (!ok || got < 80)
      continue;
    buf.resize(got);
    if (!bytes_contain_utf16_ci(buf, stem) && !bytes_contain_ascii_ci(buf, stem_ascii))
      continue;

    std::vector<JumpListEntry> probe;
    std::unordered_set<std::wstring> probe_seen;
    parse_custom_destinations_file(cand.path, max_items, &probe, &probe_seen);
    bool matches_exe = false;
    for (const auto& entry : probe) {
      std::wstring tp = entry.target_path;
      std::replace(tp.begin(), tp.end(), L'/', L'\\');
      std::transform(tp.begin(), tp.end(), tp.begin(),
                     [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
      if (tp == exe_lower) {
        matches_exe = true;
        break;
      }
    }
    if (!matches_exe)
      continue;
    for (auto& entry : probe) {
      if (out->size() >= max_items)
        break;
      std::wstring dedup = entry.target_path + L"|" + entry.arguments;
      std::transform(dedup.begin(), dedup.end(), dedup.begin(),
                     [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
      if (seen->insert(dedup).second)
        out->push_back(std::move(entry));
    }
    if (!out->empty())
      break;
  }
}

struct CachedJumpList {
  ULONGLONG fetched_ms = 0;
  std::vector<JumpListEntry> items;
};

constexpr size_t kJumpListCacheMaxEntries = 64;
std::mutex g_jl_mu;
std::unordered_map<std::string, CachedJumpList> g_jl_cache;

}  // namespace

std::vector<JumpListDestEntry> jump_list_parse_destlist(const uint8_t* data,
                                                        size_t len) {
  std::vector<JumpListDestEntry> out;
  if (data == nullptr || len < 32)
    return out;

  auto read_u16 = [&](size_t off) -> uint16_t {
    uint16_t v = 0;
    std::memcpy(&v, data + off, sizeof(v));
    return v;
  };
  auto read_u32 = [&](size_t off) -> uint32_t {
    uint32_t v = 0;
    std::memcpy(&v, data + off, sizeof(v));
    return v;
  };
  auto read_i32 = [&](size_t off) -> int32_t {
    int32_t v = 0;
    std::memcpy(&v, data + off, sizeof(v));
    return v;
  };
  auto read_u64 = [&](size_t off) -> uint64_t {
    uint64_t v = 0;
    std::memcpy(&v, data + off, sizeof(v));
    return v;
  };

  const uint32_t version = read_u32(0);
  const uint32_t total_entries = read_u32(4);
  if ((version != 1u && version != 3u && version != 4u) || total_entries == 0u)
    return out;

  const size_t fixed_prefix = (version == 1u) ? 112u : 128u;
  const size_t trailing_bytes = (version == 1u) ? 0u : 4u;
  const uint32_t capped = std::min<uint32_t>(total_entries, 512u);

  size_t pos = 32u;
  for (uint32_t i = 0; i < capped; ++i) {
    if (pos + fixed_prefix + 2u > len)
      break;
    const uint64_t entry_id = read_u64(pos + 88u);
    const uint64_t last_time = read_u64(pos + 100u);
    const int32_t pin_status = read_i32(pos + 108u);
    const uint16_t path_chars = read_u16(pos + fixed_prefix);
    const size_t path_bytes = static_cast<size_t>(path_chars) * 2u;
    const size_t path_off = pos + fixed_prefix + 2u;
    if (path_off + path_bytes + trailing_bytes > len)
      break;

    JumpListDestEntry de;
    de.entry_id = entry_id;
    de.last_recorded_time = last_time;
    de.pin_status = pin_status;
    if (path_chars > 0) {
      de.path.resize(path_chars);
      std::memcpy(&de.path[0], data + path_off, path_bytes);
      while (!de.path.empty() && de.path.back() == L'\0')
        de.path.pop_back();
    }
    if (entry_id != 0)
      out.push_back(std::move(de));

    pos = path_off + path_bytes + trailing_bytes;
  }

  // Sort: pinned entries first (by pin_status asc), then unpinned MRU (by
  // last_recorded_time desc, preserving relative order on ties).
  std::stable_sort(
      out.begin(), out.end(),
      [](const JumpListDestEntry& a, const JumpListDestEntry& b) {
        const bool ap = (a.pin_status >= 0);
        const bool bp = (b.pin_status >= 0);
        if (ap != bp)
          return ap;
        if (ap && bp)
          return a.pin_status < b.pin_status;
        return a.last_recorded_time > b.last_recorded_time;
      });
  return out;
}

std::wstring jump_list_resolve_indirect_string(const std::wstring& raw) {
  std::wstring trimmed = trim_ws_wide(raw);
  if (trimmed.empty())
    return {};
  if (trimmed[0] != L'@')
    return trimmed;
  wchar_t buf[512] = {};
  if (SUCCEEDED(SHLoadIndirectString(trimmed.c_str(), buf, 512, nullptr))) {
    return trim_ws_wide(buf);
  }
  return {};
}

std::string jump_list_select_display_title(const std::wstring& prop_title,
                                           const std::wstring& description,
                                           const std::wstring& pidl_display,
                                           const std::wstring& target_path) {
  const std::wstring resolved_prop = jump_list_resolve_indirect_string(prop_title);
  if (!resolved_prop.empty())
    return wide_to_utf8_jl(resolved_prop);
  const std::wstring resolved_desc = jump_list_resolve_indirect_string(description);
  if (!resolved_desc.empty())
    return wide_to_utf8_jl(resolved_desc);
  const std::wstring resolved_pidl = jump_list_resolve_indirect_string(pidl_display);
  if (!resolved_pidl.empty())
    return wide_to_utf8_jl(resolved_pidl);
  return stem_label_from_path(target_path);
}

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
  if (out.empty() && !exe_path.empty()) {
    scan_custom_destinations_by_exe_fallback(
        recent_dir + L"\\CustomDestinations", exe_path, max_items, &out, &seen);
  }
  if (SUCCEEDED(hr_com))
    CoUninitialize();

  {
    std::lock_guard<std::mutex> lk(g_jl_mu);
    if (g_jl_cache.size() >= kJumpListCacheMaxEntries) {
      for (auto it = g_jl_cache.begin(); it != g_jl_cache.end();) {
        if (now >= it->second.fetched_ms && (now - it->second.fetched_ms) >= 30000ULL)
          it = g_jl_cache.erase(it);
        else
          ++it;
      }
      while (g_jl_cache.size() >= kJumpListCacheMaxEntries) {
        auto oldest = g_jl_cache.begin();
        for (auto it = g_jl_cache.begin(); it != g_jl_cache.end(); ++it) {
          if (it->second.fetched_ms < oldest->second.fetched_ms)
            oldest = it;
        }
        g_jl_cache.erase(oldest);
      }
    }
    g_jl_cache[cache_key] = CachedJumpList{now, out};
  }
  return out;
}

bool jump_list_launch_entry(const JumpListEntry& entry) {
  if (entry.target_path.empty())
    return false;
  const bool deelevate = should_deelevate_launch(
      is_process_elevated(), false, get_config().deelevate_launched_apps);
  std::thread([target = entry.target_path, args = entry.arguments,
               deelevate]() {
    if (deelevate &&
        launch_deelevated_best_effort(target, args, L"", SW_SHOWNORMAL)) {
      return;
    }
    HRESULT hr = CoInitializeEx(
        nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"open";
    sei.lpFile = target.c_str();
    sei.lpParameters = args.empty() ? nullptr : args.c_str();
    sei.nShow = SW_SHOWNORMAL;
    ShellExecuteExW(&sei);
    if (SUCCEEDED(hr))
      CoUninitialize();
  }).detach();
  return true;
}

}  // namespace winome
