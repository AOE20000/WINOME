// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Geometry and look mirror workspaceThumbnail.js ThumbnailsBox:
//   .workspace-thumbnails { spacing: 6px; padding: 6px }
//   .workspace-thumbnails .workspace-thumbnail { background-color: #46464e;
//                                                 border-radius: 4px }
//   .workspace-thumbnail-indicator { border: 3px solid -st-accent-color;
//                                     border-radius: 8px }
// The vScale/hScale pill sizing follows vfunc_allocate; the indicator is
// allocated around the active thumbnail inflated by its border widths, so
// the 3px frame lands outside the pill exactly like upstream.

#include "overview-thumbs.h"
#include "overview-layout.h"
#include "perf-metrics.h"
#include "shell-theme.h"
#include "st-engine.h"

#include <algorithm>
#include <cmath>
#include <new>
#include <vector>

namespace winome {

namespace {

// upstream MAX_THUMBNAIL_SCALE (also enforced by the caller's box_h).
constexpr double kMaxThumbnailScale = 0.08;
constexpr double kSpacingFallback = 12.0;   // .workspace-thumbnails spacing
constexpr double kPaddingFallback = 6.0;    // .workspace-thumbnails padding
constexpr double kThumbRadiusFallback = 6.0;
// .workspace-thumbnail-indicator: border shorthand values are not directly
// queryable through the St engine; the accent color matches the fixed
// -st-accent-color default used elsewhere in WINOME.
constexpr double kIndicatorWidthFallback = 3.0;
constexpr double kIndicatorRadiusFallback = 9.0;

struct ThumbRect {
  double x, y, w, h;
};

struct WinomeThumbs {
  GtkWidget parent_instance;

  std::vector<ThumbRect> pills;
  bool has_add_pill = false;
  ThumbRect add_pill{};
  std::vector<RemoteMonitorThumbTarget> remote_targets;
  std::vector<ThumbRect> remote_pills;
  double remote_expand = 0.0;       // 0..1 smooth expand/collapse animation
  double remote_expand_from = 0.0;
  double remote_expand_to = 0.0;
  gint64 remote_anim_start_us = 0;
  guint remote_anim_source = 0;
  int remote_drop_target = -1;
  bool can_manage = false;
  int active = -1;
  int hover_index = -1;     // 0..pills.size()-1, or pills.size() for '+'
  bool hover_close = false; // cursor inside top-right close badge
  int drop_target = -1;     // -1 none, 0..pills.size()-1, or pills.size() for '+'
  int insert_drop_slot = -1;  // -1 none, 0..pills.size() = insert new ws before pill
  double scale = 0;         // pill px per porthole px

  // Continuous indicator position (workspacesView.js _scrollAdjustment.value
  // while a workspace switch animates): -1 = snap to `active`.
  double indicator_value = -1.0;

  // GPU transform during WINDOW_PICKER <-> APP_GRID (overviewControls.js
  // _getThumbnailsBoxParams: pivot (0.5, 0.5), scale 1->0.5, ty 0->h/2).
  double anim_scale = 1.0;
  double anim_translate_y = 0.0;
  double panel_top_ratio = 0.0;
  double avail_w = 0.0;

  GdkTexture *wallpaper = nullptr;
  std::vector<GdkTexture *> pill_wallpapers;
  std::vector<uint32_t> pill_colors;
  bool live_dwm_active = false;

  double spacing = kSpacingFallback;
  double padding = kPaddingFallback;
  double thumb_radius = kThumbRadiusFallback;
  double indicator_width = kIndicatorWidthFallback;
  double indicator_radius = kIndicatorRadiusFallback;
  GdkRGBA pill_color;
  GdkRGBA indicator_color;
  bool theme_resolved = false;

  void (*click_cb) (int index, void *data) = nullptr;
  void *click_data = nullptr;
  void (*add_cb) (void *data) = nullptr;
  void (*remove_cb) (int index, void *data) = nullptr;
  void *manage_data = nullptr;
  void (*size_changed_cb) (void *data) = nullptr;
  void *size_changed_data = nullptr;
};

struct WinomeThumbsClass {
  GtkWidgetClass parent_class;
};

#define WINOME_THUMBS(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST ((obj), winome_thumbs_get_type (), WinomeThumbs))

G_DEFINE_TYPE (WinomeThumbs, winome_thumbs, GTK_TYPE_WIDGET)

// --- theme lookups (StEngine, with compiled-CSS fallbacks) -------------------

static void
resolve_theme (WinomeThumbs *self)
{
  if (self->theme_resolved)
    return;
  self->theme_resolved = true;

  self->pill_color = (GdkRGBA){0.275f, 0.275f, 0.306f, 1.0f};  // #46464e
  self->indicator_color = (GdkRGBA){0.208f, 0.518f, 0.894f, 1.0f};  // #3584e4

  StEngine *engine = StEngine::get ();
  if (engine == nullptr)
    return;

  StEngine::Node box (*engine, nullptr, "", "workspace-thumbnails", "");
  double v = 0;
  if (box.lookup_length ("spacing", &v) && v > 0)
    self->spacing = std::max (v, 10.0);
  if (box.lookup_length ("padding", &v) && v >= 0)
    self->padding = std::max (v, 6.0);

  StEngine::Node thumb (*engine, &box, "", "workspace-thumbnail", "");
  std::string color;
  if (thumb.lookup_color ("background-color", &color))
    gdk_rgba_parse (&self->pill_color, color.c_str ());
  if (thumb.lookup_length ("border-radius", &v) && v > 0)
    self->thumb_radius = std::max (v, 5.0);
}

// --- snapshot ------------------------------------------------------------------

static void
winome_thumbs_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  WinomeThumbs *self = WINOME_THUMBS (widget);
  resolve_theme (self);

  if (self->pills.empty ())
    return;

  const bool has_transform =
      (std::abs (self->anim_scale - 1.0) > 0.002 ||
       std::abs (self->anim_translate_y) > 0.25);
  if (has_transform) {
    const float cx = static_cast<float> (gtk_widget_get_width (widget)) * 0.5f;
    const float cy = static_cast<float> (gtk_widget_get_height (widget)) * 0.5f;
    const float sc = static_cast<float> (std::clamp (self->anim_scale, 0.05, 2.0));
    graphene_point_t p_to =
        GRAPHENE_POINT_INIT (cx, cy + static_cast<float> (self->anim_translate_y));
    graphene_point_t p_back = GRAPHENE_POINT_INIT (-cx, -cy);
    gtk_snapshot_save (snapshot);
    gtk_snapshot_translate (snapshot, &p_to);
    gtk_snapshot_scale (snapshot, sc, sc);
    gtk_snapshot_translate (snapshot, &p_back);
  }

