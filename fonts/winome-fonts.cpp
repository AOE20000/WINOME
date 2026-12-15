// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Cross-process isolated Fontconfig + Windows native / GNOME 48+ Adwaita Sans
// PangoFontMap implementation (`libwinome-fonts`).
//
// Why an isolated FcConfig instead of FcConfigGetCurrent()?
// Calling FcConfigGetCurrent() loads the default system fonts.conf and scans
// the entire C:\Windows\Fonts tree (~290+ font families), delaying cold start
// by seconds and retaining hundreds of megabytes of unused glyph metadata in
// every GTK4 process. Creating a dedicated in-memory FcConfig with either
// curated Windows native fonts (default) or official GNOME 48+ Adwaita Sans
// (opt-in) + shared Fontconfig cache resolves in tens of milliseconds with
// full CJK/Symbol/Emoji/Monospace glyph coverage across all WINOME processes.

#include "winome-fonts.h"
extern "C" {
#include "winome-fonts-resources.h"
}

#include <cairo.h>
#include <fontconfig/fontconfig.h>
#include <glib/gstdio.h>
#include <gtk/gtk.h>
#include <pango/pangocairo.h>
#include <pango/pangofc-fontmap.h>
#include <shlobj.h>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

namespace winome::fonts {
namespace {

constexpr const char* kBundledAdwaitaFontFiles[] = {
    "AdwaitaSans-Regular.ttf",
    "AdwaitaSans-Italic.ttf",
};

// Curated Windows system font files registered directly by exact path so
// Latin, CJK, UI symbols, emoji, and monospace text render cleanly without
// crawling C:\Windows\Fonts.
constexpr const wchar_t* kFallbackSystemFontFiles[] = {
    L"msyh.ttc",      // Microsoft YaHei / Microsoft YaHei UI (SC)
    L"msyhbd.ttc",    // Microsoft YaHei Bold
    L"msjh.ttc",      // Microsoft JhengHei / UI (TC)
    L"simsun.ttc",    // SimSun fallback
    L"segoeui.ttf",   // Segoe UI
    L"segoeuib.ttf",  // Segoe UI Bold
    L"seguisym.ttf",  // Segoe UI Symbol
    L"seguiemj.ttf",  // Segoe UI Emoji
    L"consola.ttf",   // Consolas (monospace for Files/Settings/Looking Glass)
    L"consolab.ttf",  // Consolas Bold
};

// System (Windows native) Fontconfig rules: map Cantarell / Adwaita Sans /
// sans-serif cleanly to Microsoft YaHei UI + Segoe UI + CJK/Symbol/Emoji with
// crisp hinting and NO <dir> crawl.
constexpr const char* kSystemFontconfigXmlTemplate = R"(<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
  <match target="font">
    <edit name="antialias" mode="assign"><bool>true</bool></edit>
    <edit name="hinting" mode="assign"><bool>true</bool></edit>
    <edit name="hintstyle" mode="assign"><const>hintslight</const></edit>
    <edit name="rgba" mode="assign"><const>rgb</const></edit>
  </match>
  <alias binding="strong">
    <family>Cantarell</family>
    <prefer>
      <family>Microsoft YaHei UI</family>
      <family>Segoe UI</family>
      <family>Microsoft YaHei</family>
      <family>Microsoft JhengHei UI</family>
      <family>Segoe UI Symbol</family>
      <family>Segoe UI Emoji</family>
      <family>SimSun</family>
    </prefer>
  </alias>
  <alias binding="strong">
    <family>Adwaita Sans</family>
    <prefer>
      <family>Microsoft YaHei UI</family>
      <family>Segoe UI</family>
      <family>Microsoft YaHei</family>
      <family>Microsoft JhengHei UI</family>
      <family>Segoe UI Symbol</family>
      <family>Segoe UI Emoji</family>
      <family>SimSun</family>
    </prefer>
  </alias>
  <alias binding="weak">
    <family>sans-serif</family>
    <prefer>
      <family>Microsoft YaHei UI</family>
      <family>Segoe UI</family>
      <family>Microsoft YaHei</family>
      <family>Microsoft JhengHei UI</family>
      <family>Segoe UI Symbol</family>
      <family>Segoe UI Emoji</family>
      <family>SimSun</family>
    </prefer>
  </alias>
  <alias binding="weak">
    <family>monospace</family>
    <prefer>
      <family>Consolas</family>
      <family>Microsoft YaHei UI</family>
      <family>Segoe UI Symbol</family>
      <family>Segoe UI Emoji</family>
    </prefer>
  </alias>
</fontconfig>
)";

// GNOME 48+ (Adwaita Sans) Fontconfig rules: map Cantarell / Adwaita Sans /
// sans-serif to official GNOME Adwaita Sans (Inter-based variable font) with
// curated Windows CJK/Symbol/Emoji/Consolas fallbacks.
constexpr const char* kAdwaitaFontconfigXmlTemplate = R"(<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
  <match target="font">
    <edit name="antialias" mode="assign"><bool>true</bool></edit>
    <edit name="hinting" mode="assign"><bool>true</bool></edit>
    <edit name="hintstyle" mode="assign"><const>hintslight</const></edit>
    <edit name="rgba" mode="assign"><const>rgb</const></edit>
  </match>
  <alias binding="strong">
    <family>Cantarell</family>
    <prefer>
      <family>Adwaita Sans</family>
      <family>Microsoft YaHei UI</family>
      <family>Microsoft YaHei</family>
      <family>Microsoft JhengHei UI</family>
      <family>Segoe UI</family>
      <family>Segoe UI Symbol</family>
      <family>Segoe UI Emoji</family>
      <family>SimSun</family>
    </prefer>
  </alias>
  <alias binding="weak">
    <family>Adwaita Sans</family>
    <default><family>Microsoft YaHei UI</family></default>
  </alias>
  <alias binding="weak">
    <family>sans-serif</family>
    <prefer>
      <family>Adwaita Sans</family>
      <family>Microsoft YaHei UI</family>
      <family>Microsoft YaHei</family>
      <family>Microsoft JhengHei UI</family>
      <family>Segoe UI</family>
      <family>Segoe UI Symbol</family>
      <family>Segoe UI Emoji</family>
      <family>SimSun</family>
    </prefer>
  </alias>
  <alias binding="weak">
    <family>monospace</family>
    <prefer>
      <family>Consolas</family>
      <family>Microsoft YaHei UI</family>
      <family>Segoe UI Symbol</family>
      <family>Segoe UI Emoji</family>
    </prefer>
  </alias>
</fontconfig>
)";

