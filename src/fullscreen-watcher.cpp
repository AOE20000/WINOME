// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Event-driven per-monitor fullscreen detection & lock-screen panel hiding.

#include "fullscreen-watcher.h"
#include "appbar-worker.h"
#include "config.h"
#include "host-utils.h"
#include "hot-corner.h"
#include "monitor-manager.h"
#include "native-taskbar.h"
#include "overview-trigger.h"
#include "overview.h"
#include "perf-metrics.h"
#include "plugin-host.h"
#include "shell-layer-manager.h"
#include "shell-panel.h"
#include "win32-string.h"

#include <windows.h>
#include <dwmapi.h>
#include <glib.h>

#ifndef EVENT_OBJECT_CLOAKED
#define EVENT_OBJECT_CLOAKED 0x8017
#endif
#ifndef EVENT_OBJECT_UNCLOAKED
#define EVENT_OBJECT_UNCLOAKED 0x8018
#endif
#ifndef SM_CXPADDEDBORDER
#define SM_CXPADDEDBORDER 92
#endif
#ifndef WPF_ASYNCWINDOWPLACEMENT
#define WPF_ASYNCWINDOWPLACEMENT 0x0004
#endif
#ifndef SW_SHOWNA
#define SW_SHOWNA 8
#endif

#include <algorithm>
#include <atomic>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace winome {
namespace {

struct PanelTrackEntry {
  HWND hwnd = nullptr;
  bool is_primary = false;
  bool hidden = false;
  HWND tracked_fs_hwnd = nullptr;
  FullscreenHysteresisTracker hysteresis{80};
};

std::vector<PanelTrackEntry> g_panels;
bool g_session_locked = false;
guint g_tick_source = 0;
HWINEVENTHOOK g_fg_hook = nullptr;
HWINEVENTHOOK g_state_hook = nullptr;
HWINEVENTHOOK g_movesize_hook = nullptr;
HWINEVENTHOOK g_hide_hook = nullptr;
HWINEVENTHOOK g_cloak_hook = nullptr;
HWINEVENTHOOK g_focus_hook = nullptr;

// Dedicated background thread for EVENT_OBJECT_LOCATIONCHANGE so 500-1000Hz
// OBJID_CURSOR mouse-move events from Windows never enter or starve the GTK
// main UI thread's Win32 message queue during hot-corner / Overview animations.
std::thread g_loc_thread;
std::atomic<DWORD> g_loc_tid{0};
std::atomic<bool> g_loc_stopping{false};
std::atomic<bool> g_loc_idle_queued{false};
std::atomic<HWND> g_loc_pending_hwnd{nullptr};
std::atomic<bool> g_loc_has_tracked_fs{false};

struct CachedPidName {
  std::wstring base;
  int64_t checked_us = 0;
};
std::unordered_map<DWORD, CachedPidName> g_pid_name_cache;

std::string fw_wide_to_utf8(const std::wstring& w) {
  return winome::wide_to_utf8(w);
}

std::string resolve_process_basename_utf8(DWORD pid) {
  if (pid == 0)
    return {};
  const gint64 now_us = g_get_monotonic_time();
  auto it = g_pid_name_cache.find(pid);
  if (it != g_pid_name_cache.end() &&
      (now_us - it->second.checked_us) < 10LL * 1000 * 1000) {
    return fw_wide_to_utf8(it->second.base);
  }
  std::wstring base;
  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (proc != nullptr) {
    wchar_t path[MAX_PATH * 2] = {};
    DWORD len = MAX_PATH * 2;
    if (QueryFullProcessImageNameW(proc, 0, path, &len) != 0) {
      std::wstring full(path, len);
      const size_t sep = full.find_last_of(L'\\');
      base = (sep != std::wstring::npos) ? full.substr(sep + 1) : full;
    }
    CloseHandle(proc);
  }
  if (g_pid_name_cache.size() >= 128)
    g_pid_name_cache.clear();
  g_pid_name_cache[pid] = CachedPidName{base, now_us};
  return fw_wide_to_utf8(base);
}

guint g_fg_plugin_emit_timer = 0;
HWND g_last_emitted_fg_hwnd = nullptr;
std::string g_last_emitted_fg_title;
bool g_last_emitted_fg_max = false;

gboolean fg_plugin_emit_cb(gpointer G_GNUC_UNUSED) {
  g_fg_plugin_emit_timer = 0;
  if (!plugin_host_has_window_read_subscribers())
    return G_SOURCE_REMOVE;
  HWND fg = GetForegroundWindow();
  if (fg == nullptr || !IsWindow(fg))
    return G_SOURCE_REMOVE;
  DWORD pid = 0;
  GetWindowThreadProcessId(fg, &pid);
  if (pid == 0 || pid == GetCurrentProcessId())
    return G_SOURCE_REMOVE;
  wchar_t cls[128] = {};
  const int cls_len = GetClassNameW(fg, cls, 128);
  wchar_t title_w[256] = {};
  const int title_len = GetWindowTextW(fg, title_w, 256);
  const std::string class_u8 =
      (cls_len > 0) ? fw_wide_to_utf8(std::wstring(cls, cls_len)) : std::string();
  const std::string title_u8 =
      (title_len > 0) ? fw_wide_to_utf8(std::wstring(title_w, title_len)) : std::string();
  const bool maximized = IsZoomed(fg) != FALSE;
  if (fg == g_last_emitted_fg_hwnd && title_u8 == g_last_emitted_fg_title &&
      maximized == g_last_emitted_fg_max) {
    return G_SOURCE_REMOVE;
  }
  g_last_emitted_fg_hwnd = fg;
  g_last_emitted_fg_title = title_u8;
  g_last_emitted_fg_max = maximized;
  const std::string proc_u8 = resolve_process_basename_utf8(pid);
  plugin_host_emit_foreground_changed(
      reinterpret_cast<uintptr_t>(fg), static_cast<uint32_t>(pid), proc_u8,
      class_u8, title_u8, maximized);
  return G_SOURCE_REMOVE;
}

void schedule_fg_plugin_emit() {
  if (!plugin_host_has_window_read_subscribers())
    return;
  if (g_fg_plugin_emit_timer != 0)
    g_source_remove(g_fg_plugin_emit_timer);
  g_fg_plugin_emit_timer = g_timeout_add(80, fg_plugin_emit_cb, nullptr);
}

bool g_has_emitted_fs_state = false;
bool g_last_emitted_fs_active = false;
bool g_last_emitted_fs_quiet = false;
std::string g_last_emitted_fs_proc;

bool belongs_to_process_pid(DWORD pid, const wchar_t* name) {
  if (pid == 0)
    return false;

  const int64_t now_us = g_get_monotonic_time();
  auto it = g_pid_name_cache.find(pid);
  if (it != g_pid_name_cache.end() &&
      (now_us - it->second.checked_us) < 10LL * 1000 * 1000) {
    return _wcsicmp(it->second.base.c_str(), name) == 0;
  }

  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  std::wstring base;
  if (process != nullptr) {
    wchar_t path[MAX_PATH] = {0};
    DWORD len = MAX_PATH;
    if (QueryFullProcessImageNameW(process, 0, path, &len) != 0) {
      std::wstring full(path, len);
      size_t sep = full.find_last_of(L'\\');
      base = (sep != std::wstring::npos) ? full.substr(sep + 1) : full;
    }
    CloseHandle(process);
  }
  if (g_pid_name_cache.size() >= 128)
    g_pid_name_cache.clear();
  g_pid_name_cache[pid] = CachedPidName{base, now_us};
  return !base.empty() && _wcsicmp(base.c_str(), name) == 0;
}

volatile LONG g_expected_panel_height = 32;
WorkareaAssertGuard g_workarea_guard;
MaximizedRefitGuard g_refit_guard;
uint64_t g_last_seen_autohide_epoch = 0;
bool g_bg_fs_defer_logged = false;
bool g_appbar_needs_sync = true;
std::vector<AppBarBandTarget> g_last_appbar_targets;
int64_t g_last_display_change_ms = 0;
guint g_workarea_retry_id = 0;
guint g_workarea_settle_eval_id = 0;
guint g_workarea_drift_tick_source = 0;
guint g_unhide_debounce_id = 0;
guint g_hide_debounce_id = 0;
guint g_drag_trailing_eval_id = 0;
int64_t g_drag_trailing_deadline_us = 0;
guint g_location_eval_id = 0;
guint g_fg_refit_trailing_id = 0;
int64_t g_fg_refit_trailing_deadline_us = 0;
guint g_show_desktop_recheck_fast_id = 0;
guint g_show_desktop_recheck_slow_id = 0;

bool is_window_arranged_win32(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  using IsWindowArrangedFn = BOOL(WINAPI*)(HWND);
  static bool probed = false;
  static IsWindowArrangedFn fn = nullptr;
  if (!probed) {
    probed = true;
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32 != nullptr) {
      fn = reinterpret_cast<IsWindowArrangedFn>(
          reinterpret_cast<void*>(GetProcAddress(user32, "IsWindowArranged")));
    }
  }
  return fn != nullptr && fn(hwnd) != FALSE;
}

bool is_in_move_size();

bool is_pointer_drag_in_progress() {
  return is_in_move_size() || (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
}

int64_t monotonic_ms() {
  return g_get_monotonic_time() / 1000;
}

bool get_window_frame_bounds(HWND hwnd, RECT* out) {
  if (hwnd == nullptr || out == nullptr)
    return false;
  RECT dwm_rc{};
  if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                      &dwm_rc, sizeof(dwm_rc))) &&
      dwm_rc.right > dwm_rc.left && dwm_rc.bottom > dwm_rc.top) {
    *out = dwm_rc;
    return true;
  }
  return GetWindowRect(hwnd, out) != FALSE;
}

bool is_in_move_size() {
  GUITHREADINFO gti{};
  gti.cbSize = sizeof(gti);
  return GetGUIThreadInfo(0, &gti) != FALSE && (gti.flags & GUI_INMOVESIZE) != 0;
}

bool is_window_cloaked(HWND hwnd) {
  BOOL cloaked = FALSE;
  return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED,
                                         &cloaked, sizeof(cloaked))) &&
         cloaked != FALSE;
}

bool is_desktop_shell_class(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  wchar_t cls[64] = {0};
  if (GetClassNameW(hwnd, cls, 64) <= 0)
    return false;
  return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0;
}

bool is_desktop_or_taskbar_focus_hwnd(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  wchar_t cls[64] = {0};
  if (GetClassNameW(hwnd, cls, 64) <= 0)
    return false;
  return is_desktop_or_taskbar_focus_class(cls);
}

bool is_own_shell_window(HWND hwnd, DWORD pid) {
  if (hwnd == nullptr || pid == 0 || pid != GetCurrentProcessId())
    return false;
  wchar_t cls[64] = {0};
  if (GetClassNameW(hwnd, cls, 64) <= 0)
    return false;
  return is_winome_shell_window_class(cls);
}

bool is_raised_desktop_view_window(HWND hwnd) {
  return is_desktop_shell_class(hwnd) &&
         FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr;
}

bool is_desktop_raised_above_window(HWND tracked) {
  if (tracked == nullptr || !IsWindow(tracked))
    return false;
  for (HWND prev = GetWindow(tracked, GW_HWNDPREV); prev != nullptr;
       prev = GetWindow(prev, GW_HWNDPREV)) {
    if (!IsWindowVisible(prev) || IsIconic(prev) || is_window_cloaked(prev))
      continue;
    if (is_raised_desktop_view_window(prev))
      return true;
  }
  return false;
}

bool is_tracked_fullscreen_hwnd(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  for (const auto& entry : g_panels) {
    if (entry.tracked_fs_hwnd == hwnd)
      return true;
  }
  return false;
}

bool primary_panel_hidden_or_hiding() {
  for (const auto& entry : g_panels) {
    if (entry.is_primary)
      return entry.hidden || entry.hysteresis.pending_hide_deadline_ms >= 0;
  }
  return false;
}

bool any_panel_currently_hidden() {
  for (const auto& entry : g_panels) {
    if (entry.hidden)
      return true;
  }
  return false;
}

bool is_transient_overlay_window(HWND hwnd) {
  if (hwnd == nullptr)
    return true;
  if (is_desktop_shell_class(hwnd))
    return false;
  const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  if ((ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) != 0)
    return true;
  wchar_t cls[64] = {0};
  if (GetClassNameW(hwnd, cls, 64) > 0) {
    if (wcscmp(cls, L"IME") == 0 || wcscmp(cls, L"MSCTFIME UI") == 0 ||
        wcscmp(cls, L"tooltips_class32") == 0) {
      return true;
    }
  }
  return false;
}

