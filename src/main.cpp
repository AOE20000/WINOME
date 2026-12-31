// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// WINOME host process entry point.

#include <gtk/gtk.h>
#include <gdk/win32/gdkwin32.h>
#include <epoxy/gl.h>

#include <windows.h>
#include <dbghelp.h>
#include <shellapi.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "config.h"
#include "clock-format.h"
#include "hotkeys.h"
#include "appbar-worker.h"
#include "tray-host.h"
#include "app-index.h"
#include "crash-dialog.h"
#include "debug-runtime.h"
#include "dev-channel.h"
#include "dev-modules.h"
#include "end-session-dialog.h"
#include "explorer-worker-proxy.h"
#include "fonts.h"
#include "host-utils.h"
#include "i18n.h"
#include "looking-glass.h"
#include "media-worker-proxy.h"
#include "native-taskbar.h"
#include "osd-window.h"
#include "overview-trigger.h"
#include "overview.h"
#include "perf-metrics.h"
#include "overview-dash.h"
#include "plugin-host.h"
#include "plugin-ui-gtk.h"
#include "quick-settings.h"
#include "run-dialog.h"
#include "shell-ipc.h"
#include "shell-layer-manager.h"
#include "shell-panel.h"
#include "win-event-hook.h"
#include "fullscreen-watcher.h"
#include "hot-corner.h"
#include "monitor-manager.h"
#include "ui-scale.h"
#include "notifications.h"
#include "settings-window.h"
#include "systray.h"
#include "touchpad-gestures.h"
#include "background-apps.h"
#include "system-status.h"
#include "system-worker-proxy.h"
#include "workspace-manager.h"
#include "wifi-networks.h"
#include "window-theming.h"
#include "winome-version.h"
#include "virtual-desktop.h"
#include "winrt-bridge.h"

// The host runs as a GUI application (no console window). Route diagnostics
// to a rotating log file under %LOCALAPPDATA%\WINOME.
static void
setup_log_file (void)
{
  std::wstring dir = winome::app_data_dir ();
  if (dir.empty ())
    return;

  std::wstring log_path = dir + L"\\winome.log";
  WIN32_FILE_ATTRIBUTE_DATA fad {};
  if (GetFileAttributesExW (log_path.c_str (), GetFileExInfoStandard, &fad)) {
    ULONGLONG size = (static_cast<ULONGLONG> (fad.nFileSizeHigh) << 32) |
                     fad.nFileSizeLow;
    constexpr ULONGLONG kMaxLogBytes = 5ULL * 1024 * 1024;
    if (size > kMaxLogBytes) {
      std::wstring prev_path = dir + L"\\winome.prev.log";
      MoveFileExW (log_path.c_str (), prev_path.c_str (),
                   MOVEFILE_REPLACE_EXISTING);
    }
  }

  // Append keeps previous sessions' logs up to kMaxLogBytes.
  _wfreopen (log_path.c_str (), L"a", stdout);
  _wfreopen (log_path.c_str (), L"a", stderr);
  winome::debug_configure_log_rotation (log_path, 5ULL * 1024 * 1024);
}

// Primary monitor bounds captured when the panel is positioned; restored in
// on_shutdown so the shell recalculates the work area around the taskbar.
static RECT g_primary_monitor = {0, 0, 0, 0};
static wchar_t g_crash_state_path[MAX_PATH] = {};
static wchar_t g_log_file_path[MAX_PATH] = {};
static wchar_t g_app_data_path[MAX_PATH] = {};
static std::atomic_bool g_crash_recorded{false};

static void
init_crash_paths (void)
{
  std::wstring dir = winome::app_data_dir ();
  if (dir.empty ())
    return;
  wcsncpy (g_app_data_path, dir.c_str (), MAX_PATH - 1);
  _snwprintf (g_crash_state_path, MAX_PATH - 1, L"%ls\\crash-state.json",
              dir.c_str ());
  _snwprintf (g_log_file_path, MAX_PATH - 1, L"%ls\\winome.log",
              dir.c_str ());
}

static std::wstring
recovery_file_path (void)
{
  std::wstring dir = winome::app_data_dir ();
  if (dir.empty ())
    return {};
  return dir + L"\\recovery.dat";
}

static std::wstring
crash_state_file_path (void)
{
  std::wstring dir = winome::app_data_dir ();
  if (dir.empty ())
    return {};
  return dir + L"\\crash-state.json";
}

static std::wstring
exit_verify_file_path (void)
{
  std::wstring dir = winome::app_data_dir ();
  if (dir.empty ())
    return {};
  return dir + L"\\exit-verify.json";
}

