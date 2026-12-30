// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Clean-room GPL-2.0-only GNOME Settings panels powered by libadwaita
// (LGPL-2.1-or-later), WINOME Shell IPC, and libwinome-service-client.

#include "panel-registry.h"

#include "clock-format.h"
#include "host-utils.h"
#include "panel-extensions.h"
#include "panels-extended.h"
#include "panels-hardware.h"
#include "plugin-ui-adw.h"
#include "shell-client.h"
#include "shell-touch-compat.h"
#include "winome-fonts.h"
#include "winome-version.h"

#include <adwaita.h>
#include <objbase.h>
#include <propsys.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_set>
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
  std::string on_val = "true";
  std::string off_val = "false";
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
  const bool ok = apply_config_key(
      &bind->ctx->config, bind->key,
      active ? bind->on_val : bind->off_val, &via_ipc, &err);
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
                           bool reload_theme = false,
                           std::string on_val = "true",
                           std::string off_val = "false") {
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

  auto* bind = new SwitchBinding{ctx, key, reload_theme,
                                 std::move(on_val), std::move(off_val)};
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
  if (bind->key == "language") {
    winome::i18n::reload_external_locales();
    if (bind->ctx->sync_language)
      bind->ctx->sync_language();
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

struct SpinBinding {
  SettingsContext* ctx = nullptr;
  std::string key;
};

void on_spin_row_value_changed(GObject* obj, GParamSpec* /*pspec*/, gpointer ud) {
  auto* bind = static_cast<SpinBinding*>(ud);
  if (bind == nullptr || bind->ctx == nullptr)
    return;
  if (g_object_get_data(obj, "winome-syncing") != nullptr)
    return;
  const int val = static_cast<int>(adw_spin_row_get_value(ADW_SPIN_ROW(obj)));
  bool via_ipc = false;
  std::string err;
  if (!apply_config_key(&bind->ctx->config, bind->key, std::to_string(val),
                        &via_ipc, &err)) {
    if (bind->ctx->show_toast)
      bind->ctx->show_toast(bind->ctx->tr("Failed to save setting", "保存设置失败"));
    return;
  }
  if (bind->ctx->show_toast) {
    bind->ctx->show_toast(
        via_ipc ? bind->ctx->tr("Applied to running WINOME Shell", "已实时应用到 WINOME 桌面")
                : bind->ctx->tr("Saved to config.json", "已保存到 config.json"));
  }
}

GtkWidget* make_spin_row(SettingsContext* ctx,
                         const char* title_en,
                         const char* title_zh,
                         const char* sub_en,
                         const char* sub_zh,
                         const std::string& key,
                         int initial,
                         int min_v,
                         int max_v,
                         int step) {
  GtkWidget* row = adw_spin_row_new_with_range(
      static_cast<double>(min_v), static_cast<double>(max_v),
      static_cast<double>(step));
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row),
                                ctx->tr(title_en, title_zh));
  if (sub_en != nullptr && sub_en[0] != '\0')
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), ctx->tr(sub_en, sub_zh));
  g_object_set_data(G_OBJECT(row), "winome-syncing", GINT_TO_POINTER(1));
  adw_spin_row_set_value(ADW_SPIN_ROW(row), static_cast<double>(initial));
  g_object_set_data(G_OBJECT(row), "winome-syncing", nullptr);
  auto* bind = new SpinBinding{ctx, key};
  g_signal_connect_data(
      row, "notify::value", G_CALLBACK(on_spin_row_value_changed), bind,
      [](gpointer p, GClosure*) { delete static_cast<SpinBinding*>(p); },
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
      make_switch_row(
          ctx, "Live Wallpaper (DWM Thumbnail)", "动态壁纸（DWM 缩略图）",
          "Use native DWM thumbnails for third-party live wallpapers in Overview; turn off to fall back to static wallpaper",
          "在概览中通过原生 DWM 缩略图呈现第三方动态壁纸；关闭则回退为静态壁纸",
          "live_wallpaper_mode", ctx->config.live_wallpaper_mode != "off",
          /*reload_theme=*/false, "live", "off"));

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
      make_spin_row(
          ctx, "Hot Corner Cooldown (ms)", "热角冷却时间 (ms)",
          "Minimum delay between repeated top-left corner triggers",
          "两次触发左上角热角之间的最短间隔毫秒数",
          "hot_corner_cooldown_ms", ctx->config.hot_corner_cooldown_ms,
          100, 3000, 50));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(ov_group),
      make_switch_row(
          ctx, "Filter System Utility Windows in Overview", "在概览中过滤系统辅助窗口",
          "Exclude transient toolbars and background helper overlays from window picker",
          "在活动概览窗口选择器中自动过滤瞬态悬浮工具窗与后台辅助窗",
          "overview_window_blacklist", ctx->config.overview_window_blacklist));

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

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(ov_group),
      make_switch_row(
          ctx, "Windows Top Snap Layouts Bar", "拖动窗口时显示顶部布局指示器",
          "Allow Windows 11's top-center Snap Layouts drop bar when dragging windows to the top edge",
          "拖动窗口至屏幕顶部边缘时，允许显示 Windows 11 原生贴靠布局指示栏",
          "allow_windows_snap_bar", ctx->config.allow_windows_snap_bar));

  // Action row: Import pinned apps from Windows Taskbar into Dash (#7)
  {
    GtkWidget* import_row = adw_action_row_new();
    adw_preferences_row_set_title(
        ADW_PREFERENCES_ROW(import_row),
        ctx->tr("Import Windows Taskbar Pins", "从 Windows 任务栏导入固定应用"));
    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(import_row),
        ctx->tr("Add apps pinned to the native Windows taskbar into the Dash",
                "将固定在 Windows 原生任务栏中的应用追加固定到 WINOME Dash"));
    GtkWidget* import_btn =
        gtk_button_new_with_label(ctx->tr("Import", "导入"));
    gtk_widget_set_valign(import_btn, GTK_ALIGN_CENTER);
    auto on_import_cb = +[](GtkButton*, gpointer ud) {
          auto* c = static_cast<SettingsContext*>(ud);
          if (c == nullptr)
            return;
          std::vector<std::string> found;
          std::unordered_set<std::string> seen;
          for (const auto& existing : c->config.pinned_apps) {
            std::string lo = existing;
            std::transform(lo.begin(), lo.end(), lo.begin(), [](unsigned char ch) {
              return static_cast<char>(std::tolower(ch));
            });
            seen.insert(lo);
          }
          auto push_lnk = [&](const std::wstring& lnk_path) {
            IShellLinkW* sl = nullptr;
            if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr,
                                        CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                        reinterpret_cast<void**>(&sl))) ||
                sl == nullptr) {
              return;
            }
            IPersistFile* pf = nullptr;
            if (SUCCEEDED(sl->QueryInterface(IID_IPersistFile,
                                             reinterpret_cast<void**>(&pf))) &&
                pf != nullptr) {
              if (SUCCEEDED(pf->Load(lnk_path.c_str(), STGM_READ))) {
                std::wstring id_w;
                IPropertyStore* ps = nullptr;
                if (SUCCEEDED(sl->QueryInterface(
                        IID_IPropertyStore, reinterpret_cast<void**>(&ps))) &&
                    ps != nullptr) {
                  static constexpr PROPERTYKEY kPkeyAumid = {
                      {0x9F4C2855u, 0x9F79u, 0x4B39u,
                       {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
                      5};
                  PROPVARIANT pv;
                  PropVariantInit(&pv);
                  if (SUCCEEDED(ps->GetValue(kPkeyAumid, &pv))) {
                    if (pv.vt == VT_LPWSTR && pv.pwszVal != nullptr)
                      id_w = pv.pwszVal;
                    PropVariantClear(&pv);
                  }
                  ps->Release();
                }
                if (id_w.empty()) {
                  wchar_t tgt[MAX_PATH * 2] = {};
                  (void)sl->GetPath(tgt, MAX_PATH * 2, nullptr, SLGP_RAWPATH);
                  if (tgt[0] == L'\0')
                    (void)sl->GetPath(tgt, MAX_PATH * 2, nullptr, 0);
                  id_w = tgt;
                }
                if (!id_w.empty()) {
                  std::string id = wide_to_utf8_local(id_w);
                  std::string lo = id;
                  std::transform(lo.begin(), lo.end(), lo.begin(),
                                 [](unsigned char ch) {
                                   return static_cast<char>(std::tolower(ch));
                                 });
                  if (!lo.empty() && seen.insert(lo).second)
                    found.push_back(lo);
                }
              }
              pf->Release();
            }
            sl->Release();
          };
          const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
          wchar_t appdata[MAX_PATH] = {};
          const DWORD n = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
          if (n > 0 && n < MAX_PATH) {
            const std::wstring dir =
                std::wstring(appdata, n) +
                L"\\Microsoft\\Internet Explorer\\Quick Launch\\User Pinned\\TaskBar";
            WIN32_FIND_DATAW fd{};
            HANDLE hf = FindFirstFileW((dir + L"\\*.lnk").c_str(), &fd);
            if (hf != INVALID_HANDLE_VALUE) {
              do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
                  push_lnk(dir + L"\\" + fd.cFileName);
              } while (FindNextFileW(hf, &fd));
              FindClose(hf);
            }
          }
          if (SUCCEEDED(hr))
            CoUninitialize();

          if (!found.empty()) {
            for (const auto& id : found)
              c->config.pinned_apps.push_back(id);
            c->config.taskbar_pins_imported = true;
            winome::update_config(c->config);
            if (c->show_toast) {
              c->show_toast(c->tr("Imported Windows taskbar pins into Dash",
                                  "已将 Windows 任务栏固定应用导入 Dash"));
            }
          } else if (c->show_toast) {
            c->show_toast(c->tr("No new taskbar pins to import",
                                "没有需要新增导入的任务栏固定应用"));
          }
        };
    g_signal_connect(import_btn, "clicked", G_CALLBACK(on_import_cb), ctx);
    adw_action_row_add_suffix(ADW_ACTION_ROW(import_row), import_btn);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(ov_group), import_row);
  }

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

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(mm_group),
      make_switch_row(
          ctx, "Sync Shell Primary Display with Windows", "将 Shell 主屏同步为 Windows 主屏",
          "Opt-in: promote the WINOME primary display to the Windows OS primary display",
          "可选：切换 WINOME 主屏时同步更改 Windows 系统主显示器",
          "sync_windows_primary_display",
          ctx->config.sync_windows_primary_display));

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
          ctx, "Show Date in Clock", "顶栏显示日期",
          "Display the current month and day next to the top bar clock",
          "在顶栏时钟旁显示当前月日（默认对齐 GNOME）",
          "clock_show_date", ctx->config.clock_show_date));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(bar_group),
      make_switch_row(
          ctx, "Show Weekday in Clock", "顶栏显示星期",
          "Include the day of the week in the top bar clock",
          "在顶栏时钟中显示星期几",
          "clock_show_weekday", ctx->config.clock_show_weekday));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(bar_group),
      make_switch_row(
          ctx, "Show Seconds in Clock", "时钟显示秒数",
          "Include seconds in the top bar clock",
          "在顶栏时钟中显示秒数",
          "clock_show_seconds", ctx->config.clock_show_seconds));

  // Top-bar custom date format preset + live-preview EntryRow
  {
    struct DatePreset {
      const char* fmt;
      const char* label_en;
      const char* label_zh;
    };
    static constexpr DatePreset kPresets[] = {
        {"", "GNOME Default", "GNOME 默认"},
        {"YYYY-MM-DD", "ISO (YYYY-MM-DD)", "年-月-日 (YYYY-MM-DD)"},
        {"YYYY/MM/DD", "Slash (YYYY/MM/DD)", "斜杠 (YYYY/MM/DD)"},
        {"MM-DD", "Month-Day (MM-DD)", "月-日 (MM-DD)"},
        {"YYYY\xE5\xB9\xB4M\xE6\x9C\x88" "D\xE6\x97\xA5", "Chinese Full (YYYY年M月D日)",
         "中文完整 (YYYY年M月D日)"},
        {"M\xE6\x9C\x88" "D\xE6\x97\xA5 ddd", "Date + Weekday (M月D日 ddd)",
         "月日+星期 (M月D日 ddd)"},
        {"__custom__", "Custom…", "自定义…"},
    };
    constexpr guint kCustomIdx =
        static_cast<guint>(sizeof(kPresets) / sizeof(kPresets[0]) - 1);

    GtkWidget* preset_row = adw_combo_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(preset_row), FALSE);
    adw_preferences_row_set_title(
        ADW_PREFERENCES_ROW(preset_row),
        ctx->tr("Top Bar Date Format", "顶栏日期格式"));
    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(preset_row),
        ctx->tr("Choose a preset or enter custom format tokens below",
                "选择预设格式或在下方自定义格式占位符"));
    GtkStringList* sl = gtk_string_list_new(nullptr);
    guint init_sel = kCustomIdx;
    for (guint i = 0; i <= kCustomIdx; ++i) {
      gtk_string_list_append(sl, ctx->tr(kPresets[i].label_en, kPresets[i].label_zh));
      if (i < kCustomIdx && ctx->config.clock_date_format == kPresets[i].fmt)
        init_sel = i;
    }
    adw_combo_row_set_model(ADW_COMBO_ROW(preset_row), G_LIST_MODEL(sl));
    g_object_unref(sl);

    GtkWidget* entry_row = adw_entry_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(entry_row), FALSE);
    adw_preferences_row_set_title(
        ADW_PREFERENCES_ROW(entry_row),
        ctx->tr("Custom Date Format (YYYY MM M DD D ddd dddd HH mm ss)",
                "自定义日期格式（支持 YYYY MM M DD D ddd dddd HH mm ss / %Y %m %d）"));
    adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(entry_row), TRUE);

    GtkWidget* preview_lbl = gtk_label_new("");
    gtk_widget_add_css_class(preview_lbl, "dim-label");
    gtk_widget_add_css_class(preview_lbl, "numeric");
    gtk_widget_set_valign(preview_lbl, GTK_ALIGN_CENTER);
    adw_entry_row_add_suffix(ADW_ENTRY_ROW(entry_row), preview_lbl);

    GtkWidget* reset_btn = gtk_button_new_from_icon_name("edit-clear-symbolic");
    gtk_widget_set_valign(reset_btn, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(reset_btn, "flat");
    gtk_widget_set_tooltip_text(
        reset_btn, ctx->tr("Reset to GNOME default", "恢复 GNOME 默认格式"));
    adw_entry_row_add_suffix(ADW_ENTRY_ROW(entry_row), reset_btn);

    struct DateFmtUi {
      SettingsContext* ctx = nullptr;
      GtkWidget* preset_row = nullptr;
      GtkWidget* entry_row = nullptr;
      GtkWidget* preview_lbl = nullptr;
      bool syncing = false;
    };
    auto* df_ui = new DateFmtUi{ctx, preset_row, entry_row, preview_lbl, false};

    auto refresh_preview = [](DateFmtUi* ui, const std::string& raw_fmt) {
      if (ui == nullptr || ui->preview_lbl == nullptr)
        return;
      GDateTime* now = g_date_time_new_now_local();
      ClockDateTimeParts parts{};
      if (now != nullptr) {
        parts.year = g_date_time_get_year(now);
        parts.month = g_date_time_get_month(now);
        parts.day = g_date_time_get_day_of_month(now);
        parts.weekday = g_date_time_get_day_of_week(now);
        parts.hour24 = g_date_time_get_hour(now);
        parts.minute = g_date_time_get_minute(now);
        parts.second = g_date_time_get_second(now);
        g_date_time_unref(now);
      }
      const bool use_24h = (ui->ctx->config.clock_format != "12h");
      const std::string sample = format_top_bar_clock_text(
          parts, raw_fmt, ui->ctx->config.clock_show_date,
          ui->ctx->config.clock_show_weekday, use_24h,
          ui->ctx->config.clock_show_seconds, ui->ctx->is_zh());
      gtk_label_set_text(GTK_LABEL(ui->preview_lbl), sample.c_str());
    };

    auto save_date_fmt = [](DateFmtUi* ui, const std::string& raw_fmt) {
      const std::string clean = sanitize_clock_date_format(raw_fmt);
      bool via_ipc = false;
      std::string err;
      const bool ok = apply_config_key(&ui->ctx->config, "clock_date_format",
                                       clean, &via_ipc, &err);
      if (ui->ctx->show_toast) {
        ui->ctx->show_toast(
            ok ? (via_ipc
                      ? ui->ctx->tr("Top bar date format updated",
                                    "顶栏日期格式已实时更新")
                      : ui->ctx->tr("Saved to config.json", "已保存到 config.json"))
               : ui->ctx->tr("Failed to save date format", "保存日期格式失败"));
      }
    };

    df_ui->syncing = true;
    adw_combo_row_set_selected(ADW_COMBO_ROW(preset_row), init_sel);
    gtk_editable_set_text(GTK_EDITABLE(entry_row),
                          ctx->config.clock_date_format.c_str());
    refresh_preview(df_ui, ctx->config.clock_date_format);
    df_ui->syncing = false;

    g_object_set_data_full(
        G_OBJECT(entry_row), "winome-datefmt-ui", df_ui,
        [](gpointer p) { delete static_cast<DateFmtUi*>(p); });

    g_signal_connect(
        preset_row, "notify::selected",
        G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer ud) {
          auto* ui = static_cast<DateFmtUi*>(ud);
          if (ui == nullptr || ui->syncing)
            return;
          const guint sel = adw_combo_row_get_selected(ADW_COMBO_ROW(obj));
          constexpr guint kCount =
              static_cast<guint>(sizeof(kPresets) / sizeof(kPresets[0]));
          if (sel >= kCount - 1) {
            gtk_widget_grab_focus(ui->entry_row);
            return;
          }
          const std::string chosen = kPresets[sel].fmt;
          ui->syncing = true;
          gtk_editable_set_text(GTK_EDITABLE(ui->entry_row), chosen.c_str());
          ui->syncing = false;
          // Refresh preview
          GDateTime* now = g_date_time_new_now_local();
          ClockDateTimeParts parts{};
          if (now != nullptr) {
            parts.year = g_date_time_get_year(now);
            parts.month = g_date_time_get_month(now);
            parts.day = g_date_time_get_day_of_month(now);
            parts.weekday = g_date_time_get_day_of_week(now);
            parts.hour24 = g_date_time_get_hour(now);
            parts.minute = g_date_time_get_minute(now);
            parts.second = g_date_time_get_second(now);
            g_date_time_unref(now);
          }
          const std::string sample = format_top_bar_clock_text(
              parts, chosen, ui->ctx->config.clock_show_date,
              ui->ctx->config.clock_show_weekday,
              ui->ctx->config.clock_format != "12h",
              ui->ctx->config.clock_show_seconds, ui->ctx->is_zh());
          gtk_label_set_text(GTK_LABEL(ui->preview_lbl), sample.c_str());
          bool via_ipc = false;
          std::string err;
          const bool ok = apply_config_key(
              &ui->ctx->config, "clock_date_format", chosen, &via_ipc, &err);
          if (ui->ctx->show_toast) {
            ui->ctx->show_toast(
                ok ? (via_ipc
                          ? ui->ctx->tr("Top bar date format updated",
                                        "顶栏日期格式已实时更新")
                          : ui->ctx->tr("Saved to config.json", "已保存到 config.json"))
                   : ui->ctx->tr("Failed to save date format", "保存日期格式失败"));
          }
        }),
        df_ui);

    g_signal_connect(
        entry_row, "changed",
        G_CALLBACK(+[](GtkEditable* ed, gpointer ud) {
          auto* ui = static_cast<DateFmtUi*>(ud);
          if (ui == nullptr || ui->syncing)
            return;
          const char* txt = gtk_editable_get_text(ed);
          const std::string val = txt != nullptr ? txt : "";
          GDateTime* now = g_date_time_new_now_local();
          ClockDateTimeParts parts{};
          if (now != nullptr) {
            parts.year = g_date_time_get_year(now);
            parts.month = g_date_time_get_month(now);
            parts.day = g_date_time_get_day_of_month(now);
            parts.weekday = g_date_time_get_day_of_week(now);
            parts.hour24 = g_date_time_get_hour(now);
            parts.minute = g_date_time_get_minute(now);
            parts.second = g_date_time_get_second(now);
            g_date_time_unref(now);
          }
          const std::string sample = format_top_bar_clock_text(
              parts, val, ui->ctx->config.clock_show_date,
              ui->ctx->config.clock_show_weekday,
              ui->ctx->config.clock_format != "12h",
              ui->ctx->config.clock_show_seconds, ui->ctx->is_zh());
          gtk_label_set_text(GTK_LABEL(ui->preview_lbl), sample.c_str());
        }),
        df_ui);

    g_signal_connect(
        entry_row, "apply",
        G_CALLBACK(+[](AdwEntryRow* row, gpointer ud) {
          auto* ui = static_cast<DateFmtUi*>(ud);
          if (ui == nullptr)
            return;
          const char* txt = gtk_editable_get_text(GTK_EDITABLE(row));
          const std::string clean =
              sanitize_clock_date_format(txt != nullptr ? txt : "");
          ui->syncing = true;
          gtk_editable_set_text(GTK_EDITABLE(row), clean.c_str());
          constexpr guint kCount =
              static_cast<guint>(sizeof(kPresets) / sizeof(kPresets[0]));
          guint matched = kCount - 1;
          for (guint i = 0; i < kCount - 1; ++i) {
            if (clean == kPresets[i].fmt) {
              matched = i;
              break;
            }
          }
          adw_combo_row_set_selected(ADW_COMBO_ROW(ui->preset_row), matched);
          ui->syncing = false;
          bool via_ipc = false;
          std::string err;
          const bool ok = apply_config_key(
              &ui->ctx->config, "clock_date_format", clean, &via_ipc, &err);
          if (ui->ctx->show_toast) {
            ui->ctx->show_toast(
                ok ? (via_ipc
                          ? ui->ctx->tr("Top bar date format updated",
                                        "顶栏日期格式已实时更新")
                          : ui->ctx->tr("Saved to config.json", "已保存到 config.json"))
                   : ui->ctx->tr("Failed to save date format", "保存日期格式失败"));
          }
        }),
        df_ui);

    g_signal_connect(
        reset_btn, "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer ud) {
          auto* ui = static_cast<DateFmtUi*>(ud);
          if (ui == nullptr)
            return;
          ui->syncing = true;
          gtk_editable_set_text(GTK_EDITABLE(ui->entry_row), "");
          adw_combo_row_set_selected(ADW_COMBO_ROW(ui->preset_row), 0);
          ui->syncing = false;
          GDateTime* now = g_date_time_new_now_local();
          ClockDateTimeParts parts{};
          if (now != nullptr) {
            parts.year = g_date_time_get_year(now);
            parts.month = g_date_time_get_month(now);
            parts.day = g_date_time_get_day_of_month(now);
            parts.weekday = g_date_time_get_day_of_week(now);
            parts.hour24 = g_date_time_get_hour(now);
            parts.minute = g_date_time_get_minute(now);
            parts.second = g_date_time_get_second(now);
            g_date_time_unref(now);
          }
          const std::string sample = format_top_bar_clock_text(
              parts, "", ui->ctx->config.clock_show_date,
              ui->ctx->config.clock_show_weekday,
              ui->ctx->config.clock_format != "12h",
              ui->ctx->config.clock_show_seconds, ui->ctx->is_zh());
          gtk_label_set_text(GTK_LABEL(ui->preview_lbl), sample.c_str());
          bool via_ipc = false;
          std::string err;
          const bool ok = apply_config_key(
              &ui->ctx->config, "clock_date_format", "", &via_ipc, &err);
          if (ui->ctx->show_toast) {
            ui->ctx->show_toast(
                ok ? ui->ctx->tr("Reset to GNOME default date format",
                                 "已恢复 GNOME 默认日期格式")
                   : ui->ctx->tr("Failed to reset date format", "重置日期格式失败"));
          }
        }),
        df_ui);
    (void)save_date_fmt;

    adw_preferences_group_add(ADW_PREFERENCES_GROUP(bar_group), preset_row);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(bar_group), entry_row);
  }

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

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(bar_group),
      make_switch_row(
          ctx, "Custom Win+X Power User Menu", "自定义 GNOME 风格 Win+X 快捷菜单",
          "Opt-in: show a WINOME quick system tools menu on Win+X instead of Windows default",
          "可选（默认关闭）：按 Win+X 时弹出 WINOME 系统工具菜单替代原生菜单",
          "custom_win_x_menu", ctx->config.custom_win_x_menu));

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

