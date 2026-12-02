// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// WinEventHook that keeps the native Windows UI hidden when Explorer
// recreates it.

#pragma once

#include <cwchar>

namespace winome {

// Start the WinEventHook on a background thread with its own message loop.
// Keeps the native taskbar / notification center / XAML flyouts hidden when
// Explorer recreates them.
void start_win_event_hook();
void stop_win_event_hook();

// Restore native Windows 11 shell flyout windows (uncloak top-level XAML
// islands / ShellExperienceHost windows and ensure their child Composition /
// InputSite hosts are visible again without flashing the top-level flyout).
// Safe to call on shutdown, emergency crash restore, and watchdog recovery.
void restore_suppressed_shell_windows();

// Pure helper: identifies Explorer XAML Island child host classes whose
// visibility must never be left SW_HIDE after WINOME exits.
inline bool is_xaml_island_child_class(const wchar_t* cls) {
  if (cls == nullptr)
    return false;
  return _wcsicmp(cls, L"Windows.UI.Composition.DesktopWindowContentBridge") == 0 ||
         _wcsicmp(cls, L"Windows.UI.Input.InputSite.WindowClass") == 0;
}

}  // namespace winome
