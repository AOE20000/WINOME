// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-injection opt-in window frame unification via documented Win32
// DwmSetWindowAttribute calls (dark titlebars & rounded corners on Windows 11).

#pragma once

#include <windows.h>

#include <string>

namespace winome {

// Pure filter tested independently of live HWND handles: returns TRUE only for
// external standard top-level application windows eligible for DWM theming.
bool should_apply_dwm_theming_to_hwnd_info(const wchar_t* class_name,
                                           LONG_PTR style,
                                           LONG_PTR ex_style,
                                           bool visible,
                                           bool is_own_process);

// Pure policy helper: resolves whether external window titlebars should be set
// to immersive dark mode given config.unify_dark_titlebars, shell_theme_mode
// ("dark" | "light" | "auto"), and Windows' AppsUseLightTheme registry flag.
bool resolve_window_theming_dark_mode(bool unify_dark_titlebars,
                                      const std::string& shell_theme_mode,
                                      bool system_apps_light);

// Starts listening to config changes and (when enabled) foreground/show events.
void window_theming_init();

// Unhooks WinEvent hooks and detaches listeners cleanly.
void window_theming_shutdown();

// Forces an immediate re-evaluation against top-level windows.
// When @force_reapply is true, previously tracked flags are cleared so DWM
// attributes are re-asserted after external theme/ImmersiveColorSet changes.
void window_theming_sync_all(bool force_reapply = false);

}  // namespace winome
