// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "domain-system.h"

#include "power-modes.h"
#include "system-status.h"
#include "wifi-networks.h"
#include "winrt-bridge.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace winome {
namespace {

std::string serialize_wifi_status_fields(const WinomeWifiStatus& st, bool valid) {
  char buf[192];
  std::snprintf(buf, sizeof(buf),
                "\"valid\":%s,\"enabled\":%s,\"connected\":%s,\"signal\":%d",
                valid ? "true" : "false", st.enabled ? "true" : "false",
                st.connected ? "true" : "false", st.signal_quality);
  return std::string("{") + buf +
         ",\"ssid\":" + worker_json_escape(st.ssid) + "}";
}

std::string serialize_wifi_networks_array(const WinomeWifiNetwork* nets,
                                          guint count) {
  std::string out = "[";
  for (guint i = 0; i < count; ++i) {
    if (i > 0)
      out.push_back(',');
    const bool has_prof = winome_wifi_has_profile(nets[i].ssid) != FALSE;
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "\"signal\":%d,\"connected\":%s,\"secured\":%s,"
                  "\"connectable\":%s,\"has_profile\":%s,"
                  "\"freq_khz\":%d,\"wifi_gen\":%d,\"wpa3\":%s",
                  nets[i].signal_quality, nets[i].connected ? "true" : "false",
                  nets[i].secured ? "true" : "false",
                  nets[i].connectable ? "true" : "false",
                  has_prof ? "true" : "false",
                  nets[i].frequency_khz, nets[i].wifi_gen,
                  nets[i].wpa3 ? "true" : "false");
    out += "{\"ssid\":" + worker_json_escape(nets[i].ssid) + "," + buf + "}";
  }
  out.push_back(']');
  return out;
}

std::string serialize_notifications_payload(
    const WinomeMediaInfo& media,
    bool got_notifs,
    bool toast_allowed,
    const std::vector<WinomeSystemNotification>& list) {
  std::string out = "{\"media\":{\"active\":";
  out += media.active ? "true" : "false";
  out += ",\"playing\":";
  out += media.playing ? "true" : "false";
  out += ",\"title\":" + worker_json_escape(media.title);
  out += ",\"artist\":" + worker_json_escape(media.artist);
  out += ",\"album\":" + worker_json_escape(media.album);
  out += ",\"app_id\":" + worker_json_escape(media.app_id);
  out += "},\"got_notifs\":";
  out += got_notifs ? "true" : "false";
  out += ",\"toast_allowed\":";
  out += toast_allowed ? "true" : "false";
  out += ",\"notifs\":[";
  for (size_t i = 0; i < list.size(); ++i) {
    if (i > 0)
      out.push_back(',');
    const auto& n = list[i];
    out += "{\"id\":" + std::to_string(n.id) +
           ",\"ts\":" + std::to_string(n.timestamp_unix) +
           ",\"app_name\":" + worker_json_escape(n.app_name) +
           ",\"app_id\":" + worker_json_escape(n.app_id) +
           ",\"title\":" + worker_json_escape(n.title) +
           ",\"body\":" + worker_json_escape(n.body) +
           ",\"launch_args\":" + worker_json_escape(n.launch_args) +
           ",\"activation_type\":" + worker_json_escape(n.activation_type) +
           ",\"url\":" + worker_json_escape(n.url) +
           ",\"image_logo\":" + worker_json_escape(n.image_logo_path) +
           ",\"image_hero\":" + worker_json_escape(n.image_hero_path) +
           ",\"input_id\":" + worker_json_escape(n.input_id) +
           ",\"input_placeholder\":" + worker_json_escape(n.input_placeholder) +
           ",\"actions\":[";
    for (size_t j = 0; j < n.actions.size(); ++j) {
      if (j > 0)
        out.push_back(',');
      out += "{\"label\":" + worker_json_escape(n.actions[j].label) +
             ",\"arguments\":" + worker_json_escape(n.actions[j].arguments) +
             ",\"activation_type\":" +
             worker_json_escape(n.actions[j].activation_type) + "}";
    }
    out += "]}";
  }
  out += "]}";
  return out;
}

