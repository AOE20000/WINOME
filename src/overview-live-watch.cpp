// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "overview-live-watch.h"
#include "config.h"
#include "overview-layout.h"
#include "overview-window-enum.h"
#include "perf-metrics.h"
#include "workspace-manager.h"

#include <glib.h>

#include <vector>

#ifndef EVENT_OBJECT_CLOAKED
#define EVENT_OBJECT_CLOAKED 0x8017
#endif
#ifndef EVENT_OBJECT_UNCLOAKED
#define EVENT_OBJECT_UNCLOAKED 0x8018
#endif

namespace winome {

namespace {

OverviewLiveWatchCallbacks g_live_host{};

HWINEVENTHOOK g_live_hook_obj = nullptr;       // DESTROY..HIDE
HWINEVENTHOOK g_live_hook_name = nullptr;      // NAMECHANGE (delayed title ready)
HWINEVENTHOOK g_live_hook_cloak = nullptr;     // CLOAKED..UNCLOAKED
HWINEVENTHOOK g_live_hook_min = nullptr;       // MINIMIZESTART..MINIMIZEEND
HWINEVENTHOOK g_live_hook_movesize = nullptr;  // MOVESIZEEND (non-linked resize/snap)
// Note: NEVER hook EVENT_OBJECT_LOCATIONCHANGE on the GTK main thread — Windows
// delivers 500-1000Hz OBJID_CURSOR mouse-move events into the UI thread's Win32
// message queue, starving GdkFrameClock during hot-corner/mouse Overview anims.
guint g_live_reconcile_timer = 0;
guint g_live_poll_timer = 0;
bool g_live_watch_active = false;
gint64 g_live_last_ws_switch_us = 0;
gint64 g_live_last_rebuild_us = 0;
std::vector<OverviewWindowStamp> g_live_window_stamps;

bool
lw_any_open (void)
{
  return g_live_host.any_open != nullptr && g_live_host.any_open ();
}

bool
lw_any_visible_or_animating (void)
{
  return g_live_host.any_visible_or_animating != nullptr &&
         g_live_host.any_visible_or_animating ();
}

bool
lw_any_busy (void)
{
  return g_live_host.any_busy_for_live_refresh != nullptr &&
         g_live_host.any_busy_for_live_refresh ();
}

std::vector<OverviewWindowStamp>
build_stamps_from_windows (const std::vector<OvWindowInfo> &windows,
                           const RECT *rect_offset = nullptr)
{
  constexpr DWORD kFrameStyleMask =
      WS_MAXIMIZE | WS_CAPTION | WS_THICKFRAME | WS_POPUP | WS_BORDER;
  std::vector<OverviewWindowStamp> stamps;
  stamps.reserve (windows.size ());
  for (const OvWindowInfo &w : windows) {
    OverviewWindowStamp s;
    s.hwnd = w.hwnd;
    s.monitor = MonitorFromWindow (w.hwnd, MONITOR_DEFAULTTONEAREST);
    s.minimized = (IsIconic (w.hwnd) != FALSE);
    s.cloaked = window_cloaked_flags (w.hwnd);
    s.maximized = (IsZoomed (w.hwnd) != FALSE);
    s.frame_style =
        static_cast<DWORD> (GetWindowLongPtrW (w.hwnd, GWL_STYLE)) &
        kFrameStyleMask;
    s.workspace = ws::window_workspace (w.hwnd, s.monitor);
    s.frame_rect = w.rect;
    if (rect_offset != nullptr)
      OffsetRect (&s.frame_rect, rect_offset->left, rect_offset->top);
    stamps.push_back (s);
  }
  return stamps;
}

std::vector<OverviewWindowStamp>
capture_live_window_stamps (
    const SharedOpenSnapshot *shared_snap = nullptr,
    const std::vector<OvWindowInfo> *known_global_windows = nullptr,
    const RECT *known_rect_offset = nullptr)
{
  if (shared_snap != nullptr && shared_snap->valid) {
    return build_stamps_from_windows (shared_snap->global_windows);
  }
  if (known_global_windows != nullptr) {
    return build_stamps_from_windows (*known_global_windows, known_rect_offset);
  }
  std::vector<OvWindowInfo> windows;
  EnumContext ctx{
      nullptr, RECT{0, 0, 0, 0}, &windows,
      /*vd_filter=*/false,
      /*include_cloaked=*/true,
      /*use_blacklist=*/get_config ().overview_window_blacklist,
      /*filter_monitor=*/false,
  };
  EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));
  return build_stamps_from_windows (windows);
}

