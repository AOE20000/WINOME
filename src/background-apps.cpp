// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Async Windows Background Apps + System Tray aggregator for Quick Settings.

#include "background-apps.h"

#include "config.h"
#include "i18n.h"
#include "monitor-manager.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>

namespace winome {
namespace {

struct ListenerEntry {
  BackgroundAppsChangedCallback cb = nullptr;
  void* user_data = nullptr;
};

struct CloseEnumCtx {
  std::unordered_set<DWORD> pids;
  std::vector<HWND> hwnds;
};

struct RecentBackgroundGrace {
  BackgroundAppEntry entry;
  gint64 last_bg_us = 0;
};

constexpr gint64 kForegroundGraceUs = 25LL * 1000LL * 1000LL;
constexpr gint64 kCloseFailedHoldUs = 60LL * 1000LL * 1000LL;

std::mutex g_state_mu;
std::vector<BackgroundAppEntry> g_snapshot;
std::string g_snapshot_digest;
std::vector<ListenerEntry> g_listeners;
std::unordered_map<std::string, RecentBackgroundGrace> g_recent_bg_history;
std::unordered_map<std::string, gint64> g_close_failed_keys;
bool g_has_snapshot = false;

std::atomic<bool> g_running{false};
std::atomic<bool> g_in_flight{false};
std::atomic<bool> g_pending_force{false};
std::atomic<gint64> g_last_refresh_us{0};
std::atomic<uint64_t> g_generation{0};

std::string to_lower_ascii(const std::string& s) {
  std::string out = s;
  for (char& ch : out)
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return out;
}

std::string trim_ascii(const std::string& s) {
  size_t b = 0;
  while (b < s.size() &&
         std::isspace(static_cast<unsigned char>(s[b]))) {
    ++b;
  }
  size_t e = s.size();
  while (e > b &&
         std::isspace(static_cast<unsigned char>(s[e - 1]))) {
    --e;
  }
  return s.substr(b, e - b);
}

std::string exe_basename_lower_from_wide(const std::wstring& path) {
  if (path.empty())
    return {};
  const size_t slash = path.find_last_of(L"\\/");
  std::wstring base =
      (slash == std::wstring::npos) ? path : path.substr(slash + 1);
  return app_utf8_tolower(app_wide_to_utf8(base));
}

bool ascii_icmp(const std::string& a, const std::string& b) {
  const std::string la = to_lower_ascii(a);
  const std::string lb = to_lower_ascii(b);
  if (la != lb)
    return la < lb;
  return a < b;
}

std::string compute_snapshot_digest(
    const std::vector<BackgroundAppEntry>& items) {
  std::string digest;
  digest.reserve(items.size() * 48);
  for (const auto& item : items) {
    digest += (item.kind == BackgroundAppKind::TrayApp) ? "T|" : "B|";
    digest += item.key;
    digest += '|';
    digest += item.title;
    digest += '|';
    digest += item.detail;
    digest += '|';
    digest += std::to_string(item.pids.size());
    digest += '|';
    digest += std::to_string(item.rgba_pixels.size());
    digest += '|';
    digest += item.moved_to_foreground ? 'F' : 'B';
    digest += item.close_failed ? 'X' : 'O';
    digest += item.attention ? 'A' : '-';
    digest += '\n';
  }
  return digest;
}

std::unordered_map<uint64_t, TrayOwnerMeta> resolve_tray_owners(
    const std::vector<TrayIconEntry>& tray_items) {
  std::unordered_map<uint64_t, TrayOwnerMeta> out;
  for (const auto& item : tray_items) {
    if (item.target_hwnd == 0)
      continue;
    HWND hwnd = reinterpret_cast<HWND>(item.target_hwnd);
    if (!IsWindow(hwnd))
      continue;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0)
      continue;
    TrayOwnerMeta meta;
    meta.pid = static_cast<uint32_t>(pid);
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc != nullptr) {
      wchar_t buf[MAX_PATH] = {};
      DWORD len = MAX_PATH;
      if (QueryFullProcessImageNameW(proc, 0, buf, &len) && len > 0) {
        const std::wstring full_w(buf, len);
        meta.exe_base_lower = exe_basename_lower_from_wide(full_w);
        meta.install_dir_lower =
            extract_non_generic_install_dir_lower(app_wide_to_utf8(full_w));
      }
      CloseHandle(proc);
    }
    out.emplace(item.id, std::move(meta));
  }
  return out;
}

std::vector<RawProcessInfo> enumerate_user_session_processes() {
  std::vector<RawProcessInfo> out;
  DWORD my_sid = 0;
  ProcessIdToSessionId(GetCurrentProcessId(), &my_sid);

  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE)
    return out;

  PROCESSENTRY32W pe{};
  pe.dwSize = sizeof(pe);
  if (Process32FirstW(snap, &pe)) {
    do {
      if (pe.th32ProcessID == 0)
        continue;
      DWORD sid = 0;
      if (!ProcessIdToSessionId(pe.th32ProcessID, &sid) || sid != my_sid)
        continue;
      std::string exe = exe_basename_lower_from_wide(pe.szExeFile);
      if (exe.empty())
        continue;
      std::string full_lower;
      HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                pe.th32ProcessID);
      if (proc != nullptr) {
        wchar_t buf[MAX_PATH] = {};
        DWORD len = MAX_PATH;
        if (QueryFullProcessImageNameW(proc, 0, buf, &len) && len > 0) {
          full_lower = to_lower_ascii(app_wide_to_utf8(std::wstring(buf, len)));
          for (char& ch : full_lower) {
            if (ch == '/')
              ch = '\\';
          }
        }
        CloseHandle(proc);
      }
      out.push_back(RawProcessInfo{
          static_cast<uint32_t>(pe.th32ProcessID),
          std::move(exe),
          static_cast<uint32_t>(pe.th32ParentProcessID),
          std::move(full_lower),
      });
    } while (Process32NextW(snap, &pe));
  }
  CloseHandle(snap);
  return out;
}

