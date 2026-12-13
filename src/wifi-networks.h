// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Wi-Fi data source over the native WLAN API (wlanapi.dll).
//
// wlanapi.dll is delay-loaded by Windows: it is absent on systems without a
// wireless stack, so we resolve the entry points dynamically instead of
// linking them. A missing DLL simply leaves the Wi-Fi indicator off, matching
// how the indicator already behaves on a desktop with no radio.

#pragma once

#ifdef WINOME_NO_GLIB
#include "glib-compat.h"
#else
#include <glib.h>
#endif

typedef struct {
  // UTF-8, NUL-terminated. A 32-byte SSID can expand to 96 bytes when every
  // byte is multi-byte UTF-8, so this is sized for the worst case; "" when
  // the network is hidden or its name cannot be decoded.
  char     ssid[97];
  int      signal_quality; // 0..100
  gboolean connected;      // associated with this network right now
  gboolean secured;        // requires a key
  gboolean connectable;    // WLAN reports it as connectable
  int      frequency_khz;  // BSS center frequency in kHz (e.g. 2437000, 5180000, 6175000)
  int      wifi_gen;       // 0=unknown, 4=Wi-Fi 4, 5=Wi-Fi 5, 6=Wi-Fi 6/6E, 7=Wi-Fi 7
  gboolean wpa3;           // TRUE when AP advertises WPA3-SAE / WPA3
} WinomeWifiNetwork;

// Pure formatters for Wi-Fi frequency band ("2.4 GHz" / "5 GHz" / "6 GHz")
// and IEEE 802.11 PHY generation (dot11_phy_type_* -> 4/5/6/7).
static inline const char *winome_wifi_band_label (int frequency_khz) {
  if (frequency_khz >= 5925000 && frequency_khz <= 7125000)
    return "6 GHz";
  if (frequency_khz >= 4900000 && frequency_khz < 5925000)
    return "5 GHz";
  if (frequency_khz >= 2400000 && frequency_khz <= 2500000)
    return "2.4 GHz";
  return "";
}
static inline int winome_wifi_phy_to_gen (int dot11_phy_type) {
  if (dot11_phy_type >= 10) return 7;
  if (dot11_phy_type == 9)  return 6;
  if (dot11_phy_type == 8)  return 5;
  if (dot11_phy_type == 7)  return 4;
  return 0;
}

// One wireless interface's current association.
typedef struct {
  char     ssid[97];
  int      signal_quality;
  gboolean connected;      // the radio is associated
  gboolean enabled;        // the interface itself is on (radio not off)
} WinomeWifiStatus;

// Fill @out with the first connected interface's state. Returns false when
// there is no wireless interface at all (desktop, driver missing, DLL absent).
gboolean winome_wifi_get_status (WinomeWifiStatus *out);

// Enumerate visible networks for the first wireless interface. On success
// @out receives a contiguous array of @out_count WinomeWifiNetwork, owned by
// the caller (free with winome_wifi_free_networks). @out_count may be 0 when
// the radio is on but sees nothing. Returns false when enumeration itself
// failed (no interface, driver error, wlanapi.dll absent).
gboolean winome_wifi_scan (WinomeWifiNetwork **out, guint *out_count);

void winome_wifi_free_networks (WinomeWifiNetwork *networks);

// Ask Windows to connect to @ssid using its stored profile. Returns false if
// no matching profile exists or the request was rejected.
gboolean winome_wifi_connect (const char *ssid);

// Check whether a saved WLAN profile already exists for @ssid.
gboolean winome_wifi_has_profile (const char *ssid);

// Save a user WLAN profile (open or WPA2-PSK) and connect to @ssid.
gboolean winome_wifi_connect_with_password (const char *ssid,
                                            const char *password,
                                            gboolean open_network);

// Build a Windows WLAN profile XML payload for @ssid (heap allocated with
// g_malloc; caller frees with g_free). Exposed for automated unit testing.
gchar *winome_wifi_build_profile_xml (const char *ssid,
                                      const char *password,
                                      gboolean open_network);
gchar *winome_wifi_build_profile_xml_ex (const char *ssid,
                                         const char *password,
                                         gboolean open_network,
                                         gboolean use_wpa3);

// Issue a non-blocking hardware WLAN scan on a background thread.
void winome_wifi_trigger_scan_async (void);

// Thread-safe snapshot for background worker threads: opens a local WLAN
// handle, optionally triggers hardware WlanScan, populates @status_out and
// sorted @nets_out (free with winome_wifi_free_networks), and closes the handle.
gboolean winome_wifi_query_snapshot_threadsafe (WinomeWifiStatus *status_out,
                                                WinomeWifiNetwork **nets_out,
                                                guint *count_out,
                                                gboolean trigger_scan);

// Sort networks GNOME-style: connected first, then signal_quality descending,
// then SSID ascending (exposed for unit tests).
void winome_wifi_sort_networks (WinomeWifiNetwork *nets, guint count);

// Disconnect the current association (the radio stays on).
gboolean winome_wifi_disconnect (void);

// Enable or disable the first wireless interface's software radio state.
gboolean winome_wifi_set_enabled (gboolean enabled);

// Event-driven WLAN notification subscription (WlanRegisterNotification).
typedef void (*WinomeWifiChangedCallback)(gpointer user_data);
void winome_wifi_add_listener (WinomeWifiChangedCallback cb, gpointer user_data);
void winome_wifi_remove_listener (WinomeWifiChangedCallback cb, gpointer user_data);
void winome_wifi_shutdown_notifications (void);

// Decode raw IEEE 802.11 SSID bytes (up to 32 bytes) into a UTF-8 C string.
// Invalid UTF-8 falls back to Windows-1252 / Latin-1; hidden NUL-containing
// SSIDs produce "".
void winome_wifi_decode_ssid (const guint8 *bytes, gsize len,
                              char *out, gsize out_size);

// Non-blocking snapshot cache so the Wi-Fi drawer seeds initial AP rows
// immediately on open without blocking the GTK main thread on WlanScan RPCs.
// Returned array is owned by caller (free with winome_wifi_free_networks).
gboolean winome_wifi_get_cached_networks (WinomeWifiNetwork **out, guint *out_count);
void winome_wifi_warm_cache_async (void);
void winome_wifi_set_cached_networks_for_test (const WinomeWifiNetwork *nets,
                                               guint count);