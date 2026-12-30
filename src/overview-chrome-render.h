// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Stateless Cairo/Pango/StEngine surface renderers for Overview L5 hover
// chrome (window app icon with dropshadow, caption/dash pills, and remote
// monitor workspace badges) extracted from overview.cpp (Item #65 Stage 3).

#pragma once

#include <cairo.h>
#include <gtk/gtk.h>

#include <string>
#include <vector>

namespace winome {

struct RemoteBadgeOverlayItem {
  double x = 0.0;
  double y = 0.0;
  std::string label;
};

cairo_surface_t *render_icon_chrome_surface (GdkTexture *texture, int icon_px,
                                             int pad_px, int scale);
cairo_surface_t *render_window_border_surface (int inner_w_px, int inner_h_px,
                                               int pad_px, int scale,
                                               bool focused);
cairo_surface_t *render_pill_chrome_surface (const char *css_class,
                                             const std::string &text,
                                             int max_w_log, int scale,
                                             int *out_w_px, int *out_h_px);
cairo_surface_t *render_thumb_badges_surface (
    const std::vector<RemoteBadgeOverlayItem> &items, int box_w_log,
    int box_h_log, int scale);

}  // namespace winome
