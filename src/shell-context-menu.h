// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shared GtkPopover context-menu & HUD action-card lifecycle helpers used by
// App Grid, Overview Dash, and Overview window slots so topmost Z-order
// promotion, initial-focus ring suppression, keyboard Tab/Arrow/Esc navigation,
// 140ms fade-in, foreground readiness, and ref-safe popdown/unparent stay 100%
// consistent across all Overview surfaces.

#pragma once

#include "easing.h"
#include "gtk-win32-utils.h"
#include "host-utils.h"
#include "shell-layer-manager.h"

#include <gtk/gtk.h>

namespace winome {

// Promotes a mapped GtkPopover's Win32 HWND into ShellLayerBand::L3_InteractivePopover
// so it stays above Overview DComp/chrome windows and out of Alt-Tab.
inline void promote_context_popover_topmost(GtkWidget* popover) {
  HWND hwnd = gtk_widget_win32_hwnd(popover);
  if (hwnd == nullptr)
    return;
  apply_shell_overlay_exstyle(hwnd, /*activatable=*/true,
                              /*click_through=*/false);
  ShellLayerManager::instance().place_and_commit(
      hwnd, ShellLayerBand::L3_InteractivePopover, nullptr, nullptr,
      /*show_window=*/false, /*activate=*/false, shell_layer_sub::kL3Popover,
      /*bump_activation=*/true);
}

// Clears GTK4's automatic initial focus & focus-visible ring when a popover
// opens via mouse/touch (keyboard Tab/Arrow re-enables focus-visible on demand).
inline void clear_context_popover_initial_focus(GtkWidget* popover) {
  if (popover == nullptr || !GTK_IS_WIDGET(popover))
    return;
  GtkRoot* root = gtk_widget_get_root(popover);
  if (root != nullptr && GTK_IS_WINDOW(root)) {
    GtkWidget* cur = gtk_window_get_focus(GTK_WINDOW(root));
    if (cur != nullptr &&
        (cur == popover || gtk_widget_is_ancestor(cur, popover))) {
      gtk_window_set_focus(GTK_WINDOW(root), nullptr);
    }
    gtk_window_set_focus_visible(GTK_WINDOW(root), FALSE);
  }
}

// Attaches Escape-to-dismiss and Tab/Arrow focus-visible navigation to @popover.
inline void attach_context_popover_keyboard_nav(GtkWidget* popover) {
  if (popover == nullptr)
    return;
  GtkEventController* pk = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(pk, GTK_PHASE_CAPTURE);
  g_signal_connect(
      pk, "key-pressed",
      G_CALLBACK(+[](GtkEventControllerKey*, guint keyval, guint,
                     GdkModifierType, gpointer ud) -> gboolean {
        GtkWidget* pop = GTK_WIDGET(ud);
        if (keyval == GDK_KEY_Escape) {
          gtk_popover_popdown(GTK_POPOVER(pop));
          return GDK_EVENT_STOP;
        }
        if (keyval == GDK_KEY_Tab || keyval == GDK_KEY_ISO_Left_Tab ||
            keyval == GDK_KEY_Left || keyval == GDK_KEY_Right ||
            keyval == GDK_KEY_Down || keyval == GDK_KEY_Up) {
          if (GtkRoot* root = gtk_widget_get_root(pop)) {
            if (GTK_IS_WINDOW(root)) {
              gtk_window_set_focus_visible(GTK_WINDOW(root), TRUE);
              GtkWidget* cur = gtk_window_get_focus(GTK_WINDOW(root));
              if (cur == nullptr ||
                  (cur != pop && !gtk_widget_is_ancestor(cur, pop))) {
                gtk_widget_child_focus(
                    pop,
                    (keyval == GDK_KEY_Left || keyval == GDK_KEY_Up ||
                     keyval == GDK_KEY_ISO_Left_Tab)
                        ? GTK_DIR_TAB_BACKWARD
                        : GTK_DIR_TAB_FORWARD);
                return GDK_EVENT_STOP;
              }
            }
          }
        }
        return GDK_EVENT_PROPAGATE;
      }),
      popover);
  gtk_widget_add_controller(popover, pk);
}

// Connects the standard fade-in + immediate & post-map-idle topmost
// promotion and initial-focus suppression on @popover's "map" signal.
inline void attach_context_popover_map_effects(GtkWidget* popover,
                                               int fade_ms = 140,
                                               void (*on_after_map)() = nullptr) {
  if (popover == nullptr)
    return;
  g_object_set_data(G_OBJECT(popover), "winome-pop-fade-ms",
                    GINT_TO_POINTER(fade_ms));
  g_object_set_data(G_OBJECT(popover), "winome-pop-after-map",
                    reinterpret_cast<gpointer>(on_after_map));
  g_signal_connect(
      popover, "map",
      G_CALLBACK(+[](GtkWidget* p, gpointer G_GNUC_UNUSED) {
        const int ms = GPOINTER_TO_INT(
            g_object_get_data(G_OBJECT(p), "winome-pop-fade-ms"));
        if (ms > 0) {
          gtk_widget_set_opacity(p, 0.0);
          tween_opacity(p, 0.0, 1.0, ms, Ease::ease_out_quad);
        }
        promote_context_popover_topmost(p);
        clear_context_popover_initial_focus(p);
        g_object_ref(p);
        g_idle_add_full(
            G_PRIORITY_HIGH_IDLE,
            [](gpointer data) -> gboolean {
              GtkWidget* pop = GTK_WIDGET(data);
              promote_context_popover_topmost(pop);
              clear_context_popover_initial_focus(pop);
              g_object_unref(pop);
              return G_SOURCE_REMOVE;
            },
            p, nullptr);
        auto after_cb = reinterpret_cast<void (*)()>(
            g_object_get_data(G_OBJECT(p), "winome-pop-after-map"));
        if (after_cb != nullptr)
          after_cb();
      }),
      nullptr);
}

// Ensures @anchor_widget's parent toplevel holds foreground, pops up @popover,
// promotes it to L3 topmost, and suppresses its initial focus highlight.
inline void popup_context_popover_with_foreground(GtkWidget* popover,
                                                  GtkWidget* anchor_widget) {
  if (popover == nullptr)
    return;
  if (anchor_widget != nullptr) {
    if (GtkRoot* root = gtk_widget_get_root(anchor_widget)) {
      HWND ph = gtk_widget_win32_hwnd(GTK_WIDGET(root));
      if (ph != nullptr && GetForegroundWindow() != ph)
        acquire_shell_foreground(ph);
    }
  }
  gtk_popover_popup(GTK_POPOVER(popover));
  promote_context_popover_topmost(popover);
  clear_context_popover_initial_focus(popover);
}

// Safely pops down and unparents a GtkPopover while holding a temporary ref so
// a synchronous "closed" signal handler unparenting @popover cannot cause UAF.
inline void safe_popdown_context_popover(GtkWidget* popover) {
  if (popover == nullptr || !GTK_IS_POPOVER(popover))
    return;
  g_object_ref(popover);
  gtk_popover_popdown(GTK_POPOVER(popover));
  if (gtk_widget_get_parent(popover) != nullptr)
    gtk_widget_unparent(popover);
  g_object_unref(popover);
}

// Standard GNOME-styled left-aligned menu item button for context popovers.
inline GtkWidget* make_context_menu_item(const char* text,
                                         GCallback cb,
                                         gpointer data,
                                         bool ellipsize = false,
                                         int max_width_chars = 28) {
  GtkWidget* btn = gtk_button_new();
  gtk_widget_add_css_class(btn, "popup-menu-item");
  gtk_widget_set_hexpand(btn, TRUE);
  GtkWidget* lbl = gtk_label_new(text != nullptr ? text : "");
  gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
  if (ellipsize) {
    gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(lbl), max_width_chars);
  }
  gtk_button_set_child(GTK_BUTTON(btn), lbl);
  if (cb != nullptr)
    g_signal_connect(btn, "clicked", cb, data);
  return btn;
}

// Standard horizontal separator for context popovers.
inline GtkWidget* make_context_menu_separator() {
  GtkWidget* sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_add_css_class(sep, "popup-separator-menu-item-separator");
  gtk_widget_set_margin_top(sep, 4);
  gtk_widget_set_margin_bottom(sep, 4);
  return sep;
}

}  // namespace winome
