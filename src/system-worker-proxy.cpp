// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shell-side zero-blocking proxy for the out-of-process "system" worker domain.
// Implements system-status.h, wifi-networks.h, power-modes.h, and winrt-bridge.h
// entirely over cached async snapshots + non-blocking Named Pipe commands.

#include "system-worker-proxy.h"

#include "i18n.h"
#include "monitor-manager.h"
#include "notifications.h"
#include "osd-window.h"
#include "perf-metrics.h"
#include "plugin-host.h"
#include "power-modes.h"
#include "system-status.h"
#include "wifi-networks.h"
#include "winrt-bridge.h"
#include "worker-protocol.h"
#include "worker-supervisor.h"

#include <glib.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

struct VolumeListenerEntry {
  winome::VolumeChangedCallback cb = nullptr;
  void* user_data = nullptr;
};

struct WifiListenerEntry {
  WinomeWifiChangedCallback cb = nullptr;
  gpointer user_data = nullptr;
};

struct SystemCache {
  std::mutex mu;
  bool initialized = false;
  bool has_status = false;

  bool bat_ok = false;
  winome::BatteryStatus bat{false, false, 0};

  bool vol_ok = false;
  double vol = 0.5;
  bool mute_ok = false;
  bool muted = false;

  bool bright_ok = false;
  double bright = 0.5;
  int64_t first_status_us = 0;
  int64_t last_audio_dev_change_us = 0;
  int64_t bright_ready_us = 0;
  int64_t last_local_vol_write_us = 0;
  int64_t last_local_bright_write_us = 0;

  bool wifi_ok = false;
  WinomeWifiStatus wifi{};

  bool net_ok = false;
  bool net_conn = false;
  bool net_name_ok = false;
  std::string net_name;

  bool bt_ok = false;
  bool bt_present = false;
  bool bt_enabled = false;
  std::string bt_name;

  WinomePowerMode power_mode = WINOME_POWER_MODE_COUNT;
  bool power_avail[WINOME_POWER_MODE_COUNT] = {false, false, false};

  bool theme_ok = false;
  bool apps_dark = true;
  bool sys_dark = true;

  bool night_ok = false;
  bool night = false;

  bool dnd_ok = false;
  bool dnd = false;

  bool air_ok = false;
  bool air = false;

  bool kbd_bl = false;
  bool pending_updates = false;
  bool hibernate_allowed = false;

  // Cached Wi-Fi scan results & known profile SSIDs (0ms main-thread lookup).
  std::vector<WinomeWifiNetwork> wifi_nets;
  std::unordered_set<std::string> wifi_profiles;
  bool has_wifi_nets = false;

  // Cached SMTC media & Windows Toast notifications pushed by worker.
  winome::WinomeMediaInfo media{};
  bool got_notifs = false;
  bool toast_allowed = false;
  std::vector<winome::WinomeSystemNotification> notifs;

  // Listeners invoked on GTK main thread via g_idle_add.
  std::vector<VolumeListenerEntry> vol_listeners;
  std::vector<WifiListenerEntry> wifi_listeners;
  winome::BrightnessProbeUpdatedCb bright_cb = nullptr;
  std::atomic<bool> vol_idle_queued{false};
  std::atomic<bool> wifi_idle_queued{false};
  std::atomic<bool> bright_idle_queued{false};

  winome::WorkerDomainClient client;
};

SystemCache& cache() {
  static SystemCache c;
  return c;
}

gboolean idle_fire_volume_listeners(gpointer) {
  auto& c = cache();
  c.vol_idle_queued.store(false, std::memory_order_release);
  std::vector<VolumeListenerEntry> copy;
  {
    std::lock_guard<std::mutex> lk(c.mu);
    copy = c.vol_listeners;
  }
  for (const auto& e : copy) {
    if (e.cb != nullptr)
      e.cb(e.user_data);
  }
  return G_SOURCE_REMOVE;
}

gboolean idle_fire_wifi_listeners(gpointer) {
  auto& c = cache();
  c.wifi_idle_queued.store(false, std::memory_order_release);
  std::vector<WifiListenerEntry> copy;
  {
    std::lock_guard<std::mutex> lk(c.mu);
    copy = c.wifi_listeners;
  }
  for (const auto& e : copy) {
    if (e.cb != nullptr)
      e.cb(e.user_data);
  }
  return G_SOURCE_REMOVE;
}

gboolean idle_fire_brightness_cb(gpointer) {
  auto& c = cache();
  c.bright_idle_queued.store(false, std::memory_order_release);
  winome::BrightnessProbeUpdatedCb cb = nullptr;
  {
    std::lock_guard<std::mutex> lk(c.mu);
    cb = c.bright_cb;
  }
  if (cb != nullptr)
    cb();
  return G_SOURCE_REMOVE;
}

void queue_volume_listeners() {
  auto& c = cache();
  bool expected = false;
  if (c.vol_idle_queued.compare_exchange_strong(expected, true,
                                                std::memory_order_acq_rel)) {
    g_idle_add(idle_fire_volume_listeners, nullptr);
  }
}

void queue_wifi_listeners() {
  auto& c = cache();
  bool expected = false;
  if (c.wifi_idle_queued.compare_exchange_strong(expected, true,
                                                 std::memory_order_acq_rel)) {
    g_idle_add(idle_fire_wifi_listeners, nullptr);
  }
}

void queue_brightness_cb() {
  auto& c = cache();
  bool expected = false;
  if (c.bright_idle_queued.compare_exchange_strong(expected, true,
                                                   std::memory_order_acq_rel)) {
    g_idle_add(idle_fire_brightness_cb, nullptr);
  }
}

void parse_wifi_status_json(const std::string& raw,
                            WinomeWifiStatus* out,
                            bool* out_valid) {
  *out = WinomeWifiStatus{};
  bool valid = false;
  bool enabled = false;
  bool connected = false;
  int64_t signal = 0;
  std::string ssid;
  (void)winome::worker_json_get_bool(raw, "valid", &valid);
  (void)winome::worker_json_get_bool(raw, "enabled", &enabled);
  (void)winome::worker_json_get_bool(raw, "connected", &connected);
  (void)winome::worker_json_get_int64(raw, "signal", &signal);
  (void)winome::worker_json_get_string(raw, "ssid", &ssid);
  out->enabled = enabled ? TRUE : FALSE;
  out->connected = connected ? TRUE : FALSE;
  out->signal_quality = static_cast<int>(signal);
  g_strlcpy(out->ssid, ssid.c_str(), sizeof(out->ssid));
  if (out_valid != nullptr)
    *out_valid = valid;
}

