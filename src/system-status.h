// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Windows data sources for the GNOME-style system status indicators:
// battery (GetSystemPowerStatus) and volume (WASAPI IAudioEndpointVolume).

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace winome {

// Active WASAPI render endpoint (output audio device).
struct AudioOutputDevice {
  char id[128];
  char name[256];
  bool is_default;
};

// Pure helper: case-insensitive ASCII compare (locale/platform independent).
inline int ascii_icmp(const char* a, const char* b) {
  if (a == nullptr && b == nullptr) return 0;
  if (a == nullptr) return -1;
  if (b == nullptr) return 1;
  while (*a && *b) {
    unsigned char ca = static_cast<unsigned char>(*a++);
    unsigned char cb = static_cast<unsigned char>(*b++);
    if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + 32);
    if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + 32);
    if (ca != cb)
      return static_cast<int>(ca) - static_cast<int>(cb);
  }
  return static_cast<int>(static_cast<unsigned char>(*a)) -
         static_cast<int>(static_cast<unsigned char>(*b));
}

// Pure sorting helper: default audio output first, then alphabetical by name.
inline void sort_audio_output_devices(AudioOutputDevice* devs, int count) {
  if (devs == nullptr || count <= 1)
    return;
  std::sort(devs, devs + count,
            [](const AudioOutputDevice& a, const AudioOutputDevice& b) {
              if (a.is_default != b.is_default)
                return a.is_default;
              return ascii_icmp(a.name, b.name) < 0;
            });
}

// Enumerate active audio output devices (sorted: default first).
int get_audio_output_devices(AudioOutputDevice* out, int max_count);

// Switch the system default audio render endpoint (Console, Multimedia, and
// Communications roles) by WASAPI endpoint ID string.
bool set_default_audio_output_device(const char* device_id);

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
  uint64_t address;   // 48-bit Bluetooth MAC (BLUETOOTH_ADDRESS::ullLong)
  bool connected;
  bool paired;
};

// Pure helper: formats a 48-bit Bluetooth address as "AA:BB:CC:DD:EE:FF"
// (or 12-hex compact uppercase "AABBCCDDEEFF" when @with_colons is false).
inline void format_bluetooth_address(uint64_t address,
                                     char* out,
                                     int out_size,
                                     bool with_colons = true) {
  if (out == nullptr || out_size <= 0)
    return;
  const unsigned b5 = static_cast<unsigned>((address >> 40) & 0xFFu);
  const unsigned b4 = static_cast<unsigned>((address >> 32) & 0xFFu);
  const unsigned b3 = static_cast<unsigned>((address >> 24) & 0xFFu);
  const unsigned b2 = static_cast<unsigned>((address >> 16) & 0xFFu);
  const unsigned b1 = static_cast<unsigned>((address >> 8) & 0xFFu);
  const unsigned b0 = static_cast<unsigned>(address & 0xFFu);
  if (with_colons) {
    std::snprintf(out, static_cast<size_t>(out_size),
                  "%02X:%02X:%02X:%02X:%02X:%02X", b5, b4, b3, b2, b1, b0);
  } else {
    std::snprintf(out, static_cast<size_t>(out_size),
                  "%02X%02X%02X%02X%02X%02X", b5, b4, b3, b2, b1, b0);
  }
}

// Pure helper: classifies whether a Windows BLUETOOTH_DEVICE_INFO entry is
// genuinely paired/known. Windows sets fRemembered even for cached unpaired
// inquiry results, whereas fAuthenticated indicates a bonded/paired device.
inline bool is_bluetooth_device_paired(bool authenticated,
                                       bool /*remembered*/,
                                       bool connected) {
  return authenticated || connected;
}

// Bluetooth radio state and first connected device name (UTF-8).
bool get_bluetooth_status(bool* present, bool* enabled,
                          char* connected_name, int name_size);
bool set_bluetooth_enabled(bool enabled);
int get_bluetooth_devices(BluetoothDevice* out, int max_count);
int get_bluetooth_devices_ex(BluetoothDevice* out, int max_count,
                             bool issue_inquiry);
bool set_bluetooth_device_connected(uint64_t address, bool connect);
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

// Sign out / suspend / hibernate / shutdown / restart (Windows equivalents of
// the GNOME system actions exposed by the power menu).
inline constexpr uint32_t kShutdownForceOthers = 0x00000001u;
inline constexpr uint32_t kShutdownForceSelf = 0x00000002u;
inline constexpr uint32_t kShutdownRestart = 0x00000004u;
inline constexpr uint32_t kShutdownPowerOff = 0x00000008u;
inline constexpr uint32_t kShutdownInstallUpdates = 0x00000040u;
inline constexpr uint32_t kShutdownRestartApps = 0x00000080u;
inline constexpr uint32_t kShutdownHybrid = 0x00000200u;

// Pure testable builder for InitiateShutdownW dwShutdownFlags:
//   - Always attaches SHUTDOWN_RESTARTAPPS when ARSO is enabled so Windows
//     pre-loads the user session at lock screen after restart/shutdown.
//   - Attaches SHUTDOWN_HYBRID on shutdown when Fast Startup (Hiberboot) is on.
//   - Attaches SHUTDOWN_INSTALL_UPDATES when user selects Update & Shut Down /
//     Update & Restart.
//   - Never sets FORCE flags by default so apps get a graceful close prompt.
inline uint32_t build_initiate_shutdown_flags(bool is_restart,
                                              bool hybrid_enabled,
                                              bool arso_enabled,
                                              bool install_updates,
                                              bool force) {
  uint32_t flags = is_restart ? kShutdownRestart : kShutdownPowerOff;
  if (arso_enabled)
    flags |= kShutdownRestartApps;
  if (!is_restart && hybrid_enabled)
    flags |= kShutdownHybrid;
  if (install_updates)
    flags |= kShutdownInstallUpdates;
  if (force)
    flags |= (kShutdownForceSelf | kShutdownForceOthers);
  return flags;
}

bool has_pending_windows_updates();
bool is_hibernate_allowed();

void log_out();
void suspend_system();
void hibernate_system();
void shutdown_system();
void shutdown_system_ex(bool install_updates, bool force = false);
void restart_system();
void restart_system_ex(bool install_updates, bool force = false);

// System UI language: 'zh' or 'en' (from GetUserDefaultUILanguage).
const char* get_system_language();

// Trigger a non-blocking Windows Time Service resync (`w32tm /resync /nowait`),
// rate-limited to avoid redundant invocations. Returns true if dispatched.
bool trigger_windows_time_resync_async();

// Event-driven WASAPI master volume / mute / default-endpoint change monitor.
using VolumeChangedCallback = void (*)(void* user_data);
void start_volume_monitor();
void stop_volume_monitor();
void add_volume_listener(VolumeChangedCallback cb, void* user_data);
void remove_volume_listener(VolumeChangedCallback cb, void* user_data);
// Distinguish genuine endpoint volume/mute changes (IAudioEndpointVolumeCallback)
// from audio device topology events (IMMNotificationClient plug/unplug/default
// switch) so monitor HDMI audio disconnects update icons silently without OSD.
bool consume_volume_endpoint_notify_flag();
bool consume_audio_device_change_flag();

}  // namespace winome