class SystemDomainHandler final : public IWorkerDomainHandler {
 public:
  ~SystemDomainHandler() override { stop(); }

  void start(WorkerPipeChannel* pipe) override {
    pipe_ = pipe;
    stop_flag_.store(false, std::memory_order_release);

    start_volume_monitor();
    add_volume_listener(on_volume_cb, this);
    winome_wifi_add_listener(on_wifi_cb, this);
    set_brightness_probe_updated_cb(on_brightness_cb);
    s_active_instance_.store(this, std::memory_order_release);

    poller_thread_ = std::thread(&SystemDomainHandler::poller_loop, this);
    notif_thread_ = std::thread(&SystemDomainHandler::notif_loop, this);
  }

  void stop() override {
    if (stop_flag_.exchange(true, std::memory_order_acq_rel))
      return;

    s_active_instance_.store(nullptr, std::memory_order_release);
    set_brightness_probe_updated_cb(nullptr);
    remove_volume_listener(on_volume_cb, this);
    winome_wifi_remove_listener(on_wifi_cb, this);

    {
      std::lock_guard<std::mutex> lk(mu_);
      status_dirty_ = true;
      notif_dirty_ = true;
    }
    cv_.notify_all();
    notif_cv_.notify_all();

    if (poller_thread_.joinable())
      poller_thread_.join();
    if (notif_thread_.joinable())
      notif_thread_.join();

    stop_volume_monitor();
    stop_brightness_worker();
    winome_wifi_shutdown_notifications();
    winrt_shutdown();
    pipe_ = nullptr;
  }