  // .workspace-thumbnail pills: the wallpaper drawn cover-style inside a
  // rounded clip with a subtle 1px border for crisp definition.
  for (int i = 0; i < (int)self->pills.size (); ++i) {
    const ThumbRect &pill = self->pills[i];
    graphene_rect_t rect;
    graphene_rect_init (&rect, (float)pill.x, (float)pill.y, (float)pill.w,
                        (float)pill.h);
    GskRoundedRect clip;
    gsk_rounded_rect_init_from_rect (&clip, &rect,
                                     (float)self->thumb_radius);
    gtk_snapshot_push_rounded_clip (snapshot, &clip);

    bool drawn = false;
    if (self->live_dwm_active) {
      // Native DWM live-wallpaper thumbnails fill the pill interior directly:
      // paint the dark overview backdrop underneath so zero static wallpaper
      // ever peeks around pill edges or corners.
      GdkRGBA bg = {34.0f / 255.0f, 34.0f / 255.0f, 38.0f / 255.0f, 1.0f};
      gtk_snapshot_append_color (snapshot, &bg, &rect);
      drawn = true;
    } else {
      const bool has_per_desktop = !self->pill_wallpapers.empty ();
      GdkTexture *pill_tex =
          has_per_desktop
              ? ((i < static_cast<int> (self->pill_wallpapers.size ()))
                     ? self->pill_wallpapers[static_cast<size_t> (i)]
                     : nullptr)
              : self->wallpaper;
      if (pill_tex != nullptr) {
        double tw = gdk_texture_get_width (pill_tex);
        double th = gdk_texture_get_height (pill_tex);
        if (tw > 0 && th > 0 && pill.w > 0 && pill.h > 0) {
          WallpaperDrawRect wr = compute_workarea_wallpaper_draw_rect (
              pill.x, pill.y, pill.w, pill.h, tw, th, self->panel_top_ratio);
          graphene_rect_t tex_rect;
          graphene_rect_init (&tex_rect, (float)wr.x, (float)wr.y, (float)wr.w,
                              (float)wr.h);
          gtk_snapshot_append_scaled_texture (
              snapshot, pill_tex,
              has_transform ? GSK_SCALING_FILTER_NEAREST
                            : GSK_SCALING_FILTER_LINEAR,
              &tex_rect);
          drawn = true;
        }
      }
    }
    if (!drawn) {
      GdkRGBA fill = self->pill_color;
      if (i < static_cast<int> (self->pill_colors.size ())) {
        uint32_t rgb = self->pill_colors[static_cast<size_t> (i)];
        fill.red = ((rgb >> 16) & 0xffu) / 255.0f;
        fill.green = ((rgb >> 8) & 0xffu) / 255.0f;
        fill.blue = (rgb & 0xffu) / 255.0f;
        fill.alpha = 1.0f;
      }
      gtk_snapshot_append_color (snapshot, &fill, &rect);
    }

    gtk_snapshot_pop (snapshot);

    float b_widths[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    GdkRGBA b_col = {1.0f, 1.0f, 1.0f,
                     (i == self->hover_index) ? 0.22f : 0.10f};
    GdkRGBA b_cols[4] = {b_col, b_col, b_col, b_col};
    if (self->live_dwm_active) {
      // Draw the 1px frame outside the pill rect so the edge-to-edge DWM live
      // wallpaper thumbnail sits cleanly inside it.
      graphene_rect_t brect;
      graphene_rect_init (&brect, (float)(pill.x - 1.0), (float)(pill.y - 1.0),
                          (float)(pill.w + 2.0), (float)(pill.h + 2.0));
      GskRoundedRect bclip;
      gsk_rounded_rect_init_from_rect (&bclip, &brect,
                                       (float)(self->thumb_radius + 1.0));
      gtk_snapshot_append_border (snapshot, &bclip, b_widths, b_cols);
    } else {
      gtk_snapshot_append_border (snapshot, &clip, b_widths, b_cols);
    }
  }

  // Drop-target outline highlight during drag.
  if (self->drop_target >= 0 &&
      self->drop_target < (int)self->pills.size ()) {
    const ThumbRect &tr = self->pills[self->drop_target];
    double bw = self->indicator_width;
    graphene_rect_t rect;
    graphene_rect_init (&rect, (float)(tr.x - bw), (float)(tr.y - bw),
                        (float)(tr.w + 2 * bw), (float)(tr.h + 2 * bw));
    GskRoundedRect outline;
    gsk_rounded_rect_init_from_rect (&outline, &rect,
                                     (float)self->indicator_radius);
    float widths[4] = {(float)bw, (float)bw, (float)bw, (float)bw};
    GdkRGBA hi = {0.48f, 0.72f, 0.98f, 1.0f};
    GdkRGBA active_accent{};
    if (winome_shell_active_accent_rgba (&active_accent)) {
      hi.red = active_accent.red * 0.75f + 0.25f;
      hi.green = active_accent.green * 0.75f + 0.25f;
      hi.blue = active_accent.blue * 0.75f + 0.25f;
      hi.alpha = 1.0f;
    }
    GdkRGBA colors[4] = {hi, hi, hi, hi};
    gtk_snapshot_append_border (snapshot, &outline, widths, colors);
  }

  // Between-pill insertion slot indicator (workspaceThumbnail.js drag-between).
  if (self->insert_drop_slot >= 0 &&
      self->insert_drop_slot <= (int)self->pills.size () &&
      !self->pills.empty ()) {
    double bar_x = 0.0;
    const double pill_y = self->pills[0].y;
    const double pill_h = self->pills[0].h;
    if (self->insert_drop_slot == 0) {
      bar_x = self->pills[0].x - self->spacing * 0.5;
    } else if (self->insert_drop_slot < (int)self->pills.size ()) {
      const ThumbRect &prev = self->pills[self->insert_drop_slot - 1];
      const ThumbRect &next = self->pills[self->insert_drop_slot];
      bar_x = 0.5 * ((prev.x + prev.w) + next.x);
    } else {
      const ThumbRect &last = self->pills.back ();
      bar_x = last.x + last.w + self->spacing * 0.5;
    }
    constexpr double kBarW = 4.0;
    graphene_rect_t bar_rc;
    graphene_rect_init (&bar_rc, static_cast<float> (bar_x - kBarW * 0.5),
                        static_cast<float> (pill_y - 2.0),
                        static_cast<float> (kBarW),
                        static_cast<float> (pill_h + 4.0));
    GskRoundedRect bar_clip;
    gsk_rounded_rect_init_from_rect (&bar_clip, &bar_rc, 2.0f);
    gtk_snapshot_push_rounded_clip (snapshot, &bar_clip);
    GdkRGBA accent = self->indicator_color;
    GdkRGBA active_accent{};
    if (winome_shell_active_accent_rgba (&active_accent))
      accent = active_accent;
    accent.alpha = 1.0f;
    gtk_snapshot_append_color (snapshot, &accent, &bar_rc);
    gtk_snapshot_pop (snapshot);
  }

  // .workspace-thumbnail-indicator: 3px accent frame allocated AROUND the
  // active pill (inflated by the border widths, radius 8). While a workspace
  // switch animates, `indicator_value` slides the frame between the two
  // adjacent pills — upstream reads the scroll adjustment in vfunc_allocate
  // (indicatorUpperWs/indicatorLowerWs) so the frame tracks the eased
  // scroll position instead of snapping.
  double pos = self->indicator_value;
  if (pos < 0)
    pos = self->active;
  if (pos >= 0 && pos < (int)self->pills.size ()) {
    int lo = (int)pos;
    int hi = std::min (lo + 1, (int)self->pills.size () - 1);
    double f = pos - lo;
    const ThumbRect &a = self->pills[lo];
    const ThumbRect &b = self->pills[hi];
    double x = a.x + (b.x - a.x) * f;
    double y = a.y + (b.y - a.y) * f;
    double w = a.w + (b.w - a.w) * f;
    double h = a.h + (b.h - a.h) * f;
    double bwidth = self->indicator_width;
    graphene_rect_t rect;
    graphene_rect_init (&rect, (float)(x - bwidth), (float)(y - bwidth),
                        (float)(w + 2 * bwidth), (float)(h + 2 * bwidth));
    GskRoundedRect outline;
    gsk_rounded_rect_init_from_rect (&outline, &rect,
                                     (float)self->indicator_radius);
    float widths[4] = {(float)bwidth, (float)bwidth, (float)bwidth,
                       (float)bwidth};
    GdkRGBA ind = self->indicator_color;
    GdkRGBA active_accent{};
    if (winome_shell_active_accent_rgba (&active_accent))
      ind = active_accent;
    GdkRGBA colors[4] = {ind, ind, ind, ind};
    gtk_snapshot_append_border (snapshot, &outline, widths, colors);
  }

  // Dynamically appended remote-monitor workspace pills during window drag
  // (Item 29: smooth expand/collapse alpha + width slide-in).
  if (!self->remote_pills.empty () && self->remote_expand > 0.01) {
    const float alpha = static_cast<float> (std::clamp (self->remote_expand, 0.0, 1.0));
    gtk_snapshot_push_opacity (snapshot, alpha);
    const ThumbRect &first_r = self->remote_pills.front ();
    double base_right = self->pills.back ().x + self->pills.back ().w;
    if (self->has_add_pill)
      base_right = std::max (base_right, self->add_pill.x + self->add_pill.w);
    constexpr double kDivW = 1.5;
    const double div_x = (base_right + first_r.x - kDivW) * 0.5;
    graphene_rect_t div_rc;
    graphene_rect_init (&div_rc, static_cast<float> (div_x),
                        static_cast<float> (first_r.y + 4.0),
                        static_cast<float> (kDivW),
                        static_cast<float> (std::max (first_r.h - 8.0, 4.0)));
    GdkRGBA div_col = {1.0f, 1.0f, 1.0f, 0.28f};
    gtk_snapshot_append_color (snapshot, &div_col, &div_rc);

    for (size_t ri = 0; ri < self->remote_pills.size () &&
                        ri < self->remote_targets.size ();
         ++ri) {
      const ThumbRect &rp = self->remote_pills[ri];
      const auto &rt = self->remote_targets[ri];
      graphene_rect_t rrc;
      graphene_rect_init (&rrc, static_cast<float> (rp.x),
                          static_cast<float> (rp.y), static_cast<float> (rp.w),
                          static_cast<float> (rp.h));
      GskRoundedRect rclip;
      gsk_rounded_rect_init_from_rect (&rclip, &rrc,
                                       static_cast<float> (self->thumb_radius));
      gtk_snapshot_push_rounded_clip (snapshot, &rclip);

      if (rt.is_activate_original) {
        const bool is_drop_act = (static_cast<int> (ri) == self->remote_drop_target);
        GdkRGBA bg = is_drop_act ? GdkRGBA{0.22f, 0.48f, 0.86f, 0.94f}
                                 : GdkRGBA{0.18f, 0.22f, 0.30f, 0.94f};
        if (is_drop_act) {
          GdkRGBA active_accent{};
          if (winome_shell_active_accent_rgba (&active_accent)) {
            bg = active_accent;
            bg.alpha = 0.94f;
          }
        }
        gtk_snapshot_append_color (snapshot, &bg, &rrc);
        if (!rt.badge_label.empty () && rp.w > 24.0) {
          PangoLayout *lay =
              gtk_widget_create_pango_layout (widget, rt.badge_label.c_str ());
          PangoFontDescription *fd =
              pango_font_description_from_string ("Sans Bold 9");
          pango_layout_set_font_description (lay, fd);
          pango_layout_set_alignment (lay, PANGO_ALIGN_CENTER);
          pango_layout_set_width (lay, static_cast<int> ((rp.w - 8.0) * PANGO_SCALE));
          int lw = 0, lh = 0;
          pango_layout_get_pixel_size (lay, &lw, &lh);
          const float tx = static_cast<float> (rp.x + 4.0);
          const float ty = static_cast<float> (rp.y + std::max (0.0, (rp.h - lh) * 0.5));
          graphene_point_t pt = GRAPHENE_POINT_INIT (tx, ty);
          gtk_snapshot_save (snapshot);
          gtk_snapshot_translate (snapshot, &pt);
          GdkRGBA fg = {1.0f, 1.0f, 1.0f, 0.96f};
          gtk_snapshot_append_layout (snapshot, lay, &fg);
          gtk_snapshot_restore (snapshot);
          pango_font_description_free (fd);
          g_object_unref (lay);
        }
      } else {
        if (rt.wallpaper != nullptr) {
          double tw = gdk_texture_get_width (rt.wallpaper);
          double th = gdk_texture_get_height (rt.wallpaper);
          if (tw > 0 && th > 0 && rp.w > 0 && rp.h > 0) {
            WallpaperDrawRect wr = compute_workarea_wallpaper_draw_rect (
                rp.x, rp.y, rp.w, rp.h, tw, th, self->panel_top_ratio);
            graphene_rect_t tex_rc;
            graphene_rect_init (&tex_rc, (float)wr.x, (float)wr.y, (float)wr.w,
                                (float)wr.h);
            gtk_snapshot_append_scaled_texture (snapshot, rt.wallpaper,
                                                GSK_SCALING_FILTER_LINEAR, &tex_rc);
          }
        } else {
          GdkRGBA bg = {0.20f, 0.22f, 0.27f, 0.94f};
          gtk_snapshot_append_color (snapshot, &bg, &rrc);
        }

        // Subtle dark scrim + compact monitor/workspace badge ("2·1").
        GdkRGBA scrim = {0.0f, 0.0f, 0.0f,
                         (static_cast<int> (ri) == self->remote_drop_target) ? 0.10f : 0.22f};
        gtk_snapshot_append_color (snapshot, &scrim, &rrc);

        if (!rt.badge_label.empty () && rp.w > 22.0) {
          PangoLayout *lay =
              gtk_widget_create_pango_layout (widget, rt.badge_label.c_str ());
          PangoFontDescription *fd = pango_font_description_from_string ("Sans Bold 8");
          pango_layout_set_font_description (lay, fd);
          int lw = 0, lh = 0;
          pango_layout_get_pixel_size (lay, &lw, &lh);
          const float bx = static_cast<float> (rp.x + 6.0);
          const float by = static_cast<float> (rp.y + 4.0);
          graphene_rect_t pill_bg;
          graphene_rect_init (&pill_bg, bx - 3.0f, by - 1.5f,
                              static_cast<float> (lw + 6),
                              static_cast<float> (lh + 3));
          GskRoundedRect badge_clip;
          gsk_rounded_rect_init_from_rect (&badge_clip, &pill_bg, 4.0f);
          gtk_snapshot_push_rounded_clip (snapshot, &badge_clip);
          GdkRGBA bbg = {0.08f, 0.09f, 0.11f, 0.78f};
          gtk_snapshot_append_color (snapshot, &bbg, &pill_bg);
          gtk_snapshot_pop (snapshot);
          graphene_point_t pt = GRAPHENE_POINT_INIT (bx, by);
          gtk_snapshot_save (snapshot);
          gtk_snapshot_translate (snapshot, &pt);
          GdkRGBA fg = {1.0f, 1.0f, 1.0f, 0.96f};
          gtk_snapshot_append_layout (snapshot, lay, &fg);
          gtk_snapshot_restore (snapshot);
          pango_font_description_free (fd);
          g_object_unref (lay);
        }
      }

      gtk_snapshot_pop (snapshot);

      // Subtle border, or bright accent highlight when drop-hovered.
      const bool is_drop = (static_cast<int> (ri) == self->remote_drop_target);
      float bw = is_drop ? 2.5f : 1.0f;
      float widths[4] = {bw, bw, bw, bw};
      GdkRGBA bc = is_drop ? self->indicator_color
                           : GdkRGBA{1.0f, 1.0f, 1.0f, 0.25f};
      if (is_drop) {
        GdkRGBA active_accent{};
        if (winome_shell_active_accent_rgba (&active_accent))
          bc = active_accent;
      }
      GdkRGBA bcols[4] = {bc, bc, bc, bc};
      gtk_snapshot_append_border (snapshot, &rclip, widths, bcols);
    }
    gtk_snapshot_pop (snapshot);
  }

  if (has_transform)
    gtk_snapshot_restore (snapshot);
}

// --- measure ---------------------------------------------------------------------

static void
winome_thumbs_measure (GtkWidget *widget, GtkOrientation orientation,
                       int for_size, int *minimum, int *natural,
                       int *minimum_baseline, int *natural_baseline)
{
  (void)for_size;
  (void)minimum_baseline;
  (void)natural_baseline;
  WinomeThumbs *self = WINOME_THUMBS (widget);

  int w = 0, h = 0;
  if (!self->pills.empty ()) {
    double right = 0;
    for (const ThumbRect &pill : self->pills)
      right = std::max (right, pill.x + pill.w);
    if (self->has_add_pill)
      right = std::max (right, self->add_pill.x + self->add_pill.w);
    for (const ThumbRect &rp : self->remote_pills)
      right = std::max (right, rp.x + rp.w);
    w = (int)(right + self->padding + 0.5);
    h = (int)(self->pills[0].h + 2 * self->padding + 0.5);
  }

  if (orientation == GTK_ORIENTATION_HORIZONTAL) {
    *minimum = *natural = w;
  } else {
    *minimum = *natural = h;
  }
}

// --- hover & clicks -----------------------------------------------------------

static void
winome_thumbs_motion (GtkEventControllerMotion *motion G_GNUC_UNUSED, double x,
                      double y, gpointer user_data)
{
  if (perf_is_shell_animating ())
    return;
  WinomeThumbs *self = WINOME_THUMBS (user_data);
  int hit = overview_thumbs_drop_target_at (GTK_WIDGET (self), x, y);
  if (hit != self->hover_index || self->hover_close) {
    self->hover_index = hit;
    self->hover_close = false;
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }
}

static void
winome_thumbs_leave (GtkEventControllerMotion *motion G_GNUC_UNUSED,
                     gpointer user_data)
{
  if (perf_is_shell_animating ())
    return;
  WinomeThumbs *self = WINOME_THUMBS (user_data);
  if (self->hover_index != -1 || self->hover_close) {
    self->hover_index = -1;
    self->hover_close = false;
    gtk_widget_queue_draw (GTK_WIDGET (self));
  }
}

static void
winome_thumbs_clicked (GtkGestureClick *gesture, int n_press, double x,
                       double y, gpointer user_data)
{
  (void)n_press;
  WinomeThumbs *self = WINOME_THUMBS (user_data);
  guint button =
      gtk_gesture_single_get_current_button (GTK_GESTURE_SINGLE (gesture));

  int hit = overview_thumbs_drop_target_at (GTK_WIDGET (self), x, y);
  if (hit < 0)
    return;

  if (hit < (int)self->pills.size ()) {
    if (button == GDK_BUTTON_PRIMARY) {
      gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
      if (self->click_cb != nullptr)
        self->click_cb (hit, self->click_data);
    }
  }
}

static void
clear_pill_wallpapers (WinomeThumbs *self)
{
  for (GdkTexture *&t : self->pill_wallpapers)
    g_clear_object (&t);
  self->pill_wallpapers.clear ();
  self->pill_colors.clear ();
}

static void
clear_remote_targets (WinomeThumbs *self)
{
  for (auto &rt : self->remote_targets)
    g_clear_object (&rt.wallpaper);
  self->remote_targets.clear ();
  self->remote_pills.clear ();
  self->remote_drop_target = -1;
}

static void
layout_remote_pills (WinomeThumbs *self)
{
  self->remote_pills.clear ();
  if (self->pills.empty () || self->remote_targets.empty () ||
      self->remote_expand <= 0.005) {
    return;
  }
  const double thumb_w_local = self->pills[0].w;
  const double thumb_h = self->pills[0].h;
  const double y = self->pills[0].y;
  double base_right = self->pills.back ().x + self->pills.back ().w;
  if (self->has_add_pill)
    base_right = std::max (base_right, self->add_pill.x + self->add_pill.w);
  double x = base_right + self->spacing * 1.6 * self->remote_expand;
  const double max_single_w = std::max (thumb_h * 2.6, thumb_w_local * 1.5);
  std::vector<double> target_ws;
  target_ws.reserve (self->remote_targets.size ());
  double total_remote_w = 0.0;
  for (size_t i = 0; i < self->remote_targets.size (); ++i) {
    const auto &rt = self->remote_targets[i];
    // Scale each remote pill uniformly by the shared max thumbnail height
    // while also respecting max width limits so wide ratios never hug edges.
    const double target_w =
        rt.is_activate_original
            ? std::max (thumb_w_local, 96.0)
            : compute_aspect_pill_width (thumb_h, rt.porthole_w, rt.porthole_h,
                                         thumb_w_local, max_single_w);
    target_ws.push_back (target_w);
    total_remote_w += target_w;
  }
  double width_shrink = 1.0;
  if (self->avail_w > 0.0 && !target_ws.empty ()) {
    const double max_strip_w = self->avail_w * 0.90;
    const double remote_gaps =
        self->spacing * 1.6 +
        self->spacing * static_cast<double> (target_ws.size () > 0 ? target_ws.size () - 1 : 0);
    const double remaining_w =
        max_strip_w - base_right - self->padding - remote_gaps;
    if (remaining_w > 32.0 && total_remote_w > remaining_w)
      width_shrink = std::clamp (remaining_w / total_remote_w, 0.35, 1.0);
  }
  for (size_t i = 0; i < self->remote_targets.size (); ++i) {
    const double eff_h = std::max (12.0, std::round (thumb_h * width_shrink));
    const double eff_y = y + (thumb_h - eff_h) * 0.5;
    const double target_w = std::max (16.0, std::round (target_ws[i] * width_shrink));
    const double w_eff = std::max (4.0, target_w * self->remote_expand);
    self->remote_pills.push_back (ThumbRect{x, eff_y, w_eff, eff_h});
    x += w_eff + self->spacing * self->remote_expand;
  }
}

static void
notify_size_changed (WinomeThumbs *self)
{
  if (self != nullptr && self->size_changed_cb != nullptr)
    self->size_changed_cb (self->size_changed_data);
}

static gboolean
remote_expand_tick (GtkWidget *widget, GdkFrameClock *, gpointer user_data)
{
  auto *self = WINOME_THUMBS (user_data);
  if (self == nullptr)
    return G_SOURCE_REMOVE;
  const gint64 elapsed_us = g_get_monotonic_time () - self->remote_anim_start_us;
  constexpr double kDurUs = 180000.0;
  double t = std::clamp (static_cast<double> (elapsed_us) / kDurUs, 0.0, 1.0);
  const double eased = 1.0 - (1.0 - t) * (1.0 - t);
  self->remote_expand =
      self->remote_expand_from +
      (self->remote_expand_to - self->remote_expand_from) * eased;
  layout_remote_pills (self);
  gtk_widget_queue_resize (widget);
  gtk_widget_queue_draw (widget);
  if (t >= 1.0) {
    self->remote_expand = self->remote_expand_to;
    self->remote_anim_source = 0;
    if (self->remote_expand <= 0.005)
      clear_remote_targets (self);
    layout_remote_pills (self);
    gtk_widget_queue_resize (widget);
    gtk_widget_queue_draw (widget);
    notify_size_changed (self);
    return G_SOURCE_REMOVE;
  }
  notify_size_changed (self);
  return G_SOURCE_CONTINUE;
}

static void
winome_thumbs_dispose (GObject *object)
{
  WinomeThumbs *self = WINOME_THUMBS (object);
  if (self->remote_anim_source != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->remote_anim_source);
    self->remote_anim_source = 0;
  }
  clear_remote_targets (self);
  g_clear_object (&self->wallpaper);
  clear_pill_wallpapers (self);
  G_OBJECT_CLASS (winome_thumbs_parent_class)->dispose (object);
}

static void
winome_thumbs_finalize (GObject *object)
{
  WinomeThumbs *self = WINOME_THUMBS (object);
  using ThumbVecT = std::vector<ThumbRect>;
  using RemoteVecT = std::vector<RemoteMonitorThumbTarget>;
  using TexVecT = std::vector<GdkTexture *>;
  using ColorVecT = std::vector<uint32_t>;
  self->remote_pills.~ThumbVecT ();
  self->remote_targets.~RemoteVecT ();
  self->pills.~ThumbVecT ();
  self->pill_wallpapers.~TexVecT ();
  self->pill_colors.~ColorVecT ();
  G_OBJECT_CLASS (winome_thumbs_parent_class)->finalize (object);
}

static void
winome_thumbs_class_init (WinomeThumbsClass *klass)
{
  GTK_WIDGET_CLASS (klass)->snapshot = winome_thumbs_snapshot;
  GTK_WIDGET_CLASS (klass)->measure = winome_thumbs_measure;
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  object_class->dispose = winome_thumbs_dispose;
  object_class->finalize = winome_thumbs_finalize;
}

static void
winome_thumbs_init (WinomeThumbs *self)
{
  // g_object_new zero-fills C structs without running C++ constructors or
  // default member initializers.
  new (&self->pills) std::vector<ThumbRect> ();
  new (&self->remote_targets) std::vector<RemoteMonitorThumbTarget> ();
  new (&self->remote_pills) std::vector<ThumbRect> ();
  new (&self->pill_wallpapers) std::vector<GdkTexture *> ();
  new (&self->pill_colors) std::vector<uint32_t> ();
  self->active = -1;
  self->hover_index = -1;
  self->drop_target = -1;
  self->remote_drop_target = -1;
  self->remote_expand = 0.0;
  self->remote_expand_from = 0.0;
  self->remote_expand_to = 0.0;
  self->remote_anim_start_us = 0;
  self->remote_anim_source = 0;
  self->indicator_value = -1.0;
  self->anim_scale = 1.0;
  self->anim_translate_y = 0.0;
  self->panel_top_ratio = 0.0;
  self->spacing = kSpacingFallback;
  self->padding = kPaddingFallback;
  self->thumb_radius = kThumbRadiusFallback;
  self->indicator_width = kIndicatorWidthFallback;
  self->indicator_radius = kIndicatorRadiusFallback;
  self->live_dwm_active = false;
  self->size_changed_cb = nullptr;
  self->size_changed_data = nullptr;
  gtk_widget_set_overflow (GTK_WIDGET (self), GTK_OVERFLOW_VISIBLE);
  GtkEventController *motion = gtk_event_controller_motion_new ();
  g_signal_connect (motion, "enter", G_CALLBACK (winome_thumbs_motion), self);
  g_signal_connect (motion, "motion", G_CALLBACK (winome_thumbs_motion), self);
  g_signal_connect (motion, "leave", G_CALLBACK (winome_thumbs_leave), self);
  gtk_widget_add_controller (GTK_WIDGET (self), motion);

  GtkGesture *click = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (click), 0);
  g_signal_connect (click, "released", G_CALLBACK (winome_thumbs_clicked),
                    self);
  gtk_widget_add_controller (GTK_WIDGET (self),
                             GTK_EVENT_CONTROLLER (click));
}

}  // namespace

