// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Windows data sources for the GNOME-style system status indicators:
// battery (GetSystemPowerStatus) and volume (WASAPI IAudioEndpointVolume).

#pragma once

#include <cstdint>

namespace winome {

// Battery state, mirroring UPower semantics used by gnome-shell status/system.js.
struct BatteryStatus {
  bool present;           // a battery is present
  bool charging;          // AC connected
  int percentage;         // 0..100
};

// Read the current battery status. Returns false if no battery is present.
bool get_battery_status(BatteryStatus* out);

// Get the current system volume as a 0..1 fraction (0 = mute, 1 = 100%).
// Returns false on failure.
bool get_volume(double* out);

// Set the system volume as a 0..1 fraction.
bool set_volume(double fraction);

// Get mute state.
bool get_mute(bool* out);

// Toggle mute.
bool toggle_mute();

// Get Wi-Fi (wireless network) enabled state.
bool get_wifi_enabled(bool* out);

// Get whether any network is connected.
bool get_network_connected(bool* out);

// Get connected network name (SSID), if any.
bool get_network_name(char* out, int out_size);

// Whether any LCD backlight or DDC/CI monitor brightness control is available.
bool has_brightness_control();

// Pure decision helper for background DDC/CI brightness probing:
// - Never starts overlapping probes while @probe_in_flight is true.
// - Probes immediately when unprobed or the primary monitor handle changed.
// - Re-probes unsupported monitors only after 300s (WM_DISPLAYCHANGE clears
//   the cache immediately via invalidate_brightness_cache()).
// - Refreshes supported DDC/CI brightness asynchronously every 5s.
inline bool dxva2_cache_needs_probe(bool probed,
                                    bool supported,
                                    bool same_monitor,
                                    int64_t age_us,
                                    bool probe_in_flight) {
  if (probe_in_flight)
    return false;
  if (!probed || !same_monitor)
    return true;
  constexpr int64_t kUnsupportedRetryUs = 300LL * 1000 * 1000;
  constexpr int64_t kSupportedRefreshUs = 5LL * 1000 * 1000;
  return age_us >= (supported ? kSupportedRefreshUs : kUnsupportedRetryUs);
}

// Get current screen brightness as 0..1 fraction (returns false when unavailable).
bool get_brightness(double* out);

// Non-blocking brightness read for UI threads: reads local \\.\LCD
// immediately, and uses cached DDC/CI state while scheduling any needed
// DDC/CI probe asynchronously on the brightness worker thread.
bool get_brightness_nonblocking(double* out);

// Register an optional callback invoked on the GLib main loop when an
// asynchronous DDC/CI brightness probe updates availability/value.
typedef void (*BrightnessProbeUpdatedCb)();
void set_brightness_probe_updated_cb(BrightnessProbeUpdatedCb cb);

// Set current screen brightness as 0..1 fraction.
bool set_brightness(double fraction);

// Non-blocking latest-value coalesced brightness write (for slider drag).
void set_brightness_async(double fraction);

// Invalidate cached DDC/CI brightness capability (e.g. on display change).
void invalidate_brightness_cache();

// Stop the background brightness worker cleanly on shutdown.
void stop_brightness_worker();

// Get/set Windows dark mode via fine-grained Personalize registry flags
// (AppsUseLightTheme / SystemUsesLightTheme). Never writes or applies
// Windows .theme files and never alters desktop wallpaper/slideshow settings.
bool get_theme_modes(bool* apps_dark, bool* system_dark);
bool set_app_dark_mode(bool dark);
bool set_system_dark_mode(bool dark);
bool get_dark_mode(bool* out);
bool set_dark_mode(bool dark);

struct BluetoothDevice {
  char name[249];
  bool connected;
  bool paired;
};

// Bluetooth radio state and first connected device name (UTF-8).
bool get_bluetooth_status(bool* present, bool* enabled,
                          char* connected_name, int name_size);
bool set_bluetooth_enabled(bool enabled);
int get_bluetooth_devices(BluetoothDevice* out, int max_count);
int get_bluetooth_devices_ex(BluetoothDevice* out, int max_count,
                             bool issue_inquiry);
void sort_bluetooth_devices(BluetoothDevice* devs, int count);

// Windows Night Light (Blue Light Reduction) state.
bool get_night_light(bool* out);
bool set_night_light(bool enabled);

// Do Not Disturb (Focus Assist / shell notification suppression) state.
bool get_do_not_disturb(bool* out);
bool set_do_not_disturb(bool enabled);

// Airplane Mode (system radio master state).
bool get_airplane_mode(bool* out);
bool set_airplane_mode(bool enabled);

// Whether the machine exposes a controllable keyboard backlight.
bool has_keyboard_backlight();

// Lock the workstation (matches gnome-shell SystemActions lock screen).
void lock_screen();

// Sign out / suspend / shutdown / restart (Windows equivalents of the GNOME
// system actions exposed by the power menu).
void log_out();
void suspend_system();
void shutdown_system();
void restart_system();

// System UI language: 'zh' or 'en' (from GetUserDefaultUILanguage).
const char* get_system_language();

// Event-driven WASAPI master volume / mute / default-endpoint change monitor.
using VolumeChangedCallback = void (*)(void* user_data);
void start_volume_monitor();
void stop_volume_monitor();
void add_volume_listener(VolumeChangedCallback cb, void* user_data);
void remove_volume_listener(VolumeChangedCallback cb, void* user_data);

}  // namespace winome
