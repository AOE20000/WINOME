// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Clean-room GPL-2.0-only Tier-2 native GNOME Settings panels (Mouse &
// Touchpad, Printers, Apps, Privacy & Security, Accessibility).

#include "panels-extended.h"

#include "panel-registry.h"
#include "shell-touch-compat.h"
#include "shell-client.h"

#include <adwaita.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace winome::settings {
namespace {

std::string wide_to_utf8_ext(const wchar_t* w) {
  if (w == nullptr || w[0] == L'\0')
    return {};
  const int len = static_cast<int>(wcslen(w));
  const int n = WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr,
                                    nullptr);
  if (n <= 0)
    return {};
  std::string out(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w, len, &out[0], n, nullptr, nullptr);
  return out;
}

GtkWidget* make_ext_uri_row(SettingsContext* ctx,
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

GtkWidget* make_ext_info_row(SettingsContext* ctx,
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

GtkWidget* make_ext_config_switch(SettingsContext* ctx,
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

}  // namespace

// ---------------------------------------------------------------------------
// Native Panel: Mouse, Touchpad & Touchscreen (#23)
// ---------------------------------------------------------------------------

GtkWidget* create_mouse_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Mouse & Touchpad", "鼠标与触控"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "input-mouse-symbolic");

  GtkWidget* mouse_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(mouse_grp),
                                  ctx->tr("Mouse", "鼠标"));

  // Pointer Speed (Win32 SPI_GETMOUSESPEED / SPI_SETMOUSESPEED, 1..20)
  int speed = 10;
  SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0);
  speed = std::clamp(speed, 1, 20);
  {
    GtkWidget* spd_row = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(spd_row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(spd_row),
                                  ctx->tr("Pointer Speed", "指针移动速度"));
    GtkWidget* scale =
        gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 1.0, 20.0, 1.0);
    winome::attach_touch_scale_compat(scale);
    gtk_widget_set_size_request(scale, 200, -1);
    gtk_widget_set_valign(scale, GTK_ALIGN_CENTER);
    gtk_scale_set_draw_value(GTK_SCALE(scale), TRUE);
    gtk_scale_set_digits(GTK_SCALE(scale), 0);
    gtk_range_set_value(GTK_RANGE(scale), static_cast<double>(speed));
    g_signal_connect(
        scale, "value-changed",
        G_CALLBACK(+[](GtkRange* r, gpointer) {
          const UINT v = static_cast<UINT>(
              std::clamp<int>(static_cast<int>(gtk_range_get_value(r)), 1, 20));
          SystemParametersInfoW(SPI_SETMOUSESPEED, 0,
                                reinterpret_cast<PVOID>(static_cast<uintptr_t>(v)),
                                SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
        }),
        nullptr);
    adw_action_row_add_suffix(ADW_ACTION_ROW(spd_row), scale);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(mouse_grp), spd_row);
  }

  // Swap Primary Button (Left-handed mode)
  {
    const bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;
    GtkWidget* sw_row = adw_switch_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(sw_row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(sw_row),
                                  ctx->tr("Swap Primary & Secondary Buttons",
                                          "交换鼠标左右键（左手模式）"));
    g_object_set_data(G_OBJECT(sw_row), "winome-syncing", GINT_TO_POINTER(1));
    adw_switch_row_set_active(ADW_SWITCH_ROW(sw_row), swapped ? TRUE : FALSE);
    g_object_set_data(G_OBJECT(sw_row), "winome-syncing", nullptr);
    g_signal_connect(
        sw_row, "notify::active",
        G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer) {
          if (g_object_get_data(obj, "winome-syncing") != nullptr)
            return;
          const BOOL on =
              adw_switch_row_get_active(ADW_SWITCH_ROW(obj)) != FALSE;
          SystemParametersInfoW(SPI_SETMOUSEBUTTONSWAP, on ? 1u : 0u, nullptr,
                                SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
        }),
        nullptr);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(mouse_grp), sw_row);
  }

  // Wheel scroll lines
  {
    UINT lines = 3;
    SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
    if (lines < 1 || lines > 20)
      lines = 3;
    GtkWidget* spin = adw_spin_row_new_with_range(1.0, 20.0, 1.0);
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(spin), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(spin),
                                  ctx->tr("Scroll Wheel Lines", "滚轮每次滚动行数"));
    g_object_set_data(G_OBJECT(spin), "winome-syncing", GINT_TO_POINTER(1));
    adw_spin_row_set_value(ADW_SPIN_ROW(spin), static_cast<double>(lines));
    g_object_set_data(G_OBJECT(spin), "winome-syncing", nullptr);
    g_signal_connect(
        spin, "notify::value",
        G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer) {
          if (g_object_get_data(obj, "winome-syncing") != nullptr)
            return;
          const UINT v = static_cast<UINT>(
              std::clamp<int>(static_cast<int>(adw_spin_row_get_value(ADW_SPIN_ROW(obj))),
                              1, 20));
          SystemParametersInfoW(SPI_SETWHEELSCROLLLINES, v, nullptr,
                                SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
        }),
        nullptr);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(mouse_grp), spin);
  }

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(mouse_grp));

  // Touch & Gestures Group (#23)
  GtkWidget* touch_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(touch_grp),
                                  ctx->tr("Touchpad & Touchscreen", "触控板与触摸屏"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(touch_grp),
      make_ext_config_switch(
          ctx, "Touchscreen & Full-Screen Edge Gestures",
          "触摸屏与全面屏边缘手势",
          "Enable 3/2-finger Overview swipes, bottom-edge Overview/workspace gestures, and top-left corner inward swipe to open Overview",
          "开启三指/双指概览滑动、底边上滑开关概览/横扫切工作区，以及左上角向内滑动打开概览，并自动抑制原生边缘弹窗",
          "touch_gestures_enabled", ctx->config.touch_gestures_enabled));

  // Windows 11 native 3/4-finger touchscreen gesture conflict check
  // (HKCU\Control Panel\Desktop\TouchGestureSetting): modifying this key
  // directly in registry does not hot-reload without restarting Explorer, so
  // guide users directly to ms-settings:devices-touch where toggling applies live.
  {
    auto query_sys_touch_gestures_on = []() -> bool {
      DWORD val = 1u;
      DWORD sz = sizeof(val);
      DWORD type = 0;
      const LSTATUS st = RegGetValueW(HKEY_CURRENT_USER,
                                      L"Control Panel\\Desktop",
                                      L"TouchGestureSetting",
                                      RRF_RT_REG_DWORD, &type, &val, &sz);
      return (st != ERROR_SUCCESS) || (val != 0u);
    };

    GtkWidget* row = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(
        ADW_PREFERENCES_ROW(row),
        ctx->tr("Windows 3/4-Finger Touch Gestures",
                "Windows 系统三指/四指触摸手势检测"));

    GtkWidget* icon = gtk_image_new_from_icon_name("input-touchpad-symbolic");
    adw_action_row_add_prefix(ADW_ACTION_ROW(row), icon);

    GtkWidget* badge = gtk_label_new("");
    gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(badge, "caption");

    GtkWidget* refresh_btn = gtk_button_new_from_icon_name("view-refresh-symbolic");
    gtk_widget_set_valign(refresh_btn, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(refresh_btn, "flat");
    gtk_widget_set_tooltip_text(
        refresh_btn, ctx->tr("Re-check system setting", "重新检测系统设置"));

    GtkWidget* open_btn = gtk_button_new_with_label(
        ctx->tr("Touch Settings", "系统触摸设置"));
    gtk_widget_set_valign(open_btn, GTK_ALIGN_CENTER);

    GtkWidget* suffix_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_valign(suffix_box, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(suffix_box), badge);
    gtk_box_append(GTK_BOX(suffix_box), refresh_btn);
    gtk_box_append(GTK_BOX(suffix_box), open_btn);
    adw_action_row_add_suffix(ADW_ACTION_ROW(row), suffix_box);

    struct TouchCheckUi {
      GtkWidget* row = nullptr;
      GtkWidget* icon = nullptr;
      GtkWidget* badge = nullptr;
      GtkWidget* open_btn = nullptr;
      bool zh = false;
      bool window_hooked = false;
    };
    auto* tcu = new TouchCheckUi{row, icon, badge, open_btn, ctx->is_zh(), false};

    auto sync_touch_check_ui = [](TouchCheckUi* u) {
      if (u == nullptr || u->row == nullptr)
        return;
      DWORD val = 1u;
      DWORD sz = sizeof(val);
      DWORD type = 0;
      const LSTATUS st = RegGetValueW(HKEY_CURRENT_USER,
                                      L"Control Panel\\Desktop",
                                      L"TouchGestureSetting",
                                      RRF_RT_REG_DWORD, &type, &val, &sz);
      const bool sys_on = (st != ERROR_SUCCESS) || (val != 0u);
      gtk_widget_remove_css_class(u->badge, "warning");
      gtk_widget_remove_css_class(u->badge, "success");
      gtk_widget_remove_css_class(u->open_btn, "suggested-action");
      if (sys_on) {
        gtk_image_set_from_icon_name(GTK_IMAGE(u->icon), "dialog-warning-symbolic");
        adw_action_row_set_subtitle(
            ADW_ACTION_ROW(u->row),
            u->zh
                ? "检测到 Windows 原生三指/四指触摸手势仍处于开启状态，可能与 WINOME 三指概览手势冲突；建议前往系统设置关闭（关闭后即时生效）"
                : "Windows native 3/4-finger touch gestures are ON and may conflict with WINOME's 3-finger Overview swipe. Disable in Windows Touch Settings for instant effect.");
        gtk_label_set_text(GTK_LABEL(u->badge), u->zh ? "建议关闭" : "Enabled");
        gtk_widget_add_css_class(u->badge, "warning");
        gtk_widget_add_css_class(u->open_btn, "suggested-action");
      } else {
        gtk_image_set_from_icon_name(GTK_IMAGE(u->icon), "emblem-ok-symbolic");
        adw_action_row_set_subtitle(
            ADW_ACTION_ROW(u->row),
            u->zh
                ? "已关闭系统三指/四指触摸手势（无冲突），WINOME 可独享丝滑三指手势"
                : "Disabled (no conflict) — WINOME handles 3-finger touchscreen gestures cleanly.");
        gtk_label_set_text(GTK_LABEL(u->badge), u->zh ? "无冲突" : "OK");
        gtk_widget_add_css_class(u->badge, "success");
      }
    };
    (void)query_sys_touch_gestures_on;
    sync_touch_check_ui(tcu);

    g_object_set_data_full(
        G_OBJECT(row), "winome-touch-check-ui", tcu,
        [](gpointer p) { delete static_cast<TouchCheckUi*>(p); });

    g_signal_connect(
        refresh_btn, "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer p) {
          auto* u = static_cast<TouchCheckUi*>(p);
          if (u == nullptr || u->row == nullptr)
            return;
          DWORD val = 1u;
          DWORD sz = sizeof(val);
          DWORD type = 0;
          const LSTATUS st = RegGetValueW(HKEY_CURRENT_USER,
                                          L"Control Panel\\Desktop",
                                          L"TouchGestureSetting",
                                          RRF_RT_REG_DWORD, &type, &val, &sz);
          const bool sys_on = (st != ERROR_SUCCESS) || (val != 0u);
          gtk_widget_remove_css_class(u->badge, "warning");
          gtk_widget_remove_css_class(u->badge, "success");
          gtk_widget_remove_css_class(u->open_btn, "suggested-action");
          if (sys_on) {
            gtk_image_set_from_icon_name(GTK_IMAGE(u->icon),
                                         "dialog-warning-symbolic");
            adw_action_row_set_subtitle(
                ADW_ACTION_ROW(u->row),
                u->zh
                    ? "检测到 Windows 原生三指/四指触摸手势仍处于开启状态，可能与 WINOME 三指概览手势冲突；建议前往系统设置关闭（关闭后即时生效）"
                    : "Windows native 3/4-finger touch gestures are ON and may conflict with WINOME's 3-finger Overview swipe. Disable in Windows Touch Settings for instant effect.");
            gtk_label_set_text(GTK_LABEL(u->badge),
                               u->zh ? "建议关闭" : "Enabled");
            gtk_widget_add_css_class(u->badge, "warning");
            gtk_widget_add_css_class(u->open_btn, "suggested-action");
          } else {
            gtk_image_set_from_icon_name(GTK_IMAGE(u->icon),
                                         "emblem-ok-symbolic");
            adw_action_row_set_subtitle(
                ADW_ACTION_ROW(u->row),
                u->zh
                    ? "已关闭系统三指/四指触摸手势（无冲突），WINOME 可独享丝滑三指手势"
                    : "Disabled (no conflict) — WINOME handles 3-finger touchscreen gestures cleanly.");
            gtk_label_set_text(GTK_LABEL(u->badge), u->zh ? "无冲突" : "OK");
            gtk_widget_add_css_class(u->badge, "success");
          }
        }),
        tcu);

    g_signal_connect(
        open_btn, "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer) {
          open_windows_uri("ms-settings:devices-touch");
        }),
        nullptr);

    // Automatically re-check when the user returns from Windows Settings.
    g_signal_connect(
        row, "map",
        G_CALLBACK(+[](GtkWidget* w, gpointer p) {
          auto* u = static_cast<TouchCheckUi*>(p);
          if (u == nullptr || u->window_hooked)
            return;
          GtkRoot* root = gtk_widget_get_root(w);
          if (root != nullptr && GTK_IS_WINDOW(root)) {
            u->window_hooked = true;
            g_signal_connect_object(
                root, "notify::is-active",
                G_CALLBACK(+[](GObject* win, GParamSpec*, gpointer ud) {
                  if (!gtk_window_is_active(GTK_WINDOW(win)))
                    return;
                  auto* r = GTK_WIDGET(ud);
                  if (auto* btn = GTK_WIDGET(
                          g_object_get_data(G_OBJECT(r), "winome-touch-refresh-btn"))) {
                    g_signal_emit_by_name(btn, "clicked");
                  }
                }),
                w, static_cast<GConnectFlags>(0));
          }
        }),
        tcu);
    g_object_set_data(G_OBJECT(row), "winome-touch-refresh-btn", refresh_btn);

    adw_preferences_group_add(ADW_PREFERENCES_GROUP(touch_grp), row);
  }

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(touch_grp),
      make_ext_uri_row(ctx, "Windows Precision Touchpad Settings",
                       "Windows 精确式触控板设置",
                       "Configure tap-to-click, natural scrolling and three-finger gestures",
                       "配置轻击点按、自然滚动与三指/四指触控板手势",
                       "input-touchpad-symbolic", "ms-settings:devices-touchpad"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(touch_grp));
  return page;
}