gboolean notify_listeners_idle(gpointer ud) {
  const uint64_t expected_gen = static_cast<uint64_t>(
      reinterpret_cast<uintptr_t>(ud));
  if (!g_running.load(std::memory_order_acquire) ||
      g_generation.load(std::memory_order_acquire) != expected_gen) {
    return G_SOURCE_REMOVE;
  }

  std::vector<ListenerEntry> snapshot;
  {
    std::lock_guard<std::mutex> lock(g_state_mu);
    snapshot = g_listeners;
  }
  for (const auto& entry : snapshot) {
    if (entry.cb != nullptr)
      entry.cb(entry.user_data);
  }
  return G_SOURCE_REMOVE;
}

void on_systray_source_changed(void* /*ud*/) {
  background_apps_refresh_async(false);
}

void on_config_source_changed(void* /*ud*/) {
  background_apps_refresh_async(true);
}

BOOL CALLBACK collect_pid_top_windows_cb(HWND hwnd, LPARAM lparam) {
  auto* ctx = reinterpret_cast<CloseEnumCtx*>(lparam);
  if (ctx == nullptr)
    return TRUE;
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid != 0 && ctx->pids.count(pid) > 0)
    ctx->hwnds.push_back(hwnd);
  return TRUE;
}

bool is_process_still_alive(DWORD pid) {
  HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (h == nullptr)
    return false;
  DWORD wait_rc = WaitForSingleObject(h, 0);
  CloseHandle(h);
  return wait_rc == WAIT_TIMEOUT;
}

std::vector<ProcessTreeNode> snapshot_process_tree_nodes() {
  std::vector<ProcessTreeNode> nodes;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE)
    return nodes;
  PROCESSENTRY32W pe{};
  pe.dwSize = sizeof(pe);
  if (Process32FirstW(snap, &pe)) {
    do {
      if (pe.th32ProcessID != 0) {
        nodes.push_back(ProcessTreeNode{
            static_cast<uint32_t>(pe.th32ProcessID),
            static_cast<uint32_t>(pe.th32ParentProcessID),
        });
      }
    } while (Process32NextW(snap, &pe));
  }
  CloseHandle(snap);
  return nodes;
}

}  // namespace

std::vector<uint32_t> collect_process_tree_bottom_up(
    const std::vector<uint32_t>& roots,
    const std::vector<ProcessTreeNode>& snapshot) {
  std::unordered_map<uint32_t, std::vector<uint32_t>> children_by_parent;
  for (const auto& node : snapshot) {
    if (node.pid != 0 && node.parent_pid != 0 && node.pid != node.parent_pid)
      children_by_parent[node.parent_pid].push_back(node.pid);
  }
  std::vector<uint32_t> order;
  std::unordered_set<uint32_t> visited;
  auto dfs = [&](uint32_t pid, auto&& self) -> void {
    if (pid == 0 || !visited.insert(pid).second)
      return;
    auto it = children_by_parent.find(pid);
    if (it != children_by_parent.end()) {
      for (uint32_t child : it->second)
        self(child, self);
    }
    order.push_back(pid);
  };
  for (uint32_t root : roots)
    dfs(root, dfs);
  return order;
}

std::string compact_tray_title_and_detail(const std::string& raw_title,
                                          const std::string& app_hint,
                                          std::string* out_detail) {
  if (out_detail != nullptr)
    out_detail->clear();

  size_t split_pos = std::string::npos;
  size_t sep_len = 0;

  const size_t nl = raw_title.find_first_of("\r\n");
  if (nl != std::string::npos) {
    split_pos = nl;
    sep_len = 1;
    if (raw_title[nl] == '\r' && nl + 1 < raw_title.size() &&
        raw_title[nl + 1] == '\n') {
      sep_len = 2;
    }
  }

  const size_t dash = raw_title.find(" - ");
  if (dash != std::string::npos && dash >= 2 &&
      (split_pos == std::string::npos || dash < split_pos)) {
    split_pos = dash;
    sep_len = 3;
  }

  const size_t emdash = raw_title.find(" \xE2\x80\x94 ");
  if (emdash != std::string::npos && emdash >= 2 &&
      (split_pos == std::string::npos || emdash < split_pos)) {
    split_pos = emdash;
    sep_len = 5;
  }

  std::string base =
      (split_pos == std::string::npos) ? raw_title : raw_title.substr(0, split_pos);
  base = trim_ascii(base);
  while (!base.empty() &&
         (base.back() == ':' || base.back() == ',' || base.back() == ';')) {
    base.pop_back();
    base = trim_ascii(base);
  }

  if (base.empty())
    base = !app_hint.empty() ? trim_ascii(app_hint) : trim_ascii(raw_title);

  if (out_detail != nullptr && split_pos != std::string::npos &&
      split_pos + sep_len < raw_title.size()) {
    std::string detail = raw_title.substr(split_pos + sep_len);
    for (char& ch : detail) {
      if (ch == '\r' || ch == '\n' || ch == '\t')
        ch = ' ';
    }
    detail = trim_ascii(detail);
    while (!detail.empty() &&
           (detail.front() == '-' || detail.front() == ':' ||
            detail.front() == ' ')) {
      detail.erase(detail.begin());
    }
    detail = trim_ascii(detail);
    if (!detail.empty() && to_lower_ascii(detail) != to_lower_ascii(base))
      *out_detail = std::move(detail);
  }

  return base;
}

