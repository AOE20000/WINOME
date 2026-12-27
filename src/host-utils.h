// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Host process privileges and DPI awareness.

#pragma once

#include <windows.h>

#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace winome {

// Enable a named privilege (e.g. L"SeTcbPrivilege") on the current process
// token. Returns true when the privilege was enabled.
bool enable_privilege(const wchar_t* name);

// Returns true when the current process runs with an elevated administrator
// token (TokenElevation).
bool is_process_elevated();

// Pure decision helper (#8): launch a child app at Medium IL via Explorer's
// IShellDispatch2::ShellExecute whenever WINOME itself is elevated, the user
// did not explicitly ask for "Run as Administrator", and de-elevation is enabled.
inline bool should_deelevate_launch(bool process_elevated,
                                    bool explicit_as_admin,
                                    bool config_deelevate_enabled) {
  return process_elevated && !explicit_as_admin && config_deelevate_enabled;
}

// Launch @file at Medium IL (standard user token) via Explorer's documented
// IShellWindows -> IShellBrowser -> IShellFolderViewDual -> IShellDispatch2
// automation interface (zero injection). Returns false if Explorer automation
// is unavailable so callers can cleanly fall back to ShellExecuteExW.
bool shell_execute_deelevated(const std::wstring& file,
                              const std::wstring& params = L"",
                              const std::wstring& working_dir = L"",
                              int show_cmd = SW_SHOWNORMAL);

// Launch a direct executable @exe_path at Medium IL using Explorer's duplicated
// primary token via CreateProcessWithTokenW. Unlike IShellDispatch2::ShellExecute,
// this bypasses Explorer's SmartScreen / ShellExecute security prompt when
// launching trusted sibling binaries such as winome-settings.exe.
bool create_process_deelevated(const std::wstring& exe_path,
                               const std::wstring& args = L"",
                               const std::wstring& working_dir = L"",
                               int show_cmd = SW_SHOWNORMAL);

// Pure helper identifying Explorer or shell: URI launch targets that must
// never silently spawn a separate High-IL explorer.exe process.
inline bool is_explorer_or_shell_target(const std::wstring& file) {
  if (file.empty())
    return false;
  if (file.size() >= 6 && _wcsnicmp(file.c_str(), L"shell:", 6) == 0)
    return true;
  const size_t sep = file.find_last_of(L"\\/");
  const wchar_t* base =
      (sep == std::wstring::npos) ? file.c_str() : (file.c_str() + sep + 1);
  return _wcsicmp(base, L"explorer.exe") == 0;
}

// Pure helper constructing Medium-IL explorer.exe arguments for a shell: URI or
// direct explorer.exe invocation when falling back to CreateProcessWithTokenW.
inline std::wstring build_explorer_deelevated_args(const std::wstring& file,
                                                   const std::wstring& params) {
  if (file.size() >= 6 && _wcsnicmp(file.c_str(), L"shell:", 6) == 0) {
    if (params.empty())
      return file;
    return file + L" " + params;
  }
  return params;
}

// Best-effort Medium-IL launch: tries IShellDispatch2::ShellExecute first, then
// falls back to CreateProcessWithTokenW using Explorer's Medium-IL token (or
// startup-cached Medium-IL token when Explorer is stopped) for explorer.exe /
// shell: URIs and direct .exe paths so elevated WINOME shells do not silently
// fall back to High-IL ShellExecuteExW.
bool launch_deelevated_best_effort(const std::wstring& file,
                                   const std::wstring& params = L"",
                                   const std::wstring& working_dir = L"",
                                   int show_cmd = SW_SHOWNORMAL);

// Snapshot Explorer's Medium-IL primary token while explorer.exe is running so
// de-elevated app launches keep working cleanly if explorer.exe stops/crashes.
bool cache_medium_il_token_from_explorer();

// True when Windows Explorer's desktop shell window (GetShellWindow) is alive.
bool is_explorer_shell_running();

// Relaunch Windows File Explorer (explorer.exe) at Medium IL when stopped or
// unresponsive (safe on any thread).
void restart_explorer_shell_async();