// ---------------------------------------------------------------------------
// Native Panel: Printers (dynamic Winspool enumeration)
// ---------------------------------------------------------------------------

GtkWidget* create_printers_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Printers", "打印机"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "printer-symbolic");

  GtkWidget* grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(grp),
                                  ctx->tr("Installed Printers", "已安装打印机"));

  int found = 0;
  if (!ctx->self_test_mode) {
    struct PrinterInfo4WLocal {
      LPWSTR pPrinterName;
      LPWSTR pServerName;
      DWORD Attributes;
    };
    using EnumPrintersWFn = BOOL(WINAPI*)(DWORD, LPWSTR, DWORD, LPBYTE, DWORD,
                                          LPDWORD, LPDWORD);
    HMODULE spool = LoadLibraryW(L"winspool.drv");
    if (spool != nullptr) {
      auto fn = reinterpret_cast<EnumPrintersWFn>(
          reinterpret_cast<void*>(GetProcAddress(spool, "EnumPrintersW")));
      if (fn != nullptr) {
        constexpr DWORD kFlags = 0x00000002u | 0x00000004u;  // LOCAL | CONNECTIONS
        DWORD needed = 0, returned = 0;
        fn(kFlags, nullptr, 4, nullptr, 0, &needed, &returned);
        if (needed > 0 && needed < 2 * 1024 * 1024) {
          std::vector<BYTE> buf(needed);
          if (fn(kFlags, nullptr, 4, buf.data(), needed, &needed, &returned)) {
            const auto* arr =
                reinterpret_cast<const PrinterInfo4WLocal*>(buf.data());
            for (DWORD i = 0; i < returned && found < 20; ++i) {
              const std::string name = wide_to_utf8_ext(arr[i].pPrinterName);
              if (name.empty())
                continue;
              const std::string srv = wide_to_utf8_ext(arr[i].pServerName);
              GtkWidget* row = adw_action_row_new();
              adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
              adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), name.c_str());
              adw_action_row_set_subtitle(
                  ADW_ACTION_ROW(row),
                  srv.empty() ? ctx->tr("Local Printer", "本地打印机") : srv.c_str());
              adw_action_row_add_prefix(
                  ADW_ACTION_ROW(row),
                  gtk_image_new_from_icon_name("printer-symbolic"));
              adw_preferences_group_add(ADW_PREFERENCES_GROUP(grp), row);
              ++found;
            }
          }
        }
      }
      FreeLibrary(spool);
    }
  }
  if (found == 0) {
    adw_preferences_group_add(
        ADW_PREFERENCES_GROUP(grp),
        make_ext_info_row(ctx, "No printers listed", "暂未检测到本地打印机", ""));
  }

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(grp),
      make_ext_uri_row(ctx, "Add Printer or Manage Print Queue",
                       "添加打印机与管理打印队列",
                       "Open Windows Printers & Scanners management",
                       "在 Windows 设置中添加网络打印机或查看打印队列",
                       "list-add-symbolic", "ms-settings:printers"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(grp));
  return page;
}

