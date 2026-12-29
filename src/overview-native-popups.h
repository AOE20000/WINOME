// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Win11 native Task View, edge shell popup (Start / Search / Widgets / Action
// Center), and Touch Keyboard (TabTip / TextInputHost) classification,
// suppression, and invocation helpers extracted from overview.cpp (Item #65).

#pragma once

#include <glib.h>
#include <windows.h>

#include <string>

namespace winome {

void overview_native_popups_set_reclaim_focus_cb (void (*cb) (void));
void overview_native_popups_shutdown (void);

std::string hwnd_class_utf8_diag (HWND hwnd);
std::string hwnd_process_basename_diag (HWND hwnd);
bool is_uwp_or_shell_focus_window (HWND hwnd);

bool is_touch_keyboard_hwnd (HWND hwnd);
bool is_touch_keyboard_visible_now (void);
bool is_native_task_view_hwnd (HWND hwnd);
bool is_native_edge_popup_hwnd (HWND hwnd);

bool is_native_taskview_suppression_active (gint64 now_us);
bool is_native_edge_suppression_active (gint64 now_us);

void dismiss_native_task_view_if_visible (void);
void dismiss_native_edge_popups_if_visible (void);
void arm_native_taskview_suppression (gint64 duration_ms);
void arm_native_edge_popup_suppression (gint64 duration_ms);
void invoke_native_touch_keyboard_best_effort (void);

}  // namespace winome
