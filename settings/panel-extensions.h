// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Native GNOME Extensions Manager panel (`extensions`) for winome-settings.exe
// (P5-5). Clean-room GPL-2.0-only implementation powered by libadwaita 1.10,
// WINOME Shell IPC (`plugin.*`), and offline manifest fallback.

#pragma once

#include "settings-context.h"

#include <gtk/gtk.h>

namespace winome::settings {

GtkWidget* create_extensions_panel(SettingsContext* ctx);

}  // namespace winome::settings
