// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Clean-room GPL-2.0-only GNOME Settings panels powered by libadwaita
// (LGPL-2.1-or-later), WINOME Shell IPC, and libwinome-service-client.

#include "panel-registry.h"

#include "host-utils.h"
#include "shell-client.h"
#include "winome-fonts.h"
#include "winome-version.h"

#include <adwaita.h>
#include <shellapi.h>
#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

namespace winome::settings {

namespace {

std::wstring utf8_to_wide_local(const std::string& s) {
  if (s.empty())
    return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                                    static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0)
    return {};
  std::wstring out(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                      &out[0], n);
  return out;
}

std::string wide_to_utf8_local(const std::wstring& w) {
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

}  // namespace

void open_windows_uri(const std::string& uri) {
  if (uri.empty())
    return;
  const std::wstring wuri = utf8_to_wide_local(uri);
  if (wuri.empty())
    return;
  ShellExecuteW(nullptr, L"open", wuri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

namespace {

// ---------------------------------------------------------------------------
// Shared widget binding helpers (single-writer IPC -> local fallback)
// ---------------------------------------------------------------------------

struct SwitchBinding {
  SettingsContext* ctx = nullptr;
  std::string key;
  bool reload_theme = false;
};

void on_switch_row_active(GObject* obj, GParamSpec* /*pspec*/, gpointer ud) {
  auto* bind = static_cast<SwitchBinding*>(ud);
  if (bind == nullptr || bind->ctx == nullptr)
    return;
  if (g_object_get_data(obj, "winome-syncing") != nullptr)
    return;

  const bool active = adw_switch_row_get_active(ADW_SWITCH_ROW(obj)) != FALSE;
  bool via_ipc = false;
  std::string err;
  const bool ok = apply_config_key(&bind->ctx->config, bind->key,
                                   active ? "true" : "false", &via_ipc, &err);
  if (!ok) {
    if (bind->ctx->show_toast)
      bind->ctx->show_toast(bind->ctx->tr("Failed to save setting", "保存设置失败"));
    return;
  }
  if (bind->reload_theme) {
    if (via_ipc)
      request_shell_theme_reload();
    if (bind->ctx->sync_theme)
      bind->ctx->sync_theme();
  }
  if (bind->ctx->show_toast) {
    bind->ctx->show_toast(
        via_ipc ? bind->ctx->tr("Applied to running WINOME Shell", "已实时应用到 WINOME 桌面")
                : bind->ctx->tr("Saved to config.json", "已保存到 config.json"));
  }
}

GtkWidget* make_switch_row(SettingsContext* ctx,
                           const char* title_en,
                           const char* title_zh,
                           const char* sub_en,
                           const char* sub_zh,
                           const std::string& key,
                           bool initial,
                           bool reload_theme = false) {
  GtkWidget* row = adw_switch_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                ctx->tr(title_en, title_zh));
  if (sub_en != nullptr && sub_en[0] != '\0') {
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), ctx->tr(sub_en, sub_zh));
  }
  g_object_set_data(G_OBJECT(row), "winome-syncing", GINT_TO_POINTER(1));
  adw_switch_row_set_active(ADW_SWITCH_ROW(row), initial ? TRUE : FALSE);
  g_object_set_data(G_OBJECT(row), "winome-syncing", nullptr);

  auto* bind = new SwitchBinding{ctx, key, reload_theme};
  g_signal_connect_data(
      row, "notify::active", G_CALLBACK(on_switch_row_active), bind,
      [](gpointer p, GClosure*) { delete static_cast<SwitchBinding*>(p); },
      static_cast<GConnectFlags>(0));
  return row;
}

struct ComboBinding {
  SettingsContext* ctx = nullptr;
  std::string key;
  std::vector<std::string> values;
  bool sync_theme = false;
  bool sync_fonts = false;
};

void on_combo_row_selected(GObject* obj, GParamSpec* /*pspec*/, gpointer ud) {
  auto* bind = static_cast<ComboBinding*>(ud);
  if (bind == nullptr || bind->ctx == nullptr)
    return;
  if (g_object_get_data(obj, "winome-syncing") != nullptr)
    return;

  const guint idx = adw_combo_row_get_selected(ADW_COMBO_ROW(obj));
  if (idx >= bind->values.size())
    return;
  const std::string& val = bind->values[idx];

  bool via_ipc = false;
  std::string err;
  if (!apply_config_key(&bind->ctx->config, bind->key, val, &via_ipc, &err)) {
    if (bind->ctx->show_toast)
      bind->ctx->show_toast(bind->ctx->tr("Failed to save setting", "保存设置失败"));
    return;
  }
  if (bind->sync_fonts) {
    winome::fonts::set_font_profile(winome::fonts::parse_font_profile(val));
  }
  if (bind->sync_theme) {
    if (via_ipc)
      request_shell_theme_reload();
    if (bind->ctx->sync_theme)
      bind->ctx->sync_theme();
  }
  if (bind->ctx->show_toast) {
    bind->ctx->show_toast(
        via_ipc ? bind->ctx->tr("Applied to running WINOME Shell", "已实时应用到 WINOME 桌面")
                : bind->ctx->tr("Saved to config.json", "已保存到 config.json"));
  }
}

struct ComboOption {
  std::string value;
  const char* label_en;
  const char* label_zh;
};

GtkWidget* make_combo_row(SettingsContext* ctx,
                          const char* title_en,
                          const char* title_zh,
                          const char* sub_en,
                          const char* sub_zh,
                          const std::string& key,
                          const std::vector<ComboOption>& options,
                          const std::string& current,
                          bool sync_theme = false,
                          bool sync_fonts = false) {
  GtkWidget* row = adw_combo_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                ctx->tr(title_en, title_zh));
  if (sub_en != nullptr && sub_en[0] != '\0') {
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), ctx->tr(sub_en, sub_zh));
  }

  GtkStringList* model = gtk_string_list_new(nullptr);
  auto* bind = new ComboBinding{ctx, key, {}, sync_theme, sync_fonts};
  guint selected = 0;
  for (size_t i = 0; i < options.size(); ++i) {
    gtk_string_list_append(model, ctx->tr(options[i].label_en, options[i].label_zh));
    bind->values.push_back(options[i].value);
    if (options[i].value == current)
      selected = static_cast<guint>(i);
  }
  g_object_set_data(G_OBJECT(row), "winome-syncing", GINT_TO_POINTER(1));
  adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(model));
  adw_combo_row_set_selected(ADW_COMBO_ROW(row), selected);
  g_object_unref(model);
  g_object_set_data(G_OBJECT(row), "winome-syncing", nullptr);

  g_signal_connect_data(
      row, "notify::selected", G_CALLBACK(on_combo_row_selected), bind,
      [](gpointer p, GClosure*) { delete static_cast<ComboBinding*>(p); },
      static_cast<GConnectFlags>(0));
  return row;
}