std::mutex g_init_mu;
PangoFontMap* g_font_map = nullptr;
FontInitOptions g_active_opts{};
FontInitStats g_stats{};
bool g_resources_registered = false;

std::wstring utf8_to_wide_local(const std::string& s) {
  if (s.empty())
    return {};
  const int need = MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                                       static_cast<int>(s.size()), nullptr, 0);
  if (need <= 0)
    return {};
  std::wstring out(static_cast<size_t>(need), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                      out.data(), need);
  return out;
}

bool is_pure_ascii_wide(const std::wstring& w) {
  if (w.empty())
    return false;
  for (wchar_t ch : w) {
    if (ch == 0 || ch >= 0x80)
      return false;
  }
  return true;
}

std::string wide_to_utf8_local(const std::wstring& w) {
  if (w.empty())
    return {};
  const int need = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0,
                                       nullptr, nullptr);
  if (need <= 1)
    return {};
  std::string out(static_cast<size_t>(need - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), need, nullptr,
                      nullptr);
  return out;
}

std::string wide_to_acp_lossless(const std::wstring& w) {
  if (w.empty())
    return {};
  BOOL used_default = FALSE;
  const int need = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, w.c_str(),
                                       -1, nullptr, 0, nullptr, &used_default);
  if (need <= 1 || used_default != FALSE)
    return {};
  std::string out(static_cast<size_t>(need - 1), '\0');
  used_default = FALSE;
  const int wrote =
      WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, w.c_str(), -1,
                          out.data(), need, nullptr, &used_default);
  if (wrote <= 1 || used_default != FALSE)
    return {};
  return out;
}

std::string try_short_ascii_path(const std::wstring& w) {
  if (w.empty())
    return {};
  if (is_pure_ascii_wide(w))
    return wide_to_utf8_local(w);
  wchar_t short_buf[MAX_PATH] = {};
  const DWORD slen = GetShortPathNameW(w.c_str(), short_buf, MAX_PATH);
  if (slen > 0 && slen < MAX_PATH) {
    const std::wstring short_w(short_buf, slen);
    if (is_pure_ascii_wide(short_w))
      return wide_to_utf8_local(short_w);
  }
  return {};
}

