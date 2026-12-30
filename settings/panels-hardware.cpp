// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Clean-room GPL-2.0-only native GNOME Settings panels (Wi-Fi, Bluetooth,
// Sound, Power, Notifications, Displays, Keyboard) powered by libadwaita
// (LGPL-2.1-or-later) and WINOME's System Domain Worker RPC service.

#include "panels-hardware.h"

#include "host-utils.h"
#include "hotkeys.h"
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

// ---------------------------------------------------------------------------
// GNOME 46/47-aligned Keyboard Shortcuts Management Dialog
// ---------------------------------------------------------------------------

namespace {

void ensure_shortcut_keycap_css() {
  static bool s_loaded = false;
  if (s_loaded)
    return;
  s_loaded = true;
  if (GdkDisplay* dpy = gdk_display_get_default()) {
    GtkCssProvider* prov = gtk_css_provider_new();
    gtk_css_provider_load_from_string(
        prov,
        ".winome-keycap {\n"
        "  padding: 2px 7px;\n"
        "  border-radius: 6px;\n"
        "  font-size: 0.85em;\n"
        "  font-weight: 600;\n"
        "  background-color: alpha(currentColor, 0.10);\n"
        "  border: 1px solid alpha(currentColor, 0.18);\n"
        "  box-shadow: inset 0 -1px 0 alpha(currentColor, 0.14);\n"
        "}\n"
        ".winome-keycap-lg {\n"
        "  padding: 5px 12px;\n"
        "  border-radius: 8px;\n"
        "  font-size: 1.05em;\n"
        "  font-weight: 700;\n"
        "  background-color: alpha(currentColor, 0.11);\n"
        "  border: 1px solid alpha(currentColor, 0.22);\n"
        "  box-shadow: inset 0 -2px 0 alpha(currentColor, 0.16);\n"
        "}\n"
        ".winome-shortcut-conflict-banner {\n"
        "  padding: 10px 14px;\n"
        "  border-radius: 10px;\n"
        "  background-color: alpha(@warning_color, 0.16);\n"
        "  border: 1px solid alpha(@warning_color, 0.45);\n"
        "}\n");
    gtk_style_context_add_provider_for_display(
        dpy, GTK_STYLE_PROVIDER(prov),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    g_object_unref(prov);
  }
}

void populate_keycap_box(GtkWidget* box,
                         const ShortcutBinding& binding,
                         SettingsContext* ctx,
                         bool large) {
  while (GtkWidget* ch = gtk_widget_get_first_child(box))
    gtk_box_remove(GTK_BOX(box), ch);

  if (binding.disabled || !binding.is_active()) {
    GtkWidget* lbl = gtk_label_new(ctx->tr("Disabled", "已禁用"));
    gtk_widget_add_css_class(lbl, "dim-label");
    gtk_widget_set_valign(lbl, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(box), lbl);
    return;
  }

  const auto caps = shortcut_keycap_tokens(binding);
  for (size_t i = 0; i < caps.size(); ++i) {
    if (i > 0) {
      GtkWidget* plus = gtk_label_new("+");
      gtk_widget_add_css_class(plus, "dim-label");
      gtk_widget_set_valign(plus, GTK_ALIGN_CENTER);
      gtk_box_append(GTK_BOX(box), plus);
    }
    GtkWidget* cap = gtk_label_new(caps[i].c_str());
    gtk_widget_add_css_class(cap, large ? "winome-keycap-lg" : "winome-keycap");
    gtk_widget_set_valign(cap, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(box), cap);
  }
}

struct ShortcutsDialogState {
  SettingsContext* ctx = nullptr;
  GtkWidget* dialog = nullptr;
  GtkWidget* parent_modified_lbl = nullptr;
  GtkWidget* reset_all_btn = nullptr;
  GtkWidget* search_entry = nullptr;
  GtkWidget* sys_group = nullptr;
  GtkWidget* nav_group = nullptr;
  struct RowEntry {
    ShortcutAction action = ShortcutAction::OverviewToggle;
    GtkWidget* row = nullptr;
    GtkWidget* keycap_box = nullptr;
    GtkWidget* reset_btn = nullptr;
  };
  std::vector<RowEntry> rows;
};

void update_shortcuts_modified_summary(SettingsContext* ctx,
                                       GtkWidget* modified_lbl) {
  if (ctx == nullptr || modified_lbl == nullptr)
    return;
  const size_t n = ctx->config.custom_shortcuts.size();
  if (n == 0) {
    gtk_label_set_text(GTK_LABEL(modified_lbl), "");
    gtk_widget_set_visible(modified_lbl, FALSE);
  } else {
    char buf[64];
    if (ctx->is_zh())
      std::snprintf(buf, sizeof(buf), "已修改 %zu 项", n);
    else
      std::snprintf(buf, sizeof(buf), "%zu modified", n);
    gtk_label_set_text(GTK_LABEL(modified_lbl), buf);
    gtk_widget_set_visible(modified_lbl, TRUE);
  }
}

void refresh_shortcuts_dialog_rows(ShortcutsDialogState* st) {
  if (st == nullptr || st->ctx == nullptr)
    return;
  const std::string query =
      (st->search_entry != nullptr &&
       gtk_editable_get_text(GTK_EDITABLE(st->search_entry)) != nullptr)
          ? shortcut_to_lower(
                gtk_editable_get_text(GTK_EDITABLE(st->search_entry)))
          : std::string();

  size_t sys_vis = 0;
  size_t nav_vis = 0;
  for (const auto& re : st->rows) {
    const auto& def = shortcut_def(re.action);
    const ShortcutBinding b =
        resolve_effective_shortcut(re.action, st->ctx->config.custom_shortcuts);
    const bool modified =
        is_shortcut_modified(re.action, st->ctx->config.custom_shortcuts);

    populate_keycap_box(re.keycap_box, b, st->ctx, /*large=*/false);
    if (re.reset_btn != nullptr)
      gtk_widget_set_visible(re.reset_btn, modified ? TRUE : FALSE);

    if (def.protected_builtin) {
      adw_action_row_set_subtitle(
          ADW_ACTION_ROW(re.row),
          st->ctx->tr("Built-in safety shortcut", "内置安全恢复快捷键"));
    } else if (modified) {
      adw_action_row_set_subtitle(
          ADW_ACTION_ROW(re.row),
          st->ctx->tr("Modified", "已自定义"));
    } else {
      adw_action_row_set_subtitle(ADW_ACTION_ROW(re.row), "");
    }

    bool match = query.empty();
    if (!match) {
      std::string hay = shortcut_to_lower(def.title_en);
      hay += " ";
      hay += shortcut_to_lower(def.title_zh);
      hay += " ";
      hay += shortcut_to_lower(format_shortcut_accel(b));
      for (const auto& tok : shortcut_keycap_tokens(b)) {
        hay += " ";
        hay += shortcut_to_lower(tok);
      }
      match = (hay.find(query) != std::string::npos);
    }
    gtk_widget_set_visible(re.row, match ? TRUE : FALSE);
    if (match) {
      if (std::strcmp(def.category, "system") == 0)
        ++sys_vis;
      else
        ++nav_vis;
    }
  }
  if (st->sys_group != nullptr)
    gtk_widget_set_visible(st->sys_group, sys_vis > 0 ? TRUE : FALSE);
  if (st->nav_group != nullptr)
    gtk_widget_set_visible(st->nav_group, nav_vis > 0 ? TRUE : FALSE);

  const bool any_mod = !st->ctx->config.custom_shortcuts.empty();
  if (st->reset_all_btn != nullptr)
    gtk_widget_set_sensitive(st->reset_all_btn, any_mod ? TRUE : FALSE);
  update_shortcuts_modified_summary(st->ctx, st->parent_modified_lbl);
}

void save_custom_shortcuts_now(ShortcutsDialogState* st,
                               const char* toast_en,
                               const char* toast_zh) {
  if (st == nullptr || st->ctx == nullptr)
    return;
  const std::string encoded =
      encode_custom_shortcuts_kv(st->ctx->config.custom_shortcuts);
  bool via_ipc = false;
  std::string err;
  const bool ok = apply_config_key(&st->ctx->config, "custom_shortcuts",
                                   encoded, &via_ipc, &err);
  refresh_shortcuts_dialog_rows(st);
  if (st->ctx->show_toast) {
    st->ctx->show_toast(
        ok ? st->ctx->tr(toast_en, toast_zh)
           : st->ctx->tr("Failed to save shortcuts", "保存快捷键失败"));
  }
}

void open_set_shortcut_dialog(ShortcutsDialogState* parent_st,
                              ShortcutAction action) {
  if (parent_st == nullptr || parent_st->ctx == nullptr)
    return;
  SettingsContext* ctx = parent_st->ctx;
  const auto& def = shortcut_def(action);
  if (def.protected_builtin)
    return;

  AdwDialog* dlg = adw_dialog_new();
  adw_dialog_set_title(dlg, ctx->tr("Set Shortcut", "设置快捷键"));
  adw_dialog_set_content_width(dlg, 440);
  adw_dialog_set_content_height(dlg, 350);

  GtkWidget* tv = adw_toolbar_view_new();
  GtkWidget* hb = adw_header_bar_new();
  adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(hb), FALSE);
  adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(hb), FALSE);