std::string extract_non_generic_install_dir_lower(
    const std::string& full_path_utf8) {
  if (full_path_utf8.empty())
    return {};
  std::string norm = to_lower_ascii(full_path_utf8);
  for (char& ch : norm) {
    if (ch == '/')
      ch = '\\';
  }
  const size_t slash = norm.find_last_of('\\');
  if (slash == std::string::npos || slash == 0)
    return {};
  std::string dir = norm.substr(0, slash);
  while (!dir.empty() && dir.back() == '\\')
    dir.pop_back();
  if (dir.empty())
    return {};
  // Exclude generic root/system directories so unrelated utilities in System32
  // or Program Files root never collide; app/driver-specific subfolders (e.g.
  // DriverStore\FileRepository\..., Program Files\Vendor\App) remain eligible.
  auto ends_with = [](const std::string& s, const char* suf) -> bool {
    const size_t n = std::char_traits<char>::length(suf);
    return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
  };
  if (dir.size() <= 3 || ends_with(dir, ":\\windows") ||
      ends_with(dir, ":\\windows\\system32") ||
      ends_with(dir, ":\\windows\\syswow64") ||
      ends_with(dir, ":\\program files") ||
      ends_with(dir, ":\\program files (x86)")) {
    return {};
  }
  return dir;
}

bool is_windows_system_path_lower(const std::string& full_path_utf8) {
  if (full_path_utf8.empty())
    return false;
  std::string norm = to_lower_ascii(full_path_utf8);
  for (char& ch : norm) {
    if (ch == '/')
      ch = '\\';
  }
  if (norm.find(":\\windows\\") != std::string::npos)
    return true;
  if (norm.find(":\\program files\\windowsapps\\microsoft.windows") !=
      std::string::npos) {
    return true;
  }
  return false;
}

std::string format_background_app_subtitle(BackgroundAppKind kind,
                                           const std::string& detail,
                                           bool zh,
                                           size_t process_count) {
  std::string out =
      (kind == BackgroundAppKind::TrayApp)
          ? (zh ? "\xE6\x89\x98\xE7\x9B\x98\xE5\xBA\x94\xE7\x94\xA8"
                : "Tray App")
          : (zh ? "\xE5\x90\x8E\xE5\x8F\xB0\xE5\xBA\x94\xE7\x94\xA8"
                : "Background App");
  if (kind == BackgroundAppKind::BackgroundApp && process_count > 0) {
    char pbuf[64];
    if (zh) {
      std::snprintf(pbuf, sizeof(pbuf),
                    " \xC2\xB7 %zu \xE4\xB8\xAA\xE8\xBF\x9B\xE7\xA8\x8B",
                    process_count);
    } else {
      std::snprintf(pbuf, sizeof(pbuf),
                    process_count == 1 ? " \xC2\xB7 1 process"
                                       : " \xC2\xB7 %zu processes",
                    process_count);
    }
    out += pbuf;
  }
  if (!detail.empty()) {
    out += " \xC2\xB7 ";
    out += detail;
  }
  return out;
}

std::string format_background_apps_toggle_title(size_t total_count, bool zh) {
  char buf[96];
  if (zh) {
    if (total_count == 0)
      return "\xE6\x97\xA0\xE5\x90\x8E\xE5\x8F\xB0\xE5\xBA\x94\xE7\x94\xA8";
    std::snprintf(buf, sizeof(buf),
                  "%zu \xE4\xB8\xAA\xE5\x90\x8E\xE5\x8F\xB0\xE5\xBA\x94\xE7\x94\xA8",
                  total_count);
    return buf;
  }
  if (total_count == 0)
    return "No Background Apps";
  if (total_count == 1)
    return "1 Background App";
  std::snprintf(buf, sizeof(buf), "%zu Background Apps", total_count);
  return buf;
}

std::string format_background_apps_header_subtitle(size_t tray_count,
                                                   size_t bg_count,
                                                   bool zh) {
  char buf[128];
  if (tray_count == 0 && bg_count == 0) {
    return zh ? "\xE6\x9A\x82\xE6\x97\xA0\xE8\xBF\x90\xE8\xA1\x8C\xE4\xB8\xAD\xE5\xBA\x94\xE7\x94\xA8"
              : "None running";
  }
  if (tray_count > 0 && bg_count > 0) {
    if (zh) {
      std::snprintf(buf, sizeof(buf),
                    "%zu \xE6\x89\x98\xE7\x9B\x98 \xC2\xB7 %zu \xE5\x90\x8E\xE5\x8F\xB0",
                    tray_count, bg_count);
    } else {
      std::snprintf(buf, sizeof(buf),
                    "%zu tray \xC2\xB7 %zu background",
                    tray_count, bg_count);
    }
    return buf;
  }
  if (tray_count > 0) {
    if (zh) {
      std::snprintf(buf, sizeof(buf),
                    "%zu \xE4\xB8\xAA\xE6\x89\x98\xE7\x9B\x98\xE5\xBA\x94\xE7\x94\xA8",
                    tray_count);
    } else {
      std::snprintf(buf, sizeof(buf),
                    tray_count == 1 ? "1 tray app" : "%zu tray apps",
                    tray_count);
    }
    return buf;
  }
  if (zh) {
    std::snprintf(buf, sizeof(buf),
                  "%zu \xE4\xB8\xAA\xE5\x90\x8E\xE5\x8F\xB0\xE5\xBA\x94\xE7\x94\xA8",
                  bg_count);
  } else {
    std::snprintf(buf, sizeof(buf),
                  bg_count == 1 ? "1 background app" : "%zu background apps",
                  bg_count);
  }
  return buf;
}

