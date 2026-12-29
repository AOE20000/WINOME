// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "overview-window-enum.h"
#include "config.h"
#include "host-utils.h"
#include "monitor-manager.h"
#include "overview-secondary.h"
#include "overview-thumbs.h"

#include <dwmapi.h>
#include <glib.h>

#include <algorithm>

namespace winome {

namespace {

bool g_in_dynamic_ws_sync = false;

}  // namespace

bool
is_our_process (HWND hwnd)
{
  DWORD pid = 0;
  GetWindowThreadProcessId (hwnd, &pid);
  return pid == GetCurrentProcessId ();
}

bool
is_alt_tab_window (HWND hwnd)
{
  const bool sw_hidden = winome::ws::is_software_hidden (hwnd);
  if (!IsWindowVisible (hwnd) && !sw_hidden)
    return false;

  if (!sw_hidden) {
    HWND try_ = GetAncestor (hwnd, GA_ROOTOWNER);
    HWND walk = nullptr;
    while (try_ != walk) {
      walk = try_;
      try_ = GetLastActivePopup (walk);
      if (IsWindowVisible (try_))
        break;
    }
    if (walk != hwnd)
      return false;
  }

  if (GetWindowLong (hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)
    return false;

  return true;
}

DWORD
window_cloaked_flags (HWND hwnd)
{
  DWORD cloaked = 0;
  DwmGetWindowAttribute (hwnd, DWMWA_CLOAKED, &cloaked, sizeof (cloaked));
  return cloaked;
}

bool
is_cloaked (HWND hwnd)
{
  return window_cloaked_flags (hwnd) != 0;
}

// The visible frame bounds (no invisible DWM resize borders); the restored
// placement for minimized windows. Matches MetaWindow's frame rect usage in
// workspace.js bounding boxes.
RECT
window_rect (HWND hwnd)
{
  RECT r = {0, 0, 0, 0};
  if (IsIconic (hwnd)) {
    WINDOWPLACEMENT wp{};
    wp.length = sizeof (wp);
    if (GetWindowPlacement (hwnd, &wp)) {
      HMONITOR mon = MonitorFromWindow (hwnd, MONITOR_DEFAULTTONEAREST);
      MONITORINFO mi{};
      mi.cbSize = sizeof (mi);
      if (mon != nullptr && GetMonitorInfoW (mon, &mi)) {
        return compute_restored_window_rect (wp.rcNormalPosition, wp.flags,
                                             mi.rcMonitor, mi.rcWork);
      }
      return wp.rcNormalPosition;
    }
  }

  if (SUCCEEDED (DwmGetWindowAttribute (hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r,
                                        sizeof (r))))
    return r;

  GetWindowRect (hwnd, &r);
  return r;
}

HMONITOR
resolve_window_monitor_for_overview (HWND hwnd, const RECT &r)
{
  // In Independent mode, trust the workspace model's authoritative monitor
  // (critical during the 800ms SWP_ASYNCWINDOWPOS cross-monitor transfer grace
  // window so fullscreen windows never vanish from Overview, #56).
  if (HMONITOR model_mon = ws::window_model_monitor (hwnd))
    return model_mon;
  return MonitorFromRect (&r, MONITOR_DEFAULTTONEAREST);
}

bool
rects_intersect_nonempty (const RECT &a, const RECT &b)
{
  return a.left < b.right && a.right > b.left && a.top < b.bottom &&
         a.bottom > b.top;
}

void
project_midflight_rect_onto_monitor (RECT *r, const RECT &mon_rect)
{
  if (r == nullptr || rects_intersect_nonempty (*r, mon_rect))
    return;
  const int mw = std::max<int> (mon_rect.right - mon_rect.left, 100);
  const int mh = std::max<int> (mon_rect.bottom - mon_rect.top, 100);
  const int w = std::min<int> (std::max<int> (r->right - r->left, 160), mw);
  const int h = std::min<int> (std::max<int> (r->bottom - r->top, 120), mh);
  const int x = mon_rect.left + (mw - w) / 2;
  const int y = mon_rect.top + (mh - h) / 2;
  *r = RECT{x, y, x + w, y + h};
}

BOOL CALLBACK
collect_windows (HWND hwnd, LPARAM lparam)
{
  EnumContext *ctx = reinterpret_cast<EnumContext *> (lparam);

  if (is_our_process (hwnd) || !is_alt_tab_window (hwnd))
    return TRUE;

  if (is_overview_default_blacklisted_hwnd (hwnd, ctx->use_blacklist))
    return TRUE;

  const DWORD cloaked = window_cloaked_flags (hwnd);
  // App-cloaked (DWM_CLOAKED_APP = 0x1, e.g. suspended/pre-launched UWP) and
  // inherited-cloaked (0x4) windows are never real user windows on any desktop.
  if ((cloaked & (0x1u | 0x4u)) != 0)
    return TRUE;

  if (ctx->vd_filter) {
    if (!ws::window_on_active_workspace (hwnd, ctx->monitor) || cloaked != 0)
      return TRUE;
  } else if (!ctx->include_cloaked) {
    if (cloaked != 0 && !ws::is_window_in_move_grace (hwnd))
      return TRUE;
  }

  RECT r = window_rect (hwnd);
  if (r.right - r.left <= 0 || r.bottom - r.top <= 0)
    return TRUE;

  if (ctx->filter_monitor) {
    if (resolve_window_monitor_for_overview (hwnd, r) != ctx->monitor)
      return TRUE;
    project_midflight_rect_onto_monitor (&r, ctx->monitor_rect);
  }

  OffsetRect (&r, -ctx->monitor_rect.left, -ctx->monitor_rect.top);
  ctx->windows->push_back (OvWindowInfo{hwnd, r});
  return TRUE;
}

bool
overview_in_dynamic_ws_sync (void)
{
  return g_in_dynamic_ws_sync;
}

SharedOpenSnapshot
capture_shared_open_snapshot (void)
{
  const gint64 snap_t0 = g_get_monotonic_time ();
  SharedOpenSnapshot snap{};
  snap.mode = ws::effective_mode ();
  if (snap.mode == ws::MultiMonitorWorkspaceMode::Independent) {
    // Reconcile Independent workspace model ONCE across all monitors and
    // perform ONE global EnumWindows pass so linked multi-monitor opening
    // avoids 2*N redundant EnumWindows + OpenProcess passes.
    ws::sync_dynamic_workspaces_all ();
    std::vector<OvWindowInfo> raw_global;
    EnumContext ctx{nullptr, RECT{0, 0, 0, 0}, &raw_global, false, true,
                    winome::get_config ().overview_window_blacklist, false};
    EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));
    snap.global_windows.reserve (raw_global.size ());
    snap.window_monitors.reserve (raw_global.size ());
    snap.window_desktops.reserve (raw_global.size ());
    snap.window_cloaked.reserve (raw_global.size ());
    for (const OvWindowInfo &w : raw_global) {
      HMONITOR mon = resolve_window_monitor_for_overview (w.hwnd, w.rect);
      const int d = ws::window_workspace (w.hwnd, mon);
      if (d < 0)
        continue;
      snap.global_windows.push_back (w);
      snap.window_monitors.push_back (mon);
      snap.window_desktops.push_back (d);
      snap.window_cloaked.push_back (0);
      snap.hwnd_desktop_map[w.hwnd] = d;
    }
    snap.valid = true;
    return snap;
  }