// Pure helpers controlling startup self-elevation and safe relaunch arguments.
inline bool should_attempt_auto_elevate(bool config_enabled,
                                        bool already_elevated,
                                        bool no_elevate_flag) {
  return config_enabled && !already_elevated && !no_elevate_flag;
}

// Decide whether WINOME should enter Activities Overview automatically on
// startup (matching GNOME Shell 40+ default session-start behavior).
inline bool should_open_overview_on_startup(bool config_start_in_overview,
                                            bool explicit_show_overview_flag,
                                            bool no_overview_flag,
                                            bool open_settings_flag,
                                            bool is_restart_after_pid) {
  if (no_overview_flag)
    return false;
  if (explicit_show_overview_flag)
    return true;
  if (open_settings_flag || is_restart_after_pid)
    return false;
  return config_start_in_overview;
}

// Bounded readiness gate for GNOME-style startup Overview: wait briefly until
// both the Virtual Desktop worker (so dynamic workspace #2 exists on frame 1)
// and the App Index worker (so Dash favorites and App Grid icons are ready on
// frame 1) have delivered their initial snapshots, or until @max_wait_ms has
// elapsed.
inline bool should_wait_for_startup_overview_ready(bool vd_ready,
                                                   bool app_index_ready,
                                                   int64_t elapsed_ms,
                                                   int64_t max_wait_ms = 800,
                                                   bool wallpaper_ready = true) {
  if (vd_ready && app_index_ready && wallpaper_ready)
    return false;
  return elapsed_ms < max_wait_ms;
}

inline std::wstring quote_win32_arg(const std::wstring& arg) {
  if (!arg.empty() &&
      arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
    return arg;
  }
  std::wstring out;
  out.push_back(L'"');
  size_t backslashes = 0;
  for (wchar_t ch : arg) {
    if (ch == L'\\') {
      ++backslashes;
    } else if (ch == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
      backslashes = 0;
    } else {
      if (backslashes > 0) {
        out.append(backslashes, L'\\');
        backslashes = 0;
      }
      out.push_back(ch);
    }
  }
  if (backslashes > 0)
    out.append(backslashes * 2, L'\\');
  out.push_back(L'"');
  return out;
}

inline std::wstring build_elevated_relaunch_args(
    const std::vector<std::wstring>& original_args) {
  std::wstring out;
  for (const auto& arg : original_args) {
    if (arg == L"--no-elevate")
      continue;
    if (!out.empty())
      out.push_back(L' ');
    out += quote_win32_arg(arg);
  }
  if (!out.empty())
    out.push_back(L' ');
  out += L"--no-elevate";
  return out;
}

// Set per-monitor DPI awareness. Prefers the Windows 10 1703+ API and falls
// back to the shcore variant on older systems. Returns true on success.
bool set_process_dpi_aware();

// Returns the writable per-user data directory (%LOCALAPPDATA%\WINOME),
// creating it if necessary.
std::wstring app_data_dir();

// Returns an ASCII-safe (8.3 short path when available, UTF-8 otherwise)
// path to app_data_dir() for libraries like fontconfig/FreeType that fail
// on non-ASCII paths on Windows.
std::string app_data_dir_ascii();

// Pure & HWND helpers for the Overview default blacklist (filters system ghost
// surfaces like "Windows Input Experience" / TextInputHost, nameless blank
// explorer.exe windows, and suspended/cloaked UWP "Settings" / "设置" shells
// when enabled in settings).
// @cloaked_flags is the optional DWMWA_CLOAKED bitmask (DWM_CLOAKED_APP = 0x1,
// DWM_CLOAKED_SHELL = 0x2, DWM_CLOAKED_INHERITED = 0x4); when 0 and @cloaked is
// true, it is treated as DWM_CLOAKED_SHELL.
// @has_core_window indicates whether an ApplicationFrameWindow hosts a live
// Windows.UI.Core.CoreWindow child (ignored for non-UWP classes).
bool is_overview_default_blacklisted_window_info(
    const std::string& class_name_utf8,
    const std::string& proc_name_utf8,
    const std::string& title_utf8,
    bool cloaked,
    DWORD cloaked_flags = 0,
    bool has_core_window = true);