bool is_ignored_background_exe(const std::string& exe_base_lower) {
  if (exe_base_lower.empty())
    return true;
  static const char* const kIgnored[] = {
      "winome.exe",
      "explorer.exe",
      "cmd.exe",
      "powershell.exe",
      "pwsh.exe",
      "conhost.exe",
      "rundll32.exe",
      "msiexec.exe",
      "regedit.exe",
      "mmc.exe",
      "taskmgr.exe",
      "svchost.exe",
      "dllhost.exe",
      "applicationframehost.exe",
      "runtimebroker.exe",
      "searchhost.exe",
      "shellexperiencehost.exe",
      "startmenuexperiencehost.exe",
      "textinputhost.exe",
      "systemsettings.exe",
      "msedgewebview2.exe",
      "crashpad_handler.exe",
      "update.exe",
      "updater.exe",
      "elevation_service.exe",
      "backgroundtaskhost.exe",
      "wscript.exe",
      "cscript.exe",
      "control.exe",
      "werfault.exe",
      "taskhostw.exe",
      "sihost.exe",
      "ctfmon.exe",
      "fontdrvhost.exe",
      "dwm.exe",
      "csrss.exe",
      "winlogon.exe",
      "lsass.exe",
      "services.exe",
      "smss.exe",
      "searchindexer.exe",
      "searchapp.exe",
      "smartscreen.exe",
      "securityhealthservice.exe",
      "securityhealthsystray.exe",
      "systemsettingsbroker.exe",
      "lockapp.exe",
      "phoneexperiencehost.exe",
      "widgets.exe",
      "widgetservice.exe",
      "openconsole.exe",
      "crashpad.exe",
      "unsecapp.exe",
      "wmiprvse.exe",
      "audiodg.exe",
      "spoolsv.exe",
      "winome-worker.exe",
      "winome-cli.exe",
      "winome-settings.exe",
      "gdbus.exe",
      // Headless Windows hardware/driver helper daemons (not user background apps)
      "igfxem.exe",
      "igfxhk.exe",
      "igfxext.exe",
      "igfxpers.exe",
      "hkcmd.exe",
      "nvcontainer.exe",
      "nvdisplay.container.exe",
      "rtkauduservice64.exe",
      "rtkaudioservice64.exe",
      "ravbg64.exe",
      "amdrsserv.exe",
      "atieclxx.exe",
      "atiesrxx.exe",
      "cncmd.exe",
      "esif_assist_64.exe",
  };
  const std::string lower = to_lower_ascii(exe_base_lower);
  for (const char* name : kIgnored) {
    if (lower == name)
      return true;
  }
  return false;
}