std::string wide_path_to_fontconfig_path(const std::wstring& w) {
  const std::string ascii = try_short_ascii_path(w);
  if (!ascii.empty())
    return ascii;
  const std::string acp = wide_to_acp_lossless(w);
  if (!acp.empty())
    return acp;
  return wide_to_utf8_local(w);
}

std::wstring try_public_ascii_cache_dir_wide() {
  wchar_t pub_buf[MAX_PATH] = {};
  const DWORD n = GetEnvironmentVariableW(L"PUBLIC", pub_buf, MAX_PATH);
  std::wstring base;
  if (n > 0 && n < MAX_PATH) {
    base.assign(pub_buf, n);
  } else {
    PWSTR known = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Public, 0, nullptr, &known)) &&
        known != nullptr) {
      base = known;
      CoTaskMemFree(known);
    }
  }
  if (base.empty() || !is_pure_ascii_wide(base))
    return {};
  if (base.back() != L'\\' && base.back() != L'/')
    base.push_back(L'\\');
  base += L".winome-cache";
  CreateDirectoryW(base.c_str(), nullptr);
  const DWORD attrs = GetFileAttributesW(base.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
    return {};
  if ((attrs & FILE_ATTRIBUTE_HIDDEN) == 0)
    SetFileAttributesW(base.c_str(), attrs | FILE_ATTRIBUTE_HIDDEN);
  return base;
}

std::wstring default_shared_data_dir_wide() {
  wchar_t env_override[MAX_PATH] = {};
  const DWORD ov_len =
      GetEnvironmentVariableW(L"WINOME_FONTS_DATA_DIR", env_override, MAX_PATH);
  if (ov_len > 0 && ov_len < MAX_PATH) {
    std::wstring dir(env_override, ov_len);
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
  }

  std::wstring base;
  PWSTR known = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr,
                                     &known)) &&
      known != nullptr) {
    base = known;
    CoTaskMemFree(known);
  } else {
    wchar_t env_local[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", env_local, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
      base.assign(env_local, n);
  }
  if (!base.empty()) {
    if (base.back() != L'\\' && base.back() != L'/')
      base.push_back(L'\\');
    base += L"WINOME";
    CreateDirectoryW(base.c_str(), nullptr);
    // Fontconfig on Windows uses CRT ANSI open/stat alongside UTF-8 XML
    // <cachedir>; prefer pure 7-bit ASCII paths when LOCALAPPDATA has CJK /
    // non-ASCII user profile names and NTFS 8.3 short names are disabled.
    if (!try_short_ascii_path(base).empty())
      return base;
  }

  // C:\Users\Public carries INTERACTIVE:(OI)(CI)(M), so both elevated
  // winome.exe and Medium-IL Stage 3/4 companion processes share read/write
  // access to the pure-ASCII font & Fontconfig cache seamlessly.
  const std::wstring pub = try_public_ascii_cache_dir_wide();
  if (!pub.empty())
    return pub;

  return !base.empty() ? base : L"winome-fonts-data";
}

std::wstring windows_fonts_dir() {
  wchar_t win_dir[MAX_PATH] = {};
  const UINT n = GetSystemWindowsDirectoryW(win_dir, MAX_PATH);
  if (n == 0 || n >= MAX_PATH)
    return L"C:\\Windows\\Fonts";
  std::wstring dir(win_dir, n);
  if (dir.back() != L'\\')
    dir.push_back(L'\\');
  dir += L"Fonts";
  return dir;
}

int count_config_families(FcConfig* cfg) {
  if (cfg == nullptr)
    return 0;
  FcPattern* pat = FcPatternCreate();
  FcObjectSet* os = FcObjectSetBuild(FC_FAMILY, nullptr);
  FcFontSet* fs = FcFontList(cfg, pat, os);
  const int count = fs ? fs->nfont : 0;
  if (fs)
    FcFontSetDestroy(fs);
  if (os)
    FcObjectSetDestroy(os);
  if (pat)
    FcPatternDestroy(pat);
  return count;
}

