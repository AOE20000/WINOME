// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Clean-room GPL-2.0-only native GNOME Settings panels (Wi-Fi, Bluetooth,
// Sound, Power, Notifications, Displays, Keyboard) powered by libadwaita
// (LGPL-2.1-or-later) and WINOME's System Domain Worker RPC service.

#include "panels-hardware.h"

#include "host-utils.h"
#include "panel-registry.h"
#include "shell-touch-compat.h"
#include "shell-client.h"
#include "worker-protocol.h"

#include <adwaita.h>
#include <gdk/win32/gdkwin32.h>
#include <shellapi.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace winome::settings {
namespace {

struct SystemSnapshot {
  bool valid = false;
  bool bat_ok = false;
  bool bat_present = false;
  bool bat_charging = false;
  int bat_pct = 0;
  bool vol_ok = false;
  double vol = 0.5;
  bool muted = false;
  bool bright_ok = false;
  double bright = 0.5;
  bool bt_present = false;
  bool bt_enabled = false;
  std::string bt_name;
  int power_mode = 1;  // 0=saver, 1=balanced, 2=performance
  bool p_saver = true;
  bool p_bal = true;
  bool p_perf = false;
  bool night = false;
  bool dnd = false;
  bool air = false;
  bool hibernate_allowed = false;
  bool wifi_valid = false;
  bool wifi_enabled = false;
  bool wifi_connected = false;
  std::string wifi_ssid;
  int wifi_signal = 0;
};

SystemSnapshot fetch_system_snapshot(SettingsContext* ctx) {
  SystemSnapshot s{};
  if (ctx == nullptr || ctx->self_test_mode || !ctx->system_worker_connected)
    return s;
  std::string data;
  std::string err;
  if (!ctx->system_worker.request_sync("system.get_snapshot", "{}", &data, &err,
                                       800)) {
    return s;
  }
  s.valid = true;
  int64_t tmp_i = 0;
  (void)worker_json_get_bool(data, "bat_ok", &s.bat_ok);
  (void)worker_json_get_bool(data, "bat_present", &s.bat_present);
  (void)worker_json_get_bool(data, "bat_charging", &s.bat_charging);
  if (worker_json_get_int64(data, "bat_pct", &tmp_i))
    s.bat_pct = static_cast<int>(tmp_i);
  (void)worker_json_get_bool(data, "vol_ok", &s.vol_ok);
  (void)worker_json_get_double(data, "vol", &s.vol);
  (void)worker_json_get_bool(data, "muted", &s.muted);
  (void)worker_json_get_bool(data, "bright_ok", &s.bright_ok);
  (void)worker_json_get_double(data, "bright", &s.bright);
  (void)worker_json_get_bool(data, "bt_present", &s.bt_present);
  (void)worker_json_get_bool(data, "bt_enabled", &s.bt_enabled);
  (void)worker_json_get_string(data, "bt_name", &s.bt_name);
  if (worker_json_get_int64(data, "power_mode", &tmp_i))
    s.power_mode = static_cast<int>(tmp_i);
  (void)worker_json_get_bool(data, "p_saver", &s.p_saver);
  (void)worker_json_get_bool(data, "p_bal", &s.p_bal);
  (void)worker_json_get_bool(data, "p_perf", &s.p_perf);
  (void)worker_json_get_bool(data, "night", &s.night);
  (void)worker_json_get_bool(data, "dnd", &s.dnd);
  (void)worker_json_get_bool(data, "air", &s.air);
  (void)worker_json_get_bool(data, "hibernate_allowed", &s.hibernate_allowed);

  std::string wifi_raw;
  if (worker_json_get_raw(data, "wifi", &wifi_raw)) {
    (void)worker_json_get_bool(wifi_raw, "valid", &s.wifi_valid);
    (void)worker_json_get_bool(wifi_raw, "enabled", &s.wifi_enabled);
    (void)worker_json_get_bool(wifi_raw, "connected", &s.wifi_connected);
    (void)worker_json_get_string(wifi_raw, "ssid", &s.wifi_ssid);
    if (worker_json_get_int64(wifi_raw, "signal", &tmp_i))
      s.wifi_signal = static_cast<int>(tmp_i);
  }
  return s;
}

std::string wide_to_utf8_hw(const std::wstring& w) {
  if (w.empty())
    return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(),
                                    static_cast<int>(w.size()), nullptr, 0,
                                    nullptr, nullptr);
  if (n <= 0)
    return {};
  std::string out(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                      &out[0], n, nullptr, nullptr);
  return out;
}

GtkWidget* make_hw_uri_row(SettingsContext* ctx,
                           const char* title_en,
                           const char* title_zh,
                           const char* sub_en,
                           const char* sub_zh,
                           const char* icon_name,
                           const std::string& uri) {
  GtkWidget* row = adw_action_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                ctx->tr(title_en, title_zh));
  if (sub_en != nullptr && sub_en[0] != '\0')
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), ctx->tr(sub_en, sub_zh));
  if (icon_name != nullptr && icon_name[0] != '\0') {
    adw_action_row_add_prefix(ADW_ACTION_ROW(row),
                              gtk_image_new_from_icon_name(icon_name));
  }
  GtkWidget* btn = gtk_button_new_with_label(ctx->tr("Open", "打开"));
  gtk_widget_set_valign(btn, GTK_ALIGN_CENTER);
  auto* heap_uri = new std::string(uri);
  g_signal_connect_data(
      btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer p) {
        auto* u = static_cast<std::string*>(p);
        if (u != nullptr)
          open_windows_uri(*u);
      }),
      heap_uri,
      [](gpointer p, GClosure*) { delete static_cast<std::string*>(p); },
      static_cast<GConnectFlags>(0));
  adw_action_row_add_suffix(ADW_ACTION_ROW(row), btn);
  adw_action_row_set_activatable_widget(ADW_ACTION_ROW(row), btn);
  return row;
}