static void
save_exit_verify_snapshot (const winome::ExitVerifySnapshot &snap)
{
  std::wstring path = exit_verify_file_path ();
  if (path.empty ())
    return;
  const std::string payload = winome::serialize_exit_verify_snapshot (snap);
  HANDLE file = CreateFileW (path.c_str (), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return;
  DWORD written = 0;
  WriteFile (file, payload.data (), static_cast<DWORD> (payload.size ()),
             &written, nullptr);
  CloseHandle (file);
}

static void
clear_exit_verify_file (void)
{
  std::wstring path = exit_verify_file_path ();
  if (!path.empty ())
    DeleteFileW (path.c_str ());
}

static bool
load_and_clear_exit_verify_snapshot (winome::ExitVerifySnapshot *out)
{
  if (out == nullptr)
    return false;
  std::wstring path = exit_verify_file_path ();
  if (path.empty ())
    return false;
  bool ok = false;
  HANDLE file = CreateFileW (path.c_str (), GENERIC_READ, FILE_SHARE_READ,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                             nullptr);
  if (file != INVALID_HANDLE_VALUE) {
    LARGE_INTEGER sz{};
    if (GetFileSizeEx (file, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 65536) {
      std::string raw (static_cast<size_t> (sz.QuadPart), '\0');
      DWORD rbytes = 0;
      if (ReadFile (file, raw.data (), static_cast<DWORD> (sz.QuadPart),
                    &rbytes, nullptr)) {
        raw.resize (rbytes);
        ok = winome::parse_exit_verify_snapshot (raw, out) && out->valid;
      }
    }
    CloseHandle (file);
  }
  DeleteFileW (path.c_str ());
  return ok;
}

static bool g_pending_parked_ws_rescue = false;

static void
save_recovery_workarea (const RECT &rc)
{
  std::wstring path = recovery_file_path ();
  if (path.empty () || rc.right <= rc.left || rc.bottom <= rc.top)
    return;

  winome::RecoverySnapshot snap;
  snap.valid = true;
  snap.taskbar_state = winome::NativeTaskbar::original_state ();
  snap.primary_work = rc;
  snap.extra_works = winome::monitor_manager_secondary_workarea_rects ();
  snap.parked_workspaces = winome::ws::has_parked_windows ();
  const std::string payload = winome::serialize_recovery_snapshot (snap);

  HANDLE file = CreateFileW (path.c_str (), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
    return;

  DWORD written = 0;
  WriteFile (file, payload.data (), static_cast<DWORD> (payload.size ()),
             &written, nullptr);
  CloseHandle (file);
}

static void
clear_recovery_file (void)
{
  std::wstring path = recovery_file_path ();
  if (!path.empty ())
    DeleteFileW (path.c_str ());
}

static void
clear_crash_state_file (void)
{
  std::wstring path = crash_state_file_path ();
  if (!path.empty ())
    DeleteFileW (path.c_str ());
}

static bool
has_recovery_file (void)
{
  std::wstring path = recovery_file_path ();
  if (path.empty ())
    return false;
  return GetFileAttributesW (path.c_str ()) != INVALID_FILE_ATTRIBUTES;
}

static bool
is_native_taskbar_docked_top (void)
{
  const DWORD self_pid = GetCurrentProcessId ();
  HWND primary = nullptr;
  HWND cur = nullptr;
  while ((cur = FindWindowExW (nullptr, cur, L"Shell_TrayWnd", nullptr)) != nullptr) {
    DWORD pid = 0;
    GetWindowThreadProcessId (cur, &pid);
    if (pid != 0 && pid != self_pid) {
      primary = cur;
      break;
    }
  }
  if (primary == nullptr || !IsWindow (primary) || !IsWindowVisible (primary))
    return false;
  APPBARDATA abd {};
  abd.cbSize = sizeof (APPBARDATA);
  abd.hWnd = primary;
  if (SHAppBarMessage (ABM_GETTASKBARPOS, &abd) == 0)
    return false;
  return abd.uEdge == ABE_TOP;
}

static void
verify_and_clear_lingering_top_workarea (const RECT &monitor_rect)
{
  RECT ref_mon = monitor_rect;
  if (ref_mon.right <= ref_mon.left || ref_mon.bottom <= ref_mon.top) {
    HMONITOR mon = MonitorFromPoint (POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi {};
    mi.cbSize = sizeof (mi);
    if (mon != nullptr && GetMonitorInfoW (mon, &mi))
      ref_mon = mi.rcMonitor;
  }
  if (ref_mon.right <= ref_mon.left || ref_mon.bottom <= ref_mon.top)
    return;

  // Give Explorer a short window after ABM_SETSTATE + ShowWindowAsync to
  // finish recalculating the taskbar workarea, then verify no stale top
  // panel strip (work.top > monitor.top) was carried over on primary or
  // secondary displays.
  const bool top_docked = is_native_taskbar_docked_top ();
  for (int pass = 0; pass < 2; ++pass) {
    Sleep (pass == 0 ? 60 : 80);
    bool any_fixed = false;
    RECT cur {};
    if (SystemParametersInfoW (SPI_GETWORKAREA, 0, &cur, 0)) {
      RECT fixed {};
      if (winome::compute_repaired_workarea_after_exit (
              ref_mon, cur, top_docked, &fixed)) {
        SystemParametersInfoW (SPI_SETWORKAREA, 0, &fixed, SPIF_SENDCHANGE);
        any_fixed = true;
      }
    }
    struct SecVerifyCtx {
      bool top_docked = false;
      bool any_fixed = false;
    } sctx{top_docked, false};
    EnumDisplayMonitors (
        nullptr, nullptr,
        +[] (HMONITOR hmon, HDC, LPRECT, LPARAM lp) -> BOOL {
          auto *ctx = reinterpret_cast<SecVerifyCtx *> (lp);
          MONITORINFO mi{};
          mi.cbSize = sizeof (mi);
          if (ctx == nullptr || !GetMonitorInfoW (hmon, &mi) ||
              (mi.dwFlags & MONITORINFOF_PRIMARY) != 0) {
            return TRUE;
          }
          RECT fixed {};
          if (winome::compute_repaired_workarea_after_exit (
                  mi.rcMonitor, mi.rcWork, ctx->top_docked, &fixed)) {
            SystemParametersInfoW (SPI_SETWORKAREA, 0, &fixed, SPIF_SENDCHANGE);
            ctx->any_fixed = true;
          }
          return TRUE;
        },
        reinterpret_cast<LPARAM> (&sctx));
    if (!any_fixed && !sctx.any_fixed)
      break;
  }
}

static bool
apply_recovery_keep_or_clear (bool force_taskbar_restore, bool clear_files,
                              bool *out_had_parked_ws = nullptr,
                              bool override_saved_state_always_on_top = false)
{
  std::wstring path = recovery_file_path ();
  bool recovered = false;
  int32_t desired_state = ABS_ALWAYSONTOP;
  if (out_had_parked_ws != nullptr)
    *out_had_parked_ws = false;

  if (!path.empty ()) {
    HANDLE file = CreateFileW (path.c_str (), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                               nullptr);
    if (file != INVALID_HANDLE_VALUE) {
      LARGE_INTEGER sz{};
      if (GetFileSizeEx (file, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 65536) {
        std::string raw (static_cast<size_t> (sz.QuadPart), '\0');
        DWORD read_bytes = 0;
        if (ReadFile (file, raw.data (), static_cast<DWORD> (sz.QuadPart),
                      &read_bytes, nullptr)) {
          raw.resize (read_bytes);
          winome::RecoverySnapshot snap;
          if (winome::parse_recovery_snapshot (raw, &snap) && snap.valid) {
            RECT rc = snap.primary_work;
            SystemParametersInfoW (SPI_SETWORKAREA, 0, &rc, SPIF_SENDCHANGE);
            for (RECT extra : snap.extra_works) {
              if (extra.right > extra.left && extra.bottom > extra.top)
                SystemParametersInfoW (SPI_SETWORKAREA, 0, &extra, SPIF_SENDCHANGE);
            }
            recovered = true;
            if (!override_saved_state_always_on_top)
              desired_state = snap.taskbar_state;
            if (out_had_parked_ws != nullptr)
              *out_had_parked_ws = snap.parked_workspaces;
          }
        }
      }
      CloseHandle (file);
    }
  }

  if (!recovered) {
    if (g_primary_monitor.right > g_primary_monitor.left) {
      RECT rc = g_primary_monitor;
      SystemParametersInfoW (SPI_SETWORKAREA, 0, &rc, SPIF_SENDCHANGE);
    } else {
      // In --watchdog / --restore mode g_primary_monitor is not populated, and
      // recovery.dat may already have been consumed on the first restore pass.
      // Reset every connected monitor's workarea to its full monitor bounds so
      // clicking "Restore Taskbar & Work Area" always clears stale top strips.
      EnumDisplayMonitors (
          nullptr, nullptr,
          +[] (HMONITOR hmon, HDC, LPRECT, LPARAM) -> BOOL {
            MONITORINFO mi{};
            mi.cbSize = sizeof (mi);
            if (GetMonitorInfoW (hmon, &mi) != FALSE) {
              RECT rc = mi.rcMonitor;
              SystemParametersInfoW (SPI_SETWORKAREA, 0, &rc, SPIF_SENDCHANGE);
            }
            return TRUE;
          },
          0);
    }
  }

  bool taskbar_visible = true;
  if (recovered || force_taskbar_restore) {
    taskbar_visible = winome::NativeTaskbar::force_restore_all (
        override_saved_state_always_on_top ? ABS_ALWAYSONTOP : desired_state);
    // Notify all tray apps so they migrate their icons back to Explorer's
    // restored taskbar after a crash or recovery.
    winome::tray_host_broadcast_taskbar_created ();
  }
  verify_and_clear_lingering_top_workarea (g_primary_monitor);
  winome::restore_suppressed_shell_windows ();

  if (clear_files)
    clear_recovery_file ();
  return taskbar_visible;
}

static void
apply_and_clear_recovery (bool force_taskbar_restore,
                          bool *out_had_parked_ws = nullptr,
                          bool override_saved_state_always_on_top = false)
{
  apply_recovery_keep_or_clear (force_taskbar_restore, true, out_had_parked_ws,
                                override_saved_state_always_on_top);
}

static void
restore_environment_emergency (void)
{
  winome::appbar_worker_stop ();
  winome::tray_host_shutdown (false);
  if (g_primary_monitor.right > g_primary_monitor.left)
    SystemParametersInfoW (SPI_SETWORKAREA, 0, &g_primary_monitor, SPIF_SENDCHANGE);
  for (RECT extra : winome::monitor_manager_secondary_workarea_rects ()) {
    if (extra.right > extra.left && extra.bottom > extra.top)
      SystemParametersInfoW (SPI_SETWORKAREA, 0, &extra, SPIF_SENDCHANGE);
  }
  winome::NativeTaskbar::restore ();
  winome::tray_host_broadcast_taskbar_created ();
  winome::restore_suppressed_shell_windows ();
  clear_recovery_file ();
  clear_crash_state_file ();
}

using MiniDumpWriteDumpFn = BOOL (WINAPI *)(
    HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
    PMINIDUMP_EXCEPTION_INFORMATION,
    PMINIDUMP_USER_STREAM_INFORMATION,
    PMINIDUMP_CALLBACK_INFORMATION);

static void
write_crash_minidump (EXCEPTION_POINTERS *info,
                      char *out_utf8,
                      size_t out_utf8_cap)
{
  if (out_utf8 != nullptr && out_utf8_cap > 0)
    out_utf8[0] = '\0';

  HMODULE dbghelp = LoadLibraryW (L"dbghelp.dll");
  if (dbghelp == nullptr)
    return;

  auto write_dump = reinterpret_cast<MiniDumpWriteDumpFn> (
      reinterpret_cast<void *> (GetProcAddress (dbghelp, "MiniDumpWriteDump")));
  if (write_dump == nullptr) {
    FreeLibrary (dbghelp);
    return;
  }

  wchar_t crash_dir[MAX_PATH] = {};
  if (g_app_data_path[0] == L'\0') {
    FreeLibrary (dbghelp);
    return;
  }
  CreateDirectoryW (g_app_data_path, nullptr);
  _snwprintf (crash_dir, MAX_PATH - 1, L"%ls\\crashes", g_app_data_path);
  CreateDirectoryW (crash_dir, nullptr);

  SYSTEMTIME st {};
  GetLocalTime (&st);
  wchar_t path[MAX_PATH] = {};
  _snwprintf (path, MAX_PATH - 1,
              L"%ls\\winome-%04u%02u%02u-%02u%02u%02u-%lu.dmp",
              crash_dir,
              st.wYear, st.wMonth, st.wDay,
              st.wHour, st.wMinute, st.wSecond,
              static_cast<unsigned long> (GetCurrentProcessId ()));

  HANDLE file = CreateFileW (path, GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file != INVALID_HANDLE_VALUE) {
    MINIDUMP_EXCEPTION_INFORMATION mei {};
    mei.ThreadId = GetCurrentThreadId ();
    mei.ExceptionPointers = info;
    mei.ClientPointers = FALSE;
    const BOOL wrote =
        write_dump (GetCurrentProcess (), GetCurrentProcessId (), file,
                    MiniDumpNormal, info ? &mei : nullptr, nullptr, nullptr);
    LARGE_INTEGER dump_size {};
    const bool non_empty =
        wrote != FALSE && GetFileSizeEx (file, &dump_size) != FALSE &&
        dump_size.QuadPart > 0;
    CloseHandle (file);
    if (non_empty) {
      if (out_utf8 != nullptr && out_utf8_cap > 1) {
        int n = WideCharToMultiByte (CP_UTF8, 0, path, -1, out_utf8,
                                     static_cast<int> (out_utf8_cap),
                                     nullptr, nullptr);
        if (n <= 0)
          out_utf8[0] = '\0';
      }
    } else {
      DeleteFileW (path);
    }
  }
  FreeLibrary (dbghelp);
}

static void
handle_fatal_crash_and_keep_recovery (const char *reason,
                                      uint32_t code,
                                      EXCEPTION_POINTERS *info)
{
  if (g_crash_recorded.exchange (true, std::memory_order_acq_rel))
    return;

  char dump_utf8[MAX_PATH * 3] = {};
  write_crash_minidump (info, dump_utf8, sizeof (dump_utf8));
  std::fprintf (stderr,
                "[fatal] reason=%s code=0x%08X pid=%lu dump=%s\n",
                reason != nullptr ? reason : "(unknown)",
                static_cast<unsigned int> (code),
                static_cast<unsigned long> (GetCurrentProcessId ()),
                dump_utf8[0] != '\0' ? dump_utf8 : "(none)");
  std::fflush (stderr);
  winome::write_crash_state_emergency_file (
      g_crash_state_path, reason, code, GetCurrentProcessId (), dump_utf8,
      winome::is_safe_mode ());

  // Lock/join-free best-effort restoration; preserve recovery.dat so the
  // detached watchdog confirms full restoration and presents the recovery UI.
  if (g_primary_monitor.right > g_primary_monitor.left)
    SystemParametersInfoW (SPI_SETWORKAREA, 0, &g_primary_monitor, 0);
  winome::NativeTaskbar::restore_emergency_no_join ();
}

static LONG WINAPI
unhandled_exception_filter (EXCEPTION_POINTERS *info)
{
  const DWORD code = (info != nullptr && info->ExceptionRecord != nullptr)
                         ? info->ExceptionRecord->ExceptionCode
                         : 0xFFFFFFFFu;
  char msg[128];
  std::snprintf (msg, sizeof (msg),
                 "Win32 Unhandled Structured Exception (0x%08lX)",
                 static_cast<unsigned long> (code));
  handle_fatal_crash_and_keep_recovery (msg, static_cast<uint32_t> (code), info);

  if (IsDebuggerPresent ())
    return EXCEPTION_CONTINUE_SEARCH;
  // Terminate cleanly right away so --watchdog restores taskbar immediately
  // without stalling behind Windows Error Reporting dialogs.
  return EXCEPTION_EXECUTE_HANDLER;
}

static void
on_crt_signal (int sig)
{
  char msg[96];
  std::snprintf (msg, sizeof (msg), "CRT Fatal Signal (%d)", sig);
  handle_fatal_crash_and_keep_recovery (
      msg, static_cast<uint32_t> (128 + sig), nullptr);
  std::signal (sig, SIG_DFL);
  std::_Exit (128 + sig);
}

static void
on_cpp_terminate (void)
{
  handle_fatal_crash_and_keep_recovery (
      "Unhandled C++ Exception (std::terminate)", 3, nullptr);
  std::_Exit (3);
}

static void
on_glib_log (const gchar *log_domain,
             GLogLevelFlags log_level,
             const gchar *message,
             gpointer user_data)
{
  // Upstream GTK4 Win32 GtkIMContextIME passes our isolated PangoFcFont to
  // pango_win32_font_logfont(), emitting one benign Pango-CRITICAL on first
  // IME attach. Avoiding CAIRO_FONT_TYPE_WIN32 saves ~4.5s startup and ~500MB
  // font scan RSS, so silence only that specific upstream assertion here.
  if (log_domain != nullptr && std::strcmp (log_domain, "Pango") == 0 &&
      (log_level & G_LOG_LEVEL_CRITICAL) != 0 && message != nullptr &&
      std::strstr (message, "pango_win32_font_logfont") != nullptr) {
    return;
  }
  if ((log_level & G_LOG_LEVEL_ERROR) != 0) {
    char msg[256];
    std::snprintf (msg, sizeof (msg), "GLib Fatal Error [%s]: %s",
                   log_domain != nullptr ? log_domain : "GLib",
                   message != nullptr ? message : "(null)");
    handle_fatal_crash_and_keep_recovery (msg, 3, nullptr);
  }
  g_log_default_handler (log_domain, log_level, message, user_data);
}

static BOOL WINAPI
console_ctrl_handler (DWORD ctrl_type)
{
  switch (ctrl_type) {
  case CTRL_C_EVENT:
  case CTRL_BREAK_EVENT:
  case CTRL_CLOSE_EVENT:
  case CTRL_LOGOFF_EVENT:
  case CTRL_SHUTDOWN_EVENT:
    restore_environment_emergency ();
    break;
  default:
    break;
  }
  return FALSE;
}

static void
spawn_self_with_args (const wchar_t *extra_args)
{
  wchar_t exe_path[MAX_PATH] {};
  DWORD len = GetModuleFileNameW (nullptr, exe_path, MAX_PATH);
  if (len == 0 || len >= MAX_PATH)
    return;

  std::wstring cmd = L"\"";
  cmd += exe_path;
  cmd += L"\"";
  if (extra_args != nullptr && extra_args[0] != L'\0') {
    cmd += L" ";
    cmd += extra_args;
  }

  STARTUPINFOW si {};
  si.cb = sizeof (si);
  PROCESS_INFORMATION pi {};
  if (CreateProcessW (exe_path, cmd.data (), nullptr, nullptr, FALSE,
                      DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
    CloseHandle (pi.hThread);
    CloseHandle (pi.hProcess);
  }
}

static std::atomic<DWORD> g_watchdog_pid{0};

static void
spawn_watchdog (void)
{
  wchar_t exe_path[MAX_PATH] {};
  DWORD len = GetModuleFileNameW (nullptr, exe_path, MAX_PATH);
  if (len == 0 || len >= MAX_PATH)
    return;

  DWORD pid = GetCurrentProcessId ();
  std::wstring cmd = L"\"";
  cmd += exe_path;
  cmd += L"\" --watchdog ";
  cmd += std::to_wstring (pid);

  STARTUPINFOW si {};
  si.cb = sizeof (si);
  PROCESS_INFORMATION pi {};
  // Break away from any parent Job Object (e.g. terminal/IDE/launcher jobs
  // with KILL_ON_JOB_CLOSE) so external termination of winome.exe does not
  // kill the watchdog simultaneously before it can restore SPI_SETWORKAREA.
  const DWORD base_flags =
      CREATE_NO_WINDOW | DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
  BOOL spawned = CreateProcessW (
      exe_path, cmd.data (), nullptr, nullptr, FALSE,
      base_flags | CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &si, &pi);
  if (!spawned) {
    spawned = CreateProcessW (
        exe_path, cmd.data (), nullptr, nullptr, FALSE,
        base_flags, nullptr, nullptr, &si, &pi);
  }
  if (spawned) {
    g_watchdog_pid.store (pi.dwProcessId, std::memory_order_relaxed);
    CloseHandle (pi.hThread);
    CloseHandle (pi.hProcess);
  }
}

// Pin all of this process's top-level windows to every virtual desktop
// ("show on all desktops", like the taskbar). Without this the shell chrome
// belongs to one desktop: it slides away with it on Win+Ctrl+Left/Right and
// only reappears when the periodic z-order re-assert pulls it onto the new
// desktop. Runs late (COM services are lazy; on a deadlocking explorer RPC
// the first call blocks up to the module's 8s timeout before self-disabling
// — keep that off the startup path) and sweeps every visible window created
// so far; windows realized later pin themselves in their realize handlers.
static bool
is_own_pin_target_hwnd (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  wchar_t cls[64] {};
  if (GetClassNameW (hwnd, cls, 64) <= 0)
    return false;
  return winome::is_winome_shell_window_class (cls);
}

static BOOL CALLBACK
pin_enum_proc (HWND hwnd, LPARAM lParam)
{
  (void)lParam;
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  if (pid == GetCurrentProcessId () && IsWindowVisible (hwnd) &&
      is_own_pin_target_hwnd (hwnd)) {
    winome::vd::pin_window_async (hwnd);
  }
  return TRUE;
}

static gboolean
pin_shell_windows (gpointer user_data)
{
  (void)user_data;
  EnumWindows (pin_enum_proc, 0);
  return G_SOURCE_REMOVE;
}

// Late windows (popovers, overview chrome, the OSD) pin themselves when
// shown: EVENT_OBJECT_SHOW for this process's top-level windows. Runs on the
// GTK main thread (WINEVENT_OUTOFCONTEXT + our message loop).
static HWINEVENTHOOK g_pin_show_hook = nullptr;

static gboolean
pin_window_idle (gpointer data)
{
  winome::vd::pin_window_async ((HWND) (guintptr) data);
  return G_SOURCE_REMOVE;
}

static void CALLBACK
pin_show_event_proc (HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG idObject,
                     LONG idChild, DWORD thread, DWORD time)
{
  (void)hook;
  (void)event;
  (void)idChild;
  (void)thread;
  (void)time;
  if (idObject != OBJID_WINDOW || hwnd == nullptr)
    return;
  if (GetAncestor (hwnd, GA_ROOT) != hwnd)
    return;  // only top-level windows
  if (!is_own_pin_target_hwnd (hwnd))
    return;
  g_idle_add_full (G_PRIORITY_LOW, pin_window_idle,
                   (gpointer) (guintptr) hwnd, nullptr);
}

// Log which GSK renderer GTK selects for a realized surface. GSK_DEBUG logs
// do not reach winome.log, so query the renderer type directly instead:
// gsk_renderer_new_for_surface walks the same selection path GTK uses for
// the real renderer (display + GSK_RENDERER env), so the type name reflects
// what is actually painting the windows. "GskGLRenderer" means GPU (OpenGL
// on the hardware ICD); "GskCairoRenderer" means software. This MSYS2 GTK
// build ships only these two (d3d11 is not compiled in).
static gboolean
idle_log_gsk_probe (gpointer data)
{
  GtkWidget *widget = GTK_WIDGET (data);
  if (widget == nullptr || !gtk_widget_get_realized (widget))
    return G_SOURCE_REMOVE;
  // Query GTK's already-realized renderer directly instead of creating a
  // throwaway second GskGLRenderer + GdkGLContext on the live panel surface
  // (which stalls the GPU ICD for 50-300ms right after startup).
  GskRenderer *renderer = gtk_native_get_renderer (GTK_NATIVE (widget));
  if (renderer == nullptr)
    return G_SOURCE_REMOVE;

  const char *type = G_OBJECT_TYPE_NAME (renderer);
  const char *want = g_getenv ("GSK_RENDERER");
  const char *gsk_dbg = g_getenv ("GSK_DEBUG");
  const char *dcomp = g_getenv ("GDK_WIN32_FORCE_DCOMP");
  const char *gdk_dbg = g_getenv ("GDK_DEBUG");
  g_print ("[gpu] GDK_WIN32_FORCE_DCOMP=%s GDK_DEBUG=%s GSK_RENDERER=%s GSK_DEBUG=%s renderer=%s\n",
           dcomp != nullptr ? dcomp : "(unset)",
           gdk_dbg != nullptr ? gdk_dbg : "(unset)",
           want != nullptr ? want : "(unset)",
           gsk_dbg != nullptr ? gsk_dbg : "(unset)",
           type);
  winome::sanitize_gdk_gl_backing_windows ();
  return G_SOURCE_REMOVE;
}

static void
log_gsk_renderer (GtkWidget *widget)
{
  if (widget != nullptr)
    g_idle_add_full (G_PRIORITY_LOW, idle_log_gsk_probe,
                     g_object_ref (widget), g_object_unref);
}

static GtkApplication *g_gtk_app = nullptr;
static guint g_theme_wallpaper_check_timer = 0;
static guint g_theme_wallpaper_late_check_timer = 0;
static guint g_theme_sync_defer_timer = 0;

static gboolean
apply_deferred_theme_sync_cb (gpointer G_GNUC_UNUSED data)
{
  g_theme_sync_defer_timer = 0;
  // Defer display-wide GTK CSS reload only while Overview is actively
  // animating, swiping, dragging, or receiving touch input so transitions
  // never drop frames. Once Overview settles idle (even when kept open as the
  // GNOME home screen), apply the accent/theme update immediately.
  if (winome::overview_is_busy_for_theme_sync ()) {
    g_theme_sync_defer_timer = g_timeout_add_full (
        G_PRIORITY_LOW, 120, apply_deferred_theme_sync_cb, nullptr, nullptr);
    return G_SOURCE_REMOVE;
  }
  if (winome_shell_sync_dynamic_theme ()) {
    winome_quick_settings_refresh_all ();
    winome::overview_on_theme_changed ();
  }
  winome::window_theming_sync_all (false);
  return G_SOURCE_REMOVE;
}

static void
schedule_theme_sync_when_idle (void)
{
  // Always coalesce theme/accent sync onto a low-priority debounce timer so
  // wallpaper switches (which emit multiple ImmersiveColorSet + DWM registry
  // events in rapid succession) never run redundant synchronous GTK CSS reloads
  // on the main UI thread.
  if (g_theme_sync_defer_timer != 0)
    g_source_remove (g_theme_sync_defer_timer);
  const guint delay_ms = winome::overview_is_busy_for_theme_sync ()
                             ? 120u
                             : (winome::overview_any_open () ? 350u : 180u);
  g_theme_sync_defer_timer = g_timeout_add_full (
      G_PRIORITY_LOW, delay_ms, apply_deferred_theme_sync_cb, nullptr, nullptr);
}

static void
position_panel (GtkWidget *panel)
{
  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (panel));
  if (surface == NULL)
    return;

  HWND hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surface));
  if (hwnd == NULL)
    return;

  // Position the panel at the very top of the primary monitor. It is placed
  // at the monitor origin, NOT inside the work area: below, the work area is
  // shrunk by the panel height so maximized/fullscreen apps treat the strip
  // under the panel as the top of the screen, exactly like the taskbar
  // reserves the bottom.
  HMONITOR monitor = MonitorFromWindow (hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi {};
  mi.cbSize = sizeof (mi);
  if (!GetMonitorInfoW (monitor, &mi))
    return;

  int width = mi.rcMonitor.right - mi.rcMonitor.left;
  int height = winome::clamp_panel_height_for_monitor (
      mi.rcMonitor,
      winome::monitor_manager_panel_physical_height (
          monitor, winome_shell_panel_height ()),
      32);

  const RECT panel_rc{mi.rcMonitor.left, mi.rcMonitor.top,
                      mi.rcMonitor.left + width, mi.rcMonitor.top + height};
  winome::ShellLayerManager::instance ().place_and_commit (
      hwnd, winome::ShellLayerBand::L4b_PanelHost, monitor, &panel_rc,
      /*show_window=*/true, /*activate=*/false);
  winome::tray_host_set_panel_hwnd (hwnd);

  // The panel is shell chrome: keep it out of Alt-Tab and the taskbar, and
  // never steal focus from pre-existing fullscreen apps during startup.
  LONG_PTR ex_style = GetWindowLongPtrW (hwnd, GWL_EXSTYLE);
  ex_style &= ~WS_EX_APPWINDOW;
  ex_style |= WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
  SetWindowLongPtrW (hwnd, GWL_EXSTYLE, ex_style);

  // Record primary monitor bounds for crash recovery before overview and
  // fullscreen-watcher initialize. Actual SPI_SETWORKAREA reservation is
  // performed by start_fullscreen_watcher() AFTER checking whether a
  // pre-existing fullscreen window already owns the primary monitor, and
  // immediately refits any pre-existing normal maximized windows.
  if (g_primary_monitor.right <= g_primary_monitor.left) {
    g_primary_monitor = mi.rcMonitor;
    save_recovery_workarea (g_primary_monitor);
  }

  // Create the in-host Activities overview, z-ordered below the panel.
  const gint64 ov_t0 = g_get_monotonic_time ();
  winome::overview_init (hwnd);
  winome::perf_record_phase_ms (
      "overview_init", (g_get_monotonic_time () - ov_t0) / 1000.0);

  // Auto-hide the panel while a fullscreen window or the lock screen is
  // active; it stays visible everywhere else, including over the overview.
  winome::start_fullscreen_watcher (hwnd);

  // GNOME-style top-left hot corner opens the overview.
  winome::start_hot_corner (hwnd);

  // Multi-monitor & OS display/wallpaper/session-lock event manager.
  winome::MonitorRuntimeCallbacks mm_cbs{};
  mm_cbs.panel_height = winome_shell_panel_height;
  mm_cbs.create_secondary_panel = [] () -> GtkWidget * {
    GtkWidget *sec = winome_shell_panel_new_secondary ();
    if (sec != nullptr && g_gtk_app != nullptr)
      gtk_window_set_application (GTK_WINDOW (sec), g_gtk_app);
    return sec;
  };
  mm_cbs.register_panel = winome::register_panel_window;
  mm_cbs.unregister_panel = winome::unregister_panel_window;
  mm_cbs.is_panel_hidden_for_monitor = winome::panel_hidden_or_hiding_for_monitor;
  mm_cbs.has_background_fullscreen_for_monitor =
      winome::monitor_has_background_fullscreen;
  mm_cbs.refit_windows_for_monitor = [] (HMONITOR mon, const RECT *prev) {
    winome::refit_windows_for_monitor (mon, false, prev);
  };
  mm_cbs.pin_window = [] (HWND w) { winome::vd::pin_window_async (w); };
  mm_cbs.on_session_lock_changed = [] (bool locked) {
    winome::set_session_locked (locked);
    winome::win_event_hook_set_session_locked (locked);
    winome::plugin_host_emit_session_lock_changed (locked);
    if (!locked) {
      winome::NativeTaskbar::request_rehide_async (nullptr, true, true);
      winome::overview_validate_wallpaper_async ();
    }
  };
  mm_cbs.on_display_changed = [] (const RECT &primary_rect) {
    g_primary_monitor = primary_rect;
    save_recovery_workarea (g_primary_monitor);
    winome_shell_panel_sync_scale_all ();
    winome::reset_workarea_assert_guard ();
    winome::NativeTaskbar::request_rehide_async (nullptr, true, false);
    winome::invalidate_brightness_cache ();
    winome::hot_corner_refresh_bounds ();
    winome::evaluate_fullscreen_state ();
    winome::ws::on_monitors_changed ();
    winome::overview_reposition ();
    winome::plugin_host_emit_monitors_changed (
        std::max (1, GetSystemMetrics (SM_CMONITORS)),
        static_cast<int> (primary_rect.right - primary_rect.left),
        static_cast<int> (primary_rect.bottom - primary_rect.top),
        winome_shell_panel_height ());
  };
  mm_cbs.on_workarea_changed = winome::reassert_panel_workarea_now;
  mm_cbs.on_power_resume_or_unlock = winome::note_workarea_resume_or_unlock;
  mm_cbs.workarea_coalesce_delay_ms = winome::workarea_coalesce_delay_ms;
  mm_cbs.on_wallpaper_changed = [] () {
    winome::overview_validate_wallpaper_async ();
    if (!winome::overview_is_animating ()) {
      winome::ws::on_wallpaper_mode_changed ();
      winome::NativeTaskbar::request_rehide_async (nullptr, true, true);
    }
    // Trailing low-cost cache validations (1200ms + 6000ms) catch asynchronous
    // Explorer PaintDesktop / CachedImage settle (slideshows can take ~2-5.5s)
    // with zero extra decoding once the live desktop hash matches.
    if (g_theme_wallpaper_check_timer != 0)
      g_source_remove (g_theme_wallpaper_check_timer);
    g_theme_wallpaper_check_timer = g_timeout_add_full (
        G_PRIORITY_LOW, 1200,
        [] (gpointer G_GNUC_UNUSED) -> gboolean {
          g_theme_wallpaper_check_timer = 0;
          if (!winome::overview_is_animating ())
            winome::NativeTaskbar::request_rehide_async (nullptr, false, false);
          winome::overview_validate_wallpaper_async ();
          return G_SOURCE_REMOVE;
        },
        nullptr, nullptr);
    if (g_theme_wallpaper_late_check_timer != 0)
      g_source_remove (g_theme_wallpaper_late_check_timer);
    g_theme_wallpaper_late_check_timer = g_timeout_add_full (
        G_PRIORITY_LOW, 6000,
        [] (gpointer G_GNUC_UNUSED) -> gboolean {
          g_theme_wallpaper_late_check_timer = 0;
          if (!winome::overview_is_animating ())
            winome::NativeTaskbar::request_rehide_async (nullptr, false, false);
          winome::overview_validate_wallpaper_async ();
          return G_SOURCE_REMOVE;
        },
        nullptr, nullptr);
  };
  mm_cbs.on_theme_changed = [] () {
    if (!winome::overview_is_animating ())
      winome::NativeTaskbar::request_rehide_async (nullptr, true, true);
    schedule_theme_sync_when_idle ();
    if (g_theme_wallpaper_check_timer != 0)
      g_source_remove (g_theme_wallpaper_check_timer);
    g_theme_wallpaper_check_timer = g_timeout_add_full (
        G_PRIORITY_LOW, 450,
        [] (gpointer G_GNUC_UNUSED) -> gboolean {
          g_theme_wallpaper_check_timer = 0;
          winome::overview_validate_wallpaper_async ();
          return G_SOURCE_REMOVE;
        },
        nullptr, nullptr);
  };
  mm_cbs.on_shell_primary_changed = [] (HMONITOR G_GNUC_UNUSED new_primary) {
    winome::ws::on_monitors_changed ();
    winome::overview_refresh_all_open ();
  };
  mm_cbs.on_os_primary_display_changed = [] () {
    g_print ("[shell] OS primary display changed; re-suppressing taskbar & reasserting workarea\n");
    // Explorer did NOT restart — only the primary display migrated. Use
    // request_rehide_async (not on_explorer_restarted) so we clip/re-hide
    // without re-firing ABM_SETSTATE(ABS_AUTOHIDE) during display migration.
    winome::NativeTaskbar::request_rehide_async (nullptr, true, true);
    HMONITOR os_pri = winome::monitor_manager_os_primary_monitor ();
    MONITORINFO os_mi {};
    os_mi.cbSize = sizeof (os_mi);
    if (os_pri != nullptr && GetMonitorInfoW (os_pri, &os_mi)) {
      g_primary_monitor = os_mi.rcMonitor;
      save_recovery_workarea (g_primary_monitor);
    }
    winome::ui_scale_refresh_tablet_mode ();
    winome::ui_scale_sync_all_live_bins ();
    winome_shell_panel_sync_scale_all ();
    winome::reset_workarea_assert_guard ();
    winome::reassert_panel_workarea_now ();
    winome::hot_corner_refresh_bounds ();
    winome::evaluate_fullscreen_state ();
    winome::ws::on_monitors_changed ();
    winome::plugin_host_emit_monitors_changed (
        std::max (1, GetSystemMetrics (SM_CMONITORS)),
        static_cast<int> (g_primary_monitor.right - g_primary_monitor.left),
        static_cast<int> (g_primary_monitor.bottom - g_primary_monitor.top),
        winome_shell_panel_height ());
    winome::overview_reposition ();
    g_timeout_add (250, pin_shell_windows, nullptr);
  };
  mm_cbs.on_os_primary_settle = [] () {
    // Lightweight follow-up settle pass (350ms/950ms after OS primary switch):
    // re-suppresses recreated Shell_TrayWnd and reasserts workarea/pinning
    // without triggering redundant Overview rebuilds or VD batch RPC storms.
    winome::NativeTaskbar::on_explorer_restarted ();
    HMONITOR os_pri = winome::monitor_manager_os_primary_monitor ();
    MONITORINFO os_mi {};
    os_mi.cbSize = sizeof (os_mi);
    if (os_pri != nullptr && GetMonitorInfoW (os_pri, &os_mi)) {
      g_primary_monitor = os_mi.rcMonitor;
      save_recovery_workarea (g_primary_monitor);
    }
    winome::ui_scale_refresh_tablet_mode ();
    winome::ui_scale_sync_all_live_bins ();
    winome_shell_panel_sync_scale_all ();
    winome::reassert_panel_workarea_now ();
    winome::hot_corner_refresh_bounds ();
    winome::evaluate_fullscreen_state ();
    g_timeout_add (250, pin_shell_windows, nullptr);
  };
  mm_cbs.on_topology_pre_hide_disconnected =
      winome::overview_hide_disconnected_views_now;
  winome::monitor_manager_init (hwnd, mm_cbs);
  if (g_primary_monitor.right > g_primary_monitor.left)
    save_recovery_workarea (g_primary_monitor);
}

constexpr const wchar_t *kControlWindowClass = L"WINOME_ControlWindow";
constexpr UINT WINOME_CMD_SHOW_OVERVIEW = WM_APP + 101;
constexpr UINT WINOME_CMD_RELOAD_CONFIG = WM_APP + 102;
constexpr UINT WINOME_CMD_QUIT = WM_APP + 103;
constexpr UINT WINOME_CMD_OPEN_SETTINGS = WM_APP + 104;

static HWND g_control_hwnd = nullptr;
static UINT g_msg_taskbar_created = 0;
static UINT g_msg_shellhook = 0;
static guint g_resume_warmup_timer = 0;

static gboolean
idle_post_resume_warmup (gpointer G_GNUC_UNUSED data)
{
  g_resume_warmup_timer = 0;
  // Async post-resume / post-unlock warmup (#14/#32): bring paged-out workers
  // and caches warm in the background so the user's first click stays instant.
  (void)winome::cache_medium_il_token_from_explorer ();
  winome::overview_validate_wallpaper_async ();
  winome::background_apps_refresh_async (true);
  return G_SOURCE_REMOVE;
}

static void
schedule_post_resume_warmup (void)
{
  if (g_resume_warmup_timer != 0)
    g_source_remove (g_resume_warmup_timer);
  g_resume_warmup_timer =
      g_timeout_add_full (G_PRIORITY_LOW, 1500, idle_post_resume_warmup,
                          nullptr, nullptr);
}
static guint g_deferred_plugins_idle = 0;
static guint g_startup_overview_idle = 0;
static gint64 g_startup_overview_gate_start_us = 0;
static bool g_open_overview_on_start = false;
static bool g_open_settings_on_start = false;

static gboolean
idle_open_overview (gpointer G_GNUC_UNUSED data)
{
  winome::open_overview ("cli");
  return G_SOURCE_REMOVE;
}

static gboolean
idle_open_overview_startup (gpointer G_GNUC_UNUSED data)
{
  g_startup_overview_idle = 0;
  const bool first_poll = (g_startup_overview_gate_start_us == 0);
  if (first_poll) {
    g_startup_overview_gate_start_us = g_get_monotonic_time ();
    // Pre-create & realize all monitor Overview views and start wallpaper /
    // Dash icon decode BEFORE opening so startup never opens half-empty.
    winome::overview_prewarm_startup_views_now ();
  }
  const int64_t elapsed_ms =
      (g_get_monotonic_time () - g_startup_overview_gate_start_us) / 1000;
  const bool vd_ready = winome::vd::cached_snapshot ().valid;
  const bool app_ready = winome::app_index_revision () > 0;
  const bool wp_ready = winome::overview_startup_wallpaper_ready ();
  if (winome::should_wait_for_startup_overview_ready (
          vd_ready, app_ready, elapsed_ms, 1200, wp_ready)) {
    g_startup_overview_idle =
        g_timeout_add (25, idle_open_overview_startup, nullptr);
    return G_SOURCE_REMOVE;
  }
  g_print ("[boot] startup overview ready wait=%lldms vd=%d app_rev=%llu wp=%d\n",
           static_cast<long long> (elapsed_ms),
           vd_ready ? 1 : 0,
           static_cast<unsigned long long> (winome::app_index_revision ()),
           wp_ready ? 1 : 0);
  winome::overview_prewarm_startup_views_now ();
  winome::open_overview ("startup");
  return G_SOURCE_REMOVE;
}

static gboolean
idle_reload_config (gpointer G_GNUC_UNUSED data)
{
  winome::reload_config ();
  return G_SOURCE_REMOVE;
}

static gboolean
idle_open_settings (gpointer G_GNUC_UNUSED data)
{
  winome::open_settings_window ();
  return G_SOURCE_REMOVE;
}

static gboolean
idle_quit_app (gpointer G_GNUC_UNUSED data)
{
  if (g_gtk_app != nullptr)
    g_application_quit (G_APPLICATION (g_gtk_app));
  return G_SOURCE_REMOVE;
}

static gboolean
idle_on_explorer_restarted (gpointer G_GNUC_UNUSED data)
{
  g_print ("[shell] TaskbarCreated received; re-suppressing taskbar & recovering VD\n");
  winome_shell_panel_set_explorer_offline (false);
  winome::NativeTaskbar::on_explorer_restarted ();
  winome::notify_workarea_explorer_restarted ();
  winome::vd::reset_circuit_breaker ();
  winome::ws::on_vd_availability_changed ();
  g_timeout_add (1000, pin_shell_windows, nullptr);
  return G_SOURCE_REMOVE;
}

static void
dispatch_touchpad_action_on_main (winome::TouchpadAction act)
{
  if (winome::overview_is_open ()) {
    switch (act) {
      case winome::TouchpadAction::SwipeUp:
        if (winome::overview_can_shift_to_app_grid ())
          winome::overview_shift_to_app_grid_async ();
        break;
      case winome::TouchpadAction::SwipeDown:
        winome::overview_handle_escape ();
        break;
      case winome::TouchpadAction::SwipeLeft:
        winome::overview_switch_workspace_delta (nullptr, +1);
        break;
      case winome::TouchpadAction::SwipeRight:
        winome::overview_switch_workspace_delta (nullptr, -1);
        break;
      case winome::TouchpadAction::None:
        break;
    }
    return;
  }

  switch (act) {
    case winome::TouchpadAction::SwipeUp:
      winome::open_overview ("touchpad");
      break;
    case winome::TouchpadAction::SwipeDown: {
      // Recover Windows' Show Desktop 3-finger swipe when taskbar is hidden.
      INPUT in[4] = {};
      in[0].type = INPUT_KEYBOARD;
      in[0].ki.wVk = VK_LWIN;
      in[1].type = INPUT_KEYBOARD;
      in[1].ki.wVk = 'D';
      in[2].type = INPUT_KEYBOARD;
      in[2].ki.wVk = 'D';
      in[2].ki.dwFlags = KEYEVENTF_KEYUP;
      in[3].type = INPUT_KEYBOARD;
      in[3].ki.wVk = VK_LWIN;
      in[3].ki.dwFlags = KEYEVENTF_KEYUP;
      SendInput (4, in, sizeof (INPUT));
      break;
    }
    case winome::TouchpadAction::SwipeLeft:
    case winome::TouchpadAction::SwipeRight: {
      POINT pt{};
      HMONITOR mon = GetCursorPos (&pt)
                         ? MonitorFromPoint (pt, MONITOR_DEFAULTTOPRIMARY)
                         : MonitorFromPoint (POINT{0, 0},
                                             MONITOR_DEFAULTTOPRIMARY);
      const int delta = (act == winome::TouchpadAction::SwipeLeft) ? +1 : -1;
      const int cur = winome::ws::active_for_monitor (mon);
      const int cnt = winome::ws::count_for_monitor (mon);
      const int target = cur + delta;
      if (target >= 0 && target < cnt)
        winome::ws::switch_to_async (mon, target);
      break;
    }
    case winome::TouchpadAction::None:
      break;
  }
}

static LRESULT CALLBACK
control_wnd_proc (HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  if (g_msg_taskbar_created != 0 && msg == g_msg_taskbar_created) {
    // Ignore TaskbarCreated broadcasts originated by our own TrayHost::announce().
    if (!winome::tray_host_is_recent_self_announce ())
      g_idle_add (idle_on_explorer_restarted, nullptr);
    return 0;
  }
  if (g_msg_shellhook != 0 && msg == g_msg_shellhook) {
    // HSHELL_FLASH (0x8006) / HSHELL_WINDOWACTIVATED (4) / RUDEAPPACTIVATED (0x8004)
    // track Win32 attention flashing for non-Toast apps (WeChat/WeCom/QQ, #22).
    HWND target = reinterpret_cast<HWND> (lParam);
    if (wParam == 0x8006u) {
      winome::note_window_flash (target, true);
    } else if (wParam == 4u || wParam == 0x8004u || wParam == 2u) {
      winome::note_window_flash (target, false);
    }
    return 0;
  }
  switch (msg) {
  case WM_INPUT:
    if (winome::overview_touchscreen_handle_wm_input (lParam))
      return 0;
    if (winome::touchpad_gestures_handle_wm_input (lParam))
      return 0;
    return DefWindowProcW (hwnd, msg, wParam, lParam);
  case WINOME_CMD_SHOW_OVERVIEW:
    g_idle_add (idle_open_overview, nullptr);
    return 0;
  case WINOME_CMD_RELOAD_CONFIG:
    g_idle_add (idle_reload_config, nullptr);
    return 0;
  case WINOME_CMD_QUIT:
    g_idle_add (idle_quit_app, nullptr);
    return 0;
  case WINOME_CMD_OPEN_SETTINGS:
    g_idle_add (idle_open_settings, nullptr);
    return 0;
  case WM_POWERBROADCAST:
    if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
      if (winome::get_config ().auto_time_sync)
        winome::trigger_windows_time_resync_async ();
      g_idle_add (
          +[] (gpointer) -> gboolean {
            schedule_post_resume_warmup ();
            return G_SOURCE_REMOVE;
          },
          nullptr);
    }
    return TRUE;
  case WM_WTSSESSION_CHANGE:
    if (wParam == WTS_SESSION_UNLOCK) {
      g_idle_add (
          +[] (gpointer) -> gboolean {
            schedule_post_resume_warmup ();
            return G_SOURCE_REMOVE;
          },
          nullptr);
    }
    return 0;
  case WM_QUERYENDSESSION:
    return TRUE;
  case WM_ENDSESSION:
    if (wParam != FALSE) {
      restore_environment_emergency ();
      if (g_gtk_app != nullptr)
        g_application_quit (G_APPLICATION (g_gtk_app));
    }
    return 0;
  default:
    return DefWindowProcW (hwnd, msg, wParam, lParam);
  }
}

static void
create_control_window (void)
{
  if (g_control_hwnd != nullptr)
    return;

  HINSTANCE inst = GetModuleHandleW (nullptr);
  WNDCLASSEXW wc {};
  wc.cbSize = sizeof (wc);
  wc.lpfnWndProc = control_wnd_proc;
  wc.hInstance = inst;
  wc.lpszClassName = kControlWindowClass;
  RegisterClassExW (&wc);

  // Use a hidden top-level WS_POPUP (not HWND_MESSAGE) so both FindWindowW
  // IPC and broadcast session-end messages (WM_QUERYENDSESSION/WM_ENDSESSION)
  // reach the window reliably.
  g_msg_taskbar_created = RegisterWindowMessageW (L"TaskbarCreated");
  g_msg_shellhook = RegisterWindowMessageW (L"SHELLHOOK");
  g_control_hwnd = CreateWindowExW (0, kControlWindowClass, L"WINOME Control",
                                    WS_POPUP, 0, 0, 0, 0,
                                    nullptr, nullptr, inst, nullptr);
  if (g_control_hwnd != nullptr) {
    (void)RegisterShellHookWindow (g_control_hwnd);
    const UINT allowed_msgs[] = {
        WINOME_CMD_SHOW_OVERVIEW,
        WINOME_CMD_RELOAD_CONFIG,
        WINOME_CMD_QUIT,
        WINOME_CMD_OPEN_SETTINGS,
        g_msg_taskbar_created,
        g_msg_shellhook,
    };
    for (UINT m : allowed_msgs) {
      if (m != 0)
        ChangeWindowMessageFilterEx (g_control_hwnd, m, MSGFLT_ALLOW, nullptr);
    }
    winome::TouchpadGestureCallbacks tp_cbs{};
    tp_cbs.is_overview_open = +[] () -> bool {
      return winome::overview_is_open () != 0;
    };
    tp_cbs.on_action = +[] (winome::TouchpadAction act) {
      g_idle_add (
          +[] (gpointer ud) -> gboolean {
            dispatch_touchpad_action_on_main (
                static_cast<winome::TouchpadAction> (
                    reinterpret_cast<intptr_t> (ud)));
            return G_SOURCE_REMOVE;
          },
          reinterpret_cast<gpointer> (static_cast<intptr_t> (act)));
    };
    tp_cbs.on_swipe_begin = +[] (winome::SwipeOrientation ori,
                                 double initial_delta,
                                 double time_ms) -> bool {
      const double dist = (ori == winome::SwipeOrientation::Horizontal)
                              ? winome::swipe_const::kTouchpadBaseWidth
                              : winome::swipe_const::kTouchpadBaseHeight;
      return winome::overview_swipe_begin (nullptr, ori, true, dist,
                                           initial_delta, time_ms, true);
    };
    tp_cbs.on_swipe_update = +[] (winome::SwipeOrientation ori,
                                  double delta, double time_ms) {
      winome::overview_swipe_update (nullptr, ori, delta, time_ms);
    };
    tp_cbs.on_swipe_end = +[] (winome::SwipeOrientation ori,
                               double time_ms, bool cancelled) {
      winome::overview_swipe_end (nullptr, ori, time_ms, cancelled);
    };
    winome::touchpad_gestures_set_enabled (
        winome::get_config ().touch_gestures_enabled);
    winome::touchpad_gestures_attach (g_control_hwnd, tp_cbs);
    winome::overview_touchscreen_set_enabled (
        winome::get_config ().touch_gestures_enabled);
    winome::overview_touchscreen_attach (g_control_hwnd);
    winome::tray_host_set_explorer_status_cb (+[] (bool online) {
      g_idle_add (
          +[] (gpointer ud) -> gboolean {
            winome_shell_panel_set_explorer_offline (
                reinterpret_cast<intptr_t> (ud) == 0);
            return G_SOURCE_REMOVE;
          },
          reinterpret_cast<gpointer> (static_cast<intptr_t> (online ? 1 : 0)));
    });
  }
}

static void
destroy_control_window (void)
{
  winome::tray_host_set_explorer_status_cb (nullptr);
  winome::overview_touchscreen_detach ();
  winome::touchpad_gestures_detach ();
  if (g_resume_warmup_timer != 0) {
    g_source_remove (g_resume_warmup_timer);
    g_resume_warmup_timer = 0;
  }
  if (g_control_hwnd != nullptr) {
    DeregisterShellHookWindow (g_control_hwnd);
    DestroyWindow (g_control_hwnd);
    g_control_hwnd = nullptr;
  }
  UnregisterClassW (kControlWindowClass, GetModuleHandleW (nullptr));
}

static gboolean
idle_open_settings_page (gpointer data)
{
  auto *page = static_cast<std::string *> (data);
  winome::open_settings_window_page (page != nullptr ? page->c_str () : "");
  delete page;
  return G_SOURCE_REMOVE;
}

static gboolean
idle_ipc_overview_open (gpointer G_GNUC_UNUSED data)
{
  winome::open_overview ("ipc");
  return G_SOURCE_REMOVE;
}

static gboolean
idle_ipc_overview_close (gpointer G_GNUC_UNUSED data)
{
  winome::close_overview ("ipc");
  return G_SOURCE_REMOVE;
}

static gboolean
idle_ipc_overview_toggle (gpointer G_GNUC_UNUSED data)
{
  winome::toggle_overview ("ipc");
  return G_SOURCE_REMOVE;
}

struct IpcNotifyData {
  std::string title;
  std::string body;
  std::string app;
};

static winome::IpcCallbacks g_main_ipc_cbs {};

static gboolean
idle_ipc_notify (gpointer data)
{
  auto *nd = static_cast<IpcNotifyData *> (data);
  if (nd != nullptr) {
    winome::notify_shell (nd->title, nd->body,
                          nd->app.empty () ? "WINOME" : nd->app);
    delete nd;
  }
  return G_SOURCE_REMOVE;
}

static gboolean
idle_ipc_theme_reload (gpointer G_GNUC_UNUSED data)
{
  winome_shell_reload_theme ();
  return G_SOURCE_REMOVE;
}

static gboolean
idle_ipc_locales_reload (gpointer G_GNUC_UNUSED data)
{
  winome::i18n_reload_external_locales ();
  // Notify all config listeners (panels, overview, quick settings, calendar)
  // without rewriting config.json on disk.
  winome::notify_config_listeners ();
  return G_SOURCE_REMOVE;
}

static gboolean
idle_ipc_lg_open (gpointer G_GNUC_UNUSED data)
{
  winome::open_looking_glass ();
  return G_SOURCE_REMOVE;
}

static gboolean
idle_ipc_lg_close (gpointer G_GNUC_UNUSED data)
{
  winome::close_looking_glass ();
  return G_SOURCE_REMOVE;
}

struct IpcConfigSetData {
  std::string key;
  std::string val;
};

static bool
apply_config_set_kv (const std::string &key, const std::string &val)
{
  auto parse_bool = [&] (bool *out) {
    if (val == "true" || val == "1" || val == "on") {
      *out = true;
      return true;
    }
    if (val == "false" || val == "0" || val == "off") {
      *out = false;
      return true;
    }
    return false;
  };
  winome::WinomeConfig cfg = winome::get_config ();
  bool ok = false;
  const bool prev_auto_time_sync = cfg.auto_time_sync;
  if (key == "developer_mode")
    ok = parse_bool (&cfg.developer_mode);
  else if (key == "hot_corner_enabled")
    ok = parse_bool (&cfg.hot_corner_enabled);
  else if (key == "win_key_overview")
    ok = parse_bool (&cfg.win_key_overview);
  else if (key == "start_in_overview")
    ok = parse_bool (&cfg.start_in_overview);
  else if (key == "auto_elevate")
    ok = parse_bool (&cfg.auto_elevate);
  else if (key == "deelevate_launched_apps")
    ok = parse_bool (&cfg.deelevate_launched_apps);
  else if (key == "overview_window_blacklist")
    ok = parse_bool (&cfg.overview_window_blacklist);
  else if (key == "dash_isolate_workspaces")
    ok = parse_bool (&cfg.dash_isolate_workspaces);
  else if (key == "multi_monitor_panels")
    ok = parse_bool (&cfg.multi_monitor_panels);
  else if (key == "multi_monitor_overview_linked")
    ok = parse_bool (&cfg.multi_monitor_overview_linked);
  else if (key == "sync_windows_primary_display")
    ok = parse_bool (&cfg.sync_windows_primary_display);
  else if (key == "end_session_confirm")
    ok = parse_bool (&cfg.end_session_confirm);
  else if (key == "unify_dark_titlebars")
    ok = parse_bool (&cfg.unify_dark_titlebars);
  else if (key == "unify_rounded_corners")
    ok = parse_bool (&cfg.unify_rounded_corners);
  else if (key == "follow_windows_accent")
    ok = parse_bool (&cfg.follow_windows_accent);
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
    ok = parse_bool (&cfg.clock_show_date);
  else if (key == "clock_show_weekday")
    ok = parse_bool (&cfg.clock_show_weekday);
  else if (key == "clock_show_seconds")
    ok = parse_bool (&cfg.clock_show_seconds);
  else if (key == "show_battery_percentage")
    ok = parse_bool (&cfg.show_battery_percentage);
  else if (key == "auto_time_sync")
    ok = parse_bool (&cfg.auto_time_sync);
  else if (key == "custom_win_x_menu")
    ok = parse_bool (&cfg.custom_win_x_menu);
  else if (key == "show_app_unread_badges")
    ok = parse_bool (&cfg.show_app_unread_badges);
  else if (key == "parse_title_unread_badges")
    ok = parse_bool (&cfg.parse_title_unread_badges);
  else if (key == "show_ime_indicator")
    ok = parse_bool (&cfg.show_ime_indicator);
  else if (key == "touch_gestures_enabled")
    ok = parse_bool (&cfg.touch_gestures_enabled);
  else if (key == "allow_windows_snap_bar")
    ok = parse_bool (&cfg.allow_windows_snap_bar);
  else if (key == "game_quiet_mode")
    ok = parse_bool (&cfg.game_quiet_mode);
  else if (key == "hot_corner_cooldown_ms") {
    cfg.hot_corner_cooldown_ms = std::atoi (val.c_str ());
    ok = true;
  } else if (key == "language") {
    winome::i18n_reload_external_locales ();
    cfg.language = val;
    ok = true;
  } else if (key == "clock_format") {
    cfg.clock_format = val;
    ok = true;
  } else if (key == "clock_date_format") {
    cfg.clock_date_format = winome::sanitize_clock_date_format (val);
    ok = true;
  } else if (key == "custom_shortcuts") {
    cfg.custom_shortcuts = winome::decode_custom_shortcuts_kv (val);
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
  winome::update_config (cfg);
  if (key == "developer_mode" && !cfg.developer_mode) {
    winome::close_looking_glass ();
    winome::dev_modules_on_developer_mode_changed (false);
  }
  if (key == "auto_time_sync" && !prev_auto_time_sync && cfg.auto_time_sync)
    winome::trigger_windows_time_resync_async ();
  if (key == "shell_theme_mode" || key == "follow_windows_accent" ||
      key == "font_profile" || key == "unify_dark_titlebars" ||
      key == "unify_rounded_corners") {
    schedule_theme_sync_when_idle ();
  }
  winome::ipc_publish_shell_event ("config.changed", key);
  return true;
}

static gboolean
idle_ipc_config_set (gpointer data)
{
  auto *d = static_cast<IpcConfigSetData *> (data);
  if (d != nullptr) {
    apply_config_set_kv (d->key, d->val);
    delete d;
  }
  return G_SOURCE_REMOVE;
}

static void
on_vd_changed_for_plugins (int count, int active, void *)
{
  winome::plugin_host_emit_desktop_changed (count, active);
  winome::overview_validate_wallpaper_async ();
}

static gint64 g_startup_gtk_run_t0_us = 0;
static gint64 g_startup_activate_done_us = 0;

static void
on_activate (GtkApplication      *app,
             gpointer G_GNUC_UNUSED user_data)
{
  if (g_startup_gtk_run_t0_us > 0) {
    winome::perf_record_phase_ms (
        "gtk_init", (g_get_monotonic_time () - g_startup_gtk_run_t0_us) / 1000.0);
  }
  g_gtk_app = app;
  // Match GNOME Shell / Mutter behavior on Windows: prevent GtkText boundary
  // edits (e.g. Backspace on empty search, arrow bounds, keynav-failed) from
  // invoking gdk_surface_beep() -> Windows MessageBeep(-1) warning chimes.
  if (GtkSettings *settings = gtk_settings_get_default ())
    g_object_set (settings, "gtk-error-bell", FALSE, nullptr);
  create_control_window ();

  const gint64 panel_t0 = g_get_monotonic_time ();
  const gint64 act_t0 = panel_t0;
  GtkWidget *panel = winome_shell_panel_new ();

  gtk_window_set_application (GTK_WINDOW (panel), app);
  g_signal_connect (panel, "realize", G_CALLBACK (log_gsk_renderer), nullptr);
  gtk_widget_set_visible (panel, TRUE);

  position_panel (panel);
  const double panel_and_ov_ms = (g_get_monotonic_time () - panel_t0) / 1000.0;
  const double ov_ms = winome::perf_get_startup_timings ().overview_init_ms;
  winome::perf_record_phase_ms ("panel", std::max (0.0, panel_and_ov_ms - ov_ms));

  // Multi-monitor workspace manager (Independent / PrimaryOnly / Span).
  winome::ws::init ();
  winome::ws::add_change_listener (
      [] (HMONITOR G_GNUC_UNUSED, int G_GNUC_UNUSED, int G_GNUC_UNUSED,
          void *G_GNUC_UNUSED) {
        if (g_primary_monitor.right > g_primary_monitor.left)
          save_recovery_workarea (g_primary_monitor);
      },
      nullptr);

  // Unified GNOME OSD window (volume/mute/brightness + workspace switcher).
  winome::osd_init ();

  // Live WinRT notifications + toast banner + SMTC store.
  winome::system_worker_init ();
  winome::explorer_worker_init ();
  if (g_pending_parked_ws_rescue) {
    g_pending_parked_ws_rescue = false;
    winome::ws::rescue_parked_windows_on_recovery ();
  }
  winome::media_worker_init ();
  winome::notifications_init ();

  // Cache Explorer's Medium-IL token early so de-elevated app launching keeps
  // working cleanly even if explorer.exe stops/restarts (#20).
  (void)winome::cache_medium_il_token_from_explorer ();
  // One-time import of Windows Taskbar pinned apps on first run (#7).
  (void)winome::app_index_maybe_import_taskbar_pins_once ();

  // Compatible system tray collector (classic toolbar + Win11 UIA).
  winome::systray_init ();
  winome::background_apps_init ();

  // Event-driven WASAPI master volume & default audio endpoint monitor.
  winome::start_volume_monitor ();

  // Opt-in DWM window unification (dark titlebars / Win11 rounded corners).
  const gint64 theme_t0 = g_get_monotonic_time ();
  winome::window_theming_init ();
  winome::perf_record_phase_ms (
      "theming", (g_get_monotonic_time () - theme_t0) / 1000.0);

  // Bidirectional Named Pipe IPC server (\\.\pipe\WINOME_Shell_IPC).
  const gint64 ipc_t0 = g_get_monotonic_time ();
  g_main_ipc_cbs = winome::IpcCallbacks {};
  g_main_ipc_cbs.overview_open = +[] () {
    g_idle_add (idle_ipc_overview_open, nullptr);
  };
  g_main_ipc_cbs.overview_close = +[] () {
    g_idle_add (idle_ipc_overview_close, nullptr);
  };
  g_main_ipc_cbs.overview_toggle = +[] () {
    g_idle_add (idle_ipc_overview_toggle, nullptr);
  };
  g_main_ipc_cbs.overview_app_grid = +[] () {
    winome::overview_shift_to_app_grid_async ();
  };
  g_main_ipc_cbs.overview_is_open = +[] () -> bool {
    return winome::overview_active ();
  };
  g_main_ipc_cbs.settings_open = +[] (const std::string &page) {
    g_idle_add (idle_open_settings_page, new std::string (page));
  };
  g_main_ipc_cbs.config_reload = +[] () {
    g_idle_add (idle_reload_config, nullptr);
  };
  g_main_ipc_cbs.config_set = +[] (const std::string &key,
                                   const std::string &val) -> bool {
    // Validate on caller thread; execute listener updates on GTK main thread.
    static const char *const kAllowed[] = {
        "developer_mode", "hot_corner_enabled", "win_key_overview",
        "start_in_overview", "auto_elevate", "deelevate_launched_apps",
        "overview_window_blacklist",
        "dash_isolate_workspaces", "multi_monitor_panels",
        "multi_monitor_overview_linked", "sync_windows_primary_display",
        "end_session_confirm", "unify_dark_titlebars", "unify_rounded_corners",
        "follow_windows_accent", "shell_theme_mode", "tray_location",
        "clock_show_date", "clock_show_weekday",
        "clock_show_seconds", "show_battery_percentage", "auto_time_sync",
        "custom_win_x_menu", "show_app_unread_badges",
        "parse_title_unread_badges", "show_ime_indicator",
        "touch_gestures_enabled", "allow_windows_snap_bar", "game_quiet_mode",
        "hot_corner_cooldown_ms", "language", "clock_format",
        "clock_date_format", "custom_shortcuts",
        "live_wallpaper_mode", "multi_monitor_workspace_mode",
        "font_profile"};
    bool known = false;
    for (const char *k : kAllowed) {
      if (key == k) {
        known = true;
        break;
      }
    }
    if (!known)
      return false;
    g_idle_add (idle_ipc_config_set, new IpcConfigSetData {key, val});
    return true;
  };
  g_main_ipc_cbs.desktop_switch = +[] (int index) -> bool {
    if (winome::ws::is_independent_active ())
      return winome::ws::switch_to (nullptr, index);
    const bool ok = winome::vd::switch_to (index);
    if (ok)
      winome::vd::notify_change_hint_async ();
    return ok;
  };
  g_main_ipc_cbs.desktop_list = +[] () {
    if (winome::ws::is_independent_active ())
      return winome::ws::desktops_for_monitor (nullptr);
    return winome::vd::desktops ();
  };
  g_main_ipc_cbs.desktop_active = +[] () -> int {
    if (winome::ws::is_independent_active ())
      return winome::ws::active_for_monitor (nullptr);
    return winome::vd::current_index ();
  };
  g_main_ipc_cbs.desktop_create = +[] () -> bool {
    if (winome::ws::is_independent_active ())
      return winome::ws::create_workspace (nullptr);
    const bool ok = winome::vd::create_desktop ();
    if (ok)
      winome::vd::notify_change_hint_async ();
    return ok;
  };
  g_main_ipc_cbs.desktop_remove = +[] (int index) -> bool {
    if (winome::ws::is_independent_active ())
      return winome::ws::remove_workspace (nullptr, index);
    const bool ok = winome::vd::remove_desktop (index);
    if (ok)
      winome::vd::notify_change_hint_async ();
    return ok;
  };
  g_main_ipc_cbs.notify = +[] (const std::string &title,
                               const std::string &body,
                               const std::string &app) {
    g_idle_add (idle_ipc_notify, new IpcNotifyData {title, body, app});
  };
  g_main_ipc_cbs.theme_reload = +[] () -> bool {
    g_idle_add (idle_ipc_theme_reload, nullptr);
    return true;
  };
  g_main_ipc_cbs.locales_reload = +[] () -> bool {
    g_idle_add (idle_ipc_locales_reload, nullptr);
    return true;
  };
  g_main_ipc_cbs.diagnostics_export_json = winome::export_live_diagnostics_bundle_json;
  g_main_ipc_cbs.looking_glass_open = +[] () -> bool {
    if (!winome::get_config ().developer_mode)
      return false;
    g_idle_add (idle_ipc_lg_open, nullptr);
    return true;
  };
  g_main_ipc_cbs.looking_glass_close = +[] () -> bool {
    g_idle_add (idle_ipc_lg_close, nullptr);
    return true;
  };
  g_main_ipc_cbs.run_exec = +[] (const std::string &cmdline,
                                 std::string *out_err) -> bool {
    if (!winome::get_config ().developer_mode) {
      if (out_err != nullptr)
        *out_err = "run.exec requires developer_mode=true";
      return false;
    }
    // Defense-in-depth: IPC run.exec ONLY dispatches explicit internal shell
    // commands and NEVER launches arbitrary external processes under winome.exe's
    // token.
    const auto act = winome::classify_run_internal_command (cmdline, true);
    switch (act) {
      case winome::RunInternalAction::OpenLookingGlass:
        g_idle_add (idle_ipc_lg_open, nullptr);
        return true;
      case winome::RunInternalAction::ReloadTheme:
        g_idle_add (idle_ipc_theme_reload, nullptr);
        return true;
      case winome::RunInternalAction::RestartShell: {
        std::wstring args = L"--after-pid " + std::to_wstring (GetCurrentProcessId ());
        if (winome::is_safe_mode ())
          args += L" --safe-mode";
        spawn_self_with_args (args.c_str ());
        g_idle_add (idle_quit_app, nullptr);
        return true;
      }
      case winome::RunInternalAction::DebugExit:
        g_idle_add (idle_quit_app, nullptr);
        return true;
      case winome::RunInternalAction::OpenSettings:
        g_idle_add (idle_open_settings, nullptr);
        return true;
      case winome::RunInternalAction::None:
      default:
        if (out_err != nullptr)
          *out_err = "run.exec_external_forbidden: IPC run.exec only permits internal shell commands";
        return false;
    }
  };
  g_main_ipc_cbs.plugin_list_json = winome::plugin_host_list_json;
  g_main_ipc_cbs.plugin_ui_slots_json = winome::plugin_host_ui_slots_json;
  g_main_ipc_cbs.plugin_ui_event = winome::plugin_host_emit_ui_event;
  g_main_ipc_cbs.plugin_action = winome::plugin_host_action;
  g_main_ipc_cbs.watchdog_pid = +[] () -> DWORD {
    return g_watchdog_pid.load (std::memory_order_relaxed);
  };
  g_main_ipc_cbs.inspect_panel_json = +[] () -> std::string {
    if (g_main_context_is_owner (g_main_context_default ()))
      return winome_shell_panel_inspect_json ();
    struct Box {
      std::mutex mu;
      std::condition_variable cv;
      bool done = false;
      std::string result;
    };
    auto b = std::make_shared<Box> ();
    auto *h = new std::shared_ptr<Box> (b);
    g_main_context_invoke_full (
        g_main_context_default (), G_PRIORITY_HIGH_IDLE,
        +[] (gpointer ud) -> gboolean {
          auto *ptr = static_cast<std::shared_ptr<Box> *> (ud);
          auto box = *ptr;
          delete ptr;
          if (box) {
            box->result = winome_shell_panel_inspect_json ();
            std::lock_guard<std::mutex> lk (box->mu);
            box->done = true;
            box->cv.notify_all ();
          }
          return G_SOURCE_REMOVE;
        },
        h, nullptr);
    std::unique_lock<std::mutex> lk (b->mu);
    if (!b->cv.wait_for (lk, std::chrono::milliseconds (3000),
                         [&] { return b->done; }))
      return "{\"error\":\"inspect_panel_timeout\"}";
    return b->result;
  };
  g_main_ipc_cbs.dev_test_action = +[] (const std::string &action,
                                        std::string *out_err) -> bool {
    if (action == "win_tap_os") {
      winome::simulate_os_win_tap (25);
      return true;
    }
    if (action == "win_tap") {
      winome::simulate_bare_win_tap ();
      return true;
    }
    if (action == "esc_os") {
      winome::simulate_os_key_tap (VK_ESCAPE, 20);
      return true;
    }
    if (action == "overview_open") {
      g_idle_add (idle_ipc_overview_open, nullptr);
      return true;
    }
    if (action == "overview_close") {
      g_idle_add (idle_ipc_overview_close, nullptr);
      return true;
    }
    if (action == "overview_toggle") {
      g_idle_add (idle_ipc_overview_toggle, nullptr);
      return true;
    }
    if (action == "overview_grid" || action == "overview_app_grid") {
      winome::overview_shift_to_app_grid_async ();
      return true;
    }
    if (action == "hot_corner") {
      winome::open_overview ("dev-test-hot-corner");
      return true;
    }
    if (action == "desktop_next" || action == "desktop_prev") {
      const auto snap = winome::vd::cached_snapshot ();
      if (!snap.valid || snap.count <= 1) {
        if (out_err != nullptr)
          *out_err = "virtual desktops unavailable or count <= 1";
        return false;
      }
      const int delta = (action == "desktop_next") ? 1 : -1;
      const int target = std::clamp (snap.active_index + delta, 0, snap.count - 1);
      const bool ok = winome::vd::switch_to (target);
      if (ok)
        winome::vd::notify_change_hint_async ();
      return ok;
    }
    if (action.rfind ("desktop_switch:", 0) == 0) {
      const int idx = std::atoi (action.c_str () + 15);
      const bool ok = winome::vd::switch_to (idx);
      if (ok)
        winome::vd::notify_change_hint_async ();
      return ok;
    }
    if (out_err != nullptr)
      *out_err = "unknown dev test action: " + action;
    return false;
  };
  g_main_ipc_cbs.dev_shell_op =
      [] (const std::string &op,
          const std::map<std::string, std::string> &args,
          std::string *out_data_json,
          std::string *out_err) -> bool {
    auto get_arg = [&] (const char *k, const char *def = "") -> std::string {
      auto it = args.find (k);
      return it != args.end () ? it->second : std::string (def);
    };
    auto marshal_main = [] (std::function<void ()> fn) {
      if (g_main_context_is_owner (g_main_context_default ())) {
        fn ();
        return;
      }
      struct Box {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        std::function<void ()> fn;
      };
      auto b = std::make_shared<Box> ();
      b->fn = std::move (fn);
      auto *h = new std::shared_ptr<Box> (b);
      g_main_context_invoke_full (
          g_main_context_default (), G_PRIORITY_HIGH_IDLE,
          +[] (gpointer ud) -> gboolean {
            auto *ptr = static_cast<std::shared_ptr<Box> *> (ud);
            auto box = *ptr;
            delete ptr;
            if (box && box->fn)
              box->fn ();
            if (box) {
              std::lock_guard<std::mutex> lk (box->mu);
              box->done = true;
              box->cv.notify_all ();
            }
            return G_SOURCE_REMOVE;
          },
          h, nullptr);
      std::unique_lock<std::mutex> lk (b->mu);
      b->cv.wait_for (lk, std::chrono::milliseconds (5000),
                      [&] { return b->done; });
    };

    if (op == "shell.win_tap") {
      winome::simulate_bare_win_tap ();
      *out_data_json = "{\"triggered\":true}";
      return true;
    }
    if (op == "shell.overview") {
      const std::string act = get_arg ("action", "toggle");
      if (act == "open") {
        marshal_main ([] { winome::open_overview ("ipc"); });
      } else if (act == "close") {
        marshal_main ([] { winome::close_overview ("ipc"); });
      } else if (act == "toggle") {
        marshal_main ([] { winome::toggle_overview ("ipc"); });
      } else if (act == "grid") {
        winome::overview_shift_to_app_grid_async ();
        marshal_main ([] {});
      } else if (act == "refresh") {
        marshal_main ([] { winome::overview_refresh_all_open (); });
      } else if (act == "restack") {
        marshal_main ([] { winome::overview_restack (); });
      } else if (act == "invalidate_wallpaper") {
        marshal_main ([] { winome::overview_invalidate_wallpaper (); });
      } else if (act == "reposition") {
        marshal_main ([] { winome::overview_reposition (); });
      } else {
        *out_err = "unknown shell.overview action: " + act;
        return false;
      }
      *out_data_json = "{\"action\":\"" + act + "\",\"open\":" +
                       std::string (winome::overview_active () ? "true" : "false") + "}";
      return true;
    }
    if (op == "shell.panel") {
      const std::string act = get_arg ("action", "inspect");
      if (act == "reload_theme") {
        bool ok = false;
        marshal_main ([&] { ok = winome_shell_reload_theme (); });
        *out_data_json = std::string ("{\"reloaded\":") + (ok ? "true" : "false") + "}";
        return ok;
      }
      if (act == "close_popovers") {
        marshal_main ([] { winome_shell_panel_close_popovers (); });
        *out_data_json = "{\"closed\":true}";
        return true;
      }
      if (act == "inspect") {
        *out_data_json = g_main_ipc_cbs.inspect_panel_json
                             ? g_main_ipc_cbs.inspect_panel_json ()
                             : "{}";
        return true;
      }
      *out_err = "unknown shell.panel action: " + act;
      return false;
    }
    if (op == "shell.osd") {
      const std::string kind = get_arg ("kind", "status");
      if (kind == "volume") {
        const double lvl = std::atof (get_arg ("level", "0.5").c_str ());
        const bool muted = (get_arg ("muted", "0") == "1" ||
                            get_arg ("muted", "0") == "true");
        marshal_main ([=] { winome::osd_show_volume (lvl, muted); });
      } else if (kind == "mute") {
        marshal_main ([] { winome::osd_show_volume (0.0, true); });
      } else if (kind == "brightness") {
        const double lvl = std::atof (get_arg ("level", "0.5").c_str ());
        marshal_main ([=] { winome::osd_show_brightness (lvl); });
      } else if (kind == "workspace") {
        const int cnt = std::max (1, std::atoi (get_arg ("count", "3").c_str ()));
        const int act = std::clamp (std::atoi (get_arg ("active", "0").c_str ()),
                                    0, cnt - 1);
        marshal_main ([=] { winome::osd_show_workspace (nullptr, cnt, act); });
      } else if (kind == "hide") {
        marshal_main ([] { winome::osd_hide (); });
      } else if (kind != "status") {
        *out_err = "unknown shell.osd kind: " + kind;
        return false;
      }
      bool vis = false;
      winome::OsdMode mode = winome::OsdMode::None;
      marshal_main ([&] {
        vis = winome::osd_is_visible ();
        mode = winome::osd_active_mode ();
      });
      const char *mode_str =
          mode == winome::OsdMode::Media
              ? "media"
              : (mode == winome::OsdMode::Workspace ? "workspace" : "none");
      *out_data_json = std::string ("{\"visible\":") +
                       (vis ? "true" : "false") +
                       ",\"mode\":\"" + mode_str + "\"}";
      return true;
    }
    if (op == "shell.ws") {
      const std::string act = get_arg ("action", "list");
      HMONITOR mon = winome::monitor_manager_active_monitor ();
      if (act == "list") {
        const int cnt = winome::ws::count_for_monitor (mon);
        const int cur = winome::ws::active_for_monitor (mon);
        char b[96];
        std::snprintf (b, sizeof (b), "{\"count\":%d,\"active\":%d}", cnt, cur);
        *out_data_json = b;
        return true;
      }
      if (act == "next" || act == "prev") {
        const int cnt = winome::ws::count_for_monitor (mon);
        const int cur = winome::ws::active_for_monitor (mon);
        const int dst = std::clamp (cur + (act == "next" ? 1 : -1), 0, std::max (cnt - 1, 0));
        bool ok = winome::ws::switch_to (mon, dst);
        *out_data_json = "{\"target\":" + std::to_string (dst) + "}";
        return ok;
      }
      if (act == "switch") {
        const int idx = std::atoi (get_arg ("index", "0").c_str ());
        bool ok = winome::ws::switch_to (mon, idx);
        *out_data_json = "{\"target\":" + std::to_string (idx) + "}";
        return ok;
      }
      if (act == "create") {
        bool ok = winome::ws::create_workspace (mon);
        *out_data_json = std::string ("{\"created\":") + (ok ? "true" : "false") + "}";
        return ok;
      }
      if (act == "remove") {
        const int idx = std::atoi (get_arg ("index", "0").c_str ());
        bool ok = winome::ws::remove_workspace (mon, idx);
        *out_data_json = std::string ("{\"removed\":") + (ok ? "true" : "false") + "}";
        return ok;
      }
      *out_err = "unknown shell.ws action: " + act;
      return false;
    }
    if (op == "shell.dialog") {
      const std::string tgt = get_arg ("target", "looking_glass");
      const std::string act = get_arg ("action", "open");
      if (tgt == "settings") {
        const std::string page = get_arg ("page");
        if (act == "close") {
          marshal_main ([] { winome::close_settings_window (); });
        } else if (act == "toggle") {
          marshal_main ([page] {
            if (winome::is_settings_window_open ()) {
              winome::close_settings_window ();
            } else if (page.empty ()) {
              winome::open_settings_window ();
            } else {
              winome::open_settings_window_page (page.c_str ());
            }
          });
        } else if (act == "open") {
          marshal_main ([page] {
            if (page.empty ())
              winome::open_settings_window ();
            else
              winome::open_settings_window_page (page.c_str ());
          });
        } else {
          *out_err = "unknown shell.dialog settings action: " + act;
          return false;
        }
      } else if (tgt == "looking_glass") {
        if (act == "close")
          marshal_main ([] { winome::close_looking_glass (); });
        else
          marshal_main ([] { winome::open_looking_glass (); });
      } else if (tgt == "run") {
        if (act == "close")
          marshal_main ([] { winome::run_dialog_close (); });
        else if (act == "open")
          marshal_main ([] { winome::run_dialog_open (); });
        else
          winome::run_dialog_toggle_async ();
      } else {
        *out_err = "unknown shell.dialog target: " + tgt;
        return false;
      }
      *out_data_json = "{\"target\":\"" + tgt + "\",\"action\":\"" + act + "\"}";
      return true;
    }
    if (op == "shell.cache") {
      const std::string act = get_arg ("action", "icon_trim");
      if (act == "icon_clear") {
        winome::app_icon_cache_clear ();
      } else if (act == "icon_trim") {
        const size_t keep = static_cast<size_t> (
            std::max (0, std::atoi (get_arg ("keep", "64").c_str ())));
        winome::app_icon_cache_trim (keep);
      } else if (act == "app_refresh") {
        winome::app_index_refresh_async (nullptr, nullptr);
      } else if (act == "brightness_invalidate") {
        winome::invalidate_brightness_cache ();
      } else if (act == "systray_refresh") {
        winome::systray_refresh_async (true);
      } else {
        *out_err = "unknown shell.cache action: " + act;
        return false;
      }
      *out_data_json = "{\"action\":\"" + act + "\",\"icon_cache_count\":" +
                       std::to_string (winome::app_icon_cache_count ()) + "}";
      return true;
    }
    if (op == "shell.config") {
      const std::string act = get_arg ("action", "get");
      if (act == "reload") {
        g_idle_add (idle_reload_config, nullptr);
        *out_data_json = "{\"reloaded\":true}";
        return true;
      }
      if (act == "set") {
        const std::string k = get_arg ("key");
        const std::string v = get_arg ("value");
        if (k.empty ()) {
          *out_err = "shell.config set requires key and value";
          return false;
        }
        bool ok = false;
        marshal_main ([&] { ok = apply_config_set_kv (k, v); });
        if (!ok) {
          *out_err = "invalid config key or value";
          return false;
        }
        *out_data_json = "{\"updated\":true}";
        return true;
      }
      if (act == "get") {
        const auto cfg = winome::get_config ();
        char b[384];
        std::snprintf (
            b, sizeof (b),
            "{\"developer_mode\":%s,\"win_key_overview\":%s,"
            "\"hot_corner_enabled\":%s,\"multi_monitor_panels\":%s,"
            "\"multi_monitor_overview_linked\":%s,\"live_wallpaper_mode\":\"%s\","
            "\"multi_monitor_workspace_mode\":\"%s\"}",
            cfg.developer_mode ? "true" : "false",
            cfg.win_key_overview ? "true" : "false",
            cfg.hot_corner_enabled ? "true" : "false",
            cfg.multi_monitor_panels ? "true" : "false",
            cfg.multi_monitor_overview_linked ? "true" : "false",
            cfg.live_wallpaper_mode.c_str (),
            cfg.multi_monitor_workspace_mode.c_str ());
        *out_data_json = b;
        return true;
      }
      *out_err = "unknown shell.config action: " + act;
      return false;
    }
    if (op == "shell.fullscreen") {
      marshal_main ([] { winome::evaluate_fullscreen_state (); });
      *out_data_json = "{\"evaluated\":true}";
      return true;
    }
    *out_err = "unknown shell op: " + op;
    return false;
  };
  g_main_ipc_cbs.quit = +[] () {
    g_idle_add (idle_quit_app, nullptr);
  };

  winome::RunDialogCallbacks run_cbs {};
  run_cbs.open_looking_glass = winome::open_looking_glass;
  run_cbs.reload_theme = winome_shell_reload_theme;
  run_cbs.restart_shell = +[] () {
    std::wstring args = L"--after-pid " + std::to_wstring (GetCurrentProcessId ());
    if (winome::is_safe_mode ())
      args += L" --safe-mode";
    spawn_self_with_args (args.c_str ());
    if (g_gtk_app != nullptr)
      g_application_quit (G_APPLICATION (g_gtk_app));
  };
  run_cbs.quit_shell = +[] () {
    if (g_gtk_app != nullptr)
      g_application_quit (G_APPLICATION (g_gtk_app));
  };
  run_cbs.close_popovers = +[] () {
    winome_shell_panel_close_popovers ();
  };
  run_cbs.open_settings = winome::open_settings_window;
  winome::run_dialog_init (run_cbs);

  winome::LookingGlassCallbacks lg_cbs {};
  lg_cbs.dispatch_cmd = +[] (const std::string &req) -> std::string {
    return winome::ipc_dispatch_request_json (req, g_main_ipc_cbs);
  };
  lg_cbs.restack_windows = +[] () {
    winome::overview_restack ();
  };
  lg_cbs.reload_theme = +[] () -> bool {
    return winome_shell_reload_theme ();
  };
  lg_cbs.plugin_list_json = winome::plugin_host_list_json;
  lg_cbs.plugin_action = winome::plugin_host_action;
  winome::looking_glass_init (lg_cbs);

  winome_shell_panel_set_plugin_click_cb (
      +[] (const char *plugin_id, const char *slot) {
        winome::plugin_host_emit_topbar_click (
            plugin_id ? plugin_id : "", slot ? slot : "");
      });
  winome_quick_settings_set_plugin_toggle_cb (
      +[] (const char *plugin_id, const char *slot, gboolean active) {
        winome::plugin_host_emit_quicktoggle (
            plugin_id ? plugin_id : "", slot ? slot : "", active != FALSE);
      });

  static winome::PluginHostCallbacks plugin_cbs {};
  plugin_cbs.topbar_upsert = +[] (const winome::PluginTopBarSpec &spec) {
    winome_shell_panel_plugin_upsert (
        spec.key.c_str (), spec.plugin_id.c_str (), spec.slot.c_str (),
        spec.icon.c_str (), spec.text.c_str (), spec.tooltip.c_str ());
  };
  plugin_cbs.topbar_remove = +[] (const std::string &, const std::string &key) {
    winome_shell_panel_plugin_remove (key.c_str ());
  };
  plugin_cbs.quicktoggle_upsert =
      +[] (const winome::PluginQuickToggleSpec &spec) {
        winome_quick_settings_plugin_upsert (
            spec.key.c_str (), spec.plugin_id.c_str (), spec.slot.c_str (),
            spec.icon.c_str (), spec.title.c_str (), spec.subtitle.c_str (),
            spec.active ? TRUE : FALSE);
      };
  plugin_cbs.quicktoggle_remove =
      +[] (const std::string &, const std::string &key) {
        winome_quick_settings_plugin_remove (key.c_str ());
      };
  plugin_cbs.notify = +[] (const std::string &title,
                           const std::string &body,
                           const std::string &app_name) {
    winome::notify_shell (title, body, app_name);
  };
  plugin_cbs.plugins_changed = +[] () {
    winome::refresh_looking_glass_plugins ();
    winome::ipc_publish_shell_event ("plugins.changed");
  };
  plugin_cbs.ui_slots_changed = +[] () {
    winome_shell_panel_refresh_ui_slots ();
    winome_quick_settings_refresh_ui_slots ();
    winome_calendar_refresh_ui_slots ();
    winome::overview_refresh_search_plugins ();
    winome::ipc_publish_shell_event ("ui_slots.changed");
  };
  plugin_cbs.dialog_show = +[] (const winome::PluginDialogSpec &spec) {
    winome::show_plugin_dialog_gtk (
        spec,
        [] (const std::string &pid, const std::string &slot,
            const std::string &wid, const std::string &ev,
            const std::string &val_json) {
          winome::plugin_host_emit_ui_event (pid, slot, wid, ev, val_json);
        });
  };
  plugin_cbs.dev_shell_op = g_main_ipc_cbs.dev_shell_op;

  winome::ipc_server_start (g_main_ipc_cbs);
  winome::perf_record_phase_ms (
      "ipc", (g_get_monotonic_time () - ipc_t0) / 1000.0);

  // Pin the shell chrome to all virtual desktops (see pin_shell_windows).
  // Delayed: the first COM call can block up to the vd module's 8s timeout
  // when the explorer RPC deadlocks — off the startup path.
  g_timeout_add (3000, pin_shell_windows, nullptr);
  if (winome::get_config ().auto_time_sync) {
    g_timeout_add (
        5000,
        +[] (gpointer) -> gboolean {
          if (winome::get_config ().auto_time_sync)
            winome::trigger_windows_time_resync_async ();
          return G_SOURCE_REMOVE;
        },
        nullptr);
  }
  g_pin_show_hook = SetWinEventHook (EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW,
                                     nullptr, pin_show_event_proc,
                                     GetCurrentProcessId (), 0,
                                     WINEVENT_OUTOFCONTEXT);

  if (g_open_overview_on_start) {
    g_open_overview_on_start = false;
    g_startup_overview_gate_start_us = 0;
    g_startup_overview_idle = g_idle_add (idle_open_overview_startup, nullptr);
  }
  if (g_open_settings_on_start) {
    g_open_settings_on_start = false;
    g_idle_add (idle_open_settings, nullptr);
  }

  g_startup_activate_done_us = g_get_monotonic_time ();
  winome::perf_record_phase_ms (
      "activate", (g_startup_activate_done_us - act_t0) / 1000.0);

  g_deferred_plugins_idle = g_idle_add (
      +[] (gpointer data) -> gboolean {
        g_deferred_plugins_idle = 0;
        const auto *cbs =
            static_cast<const winome::PluginHostCallbacks *> (data);
        const gint64 plug_t0 = g_get_monotonic_time ();
        if (g_startup_activate_done_us > 0) {
          winome::perf_record_phase_ms (
              "idle_wait", (plug_t0 - g_startup_activate_done_us) / 1000.0);
        }
        winome::dev_modules_init (g_main_ipc_cbs.dev_shell_op);
        winome::plugin_host_init (*cbs);
        winome::vd::add_change_listener (on_vd_changed_for_plugins, nullptr);
        winome::perf_record_phase_ms (
            "plugins", (g_get_monotonic_time () - plug_t0) / 1000.0);
        winome::perf_finish_startup ();
        return G_SOURCE_REMOVE;
      },
      &plugin_cbs);
}

static void
on_shutdown (GtkApplication      *app G_GNUC_UNUSED,
             gpointer G_GNUC_UNUSED user_data)
{
  if (g_deferred_plugins_idle != 0) {
    g_source_remove (g_deferred_plugins_idle);
    g_deferred_plugins_idle = 0;
  }
  if (g_startup_overview_idle != 0) {
    g_source_remove (g_startup_overview_idle);
    g_startup_overview_idle = 0;
  }
  if (g_theme_wallpaper_check_timer != 0) {
    g_source_remove (g_theme_wallpaper_check_timer);
    g_theme_wallpaper_check_timer = 0;
  }
  if (g_theme_wallpaper_late_check_timer != 0) {
    g_source_remove (g_theme_wallpaper_late_check_timer);
    g_theme_wallpaper_late_check_timer = 0;
  }
  if (g_theme_sync_defer_timer != 0) {
    g_source_remove (g_theme_sync_defer_timer);
    g_theme_sync_defer_timer = 0;
  }
  winome::vd::remove_change_listener (on_vd_changed_for_plugins, nullptr);
  winome::plugin_host_shutdown ();
  winome::dev_modules_shutdown ();
  winome::ipc_server_stop ();
  destroy_control_window ();
  g_gtk_app = nullptr;

  winome::run_dialog_close ();
  winome::run_dialog_shutdown_helper ();
  winome::close_looking_glass ();
  winome::close_end_session_dialog ();
  winome::close_settings_window ();
  winome::osd_shutdown ();
  winome::window_theming_shutdown ();
  winome::app_icon_cache_clear ();
  // Destroy our self-hosted Shell_TrayWnd (TrayHost) BEFORE stopping the
  // AppBar worker and restoring the native taskbar, so both ABM_REMOVE and
  // ABM_SETSTATE go directly to Explorer's real Shell_TrayWnd with zero
  // forwarding timeout.
  winome::systray_shutdown ();
  for (int w = 0; w < 20 && winome::tray_host_hwnd () != nullptr; ++w)
    Sleep (25);

  // Stop workarea-asserting watchers & hooks BEFORE releasing monitor workareas
  // so no late retry timer or WinEvent can re-reserve the top 32px strip during
  // shutdown.
  winome::stop_fullscreen_watcher ();
  winome::stop_win_event_hook ();
  winome::stop_hot_corner ();
  winome::overview_shutdown ();
  winome::monitor_manager_shutdown ();
  winome::app_index_stop_watch ();
  winome::media_worker_shutdown ();
  winome::background_apps_shutdown ();
  winome::stop_volume_monitor ();
  winome::set_brightness_probe_updated_cb (nullptr);
  winome::stop_brightness_worker ();
  winome_wifi_shutdown_notifications ();
  winome::notifications_shutdown ();
  winome::winrt_shutdown ();
  winome::system_worker_shutdown ();

  if (g_pin_show_hook != nullptr) {
    UnhookWinEvent (g_pin_show_hook);
    g_pin_show_hook = nullptr;
  }

  winome::stop_overview_trigger ();
  winome::ws::shutdown ();
  winome::vd::shutdown ();
  winome::explorer_worker_shutdown ();

  // Release panel-strip work area reservations across all monitors before
  // restoring the taskbar so Explorer recalculates layout cleanly.
  if (g_primary_monitor.right > g_primary_monitor.left)
    SystemParametersInfoW (SPI_SETWORKAREA, 0, &g_primary_monitor, SPIF_SENDCHANGE);
  for (RECT extra : winome::monitor_manager_secondary_workarea_rects ()) {
    if (extra.right > extra.left && extra.bottom > extra.top)
      SystemParametersInfoW (SPI_SETWORKAREA, 0, &extra, SPIF_SENDCHANGE);
  }

  // Persist the expected native Windows UI state BEFORE restoring so the
  // detached --watchdog can verify all native UI states a few seconds after
  // exit (even on clean exit) and offer one-click recovery if anything drifted.
  const bool tb_was_managed = winome::NativeTaskbar::is_managed ();
  const int restore_tb_state = winome::NativeTaskbar::original_state ();
  {
    winome::ExitVerifySnapshot vsnap;
    vsnap.valid = true;
    vsnap.taskbar_managed = tb_was_managed;
    vsnap.expected_taskbar_state = restore_tb_state;
    vsnap.primary_monitor = g_primary_monitor;
    vsnap.extra_monitors = winome::monitor_manager_secondary_workarea_rects ();
    vsnap.parked_workspaces = false;
    save_exit_verify_snapshot (vsnap);
  }

  // Restore the native taskbar on exit (only if we hid it), broadcast
  // TaskbarCreated so all tray apps migrate seamlessly back to Explorer,
  // restore any suppressed XAML shell flyouts, and verify Explorer did not
  // preserve a stale top panel-strip reservation.
  winome::NativeTaskbar::restore ();
  winome::tray_host_broadcast_taskbar_created ();
  winome::restore_suppressed_shell_windows ();
  verify_and_clear_lingering_top_workarea (g_primary_monitor);
  g_print ("[shutdown] taskbar restore completed (orig_state=%d visible=%d)\n",
           restore_tb_state,
           winome::NativeTaskbar::is_any_taskbar_visible () ? 1 : 0);
  clear_recovery_file ();
  clear_crash_state_file ();
  winome::debug_flush_log_repeats ();
}

struct WatchdogUiContext {
  winome::ExitVerifySnapshot expected;
  bool zh = true;
};

static bool
restore_for_expected_native_ui (const winome::ExitVerifySnapshot &expected)
{
  bool restored = true;
  if (expected.valid && !expected.taskbar_managed) {
    // Only reset workareas & shell flyouts when taskbar was never managed.
    verify_and_clear_lingering_top_workarea (expected.primary_monitor);
    winome::restore_suppressed_shell_windows ();
  } else {
    const int target_tb_state =
        expected.valid ? expected.expected_taskbar_state : ABS_ALWAYSONTOP;
    // Reset workarea bounds across all connected monitors first.
    EnumDisplayMonitors (
        nullptr, nullptr,
        +[] (HMONITOR hmon, HDC, LPRECT, LPARAM) -> BOOL {
          MONITORINFO mi{};
          mi.cbSize = sizeof (mi);
          if (GetMonitorInfoW (hmon, &mi) != FALSE) {
            RECT rc = mi.rcMonitor;
            SystemParametersInfoW (SPI_SETWORKAREA, 0, &rc, SPIF_SENDCHANGE);
          }
          return TRUE;
        },
        0);
    restored = winome::NativeTaskbar::force_restore_all (target_tb_state);
    winome::tray_host_broadcast_taskbar_created ();
    verify_and_clear_lingering_top_workarea (expected.primary_monitor);
    winome::restore_suppressed_shell_windows ();
  }
  clear_recovery_file ();
  Sleep (220);
  return restored;
}

static bool
watchdog_restore_callback (void *user_data)
{
  auto *ctx = static_cast<WatchdogUiContext *> (user_data);
  if (ctx != nullptr)
    return restore_for_expected_native_ui (ctx->expected);
  return apply_recovery_keep_or_clear (true, true, nullptr, true);
}

static winome::NativeUiAuditReport
watchdog_audit_callback (void *user_data)
{
  auto *ctx = static_cast<WatchdogUiContext *> (user_data);
  winome::ExitVerifySnapshot snap;
  bool zh = true;
  if (ctx != nullptr) {
    snap = ctx->expected;
    zh = ctx->zh;
  }
  return winome::probe_windows_native_ui_audit (snap, zh);
}

static int
run_watchdog_mode (DWORD pid, bool show_ui)
{
  winome::set_process_dpi_aware ();
  init_crash_paths ();

  DWORD exit_code = 0;
  if (pid != 0) {
    HANDLE proc = OpenProcess (
        SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc != nullptr) {
      WaitForSingleObject (proc, INFINITE);
      GetExitCodeProcess (proc, &exit_code);
      CloseHandle (proc);
    }
  }

  auto is_replacement_shell_running = [] () -> bool {
    if (HANDLE m = OpenMutexW (SYNCHRONIZE, FALSE,
                               L"Local\\WINOME_Shell_SingleInstance")) {
      CloseHandle (m);
      return true;
    }
    return FindWindowW (L"WINOME_ControlWindow", nullptr) != nullptr;
  };

  if (GetSystemMetrics (SM_SHUTTINGDOWN) != 0)
    return 0;

  // If a replacement winome.exe instance is already running (e.g. Alt+F2 `r`
  // restart or hot-swap rebuild), do NOT mistake the new shell's recovery.dat
  // for a crash of @pid, do NOT wipe the new shell's workarea/taskbar, and do
  // NOT show a false crash recovery / post-exit verify dialog.
  if (pid != 0 && is_replacement_shell_running ())
    return 0;

  const bool had_recovery = has_recovery_file ();
  const bool had_crash_file =
      !crash_state_file_path ().empty () &&
      GetFileAttributesW (crash_state_file_path ().c_str ()) != INVALID_FILE_ATTRIBUTES;
  const bool abnormal = had_recovery || had_crash_file ||
                        (pid != 0 && exit_code != 0 && exit_code != STILL_ACTIVE);

  (void)winome::get_config ();
  const bool zh = winome::is_zh ();

  if (!abnormal) {
    // Clean exit path: load expected native UI snapshot, wait ~2.5s in short
    // interruptible slices so Explorer settles (and immediate restarts abort
    // silently), then audit Windows native UI states. Show the GTK4 recovery
    // dialog ONLY if any state drifted from expected settings.
    winome::ExitVerifySnapshot expected;
    if (!load_and_clear_exit_verify_snapshot (&expected)) {
      expected.valid = true;
      expected.taskbar_managed = true;
      expected.expected_taskbar_state = ABS_ALWAYSONTOP;
    }
    for (int step = 0; step < 5; ++step) {
      Sleep (500);
      if (GetSystemMetrics (SM_SHUTTINGDOWN) != 0)
        return 0;
      if (pid != 0 && is_replacement_shell_running ())
        return 0;
    }
    const winome::NativeUiAuditReport audit =
        winome::probe_windows_native_ui_audit (expected, zh);
    if (audit.all_ok ())
      return 0;

    if (!show_ui) {
      (void)restore_for_expected_native_ui (expected);
      return 0;
    }

    WatchdogUiContext ui_ctx{expected, zh};
    winome::CrashState st;
    st.reason = zh ? "正常退出后核验发现 Windows 原生界面状态未完全还原"
                   : "Post-exit verification detected Windows native UI state mismatch";
    st.exit_code = exit_code;
    st.pid = pid;
    st.taskbar_restored = false;
    st.log_tail = winome::read_log_tail_utf8 (g_log_file_path, 3000);

    winome::CrashRecoveryDialogInput input;
    input.mode = winome::RecoveryDialogMode::PostExitVerify;
    input.state = std::move (st);
    input.initial_audit = audit;
    input.data_dir = winome::app_data_dir ();
    input.zh = zh;
    input.on_restore_now = watchdog_restore_callback;
    input.on_recheck_audit = watchdog_audit_callback;
    input.user_data = &ui_ctx;

    const auto action = winome::show_crash_recovery_dialog (input);
    if (action == winome::CrashDialogAction::RestartSafeMode)
      spawn_self_with_args (L"--safe-mode");
    else if (action == winome::CrashDialogAction::RestartNormal)
      spawn_self_with_args (nullptr);
    return 0;
  }

  // Abnormal exit / crash path: capture expected taskbar state from
  // recovery.dat (if readable) before consuming it, then restore immediately.
  clear_exit_verify_file ();
  winome::ExitVerifySnapshot expected;
  expected.valid = true;
  expected.taskbar_managed = true;
  expected.expected_taskbar_state = ABS_ALWAYSONTOP;
  {
    std::wstring rpath = recovery_file_path ();
    HANDLE rf = !rpath.empty ()
                    ? CreateFileW (rpath.c_str (), GENERIC_READ, FILE_SHARE_READ,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                   nullptr)
                    : INVALID_HANDLE_VALUE;
    if (rf != INVALID_HANDLE_VALUE) {
      LARGE_INTEGER sz{};
      if (GetFileSizeEx (rf, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 65536) {
        std::string raw (static_cast<size_t> (sz.QuadPart), '\0');
        DWORD rbytes = 0;
        if (ReadFile (rf, raw.data (), static_cast<DWORD> (sz.QuadPart),
                      &rbytes, nullptr)) {
          raw.resize (rbytes);
          winome::RecoverySnapshot rsnap;
          if (winome::parse_recovery_snapshot (raw, &rsnap) && rsnap.valid) {
            expected.expected_taskbar_state = rsnap.taskbar_state;
            expected.primary_monitor = rsnap.primary_work;
            expected.extra_monitors = rsnap.extra_works;
          }
        }
      }
      CloseHandle (rf);
    }
  }

  // Always restore workarea & native taskbar FIRST before showing any UI.
  // Brief settle wait so the OS finishes destroying the crashed process's
  // self-hosted Shell_TrayWnd before --watchdog sends ABM_SETSTATE to Explorer.
  Sleep (80);
  if (pid != 0 && is_replacement_shell_running ())
    return 0;
  bool had_parked_ws = false;
  const bool restored =
      apply_recovery_keep_or_clear (true, true, &had_parked_ws, false);
  if (had_parked_ws) {
    winome::explorer_worker_init ();
    winome::ws::rescue_parked_windows_on_recovery ();
    winome::vd::shutdown ();
    winome::explorer_worker_shutdown ();
  }
  if (!show_ui) {
    clear_crash_state_file ();
    return 0;
  }

  // Brief settle after restoration so the post-crash native UI audit reflects
  // Explorer's updated taskbar/workarea state accurately.
  Sleep (250);
  const winome::NativeUiAuditReport audit =
      winome::probe_windows_native_ui_audit (expected, zh);

  winome::CrashState st;
  {
    std::wstring cpath = crash_state_file_path ();
    if (!cpath.empty ()) {
      HANDLE f = CreateFileW (cpath.c_str (), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
      if (f != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz{};
        if (GetFileSizeEx (f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 65536) {
          std::string raw (static_cast<size_t> (sz.QuadPart), '\0');
          DWORD rbytes = 0;
          if (ReadFile (f, raw.data (), static_cast<DWORD> (sz.QuadPart),
                        &rbytes, nullptr)) {
            raw.resize (rbytes);
            winome::parse_crash_state (raw, &st);
          }
        }
        CloseHandle (f);
      }
      clear_crash_state_file ();
    }
  }

  if (st.reason.empty ()) {
    st.reason = zh ? "进程被外部强行终止或未捕获异常退出"
                   : "Process terminated unexpectedly or was killed externally";
  }
  if (st.exit_code == 0 && exit_code != 0)
    st.exit_code = exit_code;
  if (st.pid == 0)
    st.pid = pid;
  st.taskbar_restored = restored && audit.all_ok ();
  st.log_tail = winome::read_log_tail_utf8 (g_log_file_path, 3500);

  WatchdogUiContext ui_ctx{expected, zh};
  winome::CrashRecoveryDialogInput input;
  input.mode = winome::RecoveryDialogMode::CrashRecovery;
  input.state = std::move (st);
  input.initial_audit = audit;
  input.data_dir = winome::app_data_dir ();
  input.zh = zh;
  input.on_restore_now = watchdog_restore_callback;
  input.on_recheck_audit = watchdog_audit_callback;
  input.user_data = &ui_ctx;

  const auto action = winome::show_crash_recovery_dialog (input);
  if (action == winome::CrashDialogAction::RestartSafeMode)
    spawn_self_with_args (L"--safe-mode");
  else if (action == winome::CrashDialogAction::RestartNormal)
    spawn_self_with_args (nullptr);

  return 0;
}

int
main (int argc, char **argv)
{
  const gint64 proc_t0 = g_get_monotonic_time ();
  winome::perf_mark_process_start ();

  // Parse headless / recovery / watchdog flags first.
  bool no_crash_ui = false;
  bool no_elevate = false;
  DWORD wait_prev_pid = 0;
  for (int i = 1; i < argc; ++i) {
    const std::string flag (argv[i]);
    if (flag == "--no-crash-ui")
      no_crash_ui = true;
    else if (flag == "--no-elevate")
      no_elevate = true;
    else if (flag == "--safe-mode")
      winome::set_safe_mode (true);
    else if (flag == "--after-pid" && i + 1 < argc)
      wait_prev_pid = static_cast<DWORD> (std::strtoul (argv[i + 1], nullptr, 10));
  }
  if (wait_prev_pid != 0) {
    HANDLE prev = OpenProcess (SYNCHRONIZE, FALSE, wait_prev_pid);
    if (prev != nullptr) {
      WaitForSingleObject (prev, 5000);
      CloseHandle (prev);
    }
  }

  for (int i = 1; i < argc; ++i) {
    if (std::string (argv[i]) == "--restore") {
      winome::set_process_dpi_aware ();
      init_crash_paths ();
      // If a running WINOME instance is active, ask it to quit cleanly first
      // so its NativeTaskbar keeper thread does not immediately re-hide the
      // taskbar right after --restore brings it back.
      if (HWND existing = FindWindowW (kControlWindowClass, nullptr)) {
        DWORD owner_pid = 0;
        GetWindowThreadProcessId (existing, &owner_pid);
        PostMessageW (existing, WINOME_CMD_QUIT, 0, 0);
        if (owner_pid != 0 && owner_pid != GetCurrentProcessId ()) {
          HANDLE hp = OpenProcess (SYNCHRONIZE, FALSE, owner_pid);
          if (hp != nullptr) {
            WaitForSingleObject (hp, 3500);
            CloseHandle (hp);
          } else {
            Sleep (400);
          }
        }
      }
      bool had_parked = false;
      apply_and_clear_recovery (true, &had_parked, true);
      if (had_parked) {
        winome::explorer_worker_init ();
        winome::ws::rescue_parked_windows_on_recovery ();
        winome::vd::shutdown ();
        winome::explorer_worker_shutdown ();
      }
      clear_crash_state_file ();
      return 0;
    }
    if (std::string (argv[i]) == "--verify-ui") {
      winome::set_process_dpi_aware ();
      init_crash_paths ();
      (void)winome::get_config ();
      const bool zh = winome::is_zh ();
      winome::ExitVerifySnapshot expected;
      expected.valid = true;
      expected.taskbar_managed = true;
      expected.expected_taskbar_state = ABS_ALWAYSONTOP;
      WatchdogUiContext ui_ctx{expected, zh};
      winome::CrashState st;
      st.reason = zh ? "手动触发 Windows 原生界面核验"
                     : "Manual Windows Native UI verification";
      st.pid = GetCurrentProcessId ();
      st.log_tail = winome::read_log_tail_utf8 (g_log_file_path, 2500);
      winome::CrashRecoveryDialogInput input;
      input.mode = winome::RecoveryDialogMode::PostExitVerify;
      input.state = std::move (st);
      input.initial_audit = winome::probe_windows_native_ui_audit (expected, zh);
      input.data_dir = winome::app_data_dir ();
      input.zh = zh;
      input.on_restore_now = watchdog_restore_callback;
      input.on_recheck_audit = watchdog_audit_callback;
      input.user_data = &ui_ctx;
      const auto action = winome::show_crash_recovery_dialog (input);
      if (action == winome::CrashDialogAction::RestartSafeMode)
        spawn_self_with_args (L"--safe-mode");
      else if (action == winome::CrashDialogAction::RestartNormal)
        spawn_self_with_args (nullptr);
      return 0;
    }
    if (std::string (argv[i]) == "--watchdog" && i + 1 < argc) {
      DWORD pid = static_cast<DWORD> (std::strtoul (argv[i + 1], nullptr, 10));
      return run_watchdog_mode (pid, !no_crash_ui);
    }
    if (std::string (argv[i]) == "--run-dialog") {
      DWORD shell_pid = 0;
      bool open_now = false;
      for (int j = 1; j < argc; ++j) {
        const std::string a (argv[j]);
        if (a == "--shell-pid" && j + 1 < argc)
          shell_pid = static_cast<DWORD> (std::strtoul (argv[j + 1], nullptr, 10));
        else if (a == "--open")
          open_now = true;
      }
      init_crash_paths ();
      return winome::run_standalone_run_dialog_main (
          shell_pid, open_now, winome::is_safe_mode (), +[] () {
            apply_and_clear_recovery (true, nullptr, true);
            winome::restore_suppressed_shell_windows ();
          });
    }
    if (std::string (argv[i]) == "--crash-ui") {
      return run_watchdog_mode (0, true);
    }
    if (std::string (argv[i]) == "--version" || std::string (argv[i]) == "-V") {
      if (GetFileType (GetStdHandle (STD_OUTPUT_HANDLE)) == FILE_TYPE_UNKNOWN &&
          AttachConsole (ATTACH_PARENT_PROCESS)) {
        std::freopen ("CONOUT$", "w", stdout);
      }
      std::printf ("%s\n", WINOME_VERSION);
      std::fflush (stdout);
      return 0;
    }
    if (std::string (argv[i]) == "--status") {
      if (GetFileType (GetStdHandle (STD_OUTPUT_HANDLE)) == FILE_TYPE_UNKNOWN &&
          AttachConsole (ATTACH_PARENT_PROCESS)) {
        std::freopen ("CONOUT$", "w", stdout);
      }
      std::string resp;
      if (winome::ipc_query_running_shell ("{\"cmd\":\"status\"}", &resp)) {
        std::fwrite (resp.data (), 1, resp.size (), stdout);
        std::fputc ('\n', stdout);
        std::fflush (stdout);
        return 0;
      }
      std::printf ("{\"ok\":false,\"error\":\"not_running\"}\n");
      std::fflush (stdout);
      return 1;
    }
  }

  // Forward single-instance CLI commands to an already-running WINOME shell.
  bool want_overview = false;
  bool no_overview = false;
  bool want_settings = false;
  UINT remote_cmd = 0;
  for (int i = 1; i < argc; ++i) {
    std::string arg (argv[i]);
    if (arg == "--show-overview") {
      remote_cmd = WINOME_CMD_SHOW_OVERVIEW;
      want_overview = true;
    } else if (arg == "--no-overview") {
      no_overview = true;
    } else if (arg == "--reload") {
      remote_cmd = WINOME_CMD_RELOAD_CONFIG;
    } else if (arg == "--quit") {
      remote_cmd = WINOME_CMD_QUIT;
    } else if (arg == "--settings") {
      remote_cmd = WINOME_CMD_OPEN_SETTINGS;
      want_settings = true;
    }
  }
  if (remote_cmd != 0) {
    HWND ctrl = FindWindowW (kControlWindowClass, nullptr);
    if (ctrl != nullptr) {
      PostMessageW (ctrl, remote_cmd, 0, 0);
      return 0;
    }
    if (remote_cmd == WINOME_CMD_RELOAD_CONFIG || remote_cmd == WINOME_CMD_QUIT)
      return 0;
  }
  g_open_settings_on_start = want_settings;

  // Check if a shell instance is already alive before prompting for UAC, so a
  // second non-elevated launch exits silently instead of triggering UAC.
  SetLastError (ERROR_SUCCESS);
  if (HANDLE existing_mutex = OpenMutexW (
          SYNCHRONIZE, FALSE, L"Local\\WINOME_Shell_SingleInstance")) {
    CloseHandle (existing_mutex);
    return 0;
  } else if (GetLastError () == ERROR_ACCESS_DENIED &&
             FindWindowW (kControlWindowClass, nullptr) != nullptr) {
    return 0;
  }

  // Load user configuration before self-elevation & subsystem initialization.
  const auto &boot_cfg = winome::get_config ();
  g_open_overview_on_start = winome::should_open_overview_on_startup (
      boot_cfg.start_in_overview,
      want_overview,
      no_overview,
      want_settings,
      wait_prev_pid != 0);

  bool auto_elevate_failed = false;
  DWORD auto_elevate_err = ERROR_SUCCESS;
  if (winome::should_attempt_auto_elevate (winome::get_config ().auto_elevate,
                                           winome::is_process_elevated (),
                                           no_elevate)) {
    wchar_t exe_path[MAX_PATH] = {};
    const DWORD exe_len = GetModuleFileNameW (nullptr, exe_path, MAX_PATH);
    if (exe_len > 0 && exe_len < MAX_PATH) {
      std::wstring exe_dir (exe_path);
      const size_t slash = exe_dir.find_last_of (L"\\/");
      if (slash != std::wstring::npos)
        exe_dir.resize (slash);
      else
        exe_dir.clear ();

      std::vector<std::wstring> orig_args;
      int wargc = 0;
      if (LPWSTR *wargv = CommandLineToArgvW (GetCommandLineW (), &wargc)) {
        for (int i = 1; i < wargc; ++i)
          orig_args.emplace_back (wargv[i]);
        LocalFree (wargv);
      }
      const std::wstring params = winome::build_elevated_relaunch_args (orig_args);
      SHELLEXECUTEINFOW sei {};
      sei.cbSize = sizeof (sei);
      sei.fMask = SEE_MASK_NOASYNC;
      sei.lpVerb = L"runas";
      sei.lpFile = exe_path;
      sei.lpParameters = params.empty () ? nullptr : params.c_str ();
      sei.lpDirectory = exe_dir.empty () ? nullptr : exe_dir.c_str ();
      sei.nShow = SW_SHOWNORMAL;
      if (ShellExecuteExW (&sei))
        return 0;
      auto_elevate_failed = true;
      auto_elevate_err = GetLastError ();
    }
  }

  // Single-instance guard so two shell panels do not fight over the taskbar.
  HANDLE instance_mutex = CreateMutexW (nullptr, TRUE,
                                        L"Local\\WINOME_Shell_SingleInstance");
  if (instance_mutex == nullptr &&
      GetLastError () == ERROR_ACCESS_DENIED &&
      FindWindowW (kControlWindowClass, nullptr) != nullptr) {
    return 0;
  }
  if (instance_mutex != nullptr && GetLastError () == ERROR_ALREADY_EXISTS) {
    CloseHandle (instance_mutex);
    return 0;
  }

  // Route stdout/stderr to a log file first: this process is a GUI app and
  // must never pop a console window.
  init_crash_paths ();
  setup_log_file ();
  winome::debug_install_log_capture ();
  std::printf ("[boot] winome version=%s\n", WINOME_VERSION);
  if (auto_elevate_failed) {
    std::printf ("[init] auto-elevate declined/failed (gle=%lu); continuing non-elevated\n",
                 static_cast<unsigned long> (auto_elevate_err));
  }

  // Recover taskbar and work area if a prior session terminated abnormally.
  const gint64 rec_t0 = g_get_monotonic_time ();
  if (has_recovery_file ())
    apply_and_clear_recovery (true, &g_pending_parked_ws_rescue, false);
  clear_crash_state_file ();
  winome::perf_record_phase_ms (
      "recovery", (g_get_monotonic_time () - rec_t0) / 1000.0);

  SetUnhandledExceptionFilter (unhandled_exception_filter);
  SetConsoleCtrlHandler (console_ctrl_handler, TRUE);
  std::set_terminate (on_cpp_terminate);
  std::signal (SIGABRT, on_crt_signal);
  std::signal (SIGSEGV, on_crt_signal);
  std::signal (SIGILL, on_crt_signal);
  std::signal (SIGFPE, on_crt_signal);
  g_log_set_default_handler (on_glib_log, nullptr);
  g_log_set_handler (
      "Pango",
      static_cast<GLogLevelFlags> (G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_WARNING),
      on_glib_log, nullptr);

  // Snapshot the clean work area before hiding the taskbar so watchdog can
  // recover even if the process exits before on_activate completes.
  RECT initial_work {};
  const bool have_initial_work =
      SystemParametersInfoW (SPI_GETWORKAREA, 0, &initial_work, 0) != FALSE;
  if (have_initial_work)
    save_recovery_workarea (initial_work);

  clear_exit_verify_file ();
  spawn_watchdog ();

  // Initialize Windows integration before creating the GTK app.
  winome::set_process_dpi_aware ();
  winome::enable_privilege (L"SeTcbPrivilege");
  winome::NativeTaskbar::hide ();
  // Re-save recovery snapshot now that NativeTaskbar::original_state() has
  // captured the user's pre-WINOME taskbar auto-hide setting.
  if (have_initial_work)
    save_recovery_workarea (initial_work);
  winome::start_win_event_hook ();
  winome::set_panic_exit_callback (+[] () {
    g_idle_add (idle_quit_app, nullptr);
  });
  winome::start_overview_trigger ();

  // Spawn all 3 out-of-process worker domains EARLY (before fontconfig + GTK4
  // + panel creation) so Virtual Desktop COM probing, Start Menu app indexing,
  // and system telemetry warm up completely in parallel with shell UI boot.
  winome::system_worker_init ();
  winome::explorer_worker_init ();
  winome::media_worker_init ();

  // GTK 4.22+ on Win32 selects GskGLRenderer when DirectComposition is enabled
  // without GSK_RENDERER. GskGLRenderer (and GskVulkanRenderer) use
  // CreateSurfaceFromHwnd on auxiliary GdkWin32GL HWNDs without per-pixel alpha,
  // producing opaque black rectangles around rounded windows (popovers,
  // toasts, OSD, overview chrome), cold-open shader stalls (~566ms), and GL
  // child HWND glitches. GskCairoRenderer with DirectComposition enabled uses
  // DXGI CreateSwapChainForComposition with DXGI_ALPHA_MODE_PREMULTIPLIED and
  // holds 60fps with cached Cairo surfaces while respecting explicit overrides.
  //
  // Workaround for GTK 4.22.4 gdkcairocontext-win32.c:285: after ResizeBuffers()
  // (e.g. expanding an inline QuickToggleMenu or resizing Overview Chrome),
  // DXGI requires DirtyRectsCount == 0 on the next Present1(). GTK's Cairo
  // context only clears dirty rects when painted covers the whole surface, so
  // partial gsk_render_node_diff updates trigger permanent DXGI_ERROR_INVALID_CALL
  // (-2005270527) freezes. Enabling GSK_DEBUG=full-redraw skips partial diffing
  // so every frame presents the full surface cleanly.
  //
  // DirectComposition must be enabled explicitly, and *how* to enable it changed:
  //
  //   GTK <= 4.22 : GDK_WIN32_FORCE_DCOMP=1
  //   GTK >= 4.24 : GDK_DEBUG=dcomp   (MR !9593 / 914cb8dc made DComp opt-in
  //                                    and removed GDK_WIN32_FORCE_DCOMP)
  //
  // Setting only the old variable on 4.24+ fails silently: the process still
  // starts, but DComp is never created, GL/Vulkan cannot attach ("requires
  // Direct Composition"), GSK falls back to Cairo on the non-composited path,
  // and frame pacing collapses (measured: 45% dropped frames vs 0.2% with DComp
  // actually on). Neither variable is recognised by the other branch, so set
  // both; each version ignores the one it does not know.
  const std::string gdk_dbg = winome::merge_gdk_debug_dcomp (
      g_getenv ("GDK_DEBUG"), g_getenv ("GDK_WIN32_FORCE_DCOMP"));
  if (!gdk_dbg.empty ())
    g_setenv ("GDK_DEBUG", gdk_dbg.c_str (), TRUE);
  if (g_getenv ("GDK_WIN32_FORCE_DCOMP") == nullptr)
    g_setenv ("GDK_WIN32_FORCE_DCOMP", "1", FALSE);
  if (g_getenv ("GSK_RENDERER") == nullptr)
    g_setenv ("GSK_RENDERER", "cairo", FALSE);
  const char *allow_partial = g_getenv ("WINOME_ALLOW_PARTIAL_REDRAW");
  if (allow_partial == nullptr || std::strcmp (allow_partial, "1") != 0) {
    const std::string gsk_dbg = winome::merge_gsk_debug_full_redraw (
        g_getenv ("GSK_DEBUG"), g_getenv ("GSK_RENDERER"),
        g_getenv ("GDK_WIN32_FORCE_DCOMP"), g_getenv ("GDK_DEBUG"));
    if (!gsk_dbg.empty ())
      g_setenv ("GSK_DEBUG", gsk_dbg.c_str (), TRUE);
  }

  if (g_getenv ("GTK_A11Y") == nullptr)
    g_setenv ("GTK_A11Y", "none", FALSE);
  // Prevent GLib/GIO from autolaunching a High-IL gdbus.exe session daemon on
  // Windows (which can deadlock Medium-IL GTK4/Adwaita apps such as
  // winome-settings.exe inside libgio's WaitForMultipleObjectsEx).
  if (g_getenv ("DBUS_SESSION_BUS_ADDRESS") == nullptr)
    g_setenv ("DBUS_SESSION_BUS_ADDRESS", "disabled:", FALSE);
  if (g_getenv ("ADW_DISABLE_PORTAL") == nullptr)
    g_setenv ("ADW_DISABLE_PORTAL", "1", FALSE);
  if (g_getenv ("GTK_USE_PORTAL") == nullptr)
    g_setenv ("GTK_USE_PORTAL", "0", FALSE);

  // Install our isolated FreeType/Fontconfig PangoFontMap as the default
  // BEFORE g_application_run() -> gtk_init(), so GTK4 does not initialize the
  // default PangoCairoWin32FontMap (which crawls C:\Windows\Fonts, adding ~5s
  // and ~300-430MB to startup).
  (void)winome::bundled_font_map ();

  // Disable XDG desktop portals before GTK4 initializes: on Windows (GTK 4.18+),
  // portal probing invokes g_bus_get_sync() -> gdbus.exe autolaunch, which fails
  // under High IL and can stall gtk_init by 12-16 seconds.
#if GTK_CHECK_VERSION(4, 18, 0)
  gtk_disable_portals ();
#endif

  // Pass null application_id with G_APPLICATION_NON_UNIQUE to skip GLib's
  // Win32 GDBus autolaunch (gdbus.exe fails under High IL and stalls gtk_init
  // by ~2s); Local\WINOME_Shell_SingleInstance already enforces single instance.
  GtkApplication *app = gtk_application_new (nullptr, G_APPLICATION_NON_UNIQUE);

  g_signal_connect (app, "activate",
                    G_CALLBACK (on_activate), NULL);
  g_signal_connect (app, "shutdown",
                    G_CALLBACK (on_shutdown), NULL);

  g_startup_gtk_run_t0_us = g_get_monotonic_time ();
  winome::perf_record_phase_ms (
      "pre_gtk", (g_startup_gtk_run_t0_us - proc_t0) / 1000.0);
  int status = g_application_run (G_APPLICATION (app), 1, argv);

  // Idempotent safety teardown if the app exited before on_shutdown ran.
  winome::media_worker_shutdown ();
  winome::explorer_worker_shutdown ();
  winome::system_worker_shutdown ();

  g_object_unref (app);
  if (instance_mutex != nullptr)
    CloseHandle (instance_mutex);

  return status;
}