GtkWidget *
overview_thumbs_new (void)
{
  return (GtkWidget *)g_object_new (winome_thumbs_get_type (), nullptr);
}

void
overview_thumbs_repopulate (GtkWidget *thumbs, int count, int active,
                            double box_h, double avail_w, double porthole_w,
                            double porthole_h, GdkTexture *wallpaper,
                            bool can_manage, bool force_show,
                            double panel_top_ratio)
{
  if (thumbs == nullptr)
    return;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  resolve_theme (self);
  self->panel_top_ratio = std::max (panel_top_ratio, 0.0);
  self->avail_w = std::max (avail_w, 0.0);

  const int old_w = overview_thumbs_get_width (thumbs);
  const int old_h = overview_thumbs_get_height (thumbs);

  self->pills.clear ();
  self->has_add_pill = false;
  self->add_pill = ThumbRect{};
  self->can_manage = can_manage;
  self->active = -1;
  self->hover_index = -1;
  self->hover_close = false;
  self->drop_target = -1;
  self->indicator_value = -1.0;
  self->anim_scale = 1.0;
  self->anim_translate_y = 0.0;
  self->scale = 0;

  ThumbLayoutSummary summary =
      compute_thumbs_summary (count, can_manage, force_show);
  if (!summary.visible || porthole_h <= 0 || porthole_w <= 0 || box_h <= 0) {
    g_clear_object (&self->wallpaper);
    clear_pill_wallpapers (self);
    gtk_widget_queue_draw (thumbs);
    gtk_widget_queue_resize (thumbs);
    return;
  }

  double pill_h = std::max (box_h - 2 * self->padding, 1.0);
  double add_slots = summary.has_add_pill ? 0.55 : 0.0;
  double n = (double)count + add_slots;
  double spacing_count = (double)(count - 1 + (summary.has_add_pill ? 1 : 0));
  double available_width =
      std::max (avail_w - 2 * self->padding - spacing_count * self->spacing, 1.0);
  double h_scale = (available_width / n) / porthole_w;
  double v_scale = pill_h / porthole_h;
  double scale = std::min ({h_scale, v_scale, kMaxThumbnailScale});

  double thumb_h = std::round (porthole_h * scale);
  double thumb_w = std::round (porthole_h * scale * (porthole_w / porthole_h));
  if (thumb_h < 1 || thumb_w < 1) {
    g_clear_object (&self->wallpaper);
    clear_pill_wallpapers (self);
    gtk_widget_queue_draw (thumbs);
    gtk_widget_queue_resize (thumbs);
    return;
  }

  double x = self->padding;
  double y = self->padding;
  for (int i = 0; i < count; ++i) {
    self->pills.push_back (ThumbRect{x, y, thumb_w, thumb_h});
    x += thumb_w + self->spacing;
  }

  if (summary.has_add_pill) {
    double add_w = std::max (thumb_h, 28.0);
    self->has_add_pill = true;
    self->add_pill = ThumbRect{x, y, add_w, thumb_h};
  }

  self->active = active;
  self->scale = thumb_h / porthole_h;

  if (!self->pill_wallpapers.empty () &&
      static_cast<int> (self->pill_wallpapers.size ()) != count) {
    clear_pill_wallpapers (self);
  }
  g_set_object (&self->wallpaper, wallpaper);

  // Normal (non-drag) repopulation must never inherit stale remote-monitor
  // drag pills from a previous drag, or compute_geometry() will center the
  // strip for a wider multi-monitor layout and leave local pills off-center.
  if (!force_show &&
      (!self->remote_targets.empty () || self->remote_expand > 0.005 ||
       self->remote_anim_source != 0)) {
    if (self->remote_anim_source != 0) {
      gtk_widget_remove_tick_callback (thumbs, self->remote_anim_source);
      self->remote_anim_source = 0;
    }
    self->remote_expand = 0.0;
    self->remote_expand_from = 0.0;
    self->remote_expand_to = 0.0;
    clear_remote_targets (self);
  }
  layout_remote_pills (self);

  const int new_w = overview_thumbs_get_width (thumbs);
  const int new_h = overview_thumbs_get_height (thumbs);
  if (new_w != old_w || new_h != old_h)
    gtk_widget_queue_resize (thumbs);
  gtk_widget_queue_draw (thumbs);
}