bool is_same_process_popup_overlay(HWND hwnd, HWND root_target) {
  if (hwnd == nullptr || root_target == nullptr || !IsWindow(root_target))
    return false;
  DWORD pid_h = 0, pid_r = 0;
  GetWindowThreadProcessId(hwnd, &pid_h);
  GetWindowThreadProcessId(root_target, &pid_r);
  if (pid_h == 0 || pid_h != pid_r)
    return false;
  const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  return (style & WS_POPUP) != 0 && (style & WS_THICKFRAME) == 0;
}

bool is_owned_by_window(HWND hwnd, HWND root_target) {
  if (hwnd == nullptr || root_target == nullptr || !IsWindow(root_target))
    return false;
  if (hwnd == root_target)
    return true;
  if (GetAncestor(hwnd, GA_ROOTOWNER) == root_target)
    return true;
  HWND cur = hwnd;
  for (int i = 0; i < 8 && cur != nullptr; ++i) {
    cur = GetWindow(cur, GW_OWNER);
    if (cur == root_target)
      return true;
  }
  return is_same_process_popup_overlay(hwnd, root_target);
}

bool covers_monitor(HWND hwnd, HMONITOR* out_mon) {
  RECT r{};
  if (!get_window_frame_bounds(hwnd, &r))
    return false;

  HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (mon == nullptr || !GetMonitorInfoW(mon, &mi))
    return false;

  const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  const bool has_frame = has_standard_maximized_frame_style(style);
  const bool suppress_zoomed = g_workarea_guard.in_settle_grace(monotonic_ms());
  const bool full = is_fullscreen_bounds_for_monitor(
      r, mi.rcMonitor, mi.rcWork, IsZoomed(hwnd) != FALSE, 2, has_frame,
      suppress_zoomed);
  if (full && out_mon != nullptr)
    *out_mon = mon;
  return full;
}

bool is_tracked_fullscreen_still_active(HWND tracked, HMONITOR mon) {
  if (tracked == nullptr || mon == nullptr || !IsWindow(tracked))
    return false;
  if (!IsWindowVisible(tracked) || IsIconic(tracked) || is_window_cloaked(tracked))
    return false;
  HMONITOR cur_mon = nullptr;
  if (!covers_monitor(tracked, &cur_mon) || cur_mon != mon)
    return false;

  // Verify no unrelated non-transient app window sits above @tracked on @mon.
  const DWORD self_pid = GetCurrentProcessId();
  for (HWND prev = GetWindow(tracked, GW_HWNDPREV); prev != nullptr;
       prev = GetWindow(prev, GW_HWNDPREV)) {
    if (!IsWindowVisible(prev) || IsIconic(prev) || is_window_cloaked(prev))
      continue;
    if (is_raised_desktop_view_window(prev))
      return false;
    wchar_t prev_cls[64] = {0};
    const bool sys_overlay =
        GetClassNameW(prev, prev_cls, 64) > 0 &&
        is_system_zorder_overlay_class(prev_cls);
    DWORD pid = 0;
    GetWindowThreadProcessId(prev, &pid);
    if (pid == self_pid || sys_overlay || is_owned_by_window(prev, tracked) ||
        is_transient_overlay_window(prev) || is_desktop_shell_class(prev)) {
      continue;
    }
    RECT pr{};
    if (!GetWindowRect(prev, &pr) || (pr.right - pr.left) < 64 ||
        (pr.bottom - pr.top) < 64) {
      continue;
    }
    if (MonitorFromWindow(prev, MONITOR_DEFAULTTONULL) == mon)
      return false;
  }
  return true;
}

void safe_remove_source(guint* source_id) {
  if (source_id == nullptr || *source_id == 0)
    return;
  const guint id = *source_id;
  *source_id = 0;
  if (g_main_context_find_source_by_id(nullptr, id) != nullptr)
    g_source_remove(id);
}

void cancel_workarea_retry() {
  safe_remove_source(&g_workarea_retry_id);
}

void cancel_workarea_settle_eval() {
  safe_remove_source(&g_workarea_settle_eval_id);
}

void cancel_unhide_debounce() {
  safe_remove_source(&g_unhide_debounce_id);
}

void cancel_hide_debounce() {
  safe_remove_source(&g_hide_debounce_id);
}

void cancel_drag_trailing_eval() {
  safe_remove_source(&g_drag_trailing_eval_id);
  g_drag_trailing_deadline_us = 0;
}

void cancel_location_eval() {
  safe_remove_source(&g_location_eval_id);
}

void cancel_fg_refit_trailing() {
  safe_remove_source(&g_fg_refit_trailing_id);
  g_fg_refit_trailing_deadline_us = 0;
}

void cancel_show_desktop_rechecks() {
  safe_remove_source(&g_show_desktop_recheck_fast_id);
  safe_remove_source(&g_show_desktop_recheck_slow_id);
}

void reassert_primary_workarea_and_styles();

gboolean workarea_retry_cb(gpointer G_GNUC_UNUSED data) {
  g_workarea_retry_id = 0;
  if (!g_panels.empty())
    reassert_primary_workarea_and_styles();
  return G_SOURCE_REMOVE;
}

void schedule_workarea_retry(int delay_ms) {
  cancel_workarea_retry();
  g_workarea_retry_id = g_timeout_add(
      static_cast<guint>(std::max(50, delay_ms)), workarea_retry_cb, nullptr);
}

gboolean workarea_settle_eval_cb(gpointer G_GNUC_UNUSED data) {
  g_workarea_settle_eval_id = 0;
  evaluate_fullscreen_state();
  return G_SOURCE_REMOVE;
}

void schedule_workarea_settle_eval(int delay_ms) {
  cancel_workarea_settle_eval();
  g_workarea_settle_eval_id = g_timeout_add(
      static_cast<guint>(std::max(50, delay_ms)), workarea_settle_eval_cb,
      nullptr);
}

void schedule_unhide_debounce(int delay_ms);
void schedule_hide_debounce(int delay_ms);

gboolean unhide_debounce_cb(gpointer G_GNUC_UNUSED data) {
  g_unhide_debounce_id = 0;
  evaluate_fullscreen_state();
  return G_SOURCE_REMOVE;
}

void schedule_unhide_debounce(int delay_ms) {
  cancel_unhide_debounce();
  g_unhide_debounce_id = g_timeout_add(
      static_cast<guint>(std::max(20, delay_ms)), unhide_debounce_cb, nullptr);
}

gboolean hide_debounce_cb(gpointer G_GNUC_UNUSED data) {
  g_hide_debounce_id = 0;
  evaluate_fullscreen_state();
  return G_SOURCE_REMOVE;
}

void schedule_hide_debounce(int delay_ms) {
  cancel_hide_debounce();
  g_hide_debounce_id = g_timeout_add(
      static_cast<guint>(std::max(20, delay_ms)), hide_debounce_cb, nullptr);
}

gboolean drag_trailing_eval_cb(gpointer G_GNUC_UNUSED data) {
  const int64_t now_us = g_get_monotonic_time();
  if (now_us < g_drag_trailing_deadline_us) {
    const guint remain_ms = static_cast<guint>(
        std::max<int64_t>(20, (g_drag_trailing_deadline_us - now_us) / 1000));
    g_drag_trailing_eval_id = g_timeout_add(remain_ms, drag_trailing_eval_cb, nullptr);
    return G_SOURCE_REMOVE;
  }
  g_drag_trailing_eval_id = 0;
  evaluate_fullscreen_state();
  return G_SOURCE_REMOVE;
}

void schedule_drag_trailing_eval() {
  g_drag_trailing_deadline_us = g_get_monotonic_time() + 120LL * 1000;
  if (g_drag_trailing_eval_id == 0)
    g_drag_trailing_eval_id = g_timeout_add(120, drag_trailing_eval_cb, nullptr);
}

gboolean location_eval_cb(gpointer G_GNUC_UNUSED data) {
  g_location_eval_id = 0;
  evaluate_fullscreen_state();
  return G_SOURCE_REMOVE;
}

void schedule_location_eval() {
  if (g_location_eval_id == 0)
    g_location_eval_id = g_timeout_add(40, location_eval_cb, nullptr);
}

void refit_maximized_windows_for_monitor(HMONITOR target_mon,
                                         bool bypass_rate_limit,
                                         const RECT* prev_work);
bool is_overview_blocking_workarea();

gboolean fg_refit_trailing_cb(gpointer G_GNUC_UNUSED data) {
  const int64_t now_us = g_get_monotonic_time();
  if (now_us < g_fg_refit_trailing_deadline_us) {
    const guint remain_ms = static_cast<guint>(
        std::max<int64_t>(20, (g_fg_refit_trailing_deadline_us - now_us) / 1000));
    g_fg_refit_trailing_id =
        g_timeout_add(remain_ms, fg_refit_trailing_cb, nullptr);
    return G_SOURCE_REMOVE;
  }
  g_fg_refit_trailing_id = 0;
  if (g_session_locked || is_overview_blocking_workarea() ||
      is_pointer_drag_in_progress() || fullscreen_watcher_is_game_quiet_active()) {
    return G_SOURCE_REMOVE;
  }
  HWND fg = GetForegroundWindow();
  if (fg != nullptr && IsWindow(fg) && IsWindowVisible(fg) && !IsIconic(fg)) {
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid != 0 && pid != GetCurrentProcessId()) {
      HMONITOR mon = MonitorFromWindow(fg, MONITOR_DEFAULTTONULL);
      if (mon != nullptr && !panel_hidden_or_hiding_for_monitor(mon))
        refit_maximized_windows_for_monitor(mon, false, nullptr);
    }
  }
  return G_SOURCE_REMOVE;
}

void schedule_fg_refit_trailing() {
  g_fg_refit_trailing_deadline_us = g_get_monotonic_time() + 140LL * 1000;
  if (g_fg_refit_trailing_id == 0)
    g_fg_refit_trailing_id = g_timeout_add(140, fg_refit_trailing_cb, nullptr);
}

gboolean show_desktop_recheck_fast_cb(gpointer G_GNUC_UNUSED data) {
  g_show_desktop_recheck_fast_id = 0;
  evaluate_fullscreen_state();
  return G_SOURCE_REMOVE;
}

gboolean show_desktop_recheck_slow_cb(gpointer G_GNUC_UNUSED data) {
  g_show_desktop_recheck_slow_id = 0;
  evaluate_fullscreen_state();
  return G_SOURCE_REMOVE;
}

void schedule_show_desktop_recheck() {
  if (g_show_desktop_recheck_fast_id == 0)
    g_show_desktop_recheck_fast_id =
        g_timeout_add(25, show_desktop_recheck_fast_cb, nullptr);
  if (g_show_desktop_recheck_slow_id == 0)
    g_show_desktop_recheck_slow_id =
        g_timeout_add(120, show_desktop_recheck_slow_cb, nullptr);
}

bool strip_panel_resize_styles(HWND hwnd) {
  const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  const LONG_PTR stripped =
      style & ~static_cast<LONG_PTR>(WS_THICKFRAME | WS_MAXIMIZEBOX |
                                      WS_MINIMIZEBOX);
  if (stripped != style) {
    SetWindowLongPtrW(hwnd, GWL_STYLE, stripped);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                     SWP_FRAMECHANGED);
    return true;
  }
  return false;
}

constexpr const wchar_t* kPanelOrigProcProp = L"WINOME_PanelOrigWndProc";
guint g_panel_redraw_followup_id = 0;
guint g_anim_defer_fs_eval_id = 0;

void cancel_anim_deferred_fs_eval() {
  safe_remove_source(&g_anim_defer_fs_eval_id);
}

gboolean anim_deferred_fs_eval_cb(gpointer G_GNUC_UNUSED data) {
  if (winome::overview_is_animating())
    return G_SOURCE_CONTINUE;
  g_anim_defer_fs_eval_id = 0;
  evaluate_fullscreen_state();
  if (!is_overview_blocking_workarea()) {
    if (!primary_panel_hidden_or_hiding()) {
      reassert_primary_workarea_and_styles();
    } else if (!fullscreen_watcher_is_game_quiet_active()) {
      int sec_retry_ms = 0;
      monitor_manager_apply_secondary_workareas(&sec_retry_ms);
      if (sec_retry_ms > 0 && g_workarea_retry_id == 0)
        schedule_workarea_retry(sec_retry_ms);
    }
  }
  return G_SOURCE_REMOVE;
}

void schedule_anim_deferred_fs_eval() {
  if (g_anim_defer_fs_eval_id == 0) {
    g_anim_defer_fs_eval_id = g_timeout_add_full(
        G_PRIORITY_LOW, 60, anim_deferred_fs_eval_cb, nullptr, nullptr);
  }
}

void cancel_panel_redraw_followup() {
  safe_remove_source(&g_panel_redraw_followup_id);
}