// ---------------------------------------------------------------------------
// Native Panel: Apps
// ---------------------------------------------------------------------------

GtkWidget* create_applications_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Apps", "应用"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "view-app-grid-symbolic");

  GtkWidget* grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(grp),
                                  ctx->tr("WINOME Dash & Applications",
                                          "WINOME 常用应用与程序管理"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(grp),
      make_ext_info_row(ctx, "Pinned Dash Favorites", "Dash 已固定常用应用数量",
                        std::to_string(ctx->config.pinned_apps.size())));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(grp),
      make_ext_info_row(ctx, "Pinned Top-Bar Tray Icons", "顶栏常驻托盘图标数量",
                        std::to_string(ctx->config.pinned_tray_icons.size())));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(grp),
      make_ext_uri_row(ctx, "Installed Apps & Uninstall", "已安装的应用与卸载",
                       "Modify, repair or uninstall Windows desktop & Store apps",
                       "管理、修复或卸载 Windows 桌面与商店应用",
                       "system-software-install-symbolic",
                       "ms-settings:appsfeatures"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(grp),
      make_ext_uri_row(ctx, "Default Applications", "默认应用",
                       "Choose default browser, mail client and file handlers",
                       "设置默认浏览器、邮件客户端与文件关联",
                       "preferences-desktop-apps-symbolic",
                       "ms-settings:defaultapps"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(grp),
      make_ext_uri_row(ctx, "Startup Apps", "开机启动应用",
                       "Control apps that launch automatically on sign-in",
                       "管理登录 Windows 时自动启动的程序",
                       "system-run-symbolic", "ms-settings:startupapps"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(grp));
  return page;
}

// ---------------------------------------------------------------------------
// Native Panel: Privacy, Security & Game Anti-Cheat Quiet Mode (#9)
// ---------------------------------------------------------------------------

GtkWidget* create_privacy_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Privacy & Security", "隐私与安全"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "preferences-system-privacy-symbolic");

  GtkWidget* sec_grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(sec_grp),
                                  ctx->tr("WINOME Security & Game Compatibility",
                                          "WINOME 安全模型与游戏反作弊兼容"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(sec_grp),
      make_ext_info_row(
          ctx, "Process Injection Policy", "进程注入策略",
          ctx->tr("Strict Zero-Injection (never injects DLLs into explorer.exe or games)",
                  "严格零注入（永不向 explorer.exe 或任何游戏进程注入 DLL）")));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(sec_grp),
      make_ext_config_switch(
          ctx, "Game & Anti-Cheat Auto-Quiet Mode",
          "全屏游戏 / 反作弊自动静默模式",
          "Automatically suspend tray scraping and idle workarea ticks while fullscreen games run",
          "检测到全屏 DirectX/Vulkan 游戏或反作弊进程时自动暂停托盘轮询与非必要工作区操作",
          "game_quiet_mode", ctx->config.game_quiet_mode));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(sec_grp),
      make_ext_uri_row(ctx, "Windows Privacy Permissions", "Windows 隐私权限",
                       "Camera, microphone, location and diagnostic permissions",
                       "管理相机、麦克风、位置与诊断数据权限",
                       "preferences-system-privacy-symbolic",
                       "ms-settings:privacy"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(sec_grp),
      make_ext_uri_row(ctx, "Windows Security Center", "Windows 安全中心",
                       "Virus protection, firewall and device security",
                       "病毒与威胁防护、防火墙及设备安全状态",
                       "security-high-symbolic", "windowsdefender:"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(sec_grp));
  return page;
}

