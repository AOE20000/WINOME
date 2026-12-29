// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "overview-drag-ghost.h"
#include "shell-layer-manager.h"

#include <dwmapi.h>

namespace winome {

namespace {

HWND g_drag_ghost_hwnd = nullptr;
HTHUMBNAIL g_drag_ghost_thumb = nullptr;
HWND g_drag_ghost_target = nullptr;
bool g_drag_ghost_visible = false;
RECT g_drag_ghost_last_rect{};
BYTE g_drag_ghost_last_op = 0;
bool g_drag_ghost_class_reg = false;

LRESULT CALLBACK
drag_ghost_wndproc (HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
  if (msg == WM_NCHITTEST)
    return HTTRANSPARENT;
  if (msg == WM_MOUSEACTIVATE)
    return MA_NOACTIVATE;
  if (msg == WM_ERASEBKGND)
    return 1;
  return DefWindowProcW (hwnd, msg, wp, lp);
}

bool
drag_ghost_ensure_created (void)
{
  if (g_drag_ghost_hwnd != nullptr && IsWindow (g_drag_ghost_hwnd))
    return true;
  if (!g_drag_ghost_class_reg) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof (wc);
    wc.lpfnWndProc = drag_ghost_wndproc;
    wc.hInstance = GetModuleHandleW (nullptr);
    wc.lpszClassName = L"WinomeCrossMonDragGhost";
    if (RegisterClassExW (&wc) != 0 ||
        GetLastError () == ERROR_CLASS_ALREADY_EXISTS) {
      g_drag_ghost_class_reg = true;
    }
  }
  if (!g_drag_ghost_class_reg)
    return false;
  g_drag_ghost_hwnd = CreateWindowExW (
      WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
      L"WinomeCrossMonDragGhost", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
      GetModuleHandleW (nullptr), nullptr);
  if (g_drag_ghost_hwnd != nullptr) {
    BOOL ncr = DWMNCRP_DISABLED;
    DwmSetWindowAttribute (g_drag_ghost_hwnd, DWMWA_NCRENDERING_POLICY, &ncr,
                           sizeof (ncr));
    BOOL no_peek = TRUE;
    DwmSetWindowAttribute (g_drag_ghost_hwnd, DWMWA_EXCLUDED_FROM_PEEK,
                           &no_peek, sizeof (no_peek));
  }
  return g_drag_ghost_hwnd != nullptr;
}

}  // namespace

HWND
drag_ghost_hwnd (void)
{
  return g_drag_ghost_hwnd;
}

void
drag_ghost_hide (void)
{
  if (g_drag_ghost_thumb != nullptr) {
    DwmUnregisterThumbnail (g_drag_ghost_thumb);
    g_drag_ghost_thumb = nullptr;
  }
  g_drag_ghost_target = nullptr;
  if (g_drag_ghost_visible && g_drag_ghost_hwnd != nullptr &&
      IsWindow (g_drag_ghost_hwnd)) {
    ShowWindow (g_drag_ghost_hwnd, SW_HIDE);
  }
  g_drag_ghost_visible = false;
  g_drag_ghost_last_rect = RECT{};
  g_drag_ghost_last_op = 0;
}

bool
drag_ghost_update (HWND target_hwnd, const RECT &screen_rect, BYTE opacity,
                   const RECT *source_rect, bool has_source_rect)
{
  if (target_hwnd == nullptr || !IsWindow (target_hwnd) ||
      screen_rect.right <= screen_rect.left ||
      screen_rect.bottom <= screen_rect.top) {
    drag_ghost_hide ();
    return false;
  }
  if (!drag_ghost_ensure_created ())
    return false;
  if (g_drag_ghost_thumb == nullptr || g_drag_ghost_target != target_hwnd) {
    if (g_drag_ghost_thumb != nullptr) {
      DwmUnregisterThumbnail (g_drag_ghost_thumb);
      g_drag_ghost_thumb = nullptr;
    }
    if (FAILED (DwmRegisterThumbnail (g_drag_ghost_hwnd, target_hwnd,
                                      &g_drag_ghost_thumb)) ||
        g_drag_ghost_thumb == nullptr) {
      g_drag_ghost_target = nullptr;
      return false;
    }
    g_drag_ghost_target = target_hwnd;
  }

  const int w = screen_rect.right - screen_rect.left;
  const int h = screen_rect.bottom - screen_rect.top;
  if (!g_drag_ghost_visible ||
      !EqualRect (&g_drag_ghost_last_rect, &screen_rect)) {
    ShellLayerManager::instance ().place_and_commit (
        g_drag_ghost_hwnd, ShellLayerBand::L1_EmergencyModal, nullptr,
        &screen_rect, /*show_window=*/true, /*activate=*/false,
        shell_layer_sub::kL1DragGhost, /*bump_activation=*/true);
    g_drag_ghost_last_rect = screen_rect;
  }
  DWM_THUMBNAIL_PROPERTIES props{};
  props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_RECTDESTINATION | DWM_TNP_OPACITY |
                  DWM_TNP_SOURCECLIENTAREAONLY;
  props.fVisible = TRUE;
  props.opacity = opacity;
  props.rcDestination = RECT{0, 0, w, h};
  props.fSourceClientAreaOnly = FALSE;
  if (has_source_rect && source_rect != nullptr &&
      source_rect->right > source_rect->left &&
      source_rect->bottom > source_rect->top) {
    props.dwFlags |= DWM_TNP_RECTSOURCE;
    props.rcSource = *source_rect;
  }
  DwmUpdateThumbnailProperties (g_drag_ghost_thumb, &props);
  g_drag_ghost_visible = true;
  g_drag_ghost_last_op = opacity;
  return true;
}

void
drag_ghost_shutdown (void)
{
  drag_ghost_hide ();
  if (g_drag_ghost_hwnd != nullptr) {
    ShellLayerManager::instance ().unregister_window (g_drag_ghost_hwnd);
    if (IsWindow (g_drag_ghost_hwnd))
      DestroyWindow (g_drag_ghost_hwnd);
  }
  g_drag_ghost_hwnd = nullptr;
}

}  // namespace winome