GtkWidget* make_config_switch_row(SettingsContext* ctx,
                                  const char* title_en,
                                  const char* title_zh,
                                  const char* sub_en,
                                  const char* sub_zh,
                                  const std::string& key,
                                  bool initial) {
  GtkWidget* row = adw_switch_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                ctx->tr(title_en, title_zh));
  if (sub_en != nullptr && sub_en[0] != '\0')
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), ctx->tr(sub_en, sub_zh));
  g_object_set_data(G_OBJECT(row), "winome-syncing", GINT_TO_POINTER(1));
  adw_switch_row_set_active(ADW_SWITCH_ROW(row), initial ? TRUE : FALSE);
  g_object_set_data(G_OBJECT(row), "winome-syncing", nullptr);

  struct Bind {
    SettingsContext* ctx;
    std::string key;
  };
  auto* bind = new Bind{ctx, key};
  g_signal_connect_data(
      row, "notify::active",
      G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer ud) {
        auto* b = static_cast<Bind*>(ud);
        if (b == nullptr || b->ctx == nullptr ||
            g_object_get_data(obj, "winome-syncing") != nullptr) {
          return;
        }
        const bool on = adw_switch_row_get_active(ADW_SWITCH_ROW(obj)) != FALSE;
        bool via_ipc = false;
        std::string err;
        const bool ok = apply_config_key(&b->ctx->config, b->key,
                                         on ? "true" : "false", &via_ipc, &err);
        if (b->ctx->show_toast) {
          b->ctx->show_toast(
              ok ? (via_ipc ? b->ctx->tr("Applied to running WINOME Shell",
                                         "已实时应用到 WINOME 桌面")
                            : b->ctx->tr("Saved to config.json", "已保存到 config.json"))
                 : b->ctx->tr("Failed to save setting", "保存设置失败"));
        }
      }),
      bind, [](gpointer p, GClosure*) { delete static_cast<Bind*>(p); },
      static_cast<GConnectFlags>(0));
  return row;
}

GtkWidget* make_worker_switch_row(SettingsContext* ctx,
                                  const char* title_en,
                                  const char* title_zh,
                                  const char* sub_en,
                                  const char* sub_zh,
                                  const std::string& op,
                                  const std::string& field_name,
                                  bool initial,
                                  bool sensitive) {
  GtkWidget* row = adw_switch_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                ctx->tr(title_en, title_zh));
  if (sub_en != nullptr && sub_en[0] != '\0')
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), ctx->tr(sub_en, sub_zh));
  g_object_set_data(G_OBJECT(row), "winome-syncing", GINT_TO_POINTER(1));
  adw_switch_row_set_active(ADW_SWITCH_ROW(row), initial ? TRUE : FALSE);
  g_object_set_data(G_OBJECT(row), "winome-syncing", nullptr);
  gtk_widget_set_sensitive(row, sensitive ? TRUE : FALSE);

  struct Bind {
    SettingsContext* ctx;
    std::string op;
    std::string field;
  };
  auto* bind = new Bind{ctx, op, field_name};
  g_signal_connect_data(
      row, "notify::active",
      G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer ud) {
        auto* b = static_cast<Bind*>(ud);
        if (b == nullptr || b->ctx == nullptr ||
            g_object_get_data(obj, "winome-syncing") != nullptr ||
            !b->ctx->system_worker_connected) {
          return;
        }
        const bool on = adw_switch_row_get_active(ADW_SWITCH_ROW(obj)) != FALSE;
        const std::string params = "{\"" + b->field + "\":" +
                                   (on ? "true}" : "false}");
        b->ctx->system_worker.send_async(b->op, params);
      }),
      bind, [](gpointer p, GClosure*) { delete static_cast<Bind*>(p); },
      static_cast<GConnectFlags>(0));
  return row;
}

GtkWidget* make_info_row_hw(SettingsContext* ctx,
                            const char* title_en,
                            const char* title_zh,
                            const std::string& val) {
  GtkWidget* row = adw_action_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                ctx->tr(title_en, title_zh));
  adw_action_row_set_subtitle(ADW_ACTION_ROW(row), val.c_str());
  gtk_widget_add_css_class(row, "property");
  return row;
}

GtkWidget* make_offline_banner(SettingsContext* ctx) {
  GtkWidget* row = adw_action_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
  adw_preferences_row_set_title(
      ADW_PREFERENCES_ROW(row),
      ctx->tr("System Worker Offline", "系统域 Worker 未连接"));
  adw_action_row_set_subtitle(
      ADW_ACTION_ROW(row),
      ctx->tr("Start WINOME Shell to enable live hardware controls on this page.",
              "启动 WINOME 桌面后即可在此页面实时控制硬件状态。"));
  adw_action_row_add_prefix(
      ADW_ACTION_ROW(row),
      gtk_image_new_from_icon_name("dialog-information-symbolic"));
  return row;
}

}  // namespace

// ---------------------------------------------------------------------------
// Native Panel: Wi-Fi & Network
// ---------------------------------------------------------------------------

