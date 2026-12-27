// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// GNOME-style Quick Settings panel (matches quickSettings.js structure).
//
// GNOME layout (QuickSettingsMenu, nColumns=2):
//   Row 0: system item (battery + screenshot/settings/lock/power buttons)
//   Row 1: volume slider (full width)
//   Row 2: brightness slider (full width)
//   Row 3+: toggles grid (2 columns): WLAN, Bluetooth, power mode, night
//          light, dark mode, do-not-disturb, keyboard, airplane mode.

#include "quick-settings.h"
#include "host-utils.h"
#include "config.h"
#include "easing.h"
#include "end-session-dialog.h"
#include "fonts.h"
#include "i18n.h"
#include "monitor-manager.h"
#include "native-taskbar.h"
#include "notifications.h"
#include "settings-window.h"
#include "st-engine.h"
#include "system-status.h"
#include "power-modes.h"
#include "wifi-networks.h"
#include "win-event-hook.h"
#include "workspace-manager.h"
#include "shell-layer-manager.h"
#include "shell-panel.h"
#include "background-apps.h"
#include "plugin-host.h"
#include "plugin-ui-gtk.h"
#include "systray.h"
#include "ui-scale.h"
#include "winome-version.h"

#include <gdk/win32/gdkwin32.h>
#include <windows.h>
#include <shellapi.h>

#include <stdio.h>
#include <math.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// Centralized zh/en localization respecting config overrides.
static const char *
tr (const char *en, const char *zh)
{
  return winome::tr (en, zh);
}

// $scalable_icon_size from gnome-shell-sass (1.091em at "Sans 11" -> 16px).
#define QUICK_ICON_SIZE 16

// $medium_scalable_icon_size = $scalable_icon_size * 1.5 -> 24px. Used by the
// QuickToggleMenu header badge (`.quick-toggle-menu .header .icon`).
#define QUICK_HEADER_ICON_SIZE 24

static GtkWidget *find_quick_settings_root (GtkWidget *widget);
static GtkWidget *quick_settings_open_drawer_child (GtkWidget *quick_settings);
static gboolean quick_settings_is_menu_open_for (GtkWidget *quick_settings,
                                                 GtkWidget *anchor);
static void quick_settings_toggle_inline_menu (GtkWidget *quick_settings,
                                               GtkWidget *anchor,
                                               GtkWidget *menu,
                                               GtkWidget *highlight = NULL);

// --- QuickToggle -------------------------------------------------------------
//
// Standalone toggle (or non-toggling .power-item capsule), matching QuickToggle
// / QuickSettingsItem in quickSettings.js:
//   .quick-toggle.button
//     box  (St.BoxLayout, spacing 9px)
//       .quick-toggle-icon   (16px)
//       titleBox             (x_expand, vertical)
//         .quick-toggle-title
//         .quick-toggle-subtitle   (hidden when subtitle == NULL)
static GtkWidget *
create_toggle_capsule (bool toggle_mode,
                       const char *icon_name, const char *title,
                       const char *subtitle,
                       GtkWidget **icon_out,
                       GtkWidget **title_out,
                       GtkWidget **subtitle_out)
{
  GtkWidget *button;
  GtkWidget *box;
  GtkWidget *icon;
  GtkWidget *title_box;
  GtkWidget *title_label;
  GtkWidget *subtitle_label = NULL;

  button = toggle_mode ? gtk_toggle_button_new () : gtk_button_new ();
  gtk_widget_add_css_class (button, "quick-toggle");
  gtk_widget_add_css_class (button, "button");
  gtk_widget_set_focus_on_click (button, FALSE);

  box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 9);
  gtk_widget_set_valign (box, GTK_ALIGN_CENTER);
  gtk_widget_set_halign (box, GTK_ALIGN_FILL);
  gtk_widget_set_hexpand (box, TRUE);
  gtk_button_set_child (GTK_BUTTON (button), box);

  icon = gtk_image_new_from_icon_name (icon_name);
  gtk_image_set_pixel_size (GTK_IMAGE (icon), QUICK_ICON_SIZE);
  gtk_widget_add_css_class (icon, "quick-toggle-icon");
  gtk_widget_set_valign (icon, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (box), icon);

  title_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_hexpand (title_box, TRUE);
  gtk_widget_set_valign (title_box, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (box), title_box);

  title_label = gtk_label_new (title);
  gtk_widget_add_css_class (title_label, "quick-toggle-title");
  gtk_label_set_ellipsize (GTK_LABEL (title_label), PANGO_ELLIPSIZE_END);
  gtk_widget_set_halign (title_label, GTK_ALIGN_START);
  gtk_widget_set_valign (title_label, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (title_box), title_label);

  if (subtitle != NULL) {
    subtitle_label = gtk_label_new (subtitle);
    gtk_widget_add_css_class (subtitle_label, "quick-toggle-subtitle");
    gtk_label_set_ellipsize (GTK_LABEL (subtitle_label), PANGO_ELLIPSIZE_END);
    gtk_widget_set_halign (subtitle_label, GTK_ALIGN_START);
    gtk_widget_set_valign (subtitle_label, GTK_ALIGN_CENTER);
    gtk_box_append (GTK_BOX (title_box), subtitle_label);
  }

  if (icon_out)
    *icon_out = icon;
  if (title_out)
    *title_out = title_label;
  if (subtitle_out)
    *subtitle_out = subtitle_label;

  return button;
}

static GtkWidget *
make_quick_toggle (const char *icon_name, const char *title,
                   const char *subtitle,
                   GtkWidget **icon_out, GtkWidget **title_out)
{
  return create_toggle_capsule (true, icon_name, title, subtitle,
                                icon_out, title_out, NULL);
}

// --- QuickToggleMenu (inline accordion menu) ---------------------------------
//
// Expanded inline inside WinomeQuickSettingsGrid immediately under the row that
// triggered it, matching QuickToggleMenu in quickSettings.js:
//   .quick-toggle-menu
//     .header
//       .icon[.active]   24px glyph in a round badge
//       .title            %title_3
//       .subtitle         %caption_heading
//     ScrolledWindow (natural height up to 280px)
//       .popup-menu-item (12px radius, spacing 6px)

typedef struct {
  WinomeMenuItemCallback callback;
  gpointer               user_data;
} QuickMenuItemData;

// Build one `.popup-menu-item` row. Items with a callback become clickable on
// primary release (inside item bounds) rather than on press, so GTK4's
// GtkScrolledWindow kinetic touch-scroll drag gesture can claim vertical swipes
// without prematurely firing or closing the drawer.
static void
on_quick_menu_item_activated (GtkGestureClick *gesture, int n_press,
                              double x, double y, gpointer user_data)
{
  const QuickMenuItemData *data =
      static_cast<const QuickMenuItemData *> (user_data);

  (void)n_press;

  GtkWidget *item =
      gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture));
  if (item == nullptr ||
      !winome::is_quick_menu_release_inside (
          x, y, gtk_widget_get_width (item), gtk_widget_get_height (item))) {
    return;
  }

  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);

  WinomeMenuItemCallback cb = data != NULL ? data->callback : NULL;
  gpointer ud = data != NULL ? data->user_data : NULL;
  GtkWidget *qs = find_quick_settings_root (item);

  // Invoke callback before closing so row metadata stays live during cb().
  if (cb != NULL)
    cb (ud);

  if (qs != NULL)
    winome_quick_settings_close_menu (qs, TRUE);
}

// Unified touch-friendly scrolled container for all Control Center collapsible
// menu lists (Wi-Fi, Bluetooth, Sound Output, Background Apps, Power, Modes,
// Plugins). Enables kinetic touch-drag scrolling and overlay scrollbars.
static GtkWidget *
make_quick_menu_scrolled_window (GtkWidget *items_box, int max_h = 280)
{
  GtkWidget *scroll = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (scroll),
                                  GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_propagate_natural_width (
      GTK_SCROLLED_WINDOW (scroll), TRUE);
  gtk_scrolled_window_set_propagate_natural_height (
      GTK_SCROLLED_WINDOW (scroll), TRUE);
  gtk_scrolled_window_set_max_content_height (
      GTK_SCROLLED_WINDOW (scroll), max_h);
  gtk_scrolled_window_set_kinetic_scrolling (
      GTK_SCROLLED_WINDOW (scroll), TRUE);
  gtk_scrolled_window_set_overlay_scrolling (
      GTK_SCROLLED_WINDOW (scroll), TRUE);
  if (items_box != nullptr)
    gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroll), items_box);
  return scroll;
}

static double
quick_menu_scroll_get_vpos (GtkWidget *scroll)
{
  if (scroll == nullptr || !GTK_IS_SCROLLED_WINDOW (scroll))
    return 0.0;
  GtkAdjustment *vadj =
      gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scroll));
  return vadj != nullptr ? gtk_adjustment_get_value (vadj) : 0.0;
}

static void
quick_menu_scroll_restore_vpos (GtkWidget *scroll, double vpos)
{
  if (scroll == nullptr || !GTK_IS_SCROLLED_WINDOW (scroll) || vpos <= 0.0)
    return;
  GtkAdjustment *vadj =
      gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (scroll));
  if (vadj == nullptr)
    return;
  const double max_v = std::max (
      0.0, gtk_adjustment_get_upper (vadj) - gtk_adjustment_get_page_size (vadj));
  gtk_adjustment_set_value (vadj, std::clamp (vpos, 0.0, max_v));
}

static GtkWidget *
make_quick_menu_item (const WinomeMenuEntry *entry)
{
  if (entry->label == NULL) {
    GtkWidget *sep_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class (sep_row, "popup-separator-menu-item");
    gtk_widget_set_margin_top (sep_row, 6);
    gtk_widget_set_margin_bottom (sep_row, 6);
    gtk_widget_set_margin_start (sep_row, 12);
    gtk_widget_set_margin_end (sep_row, 12);

    GtkWidget *sep_line = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class (sep_line, "popup-separator-menu-item-separator");
    gtk_widget_set_hexpand (sep_line, TRUE);
    gtk_widget_set_valign (sep_line, GTK_ALIGN_CENTER);
    gtk_box_append (GTK_BOX (sep_row), sep_line);
    return sep_row;
  }

  GtkWidget *item;
  GtkWidget *box;
  GtkWidget *icon = NULL;
  GtkWidget *label;

  item = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_widget_add_css_class (item, "popup-menu-item");
  gtk_widget_set_focus_on_click (item, FALSE);

  box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_valign (box, GTK_ALIGN_CENTER);
  gtk_widget_set_halign (box, GTK_ALIGN_FILL);
  gtk_widget_set_hexpand (box, TRUE);
  gtk_box_append (GTK_BOX (item), box);

  if (entry->icon_name != NULL) {
    icon = gtk_image_new_from_icon_name (entry->icon_name);
    gtk_image_set_pixel_size (GTK_IMAGE (icon), QUICK_ICON_SIZE);
    gtk_widget_add_css_class (icon, "popup-menu-icon");
    gtk_widget_set_valign (icon, GTK_ALIGN_CENTER);
    gtk_box_append (GTK_BOX (box), icon);
  }

  label = gtk_label_new (entry->label);
  gtk_label_set_ellipsize (GTK_LABEL (label), PANGO_ELLIPSIZE_END);
  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  gtk_widget_set_valign (label, GTK_ALIGN_CENTER);
  gtk_widget_set_hexpand (label, TRUE);
  gtk_box_append (GTK_BOX (box), label);

  // Radio-style active marker, matching `.popup-menu-ornament` upstream.
  if (entry->checked) {
    GtkWidget *ornament =
        gtk_image_new_from_icon_name ("ornament-check-symbolic");
    gtk_image_set_pixel_size (GTK_IMAGE (ornament), QUICK_ICON_SIZE);
    gtk_widget_add_css_class (ornament, "popup-menu-ornament");
    gtk_widget_set_valign (ornament, GTK_ALIGN_CENTER);
    gtk_box_append (GTK_BOX (item), ornament);
  }

  if (entry->callback != NULL) {
    QuickMenuItemData *data = g_new0 (QuickMenuItemData, 1);
    data->callback = entry->callback;
    data->user_data = entry->user_data;
    // Tie lifetime to the menu item widget; callers often pass stack-allocated
    // WinomeMenuEntry arrays when constructing the menu.
    g_object_set_data_full (G_OBJECT (item), "menu-item-data", data, g_free);

    GtkGesture *click = gtk_gesture_click_new ();

    gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (click),
                                   GDK_BUTTON_PRIMARY);
    g_signal_connect (click, "released",
                      G_CALLBACK (on_quick_menu_item_activated), data);
    gtk_widget_add_controller (item, GTK_EVENT_CONTROLLER (click));
  }

  return item;
}

static GtkWidget *
build_quick_menu_header (const char *icon_name, const char *title,
                         const char *subtitle, gboolean active)
{
  GtkWidget *header;
  GtkWidget *row;
  GtkWidget *text_col;
  GtkWidget *icon = NULL;
  GtkWidget *title_label = NULL;
  GtkWidget *subtitle_label = NULL;

  if (icon_name == NULL)
    return NULL;

  header = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (header, "header");

  row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_widget_set_valign (row, GTK_ALIGN_CENTER);

  icon = gtk_image_new_from_icon_name (icon_name);
  gtk_image_set_pixel_size (GTK_IMAGE (icon), QUICK_HEADER_ICON_SIZE);
  gtk_widget_add_css_class (icon, "icon");
  if (active)
    gtk_widget_add_css_class (icon, "active");
  gtk_widget_set_valign (icon, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (row), icon);

  text_col = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_valign (text_col, GTK_ALIGN_CENTER);
  gtk_widget_set_hexpand (text_col, TRUE);

  title_label = gtk_label_new (title != NULL ? title : "");
  gtk_widget_add_css_class (title_label, "title");
  gtk_label_set_ellipsize (GTK_LABEL (title_label), PANGO_ELLIPSIZE_END);
  gtk_label_set_xalign (GTK_LABEL (title_label), 0.0);
  gtk_box_append (GTK_BOX (text_col), title_label);

  subtitle_label = gtk_label_new (subtitle != NULL ? subtitle : "");
  gtk_widget_add_css_class (subtitle_label, "subtitle");
  gtk_label_set_ellipsize (GTK_LABEL (subtitle_label), PANGO_ELLIPSIZE_END);
  gtk_label_set_xalign (GTK_LABEL (subtitle_label), 0.0);
  gtk_widget_set_visible (subtitle_label,
                          (subtitle != NULL && subtitle[0] != '\0') ? TRUE : FALSE);
  gtk_box_append (GTK_BOX (text_col), subtitle_label);

  gtk_box_append (GTK_BOX (row), text_col);
  gtk_box_append (GTK_BOX (header), row);

  g_object_set_data (G_OBJECT (header), "header-icon", icon);
  g_object_set_data (G_OBJECT (header), "header-subtitle", subtitle_label);

  return header;
}

// Build the card content for an inline QuickToggleMenu drawer.
static GtkWidget *
build_quick_menu_full (const WinomeMenuEntry *entries, guint n_entries,
                       const char *header_icon, const char *header_title,
                       const char *header_subtitle, gboolean header_active)
{
  GtkWidget *menu;
  GtkWidget *header;
  guint i;

  menu = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (menu, "quick-toggle-menu");
  gtk_widget_set_hexpand (menu, TRUE);

  header = build_quick_menu_header (header_icon, header_title,
                                    header_subtitle, header_active);
  if (header != NULL)
    gtk_box_append (GTK_BOX (menu), header);

  if (n_entries > 0) {
    GtkWidget *items_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    for (i = 0; i < n_entries; i++) {
      GtkWidget *item = make_quick_menu_item (&entries[i]);
      gtk_box_append (GTK_BOX (items_box), item);
    }
    GtkWidget *scroll = make_quick_menu_scrolled_window (items_box);
    gtk_box_append (GTK_BOX (menu), scroll);
  }

  return menu;
}

static GtkWidget *
build_quick_menu (const WinomeMenuEntry *entries, guint n_entries)
{
  return build_quick_menu_full (entries, n_entries, NULL, NULL, NULL, FALSE);
}

GtkWidget *
winome_quick_menu_new_full (const WinomeMenuEntry *entries, guint n_entries,
                            const char *header_icon,
                            const char *header_title,
                            const char *header_subtitle,
                            gboolean header_active)
{
  g_return_val_if_fail (entries != NULL || n_entries == 0, NULL);
  return build_quick_menu_full (entries, n_entries, header_icon,
                                header_title, header_subtitle, header_active);
}

GtkWidget *
winome_quick_menu_new (const WinomeMenuEntry *entries, guint n_entries)
{
  g_return_val_if_fail (entries != NULL || n_entries == 0, NULL);
  return build_quick_menu (entries, n_entries);
}

// --- QuickMenuToggle ---------------------------------------------------------
//
// Split pill toggle matching QuickMenuToggle in upstream quickSettings.js and
// GTK4's split-button pattern (outer GtkBox holding independent toggle +
// separator + arrow buttons):
//   .quick-toggle-has-menu        (outer GtkBox container)
//     .quick-toggle.button        (GtkToggleButton: icon + title + subtitle)
//     .quick-toggle-separator     (GtkSeparator, 1px vertical)
//     .quick-toggle-menu-button   (GtkButton.icon-button: go-next-symbolic)
//
// When @menu_builder is NULL, the separator and arrow button are omitted so
// `.quick-toggle:last-child` rounds all four capsule corners automatically.

// Builds the inline drawer widget for a toggle's arrow. Returns a new widget
// or NULL when no items are available.
typedef GtkWidget *(*QuickMenuBuilder) (gpointer user_data);

typedef struct {
  GtkWidget        *container;        // outer .quick-toggle-has-menu box
  GtkWidget        *toggle_part;      // left GtkToggleButton (.quick-toggle)
  GtkWidget        *menu_button_part; // right GtkButton (.quick-toggle-menu-button), may be NULL
  GtkWidget        *icon;             // icon image inside toggle_part
  GtkWidget        *subtitle_label;   // optional subtitle label, may be NULL
  QuickMenuBuilder  menu_builder;
  gpointer          menu_builder_data;
} MenuToggleParts;

static void
sync_menu_toggle_checked (GtkToggleButton *button, gpointer user_data)
{
  MenuToggleParts *parts = static_cast<MenuToggleParts *> (user_data);
  if (gtk_toggle_button_get_active (button)) {
    gtk_widget_set_state_flags (parts->container,
                                GTK_STATE_FLAG_CHECKED, FALSE);
    if (parts->menu_button_part != NULL) {
      gtk_widget_set_state_flags (parts->menu_button_part,
                                  GTK_STATE_FLAG_CHECKED, FALSE);
    }
  } else {
    gtk_widget_unset_state_flags (parts->container,
                                  GTK_STATE_FLAG_CHECKED);
    if (parts->menu_button_part != NULL) {
      gtk_widget_unset_state_flags (parts->menu_button_part,
                                    GTK_STATE_FLAG_CHECKED);
    }
  }
}

static void
clear_qs_transient_highlight (GtkWidget *w)
{
  if (w == nullptr || !GTK_IS_WIDGET (w))
    return;
  constexpr GtkStateFlags kTransient = static_cast<GtkStateFlags> (
      GTK_STATE_FLAG_PRELIGHT | GTK_STATE_FLAG_ACTIVE |
      GTK_STATE_FLAG_FOCUSED | GTK_STATE_FLAG_FOCUS_VISIBLE);
  gtk_widget_unset_state_flags (w, kTransient);
  for (GtkWidget *c = gtk_widget_get_first_child (w); c != nullptr;
       c = gtk_widget_get_next_sibling (c)) {
    clear_qs_transient_highlight (c);
  }
}

static void
schedule_qs_post_action_unhover (GtkWidget *w, guint delay_ms = 0)
{
  if (w == nullptr || !GTK_IS_WIDGET (w))
    return;
  clear_qs_transient_highlight (w);
  struct UnhoverCtx {
    GtkWidget *widget = nullptr;
  };
  auto *ctx = new UnhoverCtx{w};
  g_object_add_weak_pointer (G_OBJECT (w),
                             reinterpret_cast<gpointer *> (&ctx->widget));
  auto cb = +[] (gpointer ud) -> gboolean {
    auto *c = static_cast<UnhoverCtx *> (ud);
    if (c != nullptr) {
      if (c->widget != nullptr && GTK_IS_WIDGET (c->widget)) {
        clear_qs_transient_highlight (c->widget);
        gtk_widget_queue_draw (c->widget);
        g_object_remove_weak_pointer (
            G_OBJECT (c->widget), reinterpret_cast<gpointer *> (&c->widget));
      }
      delete c;
    }
    return G_SOURCE_REMOVE;
  };
  if (delay_ms > 0)
    g_timeout_add (delay_ms, cb, ctx);
  else
    g_idle_add (cb, ctx);
}

static void
on_menu_button_clicked (GtkButton *button, gpointer user_data)
{
  schedule_qs_post_action_unhover (GTK_WIDGET (button), 0);
  MenuToggleParts *parts = static_cast<MenuToggleParts *> (user_data);
  if (parts == NULL || parts->menu_builder == NULL)
    return;

  GtkWidget *qs = find_quick_settings_root (parts->container);
  if (qs == NULL)
    return;

  if (quick_settings_is_menu_open_for (qs, parts->container)) {
    winome_quick_settings_close_menu (qs, TRUE);
    return;
  }

  GtkWidget *menu = parts->menu_builder (parts->menu_builder_data);
  if (menu != NULL)
    quick_settings_toggle_inline_menu (qs, parts->container, menu);
}

static GtkWidget *
make_quick_menu_toggle (const char *icon_name, const char *title,
                        const char *subtitle,
                        QuickMenuBuilder menu_builder,
                        gpointer menu_builder_data)
{
  GtkWidget *container;
  GtkWidget *toggle_part;
  GtkWidget *icon = NULL;
  GtkWidget *subtitle_label = NULL;
  GtkWidget *separator = NULL;
  GtkWidget *menu_button = NULL;
  MenuToggleParts *parts;

  container = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (container, "quick-toggle-has-menu");
  gtk_widget_set_overflow (container, GTK_OVERFLOW_HIDDEN);

  toggle_part = create_toggle_capsule (true, icon_name, title, subtitle,
                                       &icon, NULL, &subtitle_label);
  gtk_widget_set_hexpand (toggle_part, TRUE);
  gtk_widget_set_valign (toggle_part, GTK_ALIGN_FILL);
  gtk_box_append (GTK_BOX (container), toggle_part);

  parts = g_new0 (MenuToggleParts, 1);
  parts->container = container;
  parts->toggle_part = toggle_part;
  parts->icon = icon;
  parts->subtitle_label = subtitle_label;
  parts->menu_builder = menu_builder;
  parts->menu_builder_data = menu_builder_data;

  if (menu_builder != NULL) {
    separator = gtk_separator_new (GTK_ORIENTATION_VERTICAL);
    gtk_widget_add_css_class (separator, "quick-toggle-separator");
    gtk_widget_set_valign (separator, GTK_ALIGN_FILL);
    gtk_box_append (GTK_BOX (container), separator);

    menu_button = gtk_button_new ();
    gtk_widget_add_css_class (menu_button, "quick-toggle-menu-button");
    gtk_widget_add_css_class (menu_button, "icon-button");
    gtk_widget_set_focus_on_click (menu_button, FALSE);
    gtk_widget_set_valign (menu_button, GTK_ALIGN_FILL);

    GtkWidget *arrow = gtk_image_new_from_icon_name ("go-next-symbolic");
    gtk_image_set_pixel_size (GTK_IMAGE (arrow), QUICK_ICON_SIZE);
    gtk_widget_set_valign (arrow, GTK_ALIGN_CENTER);
    gtk_widget_set_halign (arrow, GTK_ALIGN_CENTER);
    gtk_button_set_child (GTK_BUTTON (menu_button), arrow);
    gtk_box_append (GTK_BOX (container), menu_button);

    parts->menu_button_part = menu_button;
    g_signal_connect (menu_button, "clicked",
                      G_CALLBACK (on_menu_button_clicked), parts);
  }

  g_object_set_data_full (G_OBJECT (container), "menu-toggle-parts",
                          parts, g_free);
  g_signal_connect (toggle_part, "toggled",
                    G_CALLBACK (sync_menu_toggle_checked), parts);
  sync_menu_toggle_checked (GTK_TOGGLE_BUTTON (toggle_part), parts);

  return container;
}

static GtkWidget *
quick_menu_toggle_button (GtkWidget *widget)
{
  MenuToggleParts *parts = static_cast<MenuToggleParts *> (
      g_object_get_data (G_OBJECT (widget), "menu-toggle-parts"));
  return parts != NULL ? parts->toggle_part : widget;
}

static void
set_toggle_active_blocked (GtkWidget *widget, gboolean active,
                           GCallback blocked_cb, gpointer cb_data)
{
  GtkWidget *btn = quick_menu_toggle_button (widget);
  if (blocked_cb != NULL)
    g_signal_handlers_block_by_func (btn, (gpointer) blocked_cb, cb_data);
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (btn), active);
  if (blocked_cb != NULL)
    g_signal_handlers_unblock_by_func (btn, (gpointer) blocked_cb, cb_data);

  MenuToggleParts *parts = static_cast<MenuToggleParts *> (
      g_object_get_data (G_OBJECT (widget), "menu-toggle-parts"));
  if (parts != NULL)
    sync_menu_toggle_checked (GTK_TOGGLE_BUTTON (btn), parts);
}

// --- QuickSlider -------------------------------------------------------------
//
// Matching QuickSlider in quickSettings.js:
//   .quick-slider (St.BoxLayout, spacing 6px)
//     .icon-button.flat       (16px icon button)
//     .slider-bin             (wraps the slider; padding 6px, radius 999px)
//       scale
// The trailing ">" menu button exists in native only when menuEnabled, which
// is false here, so it is omitted.
//
// The slider itself is a custom widget (WinomeQuickSlider): GTK4's GtkScale
// depends on the GTK theme's CSS for its trough/slider sizing, and this
// environment ships no GTK theme, so GtkScale renders a 2x2 px handle that is
// neither visible nor draggable. The custom widget draws the native GNOME
// slider (4px rgba(255,255,255,0.15) trough, accent #3584e4 highlight, 18px
// white handle) and handles pointer drag directly.

typedef struct {
  GtkWidget parent_instance;
  double value;
  gboolean dragging;
} WinomeQuickSlider;

typedef struct {
  GtkWidgetClass parent_class;
} WinomeQuickSliderClass;

enum {
  SLIDER_VALUE_CHANGED,
  SLIDER_LAST_SIGNAL
};

static guint slider_signals[SLIDER_LAST_SIGNAL];

#define WINOME_TYPE_QUICK_SLIDER (winome_quick_slider_get_type ())

#define WINOME_QUICK_SLIDER(obj) (G_TYPE_CHECK_INSTANCE_CAST ((obj), \
                                   WINOME_TYPE_QUICK_SLIDER, WinomeQuickSlider))

G_DEFINE_TYPE (WinomeQuickSlider, winome_quick_slider, GTK_TYPE_WIDGET)

#define SLIDER_HANDLE_RADIUS 9.0
#define SLIDER_TROUGH_HEIGHT 4.0

struct SliderTheme {
  double handle_radius = SLIDER_HANDLE_RADIUS;
  double trough_height = SLIDER_TROUGH_HEIGHT;
  GdkRGBA trough_color = {1.0f, 1.0f, 1.0f, 0.15f};
  GdkRGBA highlight_color = {0.208f, 0.518f, 0.894f, 1.0f};
  GdkRGBA handle_color = {1.0f, 1.0f, 1.0f, 1.0f};
  bool resolved = false;
};

static SliderTheme g_slider_theme;
static std::vector<GtkWidget *> g_live_sliders;

void
winome_quick_settings_invalidate_theme_cache (void)
{
  g_slider_theme = SliderTheme{};
  for (GtkWidget *w : g_live_sliders) {
    if (w != nullptr)
      gtk_widget_queue_draw (w);
  }
}

static const SliderTheme &
get_slider_theme (void)
{
  SliderTheme &theme = g_slider_theme;
  if (theme.resolved)
    return theme;
  theme.resolved = true;

  winome::StEngine *e = winome::StEngine::get ();
  if (e != nullptr) {
    winome::StEngine::Node node (*e, nullptr, "", "slider", "");
    double v = 0.0;
    if (node.lookup_length ("-slider-handle-radius", &v) && v > 0.0)
      theme.handle_radius = v;
    if (node.lookup_length ("-barlevel-height", &v) && v > 0.0)
      theme.trough_height = v;

    std::string color_hex;
    GdkRGBA parsed{};
    if (node.lookup_color ("-barlevel-background-color", &color_hex) &&
        gdk_rgba_parse (&parsed, color_hex.c_str ()))
      theme.trough_color = parsed;
    if (node.lookup_color ("-barlevel-active-background-color", &color_hex) &&
        gdk_rgba_parse (&parsed, color_hex.c_str ()))
      theme.highlight_color = parsed;
    if (node.lookup_color ("color", &color_hex) &&
        gdk_rgba_parse (&parsed, color_hex.c_str ()))
      theme.handle_color = parsed;
  }

  GdkRGBA active_accent{};
  if (winome_shell_active_accent_rgba (&active_accent))
    theme.highlight_color = active_accent;

  return theme;
}

static int
qs_grid_spacing (const char *prop, int fallback)
{
  winome::StEngine *e = winome::StEngine::get ();
  if (e == nullptr)
    return fallback;
  winome::StEngine::Node grid (*e, nullptr, "", "quick-settings-grid", "");
  double v = 0.0;
  if (grid.lookup_length (prop, &v) && v > 0.0)
    return (int)(v + 0.5);
  return fallback;
}

static void
winome_quick_slider_set_value_from_x (WinomeQuickSlider *self, double x)
{
  const SliderTheme &st = get_slider_theme ();
  int width = gtk_widget_get_width (GTK_WIDGET (self));
  double min_x = st.handle_radius;
  double max_x = width - st.handle_radius;
  double value;

  if (max_x <= min_x) {
    value = 0.5;
  } else {
    value = CLAMP ((x - min_x) / (max_x - min_x), 0.0, 1.0);
  }

  if (value != self->value) {
    self->value = value;
    g_signal_emit (self, slider_signals[SLIDER_VALUE_CHANGED], 0);
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }
}

static void
on_slider_drag_begin (GtkGestureDrag *gesture G_GNUC_UNUSED,
                      double start_x,
                      double start_y G_GNUC_UNUSED,
                      gpointer user_data)
{
  WinomeQuickSlider *self = WINOME_QUICK_SLIDER (user_data);
  self->dragging = TRUE;
  winome_quick_slider_set_value_from_x (self, start_x);
}

static void
on_slider_drag_update (GtkGestureDrag *gesture G_GNUC_UNUSED,
                       double offset_x G_GNUC_UNUSED,
                       double offset_y G_GNUC_UNUSED,
                       gpointer user_data)
{
  double x, y;
  gtk_gesture_get_point (GTK_GESTURE (gesture), NULL, &x, &y);
  winome_quick_slider_set_value_from_x (
      WINOME_QUICK_SLIDER (user_data), x);
}

static void
on_slider_drag_end (GtkGestureDrag *gesture G_GNUC_UNUSED,
                    double offset_x G_GNUC_UNUSED,
                    double offset_y G_GNUC_UNUSED,
                    gpointer user_data)
{
  WINOME_QUICK_SLIDER (user_data)->dragging = FALSE;
}

static void
on_slider_pressed (GtkGestureClick *gesture G_GNUC_UNUSED,
                   int n_press G_GNUC_UNUSED,
                   double x, double y G_GNUC_UNUSED,
                   gpointer user_data)
{
  winome_quick_slider_set_value_from_x (
      WINOME_QUICK_SLIDER (user_data), x);
}

// Append a solid-color rounded rectangle (clip + color).
static void
append_rounded_color (GtkSnapshot *snapshot, const GdkRGBA *color,
                      double x, double y, double w, double h, float radius)
{
  GskRoundedRect round;
  graphene_rect_t r;
  graphene_size_t corner = {radius, radius};

  graphene_rect_init (&r, (float) x, (float) y, (float) w, (float) h);
  gsk_rounded_rect_init (&round, &r, &corner, &corner, &corner, &corner);
  gtk_snapshot_push_rounded_clip (snapshot, &round);
  gtk_snapshot_append_color (snapshot, color, &r);
  gtk_snapshot_pop (snapshot);
}

