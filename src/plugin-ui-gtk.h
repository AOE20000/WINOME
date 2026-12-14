// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// GTK4 declarative GNOME Shell plugin UI renderer (P5-3).
// Renders PluginWidgetSpec trees for topbar slots, quick settings, calendar,
// tray popovers, and lightweight modal dialogs, forwarding all user events via
// PluginUiEventCallback.

#pragma once

#include "plugin-ui-schema.h"

#include <gtk/gtk.h>

#include <functional>
#include <string>

namespace winome {

enum class PluginUiSurface {
  PanelCompact = 0,  // Horizontal compact widgets for topbar.{left,center,right}
  PopoverCard,       // Vertical GNOME rows/cards for quick_settings / calendar / tray
  DialogForm,        // Form rows inside a plugin modal dialog
};

using PluginUiEventCallback = std::function<void(const std::string& plugin_id,
                                                 const std::string& slot,
                                                 const std::string& widget_id,
                                                 const std::string& event_type,
                                                 const std::string& value_json)>;

// Builds a single GTK4 widget tree for @spec inside @surface.
GtkWidget* build_plugin_widget_gtk(const PluginWidgetSpec& spec,
                                   const std::string& plugin_id,
                                   const std::string& slot,
                                   PluginUiSurface surface,
                                   PluginUiEventCallback on_event);

// Populates @container (a GtkBox) with all widgets from @slots matching @slot_name,
// sorted by (order, key). Removes existing children first and sets visibility to
// false when empty so unused slots take zero layout space.
void rebuild_plugin_slot_box_gtk(GtkWidget* container,
                                 const std::string& slot_name,
                                 const std::vector<PluginUiSlotSpec>& slots,
                                 PluginUiSurface surface,
                                 PluginUiEventCallback on_event);

// Displays a lightweight GNOME-styled plugin confirm/form dialog.
void show_plugin_dialog_gtk(const PluginDialogSpec& spec,
                            PluginUiEventCallback on_event);

}  // namespace winome
