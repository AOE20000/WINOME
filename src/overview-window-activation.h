// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Robust 6-tier Win32 window activation, foreground focus transfer, and
// post-SW_HIDE verification helpers extracted from overview.cpp (Item #65).

#pragma once

#include <windows.h>

namespace winome {

HWND overview_pending_activate_hwnd (void);
void overview_set_pending_activate_hwnd (HWND hwnd);
void cancel_post_hide_activate_verify (void);

HWND resolve_effective_activate_hwnd (HWND target);
void force_foreground_last_resort (HWND effective,
                                   bool allow_topmost_flip = true);
bool activate_target_window_robust (HWND target, bool suppress_dwm_transition,
                                    HWND *out_effective = nullptr,
                                    bool *out_disabled_dwm_anim = nullptr,
                                    bool allow_topmost_flip = true);
void schedule_post_hide_activate_verify (HWND target, HWND effective);
void restore_and_focus_target_hwnd (HWND target, bool suppress_dwm_transition);
HWND take_pending_activate_for_monitor (HMONITOR monitor, bool force_all);

}  // namespace winome
