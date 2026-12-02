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

// Called when a hardware media volume/mute key (VK_VOLUME_UP/DOWN/MUTE) is
// pressed: clears any Quick Settings suppression window and ensures the GNOME
// volume OSD displays even at 0%/100% bounds where WASAPI emits no delta.
void system_proxy_note_hardware_volume_key();

}  // namespace winome