  GtkWidget* cancel_btn = gtk_button_new_with_label(ctx->tr("Cancel", "取消"));
  adw_header_bar_pack_start(ADW_HEADER_BAR(hb), cancel_btn);

  GtkWidget* set_btn = gtk_button_new_with_label(ctx->tr("Set", "设置"));
  gtk_widget_add_css_class(set_btn, "suggested-action");
  gtk_widget_set_sensitive(set_btn, FALSE);
  adw_header_bar_pack_end(ADW_HEADER_BAR(hb), set_btn);

  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(tv), hb);

  GtkWidget* body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
  gtk_widget_set_margin_top(body, 22);
  gtk_widget_set_margin_bottom(body, 20);
  gtk_widget_set_margin_start(body, 24);
  gtk_widget_set_margin_end(body, 24);
  gtk_widget_set_valign(body, GTK_ALIGN_CENTER);

  GtkWidget* kbd_icon = gtk_image_new_from_icon_name("input-keyboard-symbolic");
  gtk_image_set_pixel_size(GTK_IMAGE(kbd_icon), 56);
  gtk_widget_add_css_class(kbd_icon, "dim-label");
  gtk_box_append(GTK_BOX(body), kbd_icon);

  GtkWidget* title_lbl = gtk_label_new(ctx->tr(def.title_en, def.title_zh));
  gtk_widget_add_css_class(title_lbl, "title-3");
  gtk_label_set_wrap(GTK_LABEL(title_lbl), TRUE);
  gtk_label_set_justify(GTK_LABEL(title_lbl), GTK_JUSTIFY_CENTER);
  gtk_box_append(GTK_BOX(body), title_lbl);

  GtkWidget* hint_lbl = gtk_label_new(
      ctx->tr("Enter the new shortcut (Backspace to disable, Esc to cancel)",
              "请按下新的快捷键组合（按 Backspace 禁用，按 Esc 取消）"));
  gtk_widget_add_css_class(hint_lbl, "dim-label");
  gtk_label_set_wrap(GTK_LABEL(hint_lbl), TRUE);
  gtk_label_set_justify(GTK_LABEL(hint_lbl), GTK_JUSTIFY_CENTER);
  gtk_box_append(GTK_BOX(body), hint_lbl);

  GtkWidget* preview_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_halign(preview_box, GTK_ALIGN_CENTER);
  gtk_widget_set_margin_top(preview_box, 4);
  gtk_widget_set_margin_bottom(preview_box, 4);
  gtk_box_append(GTK_BOX(body), preview_box);

  GtkWidget* conflict_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_add_css_class(conflict_box, "winome-shortcut-conflict-banner");
  gtk_widget_set_halign(conflict_box, GTK_ALIGN_CENTER);
  GtkWidget* conflict_icon =
      gtk_image_new_from_icon_name("dialog-warning-symbolic");
  GtkWidget* conflict_lbl = gtk_label_new("");
  gtk_label_set_wrap(GTK_LABEL(conflict_lbl), TRUE);
  gtk_box_append(GTK_BOX(conflict_box), conflict_icon);
  gtk_box_append(GTK_BOX(conflict_box), conflict_lbl);
  gtk_widget_set_visible(conflict_box, FALSE);
  gtk_box_append(GTK_BOX(body), conflict_box);

  // Quick bottom action buttons (mouse / touch friendly + bare Super helper)
  GtkWidget* quick_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(quick_row, GTK_ALIGN_CENTER);
  gtk_widget_set_margin_top(quick_row, 8);

  GtkWidget* disable_btn = gtk_button_new_with_label(ctx->tr("Disable", "禁用"));
  gtk_widget_add_css_class(disable_btn, "pill");
  gtk_box_append(GTK_BOX(quick_row), disable_btn);

  GtkWidget* reset_btn =
      gtk_button_new_with_label(ctx->tr("Reset Default", "恢复默认"));
  gtk_widget_add_css_class(reset_btn, "pill");
  gtk_box_append(GTK_BOX(quick_row), reset_btn);

  GtkWidget* bare_super_btn = nullptr;
  if (action == ShortcutAction::OverviewToggle) {
    bare_super_btn =
        gtk_button_new_with_label(ctx->tr("Single Super", "单按 Super 键"));
    gtk_widget_add_css_class(bare_super_btn, "pill");
    gtk_box_append(GTK_BOX(quick_row), bare_super_btn);
  }
  gtk_box_append(GTK_BOX(body), quick_row);

  adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(tv), body);
  adw_dialog_set_child(dlg, tv);

  struct CaptureState {
    ShortcutsDialogState* parent = nullptr;
    AdwDialog* dlg = nullptr;
    ShortcutAction action = ShortcutAction::OverviewToggle;
    ShortcutBinding current{};
    ShortcutBinding candidate{};
    bool has_candidate = false;
    const ShortcutActionDef* conflict = nullptr;
    GtkWidget* preview_box = nullptr;
    GtkWidget* conflict_box = nullptr;
    GtkWidget* conflict_lbl = nullptr;
    GtkWidget* set_btn = nullptr;
  };
  auto* cs = new CaptureState{};
  cs->parent = parent_st;
  cs->dlg = dlg;
  cs->action = action;
  cs->current = resolve_effective_shortcut(action, ctx->config.custom_shortcuts);
  cs->candidate = cs->current;
  cs->preview_box = preview_box;
  cs->conflict_box = conflict_box;
  cs->conflict_lbl = conflict_lbl;
  cs->set_btn = set_btn;

  populate_keycap_box(preview_box, cs->current, ctx, /*large=*/true);

  auto apply_candidate_preview = [](CaptureState* s, const ShortcutBinding& b) {
    s->candidate = b;
    s->has_candidate = true;
    populate_keycap_box(s->preview_box, b, s->parent->ctx, /*large=*/true);
    s->conflict = find_shortcut_conflict(
        s->parent->ctx->config.custom_shortcuts, b, s->action);
    if (s->conflict != nullptr) {
      const bool protected_conflict = s->conflict->protected_builtin;
      std::string msg;
      if (protected_conflict) {
        msg = s->parent->ctx->is_zh()
                  ? std::string("与内置安全快捷键「") + s->conflict->title_zh + "」冲突，无法覆盖"
                  : std::string("Conflicts with built-in shortcut “") + s->conflict->title_en + "”";
      } else {
        msg = s->parent->ctx->is_zh()
                  ? std::string("已被「") + s->conflict->title_zh + "」使用，点击「替换」将解除原绑定"
                  : std::string("Already used by “") + s->conflict->title_en + "” — click Replace to reassign";
      }
      gtk_label_set_text(GTK_LABEL(s->conflict_lbl), msg.c_str());
      gtk_widget_set_visible(s->conflict_box, TRUE);
      gtk_button_set_label(
          GTK_BUTTON(s->set_btn),
          s->parent->ctx->tr("Replace", "替换"));
      gtk_widget_set_sensitive(s->set_btn, protected_conflict ? FALSE : TRUE);
    } else {
      gtk_widget_set_visible(s->conflict_box, FALSE);
      gtk_button_set_label(GTK_BUTTON(s->set_btn),
                           s->parent->ctx->tr("Set", "设置"));
      gtk_widget_set_sensitive(s->set_btn, (b != s->current) ? TRUE : FALSE);
    }
  };

  g_object_set_data_full(
      G_OBJECT(dlg), "winome-capture-state", cs,
      [](gpointer p) { delete static_cast<CaptureState*>(p); });

  g_signal_connect(
      cancel_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        adw_dialog_close(static_cast<CaptureState*>(ud)->dlg);
      }),
      cs);

  g_signal_connect(
      set_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* s = static_cast<CaptureState*>(ud);
        if (!s->has_candidate)
          return;
        if (s->conflict != nullptr) {
          if (s->conflict->protected_builtin)
            return;
          ShortcutBinding dis{};
          dis.disabled = true;
          set_custom_shortcut_override(&s->parent->ctx->config.custom_shortcuts,
                                       s->conflict->action, dis);
        }
        set_custom_shortcut_override(&s->parent->ctx->config.custom_shortcuts,
                                     s->action, s->candidate);
        save_custom_shortcuts_now(s->parent,
                                  "Shortcut updated", "快捷键已更新");
        adw_dialog_close(s->dlg);
      }),
      cs);

  g_signal_connect(
      disable_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* s = static_cast<CaptureState*>(ud);
        ShortcutBinding dis{};
        dis.disabled = true;
        s->candidate = dis;
        s->has_candidate = true;
        s->conflict = nullptr;
        populate_keycap_box(s->preview_box, dis, s->parent->ctx, /*large=*/true);
        gtk_widget_set_visible(s->conflict_box, FALSE);
        gtk_button_set_label(GTK_BUTTON(s->set_btn),
                             s->parent->ctx->tr("Set", "设置"));
        gtk_widget_set_sensitive(s->set_btn, (dis != s->current) ? TRUE : FALSE);
      }),
      cs);

  g_signal_connect(
      reset_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* s = static_cast<CaptureState*>(ud);
        ShortcutBinding def_b{};
        (void)parse_shortcut_accel(shortcut_def(s->action).default_accel, &def_b);
        set_custom_shortcut_override(&s->parent->ctx->config.custom_shortcuts,
                                     s->action, def_b);
        save_custom_shortcuts_now(s->parent,
                                  "Shortcut reset to default",
                                  "快捷键已恢复默认");
        adw_dialog_close(s->dlg);
      }),
      cs);

  if (bare_super_btn != nullptr) {
    g_signal_connect(
        bare_super_btn, "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer ud) {
          auto* s = static_cast<CaptureState*>(ud);
          ShortcutBinding sup{};
          sup.mods = kShortcutModSuper;
          sup.vk = 0;
          s->candidate = sup;
          s->has_candidate = true;
          s->conflict = find_shortcut_conflict(
              s->parent->ctx->config.custom_shortcuts, sup, s->action);
          populate_keycap_box(s->preview_box, sup, s->parent->ctx, /*large=*/true);
          gtk_widget_set_visible(s->conflict_box, FALSE);
          gtk_button_set_label(GTK_BUTTON(s->set_btn),
                               s->parent->ctx->tr("Set", "设置"));
          gtk_widget_set_sensitive(s->set_btn, (sup != s->current) ? TRUE : FALSE);
        }),
        cs);
  }

  // Live keyboard capture controller (GTK4 capture phase + Win32 Super probe)
  GtkEventController* kc = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(kc, GTK_PHASE_CAPTURE);
  g_signal_connect(
      kc, "key-pressed",
      G_CALLBACK(+[](GtkEventControllerKey*, guint keyval, guint /*keycode*/,
                     GdkModifierType state, gpointer ud) -> gboolean {
        auto* s = static_cast<CaptureState*>(ud);
        if (s == nullptr)
          return FALSE;
        const bool ctrl = (state & GDK_CONTROL_MASK) != 0 ||
                          (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool alt = (state & GDK_ALT_MASK) != 0 ||
                         (GetKeyState(VK_MENU) & 0x8000) != 0;
        const bool shift = (state & GDK_SHIFT_MASK) != 0 ||
                           (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool super = (state & (GDK_SUPER_MASK | GDK_META_MASK)) != 0 ||
                           ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) &
                            0x8000) != 0;
        uint8_t mods = (ctrl ? kShortcutModCtrl : 0) |
                       (alt ? kShortcutModAlt : 0) |
                       (shift ? kShortcutModShift : 0) |
                       (super ? kShortcutModSuper : 0);

        // Esc without modifiers cancels dialog (GNOME convention).
        if (keyval == GDK_KEY_Escape && mods == 0) {
          adw_dialog_close(s->dlg);
          return TRUE;
        }
        // Backspace without modifiers disables shortcut (GNOME convention).
        if (keyval == GDK_KEY_BackSpace && mods == 0) {
          ShortcutBinding dis{};
          dis.disabled = true;
          s->candidate = dis;
          s->has_candidate = true;
          s->conflict = nullptr;
          populate_keycap_box(s->preview_box, dis, s->parent->ctx, /*large=*/true);
          gtk_widget_set_visible(s->conflict_box, FALSE);
          gtk_button_set_label(GTK_BUTTON(s->set_btn),
                               s->parent->ctx->tr("Set", "设置"));
          gtk_widget_set_sensitive(s->set_btn, (dis != s->current) ? TRUE : FALSE);
          return TRUE;
        }
        // Ignore pure modifier presses until a trigger key arrives.
        if (keyval == GDK_KEY_Control_L || keyval == GDK_KEY_Control_R ||
            keyval == GDK_KEY_Alt_L || keyval == GDK_KEY_Alt_R ||
            keyval == GDK_KEY_Shift_L || keyval == GDK_KEY_Shift_R ||
            keyval == GDK_KEY_Super_L || keyval == GDK_KEY_Super_R ||
            keyval == GDK_KEY_Meta_L || keyval == GDK_KEY_Meta_R) {
          return TRUE;
        }
        const uint16_t vk = gdk_keyval_to_win32_vk(keyval);
        if (vk == 0 || mods == 0)
          return TRUE;
        ShortcutBinding b{};
        b.mods = mods;
        b.vk = vk;
        b.disabled = false;
        s->candidate = b;
        s->has_candidate = true;
        populate_keycap_box(s->preview_box, b, s->parent->ctx, /*large=*/true);
        s->conflict = find_shortcut_conflict(
            s->parent->ctx->config.custom_shortcuts, b, s->action);
        if (s->conflict != nullptr) {
          const bool prot = s->conflict->protected_builtin;
          std::string msg =
              prot
                  ? (s->parent->ctx->is_zh()
                         ? std::string("与内置安全快捷键「") + s->conflict->title_zh + "」冲突，无法覆盖"
                         : std::string("Conflicts with built-in shortcut “") + s->conflict->title_en + "”")
                  : (s->parent->ctx->is_zh()
                         ? std::string("已被「") + s->conflict->title_zh + "」使用，点击「替换」将解除原绑定"
                         : std::string("Already used by “") + s->conflict->title_en + "” — click Replace to reassign");
          gtk_label_set_text(GTK_LABEL(s->conflict_lbl), msg.c_str());
          gtk_widget_set_visible(s->conflict_box, TRUE);
          gtk_button_set_label(GTK_BUTTON(s->set_btn),
                               s->parent->ctx->tr("Replace", "替换"));
          gtk_widget_set_sensitive(s->set_btn, prot ? FALSE : TRUE);
        } else {
          gtk_widget_set_visible(s->conflict_box, FALSE);
          gtk_button_set_label(GTK_BUTTON(s->set_btn),
                               s->parent->ctx->tr("Set", "设置"));
          gtk_widget_set_sensitive(s->set_btn, (b != s->current) ? TRUE : FALSE);
        }
        return TRUE;
      }),
      cs);
  gtk_widget_add_controller(GTK_WIDGET(dlg), kc);
  (void)apply_candidate_preview;

  adw_dialog_present(dlg, parent_st->dialog);
}

