// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "overview-app-grid-clip.h"
#include "app-grid.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace winome {

namespace {

typedef struct {
  GtkWidget parent_instance;
  void *owner;
  AppGridClipCallbacks callbacks;
  GtkWidget *child;
  int target_w;
  int target_h;
  double ui_scale;
  float slide_y;
  float transition_opacity;
  bool transition_active;
  GdkTexture *transition_tex;
  cairo_surface_t *transition_cairo;
  GdkTexture *cached_page0_tex;
  cairo_surface_t *cached_page0_cairo;
  uint64_t cached_page0_version;
  uint64_t cached_page0_upload_gen;
  int cached_page0_w;
  int cached_page0_h;
  int cached_page0_scale;
  double cached_page0_ui_scale;
  GdkTexture *cached_exit_tex;
  cairo_surface_t *cached_exit_cairo;
  int cached_exit_page;
  uint64_t cached_exit_version;
  uint64_t cached_exit_upload_gen;
  int cached_exit_w;
  int cached_exit_h;
  int cached_exit_scale;
  double cached_exit_ui_scale;
  guint capture_idle_source;
} WinomeAppGridClip;

typedef struct {
  GtkWidgetClass parent_class;
} WinomeAppGridClipClass;

#define WINOME_APP_GRID_CLIP(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST ((obj), winome_app_grid_clip_get_type (), \
                               WinomeAppGridClip))

G_DEFINE_TYPE (WinomeAppGridClip, winome_app_grid_clip, GTK_TYPE_WIDGET)

static void
winome_app_grid_clip_measure (GtkWidget *widget, GtkOrientation orientation,
                              int for_size, int *minimum, int *natural,
                              int *minimum_baseline, int *natural_baseline)
{
  (void)for_size;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (widget);
  int sz = (orientation == GTK_ORIENTATION_HORIZONTAL) ? self->target_w
                                                       : self->target_h;
  if (sz > 0) {
    *minimum = sz;
    *natural = sz;
  } else if (self->child != nullptr && gtk_widget_should_layout (self->child)) {
    gtk_widget_measure (self->child, orientation, for_size, minimum, natural,
                        nullptr, nullptr);
  } else {
    *minimum = 0;
    *natural = 0;
  }
  *minimum_baseline = -1;
  *natural_baseline = -1;
}

static void
winome_app_grid_clip_size_allocate (GtkWidget *widget, int width, int height,
                                    int baseline)
{
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (widget);
  if (self->child == nullptr || !gtk_widget_should_layout (self->child))
    return;
  // Keep child allocation static at (0,0) and apply slide_y purely inside
  // snapshot so 250ms transitions never trigger recursive layout/allocate passes.
  const double s = self->ui_scale;
  if (std::fabs (s - 1.0) < 0.005) {
    gtk_widget_allocate (self->child, width, height, baseline, nullptr);
    return;
  }
  const int cw = std::max (1, static_cast<int> (std::lround (width / s)));
  const int ch = std::max (1, static_cast<int> (std::lround (height / s)));
  GskTransform *xform =
      gsk_transform_scale (nullptr, static_cast<float> (s),
                           static_cast<float> (s));
  gtk_widget_allocate (self->child, cw, ch, -1, xform);
}