bool is_overview_default_blacklisted_hwnd(HWND hwnd, bool enabled);

// Strip minimize/maximize/thick-frame styles from internal shell overlays so
// Windows cannot collapse WS_EX_TOOLWINDOW surfaces into 160x28 classic bars.
inline LONG_PTR strip_overlay_minimize_styles(LONG_PTR style) {
  return style & ~static_cast<LONG_PTR>(WS_MINIMIZEBOX | WS_MAXIMIZEBOX |
                                        WS_THICKFRAME);
}

// True only for WINOME's own GTK4 Win32 surfaces and internal shell HWNDs,
// excluding third-party injected IME/COM windows sharing our process ID
// (e.g. Sogou Pinyin SoPY_Status, IME, MSCTFIME UI, tooltips_class32).
inline bool is_winome_shell_window_class(const wchar_t* cls) {
  if (cls == nullptr || cls[0] == L'\0')
    return false;
  return wcsncmp(cls, L"gdkSurface", 10) == 0 ||
         wcsncmp(cls, L"WINOME_", 7) == 0;
}

// Pure predicate deciding whether WM_SYSCOMMAND should be suppressed on a
// hardened shell overlay HWND (always blocks minimize/maximize; optionally
// blocks SC_CLOSE so Alt+F4 can never terminate permanent shell chrome).
inline bool should_block_overlay_syscommand(WPARAM wParam, bool block_close) {
  const WPARAM cmd = wParam & 0xFFF0u;
  if (cmd == SC_MINIMIZE || cmd == SC_MAXIMIZE)
    return true;
  if (block_close && cmd == SC_CLOSE)
    return true;
  return false;
}

// Harden a shell overlay HWND (panel, popover, toast banner, OSD, overview
// chrome) against accidental minimization on Win+D / display changes, and
// (when @block_close is true) against Alt+F4 / SC_CLOSE termination.
void harden_shell_overlay_hwnd(HWND hwnd, bool block_close = true);

// Win32 Tablet/Pen system gesture flags disabling Windows' delayed touch
// Press-and-Hold right-click-on-release, tap feedback, barrel feedback, and
// flicks so WINOME's own unified long-press-while-holding timer fires
// immediately without waiting for finger release.
inline constexpr UINT kWmTabletQuerySystemGestureStatus = 0x02CCu;
inline constexpr ULONG_PTR kTabletDisableSystemGestures =
    0x00000001u /* TABLET_DISABLE_PRESSANDHOLD */ |
    0x00000008u /* TABLET_DISABLE_PENTAPFEEDBACK */ |
    0x00000010u /* TABLET_DISABLE_PENBARRELFEEDBACK */ |
    0x00010000u /* TABLET_DISABLE_FLICKS */;

// Disable Windows' native touch Press-and-Hold and single-finger WM_GESTURE
// buffering on @hwnd so stationary touch-downs reach GTK/WINOME immediately.
void disable_win32_touch_press_and_hold(HWND hwnd);

// Acquire Win32 foreground & keyboard focus for an interactive WINOME shell
// window (panel popover, Run dialog, End Session dialog, Overview, App Folder
// rename, context menu parent) without blocking the GTK main loop on hung or
// fullscreen foreign processes. Returns true when GetForegroundWindow() == hwnd.
bool acquire_shell_foreground(HWND hwnd, bool current_fg_is_fullscreen = false);

// True for the synthetic VK=0xFF keyboard pulse emitted by
// acquire_shell_foreground() to release Windows' foreground lock. Filtering it
// in shell WndProcs prevents GTK4 from mistaking it for user keyboard input
// and turning on :focus-visible rings on mouse-opened windows.
inline bool should_filter_synthetic_unlock_key(UINT msg, WPARAM wParam) {
  return (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN ||
          msg == WM_SYSKEYUP) &&
         wParam == 0xFFu;
}

// Detach, cloak, and make click-through GTK4's internal GdkWin32GL backing
// swapchain HWNDs (created when GDK_WIN32_FORCE_DCOMP=1) so owner DWM uncloak
// or SetWindowPos/BringWindowToTop can never expose them fullscreen above UI.
void sanitize_gdk_gl_backing_windows();