void
overview_thumbs_clear_remote_targets_immediate (GtkWidget *thumbs)
{
  if (thumbs == nullptr)
    return;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  const int old_w = overview_thumbs_get_width (thumbs);
  if (self->remote_anim_source != 0) {
    gtk_widget_remove_tick_callback (thumbs, self->remote_anim_source);
    self->remote_anim_source = 0;
  }
  self->remote_expand = 0.0;
  self->remote_expand_from = 0.0;
  self->remote_expand_to = 0.0;
  clear_remote_targets (self);
  const int new_w = overview_thumbs_get_width (thumbs);
  if (new_w != old_w) {
    gtk_widget_queue_resize (thumbs);
    notify_size_changed (self);
  }
  gtk_widget_queue_draw (thumbs);
}

void
overview_thumbs_set_size_changed_cb (GtkWidget *thumbs,
                                     void (*cb) (void *data),
                                     void *data)
{
  if (thumbs == nullptr)
    return;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  self->size_changed_cb = cb;
  self->size_changed_data = data;
}

void
overview_thumbs_set_remote_targets (
    GtkWidget *thumbs,
    const std::vector<RemoteMonitorThumbTarget> &targets)
{
  if (thumbs == nullptr)
    return;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (targets.empty ()) {
    if (self->remote_targets.empty () && self->remote_expand <= 0.005)
      return;
    self->remote_drop_target = -1;
    self->remote_expand_from = self->remote_expand;
    self->remote_expand_to = 0.0;
    self->remote_anim_start_us = g_get_monotonic_time ();
    if (self->remote_anim_source == 0) {
      self->remote_anim_source =
          gtk_widget_add_tick_callback (thumbs, remote_expand_tick, self, nullptr);
    }
    return;
  }

  for (auto &rt : self->remote_targets)
    g_clear_object (&rt.wallpaper);
  self->remote_targets = targets;
  for (auto &rt : self->remote_targets) {
    if (rt.wallpaper != nullptr)
      g_object_ref (rt.wallpaper);
  }
  self->remote_drop_target = -1;
  self->remote_expand_from = self->remote_expand;
  self->remote_expand_to = 1.0;
  self->remote_anim_start_us = g_get_monotonic_time ();
  if (self->remote_anim_source == 0) {
    self->remote_anim_source =
        gtk_widget_add_tick_callback (thumbs, remote_expand_tick, self, nullptr);
  }
  layout_remote_pills (self);
  gtk_widget_queue_resize (thumbs);
  gtk_widget_queue_draw (thumbs);
}

