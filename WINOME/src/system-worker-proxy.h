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

// Called when a HID Consumer Control brightness key (0x006F / 0x0070) is
// pressed: clears Quick Settings suppression and ensures the GNOME brightness
// OSD displays even at 0%/100% bounds where WMI emits no delta.
void system_proxy_note_hardware_brightness_key();

// Called when win-event-hook suppresses Explorer's bottom-center hardware OSD
// flyout: on ACPI EC laptops where Fn+Brightness at 0%/100% emits neither a
// HID report nor a WmiMonitorBrightnessEvent, falls back to displaying the
// GNOME brightness OSD when brightness is at 0%/100% and no volume/airplane
// or workspace-switch/shell-hotkey event explains the flyout.
void system_proxy_note_hardware_flyout_suppressed();

// Lock-free timestamps noting a recent workspace switch or Win/lock-key shell
// hotkey so Explorer's Virtual Desktop Banner ("Desktop 2") or lock/shell
// toasts are never mistaken for a 0%/100% brightness key press.
void system_proxy_note_workspace_switch();
void system_proxy_note_shell_hotkey();

}  // namespace winome