// Lightweight per-directory cross-process mutex to serialize cold-start
// directory creation, bundled TTF materialization, and initial Fontconfig
// cache setup across concurrent WINOME processes sharing the same data dir.
class ScopedDirMutex {
 public:
  explicit ScopedDirMutex(const std::wstring& dir_key_w) {
    if (dir_key_w.empty())
      return;
    std::wstring norm = dir_key_w;
    for (wchar_t& ch : norm) {
      if (ch == L'/')
        ch = L'\\';
      else if (ch >= L'A' && ch <= L'Z')
        ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    while (!norm.empty() && norm.back() == L'\\')
      norm.pop_back();

    uint64_t h = 14695981039346656037ULL;
    for (wchar_t c : norm) {
      h ^= static_cast<uint64_t>(static_cast<uint16_t>(c));
      h *= 1099511628211ULL;
    }

    static constexpr wchar_t kHex[] = L"0123456789abcdef";
    std::wstring name = L"Local\\WINOME_Fonts_";
    name.reserve(name.size() + 16);
    for (int shift = 60; shift >= 0; shift -= 4)
      name.push_back(kHex[(h >> shift) & 0xFULL]);

    handle_ = CreateMutexW(nullptr, FALSE, name.c_str());
    if (handle_ != nullptr) {
      const DWORD wr = WaitForSingleObject(handle_, 5000);
      acquired_ = (wr == WAIT_OBJECT_0 || wr == WAIT_ABANDONED);
    }
  }

  ~ScopedDirMutex() {
    if (handle_ != nullptr) {
      if (acquired_)
        ReleaseMutex(handle_);
      CloseHandle(handle_);
    }
  }

  ScopedDirMutex(const ScopedDirMutex&) = delete;
  ScopedDirMutex& operator=(const ScopedDirMutex&) = delete;

 private:
  HANDLE handle_ = nullptr;
  bool acquired_ = false;
};

void mkdir_parents_wide(const std::wstring& path_w) {
  if (path_w.empty())
    return;
  std::wstring cur;
  cur.reserve(path_w.size());
  for (size_t i = 0; i < path_w.size(); ++i) {
    const wchar_t ch = path_w[i];
    cur.push_back(ch);
    const bool is_sep = (ch == L'\\' || ch == L'/');
    const bool is_end = (i + 1 == path_w.size());
    if (!is_sep && !is_end)
      continue;
    if (cur.size() <= 3 && cur.size() >= 2 && cur[1] == L':')
      continue;
    CreateDirectoryW(cur.c_str(), nullptr);
  }
}

std::wstring join_path_wide(const std::wstring& dir, const std::wstring& leaf) {
  if (dir.empty())
    return leaf;
  if (dir.back() == L'\\' || dir.back() == L'/')
    return dir + leaf;
  return dir + L"\\" + leaf;
}

std::wstring resolve_shared_data_dir_wide(const std::string& override_dir) {
  if (!override_dir.empty()) {
    const std::wstring dir_w = utf8_to_wide_local(override_dir);
    if (!dir_w.empty()) {
      mkdir_parents_wide(dir_w);
      return dir_w;
    }
  }
  return default_shared_data_dir_wide();
}

bool file_size_wide(const std::wstring& path_w, uint64_t* out_size) {
  if (path_w.empty() || out_size == nullptr)
    return false;
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(path_w.c_str(), GetFileExInfoStandard, &fad))
    return false;
  if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
    return false;
  *out_size = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
              static_cast<uint64_t>(fad.nFileSizeLow);
  return true;
}

bool add_app_font_wide_with_retry(FcConfig* config, const std::wstring& path_w) {
  if (config == nullptr || path_w.empty())
    return false;
  // Build ordered unique candidate encodings for Fontconfig:
  // 1) pure-ASCII / 8.3 short path (safest across all Windows CRT & Fontconfig
  //    builds), 2) UTF-8 (MSYS2 UCRT64 Fontconfig), 3) CP_ACP fallback.
  std::string candidates[3];
  int n_cand = 0;
  auto push_unique = [&](std::string s) {
    if (s.empty())
      return;
    for (int i = 0; i < n_cand; ++i) {
      if (candidates[i] == s)
        return;
    }
    if (n_cand < 3)
      candidates[n_cand++] = std::move(s);
  };
  push_unique(try_short_ascii_path(path_w));
  push_unique(wide_to_utf8_local(path_w));
  push_unique(wide_to_acp_lossless(path_w));

  for (int attempt = 0; attempt < 6; ++attempt) {
    for (int i = 0; i < n_cand; ++i) {
      if (FcConfigAppFontAddFile(
              config, reinterpret_cast<const FcChar8*>(candidates[i].c_str()))) {
        return true;
      }
    }
    Sleep(15);
  }
  return false;
}

