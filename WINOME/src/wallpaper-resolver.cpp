// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "wallpaper-resolver.h"

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <cwctype>

namespace winome {
namespace {

constexpr wchar_t kVirtualDesktopsKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\VirtualDesktops\\Desktops";
constexpr wchar_t kWallpapersKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers";
constexpr wchar_t kDesktopColorsKey[] = L"Control Panel\\Colors";
constexpr wchar_t kDesktopControlKey[] = L"Control Panel\\Desktop";

constexpr CLSID kClsidDesktopWallpaper = {
    0xC2CF3110, 0x460E, 0x4FC1,
    {0xB9, 0xD0, 0x8A, 0x1C, 0x0C, 0x9C, 0xC4, 0xBD}};
constexpr IID kIidDesktopWallpaper = {
    0xB92B56A9, 0x8B55, 0x4E14,
    {0x9A, 0x89, 0x01, 0x99, 0xBB, 0xB6, 0xF9, 0x3B}};

struct ScopedComInit {
  bool should_uninit = false;
  ScopedComInit() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED |
                                             COINIT_DISABLE_OLE1DDE);
    if (hr == S_OK || hr == S_FALSE)
      should_uninit = true;
  }
  ~ScopedComInit() {
    if (should_uninit)
      CoUninitialize();
  }
};

std::wstring trim_wide(std::wstring s) {
  while (!s.empty() && std::iswspace(s.front()))
    s.erase(s.begin());
  while (!s.empty() && std::iswspace(s.back()))
    s.pop_back();
  return s;
}

bool reg_read_string_hkcu(const wchar_t* subkey,
                          const wchar_t* value_name,
                          std::wstring* out) {
  if (out == nullptr)
    return false;
  out->clear();
  DWORD bytes = 0;
  LSTATUS st = RegGetValueW(HKEY_CURRENT_USER, subkey, value_name,
                            RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr,
                            nullptr, &bytes);
  if (st != ERROR_SUCCESS || bytes < sizeof(wchar_t))
    return false;
  std::wstring buf(bytes / sizeof(wchar_t) + 1, L'\0');
  DWORD read_bytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
  st = RegGetValueW(HKEY_CURRENT_USER, subkey, value_name,
                    RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr,
                    buf.data(), &read_bytes);
  if (st != ERROR_SUCCESS)
    return false;
  buf.resize(std::wcslen(buf.c_str()));
  *out = trim_wide(std::move(buf));
  return !out->empty();
}

bool reg_read_dword_hkcu(const wchar_t* subkey,
                         const wchar_t* value_name,
                         DWORD* out) {
  if (out == nullptr)
    return false;
  DWORD val = 0;
  DWORD size = sizeof(val);
  if (RegGetValueW(HKEY_CURRENT_USER, subkey, value_name, RRF_RT_REG_DWORD,
                   nullptr, &val, &size) != ERROR_SUCCESS) {
    return false;
  }
  *out = val;
  return true;
}

bool file_exists_non_empty(const std::wstring& path,
                           uint64_t* out_mtime = nullptr) {
  if (out_mtime != nullptr)
    *out_mtime = 0;
  if (path.empty())
    return false;
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
    return false;
  if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
    return false;
  if (fad.nFileSizeHigh == 0 && fad.nFileSizeLow == 0)
    return false;
  if (out_mtime != nullptr) {
    *out_mtime = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                 fad.ftLastWriteTime.dwLowDateTime;
  }
  return true;
}

std::wstring query_spi_wallpaper_long() {
  for (size_t cap : {size_t{4096}, size_t{32768}}) {
    std::wstring buf(cap, L'\0');
    if (!SystemParametersInfoW(SPI_GETDESKWALLPAPER,
                               static_cast<UINT>(buf.size()), buf.data(), 0)) {
      return {};
    }
    const size_t len = std::wcslen(buf.c_str());
    if (len + 1 < buf.size() || cap == 32768) {
      buf.resize(len);
      return trim_wide(std::move(buf));
    }
  }
  return {};
}