void
overview_thumbs_set_remote_drop_target (GtkWidget *thumbs, int remote_index)
{
  if (thumbs == nullptr)
    return;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (self->remote_drop_target != remote_index) {
    self->remote_drop_target = remote_index;
    gtk_widget_queue_draw (thumbs);
  }
}

int
overview_thumbs_remote_drop_target_at (GtkWidget *thumbs,
                                       double x,
                                       double y,
                                       HMONITOR *out_mon,
                                       int *out_ws,
                                       bool *out_is_activate_original)
{
  if (out_is_activate_original != nullptr)
    *out_is_activate_original = false;
  if (thumbs == nullptr)
    return -1;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (self->remote_pills.empty () || self->remote_expand < 0.25)
    return -1;
  const double v_top = self->remote_pills[0].y - self->padding - 6.0;
  const double v_bot =
      self->remote_pills[0].y + self->remote_pills[0].h + self->padding + 6.0;
  if (y < v_top || y > v_bot)
    return -1;
  for (size_t i = 0; i < self->remote_pills.size () &&
                     i < self->remote_targets.size ();
       ++i) {
    const ThumbRect &rp = self->remote_pills[i];
    const double left = rp.x - self->spacing * 0.5;
    const double right = rp.x + rp.w + self->spacing * 0.5;
    if (x >= left && x <= right) {
      if (out_mon != nullptr)
        *out_mon = self->remote_targets[i].monitor;
      if (out_ws != nullptr)
        *out_ws = self->remote_targets[i].workspace_index;
      if (out_is_activate_original != nullptr)
        *out_is_activate_original = self->remote_targets[i].is_activate_original;
      return static_cast<int> (i);
    }
  }
  return -1;
}

