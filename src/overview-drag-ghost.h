// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Floating cross-monitor DWM live-thumbnail drag ghost extracted from
// overview.cpp (Item #65 Stage 3).

#pragma once

#include <windows.h>

namespace winome {

HWND drag_ghost_hwnd (void);
void drag_ghost_hide (void);
bool drag_ghost_update (HWND target_hwnd, const RECT &screen_rect, BYTE opacity,
                        const RECT *source_rect, bool has_source_rect);
void drag_ghost_shutdown (void);

}  // namespace winome