static void
winome_quick_slider_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  WinomeQuickSlider *self = WINOME_QUICK_SLIDER (widget);
  const SliderTheme &st = get_slider_theme ();
  double w = gtk_widget_get_width (widget);
  double h = gtk_widget_get_height (widget);
  double cy = h / 2.0;

  // Handle center: value * (width - handle) + handle/2, clamped like native.
  double cx = st.handle_radius +
              CLAMP (self->value, 0.0, 1.0) *
                  (w - 2.0 * st.handle_radius);
  float trough_r = (float)(st.trough_height / 2.0);

  // Trough: full width, rounded.
  append_rounded_color (snapshot, &st.trough_color,
                        0, cy - st.trough_height / 2.0,
                        w, st.trough_height, trough_r);

  // Highlight: from the origin (0) to the handle.
  if (cx > 0)
    append_rounded_color (snapshot, &st.highlight_color,
                          0, cy - st.trough_height / 2.0,
                          cx, st.trough_height, trough_r);

  // Handle: white circle.
  if (w > 0)
    append_rounded_color (snapshot, &st.handle_color,
                          cx - st.handle_radius,
                          cy - st.handle_radius,
                          2.0 * st.handle_radius,
                          2.0 * st.handle_radius,
                          (float)st.handle_radius);
}

static void
winome_quick_slider_measure (GtkWidget *widget G_GNUC_UNUSED,
                             GtkOrientation orientation,
                             int for_size G_GNUC_UNUSED,
                             int *minimum, int *natural,
                             int *minimum_baseline, int *natural_baseline)
{
  const SliderTheme &st = get_slider_theme ();
  if (orientation == GTK_ORIENTATION_HORIZONTAL) {
    *minimum = 0;
    *natural = 150;
  } else {
    int h = (int)(2.0 * st.handle_radius + 4.0 + 0.5);
    *minimum = h;
    *natural = h;
  }
  if (minimum_baseline)
    *minimum_baseline = -1;
  if (natural_baseline)
    *natural_baseline = -1;
}

static void
winome_quick_slider_init (WinomeQuickSlider *self)
{
  GtkWidget *widget = GTK_WIDGET (self);
  GtkGesture *gesture;

  self->value = 0.0;
  self->dragging = FALSE;

  gesture = gtk_gesture_drag_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (gesture), 0);
  g_signal_connect (gesture, "drag-begin",
                    G_CALLBACK (on_slider_drag_begin), self);
  g_signal_connect (gesture, "drag-update",
                    G_CALLBACK (on_slider_drag_update), self);
  g_signal_connect (gesture, "drag-end",
                    G_CALLBACK (on_slider_drag_end), self);
  gtk_widget_add_controller (widget, GTK_EVENT_CONTROLLER (gesture));

  gesture = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (gesture), 0);
  g_signal_connect (gesture, "pressed",
                    G_CALLBACK (on_slider_pressed), self);
  gtk_widget_add_controller (widget, GTK_EVENT_CONTROLLER (gesture));

  gtk_widget_set_focusable (widget, TRUE);
  g_live_sliders.push_back (widget);
}

static void
winome_quick_slider_dispose (GObject *object)
{
  GtkWidget *widget = GTK_WIDGET (object);
  g_live_sliders.erase (
      std::remove (g_live_sliders.begin (), g_live_sliders.end (), widget),
      g_live_sliders.end ());
  G_OBJECT_CLASS (winome_quick_slider_parent_class)->dispose (object);
}

static void
winome_quick_slider_class_init (WinomeQuickSliderClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  object_class->dispose = winome_quick_slider_dispose;
  widget_class->snapshot = winome_quick_slider_snapshot;
  widget_class->measure = winome_quick_slider_measure;
  gtk_widget_class_set_css_name (widget_class, "slider");

  slider_signals[SLIDER_VALUE_CHANGED] =
      g_signal_new ("value-changed",
                    G_TYPE_FROM_CLASS (klass),
                    G_SIGNAL_RUN_LAST,
                    0, NULL, NULL, NULL,
                    G_TYPE_NONE, 0);
}

static GtkWidget *
quick_slider_widget_new (void)
{
  return GTK_WIDGET (g_object_new (winome_quick_slider_get_type (), NULL));
}

static void
quick_slider_set_value (GtkWidget *slider, double value)
{
  WinomeQuickSlider *self = WINOME_QUICK_SLIDER (slider);
  value = CLAMP (value, 0.0, 1.0);
  if (value != self->value) {
    self->value = value;
    gtk_widget_queue_draw (slider);
  }
}

static double
quick_slider_get_value (GtkWidget *slider)
{
  return WINOME_QUICK_SLIDER (slider)->value;
}

static gboolean
quick_slider_is_dragging (GtkWidget *slider)
{
  return slider != NULL && WINOME_QUICK_SLIDER (slider)->dragging;
}

static void
quick_slider_connect_value_changed (GtkWidget *slider,
                                    GCallback callback, gpointer data)
{
  g_signal_connect (slider, "value-changed", callback, data);
}