gboolean
overview_thumbs_get_remote_rect (GtkWidget *thumbs,
                                 int remote_index,
                                 GdkRectangle *out)
{
  if (thumbs == nullptr || out == nullptr)
    return FALSE;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (remote_index < 0 ||
      remote_index >= static_cast<int> (self->remote_pills.size ())) {
    return FALSE;
  }
  const ThumbRect &rp = self->remote_pills[static_cast<size_t> (remote_index)];
  out->x = static_cast<int> (std::lround (rp.x));
  out->y = static_cast<int> (std::lround (rp.y));
  out->width = static_cast<int> (std::lround (rp.w));
  out->height = static_cast<int> (std::lround (rp.h));
  return TRUE;
}

int
overview_thumbs_get_remote_count (GtkWidget *thumbs)
{
  if (thumbs == nullptr)
    return 0;
  return static_cast<int> (WINOME_THUMBS (thumbs)->remote_pills.size ());
}

void
overview_thumbs_update_remote_wallpapers (
    GtkWidget *thumbs,
    const std::vector<GdkTexture *> &wallpapers)
{
  if (thumbs == nullptr)
    return;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  bool changed = false;
  const size_t n = std::min (self->remote_targets.size (), wallpapers.size ());
  for (size_t i = 0; i < n; ++i) {
    GdkTexture *tex = wallpapers[i];
    if (self->remote_targets[i].wallpaper == tex)
      continue;
    g_clear_object (&self->remote_targets[i].wallpaper);
    if (tex != nullptr)
      self->remote_targets[i].wallpaper = GDK_TEXTURE (g_object_ref (tex));
    changed = true;
  }
  if (changed)
    gtk_widget_queue_draw (thumbs);
}