  // Single global EnumWindows + single batched COM roundtrip across ALL
  // monitors so linked multi-monitor opening never repeats N COM queries.
  std::vector<OvWindowInfo> raw_global;
  EnumContext ctx{nullptr, RECT{0, 0, 0, 0}, &raw_global, false, true,
                  winome::get_config ().overview_window_blacklist, false};
  EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));
  const gint64 snap_t_enum = g_get_monotonic_time ();

  std::vector<HWND> hwnds;
  hwnds.reserve (raw_global.size ());
  for (const OvWindowInfo &w : raw_global)
    hwnds.push_back (w.hwnd);

  std::vector<vd::DesktopInfo> ds;
  int active_idx = -1;
  std::vector<int> raw_desks;
  vd::query_desktops_and_windows_batch (hwnds, &ds, &active_idx, &raw_desks);
  const gint64 snap_t_vd = g_get_monotonic_time ();

  std::vector<int> global_counts (ds.size (), 0);
  snap.global_windows.reserve (raw_global.size ());
  snap.window_monitors.reserve (raw_global.size ());
  snap.window_desktops.reserve (raw_global.size ());
  snap.window_cloaked.reserve (raw_global.size ());
  snap.hwnd_desktop_map.reserve (raw_global.size ());

  for (size_t i = 0; i < raw_global.size (); ++i) {
    const OvWindowInfo &w = raw_global[i];
    const int d = (i < raw_desks.size () && !ds.empty ()) ? raw_desks[i] : -1;
    const DWORD cloaked = window_cloaked_flags (w.hwnd);
    if (cloaked != 0 && (ds.empty () || d < 0))
      continue;
    if (d >= 0 && d < static_cast<int> (global_counts.size ()))
      ++global_counts[static_cast<size_t> (d)];
    snap.global_windows.push_back (w);
    snap.window_monitors.push_back (
        resolve_window_monitor_for_overview (w.hwnd, w.rect));
    snap.window_desktops.push_back (d);
    snap.window_cloaked.push_back (cloaked);
    if (d >= 0)
      snap.hwnd_desktop_map[w.hwnd] = d;
  }

  const bool can_manage =
      !ds.empty () &&
      vd::vtable_slots_for_build (vd::windows_build_number ())
          .can_manage_desktops;
  bool changed = false;
  if (can_manage) {
    DynamicWorkspacePlan plan =
        compute_dynamic_workspace_plan (global_counts, active_idx);
    const bool defer_prune = ws::is_defer_dynamic_prune ();
    g_in_dynamic_ws_sync = true;
    for (int a = 0; a < plan.append_count; ++a) {
      if (vd::create_desktop ())
        changed = true;
    }
    if (!defer_prune) {
      for (int rm_idx : plan.remove_indices) {
        if (vd::remove_desktop (rm_idx))
          changed = true;
      }
    } else {
      plan.remove_indices.clear ();
    }
    g_in_dynamic_ws_sync = false;

    if (changed) {
      if (plan.remove_indices.empty ()) {
        // Pure trailing desktop creation only appends empty workspaces; no
        // existing window's desktop index changed, so skip per-HWND RPCs.
        std::vector<vd::DesktopInfo> refreshed = vd::desktops ();
        if (!refreshed.empty ())
          ds = std::move (refreshed);
      } else {
        std::vector<HWND> kept_hwnds;
        kept_hwnds.reserve (snap.global_windows.size ());
        for (const OvWindowInfo &w : snap.global_windows)
          kept_hwnds.push_back (w.hwnd);
        std::vector<int> refreshed_desks;
        vd::query_desktops_and_windows_batch (kept_hwnds, &ds, &active_idx,
                                              &refreshed_desks);
        if (refreshed_desks.size () == snap.window_desktops.size ()) {
          snap.window_desktops = std::move (refreshed_desks);
          snap.hwnd_desktop_map.clear ();
          for (size_t i = 0; i < snap.global_windows.size (); ++i) {
            if (snap.window_desktops[i] >= 0)
              snap.hwnd_desktop_map[snap.global_windows[i].hwnd] =
                  snap.window_desktops[i];
          }
        }
      }
    }
  }
  const gint64 snap_t_end = g_get_monotonic_time ();
  const double total_ms = (snap_t_end - snap_t0) / 1000.0;
  if (total_ms >= 35.0) {
    g_print ("[ov-perf] shared_snap total=%.1fms enum=%.1fms vd=%.1fms "
             "dyn=%.1fms win=%zu changed=%d\n",
             total_ms, (snap_t_enum - snap_t0) / 1000.0,
             (snap_t_vd - snap_t_enum) / 1000.0,
             (snap_t_end - snap_t_vd) / 1000.0, raw_global.size (),
             changed ? 1 : 0);
  }

  snap.desktops = std::move (ds);
  snap.active_index = active_idx;
  snap.valid = true;
  return snap;
}