static void
winome_app_grid_clip_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (widget);
  const int w = gtk_widget_get_width (widget);
  const int h = gtk_widget_get_height (widget);
  if (w <= 0 || h <= 0)
    return;

  if (!self->transition_active) {
    if (self->child == nullptr || !gtk_widget_get_visible (self->child))
      return;
    if (std::abs (self->slide_y) > 0.5f) {
      graphene_rect_t clip_rect =
          GRAPHENE_RECT_INIT (0.0f, 0.0f, (float)w, (float)h);
      gtk_snapshot_push_clip (snapshot, &clip_rect);
      graphene_point_t pt = GRAPHENE_POINT_INIT (0.0f, self->slide_y);
      gtk_snapshot_save (snapshot);
      gtk_snapshot_translate (snapshot, &pt);
      gtk_widget_snapshot_child (widget, self->child, snapshot);
      gtk_snapshot_restore (snapshot);
      gtk_snapshot_pop (snapshot);
    } else {
      gtk_widget_snapshot_child (widget, self->child, snapshot);
    }
    return;
  }

  const float alpha = std::clamp (self->transition_opacity, 0.0f, 1.0f);
  if (alpha <= 0.004f)
    return;

  // Fast path: slide & fade a pre-cached GPU texture quad without touching the
  // live App Grid widget tree (zero re-entrant gsk_renderer_render_texture
  // stalls inside snapshot(), zero per-frame layout/FBO overhead).
  graphene_rect_t clip_rect =
      GRAPHENE_RECT_INIT (0.0f, 0.0f, (float)w, (float)h);
  gtk_snapshot_push_clip (snapshot, &clip_rect);
  if (self->transition_cairo != nullptr) {
    // Zero-copy Cairo fast path: paint the pre-rendered page-0 image surface
    // directly with cairo_paint_with_alpha() at integer-snapped Y so Pixman
    // stays on its fast SSE2 scanline blitter instead of fractional fetch.
    cairo_t *cr = gtk_snapshot_append_cairo (snapshot, &clip_rect);
    cairo_set_source_surface (cr, self->transition_cairo, 0.0,
                              std::round (self->slide_y));
    cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_FAST);
    if (alpha < 0.996f)
      cairo_paint_with_alpha (cr, alpha);
    else
      cairo_paint (cr);
    cairo_destroy (cr);
  } else if (self->transition_tex != nullptr) {
    if (alpha < 0.996f)
      gtk_snapshot_push_opacity (snapshot, alpha);
    graphene_rect_t dst =
        GRAPHENE_RECT_INIT (0.0f, self->slide_y, (float)w, (float)h);
    gtk_snapshot_append_scaled_texture (snapshot, self->transition_tex,
                                        GSK_SCALING_FILTER_LINEAR, &dst);
    if (alpha < 0.996f)
      gtk_snapshot_pop (snapshot);
  } else if (self->child != nullptr && gtk_widget_get_visible (self->child)) {
    // Cold fallback (first open before page-0 cache exists, or non-page-0):
    // slide the live child directly without wrapping it in a full-screen
    // GskOpacityNode offscreen FBO (which stalls integrated GPUs 100-180ms).
    graphene_point_t pt = GRAPHENE_POINT_INIT (0.0f, self->slide_y);
    gtk_snapshot_save (snapshot);
    gtk_snapshot_translate (snapshot, &pt);
    gtk_widget_snapshot_child (widget, self->child, snapshot);
    gtk_snapshot_restore (snapshot);
  }
  gtk_snapshot_pop (snapshot);
}

static void
app_grid_clip_cancel_capture (WinomeAppGridClip *self)
{
  if (self != nullptr && self->capture_idle_source != 0) {
    g_source_remove (self->capture_idle_source);
    self->capture_idle_source = 0;
  }
}

static void
winome_app_grid_clip_dispose (GObject *object)
{
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (object);
  self->owner = nullptr;
  app_grid_clip_cancel_capture (self);
  g_clear_object (&self->transition_tex);
  g_clear_pointer (&self->transition_cairo, cairo_surface_destroy);
  g_clear_object (&self->cached_page0_tex);
  g_clear_pointer (&self->cached_page0_cairo, cairo_surface_destroy);
  g_clear_object (&self->cached_exit_tex);
  g_clear_pointer (&self->cached_exit_cairo, cairo_surface_destroy);
  g_clear_pointer (&self->child, gtk_widget_unparent);
  G_OBJECT_CLASS (winome_app_grid_clip_parent_class)->dispose (object);
}