gboolean panel_redraw_followup_cb(gpointer G_GNUC_UNUSED data) {
  g_panel_redraw_followup_id = 0;
  winome_shell_panel_queue_redraw_all();
  return G_SOURCE_REMOVE;
}

void schedule_panel_redraw_followup(int delay_ms) {
  cancel_panel_redraw_followup();
  g_panel_redraw_followup_id = g_timeout_add(
      static_cast<guint>(std::max(30, delay_ms)), panel_redraw_followup_cb,
      nullptr);
}

int resolve_physical_panel_height_for_monitor(HMONITOR mon,
                                              const RECT& mon_rect) {
  const int raw_logical = static_cast<int>(
      InterlockedCompareExchange(&g_expected_panel_height, 0, 0));
  const int scaled = monitor_manager_panel_physical_height(mon, raw_logical);
  return clamp_panel_height_for_monitor(mon_rect, scaled, 32);
}

bool rect_matches_any_monitor_panel_band(const RECT& r) {
  const int w = r.right - r.left;
  const int h = r.bottom - r.top;
  if (w <= 0 || h <= 0)
    return false;
  HMONITOR mon = MonitorFromPoint(POINT{r.left + 16, r.top + 1},
                                  MONITOR_DEFAULTTONULL);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (mon == nullptr || !GetMonitorInfoW(mon, &mi))
    return false;
  const int canonical_h =
      resolve_physical_panel_height_for_monitor(mon, mi.rcMonitor);
  if (canonical_h <= 0)
    return false;
  const RECT expected = compute_primary_panel_rect(mi.rcMonitor, canonical_h);
  return WorkareaAssertGuard::rects_equal(r, expected);
}

LRESULT CALLBACK panel_subclass_wndproc(HWND hwnd, UINT msg, WPARAM wParam,
                                        LPARAM lParam) {
  WNDPROC orig = reinterpret_cast<WNDPROC>(GetPropW(hwnd, kPanelOrigProcProp));
  if (msg == WM_ERASEBKGND) {
    return 1;
  } else if (msg == WM_MOUSEACTIVATE) {
    return MA_NOACTIVATE;
  } else if (msg == WM_STYLECHANGING && wParam == static_cast<WPARAM>(GWL_EXSTYLE) &&
      lParam != 0) {
    auto* ss = reinterpret_cast<STYLESTRUCT*>(lParam);
    ss->styleNew = (static_cast<LONG_PTR>(ss->styleNew) | WS_EX_TOOLWINDOW |
                    WS_EX_NOACTIVATE) &
                   ~WS_EX_APPWINDOW;
  } else if (msg == WM_STYLECHANGING && wParam == static_cast<WPARAM>(GWL_STYLE) &&
             lParam != 0) {
    auto* ss = reinterpret_cast<STYLESTRUCT*>(lParam);
    ss->styleNew = static_cast<DWORD>(strip_overlay_minimize_styles(
        static_cast<LONG_PTR>(ss->styleNew) & ~static_cast<LONG_PTR>(WS_THICKFRAME)));
  } else if (msg == WM_WINDOWPOSCHANGING && lParam != 0) {
    auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
    wp->flags |= SWP_NOACTIVATE | SWP_NOOWNERZORDER;
    if ((wp->flags & SWP_HIDEWINDOW) == 0 && !IsIconic(hwnd) &&
        (IsWindowVisible(hwnd) || (wp->flags & SWP_SHOWWINDOW) != 0)) {
      RECT cur_rect{};
      const bool has_cur_rect = GetWindowRect(hwnd, &cur_rect) != FALSE;
      RECT eff_rect{};
      const bool has_eff_rect = resolve_panel_windowpos_rect(
          cur_rect, has_cur_rect, wp->x, wp->y, wp->cx, wp->cy, wp->flags,
          &eff_rect);
      const bool valid_other_mon =
          has_eff_rect && rect_matches_any_monitor_panel_band(eff_rect);
      HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
      MONITORINFO mi{};
      mi.cbSize = sizeof(mi);
      RECT want{};
      if (mon != nullptr && GetMonitorInfoW(mon, &mi)) {
        const int mon_expected_h =
            resolve_physical_panel_height_for_monitor(mon, mi.rcMonitor);
        if (compute_panel_band_clamp(eff_rect, mi.rcMonitor, mon_expected_h,
                                     has_eff_rect, valid_other_mon, &want)) {
          const int want_w = want.right - want.left;
          const int want_h = want.bottom - want.top;
          const bool need_move =
              !has_cur_rect || (wp->flags & SWP_NOMOVE) == 0 ||
              cur_rect.left != want.left || cur_rect.top != want.top;
          const bool need_size =
              !has_cur_rect || (wp->flags & SWP_NOSIZE) == 0 ||
              (cur_rect.right - cur_rect.left) != want_w ||
              (cur_rect.bottom - cur_rect.top) != want_h;
          if (need_move) {
            wp->x = want.left;
            wp->y = want.top;
            wp->flags &= ~SWP_NOMOVE;
          }
          if (need_size) {
            wp->cx = want_w;
            wp->cy = want_h;
            wp->flags &= ~SWP_NOSIZE;
          }
        }
      }
    }
  } else if (msg == WM_SHOWWINDOW && wParam == TRUE) {
    winome_shell_panel_queue_redraw_all();
  } else if (msg == 0x02E0u /* WM_DPICHANGED */) {
    monitor_manager_notify_dpi_changed();
    winome_shell_panel_queue_redraw_all();
  } else if (msg == WM_DISPLAYCHANGE || msg == WM_DWMCOMPOSITIONCHANGED) {
    winome_shell_panel_queue_redraw_all();
  } else if (msg == WM_NCDESTROY) {
    RemovePropW(hwnd, kPanelOrigProcProp);
    if (orig != nullptr &&
        GetWindowLongPtrW(hwnd, GWLP_WNDPROC) ==
            reinterpret_cast<LONG_PTR>(panel_subclass_wndproc)) {
      SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
    }
  }
  const LRESULT res = orig != nullptr
                          ? CallWindowProcW(orig, hwnd, msg, wParam, lParam)
                          : DefWindowProcW(hwnd, msg, wParam, lParam);
  if (msg == WM_SHOWWINDOW || msg == WM_WINDOWPOSCHANGED)
    winome_shell_panel_sync_mirror_for_hwnd(hwnd);
  return res;
}

void attach_panel_subclass(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd) ||
      GetPropW(hwnd, kPanelOrigProcProp) != nullptr) {
    return;
  }
  WNDPROC cur = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd, GWLP_WNDPROC));
  if (cur != nullptr && cur != panel_subclass_wndproc) {
    SetPropW(hwnd, kPanelOrigProcProp, reinterpret_cast<HANDLE>(cur));
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                      reinterpret_cast<LONG_PTR>(panel_subclass_wndproc));
  }
}

void detach_panel_subclass(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  WNDPROC orig = reinterpret_cast<WNDPROC>(RemovePropW(hwnd, kPanelOrigProcProp));
  if (orig != nullptr &&
      GetWindowLongPtrW(hwnd, GWLP_WNDPROC) ==
          reinterpret_cast<LONG_PTR>(panel_subclass_wndproc)) {
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
  }
}

// Forward declarations for internal helpers used across sections.
void refit_maximized_windows_for_monitor(HMONITOR target_mon,
                                         bool bypass_rate_limit = true,
                                         const RECT* prev_work = nullptr);
void notify_app_windows_workarea_changed(HMONITOR target_mon);
void evaluate_fullscreen_state_impl(bool immediate_hide);
bool is_desktop_window(HWND hwnd);

bool is_overview_blocking_workarea() {
  return overview_blocks_workarea_or_restack(
      winome::overview_active(), winome::overview_is_open() != 0,
      winome::overview_is_visible(), winome::overview_is_animating());
}