void parse_wifi_networks_json(const std::string& arr_raw,
                              std::vector<WinomeWifiNetwork>* out_nets,
                              std::unordered_set<std::string>* out_profiles) {
  out_nets->clear();
  if (out_profiles != nullptr)
    out_profiles->clear();
  std::vector<std::string> items;
  if (!winome::worker_json_split_array(arr_raw, &items))
    return;
  out_nets->reserve(items.size());
  for (const auto& item : items) {
    WinomeWifiNetwork net{};
    std::string ssid;
    int64_t sig = 0, freq_khz = 0, wifi_gen = 0;
    bool conn = false, sec = false, connectable = false, has_prof = false, wpa3 = false;
    (void)winome::worker_json_get_string(item, "ssid", &ssid);
    (void)winome::worker_json_get_int64(item, "signal", &sig);
    (void)winome::worker_json_get_int64(item, "freq_khz", &freq_khz);
    (void)winome::worker_json_get_int64(item, "wifi_gen", &wifi_gen);
    (void)winome::worker_json_get_bool(item, "connected", &conn);
    (void)winome::worker_json_get_bool(item, "secured", &sec);
    (void)winome::worker_json_get_bool(item, "connectable", &connectable);
    (void)winome::worker_json_get_bool(item, "has_profile", &has_prof);
    (void)winome::worker_json_get_bool(item, "wpa3", &wpa3);
    g_strlcpy(net.ssid, ssid.c_str(), sizeof(net.ssid));
    net.signal_quality = static_cast<int>(sig);
    net.frequency_khz = static_cast<int>(freq_khz);
    net.wifi_gen = static_cast<int>(wifi_gen);
    net.connected = conn ? TRUE : FALSE;
    net.secured = sec ? TRUE : FALSE;
    net.connectable = connectable ? TRUE : FALSE;
    net.wpa3 = wpa3 ? TRUE : FALSE;
    out_nets->push_back(net);
    if (has_prof && out_profiles != nullptr && !ssid.empty())
      out_profiles->insert(ssid);
  }
}

