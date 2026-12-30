// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "shell-theme.h"
#include "config.h"
#include "debug-runtime.h"
#include "host-utils.h"
#include "plugin-host.h"
#include "quick-settings.h"
#include "st-engine.h"

#include <dwmapi.h>
#include <windows.h>

#include <cstdio>
#include <string>

static void (*g_theme_sync_hook) (void) = nullptr;
static void (*g_theme_reload_hook) (void) = nullptr;

void
winome_shell_theme_set_sync_hook (void (*cb) (void))
{
  g_theme_sync_hook = cb;
}

void
winome_shell_theme_set_reload_hook (void (*cb) (void))
{
  g_theme_reload_hook = cb;
}

// --- CSS --------------------------------------------------------------------

static GtkCssProvider *g_theme_provider = nullptr;
static GtkCssProvider *g_dynamic_theme_provider = nullptr;
static GtkCssProvider *g_dev_css_provider = nullptr;
static bool g_light_theme_active = false;
static bool g_accent_override_active = false;
static GdkRGBA g_accent_override_rgba = {0.208f, 0.518f, 0.894f, 1.0f};

bool
winome_shell_query_windows_accent_rgb (uint32_t *out_rgb)
{
  if (out_rgb == nullptr)
    return false;
  DWORD abgr = 0;
  DWORD sz = sizeof (abgr);
  if (RegGetValueW (HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\DWM",
                    L"AccentColor", RRF_RT_REG_DWORD, nullptr,
                    &abgr, &sz) == ERROR_SUCCESS) {
    const uint32_t r = abgr & 0xFFu;
    const uint32_t g = (abgr >> 8) & 0xFFu;
    const uint32_t b = (abgr >> 16) & 0xFFu;
    *out_rgb = (r << 16) | (g << 8) | b;
    return true;
  }
  DWORD argb = 0;
  BOOL opaque = FALSE;
  if (SUCCEEDED (DwmGetColorizationColor (&argb, &opaque))) {
    *out_rgb = argb & 0x00FFFFFFu;
    return true;
  }
  return false;
}

static bool
query_windows_light_shell_preference (void)
{
  DWORD val = 0;
  DWORD sz = sizeof (val);
  if (RegGetValueW (HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                    L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr,
                    &val, &sz) == ERROR_SUCCESS) {
    return val != 0;
  }
  if (RegGetValueW (HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                    L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr,
                    &val, &sz) == ERROR_SUCCESS) {
    return val != 0;
  }
  return false;
}