void on_uri_button_clicked(GtkButton* /*btn*/, gpointer ud) {
  auto* uri = static_cast<std::string*>(ud);
  if (uri != nullptr)
    open_windows_uri(*uri);
}

GtkWidget* make_uri_action_row(SettingsContext* ctx,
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
  if (sub_en != nullptr && sub_en[0] != '\0') {
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), ctx->tr(sub_en, sub_zh));
  }
  if (icon_name != nullptr && icon_name[0] != '\0') {
    adw_action_row_add_prefix(ADW_ACTION_ROW(row),
                              gtk_image_new_from_icon_name(icon_name));
  }
  GtkWidget* btn = gtk_button_new_with_label(ctx->tr("Open", "打开"));
  gtk_widget_set_valign(btn, GTK_ALIGN_CENTER);
  auto* heap_uri = new std::string(uri);
  g_signal_connect_data(
      btn, "clicked", G_CALLBACK(on_uri_button_clicked), heap_uri,
      [](gpointer p, GClosure*) { delete static_cast<std::string*>(p); },
      static_cast<GConnectFlags>(0));
  adw_action_row_add_suffix(ADW_ACTION_ROW(row), btn);
  adw_action_row_set_activatable_widget(ADW_ACTION_ROW(row), btn);
  return row;
}