void open_keyboard_shortcuts_dialog(SettingsContext* ctx,
                                    GtkWidget* parent_widget,
                                    GtkWidget* parent_modified_lbl) {
  if (ctx == nullptr)
    return;
  ensure_shortcut_keycap_css();

  AdwDialog* dlg = adw_dialog_new();
  adw_dialog_set_title(dlg, ctx->tr("Keyboard Shortcuts", "键盘快捷键"));
  adw_dialog_set_content_width(dlg, 580);
  adw_dialog_set_content_height(dlg, 620);

  GtkWidget* tv = adw_toolbar_view_new();
  GtkWidget* hb = adw_header_bar_new();

  GtkWidget* search_btn = gtk_toggle_button_new();
  gtk_button_set_icon_name(GTK_BUTTON(search_btn), "system-search-symbolic");
  gtk_widget_set_tooltip_text(search_btn,
                              ctx->tr("Search shortcuts", "搜索快捷键"));
  adw_header_bar_pack_start(ADW_HEADER_BAR(hb), search_btn);

  GtkWidget* reset_all_btn =
      gtk_button_new_with_label(ctx->tr("Reset All…", "全部重置…"));
  adw_header_bar_pack_end(ADW_HEADER_BAR(hb), reset_all_btn);
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(tv), hb);

  GtkWidget* search_bar = gtk_search_bar_new();
  GtkWidget* search_entry = gtk_search_entry_new();
  gtk_widget_set_hexpand(search_entry, TRUE);
  gtk_search_entry_set_placeholder_text(
      GTK_SEARCH_ENTRY(search_entry),
      ctx->tr("Search shortcuts…", "搜索快捷键名称或按键…"));
  gtk_search_bar_set_child(GTK_SEARCH_BAR(search_bar), search_entry);
  gtk_search_bar_connect_entry(GTK_SEARCH_BAR(search_bar),
                               GTK_EDITABLE(search_entry));
  g_object_bind_property(search_btn, "active", search_bar, "search-mode-enabled",
                         G_BINDING_BIDIRECTIONAL);
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(tv), search_bar);

  GtkWidget* page = adw_preferences_page_new();

  GtkWidget* sys_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(sys_grp),
                                  ctx->tr("System", "系统"));
  adw_preferences_group_set_description(
      ADW_PREFERENCES_GROUP(sys_grp),
      ctx->tr("Click any shortcut to rebind, disable, or reset it.",
              "点击任意快捷键即可重新录制、禁用或恢复默认。"));

  GtkWidget* nav_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(nav_grp),
                                  ctx->tr("Navigation & Workspaces",
                                          "导航与工作区"));

  auto* st = new ShortcutsDialogState{};
  st->ctx = ctx;
  st->dialog = GTK_WIDGET(dlg);
  st->parent_modified_lbl = parent_modified_lbl;
  st->reset_all_btn = reset_all_btn;
  st->search_entry = search_entry;
  st->sys_group = sys_grp;
  st->nav_group = nav_grp;

  g_object_set_data_full(
      G_OBJECT(dlg), "winome-shortcuts-state", st,
      [](gpointer p) { delete static_cast<ShortcutsDialogState*>(p); });

  for (const auto& def : kShortcutActionDefs) {
    GtkWidget* row = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                  ctx->tr(def.title_en, def.title_zh));
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row),
                                     def.protected_builtin ? FALSE : TRUE);

    GtkWidget* suffix_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_valign(suffix_box, GTK_ALIGN_CENTER);

    GtkWidget* keycap_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_set_valign(keycap_box, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(suffix_box), keycap_box);

    GtkWidget* reset_btn = nullptr;
    if (!def.protected_builtin) {
      reset_btn = gtk_button_new_from_icon_name("edit-undo-symbolic");
      gtk_widget_add_css_class(reset_btn, "flat");
      gtk_widget_set_valign(reset_btn, GTK_ALIGN_CENTER);
      gtk_widget_set_tooltip_text(reset_btn,
                                  ctx->tr("Reset to default", "恢复默认"));
      gtk_box_append(GTK_BOX(suffix_box), reset_btn);

      struct RowActionCtx {
        ShortcutsDialogState* st;
        ShortcutAction action;
      };
      auto* ract = new RowActionCtx{st, def.action};
      g_signal_connect_data(
          row, "activated",
          G_CALLBACK(+[](AdwActionRow*, gpointer ud) {
            auto* r = static_cast<RowActionCtx*>(ud);
            open_set_shortcut_dialog(r->st, r->action);
          }),
          ract, [](gpointer p, GClosure*) { delete static_cast<RowActionCtx*>(p); },
          static_cast<GConnectFlags>(0));

      auto* uact = new RowActionCtx{st, def.action};
      g_signal_connect_data(
          reset_btn, "clicked",
          G_CALLBACK(+[](GtkButton*, gpointer ud) {
            auto* r = static_cast<RowActionCtx*>(ud);
            ShortcutBinding def_b{};
            (void)parse_shortcut_accel(shortcut_def(r->action).default_accel,
                                       &def_b);
            set_custom_shortcut_override(&r->st->ctx->config.custom_shortcuts,
                                         r->action, def_b);
            save_custom_shortcuts_now(r->st, "Shortcut reset to default",
                                      "快捷键已恢复默认");
          }),
          uact, [](gpointer p, GClosure*) { delete static_cast<RowActionCtx*>(p); },
          static_cast<GConnectFlags>(0));
    }

    adw_action_row_add_suffix(ADW_ACTION_ROW(row), suffix_box);

    if (std::strcmp(def.category, "system") == 0)
      adw_preferences_group_add(ADW_PREFERENCES_GROUP(sys_grp), row);
    else
      adw_preferences_group_add(ADW_PREFERENCES_GROUP(nav_grp), row);

    st->rows.push_back(
        ShortcutsDialogState::RowEntry{def.action, row, keycap_box, reset_btn});
  }

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(sys_grp));
  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(nav_grp));

  g_signal_connect(
      search_entry, "search-changed",
      G_CALLBACK(+[](GtkSearchEntry*, gpointer ud) {
        refresh_shortcuts_dialog_rows(static_cast<ShortcutsDialogState*>(ud));
      }),
      st);

  g_signal_connect(
      reset_all_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* s = static_cast<ShortcutsDialogState*>(ud);
        AdwAlertDialog* confirm = ADW_ALERT_DIALOG(adw_alert_dialog_new(
            s->ctx->tr("Reset All Shortcuts?", "重置全部快捷键？"),
            s->ctx->tr("Resetting all shortcuts may affect your custom bindings. This cannot be undone.",
                       "所有自定义快捷键都将恢复为 WINOME 默认设置，此操作无法撤销。")));
        adw_alert_dialog_add_responses(
            confirm,
            "cancel", s->ctx->tr("Cancel", "取消"),
            "reset", s->ctx->tr("Reset All", "全部重置"),
            nullptr);
        adw_alert_dialog_set_response_appearance(
            confirm, "reset", ADW_RESPONSE_DESTRUCTIVE);
        adw_alert_dialog_set_default_response(confirm, "cancel");
        adw_alert_dialog_set_close_response(confirm, "cancel");
        g_signal_connect(
            confirm, "response",
            G_CALLBACK(+[](AdwAlertDialog*, const char* resp, gpointer ud2) {
              auto* st2 = static_cast<ShortcutsDialogState*>(ud2);
              if (resp != nullptr && std::strcmp(resp, "reset") == 0) {
                st2->ctx->config.custom_shortcuts.clear();
                save_custom_shortcuts_now(st2,
                                          "All shortcuts reset to defaults",
                                          "所有快捷键已恢复默认");
              }
            }),
            s);
        adw_dialog_present(ADW_DIALOG(confirm), s->dialog);
      }),
      st);

  refresh_shortcuts_dialog_rows(st);

  adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(tv), page);
  adw_dialog_set_child(dlg, tv);
  adw_dialog_present(dlg, parent_widget);
}

}  // namespace