void apply_status_event(const std::string& data) {
  auto& c = cache();
  bool fire_vol = false;
  bool fire_wifi = false;
  bool fire_bright = false;
  bool show_vol_osd = false;
  double vol_osd_level = 0.0;
  bool vol_osd_muted = false;
  bool show_bright_osd = false;
  double bright_osd_level = 0.5;
  bool emit_power = false;
  bool p_has_bat = false;
  int p_pct = 0;
  bool p_charging = false;
  std::string p_mode_str = "balanced";
  bool emit_net = false;
  bool n_conn = false;
  bool n_wifi_en = false;
  bool n_wifi_conn = false;
  std::string n_name;
  int n_signal = 0;
  {
    std::lock_guard<std::mutex> lk(c.mu);
    const bool first = !c.has_status;
    c.has_status = true;
    const int64_t now_us = g_get_monotonic_time();
    if (first || c.first_status_us <= 0)
      c.first_status_us = now_us;

    const bool prev_vol_ok = c.vol_ok;
    const double prev_vol = c.vol;
    const bool prev_muted = c.muted;
    const bool prev_bright_ok = c.bright_ok;
    const double prev_bright = c.bright;
    const bool prev_wifi_conn = c.wifi.connected != FALSE;
    const bool prev_wifi_en = c.wifi.enabled != FALSE;
    const std::string prev_wifi_ssid(c.wifi.ssid);
    const int prev_wifi_sig = c.wifi.signal_quality;
    const bool prev_net_conn = c.net_conn;
    const std::string prev_net_name = c.net_name;
    const bool prev_bat_present = c.bat.present;
    const bool prev_bat_charging = c.bat.charging;
    const int prev_bat_pct = c.bat.percentage;
    const WinomePowerMode prev_power_mode = c.power_mode;

    bool b = false;
    int64_t iv = 0;
    double dv = 0.0;
    std::string sv;

    if (winome::worker_json_get_bool(data, "bat_ok", &b)) c.bat_ok = b;
    if (winome::worker_json_get_bool(data, "bat_present", &b)) c.bat.present = b;
    if (winome::worker_json_get_bool(data, "bat_charging", &b)) c.bat.charging = b;
    if (winome::worker_json_get_int64(data, "bat_pct", &iv))
      c.bat.percentage = static_cast<int>(iv);

    if (winome::worker_json_get_bool(data, "vol_ok", &b)) c.vol_ok = b;
    if (winome::worker_json_get_double(data, "vol", &dv)) c.vol = dv;
    if (winome::worker_json_get_bool(data, "mute_ok", &b)) c.mute_ok = b;
    if (winome::worker_json_get_bool(data, "muted", &b)) c.muted = b;

    if (winome::worker_json_get_bool(data, "bright_ok", &b)) c.bright_ok = b;
    if (winome::worker_json_get_double(data, "bright", &dv)) c.bright = dv;

    if (winome::worker_json_get_bool(data, "net_ok", &b)) c.net_ok = b;
    if (winome::worker_json_get_bool(data, "net_conn", &b)) c.net_conn = b;
    if (winome::worker_json_get_bool(data, "net_name_ok", &b)) c.net_name_ok = b;
    if (winome::worker_json_get_string(data, "net_name", &sv)) c.net_name = sv;

    if (winome::worker_json_get_bool(data, "bt_ok", &b)) c.bt_ok = b;
    if (winome::worker_json_get_bool(data, "bt_present", &b)) c.bt_present = b;
    if (winome::worker_json_get_bool(data, "bt_enabled", &b)) c.bt_enabled = b;
    if (winome::worker_json_get_string(data, "bt_name", &sv)) c.bt_name = sv;

    if (winome::worker_json_get_int64(data, "power_mode", &iv) &&
        iv >= 0 && iv <= WINOME_POWER_MODE_COUNT) {
      c.power_mode = static_cast<WinomePowerMode>(iv);
    }
    if (winome::worker_json_get_bool(data, "p_saver", &b))
      c.power_avail[WINOME_POWER_SAVER] = b;
    if (winome::worker_json_get_bool(data, "p_bal", &b))
      c.power_avail[WINOME_POWER_BALANCED] = b;
    if (winome::worker_json_get_bool(data, "p_perf", &b))
      c.power_avail[WINOME_POWER_PERFORMANCE] = b;

    if (winome::worker_json_get_bool(data, "theme_ok", &b)) c.theme_ok = b;
    if (winome::worker_json_get_bool(data, "apps_dark", &b)) c.apps_dark = b;
    if (winome::worker_json_get_bool(data, "sys_dark", &b)) c.sys_dark = b;
    if (winome::worker_json_get_bool(data, "night_ok", &b)) c.night_ok = b;
    if (winome::worker_json_get_bool(data, "night", &b)) c.night = b;
    if (winome::worker_json_get_bool(data, "dnd_ok", &b)) c.dnd_ok = b;
    if (winome::worker_json_get_bool(data, "dnd", &b)) c.dnd = b;
    if (winome::worker_json_get_bool(data, "air_ok", &b)) c.air_ok = b;
    if (winome::worker_json_get_bool(data, "air", &b)) c.air = b;
    if (winome::worker_json_get_bool(data, "kbd_bl", &b)) c.kbd_bl = b;
    if (winome::worker_json_get_bool(data, "pending_updates", &b)) c.pending_updates = b;
    if (winome::worker_json_get_bool(data, "hibernate_allowed", &b)) c.hibernate_allowed = b;

    std::string wifi_raw;
    if (winome::worker_json_get_raw(data, "wifi", &wifi_raw))
      parse_wifi_status_json(wifi_raw, &c.wifi, &c.wifi_ok);

    bool ev_vol = false, ev_audio_dev = false, ev_wifi = false, ev_bright = false;
    (void)winome::worker_json_get_bool(data, "ev_vol", &ev_vol);
    (void)winome::worker_json_get_bool(data, "ev_audio_dev", &ev_audio_dev);
    (void)winome::worker_json_get_bool(data, "ev_wifi", &ev_wifi);
    (void)winome::worker_json_get_bool(data, "ev_bright", &ev_bright);

    if (ev_audio_dev)
      c.last_audio_dev_change_us = now_us;

    if (!prev_bright_ok && c.bright_ok)
      c.bright_ready_us = now_us;

    const bool vol_changed =
        (c.muted != prev_muted) || (std::abs(c.vol - prev_vol) > 0.002);
    const bool bright_changed =
        c.bright_ok && (std::abs(c.bright - prev_bright) > 0.002);

    fire_vol = first || ev_vol || ev_audio_dev || vol_changed;
    fire_wifi = first || ev_wifi ||
                ((c.wifi.connected != FALSE) != prev_wifi_conn) ||
                ((c.wifi.enabled != FALSE) != prev_wifi_en);
    fire_bright = first || ev_bright || (c.bright_ok != prev_bright_ok) ||
                  bright_changed;

    // Pure state-driven Media OSD (no keyboard/HID hooks): trigger on external
    // WASAPI volume/mute events and WMI brightness changes, skipping initial
    // startup stabilization, display hot-unplug / audio-endpoint device churn,
    // and brief Quick Settings slider writeback windows.
    const bool suppress_vol_spontaneous =
        ev_audio_dev ||
        winome::osd_should_suppress_spontaneous_event(
            now_us, c.first_status_us,
            winome::monitor_manager_last_topology_change_us(),
            c.last_audio_dev_change_us);
    const bool suppress_bright_spontaneous =
        winome::osd_should_suppress_spontaneous_event(
            now_us, c.first_status_us,
            winome::monitor_manager_last_topology_change_us());
    if (!first && !suppress_vol_spontaneous && prev_vol_ok && c.vol_ok &&
        (vol_changed || ev_vol) &&
        !winome::osd_should_suppress_local_write(now_us,
                                                 c.last_local_vol_write_us)) {
      show_vol_osd = true;
      vol_osd_level = c.vol;
      vol_osd_muted = c.muted;
    }
    if (!first && !suppress_bright_spontaneous && prev_bright_ok && c.bright_ok &&
        (bright_changed ||
         (ev_bright && (now_us - c.bright_ready_us) > 600000)) &&
        !winome::osd_should_suppress_local_write(
            now_us, c.last_local_bright_write_us)) {
      show_bright_osd = true;
      bright_osd_level = c.bright;
    }

    if (!first &&
        (c.bat.present != prev_bat_present ||
         c.bat.charging != prev_bat_charging ||
         c.bat.percentage != prev_bat_pct ||
         c.power_mode != prev_power_mode)) {
      emit_power = true;
      p_has_bat = c.bat.present;
      p_pct = c.bat.percentage;
      p_charging = c.bat.charging;
      if (c.power_mode == WINOME_POWER_SAVER) p_mode_str = "saver";
      else if (c.power_mode == WINOME_POWER_PERFORMANCE) p_mode_str = "performance";
      else p_mode_str = "balanced";
    }

    const bool cur_wifi_conn = c.wifi.connected != FALSE;
    const bool cur_wifi_en = c.wifi.enabled != FALSE;
    const std::string cur_wifi_ssid(c.wifi.ssid);
    if (!first &&
        (c.net_conn != prev_net_conn || c.net_name != prev_net_name ||
         cur_wifi_conn != prev_wifi_conn || cur_wifi_en != prev_wifi_en ||
         cur_wifi_ssid != prev_wifi_ssid ||
         std::abs(c.wifi.signal_quality - prev_wifi_sig) >= 10)) {
      emit_net = true;
      n_conn = c.net_conn || cur_wifi_conn;
      n_wifi_en = cur_wifi_en;
      n_wifi_conn = cur_wifi_conn;
      n_name = !cur_wifi_ssid.empty() ? cur_wifi_ssid : c.net_name;
      n_signal = c.wifi.signal_quality;
    }
  }
  if (fire_vol) queue_volume_listeners();
  if (fire_wifi) queue_wifi_listeners();
  if (fire_bright) queue_brightness_cb();
  if (show_vol_osd)
    winome::osd_show_volume_async(vol_osd_level, vol_osd_muted);
  if (show_bright_osd)
    winome::osd_show_brightness_async(bright_osd_level);
  if (emit_power)
    winome::plugin_host_emit_power_changed(p_has_bat, p_pct, p_charging, p_mode_str);
  if (emit_net)
    winome::plugin_host_emit_network_changed(n_conn, n_wifi_en, n_wifi_conn, n_name, n_signal);
}