std::wstring query_themes_dir() {
  PWSTR appdata = nullptr;
  std::wstring out;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr,
                                     &appdata)) &&
      appdata != nullptr) {
    out = std::wstring(appdata) + L"\\Microsoft\\Windows\\Themes";
  }
  if (appdata != nullptr)
    CoTaskMemFree(appdata);
  return out;
}

std::wstring query_transcoded_wallpaper_path() {
  std::wstring dir = query_themes_dir();
  if (dir.empty())
    return {};
  return dir + L"\\TranscodedWallpaper";
}

int wallpaper_fit_to_dwpos(WallpaperFit fit) {
  switch (fit) {
    case WallpaperFit::Center:  return 0;  // DWPOS_CENTER
    case WallpaperFit::Tile:    return 1;  // DWPOS_TILE
    case WallpaperFit::Stretch: return 2;  // DWPOS_STRETCH
    case WallpaperFit::Fit:     return 3;  // DWPOS_FIT
    case WallpaperFit::Span:    return 5;  // DWPOS_SPAN
    case WallpaperFit::Fill:
    default:                    return 4;  // DWPOS_FILL
  }
}

std::wstring query_cached_wallpaper_path(const RECT& monitor_rect,
                                         WallpaperFit fit) {
  const LONG mw = monitor_rect.right - monitor_rect.left;
  const LONG mh = monitor_rect.bottom - monitor_rect.top;
  if (mw <= 0 || mh <= 0)
    return {};
  std::wstring dir = query_themes_dir();
  if (dir.empty())
    return {};
  wchar_t suffix[96]{};
  std::swprintf(suffix, sizeof(suffix) / sizeof(suffix[0]),
                L"\\CachedFiles\\CachedImage_%ld_%ld_POS%d.jpg",
                mw, mh, wallpaper_fit_to_dwpos(fit));
  return dir + suffix;
}