GtkWidget* create_wifi_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Wi-Fi & Network", "Wi-Fi 与网络"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "network-wireless-symbolic");

  const SystemSnapshot snap = fetch_system_snapshot(ctx);

  GtkWidget* radio_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(radio_grp),
                                  ctx->tr("Wireless", "无线网络"));
  if (!snap.valid && !ctx->self_test_mode)
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(radio_grp),
                              make_offline_banner(ctx));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(radio_grp),
      make_worker_switch_row(
          ctx, "Wi-Fi", "无线局域网 (Wi-Fi)",
          snap.wifi_connected
              ? snap.wifi_ssid.c_str()
              : ctx->tr("Enable or disable wireless adapter",
                        "开启或关闭无线网卡"),
          snap.wifi_connected ? snap.wifi_ssid.c_str() : "开启或关闭无线网卡",
          "wifi.set_enabled", "enabled", snap.wifi_enabled, snap.valid));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(radio_grp),
      make_worker_switch_row(
          ctx, "Airplane Mode", "飞行模式",
          "Disable Wi-Fi, Bluetooth and cellular radios",
          "同时关闭 Wi-Fi、蓝牙与移动无线电",
          "system.set_airplane_mode", "enabled", snap.air, snap.valid));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(radio_grp));

  // Visible Networks Group
  GtkWidget* net_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(net_grp),
                                  ctx->tr("Visible Networks", "可用无线网络"));

  if (snap.valid && snap.wifi_enabled) {
    std::string wdata, werr;
    if (ctx->system_worker.request_sync("wifi.query_snapshot",
                                        "{\"trigger_scan\":false}", &wdata,
                                        &werr, 1200)) {
      std::string arr_raw;
      std::vector<std::string> items;
      if (worker_json_get_raw(wdata, "networks", &arr_raw) &&
          worker_json_split_array(arr_raw, &items)) {
        int shown = 0;
        for (const auto& item : items) {
          if (shown >= 12)
            break;
          std::string ssid;
          if (!worker_json_get_string(item, "ssid", &ssid) || ssid.empty())
            continue;
          bool connected = false;
          bool secured = false;
          bool has_profile = false;
          bool wpa3 = false;
          int64_t signal = 0;
          int64_t freq_khz = 0;
          int64_t wifi_gen = 0;
          (void)worker_json_get_bool(item, "connected", &connected);
          (void)worker_json_get_bool(item, "secured", &secured);
          (void)worker_json_get_bool(item, "has_profile", &has_profile);
          (void)worker_json_get_bool(item, "wpa3", &wpa3);
          (void)worker_json_get_int64(item, "signal", &signal);
          (void)worker_json_get_int64(item, "freq_khz", &freq_khz);
          (void)worker_json_get_int64(item, "wifi_gen", &wifi_gen);

          GtkWidget* row = adw_action_row_new();
          adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
          adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), ssid.c_str());

          std::string sub;
          if (connected)
            sub = ctx->tr("Connected", "已连接");
          else if (has_profile)
            sub = ctx->tr("Saved", "已保存");
          else
            sub = secured ? ctx->tr("Secured", "已加密")
                          : ctx->tr("Open", "开放网络");
          const char* band =
              (freq_khz >= 5925000 && freq_khz <= 7125000)   ? "6 GHz"
              : (freq_khz >= 4900000 && freq_khz < 5925000)  ? "5 GHz"
              : (freq_khz >= 2400000 && freq_khz <= 2500000) ? "2.4 GHz"
                                                             : "";
          if (band != nullptr && band[0] != '\0')
            sub += std::string(" · ") + band;
          if (wifi_gen >= 4)
            sub += " · Wi-Fi " + std::to_string(wifi_gen);
          if (wpa3)
            sub += " · WPA3";
          sub += " (" + std::to_string(signal) + "%)";
          adw_action_row_set_subtitle(ADW_ACTION_ROW(row), sub.c_str());

          const char* icon =
              signal >= 75   ? "network-wireless-signal-excellent-symbolic"
              : signal >= 50 ? "network-wireless-signal-good-symbolic"
              : signal >= 25 ? "network-wireless-signal-ok-symbolic"
                             : "network-wireless-signal-weak-symbolic";
          adw_action_row_add_prefix(ADW_ACTION_ROW(row),
                                    gtk_image_new_from_icon_name(icon));

          if (connected) {
            GtkWidget* btn =
                gtk_button_new_with_label(ctx->tr("Disconnect", "断开"));
            gtk_widget_set_valign(btn, GTK_ALIGN_CENTER);
            g_signal_connect(
                btn, "clicked",
                G_CALLBACK(+[](GtkButton*, gpointer ud) {
                  auto* c = static_cast<SettingsContext*>(ud);
                  if (c != nullptr && c->system_worker_connected) {
                    c->system_worker.send_async("wifi.disconnect", "{}");
                    if (c->show_toast)
                      c->show_toast(c->tr("Disconnecting Wi-Fi…", "正在断开 Wi-Fi…"));
                  }
                }),
                ctx);
            adw_action_row_add_suffix(ADW_ACTION_ROW(row), btn);
          } else if (has_profile || !secured) {
            GtkWidget* btn =
                gtk_button_new_with_label(ctx->tr("Connect", "连接"));
            gtk_widget_set_valign(btn, GTK_ALIGN_CENTER);
            struct ConnectCtx {
              SettingsContext* ctx;
              std::string ssid;
              bool open_net;
            };
            auto* cc = new ConnectCtx{ctx, ssid, !secured};
            g_signal_connect_data(
                btn, "clicked",
                G_CALLBACK(+[](GtkButton*, gpointer ud) {
                  auto* p = static_cast<ConnectCtx*>(ud);
                  if (p == nullptr || p->ctx == nullptr ||
                      !p->ctx->system_worker_connected) {
                    return;
                  }
                  if (p->open_net) {
                    p->ctx->system_worker.send_async(
                        "wifi.connect_password",
                        "{\"ssid\":" + worker_json_escape(p->ssid) +
                            ",\"password\":\"\",\"open\":true}");
                  } else {
                    p->ctx->system_worker.send_async(
                        "wifi.connect",
                        "{\"ssid\":" + worker_json_escape(p->ssid) + "}");
                  }
                  if (p->ctx->show_toast) {
                    p->ctx->show_toast(
                        p->ctx->tr("Connecting…", "正在连接…"));
                  }
                }),
                cc,
                [](gpointer p, GClosure*) {
                  delete static_cast<ConnectCtx*>(p);
                },
                static_cast<GConnectFlags>(0));
            adw_action_row_add_suffix(ADW_ACTION_ROW(row), btn);
          }
          adw_preferences_group_add(ADW_PREFERENCES_GROUP(net_grp), row);
          ++shown;
        }
        if (shown == 0) {
          adw_preferences_group_add(
              ADW_PREFERENCES_GROUP(net_grp),
              make_info_row_hw(ctx, "No Wi-Fi networks detected",
                               "未扫描到无线网络", ""));
        }
      }
    }
  } else {
    adw_preferences_group_add(
        ADW_PREFERENCES_GROUP(net_grp),
        make_info_row_hw(ctx, "Wi-Fi is turned off or unavailable",
                         "Wi-Fi 已关闭或不可用", ""));
  }

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(net_grp),
      make_hw_uri_row(ctx, "Windows Network, VPN & Proxy",
                      "Windows 高级网络、VPN 与代理",
                      "Manage Ethernet, VPN profiles and proxy servers",
                      "管理以太网、VPN 配置与系统代理服务器",
                      "network-workgroup-symbolic", "ms-settings:network"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(net_grp));
  return page;
}