static GtkWidget *
make_quick_slider (const char *icon_name, GtkWidget **slider_out,
                   GtkWidget **icon_out, GtkWidget **button_out,
                   GtkWidget **menu_button_out = NULL)
{
  GtkWidget *box;
  GtkWidget *icon_button;
  GtkWidget *icon;
  GtkWidget *slider_bin;
  GtkWidget *slider;

  box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_add_css_class (box, "quick-slider");

  icon_button = gtk_button_new ();
  gtk_widget_add_css_class (icon_button, "icon-button");
  gtk_widget_add_css_class (icon_button, "flat");
  gtk_widget_set_focus_on_click (icon_button, FALSE);
  gtk_widget_set_valign (icon_button, GTK_ALIGN_CENTER);

  icon = gtk_image_new_from_icon_name (icon_name);
  gtk_image_set_pixel_size (GTK_IMAGE (icon), QUICK_ICON_SIZE);
  gtk_widget_set_halign (icon, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (icon, GTK_ALIGN_CENTER);
  gtk_button_set_child (GTK_BUTTON (icon_button), icon);

  gtk_box_append (GTK_BOX (box), icon_button);

  slider_bin = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (slider_bin, "slider-bin");
  gtk_widget_set_hexpand (slider_bin, TRUE);
  gtk_widget_set_valign (slider_bin, GTK_ALIGN_CENTER);

  slider = quick_slider_widget_new ();
  gtk_widget_set_hexpand (slider, TRUE);
  gtk_widget_set_valign (slider, GTK_ALIGN_CENTER);
  gtk_widget_set_halign (slider, GTK_ALIGN_FILL);
  gtk_box_append (GTK_BOX (slider_bin), slider);

  gtk_box_append (GTK_BOX (box), slider_bin);

  if (menu_button_out != NULL) {
    GtkWidget *menu_btn = gtk_button_new ();
    gtk_widget_add_css_class (menu_btn, "icon-button");
    gtk_widget_add_css_class (menu_btn, "flat");
    gtk_widget_set_focus_on_click (menu_btn, FALSE);
    gtk_widget_set_valign (menu_btn, GTK_ALIGN_CENTER);

    GtkWidget *arrow = gtk_image_new_from_icon_name ("go-next-symbolic");
    gtk_image_set_pixel_size (GTK_IMAGE (arrow), QUICK_ICON_SIZE);
    gtk_widget_set_halign (arrow, GTK_ALIGN_CENTER);
    gtk_widget_set_valign (arrow, GTK_ALIGN_CENTER);
    gtk_button_set_child (GTK_BUTTON (menu_btn), arrow);

    gtk_box_append (GTK_BOX (box), menu_btn);
    *menu_button_out = menu_btn;
  }

  if (slider_out)
    *slider_out = slider;
  if (icon_out)
    *icon_out = icon;
  if (button_out)
    *button_out = icon_button;

  return box;
}

// A round .icon-button with a centered 16px symbolic icon (the system item's
// screenshot/settings/lock/power buttons). Built manually so GTK4's
// button-with-icon child cannot stretch the icon to fill the button.
static GtkWidget *
make_icon_button (const char *icon_name)
{
  GtkWidget *button;
  GtkWidget *icon;

  button = gtk_button_new ();
  gtk_widget_add_css_class (button, "icon-button");
  gtk_widget_set_focus_on_click (button, FALSE);
  gtk_widget_set_hexpand (button, FALSE);

  icon = gtk_image_new_from_icon_name (icon_name);
  gtk_image_set_pixel_size (GTK_IMAGE (icon), QUICK_ICON_SIZE);
  gtk_widget_set_halign (icon, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (icon, GTK_ALIGN_CENTER);
  gtk_button_set_child (GTK_BUTTON (button), icon);

  return button;
}

// --- Icon helpers ------------------------------------------------------------

static const char *
volume_icon_name (double volume, bool muted)
{
  static const char *icons[] = {
    "audio-volume-muted-symbolic",
    "audio-volume-low-symbolic",
    "audio-volume-medium-symbolic",
    "audio-volume-high-symbolic",
    "audio-volume-overamplified-symbolic",
  };

  if (muted || volume <= 0.0)
    return icons[0];

  int n = (int) ceil (3.0 * volume);
  if (n < 1)
    n = 1;
  if (n > 4)
    n = 4;
  return icons[n];
}

static const char *
battery_icon_name (const winome::BatteryStatus &battery)
{
  static char name[64];
  int level = battery.percentage / 10 * 10;
  if (level > 100)
    level = 100;
  const char *suffix = battery.charging ? "-charging-symbolic" : "-symbolic";
  snprintf (name, sizeof (name), "battery-level-%d%s", level, suffix);
  return name;
}

// --- Callbacks ---------------------------------------------------------------

static void
on_volume_changed (GtkWidget *slider G_GNUC_UNUSED, gpointer G_GNUC_UNUSED user_data)
{
  winome::set_volume (quick_slider_get_value (slider));
}

static void
on_volume_mute_clicked (GtkButton *button G_GNUC_UNUSED, gpointer user_data)
{
  winome::toggle_mute ();
  winome_quick_settings_refresh (GTK_WIDGET (user_data));
}

static void
on_brightness_changed (GtkWidget *slider, gpointer G_GNUC_UNUSED user_data)
{
  winome::set_brightness_async (quick_slider_get_value (slider));
}

static void
on_screenshot_clicked (GtkButton *button,
                       gpointer G_GNUC_UNUSED user_data)
{
  schedule_qs_post_action_unhover (GTK_WIDGET (button), 0);
  std::thread ([] {
    CoInitializeEx (nullptr, COINIT_APARTMENTTHREADED);
    ShellExecuteW (nullptr, L"open", L"ms-screenclip:", nullptr, nullptr,
                   SW_SHOWNORMAL);
    CoUninitialize ();
  }).detach ();
}

static bool
file_exists_w (const std::wstring &p)
{
  const DWORD attr = GetFileAttributesW (p.c_str ());
  return attr != INVALID_FILE_ATTRIBUTES &&
         (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

static bool
is_winome_repo_root_w (const std::wstring &dir)
{
  return !dir.empty () &&
         file_exists_w (dir + L"\\build.sh") &&
         file_exists_w (dir + L"\\meson.build");
}

static std::wstring
find_repo_root_from_exe (const std::wstring &exe_path)
{
  std::wstring cur = exe_path;
  for (int depth = 0; depth < 7; ++depth) {
    const size_t sep = cur.find_last_of (L"\\/");
    if (sep == std::wstring::npos || sep == 0)
      break;
    cur.resize (sep);
    if (is_winome_repo_root_w (cur))
      return cur;
  }
  return {};
}

static void
persist_dev_repo_root_if_found ()
{
  wchar_t exe_buf[MAX_PATH * 2] = {};
  const DWORD n = GetModuleFileNameW (nullptr, exe_buf, MAX_PATH * 2);
  if (n == 0 || n >= MAX_PATH * 2)
    return;
  const std::wstring repo = find_repo_root_from_exe (std::wstring (exe_buf, n));
  if (repo.empty ())
    return;
  HKEY hk = nullptr;
  if (RegCreateKeyExW (HKEY_CURRENT_USER, L"Software\\WINOME", 0, nullptr, 0,
                       KEY_SET_VALUE, nullptr, &hk, nullptr) == ERROR_SUCCESS &&
      hk != nullptr) {
    const DWORD bytes =
        static_cast<DWORD> ((repo.size () + 1) * sizeof (wchar_t));
    RegSetValueExW (hk, L"DevRepoDir", 0, REG_SZ,
                    reinterpret_cast<const BYTE *> (repo.c_str ()), bytes);
    RegCloseKey (hk);
  }
}

static std::wstring
resolve_dev_repo_root (const std::wstring &exe_path)
{
  std::wstring repo = find_repo_root_from_exe (exe_path);
  if (!repo.empty ())
    return repo;
  wchar_t env_buf[MAX_PATH * 2] = {};
  const DWORD en =
      GetEnvironmentVariableW (L"WINOME_REPO_DIR", env_buf, MAX_PATH * 2);
  if (en > 0 && en < MAX_PATH * 2) {
    std::wstring cand (env_buf, en);
    if (is_winome_repo_root_w (cand))
      return cand;
  }
  wchar_t reg_buf[MAX_PATH * 2] = {};
  DWORD sz = sizeof (reg_buf);
  DWORD type = 0;
  if (RegGetValueW (HKEY_CURRENT_USER, L"Software\\WINOME", L"DevRepoDir",
                    RRF_RT_REG_SZ, &type, reg_buf, &sz) == ERROR_SUCCESS) {
    std::wstring cand (reg_buf);
    if (is_winome_repo_root_w (cand))
      return cand;
  }
  return {};
}

static std::wstring
resolve_msys2_bash_exe (const std::wstring &repo_dir)
{
  std::vector<std::wstring> cands;
  wchar_t env_buf[MAX_PATH * 2] = {};
  const DWORD en =
      GetEnvironmentVariableW (L"MSYS2_ROOT", env_buf, MAX_PATH * 2);
  if (en > 0 && en < MAX_PATH * 2)
    cands.push_back (std::wstring (env_buf, en) + L"\\usr\\bin\\bash.exe");
  if (repo_dir.size () >= 2 && repo_dir[1] == L':') {
    std::wstring same_drv;
    same_drv.push_back (repo_dir[0]);
    same_drv += L":\\msys64\\usr\\bin\\bash.exe";
    cands.push_back (same_drv);
  }
  cands.push_back (L"E:\\msys64\\usr\\bin\\bash.exe");
  cands.push_back (L"C:\\msys64\\usr\\bin\\bash.exe");
  cands.push_back (L"D:\\msys64\\usr\\bin\\bash.exe");
  for (const auto &c : cands) {
    if (file_exists_w (c))
      return c;
  }
  wchar_t found[MAX_PATH * 2] = {};
  if (SearchPathW (nullptr, L"bash.exe", nullptr, MAX_PATH * 2, found, nullptr) >
      0) {
    return std::wstring (found);
  }
  return {};
}

static std::wstring
escape_posix_single_quoted (const std::wstring &s)
{
  std::wstring out;
  out.reserve (s.size () + 8);
  for (wchar_t ch : s) {
    if (ch == L'\'')
      out += L"'\\''";
    else
      out.push_back (ch);
  }
  return out;
}

static void
on_dev_rebuild_restart_clicked (GtkButton *button,
                                gpointer G_GNUC_UNUSED user_data)
{
  schedule_qs_post_action_unhover (GTK_WIDGET (button), 0);
  static std::atomic<int64_t> s_last_launch_us{0};
  const int64_t now_us = g_get_monotonic_time ();
  const int64_t prev_us = s_last_launch_us.load (std::memory_order_acquire);
  if (prev_us > 0 && (now_us - prev_us) < 3000000LL)
    return;
  s_last_launch_us.store (now_us, std::memory_order_release);

  winome_shell_panel_close_popovers ();
  const bool zh = winome::is_zh ();

  std::thread ([zh] {
    wchar_t exe_buf[MAX_PATH * 2] = {};
    const DWORD n = GetModuleFileNameW (nullptr, exe_buf, MAX_PATH * 2);
    const std::wstring exe_path =
        (n > 0 && n < MAX_PATH * 2) ? std::wstring (exe_buf, n) : std::wstring ();
    const std::wstring repo_dir = resolve_dev_repo_root (exe_path);
    if (repo_dir.empty ()) {
      MessageBoxW (
          nullptr,
          zh ? L"未找到 WINOME 源码目录（缺少 build.sh / meson.build）。\n"
               L"请从构建目录运行一次，或设置环境变量 WINOME_REPO_DIR。"
             : L"WINOME source repository (build.sh / meson.build) not found.\n"
               L"Run once from a build directory or set WINOME_REPO_DIR.",
          L"WINOME Dev Rebuild", MB_OK | MB_ICONWARNING | MB_TOPMOST);
      return;
    }

    const std::wstring bash_exe = resolve_msys2_bash_exe (repo_dir);
    if (bash_exe.empty ()) {
      MessageBoxW (
          nullptr,
          zh ? L"未找到 MSYS2 bash.exe（默认路径 E:\\msys64\\usr\\bin\\bash.exe 或 C:\\msys64\\usr\\bin\\bash.exe）。\n"
               L"可设置环境变量 MSYS2_ROOT 指定安装目录。"
             : L"MSYS2 bash.exe not found.\n"
               L"Set MSYS2_ROOT to your MSYS2 installation directory.",
          L"WINOME Dev Rebuild", MB_OK | MB_ICONWARNING | MB_TOPMOST);
      return;
    }

    const std::string scheme = winome::infer_dev_build_scheme_from_path (exe_path);
    const std::wstring wscheme (scheme.begin (), scheme.end ());
    const std::wstring posix_repo =
        escape_posix_single_quoted (winome::win_path_to_msys_posix (repo_dir));

    std::wstring cmd = L"\"";
    cmd += bash_exe;
    cmd += L"\" -lc \"export MSYSTEM=UCRT64; cd '";
    cmd += posix_repo;
    cmd += L"' && ./build.sh ";
    cmd += wscheme;
    cmd += L"; rc=$?; if [ $rc -ne 0 ]; then echo ''; echo '[WINOME] Build failed (exit '$rc'). Press Enter to close...'; read -r _; fi\"";

    STARTUPINFOW si{};
    si.cb = sizeof (si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNORMAL;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd_mut (cmd.begin (), cmd.end ());
    cmd_mut.push_back (L'\0');

    // Launch in a detached console outside any job object so dev-hotswap.py
    // can gracefully shut down this winome.exe without terminating the build.
    DWORD flags = CREATE_NEW_CONSOLE | CREATE_NEW_PROCESS_GROUP |
                  CREATE_BREAKAWAY_FROM_JOB;
    BOOL ok = CreateProcessW (bash_exe.c_str (), cmd_mut.data (), nullptr,
                              nullptr, FALSE, flags, nullptr,
                              repo_dir.c_str (), &si, &pi);
    if (!ok) {
      flags = CREATE_NEW_CONSOLE | CREATE_NEW_PROCESS_GROUP;
      ok = CreateProcessW (bash_exe.c_str (), cmd_mut.data (), nullptr, nullptr,
                           FALSE, flags, nullptr, repo_dir.c_str (), &si, &pi);
    }
    if (ok) {
      CloseHandle (pi.hThread);
      CloseHandle (pi.hProcess);
      g_print ("[dev-rebuild] launched %s build in %ls\n", scheme.c_str (),
               repo_dir.c_str ());
    } else {
      const DWORD gle = GetLastError ();
      g_print ("[dev-rebuild] CreateProcessW failed gle=%lu\n",
               static_cast<unsigned long> (gle));
    }
  }).detach ();
}

static void
on_cast_toggled (GtkToggleButton *button, gpointer G_GNUC_UNUSED user_data)
{
  if (!gtk_toggle_button_get_active (button))
    return;
  gtk_toggle_button_set_active (button, FALSE);
  schedule_qs_post_action_unhover (GTK_WIDGET (button), 0);
  winome_shell_panel_close_popovers ();
  winome::win_event_hook_allow_native_flyout (10000);
  winome::NativeTaskbar::suspend_keeper_ms (3000);
  std::thread ([] {
    CoInitializeEx (nullptr, COINIT_APARTMENTTHREADED);
    ShellExecuteW (nullptr, L"open",
                   L"ms-settings-connectabledevices:devicediscovery",
                   nullptr, nullptr, SW_SHOWNORMAL);
    CoUninitialize ();
  }).detach ();
}

static void
on_settings_clicked (GtkButton *button,
                     gpointer G_GNUC_UNUSED user_data)
{
  if (button != nullptr) {
    const gint64 last_lp = static_cast<gint64> (reinterpret_cast<intptr_t> (
        g_object_get_data (G_OBJECT (button), "winome-qs-lp-us")));
    if (last_lp > 0 && (g_get_monotonic_time () - last_lp) < 600000) {
      g_object_set_data (G_OBJECT (button), "winome-qs-lp-us", nullptr);
      return;
    }
  }
  schedule_qs_post_action_unhover (GTK_WIDGET (button), 0);
  winome_shell_panel_close_popovers ();
  winome::open_settings_window ();
}

static const char *
dark_mode_subtitle (bool apps_dark, bool sys_dark)
{
  if (apps_dark && sys_dark)
    return tr ("Dark", "深色");
  if (!apps_dark && !sys_dark)
    return tr ("Light", "浅色");
  if (!apps_dark && sys_dark)
    return tr ("Light Apps · Dark System", "浅色应用 · 深色系统");
  return tr ("Dark Apps · Light System", "深色应用 · 浅色系统");
}

static void
on_dark_mode_toggled (GtkToggleButton *button, gpointer user_data)
{
  winome::set_dark_mode (gtk_toggle_button_get_active (button) != FALSE);
  if (user_data != nullptr)
    winome_quick_settings_refresh (GTK_WIDGET (user_data));
}

enum DarkModeMenuAction {
  DARK_ACTION_APPS_LIGHT = 1,
  DARK_ACTION_APPS_DARK,
  DARK_ACTION_SYS_LIGHT,
  DARK_ACTION_SYS_DARK,
  DARK_ACTION_OPEN_SETTINGS,
};

struct DarkModeMenuTarget {
  DarkModeMenuAction action;
  GtkWidget *panel;
};

static void
on_dark_mode_menu_activate (gpointer user_data)
{
  auto *t = static_cast<DarkModeMenuTarget *> (user_data);
  if (t == nullptr)
    return;
  switch (t->action) {
  case DARK_ACTION_APPS_LIGHT:
    winome::set_app_dark_mode (false);
    break;
  case DARK_ACTION_APPS_DARK:
    winome::set_app_dark_mode (true);
    break;
  case DARK_ACTION_SYS_LIGHT:
    winome::set_system_dark_mode (false);
    break;
  case DARK_ACTION_SYS_DARK:
    winome::set_system_dark_mode (true);
    break;
  case DARK_ACTION_OPEN_SETTINGS:
    winome_shell_panel_close_popovers ();
    winome::open_settings_panel ("appearance");
    return;
  }
  if (t->panel != nullptr)
    winome_quick_settings_refresh (t->panel);
}

static GtkWidget *
build_dark_mode_menu (gpointer user_data)
{
  GtkWidget *panel = GTK_WIDGET (user_data);
  bool apps_dark = false;
  bool sys_dark = false;
  winome::get_theme_modes (&apps_dark, &sys_dark);

  auto *targets = g_new0 (DarkModeMenuTarget, 5);
  targets[0] = {DARK_ACTION_APPS_LIGHT, panel};
  targets[1] = {DARK_ACTION_APPS_DARK, panel};
  targets[2] = {DARK_ACTION_SYS_LIGHT, panel};
  targets[3] = {DARK_ACTION_SYS_DARK, panel};
  targets[4] = {DARK_ACTION_OPEN_SETTINGS, panel};

  WinomeMenuEntry items[7] = {};
  items[0].label = tr ("Light Apps", "浅色应用主题");
  items[0].icon_name = "weather-clear-symbolic";
  items[0].checked = !apps_dark ? TRUE : FALSE;
  items[0].callback = on_dark_mode_menu_activate;
  items[0].user_data = &targets[0];

  items[1].label = tr ("Dark Apps", "深色应用主题");
  items[1].icon_name = "dark-mode-symbolic";
  items[1].checked = apps_dark ? TRUE : FALSE;
  items[1].callback = on_dark_mode_menu_activate;
  items[1].user_data = &targets[1];

  items[2].label = nullptr;  // separator

  items[3].label = tr ("Light System", "浅色系统主题");
  items[3].icon_name = "weather-clear-symbolic";
  items[3].checked = !sys_dark ? TRUE : FALSE;
  items[3].callback = on_dark_mode_menu_activate;
  items[3].user_data = &targets[2];

  items[4].label = tr ("Dark System", "深色系统主题");
  items[4].icon_name = "dark-mode-symbolic";
  items[4].checked = sys_dark ? TRUE : FALSE;
  items[4].callback = on_dark_mode_menu_activate;
  items[4].user_data = &targets[3];

  items[5].label = nullptr;  // separator

  items[6].label = tr ("Color Settings", "颜色设置");
  items[6].icon_name = "preferences-system-symbolic";
  items[6].checked = FALSE;
  items[6].callback = on_dark_mode_menu_activate;
  items[6].user_data = &targets[4];

  GtkWidget *menu = build_quick_menu_full (
      items, G_N_ELEMENTS (items), "dark-mode-symbolic",
      tr ("Dark Style", "深色主题"), dark_mode_subtitle (apps_dark, sys_dark),
      (apps_dark || sys_dark) ? TRUE : FALSE);
  g_object_set_data_full (G_OBJECT (menu), "dark-mode-targets", targets, g_free);
  return menu;
}

static const char *
ws_mode_icon (const std::string &mode)
{
  if (mode == "primary_only")
    return "video-single-display-symbolic";
  if (mode == "span")
    return "view-dual-symbolic";
  return "video-joined-displays-symbolic";
}

static const char *
ws_mode_short_label (const std::string &mode)
{
  if (mode == "primary_only")
    return tr ("Primary Only", "仅主屏切换");
  if (mode == "span")
    return tr ("Span All", "全局同步");
  return tr ("Independent", "独立切换");
}

static const char *
ws_mode_pill_subtitle (bool linked, const std::string &mode)
{
  if (!linked) {
    if (mode == "primary_only")
      return tr ("Solo · Primary", "单开·主屏");
    if (mode == "span")
      return tr ("Solo · Span", "单开·同步");
    return tr ("Solo · Indep.", "单开·独立");
  }
  if (mode == "primary_only")
    return tr ("Linked · Primary", "联动·主屏");
  if (mode == "span")
    return tr ("Linked · Span", "联动·同步");
  return tr ("Linked · Indep.", "联动·独立");
}

static void refresh_all_quick_settings_instances (GtkWidget *preferred_panel);

static void
apply_ws_mode (const char *mode, GtkWidget *panel)
{
  if (mode == nullptr)
    return;
  const bool selecting_primary_only = (strcmp (mode, "primary_only") == 0);
  HMONITOR trigger_mon = nullptr;
  if (selecting_primary_only && panel != nullptr)
    trigger_mon = winome::monitor_manager_monitor_for_widget (panel);

  winome::WinomeConfig cfg = winome::get_config ();
  const bool mode_changed = (cfg.multi_monitor_workspace_mode != mode);
  if (selecting_primary_only && trigger_mon != nullptr)
    winome::monitor_manager_set_shell_primary_monitor (trigger_mon, true);
  if (mode_changed) {
    cfg.multi_monitor_workspace_mode = mode;
    winome::update_config (cfg);
  }
  refresh_all_quick_settings_instances (panel);
}

static void
on_ws_mode_toggled (GtkToggleButton *button, gpointer user_data)
{
  winome::WinomeConfig cfg = winome::get_config ();
  const bool linked = gtk_toggle_button_get_active (button) != FALSE;
  if (cfg.multi_monitor_overview_linked != linked) {
    cfg.multi_monitor_overview_linked = linked;
    winome::update_config (cfg);
  }
  refresh_all_quick_settings_instances (GTK_WIDGET (user_data));
}

struct WsModeMenuTarget {
  const char *mode;
  bool open_settings;
  GtkWidget *panel;
};

static void
on_ws_mode_menu_activate (gpointer user_data)
{
  auto *t = static_cast<WsModeMenuTarget *> (user_data);
  if (t == nullptr)
    return;
  if (t->open_settings) {
    winome_shell_panel_close_popovers ();
    winome::open_settings_window_page ("behavior");
    return;
  }
  apply_ws_mode (t->mode, t->panel);
}

static GtkWidget *
build_ws_mode_menu (gpointer user_data)
{
  GtkWidget *panel = GTK_WIDGET (user_data);
  const std::string cur = winome::get_config ().multi_monitor_workspace_mode;

  auto *targets = g_new0 (WsModeMenuTarget, 4);
  targets[0] = {"independent", false, panel};
  targets[1] = {"primary_only", false, panel};
  targets[2] = {"span", false, panel};
  targets[3] = {nullptr, true, panel};

  WinomeMenuEntry items[5] = {};
  items[0].label = tr ("Independent (Per-Monitor)", "各屏独立工作区");
  items[0].icon_name = "video-joined-displays-symbolic";
  items[0].checked = (cur == "independent") ? TRUE : FALSE;
  items[0].callback = on_ws_mode_menu_activate;
  items[0].user_data = &targets[0];

  items[1].label = tr ("Primary Only (GNOME Default)", "仅主屏切换（副屏固定）");
  items[1].icon_name = "video-single-display-symbolic";
  items[1].checked = (cur == "primary_only") ? TRUE : FALSE;
  items[1].callback = on_ws_mode_menu_activate;
  items[1].user_data = &targets[1];

  items[2].label = tr ("Span All Displays", "所有显示器同步切换");
  items[2].icon_name = "view-dual-symbolic";
  items[2].checked = (cur == "span") ? TRUE : FALSE;
  items[2].callback = on_ws_mode_menu_activate;
  items[2].user_data = &targets[2];

  items[3].label = nullptr;  // separator

  items[4].label = tr ("Multi-Monitor Settings", "多显示器设置");
  items[4].icon_name = "preferences-system-symbolic";
  items[4].checked = FALSE;
  items[4].callback = on_ws_mode_menu_activate;
  items[4].user_data = &targets[3];

  GtkWidget *menu = build_quick_menu_full (
      items, G_N_ELEMENTS (items), ws_mode_icon (cur),
      tr ("Workspace Mode", "工作区模式"), ws_mode_short_label (cur),
      TRUE);
  g_object_set_data_full (G_OBJECT (menu), "ws-mode-targets", targets, g_free);
  return menu;
}

static void wifi_menu_refresh_async (struct WifiMenu *m, gboolean trigger_scan);
static void bluetooth_menu_refresh_async (struct BluetoothMenu *m, bool issue_inquiry);

struct WlanToggleTaskResult {
  GtkWidget *panel;
  GtkWidget *button;
  gboolean   active;
};

static gboolean
idle_wlan_toggle_done (gpointer user_data)
{
  auto *res = static_cast<WlanToggleTaskResult *> (user_data);
  if (res->button != nullptr) {
    gtk_widget_set_sensitive (res->button, TRUE);
    g_object_unref (res->button);
  }
  if (res->panel != nullptr) {
    winome_quick_settings_refresh (res->panel);
    GtkWidget *drawer = quick_settings_open_drawer_child (res->panel);
    if (drawer != nullptr) {
      auto *wm = static_cast<WifiMenu *> (
          g_object_get_data (G_OBJECT (drawer), "wifi-menu"));
      if (wm != nullptr)
        wifi_menu_refresh_async (wm, res->active);
    }
    g_object_unref (res->panel);
  }
  delete res;
  return G_SOURCE_REMOVE;
}

static void
on_wlan_toggled (GtkToggleButton *button, gpointer user_data)
{
  const gboolean active = gtk_toggle_button_get_active (button);
  gtk_widget_set_sensitive (GTK_WIDGET (button), FALSE);
  GtkWidget *panel = user_data != nullptr
                         ? GTK_WIDGET (g_object_ref (G_OBJECT (user_data)))
                         : nullptr;
  GtkWidget *btn = GTK_WIDGET (g_object_ref (G_OBJECT (button)));
  std::thread ([active, panel, btn] () {
    winome_wifi_set_enabled (active);
    auto *res = new WlanToggleTaskResult{panel, btn, active};
    g_idle_add (idle_wlan_toggle_done, res);
  }).detach ();
}

struct BluetoothTaskResult {
  GtkWidget *panel;
  GtkWidget *button;
  bool       ok;
};

static gboolean
idle_bluetooth_task_done (gpointer user_data)
{
  BluetoothTaskResult *res = static_cast<BluetoothTaskResult *> (user_data);
  if (res->button != nullptr)
    gtk_widget_set_sensitive (res->button, TRUE);
  if (res->panel != nullptr) {
    winome_quick_settings_refresh (res->panel);
    GtkWidget *drawer = quick_settings_open_drawer_child (res->panel);
    if (drawer != nullptr) {
      auto *bm = static_cast<BluetoothMenu *> (
          g_object_get_data (G_OBJECT (drawer), "bluetooth-menu"));
      if (bm != nullptr)
        bluetooth_menu_refresh_async (bm, false);
    }
    g_object_unref (res->panel);
  }
  if (res->button != nullptr)
    g_object_unref (res->button);
  if (!res->ok) {
    winome::notify_shell (
        tr ("Bluetooth", "蓝牙"),
        tr ("Could not change Bluetooth radio state.",
            "无法切换蓝牙开关状态。"),
        "WINOME");
  }
  delete res;
  return G_SOURCE_REMOVE;
}

static void
on_bluetooth_toggled (GtkToggleButton *button, gpointer user_data)
{
  const bool active = gtk_toggle_button_get_active (button) != FALSE;
  gtk_widget_set_sensitive (GTK_WIDGET (button), FALSE);
  GtkWidget *panel = user_data != nullptr
                         ? GTK_WIDGET (g_object_ref (G_OBJECT (user_data)))
                         : nullptr;
  GtkWidget *btn = GTK_WIDGET (g_object_ref (G_OBJECT (button)));
  std::thread ([active, panel, btn] () {
    bool ok = winome::set_bluetooth_enabled (active);
    auto *res = new BluetoothTaskResult{panel, btn, ok};
    g_idle_add (idle_bluetooth_task_done, res);
  }).detach ();
}

static void
on_night_light_toggled (GtkToggleButton *button,
                        gpointer G_GNUC_UNUSED user_data)
{
  winome::set_night_light (gtk_toggle_button_get_active (button) != FALSE);
}

static void
on_dnd_toggled (GtkToggleButton *button, gpointer G_GNUC_UNUSED user_data)
{
  winome::set_do_not_disturb (gtk_toggle_button_get_active (button) != FALSE);
  winome::notifications_notify_dnd_changed ();
}

struct AirplaneToggleTaskResult {
  GtkWidget *panel;
  GtkWidget *button;
};

static gboolean
idle_airplane_toggle_done (gpointer user_data)
{
  auto *res = static_cast<AirplaneToggleTaskResult *> (user_data);
  if (res->button != nullptr) {
    gtk_widget_set_sensitive (res->button, TRUE);
    g_object_unref (res->button);
  }
  if (res->panel != nullptr) {
    winome_quick_settings_refresh (res->panel);
    g_object_unref (res->panel);
  }
  delete res;
  return G_SOURCE_REMOVE;
}

static void
on_airplane_toggled (GtkToggleButton *button, gpointer user_data)
{
  const bool active = gtk_toggle_button_get_active (button) != FALSE;
  gtk_widget_set_sensitive (GTK_WIDGET (button), FALSE);
  GtkWidget *panel = user_data != nullptr
                         ? GTK_WIDGET (g_object_ref (G_OBJECT (user_data)))
                         : nullptr;
  GtkWidget *btn = GTK_WIDGET (g_object_ref (G_OBJECT (button)));
  std::thread ([active, panel, btn] () {
    winome::set_airplane_mode (active);
    auto *res = new AirplaneToggleTaskResult{panel, btn};
    g_idle_add (idle_airplane_toggle_done, res);
  }).detach ();
}

static void
on_lock_clicked (GtkButton *button, gpointer G_GNUC_UNUSED user_data)
{
  schedule_qs_post_action_unhover (GTK_WIDGET (button), 0);
  winome::lock_screen ();
}

// --- QuickSettingsGrid -------------------------------------------------------
//
// Port of the native QuickSettingsLayout (quickSettings.js) into a custom
// widget. GtkGrid would work, but it distributes surplus height to rows that
// report expand and misaligns the toggle capsules; the native layout sizes
// each row to its natural height and gives each child exactly its share, while
// expanding any active QuickToggleMenu inline directly under its trigger row
// using upstream's two-phase choreography (height first while card is hidden,
// then opacity fade in place; opacity fade out first on close, then height).
//
// Layout (nColumns=2, row/column spacing 12px):
//   - Invisible children (e.g. missing brightness, Bluetooth, keyboard) are
//     skipped during row packing so remaining tiles pack without blank holes.
//   - Children with column-span 1 are capped horizontally at `.quick-toggle`'s
//     theme `max-width` (12em) resolved through StEngine.
//   - childWidth = floor((width - columnSpacing) / 2); a spanned child gets
//     childWidth * span + columnSpacing * (span - 1).

enum class DrawerPhase {
  Closed,
  OpeningHeight,
  OpeningFade,
  Open,
  ResizingOpen,
  ClosingFade,
  ClosingHeight,
};

static int
qs_toggle_max_width (void)
{
  winome::StEngine *e = winome::StEngine::get ();
  if (e == nullptr)
    return 176;
  winome::StEngine::Node toggle (*e, nullptr, "", "quick-toggle", "");
  double v = 0.0;
  if (toggle.lookup_length ("max-width", &v) && v > 0.0)
    return (int)(v + 0.5);
  return 176;
}

typedef struct {
  GtkWidget *widget;
  int col_span;
} QuickGridChild;

typedef struct {
  GtkWidget parent_instance;
  GPtrArray *children;
  GtkWidget *drawer_child;
  GtkWidget *drawer_anchor;
  GtkWidget *drawer_highlight;
  GtkWidget *pending_child;
  GtkWidget *pending_anchor;
  GtkWidget *pending_highlight;
  DrawerPhase drawer_phase;
  guint anim_tick_id;
  gint64 anim_start_us;
  int anim_duration_us;
  double anim_from;
  double anim_to;
  double drawer_slot_h;
  double drawer_opacity;
  int row_spacing;
  int column_spacing;
  int toggle_max_width;
} WinomeQuickSettingsGrid;

typedef struct {
  GtkWidgetClass parent_class;
} WinomeQuickSettingsGridClass;

#define WINOME_TYPE_QUICK_SETTINGS_GRID (winome_quick_settings_grid_get_type ())
#define WINOME_QUICK_SETTINGS_GRID(obj) (G_TYPE_CHECK_INSTANCE_CAST ((obj), \
    WINOME_TYPE_QUICK_SETTINGS_GRID, WinomeQuickSettingsGrid))

G_DEFINE_TYPE (WinomeQuickSettingsGrid, winome_quick_settings_grid, GTK_TYPE_WIDGET)

static void grid_start_anim (WinomeQuickSettingsGrid *self, DrawerPhase phase,
                             double from, double to, int duration_ms);

static gboolean
grid_is_opening_or_open (WinomeQuickSettingsGrid *self)
{
  return self->drawer_phase == DrawerPhase::OpeningHeight ||
         self->drawer_phase == DrawerPhase::OpeningFade ||
         self->drawer_phase == DrawerPhase::Open ||
         self->drawer_phase == DrawerPhase::ResizingOpen;
}

static void
grid_stop_anim (WinomeQuickSettingsGrid *self)
{
  if (self->anim_tick_id != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->anim_tick_id);
    self->anim_tick_id = 0;
  }
}

static void
grid_clear_pending (WinomeQuickSettingsGrid *self)
{
  g_clear_object (&self->pending_child);
  self->pending_anchor = NULL;
  self->pending_highlight = NULL;
}

static void
grid_detach_drawer (WinomeQuickSettingsGrid *self)
{
  if (self->drawer_child != NULL) {
    gtk_widget_unparent (self->drawer_child);
    self->drawer_child = NULL;
  }
  self->drawer_anchor = NULL;
  self->drawer_highlight = NULL;
}

// Measure natural height of the inline QuickToggleMenu card at @for_width.
static int
measure_drawer_content_height (WinomeQuickSettingsGrid *self, int for_width)
{
  if (self->drawer_child == NULL ||
      !gtk_widget_get_visible (self->drawer_child))
    return 0;
  int min_h = 0, nat_h = 0;
  gtk_widget_measure (self->drawer_child, GTK_ORIENTATION_VERTICAL,
                      for_width, &min_h, &nat_h, NULL, NULL);
  return MAX (min_h, nat_h);
}

// Extra grid height consumed by the inline drawer slot (top gap + menu height).
static int
grid_current_slot_height (WinomeQuickSettingsGrid *self, int for_width,
                          int anchor_row)
{
  if (anchor_row < 0 || self->drawer_child == NULL ||
      self->drawer_phase == DrawerPhase::Closed)
    return 0;

  if (self->drawer_phase == DrawerPhase::Open ||
      self->drawer_phase == DrawerPhase::ClosingFade) {
    int menu_h = measure_drawer_content_height (self, for_width);
    if (menu_h <= 0)
      return 0;
    int target = self->row_spacing + menu_h;
    self->drawer_slot_h = (double)target;
    return target;
  }

  return (int)(self->drawer_slot_h + 0.5);
}

static bool
widget_contains_descendant (GtkWidget *ancestor, GtkWidget *target)
{
  for (GtkWidget *cur = target; cur != NULL; cur = gtk_widget_get_parent (cur)) {
    if (cur == ancestor)
      return true;
  }
  return false;
}

static void
clear_dimmed_recursive (GtkWidget *w)
{
  if (w == NULL)
    return;
  gtk_widget_remove_css_class (w, "quick-settings-dimmed");
  for (GtkWidget *ch = gtk_widget_get_first_child (w); ch != NULL;
       ch = gtk_widget_get_next_sibling (ch)) {
    clear_dimmed_recursive (ch);
  }
}

static void
dim_siblings_except_target (GtkWidget *container, GtkWidget *target)
{
  if (container == NULL || target == NULL)
    return;
  for (GtkWidget *ch = gtk_widget_get_first_child (container); ch != NULL;
       ch = gtk_widget_get_next_sibling (ch)) {
    if (ch == target) {
      clear_dimmed_recursive (ch);
    } else if (widget_contains_descendant (ch, target)) {
      gtk_widget_remove_css_class (ch, "quick-settings-dimmed");
      dim_siblings_except_target (ch, target);
    } else {
      gtk_widget_add_css_class (ch, "quick-settings-dimmed");
    }
  }
}

static void
grid_set_dimmed (WinomeQuickSettingsGrid *self, GtkWidget *keep_clear,
                 GtkWidget *highlight = NULL)
{
  const bool menu_open = (keep_clear != NULL);
  for (GtkWidget *cur = GTK_WIDGET (self); cur != NULL;
       cur = gtk_widget_get_parent (cur)) {
    if (gtk_widget_has_css_class (cur, "quick-settings-popover-card")) {
      if (menu_open)
        gtk_widget_add_css_class (cur, "quick-settings-menu-open");
      else
        gtk_widget_remove_css_class (cur, "quick-settings-menu-open");
      break;
    }
  }
  for (guint i = 0; i < self->children->len; i++) {
    QuickGridChild *c =
        static_cast<QuickGridChild *> (g_ptr_array_index (self->children, i));
    if (keep_clear == NULL) {
      clear_dimmed_recursive (c->widget);
    } else if (c->widget != keep_clear) {
      clear_dimmed_recursive (c->widget);
      gtk_widget_add_css_class (c->widget, "quick-settings-dimmed");
    } else if (highlight != NULL && highlight != keep_clear &&
               widget_contains_descendant (keep_clear, highlight)) {
      // Multi-button header row (Item 12): dim sibling buttons inside the
      // header row so only the active trigger button (e.g. Power) stays bright.
      clear_dimmed_recursive (c->widget);
      dim_siblings_except_target (c->widget, highlight);
    } else {
      clear_dimmed_recursive (c->widget);
    }
  }
}

// Pack visible grid children into 2-column rows and report the row index
// containing @drawer_anchor (or -1).
static GList **
compute_rows (WinomeQuickSettingsGrid *self, int n_columns,
              int *n_rows_out, int *anchor_row_out)
{
  GList **rows = g_new0 (GList *, self->children->len + 1);
  int n_rows = 0;
  int line_index = 0;
  int anchor_row = -1;
  gboolean cur_has_anchor = FALSE;
  GList *cur = NULL;

  for (guint i = 0; i < self->children->len; i++) {
    QuickGridChild *c =
        static_cast<QuickGridChild *> (g_ptr_array_index (self->children, i));
    if (!gtk_widget_get_visible (c->widget))
      continue;

    int span = CLAMP (c->col_span, 1, n_columns);
    c->col_span = span;

    if (line_index == 0 || line_index + span > n_columns) {
      if (cur != NULL) {
        if (cur_has_anchor)
          anchor_row = n_rows;
        rows[n_rows++] = cur;
      }
      cur = NULL;
      cur_has_anchor = FALSE;
      line_index = 0;
    }

    if (c->widget == self->drawer_anchor)
      cur_has_anchor = TRUE;
    cur = g_list_append (cur, c);
    line_index = (line_index + span) % n_columns;
  }

  if (cur != NULL) {
    if (cur_has_anchor)
      anchor_row = n_rows;
    rows[n_rows++] = cur;
  }
  rows[n_rows] = NULL;

  if (n_rows_out != NULL)
    *n_rows_out = n_rows;
  if (anchor_row_out != NULL)
    *anchor_row_out = anchor_row;

  return rows;
}

// Return the packed row index of @target inside the grid, or -1.
static int
grid_find_row_for (WinomeQuickSettingsGrid *self, GtkWidget *target)
{
  if (target == NULL)
    return -1;
  int n_rows = 0;
  GList **rows = compute_rows (self, 2, &n_rows, NULL);
  int found = -1;
  for (int r = 0; r < n_rows; r++) {
    for (GList *l = rows[r]; l != NULL; l = l->next) {
      QuickGridChild *c = static_cast<QuickGridChild *> (l->data);
      if (c->widget == target)
        found = r;
    }
    g_list_free (rows[r]);
  }
  g_free (rows);
  return found;
}

// Compute full target slot height (top spacing + menu card) at current grid width.
static int
grid_target_slot_height (WinomeQuickSettingsGrid *self)
{
  int w = gtk_widget_get_width (GTK_WIDGET (self));
  int menu_h = measure_drawer_content_height (self, w > 0 ? w : -1);
  return menu_h > 0 ? (self->row_spacing + menu_h) : 0;
}

// Attach @menu under @anchor with opacity 0 and start Phase 1 (height expansion).
static void
grid_open_drawer_now (WinomeQuickSettingsGrid *self, GtkWidget *anchor,
                      GtkWidget *menu, double from_slot_h,
                      GtkWidget *highlight = NULL)
{
  grid_stop_anim (self);
  grid_detach_drawer (self);

  self->drawer_anchor = anchor;
  self->drawer_highlight = highlight;
  self->drawer_child = menu;
  gtk_widget_set_opacity (menu, 0.0);
  gtk_widget_set_can_target (menu, FALSE);
  gtk_widget_set_parent (menu, GTK_WIDGET (self));

  self->drawer_opacity = 0.0;
  self->drawer_slot_h = MAX (0.0, from_slot_h);
  grid_set_dimmed (self, anchor, highlight);

  int target_h = grid_target_slot_height (self);
  const int base_ms = winome::QUICK_SETTINGS_ANIMATION_TIME / 2;
  int dur_ms = base_ms;
  if (target_h > 0 && from_slot_h > 0.0) {
    double ratio = fabs ((double)target_h - from_slot_h) /
                   MAX ((double)target_h, from_slot_h);
    dur_ms = MAX (80, (int)(base_ms * ratio + 0.5));
  }
  grid_start_anim (self, DrawerPhase::OpeningHeight, self->drawer_slot_h,
                   (double)target_h, dur_ms);
}

static void
grid_promote_pending (WinomeQuickSettingsGrid *self, double from_slot_h)
{
  GtkWidget *anchor = self->pending_anchor;
  GtkWidget *highlight = self->pending_highlight;
  GtkWidget *menu = self->pending_child;
  self->pending_anchor = NULL;
  self->pending_highlight = NULL;
  self->pending_child = NULL;
  if (anchor == NULL || menu == NULL) {
    g_clear_object (&menu);
    return;
  }
  // grid_open_drawer_now parents @menu and sinks/uses the ref we transfer.
  GtkWidget *menu_unowned = menu;
  grid_open_drawer_now (self, anchor, menu_unowned, from_slot_h, highlight);
  g_object_unref (menu_unowned);
}

static gboolean
grid_on_anim_tick (GtkWidget *widget, GdkFrameClock *clock,
                   gpointer user_data G_GNUC_UNUSED)
{
  WinomeQuickSettingsGrid *self = WINOME_QUICK_SETTINGS_GRID (widget);
  const gint64 now = clock != NULL ? gdk_frame_clock_get_frame_time (clock)
                                   : g_get_monotonic_time ();
  if (self->anim_start_us == 0)
    self->anim_start_us = now;

  double t = 1.0;
  if (self->anim_duration_us > 0)
    t = (double)MAX ((gint64)0, now - self->anim_start_us) /
        (double)self->anim_duration_us;
  if (t >= 1.0)
    t = 1.0;

  const double e = winome::ease_sample (winome::Ease::ease_out_quad, t);
  const double val = self->anim_from + (self->anim_to - self->anim_from) * e;

  switch (self->drawer_phase) {
  case DrawerPhase::OpeningHeight:
  case DrawerPhase::ClosingHeight:
    self->drawer_slot_h = val;
    if (self->drawer_child != NULL && GTK_IS_WIDGET (self->drawer_child))
      gtk_widget_set_opacity (self->drawer_child, 0.0);
    gtk_widget_queue_resize (widget);
    winome_shell_panel_sync_popover_size (widget);
    break;
  case DrawerPhase::ResizingOpen:
    self->drawer_slot_h = val;
    if (self->drawer_child != NULL && GTK_IS_WIDGET (self->drawer_child) &&
        self->drawer_opacity < 1.0) {
      self->drawer_opacity =
          MIN (1.0, self->drawer_opacity + (1.0 - self->drawer_opacity) * e);
      gtk_widget_set_opacity (self->drawer_child, self->drawer_opacity);
    }
    gtk_widget_queue_resize (widget);
    winome_shell_panel_sync_popover_size (widget);
    break;
  case DrawerPhase::OpeningFade:
  case DrawerPhase::ClosingFade:
    self->drawer_opacity = CLAMP (val, 0.0, 1.0);
    if (self->drawer_child != NULL && GTK_IS_WIDGET (self->drawer_child))
      gtk_widget_set_opacity (self->drawer_child, self->drawer_opacity);
    break;
  case DrawerPhase::Closed:
  case DrawerPhase::Open:
    self->anim_tick_id = 0;
    return G_SOURCE_REMOVE;
  }

  if (t < 1.0)
    return G_SOURCE_CONTINUE;

  const DrawerPhase finished_phase = self->drawer_phase;
  self->anim_tick_id = 0;

  if (finished_phase == DrawerPhase::OpeningHeight) {
    self->drawer_slot_h = self->anim_to;
    self->drawer_opacity = 0.0;
    if (self->drawer_child != NULL && GTK_IS_WIDGET (self->drawer_child))
      gtk_widget_set_can_target (self->drawer_child, TRUE);
    gtk_widget_queue_resize (widget);
    winome_shell_panel_sync_popover_size (widget);
    int latest_h = grid_target_slot_height (self);
    if (latest_h > 0 && fabs ((double)latest_h - self->drawer_slot_h) > 2.0) {
      grid_start_anim (self, DrawerPhase::ResizingOpen, self->drawer_slot_h,
                       (double)latest_h, 160);
    } else {
      grid_start_anim (self, DrawerPhase::OpeningFade, 0.0, 1.0,
                       winome::QUICK_SETTINGS_ANIMATION_TIME / 2);
    }
  } else if (finished_phase == DrawerPhase::ResizingOpen) {
    self->drawer_slot_h = self->anim_to;
    self->drawer_opacity = 1.0;
    self->drawer_phase = DrawerPhase::Open;
    if (self->drawer_child != NULL && GTK_IS_WIDGET (self->drawer_child)) {
      gtk_widget_set_opacity (self->drawer_child, 1.0);
      gtk_widget_set_can_target (self->drawer_child, TRUE);
    }
    gtk_widget_queue_resize (widget);
    winome_shell_panel_sync_popover_size (widget);
  } else if (finished_phase == DrawerPhase::OpeningFade) {
    self->drawer_phase = DrawerPhase::Open;
    self->drawer_opacity = 1.0;
    if (self->drawer_child != NULL && GTK_IS_WIDGET (self->drawer_child)) {
      gtk_widget_set_opacity (self->drawer_child, 1.0);
      gtk_widget_set_can_target (self->drawer_child, TRUE);
    }
  } else if (finished_phase == DrawerPhase::ClosingFade) {
    self->drawer_opacity = 0.0;
    if (self->drawer_child != NULL && GTK_IS_WIDGET (self->drawer_child)) {
      gtk_widget_set_opacity (self->drawer_child, 0.0);
      gtk_widget_set_can_target (self->drawer_child, FALSE);
    }
    if (self->pending_anchor != NULL && self->pending_child != NULL &&
        grid_find_row_for (self, self->pending_anchor) ==
            grid_find_row_for (self, self->drawer_anchor)) {
      grid_promote_pending (self, self->drawer_slot_h);
    } else {
      const int base_ms = winome::QUICK_SETTINGS_ANIMATION_TIME / 2;
      int close_ms = self->pending_child != NULL ? MIN (140, base_ms) : base_ms;
      grid_start_anim (self, DrawerPhase::ClosingHeight, self->drawer_slot_h,
                       0.0, close_ms);
    }
  } else if (finished_phase == DrawerPhase::ClosingHeight) {
    grid_detach_drawer (self);
    self->drawer_slot_h = 0.0;
    self->drawer_opacity = 0.0;
    self->drawer_phase = DrawerPhase::Closed;
    gtk_widget_queue_resize (widget);
    winome_shell_panel_sync_popover_size (widget);
    if (self->pending_anchor != NULL && self->pending_child != NULL)
      grid_promote_pending (self, 0.0);
  }

  return G_SOURCE_REMOVE;
}

static void
grid_start_anim (WinomeQuickSettingsGrid *self, DrawerPhase phase,
                 double from, double to, int duration_ms)
{
  grid_stop_anim (self);
  self->drawer_phase = phase;
  self->anim_from = from;
  self->anim_to = to;
  GdkFrameClock *fc = gtk_widget_get_frame_clock (GTK_WIDGET (self));
  self->anim_start_us = fc != NULL ? gdk_frame_clock_get_frame_time (fc)
                                   : g_get_monotonic_time ();
  self->anim_duration_us = MAX (1, duration_ms) * 1000;
  self->anim_tick_id =
      gtk_widget_add_tick_callback (GTK_WIDGET (self), grid_on_anim_tick,
                                    NULL, NULL);
}

static int
max_child_height (GList *row, int child_width, int column_spacing)
{
  int h = 0;
  for (GList *l = row; l != NULL; l = l->next) {
    QuickGridChild *c = static_cast<QuickGridChild *>(l->data);
    int for_w = -1;
    if (child_width >= 0)
      for_w = child_width * c->col_span + column_spacing * (c->col_span - 1);
    int m, n;
    gtk_widget_measure (c->widget, GTK_ORIENTATION_VERTICAL, for_w, &m, &n,
                        NULL, NULL);
    h = MAX (h, n);
  }
  return h;
}

static void
winome_quick_settings_grid_measure (GtkWidget *widget,
                                    GtkOrientation orientation,
                                    int for_size,
                                    int *minimum, int *natural,
                                    int *minimum_baseline, int *natural_baseline)
{
  WinomeQuickSettingsGrid *self = WINOME_QUICK_SETTINGS_GRID (widget);
  const int n_columns = 2;

  if (minimum_baseline)
    *minimum_baseline = -1;
  if (natural_baseline)
    *natural_baseline = -1;

  if (orientation == GTK_ORIENTATION_HORIZONTAL) {
    int min_w = 0, nat_w = 0;
    for (guint i = 0; i < self->children->len; i++) {
      QuickGridChild *c =
          static_cast<QuickGridChild *> (g_ptr_array_index (self->children, i));
      if (!gtk_widget_get_visible (c->widget))
        continue;
      int m, n;
      gtk_widget_measure (c->widget, GTK_ORIENTATION_HORIZONTAL, -1,
                          &m, &n, NULL, NULL);
      int cm = m / c->col_span;
      int cn = n / c->col_span;
      if (c->col_span == 1) {
        cm = MIN (cm, self->toggle_max_width);
        cn = MIN (cn, self->toggle_max_width);
      }
      min_w = MAX (min_w, cm);
      nat_w = MAX (nat_w, cn);
    }
    *minimum = n_columns * min_w + self->column_spacing;
    *natural = n_columns * nat_w + self->column_spacing;
  } else {
    int n_rows = 0, anchor_row = -1;
    GList **rows = compute_rows (self, n_columns, &n_rows, &anchor_row);
    int child_width = for_size >= 0
                          ? (for_size - self->column_spacing) / n_columns
                          : -1;
    int total_h = 0;
    for (int r = 0; r < n_rows; r++) {
      total_h += max_child_height (rows[r], child_width, self->column_spacing);
      g_list_free (rows[r]);
    }
    g_free (rows);

    if (n_rows > 1)
      total_h += (n_rows - 1) * self->row_spacing;

    total_h += grid_current_slot_height (self, for_size, anchor_row);

    *minimum = total_h;
    *natural = total_h;
  }
}

static void
winome_quick_settings_grid_size_allocate (GtkWidget *widget,
                                          int width,
                                          int height G_GNUC_UNUSED,
                                          int baseline G_GNUC_UNUSED)
{
  WinomeQuickSettingsGrid *self = WINOME_QUICK_SETTINGS_GRID (widget);
  const int n_columns = 2;

  int n_rows = 0, anchor_row = -1;
  GList **rows = compute_rows (self, n_columns, &n_rows, &anchor_row);

  int child_width = (width - self->column_spacing) / n_columns;
  int y = 0;

  for (int r = 0; r < n_rows; r++) {
    GList *row = rows[r];
    int row_height = max_child_height (row, child_width, self->column_spacing);

    int line_index = 0;
    for (GList *l = row; l != NULL; l = l->next) {
      QuickGridChild *c = static_cast<QuickGridChild *>(l->data);
      int cw = child_width * c->col_span +
               self->column_spacing * (c->col_span - 1);
      int x = line_index * (child_width + self->column_spacing);

      GtkAllocation alloc = {x, y, cw, row_height};
      gtk_widget_size_allocate (c->widget, &alloc, -1);

      line_index = (line_index + c->col_span) % n_columns;
    }

    y += row_height;
    g_list_free (row);

    int base_gap = (r + 1 < n_rows) ? self->row_spacing : 0;
    int slot_h = (r == anchor_row)
                     ? grid_current_slot_height (self, width, anchor_row)
                     : 0;
    if (r == anchor_row && self->drawer_child != NULL &&
        self->drawer_phase != DrawerPhase::Closed) {
      int menu_h = measure_drawer_content_height (self, width);
      if (menu_h > 0) {
        // Keep the card allocated at full natural height so internal text and
        // scrollviews never reflow during Phase 1 height expansion.
        GtkAllocation drawer_alloc = {0, y + self->row_spacing, width, menu_h};
        gtk_widget_size_allocate (self->drawer_child, &drawer_alloc, -1);
      }
      y += base_gap + slot_h;
    } else {
      y += base_gap;
    }
  }
  g_free (rows);
}

static void
winome_quick_settings_grid_init (WinomeQuickSettingsGrid *self)
{
  self->children = g_ptr_array_new_with_free_func (g_free);
  self->row_spacing = qs_grid_spacing ("spacing-rows", 12);
  self->column_spacing = qs_grid_spacing ("spacing-columns", 12);
  self->toggle_max_width = qs_toggle_max_width ();
  self->drawer_phase = DrawerPhase::Closed;
}

static void
winome_quick_settings_grid_dispose (GObject *object)
{
  WinomeQuickSettingsGrid *self = WINOME_QUICK_SETTINGS_GRID (object);
  grid_stop_anim (self);
  grid_clear_pending (self);
  grid_detach_drawer (self);
  if (self->children != NULL) {
    for (guint i = 0; i < self->children->len; i++) {
      QuickGridChild *c =
          static_cast<QuickGridChild *> (g_ptr_array_index (self->children, i));
      if (c != NULL && c->widget != NULL) {
        gtk_widget_unparent (c->widget);
        c->widget = NULL;
      }
    }
    g_ptr_array_set_size (self->children, 0);
  }
  G_OBJECT_CLASS (winome_quick_settings_grid_parent_class)->dispose (object);
}

static void
winome_quick_settings_grid_finalize (GObject *object)
{
  WinomeQuickSettingsGrid *self = WINOME_QUICK_SETTINGS_GRID (object);
  if (self->children != NULL) {
    g_ptr_array_unref (self->children);
    self->children = NULL;
  }
  G_OBJECT_CLASS (winome_quick_settings_grid_parent_class)->finalize (object);
}

static void
winome_quick_settings_grid_class_init (WinomeQuickSettingsGridClass *klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);

  gobject_class->dispose = winome_quick_settings_grid_dispose;
  gobject_class->finalize = winome_quick_settings_grid_finalize;
  widget_class->measure = winome_quick_settings_grid_measure;
  widget_class->size_allocate = winome_quick_settings_grid_size_allocate;
  gtk_widget_class_set_css_name (widget_class, "grid");
}

static GtkWidget *
winome_quick_settings_grid_new (void)
{
  return GTK_WIDGET (g_object_new (winome_quick_settings_grid_get_type (), NULL));
}

static void
winome_quick_settings_grid_attach (GtkWidget *grid, GtkWidget *child,
                                   int col_span)
{
  WinomeQuickSettingsGrid *self = WINOME_QUICK_SETTINGS_GRID (grid);
  QuickGridChild *c = g_new0 (QuickGridChild, 1);

  c->widget = child;
  c->col_span = col_span;
  g_ptr_array_add (self->children, c);
  gtk_widget_set_parent (child, grid);
}

static void
winome_quick_settings_grid_detach (GtkWidget *grid, GtkWidget *child)
{
  WinomeQuickSettingsGrid *self = WINOME_QUICK_SETTINGS_GRID (grid);
  if (self == NULL || child == NULL)
    return;
  if (self->drawer_anchor == child) {
    grid_stop_anim (self);
    grid_clear_pending (self);
    grid_detach_drawer (self);
    self->drawer_slot_h = 0.0;
    self->drawer_opacity = 0.0;
    self->drawer_phase = DrawerPhase::Closed;
  }
  for (guint i = 0; i < self->children->len; i++) {
    QuickGridChild *c =
        static_cast<QuickGridChild *> (g_ptr_array_index (self->children, i));
    if (c->widget == child) {
      gtk_widget_unparent (child);
      g_ptr_array_remove_index (self->children, i);
      gtk_widget_queue_resize (grid);
      return;
    }
  }
}

static void
winome_quick_settings_grid_move_to_end (GtkWidget *grid, GtkWidget *child)
{
  WinomeQuickSettingsGrid *self = WINOME_QUICK_SETTINGS_GRID (grid);
  if (self == NULL || child == NULL || self->children == NULL)
    return;
  for (guint i = 0; i < self->children->len; i++) {
    QuickGridChild *c =
        static_cast<QuickGridChild *> (g_ptr_array_index (self->children, i));
    if (c->widget == child) {
      if (i + 1 < self->children->len) {
        gpointer moved = g_ptr_array_steal_index (self->children, i);
        g_ptr_array_add (self->children, moved);
        gtk_widget_queue_resize (grid);
      }
      return;
    }
  }
}

static GtkWidget *
find_quick_settings_root (GtkWidget *widget)
{
  GtkWidget *cur = widget;
  while (cur != NULL) {
    if (g_object_get_data (G_OBJECT (cur), "qs-grid") != NULL)
      return cur;
    cur = gtk_widget_get_parent (cur);
  }
  return NULL;
}

static WinomeQuickSettingsGrid *
get_qs_grid (GtkWidget *quick_settings)
{
  if (quick_settings == NULL)
    return NULL;
  GtkWidget *grid = GTK_WIDGET (
      g_object_get_data (G_OBJECT (quick_settings), "qs-grid"));
  return grid != NULL ? WINOME_QUICK_SETTINGS_GRID (grid) : NULL;
}

static GtkWidget *
quick_settings_open_drawer_child (GtkWidget *quick_settings)
{
  WinomeQuickSettingsGrid *grid = get_qs_grid (quick_settings);
  if (grid == NULL || !grid_is_opening_or_open (grid))
    return NULL;
  return grid->drawer_child;
}

static gboolean
quick_settings_is_menu_open_for (GtkWidget *quick_settings, GtkWidget *anchor)
{
  WinomeQuickSettingsGrid *grid = get_qs_grid (quick_settings);
  if (grid == NULL || anchor == NULL)
    return FALSE;
  return grid->drawer_anchor == anchor && grid_is_opening_or_open (grid);
}

static void
quick_settings_toggle_inline_menu (GtkWidget *quick_settings,
                                   GtkWidget *anchor, GtkWidget *menu,
                                   GtkWidget *highlight)
{
  WinomeQuickSettingsGrid *grid = get_qs_grid (quick_settings);
  if (grid == NULL || anchor == NULL || menu == NULL)
    return;

  const bool same_trigger =
      grid->drawer_anchor == anchor && grid->drawer_highlight == highlight;
  if (same_trigger && quick_settings_is_menu_open_for (quick_settings, anchor)) {
    g_object_ref_sink (menu);
    g_object_unref (menu);
    winome_quick_settings_close_menu (quick_settings, TRUE);
    return;
  }

  // Re-opening the same drawer mid-close cleanly reverses the active tween.
  if (same_trigger && grid->drawer_child != NULL) {
    g_object_ref_sink (menu);
    g_object_unref (menu);
    grid_clear_pending (grid);
    grid_set_dimmed (grid, anchor, highlight);
    const int base_ms = winome::QUICK_SETTINGS_ANIMATION_TIME / 2;
    if (grid->drawer_phase == DrawerPhase::ClosingFade) {
      gtk_widget_set_can_target (grid->drawer_child, TRUE);
      int ms = MAX (60, (int)(base_ms * (1.0 - grid->drawer_opacity) + 0.5));
      grid_start_anim (grid, DrawerPhase::OpeningFade, grid->drawer_opacity,
                       1.0, ms);
    } else if (grid->drawer_phase == DrawerPhase::ClosingHeight) {
      int target_h = grid_target_slot_height (grid);
      int ms = target_h > 0
                   ? MAX (80, (int)(base_ms *
                                    MAX (0.0, (target_h - grid->drawer_slot_h) /
                                                  (double)target_h) +
                                    0.5))
                   : base_ms;
      grid_start_anim (grid, DrawerPhase::OpeningHeight, grid->drawer_slot_h,
                       (double)target_h, ms);
    }
    return;
  }

  if (grid->drawer_phase == DrawerPhase::Closed || grid->drawer_child == NULL) {
    grid_clear_pending (grid);
    grid_open_drawer_now (grid, anchor, menu, 0.0, highlight);
    return;
  }

  // Another menu is currently open or closing: queue @menu after fade-out.
  grid_clear_pending (grid);
  grid->pending_anchor = anchor;
  grid->pending_highlight = highlight;
  grid->pending_child = GTK_WIDGET (g_object_ref_sink (menu));
  if (grid->drawer_phase == DrawerPhase::Open ||
      grid->drawer_phase == DrawerPhase::OpeningFade ||
      grid->drawer_phase == DrawerPhase::ResizingOpen) {
    gtk_widget_set_can_target (grid->drawer_child, FALSE);
    const int base_ms = winome::QUICK_SETTINGS_ANIMATION_TIME / 2;
    int fade_ms = MAX (60, (int)(MIN (140, base_ms) * grid->drawer_opacity + 0.5));
    grid_start_anim (grid, DrawerPhase::ClosingFade, grid->drawer_opacity,
                     0.0, fade_ms);
  } else if (grid->drawer_phase == DrawerPhase::OpeningHeight) {
    if (grid_find_row_for (grid, anchor) ==
        grid_find_row_for (grid, grid->drawer_anchor)) {
      grid_promote_pending (grid, grid->drawer_slot_h);
    } else {
      grid_start_anim (grid, DrawerPhase::ClosingHeight, grid->drawer_slot_h,
                       0.0, 120);
    }
  }
}

gboolean
winome_quick_settings_close_menu (GtkWidget *quick_settings, gboolean animate)
{
  WinomeQuickSettingsGrid *grid = get_qs_grid (quick_settings);
  if (grid == NULL)
    return FALSE;

  gboolean open_now = grid_is_opening_or_open (grid);
  gboolean active_now =
      grid->drawer_phase != DrawerPhase::Closed || grid->drawer_child != NULL;
  if (!active_now && grid->drawer_anchor == NULL)
    return FALSE;

  grid_clear_pending (grid);
  grid_set_dimmed (grid, NULL);

  if (!animate) {
    grid_stop_anim (grid);
    grid_detach_drawer (grid);
    grid->drawer_slot_h = 0.0;
    grid->drawer_opacity = 0.0;
    grid->drawer_phase = DrawerPhase::Closed;
    gtk_widget_queue_resize (GTK_WIDGET (grid));
    winome_shell_panel_sync_popover_size (GTK_WIDGET (grid));
    return open_now;
  }

  if (!open_now)
    return FALSE;

  const int base_ms = winome::QUICK_SETTINGS_ANIMATION_TIME / 2;
  if (grid->drawer_phase == DrawerPhase::OpeningHeight) {
    double target = MAX (1.0, grid->anim_to);
    int ms = MAX (80, (int)(base_ms * (grid->drawer_slot_h / target) + 0.5));
    grid_start_anim (grid, DrawerPhase::ClosingHeight, grid->drawer_slot_h,
                     0.0, ms);
  } else {
    if (grid->drawer_child != NULL && GTK_IS_WIDGET (grid->drawer_child))
      gtk_widget_set_can_target (grid->drawer_child, FALSE);
    int ms = MAX (60, (int)(base_ms * grid->drawer_opacity + 0.5));
    grid_start_anim (grid, DrawerPhase::ClosingFade, grid->drawer_opacity,
                     0.0, ms);
  }
  return TRUE;
}

static void
quick_settings_notify_drawer_content_changed (GtkWidget *quick_settings,
                                              GtkWidget *drawer_widget)
{
  WinomeQuickSettingsGrid *grid = get_qs_grid (quick_settings);
  if (grid == NULL || grid->drawer_child == NULL)
    return;
  if (drawer_widget != NULL && grid->drawer_child != drawer_widget)
    return;

  int target_h = grid_target_slot_height (grid);
  if (target_h <= 0)
    return;

  if (grid->drawer_phase == DrawerPhase::OpeningHeight) {
    if (fabs ((double)target_h - grid->anim_to) > 2.0) {
      const int base_ms = winome::QUICK_SETTINGS_ANIMATION_TIME / 2;
      double ratio = fabs ((double)target_h - grid->drawer_slot_h) /
                     MAX ((double)target_h, MAX (1.0, grid->drawer_slot_h));
      int dur_ms = CLAMP ((int)(base_ms * ratio + 0.5), 120, base_ms);
      grid_start_anim (grid, DrawerPhase::OpeningHeight, grid->drawer_slot_h,
                       (double)target_h, dur_ms);
    }
  } else if (grid->drawer_phase == DrawerPhase::OpeningFade ||
             grid->drawer_phase == DrawerPhase::Open ||
             grid->drawer_phase == DrawerPhase::ResizingOpen) {
    if (fabs ((double)target_h - grid->drawer_slot_h) > 2.0 &&
        (grid->drawer_phase != DrawerPhase::ResizingOpen ||
         fabs ((double)target_h - grid->anim_to) > 2.0)) {
      gtk_widget_set_can_target (grid->drawer_child, TRUE);
      grid_start_anim (grid, DrawerPhase::ResizingOpen, grid->drawer_slot_h,
                       (double)target_h, 160);
    }
  }
}

static void
on_grid_capture_pressed (GtkGestureClick *gesture, int n_press G_GNUC_UNUSED,
                         double x, double y, gpointer user_data)
{
  GtkWidget *qs = GTK_WIDGET (user_data);
  WinomeQuickSettingsGrid *grid = get_qs_grid (qs);
  if (grid == NULL || grid->drawer_child == NULL ||
      !grid_is_opening_or_open (grid))
    return;

  GtkWidget *picked =
      gtk_widget_pick (GTK_WIDGET (grid), x, y, GTK_PICK_DEFAULT);
  if (picked == grid->drawer_child ||
      (picked != NULL &&
       gtk_widget_is_ancestor (picked, grid->drawer_child)))
    return;

  if (winome_quick_settings_close_menu (qs, TRUE))
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

// --- Panel widget ------------------------------------------------------------

// Power menu (the GNOME power-off / end-session rows reached from the system
// item): Suspend, Restart, Power Off, separator, Log Out, Quit WINOME. These
// act immediately — GNOME's end-session items use the default 'user' session
// mode, so no confirmation dialog sits between the click and the action.
typedef enum {
  POWER_ACTION_SUSPEND,
  POWER_ACTION_HIBERNATE,
  POWER_ACTION_LOGOUT,
  POWER_ACTION_RESTART,
  POWER_ACTION_UPDATE_RESTART,
  POWER_ACTION_SHUTDOWN,
  POWER_ACTION_UPDATE_SHUTDOWN,
  POWER_ACTION_QUIT_SHELL
} PowerAction;

static gboolean
idle_quit_winome_shell (gpointer G_GNUC_UNUSED data)
{
  GApplication *app = g_application_get_default ();
  if (app != NULL)
    g_application_quit (app);
  return G_SOURCE_REMOVE;
}

static void
on_end_session_confirmed (winome::EndSessionAction action,
                          gpointer G_GNUC_UNUSED user_data)
{
  switch (action) {
  case winome::EndSessionAction::LogOut:
    winome::log_out ();
    break;
  case winome::EndSessionAction::Restart:
    winome::restart_system_ex (false, false);
    break;
  case winome::EndSessionAction::UpdateAndRestart:
    winome::restart_system_ex (true, false);
    break;
  case winome::EndSessionAction::PowerOff:
    winome::shutdown_system_ex (false, false);
    break;
  case winome::EndSessionAction::UpdateAndPowerOff:
    winome::shutdown_system_ex (true, false);
    break;
  }
}

static void
on_power_action (gpointer user_data)
{
  const bool confirm = winome::get_config ().end_session_confirm;
  switch (GPOINTER_TO_INT (user_data)) {
  case POWER_ACTION_SUSPEND:
    winome::suspend_system ();
    break;
  case POWER_ACTION_HIBERNATE:
    winome::hibernate_system ();
    break;
  case POWER_ACTION_LOGOUT:
    if (confirm) {
      winome_shell_panel_close_popovers_immediate ();
      winome::show_end_session_dialog (winome::EndSessionAction::LogOut,
                                       on_end_session_confirmed, nullptr);
    } else {
      winome::log_out ();
    }
    break;
  case POWER_ACTION_RESTART:
    if (confirm) {
      winome_shell_panel_close_popovers_immediate ();
      winome::show_end_session_dialog (winome::EndSessionAction::Restart,
                                       on_end_session_confirmed, nullptr);
    } else {
      winome::restart_system_ex (false, false);
    }
    break;
  case POWER_ACTION_UPDATE_RESTART:
    if (confirm) {
      winome_shell_panel_close_popovers_immediate ();
      winome::show_end_session_dialog (
          winome::EndSessionAction::UpdateAndRestart,
          on_end_session_confirmed, nullptr);
    } else {
      winome::restart_system_ex (true, false);
    }
    break;
  case POWER_ACTION_SHUTDOWN:
    if (confirm) {
      winome_shell_panel_close_popovers_immediate ();
      winome::show_end_session_dialog (winome::EndSessionAction::PowerOff,
                                       on_end_session_confirmed, nullptr);
    } else {
      winome::shutdown_system_ex (false, false);
    }
    break;
  case POWER_ACTION_UPDATE_SHUTDOWN:
    if (confirm) {
      winome_shell_panel_close_popovers_immediate ();
      winome::show_end_session_dialog (
          winome::EndSessionAction::UpdateAndPowerOff,
          on_end_session_confirmed, nullptr);
    } else {
      winome::shutdown_system_ex (true, false);
    }
    break;
  case POWER_ACTION_QUIT_SHELL:
    g_idle_add (idle_quit_winome_shell, NULL);
    break;
  }
}

static GtkWidget *
build_power_menu (gpointer user_data)
{
  WinomeMenuEntry items[10] = {};
  size_t n = 0;

  (void)user_data;

  const bool has_updates = winome::has_pending_windows_updates ();
  const bool can_hibernate = winome::is_hibernate_allowed ();

  // Upstream GNOME Shell system.js:180-226: Power Off drawer rows have NO
  // icons (only clean text labels) and the header title is "Power Off" (#45).
  items[n].label = tr ("Suspend", "挂起");
  items[n].icon_name = nullptr;
  items[n].checked = FALSE;
  items[n].callback = on_power_action;
  items[n].user_data = GINT_TO_POINTER (POWER_ACTION_SUSPEND);
  ++n;

  if (can_hibernate) {
    items[n].label = tr ("Hibernate", "休眠");
    items[n].icon_name = nullptr;
    items[n].checked = FALSE;
    items[n].callback = on_power_action;
    items[n].user_data = GINT_TO_POINTER (POWER_ACTION_HIBERNATE);
    ++n;
  }

  if (has_updates) {
    items[n].label = tr ("Update and Restart", "更新并重启");
    items[n].icon_name = nullptr;
    items[n].checked = FALSE;
    items[n].callback = on_power_action;
    items[n].user_data = GINT_TO_POINTER (POWER_ACTION_UPDATE_RESTART);
    ++n;

    items[n].label = tr ("Update and Power Off", "更新并关机");
    items[n].icon_name = nullptr;
    items[n].checked = FALSE;
    items[n].callback = on_power_action;
    items[n].user_data = GINT_TO_POINTER (POWER_ACTION_UPDATE_SHUTDOWN);
    ++n;
  }

  items[n].label = tr ("Restart", "重启");
  items[n].icon_name = nullptr;
  items[n].checked = FALSE;
  items[n].callback = on_power_action;
  items[n].user_data = GINT_TO_POINTER (POWER_ACTION_RESTART);
  ++n;

  items[n].label = tr ("Power Off", "关机");
  items[n].icon_name = nullptr;
  items[n].checked = FALSE;
  items[n].callback = on_power_action;
  items[n].user_data = GINT_TO_POINTER (POWER_ACTION_SHUTDOWN);
  ++n;

  // Separate system power actions from session / shell exit actions, matching
  // GNOME's ShutdownItem separator before Log Out.
  items[n].label = NULL;
  ++n;

  items[n].label = tr ("Log Out", "注销");
  items[n].icon_name = nullptr;
  items[n].checked = FALSE;
  items[n].callback = on_power_action;
  items[n].user_data = GINT_TO_POINTER (POWER_ACTION_LOGOUT);
  ++n;

  items[n].label = tr ("Quit WINOME", "退出 WINOME");
  items[n].icon_name = nullptr;
  items[n].checked = FALSE;
  items[n].callback = on_power_action;
  items[n].user_data = GINT_TO_POINTER (POWER_ACTION_QUIT_SHELL);
  ++n;

  return build_quick_menu_full (
      items, n,
      has_updates ? "software-update-available-symbolic"
                  : "system-shutdown-symbolic",
      tr ("Power Off", "关机"),
      has_updates ? tr ("Windows updates ready", "有待安装的 Windows 更新") : NULL,
      FALSE);
}

// Open handler for the system power capsule and shutdown button: toggles
// the inline Power Off Menu directly below Row 0.
static void
open_settings_gear_menu_for_row (GtkWidget *row, GtkWidget *gear_btn)
{
  GtkWidget *qs = find_quick_settings_root (row);
  if (qs == nullptr || row == nullptr)
    return;

  if (quick_settings_is_menu_open_for (qs, row)) {
    winome_quick_settings_close_menu (qs, TRUE);
    return;
  }

  WinomeMenuEntry items[8] = {};
  size_t n = 0;

  items[n].label = tr ("WINOME Settings", "打开 WINOME 设置");
  items[n].icon_name = "preferences-system-symbolic";
  items[n].callback = +[] (gpointer) {
    winome_shell_panel_close_popovers ();
    winome::open_settings_window ();
  };
  ++n;

  items[n].label = tr ("Appearance", "外观与主题");
  items[n].icon_name = "preferences-desktop-appearance-symbolic";
  items[n].callback = +[] (gpointer) {
    winome_shell_panel_close_popovers ();
    winome::open_settings_window_page ("appearance");
  };
  ++n;

  items[n].label = tr ("Windows Settings", "打开 Windows 设置");
  items[n].icon_name = "emblem-system-symbolic";
  items[n].callback = +[] (gpointer) {
    winome_shell_panel_close_popovers ();
    ShellExecuteW (nullptr, L"open", L"ms-settings:", nullptr, nullptr,
                   SW_SHOWNORMAL);
  };
  ++n;

  items[n].label = tr ("Control Panel", "打开控制面板");
  items[n].icon_name = "preferences-other-symbolic";
  items[n].callback = +[] (gpointer) {
    winome_shell_panel_close_popovers ();
    ShellExecuteW (nullptr, L"open", L"control.exe", nullptr, nullptr,
                   SW_SHOWNORMAL);
  };
  ++n;

  items[n].label = nullptr;  // separator
  ++n;

  items[n].label = tr ("Reload Theme & Config", "重载主题与配置");
  items[n].icon_name = "view-refresh-symbolic";
  items[n].callback = +[] (gpointer) {
    winome::reload_config ();
    winome_shell_reload_theme ();
  };
  ++n;

  items[n].label = tr ("Open Logs Folder", "打开日志目录");
  items[n].icon_name = "folder-open-symbolic";
  items[n].callback = +[] (gpointer) {
    winome_shell_panel_close_popovers ();
    wchar_t local_app[MAX_PATH] = {};
    const DWORD len = GetEnvironmentVariableW (L"LOCALAPPDATA", local_app, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
      std::wstring dir = std::wstring (local_app, len) + L"\\WINOME";
      ShellExecuteW (nullptr, L"open", dir.c_str (), nullptr, nullptr,
                     SW_SHOWNORMAL);
    }
  };
  ++n;

  items[n].label = tr ("Restart File Explorer", "重启资源管理器");
  items[n].icon_name = "system-reboot-symbolic";
  items[n].callback = +[] (gpointer) {
    winome_shell_panel_close_popovers ();
    winome::restart_explorer_shell_async ();
  };
  ++n;

  GtkWidget *menu = build_quick_menu_full (
      items, n, "preferences-system-symbolic",
      tr ("Settings Shortcut", "设置快捷菜单"), nullptr, FALSE);
  if (menu != nullptr)
    quick_settings_toggle_inline_menu (qs, row, menu, gear_btn);
}

static void
on_settings_gear_right_click (GtkGestureClick *gesture,
                              int /*n_press*/,
                              double /*x*/,
                              double /*y*/,
                              gpointer user_data)
{
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  GtkWidget *gear_btn =
      gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture));
  open_settings_gear_menu_for_row (GTK_WIDGET (user_data), gear_btn);
}