void query_desktop_wallpaper_com(const RECT& monitor_rect,
                                 std::wstring* out_monitor_path,
                                 std::wstring* out_monitor_id,
                                 bool* out_slideshow_active,
                                 bool* out_has_bg_color,
                                 uint32_t* out_bg_rgb,
                                 bool* out_has_fit,
                                 WallpaperFit* out_fit) {
  if (out_monitor_path != nullptr)
    out_monitor_path->clear();
  if (out_monitor_id != nullptr)
    out_monitor_id->clear();
  if (out_slideshow_active != nullptr)
    *out_slideshow_active = false;
  if (out_has_bg_color != nullptr)
    *out_has_bg_color = false;
  if (out_has_fit != nullptr)
    *out_has_fit = false;

  ScopedComInit com;
  IDesktopWallpaper* dw = nullptr;
  HRESULT hr = CoCreateInstance(kClsidDesktopWallpaper, nullptr,
                                CLSCTX_LOCAL_SERVER | CLSCTX_INPROC_SERVER,
                                kIidDesktopWallpaper,
                                reinterpret_cast<void**>(&dw));
  if (FAILED(hr) || dw == nullptr)
    return;

  if (out_slideshow_active != nullptr) {
    DESKTOP_SLIDESHOW_STATE st{};
    if (SUCCEEDED(dw->GetStatus(&st)))
      *out_slideshow_active = (st & DSS_SLIDESHOW) != 0;
  }

  if (out_has_fit != nullptr && out_fit != nullptr) {
    DESKTOP_WALLPAPER_POSITION pos = DWPOS_FILL;
    if (SUCCEEDED(dw->GetPosition(&pos))) {
      *out_has_fit = true;
      switch (pos) {
        case DWPOS_CENTER:  *out_fit = WallpaperFit::Center;  break;
        case DWPOS_TILE:    *out_fit = WallpaperFit::Tile;    break;
        case DWPOS_STRETCH: *out_fit = WallpaperFit::Stretch; break;
        case DWPOS_FIT:     *out_fit = WallpaperFit::Fit;     break;
        case DWPOS_SPAN:    *out_fit = WallpaperFit::Span;    break;
        case DWPOS_FILL:
        default:            *out_fit = WallpaperFit::Fill;    break;
      }
    }
  }

  if (out_has_bg_color != nullptr && out_bg_rgb != nullptr) {
    COLORREF c = 0;
    if (SUCCEEDED(dw->GetBackgroundColor(&c))) {
      *out_has_bg_color = true;
      *out_bg_rgb = (static_cast<uint32_t>(GetRValue(c)) << 16) |
                    (static_cast<uint32_t>(GetGValue(c)) << 8) |
                    static_cast<uint32_t>(GetBValue(c));
    }
  }

  if (out_monitor_path != nullptr) {
    UINT mon_count = 0;
    std::wstring matched_id;
    long long best_overlap = 0;
    if (SUCCEEDED(dw->GetMonitorDevicePathCount(&mon_count))) {
      for (UINT i = 0; i < mon_count; ++i) {
        LPWSTR mid = nullptr;
        if (FAILED(dw->GetMonitorDevicePathAt(i, &mid)) || mid == nullptr)
          continue;
        RECT mrc{};
        if (SUCCEEDED(dw->GetMonitorRECT(mid, &mrc))) {
          if (EqualRect(&mrc, &monitor_rect)) {
            matched_id = mid;
            CoTaskMemFree(mid);
            break;
          }
          const LONG ix1 = std::max(mrc.left, monitor_rect.left);
          const LONG iy1 = std::max(mrc.top, monitor_rect.top);
          const LONG ix2 = std::min(mrc.right, monitor_rect.right);
          const LONG iy2 = std::min(mrc.bottom, monitor_rect.bottom);
          if (ix2 > ix1 && iy2 > iy1) {
            const long long area =
                static_cast<long long>(ix2 - ix1) *
                static_cast<long long>(iy2 - iy1);
            if (area > best_overlap) {
              best_overlap = area;
              matched_id = mid;
            }
          }
        }
        CoTaskMemFree(mid);
      }
    }

    LPWSTR wp = nullptr;
    if (!matched_id.empty()) {
      if (out_monitor_id != nullptr)
        *out_monitor_id = matched_id;
      if (SUCCEEDED(dw->GetWallpaper(matched_id.c_str(), &wp)) && wp != nullptr) {
        *out_monitor_path = trim_wide(wp);
      }
    }
    if (out_monitor_path->empty()) {
      if (wp != nullptr) {
        CoTaskMemFree(wp);
        wp = nullptr;
      }
      if (SUCCEEDED(dw->GetWallpaper(nullptr, &wp)) && wp != nullptr) {
        *out_monitor_path = trim_wide(wp);
      }
    }
    if (wp != nullptr)
      CoTaskMemFree(wp);
  }

  dw->Release();
}

std::wstring query_per_desktop_wallpaper_reg(const GUID& guid) {
  if (!is_non_null_guid(guid))
    return {};
  const std::wstring subkey =
      std::wstring(kVirtualDesktopsKey) + L"\\" + format_guid_braced_upper(guid);
  std::wstring wp;
  reg_read_string_hkcu(subkey.c_str(), L"Wallpaper", &wp);
  return wp;
}

}  // namespace

bool is_non_null_guid(const GUID& guid) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(&guid);
  for (size_t i = 0; i < sizeof(GUID); ++i) {
    if (p[i] != 0)
      return true;
  }
  return false;
}

std::wstring format_guid_braced_upper(const GUID& guid) {
  wchar_t buf[64]{};
  std::swprintf(
      buf, sizeof(buf) / sizeof(buf[0]),
      L"{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
      static_cast<unsigned long>(guid.Data1),
      static_cast<unsigned int>(guid.Data2),
      static_cast<unsigned int>(guid.Data3),
      static_cast<unsigned int>(guid.Data4[0]),
      static_cast<unsigned int>(guid.Data4[1]),
      static_cast<unsigned int>(guid.Data4[2]),
      static_cast<unsigned int>(guid.Data4[3]),
      static_cast<unsigned int>(guid.Data4[4]),
      static_cast<unsigned int>(guid.Data4[5]),
      static_cast<unsigned int>(guid.Data4[6]),
      static_cast<unsigned int>(guid.Data4[7]));
  return buf;
}