// ---------------------------------------------------------------------------
// Native Panel: Bluetooth
// ---------------------------------------------------------------------------

GtkWidget* create_bluetooth_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Bluetooth", "蓝牙"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "bluetooth-active-symbolic");

  const SystemSnapshot snap = fetch_system_snapshot(ctx);

  GtkWidget* top_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(top_grp),
                                  ctx->tr("Bluetooth Radio", "蓝牙开关"));
  if (!snap.valid && !ctx->self_test_mode)
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(top_grp),
                              make_offline_banner(ctx));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(top_grp),
      make_worker_switch_row(
          ctx, "Bluetooth", "蓝牙",
          snap.bt_name.empty()
              ? ctx->tr("Connect audio, keyboards and mice wirelessly",
                        "无线连接耳机、键盘、鼠标与外设")
              : snap.bt_name.c_str(),
          snap.bt_name.empty() ? "无线连接耳机、键盘、鼠标与外设"
                               : snap.bt_name.c_str(),
          "bt.set_enabled", "enabled", snap.bt_enabled,
          snap.valid && snap.bt_present));
  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(top_grp));

  GtkWidget* dev_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(dev_grp),
                                  ctx->tr("Paired Devices", "已配对设备"));

  int shown = 0;
  if (snap.valid && snap.bt_present) {
    std::string bdata, berr;
    if (ctx->system_worker.request_sync("bt.devices", "{\"inquiry\":false}",
                                        &bdata, &berr, 1200)) {
      std::string arr_raw;
      std::vector<std::string> items;
      if (worker_json_get_raw(bdata, "devices", &arr_raw) &&
          worker_json_split_array(arr_raw, &items)) {
        for (const auto& item : items) {
          std::string name;
          uint64_t addr = 0;
          bool connected = false;
          bool paired = false;
          (void)worker_json_get_string(item, "name", &name);
          (void)worker_json_get_uint64(item, "address", &addr);
          (void)worker_json_get_bool(item, "connected", &connected);
          (void)worker_json_get_bool(item, "paired", &paired);
          if (name.empty() || !paired)
            continue;

          GtkWidget* row = adw_action_row_new();
          adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
          adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), name.c_str());
          adw_action_row_set_subtitle(
              ADW_ACTION_ROW(row),
              connected ? ctx->tr("Connected", "已连接")
                        : ctx->tr("Paired · Disconnected", "已配对 · 未连接"));
          adw_action_row_add_prefix(
              ADW_ACTION_ROW(row),
              gtk_image_new_from_icon_name(connected
                                               ? "bluetooth-active-symbolic"
                                               : "bluetooth-disabled-symbolic"));

          GtkWidget* btn = gtk_button_new_with_label(
              connected ? ctx->tr("Disconnect", "断开")
                        : ctx->tr("Connect", "连接"));
          gtk_widget_set_valign(btn, GTK_ALIGN_CENTER);
          struct BtCtx {
            SettingsContext* ctx;
            uint64_t addr;
            bool want_connect;
          };
          auto* bc = new BtCtx{ctx, addr, !connected};
          g_signal_connect_data(
              btn, "clicked",
              G_CALLBACK(+[](GtkButton*, gpointer ud) {
                auto* p = static_cast<BtCtx*>(ud);
                if (p == nullptr || p->ctx == nullptr ||
                    !p->ctx->system_worker_connected) {
                  return;
                }
                const std::string params =
                    "{\"address\":" + std::to_string(p->addr) +
                    ",\"connect\":" + (p->want_connect ? "true}" : "false}");
                p->ctx->system_worker.send_async("bt.set_device_connected",
                                                 params);
                if (p->ctx->show_toast) {
                  p->ctx->show_toast(
                      p->want_connect
                          ? p->ctx->tr("Connecting device…", "正在连接设备…")
                          : p->ctx->tr("Disconnecting device…", "正在断开设备…"));
                }
              }),
              bc,
              [](gpointer p, GClosure*) { delete static_cast<BtCtx*>(p); },
              static_cast<GConnectFlags>(0));
          adw_action_row_add_suffix(ADW_ACTION_ROW(row), btn);
          adw_preferences_group_add(ADW_PREFERENCES_GROUP(dev_grp), row);
          ++shown;
        }
      }
    }
  }
  if (shown == 0) {
    adw_preferences_group_add(
        ADW_PREFERENCES_GROUP(dev_grp),
        make_info_row_hw(ctx, "No paired Bluetooth devices found",
                         "未发现已配对蓝牙设备", ""));
  }

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(dev_grp),
      make_hw_uri_row(ctx, "Pair New Device in Windows Settings",
                      "在 Windows 设置中配对新设备",
                      "Open Windows Bluetooth PIN/SSP pairing flow",
                      "打开 Windows 原生蓝牙配对向导（支持 PIN/SSP 验证）",
                      "list-add-symbolic", "ms-settings:bluetooth"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(dev_grp));
  return page;
}

// ---------------------------------------------------------------------------
// Native Panel: Sound
// ---------------------------------------------------------------------------