// Atomically materialize a bundled font from GResource into the shared cache
// directory so concurrent WINOME processes (shell + files + settings) never
// observe a partially written, truncated, or mid-replacement TTF file.
std::wstring materialize_resource_font_atomic(const char* resource_path,
                                              const std::wstring& fonts_dir_w) {
  GBytes* bytes = g_resources_lookup_data(
      resource_path, G_RESOURCE_LOOKUP_FLAGS_NONE, nullptr);
  if (bytes == nullptr)
    return {};

  const char* base = std::strrchr(resource_path, '/');
  base = (base != nullptr) ? (base + 1) : resource_path;

  gsize expected_sz = 0;
  const void* data = g_bytes_get_data(bytes, &expected_sz);

  const std::wstring dest_w =
      join_path_wide(fonts_dir_w, utf8_to_wide_local(base));
  if (dest_w.empty()) {
    g_bytes_unref(bytes);
    return {};
  }

  uint64_t existing_sz = 0;
  if (file_size_wide(dest_w, &existing_sz) &&
      should_skip_materialized_font(existing_sz,
                                    static_cast<uint64_t>(expected_sz))) {
    g_bytes_unref(bytes);
    return dest_w;
  }

  const std::wstring tmp_w =
      dest_w + L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." +
      std::to_wstring(GetCurrentThreadId());
  HANDLE f = CreateFileW(tmp_w.c_str(), GENERIC_WRITE, 0, nullptr,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  bool ok = false;
  if (f != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    ok = (expected_sz == 0) ||
         (WriteFile(f, data, static_cast<DWORD>(expected_sz), &written,
                    nullptr) != FALSE &&
          written == static_cast<DWORD>(expected_sz));
    CloseHandle(f);
    if (ok) {
      // Prefer non-replacing rename first so we never clobber an already
      // published valid TTF that a peer process may be opening in FreeType.
      if (!MoveFileExW(tmp_w.c_str(), dest_w.c_str(), 0)) {
        ok = false;
        for (int attempt = 0; attempt < 6; ++attempt) {
          uint64_t cur_sz = 0;
          if (file_size_wide(dest_w, &cur_sz) &&
              should_skip_materialized_font(
                  cur_sz, static_cast<uint64_t>(expected_sz))) {
            DeleteFileW(tmp_w.c_str());
            ok = true;
            break;
          }
          if (MoveFileExW(tmp_w.c_str(), dest_w.c_str(),
                          MOVEFILE_REPLACE_EXISTING)) {
            ok = true;
            break;
          }
          Sleep(15);
        }
        if (!ok)
          DeleteFileW(tmp_w.c_str());
      }
    } else {
      DeleteFileW(tmp_w.c_str());
    }
  }

  g_bytes_unref(bytes);
  return ok ? dest_w : std::wstring{};
}

void ensure_fonts_resource_registered() {
  if (!g_resources_registered) {
    g_resources_registered = true;
    winome_fonts_register_resource();
  }
}

FcConfig* build_fc_config_locked(const FontInitOptions& opts,
                                 bool* out_owns_config,
                                 FontInitStats* out_stats) {
  const gint64 t0 = g_get_monotonic_time();
  const std::wstring base_dir_w =
      resolve_shared_data_dir_wide(opts.data_dir_override);
  ScopedDirMutex dir_lock(base_dir_w.empty() ? std::wstring(L"winome-fonts")
                                             : base_dir_w);
  std::wstring fonts_dir_w;
  std::wstring fc_cache_dir_w;
  if (!base_dir_w.empty()) {
    fonts_dir_w = join_path_wide(base_dir_w, L"fonts");
    mkdir_parents_wide(fonts_dir_w);
    fc_cache_dir_w = join_path_wide(base_dir_w, L"fontconfig-cache");
    mkdir_parents_wide(fc_cache_dir_w);
  } else {
    fonts_dir_w = L"winome-fonts";
    mkdir_parents_wide(fonts_dir_w);
  }
  const std::string fonts_dir = wide_path_to_fontconfig_path(fonts_dir_w);
  const std::string fc_cache_dir = wide_path_to_fontconfig_path(fc_cache_dir_w);

  const std::string fc_xml =
      build_isolated_fontconfig_xml(fc_cache_dir, opts.profile);
  FcConfig* config = FcConfigCreate();
  bool owns_config = (config != nullptr);
  bool isolated_ok = false;
  if (config != nullptr &&
      FcConfigParseAndLoadFromMemory(
          config, reinterpret_cast<const FcChar8*>(fc_xml.c_str()), FcTrue)) {
    isolated_ok = true;
  } else {
    if (config != nullptr) {
      FcConfigDestroy(config);
      owns_config = false;
    }
    FcInit();
    config = FcConfigGetCurrent();
  }

  int bundled_added = 0;
  if (opts.profile == FontProfile::Adwaita) {
    ensure_fonts_resource_registered();
    for (const char* fname : kBundledAdwaitaFontFiles) {
      const std::string res_path = std::string("/org/winome/fonts/") + fname;
      const std::wstring file_w =
          materialize_resource_font_atomic(res_path.c_str(), fonts_dir_w);
      if (!file_w.empty() && add_app_font_wide_with_retry(config, file_w)) {
        ++bundled_added;
      }
    }
  }

  int fallback_added = 0;
  if (isolated_ok) {
    const std::wstring wfonts = windows_fonts_dir();
    for (const wchar_t* fname : kFallbackSystemFontFiles) {
      const std::wstring full = wfonts + L"\\" + fname;
      if (GetFileAttributesW(full.c_str()) != INVALID_FILE_ATTRIBUTES) {
        const std::string fc_path = wide_path_to_fontconfig_path(full);
        if (!fc_path.empty() &&
            FcConfigAppFontAddFile(
                config, reinterpret_cast<const FcChar8*>(fc_path.c_str()))) {
          ++fallback_added;
        }
      }
    }
  }

  int extra_added = 0;
  for (const std::string& extra : opts.extra_font_files) {
    if (!extra.empty() &&
        FcConfigAppFontAddFile(
            config, reinterpret_cast<const FcChar8*>(extra.c_str()))) {
      ++extra_added;
    }
  }

  if (isolated_ok)
    FcConfigBuildFonts(config);

  const int family_entries = count_config_families(config);
  const double elapsed_ms =
      static_cast<double>(g_get_monotonic_time() - t0) / 1000.0;

  *out_owns_config = owns_config;
  out_stats->initialized = true;
  out_stats->isolated_mode = isolated_ok;
  out_stats->profile = opts.profile;
  out_stats->bundled_files_loaded = bundled_added;
  out_stats->system_fallback_files_loaded = fallback_added;
  out_stats->extra_files_loaded = extra_added;
  out_stats->total_files_loaded = bundled_added + fallback_added + extra_added;
  out_stats->fontset_entries = family_entries;
  out_stats->init_ms = elapsed_ms;
  out_stats->fonts_dir = fonts_dir;
  out_stats->fc_cache_dir = fc_cache_dir;
  return config;
}

}  // namespace