void apply_notifications_event(const std::string& data) {
  winome::WinomeMediaInfo media{};
  std::string media_raw;
  if (winome::worker_json_get_raw(data, "media", &media_raw)) {
    (void)winome::worker_json_get_bool(media_raw, "active", &media.active);
    (void)winome::worker_json_get_bool(media_raw, "playing", &media.playing);
    (void)winome::worker_json_get_string(media_raw, "title", &media.title);
    (void)winome::worker_json_get_string(media_raw, "artist", &media.artist);
    (void)winome::worker_json_get_string(media_raw, "album", &media.album);
    (void)winome::worker_json_get_string(media_raw, "app_id", &media.app_id);
  }

  bool got_notifs = false;
  bool toast_allowed = false;
  (void)winome::worker_json_get_bool(data, "got_notifs", &got_notifs);
  (void)winome::worker_json_get_bool(data, "toast_allowed", &toast_allowed);

  std::vector<winome::WinomeSystemNotification> parsed;
  std::string arr_raw;
  if (winome::worker_json_get_raw(data, "notifs", &arr_raw)) {
    std::vector<std::string> items;
    if (winome::worker_json_split_array(arr_raw, &items)) {
      parsed.reserve(items.size());
      for (const auto& item : items) {
        winome::WinomeSystemNotification n{};
        uint64_t id = 0;
        int64_t ts = 0;
        (void)winome::worker_json_get_uint64(item, "id", &id);
        (void)winome::worker_json_get_int64(item, "ts", &ts);
        n.id = static_cast<uint32_t>(id);
        n.timestamp_unix = ts;
        (void)winome::worker_json_get_string(item, "app_name", &n.app_name);
        (void)winome::worker_json_get_string(item, "app_id", &n.app_id);
        (void)winome::worker_json_get_string(item, "title", &n.title);
        (void)winome::worker_json_get_string(item, "body", &n.body);
        (void)winome::worker_json_get_string(item, "launch_args", &n.launch_args);
        (void)winome::worker_json_get_string(item, "activation_type",
                                             &n.activation_type);
        (void)winome::worker_json_get_string(item, "url", &n.url);
        (void)winome::worker_json_get_string(item, "image_logo", &n.image_logo_path);
        (void)winome::worker_json_get_string(item, "image_hero", &n.image_hero_path);
        (void)winome::worker_json_get_string(item, "input_id", &n.input_id);
        (void)winome::worker_json_get_string(item, "input_placeholder",
                                             &n.input_placeholder);

        std::string acts_raw;
        if (winome::worker_json_get_raw(item, "actions", &acts_raw)) {
          std::vector<std::string> act_items;
          if (winome::worker_json_split_array(acts_raw, &act_items)) {
            for (const auto& a : act_items) {
              winome::WinomeNotificationAction act{};
              (void)winome::worker_json_get_string(a, "label", &act.label);
              (void)winome::worker_json_get_string(a, "arguments", &act.arguments);
              (void)winome::worker_json_get_string(a, "activation_type",
                                                   &act.activation_type);
              n.actions.push_back(std::move(act));
            }
          }
        }
        parsed.push_back(std::move(n));
      }
    }
  }

  bool emit_media = false;
  winome::WinomeMediaInfo media_copy{};
  {
    auto& c = cache();
    std::lock_guard<std::mutex> lk(c.mu);
    static bool s_media_seen_once = false;
    const bool diff =
        s_media_seen_once &&
        (media.active != c.media.active || media.playing != c.media.playing ||
         media.title != c.media.title || media.artist != c.media.artist ||
         media.album != c.media.album || media.app_id != c.media.app_id);
    s_media_seen_once = true;
    c.media = std::move(media);
    if (diff) {
      emit_media = true;
      media_copy = c.media;
    }
    c.got_notifs = got_notifs;
    c.toast_allowed = toast_allowed;
    c.notifs = std::move(parsed);
  }
  // Wake notifications.cpp immediately so open Notification Center media
  // controls and notifications refresh in real time without waiting for the
  // 2s/12s fallback poll timer.
  winome::notifications_request_sync_async();
  if (emit_media) {
    winome::plugin_host_emit_media_changed(
        media_copy.active, media_copy.playing, media_copy.title,
        media_copy.artist, media_copy.album, media_copy.app_id);
  }
}

void apply_capability_event(const std::string& data) {
  int64_t id = -1, st = 0;
  std::string detail;
  if (!winome::worker_json_get_int64(data, "id", &id) ||
      !winome::worker_json_get_int64(data, "state", &st)) {
    return;
  }
  (void)winome::worker_json_get_string(data, "detail", &detail);
  if (id >= 0 && id < static_cast<int64_t>(winome::SubsystemId::Count) &&
      st >= 0 && st <= static_cast<int64_t>(winome::CapabilityState::Tripped)) {
    winome::capability_set(static_cast<winome::SubsystemId>(id),
                           static_cast<winome::CapabilityState>(st), detail);
  }
}

void on_system_worker_event(const std::string& ev, const std::string& data) {
  if (ev == "system.status") {
    apply_status_event(data);
  } else if (ev == "system.notifications") {
    apply_notifications_event(data);
  } else if (ev == "system.capability") {
    apply_capability_event(data);
  }
}

void on_system_worker_state(winome::WorkerState st, const std::string& detail) {
  if (st == winome::WorkerState::Tripped) {
    winome::capability_set(winome::SubsystemId::Wlan,
                           winome::CapabilityState::Tripped,
                           "system worker tripped: " + detail);
    winome::capability_set(winome::SubsystemId::WinRtNotifications,
                           winome::CapabilityState::Tripped,
                           "system worker tripped: " + detail);
  } else if (st == winome::WorkerState::Restarting) {
    g_print("[worker] system restarting (%s)\n", detail.c_str());
  }
}

std::string ascii_lower_str(const std::string& s) {
  std::string out = s;
  for (char& ch : out)
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return out;
}

std::string trim_ws_str(const std::string& s) {
  size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a])))
    ++a;
  size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
    --b;
  return s.substr(a, b - a);
}

std::string find_http_url_in_text(const std::string& text) {
  const std::string low = ascii_lower_str(text);
  size_t pos = low.find("https://");
  if (pos == std::string::npos)
    pos = low.find("http://");
  if (pos == std::string::npos)
    return {};
  size_t end = pos;
  while (end < text.size() &&
         !std::isspace(static_cast<unsigned char>(text[end])) &&
         text[end] != '"' && text[end] != '\'' && text[end] != '<' &&
         text[end] != '>') {
    ++end;
  }
  while (end > pos &&
         (text[end - 1] == '.' || text[end - 1] == ',' ||
          text[end - 1] == ')' || text[end - 1] == ']' ||
          text[end - 1] == ';' || text[end - 1] == '!')) {
    --end;
  }
  return text.substr(pos, end - pos);
}

}  // namespace

// --- Lifecycle ---------------------------------------------------------------

namespace winome {

void system_worker_init() {
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    if (c.initialized)
      return;
    c.initialized = true;
  }

