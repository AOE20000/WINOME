// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shared GTK4 <-> Win32 HWND, DWM cloak/transition, and overlay style helpers.

#pragma once

#include <gtk/gtk.h>
#include <gdk/win32/gdkwin32.h>
#include <dwmapi.h>
#include <windows.h>

#include <algorithm>

namespace winome {

// Returns the underlying Win32 HWND for a realized GtkNative (window/popover)
// or any descendant widget inside one, or nullptr if not realized.
inline HWND gtk_widget_win32_hwnd(GtkWidget* widget) {
  if (widget == nullptr || !GTK_IS_WIDGET(widget))
    return nullptr;
  GtkNative* native =
      GTK_IS_NATIVE(widget) ? GTK_NATIVE(widget) : gtk_widget_get_native(widget);
  if (native == nullptr)
    return nullptr;
  GdkSurface* surf = gtk_native_get_surface(native);
  if (surf == nullptr)
    return nullptr;
  HWND hwnd = static_cast<HWND>(gdk_win32_surface_get_handle(surf));
  return (hwnd != nullptr && IsWindow(hwnd)) ? hwnd : nullptr;
}

// Cloaks or uncloaks a Win32 HWND via DWMWA_CLOAK (attribute 13).
inline bool set_hwnd_cloaked(HWND hwnd, bool cloaked) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return false;
  constexpr DWORD kDwmCloakAttr = 13;
  BOOL val = cloaked ? TRUE : FALSE;
  return SUCCEEDED(DwmSetWindowAttribute(hwnd, kDwmCloakAttr, &val, sizeof(val)));
}

// Disables or re-enables DWM open/close/minimize window transitions.
inline bool set_hwnd_dwm_transitions_disabled(HWND hwnd, bool disabled) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return false;
  constexpr DWORD kDwmTransitionsDisabled = 3;
  BOOL val = disabled ? TRUE : FALSE;
  return SUCCEEDED(
      DwmSetWindowAttribute(hwnd, kDwmTransitionsDisabled, &val, sizeof(val)));
}

// Applies standard WINOME topmost tool-window extended styles (removing
// WS_EX_APPWINDOW so shell overlays stay out of Alt-Tab and the taskbar).
inline void apply_shell_overlay_exstyle(HWND hwnd,
                                        bool activatable = true,
                                        bool click_through = false) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  LONG_PTR want = (ex | WS_EX_TOOLWINDOW | WS_EX_TOPMOST) & ~WS_EX_APPWINDOW;
  if (activatable)
    want &= ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE);
  else
    want |= WS_EX_NOACTIVATE;
  if (click_through)
    want |= WS_EX_TRANSPARENT;
  else
    want &= ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
  if (want != ex)
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, want);
}

// Configures a GtkScrolledWindow for smooth Win32 touch drag-scrolling
// (kinetic scrolling + overlay scrollbars, never horizontal scrollbar).
// When @max_h > 0, also propagates natural width/height up to @max_h.
inline void configure_touch_scrolled_window(GtkWidget* scroll,
                                            int max_h = -1) {
  if (scroll == nullptr || !GTK_IS_SCROLLED_WINDOW(scroll))
    return;
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
                                 GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_kinetic_scrolling(GTK_SCROLLED_WINDOW(scroll), TRUE);
  gtk_scrolled_window_set_overlay_scrolling(GTK_SCROLLED_WINDOW(scroll), TRUE);
  if (max_h > 0) {
    gtk_scrolled_window_set_propagate_natural_width(
        GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_propagate_natural_height(
        GTK_SCROLLED_WINDOW(scroll), TRUE);
    gtk_scrolled_window_set_max_content_height(
        GTK_SCROLLED_WINDOW(scroll), max_h);
  }
}

// Creates a touch-friendly GtkScrolledWindow wrapping @child with natural
// height propagation up to @max_h logical px.
inline GtkWidget* make_touch_scrolled_window(GtkWidget* child,
                                             int max_h = 280) {
  GtkWidget* scroll = gtk_scrolled_window_new();
  configure_touch_scrolled_window(scroll, max_h);
  if (child != nullptr)
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), child);
  return scroll;
}

inline double scrolled_window_get_vpos(GtkWidget* scroll) {
  if (scroll == nullptr || !GTK_IS_SCROLLED_WINDOW(scroll))
    return 0.0;
  GtkAdjustment* vadj =
      gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
  return vadj != nullptr ? gtk_adjustment_get_value(vadj) : 0.0;
}

inline void scrolled_window_restore_vpos(GtkWidget* scroll, double vpos) {
  if (scroll == nullptr || !GTK_IS_SCROLLED_WINDOW(scroll) || vpos <= 0.0)
    return;
  GtkAdjustment* vadj =
      gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
  if (vadj == nullptr)
    return;
  const double max_v = std::max(
      0.0, gtk_adjustment_get_upper(vadj) - gtk_adjustment_get_page_size(vadj));
  gtk_adjustment_set_value(vadj, std::clamp(vpos, 0.0, max_v));
}

}  // namespace winome
