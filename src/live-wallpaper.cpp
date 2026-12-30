// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "live-wallpaper.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <mutex>
#include <string>
#include <vector>

namespace winome {
namespace {

std::wstring to_lower_wide(std::wstring s) {
  for (wchar_t& c : s)
    c = static_cast<wchar_t>(towlower(c));
  return s;
}

std::wstring query_hwnd_process_basename(HWND hwnd) {
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0)
    return {};
  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (proc == nullptr)
    return {};
  wchar_t buf[MAX_PATH] = {};
  DWORD len = MAX_PATH;
  std::wstring out;
  if (QueryFullProcessImageNameW(proc, 0, buf, &len) && len > 0) {
    std::wstring full(buf, len);
    const size_t sep = full.find_last_of(L"\\/");
    out = (sep != std::wstring::npos) ? full.substr(sep + 1) : full;
  }
  CloseHandle(proc);
  return out;
}

bool is_known_live_wallpaper_engine_exe(const std::wstring& proc_lower) {
  static const wchar_t* const kEngines[] = {
      L"wallpaper32.exe",
      L"wallpaper64.exe",
      L"webwallpaper32.exe",
      L"lively.exe",
      L"lively.player.web.exe",
      L"lively.player.cefsharp.exe",
      L"lively.player.mpv.exe",
      L"lively.player.vlc.exe",
      L"sucrose.livewallpaper.exe",
      L"sucrose.player.cefsharp.exe",
      L"sucrose.player.mpv.exe",
      L"sucrose.player.webview.exe",
      L"rs-wallpaper.exe",
      L"weebp.exe",
      L"mpv.exe",
      L"komorebi.exe",
      L"rainwallpaper.exe",
      L"desktophut.exe",
  };
  for (const wchar_t* name : kEngines) {
    if (proc_lower == name)
      return true;
  }
  return false;
}

}  // namespace

std::string sanitize_live_wallpaper_mode(const std::string& mode) {
  std::string m = mode;
  for (char& c : m)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (m == "off")
    return "off";
  return "live";
}

bool is_live_wallpaper_candidate(const std::wstring& class_name,
                                 const std::wstring& process_basename,
                                 const RECT& child_rect,
                                 const RECT& monitor_rect,
                                 bool visible) {
  if (!visible)
    return false;
  const LONG mon_w = monitor_rect.right - monitor_rect.left;
  const LONG mon_h = monitor_rect.bottom - monitor_rect.top;
  if (mon_w <= 0 || mon_h <= 0)
    return false;
  if (child_rect.right <= child_rect.left ||
      child_rect.bottom <= child_rect.top) {
    return false;
  }

  const std::wstring cls = to_lower_wide(class_name);
  if (cls == L"shelldll_defview" || cls == L"syslistview32" ||
      cls == L"workerw" || cls == L"progman" || cls == L"folderview" ||
      cls == L"directuihwnd" || cls == L"scrollbar" ||
      cls == L"toolbarwindow32" || cls == L"rebarwindow32" ||
      cls == L"button" || cls == L"static") {
    return false;
  }

  const std::wstring proc = to_lower_wide(process_basename);
  if (proc.empty() || proc == L"explorer.exe" || proc == L"winome.exe" ||
      proc == L"shellexperiencehost.exe" || proc == L"searchhost.exe" ||
      proc == L"startmenuexperiencehost.exe") {
    return false;
  }

  const LONG ix1 = std::max(child_rect.left, monitor_rect.left);
  const LONG iy1 = std::max(child_rect.top, monitor_rect.top);
  const LONG ix2 = std::min(child_rect.right, monitor_rect.right);
  const LONG iy2 = std::min(child_rect.bottom, monitor_rect.bottom);
  if (ix2 <= ix1 || iy2 <= iy1)
    return false;

  const double cov_w = static_cast<double>(ix2 - ix1) / static_cast<double>(mon_w);
  const double cov_h = static_cast<double>(iy2 - iy1) / static_cast<double>(mon_h);
  return cov_w >= 0.5 && cov_h >= 0.5;
}