  WorkerDomainConfig cfg;
  cfg.domain = "system";
  cfg.expose_shared_service = true;
  cfg.max_memory_mb = 96;
  cfg.heartbeat_interval_ms = 2000;
  cfg.heartbeat_timeout_ms = 3000;
  cfg.max_missed_heartbeats = 4;
  cfg.connect_timeout_ms = 8000;
  cfg.crash_trip_threshold = 3;
  cfg.crash_trip_window_ms = 60000;
  cfg.trip_cooldown_ms = 30000;
  cfg.on_event = on_system_worker_event;
  cfg.on_state_changed = on_system_worker_state;
  c.client.start(cfg);
}

void system_worker_shutdown() {
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    if (!c.initialized)
      return;
    c.initialized = false;
    c.vol_listeners.clear();
    c.wifi_listeners.clear();
    c.bright_cb = nullptr;
  }
  c.client.stop();
}

// --- system-status.h proxy implementation (0ms non-blocking reads) -----------

bool get_battery_status(BatteryStatus* out) {
  if (out == nullptr)
    return false;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  *out = c.bat;
  return c.bat_ok;
}

bool get_volume(double* out) {
  if (out == nullptr)
    return false;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  *out = c.vol;
  return c.vol_ok;
}

bool set_volume(double fraction) {
  const double clamped = std::clamp(fraction, 0.0, 1.0);
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    c.vol = clamped;
    c.vol_ok = true;
    c.last_local_vol_write_us = g_get_monotonic_time();
  }
  char buf[64];
  std::snprintf(buf, sizeof(buf), "{\"value\":%.4f}", clamped);
  return c.client.send_async("system.set_volume", buf);
}

bool get_mute(bool* out) {
  if (out == nullptr)
    return false;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  *out = c.muted;
  return c.mute_ok;
}

bool toggle_mute() {
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    c.muted = !c.muted;
    c.mute_ok = true;
    c.last_local_vol_write_us = g_get_monotonic_time();
  }
  return c.client.send_async("system.toggle_mute", "{}");
}

bool get_wifi_enabled(bool* out) {
  if (out == nullptr)
    return false;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  *out = c.wifi.enabled != FALSE;
  return c.wifi_ok;
}

bool get_network_connected(bool* out) {
  if (out == nullptr)
    return false;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  *out = c.net_conn;
  return c.net_ok;
}

bool get_network_name(char* out, int out_size) {
  if (out == nullptr || out_size <= 0)
    return false;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  if (!c.net_name_ok || c.net_name.empty()) {
    out[0] = '\0';
    return false;
  }
  g_strlcpy(out, c.net_name.c_str(), static_cast<gsize>(out_size));
  return true;
}

bool has_brightness_control() {
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  return c.bright_ok;
}

bool get_brightness(double* out) {
  return get_brightness_nonblocking(out);
}

bool get_brightness_nonblocking(double* out) {
  if (out == nullptr)
    return false;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  *out = c.bright;
  return c.bright_ok;
}

void set_brightness_probe_updated_cb(BrightnessProbeUpdatedCb cb) {
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  c.bright_cb = cb;
}

bool set_brightness(double fraction) {
  set_brightness_async(fraction);
  return true;
}

void set_brightness_async(double fraction) {
  const double clamped = std::clamp(fraction, 0.0, 1.0);
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    c.bright = clamped;
    c.last_local_bright_write_us = g_get_monotonic_time();
  }
  char buf[64];
  std::snprintf(buf, sizeof(buf), "{\"value\":%.4f}", clamped);
  (void)c.client.send_async("system.set_brightness", buf);
}

void invalidate_brightness_cache() {
  (void)cache().client.send_async("system.invalidate_brightness", "{}");
}

void stop_brightness_worker() {
  // Managed out-of-process by system_worker_shutdown().
}

bool get_theme_modes(bool* apps_dark, bool* system_dark) {
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  if (apps_dark != nullptr) *apps_dark = c.apps_dark;
  if (system_dark != nullptr) *system_dark = c.sys_dark;
  return c.theme_ok;
}

bool set_app_dark_mode(bool dark) {
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    c.apps_dark = dark;
    c.theme_ok = true;
  }
  return c.client.send_async("system.set_app_dark_mode",
                             dark ? "{\"dark\":true}" : "{\"dark\":false}");
}

bool set_system_dark_mode(bool dark) {
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    c.sys_dark = dark;
    c.theme_ok = true;
  }
  return c.client.send_async("system.set_system_dark_mode",
                             dark ? "{\"dark\":true}" : "{\"dark\":false}");
}

bool get_dark_mode(bool* out) {
  if (out == nullptr)
    return false;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  *out = c.apps_dark;
  return c.theme_ok;
}

bool set_dark_mode(bool dark) {
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    c.apps_dark = dark;
    c.sys_dark = dark;
    c.theme_ok = true;
  }
  return c.client.send_async("system.set_dark_mode",
                             dark ? "{\"dark\":true}" : "{\"dark\":false}");
}

bool get_bluetooth_status(bool* present,
                          bool* enabled,
                          char* connected_name,
                          int name_size) {
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  if (present != nullptr) *present = c.bt_present;
  if (enabled != nullptr) *enabled = c.bt_enabled;
  if (connected_name != nullptr && name_size > 0) {
    g_strlcpy(connected_name, c.bt_name.c_str(), static_cast<gsize>(name_size));
  }
  return c.bt_ok;
}

bool set_bluetooth_enabled(bool enabled) {
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    c.bt_enabled = enabled;
  }
  return c.client.send_async("bt.set_enabled",
                             enabled ? "{\"enabled\":true}"
                                     : "{\"enabled\":false}");
}

void sort_bluetooth_devices(BluetoothDevice* devs, int count) {
  if (devs == nullptr || count <= 1)
    return;
  std::sort(devs, devs + count,
            [](const BluetoothDevice& a, const BluetoothDevice& b) {
              if (a.connected != b.connected)
                return a.connected > b.connected;
              if (a.paired != b.paired)
                return a.paired > b.paired;
              return g_ascii_strcasecmp(a.name, b.name) < 0;
            });
}

int get_bluetooth_devices(BluetoothDevice* out, int max_count) {
  return get_bluetooth_devices_ex(out, max_count, false);
}

