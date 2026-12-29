// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Reusable GNOME Quick Settings UI primitives (QuickToggle, QuickMenuToggle,
// QuickToggleMenu, WinomeQuickSlider, WinomeQuickSettingsGrid).

#include "quick-settings-primitives.h"
#include "easing.h"
#include "shell-panel.h"
#include "shell-theme.h"
#include "shell-touch-compat.h"
#include "st-engine.h"

#include <math.h>
#include <algorithm>
#include <string>
#include <vector>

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
GtkWidget *
winome_quick_toggle_capsule_new (bool toggle_mode,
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

GtkWidget *
winome_quick_toggle_new (const char *icon_name, const char *title,
                   const char *subtitle,
                   GtkWidget **icon_out, GtkWidget **title_out)
{
  return winome_quick_toggle_capsule_new (true, icon_name, title, subtitle,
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
  GtkWidget *qs = winome_quick_settings_find_root (item);

  // Invoke callback before closing so row metadata stays live during cb().
  if (cb != NULL)
    cb (ud);

  if (qs != NULL)
    winome_quick_settings_close_menu (qs, TRUE);
}

GtkWidget *
winome_quick_menu_item_new (const WinomeMenuEntry *entry)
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

GtkWidget *
winome_quick_menu_header_new (const char *icon_name, const char *title,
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

  header = winome_quick_menu_header_new (header_icon, header_title,
                                    header_subtitle, header_active);
  if (header != NULL)
    gtk_box_append (GTK_BOX (menu), header);

  if (n_entries > 0) {
    GtkWidget *items_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    for (i = 0; i < n_entries; i++) {
      GtkWidget *item = winome_quick_menu_item_new (&entries[i]);
      gtk_box_append (GTK_BOX (items_box), item);
    }
    GtkWidget *scroll = winome::make_touch_scrolled_window (items_box);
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

void
winome_quick_clear_transient_highlight (GtkWidget *w)
{
  if (w == nullptr || !GTK_IS_WIDGET (w))
    return;
  constexpr GtkStateFlags kTransient = static_cast<GtkStateFlags> (
      GTK_STATE_FLAG_PRELIGHT | GTK_STATE_FLAG_ACTIVE |
      GTK_STATE_FLAG_FOCUSED | GTK_STATE_FLAG_FOCUS_VISIBLE);
  gtk_widget_unset_state_flags (w, kTransient);
  for (GtkWidget *c = gtk_widget_get_first_child (w); c != nullptr;
       c = gtk_widget_get_next_sibling (c)) {
    winome_quick_clear_transient_highlight (c);
  }
}

void
winome_quick_schedule_post_action_unhover (GtkWidget *w, guint delay_ms)
{
  if (w == nullptr || !GTK_IS_WIDGET (w))
    return;
  winome_quick_clear_transient_highlight (w);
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
        winome_quick_clear_transient_highlight (c->widget);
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
  winome_quick_schedule_post_action_unhover (GTK_WIDGET (button), 0);
  MenuToggleParts *parts = static_cast<MenuToggleParts *> (user_data);
  if (parts == NULL || parts->menu_builder == NULL)
    return;

  GtkWidget *qs = winome_quick_settings_find_root (parts->container);
  if (qs == NULL)
    return;

  if (winome_quick_settings_is_menu_open_for (qs, parts->container)) {
    winome_quick_settings_close_menu (qs, TRUE);
    return;
  }

  GtkWidget *menu = parts->menu_builder (parts->menu_builder_data);
  if (menu != NULL)
    winome_quick_settings_toggle_inline_menu (qs, parts->container, menu);
}

GtkWidget *
winome_quick_menu_toggle_new (const char *icon_name, const char *title,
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

  toggle_part = winome_quick_toggle_capsule_new (true, icon_name, title, subtitle,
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

GtkWidget *
winome_quick_menu_toggle_get_button (GtkWidget *widget)
{
  MenuToggleParts *parts = static_cast<MenuToggleParts *> (
      g_object_get_data (G_OBJECT (widget), "menu-toggle-parts"));
  return parts != NULL ? parts->toggle_part : widget;
}

void
winome_quick_toggle_set_active_blocked (GtkWidget *widget, gboolean active,
                           GCallback blocked_cb, gpointer cb_data)
{
  GtkWidget *btn = winome_quick_menu_toggle_get_button (widget);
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
  GdkRGBA handle_border_color = {0.0f, 0.0f, 0.0f, 0.0f};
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

  if (winome_shell_is_light_theme ()) {
    theme.trough_color = {0.0f, 0.0f, 0.0f, 0.16f};
    theme.handle_color = {1.0f, 1.0f, 1.0f, 1.0f};
    theme.handle_border_color = {0.0f, 0.0f, 0.0f, 0.24f};
  }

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
  const double width =
      static_cast<double> (gtk_widget_get_width (GTK_WIDGET (self)));
  const double value =
      winome::compute_slider_fraction_from_x (x, width, st.handle_radius);

  if (value != self->value) {
    self->value = value;
    g_signal_emit (self, slider_signals[SLIDER_VALUE_CHANGED], 0);
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }
}

static gboolean
on_slider_scroll (GtkEventControllerScroll * /*ctrl*/,
                  double /*dx*/,
                  double dy,
                  gpointer user_data)
{
  WinomeQuickSlider *self = WINOME_QUICK_SLIDER (user_data);
  if (self == nullptr || std::fabs (dy) < 1e-6)
    return FALSE;
  const double next = CLAMP (self->value - dy * 0.05, 0.0, 1.0);
  if (next != self->value) {
    self->value = next;
    g_signal_emit (self, slider_signals[SLIDER_VALUE_CHANGED], 0);
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }
  return TRUE;
}

static void
attach_slider_touch_drag (GtkWidget *hit_widget, WinomeQuickSlider *self)
{
  winome::Touch1DDragCallbacks cb;
  cb.on_begin = [self] (double x, double /*y*/) {
    self->dragging = TRUE;
    winome_quick_slider_set_value_from_x (self, x);
  };
  cb.on_update = [self] (double x, double /*y*/) {
    winome_quick_slider_set_value_from_x (self, x);
  };
  cb.on_end = [self] (bool /*cancelled*/) {
    self->dragging = FALSE;
  };
  winome::attach_touch_1d_drag (hit_widget, GTK_WIDGET (self), std::move (cb),
                                true);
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

  // Handle: circle (with crisp subtle rim in light mode so white knob stands
  // out cleanly against #fafafa cards).
  if (w > 0) {
    if (st.handle_border_color.alpha > 0.01f) {
      append_rounded_color (snapshot, &st.handle_border_color,
                            cx - st.handle_radius - 1.0,
                            cy - st.handle_radius - 1.0,
                            2.0 * (st.handle_radius + 1.0),
                            2.0 * (st.handle_radius + 1.0),
                            static_cast<float> (st.handle_radius + 1.0));
    }
    append_rounded_color (snapshot, &st.handle_color,
                          cx - st.handle_radius,
                          cy - st.handle_radius,
                          2.0 * st.handle_radius,
                          2.0 * st.handle_radius,
                          (float)st.handle_radius);
  }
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

  self->value = 0.0;
  self->dragging = FALSE;

  // Unified mouse + touch 1D drag controller (start_x + offset_x, capture-phase
  // claim, cancel safety) + scroll wheel step support.
  attach_slider_touch_drag (widget, self);

  GtkEventController *scroll = gtk_event_controller_scroll_new (
      static_cast<GtkEventControllerScrollFlags> (
          GTK_EVENT_CONTROLLER_SCROLL_VERTICAL |
          GTK_EVENT_CONTROLLER_SCROLL_DISCRETE));
  g_signal_connect (scroll, "scroll", G_CALLBACK (on_slider_scroll), self);
  gtk_widget_add_controller (widget, scroll);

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

GtkWidget *
winome_quick_slider_new (void)
{
  return GTK_WIDGET (g_object_new (winome_quick_slider_get_type (), NULL));
}

void
winome_quick_slider_set_value (GtkWidget *slider, double value)
{
  WinomeQuickSlider *self = WINOME_QUICK_SLIDER (slider);
  value = CLAMP (value, 0.0, 1.0);
  if (value != self->value) {
    self->value = value;
    gtk_widget_queue_draw (slider);
  }
}

double
winome_quick_slider_get_value (GtkWidget *slider)
{
  return WINOME_QUICK_SLIDER (slider)->value;
}

gboolean
winome_quick_slider_is_dragging (GtkWidget *slider)
{
  return slider != NULL && WINOME_QUICK_SLIDER (slider)->dragging;
}

void
winome_quick_slider_connect_value_changed (GtkWidget *slider,
                                    GCallback callback, gpointer data)
{
  g_signal_connect (slider, "value-changed", callback, data);
}

GtkWidget *
winome_quick_slider_row_new (const char *icon_name, GtkWidget **slider_out,
                             GtkWidget **icon_out, GtkWidget **button_out,
                             GtkWidget **menu_button_out)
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

  slider = winome_quick_slider_new ();
  gtk_widget_set_hexpand (slider, TRUE);
  gtk_widget_set_valign (slider, GTK_ALIGN_CENTER);
  gtk_widget_set_halign (slider, GTK_ALIGN_FILL);
  gtk_box_append (GTK_BOX (slider_bin), slider);

  // Expand touch/mouse drag & tap hit target to the entire padded .slider-bin.
  attach_slider_touch_drag (slider_bin, WINOME_QUICK_SLIDER (slider));
  GtkEventController *bin_scroll = gtk_event_controller_scroll_new (
      static_cast<GtkEventControllerScrollFlags> (
          GTK_EVENT_CONTROLLER_SCROLL_VERTICAL |
          GTK_EVENT_CONTROLLER_SCROLL_DISCRETE));
  g_signal_connect (bin_scroll, "scroll", G_CALLBACK (on_slider_scroll),
                    WINOME_QUICK_SLIDER (slider));
  gtk_widget_add_controller (slider_bin, bin_scroll);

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
GtkWidget *
winome_quick_icon_button_new (const char *icon_name)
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

GtkWidget *
winome_quick_settings_grid_new (void)
{
  return GTK_WIDGET (g_object_new (winome_quick_settings_grid_get_type (), NULL));
}

void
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

void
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

void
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

GtkWidget *
winome_quick_settings_find_root (GtkWidget *widget)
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

GtkWidget *
winome_quick_settings_get_drawer_anchor (GtkWidget *quick_settings)
{
  WinomeQuickSettingsGrid *grid = get_qs_grid (quick_settings);
  return grid != NULL ? grid->drawer_anchor : NULL;
}

GtkWidget *
winome_quick_settings_open_drawer_child (GtkWidget *quick_settings)
{
  WinomeQuickSettingsGrid *grid = get_qs_grid (quick_settings);
  if (grid == NULL || !grid_is_opening_or_open (grid))
    return NULL;
  return grid->drawer_child;
}

gboolean
winome_quick_settings_is_menu_open_for (GtkWidget *quick_settings, GtkWidget *anchor)
{
  WinomeQuickSettingsGrid *grid = get_qs_grid (quick_settings);
  if (grid == NULL || anchor == NULL)
    return FALSE;
  return grid->drawer_anchor == anchor && grid_is_opening_or_open (grid);
}

void
winome_quick_settings_toggle_inline_menu (GtkWidget *quick_settings,
                                   GtkWidget *anchor, GtkWidget *menu,
                                   GtkWidget *highlight)
{
  WinomeQuickSettingsGrid *grid = get_qs_grid (quick_settings);
  if (grid == NULL || anchor == NULL || menu == NULL)
    return;

  const bool same_trigger =
      grid->drawer_anchor == anchor && grid->drawer_highlight == highlight;
  if (same_trigger && winome_quick_settings_is_menu_open_for (quick_settings, anchor)) {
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

void
winome_quick_settings_notify_drawer_content_changed (GtkWidget *quick_settings,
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

void
winome_quick_settings_grid_capture_pressed (GtkGestureClick *gesture, int n_press G_GNUC_UNUSED,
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