uint32_t parse_desktop_color_rgb(const wchar_t* rgb_text, DWORD sys_color_bgr) {
  if (rgb_text != nullptr && rgb_text[0] != L'\0') {
    unsigned int r = 0, g = 0, b = 0;
    if (std::swscanf(rgb_text, L" %u %u %u", &r, &g, &b) == 3 &&
        r <= 255u && g <= 255u && b <= 255u) {
      return (r << 16) | (g << 8) | b;
    }
  }
  const uint32_t r = static_cast<uint32_t>(GetRValue(sys_color_bgr));
  const uint32_t g = static_cast<uint32_t>(GetGValue(sys_color_bgr));
  const uint32_t b = static_cast<uint32_t>(GetBValue(sys_color_bgr));
  return (r << 16) | (g << 8) | b;
}

WallpaperFit parse_wallpaper_fit_from_registry(const wchar_t* wallpaper_style,
                                               const wchar_t* tile_wallpaper) {
  const std::wstring tile =
      tile_wallpaper != nullptr ? trim_wide(tile_wallpaper) : L"";
  if (tile == L"1")
    return WallpaperFit::Tile;
  const std::wstring style =
      wallpaper_style != nullptr ? trim_wide(wallpaper_style) : L"";
  if (style == L"0")
    return WallpaperFit::Center;
  if (style == L"2")
    return WallpaperFit::Stretch;
  if (style == L"6")
    return WallpaperFit::Fit;
  if (style == L"22")
    return WallpaperFit::Span;
  return WallpaperFit::Fill;
}

