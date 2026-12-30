// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "overview-chrome-render.h"
#include "cairo-utils.h"
#include "st-engine.h"

#include <pango/pangocairo.h>

#include <algorithm>
#include <cmath>

namespace winome {

cairo_surface_t *
render_icon_chrome_surface (GdkTexture *texture, int icon_px, int pad_px,
                            int scale)
{
  const int total = icon_px + 2 * pad_px;
  if (texture == nullptr || total <= 0)
    return nullptr;
  const int tw = gdk_texture_get_width (texture);
  const int th = gdk_texture_get_height (texture);
  if (tw <= 0 || th <= 0)
    return nullptr;

  cairo_surface_t *src =
      cairo_image_surface_create (CAIRO_FORMAT_ARGB32, tw, th);
  if (src == nullptr || cairo_surface_status (src) != CAIRO_STATUS_SUCCESS) {
    if (src != nullptr)
      cairo_surface_destroy (src);
    return nullptr;
  }
  gdk_texture_download (
      texture, cairo_image_surface_get_data (src),
      static_cast<gsize> (cairo_image_surface_get_stride (src)));
  cairo_surface_mark_dirty (src);

  cairo_surface_t *dst =
      cairo_image_surface_create (CAIRO_FORMAT_ARGB32, total, total);
  if (dst == nullptr || cairo_surface_status (dst) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy (src);
    if (dst != nullptr)
      cairo_surface_destroy (dst);
    return nullptr;
  }

  cairo_t *cr = cairo_create (dst);
  cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.0);
  cairo_paint (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_OVER);

  const double sx = static_cast<double> (icon_px) / static_cast<double> (tw);
  const double sy = static_cast<double> (icon_px) / static_cast<double> (th);
  const double sc = std::min (sx, sy);
  const double dw = tw * sc;
  const double dh = th * sc;
  const double ox = pad_px + (icon_px - dw) * 0.5;
  const double oy = pad_px + (icon_px - dh) * 0.5;

  // Soft two-pass drop shadow matching GNOME `.icon-dropshadow`.
  const double dy_off = 2.0 * std::max (scale, 1);
  const double spread = 1.5 * std::max (scale, 1);
  const struct ShadowPass {
    double dx;
    double dy;
    double alpha;
  } passes[] = {
      {-spread, dy_off, 0.09},
      {spread, dy_off, 0.09},
      {0.0, dy_off + spread, 0.14},
      {0.0, dy_off, 0.22},
  };
  for (const auto &sp : passes) {
    cairo_save (cr);
    cairo_translate (cr, ox + sp.dx, oy + sp.dy);
    cairo_scale (cr, sc, sc);
    cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, sp.alpha);
    cairo_mask_surface (cr, src, 0.0, 0.0);
    cairo_restore (cr);
  }

  cairo_save (cr);
  cairo_translate (cr, ox, oy);
  cairo_scale (cr, sc, sc);
  cairo_set_source_surface (cr, src, 0.0, 0.0);
  cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_GOOD);
  cairo_paint (cr);
  cairo_restore (cr);

  cairo_destroy (cr);
  cairo_surface_destroy (src);
  return dst;
}