static void
on_settings_gear_long_press (GtkGestureLongPress *gesture,
                             double /*x*/,
                             double /*y*/,
                             gpointer user_data)
{
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  GtkWidget *gear_btn =
      gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture));
  if (gear_btn != nullptr) {
    g_object_set_data (G_OBJECT (gear_btn), "winome-qs-lp-us",
                       reinterpret_cast<gpointer> (
                           static_cast<intptr_t> (g_get_monotonic_time ())));
  }
  open_settings_gear_menu_for_row (GTK_WIDGET (user_data), gear_btn);
}

static void
on_power_item_clicked (GtkButton *button, gpointer user_data)
{
  GtkWidget *qs = find_quick_settings_root (GTK_WIDGET (button));
  GtkWidget *anchor = user_data != NULL
                          ? GTK_WIDGET (user_data)
                          : gtk_widget_get_parent (GTK_WIDGET (button));
  if (qs == NULL || anchor == NULL)
    return;

  GtkWidget *menu = build_power_menu (NULL);
  if (menu != NULL)
    quick_settings_toggle_inline_menu (qs, anchor, menu, GTK_WIDGET (button));
}

// Each row needs its own target mode, so wrap it in a tiny heap struct kept
// alive for the lifetime of the panel (the menu is rebuilt per open).
typedef struct {
  WinomePowerMode mode;
  GtkWidget      *panel;
} PowerModeTarget;

static void
on_power_mode_activate (gpointer user_data)
{
  PowerModeTarget *t = static_cast<PowerModeTarget *> (user_data);
  if (t->panel != NULL && t->mode != WINOME_POWER_BALANCED &&
      t->mode < WINOME_POWER_MODE_COUNT) {
    g_object_set_data (G_OBJECT (t->panel), "last-power-mode",
                       GINT_TO_POINTER ((int)t->mode + 1));
  }
  winome_power_set_mode (t->mode);
  if (t->panel != NULL)
    winome_quick_settings_refresh (t->panel);
}

static void
on_power_settings_activate (gpointer G_GNUC_UNUSED user_data)
{
  winome_shell_panel_close_popovers ();
  winome::open_settings_panel ("power");
}

static WinomePowerMode
preferred_non_balanced_mode (GtkWidget *qs)
{
  int stored = qs != NULL ? GPOINTER_TO_INT (
      g_object_get_data (G_OBJECT (qs), "last-power-mode")) : 0;
  if (stored > 0 && stored - 1 < WINOME_POWER_MODE_COUNT &&
      stored - 1 != WINOME_POWER_BALANCED &&
      winome_power_mode_available ((WinomePowerMode)(stored - 1))) {
    return (WinomePowerMode)(stored - 1);
  }
  if (winome_power_mode_available (WINOME_POWER_SAVER))
    return WINOME_POWER_SAVER;
  if (winome_power_mode_available (WINOME_POWER_PERFORMANCE))
    return WINOME_POWER_PERFORMANCE;
  return WINOME_POWER_BALANCED;
}

static void
on_power_mode_toggled (GtkToggleButton *button, gpointer user_data)
{
  GtkWidget *qs = GTK_WIDGET (user_data);
  WinomePowerMode target = gtk_toggle_button_get_active (button)
                               ? preferred_non_balanced_mode (qs)
                               : WINOME_POWER_BALANCED;
  winome_power_set_mode (target);
  if (qs != NULL)
    winome_quick_settings_refresh (qs);
}

// Wi-Fi secondary menu: the visible networks with the associated one checked.
// Clicking a row asks Windows to connect using its stored profile; we do not
// Live-updating Wi-Fi inline menu state (kept alive while the drawer is open,
// torn down automatically when the drawer closes/destroys).
struct WifiMenu;

struct WifiRowTarget {
  WifiMenu *menu = nullptr;
  guint index = 0;
};

struct WifiMenu {
  GtkWidget *panel = nullptr;            // quick settings root, for refresh
  GtkWidget *menu_root = nullptr;        // quick-toggle-menu widget
  GtkWidget *scroll = nullptr;           // scrolled list container
  GtkWidget *header_icon = nullptr;
  GtkWidget *header_subtitle = nullptr;
  GtkWidget *items_box = nullptr;
  GPtrArray *networks = nullptr;         // WinomeWifiNetwork*, owned
  GPtrArray *labels = nullptr;           // char* row labels, owned
  GPtrArray *label_widgets = nullptr;    // GtkWidget* labels inside rows, borrowed
  GPtrArray *rows = nullptr;             // WifiRowTarget*, owned
  std::shared_ptr<std::atomic<bool>> alive;
  std::shared_ptr<std::atomic<bool>> in_flight;
  guint scan_timer_id = 0;
  guint debounce_id = 0;
  bool listener_registered = false;
  bool initial_scan_done = false;
  bool populated = false;
  bool last_enabled = false;
  bool last_scanning = false;
};

static void on_wifi_menu_wlan_event (gpointer user_data);

static void
wifi_menu_free (gpointer data)
{
  WifiMenu *m = static_cast<WifiMenu *> (data);
  if (m == nullptr)
    return;
  if (m->alive)
    m->alive->store (false, std::memory_order_release);
  if (m->scan_timer_id != 0) {
    g_source_remove (m->scan_timer_id);
    m->scan_timer_id = 0;
  }
  if (m->debounce_id != 0) {
    g_source_remove (m->debounce_id);
    m->debounce_id = 0;
  }
  if (m->listener_registered) {
    winome_wifi_remove_listener (on_wifi_menu_wlan_event, m);
    m->listener_registered = false;
  }
  if (m->rows != nullptr)
    g_ptr_array_free (m->rows, TRUE);
  if (m->label_widgets != nullptr)
    g_ptr_array_free (m->label_widgets, TRUE);
  if (m->labels != nullptr)
    g_ptr_array_free (m->labels, TRUE);
  if (m->networks != nullptr)
    g_ptr_array_free (m->networks, TRUE);
  delete m;
}

// Clicking a row connects; the row target is recycled rather than freed so a
// menu row can be activated more than once (they are not: the popup is torn
// down on the next open, and the free func below releases whatever is left).
static void
run_wifi_task_async (GtkWidget *panel,
                     std::string ssid,
                     gboolean (*fn)(const char *, const char *, gboolean),
                     std::string password,
                     gboolean open_network,
                     bool is_disconnect,
                     bool has_saved_profile)
{
  if (panel != nullptr)
    g_object_ref (panel);

  std::thread ([panel, ssid = std::move (ssid), fn,
                password = std::move (password), open_network,
                is_disconnect, has_saved_profile] () {
    gboolean ok = FALSE;
    if (is_disconnect)
      ok = winome_wifi_disconnect ();
    else if (has_saved_profile)
      ok = winome_wifi_connect (ssid.c_str ());
    else if (fn != nullptr)
      ok = fn (ssid.c_str (), password.c_str (), open_network);

    struct DoneData {
      GtkWidget *panel;
      std::string ssid;
      bool failed;
    };
    auto *done = new DoneData {panel, ssid, !ok && !is_disconnect};
    g_idle_add ([] (gpointer ud) -> gboolean {
      auto *d = static_cast<DoneData *> (ud);
      if (d->panel != nullptr) {
        winome_quick_settings_refresh (d->panel);
        g_object_unref (d->panel);
      }
      if (d->failed) {
        winome::notify_shell (
            tr ("Wi-Fi Connection Failed", "Wi-Fi 连接失败"),
            d->ssid, "WINOME");
      }
      delete d;
      return G_SOURCE_REMOVE;
    }, done);
  }).detach ();
}

// --- GNOME ModalDialog Wi-Fi Authentication Prompt (networkAgent.js) --------
// Faithful port of upstream NetworkSecretDialog + ModalDialog + Lightbox:
// fullscreen multi-monitor radial-vignette dimmers, centered 28em rounded card
// wrapped in WinomeUiScaleBin, centered 20em password entry with "Password"
// placeholder + eye-peek toggle, live Caps Lock warning, WPA-PSK validation,
// equal neutral Cancel / Connect buttons, Escape cancel, 100ms fade in/out.

struct WifiModalState {
  GtkWidget *window = nullptr;
  GtkWidget *entry = nullptr;
  GtkWidget *caps_lbl = nullptr;
  GtkWidget *connect_btn = nullptr;
  GtkWidget *button_box = nullptr;
  GtkWidget *panel = nullptr;
  std::string ssid;
  winome::ShellOverlayShowPipeline show_pipeline;
  std::vector<GtkWidget *> extra_lightboxes;
  std::vector<std::unique_ptr<winome::ShellOverlayShowPipeline>> extra_pipelines;
  bool closing = false;
  uint64_t generation = 0;
};

static WifiModalState g_wifi_modal;
constexpr int kWifiModalFadeMs = 100;

static void close_wifi_password_dialog ();

static bool
prepare_wifi_lightbox_rect (HWND hwnd, const RECT &mon_rc, RECT *out_rect)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  LONG_PTR ex = GetWindowLongPtrW (hwnd, GWL_EXSTYLE);
  SetWindowLongPtrW (hwnd, GWL_EXSTYLE,
                     (ex | WS_EX_TOOLWINDOW | WS_EX_TOPMOST) & ~WS_EX_APPWINDOW);
  winome::harden_shell_overlay_hwnd (hwnd, false);
  const int w = std::max<int> (mon_rc.right - mon_rc.left, 1);
  const int h = std::max<int> (mon_rc.bottom - mon_rc.top, 1);
  if (out_rect != nullptr)
    *out_rect = RECT{mon_rc.left, mon_rc.top, mon_rc.left + w, mon_rc.top + h};
  return true;
}

static void
destroy_wifi_extra_lightboxes ()
{
  for (auto &pipe : g_wifi_modal.extra_pipelines) {
    if (pipe)
      pipe->cancel (true);
  }
  g_wifi_modal.extra_pipelines.clear ();
  std::vector<GtkWidget *> extras = std::move (g_wifi_modal.extra_lightboxes);
  g_wifi_modal.extra_lightboxes.clear ();
  for (GtkWidget *w : extras) {
    if (w != nullptr && GTK_IS_WIDGET (w))
      gtk_window_destroy (GTK_WINDOW (w));
  }
}

static void
sync_wifi_caps_lock_warning ()
{
  if (g_wifi_modal.caps_lbl == nullptr || !GTK_IS_WIDGET (g_wifi_modal.caps_lbl))
    return;
  const bool caps_on = (GetKeyState (VK_CAPITAL) & 0x0001) != 0;
  gtk_widget_set_visible (g_wifi_modal.caps_lbl, caps_on ? TRUE : FALSE);
}

static void
close_wifi_password_dialog ()
{
  ++g_wifi_modal.generation;
  g_wifi_modal.show_pipeline.cancel (true);
  destroy_wifi_extra_lightboxes ();
  if (g_wifi_modal.window != nullptr) {
    GtkWidget *w = g_wifi_modal.window;
    g_wifi_modal.window = nullptr;
    gtk_window_destroy (GTK_WINDOW (w));
  }
  if (g_wifi_modal.panel != nullptr) {
    g_object_unref (g_wifi_modal.panel);
    g_wifi_modal.panel = nullptr;
  }
  g_wifi_modal.entry = nullptr;
  g_wifi_modal.caps_lbl = nullptr;
  g_wifi_modal.connect_btn = nullptr;
  g_wifi_modal.button_box = nullptr;
  g_wifi_modal.ssid.clear ();
  g_wifi_modal.closing = false;
}

static void
fade_close_wifi_password_dialog ()
{
  if (g_wifi_modal.closing)
    return;
  g_wifi_modal.closing = true;
  if (g_wifi_modal.button_box != nullptr)
    gtk_widget_set_sensitive (g_wifi_modal.button_box, FALSE);
  if (g_wifi_modal.window == nullptr) {
    close_wifi_password_dialog ();
    return;
  }
  const uint64_t gen = g_wifi_modal.generation;
  for (GtkWidget *extra : g_wifi_modal.extra_lightboxes) {
    if (extra != nullptr && GTK_IS_WIDGET (extra)) {
      winome::tween_opacity (extra, gtk_widget_get_opacity (extra), 0.0,
                             kWifiModalFadeMs, winome::Ease::ease_out_quad);
    }
  }
  winome::tween_opacity (
      g_wifi_modal.window, gtk_widget_get_opacity (g_wifi_modal.window), 0.0,
      kWifiModalFadeMs, winome::Ease::ease_out_quad, [gen] () {
        if (g_wifi_modal.generation == gen)
          close_wifi_password_dialog ();
      });
}

static void
on_wifi_pwd_cancel (GtkButton *b G_GNUC_UNUSED, gpointer user_data G_GNUC_UNUSED)
{
  fade_close_wifi_password_dialog ();
}

static gboolean
on_wifi_pwd_key_pressed (GtkEventControllerKey *ctrl G_GNUC_UNUSED,
                         guint keyval,
                         guint keycode G_GNUC_UNUSED,
                         GdkModifierType state G_GNUC_UNUSED,
                         gpointer user_data G_GNUC_UNUSED)
{
  sync_wifi_caps_lock_warning ();
  if (keyval == GDK_KEY_Escape) {
    fade_close_wifi_password_dialog ();
    return GDK_EVENT_STOP;
  }
  return GDK_EVENT_PROPAGATE;
}

static void
on_wifi_pwd_key_released (GtkEventControllerKey *ctrl G_GNUC_UNUSED,
                          guint keyval G_GNUC_UNUSED,
                          guint keycode G_GNUC_UNUSED,
                          GdkModifierType state G_GNUC_UNUSED,
                          gpointer user_data G_GNUC_UNUSED)
{
  sync_wifi_caps_lock_warning ();
}

// Mirror upstream NetworkSecretDialog._updateOkButton + _validateWpaPsk:
// Connect is sensitive only for valid WPA2/WPA3-PSK (8..63 chars or 64 hex).
static void
on_wifi_pwd_changed (GtkEditable *editable, gpointer user_data)
{
  const char *pwd = gtk_editable_get_text (editable);
  gtk_widget_set_sensitive (GTK_WIDGET (user_data),
                            winome::is_valid_wifi_psk (pwd) ? TRUE : FALSE);
  sync_wifi_caps_lock_warning ();
}