static void
winome_app_grid_clip_class_init (WinomeAppGridClipClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = winome_app_grid_clip_dispose;
  GtkWidgetClass *wclass = GTK_WIDGET_CLASS (klass);
  wclass->measure = winome_app_grid_clip_measure;
  wclass->size_allocate = winome_app_grid_clip_size_allocate;
  wclass->snapshot = winome_app_grid_clip_snapshot;
}

static void
winome_app_grid_clip_init (WinomeAppGridClip *self)
{
  self->owner = nullptr;
  self->callbacks = {};
  self->child = nullptr;
  self->target_w = 0;
  self->target_h = 0;
  self->ui_scale = 1.0;
  self->slide_y = 0.0f;
  self->transition_opacity = 1.0f;
  self->transition_active = false;
  self->transition_tex = nullptr;
  self->transition_cairo = nullptr;
  self->cached_page0_tex = nullptr;
  self->cached_page0_cairo = nullptr;
  self->cached_page0_version = 0;
  self->cached_page0_upload_gen = 0;
  self->cached_page0_w = 0;
  self->cached_page0_h = 0;
  self->cached_page0_scale = 0;
  self->cached_page0_ui_scale = 1.0;
  self->cached_exit_tex = nullptr;
  self->cached_exit_cairo = nullptr;
  self->cached_exit_page = -1;
  self->cached_exit_version = 0;
  self->cached_exit_upload_gen = 0;
  self->cached_exit_w = 0;
  self->cached_exit_h = 0;
  self->cached_exit_scale = 0;
  self->cached_exit_ui_scale = 1.0;
  self->capture_idle_source = 0;
  gtk_widget_set_overflow (GTK_WIDGET (self), GTK_OVERFLOW_VISIBLE);
}

static gboolean
app_grid_clip_capture_page0_cb (gpointer user_data)
{
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (user_data);
  self->capture_idle_source = 0;
  if (app_grid_clip_capture_page0_now (GTK_WIDGET (self), true) &&
      self->callbacks.on_page0_captured != nullptr) {
    self->callbacks.on_page0_captured (self->owner);
  }
  return G_SOURCE_REMOVE;
}

}  // namespace

GtkWidget *
app_grid_clip_new (GtkWidget *child, void *owner,
                   AppGridClipCallbacks callbacks)
{
  auto *clip = static_cast<WinomeAppGridClip *> (
      g_object_new (winome_app_grid_clip_get_type (), nullptr));
  clip->owner = owner;
  clip->callbacks = callbacks;
  clip->child = child;
  if (child != nullptr)
    gtk_widget_set_parent (child, GTK_WIDGET (clip));
  return GTK_WIDGET (clip);
}

void
app_grid_clip_clear_owner (GtkWidget *clip_widget)
{
  if (clip_widget == nullptr)
    return;
  WINOME_APP_GRID_CLIP (clip_widget)->owner = nullptr;
}

void
app_grid_clip_set_ui_scale (GtkWidget *clip_widget, double ui_scale)
{
  if (clip_widget == nullptr)
    return;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  double clamped = std::clamp (ui_scale, 0.5, 3.0);
  if (std::fabs (clamped - 1.0) < 0.01)
    clamped = 1.0;
  if (std::fabs (self->ui_scale - clamped) < 0.002)
    return;
  self->ui_scale = clamped;
  app_grid_clip_cancel_capture (self);
  g_clear_object (&self->transition_tex);
  g_clear_pointer (&self->transition_cairo, cairo_surface_destroy);
  g_clear_object (&self->cached_page0_tex);
  g_clear_pointer (&self->cached_page0_cairo, cairo_surface_destroy);
  self->cached_page0_version = 0;
  self->cached_page0_upload_gen = 0;
  g_clear_object (&self->cached_exit_tex);
  g_clear_pointer (&self->cached_exit_cairo, cairo_surface_destroy);
  self->cached_exit_page = -1;
  self->cached_exit_version = 0;
  self->cached_exit_upload_gen = 0;
  gtk_widget_queue_resize (clip_widget);
  gtk_widget_queue_draw (clip_widget);
}