std::string format_current_language_summary(const SettingsContext* ctx) {
  if (ctx == nullptr)
    return "English";
  const std::string& raw = ctx->config.language;
  if (raw.empty() || raw == "auto") {
    const std::string sys = winome::i18n::detect_system_locale();
    const std::string sys_name = winome::i18n::locale_display_name(sys);
    return std::string(ctx->tr("Follow Windows", "跟随 Windows 系统")) +
           " (" + sys_name + ")";
  }
  return winome::i18n::locale_display_name(raw);
}

std::string to_lower_copy(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char ch : s)
    out.push_back(static_cast<char>(std::tolower(ch)));
  return out;
}

struct LanguageChooserState {
  SettingsContext* ctx = nullptr;
  AdwDialog* dialog = nullptr;
  GtkWidget* list_box = nullptr;
  GtkWidget* search_entry = nullptr;
  GtkWidget* select_btn = nullptr;
  std::string selected_value;
  std::string filter_query;
};

void populate_language_chooser_rows(LanguageChooserState* st) {
  if (st == nullptr || st->list_box == nullptr || st->ctx == nullptr)
    return;
  while (GtkWidget* child = gtk_widget_get_first_child(st->list_box))
    gtk_list_box_remove(GTK_LIST_BOX(st->list_box), child);

  const std::string q = to_lower_copy(st->filter_query);

  auto append_choice_row = [&](const std::string& value,
                               const std::string& title,
                               const std::string& subtitle,
                               const std::string& search_blob) {
    if (!q.empty() && to_lower_copy(search_blob).find(q) == std::string::npos)
      return;

    GtkWidget* row = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title.c_str());
    adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle.c_str());
    gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);

    GtkWidget* check = gtk_image_new_from_icon_name("object-select-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(check), 16);
    const bool is_sel = (st->selected_value == value);
    gtk_widget_set_opacity(check, is_sel ? 1.0 : 0.0);
    adw_action_row_add_suffix(ADW_ACTION_ROW(row), check);

    g_object_set_data_full(G_OBJECT(row), "lang-value", g_strdup(value.c_str()),
                           g_free);
    g_object_set_data(G_OBJECT(row), "lang-check", check);

    gtk_list_box_append(GTK_LIST_BOX(st->list_box), row);
  };

  // Top pinned GNOME-style "Follow Windows" option.
  const std::string sys_code = winome::i18n::detect_system_locale();
  const std::string sys_native = winome::i18n::locale_display_name(sys_code);
  const std::string auto_title =
      st->ctx->tr("Follow Windows", "跟随 Windows 系统");
  const std::string auto_sub = sys_native + " · " + sys_code;
  append_choice_row("auto", auto_title, auto_sub,
                    "auto follow windows system " + auto_title + " " +
                        sys_native + " " + sys_code);

  const auto locales = winome::i18n::list_available_locales();
  for (const auto& loc : locales) {
    std::string sub;
    if (!loc.english_name.empty() && loc.english_name != loc.native_name)
      sub = loc.english_name + " · " + loc.code;
    else
      sub = loc.code;
    if (loc.has_external) {
      sub += " · ";
      sub += st->ctx->tr("Custom Pack", "外部语言包");
    }
    const std::string blob =
        loc.code + " " + loc.native_name + " " + loc.english_name;
    append_choice_row(loc.code, loc.native_name, sub, blob);
  }
}