std::vector<BackgroundAppEntry> merge_background_and_tray_apps(
    const std::vector<TrayIconEntry>& tray_items,
    const std::unordered_map<uint64_t, TrayOwnerMeta>& tray_owners,
    const std::vector<AppEntry>& installed_apps,
    const std::vector<RawProcessInfo>& running_procs,
    const std::vector<RunningWindow>& visible_windows,
    bool include_tray,
    uint32_t self_pid) {
  std::unordered_set<std::string> visible_exes;
  for (const auto& w : visible_windows) {
    if (!w.exe_base_lower.empty())
      visible_exes.insert(to_lower_ascii(w.exe_base_lower));
  }

  // Index installed apps by exe basename so both tray items (for richer icons/IDs)
  // and windowless background processes resolve consistently.
  std::unordered_map<std::string, const AppEntry*> exe_to_app;
  for (const auto& app : installed_apps) {
    if (app.target_lower.empty() || is_ignored_background_exe(app.target_lower))
      continue;
    auto it = exe_to_app.find(app.target_lower);
    if (it == exe_to_app.end()) {
      exe_to_app.emplace(app.target_lower, &app);
    } else {
      const AppEntry* prev = it->second;
      const bool prefer =
          (prev->is_uwp && !app.is_uwp) ||
          (prev->is_uwp == app.is_uwp && app.name.size() < prev->name.size());
      if (prefer)
        it->second = &app;
    }
  }

  // Always record tray identities so tray apps are never duplicated as generic
  // Background Apps even when tray_location == "panel".
  std::unordered_set<uint32_t> tray_pids;
  std::unordered_set<std::string> tray_exes;
  std::unordered_set<std::string> tray_names_lower;
  std::unordered_set<std::string> tray_dirs;

  std::vector<BackgroundAppEntry> tray_entries;
  if (include_tray)
    tray_entries.reserve(tray_items.size());

  for (const auto& item : tray_items) {
    std::string detail;
    std::string title = compact_tray_title_and_detail(
        item.title, item.app_hint, &detail);
    if (!title.empty())
      tray_names_lower.insert(to_lower_ascii(title));
    if (!item.app_hint.empty())
      tray_names_lower.insert(to_lower_ascii(item.app_hint));

    uint32_t owner_pid = 0;
    std::string owner_exe;
    auto owner_it = tray_owners.find(item.id);
    if (owner_it != tray_owners.end()) {
      owner_pid = owner_it->second.pid;
      owner_exe = to_lower_ascii(owner_it->second.exe_base_lower);
      if (owner_pid != 0)
        tray_pids.insert(owner_pid);
      if (!owner_exe.empty())
        tray_exes.insert(owner_exe);
      if (!owner_it->second.install_dir_lower.empty())
        tray_dirs.insert(to_lower_ascii(owner_it->second.install_dir_lower));
    }
    if (owner_exe.empty() && !item.app_hint.empty()) {
      std::string hint_exe = to_lower_ascii(item.app_hint);
      if (hint_exe.size() < 4 ||
          hint_exe.compare(hint_exe.size() - 4, 4, ".exe") != 0) {
        hint_exe += ".exe";
      }
      owner_exe = hint_exe;
      tray_exes.insert(owner_exe);
    }

    if (!include_tray)
      continue;

    BackgroundAppEntry entry;
    entry.kind = BackgroundAppKind::TrayApp;
    entry.key = "tray:" + std::to_string(item.id);
    entry.title = std::move(title);
    entry.detail = std::move(detail);
    entry.tooltip = item.title;
    entry.exe_lower = owner_exe;
    entry.tray_id = item.id;
    entry.pid = owner_pid;
    entry.hwnd = item.target_hwnd;
    if (owner_pid != 0)
      entry.pids.push_back(owner_pid);
    entry.icon_width = item.icon_width;
    entry.icon_height = item.icon_height;
    entry.rgba_pixels = item.rgba_pixels;
    entry.fallback_icon_name = tray_fallback_icon_name(item.title, item.app_hint);
    entry.attention = item.attention;

    if (!owner_exe.empty()) {
      auto app_it = exe_to_app.find(owner_exe);
      if (app_it != exe_to_app.end())
        entry.app_id = app_it->second->id;
    }

    tray_entries.push_back(std::move(entry));
  }

  std::sort(tray_entries.begin(), tray_entries.end(),
            [](const BackgroundAppEntry& a, const BackgroundAppEntry& b) {
              return ascii_icmp(a.title, b.title);
            });

  // Backfill tray executables and parent/child driver helper processes from
  // running_procs (Toolhelp snapshot works even for elevated/Admin driver
  // processes where OpenProcess failed in resolve_tray_owners). Also expand
  // visible-window process trees so helpers spawned by foreground apps (e.g.
  // IDE language servers, node workers) are not misreported as background apps.
  std::unordered_map<uint32_t, const RawProcessInfo*> proc_by_pid;
  proc_by_pid.reserve(running_procs.size());
  std::unordered_set<uint32_t> visible_tree_pids;
  std::unordered_set<std::string> visible_dirs;
  for (const auto& p : running_procs) {
    if (p.pid == 0)
      continue;
    proc_by_pid[p.pid] = &p;
    const std::string pexe = to_lower_ascii(p.exe_base_lower);
    if (!pexe.empty() && visible_exes.count(pexe) > 0) {
      visible_tree_pids.insert(p.pid);
      if (!p.full_path_lower.empty()) {
        const std::string vdir =
            extract_non_generic_install_dir_lower(p.full_path_lower);
        if (!vdir.empty())
          visible_dirs.insert(vdir);
      }
    }
  }
  std::unordered_set<uint32_t> tray_tree_pids = tray_pids;
  for (uint32_t tpid : tray_pids) {
    auto pit = proc_by_pid.find(tpid);
    if (pit == proc_by_pid.end())
      continue;
    const std::string texe = to_lower_ascii(pit->second->exe_base_lower);
    if (!texe.empty())
      tray_exes.insert(texe);
    if (!pit->second->full_path_lower.empty()) {
      const std::string tdir =
          extract_non_generic_install_dir_lower(pit->second->full_path_lower);
      if (!tdir.empty())
        tray_dirs.insert(tdir);
    }
    const uint32_t parent_pid = pit->second->parent_pid;
    if (parent_pid != 0) {
      auto par_it = proc_by_pid.find(parent_pid);
      if (par_it != proc_by_pid.end()) {
        const std::string parexe = to_lower_ascii(par_it->second->exe_base_lower);
        if (!parexe.empty() && !is_ignored_background_exe(parexe)) {
          tray_tree_pids.insert(parent_pid);
          tray_exes.insert(parexe);
        }
      }
    }
  }
  for (int hop = 0; hop < 6; ++hop) {
    bool grew = false;
    for (const auto& p : running_procs) {
      if (p.pid == 0 || p.parent_pid == 0)
        continue;
      if (tray_tree_pids.count(p.parent_pid) > 0 &&
          tray_tree_pids.insert(p.pid).second) {
        const std::string cexe = to_lower_ascii(p.exe_base_lower);
        if (!cexe.empty())
          tray_exes.insert(cexe);
        grew = true;
      }
      if (visible_tree_pids.count(p.parent_pid) > 0 &&
          visible_tree_pids.insert(p.pid).second) {
        grew = true;
      }
    }
    if (!grew)
      break;
  }

  // Aggregate running processes without visible windows that either match an
  // installed desktop application or are standalone non-system user/portable
  // apps not already owned by a visible window or tray icon.
  std::unordered_map<std::string, std::vector<uint32_t>> bg_pids_by_app_id;
  std::unordered_map<std::string, const AppEntry*> bg_apps_by_id;
  std::unordered_map<std::string, std::vector<uint32_t>> bg_standalone_pids;

  for (const auto& proc : running_procs) {
    if (proc.pid == 0 || proc.pid == self_pid)
      continue;
    if (tray_tree_pids.count(proc.pid) > 0 ||
        visible_tree_pids.count(proc.pid) > 0) {
      continue;
    }
    const std::string exe = to_lower_ascii(proc.exe_base_lower);
    if (is_ignored_background_exe(exe))
      continue;
    if (visible_exes.count(exe) > 0 || tray_exes.count(exe) > 0)
      continue;

    auto app_it = exe_to_app.find(exe);
    if (app_it != exe_to_app.end()) {
      const AppEntry* app = app_it->second;
      if (!app->name_lower.empty() && tray_names_lower.count(app->name_lower) > 0)
        continue;
      if (!tray_dirs.empty() && !app->target_exe.empty()) {
        const std::string app_dir =
            extract_non_generic_install_dir_lower(app_wide_to_utf8(app->target_exe));
        if (!app_dir.empty() && tray_dirs.count(app_dir) > 0)
          continue;
      }
      if (!match_entry_running_windows(*app, visible_windows).empty())
        continue;

      auto& pids = bg_pids_by_app_id[app->id];
      if (std::find(pids.begin(), pids.end(), proc.pid) == pids.end())
        pids.push_back(proc.pid);
      bg_apps_by_id.emplace(app->id, app);
      continue;
    }

    // Standalone / portable user app outside Windows system directories (e.g.
    // Squirrel/portable tools whose Start Menu shortcut does not point directly
    // to this exe), deduplicated against visible and tray install directories.
    if (!proc.full_path_lower.empty() &&
        !is_windows_system_path_lower(proc.full_path_lower)) {
      const std::string pdir =
          extract_non_generic_install_dir_lower(proc.full_path_lower);
      if (!pdir.empty() &&
          (tray_dirs.count(pdir) > 0 || visible_dirs.count(pdir) > 0)) {
        continue;
      }
      auto& pids = bg_standalone_pids[exe];
      if (std::find(pids.begin(), pids.end(), proc.pid) == pids.end())
        pids.push_back(proc.pid);
    }
  }

  std::vector<BackgroundAppEntry> bg_entries;
  bg_entries.reserve(bg_apps_by_id.size() + bg_standalone_pids.size());
  for (const auto& kv : bg_apps_by_id) {
    const AppEntry* app = kv.second;
    BackgroundAppEntry entry;
    entry.kind = BackgroundAppKind::BackgroundApp;
    entry.key = "bg:" + app->id;
    entry.title = app->name;
    entry.tooltip = app->name;
    entry.app_id = app->id;
    entry.exe_lower = app->target_lower;
    entry.pids = bg_pids_by_app_id[app->id];
    entry.pid = entry.pids.empty() ? 0 : entry.pids.front();
    entry.fallback_icon_name = "application-x-executable-symbolic";
    bg_entries.push_back(std::move(entry));
  }
  for (const auto& kv : bg_standalone_pids) {
    const std::string& exe = kv.first;
    std::string title = exe;
    if (title.size() > 4 && title.compare(title.size() - 4, 4, ".exe") == 0)
      title.resize(title.size() - 4);
    if (!title.empty()) {
      title[0] = static_cast<char>(
          std::toupper(static_cast<unsigned char>(title[0])));
    }
    BackgroundAppEntry entry;
    entry.kind = BackgroundAppKind::BackgroundApp;
    entry.key = "bg-proc:" + exe;
    entry.title = title;
    entry.tooltip = exe;
    entry.exe_lower = exe;
    entry.pids = kv.second;
    entry.pid = entry.pids.empty() ? 0 : entry.pids.front();
    entry.fallback_icon_name = "application-x-executable-symbolic";
    bg_entries.push_back(std::move(entry));
  }

  // Order background apps by process count descending (multi-process apps first),
  // tie-breaking alphabetically so busy Windows background suites stand out.
  std::sort(bg_entries.begin(), bg_entries.end(),
            [](const BackgroundAppEntry& a, const BackgroundAppEntry& b) {
              if (a.pids.size() != b.pids.size())
                return a.pids.size() > b.pids.size();
              return ascii_icmp(a.title, b.title);
            });

  std::vector<BackgroundAppEntry> merged;
  merged.reserve(tray_entries.size() + bg_entries.size());
  for (auto& e : tray_entries)
    merged.push_back(std::move(e));
  for (auto& e : bg_entries)
    merged.push_back(std::move(e));
  return merged;
}

