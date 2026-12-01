// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shell-side out-of-process proxy for the "system" worker domain
// (winome-worker.exe --domain system). Provides non-blocking snapshot reads
// and optimistic asynchronous mutations for system-status, wifi-networks,
// power-modes, and winrt-bridge so GTK UI never blocks on COM/WLAN/WinRT.

#pragma once

namespace winome {

// Spawns winome-worker.exe --domain system asynchronously (non-blocking).
void system_worker_init();

// Gracefully stops the system worker and joins its supervisor thread.
void system_worker_shutdown();

}  // namespace winome