ResolvedWallpaper select_wallpaper_from_probe(const WallpaperProbeInputs& in) {
  ResolvedWallpaper out{};
  out.fit = in.fit;
  out.color_rgb = in.solid_color_rgb;

  auto pick_image = [&](const std::wstring& p, bool per_desk) {
    out.kind = WallpaperKind::Image;
    out.path = p;
    out.per_desktop = per_desk;
    return out;
  };

  // On single-monitor setups (not Solid Color and not distinct per-desktop
  // static pictures), Windows Explorer writes TranscodedWallpaper first and
  // then pre-composes the exact monitor-sized desktop bitmap into
  // Themes\CachedFiles\CachedImage_<W>_<H>_POS<pos>.jpg (~2-2.5s later).
  // Require strict cached_image_mtime >= transcoded_mtime (never a backwards
  // tolerance): if CachedImage is even 1ms older than TranscodedWallpaper, it
  // still holds the PREVIOUS wallpaper while TranscodedWallpaper holds the NEW
  // wallpaper. During that ~2.5s transition window, prefer TranscodedWallpaper
  // directly (overview-layout.cpp matches Explorer's 1/3 Fill crop) so lagging
  // IDesktopWallpaper::GetWallpaper() never leaves Overview stuck on wallpaper 1.
  const bool eligible_single_mon_composed =
      in.single_monitor && in.background_type != 1 &&
      (!in.any_distinct_per_desktop || in.slideshow_active ||
       in.background_type == 2 || in.background_type == 3);
  if (eligible_single_mon_composed && in.cached_image_exists &&
      !in.cached_image_path.empty()) {
    if (!in.transcoded_exists || in.cached_image_mtime >= in.transcoded_mtime) {
      out.kind = WallpaperKind::Image;
      out.path = in.cached_image_path;
      out.fit = WallpaperFit::Fill;  // already composed at exact monitor WxH
      out.per_desktop = false;
      return out;
    }
    if (!in.transcoded_path.empty()) {
      out.kind = WallpaperKind::Image;
      out.path = in.transcoded_path;
      out.per_desktop = false;
      return out;
    }
  }

  auto pick_slideshow_or_spotlight = [&](std::wstring* chosen_path) -> bool {
    constexpr uint64_t kTwoSecondsTicks = 20000000ULL;
    const bool has_cur =
        in.slideshow_current_exists && !in.slideshow_current_path.empty();
    const bool has_tc =
        in.transcoded_exists && !in.transcoded_path.empty();
    if (has_cur && has_tc) {
      if (in.transcoded_mtime > in.slideshow_current_mtime + kTwoSecondsTicks) {
        *chosen_path = in.transcoded_path;
      } else {
        *chosen_path = in.slideshow_current_path;
      }
      return true;
    }
    if (has_cur) {
      *chosen_path = in.slideshow_current_path;
      return true;
    }
    if (has_tc &&
        (!in.spi_path_exists || in.background_type == 3 ||
         in.transcoded_mtime > in.spi_mtime + kTwoSecondsTicks)) {
      *chosen_path = in.transcoded_path;
      return true;
    }
    return false;
  };

  auto fallback_active_image = [&]() -> bool {
    if ((in.background_type == 2 || in.slideshow_active) &&
        in.monitor_path_exists && !in.monitor_path.empty()) {
      out.kind = WallpaperKind::Image;
      out.path = in.monitor_path;
      return true;
    }
    if (in.background_type == 2 || in.background_type == 3 ||
        in.slideshow_active) {
      std::wstring dynamic_path;
      if (pick_slideshow_or_spotlight(&dynamic_path)) {
        out.kind = WallpaperKind::Image;
        out.path = std::move(dynamic_path);
        return true;
      }
    }
    if (in.monitor_path_exists && !in.monitor_path.empty()) {
      out.kind = WallpaperKind::Image;
      out.path = in.monitor_path;
      return true;
    }
    if (in.spi_path_exists && !in.spi_path.empty()) {
      out.kind = WallpaperKind::Image;
      out.path = in.spi_path;
      return true;
    }
    if (in.per_desktop_exists && !in.per_desktop_path.empty()) {
      out.kind = WallpaperKind::Image;
      out.path = in.per_desktop_path;
      out.per_desktop = true;
      return true;
    }
    if (in.background_type != 1 && in.transcoded_exists &&
        !in.transcoded_path.empty()) {
      out.kind = WallpaperKind::Image;
      out.path = in.transcoded_path;
      return true;
    }
    return false;
  };

  if (!in.is_active_desktop) {
    // Inactive desktop: honor explicit per-desktop wallpaper when set and
    // Windows is not in Slideshow (2) or Spotlight (3) mode (so stale
    // VirtualDesktops\Desktops\{GUID}\Wallpaper entries never override a live
    // slideshow or spotlight background).
    const bool slideshow_or_spotlight =
        in.slideshow_active || in.background_type == 2 ||
        in.background_type == 3;
    const bool has_distinct_per_desktop =
        in.per_desktop_exists && !in.per_desktop_path.empty() &&
        !slideshow_or_spotlight &&
        (in.background_type == 0 ||
         in.per_desktop_path != in.active_per_desktop_path ||
         (!in.monitor_path_exists && !in.spi_path_exists));
    if (has_distinct_per_desktop)
      return pick_image(in.per_desktop_path, true);

    if (in.background_type == 1 && !in.per_desktop_exists &&
        !in.monitor_path_exists && !in.spi_path_exists) {
      out.kind = WallpaperKind::SolidColor;
      return out;
    }
    if (fallback_active_image())
      return out;
    out.kind = WallpaperKind::SolidColor;
    return out;
  }

  // Active desktop:
  // If Windows explicitly reports Solid Color and neither COM IDesktopWallpaper
  // nor SPI_GETDESKWALLPAPER provides an active image, render solid color even
  // if a stale per-desktop registry string or TranscodedWallpaper lingers.
  if (in.background_type == 1 && !in.slideshow_active &&
      !in.monitor_path_exists && !in.spi_path_exists) {
    out.kind = WallpaperKind::SolidColor;
    return out;
  }

  // In Slideshow (2) or Spotlight (3), IDesktopWallpaper::GetWallpaper(monitorID)
  // is authoritative when available. Avoid flip-flopping between the original
  // slideshow image file (whose mtime is old) and TranscodedWallpaper (whose
  // mtime is always "now"), which causes visible crop/image jumps when
  // SPI_GETDESKWALLPAPER catches up asynchronously. Only allow the newer-mtime
  // TranscodedWallpaper override for Windows Spotlight (BackgroundType == 3).
  if (in.slideshow_active || in.background_type == 2 ||
      in.background_type == 3) {
    constexpr uint64_t kTwoSecondsTicks = 20000000ULL;
    if (in.monitor_path_exists && !in.monitor_path.empty()) {
      const bool monitor_matches_stale_spi =
          in.background_type == 3 && !in.slideshow_active &&
          in.spi_path_exists && in.monitor_path == in.spi_path;
      if (monitor_matches_stale_spi) {
        std::wstring newer_path;
        if (pick_slideshow_or_spotlight(&newer_path) &&
            newer_path != in.monitor_path) {
          const uint64_t newer_mtime =
              (newer_path == in.transcoded_path) ? in.transcoded_mtime
                                                 : in.slideshow_current_mtime;
          if (newer_mtime > in.monitor_mtime + kTwoSecondsTicks)
            return pick_image(newer_path, false);
        }
      }
      return pick_image(in.monitor_path, false);
    }
    std::wstring dynamic_path;
    if (pick_slideshow_or_spotlight(&dynamic_path))
      return pick_image(dynamic_path, false);
  }

  // When Win11 per-desktop wallpapers differ across desktops (and neither
  // Slideshow nor Spotlight/Solid is overriding them), trust the active
  // desktop's registry Wallpaper directly so switching desktops never flashes
  // the previous desktop's IDesktopWallpaper before Explorer catches up.
  if (in.any_distinct_per_desktop && !in.slideshow_active &&
      in.background_type != 1 && in.background_type != 3 &&
      in.per_desktop_exists && !in.per_desktop_path.empty()) {
    return pick_image(in.per_desktop_path, true);
  }

  // Per-monitor IDesktopWallpaper::GetWallpaper(monitorID) handles static
  // pictures, multi-monitor per-display wallpapers, Spotlight assets, and
  // freshly applied .theme updates.
  if (in.monitor_path_exists && !in.monitor_path.empty()) {
    const bool per_desk =
        in.per_desktop_exists && in.monitor_path == in.per_desktop_path;
    return pick_image(in.monitor_path, per_desk);
  }

  if (in.per_desktop_exists && !in.per_desktop_path.empty() &&
      in.background_type == 0) {
    return pick_image(in.per_desktop_path, true);
  }

  if (fallback_active_image())
    return out;

  out.kind = WallpaperKind::SolidColor;
  return out;
}