static std::string
build_light_shell_overlay_css (void)
{
  return
      /* === Popover cards, context menus, and modal dialogs === */
      ".popup-menu-content,\n"
      ".quick-settings-popover-card,\n"
      ".quick-settings,\n"
      ".datemenu-popover,\n"
      ".modal-dialog,\n"
      ".osd-window,\n"
      "window.winome-overview popover.background.winome-context-popover > contents,\n"
      "window#winomeAppFolderWindow popover.background.winome-context-popover > contents {\n"
      "  background-color: #fafafa;\n"
      "  color: #1e1e22;\n"
      "  border-color: rgba(0, 0, 0, 0.14);\n"
      "}\n"
      "window#winomeModalDialogWindow,\n"
      "window#winomeRunDialogWindow,\n"
      "window#winomeEndSessionLightbox {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".modal-dialog {\n"
      "  border: 1px solid rgba(0, 0, 0, 0.14);\n"
      "  box-shadow: 0 12px 32px 0 rgba(0, 0, 0, 0.24);\n"
      "}\n"
      ".modal-dialog .headline,\n"
      ".modal-dialog .end-session-dialog-subject,\n"
      ".modal-dialog label {\n"
      "  color: #111114;\n"
      "}\n"
      ".modal-dialog .description,\n"
      ".modal-dialog .end-session-dialog-description,\n"
      ".modal-dialog.run-dialog .run-dialog-description {\n"
      "  color: rgba(30, 30, 34, 0.72);\n"
      "}\n"
      ".modal-dialog.run-dialog .run-dialog-description.run-dialog-error-text,\n"
      ".prompt-dialog .prompt-dialog-error-label {\n"
      "  color: #c01c28;\n"
      "}\n"
      ".modal-dialog.run-dialog entry.run-dialog-entry,\n"
      ".prompt-dialog passwordentry.prompt-dialog-password-entry,\n"
      ".prompt-dialog .prompt-dialog-password-entry {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #111114;\n"
      "  caret-color: #111114;\n"
      "}\n"
      ".modal-dialog.run-dialog entry.run-dialog-entry:hover,\n"
      ".prompt-dialog passwordentry.prompt-dialog-password-entry:hover,\n"
      ".prompt-dialog .prompt-dialog-password-entry:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.11);\n"
      "  color: #111114;\n"
      "}\n"
      ".modal-dialog.run-dialog entry.run-dialog-entry:focus,\n"
      ".modal-dialog.run-dialog entry.run-dialog-entry:focus-within,\n"
      ".prompt-dialog passwordentry.prompt-dialog-password-entry:focus-within,\n"
      ".prompt-dialog .prompt-dialog-password-entry:focus-within {\n"
      "  background-color: #ffffff;\n"
      "  color: #111114;\n"
      "  box-shadow: inset 0 0 0 2px @winome_focus_ring;\n"
      "}\n"
      ".prompt-dialog passwordentry.prompt-dialog-password-entry text {\n"
      "  color: #111114;\n"
      "  caret-color: #111114;\n"
      "}\n"
      ".prompt-dialog passwordentry.prompt-dialog-password-entry text placeholder,\n"
      ".modal-dialog.run-dialog entry.run-dialog-entry placeholder {\n"
      "  color: rgba(30, 30, 34, 0.50);\n"
      "}\n"
      ".prompt-dialog .prompt-dialog-password-entry image {\n"
      "  color: rgba(30, 30, 34, 0.72);\n"
      "}\n"
      ".prompt-dialog .prompt-dialog-password-entry image:hover {\n"
      "  color: #111114;\n"
      "}\n"
      ".modal-dialog .modal-dialog-button-box .modal-dialog-button,\n"
      ".modal-dialog .modal-dialog-button {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".modal-dialog .modal-dialog-button-box .modal-dialog-button:hover,\n"
      ".modal-dialog .modal-dialog-button:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.13);\n"
      "  color: #111114;\n"
      "}\n"
      ".modal-dialog .modal-dialog-button-box .modal-dialog-button:active,\n"
      ".modal-dialog .modal-dialog-button:active {\n"
      "  background-color: rgba(0, 0, 0, 0.18);\n"
      "  color: #111114;\n"
      "}\n"
      ".modal-dialog .modal-dialog-button-box .modal-dialog-button:disabled,\n"
      ".modal-dialog.prompt-dialog .modal-dialog-button:disabled {\n"
      "  background-color: rgba(0, 0, 0, 0.04);\n"
      "  color: rgba(30, 30, 34, 0.38);\n"
      "}\n"
      ".modal-dialog .modal-dialog-button-box .modal-dialog-button:focus-visible,\n"
      ".modal-dialog .modal-dialog-button:focus-visible {\n"
      "  color: #111114;\n"
      "  box-shadow: inset 0 0 0 2px @winome_focus_ring;\n"
      "  background-color: alpha(@winome_accent_color, 0.12);\n"
      "}\n"
      ".modal-dialog .modal-dialog-button.destructive-action {\n"
      "  background-color: #e01b24;\n"
      "  color: #ffffff;\n"
      "}\n"
      ".modal-dialog .modal-dialog-button.destructive-action:hover {\n"
      "  background-color: #c01c28;\n"
      "  color: #ffffff;\n"
      "}\n"
      /* === Context popovers & Overview Window HUD === */
      "window.winome-overview popover.background.winome-window-hud > contents {\n"
      "  background-color: rgba(250, 250, 251, 0.96);\n"
      "  color: #1e1e22;\n"
      "  border: 1px solid rgba(0, 0, 0, 0.14);\n"
      "  box-shadow: 0 8px 24px 0 rgba(0, 0, 0, 0.22), 0 2px 6px 0 rgba(0, 0, 0, 0.12);\n"
      "}\n"
      ".winome-window-hud-title {\n"
      "  color: rgba(30, 30, 34, 0.84);\n"
      "}\n"
      ".winome-window-hud-pill {\n"
      "  background-color: rgba(0, 0, 0, 0.07);\n"
      "  color: #1e1e22;\n"
      "  border: 1px solid rgba(0, 0, 0, 0.08);\n"
      "}\n"
      ".winome-window-hud-pill:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.13);\n"
      "  color: #111114;\n"
      "}\n"
      ".winome-window-hud-pill:active {\n"
      "  background-color: rgba(0, 0, 0, 0.19);\n"
      "}\n"
      ".winome-window-hud-pill.destructive {\n"
      "  background-color: rgba(224, 27, 36, 0.12);\n"
      "  border-color: rgba(224, 27, 36, 0.34);\n"
      "  color: #c01c28;\n"
      "}\n"
      ".winome-window-hud-pill.destructive:hover {\n"
      "  background-color: #e01b24;\n"
      "  color: #ffffff;\n"
      "}\n"
      ".winome-window-hud-sep,\n"
      ".winome-menu-sep,\n"
      "separator.popup-separator-menu-item,\n"
      ".popup-separator-menu-item-separator {\n"
      "  background-color: rgba(0, 0, 0, 0.10);\n"
      "}\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item,\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item label,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item label {\n"
      "  color: #1e1e22;\n"
      "}\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:hover,\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:focus-visible,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:hover,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:focus-visible {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #111114;\n"
      "}\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:hover label,\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:focus-visible label,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:hover label,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:focus-visible label {\n"
      "  color: #111114;\n"
      "}\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:active,\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:active:hover,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:active,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:active:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.14);\n"
      "  color: #111114;\n"
      "}\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:disabled,\n"
      "window.winome-overview popover.winome-context-popover button.popup-menu-item:disabled label,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:disabled,\n"
      "window#winomeAppFolderWindow popover.winome-context-popover button.popup-menu-item:disabled label {\n"
      "  color: rgba(30, 30, 34, 0.40);\n"
      "}\n"
      "label.popup-menu-item.popup-inactive-menu-item:disabled {\n"
      "  color: rgba(30, 30, 34, 0.56);\n"
      "}\n"
      /* === IME / Win+X / Tray Popover === */
      ".winome-menu-title,\n"
      ".winome-menu-header-icon,\n"
      ".winome-menu-row,\n"
      ".winome-menu-row label,\n"
      ".winome-menu-row image,\n"
      ".tray-menu-title {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".winome-menu-row:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "}\n"
      ".winome-menu-row:active {\n"
      "  background-color: rgba(0, 0, 0, 0.13);\n"
      "}\n"
      ".winome-menu-row.active {\n"
      "  background-color: alpha(@winome_accent_color, 0.14);\n"
      "}\n"
      ".winome-ime-code-badge,\n"
      ".winome-key-badge,\n"
      ".tray-count-badge {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: rgba(30, 30, 34, 0.80);\n"
      "}\n"
      ".tray-header-button {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".tray-header-button:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.13);\n"
      "}\n"
      ".tray-header-button:active {\n"
      "  background-color: rgba(0, 0, 0, 0.19);\n"
      "}\n"
      ".tray-app-tile {\n"
      "  background-color: rgba(0, 0, 0, 0.05);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".tray-app-tile:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.10);\n"
      "  color: #111114;\n"
      "}\n"
      ".tray-app-tile:active {\n"
      "  background-color: rgba(0, 0, 0, 0.16);\n"
      "  color: #111114;\n"
      "}\n"
      ".tray-app-tile-label {\n"
      "  color: rgba(30, 30, 34, 0.90);\n"
      "}\n"
      ".tray-empty-icon {\n"
      "  color: rgba(30, 30, 34, 0.36);\n"
      "}\n"
      ".tray-empty-title {\n"
      "  color: rgba(30, 30, 34, 0.58);\n"
      "}\n"
      ".tray-menu-hint {\n"
      "  color: rgba(30, 30, 34, 0.50);\n"
      "}\n"
      /* === Quick Settings toggles, menus, sliders, and Background Apps === */
      ".quick-toggle,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button,\n"
      ".icon-button,\n"
      ".quick-settings-system-item .icon-button,\n"
      ".quick-settings-system-item .power-item {\n"
      "  background-color: rgba(0, 0, 0, 0.07);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-toggle:hover,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:hover,\n"
      ".icon-button:hover,\n"
      ".quick-settings-system-item .icon-button:hover,\n"
      ".quick-settings-system-item .power-item:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.12);\n"
      "  color: #111114;\n"
      "}\n"
      ".quick-toggle:active,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button:active,\n"
      ".icon-button:active,\n"
      ".quick-settings-system-item .icon-button:active {\n"
      "  background-color: rgba(0, 0, 0, 0.17);\n"
      "  color: #111114;\n"
      "}\n"
      ".quick-toggle .quick-toggle-title,\n"
      ".quick-toggle label,\n"
      ".quick-toggle image,\n"
      ".quick-toggle-has-menu .quick-toggle-menu-button image,\n"
      ".quick-slider .icon-button image {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-toggle .quick-toggle-subtitle,\n"
      ".quick-toggle-subtitle {\n"
      "  color: rgba(30, 30, 34, 0.65);\n"
      "}\n"
      ".quick-toggle-has-menu .quick-toggle-separator {\n"
      "  background-color: rgba(0, 0, 0, 0.14);\n"
      "}\n"
      /* Preserve crisp light foreground on accent-colored :checked toggles */
      ".quick-toggle:checked,\n"
      ".quick-toggle:checked:hover,\n"
      ".quick-toggle:checked:active,\n"
      ".quick-toggle-has-menu:checked .quick-toggle-menu-button,\n"
      ".quick-toggle-has-menu:checked .quick-toggle-menu-button:hover,\n"
      ".quick-toggle-has-menu:checked .quick-toggle-menu-button:active,\n"
      ".quick-toggle:checked .quick-toggle-title,\n"
      ".quick-toggle:checked label,\n"
      ".quick-toggle:checked image,\n"
      ".quick-toggle-has-menu:checked .quick-toggle-menu-button image {\n"
      "  color: #ffffff;\n"
      "}\n"
      ".quick-toggle:checked .quick-toggle-subtitle {\n"
      "  color: rgba(255, 255, 255, 0.86);\n"
      "}\n"
      ".quick-toggle:checked {\n"
      "  background-color: @winome_accent_color;\n"
      "}\n"
      ".quick-toggle:checked:hover {\n"
      "  background-color: shade(@winome_accent_color, 1.07);\n"
      "}\n"
      ".quick-toggle-has-menu:checked .quick-toggle-menu-button {\n"
      "  background-color: mix(@winome_accent_color, #ffffff, 0.15);\n"
      "}\n"
      ".quick-toggle-has-menu:checked .quick-toggle-menu-button:hover {\n"
      "  background-color: mix(@winome_accent_color, #ffffff, 0.22);\n"
      "}\n"
      ".quick-toggle-has-menu:checked .quick-toggle-separator {\n"
      "  background-color: mix(#ffffff, @winome_accent_color, 0.70);\n"
      "}\n"
      ".quick-slider .icon-button {\n"
      "  background-color: transparent;\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-slider .icon-button:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "}\n"
      ".quick-toggle-menu {\n"
      "  background-color: #efefef;\n"
      "  color: #1e1e22;\n"
      "  border: 1px solid rgba(0, 0, 0, 0.08);\n"
      "}\n"
      ".quick-toggle-menu .header .title {\n"
      "  color: #111114;\n"
      "}\n"
      ".quick-toggle-menu .header .subtitle {\n"
      "  color: rgba(30, 30, 34, 0.65);\n"
      "}\n"
      ".quick-toggle-menu .header .icon {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-toggle-menu .header .icon.active {\n"
      "  background-color: @winome_accent_color;\n"
      "  color: #ffffff;\n"
      "}\n"
      ".quick-toggle-menu .popup-menu-item,\n"
      ".quick-toggle-menu .popup-menu-item label,\n"
      ".quick-toggle-menu .popup-menu-item image,\n"
      ".popup-menu-item,\n"
      ".popup-menu-item label,\n"
      ".popup-menu-item image {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-toggle-menu .popup-menu-item:hover,\n"
      ".popup-menu-item:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #111114;\n"
      "}\n"
      ".quick-toggle-menu .popup-menu-item:active,\n"
      ".popup-menu-item:active {\n"
      "  background-color: rgba(0, 0, 0, 0.14);\n"
      "  color: #111114;\n"
      "}\n"
      ".quick-toggle.background-apps-quick-toggle,\n"
      ".quick-toggle.background-apps-quick-toggle.button,\n"
      ".quick-toggle.background-apps-quick-toggle label,\n"
      ".quick-toggle.background-apps-quick-toggle image,\n"
      ".background-app-item,\n"
      ".background-app-item .title {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-toggle.background-apps-quick-toggle,\n"
      ".quick-toggle.background-apps-quick-toggle.button {\n"
      "  background-color: transparent;\n"
      "}\n"
      ".quick-toggle.background-apps-quick-toggle:hover,\n"
      ".quick-toggle.background-apps-quick-toggle.button:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.07);\n"
      "  color: #111114;\n"
      "}\n"
      ".quick-toggle.background-apps-quick-toggle:active,\n"
      ".quick-toggle.background-apps-quick-toggle.button:active {\n"
      "  background-color: rgba(0, 0, 0, 0.12);\n"
      "  color: #111114;\n"
      "}\n"
      ".background-apps-desc,\n"
      ".background-app-item .subtitle {\n"
      "  color: rgba(30, 30, 34, 0.65);\n"
      "}\n"
      ".quick-toggle-menu .bg-app-action-btn {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".quick-toggle-menu .bg-app-action-btn:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.14);\n"
      "}\n"
      ".quick-toggle-menu .bg-app-action-btn:active {\n"
      "  background-color: rgba(0, 0, 0, 0.20);\n"
      "}\n"
      "button.bg-app-force-kill-btn {\n"
      "  background-color: rgba(224, 27, 36, 0.12);\n"
      "  border: 1px solid rgba(224, 27, 36, 0.38);\n"
      "  color: #c01c28;\n"
      "}\n"
      "button.bg-app-force-kill-btn:hover {\n"
      "  background-color: #e01b24;\n"
      "  border-color: #c01c28;\n"
      "  color: #ffffff;\n"
      "}\n"
      /* === Notification Center, Calendar, Messages, and Floating Toasts === */
      ".message,\n"
      ".notification-banner,\n"
      ".events-button,\n"
      ".world-clocks-button,\n"
      ".weather-button {\n"
      "  background-color: #ffffff;\n"
      "  border: 1px solid rgba(0, 0, 0, 0.09);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".events-button:hover,\n"
      ".world-clocks-button:hover,\n"
      ".weather-button:hover,\n"
      ".message:hover {\n"
      "  background-color: #f2f2f4;\n"
      "}\n"
      ".events-section-title,\n"
      ".world-clocks-header,\n"
      ".world-clocks-city,\n"
      ".world-clocks-time,\n"
      ".message .message-title,\n"
      ".message-group-title {\n"
      "  color: #111114;\n"
      "}\n"
      ".event-time,\n"
      ".world-clocks-timezone,\n"
      ".message .message-body,\n"
      ".message .message-secondary-bin,\n"
      ".message-list-placeholder {\n"
      "  color: rgba(30, 30, 34, 0.62);\n"
      "}\n"
      ".message .message-header .message-close-button,\n"
      ".message .message-header .message-expand-button,\n"
      ".message-media-control,\n"
      ".message .notification-actions button.notification-button,\n"
      ".message-list-clear-button,\n"
      ".datemenu-popover .button {\n"
      "  background-color: rgba(0, 0, 0, 0.07);\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".message .message-header .message-close-button:hover,\n"
      ".message .message-header .message-expand-button:hover,\n"
      ".message-media-control:hover,\n"
      ".message .notification-actions button.notification-button:hover,\n"
      ".message-list-clear-button:hover,\n"
      ".datemenu-popover .button:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.13);\n"
      "  color: #111114;\n"
      "}\n"
      ".message .message-header .message-close-button:active,\n"
      ".message .message-header .message-expand-button:active,\n"
      ".message-media-control:active,\n"
      ".message .notification-actions button.notification-button:active,\n"
      ".message-list-clear-button:active,\n"
      ".datemenu-popover .button:active {\n"
      "  background-color: rgba(0, 0, 0, 0.18);\n"
      "}\n"
      ".message-list-clear-button:disabled {\n"
      "  background-color: rgba(0, 0, 0, 0.04);\n"
      "  color: rgba(30, 30, 34, 0.36);\n"
      "}\n"
      ".datemenu-popover .dnd-button,\n"
      ".datemenu-popover label {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".toggle-switch,\n"
      "switch.toggle-switch {\n"
      "  background-color: rgba(0, 0, 0, 0.20);\n"
      "}\n"
      ".toggle-switch:checked,\n"
      "switch.toggle-switch:checked {\n"
      "  background-color: @winome_accent_color;\n"
      "}\n"
      ".datemenu-today-button,\n"
      ".datemenu-today-button:hover,\n"
      ".datemenu-today-button:focus {\n"
      "  background-color: transparent;\n"
      "  box-shadow: none;\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".datemenu-today-button:active:not(.today-selected) {\n"
      "  background-color: rgba(0, 0, 0, 0.10);\n"
      "}\n"
      ".datemenu-today-button .day-label,\n"
      ".datemenu-today-button .date-label {\n"
      "  color: #111114;\n"
      "}\n"
      ".datemenu-today-button.today-selected .day-label,\n"
      ".datemenu-today-button.today-selected .date-label {\n"
      "  color: rgba(30, 30, 34, 0.68);\n"
      "}\n"
      ".calendar .calendar-month-header .pager-button {\n"
      "  color: #1e1e22;\n"
      "  background-color: transparent;\n"
      "}\n"
      ".calendar .calendar-month-header .pager-button:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #111114;\n"
      "}\n"
      ".calendar .calendar-month-header .pager-button:active {\n"
      "  background-color: rgba(0, 0, 0, 0.14);\n"
      "}\n"
      ".calendar .calendar-day,\n"
      ".calendar .calendar-month-label,\n"
      ".calendar .calendar-day-heading {\n"
      "  color: #1e1e22;\n"
      "}\n"
      ".calendar .calendar-day:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #111114;\n"
      "}\n"
      ".calendar .calendar-nonwork-day {\n"
      "  color: rgba(30, 30, 34, 0.62);\n"
      "}\n"
      ".calendar .calendar-other-month {\n"
      "  color: rgba(30, 30, 34, 0.38);\n"
      "}\n"
      ".calendar .calendar-week-number {\n"
      "  background-color: rgba(0, 0, 0, 0.05);\n"
      "  color: rgba(30, 30, 34, 0.55);\n"
      "}\n"
      ".calendar .calendar-day.selected,\n"
      ".calendar .calendar-day:selected {\n"
      "  background-color: rgba(0, 0, 0, 0.10);\n"
      "  box-shadow: none;\n"
      "  outline: none;\n"
      "  color: #111114;\n"
      "}\n"
      ".calendar .calendar-day.selected:hover,\n"
      ".calendar .calendar-day:selected:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.15);\n"
      "  box-shadow: none;\n"
      "  outline: none;\n"
      "  color: #111114;\n"
      "}\n"
      ".calendar .calendar-today,\n"
      ".calendar .calendar-today:hover,\n"
      ".calendar .calendar-today.selected,\n"
      ".calendar .calendar-today.selected:hover {\n"
      "  background-color: @winome_accent_color;\n"
      "  color: #ffffff;\n"
      "}\n"
      "button.message-group-toggle,\n"
      "button.message-group-clear {\n"
      "  color: rgba(30, 30, 34, 0.86);\n"
      "}\n"
      "button.message-group-toggle:hover,\n"
      "button.message-group-clear:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.08);\n"
      "  color: #111114;\n"
      "}\n"
      ".message-group-count {\n"
      "  background-color: rgba(0, 0, 0, 0.10);\n"
      "  color: rgba(30, 30, 34, 0.85);\n"
      "}\n"
      "button.message-stack-peek {\n"
      "  background-color: rgba(0, 0, 0, 0.05);\n"
      "  border-color: rgba(0, 0, 0, 0.08);\n"
      "  color: rgba(30, 30, 34, 0.72);\n"
      "}\n"
      "button.message-stack-peek:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.10);\n"
      "  color: #111114;\n"
      "}\n"
      "window.quick-settings-popover-window scrollbar slider {\n"
      "  background-color: rgba(0, 0, 0, 0.28);\n"
      "}\n"
      "window.quick-settings-popover-window scrollbar slider:hover {\n"
      "  background-color: rgba(0, 0, 0, 0.42);\n"
      "}\n"
      "window.quick-settings-popover-window scrollbar slider:active {\n"
      "  background-color: rgba(0, 0, 0, 0.54);\n"
      "}\n"
      "#winomeOsdWindow,\n"
      "#winomeOsdWindow image,\n"
      "#winomeOsdWindow label {\n"
      "  color: #1e1e22;\n"
      "}\n";
}