static void
on_wifi_pwd_submit (GtkWidget *w G_GNUC_UNUSED, gpointer user_data G_GNUC_UNUSED)
{
  if (g_wifi_modal.closing || g_wifi_modal.entry == nullptr)
    return;
  const char *pwd = gtk_editable_get_text (GTK_EDITABLE (g_wifi_modal.entry));
  if (!winome::is_valid_wifi_psk (pwd))
    return;
  std::string ssid = g_wifi_modal.ssid;
  std::string pass = pwd;
  GtkWidget *panel = g_wifi_modal.panel;
  if (panel != nullptr)
    g_object_ref (panel);
  fade_close_wifi_password_dialog ();
  run_wifi_task_async (panel, std::move (ssid),
                       winome_wifi_connect_with_password,
                       std::move (pass), FALSE, false, false);
  if (panel != nullptr)
    g_object_unref (panel);
}

static void
on_wifi_modal_destroy (GtkWidget *widget, gpointer ud G_GNUC_UNUSED)
{
  if (widget != g_wifi_modal.window)
    return;
  g_wifi_modal.show_pipeline.cancel (true);
  destroy_wifi_extra_lightboxes ();
  if (g_wifi_modal.panel != nullptr) {
    g_object_unref (g_wifi_modal.panel);
    g_wifi_modal.panel = nullptr;
  }
  g_wifi_modal.window = nullptr;
  g_wifi_modal.entry = nullptr;
  g_wifi_modal.caps_lbl = nullptr;
  g_wifi_modal.connect_btn = nullptr;
  g_wifi_modal.button_box = nullptr;
  g_wifi_modal.ssid.clear ();
  g_wifi_modal.closing = false;
}

static GtkWidget *
create_wifi_secondary_lightbox_window (const winome::MonitorDescriptor &mon)
{
  GtkWidget *win = gtk_window_new ();
  gtk_widget_set_name (win, "winomeEndSessionLightbox");
  gtk_window_set_decorated (GTK_WINDOW (win), FALSE);
  gtk_window_set_resizable (GTK_WINDOW (win), TRUE);
  gtk_window_set_title (GTK_WINDOW (win), "WINOME Wi-Fi Auth Backdrop");

  GtkWidget *shade = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (shade, "end-session-lightbox");
  gtk_widget_set_hexpand (shade, TRUE);
  gtk_widget_set_vexpand (shade, TRUE);
  gtk_window_set_child (GTK_WINDOW (win), shade);

  int log_w = 1;
  int log_h = 1;
  winome::compute_fullscreen_gtk_logical_size (mon.monitor_rect, mon.dpi_x, 0,
                                               &log_w, &log_h);
  gtk_window_set_default_size (GTK_WINDOW (win), log_w, log_h);
  gtk_widget_set_opacity (win, 0.0);

  GtkEventController *key_ctrl = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (key_ctrl, GTK_PHASE_CAPTURE);
  g_signal_connect (key_ctrl, "key-pressed",
                    G_CALLBACK (on_wifi_pwd_key_pressed), nullptr);
  gtk_widget_add_controller (win, key_ctrl);
  g_signal_connect (
      win, "close-request",
      G_CALLBACK (+[] (GtkWindow *, gpointer) -> gboolean {
        fade_close_wifi_password_dialog ();
        return TRUE;
      }),
      nullptr);

  auto pipe = std::make_unique<winome::ShellOverlayShowPipeline> ();
  winome::ShellOverlayShowConfig cfg{};
  cfg.band = winome::ShellLayerBand::L1_EmergencyModal;
  cfg.sub_order = winome::shell_layer_sub::kL1EndSessionBackdrop;
  cfg.monitor = mon.hmonitor;
  cfg.activate_foreground = false;
  cfg.fade_widget = win;
  cfg.fade_duration_ms = kWifiModalFadeMs;
  const RECT mon_rc = mon.monitor_rect;
  cfg.compute_rect = [mon_rc] (HWND hwnd, RECT *out_rc) {
    return prepare_wifi_lightbox_rect (hwnd, mon_rc, out_rc);
  };
  pipe->begin_show (win, cfg);
  g_wifi_modal.extra_pipelines.push_back (std::move (pipe));
  return win;
}

static void
show_wifi_password_dialog (const char *ssid, GtkWidget *panel)
{
  close_wifi_password_dialog ();

  // Resolve target monitor BEFORE closing the Quick Settings popover so the
  // dialog opens on the exact monitor where the user clicked the Wi-Fi row.
  HMONITOR target_mon =
      panel != nullptr ? winome::monitor_manager_monitor_for_widget (panel)
                       : nullptr;
  if (target_mon == nullptr)
    target_mon = winome::monitor_manager_active_monitor ();

  // Match native GNOME Shell: dismiss Quick Settings before raising the modal
  // authentication lightbox so it doesn't linger open behind the dimmer.
  winome_shell_panel_close_popovers_immediate ();

  const std::vector<winome::MonitorDescriptor> monitors =
      winome::enumerate_monitors ();
  winome::MonitorDescriptor primary_desc{};
  bool found_target = false;
  for (const auto &m : monitors) {
    if (m.hmonitor == target_mon) {
      primary_desc = m;
      found_target = true;
      break;
    }
  }
  if (!found_target && !monitors.empty ()) {
    primary_desc = monitors[0];
    found_target = true;
  }
  if (!found_target) {
    primary_desc.monitor_rect = winome::monitor_manager_active_workarea ();
    primary_desc.dpi_x = 96;
    primary_desc.dpi_y = 96;
  }

  ++g_wifi_modal.generation;
  g_wifi_modal.ssid = ssid != nullptr ? ssid : "";
  g_wifi_modal.panel = panel != nullptr ? GTK_WIDGET (g_object_ref (panel)) : nullptr;
  g_wifi_modal.closing = false;

  for (const auto &m : monitors) {
    if (m.hmonitor != primary_desc.hmonitor) {
      GtkWidget *extra = create_wifi_secondary_lightbox_window (m);
      g_wifi_modal.extra_lightboxes.push_back (extra);
    }
  }

  GtkWidget *dlg = gtk_window_new ();
  g_wifi_modal.window = dlg;
  gtk_widget_set_name (dlg, "winomeEndSessionLightbox");
  gtk_window_set_decorated (GTK_WINDOW (dlg), FALSE);
  gtk_window_set_resizable (GTK_WINDOW (dlg), TRUE);
  gtk_window_set_modal (GTK_WINDOW (dlg), TRUE);
  gtk_window_set_title (GTK_WINDOW (dlg),
                        tr ("Authentication Required", "需要身份验证"));
  winome::install_bundled_fonts (dlg);

  // Fullscreen radial-vignette lightbox container (upstream lightbox.js).
  GtkWidget *lightbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (lightbox, "end-session-lightbox");
  gtk_widget_set_hexpand (lightbox, TRUE);
  gtk_widget_set_vexpand (lightbox, TRUE);

  // Centered GNOME ModalDialog card (.modal-dialog.prompt-dialog):
  // upstream _dialogs.scss: width 28em (~406px), padding 24px, spacing 18px.
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 18);
  gtk_widget_add_css_class (box, "modal-dialog");
  gtk_widget_add_css_class (box, "prompt-dialog");
  gtk_widget_set_halign (box, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (box, GTK_ALIGN_CENTER);
  gtk_widget_set_size_request (box, 406, -1);

  GtkWidget *content = gtk_box_new (GTK_ORIENTATION_VERTICAL, 18);
  gtk_widget_add_css_class (content, "modal-dialog-content-box");

  GtkWidget *msg_content = gtk_box_new (GTK_ORIENTATION_VERTICAL, 18);
  gtk_widget_add_css_class (msg_content, "message-dialog-content");

  GtkWidget *title_lbl = gtk_label_new (
      tr ("Authentication Required", "需要身份验证"));
  gtk_widget_add_css_class (title_lbl, "message-dialog-title");
  gtk_label_set_justify (GTK_LABEL (title_lbl), GTK_JUSTIFY_CENTER);
  gtk_label_set_xalign (GTK_LABEL (title_lbl), 0.5f);
  gtk_label_set_wrap (GTK_LABEL (title_lbl), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (title_lbl), PANGO_WRAP_WORD_CHAR);
  gtk_box_append (GTK_BOX (msg_content), title_lbl);

  gchar *desc = g_strdup_printf (
      tr ("Passwords or encryption keys are required to access the wireless "
          "network “%s”.",
          "访问无线网络“%s”需要密码或加密密钥。"),
      ssid ? ssid : "");
  GtkWidget *desc_lbl = gtk_label_new (desc);
  g_free (desc);
  gtk_widget_add_css_class (desc_lbl, "message-dialog-description");
  gtk_label_set_justify (GTK_LABEL (desc_lbl), GTK_JUSTIFY_CENTER);
  gtk_label_set_xalign (GTK_LABEL (desc_lbl), 0.5f);
  gtk_label_set_wrap (GTK_LABEL (desc_lbl), TRUE);
  gtk_label_set_wrap_mode (GTK_LABEL (desc_lbl), PANGO_WRAP_WORD_CHAR);
  gtk_box_append (GTK_BOX (msg_content), desc_lbl);

  // Upstream networkAgent.js:55 & _dialogs.scss:1481: 20em (~290px) centered
  // password entry with "Password" placeholder and visibility toggle.
  GtkWidget *entry = gtk_password_entry_new ();
  g_wifi_modal.entry = entry;
  gtk_widget_add_css_class (entry, "prompt-dialog-password-entry");
  gtk_widget_set_halign (entry, GTK_ALIGN_CENTER);
  gtk_widget_set_size_request (entry, 290, -1);
  gtk_password_entry_set_show_peek_icon (GTK_PASSWORD_ENTRY (entry), TRUE);
  g_object_set (G_OBJECT (entry), "placeholder-text",
                tr ("Password", "密码"), nullptr);
  gtk_box_append (GTK_BOX (msg_content), entry);

  // Upstream ShellEntry.CapsLockWarning (networkAgent.js:90).
  GtkWidget *caps_lbl =
      gtk_label_new (tr ("Caps lock is on.", "大写锁定已开启。"));
  g_wifi_modal.caps_lbl = caps_lbl;
  gtk_widget_add_css_class (caps_lbl, "caps-lock-warning-label");
  gtk_label_set_justify (GTK_LABEL (caps_lbl), GTK_JUSTIFY_CENTER);
  gtk_label_set_xalign (GTK_LABEL (caps_lbl), 0.5f);
  gtk_box_append (GTK_BOX (msg_content), caps_lbl);
  sync_wifi_caps_lock_warning ();

  gtk_box_append (GTK_BOX (content), msg_content);
  gtk_box_append (GTK_BOX (box), content);

  // Upstream dialog.js buttonLayout: homogeneous horizontal box, 12px spacing,
  // both Cancel and Connect use neutral .modal-dialog-button pills.
  GtkWidget *btns = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  g_wifi_modal.button_box = btns;
  gtk_box_set_homogeneous (GTK_BOX (btns), TRUE);
  gtk_widget_add_css_class (btns, "modal-dialog-button-box");

  GtkWidget *cancel = gtk_button_new_with_label (tr ("Cancel", "取消"));
  gtk_widget_set_hexpand (cancel, TRUE);
  gtk_widget_add_css_class (cancel, "modal-dialog-button");
  g_signal_connect (cancel, "clicked", G_CALLBACK (on_wifi_pwd_cancel), nullptr);
  gtk_box_append (GTK_BOX (btns), cancel);

  GtkWidget *connect_btn = gtk_button_new_with_label (tr ("Connect", "连接"));
  g_wifi_modal.connect_btn = connect_btn;
  gtk_widget_set_hexpand (connect_btn, TRUE);
  gtk_widget_add_css_class (connect_btn, "modal-dialog-button");
  gtk_widget_set_sensitive (connect_btn, FALSE);
  gtk_box_append (GTK_BOX (btns), connect_btn);
  gtk_box_append (GTK_BOX (box), btns);

  GtkWidget *card_scale_bin = winome::winome_ui_scale_bin_new (box);
  gtk_widget_set_halign (card_scale_bin, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (card_scale_bin, GTK_ALIGN_CENTER);
  gtk_widget_set_hexpand (card_scale_bin, TRUE);
  gtk_widget_set_vexpand (card_scale_bin, TRUE);
  winome::winome_ui_scale_bin_sync_for_monitor (card_scale_bin,
                                                primary_desc.hmonitor);
  gtk_box_append (GTK_BOX (lightbox), card_scale_bin);
  gtk_window_set_child (GTK_WINDOW (dlg), lightbox);

  g_signal_connect (entry, "changed", G_CALLBACK (on_wifi_pwd_changed),
                    connect_btn);
  g_signal_connect (connect_btn, "clicked", G_CALLBACK (on_wifi_pwd_submit),
                    nullptr);
  g_signal_connect (entry, "activate", G_CALLBACK (on_wifi_pwd_submit), nullptr);

  GtkEventController *key_ctrl = gtk_event_controller_key_new ();
  gtk_event_controller_set_propagation_phase (key_ctrl, GTK_PHASE_CAPTURE);
  g_signal_connect (key_ctrl, "key-pressed",
                    G_CALLBACK (on_wifi_pwd_key_pressed), nullptr);
  g_signal_connect (key_ctrl, "key-released",
                    G_CALLBACK (on_wifi_pwd_key_released), nullptr);
  gtk_widget_add_controller (dlg, key_ctrl);
  g_signal_connect (
      dlg, "close-request",
      G_CALLBACK (+[] (GtkWindow *, gpointer) -> gboolean {
        fade_close_wifi_password_dialog ();
        return TRUE;
      }),
      nullptr);
  g_signal_connect (dlg, "destroy", G_CALLBACK (on_wifi_modal_destroy), nullptr);

  int log_w = 1;
  int log_h = 1;
  winome::compute_fullscreen_gtk_logical_size (
      primary_desc.monitor_rect, primary_desc.dpi_x, 0, &log_w, &log_h);
  gtk_window_set_default_size (GTK_WINDOW (dlg), log_w, log_h);
  gtk_widget_set_opacity (dlg, 0.0);

  winome::ShellOverlayShowConfig primary_cfg{};
  primary_cfg.band = winome::ShellLayerBand::L1_EmergencyModal;
  primary_cfg.sub_order = winome::shell_layer_sub::kL1ModalDialog;
  primary_cfg.monitor = primary_desc.hmonitor;
  primary_cfg.activate_foreground = true;
  primary_cfg.fade_widget = dlg;
  primary_cfg.fade_duration_ms = kWifiModalFadeMs;
  const RECT primary_rc = primary_desc.monitor_rect;
  primary_cfg.compute_rect = [primary_rc] (HWND hwnd, RECT *out_rc) {
    return prepare_wifi_lightbox_rect (hwnd, primary_rc, out_rc);
  };
  primary_cfg.on_revealed = [primary_rc] (HWND hwnd) {
    if (hwnd != nullptr && IsWindow (hwnd)) {
      const int pw = std::max<int> (primary_rc.right - primary_rc.left, 1);
      const int ph = std::max<int> (primary_rc.bottom - primary_rc.top, 1);
      RECT cur{};
      if (!GetWindowRect (hwnd, &cur) || cur.left != primary_rc.left ||
          cur.top != primary_rc.top || (cur.right - cur.left) != pw ||
          (cur.bottom - cur.top) != ph) {
        SetWindowPos (hwnd, nullptr, primary_rc.left, primary_rc.top, pw, ph,
                      SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
      }
    }
    if (g_wifi_modal.entry != nullptr && GTK_IS_WIDGET (g_wifi_modal.entry))
      gtk_widget_grab_focus (g_wifi_modal.entry);
  };
  g_wifi_modal.show_pipeline.begin_show (dlg, primary_cfg);
}

static void
on_wifi_network_activate (gpointer user_data)
{
  WifiRowTarget *row = static_cast<WifiRowTarget *> (user_data);
  if (row == nullptr || row->menu == nullptr || row->menu->networks == nullptr)
    return;
  if (row->index >= row->menu->networks->len)
    return;

  const WinomeWifiNetwork *net = static_cast<const WinomeWifiNetwork *>
      (g_ptr_array_index (row->menu->networks, row->index));

  if (net->connected) {
    run_wifi_task_async (row->menu->panel, net->ssid, nullptr, "", FALSE,
                         true, false);
    return;
  }

  if (winome_wifi_has_profile (net->ssid)) {
    run_wifi_task_async (row->menu->panel, net->ssid, nullptr, "", FALSE,
                         false, true);
  } else if (!net->secured) {
    run_wifi_task_async (row->menu->panel, net->ssid,
                         winome_wifi_connect_with_password, "", TRUE,
                         false, false);
  } else {
    show_wifi_password_dialog (net->ssid, row->menu->panel);
  }
}

static void
on_wifi_settings_activate (gpointer G_GNUC_UNUSED user_data)
{
  winome_shell_panel_close_popovers ();
  winome::open_settings_panel ("wifi");
}

static void
wifi_menu_populate_rows (WifiMenu *m, const WinomeWifiStatus &st,
                         const WinomeWifiNetwork *list, guint count,
                         bool scanning)
{
  if (m == nullptr || m->items_box == nullptr)
    return;

  if (m->header_icon != nullptr) {
    if (st.enabled && st.connected)
      gtk_widget_add_css_class (m->header_icon, "active");
    else
      gtk_widget_remove_css_class (m->header_icon, "active");
  }
  if (m->header_subtitle != nullptr) {
    const char *sub = !st.enabled
                          ? tr ("Off", "已关闭")
                          : (st.ssid[0] != '\0'
                                 ? st.ssid
                                 : (scanning ? tr ("Scanning…", "正在扫描…")
                                             : tr ("Not Connected", "未连接")));
    gtk_label_set_text (GTK_LABEL (m->header_subtitle), sub);
    gtk_widget_set_visible (m->header_subtitle, TRUE);
  }

  const bool enabled_now = st.enabled != FALSE;
  bool rows_unchanged = m->populated &&
                        m->last_enabled == enabled_now &&
                        m->last_scanning == scanning;
  if (rows_unchanged && enabled_now) {
    const guint existing_count = m->networks != nullptr ? m->networks->len : 0;
    if (existing_count != count) {
      rows_unchanged = false;
    } else if (count > 0) {
      if (list == nullptr) {
        rows_unchanged = false;
      } else {
        for (guint i = 0; i < count; ++i) {
          const WinomeWifiNetwork *cur = static_cast<const WinomeWifiNetwork *> (
              g_ptr_array_index (m->networks, i));
          if (cur == nullptr ||
              strcmp (cur->ssid, list[i].ssid) != 0 ||
              cur->signal_quality != list[i].signal_quality ||
              cur->frequency_khz != list[i].frequency_khz ||
              cur->wifi_gen != list[i].wifi_gen ||
              (cur->secured != FALSE) != (list[i].secured != FALSE) ||
              (cur->connected != FALSE) != (list[i].connected != FALSE)) {
            rows_unchanged = false;
            break;
          }
        }
      }
    }
  }
  if (rows_unchanged)
    return;

  auto format_wifi_row_label = [] (const WinomeWifiNetwork &n) -> char * {
    const char *band = winome_wifi_band_label (n.frequency_khz);
    std::string meta;
    if (band != nullptr && band[0] != '\0')
      meta = band;
    if (n.wifi_gen >= 5) {
      if (!meta.empty ())
        meta += " · ";
      meta += "Wi-Fi " + std::to_string (n.wifi_gen);
    }
    return meta.empty ()
               ? g_strdup_printf ("%s   %d%%", n.ssid, n.signal_quality)
               : g_strdup_printf ("%s   [%s]   %d%%", n.ssid, meta.c_str (),
                                  n.signal_quality);
  };

  // In-place fast path: when the ordered network roster (SSID, secured,
  // connected) is unchanged and only signal_quality/band changed during the 4s
  // periodic scan, update row labels in place without destroying child widgets
  // (preserving active touch-scroll drags and exact scroll position).
  if (m->populated && m->last_enabled == enabled_now &&
      m->last_scanning == scanning && enabled_now && list != nullptr &&
      m->networks != nullptr && m->networks->len == count &&
      m->label_widgets != nullptr && m->label_widgets->len == count) {
    bool same_roster = true;
    for (guint i = 0; i < count; ++i) {
      const WinomeWifiNetwork *cur = static_cast<const WinomeWifiNetwork *> (
          g_ptr_array_index (m->networks, i));
      if (cur == nullptr || strcmp (cur->ssid, list[i].ssid) != 0 ||
          (cur->secured != FALSE) != (list[i].secured != FALSE) ||
          (cur->connected != FALSE) != (list[i].connected != FALSE)) {
        same_roster = false;
        break;
      }
    }
    if (same_roster) {
      for (guint i = 0; i < count; ++i) {
        WinomeWifiNetwork *cur = static_cast<WinomeWifiNetwork *> (
            g_ptr_array_index (m->networks, i));
        *cur = list[i];
        GtkWidget *lbl_w =
            static_cast<GtkWidget *> (g_ptr_array_index (m->label_widgets, i));
        if (lbl_w != nullptr && GTK_IS_LABEL (lbl_w)) {
          char *txt = format_wifi_row_label (list[i]);
          if (g_strcmp0 (gtk_label_get_text (GTK_LABEL (lbl_w)), txt) != 0)
            gtk_label_set_text (GTK_LABEL (lbl_w), txt);
          g_free (txt);
        }
      }
      return;
    }
  }

  const double prev_vpos = quick_menu_scroll_get_vpos (m->scroll);

  while (GtkWidget *ch = gtk_widget_get_first_child (m->items_box))
    gtk_box_remove (GTK_BOX (m->items_box), ch);

  if (m->rows != nullptr)
    g_ptr_array_set_size (m->rows, 0);
  if (m->label_widgets != nullptr)
    g_ptr_array_set_size (m->label_widgets, 0);
  if (m->labels != nullptr)
    g_ptr_array_set_size (m->labels, 0);
  if (m->networks != nullptr)
    g_ptr_array_set_size (m->networks, 0);

  if (!st.enabled) {
    WinomeMenuEntry e{};
    e.label = tr ("Wi-Fi is Off", "无线网络已关闭");
    e.icon_name = "network-wireless-offline-symbolic";
    gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&e));
  } else if (count == 0 || list == nullptr) {
    WinomeMenuEntry e{};
    e.label = scanning ? tr ("Scanning for networks…", "正在扫描无线网络…")
                       : tr ("No Networks Found", "未发现无线网络");
    e.icon_name = "network-wireless-acquiring-symbolic";
    gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&e));
  } else {
    for (guint i = 0; i < count; ++i) {
      WinomeWifiNetwork *net = g_new0 (WinomeWifiNetwork, 1);
      *net = list[i];
      g_ptr_array_add (m->networks, net);

      char *lbl = format_wifi_row_label (list[i]);
      g_ptr_array_add (m->labels, lbl);

      WifiRowTarget *row = g_new0 (WifiRowTarget, 1);
      row->menu = m;
      row->index = i;
      g_ptr_array_add (m->rows, row);

      WinomeMenuEntry entry{};
      entry.label = lbl;
      entry.icon_name = net->secured ? "network-wireless-encrypted-symbolic"
                                     : "network-wireless-symbolic";
      entry.checked = net->connected;
      entry.callback = on_wifi_network_activate;
      entry.user_data = row;
      GtkWidget *item = make_quick_menu_item (&entry);
      GtkWidget *lbl_w = nullptr;
      if (GtkWidget *inner = gtk_widget_get_first_child (item)) {
        for (GtkWidget *c = gtk_widget_get_first_child (inner); c != nullptr;
             c = gtk_widget_get_next_sibling (c)) {
          if (GTK_IS_LABEL (c)) {
            lbl_w = c;
            break;
          }
        }
      }
      if (m->label_widgets != nullptr)
        g_ptr_array_add (m->label_widgets, lbl_w);
      gtk_box_append (GTK_BOX (m->items_box), item);
    }
  }

  WinomeMenuEntry sep{};
  sep.label = nullptr;
  gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&sep));

  WinomeMenuEntry settings{};
  settings.label = tr ("All Networks", "无线网络设置");
  settings.icon_name = "preferences-system-symbolic";
  settings.callback = on_wifi_settings_activate;
  gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&settings));

  m->populated = true;
  m->last_enabled = enabled_now;
  m->last_scanning = scanning;
  gtk_widget_queue_resize (m->items_box);
  quick_menu_scroll_restore_vpos (m->scroll, prev_vpos);
  if (m->panel != nullptr)
    quick_settings_notify_drawer_content_changed (m->panel, m->menu_root);
}

static void
wifi_menu_refresh_async (WifiMenu *m, gboolean trigger_scan)
{
  if (m == nullptr || !m->alive || !m->alive->load (std::memory_order_acquire))
    return;
  bool expected = false;
  if (!m->in_flight->compare_exchange_strong (expected, true,
                                              std::memory_order_acq_rel)) {
    return;
  }

  auto alive = m->alive;
  auto in_flight = m->in_flight;
  std::thread ([m, alive, in_flight, trigger_scan] () {
    struct WifiRefreshPayload {
      WifiMenu *menu = nullptr;
      std::shared_ptr<std::atomic<bool>> alive;
      std::shared_ptr<std::atomic<bool>> in_flight;
      WinomeWifiStatus status{};
      WinomeWifiNetwork *nets = nullptr;
      guint count = 0;
      gboolean ok = FALSE;
      ~WifiRefreshPayload () {
        if (nets != nullptr)
          winome_wifi_free_networks (nets);
      }
    };
    auto *payload = new WifiRefreshPayload ();
    payload->menu = m;
    payload->alive = alive;
    payload->in_flight = in_flight;
    payload->ok = winome_wifi_query_snapshot_threadsafe (
        &payload->status, &payload->nets, &payload->count, trigger_scan);

    g_idle_add (
        [] (gpointer ud) -> gboolean {
          std::unique_ptr<WifiRefreshPayload> p (
              static_cast<WifiRefreshPayload *> (ud));
          p->in_flight->store (false, std::memory_order_release);
          if (!p->alive->load (std::memory_order_acquire) || p->menu == nullptr)
            return G_SOURCE_REMOVE;
          p->menu->initial_scan_done = true;
          if (p->ok) {
            wifi_menu_populate_rows (p->menu, p->status, p->nets, p->count,
                                     false);
            if (p->menu->panel != nullptr)
              winome_quick_settings_refresh (p->menu->panel);
          }
          return G_SOURCE_REMOVE;
        },
        payload);
  }).detach ();
}

static gboolean
on_wifi_menu_debounce_cb (gpointer user_data)
{
  WifiMenu *m = static_cast<WifiMenu *> (user_data);
  if (m != nullptr) {
    m->debounce_id = 0;
    wifi_menu_refresh_async (m, FALSE);
  }
  return G_SOURCE_REMOVE;
}

static void
on_wifi_menu_wlan_event (gpointer user_data)
{
  WifiMenu *m = static_cast<WifiMenu *> (user_data);
  if (m == nullptr || !m->alive || !m->alive->load (std::memory_order_acquire))
    return;
  if (m->debounce_id != 0)
    g_source_remove (m->debounce_id);
  m->debounce_id = g_timeout_add (200, on_wifi_menu_debounce_cb, m);
}

static gboolean
on_wifi_menu_periodic_scan (gpointer user_data)
{
  WifiMenu *m = static_cast<WifiMenu *> (user_data);
  if (m == nullptr || !m->alive || !m->alive->load (std::memory_order_acquire))
    return G_SOURCE_REMOVE;
  wifi_menu_refresh_async (m, TRUE);
  return G_SOURCE_CONTINUE;
}

static GtkWidget *
build_wifi_menu (gpointer user_data)
{
  GtkWidget *panel = GTK_WIDGET (user_data);
  WinomeWifiStatus st = {};
  if (!winome_wifi_get_status (&st))
    return NULL;

  WinomeWifiNetwork *list = nullptr;
  guint count = 0;
  // Seed immediately from non-blocking snapshot cache when radio is on so the
  // drawer animates straight to its real height without a placeholder twitch,
  // while wifi_menu_refresh_async() below triggers a fresh scan in the background.
  if (st.enabled)
    winome_wifi_get_cached_networks (&list, &count);

  GtkWidget *menu = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (menu, "quick-toggle-menu");
  gtk_widget_set_hexpand (menu, TRUE);

  const char *init_sub = !st.enabled
                             ? tr ("Off", "已关闭")
                             : (st.ssid[0] != '\0'
                                    ? st.ssid
                                    : tr ("Scanning…", "正在扫描…"));
  GtkWidget *header = build_quick_menu_header (
      "network-wireless-symbolic", tr ("Wi-Fi", "无线网络"), init_sub,
      (st.enabled && st.connected) ? TRUE : FALSE);
  if (header != nullptr)
    gtk_box_append (GTK_BOX (menu), header);

  GtkWidget *items_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *scroll = make_quick_menu_scrolled_window (items_box);
  gtk_box_append (GTK_BOX (menu), scroll);

  auto *m = new WifiMenu ();
  m->panel = panel;
  m->menu_root = menu;
  m->scroll = scroll;
  m->header_icon = header != nullptr
                       ? GTK_WIDGET (g_object_get_data (G_OBJECT (header),
                                                        "header-icon"))
                       : nullptr;
  m->header_subtitle = header != nullptr
                           ? GTK_WIDGET (g_object_get_data (G_OBJECT (header),
                                                            "header-subtitle"))
                           : nullptr;
  m->items_box = items_box;
  m->networks = g_ptr_array_new_with_free_func (g_free);
  m->labels = g_ptr_array_new_with_free_func (g_free);
  m->label_widgets = g_ptr_array_new ();
  m->rows = g_ptr_array_new_with_free_func (g_free);
  m->alive = std::make_shared<std::atomic<bool>> (true);
  m->in_flight = std::make_shared<std::atomic<bool>> (false);

  wifi_menu_populate_rows (m, st, list, count, st.enabled && count == 0);
  if (list != nullptr)
    winome_wifi_free_networks (list);

  // Live refresh while open: event-driven WLAN scan/connection callbacks plus
  // 4-second periodic hardware scan on a background thread.
  winome_wifi_add_listener (on_wifi_menu_wlan_event, m);
  m->listener_registered = true;
  m->scan_timer_id = g_timeout_add_seconds (4, on_wifi_menu_periodic_scan, m);
  wifi_menu_refresh_async (m, TRUE);

  g_object_set_data_full (G_OBJECT (menu), "wifi-menu", m, wifi_menu_free);
  return menu;
}

// --- Screen Rotation QuickMenuToggle (per-monitor one-click rotate, #26) ----

struct RotationMenuTarget {
  GtkWidget *panel = nullptr;
  winome::DisplayRotation rotation = winome::DisplayRotation::Deg0;
};

static void set_qs_label_if_changed (GtkWidget *label, const char *text);
static void set_qs_icon_if_changed (GtkWidget *image, const char *name);

static const char *
display_rotation_icon (winome::DisplayRotation rot)
{
  return (rot == winome::DisplayRotation::Deg0)
             ? "rotation-allowed-symbolic"
             : "object-rotate-right-symbolic";
}

static HMONITOR
qs_panel_monitor (GtkWidget *panel)
{
  HMONITOR mon = winome::monitor_manager_monitor_for_widget (panel);
  return mon != nullptr ? mon : winome::monitor_manager_active_monitor ();
}

static void
sync_rotation_toggle_ui (GtkWidget *panel)
{
  if (panel == nullptr)
    return;
  GtkWidget *rot_toggle = static_cast<GtkWidget *> (
      g_object_get_data (G_OBJECT (panel), "rotation-toggle"));
  if (rot_toggle == nullptr)
    return;
  const HMONITOR mon = qs_panel_monitor (panel);
  const winome::DisplayRotation rot =
      winome::monitor_manager_get_display_rotation (mon);
  const bool zh = winome::is_zh ();
  GCallback cb = reinterpret_cast<GCallback> (
      g_object_get_data (G_OBJECT (rot_toggle), "rotation-toggle-cb"));
  // Always use set_toggle_active_blocked() so container + chevron button
  // stay in sync with GTK_STATE_FLAG_CHECKED (never stuck highlighted at 0°).
  set_toggle_active_blocked (
      rot_toggle, rot != winome::DisplayRotation::Deg0 ? TRUE : FALSE, cb,
      panel);
  MenuToggleParts *parts = static_cast<MenuToggleParts *> (
      g_object_get_data (G_OBJECT (rot_toggle), "menu-toggle-parts"));
  if (parts != nullptr) {
    set_qs_label_if_changed (parts->subtitle_label,
                             winome::display_rotation_label (rot, zh));
    set_qs_icon_if_changed (parts->icon, display_rotation_icon (rot));
  }
}

static void
on_rotation_toggled (GtkToggleButton *button G_GNUC_UNUSED, gpointer user_data)
{
  GtkWidget *panel = GTK_WIDGET (user_data);
  const HMONITOR mon = qs_panel_monitor (panel);
  winome::monitor_manager_rotate_display_clockwise (mon);
  sync_rotation_toggle_ui (panel);
  // Display rotation repositions/resizes the popover so GTK4 never receives a
  // synthetic WM_MOUSELEAVE; clear transient :hover/:active immediately and
  // again after display geometry settles.
  schedule_qs_post_action_unhover (panel, 0);
  schedule_qs_post_action_unhover (panel, 180);
}

