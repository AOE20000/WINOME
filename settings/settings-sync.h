// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Pure real-time synchronization helpers for WINOME Settings (#16):
//  - Diffs `WINOME_Service_system` Pub/Sub `system.status` snapshots to find
//    the exact panel(s) affected by external Quick Settings / OS changes.
//  - Parses `WINOME_Shell_IPC` `events.poll` responses (`config.changed`,
//    `plugins.changed`, `ui_slots.changed`, `theme.changed`).

#pragma once

#include "worker-protocol.h"

#include <cmath>
#include <cstdint>
#include <string>

namespace winome::settings {

struct SystemStatusSyncState {
  bool valid = false;

  // Wi-Fi / Network / Airplane
  bool wifi_valid = false;
  bool wifi_enabled = false;
  bool wifi_connected = false;
  std::string wifi_ssid;
  bool net_conn = false;
  bool air = false;

  // Bluetooth
  bool bt_present = false;
  bool bt_enabled = false;
  std::string bt_name;

  // Sound
  bool vol_ok = false;
  int vol_pct = -1;
  bool muted = false;

  // Display (Brightness + Night Light)
  bool bright_ok = false;
  int bright_pct = -1;
  bool night = false;

  // Power & Battery
  int power_mode = -1;
  bool bat_present = false;
  bool bat_charging = false;
  int bat_pct = -1;
  bool p_saver = false;
  bool p_bal = false;
  bool p_perf = false;

  // Notifications
  bool dnd = false;

  // Appearance (OS Dark/Light Theme)
  bool theme_ok = false;
  bool apps_dark = true;
  bool sys_dark = true;
};

struct SystemStatusDiff {
  bool wifi_or_network = false;
  bool bluetooth = false;
  bool sound = false;
  bool display = false;
  bool power = false;
  bool notifications = false;
  bool appearance_theme = false;

  bool any() const {
    return wifi_or_network || bluetooth || sound || display || power ||
           notifications || appearance_theme;
  }

  bool affects_panel(const std::string& panel_id) const {
    if (panel_id == "wifi" || panel_id == "network")
      return wifi_or_network;
    if (panel_id == "bluetooth")
      return bluetooth;
    if (panel_id == "sound")
      return sound;
    if (panel_id == "display")
      return display;
    if (panel_id == "power")
      return power;
    if (panel_id == "notifications")
      return notifications;
    if (panel_id == "appearance")
      return appearance_theme;
    return false;
  }
};

inline bool parse_system_status_sync_state(const std::string& data_json,
                                           SystemStatusSyncState* out) {
  if (out == nullptr || data_json.empty())
    return false;
  SystemStatusSyncState s{};
  int64_t tmp_i = 0;
  double tmp_d = 0.0;

  (void)worker_json_get_bool(data_json, "net_conn", &s.net_conn);
  (void)worker_json_get_bool(data_json, "air", &s.air);

  std::string wifi_raw;
  if (worker_json_get_raw(data_json, "wifi", &wifi_raw)) {
    (void)worker_json_get_bool(wifi_raw, "valid", &s.wifi_valid);
    (void)worker_json_get_bool(wifi_raw, "enabled", &s.wifi_enabled);
    (void)worker_json_get_bool(wifi_raw, "connected", &s.wifi_connected);
    (void)worker_json_get_string(wifi_raw, "ssid", &s.wifi_ssid);
  }

  (void)worker_json_get_bool(data_json, "bt_present", &s.bt_present);
  (void)worker_json_get_bool(data_json, "bt_enabled", &s.bt_enabled);
  (void)worker_json_get_string(data_json, "bt_name", &s.bt_name);

  (void)worker_json_get_bool(data_json, "vol_ok", &s.vol_ok);
  if (worker_json_get_double(data_json, "vol", &tmp_d))
    s.vol_pct = static_cast<int>(std::lround(tmp_d * 100.0));
  (void)worker_json_get_bool(data_json, "muted", &s.muted);

  (void)worker_json_get_bool(data_json, "bright_ok", &s.bright_ok);
  if (worker_json_get_double(data_json, "bright", &tmp_d))
    s.bright_pct = static_cast<int>(std::lround(tmp_d * 100.0));
  (void)worker_json_get_bool(data_json, "night", &s.night);

  if (worker_json_get_int64(data_json, "power_mode", &tmp_i))
    s.power_mode = static_cast<int>(tmp_i);
  (void)worker_json_get_bool(data_json, "bat_present", &s.bat_present);
  (void)worker_json_get_bool(data_json, "bat_charging", &s.bat_charging);
  if (worker_json_get_int64(data_json, "bat_pct", &tmp_i))
    s.bat_pct = static_cast<int>(tmp_i);
  (void)worker_json_get_bool(data_json, "p_saver", &s.p_saver);
  (void)worker_json_get_bool(data_json, "p_bal", &s.p_bal);
  (void)worker_json_get_bool(data_json, "p_perf", &s.p_perf);

  (void)worker_json_get_bool(data_json, "dnd", &s.dnd);

  (void)worker_json_get_bool(data_json, "theme_ok", &s.theme_ok);
  (void)worker_json_get_bool(data_json, "apps_dark", &s.apps_dark);
  (void)worker_json_get_bool(data_json, "sys_dark", &s.sys_dark);

  s.valid = true;
  *out = std::move(s);
  return true;
}

inline SystemStatusDiff diff_system_status_sync(
    const SystemStatusSyncState& prev,
    const SystemStatusSyncState& next) {
  SystemStatusDiff d{};
  if (!prev.valid || !next.valid)
    return d;

  d.wifi_or_network = (prev.wifi_valid != next.wifi_valid) ||
                      (prev.wifi_enabled != next.wifi_enabled) ||
                      (prev.wifi_connected != next.wifi_connected) ||
                      (prev.wifi_ssid != next.wifi_ssid) ||
                      (prev.net_conn != next.net_conn) ||
                      (prev.air != next.air);

  d.bluetooth = (prev.bt_present != next.bt_present) ||
                (prev.bt_enabled != next.bt_enabled) ||
                (prev.bt_name != next.bt_name);

  d.sound = (prev.vol_ok != next.vol_ok) ||
            (prev.vol_pct != next.vol_pct) ||
            (prev.muted != next.muted);

  d.display = (prev.bright_ok != next.bright_ok) ||
              (prev.bright_pct != next.bright_pct) ||
              (prev.night != next.night);

  d.power = (prev.power_mode != next.power_mode) ||
            (prev.bat_present != next.bat_present) ||
            (prev.bat_charging != next.bat_charging) ||
            (prev.bat_pct != next.bat_pct) ||
            (prev.p_saver != next.p_saver) ||
            (prev.p_bal != next.p_bal) ||
            (prev.p_perf != next.p_perf);

  d.notifications = (prev.dnd != next.dnd);

  d.appearance_theme = (prev.theme_ok != next.theme_ok) ||
                       (prev.apps_dark != next.apps_dark) ||
                       (prev.sys_dark != next.sys_dark);

  return d;
}

struct ShellEventsPollResult {
  uint64_t latest_seq = 0;
  uint64_t config_rev = 0;
  uint64_t plugins_rev = 0;
  uint64_t ui_slots_rev = 0;
  uint64_t theme_rev = 0;
  bool config_changed = false;
  bool locales_changed = false;
  bool plugins_changed = false;
  bool ui_slots_changed = false;
  bool theme_changed = false;