void background_apps_init() {
  bool expected = false;
  if (!g_running.compare_exchange_strong(expected, true,
                                         std::memory_order_acq_rel)) {
    return;
  }
  g_generation.fetch_add(1, std::memory_order_acq_rel);
  g_last_refresh_us.store(0, std::memory_order_release);
  g_pending_force.store(false, std::memory_order_release);
  systray_add_listener(on_systray_source_changed, nullptr);
  add_config_listener(on_config_source_changed, nullptr);
  background_apps_refresh_async(true);
}

void background_apps_shutdown() {
  if (!g_running.exchange(false, std::memory_order_acq_rel))
    return;
  g_generation.fetch_add(1, std::memory_order_acq_rel);
  g_pending_force.store(false, std::memory_order_release);
  systray_remove_listener(on_systray_source_changed, nullptr);
  remove_config_listener(on_config_source_changed, nullptr);
  std::lock_guard<std::mutex> lock(g_state_mu);
  g_listeners.clear();
  g_snapshot.clear();
  g_snapshot_digest.clear();
  g_recent_bg_history.clear();
  g_close_failed_keys.clear();
  g_has_snapshot = false;
}

void background_apps_refresh_async(bool force) {
  if (!g_running.load(std::memory_order_acquire))
    return;

  const gint64 now_us = g_get_monotonic_time();
  const gint64 last_us = g_last_refresh_us.load(std::memory_order_acquire);
  if (!force && last_us > 0 && (now_us - last_us) < 1500LL * 1000LL)
    return;

  bool expected = false;
  if (!g_in_flight.compare_exchange_strong(expected, true,
                                           std::memory_order_acq_rel)) {
    // Only coalesce a follow-up forced pass when another refresh is actually
    // already in flight. Re-check CAS after setting g_pending_force so we
    // never lose a wakeup if the in-flight worker exited concurrently.
    if (!force)
      return;
    g_pending_force.store(true, std::memory_order_release);
    expected = false;
    if (!g_in_flight.compare_exchange_strong(expected, true,
                                             std::memory_order_acq_rel)) {
      return;
    }
    g_pending_force.store(false, std::memory_order_release);
  }

  const uint64_t gen = g_generation.load(std::memory_order_acquire);
  const bool include_tray = (get_config().tray_location != "panel");

  std::thread([gen, include_tray]() {
    auto finish = [&]() {
      g_last_refresh_us.store(g_get_monotonic_time(), std::memory_order_release);
      g_in_flight.store(false, std::memory_order_release);
      if (g_pending_force.exchange(false, std::memory_order_acq_rel) &&
          g_running.load(std::memory_order_acquire) &&
          g_generation.load(std::memory_order_acquire) == gen) {
        g_idle_add(
            [](gpointer) -> gboolean {
              background_apps_refresh_async(true);
              return G_SOURCE_REMOVE;
            },
            nullptr);
      }
    };

    if (!g_running.load(std::memory_order_acquire) ||
        g_generation.load(std::memory_order_acquire) != gen) {
      finish();
      return;
    }

    const std::vector<TrayIconEntry> tray_items = systray_get_items();
    const std::unordered_map<uint64_t, TrayOwnerMeta> tray_owners =
        resolve_tray_owners(tray_items);
    const std::vector<AppEntry> installed_apps = app_index_get_all();
    const std::vector<RunningWindow> visible_windows =
        app_index_enumerate_running_windows();
    const std::vector<RawProcessInfo> running_procs =
        enumerate_user_session_processes();

    std::vector<BackgroundAppEntry> next = merge_background_and_tray_apps(
        tray_items, tray_owners, installed_apps, running_procs, visible_windows,
        include_tray, static_cast<uint32_t>(GetCurrentProcessId()));

    // Retain background apps that recently transitioned to foreground (grace
    // period) and surface close_failed flags so the user can force-kill the
    // process tree immediately when standard close fails or pops a foreground
    // prompt (#11).
    const gint64 now_snap_us = g_get_monotonic_time();
    std::unordered_set<uint32_t> alive_pids;
    alive_pids.reserve(running_procs.size());
    for (const auto& p : running_procs)
      alive_pids.insert(p.pid);
    std::unordered_set<std::string> present_keys;
    present_keys.reserve(next.size());
    for (const auto& e : next)
      present_keys.insert(e.key);

    {
      std::lock_guard<std::mutex> lock(g_state_mu);
      for (auto it = g_close_failed_keys.begin();
           it != g_close_failed_keys.end();) {
        if ((now_snap_us - it->second) > kCloseFailedHoldUs)
          it = g_close_failed_keys.erase(it);
        else
          ++it;
      }
      for (auto& e : next) {
        e.moved_to_foreground = false;
        e.close_failed = (g_close_failed_keys.count(e.key) > 0);
        g_recent_bg_history[e.key] = RecentBackgroundGrace{e, now_snap_us};
      }
      for (auto it = g_recent_bg_history.begin();
           it != g_recent_bg_history.end();) {
        if (present_keys.count(it->first) > 0) {
          ++it;
          continue;
        }
        if ((now_snap_us - it->second.last_bg_us) > kForegroundGraceUs) {
          it = g_recent_bg_history.erase(it);
          continue;
        }
        // Keep only if at least one of its PIDs is still running in this session.
        std::vector<uint32_t> live_pids;
        for (uint32_t pid : it->second.entry.pids) {
          if (alive_pids.count(pid) > 0)
            live_pids.push_back(pid);
        }
        if (live_pids.empty() && it->second.entry.pid != 0 &&
            alive_pids.count(it->second.entry.pid) > 0) {
          live_pids.push_back(it->second.entry.pid);
        }
        if (live_pids.empty()) {
          g_close_failed_keys.erase(it->first);
          it = g_recent_bg_history.erase(it);
          continue;
        }
        BackgroundAppEntry retained = it->second.entry;
        retained.pids = std::move(live_pids);
        retained.pid = retained.pids.front();
        retained.moved_to_foreground = true;
        retained.close_failed = (g_close_failed_keys.count(retained.key) > 0);
        next.push_back(std::move(retained));
        ++it;
      }
    }

    std::string next_digest = compute_snapshot_digest(next);

    bool changed = false;
    {
      std::lock_guard<std::mutex> lock(g_state_mu);
      if (!g_has_snapshot || g_snapshot_digest != next_digest) {
        g_snapshot = std::move(next);
        g_snapshot_digest = std::move(next_digest);
        g_has_snapshot = true;
        changed = true;
      }
    }

    if (changed && g_running.load(std::memory_order_acquire) &&
        g_generation.load(std::memory_order_acquire) == gen) {
      g_idle_add(notify_listeners_idle,
                 reinterpret_cast<gpointer>(static_cast<uintptr_t>(gen)));
    }

    finish();
  }).detach();
}