static void
on_rotation_menu_activate (gpointer user_data)
{
  auto *t = static_cast<RotationMenuTarget *> (user_data);
  if (t == nullptr || t->panel == nullptr)
    return;
  const HMONITOR mon = qs_panel_monitor (t->panel);
  winome::monitor_manager_set_display_rotation (mon, t->rotation);
  sync_rotation_toggle_ui (t->panel);
  winome_quick_settings_close_menu (t->panel, TRUE);
  schedule_qs_post_action_unhover (t->panel, 0);
  schedule_qs_post_action_unhover (t->panel, 180);
}

static void
on_display_settings_activate (gpointer G_GNUC_UNUSED user_data)
{
  ShellExecuteW (nullptr, L"open", L"ms-settings:display", nullptr, nullptr,
                 SW_SHOWNORMAL);
}

static GtkWidget *
build_rotation_menu (gpointer user_data)
{
  GtkWidget *panel = GTK_WIDGET (user_data);
  const HMONITOR mon = qs_panel_monitor (panel);
  const winome::DisplayRotation cur =
      winome::monitor_manager_get_display_rotation (mon);
  const bool zh = winome::is_zh ();

  static constexpr winome::DisplayRotation kAllRots[4] = {
      winome::DisplayRotation::Deg0,
      winome::DisplayRotation::Deg90,
      winome::DisplayRotation::Deg180,
      winome::DisplayRotation::Deg270,
  };
  RotationMenuTarget *targets = g_new0 (RotationMenuTarget, 4);
  WinomeMenuEntry items[6] = {};
  guint n = 0;
  for (int i = 0; i < 4; ++i) {
    targets[i].panel = panel;
    targets[i].rotation = kAllRots[i];
    items[n].label = winome::display_rotation_label (kAllRots[i], zh);
    items[n].icon_name = display_rotation_icon (kAllRots[i]);
    items[n].checked = (kAllRots[i] == cur);
    items[n].callback = on_rotation_menu_activate;
    items[n].user_data = &targets[i];
    ++n;
  }
  items[n].label = nullptr;  // separator
  ++n;
  items[n].label = tr ("Display Settings", "显示设置");
  items[n].icon_name = "preferences-system-symbolic";
  items[n].checked = FALSE;
  items[n].callback = on_display_settings_activate;
  items[n].user_data = nullptr;
  ++n;

  GtkWidget *menu = build_quick_menu_full (
      items, n, display_rotation_icon (cur),
      tr ("Screen Rotation", "屏幕旋转"),
      winome::display_rotation_label (cur, zh),
      cur != winome::DisplayRotation::Deg0);
  g_object_set_data_full (G_OBJECT (menu), "rotation-targets", targets, g_free);
  return menu;
}

static GtkWidget *
build_power_mode_menu (gpointer user_data)
{
  GtkWidget *panel = GTK_WIDGET (user_data);
  WinomeMenuEntry items[WINOME_POWER_MODE_COUNT + 2] = {};
  PowerModeTarget *targets = g_new0 (PowerModeTarget, WINOME_POWER_MODE_COUNT);
  WinomePowerMode active = winome_power_get_active ();
  guint n = 0;
  int m;

  for (m = 0; m < WINOME_POWER_MODE_COUNT; m++) {
    WinomePowerMode mode = static_cast<WinomePowerMode> (m);
    if (!winome_power_mode_available (mode))
      continue;
    targets[n].mode = mode;
    targets[n].panel = panel;
    items[n].label = winome_power_mode_label (mode);
    items[n].icon_name = winome_power_mode_icon (mode);
    items[n].checked = (mode == active);
    items[n].callback = on_power_mode_activate;
    items[n].user_data = &targets[n];
    n++;
  }

  if (n == 0) {
    g_free (targets);
    return NULL;   // no stock plans installed: leave the arrow inert
  }

  items[n].label = nullptr;  // separator
  n++;

  items[n].label = tr ("Power Settings", "电源设置");
  items[n].icon_name = "preferences-system-symbolic";
  items[n].checked = FALSE;
  items[n].callback = on_power_settings_activate;
  items[n].user_data = nullptr;
  n++;

  // Header: "Power Mode" with the current plan's glyph in the badge, shown
  // active while a plan is selected. Falls back to Balanced when the scheme
  // cannot be read.
  WinomePowerMode shown =
      (active == WINOME_POWER_MODE_COUNT) ? WINOME_POWER_BALANCED : active;

  GtkWidget *menu = build_quick_menu_full (
      items, n, winome_power_mode_icon (shown),
      tr ("Power Mode", "电源模式"), winome_power_mode_label (shown),
      active != WINOME_POWER_MODE_COUNT);
  // Free the targets once the menu is destroyed.
  g_object_set_data_full (G_OBJECT (menu), "power-mode-targets", targets, g_free);

  return menu;
}

// --- Audio Output Device Switcher (js/ui/status/volume.js) ------------------

struct AudioOutputRowTarget {
  GtkWidget *panel = nullptr;
  char device_id[128] = "";
  bool is_default = false;
};

struct AudioOutputMenu {
  GtkWidget *panel = nullptr;
  GtkWidget *menu_root = nullptr;
  GtkWidget *header_subtitle = nullptr;
  GtkWidget *items_box = nullptr;
  GPtrArray *labels = nullptr;
  GPtrArray *targets = nullptr;
  std::shared_ptr<std::atomic<bool>> alive;
};

static void
audio_output_menu_free (gpointer data)
{
  auto *m = static_cast<AudioOutputMenu *> (data);
  if (m == nullptr)
    return;
  if (m->alive)
    m->alive->store (false, std::memory_order_release);
  if (m->labels != nullptr)
    g_ptr_array_free (m->labels, TRUE);
  if (m->targets != nullptr)
    g_ptr_array_free (m->targets, TRUE);
  delete m;
}

static const char *
audio_output_icon_name (const char *name)
{
  if (name == nullptr || name[0] == '\0')
    return "audio-speakers-symbolic";
  std::string lower (name);
  for (char &ch : lower) {
    if (ch >= 'A' && ch <= 'Z')
      ch = static_cast<char> (ch + 32);
  }
  if (lower.find ("headphone") != std::string::npos ||
      lower.find ("headset") != std::string::npos ||
      lower.find ("airpod") != std::string::npos ||
      lower.find ("earbud") != std::string::npos ||
      lower.find ("buds") != std::string::npos ||
      lower.find ("耳机") != std::string::npos ||
      lower.find ("耳麦") != std::string::npos) {
    return "audio-headphones-symbolic";
  }
  if (lower.find ("hdmi") != std::string::npos ||
      lower.find ("display") != std::string::npos ||
      lower.find ("monitor") != std::string::npos ||
      lower.find ("显示器") != std::string::npos) {
    return "video-display-symbolic";
  }
  return "audio-speakers-symbolic";
}

static void
on_sound_settings_activate (gpointer G_GNUC_UNUSED user_data)
{
  winome_shell_panel_close_popovers ();
  winome::open_settings_panel ("sound");
}

static void
on_audio_output_device_activate (gpointer user_data)
{
  const auto *t = static_cast<const AudioOutputRowTarget *> (user_data);
  if (t == nullptr || t->device_id[0] == '\0' || t->is_default)
    return;

  std::string id (t->device_id);
  GtkWidget *panel = t->panel;
  if (panel != nullptr)
    g_object_ref (panel);

  std::thread ([id, panel] () {
    winome::set_default_audio_output_device (id.c_str ());
    if (panel != nullptr) {
      g_idle_add (
          [] (gpointer ud) -> gboolean {
            GtkWidget *p = GTK_WIDGET (ud);
            winome_quick_settings_refresh (p);
            g_object_unref (p);
            return G_SOURCE_REMOVE;
          },
          panel);
    }
  }).detach ();
}

static void
audio_output_menu_populate_rows (AudioOutputMenu *m,
                                 const winome::AudioOutputDevice *devs,
                                 int count,
                                 bool loading)
{
  if (m == nullptr || m->items_box == nullptr)
    return;

  while (GtkWidget *ch = gtk_widget_get_first_child (m->items_box))
    gtk_box_remove (GTK_BOX (m->items_box), ch);
  if (m->labels != nullptr)
    g_ptr_array_set_size (m->labels, 0);
  if (m->targets != nullptr)
    g_ptr_array_set_size (m->targets, 0);

  const char *active_name = nullptr;
  for (int i = 0; i < count; ++i) {
    if (devs[i].is_default && devs[i].name[0] != '\0') {
      active_name = devs[i].name;
      break;
    }
  }
  if (m->header_subtitle != nullptr) {
    if (active_name != nullptr) {
      gtk_label_set_text (GTK_LABEL (m->header_subtitle), active_name);
      gtk_widget_set_visible (m->header_subtitle, TRUE);
    } else if (loading) {
      gtk_label_set_text (GTK_LABEL (m->header_subtitle),
                          tr ("Loading…", "正在加载…"));
      gtk_widget_set_visible (m->header_subtitle, TRUE);
    } else {
      gtk_widget_set_visible (m->header_subtitle, FALSE);
    }
  }

  if (count <= 0 || devs == nullptr) {
    WinomeMenuEntry e{};
    e.label = loading ? tr ("Loading output devices…", "正在加载音频输出设备…")
                      : tr ("No Output Devices", "未发现音频输出设备");
    e.icon_name = "audio-speakers-symbolic";
    gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&e));
  } else {
    for (int i = 0; i < count; ++i) {
      char *lbl = g_strdup (devs[i].name);
      g_ptr_array_add (m->labels, lbl);

      auto *target = g_new0 (AudioOutputRowTarget, 1);
      target->panel = m->panel;
      g_strlcpy (target->device_id, devs[i].id, sizeof (target->device_id));
      target->is_default = devs[i].is_default;
      g_ptr_array_add (m->targets, target);

      WinomeMenuEntry entry{};
      entry.label = lbl;
      entry.icon_name = audio_output_icon_name (devs[i].name);
      entry.checked = devs[i].is_default ? TRUE : FALSE;
      entry.callback = on_audio_output_device_activate;
      entry.user_data = target;
      gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&entry));
    }
  }

  WinomeMenuEntry sep{};
  sep.label = nullptr;
  gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&sep));

  WinomeMenuEntry settings{};
  settings.label = tr ("Sound Settings", "声音设置");
  settings.icon_name = "preferences-system-symbolic";
  settings.callback = on_sound_settings_activate;
  gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&settings));

  gtk_widget_queue_resize (m->items_box);
  if (m->panel != nullptr)
    quick_settings_notify_drawer_content_changed (m->panel, m->menu_root);
}

static GtkWidget *
build_audio_output_menu (GtkWidget *panel)
{
  GtkWidget *menu = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (menu, "quick-toggle-menu");
  gtk_widget_set_hexpand (menu, TRUE);

  GtkWidget *header = build_quick_menu_header (
      "audio-volume-high-symbolic", tr ("Sound Output", "声音输出"),
      tr ("Loading…", "正在加载…"), TRUE);
  if (header != nullptr)
    gtk_box_append (GTK_BOX (menu), header);

  GtkWidget *items_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *scroll = make_quick_menu_scrolled_window (items_box);
  gtk_box_append (GTK_BOX (menu), scroll);

  auto *m = new AudioOutputMenu ();
  m->panel = panel;
  m->menu_root = menu;
  m->header_subtitle = header != nullptr
                           ? GTK_WIDGET (g_object_get_data (G_OBJECT (header),
                                                            "header-subtitle"))
                           : nullptr;
  m->items_box = items_box;
  m->labels = g_ptr_array_new_with_free_func (g_free);
  m->targets = g_ptr_array_new_with_free_func (g_free);
  m->alive = std::make_shared<std::atomic<bool>> (true);

  audio_output_menu_populate_rows (m, nullptr, 0, true);

  auto alive = m->alive;
  std::thread ([m, alive] () {
    struct AudioRefreshPayload {
      AudioOutputMenu *menu = nullptr;
      std::shared_ptr<std::atomic<bool>> alive;
      winome::AudioOutputDevice devs[24] = {};
      int count = 0;
    };
    auto *payload = new AudioRefreshPayload ();
    payload->menu = m;
    payload->alive = alive;
    payload->count = winome::get_audio_output_devices (payload->devs, 24);
    if (payload->count < 0)
      payload->count = 0;

    g_idle_add (
        [] (gpointer ud) -> gboolean {
          std::unique_ptr<AudioRefreshPayload> p (
              static_cast<AudioRefreshPayload *> (ud));
          if (!p->alive->load (std::memory_order_acquire) || p->menu == nullptr)
            return G_SOURCE_REMOVE;
          audio_output_menu_populate_rows (p->menu, p->devs, p->count, false);
          return G_SOURCE_REMOVE;
        },
        payload);
  }).detach ();

  g_object_set_data_full (G_OBJECT (menu), "audio-output-menu", m,
                          audio_output_menu_free);
  return menu;
}

static void
on_volume_output_menu_clicked (GtkButton *button G_GNUC_UNUSED,
                               gpointer user_data)
{
  GtkWidget *row = GTK_WIDGET (user_data);
  GtkWidget *root = find_quick_settings_root (row);
  if (root == nullptr)
    return;
  if (quick_settings_is_menu_open_for (root, row)) {
    winome_quick_settings_close_menu (root, TRUE);
    return;
  }
  GtkWidget *menu = build_audio_output_menu (root);
  quick_settings_toggle_inline_menu (root, row, menu);
}

// --- Bluetooth Menu ---------------------------------------------------------

struct BluetoothRowTarget {
  GtkWidget *panel = nullptr;
  uint64_t address = 0;
  bool connected = false;
  bool paired = false;
};

struct BluetoothMenu {
  GtkWidget *panel = nullptr;
  GtkWidget *menu_root = nullptr;
  GtkWidget *scroll = nullptr;
  GtkWidget *header_icon = nullptr;
  GtkWidget *header_subtitle = nullptr;
  GtkWidget *items_box = nullptr;
  GPtrArray *labels = nullptr;
  GPtrArray *targets = nullptr;
  std::shared_ptr<std::atomic<bool>> alive;
  std::shared_ptr<std::atomic<bool>> in_flight;
  guint refresh_timer_id = 0;
  std::string last_digest;
};

static void
bluetooth_menu_free (gpointer data)
{
  BluetoothMenu *m = static_cast<BluetoothMenu *> (data);
  if (m == nullptr)
    return;
  if (m->alive)
    m->alive->store (false, std::memory_order_release);
  if (m->refresh_timer_id != 0) {
    g_source_remove (m->refresh_timer_id);
    m->refresh_timer_id = 0;
  }
  if (m->labels != nullptr)
    g_ptr_array_free (m->labels, TRUE);
  if (m->targets != nullptr)
    g_ptr_array_free (m->targets, TRUE);
  delete m;
}

static void
on_bluetooth_settings_activate (gpointer G_GNUC_UNUSED user_data)
{
  winome_shell_panel_close_popovers ();
  winome::open_settings_panel ("bluetooth");
}

static void
on_bluetooth_device_activate (gpointer user_data)
{
  const auto *t = static_cast<const BluetoothRowTarget *> (user_data);
  if (t == nullptr || !t->paired || t->address == 0) {
    // Unpaired nearby devices require Windows Settings pairing flow (PIN/SSP).
    winome_shell_panel_close_popovers ();
    std::thread ([] {
      CoInitializeEx (nullptr, COINIT_APARTMENTTHREADED);
      ShellExecuteW (nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr,
                     SW_SHOWNORMAL);
      CoUninitialize ();
    }).detach ();
    return;
  }

  const uint64_t address = t->address;
  const bool want_connect = !t->connected;
  GtkWidget *panel = t->panel;
  if (panel != nullptr)
    g_object_ref (panel);

  std::thread ([address, want_connect, panel] () {
    winome::set_bluetooth_device_connected (address, want_connect);
    if (panel != nullptr) {
      g_idle_add (
          [] (gpointer ud) -> gboolean {
            GtkWidget *p = GTK_WIDGET (ud);
            auto refresh_panel_and_drawer = [] (GtkWidget *qs) {
              winome_quick_settings_refresh (qs);
              GtkWidget *drawer = quick_settings_open_drawer_child (qs);
              if (drawer != nullptr) {
                auto *bm = static_cast<BluetoothMenu *> (
                    g_object_get_data (G_OBJECT (drawer), "bluetooth-menu"));
                if (bm != nullptr)
                  bluetooth_menu_refresh_async (bm, false);
              }
            };
            refresh_panel_and_drawer (p);
            // Bluetooth audio/ACL handshake often settles ~0.5-1.5s after the
            // oneshot driver request returns; schedule a follow-up refresh.
            g_object_ref (p);
            g_timeout_add (
                1500,
                [] (gpointer ud2) -> gboolean {
                  GtkWidget *p2 = GTK_WIDGET (ud2);
                  winome_quick_settings_refresh (p2);
                  GtkWidget *drawer = quick_settings_open_drawer_child (p2);
                  if (drawer != nullptr) {
                    auto *bm = static_cast<BluetoothMenu *> (
                        g_object_get_data (G_OBJECT (drawer), "bluetooth-menu"));
                    if (bm != nullptr)
                      bluetooth_menu_refresh_async (bm, false);
                  }
                  g_object_unref (p2);
                  return G_SOURCE_REMOVE;
                },
                p);
            g_object_unref (p);
            return G_SOURCE_REMOVE;
          },
          panel);
    }
  }).detach ();
}

static void
bluetooth_menu_populate_rows (BluetoothMenu *m,
                              bool bt_enabled,
                              const char *connected_name,
                              const winome::BluetoothDevice *devs,
                              int count,
                              bool loading)
{
  if (m == nullptr || m->items_box == nullptr)
    return;

  if (m->header_icon != nullptr) {
    if (bt_enabled)
      gtk_widget_add_css_class (m->header_icon, "active");
    else
      gtk_widget_remove_css_class (m->header_icon, "active");
  }
  if (m->header_subtitle != nullptr) {
    const char *sub = (connected_name != nullptr && connected_name[0] != '\0')
                          ? connected_name
                          : (bt_enabled ? tr ("On", "已开启")
                                        : tr ("Off", "已关闭"));
    gtk_label_set_text (GTK_LABEL (m->header_subtitle), sub);
    gtk_widget_set_visible (m->header_subtitle, TRUE);
  }

  // Skip rebuilding rows when the periodic 3s refresh returns identical state,
  // preventing mid-touch-scroll widget teardown and scroll resets.
  std::string digest = bt_enabled ? "1|" : "0|";
  digest += loading ? "L|" : "R|";
  if (bt_enabled && count > 0 && devs != nullptr) {
    for (int i = 0; i < count; ++i) {
      if (!devs[i].paired)
        continue;
      digest += std::to_string (devs[i].address);
      digest += ':';
      digest += devs[i].name;
      digest += devs[i].connected ? ":1;" : ":0;";
    }
  }
  if (!m->last_digest.empty () && m->last_digest == digest)
    return;
  m->last_digest = std::move (digest);

  const double prev_vpos = quick_menu_scroll_get_vpos (m->scroll);

  while (GtkWidget *ch = gtk_widget_get_first_child (m->items_box))
    gtk_box_remove (GTK_BOX (m->items_box), ch);
  if (m->labels != nullptr)
    g_ptr_array_set_size (m->labels, 0);
  if (m->targets != nullptr)
    g_ptr_array_set_size (m->targets, 0);

  int paired_count = 0;
  if (bt_enabled && count > 0 && devs != nullptr) {
    for (int i = 0; i < count; ++i) {
      if (devs[i].paired)
        ++paired_count;
    }
  }

  if (!bt_enabled) {
    WinomeMenuEntry e{};
    e.label = tr ("Bluetooth is Off", "蓝牙已关闭");
    e.icon_name = "bluetooth-disabled-symbolic";
    gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&e));
  } else if (paired_count == 0) {
    WinomeMenuEntry e{};
    e.label = loading ? tr ("Loading paired devices…", "正在加载已配对设备…")
                      : tr ("No Paired Devices", "暂无已配对设备");
    e.icon_name = "bluetooth-active-symbolic";
    gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&e));
  } else {
    // Match upstream GNOME Shell (js/ui/status/bluetooth.js): Quick Settings
    // lists only paired/known devices with explicit Connected / Paired status,
    // never conflating paired (disconnected) devices with nearby discovery.
    for (int i = 0; i < count; ++i) {
      if (!devs[i].paired)
        continue;
      char *lbl = g_strdup (devs[i].name);
      g_ptr_array_add (m->labels, lbl);

      auto *target = g_new0 (BluetoothRowTarget, 1);
      target->panel = m->panel;
      target->address = devs[i].address;
      target->connected = devs[i].connected;
      target->paired = true;
      g_ptr_array_add (m->targets, target);

      WinomeMenuEntry entry{};
      entry.label = lbl;
      entry.icon_name = devs[i].connected ? "bluetooth-active-symbolic"
                                          : "bluetooth-symbolic";
      entry.checked = devs[i].connected ? TRUE : FALSE;
      entry.callback = on_bluetooth_device_activate;
      entry.user_data = target;
      GtkWidget *row = make_quick_menu_item (&entry);
      gtk_widget_add_css_class (row, "bt-device-item");

      // Append right-aligned state label inside the row's content box so
      // paired-but-disconnected devices are clearly distinguished from active
      // connections (and never mistaken for newly discovered nearby devices).
      GtkWidget *inner = gtk_widget_get_first_child (row);
      if (inner != nullptr && GTK_IS_BOX (inner)) {
        GtkWidget *state_lbl = gtk_label_new (
            devs[i].connected ? tr ("Connected", "已连接")
                              : tr ("Paired", "已配对"));
        gtk_widget_add_css_class (state_lbl, "device-subtitle");
        gtk_widget_set_valign (state_lbl, GTK_ALIGN_CENTER);
        gtk_widget_set_halign (state_lbl, GTK_ALIGN_END);
        gtk_box_append (GTK_BOX (inner), state_lbl);
      }

      gtk_box_append (GTK_BOX (m->items_box), row);
    }
  }

  WinomeMenuEntry sep{};
  sep.label = nullptr;
  gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&sep));

  WinomeMenuEntry settings{};
  settings.label = tr ("Bluetooth Settings", "蓝牙设置");
  settings.icon_name = "preferences-system-symbolic";
  settings.callback = on_bluetooth_settings_activate;
  gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&settings));

  gtk_widget_queue_resize (m->items_box);
  quick_menu_scroll_restore_vpos (m->scroll, prev_vpos);
  if (m->panel != nullptr)
    quick_settings_notify_drawer_content_changed (m->panel, m->menu_root);
}

static void
bluetooth_menu_refresh_async (BluetoothMenu *m, bool issue_inquiry)
{
  if (m == nullptr || !m->alive || !m->alive->load (std::memory_order_acquire))
    return;
  bool expected = false;
  if (!m->in_flight->compare_exchange_strong (expected, true,
                                              std::memory_order_acq_rel)) {
    return;
  }

  auto alive = m->alive;
  auto in_flight = m->in_flight;
  std::thread ([m, alive, in_flight, issue_inquiry] () {
    struct BtRefreshPayload {
      BluetoothMenu *menu = nullptr;
      std::shared_ptr<std::atomic<bool>> alive;
      std::shared_ptr<std::atomic<bool>> in_flight;
      bool present = false;
      bool enabled = false;
      char connected_name[249] = "";
      winome::BluetoothDevice devs[24] = {};
      int count = 0;
    };
    auto *payload = new BtRefreshPayload ();
    payload->menu = m;
    payload->alive = alive;
    payload->in_flight = in_flight;
    winome::get_bluetooth_status (&payload->present, &payload->enabled,
                                  payload->connected_name,
                                  sizeof (payload->connected_name));
    if (payload->enabled) {
      payload->count = winome::get_bluetooth_devices_ex (
          payload->devs, 24, issue_inquiry);
      if (payload->count < 0)
        payload->count = 0;
    }

    g_idle_add (
        [] (gpointer ud) -> gboolean {
          std::unique_ptr<BtRefreshPayload> p (
              static_cast<BtRefreshPayload *> (ud));
          p->in_flight->store (false, std::memory_order_release);
          if (!p->alive->load (std::memory_order_acquire) || p->menu == nullptr)
            return G_SOURCE_REMOVE;
          bluetooth_menu_populate_rows (p->menu, p->enabled, p->connected_name,
                                        p->devs, p->count, false);
          if (p->menu->panel != nullptr)
            winome_quick_settings_refresh (p->menu->panel);
          return G_SOURCE_REMOVE;
        },
        payload);
  }).detach ();
}

static gboolean
on_bluetooth_menu_periodic_refresh (gpointer user_data)
{
  BluetoothMenu *m = static_cast<BluetoothMenu *> (user_data);
  if (m == nullptr || !m->alive || !m->alive->load (std::memory_order_acquire))
    return G_SOURCE_REMOVE;
  // Refresh paired/connected state without issuing an active radio inquiry.
  bluetooth_menu_refresh_async (m, false);
  return G_SOURCE_CONTINUE;
}

static GtkWidget *
build_bluetooth_menu (gpointer user_data)
{
  GtkWidget *panel = GTK_WIDGET (user_data);
  bool bt_present = false, bt_enabled = false;
  char bt_name[249] = "";
  winome::get_bluetooth_status (&bt_present, &bt_enabled, bt_name,
                                sizeof (bt_name));

  winome::BluetoothDevice devs[24] = {};
  int count = 0;
  // Open immediately without blocking the GTK main thread on synchronous
  // Bluetooth device enumeration; bluetooth_menu_refresh_async() populates live.

  GtkWidget *menu = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (menu, "quick-toggle-menu");
  gtk_widget_set_hexpand (menu, TRUE);

  const char *subtitle = bt_name[0] != '\0'
                             ? bt_name
                             : (bt_enabled ? tr ("On", "已开启")
                                           : tr ("Off", "已关闭"));
  GtkWidget *header = build_quick_menu_header (
      "bluetooth-active-symbolic", tr ("Bluetooth", "蓝牙"), subtitle,
      bt_enabled ? TRUE : FALSE);
  if (header != nullptr)
    gtk_box_append (GTK_BOX (menu), header);

  GtkWidget *items_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *scroll = make_quick_menu_scrolled_window (items_box);
  gtk_box_append (GTK_BOX (menu), scroll);

  auto *m = new BluetoothMenu ();
  m->panel = panel;
  m->menu_root = menu;
  m->scroll = scroll;
  m->header_icon = header != nullptr
                       ? GTK_WIDGET (g_object_get_data (G_OBJECT (header),
                                                        "header-icon"))
                       : nullptr;
  m->header_subtitle = header != nullptr
                           ? GTK_WIDGET (g_object_get_data (G_OBJECT (header),
                                                            "header-subtitle"))
                           : nullptr;
  m->items_box = items_box;
  m->labels = g_ptr_array_new_with_free_func (g_free);
  m->targets = g_ptr_array_new_with_free_func (g_free);
  m->alive = std::make_shared<std::atomic<bool>> (true);
  m->in_flight = std::make_shared<std::atomic<bool>> (false);

  bluetooth_menu_populate_rows (m, bt_enabled, bt_name, devs, count,
                                bt_enabled && count == 0);

  // Live refresh while open: immediate fast paired-device query + 3-second
  // periodic paired/connected status refresh (no active nearby inquiry scan).
  m->refresh_timer_id =
      g_timeout_add_seconds (3, on_bluetooth_menu_periodic_refresh, m);
  if (bt_enabled)
    bluetooth_menu_refresh_async (m, false);

  g_object_set_data_full (G_OBJECT (menu), "bluetooth-menu", m,
                          bluetooth_menu_free);
  return menu;
}

// --- Background Apps Toggle & Drawer (js/ui/status/backgroundApps.js) ------

struct BackgroundAppsMenu {
  GtkWidget *panel = nullptr;
  GtkWidget *menu_root = nullptr;
  GtkWidget *scroll = nullptr;
  GtkWidget *header_subtitle = nullptr;
  GtkWidget *desc_label = nullptr;
  GtkWidget *items_box = nullptr;
  std::shared_ptr<std::atomic<bool>> alive;
  std::string last_digest;
};

static void
background_apps_menu_free (gpointer data)
{
  auto *m = static_cast<BackgroundAppsMenu *> (data);
  if (m != nullptr) {
    if (m->alive)
      m->alive->store (false, std::memory_order_release);
    delete m;
  }
}

static const winome::BackgroundAppEntry *
bg_app_row_entry (GtkWidget *row)
{
  if (row == nullptr)
    return nullptr;
  return static_cast<const winome::BackgroundAppEntry *> (
      g_object_get_data (G_OBJECT (row), "bg-app-entry"));
}

static void
on_bg_app_row_primary_pressed (GtkGestureClick *gesture,
                               int n_press G_GNUC_UNUSED,
                               double x,
                               double y,
                               gpointer user_data)
{
  GtkWidget *target =
      gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture));
  if (target != nullptr &&
      !winome::is_quick_menu_release_inside (
          x, y, gtk_widget_get_width (target), gtk_widget_get_height (target))) {
    return;
  }
  GtkWidget *row = GTK_WIDGET (user_data);
  if (row != nullptr) {
    const gint64 last_lp = static_cast<gint64> (reinterpret_cast<intptr_t> (
        g_object_get_data (G_OBJECT (row), "winome-bg-lp-us")));
    if (last_lp > 0 && (g_get_monotonic_time () - last_lp) < 600000) {
      g_object_set_data (G_OBJECT (row), "winome-bg-lp-us", nullptr);
      return;
    }
  }
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  const auto *entry = bg_app_row_entry (row);
  if (entry == nullptr)
    return;
  winome::BackgroundAppEntry copy = *entry;
  POINT pt{};
  GetCursorPos (&pt);
  winome_shell_panel_close_popovers_immediate ();
  winome::background_apps_activate (copy, false, pt.x, pt.y);
}

static void
on_bg_app_row_secondary_pressed (GtkGestureClick *gesture,
                                 int n_press G_GNUC_UNUSED,
                                 double x G_GNUC_UNUSED,
                                 double y G_GNUC_UNUSED,
                                 gpointer user_data)
{
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  const auto *entry = bg_app_row_entry (GTK_WIDGET (user_data));
  if (entry == nullptr || entry->kind != winome::BackgroundAppKind::TrayApp)
    return;
  winome::BackgroundAppEntry copy = *entry;
  POINT pt{};
  GetCursorPos (&pt);
  winome_shell_panel_close_popovers_immediate ();
  winome::background_apps_activate (copy, true, pt.x, pt.y);
}

static void
on_bg_app_tray_menu_clicked (GtkButton *button G_GNUC_UNUSED,
                             gpointer user_data)
{
  const auto *entry = bg_app_row_entry (GTK_WIDGET (user_data));
  if (entry == nullptr || entry->kind != winome::BackgroundAppKind::TrayApp)
    return;
  winome::BackgroundAppEntry copy = *entry;
  POINT pt{};
  GetCursorPos (&pt);
  winome_shell_panel_close_popovers_immediate ();
  winome::background_apps_activate (copy, true, pt.x, pt.y);
}

static void
on_bg_app_quit_clicked (GtkButton *button, gpointer user_data)
{
  const auto *entry = bg_app_row_entry (GTK_WIDGET (user_data));
  if (entry == nullptr)
    return;
  gtk_widget_set_sensitive (GTK_WIDGET (button), FALSE);
  GtkWidget *spinner = gtk_spinner_new ();
  gtk_widget_add_css_class (spinner, "spinner");
  gtk_widget_set_size_request (spinner, 16, 16);
  gtk_spinner_start (GTK_SPINNER (spinner));
  gtk_button_set_child (button, spinner);
  winome::background_apps_quit_async (*entry);
}

static void
on_bg_app_force_kill_tree_clicked (GtkButton *button, gpointer user_data)
{
  const auto *entry = bg_app_row_entry (GTK_WIDGET (user_data));
  if (entry == nullptr)
    return;
  gtk_widget_set_sensitive (GTK_WIDGET (button), FALSE);
  GtkWidget *spinner = gtk_spinner_new ();
  gtk_widget_add_css_class (spinner, "spinner");
  gtk_widget_set_size_request (spinner, 16, 16);
  gtk_spinner_start (GTK_SPINNER (spinner));
  gtk_button_set_child (button, spinner);
  winome::background_apps_force_kill_tree_async (*entry);
}

static void
on_bg_apps_refresh_clicked (GtkButton *button G_GNUC_UNUSED,
                            gpointer G_GNUC_UNUSED user_data)
{
  winome::background_apps_refresh_async (true);
}