cairo_surface_t *
render_window_border_surface (int inner_w_px, int inner_h_px, int pad_px,
                              int scale, bool focused)
{
  const int sc = std::max (scale, 1);
  const int total_w = inner_w_px + 2 * pad_px;
  const int total_h = inner_h_px + 2 * pad_px;
  if (inner_w_px <= 4 || inner_h_px <= 4 || total_w <= 4 || total_h <= 4)
    return nullptr;

  cairo_surface_t *surf =
      cairo_image_surface_create (CAIRO_FORMAT_ARGB32, total_w, total_h);
  if (surf == nullptr || cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
    if (surf != nullptr)
      cairo_surface_destroy (surf);
    return nullptr;
  }

  cairo_t *cr = cairo_create (surf);
  cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.0);
  cairo_paint (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_OVER);

  const double r_base =
      std::min ({8.0 * sc, inner_w_px * 0.25, inner_h_px * 0.25});

  GdkRGBA col = focused ? GdkRGBA{0.208f, 0.518f, 0.894f, 0.92f}
                        : GdkRGBA{1.0f, 1.0f, 1.0f, 0.36f};
  if (focused) {
    if (StEngine *eng = StEngine::get ()) {
      StEngine::Node node (*eng, nullptr, "", "workspace-thumbnail-indicator", "");
      std::string parsed_s;
      GdkRGBA parsed{};
      if (node.lookup_color ("border-color", &parsed_s) &&
          gdk_rgba_parse (&parsed, parsed_s.c_str ()) && parsed.alpha > 0.05f) {
        col = parsed;
        col.alpha = std::max (col.alpha, 0.88f);
      }
    }
  }

  const double stroke_w = (focused ? 2.5 : 1.75) * sc;
  const double halo_w = (focused ? 5.5 : 4.0) * sc;
  const double bx = static_cast<double> (pad_px) - stroke_w * 0.5;
  const double by = static_cast<double> (pad_px) - stroke_w * 0.5;
  const double bw = static_cast<double> (inner_w_px) + stroke_w;
  const double bh = static_cast<double> (inner_h_px) + stroke_w;

  // Soft outer glow halo around the preview frame.
  cairo_add_rounded_rect (cr, bx, by, bw, bh, r_base + stroke_w * 0.5);
  cairo_set_source_rgba (cr, col.red, col.green, col.blue,
                         focused ? 0.26 : 0.11);
  cairo_set_line_width (cr, halo_w);
  cairo_stroke (cr);

  // Crisp rounded border line.
  cairo_add_rounded_rect (cr, bx, by, bw, bh, r_base + stroke_w * 0.5);
  cairo_set_source_rgba (cr, col.red, col.green, col.blue, col.alpha);
  cairo_set_line_width (cr, stroke_w);
  cairo_stroke (cr);

  // Punch out the interior so the DWM thumbnail stays 100% untouched.
  cairo_set_operator (cr, CAIRO_OPERATOR_CLEAR);
  cairo_add_rounded_rect (cr, static_cast<double> (pad_px),
                          static_cast<double> (pad_px),
                          static_cast<double> (inner_w_px),
                          static_cast<double> (inner_h_px),
                          std::max (r_base - 1.0 * sc, 2.0));
  cairo_fill (cr);

  cairo_destroy (cr);
  return surf;
}

cairo_surface_t *
render_pill_chrome_surface (const char *css_class, const std::string &text,
                            int max_w_log, int scale, int *out_w_px,
                            int *out_h_px)
{
  if (text.empty () || max_w_log <= 24)
    return nullptr;

  GdkRGBA bg = {0.0f, 0.0f, 0.0f, 0.90f};
  GdkRGBA border = {1.0f, 1.0f, 1.0f, 0.10f};
  GdkRGBA fg = {1.0f, 1.0f, 1.0f, 1.0f};
  double pad_x = 12.0;
  double pad_y = 6.0;
  double font_px = 13.0;
  double border_w = 1.0;

  if (StEngine *eng = StEngine::get ()) {
    StEngine::Node node (*eng, nullptr, "", css_class, "");
    std::string col;
    GdkRGBA parsed{};
    if (node.lookup_color ("background-color", &col) &&
        gdk_rgba_parse (&parsed, col.c_str ())) {
      bg = parsed;
    }
    if (node.lookup_color ("border-color", &col) &&
        gdk_rgba_parse (&parsed, col.c_str ())) {
      border = parsed;
    }
    if (node.lookup_color ("color", &col) &&
        gdk_rgba_parse (&parsed, col.c_str ())) {
      fg = parsed;
    }
    double v = 0.0;
    if (node.lookup_length ("padding-left", &v) && v > 0.0)
      pad_x = v;
    if (node.lookup_length ("padding-top", &v) && v > 0.0)
      pad_y = v;
    if (node.lookup_length ("font-size", &v) && v >= 8.0)
      font_px = v;
    if (node.lookup_length ("border-width", &v) && v >= 0.0)
      border_w = v;
  }

  // Measure text via Pango-Cairo at logical resolution, then render crisp at
  // physical @scale DPI.
  cairo_surface_t *probe =
      cairo_image_surface_create (CAIRO_FORMAT_ARGB32, 1, 1);
  if (probe == nullptr)
    return nullptr;
  cairo_t *pcr = cairo_create (probe);
  PangoLayout *play = pango_cairo_create_layout (pcr);
  PangoFontDescription *fd = pango_font_description_from_string ("Sans");
  pango_font_description_set_weight (fd, PANGO_WEIGHT_BOLD);
  pango_font_description_set_absolute_size (
      fd, font_px * static_cast<double> (PANGO_SCALE));
  pango_layout_set_font_description (play, fd);
  pango_layout_set_single_paragraph_mode (play, TRUE);
  pango_layout_set_height (play, -1);
  pango_layout_set_ellipsize (play, PANGO_ELLIPSIZE_END);
  const int max_text_w =
      std::max (16, max_w_log - static_cast<int> (2.0 * pad_x + 4.0));
  pango_layout_set_width (play, max_text_w * PANGO_SCALE);
  pango_layout_set_text (play, text.c_str (), -1);

  int tw = 0, th = 0;
  pango_layout_get_pixel_size (play, &tw, &th);
  g_object_unref (play);
  cairo_destroy (pcr);
  cairo_surface_destroy (probe);

  if (tw <= 0 || th <= 0) {
    pango_font_description_free (fd);
    return nullptr;
  }

  const int pill_w_log = std::clamp (
      static_cast<int> (std::ceil (tw + 2.0 * pad_x + 2.0)), 24, max_w_log);
  const int pill_h_log =
      std::max (18, static_cast<int> (std::ceil (th + 2.0 * pad_y + 2.0)));
  const int w_px = pill_w_log * scale;
  const int h_px = pill_h_log * scale;

  cairo_surface_t *surf =
      cairo_image_surface_create (CAIRO_FORMAT_ARGB32, w_px, h_px);
  if (surf == nullptr || cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
    pango_font_description_free (fd);
    if (surf != nullptr)
      cairo_surface_destroy (surf);
    return nullptr;
  }

  cairo_t *cr = cairo_create (surf);
  cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.0);
  cairo_paint (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_OVER);
  cairo_scale (cr, static_cast<double> (scale), static_cast<double> (scale));

  const double inset = 0.5;
  const double rw = static_cast<double> (pill_w_log) - 2.0 * inset;
  const double rh = static_cast<double> (pill_h_log) - 2.0 * inset;

  cairo_add_rounded_rect (cr, inset, inset, rw, rh, rh * 0.5);
  cairo_set_source_rgba (cr, bg.red, bg.green, bg.blue, bg.alpha);
  cairo_fill_preserve (cr);
  if (border_w > 0.0 && border.alpha > 0.001f) {
    cairo_set_source_rgba (cr, border.red, border.green, border.blue,
                           border.alpha);
    cairo_set_line_width (cr, border_w);
    cairo_stroke (cr);
  } else {
    cairo_new_path (cr);
  }

  PangoLayout *lay = pango_cairo_create_layout (cr);
  pango_layout_set_font_description (lay, fd);
  pango_layout_set_single_paragraph_mode (lay, TRUE);
  pango_layout_set_height (lay, -1);
  pango_layout_set_ellipsize (lay, PANGO_ELLIPSIZE_END);
  pango_layout_set_width (lay, max_text_w * PANGO_SCALE);
  pango_layout_set_text (lay, text.c_str (), -1);
  int ltw = 0, lth = 0;
  pango_layout_get_pixel_size (lay, &ltw, &lth);
  const double tx = (static_cast<double> (pill_w_log) - ltw) * 0.5;
  const double ty = (static_cast<double> (pill_h_log) - lth) * 0.5;
  cairo_move_to (cr, tx, ty);
  cairo_set_source_rgba (cr, fg.red, fg.green, fg.blue, fg.alpha);
  pango_cairo_show_layout (cr, lay);

  g_object_unref (lay);
  pango_font_description_free (fd);
  cairo_destroy (cr);

  if (out_w_px != nullptr)
    *out_w_px = w_px;
  if (out_h_px != nullptr)
    *out_h_px = h_px;
  return surf;
}