GtkWidget* create_keyboard_panel(SettingsContext* ctx) {
  ensure_shortcut_keycap_css();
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

  // Group 2: GNOME-aligned Keyboard Shortcuts Management
  GtkWidget* sc_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(sc_grp),
                                  ctx->tr("Keyboard Shortcuts",
                                          "键盘快捷键"));

  GtkWidget* customize_row = adw_action_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(customize_row), FALSE);
  adw_preferences_row_set_title(
      ADW_PREFERENCES_ROW(customize_row),
      ctx->tr("View and Customize Shortcuts", "查看和自定义快捷键"));
  adw_action_row_set_subtitle(
      ADW_ACTION_ROW(customize_row),
      ctx->tr("Manage WINOME Overview, Run Command, and Workspace shortcuts",
              "管理 WINOME 活动概览、运行弹窗与工作区切换快捷键"));
  adw_action_row_add_prefix(
      ADW_ACTION_ROW(customize_row),
      gtk_image_new_from_icon_name("input-keyboard-symbolic"));
  gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(customize_row), TRUE);

  GtkWidget* mod_lbl = gtk_label_new("");
  gtk_widget_add_css_class(mod_lbl, "dim-label");
  gtk_widget_set_valign(mod_lbl, GTK_ALIGN_CENTER);
  update_shortcuts_modified_summary(ctx, mod_lbl);
  adw_action_row_add_suffix(ADW_ACTION_ROW(customize_row), mod_lbl);

  GtkWidget* arrow = gtk_image_new_from_icon_name("go-next-symbolic");
  gtk_widget_add_css_class(arrow, "dim-label");
  gtk_widget_set_valign(arrow, GTK_ALIGN_CENTER);
  adw_action_row_add_suffix(ADW_ACTION_ROW(customize_row), arrow);

  struct OpenShortcutsCtx {
    SettingsContext* ctx;
    GtkWidget* mod_lbl;
  };
  auto* open_ctx = new OpenShortcutsCtx{ctx, mod_lbl};
  g_signal_connect_data(
      customize_row, "activated",
      G_CALLBACK(+[](AdwActionRow* row, gpointer ud) {
        auto* oc = static_cast<OpenShortcutsCtx*>(ud);
        open_keyboard_shortcuts_dialog(oc->ctx, GTK_WIDGET(row), oc->mod_lbl);
      }),
      open_ctx,
      [](gpointer p, GClosure*) { delete static_cast<OpenShortcutsCtx*>(p); },
      static_cast<GConnectFlags>(0));

  adw_preferences_group_add(ADW_PREFERENCES_GROUP(sc_grp), customize_row);
  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(sc_grp));
  return page;
}

}  // namespace winome::settings
