// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Native libadwaita 1.10 declarative renderer for WINOME plugin UI widgets
// (P5-3 / P5-4 / P5-5). Clean-room GPL-2.0-only implementation.

#pragma once

#include "plugin-ui-schema.h"

#include <adwaita.h>

#include <functional>
#include <string>
#include <vector>

namespace winome::settings {

using AdwPluginEventCallback =
    std::function<void(const std::string& plugin_id,
                       const std::string& slot,
                       const std::string& widget_id,
                       const std::string& event_type,
                       const std::string& value_json)>;

// Builds a native libadwaita row/widget (AdwActionRow, AdwSwitchRow,
// AdwComboRow, AdwEntryRow, AdwExpanderRow, slider/progress/level/button row)
// suitable for adding into an AdwPreferencesGroup.
GtkWidget* build_plugin_row_adw(const PluginWidgetSpec& spec,
                                const std::string& plugin_id,
                                const std::string& slot,
                                AdwPluginEventCallback on_event);

// Appends one or more AdwPreferencesGroup(s) for a PluginUiSlotSpec onto @page.
void append_plugin_slot_to_preferences_page(AdwPreferencesPage* page,
                                            const PluginUiSlotSpec& slot_spec,
                                            AdwPluginEventCallback on_event);

// Appends all matching slots (e.g. "settings.group:appearance") onto @page.
// Returns the number of groups appended.
int append_plugin_groups_for_panel(AdwPreferencesPage* page,
                                   const std::string& panel_id,
                                   const std::vector<PluginUiSlotSpec>& all_slots,
                                   AdwPluginEventCallback on_event);

}  // namespace winome::settings