  bool any() const {
    return config_changed || locales_changed || plugins_changed ||
           ui_slots_changed || theme_changed;
  }
};

inline bool parse_shell_events_poll_json(const std::string& resp_json,
                                         ShellEventsPollResult* out) {
  if (out == nullptr || resp_json.find("\"ok\":true") == std::string::npos)
    return false;
  std::string result_raw;
  if (!worker_json_get_raw(resp_json, "result", &result_raw))
    return false;

  ShellEventsPollResult r{};
  int64_t tmp = 0;
  if (worker_json_get_int64(result_raw, "seq", &tmp) && tmp >= 0)
    r.latest_seq = static_cast<uint64_t>(tmp);
  if (worker_json_get_int64(result_raw, "config_rev", &tmp) && tmp >= 0)
    r.config_rev = static_cast<uint64_t>(tmp);
  if (worker_json_get_int64(result_raw, "plugins_rev", &tmp) && tmp >= 0)
    r.plugins_rev = static_cast<uint64_t>(tmp);
  if (worker_json_get_int64(result_raw, "ui_slots_rev", &tmp) && tmp >= 0)
    r.ui_slots_rev = static_cast<uint64_t>(tmp);
  if (worker_json_get_int64(result_raw, "theme_rev", &tmp) && tmp >= 0)
    r.theme_rev = static_cast<uint64_t>(tmp);

  std::string events_raw;
  if (worker_json_get_raw(result_raw, "events", &events_raw)) {
    if (events_raw.find("\"topic\":\"config.changed\"") != std::string::npos)
      r.config_changed = true;
    if (events_raw.find("\"detail\":\"locales.reload\"") != std::string::npos)
      r.locales_changed = true;
    if (events_raw.find("\"topic\":\"plugins.changed\"") != std::string::npos)
      r.plugins_changed = true;
    if (events_raw.find("\"topic\":\"ui_slots.changed\"") != std::string::npos)
      r.ui_slots_changed = true;
    if (events_raw.find("\"topic\":\"theme.changed\"") != std::string::npos)
      r.theme_changed = true;
  }
  *out = r;
  return true;
}

}  // namespace winome::settings