// Merge "dcomp" into GDK_DEBUG for GTK >= 4.24 (MR !9593 removed
// GDK_WIN32_FORCE_DCOMP and made DirectComposition opt-in via GDK_DEBUG=dcomp).
// Respects explicit opt-out via GDK_WIN32_FORCE_DCOMP=0/false or GDK_DEBUG
// containing "no-dcomp", while preserving any existing debug tokens (e.g.
// "events" -> "events,dcomp").
inline std::string merge_gdk_debug_dcomp(const char* current_gdk_debug,
                                         const char* force_dcomp) {
  auto eq_ascii_ci = [](const std::string& a, const char* b) {
    size_t n = 0;
    while (b[n] != '\0')
      ++n;
    if (a.size() != n)
      return false;
    for (size_t i = 0; i < n; ++i) {
      if (std::tolower(static_cast<unsigned char>(a[i])) !=
          std::tolower(static_cast<unsigned char>(b[i])))
        return false;
    }
    return true;
  };
  const std::string cur = current_gdk_debug ? current_gdk_debug : "";
  if (force_dcomp != nullptr && force_dcomp[0] != '\0') {
    const std::string fd = force_dcomp;
    if (fd == "0" || eq_ascii_ci(fd, "false"))
      return cur;
  }

  bool has_any_token = false;
  bool found_dcomp = false;
  bool found_opt_out = false;
  std::string tok;
  auto flush_tok = [&]() {
    if (tok.empty())
      return;
    has_any_token = true;
    if (eq_ascii_ci(tok, "dcomp") || eq_ascii_ci(tok, "all"))
      found_dcomp = true;
    else if (eq_ascii_ci(tok, "no-dcomp"))
      found_opt_out = true;
    tok.clear();
  };
  for (unsigned char ch : cur) {
    if (ch == ',' || ch == ':' || std::isspace(ch))
      flush_tok();
    else
      tok.push_back(static_cast<char>(ch));
  }
  flush_tok();
  if (found_dcomp || found_opt_out)
    return cur;
  if (!has_any_token)
    return "dcomp";
  return cur + ",dcomp";
}

// Merge "full-redraw" into GSK_DEBUG when running GskCairoRenderer on
// Win32 DirectComposition to work around GTK 4.22.4 gdkcairocontext-win32.c
// calling Present1 with DirtyRectsCount > 0 after ResizeBuffers (which causes
// permanent DXGI_ERROR_INVALID_CALL freezes).
//
// DirectComposition is signalled by GDK_WIN32_FORCE_DCOMP on GTK <= 4.22 and by
// GDK_DEBUG=dcomp on GTK >= 4.24, so accept either. Requiring only the old
// variable would skip the workaround on newer GTK even though DComp is on.
inline std::string merge_gsk_debug_full_redraw(const char* current_gsk_debug,
                                               const char* renderer,
                                               const char* force_dcomp,
                                               const char* gdk_debug = nullptr) {
  auto eq_ascii_ci = [](const std::string& a, const char* b) {
    size_t n = 0;
    while (b[n] != '\0')
      ++n;
    if (a.size() != n)
      return false;
    for (size_t i = 0; i < n; ++i) {
      if (std::tolower(static_cast<unsigned char>(a[i])) !=
          std::tolower(static_cast<unsigned char>(b[i])))
        return false;
    }
    return true;
  };
  const std::string cur = current_gsk_debug ? current_gsk_debug : "";
  if (renderer == nullptr || !eq_ascii_ci(renderer, "cairo"))
    return cur;

  // DComp enabled via the legacy variable?
  bool dcomp_on = false;
  if (force_dcomp != nullptr && force_dcomp[0] != '\0') {
    const std::string fd = force_dcomp;
    if (fd != "0" && !eq_ascii_ci(fd, "false"))
      dcomp_on = true;
  }
  // ...or via GDK_DEBUG=dcomp (GTK >= 4.24)?
  if (!dcomp_on && gdk_debug != nullptr) {
    std::string t;
    const std::string dbg = gdk_debug;
    for (size_t i = 0; i <= dbg.size(); ++i) {
      const char ch = (i < dbg.size()) ? dbg[i] : ',';
      if (ch == ',' || ch == ':' || std::isspace(static_cast<unsigned char>(ch))) {
        if (eq_ascii_ci(t, "dcomp") || eq_ascii_ci(t, "all")) {
          dcomp_on = true;
          break;
        }
        t.clear();
      } else {
        t.push_back(ch);
      }
    }
  }
  if (!dcomp_on)
    return cur;

  bool has_any_token = false;
  std::string tok;
  auto flush_tok = [&](bool* found_full) {
    if (tok.empty())
      return;
    has_any_token = true;
    if (eq_ascii_ci(tok, "full-redraw") || eq_ascii_ci(tok, "all"))
      *found_full = true;
    tok.clear();
  };
  bool found_full = false;
  for (unsigned char ch : cur) {
    if (ch == ',' || ch == ':' || std::isspace(ch))
      flush_tok(&found_full);
    else
      tok.push_back(static_cast<char>(ch));
  }
  flush_tok(&found_full);
  if (found_full)
    return cur;
  if (!has_any_token)
    return "full-redraw";
  return cur + ",full-redraw";
}