int get_bluetooth_devices_ex(BluetoothDevice* out,
                             int max_count,
                             bool issue_inquiry) {
  if (out == nullptr || max_count <= 0)
    return 0;
  std::string resp;
  if (!cache().client.request_sync(
          "bt.devices",
          issue_inquiry ? "{\"inquiry\":true}" : "{\"inquiry\":false}",
          &resp, nullptr, issue_inquiry ? 8000 : 3000)) {
    return 0;
  }
  std::string arr_raw;
  if (!worker_json_get_raw(resp, "devices", &arr_raw))
    return 0;
  std::vector<std::string> items;
  if (!worker_json_split_array(arr_raw, &items))
    return 0;
  int n = 0;
  for (const auto& item : items) {
    if (n >= max_count)
      break;
    std::string name;
    uint64_t address = 0;
    bool conn = false, paired = false;
    (void)worker_json_get_string(item, "name", &name);
    (void)worker_json_get_uint64(item, "address", &address);
    (void)worker_json_get_bool(item, "connected", &conn);
    (void)worker_json_get_bool(item, "paired", &paired);
    g_strlcpy(out[n].name, name.c_str(), sizeof(out[n].name));
    out[n].address = address;
    out[n].connected = conn;
    out[n].paired = paired;
    ++n;
  }
  sort_bluetooth_devices(out, n);
  return n;
}

bool set_bluetooth_device_connected(uint64_t address, bool connect) {
  if (address == 0)
    return false;
  char params[96];
  std::snprintf(params, sizeof(params),
                "{\"address\":%llu,\"connect\":%s}",
                static_cast<unsigned long long>(address),
                connect ? "true" : "false");
  std::string resp;
  if (!cache().client.request_sync("bt.set_device_connected", params, &resp,
                                   nullptr, 6000)) {
    return false;
  }
  bool ok = false;
  (void)worker_json_get_bool(resp, "ok", &ok);
  return ok;
}

int get_audio_output_devices(AudioOutputDevice* out, int max_count) {
  if (out == nullptr || max_count <= 0)
    return 0;
  std::string resp;
  if (!cache().client.request_sync("audio.outputs", "{}", &resp, nullptr,
                                   3000)) {
    return 0;
  }
  std::string arr_raw;
  if (!worker_json_get_raw(resp, "devices", &arr_raw))
    return 0;
  std::vector<std::string> items;
  if (!worker_json_split_array(arr_raw, &items))
    return 0;
  int n = 0;
  for (const auto& item : items) {
    if (n >= max_count)
      break;
    std::string id, name;
    bool is_def = false;
    (void)worker_json_get_string(item, "id", &id);
    (void)worker_json_get_string(item, "name", &name);
    (void)worker_json_get_bool(item, "is_default", &is_def);
    if (id.empty())
      continue;
    g_strlcpy(out[n].id, id.c_str(), sizeof(out[n].id));
    g_strlcpy(out[n].name, name.empty() ? id.c_str() : name.c_str(),
              sizeof(out[n].name));
    out[n].is_default = is_def;
    ++n;
  }
  sort_audio_output_devices(out, n);
  return n;
}

bool set_default_audio_output_device(const char* device_id) {
  if (device_id == nullptr || device_id[0] == '\0')
    return false;
  const std::string params =
      "{\"id\":" + worker_json_escape(device_id) + "}";
  std::string resp;
  if (!cache().client.request_sync("audio.set_default", params, &resp, nullptr,
                                   3000)) {
    return false;
  }
  bool ok = false;
  (void)worker_json_get_bool(resp, "ok", &ok);
  return ok;
}

bool get_night_light(bool* out) {
  if (out == nullptr)
    return false;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  *out = c.night;
  return c.night_ok;
}

bool set_night_light(bool enabled) {
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    c.night = enabled;
    c.night_ok = true;
  }
  return c.client.send_async("system.set_night_light",
                             enabled ? "{\"enabled\":true}"
                                     : "{\"enabled\":false}");
}

bool get_do_not_disturb(bool* out) {
  if (out == nullptr)
    return false;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  *out = c.dnd;
  return c.dnd_ok;
}

bool set_do_not_disturb(bool enabled) {
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    c.dnd = enabled;
    c.dnd_ok = true;
  }
  return c.client.send_async("system.set_dnd",
                             enabled ? "{\"enabled\":true}"
                                     : "{\"enabled\":false}");
}

bool get_airplane_mode(bool* out) {
  if (out == nullptr)
    return false;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  *out = c.air;
  return c.air_ok;
}

bool set_airplane_mode(bool enabled) {
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    c.air = enabled;
    c.air_ok = true;
  }
  return c.client.send_async("system.set_airplane_mode",
                             enabled ? "{\"enabled\":true}"
                                     : "{\"enabled\":false}");
}

bool has_keyboard_backlight() {
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  return c.kbd_bl;
}

void lock_screen() {
  (void)cache().client.send_async("system.power_action",
                                  "{\"action\":\"lock\"}");
}

void log_out() {
  (void)cache().client.send_async("system.power_action",
                                  "{\"action\":\"logout\"}");
}

bool has_pending_windows_updates() {
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  return c.pending_updates;
}

bool is_hibernate_allowed() {
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  return c.hibernate_allowed;
}

void suspend_system() {
  (void)cache().client.send_async("system.power_action",
                                  "{\"action\":\"suspend\"}");
}

void hibernate_system() {
  (void)cache().client.send_async("system.power_action",
                                  "{\"action\":\"hibernate\"}");
}

void shutdown_system_ex(bool install_updates, bool force) {
  std::string params = std::string("{\"action\":\"") +
                       (install_updates ? "shutdown_update" : "shutdown") +
                       "\",\"force\":" + (force ? "true" : "false") + "}";
  (void)cache().client.send_async("system.power_action", params);
}

void shutdown_system() {
  shutdown_system_ex(false, false);
}

void restart_system_ex(bool install_updates, bool force) {
  std::string params = std::string("{\"action\":\"") +
                       (install_updates ? "restart_update" : "restart") +
                       "\",\"force\":" + (force ? "true" : "false") + "}";
  (void)cache().client.send_async("system.power_action", params);
}

void restart_system() {
  restart_system_ex(false, false);
}

const char* get_system_language() {
  LANGID lang = GetUserDefaultUILanguage();
  return (PRIMARYLANGID(lang) == LANG_CHINESE) ? "zh" : "en";
}

bool trigger_windows_time_resync_async() {
  return cache().client.send_async("system.time_resync", "{}");
}

void start_volume_monitor() {
  system_worker_init();
}

void stop_volume_monitor() {
  // Managed by system_worker_shutdown().
}

void add_volume_listener(VolumeChangedCallback cb, void* user_data) {
  if (cb == nullptr)
    return;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  for (const auto& e : c.vol_listeners) {
    if (e.cb == cb && e.user_data == user_data)
      return;
  }
  c.vol_listeners.push_back(VolumeListenerEntry{cb, user_data});
}

