// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Reusable GNOME Quick Settings UI primitives (QuickToggle, QuickMenuToggle,
// QuickToggleMenu, WinomeQuickSlider, WinomeQuickSettingsGrid).
// Shared by Control Center (quick-settings.cpp) and declarative plugin UI.

#pragma once

#include "quick-settings.h"
#include "gtk-win32-utils.h"

#include <gtk/gtk.h>

// $scalable_icon_size from gnome-shell-sass (1.091em at "Sans 11" -> 16px).
#define QUICK_ICON_SIZE 16

// $medium_scalable_icon_size = $scalable_icon_size * 1.5 -> 24px. Used by the
// QuickToggleMenu header badge (`.quick-toggle-menu .header .icon`).
#define QUICK_HEADER_ICON_SIZE 24

// Builds the inline drawer widget for a QuickMenuToggle's arrow button.
// Returns a newly created widget or NULL when no items are available.
typedef GtkWidget *(*QuickMenuBuilder) (gpointer user_data);

// Stored as "menu-toggle-parts" object data on a `.quick-toggle-has-menu`
// container created by winome_quick_menu_toggle_new().
typedef struct {
  GtkWidget        *container;        // outer .quick-toggle-has-menu box
  GtkWidget        *toggle_part;      // left GtkToggleButton (.quick-toggle)
  GtkWidget        *menu_button_part; // right GtkButton (.quick-toggle-menu-button), may be NULL
  GtkWidget        *icon;             // icon image inside toggle_part
  GtkWidget        *subtitle_label;   // optional subtitle label, may be NULL
  QuickMenuBuilder  menu_builder;
  gpointer          menu_builder_data;
} MenuToggleParts;

// --- Toggle capsules & split menu toggles ------------------------------------

GtkWidget *winome_quick_toggle_capsule_new (bool toggle_mode,
                                            const char *icon_name,
                                            const char *title,
                                            const char *subtitle,
                                            GtkWidget **icon_out,
                                            GtkWidget **title_out,
                                            GtkWidget **subtitle_out);

GtkWidget *winome_quick_toggle_new (const char *icon_name,
                                    const char *title,
                                    const char *subtitle,
                                    GtkWidget **icon_out,
                                    GtkWidget **title_out);

GtkWidget *winome_quick_menu_toggle_new (const char *icon_name,
                                         const char *title,
                                         const char *subtitle,
                                         QuickMenuBuilder menu_builder,
                                         gpointer menu_builder_data);

GtkWidget *winome_quick_menu_toggle_get_button (GtkWidget *widget);

void winome_quick_toggle_set_active_blocked (GtkWidget *widget,
                                             gboolean active,
                                             GCallback blocked_cb,
                                             gpointer cb_data);

void winome_quick_clear_transient_highlight (GtkWidget *w);
void winome_quick_schedule_post_action_unhover (GtkWidget *w,
                                                guint delay_ms = 0);

// --- Inline QuickToggleMenu primitives ---------------------------------------

GtkWidget *winome_quick_menu_item_new (const WinomeMenuEntry *entry);

GtkWidget *winome_quick_menu_header_new (const char *icon_name,
                                         const char *title,
                                         const char *subtitle,
                                         gboolean active);

// --- Custom GNOME QuickSlider & round icon buttons ---------------------------

GtkWidget *winome_quick_slider_new (void);
void       winome_quick_slider_set_value (GtkWidget *slider, double value);
double     winome_quick_slider_get_value (GtkWidget *slider);
gboolean   winome_quick_slider_is_dragging (GtkWidget *slider);
void       winome_quick_slider_connect_value_changed (GtkWidget *slider,
                                                      GCallback callback,
                                                      gpointer data);

GtkWidget *winome_quick_slider_row_new (const char *icon_name,
                                        GtkWidget **slider_out,
                                        GtkWidget **icon_out,
                                        GtkWidget **button_out,
                                        GtkWidget **menu_button_out = NULL);

GtkWidget *winome_quick_icon_button_new (const char *icon_name);

// --- Two-column QuickSettingsGrid & inline accordion drawer ------------------

GtkWidget *winome_quick_settings_grid_new (void);
void       winome_quick_settings_grid_attach (GtkWidget *grid,
                                              GtkWidget *child,
                                              int col_span);
void       winome_quick_settings_grid_detach (GtkWidget *grid,
                                              GtkWidget *child);
void       winome_quick_settings_grid_move_to_end (GtkWidget *grid,
                                                   GtkWidget *child);

GtkWidget *winome_quick_settings_find_root (GtkWidget *widget);
GtkWidget *winome_quick_settings_get_drawer_anchor (GtkWidget *quick_settings);
GtkWidget *winome_quick_settings_open_drawer_child (GtkWidget *quick_settings);
gboolean   winome_quick_settings_is_menu_open_for (GtkWidget *quick_settings,
                                                   GtkWidget *anchor);
void       winome_quick_settings_toggle_inline_menu (
               GtkWidget *quick_settings,
               GtkWidget *anchor,
               GtkWidget *menu,
               GtkWidget *highlight = NULL);
void       winome_quick_settings_notify_drawer_content_changed (
               GtkWidget *quick_settings,
               GtkWidget *drawer_widget);
void       winome_quick_settings_grid_capture_pressed (
               GtkGestureClick *gesture,
               int n_press,
               double x,
               double y,
               gpointer user_data);