bool
sync_dynamic_workspaces (HMONITOR monitor, const RECT &monitor_rect,
                         std::vector<OvWindowInfo> *out_all,
                         std::vector<int> *out_window_desktop,
                         std::vector<vd::DesktopInfo> *out_desktops,
                         int *out_active_index,
                         std::unordered_map<HWND, int> *out_hwnd_map,
                         const SharedOpenSnapshot *shared_snap)
{
  const ws::MultiMonitorWorkspaceMode mode = ws::effective_mode ();
  if (mode == ws::MultiMonitorWorkspaceMode::Independent) {
    if (shared_snap != nullptr && shared_snap->valid &&
        shared_snap->mode == ws::MultiMonitorWorkspaceMode::Independent) {
      std::vector<vd::DesktopInfo> ds = ws::desktops_for_monitor (monitor);
      std::vector<OvWindowInfo> all;
      std::vector<int> win_desk;
      all.reserve (shared_snap->global_windows.size ());
      win_desk.reserve (shared_snap->global_windows.size ());
      for (size_t i = 0; i < shared_snap->global_windows.size (); ++i) {
        if (shared_snap->window_monitors[i] != monitor)
          continue;
        OvWindowInfo w = shared_snap->global_windows[i];
        project_midflight_rect_onto_monitor (&w.rect, monitor_rect);
        OffsetRect (&w.rect, -monitor_rect.left, -monitor_rect.top);
        const int d = shared_snap->window_desktops[i];
        all.push_back (w);
        win_desk.push_back (d);
        if (out_hwnd_map != nullptr)
          (*out_hwnd_map)[w.hwnd] = d;
      }
      if (out_all != nullptr)
        *out_all = std::move (all);
      if (out_window_desktop != nullptr)
        *out_window_desktop = std::move (win_desk);
      if (out_desktops != nullptr)
        *out_desktops = std::move (ds);
      if (out_active_index != nullptr)
        *out_active_index = ws::active_for_monitor (monitor);
      return false;
    }
    const bool changed = ws::sync_dynamic_workspaces (monitor);
    std::vector<OvWindowInfo> raw_mon;
    EnumContext ctx{monitor, monitor_rect, &raw_mon, false, true,
                    winome::get_config ().overview_window_blacklist, true};
    EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));

    std::vector<vd::DesktopInfo> ds = ws::desktops_for_monitor (monitor);
    std::vector<OvWindowInfo> all;
    std::vector<int> win_desk;
    all.reserve (raw_mon.size ());
    win_desk.reserve (raw_mon.size ());
    for (const OvWindowInfo &w : raw_mon) {
      const int d = ws::window_workspace (w.hwnd, monitor);
      if (d < 0)
        continue;
      all.push_back (w);
      win_desk.push_back (d);
      if (out_hwnd_map != nullptr)
        (*out_hwnd_map)[w.hwnd] = d;
    }
    if (out_all != nullptr)
      *out_all = std::move (all);
    if (out_window_desktop != nullptr)
      *out_window_desktop = std::move (win_desk);
    if (out_desktops != nullptr)
      *out_desktops = std::move (ds);
    if (out_active_index != nullptr)
      *out_active_index = ws::active_for_monitor (monitor);
    return changed;
  }

  if (mode == ws::MultiMonitorWorkspaceMode::PrimaryOnly &&
      monitor != monitor_manager_primary_monitor ()) {
    // GNOME SecondaryMonitorDisplay: fixed secondary monitor without workspace
    // switcher pills.
    std::vector<OvWindowInfo> all;
    if (shared_snap != nullptr && shared_snap->valid) {
      for (size_t i = 0; i < shared_snap->global_windows.size (); ++i) {
        if (shared_snap->window_monitors[i] != monitor)
          continue;
        if (shared_snap->window_cloaked[i] != 0 &&
            !ws::is_window_in_move_grace (shared_snap->global_windows[i].hwnd)) {
          continue;
        }
        OvWindowInfo w = shared_snap->global_windows[i];
        project_midflight_rect_onto_monitor (&w.rect, monitor_rect);
        OffsetRect (&w.rect, -monitor_rect.left, -monitor_rect.top);
        all.push_back (w);
      }
      if (out_hwnd_map != nullptr)
        *out_hwnd_map = shared_snap->hwnd_desktop_map;
    } else {
      EnumContext ctx{monitor, monitor_rect, &all, false, false,
                      winome::get_config ().overview_window_blacklist, true};
      EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));
    }
    std::vector<vd::DesktopInfo> ds = ws::desktops_for_monitor (monitor);
    std::vector<int> win_desk (all.size (), 0);
    if (out_all != nullptr)
      *out_all = std::move (all);
    if (out_window_desktop != nullptr)
      *out_window_desktop = std::move (win_desk);
    if (out_desktops != nullptr)
      *out_desktops = std::move (ds);
    if (out_active_index != nullptr)
      *out_active_index = 0;
    return false;
  }

  // Fast path: reuse a single shared snapshot captured once for all monitors.
  if (shared_snap != nullptr && shared_snap->valid &&
      shared_snap->mode == mode) {
    std::vector<OvWindowInfo> all;
    std::vector<int> win_desk;
    all.reserve (shared_snap->global_windows.size ());
    win_desk.reserve (shared_snap->global_windows.size ());
    for (size_t i = 0; i < shared_snap->global_windows.size (); ++i) {
      if (shared_snap->window_monitors[i] != monitor)
        continue;
      OvWindowInfo w = shared_snap->global_windows[i];
      OffsetRect (&w.rect, -monitor_rect.left, -monitor_rect.top);
      all.push_back (w);
      win_desk.push_back (shared_snap->window_desktops[i]);
    }
    if (out_all != nullptr)
      *out_all = std::move (all);
    if (out_window_desktop != nullptr)
      *out_window_desktop = std::move (win_desk);
    if (out_desktops != nullptr)
      *out_desktops = shared_snap->desktops;
    if (out_active_index != nullptr)
      *out_active_index = shared_snap->active_index;
    if (out_hwnd_map != nullptr)
      *out_hwnd_map = shared_snap->hwnd_desktop_map;
    return false;
  }

  // Single-monitor path: use ONE batched COM query instead of N per-window RPCs.
  SharedOpenSnapshot local = capture_shared_open_snapshot ();
  std::vector<OvWindowInfo> all;
  std::vector<int> win_desk;
  all.reserve (local.global_windows.size ());
  win_desk.reserve (local.global_windows.size ());
  for (size_t i = 0; i < local.global_windows.size (); ++i) {
    if (local.window_monitors[i] != monitor)
      continue;
    OvWindowInfo w = local.global_windows[i];
    OffsetRect (&w.rect, -monitor_rect.left, -monitor_rect.top);
    all.push_back (w);
    win_desk.push_back (local.window_desktops[i]);
  }
  if (out_all != nullptr)
    *out_all = std::move (all);
  if (out_window_desktop != nullptr)
    *out_window_desktop = std::move (win_desk);
  if (out_desktops != nullptr)
    *out_desktops = std::move (local.desktops);
  if (out_active_index != nullptr)
    *out_active_index = local.active_index;
  if (out_hwnd_map != nullptr)
    *out_hwnd_map = std::move (local.hwnd_desktop_map);
  return false;
}

}  // namespace winome