std::string
overview_thumbs_get_remote_badge (GtkWidget *thumbs,
                                  int remote_index,
                                  bool *out_is_activate_orig)
{
  if (out_is_activate_orig != nullptr)
    *out_is_activate_orig = false;
  if (thumbs == nullptr)
    return {};
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (remote_index < 0 ||
      remote_index >= static_cast<int> (self->remote_targets.size ())) {
    return {};
  }
  const auto &rt = self->remote_targets[static_cast<size_t> (remote_index)];
  if (out_is_activate_orig != nullptr)
    *out_is_activate_orig = rt.is_activate_original;
  return rt.badge_label;
}

double
overview_thumbs_get_remote_expand (GtkWidget *thumbs)
{
  if (thumbs == nullptr)
    return 0.0;
  return WINOME_THUMBS (thumbs)->remote_expand;
}

bool
overview_thumbs_has_remote_targets (GtkWidget *thumbs)
{
  if (thumbs == nullptr)
    return false;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  return !self->remote_targets.empty () || self->remote_expand > 0.005;
}

void
overview_thumbs_set_wallpaper (GtkWidget *thumbs, GdkTexture *wallpaper)
{
  if (thumbs == nullptr)
    return;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  bool changed = (self->wallpaper != wallpaper) || !self->pill_wallpapers.empty () ||
                 !self->pill_colors.empty ();
  if (!changed)
    return;
  clear_pill_wallpapers (self);
  g_set_object (&self->wallpaper, wallpaper);
  if (!self->pills.empty () && gtk_widget_get_visible (thumbs) &&
      gtk_widget_get_opacity (thumbs) > 0.01) {
    gtk_widget_queue_draw (thumbs);
  }
}

void
overview_thumbs_set_per_desktop_wallpapers (
    GtkWidget *thumbs,
    const std::vector<GdkTexture *> &wallpapers,
    const std::vector<uint32_t> &fallback_colors_rgb)
{
  if (thumbs == nullptr)
    return;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (self->pill_wallpapers == wallpapers &&
      self->pill_colors == fallback_colors_rgb) {
    return;
  }
  for (GdkTexture *t : wallpapers) {
    if (t != nullptr)
      g_object_ref (t);
  }
  clear_pill_wallpapers (self);
  self->pill_wallpapers = wallpapers;
  self->pill_colors = fallback_colors_rgb;
  if (!self->pills.empty () && gtk_widget_get_visible (thumbs) &&
      gtk_widget_get_opacity (thumbs) > 0.01) {
    gtk_widget_queue_draw (thumbs);
  }
}