bool
is_live_tracked_hwnd (HWND hwnd)
{
  for (const OverviewWindowStamp &s : g_live_window_stamps) {
    if (s.hwnd == hwnd)
      return true;
  }
  return false;
}

void reconcile_live_windows_now (void);

gboolean
live_window_reconcile_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_live_reconcile_timer = 0;
  reconcile_live_windows_now ();
  return G_SOURCE_REMOVE;
}

void
schedule_live_window_reconcile (guint delay_ms)
{
  if (!g_live_watch_active)
    return;
  if (g_live_reconcile_timer != 0)
    g_source_remove (g_live_reconcile_timer);
  g_live_reconcile_timer =
      g_timeout_add (delay_ms, live_window_reconcile_cb, nullptr);
}

gboolean
live_window_poll_cb (gpointer user_data G_GNUC_UNUSED)
{
  if (!g_live_watch_active) {
    g_live_poll_timer = 0;
    return G_SOURCE_REMOVE;
  }
  if (!lw_any_open ()) {
    if (lw_any_visible_or_animating ())
      return G_SOURCE_CONTINUE;
    g_live_poll_timer = 0;
    stop_live_window_watch ();
    return G_SOURCE_REMOVE;
  }
  if (g_live_reconcile_timer != 0)
    return G_SOURCE_CONTINUE;
  reconcile_live_windows_now ();
  return G_SOURCE_CONTINUE;
}

void
reconcile_live_windows_now (void)
{
  if (!g_live_watch_active)
    return;
  if (!lw_any_open ()) {
    if (!lw_any_visible_or_animating ())
      stop_live_window_watch ();
    return;
  }
  if (lw_any_busy ()) {
    schedule_live_window_reconcile (120);
    return;
  }
  const gint64 t0_us = g_get_monotonic_time ();
  std::vector<OverviewWindowStamp> current = capture_live_window_stamps ();
  perf_note_main_thread_stall (
      "ov-live-capture",
      static_cast<double> (g_get_monotonic_time () - t0_us) / 1000.0);
  if (!overview_window_stamps_changed (g_live_window_stamps, current))
    return;
  // Explorer flips DWM_CLOAKED_SHELL (0x2) on windows across desktops right
  // after an Overview workspace switch or dynamic workspace rebuild. If ONLY
  // shell-cloak bits changed within 1200ms of our own switch/rebuild, absorb
  // the updated stamps without firing a spurious full overview rebuild.
  const gint64 now_us = g_get_monotonic_time ();
  const bool recent_ws_or_rebuild =
      (g_live_last_ws_switch_us > 0 &&
       (now_us - g_live_last_ws_switch_us) < 1200LL * 1000LL) ||
      (g_live_last_rebuild_us > 0 &&
       (now_us - g_live_last_rebuild_us) < 1200LL * 1000LL);
  if (recent_ws_or_rebuild &&
      !overview_window_stamps_changed_ignoring_shell_cloak (
          g_live_window_stamps, current)) {
    g_live_window_stamps = std::move (current);
    return;
  }
  g_print ("[ov-live] refresh windows %zu -> %zu\n",
           g_live_window_stamps.size (), current.size ());
  g_live_window_stamps = std::move (current);
  if (g_live_host.refresh_all_open != nullptr)
    g_live_host.refresh_all_open ();
}

bool
is_hwnd_above_own_visible_window (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  HWND cur = GetWindow (hwnd, GW_HWNDNEXT);
  for (int steps = 0; cur != nullptr && steps < 32;
       ++steps, cur = GetWindow (cur, GW_HWNDNEXT)) {
    if (is_our_process (cur) && IsWindowVisible (cur))
      return true;
  }
  return false;
}