void update_language_chooser_checkmarks(LanguageChooserState* st) {
  if (st == nullptr || st->list_box == nullptr)
    return;
  for (GtkWidget* child = gtk_widget_get_first_child(st->list_box);
       child != nullptr; child = gtk_widget_get_next_sibling(child)) {
    const char* val = static_cast<const char*>(
        g_object_get_data(G_OBJECT(child), "lang-value"));
    auto* check = static_cast<GtkWidget*>(
        g_object_get_data(G_OBJECT(child), "lang-check"));
    if (val != nullptr && check != nullptr) {
      gtk_widget_set_opacity(check, (st->selected_value == val) ? 1.0 : 0.0);
    }
  }
}

void commit_language_chooser_selection(LanguageChooserState* st) {
  if (st == nullptr || st->ctx == nullptr)
    return;
  SettingsContext* ctx = st->ctx;
  const std::string chosen = st->selected_value;
  AdwDialog* dlg = st->dialog;

  bool via_ipc = false;
  std::string err;
  if (!apply_config_key(&ctx->config, "language", chosen, &via_ipc, &err)) {
    if (ctx->show_toast)
      ctx->show_toast(ctx->tr("Failed to save setting", "保存设置失败"));
    return;
  }

  // Close the dialog before rebuilding the underlying System panel.
  if (dlg != nullptr)
    adw_dialog_close(dlg);

  winome::i18n::reload_external_locales();
  winome::i18n::set_active_locale(ctx->config.language);
  if (ctx->sync_language)
    ctx->sync_language();
  if (ctx->show_toast) {
    ctx->show_toast(
        via_ipc ? ctx->tr("Applied to running WINOME Shell",
                          "已实时应用到 WINOME 桌面")
                : ctx->tr("Saved to config.json", "已保存到 config.json"));
  }
}

