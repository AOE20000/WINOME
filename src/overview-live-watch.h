// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Live WinEventHook window watcher (active only while at least one Overview
// is open) extracted from overview.cpp (Item #65 Stage 3).

#pragma once

#include <windows.h>

#include <vector>

namespace winome {

struct OvWindowInfo;
struct SharedOpenSnapshot;

struct OverviewLiveWatchCallbacks {
  bool (*any_open) (void) = nullptr;
  bool (*any_visible_or_animating) (void) = nullptr;
  bool (*any_animating) (void) = nullptr;
  bool (*any_busy_for_live_refresh) (void) = nullptr;
  bool (*has_open_view_on_monitor) (HMONITOR mon) = nullptr;
  void (*restack) (void) = nullptr;
  void (*refresh_all_open) (void) = nullptr;
};

void overview_live_watch_set_host_callbacks (
    const OverviewLiveWatchCallbacks &cbs);

void start_live_window_watch (
    const SharedOpenSnapshot *shared_snap = nullptr,
    const std::vector<OvWindowInfo> *known_global_windows = nullptr,
    const RECT *known_rect_offset = nullptr);
void stop_live_window_watch (void);
void sync_live_window_watch (
    bool refresh_if_already_watching = false,
    const SharedOpenSnapshot *shared_snap = nullptr,
    const std::vector<OvWindowInfo> *known_global_windows = nullptr,
    const RECT *known_rect_offset = nullptr);
void mark_ws_switch_settled_for_live_watch (void);
void request_live_window_reconcile_soon (unsigned int delay_ms = 60);
void sync_live_window_stamps_after_rebuild (
    const SharedOpenSnapshot *shared_snap = nullptr,
    const std::vector<OvWindowInfo> *known_global_windows = nullptr,
    const RECT *known_rect_offset = nullptr);
void refresh_live_window_stamps_if_watching (void);

}  // namespace winome
