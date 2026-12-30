// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Clipped App Grid ControlsManager container (`WinomeAppGridClip`) extracted
// from overview.cpp (Item #65). Hosts the App Grid widget with static (0,0)
// layout allocation, fractional UI scale transform, snapshot-time vertical
// slide, and persistent page-0 texture/Cairo caching for 60fps transitions.

#pragma once

#include <cairo.h>
#include <gtk/gtk.h>

#include <cstdint>

namespace winome {

struct AppGridClipCallbacks {
  bool (*can_capture) (void *owner) = nullptr;
  bool (*owner_unobstructed) (void *owner) = nullptr;
  void (*on_page0_captured) (void *owner) = nullptr;
};

GtkWidget *app_grid_clip_new (GtkWidget *child, void *owner,
                              AppGridClipCallbacks callbacks);
void app_grid_clip_clear_owner (GtkWidget *clip_widget);
void app_grid_clip_set_ui_scale (GtkWidget *clip_widget, double ui_scale);
double app_grid_clip_get_ui_scale (GtkWidget *clip_widget);
void app_grid_clip_set_bounds (GtkWidget *clip_widget, int w, int h);
bool app_grid_clip_capture_page0_now (GtkWidget *clip_widget,
                                      bool check_owner_idle,
                                      bool allow_any_page = false);
cairo_surface_t *app_grid_clip_get_cached_page0_cairo (GtkWidget *clip_widget,
                                                       uint64_t *out_version);
void app_grid_clip_schedule_page0_capture (GtkWidget *clip_widget);
bool app_grid_clip_begin_transition (GtkWidget *clip_widget, double opacity,
                                     double slide_y);
void app_grid_clip_set_transition (GtkWidget *clip_widget, bool active,
                                   double opacity, double slide_y,
                                   bool invalidate_cache = false);
void app_grid_clip_trim_idle_cache (GtkWidget *clip_widget, int64_t max_pixels);

}  // namespace winome