// Upstream gnome-shell calendar.js 6-week padding policy:
// @first_day_dow_sun0 and @week_start_sun0 are 0=Sunday..6=Saturday.
// When a month starts on @week_start_sun0 (days_to_week_start == 0), pad one
// full week before the 1st so balanced 6-week grids don't dump two trailing
// rows of next-month days at the bottom.
inline int compute_calendar_grid_lead_days(int first_day_dow_sun0,
                                           int week_start_sun0) {
  const int ws = ((week_start_sun0 % 7) + 7) % 7;
  const int fd = ((first_day_dow_sun0 % 7) + 7) % 7;
  const int days_to_week_start = (7 + fd - ws) % 7;
  const int week_padding = (days_to_week_start == 0) ? 7 : 0;
  return week_padding + days_to_week_start;
}

inline int days_in_calendar_month(int year, int month_1_based) {
  static constexpr int kDays[12] = {
      31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const int m =
      (month_1_based < 1) ? 1 : (month_1_based > 12 ? 12 : month_1_based);
  if (m == 2) {
    const bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
    return leap ? 29 : 28;
  }
  return kDays[m - 1];
}

inline int clamp_day_for_month(int year, int month_1_based, int day) {
  const int max_d = days_in_calendar_month(year, month_1_based);
  if (day < 1)
    return 1;
  return day > max_d ? max_d : day;
}

// Pure helpers for Windows DWM Multiplane Overlay (MPO) registry toggle
// (HKLM\SOFTWARE\Microsoft\Windows\Dwm\OverlayTestMode = DWORD 5 disables MPO).
inline bool is_dwm_mpo_disabled_from_reg_value(bool value_exists,
                                               uint32_t reg_type,
                                               uint32_t dword_value) {
  return value_exists && reg_type == REG_DWORD && dword_value == 5u;
}

inline std::wstring build_dwm_mpo_reg_exe_args(bool disable_mpo) {
  if (disable_mpo) {
    return L"add \"HKLM\\SOFTWARE\\Microsoft\\Windows\\Dwm\" "
           L"/v OverlayTestMode /t REG_DWORD /d 5 /f /reg:64";
  }
  return L"delete \"HKLM\\SOFTWARE\\Microsoft\\Windows\\Dwm\" "
         L"/v OverlayTestMode /f /reg:64";
}

// Query live Windows registry state for DWM MPO disablement (OverlayTestMode=5).
bool query_dwm_mpo_disabled();

// Apply or remove OverlayTestMode=5 in HKLM\SOFTWARE\Microsoft\Windows\Dwm.
// Attempts direct registry write first; if ERROR_ACCESS_DENIED (Medium-IL),
// elevates System32\reg.exe via UAC (`runas`) and waits for completion.
// Returns true iff live registry state matches @disable_mpo afterward.
bool apply_dwm_mpo_disabled(bool disable_mpo, HWND parent_hwnd = nullptr);

}  // namespace winome