std::string query_windows_version_summary() {
  using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
  RTL_OSVERSIONINFOW osvi{};
  osvi.dwOSVersionInfoSize = sizeof(osvi);
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (ntdll != nullptr) {
    auto fn = reinterpret_cast<RtlGetVersionFn>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")));
    if (fn != nullptr && fn(&osvi) == 0) {
      const char* edition =
          (osvi.dwMajorVersion == 10 && osvi.dwBuildNumber >= 22000)
              ? "Windows 11"
              : "Windows 10";
      char buf[96];
      std::snprintf(buf, sizeof(buf), "%s (Build %lu)", edition,
                    static_cast<unsigned long>(osvi.dwBuildNumber));
      return buf;
    }
  }
  return "Windows";
}

std::string query_memory_summary() {
  MEMORYSTATUSEX ms{};
  ms.dwLength = sizeof(ms);
  if (!GlobalMemoryStatusEx(&ms))
    return "Unknown";
  const double gib = static_cast<double>(ms.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.1f GiB", gib);
  return buf;
}

std::string query_computer_name() {
  wchar_t wbuf[MAX_COMPUTERNAME_LENGTH + 1] = {};
  DWORD len = MAX_COMPUTERNAME_LENGTH + 1;
  if (!GetComputerNameW(wbuf, &len))
    return "Windows PC";
  return wide_to_utf8_local(std::wstring(wbuf, len));
}

// ---------------------------------------------------------------------------
// Native Panel 1: Appearance & Theme
// ---------------------------------------------------------------------------

GtkWidget* create_appearance_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Appearance", "外观"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "preferences-desktop-appearance-symbolic");

  // Group 1: Style & Typography
  GtkWidget* style_group = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(style_group),
                                  ctx->tr("Style & Typography", "样式与字体"));
  adw_preferences_group_set_description(
      ADW_PREFERENCES_GROUP(style_group),
      ctx->tr("Changes apply live to both WINOME Settings and WINOME Shell.",
              "更改会实时同步到 WINOME 设置与 WINOME 桌面。"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(style_group),
      make_combo_row(
          ctx, "Style", "界面风格",
          "Choose dark, light, or follow Windows system theme",
          "选择深色、浅色或跟随 Windows 系统主题",
          "shell_theme_mode",
          {
              {"dark", "Dark", "深色"},
              {"light", "Light", "浅色"},
              {"auto", "Follow Windows", "跟随 Windows"},
          },
          ctx->config.shell_theme_mode, /*sync_theme=*/true, /*sync_fonts=*/false));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(style_group),
      make_combo_row(
          ctx, "Interface Font", "界面字体",
          "Windows native UI typography or GNOME 48+ Adwaita Sans (OFL-1.1)",
          "使用 Windows 原生字体或 GNOME 48+ Adwaita Sans 字体（OFL-1.1）",
          "font_profile",
          {
              {"system", "Windows System (YaHei / Segoe UI)", "Windows 原生字体"},
              {"adwaita", "GNOME Adwaita Sans", "GNOME Adwaita Sans"},
          },
          ctx->config.font_profile, /*sync_theme=*/false, /*sync_fonts=*/true));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(style_group),
      make_switch_row(
          ctx, "Follow Windows Accent Color", "跟随 Windows 主题强调色",
          "Tint active toggles and highlights using your Windows accent color",
          "使用 Windows 系统强调色渲染活动开关与高亮元素",
          "follow_windows_accent", ctx->config.follow_windows_accent,
          /*reload_theme=*/true));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(style_group));

  // Group 2: Window Integration & Wallpaper
  GtkWidget* win_group = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(win_group),
                                  ctx->tr("Wallpaper & Window Chrome", "壁纸与窗口外观"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(win_group),
      make_combo_row(
          ctx, "Overview Live Wallpaper", "概览动态壁纸模式",
          "How third-party live wallpapers appear inside Activities Overview",
          "控制第三方动态壁纸在活动概览中的呈现方式",
          "live_wallpaper_mode",
          {
              {"live", "Live Capture", "实时捕获"},
              {"snapshot", "Static Snapshot", "静态快照"},
              {"off", "Disabled", "关闭"},
          },
          ctx->config.live_wallpaper_mode));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(win_group),
      make_switch_row(
          ctx, "Unify Dark Titlebars", "统一深色标题栏",
          "Request dark DWM titlebars on third-party desktop windows",
          "为第三方桌面窗口统一请求深色 DWM 标题栏",
          "unify_dark_titlebars", ctx->config.unify_dark_titlebars));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(win_group),
      make_switch_row(
          ctx, "Unify Rounded Corners", "统一窗口圆角",
          "Apply Windows 11 rounded corners consistently across top-level windows",
          "为顶层窗口统一应用 Windows 11 圆角样式",
          "unify_rounded_corners", ctx->config.unify_rounded_corners));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(win_group),
      make_uri_action_row(
          ctx, "Windows Wallpaper & Personalization", "Windows 壁纸与个性化",
          "Change desktop background picture in Windows Settings",
          "在 Windows 系统设置中更换桌面壁纸",
          "preferences-desktop-wallpaper-symbolic",
          "ms-settings:personalization-background"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(win_group));
  return page;
}