double
app_grid_clip_get_ui_scale (GtkWidget *clip_widget)
{
  if (clip_widget == nullptr)
    return 1.0;
  return WINOME_APP_GRID_CLIP (clip_widget)->ui_scale;
}

void
app_grid_clip_set_bounds (GtkWidget *clip_widget, int w, int h)
{
  if (clip_widget == nullptr)
    return;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  if (self->target_w == w && self->target_h == h)
    return;
  self->target_w = w;
  self->target_h = h;
  app_grid_clip_cancel_capture (self);
  g_clear_object (&self->transition_tex);
  g_clear_pointer (&self->transition_cairo, cairo_surface_destroy);
  g_clear_object (&self->cached_page0_tex);
  g_clear_pointer (&self->cached_page0_cairo, cairo_surface_destroy);
  self->cached_page0_version = 0;
  self->cached_page0_upload_gen = 0;
  g_clear_object (&self->cached_exit_tex);
  g_clear_pointer (&self->cached_exit_cairo, cairo_surface_destroy);
  self->cached_exit_page = -1;
  self->cached_exit_version = 0;
  self->cached_exit_upload_gen = 0;
  gtk_widget_set_size_request (clip_widget, w, h);
  gtk_widget_queue_resize (clip_widget);
}

// Capture page 0 into a persistent CPU/GPU surface OUTSIDE snapshot() so every
// subsequent transition slides & fades a single cached quad (on DirectComposition
// GPU when active, or Pixman SSE2 fallback) with zero capture latency.
bool
app_grid_clip_capture_page0_now (GtkWidget *clip_widget, bool check_owner_idle,
                                 bool allow_any_page)
{
  if (clip_widget == nullptr)
    return false;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  if (self->child == nullptr || self->transition_active)
    return false;
  if (check_owner_idle && self->callbacks.can_capture != nullptr &&
      !self->callbacks.can_capture (self->owner)) {
    return false;
  }
  if (self->owner != nullptr &&
      self->callbacks.owner_unobstructed != nullptr &&
      !self->callbacks.owner_unobstructed (self->owner)) {
    return false;
  }
  GtkWidget *widget = GTK_WIDGET (self);
  const int cur_page = app_grid_current_page (self->child);
  if (!gtk_widget_get_visible (widget) ||
      !gtk_widget_get_visible (self->child) ||
      !gtk_widget_get_mapped (widget) ||
      !gtk_widget_get_mapped (self->child) ||
      gtk_widget_get_opacity (widget) < 0.995 ||
      (!allow_any_page && cur_page != 0) ||
      !app_grid_is_ready_for_snapshot (self->child)) {
    return false;
  }
  const int w = gtk_widget_get_width (widget);
  const int h = gtk_widget_get_height (widget);
  if (w <= 0 || h <= 0 || gtk_widget_get_width (self->child) <= 0 ||
      gtk_widget_get_height (self->child) <= 0) {
    return false;
  }
  const int scale = std::clamp (gtk_widget_get_scale_factor (widget), 1, 2);
  const uint64_t ver = app_grid_visual_version (self->child);
  if (cur_page == 0) {
    if ((self->cached_page0_cairo != nullptr || self->cached_page0_tex != nullptr) &&
        self->cached_page0_w == w && self->cached_page0_h == h &&
        self->cached_page0_scale == scale &&
        std::fabs (self->cached_page0_ui_scale - self->ui_scale) < 0.002 &&
        self->cached_page0_version == ver) {
      return true;
    }
  } else {
    if ((self->cached_exit_cairo != nullptr || self->cached_exit_tex != nullptr) &&
        self->cached_exit_page == cur_page &&
        self->cached_exit_w == w && self->cached_exit_h == h &&
        self->cached_exit_scale == scale &&
        std::fabs (self->cached_exit_ui_scale - self->ui_scale) < 0.002 &&
        self->cached_exit_version == ver) {
      return true;
    }
  }
  GtkNative *native = gtk_widget_get_native (widget);
  GskRenderer *renderer =
      native != nullptr ? gtk_native_get_renderer (native) : nullptr;
  if (renderer == nullptr)
    return false;

  // Strip any transient hover/focus flags before capturing the resting page
  // texture so an incidental cursor hover or focus highlight is never baked
  // into future enter/exit App Grid transitions.
  app_grid_clear_transient_tile_states (self->child);

  GtkSnapshot *cap = gtk_snapshot_new ();
  if (scale > 1)
    gtk_snapshot_scale (cap, (float)scale, (float)scale);
  gtk_widget_snapshot_child (widget, self->child, cap);
  GskRenderNode *node = gtk_snapshot_free_to_node (cap);
  if (node == nullptr)
    return false;
  graphene_rect_t bounds = GRAPHENE_RECT_INIT (
      0.0f, 0.0f, (float)(w * scale), (float)(h * scale));
  GdkTexture *tex = gsk_renderer_render_texture (renderer, node, &bounds);
  gsk_render_node_unref (node);
  if (tex == nullptr)
    return false;

  GdkTexture **dst_tex =
      (cur_page == 0) ? &self->cached_page0_tex : &self->cached_exit_tex;
  cairo_surface_t **dst_cairo =
      (cur_page == 0) ? &self->cached_page0_cairo : &self->cached_exit_cairo;
  uint64_t *dst_upload_gen = (cur_page == 0) ? &self->cached_page0_upload_gen
                                             : &self->cached_exit_upload_gen;
  g_clear_object (dst_tex);
  g_clear_pointer (dst_cairo, cairo_surface_destroy);
  const char *rtype = G_OBJECT_TYPE_NAME (renderer);
  const bool is_cairo =
      (rtype != nullptr && std::strstr (rtype, "Cairo") != nullptr);
  if (is_cairo) {
    const int tw = gdk_texture_get_width (tex);
    const int th = gdk_texture_get_height (tex);
    cairo_surface_t *surf =
        (tw > 0 && th > 0)
            ? cairo_image_surface_create (CAIRO_FORMAT_ARGB32, tw, th)
            : nullptr;
    if (surf != nullptr &&
        cairo_surface_status (surf) == CAIRO_STATUS_SUCCESS) {
      const int stride = cairo_image_surface_get_stride (surf);
      unsigned char *dst = cairo_image_surface_get_data (surf);
      gdk_texture_download (tex, dst, static_cast<gsize> (stride));
      cairo_surface_mark_dirty (surf);
      cairo_surface_set_device_scale (surf, (double)scale, (double)scale);
      *dst_cairo = surf;
      static uint64_t s_ag_upload_gen = 0;
      *dst_upload_gen = ++s_ag_upload_gen;
      g_object_unref (tex);
    } else {
      if (surf != nullptr)
        cairo_surface_destroy (surf);
      *dst_tex = tex;
      *dst_upload_gen = 0;
    }
  } else {
    *dst_tex = tex;
    *dst_upload_gen = 0;
  }
  if (cur_page == 0) {
    self->cached_page0_w = w;
    self->cached_page0_h = h;
    self->cached_page0_scale = scale;
    self->cached_page0_ui_scale = self->ui_scale;
    self->cached_page0_version = ver;
  } else {
    self->cached_exit_page = cur_page;
    self->cached_exit_w = w;
    self->cached_exit_h = h;
    self->cached_exit_scale = scale;
    self->cached_exit_ui_scale = self->ui_scale;
    self->cached_exit_version = ver;
  }
  return true;
}