bool has_background_fullscreen_window_on_monitor(HMONITOR target_mon) {
  if (target_mon == nullptr)
    return false;
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(target_mon, &mi))
    return false;

  const DWORD self_pid = GetCurrentProcessId();
  int guard = 0;
  for (HWND cur = GetTopWindow(nullptr); cur != nullptr && guard < 2048;
       cur = GetWindow(cur, GW_HWNDNEXT), ++guard) {
    if (!IsWindowVisible(cur) || IsIconic(cur))
      continue;

    DWORD pid = 0;
    GetWindowThreadProcessId(cur, &pid);
    if (pid == 0 || pid == self_pid)
      continue;

    if (is_window_cloaked(cur) || is_desktop_window(cur))
      continue;

    wchar_t cls[64] = {0};
    if (GetClassNameW(cur, cls, 64) > 0 &&
        is_system_zorder_overlay_class(cls)) {
      continue;
    }

    const LONG_PTR style = GetWindowLongPtrW(cur, GWL_STYLE);
    const LONG_PTR ex_style = GetWindowLongPtrW(cur, GWL_EXSTYLE);
    if ((style & WS_CHILD) != 0 ||
        (ex_style &
         (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) {
      continue;
    }

    if (is_transient_overlay_window(cur))
      continue;

    if (winome::is_overview_default_blacklisted_hwnd(cur, true))
      continue;

    if (MonitorFromWindow(cur, MONITOR_DEFAULTTONULL) != target_mon)
      continue;

    RECT frame_rc{};
    if (!get_window_frame_bounds(cur, &frame_rc))
      continue;

    const bool has_frame = has_standard_maximized_frame_style(style);
    if (is_background_fullscreen_candidate(frame_rc, mi.rcMonitor,
                                           IsZoomed(cur) != FALSE, has_frame)) {
      return true;
    }
  }
  return false;
}

bool apply_primary_panel_geometry_and_workarea(HWND primary_hwnd,
                                               bool panel_hidden,
                                               bool bg_fs_present) {
  if (primary_hwnd == nullptr || !IsWindow(primary_hwnd))
    return false;

  // Never move/resize a hidden panel or issue SPI_SETWORKAREA while a
  // fullscreen application (possibly at custom resolution), pending fullscreen
  // hide debounce, lock screen, or Overview animation/session (including the
  // entire close animation until the window is unmapped) is active.
  // Issuing SPI_SETWORKAREA while returning to a fullscreen window or during
  // Overview causes DWM/Explorer/app layout storms and MPO plane resets.
  if (panel_hidden || primary_panel_hidden_or_hiding() ||
      is_overview_blocking_workarea()) {
    g_workarea_guard.pending_after_defer = true;
    cancel_workarea_retry();
    return false;
  }

  strip_panel_resize_styles(primary_hwnd);

  HMONITOR primary_mon =
      MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  const bool primary_ok =
      primary_mon != nullptr && GetMonitorInfoW(primary_mon, &mi) != FALSE &&
      (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
  if (!primary_ok) {
    g_print("[workarea] skip: invalid primary monitor info\n");
    return false;
  }

  const int canonical_h =
      resolve_physical_panel_height_for_monitor(primary_mon, mi.rcMonitor);
  if (canonical_h <= 0)
    return false;

  bool touched_panel_or_workarea = false;
  const RECT expected_panel =
      compute_primary_panel_rect(mi.rcMonitor, canonical_h);
  RECT panel_rect{};
  if (GetWindowRect(primary_hwnd, &panel_rect) &&
      !WorkareaAssertGuard::rects_equal(panel_rect, expected_panel)) {
    g_print("[panel] repair primary rect (%ld,%ld %ldx%ld) -> (%ld,%ld %ldx%ld)\n",
            panel_rect.left, panel_rect.top,
            panel_rect.right - panel_rect.left,
            panel_rect.bottom - panel_rect.top,
            expected_panel.left, expected_panel.top,
            expected_panel.right - expected_panel.left,
            expected_panel.bottom - expected_panel.top);
    SetWindowPos(primary_hwnd, nullptr,
                 expected_panel.left, expected_panel.top,
                 expected_panel.right - expected_panel.left,
                 expected_panel.bottom - expected_panel.top,
                 SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    touched_panel_or_workarea = true;
  }

  RECT current{};
  if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &current, 0))
    return touched_panel_or_workarea;

  if (NativeTaskbar::is_rehide_contending()) {
    g_workarea_guard.pending_after_defer = true;
    schedule_workarea_retry(
        static_cast<int>(TaskbarRehideTracker::kWorkareaSettleCooldownMs));
    return touched_panel_or_workarea;
  }

  const bool preserve_external_edges =
      g_workarea_guard.should_preserve_external_edges(
          NativeTaskbar::is_cloak_fallback_active());
  RECT want_work = compute_desired_workarea_rect(
      mi.rcMonitor, current, canonical_h, preserve_external_edges);
  const int64_t now_ms = monotonic_ms();
  const WorkareaAssertAction action = g_workarea_guard.evaluate(
      now_ms, want_work, current, primary_ok, panel_hidden, is_in_move_size(),
      bg_fs_present);

  switch (action) {
    case WorkareaAssertAction::Apply:
      g_bg_fs_defer_logged = false;
      cancel_workarea_retry();
      // Pass fWinIni=0 (not SPIF_SENDCHANGE): broadcasting WM_SETTINGCHANGE
      // synchronously prompts hidden Shell_TrayWnd to immediately re-assert
      // (0,0,W,H) in a local ping-pong loop.
      if (SystemParametersInfoW(SPI_SETWORKAREA, 0, &want_work, 0)) {
        touched_panel_or_workarea = true;
        g_print("[workarea] applied (%ld,%ld,%ld,%ld) prev=(%ld,%ld,%ld,%ld) h=%d%s\n",
                want_work.left, want_work.top, want_work.right, want_work.bottom,
                current.left, current.top, current.right, current.bottom,
                canonical_h,
                g_workarea_guard.in_resume_quiet_window(now_ms) ? " [post-wake]" : "");
        if (!bg_fs_present &&
            (current.top != want_work.top || current.bottom != want_work.bottom ||
             current.left != want_work.left || current.right != want_work.right)) {
          notify_app_windows_workarea_changed(primary_mon);
          g_refit_guard.note_workarea_changed();
          refit_maximized_windows_for_monitor(primary_mon, true, &current);
        }
        if (g_workarea_guard.in_settle_grace(now_ms)) {
          schedule_workarea_settle_eval(
              static_cast<int>(WorkareaAssertGuard::kWorkareaSettleGraceMs) + 40);
        }
      } else {
        g_print("[workarea] SPI_SETWORKAREA failed gle=%lu\n", GetLastError());
      }
      break;
    case WorkareaAssertAction::DeferBackgroundFullscreen:
      cancel_workarea_retry();
      if (!g_bg_fs_defer_logged) {
        g_bg_fs_defer_logged = true;
        g_print("[workarea] defer: background fullscreen window present "
                "(current=%ld,%ld,%ld,%ld want=%ld,%ld,%ld,%ld)\n",
                current.left, current.top, current.right, current.bottom,
                want_work.left, want_work.top, want_work.right,
                want_work.bottom);
      }
      break;
    case WorkareaAssertAction::SkipInMoveSize:
    case WorkareaAssertAction::DeferCooldown:
    case WorkareaAssertAction::DeferBackoff:
      if (action == WorkareaAssertAction::DeferBackoff) {
        g_print("[workarea] defer: backoff %dms current=(%ld,%ld,%ld,%ld) want=(%ld,%ld,%ld,%ld)\n",
                g_workarea_guard.remaining_defer_ms(now_ms),
                current.left, current.top, current.right, current.bottom,
                want_work.left, want_work.top, want_work.right, want_work.bottom);
      } else if (action == WorkareaAssertAction::DeferCooldown) {
        g_print("[workarea] defer: cooldown %dms current=(%ld,%ld,%ld,%ld)\n",
                g_workarea_guard.remaining_defer_ms(now_ms),
                current.left, current.top, current.right, current.bottom);
      }
      schedule_workarea_retry(g_workarea_guard.remaining_defer_ms(now_ms));
      break;
    case WorkareaAssertAction::SkipUnchanged:
      g_bg_fs_defer_logged = false;
      cancel_workarea_retry();
      if (!bg_fs_present && !panel_hidden)
        refit_maximized_windows_for_monitor(primary_mon, false, nullptr);
      break;
    case WorkareaAssertAction::SkipHidden:
    case WorkareaAssertAction::SkipInvalidMonitor:
      break;
  }
  return touched_panel_or_workarea;
}

bool is_desktop_window(HWND hwnd) {
  wchar_t cls[256] = {0};
  if (GetClassNameW(hwnd, cls, 256) == 0)
    return false;
  return wcscmp(cls, L"Progman") == 0 ||
         wcscmp(cls, L"WorkerW") == 0 ||
         wcscmp(cls, L"SHELLDLL_DefView") == 0 ||
         wcscmp(cls, L"SysListView32") == 0 ||
         wcscmp(cls, L"Shell_TrayWnd") == 0 ||
         wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
         wcscmp(cls, L"XamlExplorerHostIslandWindow") == 0 ||
         wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
         wcscmp(cls, L"EdgeUiInputTopWndClass") == 0 ||
         wcscmp(cls, L"EdgeUiInputWndClass") == 0 ||
         wcscmp(cls, L"DummyDWMListenerWindow") == 0 ||
         wcscmp(cls, L"ForegroundStaging") == 0;
}

struct MonitorFullscreenHit {
  HMONITOR monitor = nullptr;
  HWND hwnd = nullptr;
};

// Scan visible top-level windows in Z-order (top to bottom) to find every
// panel monitor whose topmost non-shell app window covers the full monitor.
// Unlike foreground-only detection, this catches unfocused fullscreen windows
// (other monitor focused, post-Overview/popover return, or fullscreen apps
// already running before WINOME launched).
void detect_fullscreen_monitors(bool* all_locked,
                                std::vector<MonitorFullscreenHit>* out_hits) {
  *all_locked = g_session_locked;
  out_hits->clear();

  if (g_session_locked)
    return;

  std::vector<HMONITOR> panel_mons;
  panel_mons.reserve(g_panels.size());
  for (const auto& entry : g_panels) {
    if (!IsWindow(entry.hwnd))
      continue;
    HMONITOR pmon = MonitorFromWindow(entry.hwnd, MONITOR_DEFAULTTONEAREST);
    if (pmon != nullptr &&
        std::find(panel_mons.begin(), panel_mons.end(), pmon) ==
            panel_mons.end()) {
      panel_mons.push_back(pmon);
    }
  }
  if (panel_mons.empty())
    return;

  HWND fg = GetForegroundWindow();
  if (fg != nullptr) {
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    if (belongs_to_process_pid(fg_pid, L"LogonUI.exe")) {
      *all_locked = true;
      return;
    }
  }

  const DWORD self_pid = GetCurrentProcessId();
  std::vector<ZOrderFullscreenCandidate> candidates;
  std::vector<HWND> candidate_hwnds;
  candidates.reserve(32);
  candidate_hwnds.reserve(32);

  std::vector<bool> decided(panel_mons.size(), false);
  size_t decided_count = 0;

  int guard = 0;
  for (HWND cur = GetTopWindow(nullptr); cur != nullptr && guard < 2048;
       cur = GetWindow(cur, GW_HWNDNEXT), ++guard) {
    if (!IsWindowVisible(cur) || IsIconic(cur))
      continue;

    DWORD pid = 0;
    GetWindowThreadProcessId(cur, &pid);
    if (pid == 0 || pid == self_pid)
      continue;
    if (belongs_to_process_pid(pid, L"LogonUI.exe")) {
      *all_locked = true;
      out_hits->clear();
      return;
    }

    if (is_window_cloaked(cur))
      continue;

    if (is_raised_desktop_view_window(cur)) {
      ZOrderFullscreenCandidate c{};
      c.is_desktop_view = true;
      candidates.push_back(c);
      candidate_hwnds.push_back(cur);
      break;
    }

    if (is_desktop_window(cur))
      continue;

    wchar_t cls[64] = {0};
    if (GetClassNameW(cur, cls, 64) > 0 &&
        is_system_zorder_overlay_class(cls)) {
      continue;
    }

    const LONG_PTR style = GetWindowLongPtrW(cur, GWL_STYLE);
    const LONG_PTR ex_style = GetWindowLongPtrW(cur, GWL_EXSTYLE);
    if ((style & WS_CHILD) != 0 ||
        (ex_style &
         (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) {
      continue;
    }

    if (is_transient_overlay_window(cur))
      continue;

    if (winome::is_overview_default_blacklisted_hwnd(cur, true))
      continue;

    RECT raw_rc{};
    if (!GetWindowRect(cur, &raw_rc) || (raw_rc.right - raw_rc.left) < 64 ||
        (raw_rc.bottom - raw_rc.top) < 64) {
      continue;
    }

    HMONITOR covered_mon = nullptr;
    const bool is_fs = covers_monitor(cur, &covered_mon);
    HMONITOR win_mon =
        is_fs ? covered_mon : MonitorFromWindow(cur, MONITOR_DEFAULTTONULL);
    if (win_mon == nullptr)
      continue;

    auto it = std::find(panel_mons.begin(), panel_mons.end(), win_mon);
    if (it == panel_mons.end())
      continue;
    const size_t mon_idx = static_cast<size_t>(it - panel_mons.begin());
    if (decided[mon_idx])
      continue;

    ZOrderFullscreenCandidate c{};
    c.monitor = win_mon;
    c.covers_monitor = is_fs;
    candidates.push_back(c);
    candidate_hwnds.push_back(cur);
    decided[mon_idx] = true;
    ++decided_count;
    if (decided_count == panel_mons.size())
      break;
  }

  for (HMONITOR pmon : panel_mons) {
    const size_t idx = resolve_monitor_fullscreen_index_from_zorder(
        pmon, candidates.data(), candidates.size());
    if (idx != static_cast<size_t>(-1))
      out_hits->push_back(MonitorFullscreenHit{pmon, candidate_hwnds[idx]});
  }
}

int query_system_metric_for_dpi(int metric, UINT dpi) {
  using GetSystemMetricsForDpiFn = int(WINAPI*)(int, UINT);
  static bool probed = false;
  static GetSystemMetricsForDpiFn fn = nullptr;
  if (!probed) {
    probed = true;
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32 != nullptr) {
      fn = reinterpret_cast<GetSystemMetricsForDpiFn>(
          reinterpret_cast<void*>(GetProcAddress(user32, "GetSystemMetricsForDpi")));
    }
  }
  if (fn != nullptr && dpi >= 48)
    return fn(metric, dpi);
  return GetSystemMetrics(metric);
}

// Asynchronously notify top-level user application windows on @target_mon of a
// workarea change without ever poking Shell_TrayWnd, Shell_SecondaryTrayWnd, or
// explorer.exe shell infrastructure windows (preserving pitfalls #15 ping-pong
// immunity and avoiding system-wide DWM/Explorer storms).
void notify_app_windows_workarea_changed(HMONITOR target_mon) {
  static std::unordered_map<HMONITOR, int64_t> s_last_notify_by_mon;
  const int64_t now_ms = monotonic_ms();
  auto it = s_last_notify_by_mon.find(target_mon);
  if (it != s_last_notify_by_mon.end() && (now_ms - it->second) < 250)
    return;
  if (s_last_notify_by_mon.size() > 16)
    s_last_notify_by_mon.clear();
  s_last_notify_by_mon[target_mon] = now_ms;

  const DWORD self_pid = GetCurrentProcessId();
  int guard = 0;
  for (HWND cur = GetTopWindow(nullptr); cur != nullptr && guard < 2048;
       cur = GetWindow(cur, GW_HWNDNEXT), ++guard) {
    if (IsHungAppWindow(cur))
      continue;
    DWORD pid = 0;
    GetWindowThreadProcessId(cur, &pid);
    if (pid == 0 || pid == self_pid)
      continue;
    const LONG_PTR style = GetWindowLongPtrW(cur, GWL_STYLE);
    const LONG_PTR ex_style = GetWindowLongPtrW(cur, GWL_EXSTYLE);
    if ((style & WS_CHILD) != 0 ||
        (ex_style &
         (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) {
      continue;
    }
    if (is_desktop_window(cur))
      continue;
    wchar_t cls[64] = {0};
    const int cls_len = GetClassNameW(cur, cls, 64);
    if (cls_len > 0 && is_system_zorder_overlay_class(cls))
      continue;
    // Never poke explorer.exe's hidden shell/tray/frame infrastructure windows;
    // only notify genuine File Explorer windows (CabinetWClass).
    if (belongs_to_process_pid(pid, L"explorer.exe") &&
        (cls_len <= 0 || wcscmp(cls, L"CabinetWClass") != 0)) {
      continue;
    }
    if (target_mon != nullptr &&
        MonitorFromWindow(cur, MONITOR_DEFAULTTONULL) != target_mon) {
      continue;
    }
    PostMessageW(cur, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
  }
}

void fit_normal_placement_for_window(HWND cur, const MONITORINFO& mi) {
  // Only adjust rcNormalPosition for the currently foreground maximized window
  // while preserving SW_SHOWMAXIMIZED + WPF_ASYNCWINDOWPLACEMENT so we never
  // steal focus and never risk un-maximizing a Win11 window with SW_SHOWNA.
  if (cur != GetForegroundWindow())
    return;
  WINDOWPLACEMENT wp{};
  wp.length = sizeof(wp);
  if (!GetWindowPlacement(cur, &wp) || wp.showCmd != SW_SHOWMAXIMIZED)
    return;
  RECT clamped{};
  if (clamp_normal_placement_rect(wp.rcNormalPosition, mi.rcWork, mi.rcMonitor,
                                  &clamped)) {
    wp.rcNormalPosition = clamped;
    wp.flags |= WPF_ASYNCWINDOWPLACEMENT;
    SetWindowPlacement(cur, &wp);
  }
}

void refit_maximized_windows_for_monitor(HMONITOR target_mon,
                                         bool bypass_rate_limit,
                                         const RECT* prev_work) {
  if (target_mon == nullptr || panel_hidden_or_hiding_for_monitor(target_mon))
    return;

  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(target_mon, &mi))
    return;

  const DWORD self_pid = GetCurrentProcessId();
  const int64_t now_ms = monotonic_ms();
  const bool refit_all =
      g_last_display_change_ms > 0 && (now_ms - g_last_display_change_ms) < 2500;
  const UINT mon_dpi = monitor_manager_dpi_for_monitor(target_mon);
  const LONG pad_border = query_system_metric_for_dpi(SM_CXPADDEDBORDER, mon_dpi);
  const LONG sys_fx =
      query_system_metric_for_dpi(SM_CXFRAME, mon_dpi) + pad_border;
  const LONG sys_fy =
      query_system_metric_for_dpi(SM_CYFRAME, mon_dpi) + pad_border;
  int refitted = 0;
  int restored_clamped = 0;
  int nonmax_clamped = 0;
  const bool dragging = is_pointer_drag_in_progress();
  int guard = 0;
  for (HWND cur = GetTopWindow(nullptr); cur != nullptr && guard < 2048;
       cur = GetWindow(cur, GW_HWNDNEXT), ++guard) {
    if (!IsWindowVisible(cur) || IsIconic(cur) || IsHungAppWindow(cur))
      continue;

    DWORD pid = 0;
    GetWindowThreadProcessId(cur, &pid);
    if (pid == 0 || pid == self_pid)
      continue;

    if (is_window_cloaked(cur) || is_desktop_window(cur))
      continue;

    wchar_t cls[64] = {0};
    if (GetClassNameW(cur, cls, 64) > 0 &&
        is_system_zorder_overlay_class(cls)) {
      continue;
    }

    const LONG_PTR style = GetWindowLongPtrW(cur, GWL_STYLE);
    const LONG_PTR ex_style = GetWindowLongPtrW(cur, GWL_EXSTYLE);
    if ((style & WS_CHILD) != 0 ||
        (ex_style &
         (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) {
      continue;
    }

    if (winome::is_overview_default_blacklisted_hwnd(cur, true))
      continue;

    if (MonitorFromWindow(cur, MONITOR_DEFAULTTONULL) != target_mon)
      continue;

    RECT raw_rc{};
    if (!GetWindowRect(cur, &raw_rc))
      continue;

    if (!IsZoomed(cur)) {
      // Never fight an active mouse/touch drag or modal resize loop.
      if (dragging)
        continue;
      const bool framed = (style & (WS_CAPTION | WS_THICKFRAME)) ==
                          (WS_CAPTION | WS_THICKFRAME);
      // 1) Restored framed window that inherited maximized full-monitor +
      // invisible border size (WinRust fit_restored, #268): shrink cleanly
      // back into mi.rcWork.
      RECT target_restored{};
      if (compute_oversized_restored_clamp(raw_rc, mi.rcMonitor, mi.rcWork,
                                           framed, &target_restored) &&
          g_refit_guard.allow_refit(cur, now_ms, bypass_rate_limit)) {
        SetWindowPos(cur, nullptr, target_restored.left, target_restored.top,
                     target_restored.right - target_restored.left,
                     target_restored.bottom - target_restored.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER |
                         SWP_ASYNCWINDOWPOS);
        ++restored_clamped;
        continue;
      }
      // 2) Windows-Snapped (IsWindowArranged) or normal framed window whose
      // visible top edge is trapped inside this monitor's reserved top-bar
      // strip (e.g. Chrome snapped top-half or left/right-half before/across
      // workarea reservation or display rotation): trim snapped top edge (or
      // nudge floating titlebar) cleanly below mi.rcWork.top.
      if (framed) {
        RECT frame_rc{};
        if (!get_window_frame_bounds(cur, &frame_rc))
          frame_rc = raw_rc;
        RECT target_nonmax{};
        const bool arranged = is_window_arranged_win32(cur);
        if (compute_non_maximized_workarea_clamp(
                raw_rc, frame_rc, mi.rcMonitor, mi.rcWork, arranged, framed,
                &target_nonmax) &&
            g_refit_guard.allow_refit(cur, now_ms, bypass_rate_limit)) {
          SetWindowPos(cur, nullptr, target_nonmax.left, target_nonmax.top,
                       target_nonmax.right - target_nonmax.left,
                       target_nonmax.bottom - target_nonmax.top,
                       SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER |
                           SWP_ASYNCWINDOWPOS);
          ++nonmax_clamped;
        }
      }
      continue;
    }

    if (!has_standard_maximized_frame_style(style))
      continue;

    RECT frame_rc{};
    const bool has_frame_bounds = get_window_frame_bounds(cur, &frame_rc);
    if (!has_frame_bounds)
      frame_rc = raw_rc;

    // Never resize captionless fullscreen windows (e.g. Chrome/Edge/Electron
    // F11 fullscreen that retain WS_THICKFRAME | WS_MAXIMIZEBOX + WS_MAXIMIZE).
    if (is_zoomed_fullscreen_skip_refit(frame_rc, mi.rcMonitor, style))
      continue;

    RECT target_raw = raw_rc;
    bool need_resize = false;
    if (prev_work != nullptr) {
      LONG pad_l = 0;
      LONG pad_t = 0;
      LONG pad_r = 0;
      LONG pad_b = 0;
      if (has_frame_bounds) {
        auto clamp_pad = [](LONG diff) -> LONG {
          return diff < 0 ? 0 : (diff > 20 ? 20 : diff);
        };
        pad_l = clamp_pad(frame_rc.left - raw_rc.left);
        pad_t = clamp_pad(frame_rc.top - raw_rc.top);
        pad_r = clamp_pad(raw_rc.right - frame_rc.right);
        pad_b = clamp_pad(raw_rc.bottom - frame_rc.bottom);
      } else {
        LONG fx = 0;
        LONG fy = 0;
        compute_maximized_frame_overhang(raw_rc, *prev_work, sys_fx, sys_fy,
                                         (style & WS_THICKFRAME) != 0, &fx,
                                         &fy);
        pad_l = pad_r = fx;
        pad_t = pad_b = fy;
      }
      target_raw = compute_incremental_maximized_refit_rect_padded(
          raw_rc, *prev_work, mi.rcWork, pad_l, pad_t, pad_r, pad_b, refit_all);
      need_resize = !WorkareaAssertGuard::rects_equal(raw_rc, target_raw) &&
                    target_raw.right > target_raw.left &&
                    target_raw.bottom > target_raw.top;
    } else if (should_refit_maximized_window_to_workarea(
                   frame_rc, mi.rcMonitor, mi.rcWork, true, true)) {
      target_raw = compute_maximized_refit_raw_rect(raw_rc, frame_rc, mi.rcWork);
      need_resize = !WorkareaAssertGuard::rects_equal(raw_rc, target_raw) &&
                    target_raw.right > target_raw.left &&
                    target_raw.bottom > target_raw.top;
    }

    if (need_resize &&
        g_refit_guard.allow_refit(cur, now_ms, bypass_rate_limit)) {
      // Async resize without SWP_FRAMECHANGED (avoids WM_NCCALCSIZE flicker)
      // and without stealing focus or altering Z-order.
      SetWindowPos(cur, nullptr, target_raw.left, target_raw.top,
                   target_raw.right - target_raw.left,
                   target_raw.bottom - target_raw.top,
                   SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER |
                       SWP_ASYNCWINDOWPOS);
      ++refitted;
    }

    // Clamp foreground maximized window's rcNormalPosition on actual workarea
    // transitions so un-maximizing later never lands under the top panel.
    if (prev_work != nullptr)
      fit_normal_placement_for_window(cur, mi);
  }
  if (refitted > 0 || restored_clamped > 0 || nonmax_clamped > 0) {
    g_print("[workarea] refitted %d maximized, %d oversized-restored, %d snapped/trapped window(s) to (%ld,%ld,%ld,%ld)\n",
            refitted, restored_clamped, nonmax_clamped, mi.rcWork.left,
            mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom);
  }
}

std::vector<AppBarBandTarget> collect_desired_appbar_targets() {
  std::vector<AppBarBandTarget> raw;
  HMONITOR primary_mon =
      MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (primary_mon != nullptr && GetMonitorInfoW(primary_mon, &mi) != FALSE &&
      (mi.dwFlags & MONITORINFOF_PRIMARY) != 0) {
    const int canonical_h =
        resolve_physical_panel_height_for_monitor(primary_mon, mi.rcMonitor);
    if (canonical_h > 0)
      raw.push_back(AppBarBandTarget{mi.rcMonitor, canonical_h});
  }
  const auto sec_targets = monitor_manager_secondary_appbar_targets();
  raw.insert(raw.end(), sec_targets.begin(), sec_targets.end());
  return normalize_appbar_band_targets(raw);
}

void sync_all_monitor_appbars_if_needed(bool bg_fs_present) {
  if (bg_fs_present)
    return;
  const std::vector<AppBarBandTarget> desired = collect_desired_appbar_targets();
  if (desired.empty())
    return;
  if (g_appbar_needs_sync ||
      !same_appbar_band_targets(g_last_appbar_targets, desired)) {
    g_appbar_needs_sync = false;
    g_last_appbar_targets = desired;
    appbar_worker_sync_top_bars_async(desired);
  }
}

void sync_autohide_epoch_workarea_reset() {
  const uint64_t epoch = NativeTaskbar::autohide_applied_epoch();
  if (epoch != g_last_seen_autohide_epoch) {
    g_last_seen_autohide_epoch = epoch;
    g_workarea_guard.note_topology_or_shell_reset();
    monitor_manager_reset_secondary_workarea_guards();
  }
}

void reassert_primary_workarea_and_styles() {
  if (fullscreen_watcher_is_game_quiet_active())
    return;
  sync_autohide_epoch_workarea_reset();
  const bool ov_blocking = is_overview_blocking_workarea();
  HMONITOR primary_mon =
      MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  bool primary_visible = false;
  for (const auto& entry : g_panels) {
    if (entry.is_primary) {
      primary_visible = !entry.hidden && IsWindow(entry.hwnd) &&
                        IsWindowVisible(entry.hwnd);
      break;
    }
  }
  const bool bg_fs_present =
      primary_visible && !ov_blocking && !primary_panel_hidden_or_hiding() &&
      has_background_fullscreen_window_on_monitor(primary_mon);

  bool did_workarea_or_repair = false;
  for (const auto& entry : g_panels) {
    if (!IsWindow(entry.hwnd))
      continue;

    LONG_PTR ex = GetWindowLongPtrW(entry.hwnd, GWL_EXSTYLE);
    LONG_PTR want = (ex & ~WS_EX_APPWINDOW) | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    if (ex != want)
      SetWindowLongPtrW(entry.hwnd, GWL_EXSTYLE, want);

    if (entry.is_primary) {
      if (apply_primary_panel_geometry_and_workarea(entry.hwnd, entry.hidden,
                                                    bg_fs_present)) {
        did_workarea_or_repair = true;
      }
    } else {
      strip_panel_resize_styles(entry.hwnd);
    }
  }
  // Register / update official per-monitor ABE_TOP AppBars (primary + active
  // secondary monitors) ONLY on startup, topology/DPI change, secondary panel
  // changes, or panel height change — never on routine workarea drift.
  if (!ov_blocking)
    sync_all_monitor_appbars_if_needed(bg_fs_present);

  // Always maintain secondary monitor workareas independently of primary
  // monitor fullscreen/backoff state (each secondary checks its own fullscreen
  // and background-fullscreen guards).
  if (!ov_blocking) {
    int sec_retry_ms = 0;
    monitor_manager_apply_secondary_workareas(&sec_retry_ms);
    if (sec_retry_ms > 0 && g_workarea_retry_id == 0)
      schedule_workarea_retry(sec_retry_ms);
  }
  if (primary_visible && !ov_blocking) {
    // Avoid poking DWM's DComp topmost stack on idle maintenance ticks or
    // Explorer workarea jitter regardless of whether a fullscreen game is in
    // the background: only restack when a visible panel actually lost
    // WS_EX_TOPMOST or its geometry/workarea was just repaired (and no
    // background fullscreen DX window is present).
    bool lost_topmost = false;
    for (const auto& entry : g_panels) {
      if (!entry.hidden && IsWindow(entry.hwnd) &&
          IsWindowVisible(entry.hwnd) &&
          (GetWindowLongPtrW(entry.hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
        lost_topmost = true;
        break;
      }
    }
    if (lost_topmost || (did_workarea_or_repair && !bg_fs_present))
      winome::overview_restack();
  }
}

void sync_bg_loc_tracked_fs_flag() {
  bool any = false;
  for (const auto& entry : g_panels) {
    if (entry.tracked_fs_hwnd != nullptr) {
      any = true;
      break;
    }
  }
  g_loc_has_tracked_fs.store(any, std::memory_order_release);
}

void handle_location_change_on_main(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  if (hwnd != GetForegroundWindow() && !is_tracked_fullscreen_hwnd(hwnd)) {
    // Fast-path check for unfocused windows entering fullscreen (e.g. on
    // another monitor without focus): avoid DWM/evaluation churn for normal
    // non-fullscreen background moves/resizes.
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd))
      return;
    RECT r{};
    if (!GetWindowRect(hwnd, &r))
      return;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon == nullptr || !GetMonitorInfoW(mon, &mi))
      return;
    if (r.left > mi.rcMonitor.left + 2 || r.top > mi.rcMonitor.top + 2 ||
        r.right < mi.rcMonitor.right - 2 ||
        r.bottom < mi.rcMonitor.bottom - 2) {
      return;
    }
    schedule_location_eval();
    return;
  }
  if (is_in_move_size()) {
    overview_on_external_window_drag_move(hwnd);
    schedule_drag_trailing_eval();
    return;
  }
  // Coalesce high-frequency non-GUI_INMOVESIZE location storms (e.g.
  // Chromium/Electron/VS Code custom titlebar drags and window animations).
  // Also arm a trailing 140ms workarea refit check so Win+Arrow / Snap
  // Layouts / custom-titlebar drag releases that skip MOVESIZEEND are
  // immediately kept below the top panel once motion settles.
  schedule_location_eval();
  schedule_fg_refit_trailing();
}

gboolean on_bg_loc_event_idle(gpointer G_GNUC_UNUSED data) {
  g_loc_idle_queued.store(false, std::memory_order_release);
  if (g_loc_stopping.load(std::memory_order_acquire))
    return G_SOURCE_REMOVE;
  HWND hwnd = g_loc_pending_hwnd.exchange(nullptr, std::memory_order_acq_rel);
  if (winome::overview_is_animating()) {
    schedule_anim_deferred_fs_eval();
    return G_SOURCE_REMOVE;
  }
  if (hwnd != nullptr)
    handle_location_change_on_main(hwnd);
  return G_SOURCE_REMOVE;
}

void CALLBACK bg_loc_win_event_proc(HWINEVENTHOOK G_GNUC_UNUSED hook,
                                    DWORD event,
                                    HWND hwnd,
                                    LONG id_object,
                                    LONG id_child,
                                    DWORD G_GNUC_UNUSED thread,
                                    DWORD G_GNUC_UNUSED time) {
  if (event != EVENT_OBJECT_LOCATIONCHANGE || id_object != OBJID_WINDOW ||
      id_child != CHILDID_SELF || hwnd == nullptr) {
    return;
  }
  if (g_loc_stopping.load(std::memory_order_acquire))
    return;
  const bool is_fg = (hwnd == GetForegroundWindow());
  if (!is_fg && !g_loc_has_tracked_fs.load(std::memory_order_acquire)) {
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd))
      return;
    RECT r{};
    if (!GetWindowRect(hwnd, &r))
      return;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon == nullptr || !GetMonitorInfoW(mon, &mi))
      return;
    if (r.left > mi.rcMonitor.left + 2 || r.top > mi.rcMonitor.top + 2 ||
        r.right < mi.rcMonitor.right - 2 ||
        r.bottom < mi.rcMonitor.bottom - 2) {
      return;
    }
  }
  g_loc_pending_hwnd.store(hwnd, std::memory_order_release);
  if (!g_loc_idle_queued.exchange(true, std::memory_order_acq_rel)) {
    g_idle_add(on_bg_loc_event_idle, nullptr);
  }
}

void start_bg_loc_hook_thread() {
  if (g_loc_thread.joinable())
    return;
  g_loc_stopping.store(false, std::memory_order_release);
  g_loc_tid.store(0, std::memory_order_release);
  g_loc_idle_queued.store(false, std::memory_order_release);
  g_loc_pending_hwnd.store(nullptr, std::memory_order_release);
  g_loc_thread = std::thread([]() {
    MSG dummy{};
    PeekMessageW(&dummy, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    g_loc_tid.store(GetCurrentThreadId(), std::memory_order_release);
    HWINEVENTHOOK hook = SetWinEventHook(
        EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr,
        bg_loc_win_event_proc, 0, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (hook != nullptr)
      UnhookWinEvent(hook);
    g_loc_tid.store(0, std::memory_order_release);
  });
}

void stop_bg_loc_hook_thread() {
  g_loc_stopping.store(true, std::memory_order_release);
  if (g_loc_thread.joinable()) {
    for (int i = 0; i < 40; ++i) {
      DWORD tid = g_loc_tid.load(std::memory_order_acquire);
      if (tid != 0) {
        PostThreadMessageW(tid, WM_QUIT, 0, 0);
        break;
      }
      Sleep(5);
    }
    g_loc_thread.join();
  }
  g_loc_idle_queued.store(false, std::memory_order_release);
  g_loc_pending_hwnd.store(nullptr, std::memory_order_release);
  g_loc_has_tracked_fs.store(false, std::memory_order_release);
}

void CALLBACK fg_win_event_proc(HWINEVENTHOOK hook G_GNUC_UNUSED,
                                  DWORD event,
                                  HWND hwnd,
                                  LONG id_object,
                                  LONG id_child,
                                  DWORD thread G_GNUC_UNUSED,
                                  DWORD time G_GNUC_UNUSED) {
  if (event == EVENT_SYSTEM_MOVESIZESTART) {
    if (id_object == OBJID_WINDOW && id_child == CHILDID_SELF)
      overview_on_external_window_drag_start(hwnd);
    return;
  }
  if (event == EVENT_SYSTEM_MOVESIZEEND) {
    if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF)
      return;
    overview_on_external_window_drag_end(hwnd);
    if (winome::overview_is_animating()) {
      schedule_anim_deferred_fs_eval();
      return;
    }
    evaluate_fullscreen_state();
    if (!is_overview_blocking_workarea()) {
      if (!primary_panel_hidden_or_hiding()) {
        reassert_primary_workarea_and_styles();
      } else if (!fullscreen_watcher_is_game_quiet_active()) {
        int sec_retry_ms = 0;
        monitor_manager_apply_secondary_workareas(&sec_retry_ms);
        if (sec_retry_ms > 0 && g_workarea_retry_id == 0)
          schedule_workarea_retry(sec_retry_ms);
      }
    }
    return;
  }
  // Never run synchronous EnumWindows / DwmGetWindowAttribute / OpenProcess
  // fullscreen scans on the GTK main thread while Overview is mid-animation
  // (Item #68): Overview's own SetForegroundWindow fires EVENT_SYSTEM_FOREGROUND
  // on every open/close; defer cleanly until after the animation settles.
  if (winome::overview_is_animating()) {
    schedule_anim_deferred_fs_eval();
    return;
  }
  if (event == EVENT_OBJECT_FOCUS) {
    if (!any_panel_currently_hidden() || hwnd == nullptr)
      return;
    HWND root = GetAncestor(hwnd, GA_ROOT);
    if (is_desktop_or_taskbar_focus_hwnd(hwnd) ||
        is_desktop_or_taskbar_focus_hwnd(root)) {
      evaluate_fullscreen_state();
      if (any_panel_currently_hidden())
        schedule_show_desktop_recheck();
    }
    return;
  }
  if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF)
    return;
  if (event == EVENT_OBJECT_HIDE || event == EVENT_OBJECT_CLOAKED ||
      event == EVENT_OBJECT_UNCLOAKED) {
    if (event == EVENT_OBJECT_UNCLOAKED) {
      if (hwnd != GetForegroundWindow() && !is_tracked_fullscreen_hwnd(hwnd)) {
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd) ||
            !covers_monitor(hwnd, nullptr)) {
          return;
        }
      }
    } else if (!is_tracked_fullscreen_hwnd(hwnd)) {
      return;
    }
    evaluate_fullscreen_state();
    return;
  }
  if (event == EVENT_SYSTEM_MINIMIZESTART) {
    evaluate_fullscreen_state();
    if (any_panel_currently_hidden()) {
      schedule_show_desktop_recheck();
    } else if (!is_overview_blocking_workarea()) {
      if (g_workarea_guard.pending_after_defer &&
          !primary_panel_hidden_or_hiding()) {
        reassert_primary_workarea_and_styles();
      } else if (primary_panel_hidden_or_hiding() &&
                 !fullscreen_watcher_is_game_quiet_active()) {
        int sec_retry_ms = 0;
        monitor_manager_apply_secondary_workareas(&sec_retry_ms);
        if (sec_retry_ms > 0 && g_workarea_retry_id == 0)
          schedule_workarea_retry(sec_retry_ms);
      }
    }
    return;
  }
  if (event == EVENT_OBJECT_LOCATIONCHANGE) {
    handle_location_change_on_main(hwnd);
    return;
  }
  // Evaluate fullscreen state FIRST so returning focus from Overview to a
  // fullscreen app immediately arms the hide debounce / hides the panel and
  // never fires SPI_SETWORKAREA onto the active fullscreen window.
  evaluate_fullscreen_state();
  if (!is_overview_blocking_workarea()) {
    if (!primary_panel_hidden_or_hiding()) {
      reassert_primary_workarea_and_styles();
    } else if (!fullscreen_watcher_is_game_quiet_active()) {
      int sec_retry_ms = 0;
      monitor_manager_apply_secondary_workareas(&sec_retry_ms);
      if (sec_retry_ms > 0 && g_workarea_retry_id == 0)
        schedule_workarea_retry(sec_retry_ms);
    }
  }
  if (event == EVENT_SYSTEM_FOREGROUND) {
    // Opportunistically clamp rcNormalPosition when a previously background
    // maximized window becomes foreground (zero focus-steal risk, #268).
    if (hwnd != nullptr && IsWindow(hwnd) && !IsHungAppWindow(hwnd) &&
        IsZoomed(hwnd) && !is_overview_blocking_workarea()) {
      HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
      if (mon != nullptr && !panel_hidden_or_hiding_for_monitor(mon)) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi) != FALSE)
          fit_normal_placement_for_window(hwnd, mi);
      }
    }
    schedule_fg_plugin_emit();
  }
}