std::vector<ResolvedWallpaper> resolve_workspace_wallpapers(
    const RECT& monitor_rect,
    const std::vector<GUID>& desktop_guids,
    int active_index,
    std::wstring* out_monitor_id) {
  WallpaperProbeInputs shared{};

  DWORD bg_type = 0;
  if (reg_read_dword_hkcu(kWallpapersKey, L"BackgroundType", &bg_type))
    shared.background_type = static_cast<int>(bg_type);

  reg_read_string_hkcu(kWallpapersKey, L"CurrentWallpaperPath",
                       &shared.slideshow_current_path);
  shared.slideshow_current_exists = file_exists_non_empty(
      shared.slideshow_current_path, &shared.slideshow_current_mtime);

  shared.spi_path = query_spi_wallpaper_long();
  shared.spi_path_exists =
      file_exists_non_empty(shared.spi_path, &shared.spi_mtime);

  shared.transcoded_path = query_transcoded_wallpaper_path();
  shared.transcoded_exists = file_exists_non_empty(
      shared.transcoded_path, &shared.transcoded_mtime);

  bool has_com_bg = false;
  uint32_t com_bg_rgb = 0;
  bool has_com_fit = false;
  WallpaperFit com_fit = WallpaperFit::Fill;
  std::wstring com_monitor_id;
  query_desktop_wallpaper_com(monitor_rect, &shared.monitor_path,
                              &com_monitor_id, &shared.slideshow_active,
                              &has_com_bg, &com_bg_rgb, &has_com_fit, &com_fit);
  if (has_com_fit) {
    shared.fit = com_fit;
  } else {
    std::wstring style_str, tile_str;
    reg_read_string_hkcu(kDesktopControlKey, L"WallpaperStyle", &style_str);
    reg_read_string_hkcu(kDesktopControlKey, L"TileWallpaper", &tile_str);
    shared.fit =
        parse_wallpaper_fit_from_registry(style_str.c_str(), tile_str.c_str());
  }
  shared.monitor_path_exists =
      file_exists_non_empty(shared.monitor_path, &shared.monitor_mtime);
  shared.single_monitor = (GetSystemMetrics(SM_CMONITORS) <= 1);
  if (shared.single_monitor) {
    shared.cached_image_path =
        query_cached_wallpaper_path(monitor_rect, shared.fit);
    shared.cached_image_exists = file_exists_non_empty(
        shared.cached_image_path, &shared.cached_image_mtime);
  }
  if (out_monitor_id != nullptr) {
    if (!com_monitor_id.empty()) {
      *out_monitor_id = com_monitor_id;
    } else {
      wchar_t rect_id[64]{};
      std::swprintf(rect_id, sizeof(rect_id) / sizeof(rect_id[0]),
                    L"mon:%ld,%ld,%ld,%ld", monitor_rect.left, monitor_rect.top,
                    monitor_rect.right, monitor_rect.bottom);
      *out_monitor_id = rect_id;
    }
  }

  if (has_com_bg) {
    shared.solid_color_rgb = com_bg_rgb;
  } else {
    std::wstring color_str;
    reg_read_string_hkcu(kDesktopColorsKey, L"Background", &color_str);
    shared.solid_color_rgb =
        parse_desktop_color_rgb(color_str.c_str(), GetSysColor(COLOR_DESKTOP));
  }

  const size_t n = desktop_guids.empty() ? 1u : desktop_guids.size();
  const int safe_active =
      (active_index >= 0 && static_cast<size_t>(active_index) < n)
          ? active_index
          : 0;

  std::vector<std::wstring> per_desktop_paths(n);
  std::vector<bool> per_desktop_exists(n, false);
  for (size_t i = 0; i < desktop_guids.size(); ++i) {
    per_desktop_paths[i] = query_per_desktop_wallpaper_reg(desktop_guids[i]);
    per_desktop_exists[i] = file_exists_non_empty(per_desktop_paths[i]);
  }
  const std::wstring active_pd_path = per_desktop_paths[safe_active];
  bool any_distinct = false;
  for (size_t i = 0; i < n; ++i) {
    if (per_desktop_exists[i] && !per_desktop_paths[i].empty() &&
        per_desktop_paths[i] != active_pd_path) {
      any_distinct = true;
      break;
    }
  }

  std::vector<ResolvedWallpaper> out;
  out.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    WallpaperProbeInputs item = shared;
    item.is_active_desktop = (static_cast<int>(i) == safe_active);
    item.per_desktop_path = per_desktop_paths[i];
    item.per_desktop_exists = per_desktop_exists[i];
    item.active_per_desktop_path = active_pd_path;
    item.any_distinct_per_desktop = any_distinct;
    out.push_back(select_wallpaper_from_probe(item));
  }
  return out;
}

ResolvedWallpaper resolve_active_monitor_wallpaper(const RECT& monitor_rect,
                                                   const GUID* desktop_guid) {
  std::vector<GUID> guids;
  if (desktop_guid != nullptr)
    guids.push_back(*desktop_guid);
  auto res = resolve_workspace_wallpapers(monitor_rect, guids, 0);
  if (res.empty())
    return ResolvedWallpaper{};
  return res.front();
}

}  // namespace winome