bool
winome_shell_is_light_theme (void)
{
  return g_light_theme_active;
}

bool
winome_shell_active_accent_rgba (GdkRGBA *out)
{
  if (!g_accent_override_active)
    return false;
  if (out != nullptr)
    *out = g_accent_override_rgba;
  return true;
}

bool
winome_shell_sync_dynamic_theme (void)
{
  const auto &cfg = winome::get_config ();
  std::string css;

  const bool use_light =
      (cfg.shell_theme_mode == "light") ||
      (cfg.shell_theme_mode == "auto" && query_windows_light_shell_preference ());
  if (use_light)
    css += build_light_shell_overlay_css ();

  uint32_t raw_accent_rgb = 0;
  uint32_t accent_rgb = 0;
  bool next_accent_active = false;
  GdkRGBA next_accent_rgba{};
  if (cfg.follow_windows_accent &&
      winome_shell_query_windows_accent_rgb (&raw_accent_rgb)) {
    accent_rgb = winome_shell_snap_accent_to_gnome_palette (raw_accent_rgb);
    next_accent_active = true;
    next_accent_rgba = GdkRGBA{
        static_cast<float> ((accent_rgb >> 16) & 0xFFu) / 255.0f,
        static_cast<float> ((accent_rgb >> 8) & 0xFFu) / 255.0f,
        static_cast<float> (accent_rgb & 0xFFu) / 255.0f,
        1.0f,
    };
    css += winome_shell_build_accent_override_css (accent_rgb);
  }

  static bool s_synced_once = false;
  static std::string s_last_css;
  static bool s_last_accent_active = false;
  static uint32_t s_last_accent_rgb = 0;

  const bool changed = !s_synced_once || css != s_last_css ||
                       use_light != g_light_theme_active ||
                       next_accent_active != s_last_accent_active ||
                       (next_accent_active && accent_rgb != s_last_accent_rgb);

  g_light_theme_active = use_light;
  g_accent_override_active = next_accent_active;
  if (next_accent_active)
    g_accent_override_rgba = next_accent_rgba;

  if (!changed)
    return false;

  const bool was_synced = s_synced_once;
  s_synced_once = true;
  s_last_css = css;
  s_last_accent_active = next_accent_active;
  s_last_accent_rgb = accent_rgb;

  if (g_dynamic_theme_provider != nullptr)
    gtk_css_provider_load_from_string (g_dynamic_theme_provider, css.c_str ());
  if (g_theme_sync_hook != nullptr)
    g_theme_sync_hook ();
  winome_quick_settings_invalidate_theme_cache ();
  if (was_synced) {
    winome::plugin_host_emit_theme_changed (use_light ? "light" : "dark",
                                            next_accent_active, accent_rgb);
  }
  return true;
}

