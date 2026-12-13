// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Clean-room GPL-2.0-only Tier-2 native GNOME Settings panels (Mouse &
// Touchpad, Printers, Apps, Privacy & Security, Accessibility) powered by
// libadwaita (LGPL-2.1-or-later) and standard Win32 APIs.

#pragma once

#include "settings-context.h"

#include <gtk/gtk.h>

namespace winome::settings {

GtkWidget* create_mouse_panel(SettingsContext* ctx);
GtkWidget* create_printers_panel(SettingsContext* ctx);
GtkWidget* create_applications_panel(SettingsContext* ctx);
GtkWidget* create_privacy_panel(SettingsContext* ctx);
GtkWidget* create_accessibility_panel(SettingsContext* ctx);

}  // namespace winome::settings