FontProfile parse_font_profile(const std::string& name) {
  std::string lower = name;
  for (char& ch : lower)
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  if (lower == "adwaita" || lower == "gnome" || lower == "gnome48" ||
      lower == "adwaita_sans") {
    return FontProfile::Adwaita;
  }
  return FontProfile::System;
}

const char* font_profile_name(FontProfile profile) {
  return (profile == FontProfile::Adwaita) ? "adwaita" : "system";
}

bool is_pure_ascii_path(const std::string& path) {
  if (path.empty())
    return false;
  for (unsigned char ch : path) {
    if (ch == 0 || ch >= 0x80)
      return false;
  }
  return true;
}

bool should_skip_materialized_font(uint64_t existing_size,
                                   uint64_t expected_size) {
  return expected_size > 0 && existing_size == expected_size;
}

std::string resolve_shared_data_dir_ascii(const std::string& override_dir) {
  std::wstring dir_w;
  if (!override_dir.empty()) {
    dir_w = utf8_to_wide_local(override_dir);
    if (!dir_w.empty()) {
      g_mkdir_with_parents(override_dir.c_str(), 0700);
      return wide_path_to_fontconfig_path(dir_w);
    }
  }
  dir_w = default_shared_data_dir_wide();
  return wide_path_to_fontconfig_path(dir_w);
}