GtkWidget* create_sound_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Sound", "声音"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "audio-volume-high-symbolic");

  const SystemSnapshot snap = fetch_system_snapshot(ctx);

  GtkWidget* out_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(out_grp),
                                  ctx->tr("Output", "输出"));
  if (!snap.valid && !ctx->self_test_mode)
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(out_grp),
                              make_offline_banner(ctx));

  // Master Volume slider row
  {
    GtkWidget* vol_row = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(vol_row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(vol_row),
                                  ctx->tr("Output Volume", "主输出音量"));
    adw_action_row_add_prefix(
        ADW_ACTION_ROW(vol_row),
        gtk_image_new_from_icon_name("audio-volume-high-symbolic"));
    GtkWidget* scale =
        gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.0, 100.0, 1.0);
    winome::attach_touch_scale_compat(scale);
    gtk_widget_set_size_request(scale, 200, -1);
    gtk_widget_set_valign(scale, GTK_ALIGN_CENTER);
    gtk_scale_set_draw_value(GTK_SCALE(scale), TRUE);
    gtk_scale_set_digits(GTK_SCALE(scale), 0);
    gtk_range_set_value(GTK_RANGE(scale),
                        std::clamp(snap.vol * 100.0, 0.0, 100.0));
    gtk_widget_set_sensitive(scale, snap.valid ? TRUE : FALSE);
    g_signal_connect(
        scale, "value-changed",
        G_CALLBACK(+[](GtkRange* range, gpointer ud) {
          auto* c = static_cast<SettingsContext*>(ud);
          if (c == nullptr || !c->system_worker_connected)
            return;
          const double v = std::clamp(gtk_range_get_value(range) / 100.0, 0.0, 1.0);
          char buf[64];
          std::snprintf(buf, sizeof(buf), "{\"value\":%.4f}", v);
          c->system_worker.send_async("system.set_volume", buf);
        }),
        ctx);
    adw_action_row_add_suffix(ADW_ACTION_ROW(vol_row), scale);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(out_grp), vol_row);
  }

  // Mute toggle row
  {
    GtkWidget* mute_row = adw_switch_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(mute_row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(mute_row),
                                  ctx->tr("Mute Output", "静音"));
    g_object_set_data(G_OBJECT(mute_row), "winome-syncing", GINT_TO_POINTER(1));
    adw_switch_row_set_active(ADW_SWITCH_ROW(mute_row), snap.muted ? TRUE : FALSE);
    g_object_set_data(G_OBJECT(mute_row), "winome-syncing", nullptr);
    gtk_widget_set_sensitive(mute_row, snap.valid ? TRUE : FALSE);
    g_signal_connect(
        mute_row, "notify::active",
        G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer ud) {
          auto* c = static_cast<SettingsContext*>(ud);
          if (c == nullptr || !c->system_worker_connected ||
              g_object_get_data(obj, "winome-syncing") != nullptr) {
            return;
          }
          c->system_worker.send_async("system.toggle_mute", "{}");
        }),
        ctx);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(out_grp), mute_row);
  }

  // Output Device Selector (ComboRow)
  if (snap.valid) {
    std::string adata, aerr;
    if (ctx->system_worker.request_sync("audio.outputs", "{}", &adata, &aerr,
                                        1000)) {
      std::string arr_raw;
      std::vector<std::string> items;
      if (worker_json_get_raw(adata, "devices", &arr_raw) &&
          worker_json_split_array(arr_raw, &items) && !items.empty()) {
        struct AudioBind {
          SettingsContext* ctx;
          std::vector<std::string> ids;
        };
        auto* bind = new AudioBind{ctx, {}};
        GtkStringList* model = gtk_string_list_new(nullptr);
        guint def_idx = 0;
        for (const auto& item : items) {
          std::string id, name;
          bool is_def = false;
          (void)worker_json_get_string(item, "id", &id);
          (void)worker_json_get_string(item, "name", &name);
          (void)worker_json_get_bool(item, "is_default", &is_def);
          if (id.empty() || name.empty())
            continue;
          if (is_def)
            def_idx = static_cast<guint>(bind->ids.size());
          bind->ids.push_back(id);
          gtk_string_list_append(model, name.c_str());
        }
        GtkWidget* dev_row = adw_combo_row_new();
        adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(dev_row), FALSE);
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(dev_row),
                                      ctx->tr("Output Device", "输出设备"));
        g_object_set_data(G_OBJECT(dev_row), "winome-syncing",
                          GINT_TO_POINTER(1));
        adw_combo_row_set_model(ADW_COMBO_ROW(dev_row), G_LIST_MODEL(model));
        adw_combo_row_set_selected(ADW_COMBO_ROW(dev_row), def_idx);
        g_object_unref(model);
        g_object_set_data(G_OBJECT(dev_row), "winome-syncing", nullptr);
        g_signal_connect_data(
            dev_row, "notify::selected",
            G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer ud) {
              auto* b = static_cast<AudioBind*>(ud);
              if (b == nullptr || b->ctx == nullptr ||
                  !b->ctx->system_worker_connected ||
                  g_object_get_data(obj, "winome-syncing") != nullptr) {
                return;
              }
              const guint idx = adw_combo_row_get_selected(ADW_COMBO_ROW(obj));
              if (idx < b->ids.size()) {
                b->ctx->system_worker.send_async(
                    "audio.set_default",
                    "{\"id\":" + worker_json_escape(b->ids[idx]) + "}");
              }
            }),
            bind,
            [](gpointer p, GClosure*) { delete static_cast<AudioBind*>(p); },
            static_cast<GConnectFlags>(0));
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(out_grp), dev_row);
      }
    }
  }

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(out_grp),
      make_hw_uri_row(ctx, "Windows Volume Mixer & Input Devices",
                      "Windows 音量合成器与麦克风输入",
                      "Per-app audio levels, microphone gain and spatial audio",
                      "调整单应用音量、麦克风增益与空间音效",
                      "audio-input-microphone-symbolic", "ms-settings:sound"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(out_grp));
  return page;
}

// ---------------------------------------------------------------------------
// Native Panel: Power
// ---------------------------------------------------------------------------

