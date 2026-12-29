// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "overview-window-activation.h"
#include "fullscreen-watcher.h"
#include "overview.h"
#include "overview-native-popups.h"
#include "overview-trigger.h"

#include <dwmapi.h>
#include <glib.h>

namespace winome {

namespace {

HWND g_pending_activate_hwnd = nullptr;
guint g_post_hide_activate_verify_timer = 0;
HWND g_post_hide_activate_target = nullptr;
HWND g_post_hide_activate_effective = nullptr;
HWND g_post_hide_activate_fg_snapshot = nullptr;

bool
is_hwnd_cloaked (HWND hwnd)
{
  DWORD cloaked = 0;
  return SUCCEEDED (DwmGetWindowAttribute (hwnd, DWMWA_CLOAKED, &cloaked,
                                           sizeof (cloaked))) &&
         cloaked != 0;
}

gboolean
post_hide_activate_verify_cb (gpointer user_data G_GNUC_UNUSED)
{
  g_post_hide_activate_verify_timer = 0;
  HWND target = g_post_hide_activate_target;
  HWND effective = g_post_hide_activate_effective;
  HWND fg_snapshot = g_post_hide_activate_fg_snapshot;
  g_post_hide_activate_target = nullptr;
  g_post_hide_activate_effective = nullptr;
  g_post_hide_activate_fg_snapshot = nullptr;

  if (overview_active () || target == nullptr || !IsWindow (target))
    return G_SOURCE_REMOVE;

  HWND cur_fg = GetForegroundWindow ();
  if (cur_fg == target || (effective != nullptr && cur_fg == effective))
    return G_SOURCE_REMOVE;

  // Only retry if foreground did not move to a brand-new user-chosen window
  // after Overview hid (still stuck on the pre-switch window, null, or our own
  // process).
  DWORD cur_pid = 0;
  if (cur_fg != nullptr)
    GetWindowThreadProcessId (cur_fg, &cur_pid);
  if (cur_fg == fg_snapshot || cur_fg == nullptr ||
      cur_pid == GetCurrentProcessId ()) {
    const bool ok = activate_target_window_robust (target, false);
    g_print ("[ov-activate] post-hide retry target=%p ok=%d fg=%p\n",
             static_cast<void *> (target), ok ? 1 : 0,
             static_cast<void *> (GetForegroundWindow ()));
  }
  return G_SOURCE_REMOVE;
}

}  // namespace

HWND
overview_pending_activate_hwnd (void)
{
  return g_pending_activate_hwnd;
}

void
overview_set_pending_activate_hwnd (HWND hwnd)
{
  g_pending_activate_hwnd = hwnd;
}

void
cancel_post_hide_activate_verify (void)
{
  if (g_post_hide_activate_verify_timer != 0) {
    g_source_remove (g_post_hide_activate_verify_timer);
    g_post_hide_activate_verify_timer = 0;
  }
  g_post_hide_activate_target = nullptr;
  g_post_hide_activate_effective = nullptr;
  g_post_hide_activate_fg_snapshot = nullptr;
}

HWND
resolve_effective_activate_hwnd (HWND target)
{
  if (target == nullptr || !IsWindow (target))
    return nullptr;
  HWND popup = GetLastActivePopup (target);
  if (popup != nullptr && popup != target && IsWindow (popup) &&
      IsWindowVisible (popup) && IsWindowEnabled (popup)) {
    return popup;
  }
  return target;
}

// Last-resort foreground transfer used when a (possibly stale) AppContainer
// CoreWindow (Start/Search/etc., class Windows.UI.Core.CoreWindow) keeps the
// foreground and every softer tier was rejected. Diagnostics showed fg stuck on
// such a window so that every Overview window switch failed to activate the
// chosen window. Zeroes the foreground lock timeout WITHOUT broadcasting
// WM_SETTINGCHANGE (SPIF_SENDCHANGE caused DWM/wallpaper64/GTK stalls & black
// flashes), dislodges hidden/cloaked CoreWindows, and re-issues activation.
void
force_foreground_last_resort (HWND effective, bool allow_topmost_flip)
{
  if (effective == nullptr || !IsWindow (effective))
    return;
  HWND fg = GetForegroundWindow ();
  if (fg == effective)
    return;

  // Never pass SPIF_SENDCHANGE here: broadcasting WM_SETTINGCHANGE mid-Overview
  // synchronously stalls DWM / wallpaper engines / GTK4 and flashes black.
  DWORD old_timeout = 0;
  const bool have_old =
      SystemParametersInfoW (SPI_GETFOREGROUNDLOCKTIMEOUT, 0, &old_timeout, 0) !=
      FALSE;
  if (have_old && old_timeout != 0) {
    SystemParametersInfoW (SPI_SETFOREGROUNDLOCKTIMEOUT, 0, (PVOID) 0, 0);
  }

  // If foreground is a stale hidden/cloaked UWP CoreWindow (e.g. Shell/Start
  // flyout), send a single bypassed Escape pulse to ask the UWP host to yield
  // foreground before attempting Win32 transfer.
  if (fg != nullptr && is_uwp_or_shell_focus_window (fg) &&
      (!IsWindowVisible (fg) || is_hwnd_cloaked (fg))) {
    send_synthetic_escape_bypassing_hook ();
  }

  DWORD cur_tid = GetCurrentThreadId ();
  DWORD fg_tid = 0;
  bool attached_fg = false;
  if (fg != nullptr && IsWindow (fg) && !IsHungAppWindow (fg)) {
    fg_tid = GetWindowThreadProcessId (fg, nullptr);
    if (fg_tid != 0 && fg_tid != cur_tid)
      attached_fg = AttachThreadInput (cur_tid, fg_tid, TRUE) != FALSE;
  }
  DWORD tgt_tid = GetWindowThreadProcessId (effective, nullptr);
  bool attached_tgt = false;
  if (tgt_tid != 0 && tgt_tid != cur_tid && tgt_tid != fg_tid &&
      !IsHungAppWindow (effective))
    attached_tgt = AttachThreadInput (cur_tid, tgt_tid, TRUE) != FALSE;

  AllowSetForegroundWindow (ASFW_ANY);
  if (IsIconic (effective))
    ShowWindow (effective, SW_RESTORE);
  BringWindowToTop (effective);
  SetForegroundWindow (effective);
  if (GetForegroundWindow () != effective) {
    SwitchToThisWindow (effective, TRUE);
    SetForegroundWindow (effective);
  }
  if (GetForegroundWindow () != effective && allow_topmost_flip) {
    // Topmost flip forces the z-order/activation path to re-evaluate (only
    // safe when Overview is no longer covering the screen or effective itself
    // is already topmost).
    const bool was_topmost =
        (GetWindowLongPtrW (effective, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    UINT f = SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER;
    SetWindowPos (effective, HWND_TOPMOST, 0, 0, 0, 0, f);
    if (!was_topmost)
      SetWindowPos (effective, HWND_NOTOPMOST, 0, 0, 0, 0, f);
    SetForegroundWindow (effective);
    SetActiveWindow (effective);
  }

  if (attached_tgt)
    AttachThreadInput (cur_tid, tgt_tid, FALSE);
  if (attached_fg)
    AttachThreadInput (cur_tid, fg_tid, FALSE);
  if (have_old && old_timeout != 0) {
    SystemParametersInfoW (SPI_SETFOREGROUNDLOCKTIMEOUT, 0,
                           (PVOID) (UINT_PTR) old_timeout, 0);
  }
}

// Robustly restore, raise, and transfer Win32 foreground focus to an external
// target window (handling modal popups, non-foreground process lock, UWP /
// AppContainer windows, and multi-monitor focus transitions without ever
// blocking on hung or fullscreen processes).
bool
activate_target_window_robust (HWND target, bool suppress_dwm_transition,
                               HWND *out_effective,
                               bool *out_disabled_dwm_anim,
                               bool allow_topmost_flip)
{
  if (out_effective != nullptr)
    *out_effective = nullptr;
  if (out_disabled_dwm_anim != nullptr)
    *out_disabled_dwm_anim = false;
  if (target == nullptr || !IsWindow (target))
    return false;

  const bool was_iconic = (IsIconic (target) != FALSE);
  bool disabled_dwm_anim = false;
  if (was_iconic && suppress_dwm_transition) {
    BOOL force_disable = TRUE;
    disabled_dwm_anim = SUCCEEDED (DwmSetWindowAttribute (
        target, DWMWA_TRANSITIONS_FORCEDISABLED, &force_disable,
        sizeof (force_disable)));
    if (out_disabled_dwm_anim != nullptr)
      *out_disabled_dwm_anim = disabled_dwm_anim;
  }
  if (was_iconic) {
    if (IsHungAppWindow (target))
      ShowWindowAsync (target, SW_RESTORE);
    else
      ShowWindow (target, SW_RESTORE);
  }

  HWND effective = resolve_effective_activate_hwnd (target);
  if (out_effective != nullptr)
    *out_effective = effective;

  if ((GetWindowLongPtrW (target, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
    UINT swp_flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                     SWP_NOOWNERZORDER;
    if (IsHungAppWindow (target))
      swp_flags |= SWP_ASYNCWINDOWPOS;
    SetWindowPos (target, HWND_TOP, 0, 0, 0, 0, swp_flags);
  }
  if (effective != target &&
      (GetWindowLongPtrW (effective, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
    UINT swp_flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                     SWP_NOOWNERZORDER;
    if (IsHungAppWindow (effective))
      swp_flags |= SWP_ASYNCWINDOWPOS;
    SetWindowPos (effective, HWND_TOP, 0, 0, 0, 0, swp_flags);
  }

  auto is_activated = [&] () -> bool {
    HWND fg = GetForegroundWindow ();
    return fg != nullptr && (fg == effective || fg == target);
  };

  if (!is_activated ()) {
    // Tier 1: Direct foreground transfer (succeeds when winome owns FG lock).
    AllowSetForegroundWindow (ASFW_ANY);
    SetForegroundWindow (effective);
  }
  if (!is_activated ()) {
    // Tier 2: Zero-block synthetic VK=0xFF foreground lock release.
    INPUT unlock_pair[2] = {};
    unlock_pair[0].type = INPUT_KEYBOARD;
    unlock_pair[0].ki.wVk = 0xFF;
    unlock_pair[0].ki.dwExtraInfo = 0x574E4F31;
    unlock_pair[1].type = INPUT_KEYBOARD;
    unlock_pair[1].ki.wVk = 0xFF;
    unlock_pair[1].ki.dwExtraInfo = 0x574E4F31;
    unlock_pair[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput (2, unlock_pair, sizeof (INPUT));
    AllowSetForegroundWindow (ASFW_ANY);
    BringWindowToTop (effective);
    SetForegroundWindow (effective);
  }
  if (!is_activated ()) {
    // Tier 3: Safe AttachThreadInput against responsive non-UWP/non-fullscreen
    // foreground thread.
    HWND fg = GetForegroundWindow ();
    if (fg != nullptr && IsWindow (fg) && !IsHungAppWindow (fg) &&
        !is_uwp_or_shell_focus_window (fg) &&
        !winome::is_fullscreen_target_window (fg)) {
      DWORD fg_tid = GetWindowThreadProcessId (fg, nullptr);
      DWORD cur_tid = GetCurrentThreadId ();
      if (fg_tid != 0 && fg_tid != cur_tid &&
          AttachThreadInput (cur_tid, fg_tid, TRUE)) {
        BringWindowToTop (effective);
        SetForegroundWindow (effective);
        AttachThreadInput (cur_tid, fg_tid, FALSE);
      }
    }
  }
  if (!is_activated ()) {
    // Tier 4: SwitchToThisWindow (Win32 Alt+Tab path, also handles UWP/tray/
    // elevated transitions where SetForegroundWindow is throttled).
    SwitchToThisWindow (effective, TRUE);
    if (!is_activated ()) {
      AllowSetForegroundWindow (ASFW_ANY);
      SetForegroundWindow (effective);
    }
  }
  if (!is_activated () &&
      is_uwp_or_shell_focus_window (GetForegroundWindow ())) {
    // Tier 5: Synthetic VK_MENU pulse to release AppContainer / CoreWindow lock.
    INPUT alt_pair[2] = {};
    alt_pair[0].type = INPUT_KEYBOARD;
    alt_pair[0].ki.wVk = VK_MENU;
    alt_pair[0].ki.dwExtraInfo = 0x574E4F31;
    alt_pair[1].type = INPUT_KEYBOARD;
    alt_pair[1].ki.wVk = VK_MENU;
    alt_pair[1].ki.dwExtraInfo = 0x574E4F31;
    alt_pair[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput (2, alt_pair, sizeof (INPUT));
    AllowSetForegroundWindow (ASFW_ANY);
    BringWindowToTop (effective);
    SetForegroundWindow (effective);
  }
  if (!is_activated ()) {
    // Tier 6: foreground lock override (stale CoreWindow holding foreground).
    force_foreground_last_resort (effective, allow_topmost_flip);
  }

  return is_activated ();
}

void
schedule_post_hide_activate_verify (HWND target, HWND effective)
{
  cancel_post_hide_activate_verify ();
  if (target == nullptr || !IsWindow (target))
    return;
  g_post_hide_activate_target = target;
  g_post_hide_activate_effective = effective;
  g_post_hide_activate_fg_snapshot = GetForegroundWindow ();
  g_post_hide_activate_verify_timer =
      g_timeout_add (65, post_hide_activate_verify_cb, nullptr);
}

void
restore_and_focus_target_hwnd (HWND target, bool suppress_dwm_transition)
{
  if (target == nullptr || !IsWindow (target))
    return;
  winome::prehide_panel_for_fullscreen_target (target);
  bool disabled_dwm_anim = false;
  HWND effective = nullptr;
  const bool ok = activate_target_window_robust (
      target, suppress_dwm_transition, &effective, &disabled_dwm_anim);
  if (disabled_dwm_anim && IsWindow (target)) {
    BOOL restore_anim = FALSE;
    DwmSetWindowAttribute (target, DWMWA_TRANSITIONS_FORCEDISABLED,
                           &restore_anim, sizeof (restore_anim));
  }
  if (!ok)
    schedule_post_hide_activate_verify (target, effective);
}

HWND
take_pending_activate_for_monitor (HMONITOR monitor, bool force_all)
{
  HWND target = g_pending_activate_hwnd;
  if (target == nullptr)
    return nullptr;
  if (!IsWindow (target)) {
    g_pending_activate_hwnd = nullptr;
    return nullptr;
  }
  if (!force_all && monitor != nullptr &&
      MonitorFromWindow (target, MONITOR_DEFAULTTONEAREST) != monitor) {
    return nullptr;
  }
  g_pending_activate_hwnd = nullptr;
  return target;
}

}  // namespace winome