void remove_volume_listener(VolumeChangedCallback cb, void* user_data) {
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  c.vol_listeners.erase(
      std::remove_if(c.vol_listeners.begin(), c.vol_listeners.end(),
                     [&](const VolumeListenerEntry& e) {
                       return e.cb == cb && e.user_data == user_data;
                     }),
      c.vol_listeners.end());
}

// --- winrt-bridge.h proxy implementation -------------------------------------

bool winrt_get_bluetooth_radio(bool* present, bool* enabled) {
  return get_bluetooth_status(present, enabled, nullptr, 0);
}

bool winrt_set_bluetooth_radio(bool enabled) {
  return set_bluetooth_enabled(enabled);
}

bool winrt_get_media_info(WinomeMediaInfo* out) {
  if (out == nullptr)
    return false;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  *out = c.media;
  return c.media.active;
}

bool winrt_media_control(WinomeMediaAction action) {
  const std::string params =
      "{\"action\":" + std::to_string(static_cast<int>(action)) + "}";
  return cache().client.send_async("winrt.media_control", params);
}

bool winrt_get_notifications(std::vector<WinomeSystemNotification>* out,
                             bool* access_allowed) {
  if (out == nullptr)
    return false;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  *out = c.notifs;
  if (access_allowed != nullptr)
    *access_allowed = c.toast_allowed;
  return c.got_notifs;
}

bool winrt_remove_notification(uint32_t id) {
  return cache().client.send_async("winrt.remove_notification",
                                   "{\"id\":" + std::to_string(id) + "}");
}

bool winrt_clear_notifications() {
  return cache().client.send_async("winrt.clear_notifications", "{}");
}

bool winrt_activate_notification(
    const std::string& app_id,
    const std::string& app_name,
    const std::string& launch_args,
    const std::string& activation_type,
    const std::string& fallback_url,
    const std::vector<WinomeNotificationInput>& user_inputs) {
  std::string params =
      "{\"app_id\":" + worker_json_escape(app_id) +
      ",\"app_name\":" + worker_json_escape(app_name) +
      ",\"launch_args\":" + worker_json_escape(launch_args) +
      ",\"activation_type\":" + worker_json_escape(activation_type) +
      ",\"fallback_url\":" + worker_json_escape(fallback_url);
  if (!user_inputs.empty()) {
    params += ",\"input_id\":" + worker_json_escape(user_inputs[0].id) +
              ",\"input_value\":" + worker_json_escape(user_inputs[0].value);
  }
  params += "}";
  std::string resp;
  if (!cache().client.request_sync("winrt.activate_notification", params, &resp,
                                   nullptr, 3000)) {
    return false;
  }
  bool ok = false;
  (void)worker_json_get_bool(resp, "ok", &ok);
  return ok;
}

bool is_safe_protocol_uri(const std::string& value,
                          const std::string& activation_type) {
  const std::string s = trim_ws_str(value);
  if (s.size() < 4)
    return false;
  for (char ch : s) {
    if (ch == '\r' || ch == '\n')
      return false;
  }
  const size_t colon = s.find(':');
  if (colon == std::string::npos || colon < 2 || colon > 32)
    return false;
  if (!std::isalpha(static_cast<unsigned char>(s[0])))
    return false;
  for (size_t i = 1; i < colon; ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (!std::isalnum(c) && c != '+' && c != '-' && c != '.')
      return false;
  }
  const std::string scheme = ascii_lower_str(s.substr(0, colon));
  if (scheme == "file" || scheme == "javascript" || scheme == "vbscript" ||
      scheme == "cmd" || scheme == "powershell") {
    return false;
  }
  const std::string act = ascii_lower_str(trim_ws_str(activation_type));
  if (act == "protocol")
    return true;
  if (scheme == "http" || scheme == "https")
    return s.compare(colon, 3, "://") == 0 && s.size() > colon + 3;
  if (scheme == "mailto" || scheme == "ms-settings" ||
      scheme == "ms-windows-store" || scheme == "windowsdefender" ||
      scheme == "ms-clock" || scheme == "ms-actioncenter") {
    return s.size() > colon + 1;
  }
  return s.compare(colon, 3, "://") == 0 && s.size() > colon + 3;
}

std::string extract_notification_url(const std::string& launch_args,
                                     const std::string& activation_type,
                                     const std::string& title,
                                     const std::string& body) {
  const std::string trimmed = trim_ws_str(launch_args);
  if (is_safe_protocol_uri(trimmed, activation_type))
    return trimmed;
  std::string url = find_http_url_in_text(title);
  if (!url.empty())
    return url;
  return find_http_url_in_text(body);
}

void winrt_shutdown() {
  // Managed by system_worker_shutdown().
}

}  // namespace winome

// --- wifi-networks.h C proxy implementation ----------------------------------

gboolean winome_wifi_get_status(WinomeWifiStatus* out) {
  if (out == nullptr)
    return FALSE;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  *out = c.wifi;
  return c.wifi_ok ? TRUE : FALSE;
}

void winome_wifi_free_networks(WinomeWifiNetwork* networks) {
  g_free(networks);
}

gboolean winome_wifi_get_cached_networks(WinomeWifiNetwork** out,
                                         guint* out_count) {
  if (out == nullptr || out_count == nullptr)
    return FALSE;
  *out = nullptr;
  *out_count = 0;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  if (!c.has_wifi_nets || c.wifi_nets.empty())
    return FALSE;
  const guint n = static_cast<guint>(c.wifi_nets.size());
  auto* arr = static_cast<WinomeWifiNetwork*>(
      g_malloc(sizeof(WinomeWifiNetwork) * n));
  std::memcpy(arr, c.wifi_nets.data(), sizeof(WinomeWifiNetwork) * n);
  *out = arr;
  *out_count = n;
  return TRUE;
}

void winome_wifi_warm_cache_async(void) {
  (void)cache().client.send_async("wifi.warm_cache", "{}");
}

void winome_wifi_trigger_scan_async(void) {
  (void)cache().client.send_async("wifi.warm_cache", "{}");
}