// ---------------------------------------------------------------------------
// Native Panel 2: Multitasking & WINOME Shell
// ---------------------------------------------------------------------------

GtkWidget* create_multitasking_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("Multitasking", "多任务与桌面"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "preferences-system-windows-symbolic");

  // Group 1: Activities Overview
  GtkWidget* ov_group = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(ov_group),
                                  ctx->tr("Activities Overview", "活动概览"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(ov_group),
      make_switch_row(
          ctx, "Hot Corner", "左上角触发热角",
          "Touch the top-left corner to open the Activities Overview",
          "将鼠标移至屏幕左上角时打开活动概览",
          "hot_corner_enabled", ctx->config.hot_corner_enabled));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(ov_group),
      make_switch_row(
          ctx, "Super (Win) Key Opens Overview", "单按 Win 键打开活动概览",
          "Tap the Windows key to toggle Activities Overview",
          "轻按 Win 键切换活动概览（组合键如 Win+E/Win+K 正常透传）",
          "win_key_overview", ctx->config.win_key_overview));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(ov_group),
      make_switch_row(
          ctx, "Start in Overview", "启动时直接进入活动概览",
          "Open Activities Overview immediately when WINOME starts",
          "WINOME 启动完成后直接展示活动概览（GNOME 40+ 默认行为）",
          "start_in_overview", ctx->config.start_in_overview));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(ov_group),
      make_switch_row(
          ctx, "Isolate Dash by Workspace", "按工作区隔离 Dash 应用",
          "Only show running apps from the active workspace in the Dash",
          "仅在 Dash 中突出显示当前工作区正在运行的应用",
          "dash_isolate_workspaces", ctx->config.dash_isolate_workspaces));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(ov_group));

  // Group 2: Multi-Monitor & Workspaces
  GtkWidget* mm_group = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(mm_group),
                                  ctx->tr("Multi-Monitor", "多显示器"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(mm_group),
      make_switch_row(
          ctx, "Show Top Bar on All Monitors", "在所有显示器上显示顶栏",
          "Display a matching GNOME top bar on secondary monitors",
          "在副屏顶部同步显示 GNOME 顶栏",
          "multi_monitor_panels", ctx->config.multi_monitor_panels));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(mm_group),
      make_combo_row(
          ctx, "Workspace Mode", "多屏工作区模式",
          "How workspaces span across multiple displays",
          "控制多台显示器上的虚拟工作区划分方式",
          "multi_monitor_workspace_mode",
          {
              {"independent", "Independent per monitor", "每台显示器独立工作区"},
              {"primary_only", "Primary display only", "仅主显示器切换工作区"},
              {"span", "Span all displays", "跨所有显示器统一工作区"},
          },
          ctx->config.multi_monitor_workspace_mode));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(mm_group),
      make_switch_row(
          ctx, "Linked Multi-Monitor Overview", "多屏联动开关概览",
          "Open and close Activities Overview together across every display",
          "在所有显示器上同步展开与收起活动概览",
          "multi_monitor_overview_linked",
          ctx->config.multi_monitor_overview_linked));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(mm_group));

  // Group 3: Top Bar & System Tray
  GtkWidget* bar_group = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(bar_group),
                                  ctx->tr("Top Bar & Session", "顶栏与会话"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(bar_group),
      make_combo_row(
          ctx, "System Tray Location", "系统托盘位置",
          "Where background tray icons are shown",
          "选择后台应用托盘图标的显示入口",
          "tray_location",
          {
              {"panel", "Top Bar", "顶栏右侧"},
              {"quick_settings", "Quick Settings", "快速设置面板内"},
          },
          ctx->config.tray_location));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(bar_group),
      make_combo_row(
          ctx, "Clock Format", "时钟格式",
          "12-hour or 24-hour top bar clock display",
          "设置顶栏时钟的 12/24 小时制格式",
          "clock_format",
          {
              {"auto", "System Default", "跟随系统"},
              {"24h", "24-hour", "24 小时制"},
              {"12h", "12-hour (AM/PM)", "12 小时制"},
          },
          ctx->config.clock_format));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(bar_group),
      make_switch_row(
          ctx, "Show Seconds in Clock", "时钟显示秒数",
          "Include seconds in the top bar clock",
          "在顶栏时钟中显示秒数",
          "clock_show_seconds", ctx->config.clock_show_seconds));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(bar_group),
      make_switch_row(
          ctx, "Show Battery Percentage", "显示电池百分比",
          "Display numeric battery percentage next to the battery icon",
          "在顶栏电池图标旁显示电量百分比",
          "show_battery_percentage", ctx->config.show_battery_percentage));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(bar_group),
      make_switch_row(
          ctx, "Confirm Power Actions", "关机/重启前二次确认",
          "Show GNOME end-session countdown dialog before shutdown or restart",
          "执行关机、重启或注销前弹出 GNOME 风格倒计时确认对话框",
          "end_session_confirm", ctx->config.end_session_confirm));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(bar_group));
  return page;
}