gboolean workarea_drift_tick(gpointer G_GNUC_UNUSED user_data) {
  if (g_session_locked || fullscreen_watcher_is_game_quiet_active() ||
      is_overview_blocking_workarea() || is_in_move_size()) {
    return G_SOURCE_CONTINUE;
  }

  sync_autohide_epoch_workarea_reset();

  bool drifted = false;
  if (!primary_panel_hidden_or_hiding()) {
    HMONITOR primary_mon =
        MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (primary_mon != nullptr && GetMonitorInfoW(primary_mon, &mi) != FALSE &&
        (mi.dwFlags & MONITORINFOF_PRIMARY) != 0) {
      const int canonical_h =
          resolve_physical_panel_height_for_monitor(primary_mon, mi.rcMonitor);
      if (canonical_h > 0) {
        const bool preserve_external_edges =
            g_workarea_guard.should_preserve_external_edges(
                NativeTaskbar::is_cloak_fallback_active());
        const RECT want = compute_desired_workarea_rect(
            mi.rcMonitor, mi.rcWork, canonical_h, preserve_external_edges);
        if (!WorkareaAssertGuard::rects_equal(mi.rcWork, want))
          drifted = true;
      }
    }
  }
  if (!drifted && monitor_manager_any_secondary_workarea_drifted())
    drifted = true;

  if (drifted)
    reassert_primary_workarea_and_styles();
  return G_SOURCE_CONTINUE;
}