cairo_surface_t *
render_thumb_badges_surface (const std::vector<RemoteBadgeOverlayItem> &items,
                             int box_w_log, int box_h_log, int scale)
{
  const int w_px = box_w_log * scale;
  const int h_px = box_h_log * scale;
  if (items.empty () || w_px <= 0 || h_px <= 0)
    return nullptr;

  cairo_surface_t *surf =
      cairo_image_surface_create (CAIRO_FORMAT_ARGB32, w_px, h_px);
  if (surf == nullptr || cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
    if (surf != nullptr)
      cairo_surface_destroy (surf);
    return nullptr;
  }

  cairo_t *cr = cairo_create (surf);
  cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.0);
  cairo_paint (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_OVER);
  cairo_scale (cr, static_cast<double> (scale), static_cast<double> (scale));

  PangoLayout *lay = pango_cairo_create_layout (cr);
  PangoFontDescription *fd = pango_font_description_from_string ("Sans Bold 8");
  pango_layout_set_font_description (lay, fd);

  for (const auto &it : items) {
    pango_layout_set_text (lay, it.label.c_str (), -1);
    int lw = 0, lh = 0;
    pango_layout_get_pixel_size (lay, &lw, &lh);
    const double bx = it.x;
    const double by = it.y;
    const double px = bx - 3.0;
    const double py = by - 1.5;
    const double pw = static_cast<double> (lw) + 6.0;
    const double ph = static_cast<double> (lh) + 3.0;

    cairo_add_rounded_rect (cr, px, py, pw, ph, 4.0);
    cairo_set_source_rgba (cr, 0.08, 0.09, 0.11, 0.84);
    cairo_fill (cr);

    cairo_move_to (cr, bx, by);
    cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.98);
    pango_cairo_show_layout (cr, lay);
  }
  pango_font_description_free (fd);
  g_object_unref (lay);
  cairo_destroy (cr);
  return surf;
}

}  // namespace winome
