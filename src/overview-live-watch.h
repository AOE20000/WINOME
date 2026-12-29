// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Live WinEventHook window watcher (active only while at least one Overview
// is open) extracted from overview.cpp (Item #65 Stage 3).

#pragma once

#include <windows.h>

namespace winome {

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

void start_live_window_watch (void);
void stop_live_window_watch (void);
void sync_live_window_watch (bool refresh_if_already_watching = false);
void mark_ws_switch_settled_for_live_watch (void);
void populate_deferred_live_stamps_if_needed (void);
void sync_live_window_stamps_after_rebuild (void);
void refresh_live_window_stamps_if_watching (void);

}  // namespace winome
