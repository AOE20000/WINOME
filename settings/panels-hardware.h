// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Clean-room GPL-2.0-only native GNOME Settings panels (Wi-Fi, Bluetooth,
// Sound, Power, Notifications, Displays, Keyboard) consuming WINOME's shared
// System Domain Worker RPCs and standard Win32 APIs.

#pragma once

#include "settings-context.h"

#include <gtk/gtk.h>

namespace winome::settings {

GtkWidget* create_wifi_panel(SettingsContext* ctx);
GtkWidget* create_bluetooth_panel(SettingsContext* ctx);
GtkWidget* create_sound_panel(SettingsContext* ctx);
GtkWidget* create_power_panel(SettingsContext* ctx);
GtkWidget* create_notifications_panel(SettingsContext* ctx);
GtkWidget* create_display_panel(SettingsContext* ctx);
GtkWidget* create_keyboard_panel(SettingsContext* ctx);

}  // namespace winome::settings