LiveWallpaperTarget live_wallpaper_detect_target(const RECT& monitor_rect) {
  // Short-TTL per-monitor + negative desktop cache: avoids running synchronous
  // Progman/WorkerW tree walks + full-desktop EnumWindows + OpenProcess twice
  // on the GTK main thread on every dual-monitor Overview open while still
  // detecting newly launched wallpaper engines within 3 seconds.
  struct DetectCacheEntry {
    RECT mon_rect{};
    LiveWallpaperTarget target{};
    ULONGLONG stamp_ms = 0;
  };
  static std::mutex s_detect_mu;
  static std::vector<DetectCacheEntry> s_detect_cache;
  static ULONGLONG s_neg_all_stamp_ms = 0;
  constexpr ULONGLONG kPositiveTtlMs = 2000;
  constexpr ULONGLONG kNegativeTtlMs = 3000;
  const ULONGLONG now_ms = GetTickCount64();
  {
    std::lock_guard<std::mutex> lk(s_detect_mu);
    if (s_neg_all_stamp_ms != 0 &&
        (now_ms - s_neg_all_stamp_ms) < kNegativeTtlMs) {
      return LiveWallpaperTarget{};
    }
    for (const auto& entry : s_detect_cache) {
      if (EqualRect(&entry.mon_rect, &monitor_rect) &&
          (now_ms - entry.stamp_ms) < kPositiveTtlMs) {
        if (!entry.target.active ||
            (entry.target.capture_hwnd != nullptr &&
             IsWindow(entry.target.capture_hwnd) &&
             IsWindowVisible(entry.target.capture_hwnd))) {
          return entry.target;
        }
      }
    }
  }

  LiveWallpaperTarget best;
  long long best_area = 0;

  auto record_candidate = [&](HWND child, HWND preferred_host,
                              const std::wstring& proc, const RECT& rc) {
    const LONG ix1 = std::max(rc.left, monitor_rect.left);
    const LONG iy1 = std::max(rc.top, monitor_rect.top);
    const LONG ix2 = std::min(rc.right, monitor_rect.right);
    const LONG iy2 = std::min(rc.bottom, monitor_rect.bottom);
    const long long area =
        static_cast<long long>(ix2 - ix1) * static_cast<long long>(iy2 - iy1);
    if (area <= best_area)
      return;

    // On Windows 11 24H2, the background WorkerW is a child of Progman rather
    // than a top-level sibling. Using GetAncestor(child, GA_ROOT) returns
    // Progman itself (which composites desktop icons in SHELLDLL_DefView on
    // top of the wallpaper). Prefer the direct non-Progman WorkerW container
    // or the engine window itself when Progman is the root ancestor.
    HWND capture = GetAncestor(child, GA_ROOT);
    if (capture == nullptr)
      capture = preferred_host;
    if (capture != nullptr) {
      wchar_t cap_cls[64] = {};
      GetClassNameW(capture, cap_cls, 64);
      if (_wcsicmp(cap_cls, L"Progman") == 0) {
        if (preferred_host != nullptr && preferred_host != capture) {
          wchar_t host_cls[64] = {};
          GetClassNameW(preferred_host, host_cls, 64);
          if (_wcsicmp(host_cls, L"Progman") != 0)
            capture = preferred_host;
          else
            capture = child;
        } else {
          capture = child;
        }
      }
    }
    if (capture == nullptr)
      capture = child;

    RECT host_rc{};
    if (!GetWindowRect(capture, &host_rc))
      host_rc = rc;
    best_area = area;
    best.active = true;
    best.engine_child_hwnd = child;
    best.capture_hwnd = capture;
    best.host_rect = host_rc;
    best.child_rect = rc;
    best.process_name = proc;
  };

  auto inspect_children = [&](HWND container, HWND workerw_host,
                              auto&& self_ref, int depth) -> void {
    if (container == nullptr || depth > 5)
      return;
    for (HWND child = GetWindow(container, GW_CHILD); child != nullptr;
         child = GetWindow(child, GW_HWNDNEXT)) {
      wchar_t cls[128] = {};
      GetClassNameW(child, cls, 128);
      if (_wcsicmp(cls, L"WorkerW") == 0) {
        self_ref(child, child, self_ref, depth + 1);
        continue;
      }
      // Skip built-in desktop shell children BEFORE OpenProcess / QueryFullProcessImageNameW.
      if (_wcsicmp(cls, L"SHELLDLL_DefView") == 0 ||
          _wcsicmp(cls, L"SysListView32") == 0 ||
          _wcsicmp(cls, L"Progman") == 0 ||
          _wcsicmp(cls, L"FolderView") == 0 ||
          _wcsicmp(cls, L"DirectUIHWND") == 0 ||
          _wcsicmp(cls, L"ScrollBar") == 0 ||
          _wcsicmp(cls, L"ToolbarWindow32") == 0 ||
          _wcsicmp(cls, L"ReBarWindow32") == 0 ||
          _wcsicmp(cls, L"Button") == 0 ||
          _wcsicmp(cls, L"Static") == 0) {
        continue;
      }
      if (!IsWindowVisible(child))
        continue;
      RECT rc{};
      if (GetWindowRect(child, &rc)) {
        const std::wstring proc = query_hwnd_process_basename(child);
        if (is_live_wallpaper_candidate(cls, proc, rc, monitor_rect, true)) {
          record_candidate(child, workerw_host != nullptr ? workerw_host : container,
                           proc, rc);
          continue;
        }
      }
      self_ref(child, workerw_host, self_ref, depth + 1);
    }
  };

  if (HWND progman = FindWindowW(L"Progman", nullptr))
    inspect_children(progman, nullptr, inspect_children, 0);

  for (HWND ww = FindWindowExW(nullptr, nullptr, L"WorkerW", nullptr);
       ww != nullptr;
       ww = FindWindowExW(nullptr, ww, L"WorkerW", nullptr)) {
    inspect_children(ww, ww, inspect_children, 0);
  }

  // Fallback for engines that run as borderless HWND_BOTTOM top-level windows
  // instead of parenting under WorkerW (e.g. Win11 24H2 or standalone players).
  if (!best.active) {
    struct BottomScanCtx {
      RECT mon_rect;
      LiveWallpaperTarget* best;
      long long* best_area;
    };
    BottomScanCtx scan{monitor_rect, &best, &best_area};
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
          auto* ctx = reinterpret_cast<BottomScanCtx*>(lp);
          if (ctx == nullptr || !IsWindowVisible(hwnd) || IsIconic(hwnd))
            return TRUE;
          const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
          if ((ex & WS_EX_TOPMOST) != 0)
            return TRUE;
          const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
          if ((style & WS_CAPTION) == WS_CAPTION && (style & WS_THICKFRAME) != 0)
            return TRUE;
          RECT rc{};
          if (!GetWindowRect(hwnd, &rc))
            return TRUE;
          const LONG ix1 = std::max(rc.left, ctx->mon_rect.left);
          const LONG iy1 = std::max(rc.top, ctx->mon_rect.top);
          const LONG ix2 = std::min(rc.right, ctx->mon_rect.right);
          const LONG iy2 = std::min(rc.bottom, ctx->mon_rect.bottom);
          if (ix2 <= ix1 || iy2 <= iy1)
            return TRUE;
          const LONG mon_w = std::max<LONG>(1, ctx->mon_rect.right - ctx->mon_rect.left);
          const LONG mon_h = std::max<LONG>(1, ctx->mon_rect.bottom - ctx->mon_rect.top);
          if (static_cast<double>(ix2 - ix1) / mon_w < 0.85 ||
              static_cast<double>(iy2 - iy1) / mon_h < 0.85) {
            return TRUE;
          }
          const std::wstring proc = query_hwnd_process_basename(hwnd);
          if (!is_known_live_wallpaper_engine_exe(to_lower_wide(proc)))
            return TRUE;
          const long long area =
              static_cast<long long>(ix2 - ix1) * static_cast<long long>(iy2 - iy1);
          if (area > *ctx->best_area) {
            *ctx->best_area = area;
            ctx->best->active = true;
            ctx->best->engine_child_hwnd = hwnd;
            ctx->best->capture_hwnd = hwnd;
            ctx->best->host_rect = rc;
            ctx->best->child_rect = rc;
            ctx->best->process_name = proc;
          }
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&scan));
  }

  {
    std::lock_guard<std::mutex> lk(s_detect_mu);
    if (!best.active) {
      s_neg_all_stamp_ms = now_ms;
      s_detect_cache.clear();
    } else {
      s_neg_all_stamp_ms = 0;
      bool updated = false;
      for (auto& entry : s_detect_cache) {
        if (EqualRect(&entry.mon_rect, &monitor_rect)) {
          entry.target = best;
          entry.stamp_ms = now_ms;
          updated = true;
          break;
        }
      }
      if (!updated) {
        if (s_detect_cache.size() >= 8)
          s_detect_cache.erase(s_detect_cache.begin());
        s_detect_cache.push_back(DetectCacheEntry{monitor_rect, best, now_ms});
      }
    }
  }

  return best;
}

}  // namespace winome
