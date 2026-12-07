// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Thin shell adapter over the standalone cross-process `libwinome-fonts`
// library (fonts/winome-fonts.{h,cpp}). Defaults to Windows native typography
// (Microsoft YaHei UI / Segoe UI) with an opt-in GNOME 48+ Adwaita Sans profile
// configurable live from Settings or config.json.

#include "fonts.h"
#include "config.h"
#include "perf-metrics.h"
#include "winome-fonts.h"

#include <glib.h>

namespace winome {
namespace {

void record_shell_font_telemetry (const winome::fonts::FontInitStats &st) {
  perf_record_fonts_stats (st.total_files_loaded, st.fontset_entries,
                           st.init_ms);
  const std::string detail =
      st.isolated_mode
          ? (std::string ("isolated fontconfig profile=") +
             winome::fonts::font_profile_name (st.profile) +
             " (libwinome-fonts)")
          : std::string ("fallback system fontconfig");
  capability_set (
      SubsystemId::Fonts,
      (st.total_files_loaded >= 4) ? CapabilityState::Active
                                   : CapabilityState::Degraded,
      detail);
  g_print ("[perf] fonts ready in %.1fms (profile=%s files=%d bundled=%d "
           "fallback=%d fontset_entries=%d mode=%s)\n",
           st.init_ms, winome::fonts::font_profile_name (st.profile),
           st.total_files_loaded, st.bundled_files_loaded,
           st.system_fallback_files_loaded, st.fontset_entries,
           st.isolated_mode ? "isolated" : "system");
}

void queue_redraw_all_gtk_toplevels (void) {
  if (!gtk_is_initialized ())
    return;
  GListModel *toplevels = gtk_window_get_toplevels ();
  if (toplevels == nullptr)
    return;
  const guint n = g_list_model_get_n_items (toplevels);
  for (guint i = 0; i < n; ++i) {
    gpointer item = g_list_model_get_item (toplevels, i);
    if (GTK_IS_WIDGET (item)) {
      gtk_widget_queue_resize (GTK_WIDGET (item));
      gtk_widget_queue_draw (GTK_WIDGET (item));
    }
    if (item != nullptr)
      g_object_unref (item);
  }
}

void on_font_config_changed (void *user_data G_GNUC_UNUSED) {
  (void) apply_font_profile_from_config ();
}

}  // namespace

PangoFontMap *
bundled_font_map (void)
{
  static bool telemetry_recorded = false;
  winome::fonts::FontInitOptions opts;
  opts.profile = winome::fonts::parse_font_profile (get_config ().font_profile);
  PangoFontMap *map = winome::fonts::init_isolated_font_map (opts);
  if (!telemetry_recorded) {
    telemetry_recorded = true;
    add_config_listener (on_font_config_changed, nullptr);
    record_shell_font_telemetry (winome::fonts::get_stats ());
  }
  return map;
}

bool
apply_font_profile_from_config (void)
{
  const winome::fonts::FontProfile want =
      winome::fonts::parse_font_profile (get_config ().font_profile);
  if (!winome::fonts::set_font_profile (want))
    return false;
  record_shell_font_telemetry (winome::fonts::get_stats ());
  queue_redraw_all_gtk_toplevels ();
  return true;
}

void
install_bundled_fonts (GtkWidget *window)
{
  // Ensure shell telemetry & live config listener are registered on first call.
  (void) bundled_font_map ();
  winome::fonts::apply_to_widget (window);
}

int
fonts_loaded_file_count (void)
{
  return winome::fonts::get_stats ().total_files_loaded;
}

double
fonts_cold_init_ms (void)
{
  return winome::fonts::get_stats ().init_ms;
}

}  // namespace winome