int
overview_thumbs_get_width (GtkWidget *thumbs)
{
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (self->pills.empty ())
    return 0;
  double right = 0;
  for (const ThumbRect &pill : self->pills)
    right = std::max (right, pill.x + pill.w);
  if (self->has_add_pill)
    right = std::max (right, self->add_pill.x + self->add_pill.w);
  for (const ThumbRect &rp : self->remote_pills)
    right = std::max (right, rp.x + rp.w);
  return (int)(right + self->padding + 0.5);
}

int
overview_thumbs_get_height (GtkWidget *thumbs)
{
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (self->pills.empty ())
    return 0;
  return (int)(self->pills[0].h + 2 * self->padding + 0.5);
}

double
overview_thumbs_get_radius (GtkWidget *thumbs)
{
  if (thumbs == nullptr)
    return kThumbRadiusFallback;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  resolve_theme (self);
  return self->thumb_radius;
}

double
overview_thumbs_get_indicator_inner_radius (GtkWidget *thumbs)
{
  if (thumbs == nullptr)
    return std::max (kIndicatorRadiusFallback - kIndicatorWidthFallback, 1.0);
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  resolve_theme (self);
  return std::max (self->indicator_radius - self->indicator_width, 1.0);
}

int
overview_thumbs_get_drop_target (GtkWidget *thumbs)
{
  if (thumbs == nullptr)
    return -1;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  return self->drop_target;
}

gboolean
overview_thumbs_get_rect (GtkWidget *thumbs, int index, GdkRectangle *out)
{
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (index < 0 || index >= (int)self->pills.size () || out == nullptr)
    return FALSE;
  const ThumbRect &pill = self->pills[index];
  out->x = (int)pill.x;
  out->y = (int)pill.y;
  out->width = (int)pill.w;
  out->height = (int)pill.h;
  return TRUE;
}

double
overview_thumbs_get_scale (GtkWidget *thumbs)
{
  return WINOME_THUMBS (thumbs)->scale;
}

// Slide the accent indicator to a continuous workspace position during the
// switch animation (ThumbnailsBox follows the eased scroll adjustment);
// pass a negative value to snap back to the discrete active pill.
void
overview_thumbs_set_indicator_value (GtkWidget *thumbs, double value)
{
  if (thumbs == nullptr)
    return;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (std::abs (self->indicator_value - value) < 1e-4)
    return;
  self->indicator_value = value;
  if (gtk_widget_get_visible (thumbs))
    gtk_widget_queue_draw (thumbs);
}

void
overview_thumbs_set_active (GtkWidget *thumbs, int active)
{
  if (thumbs == nullptr)
    return;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (self->active == active)
    return;
  self->active = active;
  gtk_widget_queue_draw (thumbs);
}

void
overview_thumbs_set_transform (GtkWidget *thumbs, double scale,
                               double translate_y)
{
  if (thumbs == nullptr)
    return;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  const double clamped_scale = std::clamp (scale, 0.05, 2.0);
  if (std::abs (self->anim_scale - clamped_scale) < 0.002 &&
      std::abs (self->anim_translate_y - translate_y) < 0.25) {
    return;
  }
  self->anim_scale = clamped_scale;
  self->anim_translate_y = translate_y;
  gtk_widget_queue_draw (thumbs);
}

void
overview_thumbs_set_click_cb (GtkWidget *thumbs,
                              void (*cb) (int index, void *data), void *data)
{
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  self->click_cb = cb;
  self->click_data = data;
}

void
overview_thumbs_set_drop_target (GtkWidget *thumbs, int target_index)
{
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (self->drop_target != target_index) {
    self->drop_target = target_index;
    gtk_widget_queue_draw (thumbs);
  }
}

void
overview_thumbs_set_insert_drop_slot (GtkWidget *thumbs, int slot_index)
{
  if (thumbs == nullptr)
    return;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (self->insert_drop_slot != slot_index) {
    self->insert_drop_slot = slot_index;
    gtk_widget_queue_draw (thumbs);
  }
}

int
overview_thumbs_insert_drop_slot_at (GtkWidget *thumbs, double x, double y)
{
  if (thumbs == nullptr)
    return -1;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (!self->can_manage || self->pills.empty ())
    return -1;
  const double v_top = self->pills[0].y - self->padding - 6.0;
  const double v_bot =
      self->pills[0].y + self->pills[0].h + self->padding + 6.0;
  if (y < v_top || y > v_bot)
    return -1;

  // Narrow gap band before pill 0 or between adjacent pills [i-1, i].
  const double half_gap = std::max (self->spacing * 0.5 + 4.0, 9.0);
  if (x >= self->pills[0].x - self->padding - 12.0 &&
      x <= self->pills[0].x + 5.0) {
    return 0;
  }
  for (int i = 1; i < static_cast<int> (self->pills.size ()); ++i) {
    const ThumbRect &prev = self->pills[i - 1];
    const ThumbRect &next = self->pills[i];
    const double mid = 0.5 * ((prev.x + prev.w) + next.x);
    if (std::abs (x - mid) <= half_gap)
      return i;
  }
  return -1;
}

int
overview_thumbs_drop_target_at (GtkWidget *thumbs, double x, double y)
{
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (self->pills.empty ())
    return -1;

  const double v_top = self->pills[0].y - self->padding - 6.0;
  const double v_bot =
      self->pills[0].y + self->pills[0].h + self->padding + 6.0;
  if (y < v_top || y > v_bot)
    return -1;

  for (int i = 0; i < (int)self->pills.size (); ++i) {
    const ThumbRect &pill = self->pills[i];
    const double left =
        pill.x - (i == 0 ? self->padding + 10.0 : self->spacing * 0.5);
    const double right =
        pill.x + pill.w +
        (i + 1 == (int)self->pills.size () ? self->padding + 10.0
                                           : self->spacing * 0.5);
    if (x >= left && x <= right)
      return i;
  }
  return -1;
}

void
overview_thumbs_set_live_dwm_active (GtkWidget *thumbs, bool active)
{
  if (thumbs == nullptr)
    return;
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  if (self->live_dwm_active == active)
    return;
  self->live_dwm_active = active;
  gtk_widget_queue_draw (thumbs);
}

void
overview_thumbs_set_manage_cbs (GtkWidget *thumbs,
                                void (*on_add) (void *data),
                                void (*on_remove) (int index, void *data),
                                void *data)
{
  WinomeThumbs *self = WINOME_THUMBS (thumbs);
  self->add_cb = on_add;
  self->remove_cb = on_remove;
  self->manage_data = data;
}

}  // namespace winome