// ---------------------------------------------------------------------------
// Native Panel 3: System (About, Language, Live IPC & Worker Health)
// ---------------------------------------------------------------------------

GtkWidget* make_info_row(SettingsContext* ctx,
                         const char* title_en,
                         const char* title_zh,
                         const std::string& value) {
  GtkWidget* row = adw_action_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                ctx->tr(title_en, title_zh));
  adw_action_row_set_subtitle(ADW_ACTION_ROW(row), value.c_str());
  gtk_widget_add_css_class(row, "property");
  return row;
}

GtkWidget* create_system_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("System", "系统"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "preferences-system-symbolic");

  // Group 1: Language & Region
  GtkWidget* lang_group = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(lang_group),
                                  ctx->tr("Region & Language", "区域与语言"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(lang_group),
      make_combo_row(
          ctx, "Interface Language", "界面语言",
          "Language used by WINOME Shell and WINOME Settings",
          "选择 WINOME 桌面与设置的界面显示语言",
          "language",
          {
              {"auto", "Follow Windows", "跟随 Windows 系统"},
              {"zh-CN", "简体中文", "简体中文"},
              {"zh-TW", "繁體中文", "繁體中文"},
              {"ja", "日本語", "日本語"},
              {"ko", "한국어", "한국어"},
              {"en", "English", "English"},
          },
          ctx->config.language == "zh" ? "zh-CN" : ctx->config.language));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(lang_group),
      make_uri_action_row(
          ctx, "Windows Date & Time", "Windows 日期与时间",
          "Time zone, NTP server and regional formats",
          "调整时区、网络校时与区域日期格式",
          "preferences-system-time-symbolic",
          "ms-settings:dateandtime"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(lang_group));

  // Group 2: Live Process & IPC Architecture Status
  GtkWidget* svc_group = adw_preferences_group_new();
  adw_preferences_group_set_title(
      ADW_PREFERENCES_GROUP(svc_group),
      ctx->tr("WINOME Architecture & Services", "WINOME 架构与服务状态"));
  adw_preferences_group_set_description(
      ADW_PREFERENCES_GROUP(svc_group),
      ctx->tr("winome-settings runs as an independent Medium-IL process connected via Named Pipes.",
              "winome-settings 以独立中等完整性进程运行，通过命名管道与桌面及 Worker 通信。"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(svc_group),
      make_info_row(
          ctx, "WINOME Shell IPC", "WINOME 桌面 IPC",
          ctx->shell_online
              ? ctx->tr("Connected (\\\\.\\pipe\\WINOME_Shell_IPC)",
                        "已连接 (\\\\.\\pipe\\WINOME_Shell_IPC)")
              : ctx->tr("Standalone mode (winome.exe not running; editing config.json directly)",
                        "独立模式（winome.exe 未运行，直接读写 config.json）")));

  std::string worker_status;
  if (ctx->system_worker_connected) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "Connected (%s, PID %llu, v%s)",
                  ctx->system_worker_info.mode.c_str(),
                  static_cast<unsigned long long>(ctx->system_worker_info.pid),
                  ctx->system_worker_info.version.c_str());
    worker_status = buf;
  } else {
    worker_status = ctx->tr("Not connected (starts automatically with winome.exe)",
                            "未连接（随 winome.exe 自动启动）");
  }
  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(svc_group),
      make_info_row(ctx, "System Domain Worker", "系统域 Worker 服务",
                    worker_status));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(svc_group),
      make_switch_row(
          ctx, "Developer Mode", "开发者模式",
          "Enable Looking Glass, Alt+F2 developer commands and diagnostics tools",
          "启用 Looking Glass、Alt+F2 开发者指令与扩展诊断工具",
          "developer_mode", ctx->config.developer_mode));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(svc_group));

  // Group 3: About Device & Legal
  GtkWidget* about_group = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(about_group),
                                  ctx->tr("About", "关于本机与 WINOME"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(about_group),
      make_info_row(ctx, "Device Name", "设备名称", query_computer_name()));
  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(about_group),
      make_info_row(ctx, "Operating System", "操作系统",
                    query_windows_version_summary()));
  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(about_group),
      make_info_row(ctx, "Memory", "物理内存", query_memory_summary()));
  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(about_group),
      make_info_row(ctx, "WINOME Version", "WINOME 版本", WINOME_VERSION));
  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(about_group),
      make_info_row(ctx, "License", "开源协议",
                    "GPL-2.0-only (UI toolkit: GTK4 & libadwaita LGPL-2.1-or-later)"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(about_group),
      make_uri_action_row(
          ctx, "Windows Update", "Windows 更新",
          "Check and install Windows system updates",
          "打开系统原生 Windows 更新页面",
          "software-update-available-symbolic",
          "ms-settings:windowsupdate"));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(about_group),
      make_uri_action_row(
          ctx, "Storage Sense", "存储空间",
          "Manage drives, cleanup and disk usage in Windows Settings",
          "在 Windows 原生设置中管理磁盘与存储清理",
          "drive-harddisk-symbolic",
          "ms-settings:storagesense"));

  adw_preferences_page_add(ADW_PREFERENCES_PAGE(page),
                           ADW_PREFERENCES_GROUP(about_group));
  return page;
}