void CALLBACK
on_overview_live_window_event (HWINEVENTHOOK hook G_GNUC_UNUSED,
                               DWORD event,
                               HWND hwnd,
                               LONG idObject,
                               LONG idChild,
                               DWORD idEventThread G_GNUC_UNUSED,
                               DWORD dwmsEventTime G_GNUC_UNUSED)
{
  if (!g_live_watch_active || !lw_any_open () || hwnd == nullptr ||
      idObject != OBJID_WINDOW || idChild != CHILDID_SELF) {
    return;
  }

  if (event == EVENT_OBJECT_DESTROY) {
    if (is_live_tracked_hwnd (hwnd))
      schedule_live_window_reconcile (120);
    return;
  }

  if (is_our_process (hwnd))
    return;
  if ((GetWindowLongPtrW (hwnd, GWL_STYLE) & WS_CHILD) != 0)
    return;

  if (is_live_tracked_hwnd (hwnd)) {
    // Routine title updates on already-tracked windows (e.g. browser tabs)
    // do not alter window membership or preview layout.
    if (event == EVENT_OBJECT_NAMECHANGE)
      return;
    if (event == EVENT_SYSTEM_MOVESIZEEND) {
      schedule_live_window_reconcile (120);
      return;
    }
    if ((event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_UNCLOAKED) &&
        g_live_host.restack != nullptr &&
        (!perf_is_shell_animating () ||
         is_hwnd_above_own_visible_window (hwnd))) {
      const gint64 rt0 = g_get_monotonic_time ();
      g_live_host.restack ();
      perf_note_main_thread_stall (
          "ov-live-restack",
          static_cast<double> (g_get_monotonic_time () - rt0) / 1000.0);
    }
    schedule_live_window_reconcile (120);
    return;
  }

  if (event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_UNCLOAKED ||
      event == EVENT_OBJECT_NAMECHANGE || event == EVENT_SYSTEM_MINIMIZEEND) {
    if (IsWindowVisible (hwnd) &&
        (GetWindowLongPtrW (hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0) {
      if ((event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_UNCLOAKED) &&
          g_live_host.restack != nullptr &&
          (!perf_is_shell_animating () ||
           is_hwnd_above_own_visible_window (hwnd))) {
        const gint64 rt0 = g_get_monotonic_time ();
        g_live_host.restack ();
        perf_note_main_thread_stall (
            "ov-live-restack",
            static_cast<double> (g_get_monotonic_time () - rt0) / 1000.0);
      }
      schedule_live_window_reconcile (120);
    }
  }
}

}  // namespace

void
overview_live_watch_set_host_callbacks (const OverviewLiveWatchCallbacks &cbs)
{
  g_live_host = cbs;
}

void
mark_ws_switch_settled_for_live_watch (void)
{
  g_live_last_ws_switch_us = g_get_monotonic_time ();
  if (!g_live_watch_active)
    return;
  if (g_live_reconcile_timer != 0) {
    g_source_remove (g_live_reconcile_timer);
    g_live_reconcile_timer = 0;
  }
  g_live_window_stamps = capture_live_window_stamps ();
}

void
request_live_window_reconcile_soon (unsigned int delay_ms)
{
  if (!g_live_watch_active || !lw_any_open ())
    return;
  schedule_live_window_reconcile (delay_ms);
}

void
sync_live_window_stamps_after_rebuild (
    const SharedOpenSnapshot *shared_snap,
    const std::vector<OvWindowInfo> *known_global_windows,
    const RECT *known_rect_offset)
{
  g_live_last_rebuild_us = g_get_monotonic_time ();
  if (!g_live_watch_active)
    return;
  if (g_live_reconcile_timer != 0) {
    g_source_remove (g_live_reconcile_timer);
    g_live_reconcile_timer = 0;
  }
  g_live_window_stamps = capture_live_window_stamps (
      shared_snap, known_global_windows, known_rect_offset);
}

void
start_live_window_watch (
    const SharedOpenSnapshot *shared_snap,
    const std::vector<OvWindowInfo> *known_global_windows,
    const RECT *known_rect_offset)
{
  if (g_live_watch_active)
    return;
  g_live_watch_active = true;
  // Always seed the baseline immediately at placement time (reusing
  // shared_snap->global_windows or single-monitor all_windows when available
  // to avoid redundant EnumWindows).
  g_live_window_stamps = capture_live_window_stamps (
      shared_snap, known_global_windows, known_rect_offset);

  const DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
  g_live_hook_obj = SetWinEventHook (EVENT_OBJECT_DESTROY, EVENT_OBJECT_HIDE,
                                     nullptr, on_overview_live_window_event,
                                     0, 0, flags);
  g_live_hook_name = SetWinEventHook (EVENT_OBJECT_NAMECHANGE,
                                      EVENT_OBJECT_NAMECHANGE, nullptr,
                                      on_overview_live_window_event, 0, 0,
                                      flags);
  g_live_hook_cloak = SetWinEventHook (EVENT_OBJECT_CLOAKED,
                                       EVENT_OBJECT_UNCLOAKED, nullptr,
                                       on_overview_live_window_event, 0, 0,
                                       flags);
  g_live_hook_min = SetWinEventHook (EVENT_SYSTEM_MINIMIZESTART,
                                     EVENT_SYSTEM_MINIMIZEEND, nullptr,
                                     on_overview_live_window_event, 0, 0,
                                     flags);
  g_live_hook_movesize = SetWinEventHook (EVENT_SYSTEM_MOVESIZEEND,
                                          EVENT_SYSTEM_MOVESIZEEND, nullptr,
                                          on_overview_live_window_event, 0, 0,
                                          flags);
  if (g_live_poll_timer == 0)
    g_live_poll_timer = g_timeout_add (750, live_window_poll_cb, nullptr);
  g_print ("[ov-live] watch start windows=%zu hooks=%d%d%d%d%d\n",
           g_live_window_stamps.size (),
           g_live_hook_obj != nullptr ? 1 : 0,
           g_live_hook_name != nullptr ? 1 : 0,
           g_live_hook_cloak != nullptr ? 1 : 0,
           g_live_hook_min != nullptr ? 1 : 0,
           g_live_hook_movesize != nullptr ? 1 : 0);
}

void
stop_live_window_watch (void)
{
  const bool was_active = g_live_watch_active;
  g_live_watch_active = false;
  if (g_live_reconcile_timer != 0) {
    g_source_remove (g_live_reconcile_timer);
    g_live_reconcile_timer = 0;
  }
  if (g_live_poll_timer != 0) {
    g_source_remove (g_live_poll_timer);
    g_live_poll_timer = 0;
  }
  if (g_live_hook_obj != nullptr) {
    UnhookWinEvent (g_live_hook_obj);
    g_live_hook_obj = nullptr;
  }
  if (g_live_hook_name != nullptr) {
    UnhookWinEvent (g_live_hook_name);
    g_live_hook_name = nullptr;
  }
  if (g_live_hook_cloak != nullptr) {
    UnhookWinEvent (g_live_hook_cloak);
    g_live_hook_cloak = nullptr;
  }
  if (g_live_hook_min != nullptr) {
    UnhookWinEvent (g_live_hook_min);
    g_live_hook_min = nullptr;
  }
  if (g_live_hook_movesize != nullptr) {
    UnhookWinEvent (g_live_hook_movesize);
    g_live_hook_movesize = nullptr;
  }
  g_live_window_stamps.clear ();
  if (was_active)
    g_print ("[ov-live] watch stop\n");
}

void
sync_live_window_watch (
    bool refresh_if_already_watching,
    const SharedOpenSnapshot *shared_snap,
    const std::vector<OvWindowInfo> *known_global_windows,
    const RECT *known_rect_offset)
{
  if (lw_any_open ()) {
    const bool was_active = g_live_watch_active;
    start_live_window_watch (shared_snap, known_global_windows,
                             known_rect_offset);
    if (was_active && refresh_if_already_watching) {
      // Do NOT overwrite g_live_window_stamps while another view is already
      // open or re-opening — schedule a reconcile instead so newly created
      // windows are never absorbed without refreshing open views.
      schedule_live_window_reconcile (60);
    }
  } else if (!lw_any_visible_or_animating ()) {
    stop_live_window_watch ();
  }
}

void
refresh_live_window_stamps_if_watching (void)
{
  if (g_live_watch_active)
    g_live_window_stamps = capture_live_window_stamps ();
}

}  // namespace winome