  bool handle_op(const std::string& op,
                 const std::string& params_json,
                 WorkerPipeChannel* pipe,
                 std::string* out_data_json,
                 std::string* out_err) override {
    if (op == "system.refresh") {
      request_status_push(true);
      request_notif_push(true);
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "system.get_snapshot") {
      *out_data_json = sample_status_json(false, false, false);
      return true;
    }
    if (op == "system.set_volume") {
      double v = 0.0;
      if (!worker_json_get_double(params_json, "value", &v)) {
        *out_err = "missing_value";
        return false;
      }
      const bool ok = set_volume(v);
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "system.toggle_mute") {
      const bool ok = toggle_mute();
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "audio.outputs") {
      AudioOutputDevice devs[24] = {};
      const int n = get_audio_output_devices(devs, 24);
      std::string out = "{\"devices\":[";
      for (int i = 0; i < n; ++i) {
        if (i > 0)
          out.push_back(',');
        out += "{\"id\":" + worker_json_escape(devs[i].id) +
               ",\"name\":" + worker_json_escape(devs[i].name) +
               ",\"is_default\":" + (devs[i].is_default ? "true" : "false") +
               "}";
      }
      out += "]}";
      *out_data_json = std::move(out);
      return true;
    }
    if (op == "audio.set_default") {
      std::string dev_id;
      if (!worker_json_get_string(params_json, "id", &dev_id) ||
          dev_id.empty()) {
        *out_err = "missing_id";
        return false;
      }
      const bool ok = set_default_audio_output_device(dev_id.c_str());
      request_status_push(false, /*volume_evt=*/true, /*wifi_evt=*/false,
                          /*bright_evt=*/false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "system.set_brightness") {
      double v = 0.5;
      if (!worker_json_get_double(params_json, "value", &v)) {
        *out_err = "missing_value";
        return false;
      }
      set_brightness_async(v);
      request_status_push(false);
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "system.invalidate_brightness") {
      invalidate_brightness_cache();
      request_status_push(true);
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "system.set_app_dark_mode") {
      bool dark = true;
      (void)worker_json_get_bool(params_json, "dark", &dark);
      const bool ok = set_app_dark_mode(dark);
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "system.set_system_dark_mode") {
      bool dark = true;
      (void)worker_json_get_bool(params_json, "dark", &dark);
      const bool ok = set_system_dark_mode(dark);
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "system.set_dark_mode") {
      bool dark = true;
      (void)worker_json_get_bool(params_json, "dark", &dark);
      const bool ok = set_dark_mode(dark);
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "system.set_night_light") {
      bool enabled = false;
      (void)worker_json_get_bool(params_json, "enabled", &enabled);
      const bool ok = set_night_light(enabled);
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "system.set_dnd") {
      bool enabled = false;
      (void)worker_json_get_bool(params_json, "enabled", &enabled);
      const bool ok = set_do_not_disturb(enabled);
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "system.set_airplane_mode") {
      bool enabled = false;
      (void)worker_json_get_bool(params_json, "enabled", &enabled);
      const bool ok = set_airplane_mode(enabled);
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "system.power_action") {
      std::string act;
      bool force = false;
      (void)worker_json_get_string(params_json, "action", &act);
      (void)worker_json_get_bool(params_json, "force", &force);
      if (act == "lock")                 lock_screen();
      else if (act == "logout")          log_out();
      else if (act == "suspend")         suspend_system();
      else if (act == "hibernate")       hibernate_system();
      else if (act == "shutdown")        shutdown_system_ex(false, force);
      else if (act == "shutdown_update") shutdown_system_ex(true, force);
      else if (act == "restart")         restart_system_ex(false, force);
      else if (act == "restart_update")  restart_system_ex(true, force);
      else {
        *out_err = "unknown_power_action:" + act;
        return false;
      }
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "power.set_mode") {
      int64_t mode = WINOME_POWER_BALANCED;
      (void)worker_json_get_int64(params_json, "mode", &mode);
      const bool ok =
          winome_power_set_mode(static_cast<WinomePowerMode>(mode)) != FALSE;
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "wifi.set_enabled") {
      bool enabled = true;
      (void)worker_json_get_bool(params_json, "enabled", &enabled);
      const bool ok = winome_wifi_set_enabled(enabled ? TRUE : FALSE) != FALSE;
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "wifi.warm_cache") {
      winome_wifi_warm_cache_async();
      *out_data_json = "{\"ok\":true}";
      return true;
    }
    if (op == "system.time_resync") {
      const bool ok = trigger_windows_time_resync_async();
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "wifi.query_snapshot") {
      bool trigger_scan = false;
      (void)worker_json_get_bool(params_json, "trigger_scan", &trigger_scan);
      WinomeWifiStatus st{};
      WinomeWifiNetwork* nets = nullptr;
      guint count = 0;
      const gboolean ok = winome_wifi_query_snapshot_threadsafe(
          &st, &nets, &count, trigger_scan ? TRUE : FALSE);
      std::string data = "{\"ok\":";
      data += ok ? "true" : "false";
      data += ",\"status\":" + serialize_wifi_status_fields(st, ok != FALSE);
      data += ",\"networks\":" +
              serialize_wifi_networks_array(nets, ok ? count : 0);
      data += "}";
      if (nets != nullptr)
        winome_wifi_free_networks(nets);
      *out_data_json = std::move(data);
      return true;
    }
    if (op == "wifi.connect") {
      std::string ssid;
      (void)worker_json_get_string(params_json, "ssid", &ssid);
      const bool ok = winome_wifi_connect(ssid.c_str()) != FALSE;
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "wifi.connect_password") {
      std::string ssid, password;
      bool open_net = false;
      (void)worker_json_get_string(params_json, "ssid", &ssid);
      (void)worker_json_get_string(params_json, "password", &password);
      (void)worker_json_get_bool(params_json, "open", &open_net);
      const bool ok = winome_wifi_connect_with_password(
                          ssid.c_str(), password.c_str(),
                          open_net ? TRUE : FALSE) != FALSE;
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "wifi.disconnect") {
      const bool ok = winome_wifi_disconnect() != FALSE;
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "bt.set_enabled") {
      bool enabled = false;
      (void)worker_json_get_bool(params_json, "enabled", &enabled);
      const bool ok = set_bluetooth_enabled(enabled);
      request_status_push(false);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "bt.devices") {
      bool inquiry = false;
      (void)worker_json_get_bool(params_json, "inquiry", &inquiry);
      BluetoothDevice devs[24] = {};
      const int n = get_bluetooth_devices_ex(devs, 24, inquiry);
      std::string out = "{\"devices\":[";
      for (int i = 0; i < n; ++i) {
        if (i > 0)
          out.push_back(',');
        out += "{\"name\":" + worker_json_escape(devs[i].name) +
               ",\"address\":" + std::to_string(devs[i].address) +
               ",\"connected\":" + (devs[i].connected ? "true" : "false") +
               ",\"paired\":" + (devs[i].paired ? "true" : "false") + "}";
      }
      out += "]}";
      *out_data_json = std::move(out);
      return true;
    }
    if (op == "bt.set_device_connected") {
      uint64_t address = 0;
      bool connect = true;
      if (!worker_json_get_uint64(params_json, "address", &address) ||
          address == 0) {
        *out_err = "missing_address";
        return false;
      }
      (void)worker_json_get_bool(params_json, "connect", &connect);
      const bool ok = set_bluetooth_device_connected(address, connect);
      request_status_push(true);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "winrt.media_control") {
      int64_t act = 0;
      (void)worker_json_get_int64(params_json, "action", &act);
      const bool ok = winrt_media_control(static_cast<WinomeMediaAction>(act));
      request_notif_push(true, /*schedule_settle_probes=*/true);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "winrt.remove_notification") {
      uint64_t nid = 0;
      (void)worker_json_get_uint64(params_json, "id", &nid);
      const bool ok = winrt_remove_notification(static_cast<uint32_t>(nid));
      request_notif_push(true);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "winrt.clear_notifications") {
      const bool ok = winrt_clear_notifications();
      request_notif_push(true);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "winrt.activate_notification") {
      std::string app_id, app_name, launch_args, act_type, fallback_url;
      std::string input_id, input_val;
      (void)worker_json_get_string(params_json, "app_id", &app_id);
      (void)worker_json_get_string(params_json, "app_name", &app_name);
      (void)worker_json_get_string(params_json, "launch_args", &launch_args);
      (void)worker_json_get_string(params_json, "activation_type", &act_type);
      (void)worker_json_get_string(params_json, "fallback_url", &fallback_url);
      (void)worker_json_get_string(params_json, "input_id", &input_id);
      (void)worker_json_get_string(params_json, "input_value", &input_val);
      std::vector<WinomeNotificationInput> inputs;
      if (!input_id.empty())
        inputs.push_back(WinomeNotificationInput{input_id, input_val});
      const bool ok = winrt_activate_notification(
          app_id, app_name, launch_args, act_type, fallback_url, inputs);
      *out_data_json = std::string("{\"ok\":") + (ok ? "true}" : "false}");
      return true;
    }
    if (op == "fault.crash") {
      TerminateProcess(GetCurrentProcess(), 0xC0000005u);
      return false;
    }
    if (op == "fault.hang") {
      while (true)
        Sleep(1000);
    }

    (void)pipe;
    *out_err = "unknown_system_op:" + op;
    return false;
  }

 private:
  static void on_volume_cb(void* ud) {
    auto* self = static_cast<SystemDomainHandler*>(ud);
    if (self != nullptr) {
      const bool from_endpoint = consume_volume_endpoint_notify_flag();
      const bool from_device = consume_audio_device_change_flag();
      self->request_status_push(false,
                                /*volume_evt=*/(from_endpoint && !from_device),
                                /*wifi_evt=*/false,
                                /*bright_evt=*/false,
                                /*audio_dev_evt=*/from_device);
    }
  }

  static void on_wifi_cb(gpointer ud) {
    auto* self = static_cast<SystemDomainHandler*>(ud);
    if (self != nullptr)
      self->request_status_push(false, /*volume_evt=*/false, /*wifi_evt=*/true,
                                /*bright_evt=*/false);
  }

  static void on_brightness_cb() {
    if (auto* self = s_active_instance_.load(std::memory_order_acquire))
      self->request_status_push(false, /*volume_evt=*/false, /*wifi_evt=*/false,
                                /*bright_evt=*/true);
  }

  void request_status_push(bool force,
                           bool volume_evt = false,
                           bool wifi_evt = false,
                           bool bright_evt = false,
                           bool audio_dev_evt = false) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      status_dirty_ = true;
      if (force) status_force_ = true;
      if (volume_evt) volume_event_pending_ = true;
      if (wifi_evt) wifi_event_pending_ = true;
      if (bright_evt) bright_event_pending_ = true;
      if (audio_dev_evt) audio_dev_event_pending_ = true;
    }
    cv_.notify_one();
  }

  void request_notif_push(bool force, bool schedule_settle_probes = false) {
    {
      std::lock_guard<std::mutex> lk(notif_mu_);
      notif_dirty_ = true;
      if (force) notif_force_ = true;
      if (schedule_settle_probes) {
        const auto now = std::chrono::steady_clock::now();
        notif_reprobe_at_1_ = now + std::chrono::milliseconds(250);
        notif_reprobe_at_2_ = now + std::chrono::milliseconds(750);
        has_notif_reprobe_1_ = true;
        has_notif_reprobe_2_ = true;
      }
    }
    notif_cv_.notify_one();
  }

  std::string sample_status_json(bool volume_evt,
                                 bool wifi_evt,
                                 bool bright_evt,
                                 bool audio_dev_evt = false) {
    BatteryStatus bat{};
    const bool bat_ok = get_battery_status(&bat);

    double vol = 0.0;
    const bool vol_ok = get_volume(&vol);
    bool muted = false;
    const bool mute_ok = get_mute(&muted);

    double bright = 0.5;
    const bool bright_ok = get_brightness_nonblocking(&bright);

    WinomeWifiStatus wifi{};
    const bool wifi_ok = winome_wifi_get_status(&wifi) != FALSE;

    bool net_conn = false;
    const bool net_ok = get_network_connected(&net_conn);
    char net_name[128] = "";
    const bool net_name_ok = get_network_name(net_name, sizeof(net_name));

    bool bt_present = false;
    bool bt_enabled = false;
    char bt_name[249] = "";
    const bool bt_ok =
        get_bluetooth_status(&bt_present, &bt_enabled, bt_name, sizeof(bt_name));

    const WinomePowerMode pmode = winome_power_get_active();
    const bool p_saver = winome_power_mode_available(WINOME_POWER_SAVER) != FALSE;
    const bool p_bal = winome_power_mode_available(WINOME_POWER_BALANCED) != FALSE;
    const bool p_perf =
        winome_power_mode_available(WINOME_POWER_PERFORMANCE) != FALSE;

    bool apps_dark = true;
    bool sys_dark = true;
    const bool theme_ok = get_theme_modes(&apps_dark, &sys_dark);

    bool night_on = false;
    const bool night_ok = get_night_light(&night_on);

    bool dnd_on = false;
    const bool dnd_ok = get_do_not_disturb(&dnd_on);

    bool air_on = false;
    const bool air_ok = get_airplane_mode(&air_on);

    const bool kbd_bl = has_keyboard_backlight();
    const bool pending_updates = has_pending_windows_updates();
    const bool hibernate_ok = is_hibernate_allowed();

    char buf[896];
    std::snprintf(
        buf, sizeof(buf),
        "{\"bat_ok\":%s,\"bat_present\":%s,\"bat_charging\":%s,\"bat_pct\":%d,"
        "\"vol_ok\":%s,\"vol\":%.4f,\"mute_ok\":%s,\"muted\":%s,"
        "\"bright_ok\":%s,\"bright\":%.4f,"
        "\"net_ok\":%s,\"net_conn\":%s,\"net_name_ok\":%s,"
        "\"bt_ok\":%s,\"bt_present\":%s,\"bt_enabled\":%s,"
        "\"power_mode\":%d,\"p_saver\":%s,\"p_bal\":%s,\"p_perf\":%s,"
        "\"theme_ok\":%s,\"apps_dark\":%s,\"sys_dark\":%s,"
        "\"night_ok\":%s,\"night\":%s,\"dnd_ok\":%s,\"dnd\":%s,"
        "\"air_ok\":%s,\"air\":%s,\"kbd_bl\":%s,"
        "\"pending_updates\":%s,\"hibernate_allowed\":%s,"
        "\"ev_vol\":%s,\"ev_audio_dev\":%s,\"ev_wifi\":%s,\"ev_bright\":%s",
        bat_ok ? "true" : "false", bat.present ? "true" : "false",
        bat.charging ? "true" : "false", bat.percentage,
        vol_ok ? "true" : "false", vol, mute_ok ? "true" : "false",
        muted ? "true" : "false", bright_ok ? "true" : "false", bright,
        net_ok ? "true" : "false", net_conn ? "true" : "false",
        net_name_ok ? "true" : "false", bt_ok ? "true" : "false",
        bt_present ? "true" : "false", bt_enabled ? "true" : "false",
        static_cast<int>(pmode), p_saver ? "true" : "false",
        p_bal ? "true" : "false", p_perf ? "true" : "false",
        theme_ok ? "true" : "false", apps_dark ? "true" : "false",
        sys_dark ? "true" : "false", night_ok ? "true" : "false",
        night_on ? "true" : "false", dnd_ok ? "true" : "false",
        dnd_on ? "true" : "false", air_ok ? "true" : "false",
        air_on ? "true" : "false", kbd_bl ? "true" : "false",
        pending_updates ? "true" : "false", hibernate_ok ? "true" : "false",
        volume_evt ? "true" : "false", audio_dev_evt ? "true" : "false",
        wifi_evt ? "true" : "false", bright_evt ? "true" : "false");

    std::string out(buf);
    out += ",\"net_name\":" + worker_json_escape(net_name);
    out += ",\"bt_name\":" + worker_json_escape(bt_name);
    out += ",\"wifi\":" + serialize_wifi_status_fields(wifi, wifi_ok);
    out.push_back('}');
    return out;
  }

  void poller_loop() {
    std::string last_canonical;
    // Publish initial snapshot immediately on startup.
    {
      std::lock_guard<std::mutex> lk(mu_);
      status_dirty_ = true;
      status_force_ = true;
    }

    while (!stop_flag_.load(std::memory_order_acquire)) {
      bool force = false;
      bool vol_evt = false;
      bool audio_dev_evt = false;
      bool wifi_evt = false;
      bool bright_evt = false;
      {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait_for(lk, std::chrono::milliseconds(2000), [&] {
          return stop_flag_.load(std::memory_order_acquire) || status_dirty_;
        });
        if (stop_flag_.load(std::memory_order_acquire))
          break;
        status_dirty_ = false;
        force = status_force_;
        status_force_ = false;
        vol_evt = volume_event_pending_;
        volume_event_pending_ = false;
        audio_dev_evt = audio_dev_event_pending_;
        audio_dev_event_pending_ = false;
        wifi_evt = wifi_event_pending_;
        wifi_event_pending_ = false;
        bright_evt = bright_event_pending_;
        bright_event_pending_ = false;
      }

      const std::string data =
          sample_status_json(vol_evt, wifi_evt, bright_evt, audio_dev_evt);
      // Compare without transient event-trigger flags so unchanged periodic
      // ticks produce zero pipe traffic.
      const std::string canonical = sample_status_json(false, false, false, false);
      if (force || vol_evt || audio_dev_evt || wifi_evt || bright_evt ||
          canonical != last_canonical) {
        last_canonical = canonical;
        if (pipe_ != nullptr && pipe_->is_open()) {
          pipe_->write_frame(
              "{\"type\":\"event\",\"event\":\"system.status\",\"data\":" +
                  data + "}",
              1000);
        }
      }
    }
  }

  void notif_loop() {
    std::string last_payload;
    bool first = true;

    while (!stop_flag_.load(std::memory_order_acquire)) {
      bool force = false;
      if (!first) {
        std::unique_lock<std::mutex> lk(notif_mu_);
        const auto now = std::chrono::steady_clock::now();
        auto wake_at = now + std::chrono::milliseconds(1000);
        if (has_notif_reprobe_1_ && notif_reprobe_at_1_ < wake_at)
          wake_at = notif_reprobe_at_1_;
        if (has_notif_reprobe_2_ && notif_reprobe_at_2_ < wake_at)
          wake_at = notif_reprobe_at_2_;

        notif_cv_.wait_until(lk, wake_at, [&] {
          return stop_flag_.load(std::memory_order_acquire) || notif_dirty_;
        });
        if (stop_flag_.load(std::memory_order_acquire))
          break;
        const auto woke = std::chrono::steady_clock::now();
        if (has_notif_reprobe_1_ && woke >= notif_reprobe_at_1_)
          has_notif_reprobe_1_ = false;
        if (has_notif_reprobe_2_ && woke >= notif_reprobe_at_2_)
          has_notif_reprobe_2_ = false;
        notif_dirty_ = false;
        force = notif_force_;
        notif_force_ = false;
      }
      first = false;

      WinomeMediaInfo media{};
      winrt_get_media_info(&media);
      std::vector<WinomeSystemNotification> list;
      bool allowed = false;
      const bool got = winrt_get_notifications(&list, &allowed);
      const std::string payload =
          serialize_notifications_payload(media, got, allowed, list);
      if (force || payload != last_payload) {
        last_payload = payload;
        if (pipe_ != nullptr && pipe_->is_open()) {
          pipe_->write_frame(
              "{\"type\":\"event\",\"event\":\"system.notifications\",\"data\":" +
                  payload + "}",
              1500);
        }
      }
    }
  }

  static std::atomic<SystemDomainHandler*> s_active_instance_;

  WorkerPipeChannel* pipe_ = nullptr;
  std::atomic<bool> stop_flag_{false};

  std::mutex mu_;
  std::condition_variable cv_;
  bool status_dirty_ = false;
  bool status_force_ = false;
  bool volume_event_pending_ = false;
  bool audio_dev_event_pending_ = false;
  bool wifi_event_pending_ = false;
  bool bright_event_pending_ = false;
  std::thread poller_thread_;

  std::mutex notif_mu_;
  std::condition_variable notif_cv_;
  bool notif_dirty_ = false;
  bool notif_force_ = false;
  bool has_notif_reprobe_1_ = false;
  bool has_notif_reprobe_2_ = false;
  std::chrono::steady_clock::time_point notif_reprobe_at_1_{};
  std::chrono::steady_clock::time_point notif_reprobe_at_2_{};
  std::thread notif_thread_;
};

std::atomic<SystemDomainHandler*> SystemDomainHandler::s_active_instance_{nullptr};

}  // namespace

std::unique_ptr<IWorkerDomainHandler> create_system_domain_handler() {
  return std::make_unique<SystemDomainHandler>();
}

}  // namespace winome
