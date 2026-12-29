// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "overview-live-watch.h"
#include "config.h"
#include "overview-layout.h"
#include "overview-window-enum.h"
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
HWINEVENTHOOK g_live_hook_loc = nullptr;       // LOCATIONCHANGE (maximize/style/bounds)
guint g_live_reconcile_timer = 0;
guint g_live_poll_timer = 0;
bool g_live_watch_active = false;
gint64 g_live_last_ws_switch_us = 0;
gint64 g_live_last_rebuild_us = 0;
bool g_live_stamps_deferred = false;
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
lw_any_animating (void)
{
  return g_live_host.any_animating != nullptr && g_live_host.any_animating ();
}

bool
lw_any_busy (void)
{
  return g_live_host.any_busy_for_live_refresh != nullptr &&
         g_live_host.any_busy_for_live_refresh ();
}

std::vector<OverviewWindowStamp>
capture_live_window_stamps (void)
{
  std::vector<OvWindowInfo> windows;
  EnumContext ctx{
      nullptr, RECT{0, 0, 0, 0}, &windows,
      /*vd_filter=*/false,
      /*include_cloaked=*/true,
      /*use_blacklist=*/get_config ().overview_window_blacklist,
      /*filter_monitor=*/false,
  };
  EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));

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
    stamps.push_back (s);
  }
  return stamps;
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
  std::vector<OverviewWindowStamp> current = capture_live_window_stamps ();
  if (g_live_stamps_deferred) {
    g_live_window_stamps = std::move (current);
    g_live_stamps_deferred = false;
    return;
  }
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
    if (event == EVENT_OBJECT_LOCATIONCHANGE) {
      // Only debounce geometry/style updates for windows on a monitor that is
      // NOT covered by an open Overview (non-linked multi-monitor editing
      // while another display is peeking/showing Overview).
      HMONITOR wmon = MonitorFromWindow (hwnd, MONITOR_DEFAULTTONEAREST);
      if (wmon != nullptr &&
          (g_live_host.has_open_view_on_monitor == nullptr ||
           !g_live_host.has_open_view_on_monitor (wmon))) {
        schedule_live_window_reconcile (180);
      }
      return;
    }
    if (event == EVENT_SYSTEM_MOVESIZEEND) {
      schedule_live_window_reconcile (120);
      return;
    }
    if ((event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_UNCLOAKED) &&
        g_live_host.restack != nullptr) {
      g_live_host.restack ();
    }
    schedule_live_window_reconcile (120);
    return;
  }

  if (event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_UNCLOAKED ||
      event == EVENT_OBJECT_NAMECHANGE || event == EVENT_SYSTEM_MINIMIZEEND) {
    if (IsWindowVisible (hwnd) &&
        (GetWindowLongPtrW (hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0) {
      if ((event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_UNCLOAKED) &&
          g_live_host.restack != nullptr) {
        g_live_host.restack ();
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
populate_deferred_live_stamps_if_needed (void)
{
  if (g_live_watch_active && g_live_stamps_deferred && !lw_any_animating ()) {
    g_live_window_stamps = capture_live_window_stamps ();
    g_live_stamps_deferred = false;
  }
}

void
sync_live_window_stamps_after_rebuild (void)
{
  g_live_last_rebuild_us = g_get_monotonic_time ();
  if (!g_live_watch_active)
    return;
  if (g_live_reconcile_timer != 0) {
    g_source_remove (g_live_reconcile_timer);
    g_live_reconcile_timer = 0;
  }
  g_live_stamps_deferred = false;
  g_live_window_stamps = capture_live_window_stamps ();
}

void
start_live_window_watch (void)
{
  if (g_live_watch_active)
    return;
  g_live_watch_active = true;
  if (lw_any_animating ()) {
    // Avoid a redundant synchronous EnumWindows + DWM attribute pass right
    // inside Overview open setup; WinEvent hooks arm immediately and stamps
    // materialize once the 250ms open animation settles.
    g_live_window_stamps.clear ();
    g_live_stamps_deferred = true;
  } else {
    g_live_window_stamps = capture_live_window_stamps ();
    g_live_stamps_deferred = false;
  }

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
  g_live_hook_loc = SetWinEventHook (EVENT_OBJECT_LOCATIONCHANGE,
                                     EVENT_OBJECT_LOCATIONCHANGE, nullptr,
                                     on_overview_live_window_event, 0, 0,
                                     flags);
  if (g_live_poll_timer == 0)
    g_live_poll_timer = g_timeout_add (750, live_window_poll_cb, nullptr);
  g_print ("[ov-live] watch start windows=%zu hooks=%d%d%d%d%d%d\n",
           g_live_window_stamps.size (),
           g_live_hook_obj != nullptr ? 1 : 0,
           g_live_hook_name != nullptr ? 1 : 0,
           g_live_hook_cloak != nullptr ? 1 : 0,
           g_live_hook_min != nullptr ? 1 : 0,
           g_live_hook_movesize != nullptr ? 1 : 0,
           g_live_hook_loc != nullptr ? 1 : 0);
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
  if (g_live_hook_loc != nullptr) {
    UnhookWinEvent (g_live_hook_loc);
    g_live_hook_loc = nullptr;
  }
  g_live_window_stamps.clear ();
  g_live_stamps_deferred = false;
  if (was_active)
    g_print ("[ov-live] watch stop\n");
}

void
sync_live_window_watch (bool refresh_if_already_watching)
{
  if (lw_any_open ()) {
    const bool was_active = g_live_watch_active;
    start_live_window_watch ();
    if (was_active && refresh_if_already_watching) {
      if (lw_any_animating ()) {
        g_live_stamps_deferred = true;
      } else {
        g_live_stamps_deferred = false;
        g_live_window_stamps = capture_live_window_stamps ();
      }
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