std::vector<BackgroundAppEntry> background_apps_get_snapshot() {
  std::lock_guard<std::mutex> lock(g_state_mu);
  return g_snapshot;
}

void background_apps_add_listener(BackgroundAppsChangedCallback cb,
                                  void* user_data) {
  if (cb == nullptr)
    return;
  std::lock_guard<std::mutex> lock(g_state_mu);
  g_listeners.push_back(ListenerEntry{cb, user_data});
}

void background_apps_remove_listener(BackgroundAppsChangedCallback cb,
                                     void* user_data) {
  std::lock_guard<std::mutex> lock(g_state_mu);
  g_listeners.erase(
      std::remove_if(g_listeners.begin(), g_listeners.end(),
                     [cb, user_data](const ListenerEntry& e) {
                       return e.cb == cb && e.user_data == user_data;
                     }),
      g_listeners.end());
}

GdkTexture* background_apps_create_icon_texture(
    const BackgroundAppEntry& entry,
    int px) {
  if (entry.icon_width > 0 && entry.icon_height > 0) {
    const size_t expected = static_cast<size_t>(entry.icon_width) *
                            static_cast<size_t>(entry.icon_height) * 4;
    if (entry.rgba_pixels.size() == expected) {
      GBytes* bytes =
          g_bytes_new(entry.rgba_pixels.data(), entry.rgba_pixels.size());
      GdkTexture* tex = gdk_memory_texture_new(
          entry.icon_width, entry.icon_height, GDK_MEMORY_R8G8B8A8, bytes,
          static_cast<gsize>(entry.icon_width) * 4);
      g_bytes_unref(bytes);
      return tex;
    }
  }

  if (!entry.app_id.empty()) {
    AppEntry app;
    if (app_index_find_by_id(entry.app_id, &app))
      return app_icon_for_entry(app, px);
  }
  return nullptr;
}