std::string build_isolated_fontconfig_xml(
    const std::string& fc_cache_dir_ascii,
    FontProfile profile) {
  std::string fc_xml(profile == FontProfile::Adwaita
                         ? kAdwaitaFontconfigXmlTemplate
                         : kSystemFontconfigXmlTemplate);
  // Only embed <cachedir> when pure 7-bit ASCII so both expat (UTF-8 XML) and
  // Windows Fontconfig CRT open/stat (CP_ACP) interpret the path identically.
  if (is_pure_ascii_path(fc_cache_dir_ascii)) {
    gchar* esc = g_markup_escape_text(fc_cache_dir_ascii.c_str(), -1);
    if (esc != nullptr) {
      constexpr const char* kMarker = "<fontconfig>";
      const size_t pos = fc_xml.find(kMarker);
      if (pos != std::string::npos) {
        fc_xml.insert(pos + std::strlen(kMarker),
                      std::string("\n  <cachedir>") + esc + "</cachedir>");
      }
      g_free(esc);
    }
  }
  return fc_xml;
}

PangoFontMap* init_isolated_font_map(const FontInitOptions& opts) {
  std::lock_guard<std::mutex> lk(g_init_mu);
  if (g_stats.initialized)
    return g_font_map;

  g_active_opts = opts;
  bool owns_config = false;
  FcConfig* config = build_fc_config_locked(g_active_opts, &owns_config, &g_stats);

  // Install the isolated FcConfig as Fontconfig's current default BEFORE
  // creating Pango's FontMap or GTK4 so Fontconfig never attempts to load a
  // missing system fonts.conf ("Cannot load default config file") or crawl
  // C:\Windows\Fonts.
  if (config != nullptr && g_stats.isolated_mode)
    FcConfigSetCurrent(config);
  if (g_getenv("PANGOCAIRO_BACKEND") == nullptr)
    g_setenv("PANGOCAIRO_BACKEND", "fc", FALSE);

  g_font_map = pango_cairo_font_map_new_for_font_type(CAIRO_FONT_TYPE_FT);
  if (g_font_map != nullptr) {
    if (PANGO_IS_FC_FONT_MAP(g_font_map))
      pango_fc_font_map_set_config(PANGO_FC_FONT_MAP(g_font_map), config);
    if (opts.set_as_default)
      pango_cairo_font_map_set_default(PANGO_CAIRO_FONT_MAP(g_font_map));
  }

  if (owns_config && config != nullptr)
    FcConfigDestroy(config);

  return g_font_map;
}

PangoFontMap* isolated_font_map() {
  return init_isolated_font_map();
}

bool set_font_profile(FontProfile profile) {
  std::lock_guard<std::mutex> lk(g_init_mu);
  if (!g_stats.initialized) {
    g_active_opts.profile = profile;
    bool owns_config = false;
    FcConfig* config =
        build_fc_config_locked(g_active_opts, &owns_config, &g_stats);
    if (config != nullptr && g_stats.isolated_mode)
      FcConfigSetCurrent(config);
    if (g_getenv("PANGOCAIRO_BACKEND") == nullptr)
      g_setenv("PANGOCAIRO_BACKEND", "fc", FALSE);
    g_font_map = pango_cairo_font_map_new_for_font_type(CAIRO_FONT_TYPE_FT);
    if (g_font_map != nullptr) {
      if (PANGO_IS_FC_FONT_MAP(g_font_map))
        pango_fc_font_map_set_config(PANGO_FC_FONT_MAP(g_font_map), config);
      if (g_active_opts.set_as_default)
        pango_cairo_font_map_set_default(PANGO_CAIRO_FONT_MAP(g_font_map));
    }
    if (owns_config && config != nullptr)
      FcConfigDestroy(config);
    return true;
  }

  if (g_stats.profile == profile)
    return false;

  g_active_opts.profile = profile;
  bool owns_config = false;
  FcConfig* config =
      build_fc_config_locked(g_active_opts, &owns_config, &g_stats);
  if (config != nullptr && g_stats.isolated_mode)
    FcConfigSetCurrent(config);
  if (g_font_map != nullptr && PANGO_IS_FC_FONT_MAP(g_font_map)) {
    pango_fc_font_map_set_config(PANGO_FC_FONT_MAP(g_font_map), config);
    pango_fc_font_map_config_changed(PANGO_FC_FONT_MAP(g_font_map));
  }
  if (owns_config && config != nullptr)
    FcConfigDestroy(config);
  return true;
}

void apply_to_widget(GtkWidget* widget) {
  if (widget == nullptr)
    return;
  PangoFontMap* fmap = isolated_font_map();
  if (fmap != nullptr)
    gtk_widget_set_font_map(widget, fmap);
}

FontInitStats get_stats() {
  std::lock_guard<std::mutex> lk(g_init_mu);
  return g_stats;
}

}  // namespace winome::fonts
