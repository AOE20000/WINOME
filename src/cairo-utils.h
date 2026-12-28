// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shared Cairo geometry path helpers (header-only).

#pragma once

#include <cairo.h>

#include <algorithm>

namespace winome {

// Adds a rounded-rectangle subpath to @cr (clamping radius to half the shorter
// side). Does not stroke or fill.
inline void cairo_add_rounded_rect(cairo_t* cr,
                                   double x,
                                   double y,
                                   double w,
                                   double h,
                                   double r) {
  if (cr == nullptr || w <= 0.0 || h <= 0.0)
    return;
  constexpr double kPi = 3.14159265358979323846;
  const double radius = std::clamp(r, 0.0, std::min(w, h) * 0.5);
  cairo_new_sub_path(cr);
  if (radius <= 0.01) {
    cairo_rectangle(cr, x, y, w, h);
    return;
  }
  cairo_arc(cr, x + w - radius, y + radius, radius, -kPi * 0.5, 0.0);
  cairo_arc(cr, x + w - radius, y + h - radius, radius, 0.0, kPi * 0.5);
  cairo_arc(cr, x + radius, y + h - radius, radius, kPi * 0.5, kPi);
  cairo_arc(cr, x + radius, y + radius, radius, kPi, kPi * 1.5);
  cairo_close_path(cr);
}

// Variant supporting independent top-left, top-right, bottom-right, bottom-left
// corner radii (useful for popovers or half-rounded panels).
inline void cairo_add_rounded_rect_corners(cairo_t* cr,
                                           double x,
                                           double y,
                                           double w,
                                           double h,
                                           double r_tl,
                                           double r_tr,
                                           double r_br,
                                           double r_bl) {
  if (cr == nullptr || w <= 0.0 || h <= 0.0)
    return;
  constexpr double kPi = 3.14159265358979323846;
  const double cap = std::min(w, h) * 0.5;
  const double tl = std::clamp(r_tl, 0.0, cap);
  const double tr = std::clamp(r_tr, 0.0, cap);
  const double br = std::clamp(r_br, 0.0, cap);
  const double bl = std::clamp(r_bl, 0.0, cap);
  cairo_new_sub_path(cr);
  if (tr > 0.01)
    cairo_arc(cr, x + w - tr, y + tr, tr, -kPi * 0.5, 0.0);
  else
    cairo_move_to(cr, x + w, y);
  if (br > 0.01)
    cairo_arc(cr, x + w - br, y + h - br, br, 0.0, kPi * 0.5);
  else
    cairo_line_to(cr, x + w, y + h);
  if (bl > 0.01)
    cairo_arc(cr, x + bl, y + h - bl, bl, kPi * 0.5, kPi);
  else
    cairo_line_to(cr, x, y + h);
  if (tl > 0.01)
    cairo_arc(cr, x + tl, y + tl, tl, kPi, kPi * 1.5);
  else
    cairo_line_to(cr, x, y);
  cairo_close_path(cr);
}

}  // namespace winome