void on_appbar_pos_changed() {
  if (g_session_locked || fullscreen_watcher_is_game_quiet_active() ||
      is_overview_blocking_workarea()) {
    return;
  }
  // Never re-send ABM_SETPOS on ABN_POSCHANGED: schedule a lightweight
  // SPI_SETWORKAREA drift check instead (WinRust fix_work_area_drift).
  if (g_workarea_retry_id == 0)
    schedule_workarea_retry(120);
}

gboolean maintenance_tick(gpointer G_GNUC_UNUSED user_data) {
  // Never steal a 16.6ms VBlank frame during Overview / swipe animations (#68).
  if (winome::overview_is_animating()) {
    schedule_anim_deferred_fs_eval();
    return G_SOURCE_CONTINUE;
  }
  const gint64 t0_us = g_get_monotonic_time();
  // Always evaluate fullscreen state BEFORE reasserting workarea/Z-order so a
  // newly-fullscreen window hides the panel first without a redundant DWM poke.
  evaluate_fullscreen_state();
  if (!is_overview_blocking_workarea()) {
    if (!primary_panel_hidden_or_hiding()) {
      reassert_primary_workarea_and_styles();
    } else if (!fullscreen_watcher_is_game_quiet_active()) {
      int sec_retry_ms = 0;
      monitor_manager_apply_secondary_workareas(&sec_retry_ms);
      if (sec_retry_ms > 0 && g_workarea_retry_id == 0)
        schedule_workarea_retry(sec_retry_ms);
    }
  }
  // Low-cost (<0.05ms) stat-only backstop for silent Windows Slideshow /
  // Spotlight wallpaper changes that bypass WM_SETTINGCHANGE & registry keys.
  if (!g_session_locked)
    winome::overview_check_wallpaper_files_stat_changed();
  winome::perf_note_main_thread_stall(
      "fs-maintenance-tick",
      static_cast<double>(g_get_monotonic_time() - t0_us) / 1000.0);
  return G_SOURCE_CONTINUE;
}