static void
on_bg_apps_native_tray_clicked (gpointer G_GNUC_UNUSED user_data)
{
  winome_shell_panel_close_popovers_immediate ();
  AllowSetForegroundWindow (ASFW_ANY);
  winome::systray_toggle_native_overflow ();
}

static void
on_bg_apps_settings_clicked (gpointer user_data)
{
  on_settings_clicked (nullptr, user_data);
}

static GtkWidget *
make_background_app_item_row (const winome::BackgroundAppEntry &entry)
{
  GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_widget_add_css_class (row, "popup-menu-item");
  gtk_widget_add_css_class (row, "background-app-item");
  if (entry.attention)
    gtk_widget_add_css_class (row, "tray-attention");
  gtk_widget_set_tooltip_text (
      row, entry.tooltip.empty () ? entry.title.c_str () : entry.tooltip.c_str ());

  auto *copy = new winome::BackgroundAppEntry (entry);
  g_object_set_data_full (
      G_OBJECT (row), "bg-app-entry", copy,
      +[](gpointer p) { delete static_cast<winome::BackgroundAppEntry *> (p); });

  GtkWidget *info_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_widget_set_hexpand (info_box, TRUE);
  gtk_widget_set_valign (info_box, GTK_ALIGN_CENTER);

  GtkWidget *icon = nullptr;
  GdkTexture *tex = winome::background_apps_create_icon_texture (entry, 24);
  if (tex != nullptr) {
    icon = gtk_image_new_from_paintable (GDK_PAINTABLE (tex));
    g_object_unref (tex);
  } else {
    icon = gtk_image_new_from_icon_name (
        entry.fallback_icon_name.empty () ? "application-x-executable-symbolic"
                                          : entry.fallback_icon_name.c_str ());
  }
  gtk_image_set_pixel_size (GTK_IMAGE (icon), 24);
  gtk_widget_add_css_class (icon, "popup-menu-icon");
  gtk_widget_set_valign (icon, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (info_box), icon);

  GtkWidget *text_col = gtk_box_new (GTK_ORIENTATION_VERTICAL, 1);
  gtk_widget_set_hexpand (text_col, TRUE);
  gtk_widget_set_valign (text_col, GTK_ALIGN_CENTER);

  GtkWidget *title_lbl = gtk_label_new (entry.title.c_str ());
  gtk_widget_add_css_class (title_lbl, "title");
  gtk_label_set_xalign (GTK_LABEL (title_lbl), 0.0f);
  gtk_label_set_single_line_mode (GTK_LABEL (title_lbl), TRUE);
  gtk_label_set_ellipsize (GTK_LABEL (title_lbl), PANGO_ELLIPSIZE_END);
  gtk_box_append (GTK_BOX (text_col), title_lbl);

  std::string sub = winome::format_background_app_subtitle (
      entry.kind, entry.detail, winome::is_zh (), entry.pids.size ());
  if (entry.close_failed) {
    sub += " · ";
    sub += tr ("Close failed", "常规关闭未生效");
  } else if (entry.moved_to_foreground) {
    sub += " · ";
    sub += tr ("Moved to foreground", "已切回前台");
  }
  GtkWidget *sub_lbl = gtk_label_new (sub.c_str ());
  gtk_widget_add_css_class (sub_lbl, "subtitle");
  gtk_label_set_xalign (GTK_LABEL (sub_lbl), 0.0f);
  gtk_label_set_single_line_mode (GTK_LABEL (sub_lbl), TRUE);
  gtk_label_set_ellipsize (GTK_LABEL (sub_lbl), PANGO_ELLIPSIZE_END);
  gtk_box_append (GTK_BOX (text_col), sub_lbl);

  gtk_box_append (GTK_BOX (info_box), text_col);
  gtk_box_append (GTK_BOX (row), info_box);

  // Bind row activation gestures only to info_box so right-side action buttons
  // never trigger row activation alongside their own action.
  GtkGesture *primary_click = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (primary_click),
                                 GDK_BUTTON_PRIMARY);
  g_signal_connect (primary_click, "released",
                    G_CALLBACK (on_bg_app_row_primary_pressed), row);
  gtk_widget_add_controller (info_box, GTK_EVENT_CONTROLLER (primary_click));

  if (entry.kind == winome::BackgroundAppKind::TrayApp) {
    GtkGesture *secondary_click = gtk_gesture_click_new ();
    gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (secondary_click),
                                   GDK_BUTTON_SECONDARY);
    g_signal_connect (secondary_click, "pressed",
                      G_CALLBACK (on_bg_app_row_secondary_pressed), row);
    gtk_widget_add_controller (info_box, GTK_EVENT_CONTROLLER (secondary_click));

    GtkGesture *lp = gtk_gesture_long_press_new ();
    gtk_gesture_single_set_touch_only (GTK_GESTURE_SINGLE (lp), FALSE);
    g_signal_connect (
        lp, "pressed",
        G_CALLBACK (+[] (GtkGestureLongPress *g, double, double, gpointer ud) {
          GtkWidget *r = GTK_WIDGET (ud);
          gtk_gesture_set_state (GTK_GESTURE (g), GTK_EVENT_SEQUENCE_CLAIMED);
          if (r != nullptr) {
            g_object_set_data (G_OBJECT (r), "winome-bg-lp-us",
                               reinterpret_cast<gpointer> (
                                   static_cast<intptr_t> (g_get_monotonic_time ())));
          }
          const auto *e = bg_app_row_entry (r);
          if (e == nullptr || e->kind != winome::BackgroundAppKind::TrayApp)
            return;
          winome::BackgroundAppEntry copy = *e;
          POINT pt{};
          GetCursorPos (&pt);
          winome_shell_panel_close_popovers_immediate ();
          winome::background_apps_activate (copy, true, pt.x, pt.y);
        }),
        row);
    gtk_widget_add_controller (info_box, GTK_EVENT_CONTROLLER (lp));
  }

  GtkWidget *actions_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  gtk_widget_set_valign (actions_box, GTK_ALIGN_CENTER);

  if (entry.kind == winome::BackgroundAppKind::TrayApp) {
    GtkWidget *menu_btn = gtk_button_new_from_icon_name ("open-menu-symbolic");
    gtk_widget_add_css_class (menu_btn, "icon-button");
    gtk_widget_add_css_class (menu_btn, "bg-app-action-btn");
    gtk_widget_set_focus_on_click (menu_btn, FALSE);
    gtk_widget_set_tooltip_text (
        menu_btn, tr ("Tray Menu (or Right-Click)", "托盘菜单（也可右键点击）"));
    g_signal_connect (menu_btn, "clicked",
                      G_CALLBACK (on_bg_app_tray_menu_clicked), row);
    gtk_box_append (GTK_BOX (actions_box), menu_btn);
  }

  if (entry.kind == winome::BackgroundAppKind::BackgroundApp || entry.pid != 0) {
    if (winome::should_use_force_kill_button (entry)) {
      GtkWidget *kill_btn =
          gtk_button_new_from_icon_name ("process-stop-symbolic");
      gtk_widget_add_css_class (kill_btn, "icon-button");
      gtk_widget_add_css_class (kill_btn, "bg-app-action-btn");
      gtk_widget_add_css_class (kill_btn, "bg-app-force-kill-btn");
      gtk_widget_add_css_class (kill_btn, "destructive-action");
      gtk_widget_set_focus_on_click (kill_btn, FALSE);
      gtk_widget_set_tooltip_text (
          kill_btn,
          tr ("Force Kill Process Tree (normal close failed)",
              "强制结束进程树（常规关闭未生效）"));
      g_signal_connect (kill_btn, "clicked",
                        G_CALLBACK (on_bg_app_force_kill_tree_clicked), row);
      gtk_box_append (GTK_BOX (actions_box), kill_btn);
    } else {
      GtkWidget *quit_btn =
          gtk_button_new_from_icon_name ("window-close-symbolic");
      gtk_widget_add_css_class (quit_btn, "icon-button");
      gtk_widget_add_css_class (quit_btn, "bg-app-action-btn");
      gtk_widget_set_focus_on_click (quit_btn, FALSE);
      gtk_widget_set_tooltip_text (quit_btn, tr ("Quit App", "退出应用"));
      g_signal_connect (quit_btn, "clicked",
                        G_CALLBACK (on_bg_app_quit_clicked), row);
      gtk_box_append (GTK_BOX (actions_box), quit_btn);
    }
  }

  if (gtk_widget_get_first_child (actions_box) != nullptr)
    gtk_box_append (GTK_BOX (row), actions_box);

  return row;
}

static std::string
compute_bg_menu_digest (const std::vector<winome::BackgroundAppEntry> &entries,
                        bool show_native_tray)
{
  std::string out = show_native_tray ? "N1|" : "N0|";
  for (const auto &e : entries) {
    out += (e.kind == winome::BackgroundAppKind::TrayApp) ? "T:" : "B:";
    out += e.key;
    out += ':';
    out += e.title;
    out += ':';
    out += e.detail;
    out += e.moved_to_foreground ? ":F" : ":B";
    out += e.close_failed ? "X" : "O";
    out += e.attention ? "A;" : "-;";
  }
  return out;
}

static void
background_apps_menu_populate (BackgroundAppsMenu *m,
                               const std::vector<winome::BackgroundAppEntry> &entries,
                               bool force_rebuild)
{
  if (m == nullptr || m->items_box == nullptr ||
      !m->alive || !m->alive->load (std::memory_order_acquire)) {
    return;
  }

  const bool show_native_tray = (winome::get_config ().tray_location != "panel");
  const std::string digest = compute_bg_menu_digest (entries, show_native_tray);
  if (!force_rebuild && m->last_digest == digest)
    return;
  m->last_digest = digest;

  size_t tray_count = 0;
  size_t bg_count = 0;
  for (const auto &e : entries) {
    if (e.kind == winome::BackgroundAppKind::TrayApp)
      ++tray_count;
    else
      ++bg_count;
  }

  if (m->header_subtitle != nullptr) {
    const std::string sub = winome::format_background_apps_header_subtitle (
        tray_count, bg_count, winome::is_zh ());
    gtk_label_set_text (GTK_LABEL (m->header_subtitle), sub.c_str ());
    gtk_widget_set_visible (m->header_subtitle, TRUE);
  }
  if (m->desc_label != nullptr)
    gtk_widget_set_visible (m->desc_label, entries.empty () ? FALSE : TRUE);

  const double prev_vpos = quick_menu_scroll_get_vpos (m->scroll);

  while (GtkWidget *ch = gtk_widget_get_first_child (m->items_box))
    gtk_box_remove (GTK_BOX (m->items_box), ch);

  if (entries.empty ()) {
    WinomeMenuEntry empty_e{};
    empty_e.label = tr ("No background or tray apps running",
                        "当前无运行中的后台或托盘应用");
    empty_e.icon_name = "background-app-ghost-symbolic";
    GtkWidget *empty_row = make_quick_menu_item (&empty_e);
    gtk_widget_add_css_class (empty_row, "background-app-item");
    gtk_box_append (GTK_BOX (m->items_box), empty_row);
  } else {
    for (const auto &entry : entries)
      gtk_box_append (GTK_BOX (m->items_box), make_background_app_item_row (entry));
  }

  WinomeMenuEntry sep{};
  sep.label = nullptr;
  gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&sep));

  if (show_native_tray) {
    WinomeMenuEntry native_e{};
    native_e.label = tr ("Open Windows Native Tray", "打开 Windows 原生托盘");
    native_e.icon_name = "open-menu-symbolic";
    native_e.callback = on_bg_apps_native_tray_clicked;
    gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&native_e));
  }

  // Plugin-contributed background_apps.actions slot (context actions + UI slots).
  {
    const auto bg_actions = winome::plugin_host_get_context_actions (
        "background_apps.actions", "", "");
    const auto bg_slots =
        winome::plugin_host_snapshot_ui_slots ("background_apps.actions");
    if (!bg_actions.empty () || !bg_slots.empty ()) {
      WinomeMenuEntry bg_sep{};
      bg_sep.label = nullptr;
      gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&bg_sep));
      struct BgPluginAct {
        std::string plugin_id;
        std::string action_id;
      };
      for (const auto &act : bg_actions) {
        auto *ctx = new BgPluginAct{act.plugin_id, act.action_id};
        WinomeMenuEntry pe{};
        pe.label = act.title.c_str ();
        pe.icon_name = act.icon.empty () ? "application-x-addon-symbolic"
                                         : act.icon.c_str ();
        pe.callback = +[] (gpointer ud) {
          auto *c = static_cast<BgPluginAct *> (ud);
          if (c == nullptr)
            return;
          winome_shell_panel_close_popovers_immediate ();
          winome::plugin_host_emit_context_action (
              c->plugin_id, "background_apps.actions", c->action_id, "", "");
        };
        pe.user_data = ctx;
        GtkWidget *item = make_quick_menu_item (&pe);
        g_object_set_data_full (
            G_OBJECT (item), "bg-plugin-act", ctx,
            [] (gpointer p) { delete static_cast<BgPluginAct *> (p); });
        gtk_box_append (GTK_BOX (m->items_box), item);
      }
      if (!bg_slots.empty ()) {
        GtkWidget *slot_host = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
        winome::rebuild_plugin_slot_box_gtk (
            slot_host, "background_apps.actions", bg_slots,
            winome::PluginUiSurface::PopoverCard,
            [] (const std::string &pid, const std::string &sl,
                const std::string &wid, const std::string &ev,
                const std::string &val) {
              winome::plugin_host_emit_ui_event (pid, sl, wid, ev, val);
            });
        gtk_box_append (GTK_BOX (m->items_box), slot_host);
      }
    }
  }

  WinomeMenuEntry settings_e{};
  settings_e.label = tr ("App & Tray Settings", "后台与托盘设置");
  settings_e.icon_name = "preferences-system-symbolic";
  settings_e.callback = on_bg_apps_settings_clicked;
  gtk_box_append (GTK_BOX (m->items_box), make_quick_menu_item (&settings_e));

  gtk_widget_queue_resize (m->items_box);
  quick_menu_scroll_restore_vpos (m->scroll, prev_vpos);
  if (m->panel != nullptr)
    quick_settings_notify_drawer_content_changed (m->panel, m->menu_root);
}

static GtkWidget *
build_background_apps_menu (gpointer user_data)
{
  GtkWidget *panel = GTK_WIDGET (user_data);
  const std::vector<winome::BackgroundAppEntry> entries =
      winome::background_apps_get_snapshot ();

  size_t tray_count = 0;
  size_t bg_count = 0;
  for (const auto &e : entries) {
    if (e.kind == winome::BackgroundAppKind::TrayApp)
      ++tray_count;
    else
      ++bg_count;
  }

  GtkWidget *menu = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (menu, "quick-toggle-menu");
  gtk_widget_set_hexpand (menu, TRUE);

  const std::string hdr_sub = winome::format_background_apps_header_subtitle (
      tray_count, bg_count, winome::is_zh ());
  GtkWidget *header = build_quick_menu_header (
      "background-app-ghost-symbolic",
      tr ("Background Apps", "后台应用"),
      hdr_sub.c_str (), FALSE);
  if (header != nullptr) {
    if (GtkWidget *hdr_row = gtk_widget_get_first_child (header)) {
      GtkWidget *refresh_btn =
          gtk_button_new_from_icon_name ("view-refresh-symbolic");
      gtk_widget_add_css_class (refresh_btn, "icon-button");
      gtk_widget_add_css_class (refresh_btn, "bg-app-action-btn");
      gtk_widget_set_focus_on_click (refresh_btn, FALSE);
      gtk_widget_set_valign (refresh_btn, GTK_ALIGN_CENTER);
      gtk_widget_set_tooltip_text (refresh_btn, tr ("Refresh", "刷新列表"));
      g_signal_connect (refresh_btn, "clicked",
                        G_CALLBACK (on_bg_apps_refresh_clicked), nullptr);
      gtk_box_append (GTK_BOX (hdr_row), refresh_btn);
    }
    gtk_box_append (GTK_BOX (menu), header);
  }

  GtkWidget *desc_label = gtk_label_new (
      tr ("Apps running in the background or system tray",
          "在后台运行或驻留系统托盘的应用"));
  gtk_widget_add_css_class (desc_label, "background-apps-desc");
  gtk_label_set_xalign (GTK_LABEL (desc_label), 0.0f);
  gtk_label_set_wrap (GTK_LABEL (desc_label), TRUE);
  gtk_widget_set_visible (desc_label, entries.empty () ? FALSE : TRUE);
  gtk_box_append (GTK_BOX (menu), desc_label);

  GtkWidget *items_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  GtkWidget *scroll = make_quick_menu_scrolled_window (items_box);
  gtk_box_append (GTK_BOX (menu), scroll);

  auto *m = new BackgroundAppsMenu ();
  m->panel = panel;
  m->menu_root = menu;
  m->scroll = scroll;
  m->header_subtitle = header != nullptr
                           ? GTK_WIDGET (g_object_get_data (G_OBJECT (header),
                                                            "header-subtitle"))
                           : nullptr;
  m->desc_label = desc_label;
  m->items_box = items_box;
  m->alive = std::make_shared<std::atomic<bool>> (true);

  g_object_set_data_full (G_OBJECT (menu), "bg-apps-menu", m,
                          background_apps_menu_free);
  background_apps_menu_populate (m, entries, true);
  winome::background_apps_refresh_async (false);
  return menu;
}

static void
on_bg_apps_toggle_clicked (GtkButton *button, gpointer user_data)
{
  GtkWidget *root = GTK_WIDGET (user_data);
  if (root == nullptr)
    root = find_quick_settings_root (GTK_WIDGET (button));
  if (root == nullptr)
    return;
  GtkWidget *menu = build_background_apps_menu (root);
  quick_settings_toggle_inline_menu (root, GTK_WIDGET (button), menu);
}

static GtkWidget *
make_background_apps_toggle (GtkWidget *root)
{
  GtkWidget *btn = gtk_button_new ();
  gtk_widget_add_css_class (btn, "quick-toggle");
  gtk_widget_add_css_class (btn, "button");
  gtk_widget_add_css_class (btn, "background-apps-quick-toggle");
  gtk_widget_set_focus_on_click (btn, FALSE);
  gtk_widget_set_hexpand (btn, TRUE);
  gtk_widget_set_vexpand (btn, FALSE);

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_valign (box, GTK_ALIGN_CENTER);

  GtkWidget *title = gtk_label_new ("");
  gtk_widget_add_css_class (title, "quick-toggle-title");
  gtk_label_set_xalign (GTK_LABEL (title), 0.0f);
  gtk_label_set_ellipsize (GTK_LABEL (title), PANGO_ELLIPSIZE_END);
  gtk_widget_set_hexpand (title, TRUE);
  gtk_widget_set_valign (title, GTK_ALIGN_CENTER);

  GtkWidget *arrow = gtk_image_new_from_icon_name ("go-next-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (arrow), QUICK_ICON_SIZE);
  gtk_widget_set_valign (arrow, GTK_ALIGN_CENTER);

  gtk_box_append (GTK_BOX (box), title);
  gtk_box_append (GTK_BOX (box), arrow);
  gtk_button_set_child (GTK_BUTTON (btn), box);

  g_object_set_data (G_OBJECT (btn), "bg-apps-title", title);
  g_signal_connect (btn, "clicked",
                    G_CALLBACK (on_bg_apps_toggle_clicked), root);
  gtk_widget_set_visible (btn, FALSE);
  return btn;
}

static void set_qs_label_if_changed (GtkWidget *label, const char *text);

static void
sync_background_apps_toggle (GtkWidget *quick_settings)
{
  if (quick_settings == nullptr)
    return;
  GtkWidget *btn = GTK_WIDGET (
      g_object_get_data (G_OBJECT (quick_settings), "bg-apps-toggle"));
  if (btn == nullptr)
    return;

  const std::vector<winome::BackgroundAppEntry> entries =
      winome::background_apps_get_snapshot ();

  GtkWidget *title =
      GTK_WIDGET (g_object_get_data (G_OBJECT (btn), "bg-apps-title"));
  if (title != nullptr) {
    const std::string label = winome::format_background_apps_toggle_title (
        entries.size (), winome::is_zh ());
    set_qs_label_if_changed (title, label.c_str ());
  }

  const bool drawer_open =
      quick_settings_is_menu_open_for (quick_settings, btn);
  const bool want_vis = drawer_open || !entries.empty ();
  const bool vis_changed =
      gtk_widget_get_visible (btn) != (want_vis ? TRUE : FALSE);
  if (vis_changed)
    gtk_widget_set_visible (btn, want_vis ? TRUE : FALSE);

  if (GtkWidget *drawer = quick_settings_open_drawer_child (quick_settings)) {
    if (auto *m = static_cast<BackgroundAppsMenu *> (
            g_object_get_data (G_OBJECT (drawer), "bg-apps-menu"))) {
      background_apps_menu_populate (m, entries, false);
    }
  }
  if (vis_changed)
    winome_shell_panel_sync_popover_size (quick_settings);
}

static void
on_qs_background_apps_changed (void *data)
{
  sync_background_apps_toggle (GTK_WIDGET (data));
}

static void qs_register_and_sync_plugins (GtkWidget *root);

GtkWidget *
winome_quick_settings_new (void)
{
  GtkWidget *root;
  GtkWidget *grid;
  GtkWidget *volume_slider, *volume_icon, *volume_button;
  GtkWidget *brightness_slider, *brightness_row = NULL;
  GtkWidget *wlan = NULL, *bluetooth = NULL, *powermode = NULL;
  GtkWidget *nightlight = NULL, *darkmode = NULL, *dnd = NULL;
  GtkWidget *wsmode = NULL;
  GtkWidget *keyboard = NULL, *airplane = NULL;
  GtkWidget *power_icon, *power_title, *power_toggle;

  root = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_add_css_class (root, "quick-settings");

  grid = winome_quick_settings_grid_new ();
  gtk_widget_add_css_class (grid, "quick-settings-grid");
  g_object_set_data (G_OBJECT (root), "qs-grid", grid);
  gtk_box_append (GTK_BOX (root), grid);

  GtkGesture *grid_click = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (grid_click), 0);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (grid_click),
                                              GTK_PHASE_CAPTURE);
  g_signal_connect (grid_click, "pressed",
                    G_CALLBACK (on_grid_capture_pressed), root);
  gtk_widget_add_controller (grid, GTK_EVENT_CONTROLLER (grid_click));

  // --- Row 0: system item (battery + action buttons), full width ---
  {
    GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class (row, "quick-settings-system-item");

    // PowerToggle: non-toggling .quick-toggle.power-item with battery icon +
    // percentage as title (status/system.js); clicking opens the Power Off Menu
    // below Row 0.
    GtkWidget *power = create_toggle_capsule (false,
                                              "battery-level-100-symbolic",
                                              "100%", NULL,
                                              &power_icon, &power_title, NULL);
    power_toggle = power;
    gtk_widget_add_css_class (power, "power-item");
    gtk_widget_set_focus_on_click (power, FALSE);
    gtk_widget_set_hexpand (power, FALSE);
    gtk_widget_set_vexpand (power, FALSE);
    g_signal_connect (power, "clicked",
                      G_CALLBACK (on_power_item_clicked), row);
    gtk_box_append (GTK_BOX (row), power);

    // x_expand spacer: laptop-style layout when a battery is present, pushing
    // the action buttons to the right edge.
    GtkWidget *spacer = gtk_label_new ("");
    gtk_widget_set_hexpand (spacer, TRUE);
    gtk_box_append (GTK_BOX (row), spacer);

    GtkWidget *btn;
    btn = make_icon_button ("screenshooter-symbolic");
    g_signal_connect (btn, "clicked", G_CALLBACK (on_screenshot_clicked), NULL);
    gtk_box_append (GTK_BOX (row), btn);

    // One-click "Build & Restart" dev button shown ONLY on timestamp builds
    // (YYYYMMDD-HHMMSS); formal tagged releases never display this button.
    if (winome::is_timestamp_build_version (WINOME_VERSION)) {
      persist_dev_repo_root_if_found ();
      btn = make_icon_button ("view-refresh-symbolic");
      const std::string tip =
          winome::is_zh ()
              ? (std::string ("一键构建新版并重启（开发版 ") + WINOME_VERSION +
                 "）")
              : (std::string ("Build & Restart (Dev ") + WINOME_VERSION + ")");
      gtk_widget_set_tooltip_text (btn, tip.c_str ());
      g_signal_connect (btn, "clicked",
                        G_CALLBACK (on_dev_rebuild_restart_clicked), NULL);
      gtk_box_append (GTK_BOX (row), btn);
    }

    // Use bundled GNOME cog-wheel-symbolic for the top-row Settings button (#45).
    const char *settings_icon = "preferences-system-symbolic";
    if (GdkDisplay *disp = gdk_display_get_default ()) {
      GtkIconTheme *theme = gtk_icon_theme_get_for_display (disp);
      if (theme != nullptr &&
          gtk_icon_theme_has_icon (theme, "cog-wheel-symbolic")) {
        settings_icon = "cog-wheel-symbolic";
      }
    }
    btn = make_icon_button (settings_icon);
    g_signal_connect (btn, "clicked", G_CALLBACK (on_settings_clicked), NULL);
    {
      GtkGesture *rclick = gtk_gesture_click_new ();
      gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (rclick),
                                     GDK_BUTTON_SECONDARY);
      g_signal_connect (rclick, "pressed",
                        G_CALLBACK (on_settings_gear_right_click), row);
      gtk_widget_add_controller (btn, GTK_EVENT_CONTROLLER (rclick));

      GtkGesture *lpress = gtk_gesture_long_press_new ();
      gtk_gesture_single_set_touch_only (GTK_GESTURE_SINGLE (lpress), FALSE);
      g_signal_connect (lpress, "pressed",
                        G_CALLBACK (on_settings_gear_long_press), row);
      gtk_widget_add_controller (btn, GTK_EVENT_CONTROLLER (lpress));
    }
    gtk_box_append (GTK_BOX (row), btn);

    btn = make_icon_button ("system-lock-screen-symbolic");
    g_signal_connect (btn, "clicked", G_CALLBACK (on_lock_clicked), NULL);
    gtk_box_append (GTK_BOX (row), btn);

    btn = make_icon_button ("system-shutdown-symbolic");
    g_signal_connect (btn, "clicked", G_CALLBACK (on_power_item_clicked), row);
    gtk_box_append (GTK_BOX (row), btn);

    winome_quick_settings_grid_attach (grid, row, 2);
  }

  // --- Declarative Plugin Slot: quick_settings.header ---
  GtkWidget *qs_slot_header = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_visible (qs_slot_header, FALSE);
  winome_quick_settings_grid_attach (grid, qs_slot_header, 2);
  g_object_set_data (G_OBJECT (root), "qs-slot-header", qs_slot_header);

  // --- Row 1: volume slider, full width (with output device menu arrow) ---
  {
    GtkWidget *volume_menu_btn = NULL;
    GtkWidget *row = make_quick_slider ("audio-volume-high-symbolic",
                                        &volume_slider, &volume_icon,
                                        &volume_button, &volume_menu_btn);
    g_signal_connect (volume_button, "clicked",
                      G_CALLBACK (on_volume_mute_clicked), root);
    if (volume_menu_btn != NULL) {
      g_signal_connect (volume_menu_btn, "clicked",
                        G_CALLBACK (on_volume_output_menu_clicked), row);
    }
    winome_quick_settings_grid_attach (grid, row, 2);
  }

  // --- Row 2: brightness slider, full width ---
  {
    GtkWidget *brightness_button = NULL;
    GtkWidget *row = make_quick_slider ("display-brightness-symbolic",
                                        &brightness_slider, NULL,
                                        &brightness_button);
    if (brightness_button != NULL)
      gtk_widget_set_can_target (brightness_button, FALSE);
    brightness_row = row;
    gtk_widget_set_visible (brightness_row, FALSE);
    winome_quick_settings_grid_attach (grid, row, 2);
  }

  // --- Declarative Plugin Slot: quick_settings.sliders ---
  GtkWidget *qs_slot_sliders = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_visible (qs_slot_sliders, FALSE);
  winome_quick_settings_grid_attach (grid, qs_slot_sliders, 2);
  g_object_set_data (G_OBJECT (root), "qs-slot-sliders", qs_slot_sliders);

  // --- Row 3+: toggles grid (2 columns) ---
  {
    // The subtitle mirrors the active plan; fall back to Balanced when the
    // scheme cannot be read (no PowrProf / only OEM plans).
    WinomePowerMode detected = winome_power_get_active ();
    WinomePowerMode active_power =
        (detected == WINOME_POWER_MODE_COUNT) ? WINOME_POWER_BALANCED
                                              : detected;

    // Order follows panel.js:381-405. The full-width rows (system item,
    // volume, brightness) come first, then the half-width toggles in the
    // sequence GNOME registers them. The order is what produces the panel's
    // visual grouping — network and bluetooth lead the toggles, the theme
    // pair sits together, and the keyboard-brightness / rfkill pair lands last
    // because upstream registers those after night light and DND.
    char ssid[97] = "";
    bool have_name = winome::get_network_name (ssid, sizeof (ssid));
    wlan = make_quick_menu_toggle ("network-wireless-symbolic",
                                   tr ("Wi-Fi", "无线网络"),
                                   have_name ? ssid : tr ("Not Connected", "未连接"),
                                   build_wifi_menu, root);
    g_signal_connect (quick_menu_toggle_button (wlan), "toggled",
                      G_CALLBACK (on_wlan_toggled), root);
    winome_quick_settings_grid_attach (grid, wlan, 1);

    bluetooth = make_quick_menu_toggle ("bluetooth-active-symbolic",
                                        tr ("Bluetooth", "蓝牙"),
                                        tr ("Off", "已关闭"),
                                        build_bluetooth_menu, root);
    g_signal_connect (quick_menu_toggle_button (bluetooth), "toggled",
                      G_CALLBACK (on_bluetooth_toggled), root);
    winome_quick_settings_grid_attach (grid, bluetooth, 1);

    powermode = make_quick_menu_toggle (winome_power_mode_icon (active_power),
                                        tr ("Power Mode", "电源模式"),
                                        winome_power_mode_label (active_power),
                                        build_power_mode_menu, root);
    g_signal_connect (quick_menu_toggle_button (powermode), "toggled",
                      G_CALLBACK (on_power_mode_toggled), root);
    winome_quick_settings_grid_attach (grid, powermode, 1);

    nightlight = make_quick_toggle ("night-light-symbolic",
                                    tr ("Night Light", "夜间模式"),
                                    NULL, NULL, NULL);
    g_signal_connect (nightlight, "toggled",
                      G_CALLBACK (on_night_light_toggled), NULL);
    winome_quick_settings_grid_attach (grid, nightlight, 1);

    bool apps_dark = false, sys_dark = false;
    winome::get_theme_modes (&apps_dark, &sys_dark);
    darkmode = make_quick_menu_toggle ("dark-mode-symbolic",
                                       tr ("Dark Style", "深色主题"),
                                       dark_mode_subtitle (apps_dark, sys_dark),
                                       build_dark_mode_menu, root);
    gtk_toggle_button_set_active (
        GTK_TOGGLE_BUTTON (quick_menu_toggle_button (darkmode)),
        (apps_dark && sys_dark) ? TRUE : FALSE);
    g_signal_connect (quick_menu_toggle_button (darkmode), "toggled",
                      G_CALLBACK (on_dark_mode_toggled), root);
    winome_quick_settings_grid_attach (grid, darkmode, 1);

    dnd = make_quick_toggle ("notifications-disabled-symbolic",
                             tr ("Do Not Disturb", "勿扰模式"),
                             NULL, NULL, NULL);
    g_signal_connect (dnd, "toggled",
                      G_CALLBACK (on_dnd_toggled), NULL);
    winome_quick_settings_grid_attach (grid, dnd, 1);

    const auto &qs_cfg = winome::get_config ();
    const std::string &cur_ws_mode = qs_cfg.multi_monitor_workspace_mode;
    wsmode = make_quick_menu_toggle (
        ws_mode_icon (cur_ws_mode),
        tr ("Workspaces", "副屏工作区"),
        ws_mode_pill_subtitle (qs_cfg.multi_monitor_overview_linked,
                               cur_ws_mode),
        build_ws_mode_menu, root);
    gtk_toggle_button_set_active (
        GTK_TOGGLE_BUTTON (quick_menu_toggle_button (wsmode)),
        qs_cfg.multi_monitor_overview_linked ? TRUE : FALSE);
    g_signal_connect (quick_menu_toggle_button (wsmode), "toggled",
                      G_CALLBACK (on_ws_mode_toggled), root);
    gtk_widget_set_visible (
        wsmode, winome::ws::should_show_quick_settings_ws_mode_toggle (
                    winome::enumerate_monitors ().size ())
                    ? TRUE
                    : FALSE);
    winome_quick_settings_grid_attach (grid, wsmode, 1);

    // keyboard_brightness and rfkill are the last two upstream registers.
    keyboard = make_quick_menu_toggle ("input-keyboard-symbolic",
                                       tr ("Keyboard", "键盘"),
                                       NULL,
                                       NULL, NULL);
    gtk_widget_set_visible (keyboard,
                            winome::has_keyboard_backlight () ? TRUE : FALSE);
    winome_quick_settings_grid_attach (grid, keyboard, 1);

    airplane = make_quick_toggle ("airplane-mode-symbolic",
                                  tr ("Airplane Mode", "飞行模式"),
                                  NULL, NULL, NULL);
    g_signal_connect (airplane, "toggled",
                      G_CALLBACK (on_airplane_toggled), root);
    winome_quick_settings_grid_attach (grid, airplane, 1);

    GtkWidget *cast_btn = make_quick_toggle ("video-display-symbolic",
                                             tr ("Cast", "无线显示器"),
                                             NULL, NULL, NULL);
    g_signal_connect (cast_btn, "toggled",
                      G_CALLBACK (on_cast_toggled), root);
    winome_quick_settings_grid_attach (grid, cast_btn, 1);

    const winome::DisplayRotation init_rot =
        winome::monitor_manager_get_display_rotation (
            winome::monitor_manager_active_monitor ());
    GtkWidget *rotation = make_quick_menu_toggle (
        display_rotation_icon (init_rot),
        tr ("Screen Rotation", "屏幕旋转"),
        winome::display_rotation_label (init_rot, winome::is_zh ()),
        build_rotation_menu, root);
    g_object_set_data (G_OBJECT (rotation), "rotation-toggle-cb",
                       reinterpret_cast<gpointer> (on_rotation_toggled));
    gtk_toggle_button_set_active (
        GTK_TOGGLE_BUTTON (quick_menu_toggle_button (rotation)),
        init_rot != winome::DisplayRotation::Deg0 ? TRUE : FALSE);
    g_signal_connect (quick_menu_toggle_button (rotation), "toggled",
                      G_CALLBACK (on_rotation_toggled), root);
    winome_quick_settings_grid_attach (grid, rotation, 1);
    g_object_set_data (G_OBJECT (root), "rotation-toggle", rotation);
  }

  // Volume and brightness sliders write to the system.
  quick_slider_connect_value_changed (volume_slider,
                                      G_CALLBACK (on_volume_changed), NULL);
  quick_slider_connect_value_changed (brightness_slider,
                                      G_CALLBACK (on_brightness_changed), NULL);

  g_object_set_data (G_OBJECT (root), "power-toggle", power_toggle);
  g_object_set_data (G_OBJECT (root), "power-icon", power_icon);
  g_object_set_data (G_OBJECT (root), "power-title", power_title);
  g_object_set_data (G_OBJECT (root), "volume-slider", volume_slider);
  g_object_set_data (G_OBJECT (root), "volume-icon", volume_icon);
  g_object_set_data (G_OBJECT (root), "brightness-slider", brightness_slider);
  g_object_set_data (G_OBJECT (root), "brightness-row", brightness_row);
  g_object_set_data (G_OBJECT (root), "wlan-toggle", wlan);
  g_object_set_data (G_OBJECT (root), "bluetooth-toggle", bluetooth);
  g_object_set_data (G_OBJECT (root), "powermode-toggle", powermode);
  g_object_set_data (G_OBJECT (root), "nightlight-toggle", nightlight);
  g_object_set_data (G_OBJECT (root), "darkmode-toggle", darkmode);
  g_object_set_data (G_OBJECT (root), "dnd-toggle", dnd);
  GtkWidget *bg_apps = make_background_apps_toggle (root);
  winome_quick_settings_grid_attach (grid, bg_apps, 2);

  // --- Declarative Plugin Slots: quick_settings.toggles & footer ---
  GtkWidget *qs_slot_toggles = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_visible (qs_slot_toggles, FALSE);
  winome_quick_settings_grid_attach (grid, qs_slot_toggles, 2);
  g_object_set_data (G_OBJECT (root), "qs-slot-toggles", qs_slot_toggles);

  GtkWidget *qs_slot_footer = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_set_visible (qs_slot_footer, FALSE);
  gtk_box_append (GTK_BOX (root), qs_slot_footer);
  g_object_set_data (G_OBJECT (root), "qs-slot-footer", qs_slot_footer);

  g_object_set_data (G_OBJECT (root), "wsmode-toggle", wsmode);
  g_object_set_data (G_OBJECT (root), "airplane-toggle", airplane);
  g_object_set_data (G_OBJECT (root), "bg-apps-toggle", bg_apps);

  qs_register_and_sync_plugins (root);
  guint *init_refresh_id = new guint (0);
  g_object_set_data_full (
      G_OBJECT (root), "qs-init-refresh-id", init_refresh_id,
      +[](gpointer p) {
        auto *id_ptr = static_cast<guint *> (p);
        if (*id_ptr != 0 &&
            g_main_context_find_source_by_id (nullptr, *id_ptr) != nullptr) {
          g_source_remove (*id_ptr);
        }
        delete id_ptr;
      });
  *init_refresh_id = g_idle_add_full (
      G_PRIORITY_DEFAULT_IDLE,
      +[](gpointer user_data) -> gboolean {
        GtkWidget *w = GTK_WIDGET (user_data);
        if (GTK_IS_WIDGET (w)) {
          if (auto *id_ptr = static_cast<guint *> (
                  g_object_get_data (G_OBJECT (w), "qs-init-refresh-id"))) {
            *id_ptr = 0;
          }
          winome_quick_settings_refresh (w);
        }
        return G_SOURCE_REMOVE;
      },
      root, nullptr);

  g_signal_connect (
      root, "map",
      G_CALLBACK (+[](GtkWidget *, gpointer) {
        winome::background_apps_refresh_async (false);
      }),
      nullptr);

  return root;
}

