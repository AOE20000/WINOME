// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Per-monitor fractional DPI whole-UI scaling, Windows tablet/slate mode
// scaling, and orientation adaptation (#26).
//
// GTK4's Win32 backend only exposes integer surface scale factors (96..191 -> 1,
// 192..287 -> 2), leaving 125% / 150% / 175% / 225% / 250% displays and touch
// tablets underscaled. WinomeUiScaleBin wraps a window's root child and applies
// a GPU-accelerated GskTransform scale equal to the per-monitor residual factor
// (effective_scale / gdk_int_scale) so every font, icon, border, shadow, and
// pointer/touch hit-test scales uniformly and independently on every monitor.

#pragma once

#include <gtk/gtk.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace winome {

// Whole-UI multiplier applied automatically when Windows reports Tablet/Slate
// mode (SM_CONVERTIBLESLATEMODE == 0 on a touch-capable device) and touch
// optimization is enabled.
inline constexpr double kTabletModeScaleMultiplier = 1.20;

struct MonitorUiScale {
  UINT dpi = 96;
  double dpi_scale = 1.0;        // exact Windows scale: clamp(dpi / 96.0, 1..4)
  int gdk_int_scale = 1;         // GTK4 Win32 integer scale: clamp(dpi / 96, 1..4)
  double tablet_mult = 1.0;      // 1.0 desktop, kTabletModeScaleMultiplier tablet
  double effective_scale = 1.0;  // clamp(dpi_scale * tablet_mult * override, 1..4)
  double residual_scale = 1.0;   // effective_scale / gdk_int_scale (1.0 when exact)
};

enum class MonitorOrientation : uint8_t {
  Landscape = 0,
  Portrait = 1,
};

// Pure helper: evaluate whether Windows Tablet/Slate mode whole-UI scaling
// should be active. Windows desktops and non-convertible laptops frequently
// report SM_CONVERTIBLESLATEMODE == 0 even in desktop mode (e.g. when an
// external or virtual touch display is attached), so slate mode requires BOTH
// a touch digitizer AND either explicit Windows Tablet Mode registry state
// (ImmersiveShell\TabletMode == 1) or a hardware auto-rotation sensor
// (GetAutoRotationState without AR_NOSENSOR / AR_NOT_SUPPORTED).
inline bool evaluate_tablet_slate_mode(int convertible_slate_metric,
                                       int digitizer_flags,
                                       bool touch_enabled,
                                       bool reg_tablet_mode = false,
                                       bool has_rotation_sensor = false) {
  constexpr int kTouchDigitizerMask =
      NID_INTEGRATED_TOUCH | NID_EXTERNAL_TOUCH;
  if (!touch_enabled || (digitizer_flags & kTouchDigitizerMask) == 0)
    return false;
  return reg_tablet_mode ||
         (convertible_slate_metric == 0 && has_rotation_sensor);
}

// Pure helper: compute exact per-monitor fractional DPI + tablet whole-UI scale.
// Pass @gdk_scale_hint = 0 to derive GTK4's integer scale from floor(dpi / 96).
inline MonitorUiScale compute_monitor_ui_scale(UINT dpi,
                                               int gdk_scale_hint = 0,
                                               bool tablet_mode = false,
                                               double user_scale_override = 0.0) {
  MonitorUiScale out{};
  out.dpi = (dpi >= 72 && dpi <= 576) ? dpi : 96;
  out.dpi_scale =
      std::clamp(static_cast<double>(out.dpi) / 96.0, 1.0, 4.0);
  out.gdk_int_scale = (gdk_scale_hint > 0)
                          ? std::clamp(gdk_scale_hint, 1, 4)
                          : std::clamp(static_cast<int>(out.dpi / 96), 1, 4);
  out.tablet_mult = tablet_mode ? kTabletModeScaleMultiplier : 1.0;
  const double user_mult =
      (user_scale_override > 0.25 && user_scale_override <= 3.0)
          ? user_scale_override
          : 1.0;
  out.effective_scale =
      std::clamp(out.dpi_scale * out.tablet_mult * user_mult, 1.0, 4.0);
  double resid = out.effective_scale / static_cast<double>(out.gdk_int_scale);
  resid = std::clamp(resid, 0.5, 3.0);
  if (std::fabs(resid - 1.0) < 0.01)
    resid = 1.0;
  out.residual_scale = resid;
  return out;
}

// Pure helper: compute physical panel height in device pixels honoring exact
// fractional DPI and tablet whole-UI scaling (e.g. 32px -> 40px @ 125%,
// 48px @ 150%, 56px @ 175%, 64px @ 200%).
inline int compute_fractional_panel_height_px(int logical_height,
                                              const MonitorUiScale& s) {
  const int base = (logical_height > 0) ? logical_height : 32;
  return std::max(16, static_cast<int>(std::lround(base * s.effective_scale)));
}