void evaluate_fullscreen_state_impl(bool immediate_hide) {
  if (g_panels.empty()) {
    cancel_unhide_debounce();
    cancel_hide_debounce();
    cancel_workarea_retry();
    cancel_workarea_settle_eval();
    cancel_drag_trailing_eval();
    cancel_location_eval();
    cancel_fg_refit_trailing();
    cancel_show_desktop_rechecks();
    g_pid_name_cache.clear();
    return;
  }

  bool all_locked = false;
  std::vector<MonitorFullscreenHit> fs_hits;
  detect_fullscreen_monitors(&all_locked, &fs_hits);

  auto find_fs_hwnd_for_monitor = [&](HMONITOR mon) -> HWND {
    for (const auto& hit : fs_hits) {
      if (hit.monitor == mon)
        return hit.hwnd;
    }
    return nullptr;
  };

  HWND fg = GetForegroundWindow();
  DWORD fg_pid = 0;
  if (fg != nullptr)
    GetWindowThreadProcessId(fg, &fg_pid);
  const bool fg_is_self = is_own_shell_window(fg, fg_pid);
  const bool fg_is_desktop_or_shell =
      !fg_is_self && is_desktop_or_taskbar_focus_hwnd(fg);
  const bool fg_transient_or_null =
      !fg_is_self && !fg_is_desktop_or_shell && is_transient_overlay_window(fg);

  const int64_t now_ms = monotonic_ms();

  bool any_shown = false;
  bool all_panels_hidden = true;
  bool any_valid_panel = false;
  int64_t earliest_unhide_ms = -1;
  int64_t earliest_hide_ms = -1;

  for (auto& entry : g_panels) {
    if (!IsWindow(entry.hwnd))
      continue;
    any_valid_panel = true;
    HMONITOR pmon = MonitorFromWindow(entry.hwnd, MONITOR_DEFAULTTONEAREST);
    const bool ov_open = overview_is_visible_for_monitor(pmon);
    const bool pop_open =
        winome_shell_panel_top_popover_hwnd_for_monitor(pmon) != nullptr;
    HWND raw_fs_hwnd =
        (!all_locked && !ov_open && !pop_open)
            ? find_fs_hwnd_for_monitor(pmon)
            : nullptr;
    const HMONITOR raw_for_panel = (raw_fs_hwnd != nullptr) ? pmon : nullptr;

    if (raw_for_panel != nullptr)
      entry.tracked_fs_hwnd = raw_fs_hwnd;

    FullscreenEvalInput eval_in{};
    eval_in.now_ms = now_ms;
    eval_in.session_locked = all_locked;
    eval_in.overview_open = ov_open;
    eval_in.popover_open = pop_open;
    eval_in.currently_hidden = entry.hidden;
    eval_in.raw_fullscreen_mon = raw_for_panel;
    eval_in.immediate_hide = immediate_hide;
    eval_in.tracked_fs_mon = (entry.tracked_fs_hwnd != nullptr) ? pmon : nullptr;
    if (raw_for_panel == nullptr && !all_locked && !ov_open && !pop_open &&
        entry.hidden) {
      if (entry.tracked_fs_hwnd != nullptr) {
        const bool tracked_gone_or_iconic =
            !IsWindow(entry.tracked_fs_hwnd) ||
            IsIconic(entry.tracked_fs_hwnd);
        const bool desktop_raised =
            !tracked_gone_or_iconic &&
            is_desktop_raised_above_window(entry.tracked_fs_hwnd);
        eval_in.immediate_unhide =
            fg_is_desktop_or_shell || tracked_gone_or_iconic || desktop_raised;
        eval_in.fg_is_transient_or_null = fg_transient_or_null;
        eval_in.fg_owned_by_tracked_fs =
            !fg_is_self && is_owned_by_window(fg, entry.tracked_fs_hwnd);
        eval_in.tracked_fs_still_covering =
            !eval_in.immediate_unhide &&
            is_tracked_fullscreen_still_active(entry.tracked_fs_hwnd, pmon);
      } else if (fg_is_desktop_or_shell) {
        eval_in.immediate_unhide = true;
      }
    }

    const FullscreenEvalResult eval_out = entry.hysteresis.step(eval_in);
    if (!eval_out.hide_all_locked &&
        eval_out.effective_fullscreen_mon == nullptr &&
        entry.hysteresis.pending_hide_deadline_ms < 0) {
      entry.tracked_fs_hwnd = nullptr;
    }
    sync_bg_loc_tracked_fs_flag();

    if (entry.hysteresis.pending_unhide_deadline_ms >= 0) {
      if (earliest_unhide_ms < 0 ||
          entry.hysteresis.pending_unhide_deadline_ms < earliest_unhide_ms) {
        earliest_unhide_ms = entry.hysteresis.pending_unhide_deadline_ms;
      }
    }
    if (entry.hysteresis.pending_hide_deadline_ms >= 0) {
      if (earliest_hide_ms < 0 ||
          entry.hysteresis.pending_hide_deadline_ms < earliest_hide_ms) {
        earliest_hide_ms = entry.hysteresis.pending_hide_deadline_ms;
      }
    }

    const bool want_hide =
        eval_out.hide_all_locked ||
        (eval_out.effective_fullscreen_mon != nullptr &&
         pmon == eval_out.effective_fullscreen_mon);
    if (!want_hide)
      all_panels_hidden = false;
    if (want_hide != entry.hidden) {
      entry.hidden = want_hide;
      g_print("[fs] panel %s primary=%d locked=%d fs_mon=%p ov=%d\n",
              want_hide ? "hide" : "show",
              entry.is_primary ? 1 : 0,
              all_locked ? 1 : 0,
              static_cast<void*>(eval_out.effective_fullscreen_mon),
              ov_open ? 1 : 0);
      if (want_hide) {
        ShowWindow(entry.hwnd, SW_HIDE);
        winome_shell_panel_sync_mirror_for_hwnd(entry.hwnd);
      } else {
        BOOL uncloaked = FALSE;
        DwmSetWindowAttribute(entry.hwnd, DWMWA_CLOAK, &uncloaked,
                              sizeof(uncloaked));
        MONITORINFO pmi{};
        pmi.cbSize = sizeof(pmi);
        if (pmon != nullptr && GetMonitorInfoW(pmon, &pmi)) {
          const int canonical_h =
              resolve_physical_panel_height_for_monitor(pmon, pmi.rcMonitor);
          if (canonical_h > 0) {
            const RECT want =
                compute_primary_panel_rect(pmi.rcMonitor, canonical_h);
            ShellLayerManager::instance().place_and_commit(
                entry.hwnd, ShellLayerBand::L4b_PanelHost, pmon, &want,
                /*show_window=*/true, /*activate=*/false);
          }
        }
        ShowWindow(entry.hwnd, SW_SHOWNOACTIVATE);
        winome_shell_panel_sync_mirror_for_hwnd(entry.hwnd);
        // Never call synchronous RedrawWindow(RDW_UPDATENOW) here: it forces a
        // blocking WM_PAINT right in the middle of Overview opening. Queue an
        // async GTK/DComp redraw and only schedule delayed workarea/redraw
        // follow-ups when NOT opening Overview (Overview already drives panel
        // repaints and defers SPI_SETWORKAREA until after close).
        winome_shell_panel_mark_unhide_redraw(entry.hwnd);
        if (!ov_open) {
          winome_shell_panel_queue_redraw_all();
          schedule_panel_redraw_followup(120);
          if (entry.is_primary)
            schedule_workarea_retry(80);
        }
        any_shown = true;
      }
    }
  }

  // Only suppress the global hot-corner hook when the session is locked or
  // EVERY monitor's panel is hidden (so a fullscreen app on monitor 1 never
  // disables the hot corner on monitor 2).
  hot_corner_set_suppressed(g_session_locked ||
                            (any_valid_panel && all_panels_hidden));

  if (earliest_unhide_ms >= 0) {
    const int64_t rem = earliest_unhide_ms - monotonic_ms();
    schedule_unhide_debounce(static_cast<int>(std::max<int64_t>(20, rem + 4)));
  } else {
    cancel_unhide_debounce();
  }

  if (earliest_hide_ms >= 0) {
    const int64_t rem = earliest_hide_ms - monotonic_ms();
    schedule_hide_debounce(static_cast<int>(std::max<int64_t>(20, rem + 4)));
  } else {
    cancel_hide_debounce();
  }

  if (any_shown)
    winome::overview_restack();

  // Broadcast deduplicated fullscreen.changed event to subscribed plugins & DEV modules.
  const bool fs_active_now = !g_session_locked && any_panel_currently_hidden();
  const bool fs_quiet_now = fullscreen_watcher_is_game_quiet_active();
  std::string fs_proc_now;
  if (fs_active_now) {
    HWND fs_hwnd = nullptr;
    for (const auto& entry : g_panels) {
      if (entry.hidden && entry.tracked_fs_hwnd != nullptr &&
          IsWindow(entry.tracked_fs_hwnd)) {
        fs_hwnd = entry.tracked_fs_hwnd;
        break;
      }
    }
    if (fs_hwnd != nullptr) {
      DWORD fpid = 0;
      GetWindowThreadProcessId(fs_hwnd, &fpid);
      fs_proc_now = resolve_process_basename_utf8(fpid);
    }
  }
  const bool fs_diff = !g_has_emitted_fs_state ||
                       fs_active_now != g_last_emitted_fs_active ||
                       fs_quiet_now != g_last_emitted_fs_quiet ||
                       fs_proc_now != g_last_emitted_fs_proc;
  const bool had_fs_baseline = g_has_emitted_fs_state;
  g_has_emitted_fs_state = true;
  g_last_emitted_fs_active = fs_active_now;
  g_last_emitted_fs_quiet = fs_quiet_now;
  g_last_emitted_fs_proc = fs_proc_now;
  if (had_fs_baseline && fs_diff)
    plugin_host_emit_fullscreen_changed(fs_active_now, fs_quiet_now, fs_proc_now);
}

}  // namespace

void set_expected_panel_height(int height) {
  if (height > 0) {
    const LONG prev = InterlockedExchange(&g_expected_panel_height,
                                          static_cast<LONG>(height));
    if (prev != static_cast<LONG>(height))
      g_appbar_needs_sync = true;
  }
}

void evaluate_fullscreen_state(void) {
  evaluate_fullscreen_state_impl(false);
}

void evaluate_fullscreen_state_immediate(void) {
  evaluate_fullscreen_state_impl(true);
}