cairo_surface_t *
app_grid_clip_get_cached_page0_cairo (GtkWidget *clip_widget,
                                      uint64_t *out_version)
{
  if (out_version != nullptr)
    *out_version = 0;
  if (clip_widget == nullptr)
    return nullptr;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  if (self->child == nullptr)
    return nullptr;
  const int cur_page = app_grid_current_page (self->child);
  const int scale =
      std::clamp (gtk_widget_get_scale_factor (clip_widget), 1, 2);
  const uint64_t ver = app_grid_visual_version (self->child);
  if (cur_page == 0) {
    if (self->cached_page0_cairo == nullptr ||
        self->cached_page0_w != self->target_w ||
        self->cached_page0_h != self->target_h ||
        self->cached_page0_scale != scale ||
        std::fabs (self->cached_page0_ui_scale - self->ui_scale) >= 0.002 ||
        self->cached_page0_version != ver ||
        self->cached_page0_upload_gen == 0) {
      return nullptr;
    }
    if (out_version != nullptr)
      *out_version = self->cached_page0_upload_gen;
    return self->cached_page0_cairo;
  }
  if (self->cached_exit_cairo == nullptr ||
      self->cached_exit_page != cur_page ||
      self->cached_exit_w != self->target_w ||
      self->cached_exit_h != self->target_h ||
      self->cached_exit_scale != scale ||
      std::fabs (self->cached_exit_ui_scale - self->ui_scale) >= 0.002 ||
      self->cached_exit_version != ver ||
      self->cached_exit_upload_gen == 0) {
    return nullptr;
  }
  if (out_version != nullptr)
    *out_version = self->cached_exit_upload_gen;
  return self->cached_exit_cairo;
}

