// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Bundled Cantarell font support.

#pragma once

#include <gtk/gtk.h>

namespace winome {

// The shared fontconfig-based Pango font map with the bundled Cantarell fonts
// registered (created lazily on first use). The panel and its popovers are
// separate toplevel windows, so each must be given this map explicitly.
PangoFontMap *bundled_font_map (void);

// Apply the configured UI font map (Windows native by default, or GNOME 48+
// Adwaita Sans when selected in Settings) to the given toplevel window.
void install_bundled_fonts (GtkWidget *window);

// Live-sync the process-wide isolated font map with config.json `font_profile`
// ("system" | "adwaita") and redraw open GTK4 toplevels when changed.
bool apply_font_profile_from_config (void);

// Introspection helpers for startup telemetry & automated tests.
int fonts_loaded_file_count (void);
double fonts_cold_init_ms (void);

}  // namespace winome