// ---------------------------------------------------------------------------
// Native Panel: Accessibility (Universal Access)
// ---------------------------------------------------------------------------

GtkWidget* create_accessibility_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Accessibility", "辅助功能"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "preferences-desktop-accessibility-symbolic");

  GtkWidget* grp = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(grp),
                                  ctx->tr("Seeing & Motion", "视觉与动态效果"));

  // Reduced motion (Win32 SPI_GETCLIENTAREAANIMATION)
  {
    BOOL anim_on = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim_on, 0);
    GtkWidget* rm_row = adw_switch_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(rm_row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(rm_row),
                                  ctx->tr("Reduce Animation", "减弱系统动画效果"));
    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(rm_row),
        ctx->tr("Disable Windows client-area animations to reduce motion",
                "关闭 Windows 窗口区域动画以减轻视觉动态干扰"));
    g_object_set_data(G_OBJECT(rm_row), "winome-syncing", GINT_TO_POINTER(1));
    adw_switch_row_set_active(ADW_SWITCH_ROW(rm_row), anim_on ? FALSE : TRUE);
    g_object_set_data(G_OBJECT(rm_row), "winome-syncing", nullptr);
    g_signal_connect(
        rm_row, "notify::active",
        G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer) {
          if (g_object_get_data(obj, "winome-syncing") != nullptr)
            return;
          const bool reduce =
              adw_switch_row_get_active(ADW_SWITCH_ROW(obj)) != FALSE;
          SystemParametersInfoW(
              SPI_SETCLIENTAREAANIMATION, 0,
              reinterpret_cast<PVOID>(static_cast<uintptr_t>(reduce ? 0 : 1)),
              SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
        }),
        nullptr);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(grp), rm_row);
  }

  // High Contrast status readout
  {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    const bool hc_on =
        SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) != FALSE &&
        (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
    adw_preferences_group_add(
        ADW_PREFERENCES_GROUP(grp),
        make_ext_info_row(ctx, "High Contrast Theme", "高对比度主题",
                          hc_on ? ctx->tr("Enabled", "已开启")
                                : ctx->tr("Off", "关闭")));
  }

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(grp),
      make_ext_uri_row(ctx, "Windows Accessibility & Text Size",
                       "Windows 辅助功能与文本大小",
                       "Magnifier, Narrator, color filters and text scaling",
                       "放大镜、讲述人、颜色滤镜与全局文字缩放",
                       "preferences-desktop-accessibility-symbolic",
                       "ms-settings:easeofaccess"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(grp));
  return page;
}

}  // namespace winome::settings