void open_language_chooser_dialog(SettingsContext* ctx, GtkWidget* anchor) {
  if (ctx == nullptr || anchor == nullptr)
    return;

  // Pick up any newly dropped external *.json language packs immediately.
  winome::i18n::reload_external_locales();

  GtkRoot* root = gtk_widget_get_root(anchor);
  GtkWidget* present_parent = root != nullptr ? GTK_WIDGET(root) : anchor;

  auto* st = new LanguageChooserState();
  st->ctx = ctx;
  const std::string& cur = ctx->config.language;
  if (cur.empty() || cur == "auto")
    st->selected_value = "auto";
  else
    st->selected_value = winome::i18n::normalize_locale_tag(cur);

  AdwDialog* dlg = adw_dialog_new();
  st->dialog = dlg;
  adw_dialog_set_title(dlg, ctx->tr("Select Language", "选择语言"));
  adw_dialog_set_content_width(dlg, 430);
  adw_dialog_set_content_height(dlg, 540);
  g_object_set_data_full(
      G_OBJECT(dlg), "lang-chooser-state", st,
      +[](gpointer p) { delete static_cast<LanguageChooserState*>(p); });

  GtkWidget* tv = adw_toolbar_view_new();

  // Top HeaderBar: Cancel | Select Language | Select (GNOME CcLanguageChooser)
  GtkWidget* hdr = adw_header_bar_new();
  adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(hdr), FALSE);
  adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(hdr), FALSE);
  adw_header_bar_set_title_widget(
      ADW_HEADER_BAR(hdr),
      adw_window_title_new(ctx->tr("Select Language", "选择语言"), nullptr));

  GtkWidget* cancel_btn =
      gtk_button_new_with_label(ctx->tr("Cancel", "取消"));
  g_signal_connect(
      cancel_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* s = static_cast<LanguageChooserState*>(ud);
        if (s != nullptr && s->dialog != nullptr)
          adw_dialog_close(s->dialog);
      }),
      st);
  adw_header_bar_pack_start(ADW_HEADER_BAR(hdr), cancel_btn);

  GtkWidget* select_btn =
      gtk_button_new_with_label(ctx->tr("Select", "选择"));
  gtk_widget_add_css_class(select_btn, "suggested-action");
  st->select_btn = select_btn;
  g_signal_connect(
      select_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        commit_language_chooser_selection(
            static_cast<LanguageChooserState*>(ud));
      }),
      st);
  adw_header_bar_pack_end(ADW_HEADER_BAR(hdr), select_btn);
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(tv), hdr);

  // Search box directly below the header bar.
  GtkWidget* search_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_margin_start(search_box, 14);
  gtk_widget_set_margin_end(search_box, 14);
  gtk_widget_set_margin_top(search_box, 4);
  gtk_widget_set_margin_bottom(search_box, 8);
  GtkWidget* search = gtk_search_entry_new();
  gtk_widget_set_hexpand(search, TRUE);
  gtk_search_entry_set_placeholder_text(
      GTK_SEARCH_ENTRY(search),
      ctx->tr("Search languages…", "搜索语言或代码…"));
  st->search_entry = search;
  g_signal_connect(
      search, "search-changed",
      G_CALLBACK(+[](GtkSearchEntry* e, gpointer ud) {
        auto* s = static_cast<LanguageChooserState*>(ud);
        if (s == nullptr)
          return;
        const char* txt = gtk_editable_get_text(GTK_EDITABLE(e));
        s->filter_query = txt != nullptr ? txt : "";
        populate_language_chooser_rows(s);
      }),
      st);
  gtk_box_append(GTK_BOX(search_box), search);
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(tv), search_box);

  // Scrollable boxed-list of languages.
  GtkWidget* sw = gtk_scrolled_window_new();
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sw),
                                 GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_widget_set_vexpand(sw, TRUE);
  winome::configure_touch_scrolled_window(sw, 0);

  GtkWidget* list_box = gtk_list_box_new();
  gtk_list_box_set_selection_mode(GTK_LIST_BOX(list_box), GTK_SELECTION_NONE);
  gtk_widget_add_css_class(list_box, "boxed-list");
  gtk_widget_set_margin_start(list_box, 14);
  gtk_widget_set_margin_end(list_box, 14);
  gtk_widget_set_margin_top(list_box, 4);
  gtk_widget_set_margin_bottom(list_box, 12);
  gtk_widget_set_valign(list_box, GTK_ALIGN_START);
  st->list_box = list_box;

  g_signal_connect(
      list_box, "row-activated",
      G_CALLBACK(+[](GtkListBox*, GtkListBoxRow* row, gpointer ud) {
        auto* s = static_cast<LanguageChooserState*>(ud);
        if (s == nullptr || row == nullptr)
          return;
        const char* val = static_cast<const char*>(
            g_object_get_data(G_OBJECT(row), "lang-value"));
        if (val == nullptr)
          return;
        const bool already_selected = (s->selected_value == val);
        s->selected_value = val;
        update_language_chooser_checkmarks(s);
        if (already_selected)
          commit_language_chooser_selection(s);
      }),
      st);

  populate_language_chooser_rows(st);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sw), list_box);
  adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(tv), sw);

  // Bottom bar: Open Locales Folder + Hot-Reload Language Packs.
  GtkWidget* footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_margin_start(footer, 12);
  gtk_widget_set_margin_end(footer, 12);
  gtk_widget_set_margin_top(footer, 8);
  gtk_widget_set_margin_bottom(footer, 10);

  GtkWidget* open_dir_btn = gtk_button_new();
  gtk_widget_add_css_class(open_dir_btn, "flat");
  GtkWidget* open_dir_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_box_append(GTK_BOX(open_dir_box),
                 gtk_image_new_from_icon_name("folder-open-symbolic"));
  gtk_box_append(GTK_BOX(open_dir_box),
                 gtk_label_new(ctx->tr("Locales Folder", "语言文件目录")));
  gtk_button_set_child(GTK_BUTTON(open_dir_btn), open_dir_box);
  g_signal_connect(
      open_dir_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer) {
        const std::wstring dir = winome::i18n::user_locales_dir(true);
        if (!dir.empty()) {
          ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr,
                        SW_SHOWNORMAL);
        }
      }),
      nullptr);
  gtk_box_append(GTK_BOX(footer), open_dir_btn);

  GtkWidget* spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_hexpand(spacer, TRUE);
  gtk_box_append(GTK_BOX(footer), spacer);

  GtkWidget* reload_btn = gtk_button_new();
  gtk_widget_add_css_class(reload_btn, "flat");
  GtkWidget* reload_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_box_append(GTK_BOX(reload_box),
                 gtk_image_new_from_icon_name("view-refresh-symbolic"));
  gtk_box_append(GTK_BOX(reload_box),
                 gtk_label_new(ctx->tr("Reload Packs", "热重载语言包")));
  gtk_button_set_child(GTK_BUTTON(reload_btn), reload_box);
  g_signal_connect(
      reload_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer ud) {
        auto* s = static_cast<LanguageChooserState*>(ud);
        if (s == nullptr || s->ctx == nullptr)
          return;
        const size_t n = winome::i18n::reload_external_locales();
        (void)request_shell_locales_reload();
        populate_language_chooser_rows(s);
        if (s->ctx->sync_language)
          s->ctx->sync_language();
        if (s->ctx->show_toast) {
          char msg[128];
          if (s->ctx->is_zh()) {
            std::snprintf(msg, sizeof(msg), "已热重载 %zu 个外部语言包", n);
          } else {
            std::snprintf(msg, sizeof(msg),
                          "Reloaded %zu external language pack(s)", n);
          }
          s->ctx->show_toast(msg);
        }
      }),
      st);
  gtk_box_append(GTK_BOX(footer), reload_btn);

  adw_toolbar_view_add_bottom_bar(ADW_TOOLBAR_VIEW(tv), footer);
  adw_dialog_set_child(dlg, tv);
  adw_dialog_present(dlg, present_parent);
}