// Pure helper: compute GTK4 Win32 logical window size for a fullscreen monitor
// rect. GTK4 Win32 derives its integer surface scale via floor(dpi / 96)
// (1 at 125%/150%/175%, 2 at 200%) — never round(dpi / 96), which would halve
// the window into a top-left quadrant on 150% DPI monitors.
inline void compute_fullscreen_gtk_logical_size(const RECT& mon_rect,
                                                UINT dpi,
                                                int gdk_scale_hint,
                                                int* out_log_w,
                                                int* out_log_h) {
  const MonitorUiScale s = compute_monitor_ui_scale(dpi, gdk_scale_hint, false);
  const int phys_w = std::max<int>(mon_rect.right - mon_rect.left, 1);
  const int phys_h = std::max<int>(mon_rect.bottom - mon_rect.top, 1);
  if (out_log_w != nullptr)
    *out_log_w = std::max<int>((phys_w + s.gdk_int_scale - 1) / s.gdk_int_scale, 1);
  if (out_log_h != nullptr)
    *out_log_h = std::max<int>((phys_h + s.gdk_int_scale - 1) / s.gdk_int_scale, 1);
}

// Pure helper: classify monitor orientation for portrait/landscape adaptation.
inline MonitorOrientation classify_monitor_orientation(const RECT& mon_rect) {
  const LONG w = mon_rect.right - mon_rect.left;
  const LONG h = mon_rect.bottom - mon_rect.top;
  return (h > w && w > 0) ? MonitorOrientation::Portrait
                          : MonitorOrientation::Landscape;
}

// Pure helper: clamp a scaled popover's physical pixel dimensions so it never
// overflows narrow portrait tablets or high-DPI fractional displays.
inline void clamp_popover_size_to_monitor(int want_w_px,
                                          int want_h_px,
                                          const RECT& mon_rect,
                                          int panel_h_px,
                                          int screen_gap_px,
                                          int* out_w_px,
                                          int* out_h_px) {
  const int gap = std::max(0, screen_gap_px);
  const int mon_w = std::max<int>(mon_rect.right - mon_rect.left, 200);
  const int mon_h = std::max<int>(mon_rect.bottom - mon_rect.top, 200);
  const int max_w = std::max(160, mon_w - 2 * gap);
  const int max_h = std::max(160, mon_h - std::max(0, panel_h_px) - 2 * gap);
  if (out_w_px != nullptr)
    *out_w_px = std::clamp(std::max(1, want_w_px), 1, max_w);
  if (out_h_px != nullptr)
    *out_h_px = std::clamp(std::max(1, want_h_px), 1, max_h);
}

// Query live Windows tablet/slate mode status (cached; refreshed on
// WM_SETTINGCHANGE "ConvertibleSlateMode" and WM_DISPLAYCHANGE).
bool ui_scale_is_tablet_mode();
// Re-probe SM_CONVERTIBLESLATEMODE + SM_DIGITIZER. Returns true if state changed.
bool ui_scale_refresh_tablet_mode();

// Resolve live MonitorUiScale for @mon (falling back to primary monitor).
MonitorUiScale ui_scale_for_monitor(HMONITOR mon, int gdk_scale_hint = 0);

// Resolve live MonitorUiScale for the monitor currently hosting @widget.
MonitorUiScale ui_scale_for_widget(GtkWidget* widget);

// Custom GTK4 whole-UI scaling container applying a uniform GPU GskTransform
// scale to its child (scaling rendering, measurement, bounds, and touch/mouse
// hit-testing in unison with zero per-component CSS distortion).
GType winome_ui_scale_bin_get_type();
GtkWidget* winome_ui_scale_bin_new(GtkWidget* child = nullptr);
void winome_ui_scale_bin_set_child(GtkWidget* bin, GtkWidget* child);
GtkWidget* winome_ui_scale_bin_get_child(GtkWidget* bin);
void winome_ui_scale_bin_set_scale(GtkWidget* bin, double scale);
double winome_ui_scale_bin_get_scale(GtkWidget* bin);
// Sync @bin's scale to the residual fractional/tablet scale of @mon.
// Returns the applied residual scale.
double winome_ui_scale_bin_sync_for_monitor(GtkWidget* bin, HMONITOR mon);

// Pin @bin to always follow the Windows OS primary monitor (e.g. primary top
// bar), preventing transient DPI leakage if a hot-unplug relocates windows.
void winome_ui_scale_bin_set_track_primary(GtkWidget* bin, bool track_primary);

// Register an optional notification callback invoked whenever @bin's applied
// residual scale actually changes (via notify::scale-factor, WM_DPICHANGED, or
// topology convergence).
void winome_ui_scale_bin_set_change_callback(
    GtkWidget* bin,
    void (*cb)(GtkWidget* bin, double new_scale, gpointer user_data),
    gpointer user_data);

// Re-synchronize every live WinomeUiScaleBin (including hidden Overview views
// and closed popovers) against its current monitor's live DPI and tablet mode.
// Returns true if at least one live container changed scale.
bool ui_scale_sync_all_live_bins();

}  // namespace winome
