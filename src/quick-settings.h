// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// GNOME-style Quick Settings panel (matches quickSettings.js structure).

#pragma once

#include <gtk/gtk.h>

#ifdef __cplusplus
#include <cctype>
#include <cstring>
#include <string>

namespace winome {

// Returns true iff @version is a local/CI timestamp build version
// (YYYYMMDD-HHMMSS or YYYYMMDD.HHMMSS, matching tools/dev-hotswap.py).
// Formal tagged releases (e.g. "0.6.3", "1.0.0-rc1") return false.
inline bool is_timestamp_build_version(const char* version) {
  if (version == nullptr)
    return false;
  const char* b = version;
  while (*b != '\0' && std::isspace(static_cast<unsigned char>(*b)))
    ++b;
  const char* e = b + std::strlen(b);
  while (e > b && std::isspace(static_cast<unsigned char>(e[-1])))
    --e;
  if (static_cast<size_t>(e - b) != 15)
    return false;
  for (int i = 0; i < 8; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(b[i])))
      return false;
  }
  if (b[8] != '-' && b[8] != '.')
    return false;
  for (int i = 9; i < 15; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(b[i])))
      return false;
  }
  return true;
}

// Infer build.sh scheme ("release", "debug", or "test") from the running
// executable path.
inline std::string infer_dev_build_scheme_from_path(
    const std::wstring& exe_path) {
  std::wstring lo;
  lo.reserve(exe_path.size());
  for (wchar_t ch : exe_path) {
    if (ch == L'/')
      lo.push_back(L'\\');
    else if (ch >= L'A' && ch <= L'Z')
      lo.push_back(static_cast<wchar_t>(ch - L'A' + L'a'));
    else
      lo.push_back(ch);
  }
  if (lo.find(L"\\build-release\\") != std::wstring::npos ||
      lo.find(L"\\dist\\") != std::wstring::npos) {
    return "release";
  }
  if (lo.find(L"\\build-debug\\") != std::wstring::npos)
    return "debug";
  return "test";
}

// Convert a Windows absolute path (e.g. "E:\\GTK of Windows GNOME") into an
// MSYS2 POSIX path ("/e/GTK of Windows GNOME").
inline std::wstring win_path_to_msys_posix(const std::wstring& win_path) {
  if (win_path.empty())
    return {};
  std::wstring out;
  out.reserve(win_path.size() + 2);
  size_t i = 0;
  if (win_path.size() >= 2 &&
      ((win_path[0] >= L'A' && win_path[0] <= L'Z') ||
       (win_path[0] >= L'a' && win_path[0] <= L'z')) &&
      win_path[1] == L':') {
    wchar_t drv = win_path[0];
    if (drv >= L'A' && drv <= L'Z')
      drv = static_cast<wchar_t>(drv - L'A' + L'a');
    out.push_back(L'/');
    out.push_back(drv);
    i = 2;
  }
  for (; i < win_path.size(); ++i) {
    out.push_back(win_path[i] == L'\\' ? L'/' : win_path[i]);
  }
  return out;
}

}  // namespace winome
#endif

// Callback for a secondary-menu item. @user_data is the pointer handed to
// winome_menu_toggle_new_menu().
typedef void (*WinomeMenuItemCallback) (gpointer user_data);

// A single row of a secondary menu (QuickToggleMenu in quickSettings.js).
typedef struct {
  const char              *label;     // item text
  const char              *icon_name; // optional 16px leading icon, may be NULL
  gboolean                 checked;   // draw the active-item ornament
  WinomeMenuItemCallback  callback;  // run on activation, may be NULL
  gpointer                 user_data; // passed to @callback
} WinomeMenuEntry;

// Create the Quick Settings popover widget (the panel that opens when the
// status area button is clicked). Contains Wi-Fi/Bluetooth toggles, volume and
// brightness sliders, and the system item (battery + screenshot/settings/
// lock/power buttons).
GtkWidget *winome_quick_settings_new (void);

// Create the calendar/date popover widget (opens when the clock is clicked).
GtkWidget *winome_calendar_new (void);
void winome_calendar_refresh (GtkWidget *calendar);
void winome_calendar_reset_to_today (GtkWidget *calendar);

// Refresh battery percentage and volume state in the quick settings.
void winome_quick_settings_refresh (GtkWidget *quick_settings);

// Refresh all live Quick Settings panel instances (e.g. on external theme change).
void winome_quick_settings_refresh_all (void);

// Invalidate cached Quick Settings slider/theme metrics so dynamic accent or
// theme reloads take effect immediately.
void winome_quick_settings_invalidate_theme_cache (void);

// If Quick Settings currently has an inline accordion menu drawer open,
// close it (animated when @animate is TRUE) and return TRUE; otherwise return
// FALSE. Safe to call with any widget.
gboolean winome_quick_settings_close_menu (GtkWidget *quick_settings,
                                           gboolean animate);

// Build a secondary menu popup for a `.quick-toggle-menu-button` arrow, from
// @n_entries rows of @entries. The returned widget is the themed popup content
// (.quick-toggle-menu > .popup-menu-box > .popup-menu-item); it is not a
// window — the caller anchors it in a toplevel and positions it under the
// arrow. Free with g_object_unref when done.
//
// When @header_icon is non-NULL the menu gets QuickToggleMenu's header (see
// QuickToggleMenu._init in quickSettings.js:389): a circular icon badge, a
// title and an optional subtitle, above the rows. Upstream calls setHeader()
// when a submenu has a summary to show; pass NULL for menus that do not.
GtkWidget *winome_quick_menu_new_full (const WinomeMenuEntry *entries,
                                       guint n_entries,
                                       const char *header_icon,
                                       const char *header_title,
                                       const char *header_subtitle,
                                       gboolean header_active);

GtkWidget *winome_quick_menu_new (const WinomeMenuEntry *entries,
                                  guint n_entries);

// Declarative QuickSettings plugin toggles.
typedef void (*WinomePluginQuickToggleCb) (const char *plugin_id,
                                             const char *slot,
                                             gboolean active);
void winome_quick_settings_set_plugin_toggle_cb (WinomePluginQuickToggleCb cb);
void winome_quick_settings_plugin_upsert (const char *key,
                                          const char *plugin_id,
                                          const char *slot,
                                          const char *icon_name,
                                          const char *title,
                                          const char *subtitle,
                                          gboolean active);
void winome_quick_settings_plugin_remove (const char *key);
void winome_quick_settings_refresh_ui_slots (void);
void winome_calendar_refresh_ui_slots (void);
