// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shared declarative GNOME / Adwaita plugin UI schema and canonical extension
// slot definitions (P5-3 & P5-4). Zero GTK/GLib/Adwaita dependencies so it can
// be linked cleanly by winome.exe, winome-settings.exe, and winome-tests.exe.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace winome {

enum class PluginWidgetType {
  Unknown = 0,
  ActionRow,
  SwitchRow,
  ComboRow,
  SliderRow,
  EntryRow,
  ExpanderRow,
  PreferencesGroup,
  Button,
  IconButton,
  MenuButton,
  ProgressBar,
  LevelBar,
  Badge,
  StatusCard,
  Label,
  Separator,
};

struct PluginWidgetSpec {
  std::string id;
  PluginWidgetType type = PluginWidgetType::Unknown;
  std::string title;
  std::string subtitle;
  std::string icon;
  std::string text;
  std::string tooltip;
  std::string placeholder;
  std::string badge_text;
  std::string css_class;
  bool value_bool = false;
  double value_num = 0.0;
  double min_val = 0.0;
  double max_val = 100.0;
  double step = 1.0;
  std::string value_str;
  std::vector<std::string> options;
  std::vector<std::string> option_ids;
  int selected_index = 0;
  bool enabled = true;
  bool activatable = false;
  std::vector<PluginWidgetSpec> children;
};

struct PluginUiSlotSpec {
  std::string key;        // "<plugin_id>:<slot>:<item_id>"
  std::string plugin_id;
  std::string slot;       // canonical slot name (e.g. "topbar.left", "settings.group:desktop")
  std::string item_id;
  int order = 0;
  std::string title;      // used by settings.panel / settings.group / headers
  std::string icon;       // used by settings.panel / section headers
  std::vector<PluginWidgetSpec> widgets;
};

struct PluginSearchItemSpec {
  std::string plugin_id;
  std::string item_id;
  std::string title;
  std::string subtitle;
  std::string icon;
  std::string keywords;
  int priority = 0;
};

struct PluginContextActionSpec {
  std::string plugin_id;
  std::string slot;       // "dash.context_menu" or "app_grid.context_menu"
  std::string action_id;
  std::string title;
  std::string icon;
  std::string app_filter; // optional substring match on app name/id; empty = all apps
};

struct PluginDialogSpec {
  std::string plugin_id;
  std::string dialog_id;
  std::string title;
  std::string body;
  std::string confirm_label;
  std::string cancel_label;
  bool destructive = false;
  std::vector<PluginWidgetSpec> widgets;
};

// Canonical widget type string conversion.
const char* plugin_widget_type_name(PluginWidgetType type);
PluginWidgetType parse_plugin_widget_type(const std::string& name);

// Canonical extension slot validation & capability lookup.
// Valid slots:
//   topbar.left, topbar.center, topbar.right
//   quick_settings.header, quick_settings.toggles, quick_settings.sliders,
//   quick_settings.footer, quick_settings.menu:<toggle_slot>
//   calendar.sidebar, calendar.events, calendar.notifications_header
//   overview.search, overview.window_menu
//   dash.context_menu, app_grid.context_menu
//   tray.popover_header, tray.popover_footer
//   winx.menu, run.providers, background_apps.actions
//   settings.panel, settings.prefs, settings.group:<panel_id>
bool is_valid_plugin_slot(const std::string& slot);

// Returns the required manifest capability for a slot (or legacy capability alias).
// Note: plugins with "ui.slots" are allowed on all declarative UI slots; specific
// surface capabilities ("topbar", "quicksettings", "calendar", "search",
// "context_menu", "tray", "settings") also authorize their respective slots.
std::string required_capability_for_slot(const std::string& slot);

// Builds a stable composite key "<plugin_id>:<slot>:<item_id>".
std::string make_plugin_ui_slot_key(const std::string& plugin_id,
                                    const std::string& slot,
                                    const std::string& item_id);

// Escapes a UTF-8 string into a JSON string literal (including surrounding quotes).
void plugin_ui_append_json_escaped(const std::string& s, std::string* out);

// Serialization & deserialization helpers (bounded depth/size for safety).
std::string serialize_plugin_widget_json(const PluginWidgetSpec& w);
bool parse_plugin_widget_json(const std::string& json,
                              PluginWidgetSpec* out,
                              std::string* out_err = nullptr);

std::string serialize_plugin_ui_slot_json(const PluginUiSlotSpec& spec);
bool parse_plugin_ui_slot_json(const std::string& json,
                               PluginUiSlotSpec* out,
                               std::string* out_err = nullptr);

std::string serialize_plugin_ui_slots_list_json(
    const std::vector<PluginUiSlotSpec>& slots);
bool parse_plugin_ui_slots_list_json(const std::string& json,
                                     std::vector<PluginUiSlotSpec>* out,
                                     std::string* out_err = nullptr);

bool parse_plugin_dialog_json(const std::string& json,
                              PluginDialogSpec* out,
                              std::string* out_err = nullptr);

}  // namespace winome
