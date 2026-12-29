// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Alt-Tab window enumeration, DWM visible bounds, cross-monitor midflight
// projection, SharedOpenSnapshot batch query, and dynamic workspace sync
// extracted from overview.cpp (Item #65 Stage 3).

#pragma once

#include "overview-layout.h"
#include "virtual-desktop.h"
#include "workspace-manager.h"

#include <windows.h>

#include <unordered_map>
#include <vector>

namespace winome {

struct EnumContext {
  HMONITOR monitor;
  RECT monitor_rect;
  std::vector<OvWindowInfo> *windows;
  bool vd_filter = false;
  bool include_cloaked = false;
  bool use_blacklist = true;
  bool filter_monitor = true;
};

struct SharedOpenSnapshot {
  bool valid = false;
  ws::MultiMonitorWorkspaceMode mode = ws::MultiMonitorWorkspaceMode::Span;
  std::vector<vd::DesktopInfo> desktops;
  int active_index = -1;
  std::vector<OvWindowInfo> global_windows;  // global screen coordinates
  std::vector<HMONITOR> window_monitors;
  std::vector<int> window_desktops;
  std::vector<DWORD> window_cloaked;
  std::unordered_map<HWND, int> hwnd_desktop_map;
};

bool is_our_process (HWND hwnd);
bool is_alt_tab_window (HWND hwnd);
DWORD window_cloaked_flags (HWND hwnd);
bool is_cloaked (HWND hwnd);
RECT window_rect (HWND hwnd);

HMONITOR resolve_window_monitor_for_overview (HWND hwnd, const RECT &r);
bool rects_intersect_nonempty (const RECT &a, const RECT &b);
void project_midflight_rect_onto_monitor (RECT *r, const RECT &mon_rect);
BOOL CALLBACK collect_windows (HWND hwnd, LPARAM lparam);

bool overview_in_dynamic_ws_sync (void);
SharedOpenSnapshot capture_shared_open_snapshot (void);
bool sync_dynamic_workspaces (
    HMONITOR monitor, const RECT &monitor_rect,
    std::vector<OvWindowInfo> *out_all = nullptr,
    std::vector<int> *out_window_desktop = nullptr,
    std::vector<vd::DesktopInfo> *out_desktops = nullptr,
    int *out_active_index = nullptr,
    std::unordered_map<HWND, int> *out_hwnd_map = nullptr,
    const SharedOpenSnapshot *shared_snap = nullptr);

}  // namespace winome