struct QuickPluginEntry {
  std::string key;
  std::string plugin_id;
  std::string slot;
  std::string icon;
  std::string title;
  std::string subtitle;
  bool active = false;
};

struct QuickPluginWidgetRow {
  std::string key;
  std::string icon_name;
  bool has_menu = false;
  GtkWidget *container = nullptr;  // widget attached to grid (toggle or menu-toggle box)
  GtkWidget *button = nullptr;     // GtkToggleButton
  GtkWidget *icon = nullptr;
  GtkWidget *title = nullptr;
  GtkWidget *subtitle = nullptr;
};

struct QuickPluginTogglePayload {
  std::string plugin_id;
  std::string slot;
  std::string title;
  std::string icon;
};

static std::vector<QuickPluginEntry> g_qs_plugin_entries;
static std::vector<GtkWidget *> g_qs_root_instances;
static WinomePluginQuickToggleCb g_qs_plugin_toggle_cb = nullptr;

static bool
plugin_toggle_has_menu_slot (const std::string &plugin_id,
                             const std::string &slot,
                             const std::vector<winome::PluginUiSlotSpec> &slots)
{
  const std::string want_slot =
      "quick_settings.menu:" + (slot.empty () ? std::string ("default") : slot);
  for (const auto &s : slots) {
    if (s.plugin_id == plugin_id && s.slot == want_slot && !s.widgets.empty ())
      return true;
  }
  return false;
}

static GtkWidget *
build_plugin_toggle_inline_menu (gpointer user_data)
{
  auto *payload = static_cast<QuickPluginTogglePayload *> (user_data);
  if (payload == nullptr)
    return nullptr;
  const std::string slot_name =
      "quick_settings.menu:" +
      (payload->slot.empty () ? std::string ("default") : payload->slot);
  winome::plugin_host_emit_quicktoggle_action (payload->plugin_id,
                                               payload->slot, "menu_open");

  GtkWidget *menu = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
  gtk_widget_add_css_class (menu, "quick-toggle-menu");
  gtk_widget_set_hexpand (menu, TRUE);

  GtkWidget *header = build_quick_menu_header (
      payload->icon.empty () ? "application-x-addon-symbolic"
                             : payload->icon.c_str (),
      payload->title.empty () ? payload->plugin_id.c_str ()
                              : payload->title.c_str (),
      nullptr, FALSE);
  if (header != nullptr)
    gtk_box_append (GTK_BOX (menu), header);

  GtkWidget *items_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
  const auto all_slots = winome::plugin_host_snapshot_ui_slots (slot_name);
  std::vector<winome::PluginUiSlotSpec> mine;
  for (const auto &s : all_slots) {
    if (s.plugin_id == payload->plugin_id && s.slot == slot_name)
      mine.push_back (s);
  }
  auto emit_cb = [] (const std::string &pid, const std::string &slot,
                     const std::string &wid, const std::string &ev,
                     const std::string &val_json) {
    winome::plugin_host_emit_ui_event (pid, slot, wid, ev, val_json);
  };
  winome::rebuild_plugin_slot_box_gtk (
      items_box, slot_name, mine, winome::PluginUiSurface::PopoverCard, emit_cb);
  GtkWidget *scroll = make_quick_menu_scrolled_window (items_box);
  gtk_box_append (GTK_BOX (menu), scroll);
  return menu;
}

static void
on_qs_plugin_secondary_click (GtkGestureClick *gesture,
                              int /*n_press*/,
                              double /*x*/,
                              double /*y*/,
                              gpointer user_data)
{
  auto *payload = static_cast<QuickPluginTogglePayload *> (user_data);
  if (payload == nullptr)
    return;
  const guint button =
      gtk_gesture_single_get_current_button (GTK_GESTURE_SINGLE (gesture));
  if (button == GDK_BUTTON_MIDDLE) {
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    winome::plugin_host_emit_quicktoggle_action (payload->plugin_id,
                                                 payload->slot, "middle_click");
  } else if (button == GDK_BUTTON_SECONDARY) {
    gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    winome::plugin_host_emit_quicktoggle_action (payload->plugin_id,
                                                 payload->slot, "right_click");
  }
}

static void
on_qs_plugin_toggled (GtkToggleButton *button, gpointer G_GNUC_UNUSED data)
{
  auto *payload = static_cast<QuickPluginTogglePayload *> (
      g_object_get_data (G_OBJECT (button), "qs-plugin-payload"));
  if (payload != nullptr && g_qs_plugin_toggle_cb != nullptr) {
    g_qs_plugin_toggle_cb (payload->plugin_id.c_str (),
                           payload->slot.c_str (),
                           gtk_toggle_button_get_active (button));
  }
}

static void
sync_quick_settings_plugins (GtkWidget *quick_settings)
{
  if (quick_settings == NULL)
    return;
  GtkWidget *grid = GTK_WIDGET (
      g_object_get_data (G_OBJECT (quick_settings), "qs-grid"));
  if (grid == NULL)
    return;

  auto *rows = static_cast<std::vector<QuickPluginWidgetRow> *> (
      g_object_get_data (G_OBJECT (quick_settings), "qs-plugin-rows"));
  if (rows == nullptr) {
    rows = new std::vector<QuickPluginWidgetRow> ();
    g_object_set_data_full (
        G_OBJECT (quick_settings), "qs-plugin-rows", rows,
        +[](gpointer p) {
          delete static_cast<std::vector<QuickPluginWidgetRow> *> (p);
        });
  }

  const auto all_slots = winome::plugin_host_snapshot_ui_slots ();

  for (size_t i = rows->size (); i > 0; --i) {
    auto &r = (*rows)[i - 1];
    const QuickPluginEntry *match = nullptr;
    for (const auto &e : g_qs_plugin_entries) {
      if (e.key == r.key) {
        match = &e;
        break;
      }
    }
    const bool want_menu =
        match != nullptr &&
        plugin_toggle_has_menu_slot (match->plugin_id, match->slot, all_slots);
    const bool sub_shape_mismatch =
        match != nullptr &&
        (((r.subtitle != nullptr) != !match->subtitle.empty ()) ||
         (r.has_menu != want_menu));
    if (match == nullptr || sub_shape_mismatch) {
      winome_quick_settings_grid_detach (grid, r.container != nullptr ? r.container : r.button);
      rows->erase (rows->begin () + static_cast<ptrdiff_t> (i - 1));
    }
  }

  for (const auto &e : g_qs_plugin_entries) {
    QuickPluginWidgetRow *found = nullptr;
    for (auto &r : *rows) {
      if (r.key == e.key) {
        found = &r;
        break;
      }
    }

    if (found != nullptr) {
      if (found->icon != nullptr && found->icon_name != e.icon) {
        gtk_image_set_from_icon_name (GTK_IMAGE (found->icon), e.icon.c_str ());
        found->icon_name = e.icon;
      }
      if (found->title != nullptr)
        gtk_label_set_text (GTK_LABEL (found->title), e.title.c_str ());
      if (found->subtitle != nullptr && !e.subtitle.empty ())
        gtk_label_set_text (GTK_LABEL (found->subtitle), e.subtitle.c_str ());

      g_signal_handlers_block_by_func (found->button,
          (gpointer) on_qs_plugin_toggled, NULL);
      gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (found->button),
                                    e.active ? TRUE : FALSE);
      g_signal_handlers_unblock_by_func (found->button,
          (gpointer) on_qs_plugin_toggled, NULL);
      continue;
    }

    const bool has_menu =
        plugin_toggle_has_menu_slot (e.plugin_id, e.slot, all_slots);
    QuickPluginWidgetRow row;
    row.key = e.key;
    row.icon_name = e.icon;
    row.has_menu = has_menu;
    auto *payload =
        new QuickPluginTogglePayload{e.plugin_id, e.slot, e.title, e.icon};
    if (has_menu) {
      row.container = make_quick_menu_toggle (
          e.icon.c_str (), e.title.c_str (),
          e.subtitle.empty () ? NULL : e.subtitle.c_str (),
          build_plugin_toggle_inline_menu, payload);
      row.button = quick_menu_toggle_button (row.container);
      row.icon = GTK_WIDGET (
          g_object_get_data (G_OBJECT (row.container), "quick-toggle-icon"));
      row.title = GTK_WIDGET (
          g_object_get_data (G_OBJECT (row.container), "quick-toggle-title"));
      row.subtitle = GTK_WIDGET (
          g_object_get_data (G_OBJECT (row.container), "quick-toggle-subtitle"));
    } else {
      row.button = create_toggle_capsule (
          true,
          e.icon.c_str (),
          e.title.c_str (),
          e.subtitle.empty () ? NULL : e.subtitle.c_str (),
          &row.icon,
          &row.title,
          &row.subtitle);
      row.container = row.button;
    }
    gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (row.button),
                                  e.active ? TRUE : FALSE);
    g_object_set_data_full (
        G_OBJECT (row.button), "qs-plugin-payload", payload,
        +[](gpointer p) { delete static_cast<QuickPluginTogglePayload *> (p); });
    g_signal_connect (row.button, "toggled",
                      G_CALLBACK (on_qs_plugin_toggled), NULL);

    // Support middle-click and right-click forwarding on all plugin Quick
    // Settings toggles (#17).
    GtkGesture *sec_click = gtk_gesture_click_new ();
    gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (sec_click), 0);
    g_signal_connect (sec_click, "released",
                      G_CALLBACK (on_qs_plugin_secondary_click), payload);
    gtk_widget_add_controller (row.container, GTK_EVENT_CONTROLLER (sec_click));

    winome_quick_settings_grid_attach (grid, row.container, 1);
    rows->push_back (std::move (row));
  }
  if (GtkWidget *bg_apps = GTK_WIDGET (
          g_object_get_data (G_OBJECT (quick_settings), "bg-apps-toggle"))) {
    winome_quick_settings_grid_move_to_end (grid, bg_apps);
  }
  gtk_widget_queue_resize (grid);
}

static void
on_qs_root_destroy (GtkWidget *widget, gpointer G_GNUC_UNUSED data)
{
  winome::background_apps_remove_listener (on_qs_background_apps_changed,
                                          widget);
  g_qs_root_instances.erase (
      std::remove (g_qs_root_instances.begin (), g_qs_root_instances.end (),
                   widget),
      g_qs_root_instances.end ());
}

static void
refresh_all_quick_settings_instances (GtkWidget *preferred_panel)
{
  bool refreshed_preferred = false;
  std::vector<GtkWidget *> snapshot = g_qs_root_instances;
  for (GtkWidget *inst : snapshot) {
    if (inst != nullptr &&
        std::find (g_qs_root_instances.begin (), g_qs_root_instances.end (),
                   inst) != g_qs_root_instances.end ()) {
      if (inst == preferred_panel)
        refreshed_preferred = true;
      winome_quick_settings_refresh (inst);
    }
  }
  if (preferred_panel != nullptr && !refreshed_preferred)
    winome_quick_settings_refresh (preferred_panel);
}

static void
qs_on_brightness_probe_updated (void)
{
  refresh_all_quick_settings_instances (NULL);
}

void
winome_quick_settings_refresh_all (void)
{
  // Only poll/refresh mapped (visible) Quick Settings panels on external theme
  // changes; hidden panels already had their SliderTheme invalidated and will
  // refresh synchronously when opened, avoiding 100-400ms main-thread device
  // polls on every Windows AutoColorization wallpaper switch.
  std::vector<GtkWidget *> snapshot = g_qs_root_instances;
  for (GtkWidget *inst : snapshot) {
    if (inst != nullptr &&
        std::find (g_qs_root_instances.begin (), g_qs_root_instances.end (),
                   inst) != g_qs_root_instances.end () &&
        gtk_widget_get_mapped (inst)) {
      winome_quick_settings_refresh (inst);
    }
  }
}

static void
sync_quick_settings_declarative_slots (
    GtkWidget *root,
    const std::vector<winome::PluginUiSlotSpec> &all_slots)
{
  if (root == nullptr)
    return;
  auto emit_cb = [] (const std::string &pid, const std::string &slot,
                     const std::string &wid, const std::string &ev,
                     const std::string &val_json) {
    winome::plugin_host_emit_ui_event (pid, slot, wid, ev, val_json);
  };
  winome::rebuild_plugin_slot_box_gtk (
      GTK_WIDGET (g_object_get_data (G_OBJECT (root), "qs-slot-header")),
      "quick_settings.header", all_slots, winome::PluginUiSurface::PopoverCard,
      emit_cb);
  winome::rebuild_plugin_slot_box_gtk (
      GTK_WIDGET (g_object_get_data (G_OBJECT (root), "qs-slot-sliders")),
      "quick_settings.sliders", all_slots, winome::PluginUiSurface::PopoverCard,
      emit_cb);
  winome::rebuild_plugin_slot_box_gtk (
      GTK_WIDGET (g_object_get_data (G_OBJECT (root), "qs-slot-toggles")),
      "quick_settings.toggles", all_slots, winome::PluginUiSurface::PopoverCard,
      emit_cb);
  winome::rebuild_plugin_slot_box_gtk (
      GTK_WIDGET (g_object_get_data (G_OBJECT (root), "qs-slot-footer")),
      "quick_settings.footer", all_slots, winome::PluginUiSurface::PopoverCard,
      emit_cb);
}

static void
qs_register_and_sync_plugins (GtkWidget *root)
{
  static bool s_brightness_cb_registered = false;
  if (!s_brightness_cb_registered) {
    s_brightness_cb_registered = true;
    winome::set_brightness_probe_updated_cb (qs_on_brightness_probe_updated);
  }
  g_qs_root_instances.push_back (root);
  winome::background_apps_add_listener (on_qs_background_apps_changed, root);
  g_signal_connect (root, "destroy", G_CALLBACK (on_qs_root_destroy), NULL);
  sync_quick_settings_plugins (root);
  sync_quick_settings_declarative_slots (
      root, winome::plugin_host_snapshot_ui_slots ());
}

void
winome_quick_settings_refresh_ui_slots (void)
{
  const auto all_slots = winome::plugin_host_snapshot_ui_slots ();
  for (GtkWidget *qs : g_qs_root_instances) {
    sync_quick_settings_plugins (qs);
    sync_quick_settings_declarative_slots (qs, all_slots);
  }
}

void
winome_quick_settings_set_plugin_toggle_cb (WinomePluginQuickToggleCb cb)
{
  g_qs_plugin_toggle_cb = cb;
}

void
winome_quick_settings_plugin_upsert (const char *key,
                                     const char *plugin_id,
                                     const char *slot,
                                     const char *icon_name,
                                     const char *title,
                                     const char *subtitle,
                                     gboolean active)
{
  if (key == nullptr || plugin_id == nullptr)
    return;
  QuickPluginEntry entry;
  entry.key = key;
  entry.plugin_id = plugin_id;
  entry.slot = slot ? slot : "";
  entry.icon = (icon_name != nullptr && *icon_name != '\0')
                   ? icon_name
                   : "application-x-addon-symbolic";
  entry.title = title ? title : plugin_id;
  entry.subtitle = subtitle ? subtitle : "";
  entry.active = active != FALSE;

  bool updated = false;
  for (auto &existing : g_qs_plugin_entries) {
    if (existing.key == entry.key) {
      existing = entry;
      updated = true;
      break;
    }
  }
  if (!updated)
    g_qs_plugin_entries.push_back (std::move (entry));

  for (GtkWidget *qs : g_qs_root_instances)
    sync_quick_settings_plugins (qs);
}

void
winome_quick_settings_plugin_remove (const char *key)
{
  if (key == nullptr)
    return;
  const size_t before = g_qs_plugin_entries.size ();
  g_qs_plugin_entries.erase (
      std::remove_if (g_qs_plugin_entries.begin (), g_qs_plugin_entries.end (),
                      [key](const QuickPluginEntry &e) { return e.key == key; }),
      g_qs_plugin_entries.end ());
  if (g_qs_plugin_entries.size () != before) {
    for (GtkWidget *qs : g_qs_root_instances)
      sync_quick_settings_plugins (qs);
  }
}

static void
set_qs_label_if_changed (GtkWidget *label, const char *text)
{
  if (label == nullptr || text == nullptr)
    return;
  if (g_strcmp0 (gtk_label_get_text (GTK_LABEL (label)), text) != 0)
    gtk_label_set_text (GTK_LABEL (label), text);
}

static void
set_qs_icon_if_changed (GtkWidget *image, const char *name)
{
  if (image == nullptr || name == nullptr)
    return;
  if (g_strcmp0 (gtk_image_get_icon_name (GTK_IMAGE (image)), name) != 0)
    gtk_image_set_from_icon_name (GTK_IMAGE (image), name);
}

void
winome_quick_settings_refresh (GtkWidget *quick_settings)
{
  GtkWidget *power_icon =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "power-icon"));
  GtkWidget *power_title =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "power-title"));
  GtkWidget *power_toggle =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "power-toggle"));
  GtkWidget *volume_slider =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "volume-slider"));
  GtkWidget *volume_icon =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "volume-icon"));
  GtkWidget *brightness_slider =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "brightness-slider"));
  GtkWidget *brightness_row =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "brightness-row"));
  GtkWidget *wlan_toggle =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "wlan-toggle"));
  GtkWidget *bluetooth_toggle =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "bluetooth-toggle"));
  GtkWidget *powermode_toggle =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "powermode-toggle"));
  GtkWidget *nightlight_toggle =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "nightlight-toggle"));
  GtkWidget *darkmode_toggle =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "darkmode-toggle"));
  GtkWidget *dnd_toggle =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "dnd-toggle"));
  GtkWidget *wsmode_toggle =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "wsmode-toggle"));
  GtkWidget *airplane_toggle =
      GTK_WIDGET (g_object_get_data (G_OBJECT (quick_settings), "airplane-toggle"));

  winome::BatteryStatus battery;
  bool layout_changed = false;
  if (power_toggle && power_icon && power_title
      && winome::get_battery_status (&battery)) {
    gchar text[16];
    snprintf (text, sizeof (text), "%d%%", battery.percentage);
    set_qs_label_if_changed (power_title, text);
    set_qs_icon_if_changed (power_icon, battery_icon_name (battery));

    // Native keeps the PowerToggle hidden when there is no battery/UPS and
    // shows the action buttons pushed to the right edge instead.
    if (!gtk_widget_get_visible (power_toggle)) {
      gtk_widget_set_visible (power_toggle, TRUE);
      layout_changed = true;
    }
  } else if (power_toggle && gtk_widget_get_visible (power_toggle)) {
    gtk_widget_set_visible (power_toggle, FALSE);
    layout_changed = true;
  }

  double volume = 0.0;
  bool muted = false;
  if (volume_slider && winome::get_volume (&volume)) {
    if (!quick_slider_is_dragging (volume_slider)) {
      g_signal_handlers_block_by_func (volume_slider,
          (gpointer) on_volume_changed, NULL);
      quick_slider_set_value (volume_slider, volume);
      g_signal_handlers_unblock_by_func (volume_slider,
          (gpointer) on_volume_changed, NULL);
    }

    if (volume_icon) {
      winome::get_mute (&muted);
      set_qs_icon_if_changed (volume_icon, volume_icon_name (volume, muted));
    }
  }

  double brightness = 0.5;
  const bool has_brightness = winome::get_brightness_nonblocking (&brightness);
  if (brightness_row &&
      gtk_widget_get_visible (brightness_row) != (has_brightness ? TRUE : FALSE)) {
    gtk_widget_set_visible (brightness_row, has_brightness ? TRUE : FALSE);
    layout_changed = true;
  }
  if (brightness_slider && has_brightness &&
      !quick_slider_is_dragging (brightness_slider)) {
    g_signal_handlers_block_by_func (brightness_slider,
        (gpointer) on_brightness_changed, NULL);
    quick_slider_set_value (brightness_slider, brightness);
    g_signal_handlers_unblock_by_func (brightness_slider,
        (gpointer) on_brightness_changed, NULL);
  }

  if (wlan_toggle) {
    WinomeWifiStatus wifi_st = {};
    gboolean have_wifi = winome_wifi_get_status (&wifi_st);
    set_toggle_active_blocked (wlan_toggle,
                               have_wifi && wifi_st.enabled,
                               G_CALLBACK (on_wlan_toggled), quick_settings);
    if (have_wifi && wifi_st.enabled)
      winome_wifi_warm_cache_async ();

    MenuToggleParts *parts = static_cast<MenuToggleParts *> (
        g_object_get_data (G_OBJECT (wlan_toggle), "menu-toggle-parts"));
    if (parts && parts->subtitle_label) {
      const char *sub = (!have_wifi || !wifi_st.enabled)
                            ? tr ("Off", "已关闭")
                            : ((wifi_st.connected && wifi_st.ssid[0] != '\0')
                                   ? wifi_st.ssid
                                   : tr ("Not Connected", "未连接"));
      set_qs_label_if_changed (parts->subtitle_label, sub);
    }
  }

  if (bluetooth_toggle) {
    bool bt_present = false, bt_enabled = false;
    char bt_name[249] = "";
    winome::get_bluetooth_status (&bt_present, &bt_enabled, bt_name,
                                  sizeof (bt_name));
    if (gtk_widget_get_visible (bluetooth_toggle) != (bt_present ? TRUE : FALSE)) {
      gtk_widget_set_visible (bluetooth_toggle, bt_present ? TRUE : FALSE);
      layout_changed = true;
    }
    set_toggle_active_blocked (bluetooth_toggle,
                               bt_enabled ? TRUE : FALSE,
                               G_CALLBACK (on_bluetooth_toggled), quick_settings);

    MenuToggleParts *parts = static_cast<MenuToggleParts *> (
        g_object_get_data (G_OBJECT (bluetooth_toggle), "menu-toggle-parts"));
    if (parts && parts->subtitle_label) {
      const char *sub = bt_name[0] != '\0'
                            ? bt_name
                            : (bt_enabled ? tr ("On", "已开启")
                                          : tr ("Off", "已关闭"));
      set_qs_label_if_changed (parts->subtitle_label, sub);
    }
  }

  if (powermode_toggle) {
    MenuToggleParts *parts = static_cast<MenuToggleParts *> (
        g_object_get_data (G_OBJECT (powermode_toggle), "menu-toggle-parts"));
    WinomePowerMode detected = winome_power_get_active ();
    WinomePowerMode active = (detected == WINOME_POWER_MODE_COUNT)
                                 ? WINOME_POWER_BALANCED
                                 : detected;
    if (active != WINOME_POWER_BALANCED) {
      g_object_set_data (G_OBJECT (quick_settings), "last-power-mode",
                         GINT_TO_POINTER ((int)active + 1));
    }
    set_toggle_active_blocked (powermode_toggle,
                               active != WINOME_POWER_BALANCED,
                               G_CALLBACK (on_power_mode_toggled), quick_settings);
    if (parts) {
      set_qs_label_if_changed (parts->subtitle_label,
                               winome_power_mode_label (active));
      set_qs_icon_if_changed (parts->icon, winome_power_mode_icon (active));
    }
  }

  if (nightlight_toggle) {
    bool night_on = false;
    if (winome::get_night_light (&night_on)) {
      g_signal_handlers_block_by_func (nightlight_toggle,
          (gpointer) on_night_light_toggled, NULL);
      gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (nightlight_toggle),
                                    night_on ? TRUE : FALSE);
      g_signal_handlers_unblock_by_func (nightlight_toggle,
          (gpointer) on_night_light_toggled, NULL);
    }
  }

  if (darkmode_toggle) {
    bool apps_dark = false;
    bool sys_dark = false;
    if (winome::get_theme_modes (&apps_dark, &sys_dark)) {
      set_toggle_active_blocked (darkmode_toggle,
                                 (apps_dark && sys_dark) ? TRUE : FALSE,
                                 G_CALLBACK (on_dark_mode_toggled), quick_settings);
      MenuToggleParts *parts = static_cast<MenuToggleParts *> (
          g_object_get_data (G_OBJECT (darkmode_toggle), "menu-toggle-parts"));
      if (parts && parts->subtitle_label) {
        set_qs_label_if_changed (parts->subtitle_label,
                                 dark_mode_subtitle (apps_dark, sys_dark));
      }
    }
  }

  if (dnd_toggle) {
    bool dnd_on = false;
    if (winome::get_do_not_disturb (&dnd_on)) {
      g_signal_handlers_block_by_func (dnd_toggle,
          (gpointer) on_dnd_toggled, NULL);
      gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (dnd_toggle),
                                    dnd_on ? TRUE : FALSE);
      g_signal_handlers_unblock_by_func (dnd_toggle,
          (gpointer) on_dnd_toggled, NULL);
    }
  }

  if (wsmode_toggle) {
    const bool show_ws_mode =
        winome::ws::should_show_quick_settings_ws_mode_toggle (
            winome::enumerate_monitors ().size ());
    if (!show_ws_mode) {
      WinomeQuickSettingsGrid *g = WINOME_QUICK_SETTINGS_GRID (
          g_object_get_data (G_OBJECT (quick_settings), "qs-grid"));
      if (g != nullptr && g->drawer_anchor == wsmode_toggle)
        winome_quick_settings_close_menu (quick_settings, FALSE);
    }
    if (gtk_widget_get_visible (wsmode_toggle) != (show_ws_mode ? TRUE : FALSE)) {
      gtk_widget_set_visible (wsmode_toggle, show_ws_mode ? TRUE : FALSE);
      layout_changed = true;
    }
    if (show_ws_mode) {
      const auto &cfg = winome::get_config ();
      const std::string &cur = cfg.multi_monitor_workspace_mode;
      set_toggle_active_blocked (
          wsmode_toggle,
          cfg.multi_monitor_overview_linked ? TRUE : FALSE,
          G_CALLBACK (on_ws_mode_toggled), quick_settings);
      MenuToggleParts *parts = static_cast<MenuToggleParts *> (
          g_object_get_data (G_OBJECT (wsmode_toggle), "menu-toggle-parts"));
      if (parts) {
        set_qs_label_if_changed (
            parts->subtitle_label,
            ws_mode_pill_subtitle (cfg.multi_monitor_overview_linked, cur));
        set_qs_icon_if_changed (parts->icon, ws_mode_icon (cur));
      }
    }
  }

  if (airplane_toggle) {
    bool air_on = false;
    if (winome::get_airplane_mode (&air_on)) {
      g_signal_handlers_block_by_func (airplane_toggle,
          (gpointer) on_airplane_toggled, quick_settings);
      gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (airplane_toggle),
                                    air_on ? TRUE : FALSE);
      g_signal_handlers_unblock_by_func (airplane_toggle,
          (gpointer) on_airplane_toggled, quick_settings);
    }
  }

  sync_rotation_toggle_ui (quick_settings);
  sync_background_apps_toggle (quick_settings);
  if (layout_changed)
    winome_shell_panel_sync_popover_size (quick_settings);
  if (gtk_widget_get_mapped (quick_settings))
    winome::background_apps_refresh_async (false);
}