GtkWidget* create_system_panel(SettingsContext* ctx) {
  GtkWidget* page = adw_preferences_page_new();
  adw_preferences_page_set_title(ADW_PREFERENCES_PAGE(page),
                                 ctx->tr("System", "系统"));
  adw_preferences_page_set_icon_name(ADW_PREFERENCES_PAGE(page),
                                     "preferences-system-symbolic");

  // Group 1: Region & Language (GNOME Control Center CcLanguageChooser style)
  GtkWidget* lang_group = adw_preferences_group_new();
  adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(lang_group),
                                  ctx->tr("Region & Language", "区域与语言"));

  GtkWidget* lang_row = adw_action_row_new();
  adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(lang_row), FALSE);
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(lang_row),
                                ctx->tr("Language", "语言"));
  adw_action_row_set_subtitle(
      ADW_ACTION_ROW(lang_row),
      ctx->tr("Interface language for WINOME Shell and Settings",
              "选择 WINOME 桌面与设置的界面显示语言"));
  gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(lang_row), TRUE);

  const std::string cur_lang_label = format_current_language_summary(ctx);
  GtkWidget* lang_val = gtk_label_new(cur_lang_label.c_str());
  gtk_widget_add_css_class(lang_val, "dim-label");
  gtk_widget_set_valign(lang_val, GTK_ALIGN_CENTER);
  adw_action_row_add_suffix(ADW_ACTION_ROW(lang_row), lang_val);

  GtkWidget* lang_arrow = gtk_image_new_from_icon_name("go-next-symbolic");
  gtk_widget_add_css_class(lang_arrow, "dim-label");
  gtk_widget_set_valign(lang_arrow, GTK_ALIGN_CENTER);
  adw_action_row_add_suffix(ADW_ACTION_ROW(lang_row), lang_arrow);

  g_signal_connect(
      lang_row, "activated",
      G_CALLBACK(+[](AdwActionRow* row, gpointer ud) {
        open_language_chooser_dialog(static_cast<SettingsContext*>(ud),
                                     GTK_WIDGET(row));
      }),
      ctx);
  adw_preferences_group_add(ADW_PREFERENCES_GROUP(lang_group), lang_row);

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(lang_group),
      make_switch_row(
          ctx, "Auto-Sync System Time", "自动校准系统时间",
          "Automatically run Windows NTP sync (w32tm /resync /nowait) on startup and wake from sleep",
          "在启动或休眠唤醒后自动调用 Windows 网络校时服务（默认关闭）",
          "auto_time_sync", ctx->config.auto_time_sync));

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

  const std::string ipc_err = shell_ipc_last_error();
  const bool ipc_access_denied =
      (ipc_err.find("gle=5") != std::string::npos);
  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(svc_group),
      make_info_row(
          ctx, "WINOME Shell IPC", "WINOME 桌面 IPC",
          ctx->shell_online
              ? ctx->tr("Connected (\\\\.\\pipe\\WINOME_Shell_IPC)",
                        "已连接 (\\\\.\\pipe\\WINOME_Shell_IPC)")
              : (ipc_access_denied
                     ? ctx->tr("Access denied (gle=5 — executable folder has Low Integrity Level; move to a normal folder or set Medium IL)",
                               "访问被拒绝（gle=5 — 程序目录带有 Low 完整性标签导致降级；请移至普通目录或恢复 Medium 标签）")
                     : ctx->tr("Standalone mode (winome.exe not running; editing config.json directly)",
                               "独立模式（winome.exe 未运行，直接读写 config.json）"))));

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
          ctx, "Auto-Elevate Shell on Startup", "启动时自动请求管理员权限",
          "Needed for managing elevated application windows (takes effect next restart)",
          "用于管理以管理员身份运行的第三方应用窗口（下次重启后生效）",
          "auto_elevate", ctx->config.auto_elevate));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(svc_group),
      make_switch_row(
          ctx, "Launch Apps at Standard User Privilege (De-elevate)",
          "以标准用户权限启动应用（自动降权，推荐）",
          "When WINOME runs elevated, launch apps via Explorer IShellDispatch2 at Medium IL so drag-and-drop and sandboxes work normally",
          "当 WINOME 以管理员身份运行时，通过 Explorer IShellDispatch2 以标准权限启动应用，避免拖放失效与浏览器沙盒警告",
          "deelevate_launched_apps", ctx->config.deelevate_launched_apps));

  adw_preferences_group_add(
      ADW_PREFERENCES_GROUP(svc_group),
      make_switch_row(
          ctx, "Developer Mode", "开发者模式",
          "Enable Looking Glass, Alt+F2 developer commands and diagnostics tools",
          "启用 Looking Glass、Alt+F2 开发者指令与扩展诊断工具",
          "developer_mode", ctx->config.developer_mode));

  // Diagnostics quick actions row (parity with legacy Settings diagnostics tab)
  {
    GtkWidget* export_row = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(export_row), FALSE);
    adw_preferences_row_set_title(
        ADW_PREFERENCES_ROW(export_row),
        ctx->tr("Troubleshooting Bundle (.zip)", "一键导出排障信息压缩包"));
    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(export_row),
        ctx->tr("Package logs, crash dumps, config.json, workers and live telemetry onto Desktop",
                "将日志、崩溃转储、配置、Worker 状态与实时遥测打包为 .zip 到桌面并定位"));
    adw_action_row_add_prefix(
        ADW_ACTION_ROW(export_row),
        gtk_image_new_from_icon_name("document-save-symbolic"));
    GtkWidget* export_btn = gtk_button_new_with_label(
        ctx->tr("Export .zip", "一键导出排障包"));
    gtk_widget_set_valign(export_btn, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(export_btn, "suggested-action");

    struct ExportRowCtx {
      SettingsContext* ctx = nullptr;
      GtkWidget* row = nullptr;
      GtkWidget* btn = nullptr;
    };
    auto* ectx = new ExportRowCtx{ctx, export_row, export_btn};
    g_object_set_data_full(
        G_OBJECT(export_btn), "export-row-ctx", ectx,
        +[](gpointer p) { delete static_cast<ExportRowCtx*>(p); });

    g_signal_connect(
        export_btn, "clicked",
        G_CALLBACK(+[](GtkButton* btn, gpointer ud) {
          auto* ec = static_cast<ExportRowCtx*>(ud);
          if (ec == nullptr || ec->ctx == nullptr)
            return;
          gtk_widget_set_sensitive(GTK_WIDGET(btn), FALSE);
          adw_action_row_set_subtitle(
              ADW_ACTION_ROW(ec->row),
              ec->ctx->tr("Exporting diagnostics bundle…",
                          "正在打包导出排障信息…"));

          struct DonePayload {
            SettingsContext* ctx = nullptr;
            GtkWidget* row = nullptr;
            GtkWidget* btn = nullptr;
            DiagnosticsExportUiSummary res;
          };
          GtkWidget* row_ref = GTK_WIDGET(g_object_ref(G_OBJECT(ec->row)));
          GtkWidget* btn_ref = GTK_WIDGET(g_object_ref(G_OBJECT(ec->btn)));
          SettingsContext* sctx = ec->ctx;

          std::thread([sctx, row_ref, btn_ref]() {
            DiagnosticsExportUiSummary res = request_diagnostics_bundle_export();
            auto* payload = new DonePayload{sctx, row_ref, btn_ref, std::move(res)};
            g_idle_add(
                +[](gpointer p) -> gboolean {
                  auto* dp = static_cast<DonePayload*>(p);
                  if (dp->btn != nullptr && GTK_IS_WIDGET(dp->btn))
                    gtk_widget_set_sensitive(dp->btn, TRUE);
                  if (dp->res.ok) {
                    char sz_buf[64];
                    if (dp->res.compressed_bytes >= 1024ULL * 1024ULL) {
                      std::snprintf(sz_buf, sizeof(sz_buf), "%.1f MiB",
                                    static_cast<double>(dp->res.compressed_bytes) /
                                        (1024.0 * 1024.0));
                    } else {
                      std::snprintf(sz_buf, sizeof(sz_buf), "%.1f KiB",
                                    static_cast<double>(dp->res.compressed_bytes) /
                                        1024.0);
                    }
                    std::string msg =
                        std::string(dp->ctx->tr("Exported ", "已导出 ")) +
                        std::to_string(dp->res.file_count) +
                        dp->ctx->tr(" files (", " 个文件（") + sz_buf +
                        dp->ctx->tr("): ", "）：") + dp->res.zip_path_utf8;
                    if (dp->row != nullptr && ADW_IS_ACTION_ROW(dp->row)) {
                      adw_action_row_set_subtitle(ADW_ACTION_ROW(dp->row),
                                                  msg.c_str());
                    }
                    if (dp->ctx != nullptr && dp->ctx->show_toast) {
                      dp->ctx->show_toast(
                          dp->ctx->tr("Diagnostics bundle exported to Desktop",
                                      "排障包已导出到桌面并在资源管理器中定位"));
                    }
                  } else {
                    std::string err_msg =
                        std::string(dp->ctx->tr("Export failed: ", "导出失败：")) +
                        (dp->res.error.empty() ? "unknown error" : dp->res.error);
                    if (dp->row != nullptr && ADW_IS_ACTION_ROW(dp->row)) {
                      adw_action_row_set_subtitle(ADW_ACTION_ROW(dp->row),
                                                  err_msg.c_str());
                    }
                    if (dp->ctx != nullptr && dp->ctx->show_toast)
                      dp->ctx->show_toast(err_msg);
                  }
                  if (dp->row != nullptr)
                    g_object_unref(dp->row);
                  if (dp->btn != nullptr)
                    g_object_unref(dp->btn);
                  delete dp;
                  return G_SOURCE_REMOVE;
                },
                payload);
          }).detach();
        }),
        ectx);
    adw_action_row_add_suffix(ADW_ACTION_ROW(export_row), export_btn);
    adw_action_row_set_activatable_widget(ADW_ACTION_ROW(export_row), export_btn);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(svc_group), export_row);

    GtkWidget* logs_row = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(logs_row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(logs_row),
                                  ctx->tr("Logs & Crash Dumps Folder", "日志与崩溃转储目录"));
    adw_action_row_set_subtitle(ADW_ACTION_ROW(logs_row), "%LOCALAPPDATA%\\WINOME");
    adw_action_row_add_prefix(ADW_ACTION_ROW(logs_row),
                              gtk_image_new_from_icon_name("folder-open-symbolic"));
    GtkWidget* open_logs_btn = gtk_button_new_with_label(ctx->tr("Open", "打开"));
    gtk_widget_set_valign(open_logs_btn, GTK_ALIGN_CENTER);
    g_signal_connect(
        open_logs_btn, "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer) {
          wchar_t local_app[MAX_PATH] = {};
          const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, MAX_PATH);
          if (len > 0 && len < MAX_PATH) {
            std::wstring dir = std::wstring(local_app, len) + L"\\WINOME";
            ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
          }
        }),
        nullptr);
    adw_action_row_add_suffix(ADW_ACTION_ROW(logs_row), open_logs_btn);
    adw_action_row_set_activatable_widget(ADW_ACTION_ROW(logs_row), open_logs_btn);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(svc_group), logs_row);

    GtkWidget* reload_row = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(reload_row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(reload_row),
                                  ctx->tr("Reload Shell Theme & Styles", "重载桌面主题与样式"));
    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(reload_row),
        ctx->tr("Re-apply GNOME Shell CSS and Windows accent colors live",
                "即时重新加载 GNOME Shell 样式表与 Windows 强调色"));
    adw_action_row_add_prefix(ADW_ACTION_ROW(reload_row),
                              gtk_image_new_from_icon_name("view-refresh-symbolic"));
    GtkWidget* reload_btn = gtk_button_new_with_label(ctx->tr("Reload", "重载"));
    gtk_widget_set_valign(reload_btn, GTK_ALIGN_CENTER);
    g_signal_connect(
        reload_btn, "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer ud) {
          auto* c = static_cast<SettingsContext*>(ud);
          const bool ok = request_shell_theme_reload();
          if (c != nullptr && c->sync_theme)
            c->sync_theme();
          if (c != nullptr && c->show_toast) {
            c->show_toast(ok ? c->tr("Shell theme reloaded", "桌面主题已重载")
                             : c->tr("WINOME Shell is offline", "WINOME 桌面未运行"));
          }
        }),
        ctx);
    adw_action_row_add_suffix(ADW_ACTION_ROW(reload_row), reload_btn);
    adw_action_row_set_activatable_widget(ADW_ACTION_ROW(reload_row), reload_btn);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(svc_group), reload_row);

    GtkWidget* lg_row = adw_action_row_new();
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(lg_row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(lg_row),
                                  ctx->tr("Looking Glass Inspector", "Looking Glass 诊断控制台"));
    adw_action_row_set_subtitle(
        ADW_ACTION_ROW(lg_row),
        ctx->tr("Inspect live logs, workers, plugins and shell internals (requires Developer Mode)",
                "查看实时日志、Worker 状态、插件与桌面内部状态（需开启开发者模式）"));
    adw_action_row_add_prefix(ADW_ACTION_ROW(lg_row),
                              gtk_image_new_from_icon_name("utilities-terminal-symbolic"));
    GtkWidget* lg_btn = gtk_button_new_with_label(ctx->tr("Open", "打开"));
    gtk_widget_set_valign(lg_btn, GTK_ALIGN_CENTER);
    g_signal_connect(
        lg_btn, "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer ud) {
          auto* c = static_cast<SettingsContext*>(ud);
          const bool ok = request_shell_looking_glass_open();
          if (c != nullptr && c->show_toast && !ok) {
            c->show_toast(c->tr("Enable Developer Mode first (or start WINOME Shell)",
                                "请先启用开发者模式并确保 WINOME 桌面正在运行"));
          }
        }),
        ctx);
    adw_action_row_add_suffix(ADW_ACTION_ROW(lg_row), lg_btn);
    adw_action_row_set_activatable_widget(ADW_ACTION_ROW(lg_row), lg_btn);
    adw_preferences_group_add(ADW_PREFERENCES_GROUP(svc_group), lg_row);
  }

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
       "ms-settings:network-wifi", PanelSection::Connectivity, true,
       &create_wifi_panel},
      {"bluetooth", "Bluetooth", "蓝牙",
       "bluetooth-active-symbolic", "bluetooth bt audio devices 蓝牙 设备",
       "ms-settings:bluetooth", PanelSection::Connectivity, true,
       &create_bluetooth_panel},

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
       "ms-settings:notifications", PanelSection::Personalization, true,
       &create_notifications_panel},
      {"extensions", "Extensions", "扩展",
       "application-x-addon-symbolic",
       "extensions plugins addons slots 扩展 插件 扩展槽",
       "", PanelSection::Personalization, true, &create_extensions_panel},

      // Hardware
      {"display", "Displays", "显示器",
       "preferences-desktop-display-symbolic",
       "display monitor resolution scale refresh night light cast mpo overlay flicker 显示器 分辨率 缩放 刷新率 夜灯 投放 闪烁 叠加平面",
       "ms-settings:display", PanelSection::Hardware, true,
       &create_display_panel},
      {"sound", "Sound", "声音",
       "audio-volume-high-symbolic",
       "sound audio volume speaker microphone output input 声音 音量 扬声器 麦克风",
       "ms-settings:sound", PanelSection::Hardware, true,
       &create_sound_panel},
      {"power", "Power", "电源",
       "battery-good-symbolic",
       "power battery sleep hibernate shutdown performance 电源 电池 睡眠 休眠 性能",
       "ms-settings:powersleep", PanelSection::Hardware, true,
       &create_power_panel},
      {"keyboard", "Keyboard", "键盘与输入法",
       "input-keyboard-symbolic",
       "keyboard ime input method shortcuts layout 键盘 输入法 快捷键 布局",
       "ms-settings:typing", PanelSection::Hardware, true,
       &create_keyboard_panel},
      {"mouse", "Mouse & Touchpad", "鼠标与触控",
       "input-mouse-symbolic",
       "mouse touchpad touchscreen gestures scroll pointer 鼠标 触控板 触摸屏 手势",
       "ms-settings:mousetouchpad", PanelSection::Hardware, true,
       &create_mouse_panel},
      {"printers", "Printers", "打印机",
       "printer-symbolic", "printer scanner 打印机 扫描",
       "ms-settings:printers", PanelSection::Hardware, true,
       &create_printers_panel},

      // System
      {"applications", "Apps", "应用",
       "view-app-grid-symbolic", "apps applications default programs 应用 默认程序",
       "ms-settings:appsfeatures", PanelSection::System, true,
       &create_applications_panel},
      {"privacy", "Privacy & Security", "隐私与安全",
       "preferences-system-privacy-symbolic", "privacy security permissions game anticheat 隐私 安全 权限 游戏 反作弊",
       "ms-settings:privacy", PanelSection::System, true,
       &create_privacy_panel},
      {"universal-access", "Accessibility", "辅助功能",
       "preferences-desktop-accessibility-symbolic", "accessibility high contrast zoom motion 辅助功能 无障碍 动画",
       "ms-settings:easeofaccess", PanelSection::System, true,
       &create_accessibility_panel},
      {"system", "System", "系统",
       "preferences-system-symbolic",
       "system about diagnostics export bundle zip language region datetime version license 系统 关于 诊断 排障 排障包 导出 语言 时间 版本 协议",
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
  GtkWidget* widget = (desc.create_widget != nullptr)
                          ? desc.create_widget(ctx)
                          : create_bridge_panel(desc, ctx);
  if (widget != nullptr && ADW_IS_PREFERENCES_PAGE(widget) && ctx != nullptr &&
      ctx->shell_online) {
    if (!ctx->plugin_slots_loaded) {
      std::vector<PluginUiSlotSpec> fetched;
      if (query_plugin_ui_slots(&fetched)) {
        ctx->cached_plugin_slots = std::move(fetched);
        ctx->plugin_slots_loaded = true;
      }
    }
    if (!ctx->cached_plugin_slots.empty()) {
      auto emit_cb = [ctx](const std::string& pid, const std::string& slot,
                           const std::string& wid, const std::string& ev,
                           const std::string& val_json) {
        const bool ok = send_plugin_ui_event(pid, slot, wid, ev, val_json);
        if (!ok && ctx->show_toast) {
          ctx->show_toast(ctx->tr("Extension is not running", "扩展当前未运行"));
        }
      };
      append_plugin_groups_for_panel(ADW_PREFERENCES_PAGE(widget), desc.id,
                                     ctx->cached_plugin_slots, emit_cb);
      if (desc.id == "multitasking") {
        append_plugin_groups_for_panel(ADW_PREFERENCES_PAGE(widget), "desktop",
                                       ctx->cached_plugin_slots, emit_cb);
      }
    }
  }
  return widget;
}

}  // namespace winome::settings