void
app_grid_clip_schedule_page0_capture (GtkWidget *clip_widget)
{
  if (clip_widget == nullptr)
    return;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  if (self->child == nullptr || app_grid_current_page (self->child) != 0)
    return;
  const int w = gtk_widget_get_width (clip_widget);
  const int h = gtk_widget_get_height (clip_widget);
  const int scale =
      std::clamp (gtk_widget_get_scale_factor (clip_widget), 1, 2);
  const uint64_t ver = app_grid_visual_version (self->child);
  if ((self->cached_page0_cairo != nullptr || self->cached_page0_tex != nullptr) &&
      self->cached_page0_w == w && self->cached_page0_h == h &&
      self->cached_page0_scale == scale &&
      std::fabs (self->cached_page0_ui_scale - self->ui_scale) < 0.002 &&
      self->cached_page0_version == ver) {
    return;
  }
  app_grid_clip_cancel_capture (self);
  self->capture_idle_source = g_idle_add_full (
      G_PRIORITY_DEFAULT_IDLE, app_grid_clip_capture_page0_cb, self, nullptr);
}

// Begin a transition on WinomeAppGridClip. Returns true when a valid cached
// page-0 texture/surface was bound (so the caller can keep g_app_grid hidden
// until t>=1.0 and skip all App Grid widget-tree layout/draw work during
// animation).
bool
app_grid_clip_begin_transition (GtkWidget *clip_widget, double opacity,
                                double slide_y)
{
  if (clip_widget == nullptr)
    return false;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  app_grid_clip_cancel_capture (self);
  g_clear_object (&self->transition_tex);
  g_clear_pointer (&self->transition_cairo, cairo_surface_destroy);

  const int cur_page =
      self->child != nullptr ? app_grid_current_page (self->child) : 0;
  if (cur_page > 0 && self->child != nullptr &&
      gtk_widget_get_visible (self->child)) {
    app_grid_clip_capture_page0_now (clip_widget, false, true);
  }

  const int scale =
      std::clamp (gtk_widget_get_scale_factor (clip_widget), 1, 2);
  const uint64_t ver =
      self->child != nullptr ? app_grid_visual_version (self->child) : 0;
  if (cur_page == 0) {
    const bool has_cached = (self->cached_page0_cairo != nullptr ||
                             self->cached_page0_tex != nullptr);
    const bool can_use_cache =
        (has_cached && self->child != nullptr &&
         self->cached_page0_w == self->target_w &&
         self->cached_page0_h == self->target_h &&
         self->cached_page0_scale == scale &&
         self->cached_page0_version == ver &&
         std::fabs (self->cached_page0_ui_scale - self->ui_scale) < 0.002);
    if (can_use_cache) {
      if (self->cached_page0_cairo != nullptr) {
        self->transition_cairo =
            cairo_surface_reference (self->cached_page0_cairo);
      } else if (self->cached_page0_tex != nullptr) {
        self->transition_tex =
            GDK_TEXTURE (g_object_ref (self->cached_page0_tex));
      }
    }
  } else {
    const bool has_cached = (self->cached_exit_cairo != nullptr ||
                             self->cached_exit_tex != nullptr);
    const bool can_use_cache =
        (has_cached && self->child != nullptr &&
         self->cached_exit_page == cur_page &&
         self->cached_exit_w == self->target_w &&
         self->cached_exit_h == self->target_h &&
         self->cached_exit_scale == scale &&
         self->cached_exit_version == ver &&
         std::fabs (self->cached_exit_ui_scale - self->ui_scale) < 0.002);
    if (can_use_cache) {
      if (self->cached_exit_cairo != nullptr) {
        self->transition_cairo =
            cairo_surface_reference (self->cached_exit_cairo);
      } else if (self->cached_exit_tex != nullptr) {
        self->transition_tex =
            GDK_TEXTURE (g_object_ref (self->cached_exit_tex));
      }
    }
  }

  self->transition_active = true;
  self->transition_opacity =
      static_cast<float> (std::clamp (opacity, 0.0, 1.0));
  self->slide_y = static_cast<float> (slide_y);
  gtk_widget_queue_draw (clip_widget);
  return self->transition_cairo != nullptr || self->transition_tex != nullptr;
}