// ---------------------------------------------------------------------------
// Clean AdwStatusPage bridge for panels scheduled in Phase 2B / Phase 3
// ---------------------------------------------------------------------------

GtkWidget* create_bridge_panel(const PanelDescriptor& desc,
                               SettingsContext* ctx) {
  GtkWidget* status = adw_status_page_new();
  adw_status_page_set_icon_name(ADW_STATUS_PAGE(status), desc.icon_name.c_str());
  adw_status_page_set_title(ADW_STATUS_PAGE(status),
                            ctx->tr(desc.title_en.c_str(), desc.title_zh.c_str()));
  adw_status_page_set_description(
      ADW_STATUS_PAGE(status),
      ctx->tr("Native GNOME Settings panel is scheduled for the next milestone. "
              "You can open the corresponding Windows Settings page directly below.",
              "该面板的原生 GNOME 移植已排入下一阶段，目前可直接跳转到对应 Windows 系统设置页面。"));

  if (!desc.ms_settings_uri.empty()) {
    GtkWidget* btn = gtk_button_new_with_label(
        ctx->tr("Open in Windows Settings", "在 Windows 设置中打开"));
    gtk_widget_add_css_class(btn, "pill");
    gtk_widget_add_css_class(btn, "suggested-action");
    gtk_widget_set_halign(btn, GTK_ALIGN_CENTER);
    auto* heap_uri = new std::string(desc.ms_settings_uri);
    g_signal_connect_data(
        btn, "clicked", G_CALLBACK(on_uri_button_clicked), heap_uri,
        [](gpointer p, GClosure*) { delete static_cast<std::string*>(p); },
        static_cast<GConnectFlags>(0));
    adw_status_page_set_child(ADW_STATUS_PAGE(status), btn);
  }
  return status;
}

}  // namespace