gboolean winome_wifi_query_snapshot_threadsafe(WinomeWifiStatus* status_out,
                                               WinomeWifiNetwork** nets_out,
                                               guint* count_out,
                                               gboolean trigger_scan) {
  if (nets_out != nullptr) *nets_out = nullptr;
  if (count_out != nullptr) *count_out = 0;

  std::string resp;
  if (!cache().client.request_sync(
          "wifi.query_snapshot",
          trigger_scan ? "{\"trigger_scan\":true}" : "{\"trigger_scan\":false}",
          &resp, nullptr, 5000)) {
    return FALSE;
  }

  bool ok = false;
  (void)winome::worker_json_get_bool(resp, "ok", &ok);
  WinomeWifiStatus st{};
  bool st_valid = false;
  std::string st_raw;
  if (winome::worker_json_get_raw(resp, "status", &st_raw))
    parse_wifi_status_json(st_raw, &st, &st_valid);

  std::vector<WinomeWifiNetwork> nets;
  std::unordered_set<std::string> profiles;
  std::string arr_raw;
  if (winome::worker_json_get_raw(resp, "networks", &arr_raw))
    parse_wifi_networks_json(arr_raw, &nets, &profiles);

  {
    auto& c = cache();
    std::lock_guard<std::mutex> lk(c.mu);
    if (st_valid) {
      c.wifi = st;
      c.wifi_ok = true;
    }
    if (ok) {
      c.wifi_nets = nets;
      c.wifi_profiles = std::move(profiles);
      c.has_wifi_nets = true;
    }
  }

  if (status_out != nullptr)
    *status_out = st;
  if (ok && nets_out != nullptr && count_out != nullptr && !nets.empty()) {
    const guint n = static_cast<guint>(nets.size());
    auto* arr = static_cast<WinomeWifiNetwork*>(
        g_malloc(sizeof(WinomeWifiNetwork) * n));
    std::memcpy(arr, nets.data(), sizeof(WinomeWifiNetwork) * n);
    *nets_out = arr;
    *count_out = n;
  }
  return ok ? TRUE : FALSE;
}

gboolean winome_wifi_scan(WinomeWifiNetwork** out, guint* out_count) {
  return winome_wifi_query_snapshot_threadsafe(nullptr, out, out_count, FALSE);
}

gboolean winome_wifi_has_profile(const char* ssid) {
  if (ssid == nullptr || *ssid == '\0')
    return FALSE;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  return c.wifi_profiles.find(ssid) != c.wifi_profiles.end() ? TRUE : FALSE;
}

gboolean winome_wifi_connect(const char* ssid) {
  if (ssid == nullptr || *ssid == '\0')
    return FALSE;
  std::string resp;
  if (!cache().client.request_sync(
          "wifi.connect",
          "{\"ssid\":" + winome::worker_json_escape(ssid) + "}", &resp,
          nullptr, 5000)) {
    return FALSE;
  }
  bool ok = false;
  (void)winome::worker_json_get_bool(resp, "ok", &ok);
  return ok ? TRUE : FALSE;
}

gboolean winome_wifi_connect_with_password(const char* ssid,
                                           const char* password,
                                           gboolean open_network) {
  if (ssid == nullptr || *ssid == '\0')
    return FALSE;
  const std::string params =
      "{\"ssid\":" + winome::worker_json_escape(ssid) +
      ",\"password\":" +
      winome::worker_json_escape(password ? password : "") +
      ",\"open\":" + (open_network ? "true" : "false") + "}";
  std::string resp;
  if (!cache().client.request_sync("wifi.connect_password", params, &resp,
                                   nullptr, 6000)) {
    return FALSE;
  }
  bool ok = false;
  (void)winome::worker_json_get_bool(resp, "ok", &ok);
  return ok ? TRUE : FALSE;
}

gboolean winome_wifi_disconnect(void) {
  std::string resp;
  if (!cache().client.request_sync("wifi.disconnect", "{}", &resp, nullptr,
                                   4000)) {
    return FALSE;
  }
  bool ok = false;
  (void)winome::worker_json_get_bool(resp, "ok", &ok);
  return ok ? TRUE : FALSE;
}

gboolean winome_wifi_set_enabled(gboolean enabled) {
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    c.wifi.enabled = enabled;
    if (!enabled)
      c.wifi.connected = FALSE;
  }
  return c.client.send_async("wifi.set_enabled",
                             enabled ? "{\"enabled\":true}"
                                     : "{\"enabled\":false}")
             ? TRUE
             : FALSE;
}

void winome_wifi_add_listener(WinomeWifiChangedCallback cb,
                              gpointer user_data) {
  if (cb == nullptr)
    return;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  for (const auto& e : c.wifi_listeners) {
    if (e.cb == cb && e.user_data == user_data)
      return;
  }
  c.wifi_listeners.push_back(WifiListenerEntry{cb, user_data});
}

void winome_wifi_remove_listener(WinomeWifiChangedCallback cb,
                                 gpointer user_data) {
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  c.wifi_listeners.erase(
      std::remove_if(c.wifi_listeners.begin(), c.wifi_listeners.end(),
                     [&](const WifiListenerEntry& e) {
                       return e.cb == cb && e.user_data == user_data;
                     }),
      c.wifi_listeners.end());
}

void winome_wifi_shutdown_notifications(void) {
  // Managed by system_worker_shutdown().
}

// --- power-modes.h C proxy implementation ------------------------------------

WinomePowerMode winome_power_get_active(void) {
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  return c.power_mode;
}

gboolean winome_power_set_mode(WinomePowerMode mode) {
  auto& c = cache();
  {
    std::lock_guard<std::mutex> lk(c.mu);
    if (mode >= 0 && mode < WINOME_POWER_MODE_COUNT)
      c.power_mode = mode;
  }
  return c.client.send_async(
             "power.set_mode",
             "{\"mode\":" + std::to_string(static_cast<int>(mode)) + "}")
             ? TRUE
             : FALSE;
}

gboolean winome_power_mode_available(WinomePowerMode mode) {
  if (mode < 0 || mode >= WINOME_POWER_MODE_COUNT)
    return FALSE;
  auto& c = cache();
  std::lock_guard<std::mutex> lk(c.mu);
  return c.power_avail[mode] ? TRUE : FALSE;
}

const char* winome_power_mode_label(WinomePowerMode mode) {
  const gboolean zh = winome::is_zh() ? TRUE : FALSE;
  switch (mode) {
    case WINOME_POWER_SAVER:       return zh ? "节能" : "Power Saver";
    case WINOME_POWER_BALANCED:    return zh ? "均衡" : "Balanced";
    case WINOME_POWER_PERFORMANCE: return zh ? "性能" : "Performance";
    default:                       return "";
  }
}

const char* winome_power_mode_icon(WinomePowerMode mode) {
  switch (mode) {
    case WINOME_POWER_SAVER:       return "power-profile-power-saver-symbolic";
    case WINOME_POWER_BALANCED:    return "power-profile-balanced-symbolic";
    case WINOME_POWER_PERFORMANCE: return "power-profile-performance-symbolic";
    default:                       return "power-profile-balanced-symbolic";
  }
}