void
app_grid_clip_set_transition (GtkWidget *clip_widget, bool active,
                              double opacity, double slide_y,
                              bool invalidate_cache)
{
  if (clip_widget == nullptr)
    return;
  WinomeAppGridClip *self = WINOME_APP_GRID_CLIP (clip_widget);
  const float alpha = static_cast<float> (std::clamp (opacity, 0.0, 1.0));
  const float sy = static_cast<float> (slide_y);
  if (!active || invalidate_cache) {
    g_clear_object (&self->transition_tex);
    g_clear_pointer (&self->transition_cairo, cairo_surface_destroy);
  }
  const bool changed =
      (self->transition_active != active) ||
      (std::abs (self->transition_opacity - alpha) > 0.004f) ||
      (std::abs (self->slide_y - sy) > 0.25f);
  self->transition_active = active;
  self->transition_opacity = alpha;
  self->slide_y = sy;
  if (changed)
    gtk_widget_queue_draw (clip_widget);
}

void
app_grid_clip_trim_idle_cache (GtkWidget *clip_widget, int64_t max_pixels)
{
  if (clip_widget == nullptr)
    return;
  WinomeAppGridClip *clip = WINOME_APP_GRID_CLIP (clip_widget);
  app_grid_clip_cancel_capture (clip);
  const int64_t cache_px =
      static_cast<int64_t> (clip->cached_page0_w) *
      static_cast<int64_t> (clip->cached_page0_h) *
      static_cast<int64_t> (std::max (clip->cached_page0_scale, 1)) *
      static_cast<int64_t> (std::max (clip->cached_page0_scale, 1));
  if (cache_px > max_pixels) {
    g_clear_object (&clip->cached_page0_tex);
    g_clear_pointer (&clip->cached_page0_cairo, cairo_surface_destroy);
    clip->cached_page0_version = 0;
  }
  g_clear_object (&clip->cached_exit_tex);
  g_clear_pointer (&clip->cached_exit_cairo, cairo_surface_destroy);
  clip->cached_exit_page = -1;
  clip->cached_exit_version = 0;
  clip->cached_exit_upload_gen = 0;
}

}  // namespace winome
