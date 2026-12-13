// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Modular panel registry mirroring GNOME Control Center's sidebar architecture
// (clean-room GPL-2.0-only implementation on top of LGPL-2.1-or-later libadwaita).

#pragma once

#include "settings-context.h"

#include <gtk/gtk.h>

#include <string>
#include <vector>

namespace winome::settings {

enum class PanelSection {
  Connectivity = 0,
  Personalization = 1,
  Hardware = 2,
  System = 3,
};

struct PanelDescriptor {
  std::string id;
  std::string title_en;
  std::string title_zh;
  std::string icon_name;
  std::string keywords;       // lowercase search keywords (en + zh)
  std::string ms_settings_uri;  // optional fallback / companion Windows URI
  PanelSection section = PanelSection::System;
  bool native_implemented = false;
  GtkWidget* (*create_widget)(SettingsContext* ctx) = nullptr;
};

// Returns the ordered catalog of all panels in WINOME Settings.
const std::vector<PanelDescriptor>& registered_panels();

// Finds a descriptor by normalized panel ID (or nullptr if unknown).
const PanelDescriptor* find_panel(const std::string& id);

// Builds the widget for a panel (either its native AdwPreferencesPage or a
// clean AdwStatusPage bridge linking to the corresponding Windows Settings URI).
GtkWidget* create_panel_widget(const PanelDescriptor& desc, SettingsContext* ctx);

}  // namespace winome::settings