const std::vector<PanelDescriptor>& registered_panels() {
  static const std::vector<PanelDescriptor> kPanels = {
      // Connectivity
      {"wifi", "Wi-Fi & Network", "Wi-Fi 与网络",
       "network-wireless-symbolic", "wifi network wlan internet vpn proxy 网络 无线",
       "ms-settings:network-wifi", PanelSection::Connectivity, false, nullptr},
      {"bluetooth", "Bluetooth", "蓝牙",
       "bluetooth-active-symbolic", "bluetooth bt audio devices 蓝牙 设备",
       "ms-settings:bluetooth", PanelSection::Connectivity, false, nullptr},

      // Personalization & Shell
      {"appearance", "Appearance", "外观",
       "preferences-desktop-appearance-symbolic",
       "appearance theme dark light font adwaita wallpaper accent 外观 主题 深色 浅色 字体 壁纸",
       "ms-settings:personalization", PanelSection::Personalization, true,
       &create_appearance_panel},
      {"multitasking", "Multitasking", "多任务与桌面",
       "preferences-system-windows-symbolic",
       "multitasking overview hot corner workspace monitor tray clock dash 多任务 概览 热角 工作区 多屏 托盘 时钟",
       "", PanelSection::Personalization, true, &create_multitasking_panel},
      {"notifications", "Notifications", "通知",
       "preferences-system-notifications-symbolic",
       "notifications dnd banner toast badges 通知 免打扰 角标",
       "ms-settings:notifications", PanelSection::Personalization, false, nullptr},

      // Hardware
      {"display", "Displays", "显示器",
       "preferences-desktop-display-symbolic",
       "display monitor resolution scale refresh night light cast 显示器 分辨率 缩放 刷新率 夜灯 投放",
       "ms-settings:display", PanelSection::Hardware, false, nullptr},
      {"sound", "Sound", "声音",
       "audio-volume-high-symbolic",
       "sound audio volume speaker microphone output input 声音 音量 扬声器 麦克风",
       "ms-settings:sound", PanelSection::Hardware, false, nullptr},
      {"power", "Power", "电源",
       "battery-good-symbolic",
       "power battery sleep hibernate shutdown performance 电源 电池 睡眠 休眠 性能",
       "ms-settings:powersleep", PanelSection::Hardware, false, nullptr},
      {"keyboard", "Keyboard", "键盘与输入法",
       "input-keyboard-symbolic",
       "keyboard ime input method shortcuts layout 键盘 输入法 快捷键 布局",
       "ms-settings:typing", PanelSection::Hardware, false, nullptr},
      {"mouse", "Mouse & Touchpad", "鼠标与触控",
       "input-mouse-symbolic",
       "mouse touchpad touchscreen gestures scroll pointer 鼠标 触控板 触摸屏 手势",
       "ms-settings:mousetouchpad", PanelSection::Hardware, false, nullptr},
      {"printers", "Printers", "打印机",
       "printer-symbolic", "printer scanner 打印机 扫描",
       "ms-settings:printers", PanelSection::Hardware, false, nullptr},

      // System
      {"applications", "Apps", "应用",
       "view-app-grid-symbolic", "apps applications default programs 应用 默认程序",
       "ms-settings:appsfeatures", PanelSection::System, false, nullptr},
      {"privacy", "Privacy & Security", "隐私与安全",
       "preferences-system-privacy-symbolic", "privacy security permissions 隐私 安全 权限",
       "ms-settings:privacy", PanelSection::System, false, nullptr},
      {"universal-access", "Accessibility", "辅助功能",
       "preferences-desktop-accessibility-symbolic", "accessibility high contrast zoom 辅助功能 无障碍",
       "ms-settings:easeofaccess", PanelSection::System, false, nullptr},
      {"system", "System", "系统",
       "preferences-system-symbolic",
       "system about diagnostics language region datetime version license 系统 关于 诊断 语言 时间 版本 协议",
       "ms-settings:about", PanelSection::System, true, &create_system_panel},
  };
  return kPanels;
}

const PanelDescriptor* find_panel(const std::string& id) {
  const std::string norm = normalize_panel_id(id);
  for (const auto& p : registered_panels()) {
    if (p.id == norm)
      return &p;
  }
  return nullptr;
}

GtkWidget* create_panel_widget(const PanelDescriptor& desc,
                               SettingsContext* ctx) {
  if (desc.create_widget != nullptr)
    return desc.create_widget(ctx);
  return create_bridge_panel(desc, ctx);
}

}  // namespace winome::settings
