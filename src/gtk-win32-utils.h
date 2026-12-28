// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shared GTK4 <-> Win32 HWND, DWM cloak/transition, and overlay style helpers.

#pragma once

#include <dwmapi.h>
#include <gdk/win32/gdkwin32.h>
#include <gtk/gtk.h>
#include <windows.h>

namespace winome {

// Returns the underlying Win32 HWND for a realized GtkNative (window/popover),
// or nullptr if not realized or not a valid native window.
inline HWND gtk_widget_win32_hwnd(GtkWidget* widget) {
  if (widget == nullptr || !GTK_IS_NATIVE(widget))
    return nullptr;
  GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(widget));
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

}  // namespace winome