void background_apps_activate(const BackgroundAppEntry& entry,
                              bool secondary_menu,
                              int screen_x,
                              int screen_y) {
  AllowSetForegroundWindow(ASFW_ANY);
  if (entry.kind == BackgroundAppKind::TrayApp) {
    systray_activate_item(entry.tray_id, secondary_menu, screen_x, screen_y);
    return;
  }

  POINT pt{screen_x, screen_y};
  if (pt.x == 0 && pt.y == 0)
    GetCursorPos(&pt);
  HMONITOR target_mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);

  if (!entry.app_id.empty()) {
    AppEntry app;
    if (app_index_find_by_id(entry.app_id, &app)) {
      watch_window_activation_for_monitor(
          target_mon, static_cast<DWORD>(entry.pid),
          /*allow_existing_foreground=*/true, 5000);
      app_index_launch(app);
      return;
    }
  }

  if (entry.hwnd != 0) {
    watch_window_activation_for_monitor(
        target_mon, static_cast<DWORD>(entry.pid),
        /*allow_existing_foreground=*/true, 3000);
    app_index_activate_hwnd(reinterpret_cast<HWND>(entry.hwnd));
  }
}

void background_apps_quit_async(const BackgroundAppEntry& entry,
                                void (*on_done)(void*),
                                void* user_data) {
  std::vector<uint32_t> pids = entry.pids;
  if (entry.pid != 0 &&
      std::find(pids.begin(), pids.end(), entry.pid) == pids.end()) {
    pids.push_back(entry.pid);
  }
  const uintptr_t hwnd_hint = entry.hwnd;
  const std::string entry_key = entry.key;

  std::thread([pids = std::move(pids), hwnd_hint, entry_key, on_done,
               user_data]() {
    CloseEnumCtx ctx;
    for (uint32_t pid : pids) {
      if (pid != 0)
        ctx.pids.insert(static_cast<DWORD>(pid));
    }

    if (hwnd_hint != 0) {
      HWND hw = reinterpret_cast<HWND>(hwnd_hint);
      if (IsWindow(hw))
        PostMessageW(hw, WM_CLOSE, 0, 0);
    }

    bool any_remained_alive = false;
    if (!ctx.pids.empty()) {
      const std::vector<uint32_t> pre_tree =
          collect_process_tree_bottom_up(pids, snapshot_process_tree_nodes());
      EnumWindows(collect_pid_top_windows_cb, reinterpret_cast<LPARAM>(&ctx));
      for (HWND hw : ctx.hwnds) {
        if (IsWindow(hw))
          PostMessageW(hw, WM_CLOSE, 0, 0);
      }

      for (int attempt = 0; attempt < 12; ++attempt) {
        bool any_alive = false;
        for (DWORD pid : ctx.pids) {
          if (is_process_still_alive(pid)) {
            any_alive = true;
            break;
          }
        }
        if (!any_alive)
          break;
        Sleep(100);
      }

      for (DWORD pid : ctx.pids) {
        if (!is_process_still_alive(pid))
          continue;
        HANDLE proc = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
        if (proc != nullptr) {
          TerminateProcess(proc, 0);
          CloseHandle(proc);
        }
      }
      Sleep(80);
      for (DWORD pid : ctx.pids) {
        if (is_process_still_alive(pid)) {
          any_remained_alive = true;
          break;
        }
      }
      if (!any_remained_alive) {
        const DWORD self_pid = GetCurrentProcessId();
        for (uint32_t tree_pid : pre_tree) {
          if (tree_pid == 0 || tree_pid == self_pid)
            continue;
          if (is_process_still_alive(static_cast<DWORD>(tree_pid))) {
            any_remained_alive = true;
            break;
          }
        }
      }
    }

    if (!entry_key.empty()) {
      std::lock_guard<std::mutex> lock(g_state_mu);
      if (any_remained_alive)
        g_close_failed_keys[entry_key] = g_get_monotonic_time();
      else
        g_close_failed_keys.erase(entry_key);
    }

    struct DonePayload {
      void (*on_done)(void*) = nullptr;
      void* user_data = nullptr;
    };
    auto* done = new DonePayload{on_done, user_data};
    g_idle_add(
        [](gpointer ud) -> gboolean {
          std::unique_ptr<DonePayload> p(static_cast<DonePayload*>(ud));
          if (p->on_done != nullptr)
            p->on_done(p->user_data);
          background_apps_refresh_async(true);
          return G_SOURCE_REMOVE;
        },
        done);
  }).detach();
}

void background_apps_force_kill_tree_async(const BackgroundAppEntry& entry,
                                           void (*on_done)(void*),
                                           void* user_data) {
  std::vector<uint32_t> roots = entry.pids;
  if (entry.pid != 0 &&
      std::find(roots.begin(), roots.end(), entry.pid) == roots.end()) {
    roots.push_back(entry.pid);
  }
  const std::string entry_key = entry.key;

  std::thread([roots = std::move(roots), entry_key, on_done, user_data]() {
    const DWORD self_pid = GetCurrentProcessId();
    const std::vector<ProcessTreeNode> snap = snapshot_process_tree_nodes();
    const std::vector<uint32_t> tree_pids =
        collect_process_tree_bottom_up(roots, snap);
    for (uint32_t pid : tree_pids) {
      if (pid == 0 || pid == self_pid)
        continue;
      HANDLE proc = OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
      if (proc != nullptr) {
        TerminateProcess(proc, 1);
        CloseHandle(proc);
      }
    }
    if (!entry_key.empty()) {
      std::lock_guard<std::mutex> lock(g_state_mu);
      g_close_failed_keys.erase(entry_key);
      g_recent_bg_history.erase(entry_key);
    }
    struct DonePayload {
      void (*on_done)(void*) = nullptr;
      void* user_data = nullptr;
    };
    auto* done = new DonePayload{on_done, user_data};
    g_idle_add(
        [](gpointer ud) -> gboolean {
          std::unique_ptr<DonePayload> p(static_cast<DonePayload*>(ud));
          if (p->on_done != nullptr)
            p->on_done(p->user_data);
          background_apps_refresh_async(true);
          return G_SOURCE_REMOVE;
        },
        done);
  }).detach();
}

}  // namespace winome