GtkWidget* create_power_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Power", "电源"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "battery-good-symbolic");

  const SystemSnapshot snap = fetch_system_snapshot(ctx);

  GtkWidget* mode_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(mode_grp),
                                  ctx->tr("Power Mode & Battery", "电源模式与电池"));
  if (!snap.valid && !ctx->self_test_mode)
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(mode_grp),
                              make_offline_banner(ctx));

  if (snap.valid && snap.bat_present) {
    char bbuf[96];
    std::snprintf(bbuf, sizeof(bbuf), "%d%% (%s)", snap.bat_pct,
                  snap.bat_charging ? ctx->tr("Charging", "充电中")
                                    : ctx->tr("On Battery", "使用电池"));
    adw_preferences_group_add(
        ADW_PREFERENCES_GROUP(mode_grp),
        make_info_row_hw(ctx, "Battery Level", "当前电量", bbuf));
  }

  // Power Mode combo row
  {
    GtkWidget* pm_row = adw_combo_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(pm_row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(pm_row),
                                  ctx->tr("Power Mode", "电源性能模式"));
    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(pm_row),
        ctx->tr("Balance performance and battery usage",
                "在性能与续航之间切换 Windows 电源模式"));
    GtkStringList* model = gtk_string_list_new(nullptr);
    gtk_string_list_append(model, ctx->tr("Power Saver", "节能模式"));
    gtk_string_list_append(model, ctx->tr("Balanced", "平衡模式"));
    gtk_string_list_append(model, ctx->tr("Performance", "高性能模式"));
    g_object_set_data(G_OBJECT(pm_row), "winome-syncing", GINT_TO_POINTER(1));
    adw_combo_row_set_model(ADW_COMBO_ROW(pm_row), G_LIST_MODEL(model));
    adw_combo_row_set_selected(
        ADW_COMBO_ROW(pm_row),
        static_cast<guint>(std::clamp(snap.power_mode, 0, 2)));
    g_object_unref(model);
    g_object_set_data(G_OBJECT(pm_row), "winome-syncing", nullptr);
    gtk_widget_set_sensitive(pm_row, snap.valid ? TRUE : FALSE);
    g_signal_connect(
        pm_row, "notify::selected",
        G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer ud) {
          auto* c = static_cast<SettingsContext*>(ud);
          if (c == nullptr || !c->system_worker_connected ||
              g_object_get_data(obj, "winome-syncing") != nullptr) {
            return;
          }
          const guint idx = adw_combo_row_get_selected(ADW_COMBO_ROW(obj));
          char buf[48];
          std::snprintf(buf, sizeof(buf), "{\"mode\":%u}", idx);
          c->system_worker.send_async("power.set_mode", buf);
        }),
        ctx);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(mode_grp), pm_row);
  }

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(mode_grp),
      make_config_switch_row(
          ctx, "Show Battery Percentage", "顶栏显示电池百分比",
          "Display numeric percentage next to the top bar battery icon",
          "在顶栏电池图标旁显示数字电量",
          "show_battery_percentage", ctx->config.show_battery_percentage));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(mode_grp),
      make_config_switch_row(
          ctx, "Confirm Power Actions", "关机/重启前二次确认",
          "Show GNOME countdown dialog before shutdown, restart or sign out",
          "执行关机、重启或注销前弹出 GNOME 风格倒计时确认框",
          "end_session_confirm", ctx->config.end_session_confirm));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(mode_grp),
      make_hw_uri_row(ctx, "Windows Sleep & Screen Timeouts",
                      "Windows 屏幕与睡眠定时",
                      "Configure screen blank timeout, lid action and hibernate",
                      "调整息屏时间、合盖行为与休眠策略",
                      "preferences-system-time-symbolic",
                      "ms-settings:powersleep"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(mode_grp));
  return page;
}

// ---------------------------------------------------------------------------
// Native Panel: Notifications
// ---------------------------------------------------------------------------

GtkWidget* create_notifications_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Notifications", "通知"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "preferences-system-notifications-symbolic");

  const SystemSnapshot snap = fetch_system_snapshot(ctx);

  GtkWidget* grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(grp),
                                  ctx->tr("Notification Behavior", "通知与角标"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(grp),
      make_worker_switch_row(
          ctx, "Do Not Disturb", "免打扰模式",
          "Silence toast banners while still collecting messages in the calendar popover",
          "暂停顶部横幅弹窗，仍可在日期通知中心查看消息",
          "system.set_dnd", "enabled", snap.dnd, snap.valid));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(grp),
      make_config_switch_row(
          ctx, "Show Unread Badges on Dash & App Grid",
          "在 Dash 与应用网格显示未读角标",
          "Display unread notification counts on matching app icons (zero injection)",
          "基于通知中心计数在应用图标右上角显示未读数字角标（零注入）",
          "show_app_unread_badges", ctx->config.show_app_unread_badges));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(grp),
      make_config_switch_row(
          ctx, "Parse Window Title Unread Counts",
          "从窗口标题解析未读数（实验性）",
          "Also read leading \"(3)\" counters from chat/browser window titles",
          "额外识别聊天或浏览器窗口标题前导的 “(3)” / “[12]” 未读计数",
          "parse_title_unread_badges", ctx->config.parse_title_unread_badges));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(grp),
      make_hw_uri_row(ctx, "Windows Per-App Notification Rules",
                      "Windows 单应用通知权限",
                      "Choose which Windows apps are allowed to send banners",
                      "在 Windows 设置中管理单个应用的通知权限与提示音",
                      "preferences-system-notifications-symbolic",
                      "ms-settings:notifications"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(grp));
  return page;
}

// ---------------------------------------------------------------------------
// Native Panel: Displays (Resolution/Hz/DPI + Brightness + Night Light + Cast)
// ---------------------------------------------------------------------------

struct DisplayInfoItem {
  std::string name;
  int width = 0;
  int height = 0;
  int hz = 0;
  bool primary = false;
};

BOOL CALLBACK enum_display_cb(HMONITOR hmon,
                              HDC /*hdc*/,
                              LPRECT /*rc*/,
                              LPARAM lp) {
  auto* list = reinterpret_cast<std::vector<DisplayInfoItem>*>(lp);
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(hmon, &mi))
    return TRUE;
  DEVMODEW dm{};
  dm.dmSize = sizeof(dm);
  DisplayInfoItem item;
  item.name = wide_to_utf8_hw(mi.szDevice);
  item.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
  if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) {
    item.width = static_cast<int>(dm.dmPelsWidth);
    item.height = static_cast<int>(dm.dmPelsHeight);
    item.hz = static_cast<int>(dm.dmDisplayFrequency);
  } else {
    item.width = mi.rcMonitor.right - mi.rcMonitor.left;
    item.height = mi.rcMonitor.bottom - mi.rcMonitor.top;
  }
  list->push_back(std::move(item));
  return TRUE;
}

