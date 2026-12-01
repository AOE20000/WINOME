// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shell-side out-of-process proxy for the "explorer" worker domain
// (winome-worker.exe --domain explorer): Virtual Desktop COM & System Tray UIA.

#pragma once

#include <windows.h>

namespace winome {

void explorer_worker_init();
void explorer_worker_shutdown();

namespace vd {
// Non-blocking async variant for GTK main-thread callers (e.g. popover guard).
void move_window_to_desktop_async(HWND hwnd, int target_index);
}  // namespace vd

}  // namespace winome