namespace {

bool resolve_fullscreen_target_monitor(HWND target_hwnd, HMONITOR* out_mon) {
  if (target_hwnd == nullptr || !IsWindow(target_hwnd) ||
      !IsWindowVisible(target_hwnd) || IsIconic(target_hwnd) ||
      is_window_cloaked(target_hwnd)) {
    return false;
  }

  DWORD pid = 0;
  GetWindowThreadProcessId(target_hwnd, &pid);
  if (pid == 0 || pid == GetCurrentProcessId())
    return false;
  if (is_desktop_window(target_hwnd))
    return false;
  wchar_t cls[64] = {0};
  if (GetClassNameW(target_hwnd, cls, 64) > 0 &&
      is_system_zorder_overlay_class(cls)) {
    return false;
  }
  const LONG_PTR style = GetWindowLongPtrW(target_hwnd, GWL_STYLE);
  const LONG_PTR ex_style = GetWindowLongPtrW(target_hwnd, GWL_EXSTYLE);
  if ((style & WS_CHILD) != 0 ||
      (ex_style &
       (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0) {
    return false;
  }
  if (is_transient_overlay_window(target_hwnd) ||
      winome::is_overview_default_blacklisted_hwnd(target_hwnd, true)) {
    return false;
  }

  HMONITOR fs_mon = nullptr;
  if (!covers_monitor(target_hwnd, &fs_mon) || fs_mon == nullptr)
    return false;
  if (out_mon != nullptr)
    *out_mon = fs_mon;
  return true;
}

}  // namespace

bool is_fullscreen_target_window(HWND target_hwnd) {
  return resolve_fullscreen_target_monitor(target_hwnd, nullptr);
}

void prehide_panel_for_fullscreen_target(HWND target_hwnd,
                                         bool allow_during_overview_hide) {
  if (g_panels.empty() || g_session_locked)
    return;

  HMONITOR fs_mon = nullptr;
  if (!resolve_fullscreen_target_monitor(target_hwnd, &fs_mon))
    return;

  if ((!allow_during_overview_hide && overview_is_visible_for_monitor(fs_mon)) ||
      winome_shell_panel_top_popover_hwnd_for_monitor(fs_mon) != nullptr) {
    return;
  }

  bool all_panels_hidden = true;
  bool any_valid_panel = false;
  for (auto& entry : g_panels) {
    if (!IsWindow(entry.hwnd))
      continue;
    any_valid_panel = true;
    HMONITOR pmon = MonitorFromWindow(entry.hwnd, MONITOR_DEFAULTTONEAREST);
    if (pmon == fs_mon) {
      entry.tracked_fs_hwnd = target_hwnd;
      sync_bg_loc_tracked_fs_flag();
      entry.hysteresis.pending_hide_deadline_ms = -1;
      entry.hysteresis.pending_hide_mon = nullptr;
      entry.hysteresis.pending_unhide_deadline_ms = -1;
      if (!entry.hidden) {
        entry.hidden = true;
        ShowWindow(entry.hwnd, SW_HIDE);
        winome_shell_panel_sync_mirror_for_hwnd(entry.hwnd);
        g_print("[fs] panel pre-hide primary=%d fs_mon=%p target=%p\n",
                entry.is_primary ? 1 : 0, static_cast<void*>(fs_mon),
                static_cast<void*>(target_hwnd));
      }
    }
    if (!entry.hidden)
      all_panels_hidden = false;
  }
  if (any_valid_panel && all_panels_hidden)
    hot_corner_set_suppressed(true);
}

void notify_show_desktop_hint_async(void) {
  g_main_context_invoke(
      nullptr,
      +[](gpointer) -> gboolean {
        if (!g_panels.empty()) {
          evaluate_fullscreen_state();
          schedule_show_desktop_recheck();
        }
        return G_SOURCE_REMOVE;
      },
      nullptr);
}

void register_panel_window(HWND panel_hwnd) {
  if (panel_hwnd == nullptr)
    return;
  attach_panel_subclass(panel_hwnd);
  for (const auto& entry : g_panels) {
    if (entry.hwnd == panel_hwnd)
      return;
  }
  PanelTrackEntry entry{};
  entry.hwnd = panel_hwnd;
  entry.is_primary = g_panels.empty();
  g_panels.push_back(entry);
  evaluate_fullscreen_state_impl(true);
  HMONITOR pmon = MonitorFromWindow(panel_hwnd, MONITOR_DEFAULTTONEAREST);
  if (pmon != nullptr && !panel_hidden_for_monitor(pmon))
    refit_maximized_windows_for_monitor(pmon);
}

void unregister_panel_window(HWND panel_hwnd) {
  detach_panel_subclass(panel_hwnd);
  g_panels.erase(
      std::remove_if(g_panels.begin(), g_panels.end(),
                     [&](const PanelTrackEntry& e) {
                       return e.hwnd == panel_hwnd;
                     }),
      g_panels.end());
}

void set_session_locked(bool locked) {
  g_session_locked = locked;
  if (locked)
    hot_corner_set_suppressed(true);
  else
    g_workarea_guard.note_resume_or_unlock(monotonic_ms());
  evaluate_fullscreen_state();
  if (!locked) {
    winome_shell_panel_queue_redraw_all();
    schedule_panel_redraw_followup(120);
  }
}

void reassert_panel_workarea_now(void) {
  reassert_primary_workarea_and_styles();
}

void notify_workarea_explorer_restarted(void) {
  g_workarea_guard.note_topology_or_shell_reset();
  monitor_manager_reset_secondary_workarea_guards();
  cancel_workarea_retry();
  g_last_display_change_ms = monotonic_ms();
  g_appbar_needs_sync = false;
  const std::vector<AppBarBandTarget> desired = collect_desired_appbar_targets();
  if (!desired.empty()) {
    g_last_appbar_targets = desired;
    appbar_worker_on_explorer_restarted_async(desired);
  } else {
    g_last_appbar_targets.clear();
    g_appbar_needs_sync = true;
  }
  reassert_primary_workarea_and_styles();
}

void refit_windows_for_monitor(HMONITOR target_mon,
                               bool bypass_rate_limit,
                               const RECT* prev_work) {
  if (target_mon == nullptr)
    return;
  if (prev_work != nullptr) {
    notify_app_windows_workarea_changed(target_mon);
    g_refit_guard.note_workarea_changed();
    bypass_rate_limit = true;
  }
  refit_maximized_windows_for_monitor(target_mon, bypass_rate_limit, prev_work);
}

bool monitor_has_background_fullscreen(HMONITOR target_mon) {
  return has_background_fullscreen_window_on_monitor(target_mon);
}

void note_workarea_resume_or_unlock(void) {
  g_workarea_guard.note_resume_or_unlock(monotonic_ms());
}

void reset_workarea_assert_guard(void) {
  g_workarea_guard.note_topology_or_shell_reset();
  monitor_manager_reset_secondary_workarea_guards();
  g_last_display_change_ms = monotonic_ms();
  g_appbar_needs_sync = true;
  cancel_workarea_retry();
}

int workarea_coalesce_delay_ms(void) {
  return g_workarea_guard.coalesce_delay_ms(monotonic_ms());
}

bool panel_hidden(void) {
  if (g_session_locked)
    return true;
  for (const auto& entry : g_panels) {
    if (entry.is_primary)
      return entry.hidden;
  }
  return false;
}

bool panel_hidden_for_monitor(HMONITOR mon) {
  if (g_session_locked)
    return true;
  for (const auto& entry : g_panels) {
    if (MonitorFromWindow(entry.hwnd, MONITOR_DEFAULTTONEAREST) == mon)
      return entry.hidden;
  }
  return false;
}

bool panel_hidden_or_hiding_for_monitor(HMONITOR mon) {
  if (g_session_locked)
    return true;
  for (const auto& entry : g_panels) {
    if (MonitorFromWindow(entry.hwnd, MONITOR_DEFAULTTONEAREST) == mon) {
      return entry.hidden || entry.hysteresis.pending_hide_deadline_ms >= 0;
    }
  }
  return false;
}

void start_fullscreen_watcher(HWND primary_panel_hwnd) {
  g_panels.clear();
  if (primary_panel_hwnd != nullptr) {
    attach_panel_subclass(primary_panel_hwnd);
    PanelTrackEntry entry{};
    entry.hwnd = primary_panel_hwnd;
    entry.is_primary = true;
    g_panels.push_back(entry);
  }

  if (g_fg_hook == nullptr) {
    g_fg_hook = SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
        fg_win_event_proc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
  }
  start_bg_loc_hook_thread();
  if (g_state_hook == nullptr) {
    g_state_hook = SetWinEventHook(
        EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr,
        fg_win_event_proc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
  }
  if (g_movesize_hook == nullptr) {
    g_movesize_hook = SetWinEventHook(
        EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND, nullptr,
        fg_win_event_proc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
  }
  if (g_hide_hook == nullptr) {
    g_hide_hook = SetWinEventHook(
        EVENT_OBJECT_HIDE, EVENT_OBJECT_HIDE, nullptr,
        fg_win_event_proc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
  }
  if (g_cloak_hook == nullptr) {
    g_cloak_hook = SetWinEventHook(
        EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED, nullptr,
        fg_win_event_proc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
  }
  if (g_focus_hook == nullptr) {
    g_focus_hook = SetWinEventHook(
        EVENT_OBJECT_FOCUS, EVENT_OBJECT_FOCUS, nullptr,
        fg_win_event_proc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
  }

  // Start dedicated background AppBar worker before initial workarea
  // reservation so ABM_NEW/ABM_QUERYPOS/ABM_SETPOS never touch GTK UI thread.
  AppBarWorkerCallbacks ab_cbs{};
  ab_cbs.on_pos_changed = on_appbar_pos_changed;
  g_appbar_needs_sync = true;
  g_last_appbar_targets.clear();
  appbar_worker_start(ab_cbs);

  // Evaluate Z-order fullscreen state FIRST (with immediate hide) so a
  // pre-existing fullscreen window hides the panel immediately before
  // SPI_SETWORKAREA is asserted or settle-grace suppresses zoomed checks.
  evaluate_fullscreen_state_impl(true);
  if (!primary_panel_hidden_or_hiding()) {
    reassert_primary_workarea_and_styles();
    if (primary_panel_hwnd != nullptr && IsWindow(primary_panel_hwnd)) {
      HMONITOR pmon =
          MonitorFromWindow(primary_panel_hwnd, MONITOR_DEFAULTTONEAREST);
      if (pmon != nullptr)
        refit_maximized_windows_for_monitor(pmon, true, nullptr);
    }
  }
  // Low-frequency 10s maintenance backstop + ultra-lightweight 2s workarea
  // drift patrol (GetMonitorInfoW equality check only; zero side effects when
  // unchanged; catches secondary-monitor strip resets promptly).
  if (g_tick_source == 0)
    g_tick_source = g_timeout_add(10000, maintenance_tick, nullptr);
  if (g_workarea_drift_tick_source == 0)
    g_workarea_drift_tick_source = g_timeout_add(2000, workarea_drift_tick, nullptr);
}

void stop_fullscreen_watcher(void) {
  cancel_unhide_debounce();
  cancel_hide_debounce();
  cancel_workarea_retry();
  cancel_workarea_settle_eval();
  cancel_drag_trailing_eval();
  cancel_location_eval();
  cancel_fg_refit_trailing();
  cancel_show_desktop_rechecks();
  cancel_panel_redraw_followup();
  cancel_anim_deferred_fs_eval();
  g_pid_name_cache.clear();
  safe_remove_source(&g_fg_plugin_emit_timer);
  safe_remove_source(&g_tick_source);
  safe_remove_source(&g_workarea_drift_tick_source);
  appbar_worker_stop();
  g_appbar_needs_sync = true;
  g_last_appbar_targets.clear();
  if (g_fg_hook != nullptr) {
    UnhookWinEvent(g_fg_hook);
    g_fg_hook = nullptr;
  }
  stop_bg_loc_hook_thread();
  if (g_state_hook != nullptr) {
    UnhookWinEvent(g_state_hook);
    g_state_hook = nullptr;
  }
  if (g_movesize_hook != nullptr) {
    UnhookWinEvent(g_movesize_hook);
    g_movesize_hook = nullptr;
  }
  if (g_hide_hook != nullptr) {
    UnhookWinEvent(g_hide_hook);
    g_hide_hook = nullptr;
  }
  if (g_cloak_hook != nullptr) {
    UnhookWinEvent(g_cloak_hook);
    g_cloak_hook = nullptr;
  }
  if (g_focus_hook != nullptr) {
    UnhookWinEvent(g_focus_hook);
    g_focus_hook = nullptr;
  }
  for (const auto& entry : g_panels)
    detach_panel_subclass(entry.hwnd);
  g_panels.clear();
  g_refit_guard.reset();
  g_session_locked = false;
  g_bg_fs_defer_logged = false;
}

bool fullscreen_watcher_is_game_quiet_active() {
  if (!get_config().game_quiet_mode)
    return false;
  if (any_panel_currently_hidden())
    return true;
  HWND fg = GetForegroundWindow();
  if (fg == nullptr || !IsWindow(fg))
    return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(fg, &pid);
  if (pid == 0 || pid == GetCurrentProcessId())
    return false;
  auto it = g_pid_name_cache.find(pid);
  if (it != g_pid_name_cache.end())
    return is_anticheat_or_game_process_name(it->second.base.c_str());
  return false;
}

}  // namespace winome