GtkWidget* create_display_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Displays", "显示器"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "preferences-desktop-display-symbolic");

  const SystemSnapshot snap = fetch_system_snapshot(ctx);

  // Connected Displays Group
  GtkWidget* mon_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(mon_grp),
                                  ctx->tr("Connected Displays", "已连接显示器"));

  std::vector<DisplayInfoItem> displays;
  EnumDisplayMonitors(nullptr, nullptr, enum_display_cb,
                      reinterpret_cast<LPARAM>(&displays));
  for (size_t i = 0; i < displays.size(); ++i) {
    const auto& d = displays[i];
    char title_buf[64];
    std::snprintf(title_buf, sizeof(title_buf), "%s %zu%s",
                  ctx->tr("Display", "显示器"), i + 1,
                  d.primary ? ctx->tr(" (Primary)", "（主显示器）") : "");
    char sub_buf[128];
    if (d.hz > 0) {
      std::snprintf(sub_buf, sizeof(sub_buf), "%dx%d @ %d Hz · %s",
                    d.width, d.height, d.hz, d.name.c_str());
    } else {
      std::snprintf(sub_buf, sizeof(sub_buf), "%dx%d · %s",
                    d.width, d.height, d.name.c_str());
    }
    GtkWidget* row = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title_buf);
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), sub_buf);
    adw_action_row_add_prefix(
        ADW_ACTION_ROW(row),
        gtk_image_new_from_icon_name("video-display-symbolic"));
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(mon_grp), row);
  }
  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(mon_grp));

  // Brightness, Night Light & Cast Group
  GtkWidget* ctrl_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(ctrl_grp),
                                  ctx->tr("Brightness, Night Light & Cast",
                                          "亮度、夜灯与无线投放"));

  if (snap.valid && snap.bright_ok) {
    GtkWidget* br_row = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(br_row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(br_row),
                                  ctx->tr("Brightness", "屏幕亮度"));
    adw_action_row_add_prefix(
        ADW_ACTION_ROW(br_row),
        gtk_image_new_from_icon_name("display-brightness-symbolic"));
    GtkWidget* scale =
        gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.0, 100.0, 1.0);
    winome::attach_touch_scale_compat(scale);
    gtk_widget_set_size_request(scale, 200, -1);
    gtk_widget_set_valign(scale, GTK_ALIGN_CENTER);
    gtk_scale_set_draw_value(GTK_SCALE(scale), TRUE);
    gtk_scale_set_digits(GTK_SCALE(scale), 0);
    gtk_range_set_value(GTK_RANGE(scale),
                        std::clamp(snap.bright * 100.0, 0.0, 100.0));
    g_signal_connect(
        scale, "value-changed",
        G_CALLBACK(+[](GtkRange* range, gpointer ud) {
          auto* c = static_cast<SettingsContext*>(ud);
          if (c == nullptr || !c->system_worker_connected)
            return;
          const double v = std::clamp(gtk_range_get_value(range) / 100.0, 0.0, 1.0);
          char buf[64];
          std::snprintf(buf, sizeof(buf), "{\"value\":%.4f}", v);
          c->system_worker.send_async("system.set_brightness", buf);
        }),
        ctx);
    adw_action_row_add_suffix(ADW_ACTION_ROW(br_row), scale);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(ctrl_grp), br_row);
  }

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(ctrl_grp),
      make_worker_switch_row(
          ctx, "Night Light", "夜间模式（护眼色温）",
          "Shift display color temperature warmer in the evening",
          "在夜间自动降低蓝光色温保护视力",
          "system.set_night_light", "enabled", snap.night, snap.valid));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(ctrl_grp),
      make_hw_uri_row(ctx, "Cast / Wireless Display (Win+K)",
                      "投屏 / 连接无线显示器 (Win+K)",
                      "Connect to Miracast displays and wireless projectors",
                      "连接 Miracast 无线显示器或扩展投影设备",
                      "network-wireless-symbolic",
                      "ms-settings:connecteddevices"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(ctrl_grp),
      make_hw_uri_row(ctx, "Windows Display Layout, Scale & HDR",
                      "Windows 分辨率、缩放与 HDR 设置",
                      "Arrange monitor positions, DPI scaling and HDR output",
                      "调整多屏排列位置、DPI 缩放与 HDR 输出",
                      "preferences-desktop-display-symbolic",
                      "ms-settings:display"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(ctrl_grp));

  // Graphics Compatibility Group (Windows DWM Hardware Overlay / MPO)
  GtkWidget* compat_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(
      ADW_PREFERENCES_GROUP(compat_grp),
      ctx->tr("Graphics Compatibility", "显卡与合成兼容性"));

  GtkWidget* mpo_row = adw_switch_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(mpo_row), FALSE);
  adw_preferences_row_set_title(
      ADW_PREFERENCES_ROW(mpo_row),
      ctx->tr("Disable Windows Hardware Overlay (MPO)",
              "禁用 Windows 硬件叠加平面 (MPO)"));
  adw_action_row_set_subtitle(
      ADW_ACTION_ROW(mpo_row),
      ctx->tr("Fixes dual-monitor flicker and stuck cursor with live "
              "wallpapers or Chromium windows (requires admin & reboot)",
              "修复双屏、动态壁纸或未聚焦窗口导致的闪烁与残影鼠标（需管理员权限，重启电脑后生效）"));
  const bool init_mpo_disabled =
      ctx->self_test_mode ? false : winome::query_dwm_mpo_disabled();
  g_object_set_data(G_OBJECT(mpo_row), "winome-syncing",
                    GINT_TO_POINTER(1));
  adw_switch_row_set_active(ADW_SWITCH_ROW(mpo_row),
                            init_mpo_disabled ? TRUE : FALSE);
  g_object_set_data(G_OBJECT(mpo_row), "winome-syncing", nullptr);

  struct MpoToggleJob {
    GWeakRef row_ref;
    SettingsContext* ctx = nullptr;
    bool ok = false;
    bool actual_disabled = false;
  };

  g_signal_connect(
      mpo_row, "notify::active",
      G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer ud) {
        auto* c = static_cast<SettingsContext*>(ud);
        if (c == nullptr || c->self_test_mode ||
            g_object_get_data(obj, "winome-syncing") != nullptr) {
          return;
        }
        GtkWidget* row_w = GTK_WIDGET(obj);
        const bool want_disable =
            adw_switch_row_get_active(ADW_SWITCH_ROW(row_w)) != FALSE;
        gtk_widget_set_sensitive(row_w, FALSE);

        HWND parent_hwnd = nullptr;
        if (GtkRoot* root = gtk_widget_get_root(row_w)) {
          if (GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(root))) {
            parent_hwnd =
                static_cast<HWND>(gdk_win32_surface_get_handle(surf));
          }
        }

        auto* job = new MpoToggleJob();
        g_weak_ref_init(&job->row_ref, obj);
        job->ctx = c;

        std::thread([job, want_disable, parent_hwnd]() {
          job->ok = winome::apply_dwm_mpo_disabled(want_disable, parent_hwnd);
          job->actual_disabled = winome::query_dwm_mpo_disabled();
          g_idle_add(
              +[](gpointer p) -> gboolean {
                auto* j = static_cast<MpoToggleJob*>(p);
                GtkWidget* rw = static_cast<GtkWidget*>(
                    g_weak_ref_get(&j->row_ref));
                if (rw != nullptr) {
                  g_object_set_data(G_OBJECT(rw), "winome-syncing",
                                    GINT_TO_POINTER(1));
                  adw_switch_row_set_active(
                      ADW_SWITCH_ROW(rw),
                      j->actual_disabled ? TRUE : FALSE);
                  g_object_set_data(G_OBJECT(rw), "winome-syncing", nullptr);
                  gtk_widget_set_sensitive(rw, TRUE);
                  if (j->ctx != nullptr && j->ctx->show_toast) {
                    if (j->ok && j->actual_disabled) {
                      j->ctx->show_toast(j->ctx->tr(
                          "Hardware Overlay (MPO) disabled — restart Windows to apply",
                          "已禁用硬件叠加平面 (MPO)，重启电脑后生效"));
                    } else if (j->ok && !j->actual_disabled) {
                      j->ctx->show_toast(j->ctx->tr(
                          "Hardware Overlay (MPO) restored to default — restart Windows to apply",
                          "已恢复 Windows 默认 MPO 设置，重启电脑后生效"));
                    } else {
                      j->ctx->show_toast(j->ctx->tr(
                          "Administrator permission required to change DWM MPO setting",
                          "已取消或未获得管理员权限，未更改 MPO 设置"));
                    }
                  }
                  g_object_unref(rw);
                }
                g_weak_ref_clear(&j->row_ref);
                delete j;
                return G_SOURCE_REMOVE;
              },
              job);
        }).detach();
      }),
      ctx);

  adw_preferences_group_add(ADW_PREFERENCES_GROUP(compat_grp), mpo_row);
  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(compat_grp));
  return page;
}