static void
load_optional_dev_css (GtkCssProvider *provider)
{
  if (provider == nullptr)
    return;
  if (!winome::get_config ().developer_mode || winome::is_safe_mode ()) {
    gtk_css_provider_load_from_string (provider, "");
    return;
  }
  const std::wstring dir = winome::app_data_dir ();
  if (dir.empty ()) {
    gtk_css_provider_load_from_string (provider, "");
    return;
  }
  const std::wstring css_path = dir + L"\\user-debug.css";
  HANDLE f = CreateFileW (css_path.c_str (), GENERIC_READ, FILE_SHARE_READ,
                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) {
    gtk_css_provider_load_from_string (provider, "");
    return;
  }
  LARGE_INTEGER sz {};
  std::string content;
  if (GetFileSizeEx (f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 1048576) {
    content.resize (static_cast<size_t> (sz.QuadPart));
    DWORD got = 0;
    if (ReadFile (f, content.data (), static_cast<DWORD> (sz.QuadPart),
                  &got, nullptr)) {
      content.resize (got);
    } else {
      content.clear ();
    }
  }
  CloseHandle (f);
  gtk_css_provider_load_from_string (provider, content.c_str ());
}

void
winome_shell_load_theme_css (void)
{
  GdkDisplay *display = gdk_display_get_default ();

  if (g_theme_provider == nullptr) {
    g_theme_provider = gtk_css_provider_new ();
    gtk_css_provider_load_from_resource (g_theme_provider,
                                         "/org/winome/theme/gnome-shell-gtk4.css");

    // Register custom GNOME Shell symbolic icons bundled in GResource alongside CSS.
    gtk_icon_theme_add_resource_path (gtk_icon_theme_get_for_display (display),
                                      "/org/winome/theme/icons");

    // Load at display scope so descendant selectors (#panel .panel-button,
    // #panel .panel-button.clock-display .clock, etc.) match all child widgets.
    gtk_style_context_add_provider_for_display (
      display,
      GTK_STYLE_PROVIDER (g_theme_provider),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  }

  {
    static GtkCssProvider *s_badge_css = nullptr;
    if (s_badge_css == nullptr) {
      s_badge_css = gtk_css_provider_new ();
      gtk_css_provider_load_from_string (
          s_badge_css,
          ".winome-unread-badge {"
          "  background-color: #e01b24;"
          "  color: #ffffff;"
          "  font-size: 10px;"
          "  font-weight: 700;"
          "  min-width: 16px;"
          "  min-height: 16px;"
          "  padding: 0 5px;"
          "  border-radius: 999px;"
          "}\n"
          "#panel .panel-button.ime-panel-button {"
          "  padding: 0 9px;"
          "}\n"
          // Prevent mouse sweep from Hot Corner across Overview search entry
          // from triggering a 200ms (12-15 frame) GTK CSS hover transition
          // that forces 1920x1080 full-redraw CPU Cairo rasterization (#68).
          "window.winome-overview entry.search-entry,"
          "window.winome-overview entry.search-entry:hover,"
          "window.winome-overview entry.search-entry:focus {"
          "  transition: none;"
          "}\n"
          ".winome-ime-label {"
          "  font-size: 0.92em;"
          "  font-weight: 700;"
          "  letter-spacing: 0.2px;"
          "  min-width: 20px;"
          "  padding: 0 2px;"
          "}\n"
          ".quick-settings-popover-card.winome-menu-card {"
          "  border-radius: 20px;"
          "  padding: 0;"
          "}\n"
          ".winome-menu-box {"
          "  padding: 10px;"
          "}\n"
          ".winome-menu-header {"
          "  padding: 4px 10px 8px 10px;"
          "}\n"
          ".winome-menu-header-icon {"
          "  opacity: 0.78;"
          "}\n"
          ".winome-menu-title {"
          "  font-weight: 700;"
          "  font-size: 0.94em;"
          "  color: #ffffff;"
          "}\n"
          ".winome-menu-row {"
          "  background-image: none;"
          "  border-image: none;"
          "  border-style: none;"
          "  background-color: transparent;"
          "  color: #ffffff;"
          "  border-radius: 10px;"
          "  padding: 7px 10px;"
          "  min-height: 34px;"
          "  font-weight: 500;"
          "  transition-property: background-color, color;"
          "  transition-duration: 120ms;"
          "}\n"
          ".winome-menu-row:hover {"
          "  background-color: rgba(255, 255, 255, 0.11);"
          "}\n"
          ".winome-menu-row:active {"
          "  background-color: rgba(255, 255, 255, 0.17);"
          "}\n"
          ".winome-menu-row.active {"
          "  background-color: rgba(255, 255, 255, 0.08);"
          "  font-weight: 700;"
          "}\n"
          ".winome-menu-row-icon {"
          "  opacity: 0.88;"
          "}\n"
          ".winome-ime-code-badge,"
          ".winome-key-badge {"
          "  background-color: rgba(255, 255, 255, 0.12);"
          "  color: rgba(255, 255, 255, 0.85);"
          "  border-radius: 6px;"
          "  padding: 1px 6px;"
          "  font-size: 0.78em;"
          "  font-weight: 700;"
          "}\n"
          ".winome-menu-sep {"
          "  background-color: rgba(255, 255, 255, 0.10);"
          "  min-height: 1px;"
          "  margin: 5px 8px;"
          "}\n"
          ".message-notification-group {"
          "  margin-top: 2px;"
          "  margin-bottom: 4px;"
          "}\n"
          ".message-group-header {"
          "  margin: 2px 0 0 0;"
          "}\n"
          "button.message-group-toggle,"
          "button.message-group-clear {"
          "  background-image: none;"
          "  border-image: none;"
          "  border-style: none;"
          "  box-shadow: none;"
          "  background-color: transparent;"
          "  color: rgba(255, 255, 255, 0.88);"
          "  border-radius: 8px;"
          "  min-height: 26px;"
          "  padding: 3px 8px;"
          "  transition-property: background-color, color;"
          "  transition-duration: 120ms;"
          "}\n"
          "button.message-group-clear {"
          "  color: rgba(255, 255, 255, 0.70);"
          "  font-size: 0.86em;"
          "  font-weight: 600;"
          "}\n"
          "button.message-group-toggle:hover,"
          "button.message-group-clear:hover {"
          "  background-color: rgba(255, 255, 255, 0.10);"
          "  color: #ffffff;"
          "}\n"
          "button.message-group-toggle:active,"
          "button.message-group-clear:active {"
          "  background-color: rgba(255, 255, 255, 0.16);"
          "}\n"
          ".message-group-chevron {"
          "  opacity: 0.80;"
          "}\n"
          ".message-group-title {"
          "  font-weight: 700;"
          "  font-size: 0.90em;"
          "}\n"
          ".message-group-count {"
          "  background-color: rgba(255, 255, 255, 0.14);"
          "  color: rgba(255, 255, 255, 0.90);"
          "  border-radius: 999px;"
          "  padding: 1px 7px;"
          "  min-height: 16px;"
          "  font-size: 0.78em;"
          "  font-weight: 700;"
          "}\n"
          ".message.message-stack-top {"
          "  margin-bottom: 0;"
          "}\n"
          "button.message-stack-peek {"
          "  background-image: none;"
          "  border-image: none;"
          "  box-shadow: none;"
          "  background-color: rgba(255, 255, 255, 0.05);"
          "  border: 1px solid rgba(255, 255, 255, 0.07);"
          "  border-top-style: none;"
          "  color: rgba(255, 255, 255, 0.76);"
          "  border-radius: 0 0 11px 11px;"
          "  margin: 0 10px 2px 10px;"
          "  padding: 4px 10px;"
          "  min-height: 24px;"
          "  font-size: 0.84em;"
          "  font-weight: 600;"
          "  transition-property: background-color, color;"
          "  transition-duration: 120ms;"
          "}\n"
          "button.message-stack-peek:hover {"
          "  background-color: rgba(255, 255, 255, 0.11);"
          "  color: #ffffff;"
          "}\n"
          "button.message-stack-peek:active {"
          "  background-color: rgba(255, 255, 255, 0.16);"
          "}\n"
          "button.bg-app-force-kill-btn {"
          "  background-color: rgba(224, 27, 36, 0.26);"
          "  border: 1px solid rgba(255, 107, 107, 0.78);"
          "  color: #ff6b6b;"
          "}\n"
          "button.bg-app-force-kill-btn:hover {"
          "  background-color: rgba(224, 27, 36, 0.44);"
          "  border-color: rgba(255, 138, 138, 0.94);"
          "  color: #ffffff;"
          "}\n"
          "button.bg-app-force-kill-btn:active {"
          "  background-color: #e01b24;"
          "  border-color: #ff8a8a;"
          "  color: #ffffff;"
          "}\n"
          "#panel .panel-button.tray-attention {"
          "  background-color: rgba(245, 166, 35, 0.30);"
          "  background-clip: padding-box;"
          "  box-shadow: inset 0 0 0 1px rgba(255, 196, 77, 0.85);"
          "  color: #ffd166;"
          "}\n"
          "#panel .panel-button.tray-attention:hover {"
          "  background-color: rgba(245, 166, 35, 0.44);"
          "}\n"
          "button.tray-app-tile.tray-attention {"
          "  background-color: rgba(245, 166, 35, 0.24);"
          "  border: 1px solid rgba(255, 196, 77, 0.85);"
          "}\n"
          "button.tray-app-tile.tray-attention:hover {"
          "  background-color: rgba(245, 166, 35, 0.36);"
          "}\n"
          ".background-app-item.tray-attention {"
          "  background-color: rgba(245, 166, 35, 0.22);"
          "  border: 1px solid rgba(255, 196, 77, 0.78);"
          "}\n");
      gtk_style_context_add_provider_for_display (
          display,
          GTK_STYLE_PROVIDER (s_badge_css),
          GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    }
  }

  if (g_dynamic_theme_provider == nullptr) {
    g_dynamic_theme_provider = gtk_css_provider_new ();
    winome_shell_sync_dynamic_theme ();
    gtk_style_context_add_provider_for_display (
      display,
      GTK_STYLE_PROVIDER (g_dynamic_theme_provider),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 2);
  }

  if (g_dev_css_provider == nullptr) {
    g_dev_css_provider = gtk_css_provider_new ();
    load_optional_dev_css (g_dev_css_provider);
    gtk_style_context_add_provider_for_display (
      display,
      GTK_STYLE_PROVIDER (g_dev_css_provider),
      GTK_STYLE_PROVIDER_PRIORITY_USER);
  }
}

bool
winome_shell_reload_theme (void)
{
  if (g_theme_provider != nullptr) {
    gtk_css_provider_load_from_resource (g_theme_provider,
                                         "/org/winome/theme/gnome-shell-gtk4.css");
  }
  winome_shell_sync_dynamic_theme ();
  if (g_dev_css_provider != nullptr)
    load_optional_dev_css (g_dev_css_provider);
  bool st_ok = true;
  if (winome::StEngine *eng = winome::StEngine::get ())
    st_ok = eng->load_stylesheet_resource ("resource:///org/winome/theme/gnome-shell-dark.css");
  if (g_theme_reload_hook != nullptr)
    g_theme_reload_hook ();
  g_print ("[theme] theme reloaded (st_ok=%d)\n", st_ok ? 1 : 0);
  return st_ok;
}