// ---------------------------------------------------------------------------
// Native Panel: Keyboard & Input Methods
// ---------------------------------------------------------------------------

GtkWidget* create_keyboard_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Keyboard", "键盘与输入法"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "input-keyboard-symbolic");

  // Group 1: Input Sources & Top-Bar IME Indicator (#10)
  GtkWidget* ime_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(ime_grp),
                                  ctx->tr("Input Sources", "输入源与输入法"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(ime_grp),
      make_config_switch_row(
          ctx, "Show Input Method Indicator in Top Bar",
          "在顶栏显示输入法指示器",
          "Display active keyboard layout / IME state (EN / 中) with quick switcher",
          "在顶栏右侧显示当前输入法状态（EN / 中）并支持点击切换",
          "show_ime_indicator", ctx->config.show_ime_indicator));

  HKL layouts[16] = {};
  const int count = GetKeyboardLayoutList(16, layouts);
  for (int i = 0; i < count; ++i) {
    const LANGID lid = LOWORD(reinterpret_cast<uintptr_t>(layouts[i]));
    wchar_t lname[128] = {};
    LCID lcid = MAKELCID(lid, SORT_DEFAULT);
    std::string label;
    if (GetLocaleInfoW(lcid, LOCALE_SLOCALIZEDDISPLAYNAME, lname, 128) > 0)
      label = wide_to_utf8_hw(lname);
    if (label.empty()) {
      char hex[32];
      std::snprintf(hex, sizeof(hex), "Layout 0x%04X", static_cast<unsigned>(lid));
      label = hex;
    }
    char code[32];
    std::snprintf(code, sizeof(code), "LANGID 0x%04X", static_cast<unsigned>(lid));
    adw_preferences_group_add(
        ADW_PREFERENCES_GROUP(ime_grp),
        make_info_row_hw(ctx, label.c_str(), label.c_str(), code));
  }

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(ime_grp),
      make_hw_uri_row(ctx, "Windows Typing & Language Options",
                      "Windows 键入与输入法设置",
                      "Add keyboard layouts and configure Microsoft Pinyin / IME",
                      "添加或移除输入法并配置微软拼音等高级选项",
                      "input-keyboard-symbolic", "ms-settings:typing"));
  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(ime_grp));

  // Group 2: WINOME Keyboard Shortcuts Reference
  GtkWidget* sc_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(sc_grp),
                                  ctx->tr("WINOME Keyboard Shortcuts",
                                          "WINOME 桌面快捷键"));
  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(sc_grp),
      make_info_row_hw(ctx, "Toggle Activities Overview", "切换活动概览",
                       "Super (Win)"));
  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(sc_grp),
      make_info_row_hw(ctx, "Run Command / Quick Calculator",
                       "运行命令 / 快速计算（Ctrl+Shift+Enter 管理员运行）",
                       "Alt + F2"));
  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(sc_grp),
      make_info_row_hw(ctx, "Switch Workspaces", "切换虚拟工作区",
                       "Super + PageUp / PageDown"));
  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(sc_grp),
      make_info_row_hw(ctx, "Emergency Panic Exit (Restore Taskbar)",
                       "紧急恢复退出（立即恢复系统任务栏与工作区）",
                       "Ctrl + Win + Alt + K"));
  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(sc_grp));
  return page;
}

}  // namespace winome::settings
