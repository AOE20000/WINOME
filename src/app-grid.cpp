// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// In-host GNOME Shell App Grid (appDisplay.js / iconGrid.js / _app-grid.scss):
// - Independent persistent page & folder layout (%LOCALAPPDATA%\WINOME\app-grid-layout.json)
// - Full pointer drag-and-drop: intra/cross-page reorder, app-onto-app folder creation,
//   app-onto-folder addition, drag edge-dwell page flip (+ new trailing page),
//   folder internal reorder, and drag-out-of-folder with automatic dissolution
// - Full AppFolderDialog: 3x3 paginated FolderGrid, working inline folder rename,
//   folder context menu (Open / Rename / Ungroup), and warm zero-reload icon caching.

#include "app-grid.h"
#include "app-grid-layout.h"
#include "app-index.h"
#include "cairo-utils.h"
#include "config.h"
#include "dcomp-wallpaper-layer.h"
#include "anim-driver.h"
#include "easing.h"
#include "fonts.h"
#include "host-utils.h"
#include "i18n.h"
#include "jump-list.h"
#include "monitor-manager.h"
#include "notifications.h"
#include "overview-secondary.h"
#include "plugin-host.h"
#include "shell-context-menu.h"
#include "shell-layer-manager.h"
#include "shell-long-press-drag.h"
#include "shell-touch-compat.h"
#include "st-engine.h"
#include "swipe-tracker.h"
#include "ui-scale.h"
#include "virtual-desktop.h"

#include <dwmapi.h>
#include <gdk/win32/gdkwin32.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace winome {

namespace {

constexpr int kFolderCols = 3;
constexpr int kFolderRows = 3;
constexpr int kFolderPageSize = kFolderCols * kFolderRows;
constexpr double kDragStartThresholdPx = 8.0;
constexpr guint kEdgeDwellFlipMs = 500;
constexpr guint kDelayedMoveTimeoutMs = 200;    // GNOME appDisplay.js DELAYED_MOVE_TIMEOUT
constexpr guint kFolderPreviewDelayMs = 500;    // GNOME appDisplay.js AppIcon._setHoveringByDnd
constexpr double kFolderSubiconFraction = 0.4;  // GNOME appDisplay.js FOLDER_SUBICON_FRACTION
constexpr double kDividerLeewayPx = 20.0;       // GNOME iconGrid.js LEFT/RIGHT_DIVIDER_LEEWAY
constexpr double kIconPositionDelayMs = 10.0;   // GNOME iconGrid.js ICON_POSITION_DELAY
constexpr double kIconMoveDurationMs = 200.0;   // GNOME animateIconPosition EASE_OUT_QUAD
constexpr double kFolderDialogAnimMs = 200.0;   // GNOME appDisplay.js FOLDER_DIALOG_ANIMATION_TIME
constexpr double kEdgeHintWidthPx = 72.0;

inline AnimPolicy
current_grid_anim_policy (void)
{
  const WinomeConfig &cfg = get_config ();
  return AnimPolicy::make (cfg.animations_enabled, cfg.animation_speed_percent);
}

// Lightweight texture widget rendering cached app icons with GPU linear
// downscaling so 2x HiDPI icons never look pixelated or blurry.
struct WinomeAppIcon {
  GtkWidget parent_instance;
  GdkTexture *texture;
  GtkIconPaintable *fallback;
  int icon_size;
  double icon_scale;
};

struct WinomeAppIconClass {
  GtkWidgetClass parent_class;
};

#define WINOME_APP_ICON(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST ((obj), winome_app_icon_get_type (), WinomeAppIcon))

G_DEFINE_TYPE (WinomeAppIcon, winome_app_icon, GTK_TYPE_WIDGET)

void
winome_app_icon_measure (GtkWidget *widget,
                         GtkOrientation orientation G_GNUC_UNUSED,
                         int for_size G_GNUC_UNUSED, int *minimum,
                         int *natural, int *minimum_baseline,
                         int *natural_baseline)
{
  WinomeAppIcon *self = WINOME_APP_ICON (widget);
  int sz = self->icon_size > 0 ? self->icon_size : 64;
  if (minimum != nullptr)
    *minimum = sz;
  if (natural != nullptr)
    *natural = sz;
  if (minimum_baseline != nullptr)
    *minimum_baseline = -1;
  if (natural_baseline != nullptr)
    *natural_baseline = -1;
}

void
winome_app_icon_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  WinomeAppIcon *self = WINOME_APP_ICON (widget);
  int w = gtk_widget_get_width (widget);
  int h = gtk_widget_get_height (widget);
  if (w <= 0 || h <= 0)
    return;

  const double sc = std::clamp (self->icon_scale, 0.1, 2.0);
  const bool scaled = std::abs (sc - 1.0) > 1e-3;
  if (scaled) {
    gtk_snapshot_save (snapshot);
    graphene_point_t p_in = GRAPHENE_POINT_INIT (w * 0.5f, h * 0.5f);
    graphene_point_t p_out = GRAPHENE_POINT_INIT (-w * 0.5f, -h * 0.5f);
    gtk_snapshot_translate (snapshot, &p_in);
    gtk_snapshot_scale (snapshot, static_cast<float> (sc),
                        static_cast<float> (sc));
    gtk_snapshot_translate (snapshot, &p_out);
  }

  if (self->texture != nullptr) {
    double tw = gdk_texture_get_width (self->texture);
    double th = gdk_texture_get_height (self->texture);
    if (tw > 0.0 && th > 0.0) {
      double s = std::min ((double)w / tw, (double)h / th);
      double dw = tw * s;
      double dh = th * s;
      graphene_rect_t r;
      graphene_rect_init (&r, (float)((w - dw) * 0.5), (float)((h - dh) * 0.5),
                          (float)dw, (float)dh);
      gtk_snapshot_append_scaled_texture (
          snapshot, self->texture, GSK_SCALING_FILTER_LINEAR, &r);
    }
    if (scaled)
      gtk_snapshot_restore (snapshot);
    return;
  }

  if (self->fallback == nullptr) {
    GtkIconTheme *theme =
        gtk_icon_theme_get_for_display (gtk_widget_get_display (widget));
    if (theme != nullptr) {
      int scale = std::max (gtk_widget_get_scale_factor (widget), 1);
      int sz = std::max (std::min (w, h), 16);
      self->fallback = gtk_icon_theme_lookup_icon (
          theme, "application-x-executable-symbolic", nullptr, sz, scale,
          GTK_TEXT_DIR_NONE, GTK_ICON_LOOKUP_FORCE_SYMBOLIC);
    }
  }
  if (self->fallback != nullptr) {
    if (GTK_IS_SYMBOLIC_PAINTABLE (self->fallback)) {
      GdkRGBA fg{};
      gtk_widget_get_color (widget, &fg);
      gtk_symbolic_paintable_snapshot_symbolic (
          GTK_SYMBOLIC_PAINTABLE (self->fallback), snapshot, w, h, &fg, 1);
    } else {
      gdk_paintable_snapshot (GDK_PAINTABLE (self->fallback), snapshot, w, h);
    }
  }
  if (scaled)
    gtk_snapshot_restore (snapshot);
}

void
winome_app_icon_dispose (GObject *object)
{
  WinomeAppIcon *self = WINOME_APP_ICON (object);
  g_clear_object (&self->texture);
  g_clear_object (&self->fallback);
  G_OBJECT_CLASS (winome_app_icon_parent_class)->dispose (object);
}

void
winome_app_icon_init (WinomeAppIcon *self)
{
  self->texture = nullptr;
  self->fallback = nullptr;
  self->icon_size = 64;
  self->icon_scale = 1.0;
}

void
winome_app_icon_class_init (WinomeAppIconClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  object_class->dispose = winome_app_icon_dispose;
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  widget_class->measure = winome_app_icon_measure;
  widget_class->snapshot = winome_app_icon_snapshot;
}

GtkWidget *
winome_app_icon_new (int icon_size)
{
  auto *w = static_cast<WinomeAppIcon *> (
      g_object_new (winome_app_icon_get_type (), nullptr));
  w->icon_size = std::max (icon_size, 16);
  gtk_widget_set_size_request (GTK_WIDGET (w), w->icon_size, w->icon_size);
  return GTK_WIDGET (w);
}

void
winome_app_icon_set_texture (GtkWidget *widget, GdkTexture *texture)
{
  if (widget == nullptr || !GTK_IS_WIDGET (widget))
    return;
  WinomeAppIcon *self = WINOME_APP_ICON (widget);
  if (g_set_object (&self->texture, texture)) {
    g_clear_object (&self->fallback);
    if (gtk_widget_get_mapped (widget))
      gtk_widget_queue_draw (widget);
  }
}

void
winome_app_icon_set_scale (GtkWidget *widget, double scale)
{
  if (widget == nullptr || !GTK_IS_WIDGET (widget))
    return;
  WinomeAppIcon *self = WINOME_APP_ICON (widget);
  const double clamped = std::clamp (scale, 0.1, 2.0);
  if (std::abs (self->icon_scale - clamped) > 1e-4) {
    self->icon_scale = clamped;
    gtk_widget_queue_draw (widget);
  }
}

// Fixed-size grid cell wrapper matching GNOME IconGridLayout: always reports
// exact (slot_w x slot_h) to GtkGrid while allowing its child tile button to
// expand downward independently on hover without shifting any sibling or row,
// plus staggered FLIP position animation (iconGrid.js animateIconPosition),
// source tile scaleAndFade/undoScaleAndFade (appDisplay.js:1958), and
// 500ms folder-creation icon sub-scaling (FOLDER_SUBICON_FRACTION = 0.4).
struct WinomeAppTileSlot {
  GtkWidget parent_instance;
  GtkWidget *child;
  int slot_w;
  int slot_h;
  int max_down_overflow;
  int max_up_overflow;
  double nudge_start_x;
  double nudge_start_y;
  double nudge_cur_x;
  double nudge_cur_y;
  double nudge_target_x;
  double nudge_target_y;
  double nudge_elapsed_ms;
  double nudge_duration_ms;
  bool nudge_use_flip;
  double tile_scale_cur;
  double tile_scale_target;
  double tile_opacity_cur;
  double tile_opacity_target;
  double preview_subicon_cur;
  double preview_subicon_target;
};

struct WinomeAppTileSlotClass {
  GtkWidgetClass parent_class;
};

#define WINOME_TYPE_APP_TILE_SLOT (winome_app_tile_slot_get_type ())
#define WINOME_APP_TILE_SLOT(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST ((obj), WINOME_TYPE_APP_TILE_SLOT, WinomeAppTileSlot))
#define WINOME_IS_APP_TILE_SLOT(obj) \
  (G_TYPE_CHECK_INSTANCE_TYPE ((obj), WINOME_TYPE_APP_TILE_SLOT))

G_DEFINE_TYPE (WinomeAppTileSlot, winome_app_tile_slot, GTK_TYPE_WIDGET)

void
winome_app_tile_slot_measure (GtkWidget *widget, GtkOrientation orientation,
                              int for_size G_GNUC_UNUSED, int *minimum,
                              int *natural, int *minimum_baseline,
                              int *natural_baseline)
{
  WinomeAppTileSlot *self = WINOME_APP_TILE_SLOT (widget);
  int sz = (orientation == GTK_ORIENTATION_HORIZONTAL) ? self->slot_w
                                                       : self->slot_h;
  if (sz < 1)
    sz = 1;
  if (minimum != nullptr)
    *minimum = sz;
  if (natural != nullptr)
    *natural = sz;
  if (minimum_baseline != nullptr)
    *minimum_baseline = -1;
  if (natural_baseline != nullptr)
    *natural_baseline = -1;
}

void
winome_app_tile_slot_size_allocate (GtkWidget *widget, int width, int height,
                                    int baseline)
{
  WinomeAppTileSlot *self = WINOME_APP_TILE_SLOT (widget);
  if (self->child == nullptr || !gtk_widget_should_layout (self->child))
    return;
  int cmin_h = 0, cnat_h = 0;
  gtk_widget_measure (self->child, GTK_ORIENTATION_VERTICAL, width, &cmin_h,
                      &cnat_h, nullptr, nullptr);
  int alloc_h = std::clamp (std::max ({height, cmin_h, cnat_h}), height,
                            height + 96);
  int extra = alloc_h - height;
  int y_off = 0;
  if (extra > self->max_down_overflow && self->max_up_overflow > 0) {
    y_off = -std::min (extra - self->max_down_overflow, self->max_up_overflow);
  }
  GtkAllocation alloc{0, y_off, width, alloc_h};
  gtk_widget_size_allocate (self->child, &alloc, baseline);
}

void
winome_app_tile_slot_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  WinomeAppTileSlot *self = WINOME_APP_TILE_SLOT (widget);
  if (self->child == nullptr)
    return;
  if (self->tile_opacity_cur <= 0.005)
    return;

  const bool has_nudge = (std::abs (self->nudge_cur_x) > 0.1 ||
                          std::abs (self->nudge_cur_y) > 0.1);
  const bool has_scale = std::abs (self->tile_scale_cur - 1.0) > 1e-3;
  const bool has_opacity = self->tile_opacity_cur < 0.995;

  if (has_opacity)
    gtk_snapshot_push_opacity (snapshot, static_cast<float> (self->tile_opacity_cur));
  if (has_nudge || has_scale) {
    gtk_snapshot_save (snapshot);
    if (has_nudge) {
      graphene_point_t pt = GRAPHENE_POINT_INIT (
          static_cast<float> (self->nudge_cur_x),
          static_cast<float> (self->nudge_cur_y));
      gtk_snapshot_translate (snapshot, &pt);
    }
    if (has_scale) {
      const float cx = static_cast<float> (gtk_widget_get_width (widget)) * 0.5f;
      const float cy = static_cast<float> (gtk_widget_get_height (widget)) * 0.5f;
      const float s = static_cast<float> (std::clamp (self->tile_scale_cur, 0.1, 2.0));
      graphene_point_t p_in = GRAPHENE_POINT_INIT (cx, cy);
      graphene_point_t p_out = GRAPHENE_POINT_INIT (-cx, -cy);
      gtk_snapshot_translate (snapshot, &p_in);
      gtk_snapshot_scale (snapshot, s, s);
      gtk_snapshot_translate (snapshot, &p_out);
    }
  }

  gtk_widget_snapshot_child (widget, self->child, snapshot);

  if (has_nudge || has_scale)
    gtk_snapshot_restore (snapshot);
  if (has_opacity)
    gtk_snapshot_pop (snapshot);
}

void
winome_app_tile_slot_dispose (GObject *object)
{
  WinomeAppTileSlot *self = WINOME_APP_TILE_SLOT (object);
  g_clear_pointer (&self->child, gtk_widget_unparent);
  G_OBJECT_CLASS (winome_app_tile_slot_parent_class)->dispose (object);
}

void
winome_app_tile_slot_init (WinomeAppTileSlot *self)
{
  self->child = nullptr;
  self->slot_w = 128;
  self->slot_h = 128;
  self->max_down_overflow = 96;
  self->max_up_overflow = 0;
  self->nudge_start_x = 0.0;
  self->nudge_start_y = 0.0;
  self->nudge_cur_x = 0.0;
  self->nudge_cur_y = 0.0;
  self->nudge_target_x = 0.0;
  self->nudge_target_y = 0.0;
  self->nudge_elapsed_ms = 0.0;
  self->nudge_duration_ms = kIconMoveDurationMs;
  self->nudge_use_flip = false;
  self->tile_scale_cur = 1.0;
  self->tile_scale_target = 1.0;
  self->tile_opacity_cur = 1.0;
  self->tile_opacity_target = 1.0;
  self->preview_subicon_cur = 1.0;
  self->preview_subicon_target = 1.0;
  gtk_widget_set_overflow (GTK_WIDGET (self), GTK_OVERFLOW_VISIBLE);
}

void
winome_app_tile_slot_class_init (WinomeAppTileSlotClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = winome_app_tile_slot_dispose;
  GtkWidgetClass *wclass = GTK_WIDGET_CLASS (klass);
  wclass->measure = winome_app_tile_slot_measure;
  wclass->size_allocate = winome_app_tile_slot_size_allocate;
  wclass->snapshot = winome_app_tile_slot_snapshot;
}

// Centered snapshot-scale wrapper for AppFolderDialog open/close zoom
// transitions without triggering per-frame DXGI ResizeBuffers().
struct WinomeFolderZoomBin {
  GtkWidget parent_instance;
  GtkWidget *child;
  double scale;
  double offset_x;
  double offset_y;
};

struct WinomeFolderZoomBinClass {
  GtkWidgetClass parent_class;
};

#define WINOME_TYPE_FOLDER_ZOOM_BIN (winome_folder_zoom_bin_get_type ())
#define WINOME_FOLDER_ZOOM_BIN(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST ((obj), WINOME_TYPE_FOLDER_ZOOM_BIN, WinomeFolderZoomBin))

G_DEFINE_TYPE (WinomeFolderZoomBin, winome_folder_zoom_bin, GTK_TYPE_WIDGET)

void
winome_folder_zoom_bin_measure (GtkWidget *widget, GtkOrientation orientation,
                                int for_size, int *minimum, int *natural,
                                int *minimum_baseline, int *natural_baseline)
{
  WinomeFolderZoomBin *self = WINOME_FOLDER_ZOOM_BIN (widget);
  if (self->child != nullptr && gtk_widget_should_layout (self->child)) {
    gtk_widget_measure (self->child, orientation, for_size, minimum, natural,
                        minimum_baseline, natural_baseline);
    return;
  }
  if (minimum) *minimum = 0;
  if (natural) *natural = 0;
  if (minimum_baseline) *minimum_baseline = -1;
  if (natural_baseline) *natural_baseline = -1;
}

void
winome_folder_zoom_bin_size_allocate (GtkWidget *widget, int width, int height,
                                      int baseline)
{
  WinomeFolderZoomBin *self = WINOME_FOLDER_ZOOM_BIN (widget);
  if (self->child != nullptr && gtk_widget_should_layout (self->child)) {
    GtkAllocation alloc{0, 0, width, height};
    gtk_widget_size_allocate (self->child, &alloc, baseline);
  }
}

void
winome_folder_zoom_bin_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  WinomeFolderZoomBin *self = WINOME_FOLDER_ZOOM_BIN (widget);
  if (self->child == nullptr)
    return;
  const double s = std::clamp (self->scale, 0.05, 2.0);
  const float ox = static_cast<float> (self->offset_x);
  const float oy = static_cast<float> (self->offset_y);
  if (std::abs (s - 1.0) > 1e-3 || std::abs (ox) > 0.25f ||
      std::abs (oy) > 0.25f) {
    const float cx = static_cast<float> (gtk_widget_get_width (widget)) * 0.5f;
    const float cy = static_cast<float> (gtk_widget_get_height (widget)) * 0.5f;
    gtk_snapshot_save (snapshot);
    graphene_point_t p_in = GRAPHENE_POINT_INIT (cx + ox, cy + oy);
    graphene_point_t p_out = GRAPHENE_POINT_INIT (-cx, -cy);
    gtk_snapshot_translate (snapshot, &p_in);
    gtk_snapshot_scale (snapshot, static_cast<float> (s),
                        static_cast<float> (s));
    gtk_snapshot_translate (snapshot, &p_out);
    gtk_widget_snapshot_child (widget, self->child, snapshot);
    gtk_snapshot_restore (snapshot);
    return;
  }
  gtk_widget_snapshot_child (widget, self->child, snapshot);
}

void
winome_folder_zoom_bin_dispose (GObject *object)
{
  WinomeFolderZoomBin *self = WINOME_FOLDER_ZOOM_BIN (object);
  g_clear_pointer (&self->child, gtk_widget_unparent);
  G_OBJECT_CLASS (winome_folder_zoom_bin_parent_class)->dispose (object);
}

// Continuous 1:1 horizontal App Grid pager replacing GtkStack (#59 / #8):
// renders active + adjacent page side-by-side via GPU GskTransform translation
// during finger scrubbing or animated page transitions, with zero off-screen
// rasterization overhead when settled at an integer page index.
constexpr double kPagerPageGapPx = 36.0;

struct WinomeAppGridPager {
  GtkWidget parent_instance;
  std::vector<GtkWidget *> *pages;
  double pos;
  double anim_from;
  double anim_to;
  gint64 anim_start_us;
  guint anim_dur_ms;
  guint anim_tick_id;
  bool anim_use_spring;
  winome::RetargetableSpring *anim_spring;
  winome::VBlankSwipeSmoother *swipe_smoother;
  double swipe_target_pos;
  bool swipe_render_dirty;
  guint swipe_tick_id;
  bool edge_peek_enabled;
  double peek_nudge;
  double peek_nudge_target;
  guint peek_tick_id;
};

struct WinomeAppGridPagerClass {
  GtkWidgetClass parent_class;
};

#define WINOME_TYPE_APP_GRID_PAGER (winome_app_grid_pager_get_type ())
#define WINOME_APP_GRID_PAGER(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST ((obj), WINOME_TYPE_APP_GRID_PAGER, WinomeAppGridPager))

G_DEFINE_TYPE (WinomeAppGridPager, winome_app_grid_pager, GTK_TYPE_WIDGET)

void
pager_stop_swipe_tick (WinomeAppGridPager *self)
{
  if (self != nullptr && self->swipe_tick_id != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->swipe_tick_id);
    self->swipe_tick_id = 0;
  }
  if (self != nullptr) {
    self->swipe_render_dirty = false;
    if (self->swipe_smoother != nullptr)
      self->swipe_smoother->reset ();
  }
}

void
pager_cancel_anim (WinomeAppGridPager *self)
{
  pager_stop_swipe_tick (self);
  if (self != nullptr && self->anim_tick_id != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->anim_tick_id);
    self->anim_tick_id = 0;
  }
  if (self != nullptr) {
    self->anim_use_spring = false;
    if (self->anim_spring != nullptr)
      self->anim_spring->reset (self->pos);
  }
}

void
pager_sync_child_visibility (WinomeAppGridPager *self)
{
  if (self == nullptr || self->pages == nullptr)
    return;
  const double eff_pos = self->pos + self->peek_nudge;
  const bool settled =
      (self->anim_tick_id == 0 && self->swipe_tick_id == 0 &&
       std::fabs (eff_pos - std::round (eff_pos)) < 0.002);
  const int settled_idx = static_cast<int> (std::lround (self->pos));
  const bool peek_neighbors =
      self->edge_peek_enabled && self->pages->size () > 1;
  for (size_t i = 0; i < self->pages->size (); ++i) {
    GtkWidget *pg = (*self->pages)[i];
    if (pg == nullptr)
      continue;
    const bool vis =
        (settled && !peek_neighbors)
            ? (static_cast<int> (i) == settled_idx)
            : (std::fabs (static_cast<double> (i) - eff_pos) < 1.25);
    if (gtk_widget_get_child_visible (pg) != (vis ? TRUE : FALSE))
      gtk_widget_set_child_visible (pg, vis ? TRUE : FALSE);
    const bool allow_target =
        !peek_neighbors || !settled || (static_cast<int> (i) == settled_idx);
    if (gtk_widget_get_can_target (pg) != (allow_target ? TRUE : FALSE))
      gtk_widget_set_can_target (pg, allow_target ? TRUE : FALSE);
  }
}

void
winome_app_grid_pager_measure (GtkWidget *widget, GtkOrientation orientation,
                               int for_size, int *minimum, int *natural,
                               int *minimum_baseline, int *natural_baseline)
{
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (widget);
  int min_v = 0;
  int nat_v = 0;
  if (self->pages != nullptr) {
    for (GtkWidget *pg : *self->pages) {
      if (pg == nullptr || !gtk_widget_get_visible (pg))
        continue;
      int cm = 0, cn = 0;
      gtk_widget_measure (pg, orientation, for_size, &cm, &cn, nullptr, nullptr);
      min_v = std::max (min_v, cm);
      nat_v = std::max (nat_v, cn);
    }
  }
  if (minimum)
    *minimum = min_v;
  if (natural)
    *natural = std::max (min_v, nat_v);
  if (minimum_baseline)
    *minimum_baseline = -1;
  if (natural_baseline)
    *natural_baseline = -1;
}

void
winome_app_grid_pager_size_allocate (GtkWidget *widget, int width, int height,
                                     int baseline)
{
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (widget);
  if (self->pages == nullptr || self->pages->empty ())
    return;
  const double gap = (self->edge_peek_enabled && self->pages->size () > 1)
                         ? 10.0
                         : kPagerPageGapPx;
  const double stride = std::max (static_cast<double> (width), 1.0) + gap;
  const double eff_pos = self->pos + self->peek_nudge;
  for (size_t i = 0; i < self->pages->size (); ++i) {
    GtkWidget *pg = (*self->pages)[i];
    if (pg == nullptr || !gtk_widget_get_child_visible (pg))
      continue;
    const double dx = (static_cast<double> (i) - eff_pos) * stride;
    if (std::fabs (dx) < 0.25) {
      gtk_widget_allocate (pg, width, height, baseline, nullptr);
    } else {
      graphene_point_t pt = GRAPHENE_POINT_INIT (static_cast<float> (dx), 0.0f);
      GskTransform *xf = gsk_transform_translate (nullptr, &pt);
      gtk_widget_allocate (pg, width, height, -1, xf);
    }
  }
}

void
winome_app_grid_pager_snapshot (GtkWidget *widget, GtkSnapshot *snapshot)
{
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (widget);
  if (self->pages == nullptr || self->pages->empty ())
    return;
  const double eff_pos = self->pos + self->peek_nudge;
  const bool moving =
      (self->anim_tick_id != 0 || self->swipe_tick_id != 0 ||
       std::fabs (eff_pos - std::round (eff_pos)) >= 0.002);
  const bool peeking =
      self->edge_peek_enabled && self->pages->size () > 1;
  if (moving || peeking) {
    // Clip horizontally while sliding or peeking adjacent pages, keeping
    // generous vertical headroom so hovered labels/tiles never clip.
    const float pw = static_cast<float> (gtk_widget_get_width (widget));
    const float ph = static_cast<float> (gtk_widget_get_height (widget));
    const float pad_x = peeking ? 36.0f : 0.0f;
    graphene_rect_t clip_rc = GRAPHENE_RECT_INIT (
        -pad_x, -96.0f, std::max (pw, 1.0f) + 2.0f * pad_x, ph + 192.0f);
    gtk_snapshot_push_clip (snapshot, &clip_rc);
  }
  for (size_t i = 0; i < self->pages->size (); ++i) {
    GtkWidget *pg = (*self->pages)[i];
    if (pg == nullptr || !gtk_widget_get_child_visible (pg))
      continue;
    const double dist = std::fabs (static_cast<double> (i) - eff_pos);
    if (!moving && dist < 0.01) {
      gtk_widget_snapshot_child (widget, pg, snapshot);
      continue;
    }
    const float alpha = static_cast<float> (
        std::clamp (1.0 - std::max (dist - 0.15, 0.0) * 0.80, 0.24, 1.0));
    if (alpha < 0.995f)
      gtk_snapshot_push_opacity (snapshot, alpha);
    gtk_widget_snapshot_child (widget, pg, snapshot);
    if (alpha < 0.995f)
      gtk_snapshot_pop (snapshot);
  }
  if (moving || peeking)
    gtk_snapshot_pop (snapshot);
}

gboolean
pager_swipe_tick (GtkWidget *widget, GdkFrameClock *clock G_GNUC_UNUSED,
                  gpointer user_data G_GNUC_UNUSED)
{
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (widget);
  if (self->swipe_smoother == nullptr) {
    self->swipe_tick_id = 0;
    return G_SOURCE_REMOVE;
  }
  const bool dirty = self->swipe_render_dirty;
  self->swipe_render_dirty = false;
  double vis = self->pos;
  if (self->swipe_smoother->step (self->swipe_target_pos, dirty, &vis)) {
    self->pos = vis;
    pager_sync_child_visibility (self);
    gtk_widget_queue_allocate (widget);
    gtk_widget_queue_draw (widget);
  }
  return G_SOURCE_CONTINUE;
}

gboolean
pager_anim_tick (GtkWidget *widget, GdkFrameClock *clock, gpointer user_data)
{
  (void)user_data;
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (widget);
  const gint64 now_us = gdk_frame_clock_get_frame_time (clock);
  if (self->anim_start_us <= 0)
    self->anim_start_us = now_us - 8000;

  bool done = false;
  if (self->anim_use_spring && self->anim_spring != nullptr &&
      self->anim_spring->active ()) {
    double next_pos = self->anim_to;
    done = !self->anim_spring->tick (now_us, &next_pos);
    self->pos = next_pos;
  } else if (self->anim_dur_ms == 0u) {
    self->pos = self->anim_to;
    done = true;
  } else {
    const double dur = static_cast<double> (std::max (self->anim_dur_ms, 1u));
    double t = static_cast<double> (now_us - self->anim_start_us) / 1000.0 / dur;
    if (t < 0.0)
      t = 0.0;
    if (t >= 1.0) {
      self->pos = self->anim_to;
      done = true;
    } else {
      const double e = ease_sample (Ease::ease_out_cubic, t);
      self->pos = self->anim_from + (self->anim_to - self->anim_from) * e;
    }
  }
  if (done) {
    self->anim_tick_id = 0;
    self->anim_use_spring = false;
    if (self->anim_spring != nullptr)
      self->anim_spring->reset (self->pos);
    pager_sync_child_visibility (self);
    gtk_widget_queue_allocate (widget);
    gtk_widget_queue_draw (widget);
    return G_SOURCE_REMOVE;
  }
  pager_sync_child_visibility (self);
  gtk_widget_queue_allocate (widget);
  gtk_widget_queue_draw (widget);
  return G_SOURCE_CONTINUE;
}

void
winome_app_grid_pager_dispose (GObject *object)
{
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (object);
  if (self->peek_tick_id != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->peek_tick_id);
    self->peek_tick_id = 0;
  }
  pager_cancel_anim (self);
  if (self->pages != nullptr) {
    for (GtkWidget *pg : *self->pages) {
      if (pg != nullptr)
        gtk_widget_unparent (pg);
    }
    self->pages->clear ();
  }
  G_OBJECT_CLASS (winome_app_grid_pager_parent_class)->dispose (object);
}

void
winome_app_grid_pager_finalize (GObject *object)
{
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (object);
  delete self->pages;
  self->pages = nullptr;
  delete self->anim_spring;
  self->anim_spring = nullptr;
  delete self->swipe_smoother;
  self->swipe_smoother = nullptr;
  G_OBJECT_CLASS (winome_app_grid_pager_parent_class)->finalize (object);
}

void
winome_app_grid_pager_init (WinomeAppGridPager *self)
{
  self->pages = new std::vector<GtkWidget *> ();
  self->pos = 0.0;
  self->anim_from = 0.0;
  self->anim_to = 0.0;
  self->anim_start_us = 0;
  self->anim_dur_ms = 250;
  self->anim_tick_id = 0;
  self->anim_use_spring = false;
  self->anim_spring = nullptr;
  self->swipe_smoother = new winome::VBlankSwipeSmoother ();
  self->swipe_target_pos = 0.0;
  self->swipe_render_dirty = false;
  self->swipe_tick_id = 0;
  self->edge_peek_enabled = false;
  self->peek_nudge = 0.0;
  self->peek_nudge_target = 0.0;
  self->peek_tick_id = 0;
  gtk_widget_set_overflow (GTK_WIDGET (self), GTK_OVERFLOW_VISIBLE);
}

gboolean
pager_peek_tick (GtkWidget *widget, GdkFrameClock *clock G_GNUC_UNUSED,
                 gpointer user_data G_GNUC_UNUSED)
{
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (widget);
  const double diff = self->peek_nudge_target - self->peek_nudge;
  if (std::fabs (diff) < 0.001) {
    self->peek_nudge = self->peek_nudge_target;
    self->peek_tick_id = 0;
    pager_sync_child_visibility (self);
    gtk_widget_queue_allocate (widget);
    gtk_widget_queue_draw (widget);
    return G_SOURCE_REMOVE;
  }
  self->peek_nudge += diff * 0.25;
  pager_sync_child_visibility (self);
  gtk_widget_queue_allocate (widget);
  gtk_widget_queue_draw (widget);
  return G_SOURCE_CONTINUE;
}

void
pager_set_edge_peek_enabled (GtkWidget *pager, bool enabled)
{
  if (pager == nullptr)
    return;
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (pager);
  self->edge_peek_enabled = enabled;
  pager_sync_child_visibility (self);
  gtk_widget_queue_allocate (pager);
  gtk_widget_queue_draw (pager);
}

void
pager_set_peek_nudge (GtkWidget *pager, double nudge)
{
  if (pager == nullptr)
    return;
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (pager);
  self->peek_nudge_target = std::clamp (nudge, -0.06, 0.06);
  if (self->peek_tick_id == 0) {
    self->peek_tick_id =
        gtk_widget_add_tick_callback (pager, pager_peek_tick, nullptr, nullptr);
  }
}

void
winome_app_grid_pager_class_init (WinomeAppGridPagerClass *klass)
{
  GObjectClass *oc = G_OBJECT_CLASS (klass);
  oc->dispose = winome_app_grid_pager_dispose;
  oc->finalize = winome_app_grid_pager_finalize;
  GtkWidgetClass *wc = GTK_WIDGET_CLASS (klass);
  wc->measure = winome_app_grid_pager_measure;
  wc->size_allocate = winome_app_grid_pager_size_allocate;
  wc->snapshot = winome_app_grid_pager_snapshot;
}

GtkWidget *
winome_app_grid_pager_new ()
{
  return GTK_WIDGET (g_object_new (WINOME_TYPE_APP_GRID_PAGER, nullptr));
}

void
pager_clear (GtkWidget *pager)
{
  if (pager == nullptr)
    return;
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (pager);
  if (self->peek_tick_id != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->peek_tick_id);
    self->peek_tick_id = 0;
  }
  pager_cancel_anim (self);
  if (self->pages != nullptr) {
    for (GtkWidget *pg : *self->pages) {
      if (pg != nullptr)
        gtk_widget_unparent (pg);
    }
    self->pages->clear ();
  }
  self->pos = 0.0;
  gtk_widget_queue_resize (pager);
}

void
pager_add_page (GtkWidget *pager, GtkWidget *page)
{
  if (pager == nullptr || page == nullptr)
    return;
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (pager);
  self->pages->push_back (page);
  gtk_widget_set_parent (page, pager);
  pager_sync_child_visibility (self);
  gtk_widget_queue_resize (pager);
}

void
pager_remove_last_page (GtkWidget *pager)
{
  if (pager == nullptr)
    return;
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (pager);
  if (self->pages == nullptr || self->pages->empty ())
    return;
  GtkWidget *last = self->pages->back ();
  self->pages->pop_back ();
  if (last != nullptr)
    gtk_widget_unparent (last);
  const double max_p =
      self->pages->empty () ? 0.0 : static_cast<double> (self->pages->size () - 1);
  self->pos = std::clamp (self->pos, 0.0, max_p);
  pager_sync_child_visibility (self);
  gtk_widget_queue_resize (pager);
}

GtkWidget *
pager_get_page (GtkWidget *pager, int index)
{
  if (pager == nullptr || index < 0)
    return nullptr;
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (pager);
  if (self->pages == nullptr ||
      static_cast<size_t> (index) >= self->pages->size ()) {
    return nullptr;
  }
  return (*self->pages)[static_cast<size_t> (index)];
}

double
pager_get_pos (GtkWidget *pager)
{
  if (pager == nullptr)
    return 0.0;
  return WINOME_APP_GRID_PAGER (pager)->pos;
}

void
pager_set_pos_immediate (GtkWidget *pager, double pos)
{
  if (pager == nullptr)
    return;
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (pager);
  if (self->peek_tick_id != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->peek_tick_id);
    self->peek_tick_id = 0;
  }
  pager_cancel_anim (self);
  self->pos = pos;
  pager_sync_child_visibility (self);
  gtk_widget_queue_allocate (pager);
  gtk_widget_queue_draw (pager);
}

// Coalesce high-frequency 120Hz touch/HID swipe updates onto GdkFrameClock
// VBlank (matching Overview's swipe_render_tick) so App Grid scrubbing never
// triggers synchronous per-packet GTK4 reallocation & Cairo full redraws.
void
pager_set_swipe_target (GtkWidget *pager, double target_pos)
{
  if (pager == nullptr)
    return;
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (pager);
  if (self->anim_tick_id != 0) {
    gtk_widget_remove_tick_callback (pager, self->anim_tick_id);
    self->anim_tick_id = 0;
    self->anim_use_spring = false;
    if (self->anim_spring != nullptr)
      self->anim_spring->reset (self->pos);
  }
  self->swipe_target_pos = target_pos;
  self->swipe_render_dirty = true;
  if (self->swipe_smoother == nullptr)
    self->swipe_smoother = new winome::VBlankSwipeSmoother ();
  if (!self->swipe_smoother->initialized ())
    self->swipe_smoother->snap (self->pos);
  if (self->swipe_tick_id == 0) {
    self->swipe_tick_id = gtk_widget_add_tick_callback (
        pager, pager_swipe_tick, nullptr, nullptr);
  }
}

void
pager_animate_to_spring (GtkWidget *pager, int target_page, double velocity_per_sec)
{
  if (pager == nullptr)
    return;
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (pager);
  const int max_p =
      (self->pages == nullptr || self->pages->empty ())
          ? 0
          : static_cast<int> (self->pages->size ()) - 1;
  const double to = static_cast<double> (std::clamp (target_page, 0, max_p));
  const AnimPolicy policy = current_grid_anim_policy ();
  if (!policy.enabled ||
      (std::fabs (self->pos - to) < 0.002 &&
       std::fabs (velocity_per_sec) < 0.05)) {
    pager_set_pos_immediate (pager, to);
    return;
  }
  if (self->peek_tick_id != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->peek_tick_id);
    self->peek_tick_id = 0;
  }
  pager_cancel_anim (self);
  if (self->anim_spring == nullptr)
    self->anim_spring = new winome::RetargetableSpring ();
  self->anim_from = self->pos;
  self->anim_to = to;
  self->anim_start_us = 0;
  self->anim_dur_ms = policy.scale_duration_ms (220u);
  self->anim_use_spring = true;
  if (!self->anim_spring->start (self->pos, to, velocity_per_sec, 0, policy)) {
    pager_set_pos_immediate (pager, to);
    return;
  }
  pager_sync_child_visibility (self);
  self->anim_tick_id =
      gtk_widget_add_tick_callback (pager, pager_anim_tick, nullptr, nullptr);
  gtk_widget_queue_allocate (pager);
  gtk_widget_queue_draw (pager);
}

void
pager_animate_to (GtkWidget *pager, int target_page, guint duration_ms = 250)
{
  if (pager == nullptr)
    return;
  WinomeAppGridPager *self = WINOME_APP_GRID_PAGER (pager);
  const int max_p =
      (self->pages == nullptr || self->pages->empty ())
          ? 0
          : static_cast<int> (self->pages->size ()) - 1;
  const double to = static_cast<double> (std::clamp (target_page, 0, max_p));
  const AnimPolicy policy = current_grid_anim_policy ();
  const guint eff_dur = policy.scale_duration_ms (duration_ms);
  if (eff_dur == 0u || std::fabs (self->pos - to) < 0.002) {
    pager_set_pos_immediate (pager, to);
    return;
  }
  double inherited_v = 0.0;
  if (self->anim_tick_id != 0 && self->anim_use_spring &&
      self->anim_spring != nullptr && self->anim_spring->active ()) {
    inherited_v = self->anim_spring->sample_velocity_at (g_get_monotonic_time ());
  }
  if (std::fabs (inherited_v) > 0.05) {
    pager_animate_to_spring (pager, target_page, inherited_v);
    return;
  }
  if (self->peek_tick_id != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self), self->peek_tick_id);
    self->peek_tick_id = 0;
  }
  pager_cancel_anim (self);
  self->anim_from = self->pos;
  self->anim_to = to;
  self->anim_start_us = 0;
  self->anim_dur_ms = std::clamp (eff_dur, 1u, 1000u);
  pager_sync_child_visibility (self);
  self->anim_tick_id =
      gtk_widget_add_tick_callback (pager, pager_anim_tick, nullptr, nullptr);
  gtk_widget_queue_allocate (pager);
  gtk_widget_queue_draw (pager);
}

void
winome_folder_zoom_bin_init (WinomeFolderZoomBin *self)
{
  self->child = nullptr;
  self->scale = 1.0;
  self->offset_x = 0.0;
  self->offset_y = 0.0;
  gtk_widget_set_overflow (GTK_WIDGET (self), GTK_OVERFLOW_VISIBLE);
}

void
winome_folder_zoom_bin_class_init (WinomeFolderZoomBinClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = winome_folder_zoom_bin_dispose;
  GtkWidgetClass *wclass = GTK_WIDGET_CLASS (klass);
  wclass->measure = winome_folder_zoom_bin_measure;
  wclass->size_allocate = winome_folder_zoom_bin_size_allocate;
  wclass->snapshot = winome_folder_zoom_bin_snapshot;
}

GtkWidget *
winome_folder_zoom_bin_new (GtkWidget *child)
{
  auto *bin = static_cast<WinomeFolderZoomBin *> (
      g_object_new (WINOME_TYPE_FOLDER_ZOOM_BIN, nullptr));
  bin->child = child;
  bin->scale = 1.0;
  bin->offset_x = 0.0;
  bin->offset_y = 0.0;
  if (child != nullptr)
    gtk_widget_set_parent (child, GTK_WIDGET (bin));
  return GTK_WIDGET (bin);
}

void
winome_folder_zoom_bin_set_transform (GtkWidget *bin_w, double scale,
                                      double offset_x, double offset_y)
{
  if (bin_w == nullptr)
    return;
  auto *bin = WINOME_FOLDER_ZOOM_BIN (bin_w);
  const double clamped = std::clamp (scale, 0.05, 2.0);
  if (std::abs (bin->scale - clamped) > 1e-4 ||
      std::abs (bin->offset_x - offset_x) > 0.25 ||
      std::abs (bin->offset_y - offset_y) > 0.25) {
    bin->scale = clamped;
    bin->offset_x = offset_x;
    bin->offset_y = offset_y;
    gtk_widget_queue_draw (bin_w);
  }
}

GtkWidget *
winome_app_tile_slot_new (GtkWidget *child, int slot_w, int slot_h)
{
  auto *slot = static_cast<WinomeAppTileSlot *> (
      g_object_new (WINOME_TYPE_APP_TILE_SLOT, nullptr));
  slot->slot_w = std::max (slot_w, 1);
  slot->slot_h = std::max (slot_h, 1);
  slot->max_down_overflow = 96;
  slot->max_up_overflow = 0;
  slot->child = child;
  gtk_widget_set_halign (GTK_WIDGET (slot), GTK_ALIGN_CENTER);
  gtk_widget_set_valign (GTK_WIDGET (slot), GTK_ALIGN_CENTER);
  if (child != nullptr) {
    gtk_widget_set_halign (child, GTK_ALIGN_FILL);
    gtk_widget_set_valign (child, GTK_ALIGN_START);
    gtk_widget_set_parent (child, GTK_WIDGET (slot));
  }
  return GTK_WIDGET (slot);
}

void
winome_app_tile_slot_set_overflow_limits (GtkWidget *slot_w,
                                          int max_down_overflow,
                                          int max_up_overflow)
{
  if (slot_w == nullptr || !WINOME_IS_APP_TILE_SLOT (slot_w))
    return;
  WinomeAppTileSlot *slot = WINOME_APP_TILE_SLOT (slot_w);
  slot->max_down_overflow = std::max (max_down_overflow, 0);
  slot->max_up_overflow = std::max (max_up_overflow, 0);
}

GtkWidget *
unwrap_tile_btn (GtkWidget *w)
{
  if (w != nullptr && WINOME_IS_APP_TILE_SLOT (w))
    return WINOME_APP_TILE_SLOT (w)->child;
  return w;
}

struct PendingIconJob {
  AppEntry entry;
  int page = 0;
};

struct AppGridAsyncState {
  bool built_valid = false;
  std::string built_query;
  int built_avail_w = 0;
  int built_avail_h = 0;
  int built_scale = 0;
  int built_load_px = 0;
  int built_tile_size = 0;
  int built_icon_size = 0;
  uint64_t built_revision = 0;
  uint64_t built_layout_version = 0;
  bool prewarm_active = false;
  uint64_t icon_gen = 0;
  int active_workers = 0;
  std::shared_ptr<std::atomic<bool>> alive =
      std::make_shared<std::atomic<bool>> (true);
  std::shared_ptr<std::atomic<uint64_t>> shared_gen =
      std::make_shared<std::atomic<uint64_t>> (0);
  std::vector<PendingIconJob> pending_jobs;
  std::unordered_map<std::string, std::vector<GtkWidget *>> icon_targets;
  std::unordered_set<std::string> folder_target_ids;
  std::vector<std::string> deferred_apply_ids;

  ~AppGridAsyncState ()
  {
    for (auto &kv : icon_targets) {
      for (GtkWidget *w : kv.second) {
        if (w != nullptr)
          g_object_unref (w);
      }
    }
    icon_targets.clear ();
  }
};

void
add_icon_target (AppGridAsyncState *st, const std::string &id,
                 GtkWidget *icon_w, bool in_folder = false)
{
  if (st == nullptr || icon_w == nullptr)
    return;
  st->icon_targets[id].push_back (
      static_cast<GtkWidget *> (g_object_ref (icon_w)));
  if (in_folder)
    st->folder_target_ids.insert (id);
}

void
clear_icon_targets (AppGridAsyncState *st)
{
  if (st == nullptr)
    return;
  for (auto &kv : st->icon_targets) {
    for (GtkWidget *w : kv.second) {
      if (w != nullptr)
        g_object_unref (w);
    }
  }
  st->icon_targets.clear ();
  st->folder_target_ids.clear ();
  st->deferred_apply_ids.clear ();
}

void
prune_detached_icon_targets (AppGridAsyncState *st)
{
  if (st == nullptr || st->folder_target_ids.empty ())
    return;
  for (const std::string &id : st->folder_target_ids) {
    auto it = st->icon_targets.find (id);
    if (it == st->icon_targets.end ())
      continue;
    auto &vec = it->second;
    size_t write_idx = 0;
    for (size_t i = 0; i < vec.size (); ++i) {
      GtkWidget *w = vec[i];
      if (w != nullptr && GTK_IS_WIDGET (w) &&
          gtk_widget_get_parent (w) != nullptr) {
        vec[write_idx++] = w;
      } else if (w != nullptr) {
        g_object_unref (w);
      }
    }
    vec.resize (write_idx);
    if (vec.empty ())
      st->icon_targets.erase (it);
  }
  st->folder_target_ids.clear ();
}

void
apply_texture_to_targets (AppGridAsyncState *st, const std::string &id,
                          GdkTexture *tex)
{
  if (st == nullptr || tex == nullptr)
    return;
  auto it = st->icon_targets.find (id);
  if (it == st->icon_targets.end ())
    return;
  auto &vec = it->second;
  size_t write_idx = 0;
  for (size_t i = 0; i < vec.size (); ++i) {
    GtkWidget *w = vec[i];
    if (w != nullptr && GTK_IS_WIDGET (w) &&
        gtk_widget_get_parent (w) != nullptr) {
      winome_app_icon_set_texture (w, tex);
      vec[write_idx++] = w;
    } else if (w != nullptr) {
      g_object_unref (w);
    }
  }
  vec.resize (write_idx);
  if (vec.empty ())
    st->icon_targets.erase (it);
}

enum class GridDropAction {
  None = 0,
  MoveSlot,
  CreateFolder,
  AddToFolder,
};

struct MainDragState {
  bool pressed = false;
  bool active = false;
  bool is_touch = false;
  winome::LongPressDragState lp;
  bool is_folder = false;
  std::string item_id;
  AppGridItem item;
  int src_page = -1;
  int src_index = -1;
  int cur_page = -1;
  int cur_index = -1;
  bool layout_mutated = false;
  AppGridLayout pre_drag_layout;
  int pre_drag_page = 0;
  GtkWidget *src_tile = nullptr;
  GtkWidget *ghost = nullptr;
  GtkWidget *ghost_host = nullptr;
  bool using_dcomp_ghost = false;
  int ghost_size = 56;
  GtkWidget *drop_tile = nullptr;
  GtkWidget *folder_preview_tile = nullptr;
  guint folder_preview_timer = 0;
  bool folder_preview_active = false;
  guint delayed_move_timer = 0;
  int pending_move_page = -1;
  int pending_move_index = -1;
  double start_x = 0.0;
  double start_y = 0.0;
  double grab_off_x = 0.0;
  double grab_off_y = 0.0;
  double cur_x = 0.0;
  double cur_y = 0.0;
  int hover_edge = 0;
  guint edge_flip_timer = 0;
  guint handoff_poll_tick_id = 0;
  bool temp_new_page_added = false;
  GridDropAction action = GridDropAction::None;
  int target_page = -1;
  int target_index = -1;
  std::string target_id;
};

struct FolderDragState {
  bool pressed = false;
  bool active = false;
  bool is_touch = false;
  winome::LongPressDragState lp;
  std::string folder_id;
  AppEntry entry;
  int src_index = -1;
  int cur_index = -1;
  bool layout_mutated = false;
  AppGridLayout pre_drag_layout;
  int pre_drag_fpage = 0;
  GtkWidget *src_tile = nullptr;
  GtkWidget *ghost = nullptr;
  bool using_dcomp_ghost = false;
  int ghost_size = 52;
  guint delayed_move_timer = 0;
  int pending_move_index = -1;
  double start_x = 0.0;
  double start_y = 0.0;
  double grab_off_x = 0.0;
  double grab_off_y = 0.0;
  double cur_x = 0.0;
  double cur_y = 0.0;
  int hover_edge = 0;
  guint edge_flip_timer = 0;
  guint outside_dwell_timer = 0;
  bool outside_card = false;
  int target_index = -1;
};

struct WinomeAppGrid {
  GtkBox parent_instance;

  GtkWidget *root_overlay = nullptr;
  GtkWidget *content_box = nullptr;
  GtkWidget *body_row = nullptr;
  GtkWidget *prev_slot = nullptr;
  GtkWidget *next_slot = nullptr;
  GtkWidget *prev_btn = nullptr;
  GtkWidget *next_btn = nullptr;
  GtkWidget *prev_hint = nullptr;
  GtkWidget *next_hint = nullptr;
  GtkWidget *drag_layer = nullptr;
  GtkWidget *drag_root_fixed = nullptr;
  GtkWidget *drop_indicator = nullptr;
  GtkWidget *center_box = nullptr;
  GtkWidget *pages_stack = nullptr;
  GtkWidget *empty_label = nullptr;
  GtkWidget *indicators_box = nullptr;
  GtkWidget *active_menu = nullptr;
  GtkWidget *menu_tile = nullptr;

  // AppFolderDialog state.
  GtkWidget *folder_window = nullptr;
  GtkWidget *folder_overlay = nullptr;
  GtkWidget *folder_zoom_bin = nullptr;
  GtkWidget *folder_drag_layer = nullptr;
  GtkWidget *folder_drop_indicator = nullptr;
  GtkWidget *folder_card = nullptr;
  GtkWidget *folder_src_tile = nullptr;
  bool folder_has_src_bounds = false;
  double folder_src_cx_px = 0.0;
  double folder_src_cy_px = 0.0;
  double folder_src_size_px = 0.0;
  bool folder_animating_open = false;
  GtkWidget *folder_title_stack = nullptr;
  GtkWidget *folder_title_lbl = nullptr;
  GtkWidget *folder_name_entry = nullptr;
  GtkWidget *folder_edit_btn = nullptr;
  GtkWidget *folder_pages_stack = nullptr;
  GtkWidget *folder_prev_btn = nullptr;
  GtkWidget *folder_next_btn = nullptr;
  GtkWidget *folder_indicators_box = nullptr;
  HWND folder_hwnd = nullptr;
  ShellOverlayShowPipeline *folder_show_pipeline = nullptr;
  GtkWidget *closing_folder_window = nullptr;
  HWND closing_folder_hwnd = nullptr;
  RECT folder_want{};
  RECT folder_win_rect{};
  int folder_card_off_x_log = 0;
  int folder_card_off_y_log = 0;
  int folder_card_log_size = 560;
  double folder_resid_scale = 1.0;
  int folder_dlg_size = 560;
  int folder_icon_size = 72;
  int folder_tile_size = 128;
  int folder_col_spacing = 20;
  int folder_row_spacing = 18;
  int folder_page = 0;
  int folder_total_pages = 1;
  int folder_kb_focus_idx = -1;
  bool folder_editing_name = false;
  gint64 folder_last_scroll_us = 0;
  double folder_scroll_accum = 0.0;
  guint folder_pos_idle = 0;
  guint folder_fade_source = 0;
  gint64 folder_fade_start_us = 0;
  double folder_fade_dur_ms = kFolderDialogAnimMs;
  double folder_coord_div = 1.0;
  guint main_nudge_tick_id = 0;
  gint64 main_nudge_last_us = 0;
  guint folder_nudge_tick_id = 0;
  gint64 folder_nudge_last_us = 0;
  int last_grid_cols = 6;
  int last_grid_rows = 4;
  int last_tile_w = 128;
  int last_tile_h = 128;
  int last_col_spacing = 12;
  int last_row_spacing = 12;
  std::string open_folder_id;
  std::vector<GtkWidget *> folder_page_dots;

  int host_mon_x = 0;
  int host_mon_y = 0;
  int host_mon_w = 0;
  int host_mon_h = 0;
  int host_panel_h = 0;
  int host_dash_top = 0;

  std::string query_lower;
  std::vector<AppEntry> all_apps;
  std::vector<StartMenuPinnedItem> pinned_layout;
  AppGridLayout layout;
  bool layout_loaded = false;
  uint64_t layout_version = 1;
  uint64_t seen_disk_gen = 0;
  std::vector<std::string> last_synced_pins;
  std::vector<std::vector<AppGridItem>> resolved_pages;
  std::vector<AppGridItem> search_items;
  std::vector<RunningWindow> running_windows;
  std::vector<GtkWidget *> page_dots;
  AppGridAsyncState *async = nullptr;
  MainDragState *main_drag = nullptr;
  GtkGesture *main_drag_gesture = nullptr;
  FolderDragState *folder_drag = nullptr;
  SwipeTrackerEngine *page_swipe = nullptr;
  bool page_swipe_is_touchpad = false;
  SwipeTrackerEngine *folder_page_swipe = nullptr;
  bool folder_page_swipe_is_touchpad = false;
  bool bg_swipe_pressed = false;
  bool bg_swipe_active = false;
  double bg_swipe_last_x = 0.0;
  bool folder_bg_swipe_pressed = false;
  bool folder_bg_swipe_active = false;
  double folder_bg_swipe_last_x = 0.0;

  int page = 0;
  int total_pages = 1;
  int avail_w = 1000;
  int avail_h = 560;
  int current_page_size = 24;
  bool index_loaded = false;
  gint64 last_scroll_us = 0;
  double scroll_accum = 0.0;
  bool transition_frozen = false;
  bool frozen_dirty_icons = false;
  double transition_opacity = 1.0;
  uint64_t visual_version = 1;
  guint refresh_timer = 0;

  void (*on_launch_done) (void *) = nullptr;
  void (*on_pins_changed) (void *) = nullptr;
  void *user_data = nullptr;
  void (*on_folder_toggled) (bool, void *) = nullptr;
  void *folder_toggled_data = nullptr;
  void (*on_menu_closed) (void *) = nullptr;
  void *menu_closed_data = nullptr;
  AppGridDashDropCb on_dash_drop = nullptr;
  void *dash_drop_data = nullptr;

  // External Dash-to-AppGrid drop state (when dragging a pinned Dash app back
  // onto the App Grid to unpin and place at a specific slot or folder).
  bool ext_drop_active = false;
  GridDropAction ext_drop_action = GridDropAction::None;
  int ext_drop_page = -1;
  int ext_drop_index = -1;
  std::string ext_drop_target_id;
  GtkWidget *ext_drop_tile = nullptr;
  GtkWidget *ext_preview_tile = nullptr;
  guint ext_preview_timer = 0;
  bool ext_preview_active = false;
  guint ext_edge_flip_timer = 0;
  int ext_hover_edge = 0;
};

struct WinomeAppGridClass {
  GtkBoxClass parent_class;
};

#define WINOME_APP_GRID(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST ((obj), winome_app_grid_get_type (), WinomeAppGrid))

G_DEFINE_TYPE (WinomeAppGrid, winome_app_grid, GTK_TYPE_BOX)

struct TileActionCtx {
  WinomeAppGrid *self = nullptr;
  AppEntry entry;
  int page_idx = -1;
  int slot_idx = -1;
  std::string in_folder_id;
};

struct FolderTileCtx {
  WinomeAppGrid *self = nullptr;
  AppGridItem item;
  int page_idx = -1;
  int slot_idx = -1;
};

void rebuild_all_pages (WinomeAppGrid *self, bool preserve_drag = false);
void update_running_dots_in_place (WinomeAppGrid *self);
bool close_folder_dialog (WinomeAppGrid *self, bool immediate = false);
void finish_closing_folder_immediately (WinomeAppGrid *self);
void open_folder_dialog (WinomeAppGrid *self, const AppGridItem &folder,
                         bool start_rename = false, int initial_page = 0);
void maybe_start_icon_worker (WinomeAppGrid *self);
void cancel_main_drag (WinomeAppGrid *self, bool restore_layout = true);
void cancel_folder_drag (WinomeAppGrid *self, bool restore_layout = true);
void set_edge_hints_dnd (WinomeAppGrid *self, bool active, int hover_edge);
void on_main_drag_update (GtkGestureDrag *gesture, double offset_x,
                          double offset_y, gpointer user_data);
void on_main_drag_end (GtkGestureDrag *gesture, double offset_x,
                       double offset_y, gpointer user_data);
void commit_layout_and_rebuild (WinomeAppGrid *self,
                                bool reopen_folder = false,
                                const std::string &folder_id = "",
                                int folder_page = 0);

void
clear_box_children (GtkWidget *box)
{
  if (box == nullptr)
    return;
  while (GtkWidget *child = gtk_widget_get_first_child (box))
    gtk_box_remove (GTK_BOX (box), child);
}

void
clear_menu_tile_highlight (WinomeAppGrid *self)
{
  if (self == nullptr || self->menu_tile == nullptr)
    return;
  GtkWidget *tile = self->menu_tile;
  g_object_remove_weak_pointer (G_OBJECT (tile),
                                reinterpret_cast<gpointer *> (&self->menu_tile));
  self->menu_tile = nullptr;
  if (GTK_IS_WIDGET (tile))
    gtk_widget_remove_css_class (tile, "checked");
}

void
clear_main_drop_tile (WinomeAppGrid *self)
{
  if (self == nullptr || self->main_drag == nullptr ||
      self->main_drag->drop_tile == nullptr) {
    return;
  }
  GtkWidget *tile = self->main_drag->drop_tile;
  g_object_remove_weak_pointer (
      G_OBJECT (tile),
      reinterpret_cast<gpointer *> (&self->main_drag->drop_tile));
  self->main_drag->drop_tile = nullptr;
  if (GTK_IS_WIDGET (tile))
    gtk_widget_remove_css_class (tile, "drop-target");
}

void
set_main_drop_tile (WinomeAppGrid *self, GtkWidget *tile)
{
  if (self == nullptr || self->main_drag == nullptr)
    return;
  if (self->main_drag->drop_tile == tile)
    return;
  clear_main_drop_tile (self);
  if (tile != nullptr) {
    self->main_drag->drop_tile = tile;
    gtk_widget_add_css_class (tile, "drop-target");
    g_object_add_weak_pointer (
        G_OBJECT (tile),
        reinterpret_cast<gpointer *> (&self->main_drag->drop_tile));
  }
}

void
clear_main_src_tile (WinomeAppGrid *self)
{
  if (self == nullptr || self->main_drag == nullptr ||
      self->main_drag->src_tile == nullptr) {
    return;
  }
  GtkWidget *tile = self->main_drag->src_tile;
  g_object_remove_weak_pointer (
      G_OBJECT (tile),
      reinterpret_cast<gpointer *> (&self->main_drag->src_tile));
  self->main_drag->src_tile = nullptr;
  if (GTK_IS_WIDGET (tile))
    gtk_widget_remove_css_class (tile, "dragging");
}

void
clear_folder_src_tile (WinomeAppGrid *self)
{
  if (self == nullptr || self->folder_drag == nullptr ||
      self->folder_drag->src_tile == nullptr) {
    return;
  }
  GtkWidget *tile = self->folder_drag->src_tile;
  g_object_remove_weak_pointer (
      G_OBJECT (tile),
      reinterpret_cast<gpointer *> (&self->folder_drag->src_tile));
  self->folder_drag->src_tile = nullptr;
  if (GTK_IS_WIDGET (tile))
    gtk_widget_remove_css_class (tile, "dragging");
}

WinomeAppGrid *
close_tile_menu_extract (gpointer user_data, AppEntry *out_entry)
{
  auto *ctx = static_cast<TileActionCtx *> (user_data);
  if (ctx == nullptr)
    return nullptr;
  WinomeAppGrid *self = ctx->self;
  if (out_entry != nullptr)
    *out_entry = ctx->entry;
  app_grid_close_menu (GTK_WIDGET (self));
  return self;
}

bool
activate_or_launch_entry (const AppEntry &entry, bool force_new,
                          HMONITOR target_monitor)
{
  if (!force_new) {
    std::vector<RunningWindow> running =
        app_index_running_windows_for_entry (entry);
    if (!running.empty ()) {
      // Align with GNOME Shell app.activate(): prefer an existing window on
      // the current virtual desktop (and on target_monitor if multiple exist)
      // before jumping to another workspace.
      HWND best = nullptr;
      if (vd::available ()) {
        for (const RunningWindow &rw : running) {
          if (rw.hwnd != nullptr && vd::window_on_current (rw.hwnd)) {
            if (best == nullptr)
              best = rw.hwnd;
            if (target_monitor != nullptr &&
                MonitorFromWindow (rw.hwnd, MONITOR_DEFAULTTONEAREST) ==
                    target_monitor) {
              best = rw.hwnd;
              break;
            }
          }
        }
      }
      if (best == nullptr)
        best = running[0].hwnd;
      if (app_index_activate_hwnd (best))
        return true;
    }
  }
  return app_index_launch (entry, false, target_monitor);
}

std::string
resolve_default_folder_name (WinomeAppGrid *self,
                             const std::string &app_id_a,
                             const std::string &app_id_b)
{
  const std::string fallback = tr ("Unnamed Folder", "未命名文件夹");
  if (self == nullptr)
    return fallback;
  const AppEntry *ea = nullptr;
  const AppEntry *eb = nullptr;
  for (const AppEntry &e : self->all_apps) {
    if (e.id == app_id_a)
      ea = &e;
    if (e.id == app_id_b)
      eb = &e;
    if (ea != nullptr && eb != nullptr)
      break;
  }
  if (ea == nullptr || eb == nullptr)
    return fallback;
  const std::string raw = suggest_app_folder_name (*ea, *eb, "");
  if (raw.empty ())
    return fallback;
  if (raw == "Internet")
    return tr ("Internet", "互联网");
  if (raw == "Communication")
    return tr ("Communication", "通讯");
  if (raw == "Development")
    return tr ("Development", "开发");
  if (raw == "Office")
    return tr ("Office", "办公");
  if (raw == "Games")
    return tr ("Games", "游戏");
  if (raw == "Graphics")
    return tr ("Graphics", "图形");
  if (raw == "Media")
    return tr ("Media", "影音");
  if (raw == "Utilities")
    return tr ("Utilities", "实用工具");
  if (raw == "System")
    return tr ("System", "系统");
  return raw;
}

void
on_tile_action_launch (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  AppEntry entry;
  WinomeAppGrid *self = close_tile_menu_extract (user_data, &entry);
  if (self == nullptr)
    return;
  HMONITOR mon = monitor_manager_monitor_for_widget (GTK_WIDGET (self));
  if (app_index_launch (entry, false, mon)) {
    close_folder_dialog (self, true);
    if (self->on_launch_done != nullptr)
      self->on_launch_done (self->user_data);
  }
}

void
on_tile_action_admin (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  AppEntry entry;
  WinomeAppGrid *self = close_tile_menu_extract (user_data, &entry);
  if (self == nullptr)
    return;
  HMONITOR mon = monitor_manager_monitor_for_widget (GTK_WIDGET (self));
  if (app_index_launch (entry, true, mon)) {
    close_folder_dialog (self, true);
    if (self->on_launch_done != nullptr)
      self->on_launch_done (self->user_data);
  }
}

void
on_tile_action_pin (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  AppEntry entry;
  WinomeAppGrid *self = close_tile_menu_extract (user_data, &entry);
  if (self == nullptr)
    return;
  const bool had_folder = (self->folder_window != nullptr);
  const std::string open_fid = self->open_folder_id;
  const int open_fpage = self->folder_page;
  set_app_id_pinned (entry.id, true);
  if (self->index_loaded) {
    const std::vector<std::string> pinned = get_config ().pinned_apps;
    reconcile_app_grid_layout (&self->layout, self->all_apps,
                               std::max (self->current_page_size, 24), pinned);
    self->last_synced_pins = pinned;
    const bool keep_folder =
        had_folder && !open_fid.empty () &&
        app_grid_layout_find_folder (self->layout, open_fid) != nullptr;
    commit_layout_and_rebuild (self, keep_folder, open_fid, open_fpage);
  }
  if (self->on_pins_changed != nullptr)
    self->on_pins_changed (self->user_data);
}

void
on_tile_action_location (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  AppEntry entry;
  WinomeAppGrid *self = close_tile_menu_extract (user_data, &entry);
  if (self == nullptr)
    return;
  HMONITOR mon = monitor_manager_monitor_for_widget (GTK_WIDGET (self));
  if (app_index_open_location (entry, mon)) {
    close_folder_dialog (self, true);
    if (self->on_launch_done != nullptr)
      self->on_launch_done (self->user_data);
  }
}

void
on_tile_action_remove_from_folder (GtkButton *btn G_GNUC_UNUSED,
                                   gpointer user_data)
{
  auto *ctx = static_cast<TileActionCtx *> (user_data);
  if (ctx == nullptr || ctx->self == nullptr || ctx->in_folder_id.empty ())
    return;
  WinomeAppGrid *self = ctx->self;
  std::string fid = ctx->in_folder_id;
  std::string aid = ctx->entry.id;
  int fpage = self->folder_page;
  app_grid_close_menu (GTK_WIDGET (self));
  if (app_grid_layout_remove_from_folder (
          &self->layout, fid, aid, -1, -1,
          std::max (self->current_page_size, 24))) {
    const bool still_exists =
        app_grid_layout_find_folder (self->layout, fid) != nullptr;
    commit_layout_and_rebuild (self, still_exists, fid, fpage);
  }
}

struct WindowMenuCtx {
  WinomeAppGrid *self = nullptr;
  HWND hwnd = nullptr;
};

void
on_tile_action_window (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<WindowMenuCtx *> (user_data);
  WinomeAppGrid *self = ctx->self;
  HWND hwnd = ctx->hwnd;
  app_grid_close_menu (GTK_WIDGET (self));
  if (hwnd != nullptr && app_index_activate_hwnd (hwnd)) {
    close_folder_dialog (self, true);
    if (self->on_launch_done != nullptr)
      self->on_launch_done (self->user_data);
  }
}

struct QuitMenuCtx {
  WinomeAppGrid *self = nullptr;
  std::vector<HWND> hwnds;
};

gboolean
on_refresh_running_timer (gpointer user_data)
{
  WinomeAppGrid *self = WINOME_APP_GRID (user_data);
  self->refresh_timer = 0;
  update_running_dots_in_place (self);
  return G_SOURCE_REMOVE;
}

void
on_tile_action_quit (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<QuitMenuCtx *> (user_data);
  WinomeAppGrid *self = ctx->self;
  std::vector<HWND> hwnds = ctx->hwnds;
  app_grid_close_menu (GTK_WIDGET (self));
  for (HWND h : hwnds) {
    if (h != nullptr && IsWindow (h))
      PostMessageW (h, WM_CLOSE, 0, 0);
  }
  if (self->refresh_timer != 0)
    g_source_remove (self->refresh_timer);
  self->refresh_timer =
      g_timeout_add (350, on_refresh_running_timer, self);
}

GtkWidget *
make_menu_button (const char *text, GCallback cb, gpointer data,
                  bool ellipsize = false)
{
  return make_context_menu_item (text, cb, data, ellipsize, 28);
}

GtkWidget *
make_menu_separator (void)
{
  return make_context_menu_separator ();
}

void
finalize_context_popover (WinomeAppGrid *self, GtkWidget *tile,
                          GtkWidget *popover, GtkWidget *box)
{
  gtk_popover_set_child (GTK_POPOVER (popover), box);
  attach_context_popover_keyboard_nav (popover);

  g_signal_connect (
      popover, "closed", G_CALLBACK (+[] (GtkPopover *p, gpointer d) {
        auto *g = WINOME_APP_GRID (d);
        if (g->active_menu == GTK_WIDGET (p))
          g->active_menu = nullptr;
        clear_menu_tile_highlight (g);
        if (gtk_widget_get_parent (GTK_WIDGET (p)) != nullptr)
          gtk_widget_unparent (GTK_WIDGET (p));
        if (g->folder_window == nullptr && g->on_menu_closed != nullptr)
          g->on_menu_closed (g->menu_closed_data);
      }),
      self);

  self->menu_tile = tile;
  gtk_widget_add_css_class (tile, "checked");
  g_object_add_weak_pointer (G_OBJECT (tile),
                             reinterpret_cast<gpointer *> (&self->menu_tile));

  attach_context_popover_map_effects (popover, 140);

  self->active_menu = popover;
  popup_context_popover_with_foreground (popover, tile);
}

void
show_tile_context_menu (GtkWidget *tile, WinomeAppGrid *self,
                        const AppEntry &entry, const std::string &in_folder_id)
{
  app_grid_close_menu (GTK_WIDGET (self));
  app_grid_set_transition_opacity (GTK_WIDGET (self), false, 1.0);

  GtkWidget *popover = gtk_popover_new ();
  install_bundled_fonts (popover);
  gtk_widget_add_css_class (popover, "winome-context-popover");
  gtk_widget_set_parent (popover, tile);
  gtk_popover_set_has_arrow (GTK_POPOVER (popover), TRUE);
  gtk_popover_set_position (GTK_POPOVER (popover), GTK_POS_RIGHT);
  gtk_popover_set_offset (GTK_POPOVER (popover), 4, 0);
  // Disable modal autohide grab so right-clicking another app tile closes this
  // menu AND opens the new menu immediately in a single click.
  gtk_popover_set_autohide (GTK_POPOVER (popover), FALSE);

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);

  auto *ctx = new TileActionCtx{self, entry, -1, -1, in_folder_id};
  g_object_set_data_full (
      G_OBJECT (popover), "winome-tile-ctx", ctx,
      [] (gpointer p) { delete static_cast<TileActionCtx *> (p); });

  std::vector<RunningWindow> running =
      app_index_running_windows_for_entry (entry);

  if (!running.empty ()) {
    GtkWidget *hdr = gtk_label_new (tr ("Open Windows", "打开的窗口"));
    gtk_label_set_xalign (GTK_LABEL (hdr), 0.0f);
    gtk_widget_add_css_class (hdr, "popup-menu-item");
    gtk_widget_add_css_class (hdr, "popup-inactive-menu-item");
    gtk_widget_set_sensitive (hdr, FALSE);
    gtk_box_append (GTK_BOX (box), hdr);

    int shown = 0;
    for (const RunningWindow &rw : running) {
      if (shown >= 8)
        break;
      const char *title =
          !rw.title.empty () ? rw.title.c_str () : entry.name.c_str ();
      auto *wctx = new WindowMenuCtx{self, rw.hwnd};
      GtkWidget *wbtn =
          make_menu_button (title, G_CALLBACK (on_tile_action_window), wctx,
                            true);
      g_object_set_data_full (
          G_OBJECT (wbtn), "winome-win-ctx", wctx,
          [] (gpointer p) { delete static_cast<WindowMenuCtx *> (p); });
      gtk_box_append (GTK_BOX (box), wbtn);
      ++shown;
    }
    gtk_box_append (GTK_BOX (box), make_menu_separator ());
  }

  // Zero-injection Windows Jump List recent items / tasks (matching Dash, #8).
  {
    const std::wstring &jl_exe =
        !entry.target_exe.empty () ? entry.target_exe : entry.launch_path;
    const auto jl_items = jump_list_query_for_app (entry.id, jl_exe, 5);
    if (!jl_items.empty ()) {
      GtkWidget *jhdr = gtk_label_new (tr ("Recent & Tasks", "最近使用与任务"));
      gtk_label_set_xalign (GTK_LABEL (jhdr), 0.0f);
      gtk_widget_add_css_class (jhdr, "popup-menu-item");
      gtk_widget_add_css_class (jhdr, "popup-inactive-menu-item");
      gtk_widget_set_sensitive (jhdr, FALSE);
      gtk_box_append (GTK_BOX (box), jhdr);

      struct GridJumpCtx {
        WinomeAppGrid *self;
        JumpListEntry entry;
      };
      for (const JumpListEntry &je : jl_items) {
        auto *jctx = new GridJumpCtx{self, je};
        GtkWidget *jbtn = make_menu_button (
            je.title.c_str (),
            G_CALLBACK (+[] (GtkButton *, gpointer ud) {
              auto *p = static_cast<GridJumpCtx *> (ud);
              if (p == nullptr)
                return;
              WinomeAppGrid *s = p->self;
              JumpListEntry copy = p->entry;
              if (s != nullptr)
                app_grid_close_menu (GTK_WIDGET (s));
              jump_list_launch_entry (copy);
              if (s != nullptr && s->on_launch_done != nullptr)
                s->on_launch_done (s->user_data);
            }),
            jctx, true);
        g_object_set_data_full (
            G_OBJECT (jbtn), "winome-grid-jl-ctx", jctx,
            [] (gpointer p) { delete static_cast<GridJumpCtx *> (p); });
        gtk_box_append (GTK_BOX (box), jbtn);
      }
      gtk_box_append (GTK_BOX (box), make_menu_separator ());
    }
  }

  bool is_running = !running.empty ();
  gtk_box_append (
      GTK_BOX (box),
      make_menu_button (is_running ? tr ("New Window", "新建窗口")
                                   : tr ("Open", "打开"),
                        G_CALLBACK (on_tile_action_launch), ctx));

  bool has_disk_path =
      !entry.is_uwp &&
      (!entry.target_exe.empty () ||
       (!entry.launch_path.empty () &&
        entry.launch_path.rfind (L"shell:", 0) != 0));
  if (has_disk_path) {
    gtk_box_append (
        GTK_BOX (box),
        make_menu_button (tr ("Run as Administrator", "以管理员身份运行"),
                          G_CALLBACK (on_tile_action_admin), ctx));
  }

  gtk_box_append (GTK_BOX (box), make_menu_separator ());

  WinomeConfig cfg = get_config ();
  bool pinned = is_app_id_pinned (cfg.pinned_apps, entry.id);
  gtk_box_append (
      GTK_BOX (box),
      make_menu_button (pinned ? tr ("Unpin", "取消固定")
                               : tr ("Pin to Dash", "固定到程序坞"),
                        G_CALLBACK (on_tile_action_pin), ctx));

  if (!in_folder_id.empty ()) {
    gtk_box_append (
        GTK_BOX (box),
        make_menu_button (tr ("Remove from Folder", "移出文件夹"),
                          G_CALLBACK (on_tile_action_remove_from_folder), ctx));
  }

  if (has_disk_path) {
    gtk_box_append (
        GTK_BOX (box),
        make_menu_button (tr ("Open File Location", "打开文件所在位置"),
                          G_CALLBACK (on_tile_action_location), ctx));
  }

  // Plugin-registered app_grid.context_menu actions (P5-4).
  {
    const auto p_actions = plugin_host_get_context_actions (
        "app_grid.context_menu", entry.id, entry.name);
    if (!p_actions.empty ()) {
      gtk_box_append (GTK_BOX (box), make_menu_separator ());
      struct GridPluginActCtx {
        WinomeAppGrid *self;
        std::string plugin_id;
        std::string action_id;
        std::string app_id;
        std::string app_name;
      };
      for (const auto &act : p_actions) {
        auto *pctx = new GridPluginActCtx{
            self, act.plugin_id, act.action_id, entry.id, entry.name};
        GtkWidget *pbtn = make_menu_button (
            act.title.c_str (),
            G_CALLBACK (+[] (GtkButton *, gpointer ud) {
              auto *p = static_cast<GridPluginActCtx *> (ud);
              if (p == nullptr)
                return;
              app_grid_close_menu (GTK_WIDGET (p->self));
              plugin_host_emit_context_action (
                  p->plugin_id, "app_grid.context_menu", p->action_id,
                  p->app_id, p->app_name);
            }),
            pctx);
        g_object_set_data_full (
            G_OBJECT (pbtn), "winome-grid-plugin-act", pctx,
            [] (gpointer p) { delete static_cast<GridPluginActCtx *> (p); });
        gtk_box_append (GTK_BOX (box), pbtn);
      }
    }
  }

  if (is_running) {
    gtk_box_append (GTK_BOX (box), make_menu_separator ());
    std::vector<HWND> hwnds;
    hwnds.reserve (running.size ());
    for (const RunningWindow &rw : running)
      hwnds.push_back (rw.hwnd);
    auto *qctx = new QuitMenuCtx{self, std::move (hwnds)};
    GtkWidget *qbtn = make_menu_button (tr ("Quit", "退出"),
                                        G_CALLBACK (on_tile_action_quit), qctx);
    g_object_set_data_full (
        G_OBJECT (qbtn), "winome-quit-ctx", qctx,
        [] (gpointer p) { delete static_cast<QuitMenuCtx *> (p); });
    gtk_box_append (GTK_BOX (box), qbtn);
  }

  finalize_context_popover (self, tile, popover, box);
}

struct FolderMenuCtx {
  WinomeAppGrid *self = nullptr;
  AppGridItem item;
};

void
on_folder_menu_open (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<FolderMenuCtx *> (user_data);
  WinomeAppGrid *self = ctx->self;
  AppGridItem item = ctx->item;
  app_grid_close_menu (GTK_WIDGET (self));
  open_folder_dialog (self, item, false, 0);
}

void
on_folder_menu_rename (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<FolderMenuCtx *> (user_data);
  WinomeAppGrid *self = ctx->self;
  AppGridItem item = ctx->item;
  app_grid_close_menu (GTK_WIDGET (self));
  open_folder_dialog (self, item, true, 0);
}

void
on_folder_menu_ungroup (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<FolderMenuCtx *> (user_data);
  WinomeAppGrid *self = ctx->self;
  std::string fid = ctx->item.id;
  app_grid_close_menu (GTK_WIDGET (self));
  if (app_grid_layout_ungroup_folder (
          &self->layout, fid, std::max (self->current_page_size, 24))) {
    commit_layout_and_rebuild (self, false);
  }
}

void
show_folder_context_menu (GtkWidget *tile, WinomeAppGrid *self,
                          const AppGridItem &folder)
{
  app_grid_close_menu (GTK_WIDGET (self));
  app_grid_set_transition_opacity (GTK_WIDGET (self), false, 1.0);

  GtkWidget *popover = gtk_popover_new ();
  install_bundled_fonts (popover);
  gtk_widget_add_css_class (popover, "winome-context-popover");
  gtk_widget_set_parent (popover, tile);
  gtk_popover_set_has_arrow (GTK_POPOVER (popover), TRUE);
  gtk_popover_set_position (GTK_POPOVER (popover), GTK_POS_RIGHT);
  gtk_popover_set_offset (GTK_POPOVER (popover), 4, 0);
  // Disable modal autohide grab so right-clicking another app tile closes this
  // menu AND opens the new menu immediately in a single click.
  gtk_popover_set_autohide (GTK_POPOVER (popover), FALSE);

  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
  auto *ctx = new FolderMenuCtx{self, folder};
  g_object_set_data_full (
      G_OBJECT (popover), "winome-folder-menu-ctx", ctx,
      [] (gpointer p) { delete static_cast<FolderMenuCtx *> (p); });

  gtk_box_append (
      GTK_BOX (box),
      make_menu_button (tr ("Open", "打开"), G_CALLBACK (on_folder_menu_open),
                        ctx));
  gtk_box_append (
      GTK_BOX (box),
      make_menu_button (tr ("Rename", "重命名"),
                        G_CALLBACK (on_folder_menu_rename), ctx));
  gtk_box_append (GTK_BOX (box), make_menu_separator ());
  gtk_box_append (
      GTK_BOX (box),
      make_menu_button (tr ("Ungroup", "解散文件夹"),
                        G_CALLBACK (on_folder_menu_ungroup), ctx));

  finalize_context_popover (self, tile, popover, box);
}

void
on_tile_clicked (GtkButton *btn, gpointer user_data)
{
  auto *ctx = static_cast<TileActionCtx *> (user_data);
  if (ctx == nullptr || ctx->self == nullptr)
    return;
  if (ctx->self->active_menu != nullptr &&
      ctx->self->menu_tile == GTK_WIDGET (btn)) {
    return;
  }
  if (winome::consume_widget_long_press_suppress (G_OBJECT (btn),
                                                  g_get_monotonic_time ())) {
    return;
  }
  if ((ctx->self->main_drag != nullptr &&
       (ctx->self->main_drag->active ||
        ctx->self->main_drag->lp.menu_opened)) ||
      (ctx->self->folder_drag != nullptr &&
       (ctx->self->folder_drag->active ||
        ctx->self->folder_drag->lp.menu_opened))) {
    return;
  }
  bool ctrl = (GetKeyState (VK_CONTROL) & 0x8000) != 0;
  HMONITOR mon = monitor_manager_monitor_for_widget (GTK_WIDGET (ctx->self));
  if (activate_or_launch_entry (ctx->entry, ctrl, mon)) {
    close_folder_dialog (ctx->self, true);
    if (ctx->self->on_launch_done != nullptr)
      ctx->self->on_launch_done (ctx->self->user_data);
  }
}

void
on_tile_middle_click (GtkGestureClick *gesture G_GNUC_UNUSED,
                      int n_press G_GNUC_UNUSED, double x G_GNUC_UNUSED,
                      double y G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<TileActionCtx *> (user_data);
  HMONITOR mon = monitor_manager_monitor_for_widget (GTK_WIDGET (ctx->self));
  if (app_index_launch (ctx->entry, false, mon)) {
    close_folder_dialog (ctx->self, true);
    if (ctx->self->on_launch_done != nullptr)
      ctx->self->on_launch_done (ctx->self->user_data);
  }
}

void
on_tile_right_click (GtkGestureClick *gesture, int n_press G_GNUC_UNUSED,
                     double x G_GNUC_UNUSED, double y G_GNUC_UNUSED,
                     gpointer user_data)
{
  auto *ctx = static_cast<TileActionCtx *> (user_data);
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  GtkWidget *tile =
      gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture));
  show_tile_context_menu (tile, ctx->self, ctx->entry, ctx->in_folder_id);
}

void
on_folder_tile_right_click (GtkGestureClick *gesture, int n_press G_GNUC_UNUSED,
                            double x G_GNUC_UNUSED, double y G_GNUC_UNUSED,
                            gpointer user_data)
{
  auto *ctx = static_cast<FolderTileCtx *> (user_data);
  gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
  GtkWidget *tile =
      gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (gesture));
  show_folder_context_menu (tile, ctx->self, ctx->item);
}

gboolean
on_tile_key_pressed (GtkEventControllerKey *ctrl, guint keyval,
                     guint keycode G_GNUC_UNUSED, GdkModifierType state,
                     gpointer user_data)
{
  auto *ctx = static_cast<TileActionCtx *> (user_data);
  if (ctx == nullptr || ctx->self == nullptr)
    return GDK_EVENT_PROPAGATE;
  if ((state & GDK_CONTROL_MASK) != 0 &&
      (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter)) {
    HMONITOR mon = monitor_manager_monitor_for_widget (GTK_WIDGET (ctx->self));
    if (app_index_launch (ctx->entry, false, mon)) {
      close_folder_dialog (ctx->self, true);
      if (ctx->self->on_launch_done != nullptr)
        ctx->self->on_launch_done (ctx->self->user_data);
    }
    return GDK_EVENT_STOP;
  }
  bool is_menu_key =
      keyval == GDK_KEY_Menu ||
      (keyval == GDK_KEY_F10 && (state & GDK_SHIFT_MASK) != 0);
  if (!is_menu_key)
    return GDK_EVENT_PROPAGATE;
  GtkWidget *tile =
      gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (ctrl));
  show_tile_context_menu (tile, ctx->self, ctx->entry, ctx->in_folder_id);
  return GDK_EVENT_STOP;
}

gboolean
on_folder_tile_key_pressed (GtkEventControllerKey *ctrl, guint keyval,
                            guint keycode G_GNUC_UNUSED, GdkModifierType state,
                            gpointer user_data)
{
  bool is_menu_key =
      keyval == GDK_KEY_Menu ||
      (keyval == GDK_KEY_F10 && (state & GDK_SHIFT_MASK) != 0);
  if (!is_menu_key)
    return GDK_EVENT_PROPAGATE;
  auto *ctx = static_cast<FolderTileCtx *> (user_data);
  if (ctx == nullptr || ctx->self == nullptr)
    return GDK_EVENT_PROPAGATE;
  GtkWidget *tile =
      gtk_event_controller_get_widget (GTK_EVENT_CONTROLLER (ctrl));
  show_folder_context_menu (tile, ctx->self, ctx->item);
  return GDK_EVENT_STOP;
}

void
collapse_tile_label (GtkWidget *tile)
{
  if (tile == nullptr || !GTK_IS_WIDGET (tile))
    return;
  auto *lbl =
      GTK_WIDGET (g_object_get_data (G_OBJECT (tile), "winome-tile-label"));
  if (lbl != nullptr && GTK_IS_LABEL (lbl)) {
    gtk_label_set_lines (GTK_LABEL (lbl), 1);
    gtk_label_set_wrap (GTK_LABEL (lbl), FALSE);
    gtk_label_set_ellipsize (GTK_LABEL (lbl), PANGO_ELLIPSIZE_END);
  }
}

void
attach_tile_hover_label_expand (WinomeAppGrid *self, GtkWidget *tile,
                                GtkWidget *lbl)
{
  if (tile == nullptr || lbl == nullptr)
    return;
  g_object_set_data (G_OBJECT (tile), "winome-tile-label", lbl);
  struct HoverExpandCtx {
    WinomeAppGrid *self = nullptr;
    GtkWidget *tile = nullptr;
    GtkWidget *lbl = nullptr;
  };
  auto *hctx = new HoverExpandCtx{self, tile, lbl};
  g_object_set_data_full (
      G_OBJECT (tile), "winome-hover-expand-ctx", hctx,
      [] (gpointer p) { delete static_cast<HoverExpandCtx *> (p); });

  struct HoverExpandHelper {
    static void expand (HoverExpandCtx *ctx)
    {
      if (ctx == nullptr || ctx->tile == nullptr || ctx->lbl == nullptr ||
          !GTK_IS_LABEL (ctx->lbl)) {
        return;
      }
      if (ctx->self != nullptr &&
          ((ctx->self->main_drag != nullptr && ctx->self->main_drag->active) ||
           (ctx->self->folder_drag != nullptr &&
            ctx->self->folder_drag->active))) {
        return;
      }
      // Match upstream AppDisplay._updateMultiline (appDisplay.js:1899):
      // only expand when the single-line label is actually truncated.
      PangoLayout *lo = gtk_label_get_layout (GTK_LABEL (ctx->lbl));
      if (lo == nullptr || !pango_layout_is_ellipsized (lo))
        return;
      gtk_label_set_ellipsize (GTK_LABEL (ctx->lbl), PANGO_ELLIPSIZE_NONE);
      gtk_label_set_wrap (GTK_LABEL (ctx->lbl), TRUE);
      gtk_label_set_wrap_mode (GTK_LABEL (ctx->lbl), PANGO_WRAP_WORD_CHAR);
      gtk_label_set_lines (GTK_LABEL (ctx->lbl), 4);
      // Raise the slot to the top of its GtkGrid paint order so the expanded
      // title floats cleanly above neighboring rows without moving any cell.
      GtkWidget *slot = gtk_widget_get_parent (ctx->tile);
      if (slot != nullptr && WINOME_IS_APP_TILE_SLOT (slot)) {
        GtkWidget *grid = gtk_widget_get_parent (slot);
        if (grid != nullptr && GTK_IS_GRID (grid))
          gtk_widget_insert_before (slot, grid, nullptr);
      }
    }
  };

  GtkEventController *motion = gtk_event_controller_motion_new ();
  g_signal_connect (
      motion, "enter",
      G_CALLBACK (+[] (GtkEventControllerMotion *m G_GNUC_UNUSED,
                       double x G_GNUC_UNUSED, double y G_GNUC_UNUSED,
                       gpointer ud) {
        HoverExpandHelper::expand (static_cast<HoverExpandCtx *> (ud));
      }),
      hctx);
  g_signal_connect (
      motion, "leave",
      G_CALLBACK (+[] (GtkEventControllerMotion *m G_GNUC_UNUSED, gpointer ud) {
        auto *ctx = static_cast<HoverExpandCtx *> (ud);
        if (ctx != nullptr && !gtk_widget_has_focus (ctx->tile))
          collapse_tile_label (ctx->tile);
      }),
      hctx);
  gtk_widget_add_controller (tile, motion);

  GtkEventController *focus_ctrl = gtk_event_controller_focus_new ();
  g_signal_connect (
      focus_ctrl, "enter",
      G_CALLBACK (+[] (GtkEventControllerFocus *f G_GNUC_UNUSED, gpointer ud) {
        HoverExpandHelper::expand (static_cast<HoverExpandCtx *> (ud));
      }),
      hctx);
  g_signal_connect (
      focus_ctrl, "leave",
      G_CALLBACK (+[] (GtkEventControllerFocus *f G_GNUC_UNUSED, gpointer ud) {
        auto *ctx = static_cast<HoverExpandCtx *> (ud);
        if (ctx != nullptr)
          collapse_tile_label (ctx->tile);
      }),
      hctx);
  gtk_widget_add_controller (tile, focus_ctrl);
}

void
on_prev_clicked (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  app_grid_prev_page (GTK_WIDGET (user_data));
}

void
on_next_clicked (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  app_grid_next_page (GTK_WIDGET (user_data));
}

struct PageDotCtx {
  WinomeAppGrid *self = nullptr;
  int page = 0;
};

void
update_page_controls (WinomeAppGrid *self)
{
  int total = std::max (self->total_pages, 1);
  bool multi_page = total > 1;
  bool has_prev = self->page > 0;
  bool has_next = self->page + 1 < total;

  if (self->prev_btn != nullptr && GTK_IS_WIDGET (self->prev_btn)) {
    gtk_widget_set_visible (self->prev_btn, multi_page);
    gtk_widget_set_sensitive (self->prev_btn, has_prev);
    gtk_widget_set_can_target (self->prev_btn, has_prev);
    gtk_widget_set_opacity (self->prev_btn, has_prev ? 1.0 : 0.0);
  }
  if (self->next_btn != nullptr && GTK_IS_WIDGET (self->next_btn)) {
    gtk_widget_set_visible (self->next_btn, multi_page);
    gtk_widget_set_sensitive (self->next_btn, has_next);
    gtk_widget_set_can_target (self->next_btn, has_next);
    gtk_widget_set_opacity (self->next_btn, has_next ? 1.0 : 0.0);
  }
  if (self->indicators_box != nullptr && GTK_IS_WIDGET (self->indicators_box))
    gtk_widget_set_visible (self->indicators_box, multi_page);

  for (int p = 0; p < (int)self->page_dots.size (); ++p) {
    GtkWidget *dot_btn = self->page_dots[p];
    if (dot_btn == nullptr)
      continue;
    if (p == self->page)
      gtk_widget_add_css_class (dot_btn, "active");
    else
      gtk_widget_remove_css_class (dot_btn, "active");
  }
}

void
switch_to_page (WinomeAppGrid *self, int target_page, guint duration_ms = 250)
{
  if (self == nullptr)
    return;
  int clamped = std::clamp (target_page, 0, std::max (self->total_pages - 1, 0));
  if (clamped == self->page &&
      (self->pages_stack == nullptr ||
       std::fabs (pager_get_pos (self->pages_stack) - clamped) < 0.002)) {
    return;
  }
  app_grid_close_menu (GTK_WIDGET (self));
  self->page = clamped;
  if (self->pages_stack != nullptr)
    pager_animate_to (self->pages_stack, self->page, duration_ms);
  update_page_controls (self);
}

void
on_page_dot_clicked (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<PageDotCtx *> (user_data);
  switch_to_page (ctx->self, ctx->page);
}

gboolean
on_grid_scroll (GtkEventControllerScroll *ctrl G_GNUC_UNUSED, double dx,
                double dy, gpointer user_data)
{
  WinomeAppGrid *self = WINOME_APP_GRID (user_data);
  if (self->folder_window != nullptr)
    return FALSE;
  double delta = (std::abs (dy) >= std::abs (dx)) ? dy : dx;
  if (std::abs (delta) < 1e-4)
    return FALSE;
  const gint64 now_us = g_get_monotonic_time ();
  const int step = winome::resolve_workspace_scroll_step (
      delta, now_us - self->last_scroll_us, &self->scroll_accum,
      150000, 150000);
  if (step == 0)
    return TRUE;
  self->last_scroll_us = now_us;
  if (step > 0)
    app_grid_next_page (GTK_WIDGET (self));
  else
    app_grid_prev_page (GTK_WIDGET (self));
  return TRUE;
}

int
lookup_icon_label_spacing (void)
{
  if (StEngine *e = StEngine::get ()) {
    StEngine::Node tile (*e, nullptr, "", "overview-tile", "");
    StEngine::Node icon (*e, &tile, "", "overview-icon",
                         "overview-icon-with-label");
    StEngine::Node box (*e, &icon, "StBoxLayout", "", "");
    double v = 0.0;
    if (box.lookup_length ("spacing", &v) && v >= 0.0)
      return (int)(v + 0.5);
  }
  return 6;
}

struct IconBatchPayload {
  WinomeAppGrid *self = nullptr;
  std::shared_ptr<std::atomic<bool>> alive;
  uint64_t gen = 0;
  int size = 0;
  bool worker_done = false;
  std::vector<RawDecodedIcon> items;
  std::vector<std::string> cached_ids;
};

using OverviewAnimatingProbe = bool (*) ();
static std::atomic<OverviewAnimatingProbe> g_overview_animating_probe{nullptr};

gboolean
on_icon_batch_idle (gpointer user_data)
{
  auto *payload = static_cast<IconBatchPayload *> (user_data);
  bool alive =
      payload->alive && payload->alive->load (std::memory_order_acquire);
  if (alive && payload->self != nullptr && payload->self->async != nullptr) {
    OverviewAnimatingProbe probe =
        g_overview_animating_probe.load (std::memory_order_acquire);
    if (probe != nullptr && probe ()) {
      g_timeout_add_full (G_PRIORITY_LOW, 45, on_icon_batch_idle, payload,
                          nullptr);
      return G_SOURCE_REMOVE;
    }
    AppGridAsyncState *st = payload->self->async;
    const bool matching_gen =
        (payload->gen == st->icon_gen && payload->size == st->built_load_px);
    const bool frozen = payload->self->transition_frozen;
    for (RawDecodedIcon &raw : payload->items) {
      if (raw.bytes == nullptr)
        continue;
      GdkTexture *tex = app_icon_texture_from_raw (raw);
      if (tex != nullptr) {
        app_icon_cache_store (raw.id, raw.size, tex);
        if (matching_gen) {
          if (frozen) {
            st->deferred_apply_ids.push_back (raw.id);
            payload->self->frozen_dirty_icons = true;
          } else {
            apply_texture_to_targets (st, raw.id, tex);
            ++payload->self->visual_version;
          }
        }
        g_object_unref (tex);
      }
    }
    if (matching_gen) {
      for (const std::string &cid : payload->cached_ids) {
        if (frozen) {
          st->deferred_apply_ids.push_back (cid);
          payload->self->frozen_dirty_icons = true;
        } else if (GdkTexture *tex =
                       app_icon_cache_lookup (cid, payload->size)) {
          apply_texture_to_targets (st, cid, tex);
          ++payload->self->visual_version;
          g_object_unref (tex);
        }
      }
    }
    if (payload->worker_done) {
      if (st->active_workers > 0)
        --st->active_workers;
      if (!st->pending_jobs.empty ())
        maybe_start_icon_worker (payload->self);
    }
  }
  for (RawDecodedIcon &raw : payload->items)
    app_icon_raw_clear (raw);
  delete payload;
  return G_SOURCE_REMOVE;
}

struct IconWorkPacket {
  WinomeAppGrid *self = nullptr;
  std::vector<PendingIconJob> jobs;
  uint64_t gen = 0;
  int load_px = 0;
  std::shared_ptr<std::atomic<bool>> alive;
  std::shared_ptr<std::atomic<uint64_t>> shared_gen;
};

// Single persistent STA COM worker thread shared across all WinomeAppGrid
// instances (eliminating repeated OS thread spawn + COM apartment setup/teardown
// and preventing duplicate concurrent icon decodes across multi-monitor grids).
struct SharedIconDecodeWorker {
  std::mutex mu;
  std::condition_variable cv;
  std::deque<IconWorkPacket> queue;
  bool started = false;

  void enqueue (IconWorkPacket pkt)
  {
    std::lock_guard<std::mutex> lk (mu);
    if (!started) {
      started = true;
      std::thread ([this] () { run (); }).detach ();
    }
    queue.push_back (std::move (pkt));
    cv.notify_one ();
  }

  void run ()
  {
    HRESULT hr = CoInitializeEx (
        nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool did_co = SUCCEEDED (hr);
    constexpr size_t kBatchSize = 12;

    for (;;) {
      IconWorkPacket pkt;
      {
        std::unique_lock<std::mutex> lk (mu);
        cv.wait (lk, [this] () { return !queue.empty (); });
        pkt = std::move (queue.front ());
        queue.pop_front ();
      }

      std::vector<RawDecodedIcon> batch;
      std::vector<std::string> cached_ids;
      batch.reserve (kBatchSize);

      auto flush_batch = [&] (bool done) {
        if (batch.empty () && cached_ids.empty () && !done)
          return;
        auto *payload = new IconBatchPayload ();
        payload->self = pkt.self;
        payload->alive = pkt.alive;
        payload->gen = pkt.gen;
        payload->size = pkt.load_px;
        payload->worker_done = done;
        payload->items = std::move (batch);
        payload->cached_ids = std::move (cached_ids);
        batch.clear ();
        cached_ids.clear ();
        g_idle_add_full (G_PRIORITY_LOW, on_icon_batch_idle, payload, nullptr);
      };

      for (const PendingIconJob &job : pkt.jobs) {
        if (!pkt.alive->load (std::memory_order_acquire) ||
            pkt.shared_gen->load (std::memory_order_acquire) != pkt.gen) {
          break;
        }
        if (app_icon_cache_contains (job.entry.id, pkt.load_px)) {
          cached_ids.push_back (job.entry.id);
          if (batch.size () + cached_ids.size () >= kBatchSize)
            flush_batch (false);
          continue;
        }
        if (app_icon_is_neg_cached (job.entry.id, pkt.load_px))
          continue;
        RawDecodedIcon raw =
            app_icon_decode_entry_raw (job.entry, pkt.load_px);
        if (raw.bytes != nullptr) {
          batch.push_back (std::move (raw));
          if (batch.size () + cached_ids.size () >= kBatchSize)
            flush_batch (false);
        } else {
          app_icon_raw_clear (raw);
          app_icon_store_neg_cache (job.entry.id, pkt.load_px);
        }
      }
      flush_batch (true);
    }

    if (did_co)
      CoUninitialize ();
  }
};

SharedIconDecodeWorker &
shared_icon_worker ()
{
  static auto *s_worker = new SharedIconDecodeWorker ();
  return *s_worker;
}

void
maybe_start_icon_worker (WinomeAppGrid *self)
{
  if (self == nullptr || self->async == nullptr)
    return;
  AppGridAsyncState *st = self->async;
  if (st->pending_jobs.empty ())
    return;

  std::vector<PendingIconJob> remaining;
  remaining.reserve (st->pending_jobs.size ());
  int load_px = st->built_load_px;
  for (const PendingIconJob &job : st->pending_jobs) {
    if (GdkTexture *tex = app_icon_cache_lookup (job.entry.id, load_px)) {
      apply_texture_to_targets (st, job.entry.id, tex);
      g_object_unref (tex);
    } else if (!app_icon_is_neg_cached (job.entry.id, load_px)) {
      remaining.push_back (job);
    }
  }
  st->pending_jobs = std::move (remaining);
  if (st->pending_jobs.empty ())
    return;

  if (!gtk_widget_get_realized (GTK_WIDGET (self)) && !st->prewarm_active)
    return;
  if (st->active_workers >= 1)
    return;

  int active_page = self->page;
  std::vector<PendingIconJob> jobs;
  jobs.reserve (st->pending_jobs.size ());
  std::unordered_set<std::string> seen;
  for (const PendingIconJob &job : st->pending_jobs) {
    if (seen.insert (job.entry.id).second)
      jobs.push_back (job);
  }
  st->pending_jobs.clear ();
  std::stable_sort (
      jobs.begin (), jobs.end (),
      [active_page] (const PendingIconJob &a, const PendingIconJob &b) {
        int da = std::abs (a.page - active_page);
        int db = std::abs (b.page - active_page);
        if ((da == 0) != (db == 0))
          return da == 0;
        if (da != db)
          return da < db;
        return a.page < b.page;
      });

  ++st->active_workers;
  IconWorkPacket pkt;
  pkt.self = self;
  pkt.jobs = std::move (jobs);
  pkt.gen = st->icon_gen;
  pkt.load_px = load_px;
  pkt.alive = st->alive;
  pkt.shared_gen = st->shared_gen;
  shared_icon_worker ().enqueue (std::move (pkt));
}

void
on_grid_realize (GtkWidget *widget, gpointer user_data G_GNUC_UNUSED)
{
  maybe_start_icon_worker (WINOME_APP_GRID (widget));
}

GtkWidget *
build_app_tile (WinomeAppGrid *self, const AppEntry &entry, int icon_size,
                int load_px, int page_idx, int slot_idx, int tile_w, int tile_h,
                int label_spacing, bool is_running,
                const std::string &in_folder_id = "")
{
  GtkWidget *btn = gtk_button_new ();
  gtk_widget_set_name (btn, "winome-app-tile");
  gtk_widget_add_css_class (btn, "overview-tile");
  gtk_widget_set_focus_on_click (btn, FALSE);
  gtk_widget_set_size_request (btn, tile_w, tile_h);
  gtk_widget_set_halign (btn, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (btn, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (btn, entry.name.c_str ());

  GtkWidget *overlay = gtk_overlay_new ();
  gtk_widget_set_hexpand (overlay, TRUE);
  gtk_widget_set_vexpand (overlay, TRUE);

  GtkWidget *content =
      gtk_box_new (GTK_ORIENTATION_VERTICAL, label_spacing);
  gtk_widget_add_css_class (content, "overview-icon");
  gtk_widget_add_css_class (content, "overview-icon-with-label");
  gtk_widget_set_halign (content, GTK_ALIGN_CENTER);
  // Anchor from top so hovering/expanding a long multi-line label grows ONLY
  // downward while keeping the icon locked at its exact resting Y pixel.
  // Match GNOME BaseIcon inside .overview-tile (padding: 12px): no extra
  // content margin_bottom (running dot sits in the 12px bottom padding via
  // CSS translateY(6px), matching upstream _app-grid.scss offset-y: 6px).
  gtk_widget_set_valign (content, GTK_ALIGN_START);
  int top_pad = std::max ((tile_h - 24 - icon_size - label_spacing - 20) / 2, 0);
  gtk_widget_set_margin_top (content, top_pad);
  gtk_widget_set_margin_bottom (content, 0);

  GtkWidget *icon_w = winome_app_icon_new (icon_size);
  if (GdkTexture *tex = app_icon_cache_lookup (entry.id, load_px)) {
    winome_app_icon_set_texture (icon_w, tex);
    g_object_unref (tex);
  } else if (self->async != nullptr) {
    self->async->pending_jobs.push_back (PendingIconJob{entry, page_idx});
    add_icon_target (self->async, entry.id, icon_w, !in_folder_id.empty ());
  }
  gtk_widget_set_halign (icon_w, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (content), icon_w);

  GtkWidget *lbl = gtk_label_new (entry.name.c_str ());
  gtk_label_set_lines (GTK_LABEL (lbl), 1);
  gtk_label_set_wrap (GTK_LABEL (lbl), FALSE);
  gtk_label_set_ellipsize (GTK_LABEL (lbl), PANGO_ELLIPSIZE_END);
  gtk_label_set_justify (GTK_LABEL (lbl), GTK_JUSTIFY_CENTER);
  gtk_label_set_max_width_chars (GTK_LABEL (lbl), 14);
  gtk_widget_set_halign (lbl, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (content), lbl);

  gtk_overlay_set_child (GTK_OVERLAY (overlay), content);

  GtkWidget *dot = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (dot, "app-grid-running-dot");
  gtk_widget_set_halign (dot, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (dot, GTK_ALIGN_END);
  gtk_widget_set_visible (dot, is_running);
  gtk_overlay_add_overlay (GTK_OVERLAY (overlay), dot);

  if (get_config ().show_app_unread_badges) {
    const int unread = notifications_unread_count_for_app (entry.id, entry.name);
    if (unread > 0) {
      char btxt[12];
      if (unread > 99)
        std::snprintf (btxt, sizeof (btxt), "99+");
      else
        std::snprintf (btxt, sizeof (btxt), "%d", unread);
      GtkWidget *badge = gtk_label_new (btxt);
      gtk_widget_set_name (badge, "winome-unread-badge");
      gtk_widget_add_css_class (badge, "winome-unread-badge");
      gtk_widget_set_halign (badge, GTK_ALIGN_END);
      gtk_widget_set_valign (badge, GTK_ALIGN_START);
      gtk_widget_set_margin_top (badge, std::max (top_pad - 2, 2));
      gtk_widget_set_margin_end (badge, std::max ((tile_w - icon_size) / 2 - 6, 4));
      gtk_widget_set_can_target (badge, FALSE);
      gtk_overlay_add_overlay (GTK_OVERLAY (overlay), badge);
    }
  }

  gtk_button_set_child (GTK_BUTTON (btn), overlay);
  attach_tile_hover_label_expand (self, btn, lbl);

  auto *ctx =
      new TileActionCtx{self, entry, page_idx, slot_idx, in_folder_id};
  g_object_set_data_full (
      G_OBJECT (btn), "winome-tile-action", ctx,
      [] (gpointer p) { delete static_cast<TileActionCtx *> (p); });
  g_object_set_data (G_OBJECT (btn), "winome-running-dot", dot);
  g_object_set_data (G_OBJECT (btn), "winome-tile-icon", icon_w);
  g_signal_connect (btn, "clicked", G_CALLBACK (on_tile_clicked), ctx);

  GtkGesture *mclick = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (mclick),
                                 GDK_BUTTON_MIDDLE);
  g_signal_connect (mclick, "pressed", G_CALLBACK (on_tile_middle_click), ctx);
  gtk_widget_add_controller (btn, GTK_EVENT_CONTROLLER (mclick));

  GtkGesture *rclick = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (rclick),
                                 GDK_BUTTON_SECONDARY);
  g_signal_connect (rclick, "released", G_CALLBACK (on_tile_right_click), ctx);
  gtk_widget_add_controller (btn, GTK_EVENT_CONTROLLER (rclick));

  GtkEventController *keys = gtk_event_controller_key_new ();
  g_signal_connect (keys, "key-pressed", G_CALLBACK (on_tile_key_pressed), ctx);
  gtk_widget_add_controller (btn, keys);

  return winome_app_tile_slot_new (btn, tile_w, tile_h);
}

GtkWidget *
build_drag_ghost_widget (WinomeAppGrid *self, const AppGridItem &item,
                         int icon_size, int *out_ghost_size)
{
  // Match upstream GNOME AppIcon.getDragActor() (appDisplay.js:3083):
  // bare shrunken icon texture (Dash icon size) with NO background box, NO
  // shadow, and NO text label.
  const int ghost_icon_sz =
      std::clamp (static_cast<int> (std::lround (icon_size * 0.68)), 36, 96);
  if (out_ghost_size != nullptr)
    *out_ghost_size = ghost_icon_sz;

  GtkWidget *ghost = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (ghost, "app-grid-drag-ghost");
  gtk_widget_set_can_target (ghost, FALSE);
  gtk_widget_set_size_request (ghost, ghost_icon_sz, ghost_icon_sz);
  gtk_widget_set_halign (ghost, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (ghost, GTK_ALIGN_CENTER);

  int load_px =
      (self->async != nullptr && self->async->built_load_px > 0)
          ? self->async->built_load_px
          : std::clamp (icon_size * 2, 96, 256);

  if (item.kind == AppGridItemKind::Folder) {
    GtkWidget *grid = gtk_grid_new ();
    gtk_grid_set_column_spacing (GTK_GRID (grid), 4);
    gtk_grid_set_row_spacing (GTK_GRID (grid), 4);
    gtk_grid_set_column_homogeneous (GTK_GRID (grid), TRUE);
    gtk_grid_set_row_homogeneous (GTK_GRID (grid), TRUE);
    gtk_widget_set_size_request (grid, ghost_icon_sz, ghost_icon_sz);
    gtk_widget_set_halign (grid, GTK_ALIGN_CENTER);
    int mini_px =
        std::max (static_cast<int> (std::floor (ghost_icon_sz * 0.42)), 14);
    size_t limit = std::min<size_t> (item.children.size (), 4);
    for (size_t i = 0; i < 4; ++i) {
      GtkWidget *cell = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
      gtk_widget_set_size_request (cell, mini_px, mini_px);
      if (i < limit) {
        GtkWidget *mini = winome_app_icon_new (mini_px);
        if (GdkTexture *tex =
                app_icon_cache_lookup (item.children[i].id, load_px)) {
          winome_app_icon_set_texture (mini, tex);
          g_object_unref (tex);
        }
        gtk_box_append (GTK_BOX (cell), mini);
      }
      gtk_grid_attach (GTK_GRID (grid), cell, static_cast<int> (i % 2),
                       static_cast<int> (i / 2), 1, 1);
    }
    gtk_box_append (GTK_BOX (ghost), grid);
  } else {
    GtkWidget *icon_w = winome_app_icon_new (ghost_icon_sz);
    if (GdkTexture *tex = app_icon_cache_lookup (item.app.id, load_px)) {
      winome_app_icon_set_texture (icon_w, tex);
      g_object_unref (tex);
    }
    gtk_widget_set_halign (icon_w, GTK_ALIGN_CENTER);
    gtk_box_append (GTK_BOX (ghost), icon_w);
  }

  return ghost;
}

bool
app_grid_widget_point_to_screen (GtkWidget *coord_widget, double lx, double ly,
                                 POINT *out_pt, int *out_scale)
{
  if (coord_widget == nullptr || out_pt == nullptr)
    return false;
  GtkRoot *root = gtk_widget_get_root (coord_widget);
  if (root == nullptr || !GTK_IS_NATIVE (root))
    return false;
  GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (root));
  if (surf == nullptr)
    return false;
  HWND hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surf));
  if (hwnd == nullptr || !IsWindow (hwnd))
    return false;
  graphene_point_t in =
      GRAPHENE_POINT_INIT (static_cast<float> (lx), static_cast<float> (ly));
  graphene_point_t out{};
  if (!gtk_widget_compute_point (coord_widget, GTK_WIDGET (root), &in, &out))
    return false;
  const int scale = std::max (gtk_widget_get_scale_factor (GTK_WIDGET (root)), 1);
  POINT pt{static_cast<LONG> (std::lround (out.x * scale)),
           static_cast<LONG> (std::lround (out.y * scale))};
  if (!ClientToScreen (hwnd, &pt))
    return false;
  *out_pt = pt;
  if (out_scale != nullptr)
    *out_scale = scale;
  return true;
}

bool
start_dcomp_app_grid_drag_ghost (WinomeAppGrid *self, const AppGridItem &item,
                                 int icon_css_px, GtkWidget *coord_widget,
                                 double lx, double ly)
{
  if (self == nullptr || !dcomp_drag_icon_ghost_is_available ())
    return false;
  POINT scr{};
  int scale = 1;
  if (!app_grid_widget_point_to_screen (coord_widget, lx, ly, &scr, &scale))
    return false;

  const int ghost_css =
      std::clamp (static_cast<int> (std::lround (icon_css_px * 0.68)), 36, 96);
  const int ghost_phys = std::max (24, ghost_css * scale);
  const int load_px =
      (self->async != nullptr && self->async->built_load_px > 0)
          ? self->async->built_load_px
          : std::clamp (icon_css_px * std::max (scale, 2), 96, 256);

  if (item.kind == AppGridItemKind::Folder) {
    const int pad = 6 * scale;
    const int total = ghost_phys + 2 * pad;
    cairo_surface_t *surf =
        cairo_image_surface_create (CAIRO_FORMAT_ARGB32, total, total);
    if (surf == nullptr || cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
      if (surf != nullptr)
        cairo_surface_destroy (surf);
      return false;
    }
    cairo_t *cr = cairo_create (surf);
    cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.0);
    cairo_paint (cr);
    cairo_set_operator (cr, CAIRO_OPERATOR_OVER);

    const double radius = ghost_phys * 0.22;
    // Soft lift shadow under the folder tile.
    cairo_add_rounded_rect (cr, pad, pad + 2.0 * scale, ghost_phys, ghost_phys,
                            radius);
    cairo_set_source_rgba (cr, 0.0, 0.0, 0.0, 0.26);
    cairo_fill (cr);

    // Translucent GNOME folder container pill.
    cairo_add_rounded_rect (cr, pad, pad, ghost_phys, ghost_phys, radius);
    cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.14);
    cairo_fill_preserve (cr);
    cairo_set_line_width (cr, std::max (1.0, 1.0 * scale));
    cairo_set_source_rgba (cr, 1.0, 1.0, 1.0, 0.12);
    cairo_stroke (cr);

    const double inner_pad = ghost_phys * 0.12;
    const double gap = ghost_phys * 0.08;
    const double cell = (ghost_phys - 2.0 * inner_pad - gap) * 0.5;
    const size_t limit = std::min<size_t> (item.children.size (), 4);
    for (size_t i = 0; i < limit; ++i) {
      GdkTexture *tex = app_icon_cache_lookup (item.children[i].id, load_px);
      if (tex == nullptr)
        continue;
      const int tw = gdk_texture_get_width (tex);
      const int th = gdk_texture_get_height (tex);
      if (tw > 0 && th > 0) {
        cairo_surface_t *src =
            cairo_image_surface_create (CAIRO_FORMAT_ARGB32, tw, th);
        if (src != nullptr &&
            cairo_surface_status (src) == CAIRO_STATUS_SUCCESS) {
          gdk_texture_download (
              tex, cairo_image_surface_get_data (src),
              static_cast<gsize> (cairo_image_surface_get_stride (src)));
          cairo_surface_mark_dirty (src);
          const double fit = std::min (cell / tw, cell / th);
          const double dw = tw * fit;
          const double dh = th * fit;
          const double cx = pad + inner_pad + (i % 2) * (cell + gap) +
                            (cell - dw) * 0.5;
          const double cy = pad + inner_pad + (i / 2) * (cell + gap) +
                            (cell - dh) * 0.5;
          cairo_save (cr);
          cairo_translate (cr, cx, cy);
          cairo_scale (cr, fit, fit);
          cairo_set_source_surface (cr, src, 0.0, 0.0);
          cairo_pattern_set_filter (cairo_get_source (cr), CAIRO_FILTER_GOOD);
          cairo_paint (cr);
          cairo_restore (cr);
        }
        if (src != nullptr)
          cairo_surface_destroy (src);
      }
      g_object_unref (tex);
    }
    cairo_destroy (cr);
    const bool ok = dcomp_drag_icon_ghost_set_surface (surf) &&
                    dcomp_drag_icon_ghost_show (scr.x, scr.y, 0, 0, 1.0f);
    cairo_surface_destroy (surf);
    return ok;
  }

  GdkTexture *tex = app_icon_cache_lookup (item.app.id, load_px);
  if (tex == nullptr)
    return false;
  const bool ok = dcomp_drag_icon_ghost_set_texture (tex, ghost_phys, scale) &&
                  dcomp_drag_icon_ghost_show (scr.x, scr.y, 0, 0, 1.0f);
  g_object_unref (tex);
  return ok;
}

void
move_dcomp_app_grid_drag_ghost (GtkWidget *coord_widget, double lx, double ly)
{
  POINT scr{};
  if (app_grid_widget_point_to_screen (coord_widget, lx, ly, &scr, nullptr))
    dcomp_drag_icon_ghost_show (scr.x, scr.y, 0, 0, 1.0f);
}

// --- AppFolderDialog (GNOME 3x3 paginated FolderGrid + inline rename + DnD) -

void
folder_set_hwnd_activatable (WinomeAppGrid *self, bool activatable)
{
  if (self == nullptr || self->folder_hwnd == nullptr ||
      !IsWindow (self->folder_hwnd)) {
    return;
  }
  LONG_PTR ex = GetWindowLongPtrW (self->folder_hwnd, GWL_EXSTYLE);
  LONG_PTR want_ex =
      activatable
          ? ((ex | WS_EX_TOOLWINDOW | WS_EX_TOPMOST) &
             ~(WS_EX_APPWINDOW | WS_EX_NOACTIVATE))
          : ((ex | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST) &
             ~WS_EX_APPWINDOW);
  if (want_ex != ex)
    SetWindowLongPtrW (self->folder_hwnd, GWL_EXSTYLE, want_ex);
}

void
folder_apply_window_want (WinomeAppGrid *self)
{
  if (self == nullptr || self->folder_window == nullptr ||
      !gtk_widget_get_visible (self->folder_window) ||
      self->folder_hwnd == nullptr || !IsWindow (self->folder_hwnd)) {
    return;
  }
  HWND hwnd = self->folder_hwnd;
  folder_set_hwnd_activatable (self, self->folder_editing_name);
  harden_shell_overlay_hwnd (hwnd);
  if (GetWindowLongPtrW (hwnd, GWLP_HWNDPARENT) != 0)
    SetWindowLongPtrW (hwnd, GWLP_HWNDPARENT, 0);

  RECT target_rc =
      (self->folder_win_rect.right > self->folder_win_rect.left &&
       self->folder_win_rect.bottom > self->folder_win_rect.top)
          ? self->folder_win_rect
          : self->folder_want;
  const int w = target_rc.right - target_rc.left;
  const int h = target_rc.bottom - target_rc.top;
  if (w <= 0 || h <= 0)
    return;
  HMONITOR fmon = MonitorFromRect (&target_rc, MONITOR_DEFAULTTONEAREST);
  ShellLayerManager::instance ().place_and_commit (
      hwnd, ShellLayerBand::L5_OverviewChrome, fmon, &target_rc,
      /*show_window=*/true, /*activate=*/self->folder_editing_name,
      shell_layer_sub::kL5FolderDialog, /*bump_activation=*/true);
}

gboolean
folder_pos_idle_cb (gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  self->folder_pos_idle = 0;
  folder_apply_window_want (self);
  return G_SOURCE_REMOVE;
}

void
folder_schedule_pos_apply (WinomeAppGrid *self)
{
  if (self == nullptr || self->folder_pos_idle != 0)
    return;
  if (self->folder_show_pipeline != nullptr &&
      self->folder_show_pipeline->is_cloaked ()) {
    return;
  }
  self->folder_pos_idle = g_idle_add_full (
      G_PRIORITY_HIGH_IDLE, folder_pos_idle_cb, self, nullptr);
}

void
on_folder_surface_layout (GdkSurface *surface G_GNUC_UNUSED,
                          int width G_GNUC_UNUSED, int height G_GNUC_UNUSED,
                          gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->folder_window != nullptr &&
      gtk_widget_get_visible (self->folder_window) &&
      !self->folder_animating_open &&
      (self->folder_show_pipeline == nullptr ||
       !self->folder_show_pipeline->is_cloaked ())) {
    folder_schedule_pos_apply (self);
  }
}

void
on_folder_window_realize (GtkWidget *widget, gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (widget));
  if (surface == nullptr)
    return;
  self->folder_hwnd =
      static_cast<HWND> (gdk_win32_surface_get_handle (surface));
  if (self->folder_show_pipeline == nullptr)
    folder_apply_window_want (self);
  g_signal_connect (surface, "layout", G_CALLBACK (on_folder_surface_layout),
                    self);
}

void
on_folder_window_map (GtkWidget *widget G_GNUC_UNUSED, gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->folder_show_pipeline == nullptr)
    folder_schedule_pos_apply (self);
}

gboolean
folder_fade_tick (GtkWidget *widget, GdkFrameClock *clock G_GNUC_UNUSED,
                  gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self == nullptr || self->folder_card == nullptr ||
      widget != self->folder_window) {
    return G_SOURCE_REMOVE;
  }
  const double dur_ms = std::max (self->folder_fade_dur_ms, 1.0);
  const double elapsed_ms =
      static_cast<double> (g_get_monotonic_time () -
                           self->folder_fade_start_us) /
      1000.0;
  const double t = std::clamp (elapsed_ms / dur_ms, 0.0, 1.0);
  const AppFolderZoomFrame f = compute_app_folder_zoom_frame (
      t, true, self->folder_has_src_bounds, self->folder_src_cx_px,
      self->folder_src_cy_px, self->folder_src_size_px, self->folder_want,
      /*clamp_to_dialog=*/false);
  const double live_scale =
      std::max (static_cast<double> (gtk_widget_get_scale_factor (widget)), 1.0);
  const double inv_div =
      1.0 / std::max (live_scale * self->folder_resid_scale, 0.25);
  if (self->folder_zoom_bin != nullptr) {
    winome_folder_zoom_bin_set_transform (
        self->folder_zoom_bin, f.scale, f.in_window_dx_px * inv_div,
        f.in_window_dy_px * inv_div);
  }
  gtk_widget_set_opacity (self->folder_card, f.opacity);
  if (self->content_box != nullptr)
    gtk_widget_set_opacity (self->content_box, f.bg_opacity);
  if (self->folder_src_tile != nullptr && GTK_IS_WIDGET (self->folder_src_tile))
    gtk_widget_set_opacity (self->folder_src_tile, f.src_opacity);
  if (t >= 1.0) {
    self->folder_animating_open = false;
    self->folder_fade_source = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

void
folder_update_page_controls (WinomeAppGrid *self)
{
  if (self == nullptr || self->folder_window == nullptr)
    return;
  int total = std::max (self->folder_total_pages, 1);
  bool multi = total > 1;
  bool has_prev = self->folder_page > 0;
  bool has_next = self->folder_page + 1 < total;
  if (self->folder_prev_btn != nullptr) {
    gtk_widget_set_visible (self->folder_prev_btn, multi);
    gtk_widget_set_sensitive (self->folder_prev_btn, has_prev);
    gtk_widget_set_can_target (self->folder_prev_btn, has_prev);
    gtk_widget_set_opacity (self->folder_prev_btn, has_prev ? 1.0 : 0.0);
  }
  if (self->folder_next_btn != nullptr) {
    gtk_widget_set_visible (self->folder_next_btn, multi);
    gtk_widget_set_sensitive (self->folder_next_btn, has_next);
    gtk_widget_set_can_target (self->folder_next_btn, has_next);
    gtk_widget_set_opacity (self->folder_next_btn, has_next ? 1.0 : 0.0);
  }
  if (self->folder_indicators_box != nullptr)
    gtk_widget_set_visible (self->folder_indicators_box, multi);

  for (int p = 0; p < static_cast<int> (self->folder_page_dots.size ()); ++p) {
    GtkWidget *dot_btn = self->folder_page_dots[p];
    if (dot_btn == nullptr)
      continue;
    if (p == self->folder_page)
      gtk_widget_add_css_class (dot_btn, "active");
    else
      gtk_widget_remove_css_class (dot_btn, "active");
  }
}

void
folder_switch_to_page (WinomeAppGrid *self, int target_page)
{
  if (self == nullptr || self->folder_pages_stack == nullptr)
    return;
  int clamped =
      std::clamp (target_page, 0, std::max (self->folder_total_pages - 1, 0));
  if (clamped == self->folder_page)
    return;
  self->folder_page = clamped;
  pager_animate_to (self->folder_pages_stack, self->folder_page, 220u);
  folder_update_page_controls (self);
}

void
folder_exit_rename_mode (WinomeAppGrid *self, bool commit)
{
  if (self == nullptr || !self->folder_editing_name)
    return;
  self->folder_editing_name = false;

  std::string new_name;
  if (commit && self->folder_name_entry != nullptr) {
    const char *txt =
        gtk_editable_get_text (GTK_EDITABLE (self->folder_name_entry));
    if (txt != nullptr)
      new_name = txt;
  }

  if (self->folder_title_stack != nullptr) {
    gtk_stack_set_visible_child_name (GTK_STACK (self->folder_title_stack),
                                      "label");
  }
  if (self->folder_edit_btn != nullptr) {
    gtk_button_set_icon_name (GTK_BUTTON (self->folder_edit_btn),
                              "document-edit-symbolic");
  }
  folder_set_hwnd_activatable (self, false);

  if (commit && !new_name.empty () && !self->open_folder_id.empty ()) {
    if (app_grid_layout_rename_folder (&self->layout, self->open_folder_id,
                                       new_name)) {
      const AppGridFolder *f =
          app_grid_layout_find_folder (self->layout, self->open_folder_id);
      if (f != nullptr && self->folder_title_lbl != nullptr)
        gtk_label_set_text (GTK_LABEL (self->folder_title_lbl),
                            f->name.c_str ());
      save_app_grid_layout (self->layout);
      self->seen_disk_gen = app_grid_layout_saved_generation ();
      ++self->layout_version;
      ++self->visual_version;
      self->resolved_pages = resolve_app_grid_pages (
          self->layout, self->all_apps, get_config ().pinned_apps);
      // Update the folder tile label on the main grid live without closing dialog!
      for (GtkWidget *page_frame =
               gtk_widget_get_first_child (self->pages_stack);
           page_frame != nullptr;
           page_frame = gtk_widget_get_next_sibling (page_frame)) {
        GtkWidget *grid = gtk_widget_get_first_child (page_frame);
        if (grid == nullptr)
          continue;
        for (GtkWidget *cell = gtk_widget_get_first_child (grid);
             cell != nullptr; cell = gtk_widget_get_next_sibling (cell)) {
          GtkWidget *tile = unwrap_tile_btn (cell);
          auto *fctx = static_cast<FolderTileCtx *> (
              g_object_get_data (G_OBJECT (tile), "winome-folder-action"));
          if (fctx != nullptr && fctx->item.id == self->open_folder_id &&
              f != nullptr) {
            fctx->item.title = f->name;
            gtk_widget_set_tooltip_text (tile, f->name.c_str ());
            if (auto *lbl = GTK_WIDGET (g_object_get_data (
                    G_OBJECT (tile), "winome-folder-title-lbl"))) {
              gtk_label_set_text (GTK_LABEL (lbl), f->name.c_str ());
            }
          }
        }
      }
      if (self->async != nullptr)
        self->async->built_layout_version = self->layout_version;
    }
  }
}

void
folder_enter_rename_mode (WinomeAppGrid *self)
{
  if (self == nullptr || self->folder_window == nullptr ||
      self->folder_name_entry == nullptr || self->folder_title_stack == nullptr) {
    return;
  }
  self->folder_editing_name = true;
  const char *cur =
      self->folder_title_lbl != nullptr
          ? gtk_label_get_text (GTK_LABEL (self->folder_title_lbl))
          : "";
  gtk_editable_set_text (GTK_EDITABLE (self->folder_name_entry),
                         cur != nullptr ? cur : "");
  gtk_stack_set_visible_child_name (GTK_STACK (self->folder_title_stack),
                                    "entry");
  if (self->folder_edit_btn != nullptr) {
    gtk_button_set_icon_name (GTK_BUTTON (self->folder_edit_btn),
                              "object-select-symbolic");
  }
  folder_set_hwnd_activatable (self, true);
  if (self->folder_hwnd != nullptr && IsWindow (self->folder_hwnd))
    winome::acquire_shell_foreground (self->folder_hwnd);
  gtk_widget_grab_focus (self->folder_name_entry);
  gtk_editable_select_region (GTK_EDITABLE (self->folder_name_entry), 0, -1);
}

void
on_folder_edit_btn_clicked (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->folder_editing_name)
    folder_exit_rename_mode (self, true);
  else
    folder_enter_rename_mode (self);
}

void
on_folder_name_entry_activate (GtkEntry *entry G_GNUC_UNUSED,
                               gpointer user_data)
{
  folder_exit_rename_mode (WINOME_APP_GRID (user_data), true);
}

gboolean
on_folder_window_key_pressed (GtkEventControllerKey *ctrl G_GNUC_UNUSED,
                              guint keyval, guint keycode G_GNUC_UNUSED,
                              GdkModifierType state G_GNUC_UNUSED,
                              gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (keyval == GDK_KEY_Escape) {
    if (self->active_menu != nullptr) {
      app_grid_close_menu (GTK_WIDGET (self));
      return GDK_EVENT_STOP;
    }
    if (self->folder_editing_name) {
      folder_exit_rename_mode (self, false);
      return GDK_EVENT_STOP;
    }
    close_folder_dialog (self);
    return GDK_EVENT_STOP;
  }
  if (!self->folder_editing_name) {
    if (keyval == GDK_KEY_Left || keyval == GDK_KEY_Page_Up) {
      folder_switch_to_page (self, self->folder_page - 1);
      return GDK_EVENT_STOP;
    }
    if (keyval == GDK_KEY_Right || keyval == GDK_KEY_Page_Down) {
      folder_switch_to_page (self, self->folder_page + 1);
      return GDK_EVENT_STOP;
    }
  }
  return GDK_EVENT_PROPAGATE;
}

gboolean
on_folder_scroll (GtkEventControllerScroll *ctrl G_GNUC_UNUSED, double dx,
                  double dy, gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->folder_total_pages <= 1)
    return FALSE;
  double delta = (std::abs (dy) >= std::abs (dx)) ? dy : dx;
  if (std::abs (delta) < 1e-4)
    return FALSE;
  const gint64 now_us = g_get_monotonic_time ();
  const int step = winome::resolve_workspace_scroll_step (
      delta, now_us - self->folder_last_scroll_us, &self->folder_scroll_accum,
      150000, 150000);
  if (step == 0)
    return TRUE;
  self->folder_last_scroll_us = now_us;
  folder_switch_to_page (self, self->folder_page + step);
  return TRUE;
}

// --- Folder Dialog Drag-and-Drop (internal reorder + drag out to main grid) -

GtkWidget *
get_active_folder_page_grid (WinomeAppGrid *self)
{
  if (self == nullptr || self->folder_pages_stack == nullptr)
    return nullptr;
  GtkWidget *vis = pager_get_page (self->folder_pages_stack, self->folder_page);
  if (vis == nullptr)
    return nullptr;
  if (GTK_IS_GRID (vis))
    return vis;
  return gtk_widget_get_first_child (vis);
}

GtkWidget *
get_active_main_page_grid (WinomeAppGrid *self)
{
  if (self == nullptr || self->pages_stack == nullptr)
    return nullptr;
  GtkWidget *vis = pager_get_page (self->pages_stack, self->page);
  if (vis == nullptr)
    return nullptr;
  if (GTK_IS_GRID (vis))
    return vis;
  return gtk_widget_get_first_child (vis);
}

bool
widget_bounds_in_ancestor (GtkWidget *widget, GtkWidget *ancestor,
                           double *out_x, double *out_y,
                           double *out_w, double *out_h)
{
  if (widget == nullptr || ancestor == nullptr)
    return false;
  graphene_rect_t bounds{};
  if (!gtk_widget_compute_bounds (widget, ancestor, &bounds))
    return false;
  if (out_x != nullptr)
    *out_x = bounds.origin.x;
  if (out_y != nullptr)
    *out_y = bounds.origin.y;
  if (out_w != nullptr)
    *out_w = bounds.size.width;
  if (out_h != nullptr)
    *out_h = bounds.size.height;
  return true;
}

void
step_grid_nudge_slots (GtkWidget *grid, double dt_ms, bool *out_any_moving)
{
  if (out_any_moving != nullptr)
    *out_any_moving = false;
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return;
  const double clamped_dt = std::clamp (dt_ms, 1.0, 50.0);
  const double alpha = 1.0 - std::exp (-clamped_dt / 42.0);
  bool moving = false;
  for (GtkWidget *cell = gtk_widget_get_first_child (grid); cell != nullptr;
       cell = gtk_widget_get_next_sibling (cell)) {
    if (!WINOME_IS_APP_TILE_SLOT (cell))
      continue;
    auto *slot = WINOME_APP_TILE_SLOT (cell);
    bool dirty = false;

    if (slot->nudge_use_flip) {
      slot->nudge_elapsed_ms += clamped_dt;
      if (slot->nudge_elapsed_ms <= 0.0) {
        slot->nudge_cur_x = slot->nudge_start_x;
        slot->nudge_cur_y = slot->nudge_start_y;
        moving = true;
      } else {
        const double dur = std::max (slot->nudge_duration_ms, 1.0);
        const double t = std::clamp (slot->nudge_elapsed_ms / dur, 0.0, 1.0);
        // Upstream GNOME iconGrid.js animateIconPosition: EASE_OUT_QUAD.
        const double eased = 1.0 - (1.0 - t) * (1.0 - t);
        slot->nudge_cur_x = slot->nudge_start_x * (1.0 - eased);
        slot->nudge_cur_y = slot->nudge_start_y * (1.0 - eased);
        dirty = true;
        if (t >= 1.0) {
          slot->nudge_cur_x = 0.0;
          slot->nudge_cur_y = 0.0;
          slot->nudge_use_flip = false;
        } else {
          moving = true;
        }
      }
    } else {
      const double dx = slot->nudge_target_x - slot->nudge_cur_x;
      const double dy = slot->nudge_target_y - slot->nudge_cur_y;
      if (std::abs (dx) > 0.25 || std::abs (dy) > 0.25) {
        slot->nudge_cur_x += dx * alpha;
        slot->nudge_cur_y += dy * alpha;
        dirty = true;
        moving = true;
      } else if (slot->nudge_cur_x != slot->nudge_target_x ||
                 slot->nudge_cur_y != slot->nudge_target_y) {
        slot->nudge_cur_x = slot->nudge_target_x;
        slot->nudge_cur_y = slot->nudge_target_y;
        dirty = true;
      }
    }

    const double ds = slot->tile_scale_target - slot->tile_scale_cur;
    if (std::abs (ds) > 0.005) {
      slot->tile_scale_cur += ds * alpha;
      dirty = true;
      moving = true;
    } else if (slot->tile_scale_cur != slot->tile_scale_target) {
      slot->tile_scale_cur = slot->tile_scale_target;
      dirty = true;
    }

    const double dop = slot->tile_opacity_target - slot->tile_opacity_cur;
    if (std::abs (dop) > 0.01) {
      slot->tile_opacity_cur += dop * alpha;
      dirty = true;
      moving = true;
    } else if (slot->tile_opacity_cur != slot->tile_opacity_target) {
      slot->tile_opacity_cur = slot->tile_opacity_target;
      dirty = true;
    }

    const double dp = slot->preview_subicon_target - slot->preview_subicon_cur;
    if (std::abs (dp) > 0.005) {
      slot->preview_subicon_cur += dp * alpha;
      if (slot->child != nullptr) {
        if (auto *ic = GTK_WIDGET (
                g_object_get_data (G_OBJECT (slot->child), "winome-tile-icon"))) {
          winome_app_icon_set_scale (ic, slot->preview_subicon_cur);
        }
      }
      moving = true;
    } else if (slot->preview_subicon_cur != slot->preview_subicon_target) {
      slot->preview_subicon_cur = slot->preview_subicon_target;
      if (slot->child != nullptr) {
        if (auto *ic = GTK_WIDGET (
                g_object_get_data (G_OBJECT (slot->child), "winome-tile-icon"))) {
          winome_app_icon_set_scale (ic, slot->preview_subicon_cur);
        }
      }
    }

    if (dirty)
      gtk_widget_queue_draw (cell);
  }
  if (out_any_moving != nullptr)
    *out_any_moving = moving;
}

gboolean
main_nudge_tick_cb (GtkWidget *widget G_GNUC_UNUSED,
                    GdkFrameClock *clock G_GNUC_UNUSED,
                    gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self == nullptr)
    return G_SOURCE_REMOVE;
  const gint64 now_us = g_get_monotonic_time ();
  const double dt_ms =
      (self->main_nudge_last_us > 0)
          ? static_cast<double> (now_us - self->main_nudge_last_us) / 1000.0
          : 16.67;
  self->main_nudge_last_us = now_us;
  bool any_moving = false;
  step_grid_nudge_slots (get_active_main_page_grid (self), dt_ms, &any_moving);
  if (!any_moving) {
    self->main_nudge_tick_id = 0;
    self->main_nudge_last_us = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

gboolean
folder_nudge_tick_cb (GtkWidget *widget G_GNUC_UNUSED,
                      GdkFrameClock *clock G_GNUC_UNUSED,
                      gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self == nullptr || self->folder_window == nullptr)
    return G_SOURCE_REMOVE;
  const gint64 now_us = g_get_monotonic_time ();
  const double dt_ms =
      (self->folder_nudge_last_us > 0)
          ? static_cast<double> (now_us - self->folder_nudge_last_us) / 1000.0
          : 16.67;
  self->folder_nudge_last_us = now_us;
  bool any_moving = false;
  step_grid_nudge_slots (get_active_folder_page_grid (self), dt_ms, &any_moving);
  if (!any_moving) {
    self->folder_nudge_tick_id = 0;
    self->folder_nudge_last_us = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

void
ensure_grid_nudge_tick (WinomeAppGrid *self, bool is_folder_grid)
{
  if (self == nullptr)
    return;
  if (is_folder_grid) {
    if (self->folder_nudge_tick_id == 0 && self->folder_window != nullptr) {
      self->folder_nudge_last_us = g_get_monotonic_time ();
      self->folder_nudge_tick_id = gtk_widget_add_tick_callback (
          self->folder_window, folder_nudge_tick_cb, self, nullptr);
    }
  } else {
    if (self->main_nudge_tick_id == 0) {
      self->main_nudge_last_us = g_get_monotonic_time ();
      self->main_nudge_tick_id = gtk_widget_add_tick_callback (
          GTK_WIDGET (self), main_nudge_tick_cb, self, nullptr);
    }
  }
}

void
set_tile_scale_and_fade (WinomeAppGrid *self, GtkWidget *tile,
                         bool is_folder_grid, bool faded, bool immediate)
{
  if (tile == nullptr || !GTK_IS_WIDGET (tile))
    return;
  GtkWidget *parent = gtk_widget_get_parent (tile);
  if (parent == nullptr || !WINOME_IS_APP_TILE_SLOT (parent))
    return;
  auto *slot = WINOME_APP_TILE_SLOT (parent);
  slot->tile_scale_target = faded ? 0.5 : 1.0;
  slot->tile_opacity_target = faded ? 0.0 : 1.0;
  if (immediate) {
    slot->tile_scale_cur = slot->tile_scale_target;
    slot->tile_opacity_cur = slot->tile_opacity_target;
    gtk_widget_queue_draw (parent);
  } else {
    ensure_grid_nudge_tick (self, is_folder_grid);
  }
}

void
apply_tile_folder_preview (WinomeAppGrid *self, GtkWidget *tile, bool active)
{
  if (tile == nullptr || !GTK_IS_WIDGET (tile))
    return;
  if (active)
    gtk_widget_add_css_class (tile, "drop-target");
  else
    gtk_widget_remove_css_class (tile, "drop-target");
  if (auto *lbl = GTK_WIDGET (
          g_object_get_data (G_OBJECT (tile), "winome-tile-label"))) {
    gtk_widget_set_opacity (lbl, active ? 0.0 : 1.0);
  }
  GtkWidget *parent = gtk_widget_get_parent (tile);
  if (parent != nullptr && WINOME_IS_APP_TILE_SLOT (parent)) {
    auto *slot = WINOME_APP_TILE_SLOT (parent);
    slot->preview_subicon_target = active ? kFolderSubiconFraction : 1.0;
    ensure_grid_nudge_tick (self, false);
  }
}

void
reset_grid_drag_nudge (WinomeAppGrid *self, GtkWidget *grid, bool is_folder_grid,
                       bool immediate = false)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return;
  bool any_change = false;
  for (GtkWidget *cell = gtk_widget_get_first_child (grid); cell != nullptr;
       cell = gtk_widget_get_next_sibling (cell)) {
    if (!WINOME_IS_APP_TILE_SLOT (cell))
      continue;
    auto *slot = WINOME_APP_TILE_SLOT (cell);
    slot->nudge_use_flip = false;
    slot->nudge_target_x = 0.0;
    slot->nudge_target_y = 0.0;
    if (immediate) {
      if (slot->nudge_cur_x != 0.0 || slot->nudge_cur_y != 0.0) {
        slot->nudge_cur_x = 0.0;
        slot->nudge_cur_y = 0.0;
        gtk_widget_queue_draw (cell);
      }
    } else if (std::abs (slot->nudge_cur_x) > 0.1 ||
               std::abs (slot->nudge_cur_y) > 0.1) {
      any_change = true;
    }
  }
  if (any_change)
    ensure_grid_nudge_tick (self, is_folder_grid);
}

void
update_grid_drag_nudge (WinomeAppGrid *self, GtkWidget *grid,
                        bool is_folder_grid, int src_idx, int insert_idx,
                        bool same_page)
{
  if (self == nullptr || grid == nullptr || !GTK_IS_WIDGET (grid))
    return;

  struct CellGeom {
    WinomeAppTileSlot *slot = nullptr;
    GtkWidget *cell = nullptr;
    GtkWidget *tile = nullptr;
    int slot_idx = -1;
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
  };
  std::vector<CellGeom> cells;
  for (GtkWidget *cell = gtk_widget_get_first_child (grid); cell != nullptr;
       cell = gtk_widget_get_next_sibling (cell)) {
    if (!WINOME_IS_APP_TILE_SLOT (cell))
      continue;
    double cx = 0, cy = 0, cw = 0, ch = 0;
    if (!widget_bounds_in_ancestor (cell, grid, &cx, &cy, &cw, &ch))
      continue;
    GtkWidget *tile = unwrap_tile_btn (cell);
    int sidx = -1;
    if (auto *tctx = static_cast<TileActionCtx *> (
            g_object_get_data (G_OBJECT (tile), "winome-tile-action"))) {
      sidx = tctx->slot_idx;
    } else if (auto *fctx = static_cast<FolderTileCtx *> (
                   g_object_get_data (G_OBJECT (tile), "winome-folder-action"))) {
      sidx = fctx->slot_idx;
    }
    cells.push_back (CellGeom{WINOME_APP_TILE_SLOT (cell), cell, tile, sidx,
                              cx, cy, cw, ch});
  }
  if (cells.empty ())
    return;

  int base_slot = cells[0].slot_idx;
  for (const auto &c : cells) {
    if (c.slot_idx >= 0 && (base_slot < 0 || c.slot_idx < base_slot))
      base_slot = c.slot_idx;
  }
  if (base_slot < 0)
    base_slot = 0;

  const int local_src = (same_page && src_idx >= base_slot)
                            ? (src_idx - base_slot)
                            : -1;
  const int local_ins = (insert_idx >= base_slot) ? (insert_idx - base_slot) : -1;
  const int cols = is_folder_grid ? kFolderCols : std::max (self->last_grid_cols, 1);
  const int page_cap =
      is_folder_grid ? kFolderPageSize : std::max (self->current_page_size, 1);
  const double col_pitch =
      is_folder_grid ? (self->folder_tile_size + self->folder_col_spacing)
                     : (self->last_tile_w + self->last_col_spacing);
  const double row_pitch =
      is_folder_grid ? (self->folder_tile_size + self->folder_row_spacing)
                     : (self->last_tile_h + self->last_row_spacing);

  bool need_tick = false;
  for (size_t i = 0; i < cells.size (); ++i) {
    auto &c = cells[i];
    const int local_i =
        (c.slot_idx >= base_slot) ? (c.slot_idx - base_slot)
                                  : static_cast<int> (i);
    double want_dx = 0.0;
    double want_dy = 0.0;
    double want_op = 1.0;
    if (local_ins >= 0) {
      const int target_local = compute_app_grid_drag_nudge_slot (
          local_i, local_src, local_ins, same_page);
      if (target_local != local_i) {
        if (target_local >= 0 && target_local < page_cap) {
          const int dst_r = target_local / cols;
          const int dst_c = target_local % cols;
          const int src_r = local_i / cols;
          const int src_c = local_i % cols;
          want_dx = (dst_c - src_c) * col_pitch;
          want_dy = (dst_r - src_r) * row_pitch;
        } else if (target_local >= page_cap) {
          // Last item overflows onto page+1: smoothly fade out while cascading.
          want_op = 0.0;
        }
      }
    }

    c.slot->nudge_use_flip = false;
    if (std::abs (c.slot->nudge_target_x - want_dx) > 0.1 ||
        std::abs (c.slot->nudge_target_y - want_dy) > 0.1 ||
        std::abs (c.slot->tile_opacity_target - want_op) > 0.01 ||
        std::abs (c.slot->nudge_cur_x - want_dx) > 0.25 ||
        std::abs (c.slot->nudge_cur_y - want_dy) > 0.25 ||
        std::abs (c.slot->tile_opacity_cur - want_op) > 0.01) {
      c.slot->nudge_target_x = want_dx;
      c.slot->nudge_target_y = want_dy;
      c.slot->tile_opacity_target = want_op;
      need_tick = true;
    }
  }
  if (need_tick)
    ensure_grid_nudge_tick (self, is_folder_grid);
}

void
clear_folder_src_tile_weak (WinomeAppGrid *self, bool restore_opacity)
{
  if (self == nullptr || self->folder_src_tile == nullptr)
    return;
  GtkWidget *tile = self->folder_src_tile;
  g_object_remove_weak_pointer (
      G_OBJECT (tile), reinterpret_cast<gpointer *> (&self->folder_src_tile));
  self->folder_src_tile = nullptr;
  if (restore_opacity && GTK_IS_WIDGET (tile))
    gtk_widget_set_opacity (tile, 1.0);
}

bool
locate_folder_source_bounds (WinomeAppGrid *self, const std::string &folder_id,
                             int scale, GtkWidget **out_tile,
                             double *out_cx_px, double *out_cy_px,
                             double *out_size_px)
{
  if (out_tile) *out_tile = nullptr;
  if (self == nullptr || folder_id.empty ())
    return false;
  GtkWidget *grid = get_active_main_page_grid (self);
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  if (grid == nullptr || root == nullptr)
    return false;
  GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (root));
  if (surf == nullptr)
    return false;
  HWND host_hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surf));
  POINT host_origin{0, 0};
  if (host_hwnd == nullptr || !ClientToScreen (host_hwnd, &host_origin))
    return false;
  const int root_scale =
      std::max ({gtk_widget_get_scale_factor (GTK_WIDGET (root)), scale, 1});

  for (GtkWidget *cell = gtk_widget_get_first_child (grid); cell != nullptr;
       cell = gtk_widget_get_next_sibling (cell)) {
    GtkWidget *tile = unwrap_tile_btn (cell);
    auto *fctx = static_cast<FolderTileCtx *> (
        g_object_get_data (G_OBJECT (tile), "winome-folder-action"));
    if (fctx == nullptr || fctx->item.id != folder_id)
      continue;
    // Measure the square .app-folder tile directly in root coordinates (which
    // automatically includes WinomeAppGridClip's residual UI scale transform).
    graphene_rect_t b{};
    if (!gtk_widget_compute_bounds (tile, GTK_WIDGET (root), &b) ||
        b.size.width <= 1.0f || b.size.height <= 1.0f) {
      return false;
    }
    if (out_tile)
      *out_tile = tile;
    if (out_cx_px)
      *out_cx_px = static_cast<double> (host_origin.x) +
                   (static_cast<double> (b.origin.x) +
                    static_cast<double> (b.size.width) * 0.5) *
                       root_scale;
    if (out_cy_px)
      *out_cy_px = static_cast<double> (host_origin.y) +
                   (static_cast<double> (b.origin.y) +
                    static_cast<double> (b.size.height) * 0.5) *
                       root_scale;
    if (out_size_px)
      *out_size_px =
          std::min (static_cast<double> (b.size.width),
                    static_cast<double> (b.size.height)) *
          root_scale;
    return true;
  }
  return false;
}

void
rebuild_folder_pages_in_place_for_drag (
    WinomeAppGrid *self,
    const std::unordered_map<std::string, std::pair<double, double>> &old_pos,
    const std::string &drag_app_id)
{
  if (self == nullptr || self->folder_pages_stack == nullptr ||
      self->open_folder_id.empty ()) {
    return;
  }
  const AppGridFolder *folder_def =
      app_grid_layout_find_folder (self->layout, self->open_folder_id);
  if (folder_def == nullptr)
    return;

  // Resolve folder children in updated layout order.
  std::unordered_map<std::string, const AppEntry *> by_id;
  by_id.reserve (self->all_apps.size () * 2);
  for (const AppEntry &e : self->all_apps)
    by_id[e.id] = &e;
  std::vector<AppEntry> children;
  children.reserve (folder_def->apps.size ());
  for (const std::string &aid : folder_def->apps) {
    auto it = by_id.find (aid);
    if (it != by_id.end ())
      children.push_back (*it->second);
  }

  pager_clear (self->folder_pages_stack);
  const int total_children = static_cast<int> (children.size ());
  self->folder_total_pages =
      compute_app_grid_page_count (total_children, kFolderPageSize);
  self->folder_page =
      std::clamp (self->folder_page, 0, self->folder_total_pages - 1);

  const int scale =
      std::max (gtk_widget_get_scale_factor (GTK_WIDGET (self)), 1);
  const int label_spacing = lookup_icon_label_spacing ();
  const int max_tile = self->folder_tile_size;
  const int icon_size = self->folder_icon_size;
  const int spacing_col = self->folder_col_spacing;
  const int spacing_row = self->folder_row_spacing;
  const int load_px =
      (self->async != nullptr && self->async->built_load_px > 0)
          ? self->async->built_load_px
          : std::clamp (icon_size * std::max (scale, 2), 96, 256);
  const int fgrid_w = kFolderCols * max_tile + (kFolderCols - 1) * spacing_col;
  const int fgrid_h = kFolderRows * max_tile + (kFolderRows - 1) * spacing_row;
  const int vert_reserve = (self->folder_total_pages > 1) ? 168 : 136;
  const int folder_bottom_clearance =
      std::max ((self->folder_dlg_size - vert_reserve - fgrid_h) / 2 + 24, 16);

  int changed_count = 0;
  for (int p = 0; p < self->folder_total_pages; ++p) {
    GtkWidget *page_frame = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_size_request (page_frame, fgrid_w, fgrid_h);
    gtk_widget_set_halign (page_frame, GTK_ALIGN_CENTER);
    gtk_widget_set_valign (page_frame, GTK_ALIGN_CENTER);

    GtkWidget *grid = gtk_grid_new ();
    gtk_widget_add_css_class (grid, "icon-grid");
    gtk_grid_set_column_spacing (GTK_GRID (grid), spacing_col);
    gtk_grid_set_row_spacing (GTK_GRID (grid), spacing_row);
    gtk_grid_set_column_homogeneous (GTK_GRID (grid), TRUE);
    gtk_grid_set_row_homogeneous (GTK_GRID (grid), TRUE);
    gtk_widget_set_halign (grid, GTK_ALIGN_START);
    gtk_widget_set_valign (grid, GTK_ALIGN_START);

    const int begin = p * kFolderPageSize;
    const int end = std::min (total_children, begin + kFolderPageSize);
    for (int i = begin; i < end; ++i) {
      const int local = i - begin;
      const int r = local / kFolderCols;
      const int c = local % kFolderCols;
      const AppEntry &child = children[static_cast<size_t> (i)];
      const bool running =
          !match_entry_running_windows (child, self->running_windows).empty ();
      GtkWidget *cell = build_app_tile (
          self, child, icon_size, load_px, self->page, i, max_tile, max_tile,
          label_spacing, running, self->open_folder_id);
      if (r == kFolderRows - 1) {
        winome_app_tile_slot_set_overflow_limits (
            cell, folder_bottom_clearance, std::max (fgrid_h - max_tile, 0));
      }
      gtk_grid_attach (GTK_GRID (grid), cell, c, r, 1, 1);

      GtkWidget *tile = unwrap_tile_btn (cell);
      if (!drag_app_id.empty () && child.id == drag_app_id) {
        clear_folder_src_tile (self);
        if (self->folder_drag != nullptr) {
          self->folder_drag->src_tile = tile;
          g_object_add_weak_pointer (
              G_OBJECT (tile),
              reinterpret_cast<gpointer *> (&self->folder_drag->src_tile));
        }
        gtk_widget_add_css_class (tile, "dragging");
        set_tile_scale_and_fade (self, tile, true, true, true);
      } else if (p == self->folder_page && WINOME_IS_APP_TILE_SLOT (cell)) {
        auto oit = old_pos.find (child.id);
        if (oit != old_pos.end ()) {
          const double new_x = c * (max_tile + spacing_col);
          const double new_y = r * (max_tile + spacing_row);
          const double dx = oit->second.first - new_x;
          const double dy = oit->second.second - new_y;
          if (std::abs (dx) > 0.5 || std::abs (dy) > 0.5) {
            auto *slot = WINOME_APP_TILE_SLOT (cell);
            slot->nudge_use_flip = true;
            slot->nudge_start_x = dx;
            slot->nudge_start_y = dy;
            slot->nudge_cur_x = dx;
            slot->nudge_cur_y = dy;
            slot->nudge_target_x = 0.0;
            slot->nudge_target_y = 0.0;
            slot->nudge_elapsed_ms = -(changed_count * kIconPositionDelayMs);
            slot->nudge_duration_ms = kIconMoveDurationMs;
            ++changed_count;
          }
        }
      }
    }
    gtk_box_append (GTK_BOX (page_frame), grid);
    pager_add_page (self->folder_pages_stack, page_frame);
  }

  pager_set_pos_immediate (self->folder_pages_stack,
                           static_cast<double> (self->folder_page));
  folder_update_page_controls (self);
  if (changed_count > 0)
    ensure_grid_nudge_tick (self, true);
}

void
perform_live_folder_drag_move (WinomeAppGrid *self, int target_idx)
{
  if (self == nullptr || self->folder_drag == nullptr ||
      !self->folder_drag->active || target_idx < 0) {
    return;
  }
  FolderDragState *d = self->folder_drag;
  const AppGridFolder *f =
      app_grid_layout_find_folder (self->layout, d->folder_id);
  if (f == nullptr)
    return;

  // Capture old cell positions on the visible folder page for FLIP animation.
  std::unordered_map<std::string, std::pair<double, double>> old_pos;
  const int begin = self->folder_page * kFolderPageSize;
  const int end =
      std::min (static_cast<int> (f->apps.size ()), begin + kFolderPageSize);
  for (int i = begin; i < end; ++i) {
    const int local = i - begin;
    const int r = local / kFolderCols;
    const int c = local % kFolderCols;
    old_pos[f->apps[static_cast<size_t> (i)]] = {
        c * (self->folder_tile_size + self->folder_col_spacing),
        r * (self->folder_tile_size + self->folder_row_spacing)};
  }

  int cur_idx = -1;
  for (int i = 0; i < static_cast<int> (f->apps.size ()); ++i) {
    if (f->apps[static_cast<size_t> (i)] == d->entry.id) {
      cur_idx = i;
      break;
    }
  }
  if (cur_idx < 0)
    return;

  if (!app_grid_layout_reorder_in_folder (&self->layout, d->folder_id, cur_idx,
                                          target_idx)) {
    return;
  }
  d->layout_mutated = true;
  if (const AppGridFolder *nf =
          app_grid_layout_find_folder (self->layout, d->folder_id)) {
    for (int i = 0; i < static_cast<int> (nf->apps.size ()); ++i) {
      if (nf->apps[static_cast<size_t> (i)] == d->entry.id) {
        d->cur_index = i;
        break;
      }
    }
  }
  rebuild_folder_pages_in_place_for_drag (self, old_pos, d->entry.id);
}

gboolean
on_folder_drag_delayed_move (gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self == nullptr || self->folder_drag == nullptr)
    return G_SOURCE_REMOVE;
  FolderDragState *d = self->folder_drag;
  d->delayed_move_timer = 0;
  if (!d->active || d->outside_card || d->pending_move_index < 0)
    return G_SOURCE_REMOVE;
  const int idx = d->pending_move_index;
  d->pending_move_index = -1;
  perform_live_folder_drag_move (self, idx);
  return G_SOURCE_REMOVE;
}

void
cancel_folder_drag_delayed_move (WinomeAppGrid *self)
{
  if (self == nullptr || self->folder_drag == nullptr)
    return;
  FolderDragState *d = self->folder_drag;
  if (d->delayed_move_timer != 0) {
    g_source_remove (d->delayed_move_timer);
    d->delayed_move_timer = 0;
  }
  d->pending_move_index = -1;
}

void
cancel_folder_drag (WinomeAppGrid *self, bool restore_layout)
{
  if (self == nullptr || self->folder_drag == nullptr)
    return;
  FolderDragState *d = self->folder_drag;
  d->is_touch = false;
  d->lp.cancel_press ();
  cancel_folder_drag_delayed_move (self);
  if (d->edge_flip_timer != 0) {
    g_source_remove (d->edge_flip_timer);
    d->edge_flip_timer = 0;
  }
  if (d->outside_dwell_timer != 0) {
    g_source_remove (d->outside_dwell_timer);
    d->outside_dwell_timer = 0;
  }
  const bool should_restore = restore_layout && d->layout_mutated;
  GtkWidget *prev_src = d->src_tile;
  clear_folder_src_tile (self);
  if (prev_src != nullptr && GTK_IS_WIDGET (prev_src))
    set_tile_scale_and_fade (self, prev_src, true, false, false);
  reset_grid_drag_nudge (self, get_active_folder_page_grid (self), true, false);
  if (d->using_dcomp_ghost) {
    dcomp_drag_icon_ghost_hide ();
    d->using_dcomp_ghost = false;
  }
  if (d->ghost != nullptr && self->folder_drag_layer != nullptr) {
    gtk_fixed_remove (GTK_FIXED (self->folder_drag_layer), d->ghost);
    d->ghost = nullptr;
  }
  if (self->folder_drop_indicator != nullptr)
    gtk_widget_set_visible (self->folder_drop_indicator, FALSE);
  if (self->folder_card != nullptr)
    gtk_widget_set_opacity (self->folder_card, 1.0);
  d->pressed = false;
  d->active = false;
  d->layout_mutated = false;
  d->hover_edge = 0;
  d->outside_card = false;
  d->target_index = -1;
  d->cur_index = -1;
  if (should_restore) {
    self->layout = d->pre_drag_layout;
    self->folder_page = d->pre_drag_fpage;
    std::unordered_map<std::string, std::pair<double, double>> empty_pos;
    rebuild_folder_pages_in_place_for_drag (self, empty_pos, "");
  }
}

gboolean
on_folder_drag_edge_dwell (gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->folder_drag == nullptr)
    return G_SOURCE_REMOVE;
  self->folder_drag->edge_flip_timer = 0;
  if (!self->folder_drag->active)
    return G_SOURCE_REMOVE;
  if (self->folder_drag->hover_edge < 0 && self->folder_page > 0)
    folder_switch_to_page (self, self->folder_page - 1);
  else if (self->folder_drag->hover_edge > 0 &&
           self->folder_page + 1 < self->folder_total_pages)
    folder_switch_to_page (self, self->folder_page + 1);
  return G_SOURCE_REMOVE;
}

gboolean
on_folder_drag_long_press_timeout (gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self == nullptr || self->folder_drag == nullptr)
    return G_SOURCE_REMOVE;
  FolderDragState *d = self->folder_drag;
  d->lp.clear_timer_fired ();
  if (!d->pressed || d->active || d->src_tile == nullptr ||
      !GTK_IS_WIDGET (d->src_tile)) {
    return G_SOURCE_REMOVE;
  }
  const gint64 now_us = g_get_monotonic_time ();
  d->lp.on_menu_opened (now_us);
  winome::mark_widget_long_press_suppress (G_OBJECT (d->src_tile), now_us);
  show_tile_context_menu (d->src_tile, self, d->entry, d->folder_id);
  return G_SOURCE_REMOVE;
}

void
on_folder_drag_begin (GtkGestureDrag *gesture, double start_x,
                      double start_y, gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->folder_drag == nullptr || self->folder_editing_name ||
      self->folder_overlay == nullptr) {
    return;
  }
  cancel_folder_drag (self, false);
  self->folder_bg_swipe_pressed = false;
  self->folder_bg_swipe_active = false;
  self->folder_bg_swipe_last_x = 0.0;
  const bool touch_input =
      winome::is_gesture_touch_input (GTK_GESTURE (gesture));

  GtkWidget *grid = get_active_folder_page_grid (self);
  if (grid == nullptr)
    return;
  for (GtkWidget *cell = gtk_widget_get_first_child (grid); cell != nullptr;
       cell = gtk_widget_get_next_sibling (cell)) {
    double tx = 0, ty = 0, tw = 0, th = 0;
    if (!widget_bounds_in_ancestor (cell, self->folder_overlay, &tx, &ty, &tw,
                                    &th)) {
      continue;
    }
    if (start_x >= tx && start_x <= tx + tw && start_y >= ty &&
        start_y <= ty + th) {
      GtkWidget *tile = unwrap_tile_btn (cell);
      auto *tctx = static_cast<TileActionCtx *> (
          g_object_get_data (G_OBJECT (tile), "winome-tile-action"));
      if (tctx == nullptr)
        return;
      FolderDragState *d = self->folder_drag;
      const bool already_menu_open =
          (self->active_menu != nullptr && self->menu_tile == tile);
      d->pressed = true;
      d->active = false;
      d->is_touch = touch_input;
      d->lp.begin_press (touch_input, already_menu_open);
      d->layout_mutated = false;
      d->folder_id = self->open_folder_id;
      d->entry = tctx->entry;
      d->src_index = tctx->slot_idx;
      d->cur_index = tctx->slot_idx;
      d->start_x = start_x;
      d->start_y = start_y;
      d->grab_off_x = start_x - tx;
      d->grab_off_y = start_y - ty;
      d->cur_x = start_x;
      d->cur_y = start_y;
      d->src_tile = tile;
      g_object_add_weak_pointer (
          G_OBJECT (tile), reinterpret_cast<gpointer *> (&d->src_tile));
      if (!already_menu_open) {
        d->lp.arm_default_timer (on_folder_drag_long_press_timeout, self);
      }
      return;
    }
  }
  if (self->folder_total_pages > 1) {
    self->folder_bg_swipe_pressed = true;
    self->folder_bg_swipe_active = false;
    self->folder_bg_swipe_last_x = 0.0;
  }
}

gboolean
screen_cursor_to_root_overlay (WinomeAppGrid *self, double *out_x,
                               double *out_y)
{
  if (self == nullptr || self->root_overlay == nullptr)
    return FALSE;
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  if (root == nullptr || !GTK_IS_NATIVE (root))
    return FALSE;
  GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (root));
  if (surf == nullptr)
    return FALSE;
  HWND hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surf));
  if (hwnd == nullptr || !IsWindow (hwnd))
    return FALSE;
  POINT pt{};
  if (!GetCursorPos (&pt) || !ScreenToClient (hwnd, &pt))
    return FALSE;
  const int scale = std::max (gtk_widget_get_scale_factor (GTK_WIDGET (root)), 1);
  graphene_point_t in = GRAPHENE_POINT_INIT (
      static_cast<float> (pt.x) / static_cast<float> (scale),
      static_cast<float> (pt.y) / static_cast<float> (scale));
  graphene_point_t out{};
  if (!gtk_widget_compute_point (GTK_WIDGET (root), self->root_overlay, &in,
                                 &out)) {
    return FALSE;
  }
  if (out_x != nullptr)
    *out_x = out.x;
  if (out_y != nullptr)
    *out_y = out.y;
  return TRUE;
}

gboolean
on_main_drag_handoff_tick (GtkWidget *widget G_GNUC_UNUSED,
                           GdkFrameClock *clock G_GNUC_UNUSED,
                           gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self == nullptr || self->main_drag == nullptr || !self->main_drag->active) {
    if (self != nullptr && self->main_drag != nullptr)
      self->main_drag->handoff_poll_tick_id = 0;
    return G_SOURCE_REMOVE;
  }
  MainDragState *md = self->main_drag;
  double ox = md->cur_x;
  double oy = md->cur_y;
  screen_cursor_to_root_overlay (self, &ox, &oy);
  const bool btn_down = (GetAsyncKeyState (VK_LBUTTON) & 0x8000) != 0;
  if (btn_down) {
    on_main_drag_update (nullptr, ox - md->start_x, oy - md->start_y, self);
    return G_SOURCE_CONTINUE;
  }
  md->handoff_poll_tick_id = 0;
  on_main_drag_end (nullptr, ox - md->start_x, oy - md->start_y, self);
  return G_SOURCE_REMOVE;
}

gboolean
on_folder_drag_outside_dwell (gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self == nullptr || self->folder_drag == nullptr)
    return G_SOURCE_REMOVE;
  FolderDragState *d = self->folder_drag;
  d->outside_dwell_timer = 0;
  if (!d->active || !d->outside_card || self->folder_window == nullptr ||
      self->main_drag == nullptr) {
    return G_SOURCE_REMOVE;
  }
  if ((GetAsyncKeyState (VK_LBUTTON) & 0x8000) == 0)
    return G_SOURCE_REMOVE;

  const std::string fid = d->folder_id;
  const AppEntry entry = d->entry;
  const AppGridLayout saved_pre_layout = d->pre_drag_layout;
  const int saved_pre_page = self->page;
  double ox = 0.0, oy = 0.0;
  if (!screen_cursor_to_root_overlay (self, &ox, &oy))
    return G_SOURCE_REMOVE;

  // Extract the dragged app from the folder into the main grid (unpersisted
  // until drop so Esc/cancel restores it cleanly into the folder), close the
  // folder dialog, and seamlessly hand off to live MainDragState!
  cancel_folder_drag (self, false);
  const int ps = std::max (self->current_page_size, 1);
  app_grid_layout_enforce_page_size (&self->layout, ps);
  if (!app_grid_layout_remove_from_folder (&self->layout, fid, entry.id, -1,
                                           -1, ps)) {
    return G_SOURCE_REMOVE;
  }
  close_folder_dialog (self, false);
  self->resolved_pages = resolve_app_grid_pages (self->layout, self->all_apps,
                                                 get_config ().pinned_apps);
  rebuild_all_pages (self, false);

  int sp = -1, si = -1;
  if (!app_grid_layout_find_slot (self->layout, false, entry.id, &sp, &si))
    return G_SOURCE_REMOVE;
  if (sp != self->page)
    switch_to_page (self, sp, 0);

  cancel_main_drag (self, false);
  MainDragState *md = self->main_drag;
  md->pressed = true;
  md->active = true;
  md->is_touch = false;
  md->is_folder = false;
  md->item_id = entry.id;
  md->item = AppGridItem{};
  md->item.kind = AppGridItemKind::App;
  md->item.id = entry.id;
  md->item.title = entry.name;
  md->item.app = entry;
  md->src_page = sp;
  md->src_index = si;
  md->cur_page = sp;
  md->cur_index = si;
  md->pre_drag_layout = saved_pre_layout;
  md->pre_drag_page = saved_pre_page;
  md->layout_mutated = true;
  md->start_x = ox;
  md->start_y = oy;
  md->cur_x = ox;
  md->cur_y = oy;

  // Locate and fade the newly extracted main-grid tile so it acts as the live
  // placeholder slot during the remainder of the drag.
  if (GtkWidget *pf = pager_get_page (self->pages_stack, sp)) {
    if (GtkWidget *grid = gtk_widget_get_first_child (pf)) {
      for (GtkWidget *cell = gtk_widget_get_first_child (grid);
           cell != nullptr; cell = gtk_widget_get_next_sibling (cell)) {
        GtkWidget *tile = unwrap_tile_btn (cell);
        auto *tctx = static_cast<TileActionCtx *> (
            g_object_get_data (G_OBJECT (tile), "winome-tile-action"));
        if (tctx != nullptr && tctx->entry.id == entry.id) {
          md->src_tile = tile;
          g_object_add_weak_pointer (
              G_OBJECT (tile), reinterpret_cast<gpointer *> (&md->src_tile));
          gtk_widget_add_css_class (tile, "dragging");
          set_tile_scale_and_fade (self, tile, false, true, true);
          break;
        }
      }
    }
  }

  int icon_sz =
      (self->async != nullptr && self->async->built_icon_size > 0)
          ? self->async->built_icon_size
          : 80;
  GtkWidget *host = self->drag_layer;
  double host_scale = 1.0;
  double gx = ox, gy = oy;
  if (self->drag_root_fixed != nullptr &&
      GTK_IS_FIXED (self->drag_root_fixed) && self->root_overlay != nullptr) {
    graphene_point_t p0 = GRAPHENE_POINT_INIT (0.f, 0.f);
    graphene_point_t p1 = GRAPHENE_POINT_INIT (100.f, 0.f);
    graphene_point_t q0{}, q1{};
    if (gtk_widget_compute_point (self->root_overlay, self->drag_root_fixed,
                                  &p0, &q0) &&
        gtk_widget_compute_point (self->root_overlay, self->drag_root_fixed,
                                  &p1, &q1)) {
      const double dist = std::hypot (q1.x - q0.x, q1.y - q0.y);
      if (dist > 10.0)
        host_scale = dist / 100.0;
    }
    graphene_point_t sp_pt =
        GRAPHENE_POINT_INIT (static_cast<float> (ox), static_cast<float> (oy));
    graphene_point_t dp{};
    if (gtk_widget_compute_point (self->root_overlay, self->drag_root_fixed,
                                  &sp_pt, &dp)) {
      host = self->drag_root_fixed;
      gx = dp.x;
      gy = dp.y;
    }
  }
  const int scaled_icon_sz =
      std::max (36, static_cast<int> (std::lround (icon_sz * host_scale)));
  if (start_dcomp_app_grid_drag_ghost (self, md->item, scaled_icon_sz,
                                       self->root_overlay, ox, oy)) {
    md->using_dcomp_ghost = true;
    md->ghost = nullptr;
    md->ghost_host = nullptr;
  } else {
    md->using_dcomp_ghost = false;
    md->ghost =
        build_drag_ghost_widget (self, md->item, scaled_icon_sz, &md->ghost_size);
    md->ghost_host = host;
    if (host != nullptr && GTK_IS_FIXED (host)) {
      gtk_fixed_put (GTK_FIXED (host), md->ghost, gx - md->ghost_size * 0.5,
                     gy - md->ghost_size * 0.5);
    }
  }
  set_edge_hints_dnd (self, true, 0);
  md->handoff_poll_tick_id = gtk_widget_add_tick_callback (
      GTK_WIDGET (self), on_main_drag_handoff_tick, self, nullptr);
  on_main_drag_update (nullptr, 0.0, 0.0, self);
  return G_SOURCE_REMOVE;
}

void
on_folder_drag_update (GtkGestureDrag *gesture, double offset_x,
                       double offset_y, gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->folder_bg_swipe_pressed) {
    const double now_ms =
        static_cast<double> (g_get_monotonic_time ()) / 1000.0;
    if (!self->folder_bg_swipe_active) {
      if (std::abs (offset_x) >= 10.0 &&
          std::abs (offset_x) > std::abs (offset_y) * 1.15) {
        const double dist =
            std::max (static_cast<double> (self->folder_dlg_size) * 0.65, 180.0);
        if (app_grid_swipe_begin (GTK_WIDGET (self), false, dist, now_ms)) {
          self->folder_bg_swipe_active = true;
          if (gesture != nullptr)
            gtk_gesture_set_state (GTK_GESTURE (gesture),
                                   GTK_EVENT_SEQUENCE_CLAIMED);
          app_grid_swipe_update (GTK_WIDGET (self), -offset_x, now_ms);
          self->folder_bg_swipe_last_x = offset_x;
        }
      }
      return;
    }
    const double dx = offset_x - self->folder_bg_swipe_last_x;
    self->folder_bg_swipe_last_x = offset_x;
    if (std::abs (dx) > 1e-4)
      app_grid_swipe_update (GTK_WIDGET (self), -dx, now_ms);
    return;
  }
  if (self->folder_drag == nullptr || !self->folder_drag->pressed)
    return;
  FolderDragState *d = self->folder_drag;
  if (!d->active) {
    const AppGridTouchIntent intent = classify_app_grid_tile_motion (
        d->is_touch, self->folder_total_pages > 1, d->lp.armed, offset_x,
        offset_y, kDragStartThresholdPx);
    if (intent == winome::AppGridTouchIntent::Pending)
      return;
    if (intent == winome::AppGridTouchIntent::PageSwipe) {
      cancel_folder_drag (self, false);
      const double now_ms =
          static_cast<double> (g_get_monotonic_time ()) / 1000.0;
      const double dist =
          std::max (static_cast<double> (self->folder_dlg_size) * 0.65, 180.0);
      if (app_grid_swipe_begin (GTK_WIDGET (self), false, dist, now_ms)) {
        self->folder_bg_swipe_pressed = true;
        self->folder_bg_swipe_active = true;
        if (gesture != nullptr)
          gtk_gesture_set_state (GTK_GESTURE (gesture),
                                 GTK_EVENT_SEQUENCE_CLAIMED);
        app_grid_swipe_update (GTK_WIDGET (self), -offset_x, now_ms);
        self->folder_bg_swipe_last_x = offset_x;
      }
      return;
    }
    if (intent == winome::AppGridTouchIntent::CancelPress) {
      cancel_folder_drag (self, false);
      return;
    }
    d->lp.consume_for_drag ();
    d->active = true;
    d->pre_drag_layout = self->layout;
    d->pre_drag_fpage = self->folder_page;
    d->layout_mutated = false;
    app_grid_close_menu (GTK_WIDGET (self));
    if (gesture != nullptr)
      gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    if (d->src_tile != nullptr) {
      collapse_tile_label (d->src_tile);
      gtk_widget_add_css_class (d->src_tile, "dragging");
      set_tile_scale_and_fade (self, d->src_tile, true, true, false);
    }
    AppGridItem ghost_item;
    ghost_item.kind = AppGridItemKind::App;
    ghost_item.id = d->entry.id;
    ghost_item.title = d->entry.name;
    ghost_item.app = d->entry;
    const int folder_ghost_icon = std::max (
        36, static_cast<int> (
                std::lround (self->folder_icon_size * self->folder_resid_scale)));
    if (start_dcomp_app_grid_drag_ghost (self, ghost_item, folder_ghost_icon,
                                         self->folder_overlay, d->start_x,
                                         d->start_y)) {
      d->using_dcomp_ghost = true;
      d->ghost = nullptr;
    } else {
      d->using_dcomp_ghost = false;
      d->ghost = build_drag_ghost_widget (self, ghost_item,
                                          self->folder_icon_size, &d->ghost_size);
      gtk_fixed_put (GTK_FIXED (self->folder_drag_layer), d->ghost,
                     d->start_x - d->ghost_size * 0.5,
                     d->start_y - d->ghost_size * 0.5);
    }
  }

  d->cur_x = d->start_x + offset_x;
  d->cur_y = d->start_y + offset_y;
  if (d->using_dcomp_ghost) {
    move_dcomp_app_grid_drag_ghost (self->folder_overlay, d->cur_x, d->cur_y);
  } else if (d->ghost != nullptr && self->folder_drag_layer != nullptr) {
    gtk_fixed_move (GTK_FIXED (self->folder_drag_layer), d->ghost,
                    d->cur_x - d->ghost_size * 0.5,
                    d->cur_y - d->ghost_size * 0.5);
  }

  int w = gtk_widget_get_width (self->folder_overlay);
  int h = gtk_widget_get_height (self->folder_overlay);
  bool outside =
      (d->cur_x < -8.0 || d->cur_x > w + 8.0 || d->cur_y < -8.0 ||
       d->cur_y > h + 8.0);
  d->outside_card = outside;
  if (self->folder_card != nullptr)
    gtk_widget_set_opacity (self->folder_card, outside ? 0.68 : 1.0);

  if (outside) {
    cancel_folder_drag_delayed_move (self);
    d->target_index = -1;
    if (d->outside_dwell_timer == 0) {
      d->outside_dwell_timer =
          g_timeout_add (320, on_folder_drag_outside_dwell, self);
    }
    return;
  }
  if (d->outside_dwell_timer != 0) {
    g_source_remove (d->outside_dwell_timer);
    d->outside_dwell_timer = 0;
  }

  // Edge page flip inside multi-page folders.
  int edge = 0;
  if (self->folder_total_pages > 1) {
    if (d->cur_x < 52.0 && self->folder_page > 0)
      edge = -1;
    else if (d->cur_x > w - 52.0 &&
             self->folder_page + 1 < self->folder_total_pages)
      edge = 1;
  }
  if (edge != d->hover_edge) {
    d->hover_edge = edge;
    if (d->edge_flip_timer != 0) {
      g_source_remove (d->edge_flip_timer);
      d->edge_flip_timer = 0;
    }
    if (edge != 0) {
      d->edge_flip_timer =
          g_timeout_add (kEdgeDwellFlipMs, on_folder_drag_edge_dwell, self);
    }
  }

  // Hit-test folder tiles using upstream DELAYED_MOVE_TIMEOUT (200ms) live reorder.
  int want_idx = -1;
  bool hit_self = false;
  GtkWidget *grid = get_active_folder_page_grid (self);
  if (grid != nullptr) {
    int last_idx = -1;
    const double half_h = self->folder_col_spacing * 0.5 + 2.0;
    const double half_v = self->folder_row_spacing * 0.5 + 2.0;
    for (GtkWidget *cell = gtk_widget_get_first_child (grid); cell != nullptr;
         cell = gtk_widget_get_next_sibling (cell)) {
      double tx = 0, ty = 0, tw = 0, th = 0;
      if (!widget_bounds_in_ancestor (cell, self->folder_overlay, &tx, &ty, &tw,
                                      &th)) {
        continue;
      }
      GtkWidget *tile = unwrap_tile_btn (cell);
      auto *tctx = static_cast<TileActionCtx *> (
          g_object_get_data (G_OBJECT (tile), "winome-tile-action"));
      if (tctx == nullptr)
        continue;
      last_idx = tctx->slot_idx;
      if (d->cur_x >= tx - half_h && d->cur_x <= tx + tw + half_h &&
          d->cur_y >= ty - half_v && d->cur_y <= ty + th + half_v) {
        if (tctx->entry.id == d->entry.id) {
          hit_self = true;
          break;
        }
        AppGridDragZone zone =
            classify_tile_drag_zone_with_leeway (d->cur_x - tx, tw,
                                                 kDividerLeewayPx, true);
        want_idx = (zone == AppGridDragZone::InsertBefore)
                       ? tctx->slot_idx
                       : (tctx->slot_idx + 1);
        break;
      }
    }
    if (!hit_self && want_idx < 0 && last_idx >= 0)
      want_idx = last_idx + 1;
  }

  d->target_index = want_idx;
  const bool is_noop =
      hit_self || want_idx < 0 || want_idx == d->cur_index ||
      want_idx == d->cur_index + 1;
  if (is_noop) {
    cancel_folder_drag_delayed_move (self);
  } else if (d->pending_move_index != want_idx || d->delayed_move_timer == 0) {
    cancel_folder_drag_delayed_move (self);
    d->pending_move_index = want_idx;
    d->delayed_move_timer = g_timeout_add (
        kDelayedMoveTimeoutMs, on_folder_drag_delayed_move, self);
  }
}

void
on_folder_drag_end (GtkGestureDrag *gesture G_GNUC_UNUSED,
                    double offset_x G_GNUC_UNUSED,
                    double offset_y G_GNUC_UNUSED, gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->folder_bg_swipe_pressed || self->folder_bg_swipe_active) {
    const bool was_active = self->folder_bg_swipe_active;
    self->folder_bg_swipe_pressed = false;
    self->folder_bg_swipe_active = false;
    self->folder_bg_swipe_last_x = 0.0;
    if (was_active) {
      const double now_ms =
          static_cast<double> (g_get_monotonic_time ()) / 1000.0;
      app_grid_swipe_end (GTK_WIDGET (self), now_ms, false);
    }
    return;
  }
  if (self->folder_drag == nullptr)
    return;
  if (!self->folder_drag->active) {
    if (self->folder_drag->lp.menu_opened &&
        self->folder_drag->src_tile != nullptr &&
        GTK_IS_WIDGET (self->folder_drag->src_tile)) {
      winome::mark_widget_long_press_suppress (
          G_OBJECT (self->folder_drag->src_tile), g_get_monotonic_time ());
    }
    cancel_folder_drag (self, false);
    return;
  }

  std::string fid = self->folder_drag->folder_id;
  std::string aid = self->folder_drag->entry.id;
  bool outside = self->folder_drag->outside_card;

  if (!outside && self->folder_drag->delayed_move_timer != 0 &&
      self->folder_drag->pending_move_index >= 0) {
    const int idx = self->folder_drag->pending_move_index;
    cancel_folder_drag_delayed_move (self);
    perform_live_folder_drag_move (self, idx);
  }
  const bool mutated = self->folder_drag->layout_mutated;
  cancel_folder_drag (self, false);

  if (outside) {
    // If quickly flicked straight onto Dash / workspace strip before dwell
    // handoff fired, let Overview handle the drop directly.
    double ox = 0.0, oy = 0.0;
    if (self->on_dash_drop != nullptr &&
        screen_cursor_to_root_overlay (self, &ox, &oy) &&
        self->on_dash_drop (aid, ox, oy, self->root_overlay, true,
                            self->dash_drop_data)) {
      close_folder_dialog (self, false);
      app_grid_sync_pins (GTK_WIDGET (self));
      return;
    }
    // Dragged out of folder dialog onto the main App Grid (inserts next to
    // folder; cascades full pages and dissolves <= 1 item folders).
    const int ps = std::max (self->current_page_size, 1);
    app_grid_layout_enforce_page_size (&self->layout, ps);
    if (app_grid_layout_remove_from_folder (&self->layout, fid, aid, -1, -1,
                                            ps)) {
      commit_layout_and_rebuild (self, false);
    }
    return;
  }

  if (mutated) {
    // Persist the live-reordered folder without closing or flickering the dialog;
    // also update the main grid's 2x2 folder preview icons quietly.
    save_app_grid_layout (self->layout);
    self->seen_disk_gen = app_grid_layout_saved_generation ();
    ++self->layout_version;
    self->resolved_pages = resolve_app_grid_pages (
        self->layout, self->all_apps, get_config ().pinned_apps);
    rebuild_all_pages (self, true);
  }
}

void
on_folder_drag_cancel (GtkGesture *gesture G_GNUC_UNUSED,
                       GdkEventSequence *seq G_GNUC_UNUSED, gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->folder_bg_swipe_pressed || self->folder_bg_swipe_active) {
    const bool was_active = self->folder_bg_swipe_active;
    self->folder_bg_swipe_pressed = false;
    self->folder_bg_swipe_active = false;
    self->folder_bg_swipe_last_x = 0.0;
    if (was_active) {
      const double now_ms =
          static_cast<double> (g_get_monotonic_time ()) / 1000.0;
      app_grid_swipe_end (GTK_WIDGET (self), now_ms, true);
    }
  }
  cancel_folder_drag (self, true);
}

void
finish_closing_folder_immediately (WinomeAppGrid *self)
{
  if (self == nullptr)
    return;
  if (self->closing_folder_window != nullptr) {
    GtkWidget *old_win = self->closing_folder_window;
    g_object_remove_weak_pointer (
        G_OBJECT (old_win),
        reinterpret_cast<gpointer *> (&self->closing_folder_window));
    self->closing_folder_window = nullptr;
    self->closing_folder_hwnd = nullptr;
    if (GTK_IS_WIDGET (old_win)) {
      gtk_widget_set_visible (old_win, FALSE);
      gtk_window_destroy (GTK_WINDOW (old_win));
    }
  }
  if (self->folder_window == nullptr && self->content_box != nullptr &&
      GTK_IS_WIDGET (self->content_box)) {
    gtk_widget_set_opacity (self->content_box, 1.0);
    gtk_widget_set_can_target (self->content_box, TRUE);
  }
}

bool
close_folder_dialog (WinomeAppGrid *self, bool immediate)
{
  if (self == nullptr)
    return false;
  if (immediate)
    finish_closing_folder_immediately (self);
  if (self->folder_window == nullptr)
    return false;
  finish_closing_folder_immediately (self);
  cancel_folder_drag (self, true);
  if (self->folder_page_swipe != nullptr && self->folder_page_swipe->active ()) {
    const double now_ms =
        static_cast<double> (g_get_monotonic_time ()) / 1000.0;
    app_grid_swipe_end (GTK_WIDGET (self), now_ms, true);
  }
  self->folder_bg_swipe_pressed = false;
  self->folder_bg_swipe_active = false;
  self->folder_bg_swipe_last_x = 0.0;
  if (self->folder_editing_name)
    folder_exit_rename_mode (self, true);
  app_grid_close_menu (GTK_WIDGET (self));
  if (self->folder_pos_idle != 0) {
    g_source_remove (self->folder_pos_idle);
    self->folder_pos_idle = 0;
  }
  if (self->folder_fade_source != 0 && self->folder_window != nullptr) {
    gtk_widget_remove_tick_callback (self->folder_window,
                                     self->folder_fade_source);
    self->folder_fade_source = 0;
  }
  if (self->folder_nudge_tick_id != 0 && self->folder_window != nullptr) {
    gtk_widget_remove_tick_callback (self->folder_window,
                                     self->folder_nudge_tick_id);
    self->folder_nudge_tick_id = 0;
    self->folder_nudge_last_us = 0;
  }
  GtkWidget *win = self->folder_window;
  GtkWidget *zoom_bin = self->folder_zoom_bin;
  GtkWidget *card = self->folder_card;
  HWND fhwnd = self->folder_hwnd;
  const RECT want_rc = self->folder_want;
  const bool has_src = self->folder_has_src_bounds;
  const double src_cx = self->folder_src_cx_px;
  const double src_cy = self->folder_src_cy_px;
  const double src_sz = self->folder_src_size_px;
  const double resid_scale = std::max (self->folder_resid_scale, 0.25);
  GtkWidget *src_tile = self->folder_src_tile;
  clear_folder_src_tile_weak (self, false);

  self->folder_window = nullptr;
  self->folder_overlay = nullptr;
  self->folder_zoom_bin = nullptr;
  self->folder_drag_layer = nullptr;
  self->folder_drop_indicator = nullptr;
  self->folder_card = nullptr;
  self->folder_has_src_bounds = false;
  self->folder_animating_open = false;
  self->folder_title_stack = nullptr;
  self->folder_title_lbl = nullptr;
  self->folder_name_entry = nullptr;
  self->folder_edit_btn = nullptr;
  self->folder_pages_stack = nullptr;
  self->folder_prev_btn = nullptr;
  self->folder_next_btn = nullptr;
  self->folder_indicators_box = nullptr;
  self->folder_page_dots.clear ();
  if (self->folder_show_pipeline != nullptr)
    self->folder_show_pipeline->cancel (/*unregister_layer=*/immediate);
  self->folder_hwnd = nullptr;
  self->open_folder_id.clear ();
  self->folder_editing_name = false;
  self->folder_last_scroll_us = 0;
  self->folder_scroll_accum = 0.0;

  if (self->content_box != nullptr)
    gtk_widget_set_can_target (self->content_box, TRUE);

  // Smooth 200ms GNOME AppFolderDialog._zoomAndFadeOut() shrinking back into
  // the source folder icon bounding box. Keep closing_folder_hwnd registered
  // via app_grid_get_folder_hwnd() BEFORE calling on_folder_toggled(false) so
  // Overview's restack_locked() keeps the closing dialog ABOVE Overview for
  // the entire transition!
  const AnimPolicy policy = current_grid_anim_policy ();
  const guint close_dur_ms =
      policy.scale_duration_ms (static_cast<guint> (kFolderDialogAnimMs));
  if (!immediate && close_dur_ms > 0 && gtk_widget_get_visible (win) &&
      gtk_widget_get_mapped (win)) {
    gtk_widget_set_can_target (win, FALSE);
    self->closing_folder_window = win;
    self->closing_folder_hwnd = fhwnd;
    g_object_add_weak_pointer (
        G_OBJECT (win),
        reinterpret_cast<gpointer *> (&self->closing_folder_window));

    struct FolderCloseAnim {
      WinomeAppGrid *owner = nullptr;
      gint64 start_us = 0;
      double dur_ms = kFolderDialogAnimMs;
      double resid_scale = 1.0;
      GtkWidget *zoom_bin = nullptr;
      GtkWidget *card = nullptr;
      GtkWidget *bg_box = nullptr;
      GtkWidget *src_tile = nullptr;
      HWND hwnd = nullptr;
      RECT want_rc{};
      bool has_src = false;
      double src_cx = 0.0;
      double src_cy = 0.0;
      double src_sz = 0.0;
      bool zero_frame_committed = false;
      ~FolderCloseAnim () {
        if (hwnd != nullptr)
          ShellLayerManager::instance ().unregister_window (hwnd);
        if (bg_box != nullptr) {
          if (GTK_IS_WIDGET (bg_box) &&
              (owner == nullptr || owner->folder_window == nullptr)) {
            gtk_widget_set_opacity (bg_box, 1.0);
            gtk_widget_set_can_target (bg_box, TRUE);
          }
          g_object_remove_weak_pointer (
              G_OBJECT (bg_box), reinterpret_cast<gpointer *> (&bg_box));
        }
        if (src_tile != nullptr) {
          if (GTK_IS_WIDGET (src_tile) &&
              (owner == nullptr || owner->folder_src_tile != src_tile)) {
            gtk_widget_set_opacity (src_tile, 1.0);
          }
          g_object_remove_weak_pointer (
              G_OBJECT (src_tile), reinterpret_cast<gpointer *> (&src_tile));
        }
        if (owner != nullptr) {
          if (owner->closing_folder_hwnd == hwnd)
            owner->closing_folder_hwnd = nullptr;
          g_object_remove_weak_pointer (
              G_OBJECT (owner), reinterpret_cast<gpointer *> (&owner));
        }
      }
    };
    auto *anim = new FolderCloseAnim{};
    anim->owner = self;
    g_object_add_weak_pointer (G_OBJECT (self),
                               reinterpret_cast<gpointer *> (&anim->owner));
    anim->start_us = g_get_monotonic_time ();
    anim->dur_ms = static_cast<double> (close_dur_ms);
    anim->resid_scale = resid_scale;
    anim->zoom_bin = zoom_bin;
    anim->card = card;
    anim->hwnd = fhwnd;
    anim->want_rc = want_rc;
    anim->has_src = has_src;
    anim->src_cx = src_cx;
    anim->src_cy = src_cy;
    anim->src_sz = src_sz;
    if (self->content_box != nullptr) {
      anim->bg_box = self->content_box;
      g_object_add_weak_pointer (
          G_OBJECT (anim->bg_box),
          reinterpret_cast<gpointer *> (&anim->bg_box));
    }
    if (src_tile != nullptr && GTK_IS_WIDGET (src_tile)) {
      anim->src_tile = src_tile;
      g_object_add_weak_pointer (
          G_OBJECT (anim->src_tile),
          reinterpret_cast<gpointer *> (&anim->src_tile));
    }
    gtk_widget_add_tick_callback (
        win,
        +[] (GtkWidget *w, GdkFrameClock *, gpointer ud) -> gboolean {
          auto *a = static_cast<FolderCloseAnim *> (ud);
          const double t = std::clamp (
              static_cast<double> (g_get_monotonic_time () - a->start_us) /
                  (std::max (a->dur_ms, 1.0) * 1000.0),
              0.0, 1.0);
          const AppFolderZoomFrame f = compute_app_folder_zoom_frame (
              t, false, a->has_src, a->src_cx, a->src_cy, a->src_sz,
              a->want_rc, /*clamp_to_dialog=*/false);
          const double live_scale =
              std::max (static_cast<double> (gtk_widget_get_scale_factor (w)),
                        1.0);
          const double inv_div =
              1.0 / std::max (live_scale * a->resid_scale, 0.25);
          if (a->zoom_bin != nullptr) {
            winome_folder_zoom_bin_set_transform (
                a->zoom_bin, f.scale, f.in_window_dx_px * inv_div,
                f.in_window_dy_px * inv_div);
          }
          if (a->card != nullptr)
            gtk_widget_set_opacity (a->card, f.opacity);
          else
            gtk_widget_set_opacity (w, f.opacity);
          if (a->bg_box != nullptr)
            gtk_widget_set_opacity (a->bg_box, f.bg_opacity);
          if (a->src_tile != nullptr)
            gtk_widget_set_opacity (a->src_tile, f.src_opacity);
          if (t >= 1.0) {
            if (a->card != nullptr)
              gtk_widget_set_opacity (a->card, 0.0);
            gtk_widget_set_opacity (w, 0.0);
            if (a->bg_box != nullptr)
              gtk_widget_set_opacity (a->bg_box, 1.0);
            if (a->src_tile != nullptr)
              gtk_widget_set_opacity (a->src_tile, 1.0);
            // Present one clean opacity=0.0 frame BEFORE hiding/destroying the
            // native HWND so DWM never pops out the penultimate visible frame,
            // and avoid destroying `w` synchronously inside its own frame-clock
            // tick callback.
            if (!a->zero_frame_committed) {
              a->zero_frame_committed = true;
              return G_SOURCE_CONTINUE;
            }
            if (a->hwnd != nullptr && IsWindow (a->hwnd)) {
              BOOL cloak = TRUE;
              DwmSetWindowAttribute (a->hwnd, DWMWA_CLOAK, &cloak,
                                     sizeof (cloak));
            }
            if (a->owner != nullptr && a->owner->closing_folder_window == w) {
              g_object_remove_weak_pointer (
                  G_OBJECT (w),
                  reinterpret_cast<gpointer *> (&a->owner->closing_folder_window));
              a->owner->closing_folder_window = nullptr;
              a->owner->closing_folder_hwnd = nullptr;
            }
            gtk_widget_set_visible (w, FALSE);
            g_object_ref (w);
            g_idle_add_full (
                G_PRIORITY_HIGH_IDLE,
                [] (gpointer data) -> gboolean {
                  GtkWidget *win_to_destroy = GTK_WIDGET (data);
                  if (win_to_destroy != nullptr &&
                      GTK_IS_WINDOW (win_to_destroy)) {
                    gtk_window_destroy (GTK_WINDOW (win_to_destroy));
                  }
                  g_object_unref (win_to_destroy);
                  return G_SOURCE_REMOVE;
                },
                w, nullptr);
            return G_SOURCE_REMOVE;
          }
          return G_SOURCE_CONTINUE;
        },
        anim,
        +[] (gpointer p) { delete static_cast<FolderCloseAnim *> (p); });
  } else {
    if (self->content_box != nullptr)
      gtk_widget_set_opacity (self->content_box, 1.0);
    if (src_tile != nullptr && GTK_IS_WIDGET (src_tile))
      gtk_widget_set_opacity (src_tile, 1.0);
    gtk_widget_set_visible (win, FALSE);
    gtk_window_destroy (GTK_WINDOW (win));
  }
  if (self->on_folder_toggled != nullptr)
    self->on_folder_toggled (false, self->folder_toggled_data);
  if (self->async != nullptr)
    prune_detached_icon_targets (self->async);
  return true;
}

struct FolderDotCtx {
  WinomeAppGrid *self = nullptr;
  int page = 0;
};

void
on_folder_dot_clicked (GtkButton *btn G_GNUC_UNUSED, gpointer user_data)
{
  auto *ctx = static_cast<FolderDotCtx *> (user_data);
  folder_switch_to_page (ctx->self, ctx->page);
}

void
open_folder_dialog (WinomeAppGrid *self, const AppGridItem &folder,
                    bool start_rename, int initial_page)
{
  if (self == nullptr)
    return;
  close_folder_dialog (self, true);

  const int scale =
      std::max (gtk_widget_get_scale_factor (GTK_WIDGET (self)), 1);
  int mon_x = self->host_mon_x;
  int mon_y = self->host_mon_y;
  int mon_w = self->host_mon_w;
  int mon_h = self->host_mon_h;
  int panel_h = self->host_panel_h;
  int dash_top = self->host_dash_top;
  if (mon_w <= 0 || mon_h <= 0) {
    RECT wa{};
    SystemParametersInfoW (SPI_GETWORKAREA, 0, &wa, 0);
    mon_x = wa.left;
    mon_y = 0;
    mon_w = std::max<int> (wa.right - wa.left, 1280);
    mon_h = std::max<int> (wa.bottom, 720);
    panel_h = std::max<int> (wa.top, 32 * scale);
    dash_top = mon_h - 104 * scale;
  }

  const int log_mon_w = std::max (mon_w / scale, 640);
  const int log_mon_h = std::max (mon_h / scale, 480);
  const int log_panel_h = std::max (panel_h / scale, 0);
  const int log_dash_top =
      (dash_top > panel_h) ? (dash_top / scale) : (log_mon_h - 96);
  const int work_h = std::max (log_mon_h - log_panel_h, 360);
  const int avail_above_dash = std::max (log_dash_top - log_panel_h, 360);

  HMONITOR folder_mon = monitor_manager_monitor_for_widget (GTK_WIDGET (self));
  const MonitorUiScale folder_ui_scale =
      ui_scale_for_monitor (folder_mon, scale);
  const double folder_resid = folder_ui_scale.residual_scale;
  const int css_mon_w = std::max (
      static_cast<int> (std::lround (log_mon_w / folder_resid)), 360);
  const int css_work_h = std::max (
      static_cast<int> (std::lround (work_h / folder_resid)), 300);
  const int css_avail_above_dash = std::max (
      static_cast<int> (std::lround (avail_above_dash / folder_resid)), 300);

  const int max_win_log = std::max (
      280, std::min (log_mon_w - 24, avail_above_dash - 12));
  const int max_dlg_for_win = std::max (
      280, static_cast<int> (std::floor (max_win_log / folder_resid)));
  const int max_fit = std::min ({
      css_mon_w - 64,
      static_cast<int> (std::lround (css_work_h * 0.69)),
      css_avail_above_dash - 24,
      max_dlg_for_win});
  const int dlg_size = std::clamp (max_fit, 280, 720);
  const int card_log_size = std::clamp (
      static_cast<int> (std::ceil (dlg_size * folder_resid)), 280,
      max_win_log);
  self->folder_dlg_size = dlg_size;

  const int log_x = (log_mon_w - card_log_size) / 2;
  int log_y = log_panel_h + (work_h - card_log_size) / 2;
  if (log_y + card_log_size > log_dash_top - 24)
    log_y = std::max (log_panel_h + 12, log_dash_top - 24 - card_log_size);

  self->folder_want.left = mon_x + log_x * scale;
  self->folder_want.top = mon_y + log_y * scale;
  self->folder_want.right = self->folder_want.left + card_log_size * scale;
  self->folder_want.bottom = self->folder_want.top + card_log_size * scale;
  self->folder_resid_scale = folder_resid;
  self->folder_coord_div = std::max (scale * folder_resid, 0.25);
  self->open_folder_id = folder.id;
  self->folder_kb_focus_idx = -1;

  // Capture source folder icon screen bounds so _zoomAndFadeIn expands out of
  // the exact folder tile and _zoomAndFadeOut shrinks back into it (#8).
  clear_folder_src_tile_weak (self, true);
  GtkWidget *src_tile = nullptr;
  self->folder_has_src_bounds = locate_folder_source_bounds (
      self, folder.id, scale, &src_tile, &self->folder_src_cx_px,
      &self->folder_src_cy_px, &self->folder_src_size_px);
  if (src_tile != nullptr) {
    self->folder_src_tile = src_tile;
    g_object_add_weak_pointer (
        G_OBJECT (src_tile),
        reinterpret_cast<gpointer *> (&self->folder_src_tile));
  }

  // Size the stationary transparent folder HWND to the union of the resting
  // folder card and the source folder tile (clamped to the monitor workarea)
  // so unclamped GPU zoom transforms align pixel-for-pixel with the source
  // folder icon at EVERY UI scale, aspect ratio, and grid cell with zero
  // edge clipping and zero SetWindowPos jitter.
  const int wa_min_x = mon_x;
  const int wa_min_y = mon_y + panel_h;
  const int wa_max_x = mon_x + mon_w;
  const int wa_max_y = mon_y + mon_h;
  const int pad_card_px = 32 * scale;
  int ux0 = self->folder_want.left - pad_card_px;
  int uy0 = self->folder_want.top - pad_card_px;
  int ux1 = self->folder_want.right + pad_card_px;
  int uy1 = self->folder_want.bottom + pad_card_px;
  if (self->folder_has_src_bounds) {
    const int half_src =
        static_cast<int> (std::ceil (self->folder_src_size_px * 0.75)) +
        24 * scale;
    ux0 = std::min (ux0, static_cast<int> (std::floor (self->folder_src_cx_px)) - half_src);
    uy0 = std::min (uy0, static_cast<int> (std::floor (self->folder_src_cy_px)) - half_src);
    ux1 = std::max (ux1, static_cast<int> (std::ceil (self->folder_src_cx_px)) + half_src);
    uy1 = std::max (uy1, static_cast<int> (std::ceil (self->folder_src_cy_px)) + half_src);
  }
  ux0 = std::max (ux0, wa_min_x);
  uy0 = std::max (uy0, wa_min_y);
  ux1 = std::min (ux1, wa_max_x);
  uy1 = std::min (uy1, wa_max_y);
  const int max_pad_l =
      std::max<int> (0, static_cast<int> (self->folder_want.left - wa_min_x) / scale);
  const int max_pad_t =
      std::max<int> (0, static_cast<int> (self->folder_want.top - wa_min_y) / scale);
  const int max_pad_r =
      std::max<int> (0, static_cast<int> (wa_max_x - self->folder_want.right) / scale);
  const int max_pad_b =
      std::max<int> (0, static_cast<int> (wa_max_y - self->folder_want.bottom) / scale);
  const int pad_l_log = std::clamp<int> (
      static_cast<int> (self->folder_want.left - ux0 + scale - 1) / scale, 0,
      max_pad_l);
  const int pad_t_log = std::clamp<int> (
      static_cast<int> (self->folder_want.top - uy0 + scale - 1) / scale, 0,
      max_pad_t);
  const int pad_r_log = std::clamp<int> (
      static_cast<int> (ux1 - self->folder_want.right + scale - 1) / scale, 0,
      max_pad_r);
  const int pad_b_log = std::clamp<int> (
      static_cast<int> (uy1 - self->folder_want.bottom + scale - 1) / scale, 0,
      max_pad_b);
  const int win_w_log = pad_l_log + card_log_size + pad_r_log;
  const int win_h_log = pad_t_log + card_log_size + pad_b_log;
  self->folder_win_rect.left = self->folder_want.left - pad_l_log * scale;
  self->folder_win_rect.top = self->folder_want.top - pad_t_log * scale;
  self->folder_win_rect.right = self->folder_win_rect.left + win_w_log * scale;
  self->folder_win_rect.bottom = self->folder_win_rect.top + win_h_log * scale;
  self->folder_card_off_x_log = pad_l_log;
  self->folder_card_off_y_log = pad_t_log;
  self->folder_card_log_size = card_log_size;

  GtkWidget *win = gtk_window_new ();
  gtk_window_set_title (GTK_WINDOW (win), "WINOME App Folder");
  gtk_window_set_decorated (GTK_WINDOW (win), FALSE);
  gtk_window_set_resizable (GTK_WINDOW (win), TRUE);
  gtk_window_set_hide_on_close (GTK_WINDOW (win), TRUE);
  gtk_window_set_default_size (GTK_WINDOW (win), win_w_log, win_h_log);
  gtk_widget_set_name (win, "winomeAppFolderWindow");
  gtk_widget_add_css_class (win, "winome-overview");
  gtk_widget_add_css_class (win, "winome-overview-chrome");
  install_bundled_fonts (win);

  GtkEventController *keys = gtk_event_controller_key_new ();
  g_signal_connect (keys, "key-pressed",
                    G_CALLBACK (on_folder_window_key_pressed), self);
  gtk_widget_add_controller (win, keys);

  // Dismiss any open tile context menu on press outside the popover's own
  // GdkSurface WITHOUT swallowing the event so right-clicking another tile
  // inside the folder switches menus immediately in one click; and dismiss the
  // folder dialog on 1st press anywhere in the transparent margin outside the
  // folder card.
  GtkGesture *folder_menu_dismiss = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (folder_menu_dismiss), 0);
  gtk_event_controller_set_propagation_phase (
      GTK_EVENT_CONTROLLER (folder_menu_dismiss), GTK_PHASE_CAPTURE);
  g_signal_connect (
      folder_menu_dismiss, "pressed",
      G_CALLBACK (+[] (GtkGestureClick *g, int, double x, double y, gpointer ud) {
        auto *s = WINOME_APP_GRID (ud);
        if (s == nullptr || s->folder_window == nullptr)
          return;
        GdkEvent *ev = gtk_event_controller_get_current_event (
            GTK_EVENT_CONTROLLER (g));
        GdkSurface *ev_surf = ev != nullptr ? gdk_event_get_surface (ev) : nullptr;
        GdkSurface *win_surf =
            gtk_native_get_surface (GTK_NATIVE (s->folder_window));
        if (ev_surf != nullptr && win_surf != nullptr && ev_surf != win_surf)
          return;
        if (s->active_menu != nullptr)
          app_grid_close_menu (GTK_WIDGET (s));
        const bool inside_card =
            (x >= static_cast<double> (s->folder_card_off_x_log) &&
             x <= static_cast<double> (s->folder_card_off_x_log +
                                       s->folder_card_log_size) &&
             y >= static_cast<double> (s->folder_card_off_y_log) &&
             y <= static_cast<double> (s->folder_card_off_y_log +
                                       s->folder_card_log_size));
        if (!inside_card) {
          gtk_gesture_set_state (GTK_GESTURE (g), GTK_EVENT_SEQUENCE_CLAIMED);
          close_folder_dialog (s, false);
        }
      }),
      self);
  gtk_widget_add_controller (win, GTK_EVENT_CONTROLLER (folder_menu_dismiss));

  g_signal_connect (win, "realize", G_CALLBACK (on_folder_window_realize),
                    self);
  g_signal_connect (win, "map", G_CALLBACK (on_folder_window_map), self);
  g_signal_connect (
      win, "close-request",
      G_CALLBACK (+[] (GtkWindow *w G_GNUC_UNUSED, gpointer ud) -> gboolean {
        close_folder_dialog (WINOME_APP_GRID (ud));
        return TRUE;
      }),
      self);

  GtkWidget *f_overlay = gtk_overlay_new ();
  gtk_widget_set_hexpand (f_overlay, TRUE);
  gtk_widget_set_vexpand (f_overlay, TRUE);

  GtkWidget *card = gtk_box_new (GTK_ORIENTATION_VERTICAL, 8);
  gtk_widget_add_css_class (card, "app-folder-dialog");
  gtk_widget_set_size_request (card, dlg_size, dlg_size);
  gtk_widget_set_hexpand (card, TRUE);
  gtk_widget_set_vexpand (card, TRUE);
  gtk_widget_set_halign (card, GTK_ALIGN_FILL);
  gtk_widget_set_valign (card, GTK_ALIGN_FILL);
  gtk_widget_set_opacity (card, 0.0);

  // Header: balanced ghost spacer | centered title/entry stack | circular edit button.
  GtkWidget *header = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_add_css_class (header, "folder-name-container");

  GtkWidget *ghost_btn = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_size_request (ghost_btn, 36, 36);
  gtk_box_append (GTK_BOX (header), ghost_btn);

  GtkWidget *title_stack = gtk_stack_new ();
  gtk_widget_set_hexpand (title_stack, TRUE);
  gtk_widget_set_halign (title_stack, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (title_stack, GTK_ALIGN_CENTER);

  GtkWidget *title_lbl = gtk_label_new (folder.title.c_str ());
  gtk_widget_add_css_class (title_lbl, "folder-name-label");
  gtk_widget_set_halign (title_lbl, GTK_ALIGN_CENTER);
  gtk_label_set_ellipsize (GTK_LABEL (title_lbl), PANGO_ELLIPSIZE_END);
  // Double-click title label to rename inline.
  GtkGesture *dbl = gtk_gesture_click_new ();
  g_signal_connect (
      dbl, "pressed",
      G_CALLBACK (+[] (GtkGestureClick *g G_GNUC_UNUSED, int n_press,
                       double x G_GNUC_UNUSED, double y G_GNUC_UNUSED,
                       gpointer ud) {
        if (n_press == 2)
          folder_enter_rename_mode (WINOME_APP_GRID (ud));
      }),
      self);
  gtk_widget_add_controller (title_lbl, GTK_EVENT_CONTROLLER (dbl));
  gtk_stack_add_named (GTK_STACK (title_stack), title_lbl, "label");

  GtkWidget *name_entry = gtk_entry_new ();
  gtk_widget_add_css_class (name_entry, "folder-name-entry");
  gtk_entry_set_alignment (GTK_ENTRY (name_entry), 0.5f);
  gtk_editable_set_text (GTK_EDITABLE (name_entry), folder.title.c_str ());
  g_signal_connect (name_entry, "activate",
                    G_CALLBACK (on_folder_name_entry_activate), self);
  gtk_stack_add_named (GTK_STACK (title_stack), name_entry, "entry");
  gtk_stack_set_visible_child_name (GTK_STACK (title_stack), "label");
  gtk_box_append (GTK_BOX (header), title_stack);

  GtkWidget *edit_btn =
      gtk_button_new_from_icon_name ("document-edit-symbolic");
  gtk_widget_add_css_class (edit_btn, "icon-button");
  gtk_widget_set_focus_on_click (edit_btn, FALSE);
  gtk_widget_set_valign (edit_btn, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (edit_btn, tr ("Rename Folder", "重命名文件夹"));
  g_signal_connect (edit_btn, "clicked",
                    G_CALLBACK (on_folder_edit_btn_clicked), self);
  gtk_box_append (GTK_BOX (header), edit_btn);
  gtk_box_append (GTK_BOX (card), header);

  // Body row: prev arrow | 3x3 paginated FolderGrid stack | next arrow.
  GtkWidget *body = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
  gtk_widget_set_hexpand (body, TRUE);
  gtk_widget_set_vexpand (body, TRUE);
  gtk_widget_set_halign (body, GTK_ALIGN_FILL);
  gtk_widget_set_valign (body, GTK_ALIGN_CENTER);
  gtk_widget_set_margin_start (body, 12);
  gtk_widget_set_margin_end (body, 12);

  GtkWidget *fprev = gtk_button_new ();
  gtk_widget_add_css_class (fprev, "page-navigation-arrow");
  gtk_widget_set_focus_on_click (fprev, FALSE);
  gtk_widget_set_valign (fprev, GTK_ALIGN_CENTER);
  GtkWidget *fprev_img =
      gtk_image_new_from_icon_name ("carousel-arrow-previous-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (fprev_img), 20);
  gtk_button_set_child (GTK_BUTTON (fprev), fprev_img);
  g_signal_connect (
      fprev, "clicked",
      G_CALLBACK (+[] (GtkButton *b G_GNUC_UNUSED, gpointer ud) {
        auto *s = WINOME_APP_GRID (ud);
        folder_switch_to_page (s, s->folder_page - 1);
      }),
      self);
  gtk_box_append (GTK_BOX (body), fprev);

  GtkWidget *fstack = winome_app_grid_pager_new ();
  gtk_widget_set_hexpand (fstack, TRUE);
  gtk_widget_set_vexpand (fstack, TRUE);
  gtk_widget_set_halign (fstack, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (fstack, GTK_ALIGN_CENTER);

  int total_children = static_cast<int> (folder.children.size ());
  self->folder_total_pages =
      compute_app_grid_page_count (total_children, kFolderPageSize);
  self->folder_page =
      std::clamp (initial_page, 0, self->folder_total_pages - 1);

  int label_spacing = lookup_icon_label_spacing ();
  int lbl_line_h = 20;
  {
    GtkWidget *probe = gtk_label_new ("Ag");
    gtk_label_set_lines (GTK_LABEL (probe), 1);
    gtk_label_set_ellipsize (GTK_LABEL (probe), PANGO_ELLIPSIZE_END);
    int pm = 0, pn = 0;
    gtk_widget_measure (probe, GTK_ORIENTATION_VERTICAL, -1, &pm, &pn, nullptr,
                        nullptr);
    g_object_ref_sink (probe);
    g_object_unref (probe);
    lbl_line_h = std::max ({pm, pn, 18});
  }
  const int folder_tile_chrome_h = 24 + label_spacing + lbl_line_h + 2;
  const int spacing_col = std::clamp (dlg_size / 26, 14, 28);
  const int spacing_row = std::clamp (dlg_size / 28, 12, 24);
  self->folder_col_spacing = spacing_col;
  self->folder_row_spacing = spacing_row;
  const int side_reserve = (self->folder_total_pages > 1) ? 136 : 84;
  const int vert_reserve = (self->folder_total_pages > 1) ? 168 : 136;
  int max_tile_w = (dlg_size - side_reserve - 2 * spacing_col) / kFolderCols;
  int max_tile_h = (dlg_size - vert_reserve - 2 * spacing_row) / kFolderRows;
  int max_tile = std::clamp (std::min (max_tile_w, max_tile_h), 84, 152);
  // Guarantee icon_size + tile_chrome_h <= max_tile so folder tiles never
  // overflow their fixed slot at rest.
  int icon_size = std::clamp (max_tile - folder_tile_chrome_h, 32, 88);
  self->folder_tile_size = max_tile;
  self->folder_icon_size = icon_size;
  int load_px =
      (self->async != nullptr && self->async->built_load_px > 0)
          ? self->async->built_load_px
          : std::clamp (icon_size * std::max (scale, 2), 96, 256);
  const int fgrid_w = kFolderCols * max_tile + (kFolderCols - 1) * spacing_col;
  const int fgrid_h = kFolderRows * max_tile + (kFolderRows - 1) * spacing_row;
  const int folder_bottom_clearance =
      std::max ((dlg_size - vert_reserve - fgrid_h) / 2 + 24, 16);

  self->running_windows = app_index_enumerate_running_windows ();
  for (int p = 0; p < self->folder_total_pages; ++p) {
    GtkWidget *page_frame = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_size_request (page_frame, fgrid_w, fgrid_h);
    gtk_widget_set_halign (page_frame, GTK_ALIGN_CENTER);
    gtk_widget_set_valign (page_frame, GTK_ALIGN_CENTER);

    GtkWidget *grid = gtk_grid_new ();
    gtk_widget_add_css_class (grid, "icon-grid");
    gtk_grid_set_column_spacing (GTK_GRID (grid), spacing_col);
    gtk_grid_set_row_spacing (GTK_GRID (grid), spacing_row);
    gtk_grid_set_column_homogeneous (GTK_GRID (grid), TRUE);
    gtk_grid_set_row_homogeneous (GTK_GRID (grid), TRUE);
    gtk_widget_set_halign (grid, GTK_ALIGN_START);
    gtk_widget_set_valign (grid, GTK_ALIGN_START);

    int begin = p * kFolderPageSize;
    int end = std::min (total_children, begin + kFolderPageSize);
    for (int i = begin; i < end; ++i) {
      int local = i - begin;
      int r = local / kFolderCols;
      int c = local % kFolderCols;
      const AppEntry &child = folder.children[i];
      bool running =
          !match_entry_running_windows (child, self->running_windows).empty ();
      GtkWidget *tile = build_app_tile (self, child, icon_size, load_px,
                                        self->page, i, max_tile, max_tile,
                                        label_spacing, running, folder.id);
      if (r == kFolderRows - 1) {
        winome_app_tile_slot_set_overflow_limits (
            tile, folder_bottom_clearance, std::max (fgrid_h - max_tile, 0));
      }
      gtk_grid_attach (GTK_GRID (grid), tile, c, r, 1, 1);
    }
    gtk_box_append (GTK_BOX (page_frame), grid);
    pager_add_page (fstack, page_frame);
  }
  pager_set_pos_immediate (fstack, static_cast<double> (self->folder_page));
  gtk_box_append (GTK_BOX (body), fstack);

  GtkWidget *fnext = gtk_button_new ();
  gtk_widget_add_css_class (fnext, "page-navigation-arrow");
  gtk_widget_set_focus_on_click (fnext, FALSE);
  gtk_widget_set_valign (fnext, GTK_ALIGN_CENTER);
  GtkWidget *fnext_img =
      gtk_image_new_from_icon_name ("carousel-arrow-next-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (fnext_img), 20);
  gtk_button_set_child (GTK_BUTTON (fnext), fnext_img);
  g_signal_connect (
      fnext, "clicked",
      G_CALLBACK (+[] (GtkButton *b G_GNUC_UNUSED, gpointer ud) {
        auto *s = WINOME_APP_GRID (ud);
        folder_switch_to_page (s, s->folder_page + 1);
      }),
      self);
  gtk_box_append (GTK_BOX (body), fnext);
  gtk_box_append (GTK_BOX (card), body);

  // Page indicator dots for multi-page folders.
  GtkWidget *findicators = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (findicators, "page-indicators");
  gtk_widget_set_halign (findicators, GTK_ALIGN_CENTER);
  self->folder_page_dots.clear ();
  if (self->folder_total_pages > 1) {
    for (int p = 0; p < self->folder_total_pages; ++p) {
      GtkWidget *dot_btn = gtk_button_new ();
      gtk_widget_add_css_class (dot_btn, "page-indicator");
      gtk_widget_set_focus_on_click (dot_btn, FALSE);
      GtkWidget *dot = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
      gtk_widget_add_css_class (dot, "page-indicator-icon");
      gtk_widget_set_size_request (dot, 10, 10);
      gtk_button_set_child (GTK_BUTTON (dot_btn), dot);
      auto *dctx = new FolderDotCtx{self, p};
      g_object_set_data_full (
          G_OBJECT (dot_btn), "winome-fdot-ctx", dctx,
          [] (gpointer ptr) { delete static_cast<FolderDotCtx *> (ptr); });
      g_signal_connect (dot_btn, "clicked", G_CALLBACK (on_folder_dot_clicked),
                        dctx);
      gtk_box_append (GTK_BOX (findicators), dot_btn);
      self->folder_page_dots.push_back (dot_btn);
    }
  }
  gtk_box_append (GTK_BOX (card), findicators);

  GtkWidget *zoom_bin = winome_folder_zoom_bin_new (card);
  gtk_widget_set_overflow (zoom_bin, GTK_OVERFLOW_VISIBLE);
  gtk_widget_set_hexpand (zoom_bin, TRUE);
  gtk_widget_set_vexpand (zoom_bin, TRUE);
  const AnimPolicy open_policy = current_grid_anim_policy ();
  const guint open_dur_ms =
      open_policy.scale_duration_ms (static_cast<guint> (kFolderDialogAnimMs));
  self->folder_fade_dur_ms = static_cast<double> (open_dur_ms);
  if (open_dur_ms > 0) {
    const AppFolderZoomFrame init_f = compute_app_folder_zoom_frame (
        0.0, true, self->folder_has_src_bounds, self->folder_src_cx_px,
        self->folder_src_cy_px, self->folder_src_size_px, self->folder_want,
        /*clamp_to_dialog=*/false);
    const double inv_div = 1.0 / std::max (self->folder_coord_div, 0.25);
    winome_folder_zoom_bin_set_transform (zoom_bin, init_f.scale,
                                          init_f.in_window_dx_px * inv_div,
                                          init_f.in_window_dy_px * inv_div);
    gtk_widget_set_opacity (card, 0.0);
  } else {
    winome_folder_zoom_bin_set_transform (zoom_bin, 1.0, 0.0, 0.0);
    gtk_widget_set_opacity (card, 1.0);
  }
  gtk_widget_set_overflow (f_overlay, GTK_OVERFLOW_VISIBLE);
  gtk_overlay_set_child (GTK_OVERLAY (f_overlay), zoom_bin);

  GtkWidget *fdrag_layer = gtk_fixed_new ();
  gtk_widget_set_overflow (fdrag_layer, GTK_OVERFLOW_VISIBLE);
  gtk_widget_set_can_target (fdrag_layer, FALSE);
  gtk_widget_set_hexpand (fdrag_layer, TRUE);
  gtk_widget_set_vexpand (fdrag_layer, TRUE);
  GtkWidget *fdrop_ind = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (fdrop_ind, "app-grid-drop-indicator");
  gtk_widget_set_can_target (fdrop_ind, FALSE);
  gtk_widget_set_visible (fdrop_ind, FALSE);
  gtk_fixed_put (GTK_FIXED (fdrag_layer), fdrop_ind, 0, 0);
  gtk_overlay_add_overlay (GTK_OVERLAY (f_overlay), fdrag_layer);

  // Scroll + drag controllers on folder overlay.
  GtkEventController *fscroll = gtk_event_controller_scroll_new (
      GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
  g_signal_connect (fscroll, "scroll", G_CALLBACK (on_folder_scroll), self);
  gtk_widget_add_controller (f_overlay, fscroll);

  GtkGesture *fdrag = gtk_gesture_drag_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (fdrag),
                                 GDK_BUTTON_PRIMARY);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (fdrag),
                                              GTK_PHASE_CAPTURE);
  g_signal_connect (fdrag, "drag-begin", G_CALLBACK (on_folder_drag_begin),
                    self);
  g_signal_connect (fdrag, "drag-update", G_CALLBACK (on_folder_drag_update),
                    self);
  g_signal_connect (fdrag, "drag-end", G_CALLBACK (on_folder_drag_end), self);
  g_signal_connect (fdrag, "cancel", G_CALLBACK (on_folder_drag_cancel), self);
  gtk_widget_add_controller (f_overlay, GTK_EVENT_CONTROLLER (fdrag));

  GtkWidget *folder_scale_bin = winome_ui_scale_bin_new (f_overlay);
  winome_ui_scale_bin_set_scale (folder_scale_bin, folder_resid);
  gtk_widget_set_size_request (folder_scale_bin, card_log_size, card_log_size);
  gtk_widget_set_overflow (folder_scale_bin, GTK_OVERFLOW_VISIBLE);

  GtkWidget *win_fixed = gtk_fixed_new ();
  gtk_widget_set_size_request (win_fixed, win_w_log, win_h_log);
  gtk_widget_set_overflow (win_fixed, GTK_OVERFLOW_VISIBLE);
  gtk_fixed_put (GTK_FIXED (win_fixed), folder_scale_bin,
                 static_cast<double> (pad_l_log),
                 static_cast<double> (pad_t_log));
  gtk_window_set_child (GTK_WINDOW (win), win_fixed);

  self->folder_window = win;
  self->folder_overlay = f_overlay;
  self->folder_zoom_bin = zoom_bin;
  self->folder_drag_layer = fdrag_layer;
  self->folder_drop_indicator = fdrop_ind;
  self->folder_card = card;
  self->folder_animating_open = (open_dur_ms > 0);
  self->folder_title_stack = title_stack;
  self->folder_title_lbl = title_lbl;
  self->folder_name_entry = name_entry;
  self->folder_edit_btn = edit_btn;
  self->folder_pages_stack = fstack;
  self->folder_prev_btn = fprev;
  self->folder_next_btn = fnext;
  self->folder_indicators_box = findicators;
  folder_update_page_controls (self);

  if (self->content_box != nullptr) {
    gtk_widget_set_opacity (self->content_box, open_dur_ms > 0 ? 1.0 : 0.25);
    gtk_widget_set_can_target (self->content_box, FALSE);
  }
  if (open_dur_ms == 0 && self->folder_src_tile != nullptr &&
      GTK_IS_WIDGET (self->folder_src_tile)) {
    gtk_widget_set_opacity (self->folder_src_tile, 0.0);
  }
  if (self->on_folder_toggled != nullptr)
    self->on_folder_toggled (true, self->folder_toggled_data);

  self->folder_fade_start_us = g_get_monotonic_time ();

  if (self->folder_show_pipeline != nullptr) {
    ShellOverlayShowConfig show_cfg{};
    show_cfg.band = ShellLayerBand::L5_OverviewChrome;
    show_cfg.sub_order = shell_layer_sub::kL5FolderDialog;
    show_cfg.monitor =
        MonitorFromRect (&self->folder_want, MONITOR_DEFAULTTONEAREST);
    show_cfg.activate_foreground = false;
    show_cfg.compute_rect = [self] (HWND hwnd, RECT *out_rc) -> bool {
      if (self->folder_window == nullptr || hwnd == nullptr || !IsWindow (hwnd))
        return false;
      self->folder_hwnd = hwnd;
      folder_set_hwnd_activatable (self, self->folder_editing_name);
      harden_shell_overlay_hwnd (hwnd);
      if (GetWindowLongPtrW (hwnd, GWLP_HWNDPARENT) != 0)
        SetWindowLongPtrW (hwnd, GWLP_HWNDPARENT, 0);
      const RECT &win_rc =
          (self->folder_win_rect.right > self->folder_win_rect.left &&
           self->folder_win_rect.bottom > self->folder_win_rect.top)
              ? self->folder_win_rect
              : self->folder_want;
      const int w = win_rc.right - win_rc.left;
      const int h = win_rc.bottom - win_rc.top;
      if (w <= 0 || h <= 0)
        return false;
      // Keep the expanded union folder HWND strictly stationary so open/close
      // zoom uses 100% atomic GPU snapshot transforms (zero SetWindowPos
      // jitter or DWM/GTK frame-phase mismatch).
      if (out_rc != nullptr)
        *out_rc = win_rc;
      return true;
    };
    show_cfg.on_revealed = [self, win, open_dur_ms] (HWND /*hwnd*/) {
      if (self->folder_window != win)
        return;
      if (open_dur_ms > 0) {
        self->folder_fade_start_us = g_get_monotonic_time ();
        if (self->folder_fade_source == 0) {
          self->folder_fade_source =
              gtk_widget_add_tick_callback (win, folder_fade_tick, self, nullptr);
        }
      } else {
        self->folder_animating_open = false;
      }
    };
    self->folder_show_pipeline->begin_show (win, show_cfg);
  } else {
    if (open_dur_ms > 0) {
      self->folder_fade_source =
          gtk_widget_add_tick_callback (win, folder_fade_tick, self, nullptr);
    }
    gtk_widget_set_visible (win, TRUE);
    folder_schedule_pos_apply (self);
  }
  maybe_start_icon_worker (self);

  if (start_rename) {
    g_object_ref (self);
    g_idle_add_full (
        G_PRIORITY_DEFAULT_IDLE,
        [] (gpointer ud) -> gboolean {
          auto *s = WINOME_APP_GRID (ud);
          if (s->folder_window != nullptr)
            folder_enter_rename_mode (s);
          g_object_unref (s);
          return G_SOURCE_REMOVE;
        },
        self, nullptr);
  }
}

void
on_folder_tile_clicked (GtkButton *btn, gpointer user_data)
{
  auto *fctx = static_cast<FolderTileCtx *> (user_data);
  if (fctx == nullptr || fctx->self == nullptr)
    return;
  if (fctx->self->active_menu != nullptr &&
      fctx->self->menu_tile == GTK_WIDGET (btn)) {
    return;
  }
  if (winome::consume_widget_long_press_suppress (G_OBJECT (btn),
                                                  g_get_monotonic_time ())) {
    return;
  }
  if (fctx->self->main_drag != nullptr &&
      (fctx->self->main_drag->active ||
       fctx->self->main_drag->lp.menu_opened)) {
    return;
  }
  open_folder_dialog (fctx->self, fctx->item, false, 0);
}

GtkWidget *
build_folder_tile (WinomeAppGrid *self, const AppGridItem &folder,
                   int icon_size, int load_px, int page_idx, int slot_idx,
                   int tile_w, int tile_h, int label_spacing, bool any_running)
{
  GtkWidget *btn = gtk_button_new ();
  gtk_widget_set_name (btn, "winome-app-folder-tile");
  gtk_widget_add_css_class (btn, "overview-tile");
  gtk_widget_add_css_class (btn, "app-folder");
  gtk_widget_set_focus_on_click (btn, FALSE);
  gtk_widget_set_size_request (btn, tile_w, tile_h);
  gtk_widget_set_halign (btn, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (btn, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text (btn, folder.title.c_str ());

  GtkWidget *overlay = gtk_overlay_new ();
  gtk_widget_set_hexpand (overlay, TRUE);
  gtk_widget_set_vexpand (overlay, TRUE);

  GtkWidget *content =
      gtk_box_new (GTK_ORIENTATION_VERTICAL, label_spacing);
  gtk_widget_add_css_class (content, "overview-icon");
  gtk_widget_add_css_class (content, "overview-icon-with-label");
  gtk_widget_set_halign (content, GTK_ALIGN_CENTER);
  // Anchor from top so hovering/expanding a long multi-line label grows ONLY
  // downward while keeping the icon locked at its exact resting Y pixel.
  // Match GNOME BaseIcon inside .overview-tile (padding: 12px): no extra
  // content margin_bottom (running dot sits in the 12px bottom padding via
  // CSS translateY(6px), matching upstream _app-grid.scss offset-y: 6px).
  gtk_widget_set_valign (content, GTK_ALIGN_START);
  int top_pad = std::max ((tile_h - 24 - icon_size - label_spacing - 20) / 2, 0);
  gtk_widget_set_margin_top (content, top_pad);
  gtk_widget_set_margin_bottom (content, 0);

  GtkWidget *preview_frame = gtk_grid_new ();
  const int mini_gap = std::max (4, icon_size / 12);
  gtk_grid_set_column_spacing (GTK_GRID (preview_frame), mini_gap);
  gtk_grid_set_row_spacing (GTK_GRID (preview_frame), mini_gap);
  gtk_grid_set_column_homogeneous (GTK_GRID (preview_frame), TRUE);
  gtk_grid_set_row_homogeneous (GTK_GRID (preview_frame), TRUE);
  gtk_widget_set_size_request (preview_frame, icon_size, icon_size);
  gtk_widget_set_halign (preview_frame, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (preview_frame, GTK_ALIGN_CENTER);

  int mini_px =
      std::max (static_cast<int> (std::floor (icon_size * 0.4)), 16);
  size_t limit = std::min<size_t> (folder.children.size (), 4);
  for (size_t i = 0; i < 4; ++i) {
    GtkWidget *cell = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_size_request (cell, mini_px, mini_px);
    gtk_widget_set_halign (cell, GTK_ALIGN_CENTER);
    gtk_widget_set_valign (cell, GTK_ALIGN_CENTER);
    if (i < limit) {
      const AppEntry &child = folder.children[i];
      GtkWidget *mini = winome_app_icon_new (mini_px);
      if (GdkTexture *tex = app_icon_cache_lookup (child.id, load_px)) {
        winome_app_icon_set_texture (mini, tex);
        g_object_unref (tex);
      } else if (self->async != nullptr) {
        self->async->pending_jobs.push_back (PendingIconJob{child, page_idx});
        add_icon_target (self->async, child.id, mini);
      }
      gtk_widget_set_halign (mini, GTK_ALIGN_CENTER);
      gtk_widget_set_valign (mini, GTK_ALIGN_CENTER);
      gtk_box_append (GTK_BOX (cell), mini);
    }
    gtk_grid_attach (GTK_GRID (preview_frame), cell,
                     static_cast<int> (i % 2), static_cast<int> (i / 2), 1, 1);
  }
  gtk_box_append (GTK_BOX (content), preview_frame);

  GtkWidget *lbl = gtk_label_new (folder.title.c_str ());
  gtk_label_set_lines (GTK_LABEL (lbl), 1);
  gtk_label_set_wrap (GTK_LABEL (lbl), FALSE);
  gtk_label_set_ellipsize (GTK_LABEL (lbl), PANGO_ELLIPSIZE_END);
  gtk_label_set_justify (GTK_LABEL (lbl), GTK_JUSTIFY_CENTER);
  gtk_label_set_max_width_chars (GTK_LABEL (lbl), 14);
  gtk_widget_set_halign (lbl, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (content), lbl);

  gtk_overlay_set_child (GTK_OVERLAY (overlay), content);

  GtkWidget *dot = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (dot, "app-grid-running-dot");
  gtk_widget_set_halign (dot, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (dot, GTK_ALIGN_END);
  gtk_widget_set_visible (dot, any_running);
  gtk_overlay_add_overlay (GTK_OVERLAY (overlay), dot);

  if (get_config ().show_app_unread_badges) {
    int unread = 0;
    for (const AppEntry &child : folder.children)
      unread += notifications_unread_count_for_app (child.id, child.name);
    if (unread > 0) {
      char btxt[12];
      if (unread > 99)
        std::snprintf (btxt, sizeof (btxt), "99+");
      else
        std::snprintf (btxt, sizeof (btxt), "%d", unread);
      GtkWidget *badge = gtk_label_new (btxt);
      gtk_widget_set_name (badge, "winome-unread-badge");
      gtk_widget_add_css_class (badge, "winome-unread-badge");
      gtk_widget_set_halign (badge, GTK_ALIGN_END);
      gtk_widget_set_valign (badge, GTK_ALIGN_START);
      gtk_widget_set_margin_top (badge, std::max (top_pad - 2, 2));
      gtk_widget_set_margin_end (badge, std::max ((tile_w - icon_size) / 2 - 6, 4));
      gtk_widget_set_can_target (badge, FALSE);
      gtk_overlay_add_overlay (GTK_OVERLAY (overlay), badge);
    }
  }

  gtk_button_set_child (GTK_BUTTON (btn), overlay);
  attach_tile_hover_label_expand (self, btn, lbl);

  auto *fctx = new FolderTileCtx{self, folder, page_idx, slot_idx};
  g_object_set_data_full (
      G_OBJECT (btn), "winome-folder-action", fctx,
      [] (gpointer p) { delete static_cast<FolderTileCtx *> (p); });
  g_object_set_data (G_OBJECT (btn), "winome-running-dot", dot);
  g_object_set_data (G_OBJECT (btn), "winome-folder-title-lbl", lbl);
  g_signal_connect (btn, "clicked", G_CALLBACK (on_folder_tile_clicked), fctx);

  GtkGesture *rclick = gtk_gesture_click_new ();
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (rclick),
                                 GDK_BUTTON_SECONDARY);
  g_signal_connect (rclick, "released", G_CALLBACK (on_folder_tile_right_click),
                    fctx);
  gtk_widget_add_controller (btn, GTK_EVENT_CONTROLLER (rclick));

  GtkEventController *fkey = gtk_event_controller_key_new ();
  g_signal_connect (fkey, "key-pressed",
                    G_CALLBACK (on_folder_tile_key_pressed), fctx);
  gtk_widget_add_controller (btn, fkey);

  return winome_app_tile_slot_new (btn, tile_w, tile_h);
}

// --- Main App Grid Drag-and-Drop (reorder, folder merge/add, edge page flip) -

void
set_edge_hints_dnd (WinomeAppGrid *self, bool active, int hover_edge)
{
  if (self == nullptr)
    return;
  auto update_hint = [&] (GtkWidget *w, bool show, bool hot) {
    if (w == nullptr)
      return;
    if (active && show)
      gtk_widget_add_css_class (w, "dnd");
    else
      gtk_widget_remove_css_class (w, "dnd");
    if (active && hot)
      gtk_widget_add_css_class (w, "active-edge");
    else
      gtk_widget_remove_css_class (w, "active-edge");
  };
  bool can_prev = self->page > 0;
  bool can_next =
      (self->page + 1 < self->total_pages) ||
      (self->page < static_cast<int> (self->resolved_pages.size ()) &&
       self->resolved_pages[self->page].size () > 1);
  update_hint (self->prev_hint, can_prev, hover_edge < 0);
  update_hint (self->next_hint, can_next, hover_edge > 0);
}

void
remove_temp_trailing_page (WinomeAppGrid *self)
{
  if (self == nullptr || self->main_drag == nullptr ||
      !self->main_drag->temp_new_page_added) {
    return;
  }
  self->main_drag->temp_new_page_added = false;
  int real_pages =
      std::max (static_cast<int> (self->resolved_pages.size ()), 1);
  if (self->pages_stack != nullptr) {
    if (self->page >= real_pages)
      switch_to_page (self, real_pages - 1);
    pager_remove_last_page (self->pages_stack);
  }
  self->total_pages = real_pages;
  update_page_controls (self);
}

std::string
make_slot_flip_key (bool is_folder, const std::string &id)
{
  return (is_folder ? std::string ("F:") : std::string ("A:")) + id;
}

void
cancel_main_drag_delayed_move (WinomeAppGrid *self)
{
  if (self == nullptr || self->main_drag == nullptr)
    return;
  MainDragState *d = self->main_drag;
  if (d->delayed_move_timer != 0) {
    g_source_remove (d->delayed_move_timer);
    d->delayed_move_timer = 0;
  }
  d->pending_move_page = -1;
  d->pending_move_index = -1;
}

void
clear_main_folder_preview (WinomeAppGrid *self)
{
  if (self == nullptr || self->main_drag == nullptr)
    return;
  MainDragState *d = self->main_drag;
  if (d->folder_preview_timer != 0) {
    g_source_remove (d->folder_preview_timer);
    d->folder_preview_timer = 0;
  }
  if (d->folder_preview_tile != nullptr) {
    GtkWidget *tile = d->folder_preview_tile;
    g_object_remove_weak_pointer (
        G_OBJECT (tile),
        reinterpret_cast<gpointer *> (&d->folder_preview_tile));
    d->folder_preview_tile = nullptr;
    if (d->folder_preview_active && GTK_IS_WIDGET (tile))
      apply_tile_folder_preview (self, tile, false);
  }
  d->folder_preview_active = false;
}

gboolean
on_main_folder_preview_timeout (gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self == nullptr || self->main_drag == nullptr)
    return G_SOURCE_REMOVE;
  MainDragState *d = self->main_drag;
  d->folder_preview_timer = 0;
  if (!d->active || d->folder_preview_tile == nullptr ||
      !GTK_IS_WIDGET (d->folder_preview_tile)) {
    return G_SOURCE_REMOVE;
  }
  d->folder_preview_active = true;
  apply_tile_folder_preview (self, d->folder_preview_tile, true);
  return G_SOURCE_REMOVE;
}

void
arm_main_folder_preview (WinomeAppGrid *self, GtkWidget *tile)
{
  if (self == nullptr || self->main_drag == nullptr)
    return;
  MainDragState *d = self->main_drag;
  if (d->folder_preview_tile == tile)
    return;
  clear_main_folder_preview (self);
  if (tile != nullptr && GTK_IS_WIDGET (tile)) {
    d->folder_preview_tile = tile;
    d->folder_preview_active = false;
    g_object_add_weak_pointer (
        G_OBJECT (tile),
        reinterpret_cast<gpointer *> (&d->folder_preview_tile));
    d->folder_preview_timer = g_timeout_add (
        kFolderPreviewDelayMs, on_main_folder_preview_timeout, self);
  }
}

void
perform_live_main_drag_move (WinomeAppGrid *self, int target_page,
                             int target_idx)
{
  if (self == nullptr || self->main_drag == nullptr ||
      !self->main_drag->active || target_page < 0) {
    return;
  }
  MainDragState *d = self->main_drag;
  const int ps = std::max (self->current_page_size, 1);
  const int cols = std::max (self->last_grid_cols, 1);
  const double col_pitch = self->last_tile_w + self->last_col_spacing;
  const double row_pitch = self->last_tile_h + self->last_row_spacing;

  // Capture old deterministic cell positions on the visible page for FLIP.
  std::unordered_map<std::string, std::pair<double, double>> old_pos;
  if (GtkWidget *grid = get_active_main_page_grid (self)) {
    int local = 0;
    for (GtkWidget *cell = gtk_widget_get_first_child (grid); cell != nullptr;
         cell = gtk_widget_get_next_sibling (cell), ++local) {
      GtkWidget *tile = unwrap_tile_btn (cell);
      const int r = local / cols;
      const int c = local % cols;
      if (auto *tctx = static_cast<TileActionCtx *> (
              g_object_get_data (G_OBJECT (tile), "winome-tile-action"))) {
        old_pos[make_slot_flip_key (false, tctx->entry.id)] = {c * col_pitch,
                                                               r * row_pitch};
      } else if (auto *fctx = static_cast<FolderTileCtx *> (g_object_get_data (
                     G_OBJECT (tile), "winome-folder-action"))) {
        old_pos[make_slot_flip_key (true, fctx->item.id)] = {c * col_pitch,
                                                             r * row_pitch};
      }
    }
  }

  // Normalize layout to the actual rendered page_size so visual page boundaries
  // match cascading multi-page overflow 1:1 (matching GNOME IconGridLayout).
  app_grid_layout_enforce_page_size (&self->layout, ps);

  int cur_p = -1, cur_i = -1;
  if (!app_grid_layout_find_slot (self->layout, d->is_folder, d->item_id,
                                  &cur_p, &cur_i)) {
    return;
  }
  if (!app_grid_layout_move_slot (&self->layout, cur_p, cur_i, target_page,
                                  target_idx, ps)) {
    return;
  }

  d->layout_mutated = true;
  d->temp_new_page_added = false;
  int new_p = target_page, new_i = 0;
  if (app_grid_layout_find_slot (self->layout, d->is_folder, d->item_id,
                                 &new_p, &new_i)) {
    d->cur_page = new_p;
    d->cur_index = new_i;
  }
  self->page = std::clamp (
      d->cur_page, 0,
      std::max (static_cast<int> (self->layout.pages.size ()) - 1, 0));
  self->resolved_pages = resolve_app_grid_pages (self->layout, self->all_apps,
                                                 get_config ().pinned_apps);

  // Rebuild pages in-place without disturbing the active GtkGestureDrag or ghost.
  rebuild_all_pages (self, true);
  set_edge_hints_dnd (self, true, d->hover_edge);

  // Apply GNOME animateIconPosition staggered FLIP to every moved tile on the
  // visible page, and keep the dragged item hidden via scaleAndFade at its new slot.
  const std::string drag_key = make_slot_flip_key (d->is_folder, d->item_id);
  const int new_cols = std::max (self->last_grid_cols, 1);
  const double new_col_pitch = self->last_tile_w + self->last_col_spacing;
  const double new_row_pitch = self->last_tile_h + self->last_row_spacing;
  int changed_count = 0;
  if (GtkWidget *grid = get_active_main_page_grid (self)) {
    int local = 0;
    for (GtkWidget *cell = gtk_widget_get_first_child (grid); cell != nullptr;
         cell = gtk_widget_get_next_sibling (cell), ++local) {
      GtkWidget *tile = unwrap_tile_btn (cell);
      std::string key;
      if (auto *tctx = static_cast<TileActionCtx *> (
              g_object_get_data (G_OBJECT (tile), "winome-tile-action"))) {
        key = make_slot_flip_key (false, tctx->entry.id);
      } else if (auto *fctx = static_cast<FolderTileCtx *> (g_object_get_data (
                     G_OBJECT (tile), "winome-folder-action"))) {
        key = make_slot_flip_key (true, fctx->item.id);
      } else {
        continue;
      }
      if (key == drag_key) {
        clear_main_src_tile (self);
        d->src_tile = tile;
        g_object_add_weak_pointer (
            G_OBJECT (tile), reinterpret_cast<gpointer *> (&d->src_tile));
        gtk_widget_add_css_class (tile, "dragging");
        set_tile_scale_and_fade (self, tile, false, true, true);
      } else if (WINOME_IS_APP_TILE_SLOT (cell)) {
        auto oit = old_pos.find (key);
        if (oit != old_pos.end ()) {
          const int r = local / new_cols;
          const int c = local % new_cols;
          const double dx = oit->second.first - (c * new_col_pitch);
          const double dy = oit->second.second - (r * new_row_pitch);
          if (std::abs (dx) > 0.5 || std::abs (dy) > 0.5) {
            auto *slot = WINOME_APP_TILE_SLOT (cell);
            slot->nudge_use_flip = true;
            slot->nudge_start_x = dx;
            slot->nudge_start_y = dy;
            slot->nudge_cur_x = dx;
            slot->nudge_cur_y = dy;
            slot->nudge_target_x = 0.0;
            slot->nudge_target_y = 0.0;
            slot->nudge_elapsed_ms = -(changed_count * kIconPositionDelayMs);
            slot->nudge_duration_ms = kIconMoveDurationMs;
            ++changed_count;
          }
        }
      }
    }
  }
  if (changed_count > 0)
    ensure_grid_nudge_tick (self, false);
}

gboolean
on_main_drag_delayed_move (gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self == nullptr || self->main_drag == nullptr)
    return G_SOURCE_REMOVE;
  MainDragState *d = self->main_drag;
  d->delayed_move_timer = 0;
  if (!d->active || d->pending_move_page < 0 || d->pending_move_index < 0)
    return G_SOURCE_REMOVE;
  const int p = d->pending_move_page;
  const int idx = d->pending_move_index;
  d->pending_move_page = -1;
  d->pending_move_index = -1;
  perform_live_main_drag_move (self, p, idx);
  return G_SOURCE_REMOVE;
}

void
cancel_main_drag (WinomeAppGrid *self, bool restore_layout)
{
  if (self == nullptr || self->main_drag == nullptr)
    return;
  MainDragState *d = self->main_drag;
  d->is_touch = false;
  d->lp.cancel_press ();
  cancel_main_drag_delayed_move (self);
  clear_main_folder_preview (self);
  if (d->edge_flip_timer != 0) {
    g_source_remove (d->edge_flip_timer);
    d->edge_flip_timer = 0;
  }
  if (d->handoff_poll_tick_id != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self),
                                     d->handoff_poll_tick_id);
    d->handoff_poll_tick_id = 0;
  }
  const bool should_restore = restore_layout && d->layout_mutated;
  GtkWidget *prev_src = d->src_tile;
  clear_main_drop_tile (self);
  clear_main_src_tile (self);
  if (prev_src != nullptr && GTK_IS_WIDGET (prev_src))
    set_tile_scale_and_fade (self, prev_src, false, false, false);
  if (d->using_dcomp_ghost) {
    dcomp_drag_icon_ghost_hide ();
    d->using_dcomp_ghost = false;
  }
  if (d->ghost != nullptr) {
    GtkWidget *host = d->ghost_host != nullptr ? d->ghost_host : self->drag_layer;
    if (host != nullptr && GTK_IS_FIXED (host) &&
        gtk_widget_get_parent (d->ghost) == host) {
      gtk_fixed_remove (GTK_FIXED (host), d->ghost);
    } else if (gtk_widget_get_parent (d->ghost) != nullptr) {
      gtk_widget_unparent (d->ghost);
    }
    d->ghost = nullptr;
    d->ghost_host = nullptr;
  }
  if (self->drop_indicator != nullptr)
    gtk_widget_set_visible (self->drop_indicator, FALSE);
  set_edge_hints_dnd (self, false, 0);
  remove_temp_trailing_page (self);

  d->pressed = false;
  d->active = false;
  d->layout_mutated = false;
  d->hover_edge = 0;
  d->action = GridDropAction::None;
  d->cur_page = -1;
  d->cur_index = -1;
  d->target_page = -1;
  d->target_index = -1;
  d->target_id.clear ();
  if (self->on_dash_drop != nullptr) {
    self->on_dash_drop (std::string{}, -10000.0, -10000.0, self->root_overlay,
                        false, self->dash_drop_data);
  }
  if (should_restore) {
    self->layout = d->pre_drag_layout;
    self->page = d->pre_drag_page;
    self->resolved_pages = resolve_app_grid_pages (self->layout, self->all_apps,
                                                   get_config ().pinned_apps);
    rebuild_all_pages (self, false);
  }
}

gboolean
on_main_drag_edge_dwell (gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->main_drag == nullptr)
    return G_SOURCE_REMOVE;
  MainDragState *d = self->main_drag;
  if (!d->active || d->hover_edge == 0) {
    d->edge_flip_timer = 0;
    return G_SOURCE_REMOVE;
  }

  cancel_main_drag_delayed_move (self);
  clear_main_folder_preview (self);
  clear_main_drop_tile (self);

  bool flipped = false;
  if (d->hover_edge < 0 && self->page > 0) {
    switch_to_page (self, self->page - 1);
    flipped = true;
  } else if (d->hover_edge > 0) {
    if (self->page + 1 < self->total_pages) {
      switch_to_page (self, self->page + 1);
      flipped = true;
    } else if (!d->temp_new_page_added &&
               self->page < static_cast<int> (self->resolved_pages.size ()) &&
               self->resolved_pages[self->page].size () > 1) {
      // Create a temporary trailing empty page for dropping onto a new page.
      int new_p = self->total_pages;
      GtkWidget *empty_frame = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
      gtk_widget_set_halign (empty_frame, GTK_ALIGN_CENTER);
      gtk_widget_set_valign (empty_frame, GTK_ALIGN_CENTER);
      GtkWidget *empty_grid = gtk_grid_new ();
      gtk_widget_add_css_class (empty_grid, "icon-grid");
      gtk_box_append (GTK_BOX (empty_frame), empty_grid);
      pager_add_page (self->pages_stack, empty_frame);
      self->total_pages = new_p + 1;
      d->temp_new_page_added = true;
      switch_to_page (self, new_p);
      flipped = true;
    }
  }

  // Keep repeating every 500ms while another page exists in the hovered edge
  // direction (matching GNOME appDisplay.js continuous edge-dwell paging).
  const bool can_continue =
      flipped &&
      ((d->hover_edge < 0 && self->page > 0) ||
       (d->hover_edge > 0 &&
        (self->page + 1 < self->total_pages ||
         (!d->temp_new_page_added &&
          self->page < static_cast<int> (self->resolved_pages.size ()) &&
          self->resolved_pages[self->page].size () > 1))));
  set_edge_hints_dnd (self, true, can_continue ? d->hover_edge : 0);
  if (can_continue)
    return G_SOURCE_CONTINUE;

  d->edge_flip_timer = 0;
  return G_SOURCE_REMOVE;
}

bool
is_gesture_touch_input (GtkGesture *gesture)
{
  return winome::is_gesture_touch_input (gesture);
}

gboolean
on_main_drag_long_press_timeout (gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self == nullptr || self->main_drag == nullptr)
    return G_SOURCE_REMOVE;
  MainDragState *d = self->main_drag;
  d->lp.clear_timer_fired ();
  if (!d->pressed || d->active || d->src_tile == nullptr ||
      !GTK_IS_WIDGET (d->src_tile)) {
    return G_SOURCE_REMOVE;
  }
  const gint64 now_us = g_get_monotonic_time ();
  d->lp.on_menu_opened (now_us);
  winome::mark_widget_long_press_suppress (G_OBJECT (d->src_tile), now_us);
  if (d->is_folder)
    show_folder_context_menu (d->src_tile, self, d->item);
  else
    show_tile_context_menu (d->src_tile, self, d->item.app, std::string{});
  return G_SOURCE_REMOVE;
}

void
on_main_drag_begin (GtkGestureDrag *gesture, double start_x,
                    double start_y, gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->main_drag == nullptr || !self->query_lower.empty () ||
      self->folder_window != nullptr || self->root_overlay == nullptr) {
    return;
  }
  cancel_main_drag (self, false);
  const bool touch_input = is_gesture_touch_input (GTK_GESTURE (gesture));

  GtkWidget *grid = get_active_main_page_grid (self);
  if (grid == nullptr)
    return;
  for (GtkWidget *cell = gtk_widget_get_first_child (grid); cell != nullptr;
       cell = gtk_widget_get_next_sibling (cell)) {
    double tx = 0, ty = 0, tw = 0, th = 0;
    if (!widget_bounds_in_ancestor (cell, self->root_overlay, &tx, &ty, &tw,
                                    &th)) {
      continue;
    }
    if (start_x >= tx && start_x <= tx + tw && start_y >= ty &&
        start_y <= ty + th) {
      GtkWidget *tile = unwrap_tile_btn (cell);
      MainDragState *d = self->main_drag;
      if (auto *tctx = static_cast<TileActionCtx *> (
              g_object_get_data (G_OBJECT (tile), "winome-tile-action"))) {
        d->is_folder = false;
        d->item_id = tctx->entry.id;
        d->src_page = tctx->page_idx;
        d->src_index = tctx->slot_idx;
        d->cur_page = tctx->page_idx;
        d->cur_index = tctx->slot_idx;
        d->item = AppGridItem{};
        d->item.kind = AppGridItemKind::App;
        d->item.id = tctx->entry.id;
        d->item.title = tctx->entry.name;
        d->item.app = tctx->entry;
      } else if (auto *fctx = static_cast<FolderTileCtx *> (g_object_get_data (
                     G_OBJECT (tile), "winome-folder-action"))) {
        d->is_folder = true;
        d->item_id = fctx->item.id;
        d->src_page = fctx->page_idx;
        d->src_index = fctx->slot_idx;
        d->cur_page = fctx->page_idx;
        d->cur_index = fctx->slot_idx;
        d->item = fctx->item;
      } else {
        return;
      }
      const bool already_menu_open =
          (self->active_menu != nullptr && self->menu_tile == tile);
      d->pressed = true;
      d->active = false;
      d->is_touch = touch_input;
      d->lp.begin_press (touch_input, already_menu_open);
      d->layout_mutated = false;
      d->start_x = start_x;
      d->start_y = start_y;
      d->grab_off_x = start_x - tx;
      d->grab_off_y = start_y - ty;
      d->cur_x = start_x;
      d->cur_y = start_y;
      d->src_tile = tile;
      g_object_add_weak_pointer (
          G_OBJECT (tile), reinterpret_cast<gpointer *> (&d->src_tile));
      // Unified long-press menu -> drag flow for BOTH mouse and touch:
      // holding still opens the context menu while keeping this drag gesture
      // alive; continuing to drag dismisses the menu and enters tile drag.
      if (!already_menu_open) {
        d->lp.arm_default_timer (on_main_drag_long_press_timeout, self);
      }
      return;
    }
  }

  // Press landed on empty space inside a multi-page App Grid: arm 1:1
  // horizontal page-swipe scrubbing (single-finger touch or drag, #59).
  if (self->total_pages > 1) {
    self->bg_swipe_pressed = true;
    self->bg_swipe_active = false;
    self->bg_swipe_last_x = 0.0;
  }
}

void
on_main_drag_update (GtkGestureDrag *gesture, double offset_x, double offset_y,
                     gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->bg_swipe_pressed &&
      (self->main_drag == nullptr || !self->main_drag->pressed)) {
    const double now_ms =
        static_cast<double> (g_get_monotonic_time ()) / 1000.0;
    if (!self->bg_swipe_active) {
      if (std::hypot (offset_x, offset_y) < kDragStartThresholdPx)
        return;
      if (std::fabs (offset_x) < std::fabs (offset_y)) {
        self->bg_swipe_pressed = false;
        return;
      }
      const double dist =
          std::max (static_cast<double> (self->avail_w) * 0.65, 240.0);
      if (app_grid_swipe_begin (GTK_WIDGET (self), false, dist, now_ms)) {
        self->bg_swipe_active = true;
        gtk_gesture_set_state (GTK_GESTURE (gesture),
                               GTK_EVENT_SEQUENCE_CLAIMED);
        app_grid_swipe_update (GTK_WIDGET (self), -offset_x, now_ms);
        self->bg_swipe_last_x = offset_x;
      } else {
        self->bg_swipe_pressed = false;
      }
      return;
    }
    const double step_dx = offset_x - self->bg_swipe_last_x;
    self->bg_swipe_last_x = offset_x;
    app_grid_swipe_update (GTK_WIDGET (self), -step_dx, now_ms);
    return;
  }
  if (self->main_drag == nullptr || !self->main_drag->pressed)
    return;
  MainDragState *d = self->main_drag;

  if (!d->active) {
    const AppGridTouchIntent intent = classify_app_grid_tile_motion (
        d->is_touch, self->total_pages > 1, d->lp.armed, offset_x,
        offset_y, kDragStartThresholdPx);
    if (intent == AppGridTouchIntent::Pending)
      return;
    if (intent == AppGridTouchIntent::PageSwipe) {
      // Touch moved horizontally before 280ms long-press armed: seamlessly hand
      // off from tile press into 1:1 VBlank horizontal page swiping!
      cancel_main_drag (self, false);
      const double now_ms =
          static_cast<double> (g_get_monotonic_time ()) / 1000.0;
      const double dist =
          std::max (static_cast<double> (self->avail_w) * 0.65, 240.0);
      if (app_grid_swipe_begin (GTK_WIDGET (self), false, dist, now_ms)) {
        self->bg_swipe_pressed = true;
        self->bg_swipe_active = true;
        gtk_gesture_set_state (GTK_GESTURE (gesture),
                               GTK_EVENT_SEQUENCE_CLAIMED);
        app_grid_swipe_update (GTK_WIDGET (self), -offset_x, now_ms);
        self->bg_swipe_last_x = offset_x;
      }
      return;
    }
    if (intent == AppGridTouchIntent::CancelPress) {
      cancel_main_drag (self, false);
      return;
    }
    d->lp.consume_for_drag ();
    d->active = true;
    d->pre_drag_layout = self->layout;
    d->pre_drag_page = self->page;
    d->layout_mutated = false;
    app_grid_close_menu (GTK_WIDGET (self));
    if (gesture != nullptr)
      gtk_gesture_set_state (GTK_GESTURE (gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    if (d->src_tile != nullptr) {
      collapse_tile_label (d->src_tile);
      gtk_widget_add_css_class (d->src_tile, "dragging");
      set_tile_scale_and_fade (self, d->src_tile, false, true, false);
    }

    int icon_sz =
        (self->async != nullptr && self->async->built_icon_size > 0)
            ? self->async->built_icon_size
            : 80;
    GtkWidget *host = self->drag_layer;
    double host_scale = 1.0;
    double gx = d->start_x;
    double gy = d->start_y;
    if (self->drag_root_fixed != nullptr &&
        GTK_IS_FIXED (self->drag_root_fixed) &&
        self->root_overlay != nullptr) {
      graphene_point_t p0 = GRAPHENE_POINT_INIT (0.f, 0.f);
      graphene_point_t p1 = GRAPHENE_POINT_INIT (100.f, 0.f);
      graphene_point_t q0{}, q1{};
      if (gtk_widget_compute_point (self->root_overlay, self->drag_root_fixed,
                                    &p0, &q0) &&
          gtk_widget_compute_point (self->root_overlay, self->drag_root_fixed,
                                    &p1, &q1)) {
        const double dist = std::hypot (q1.x - q0.x, q1.y - q0.y);
        if (dist > 10.0)
          host_scale = dist / 100.0;
      }
      graphene_point_t sp =
          GRAPHENE_POINT_INIT (static_cast<float> (d->start_x),
                               static_cast<float> (d->start_y));
      graphene_point_t dp{};
      if (gtk_widget_compute_point (self->root_overlay, self->drag_root_fixed,
                                    &sp, &dp)) {
        host = self->drag_root_fixed;
        gx = dp.x;
        gy = dp.y;
      }
    }
    const int scaled_icon_sz =
        std::max (36, static_cast<int> (std::lround (icon_sz * host_scale)));
    if (start_dcomp_app_grid_drag_ghost (self, d->item, scaled_icon_sz,
                                         self->root_overlay, d->start_x,
                                         d->start_y)) {
      d->using_dcomp_ghost = true;
      d->ghost = nullptr;
      d->ghost_host = nullptr;
    } else {
      d->using_dcomp_ghost = false;
      d->ghost = build_drag_ghost_widget (self, d->item, scaled_icon_sz,
                                          &d->ghost_size);
      d->ghost_host = host;
      if (host != nullptr && GTK_IS_FIXED (host)) {
        gtk_fixed_put (GTK_FIXED (host), d->ghost, gx - d->ghost_size * 0.5,
                       gy - d->ghost_size * 0.5);
        gtk_widget_insert_before (d->ghost, host, nullptr);
      }
    }
    set_edge_hints_dnd (self, true, 0);
  }

  d->cur_x = d->start_x + offset_x;
  d->cur_y = d->start_y + offset_y;
  if (d->using_dcomp_ghost) {
    move_dcomp_app_grid_drag_ghost (self->root_overlay, d->cur_x, d->cur_y);
  } else if (d->ghost != nullptr) {
    GtkWidget *host = d->ghost_host != nullptr ? d->ghost_host : self->drag_layer;
    if (host != nullptr && GTK_IS_FIXED (host)) {
      double gx = d->cur_x;
      double gy = d->cur_y;
      if (host == self->drag_root_fixed && self->root_overlay != nullptr) {
        graphene_point_t sp =
            GRAPHENE_POINT_INIT (static_cast<float> (d->cur_x),
                                 static_cast<float> (d->cur_y));
        graphene_point_t dp{};
        if (gtk_widget_compute_point (self->root_overlay, host, &sp, &dp)) {
          gx = dp.x;
          gy = dp.y;
        }
      }
      gtk_fixed_move (GTK_FIXED (host), d->ghost, gx - d->ghost_size * 0.5,
                      gy - d->ghost_size * 0.5);
      if (host == self->drag_root_fixed)
        gtk_widget_insert_before (d->ghost, host, nullptr);
    }
  }

  // Edge-dwell page flipping.
  int w = gtk_widget_get_width (self->root_overlay);
  int edge = 0;
  if (d->cur_x < kEdgeHintWidthPx && self->page > 0) {
    edge = -1;
  } else if (d->cur_x > w - kEdgeHintWidthPx) {
    bool can_right =
        (self->page + 1 < self->total_pages) ||
        (!d->temp_new_page_added &&
         self->page < static_cast<int> (self->resolved_pages.size ()) &&
         self->resolved_pages[self->page].size () > 1);
    if (can_right)
      edge = 1;
  }
  if (edge != d->hover_edge) {
    d->hover_edge = edge;
    set_edge_hints_dnd (self, true, edge);
    if (d->edge_flip_timer != 0) {
      g_source_remove (d->edge_flip_timer);
      d->edge_flip_timer = 0;
    }
    if (edge != 0) {
      d->edge_flip_timer =
          g_timeout_add (kEdgeDwellFlipMs, on_main_drag_edge_dwell, self);
    }
  }

  // Check if dragging an app tile down onto the Overview Dash pill below.
  if (!d->is_folder && self->on_dash_drop != nullptr &&
      self->on_dash_drop (d->item_id, d->cur_x, d->cur_y, self->root_overlay,
                          false, self->dash_drop_data)) {
    cancel_main_drag_delayed_move (self);
    clear_main_folder_preview (self);
    clear_main_drop_tile (self);
    d->action = GridDropAction::None;
    return;
  }

  // Hit-test current page tiles matching upstream GNOME iconGrid.js
  // getDropTarget() (20px edge leeways + half-spacing gap extension) and
  // appDisplay.js _maybeMoveItem() (200ms delayed live move + cascade).
  d->action = GridDropAction::None;
  d->target_page = self->page;
  d->target_index = -1;
  d->target_id.clear ();

  GtkWidget *grid = get_active_main_page_grid (self);
  int count_on_page = 0;
  bool hit_self = false;
  GtkWidget *want_folder_drop_tile = nullptr;
  GtkWidget *want_app_preview_tile = nullptr;
  const double half_h = self->last_col_spacing * 0.5 + 2.0;
  const double half_v = self->last_row_spacing * 0.5 + 2.0;

  if (grid != nullptr) {
    for (GtkWidget *cell = gtk_widget_get_first_child (grid); cell != nullptr;
         cell = gtk_widget_get_next_sibling (cell)) {
      ++count_on_page;
      double tx = 0, ty = 0, tw = 0, th = 0;
      if (!widget_bounds_in_ancestor (cell, self->root_overlay, &tx, &ty, &tw,
                                      &th)) {
        continue;
      }

      if (d->cur_x < tx - half_h || d->cur_x > tx + tw + half_h ||
          d->cur_y < ty - half_v || d->cur_y > ty + th + half_v) {
        continue;
      }

      GtkWidget *tile = unwrap_tile_btn (cell);
      bool target_is_folder = false;
      std::string tid;
      int tslot = -1;
      if (auto *tctx = static_cast<TileActionCtx *> (
              g_object_get_data (G_OBJECT (tile), "winome-tile-action"))) {
        target_is_folder = false;
        tid = tctx->entry.id;
        tslot = tctx->slot_idx;
      } else if (auto *fctx = static_cast<FolderTileCtx *> (g_object_get_data (
                     G_OBJECT (tile), "winome-folder-action"))) {
        target_is_folder = true;
        tid = fctx->item.id;
        tslot = fctx->slot_idx;
      } else {
        continue;
      }

      // Hovering over self's own empty slot: cancel pending move & rest.
      if (target_is_folder == d->is_folder && tid == d->item_id) {
        hit_self = true;
        break;
      }

      AppGridDragZone zone = classify_tile_drag_zone_with_leeway (
          d->cur_x - tx, tw, kDividerLeewayPx, d->is_folder);
      if (zone == AppGridDragZone::OnIcon && !d->is_folder) {
        d->action = target_is_folder ? GridDropAction::AddToFolder
                                     : GridDropAction::CreateFolder;
        d->target_id = tid;
        if (target_is_folder)
          want_folder_drop_tile = tile;
        else
          want_app_preview_tile = tile;
      } else {
        d->action = GridDropAction::MoveSlot;
        d->target_page = self->page;
        d->target_index =
            (zone == AppGridDragZone::InsertBefore) ? tslot : (tslot + 1);
      }
      break;
    }
  }

  // Hovering over empty trailing space of current page (or new trailing page).
  if (!hit_self && d->action == GridDropAction::None && edge == 0) {
    if (count_on_page == 0) {
      d->action = GridDropAction::MoveSlot;
      d->target_page = self->page;
      d->target_index = 0;
    } else if (self->page != d->cur_page ||
               d->cur_index != count_on_page - 1) {
      d->action = GridDropAction::MoveSlot;
      d->target_page = self->page;
      d->target_index = count_on_page;
    }
  }

  // Update folder drop highlight (immediate on FolderIcon, 500ms preview on AppIcon).
  if (want_folder_drop_tile != nullptr) {
    clear_main_folder_preview (self);
    set_main_drop_tile (self, want_folder_drop_tile);
  } else if (want_app_preview_tile != nullptr) {
    clear_main_drop_tile (self);
    arm_main_folder_preview (self, want_app_preview_tile);
  } else {
    clear_main_drop_tile (self);
    clear_main_folder_preview (self);
  }

  // Schedule or cancel upstream 200ms DELAYED_MOVE_TIMEOUT live rearrangement.
  if (d->action == GridDropAction::MoveSlot && d->target_index >= 0) {
    const bool is_noop =
        (d->target_page == d->cur_page &&
         (d->target_index == d->cur_index ||
          d->target_index == d->cur_index + 1));
    if (is_noop) {
      cancel_main_drag_delayed_move (self);
    } else if (d->pending_move_page != d->target_page ||
               d->pending_move_index != d->target_index ||
               d->delayed_move_timer == 0) {
      cancel_main_drag_delayed_move (self);
      d->pending_move_page = d->target_page;
      d->pending_move_index = d->target_index;
      d->delayed_move_timer = g_timeout_add (
          kDelayedMoveTimeoutMs, on_main_drag_delayed_move, self);
    }
  } else {
    cancel_main_drag_delayed_move (self);
  }
}

void
on_main_drag_end (GtkGestureDrag *gesture G_GNUC_UNUSED,
                  double offset_x G_GNUC_UNUSED, double offset_y G_GNUC_UNUSED,
                  gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->bg_swipe_pressed || self->bg_swipe_active) {
    const bool was_active = self->bg_swipe_active;
    self->bg_swipe_pressed = false;
    self->bg_swipe_active = false;
    self->bg_swipe_last_x = 0.0;
    if (was_active) {
      const double now_ms =
          static_cast<double> (g_get_monotonic_time ()) / 1000.0;
      app_grid_swipe_end (GTK_WIDGET (self), now_ms, false);
    }
    return;
  }
  if (self->main_drag == nullptr)
    return;
  if (!self->main_drag->active) {
    if (self->main_drag->lp.menu_opened &&
        self->main_drag->src_tile != nullptr &&
        GTK_IS_WIDGET (self->main_drag->src_tile)) {
      winome::mark_widget_long_press_suppress (
          G_OBJECT (self->main_drag->src_tile), g_get_monotonic_time ());
    }
    cancel_main_drag (self, false);
    return;
  }

  MainDragState *d = self->main_drag;
  const GridDropAction action = d->action;
  const bool is_folder = d->is_folder;
  const std::string item_id = d->item_id;
  const std::string target_id = d->target_id;
  const double cur_x = d->cur_x;
  const double cur_y = d->cur_y;
  const int pending_p = d->pending_move_page;
  const int pending_i = d->pending_move_index;
  const bool had_pending_move = (d->delayed_move_timer != 0 && pending_p >= 0 &&
                                 pending_i >= 0);

  bool dropped_on_dash = false;
  if (!is_folder && self->on_dash_drop != nullptr) {
    dropped_on_dash = self->on_dash_drop (item_id, cur_x, cur_y,
                                          self->root_overlay, true,
                                          self->dash_drop_data);
  }

  if (dropped_on_dash) {
    // Restore pre-drag layout before Dash sync so unpinning later remembers
    // the app's original home slot.
    cancel_main_drag (self, true);
    app_grid_sync_pins (GTK_WIDGET (self));
    return;
  }

  if (action == GridDropAction::CreateFolder ||
      action == GridDropAction::AddToFolder) {
    cancel_main_drag (self, false);
    bool changed = false;
    if (action == GridDropAction::CreateFolder) {
      changed = app_grid_layout_create_folder (
          &self->layout, item_id, target_id,
          resolve_default_folder_name (self, item_id, target_id), nullptr);
    } else {
      changed =
          app_grid_layout_add_to_folder (&self->layout, item_id, target_id);
    }
    if (changed)
      commit_layout_and_rebuild (self, false);
    return;
  }

  // Upstream appDisplay.js acceptDrop(): if user dropped before the 200ms
  // DELAYED_MOVE_TIMEOUT fired, execute the pending move immediately!
  if (had_pending_move) {
    cancel_main_drag_delayed_move (self);
    perform_live_main_drag_move (self, pending_p, pending_i);
  }

  const bool mutated = d->layout_mutated;
  cancel_main_drag (self, false);
  if (mutated) {
    save_app_grid_layout (self->layout);
    self->seen_disk_gen = app_grid_layout_saved_generation ();
    self->last_synced_pins = get_config ().pinned_apps;
    ++self->layout_version;
    if (self->async != nullptr)
      self->async->built_layout_version = self->layout_version;
  }
}

void
on_main_drag_cancel (GtkGesture *gesture G_GNUC_UNUSED,
                     GdkEventSequence *seq G_GNUC_UNUSED, gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self->bg_swipe_pressed || self->bg_swipe_active) {
    const bool was_active = self->bg_swipe_active;
    self->bg_swipe_pressed = false;
    self->bg_swipe_active = false;
    self->bg_swipe_last_x = 0.0;
    if (was_active) {
      const double now_ms =
          static_cast<double> (g_get_monotonic_time ()) / 1000.0;
      app_grid_swipe_end (GTK_WIDGET (self), now_ms, true);
    }
  }
  cancel_main_drag (self, true);
}

bool
update_tile_dots_in_grid (GtkWidget *grid,
                          const std::vector<RunningWindow> &running_windows)
{
  if (grid == nullptr)
    return false;
  if (GTK_IS_BOX (grid)) {
    GtkWidget *inner = gtk_widget_get_first_child (grid);
    if (inner != nullptr)
      grid = inner;
  }
  bool any_changed = false;
  for (GtkWidget *cell = gtk_widget_get_first_child (grid); cell != nullptr;
       cell = gtk_widget_get_next_sibling (cell)) {
    GtkWidget *tile = unwrap_tile_btn (cell);
    auto *dot = GTK_WIDGET (
        g_object_get_data (G_OBJECT (tile), "winome-running-dot"));
    if (dot == nullptr)
      continue;
    if (auto *ctx = static_cast<TileActionCtx *> (
            g_object_get_data (G_OBJECT (tile), "winome-tile-action"))) {
      bool running = !match_entry_running_windows (ctx->entry, running_windows)
                          .empty ();
      if (gtk_widget_get_visible (dot) != (running ? TRUE : FALSE)) {
        gtk_widget_set_visible (dot, running);
        any_changed = true;
      }
    } else if (auto *fctx = static_cast<FolderTileCtx *> (
                   g_object_get_data (G_OBJECT (tile), "winome-folder-action"))) {
      bool any_running = false;
      for (const AppEntry &child : fctx->item.children) {
        if (!match_entry_running_windows (child, running_windows).empty ()) {
          any_running = true;
          break;
        }
      }
      if (gtk_widget_get_visible (dot) != (any_running ? TRUE : FALSE)) {
        gtk_widget_set_visible (dot, any_running);
        any_changed = true;
      }
    }
  }
  return any_changed;
}

void
update_running_dots_in_place (WinomeAppGrid *self)
{
  if (self == nullptr || self->pages_stack == nullptr)
    return;
  self->running_windows = app_index_enumerate_running_windows ();
  bool changed = false;
  for (GtkWidget *page_w = gtk_widget_get_first_child (self->pages_stack);
       page_w != nullptr; page_w = gtk_widget_get_next_sibling (page_w)) {
    if (update_tile_dots_in_grid (page_w, self->running_windows))
      changed = true;
  }
  if (self->folder_pages_stack != nullptr) {
    for (GtkWidget *fp = gtk_widget_get_first_child (self->folder_pages_stack);
         fp != nullptr; fp = gtk_widget_get_next_sibling (fp)) {
      if (update_tile_dots_in_grid (fp, self->running_windows))
        changed = true;
    }
  }
  if (changed)
    ++self->visual_version;
}

void
sync_layout_with_index (WinomeAppGrid *self, int page_size)
{
  if (self == nullptr)
    return;
  // Never let a compact secondary/portrait/prewarm viewport (e.g. 4x3=12)
  // truncate the persistent 6x4=24 logical page layout (#55).
  constexpr int kCanonicalLayoutPageSize = 24;
  const int eff_ps = std::max (page_size, kCanonicalLayoutPageSize);
  if (self->all_apps.empty ()) {
    self->resolved_pages.clear ();
    return;
  }

  const std::vector<std::string> pinned = get_config ().pinned_apps;
  const uint64_t disk_gen = app_grid_layout_saved_generation ();
  if (!self->layout_loaded || self->seen_disk_gen != disk_gen) {
    AppGridLayout disk_layout;
    if (load_app_grid_layout (&disk_layout)) {
      self->layout = std::move (disk_layout);
      self->layout_loaded = true;
      if (reconcile_app_grid_layout (&self->layout, self->all_apps, eff_ps,
                                     pinned)) {
        save_app_grid_layout (self->layout);
      }
      self->seen_disk_gen = app_grid_layout_saved_generation ();
    } else {
      self->layout = seed_app_grid_layout (self->all_apps, self->pinned_layout,
                                           eff_ps, pinned);
      self->layout_loaded = true;
      save_app_grid_layout (self->layout);
      self->seen_disk_gen = app_grid_layout_saved_generation ();
    }
  } else {
    if (reconcile_app_grid_layout (&self->layout, self->all_apps, eff_ps,
                                   pinned)) {
      save_app_grid_layout (self->layout);
      self->seen_disk_gen = app_grid_layout_saved_generation ();
    }
  }
  self->last_synced_pins = pinned;
  self->resolved_pages =
      resolve_app_grid_pages (self->layout, self->all_apps, pinned);
}

void
commit_layout_and_rebuild (WinomeAppGrid *self, bool reopen_folder,
                           const std::string &folder_id, int folder_page)
{
  if (self == nullptr)
    return;
  const std::vector<std::string> pinned = get_config ().pinned_apps;
  save_app_grid_layout (self->layout);
  self->seen_disk_gen = app_grid_layout_saved_generation ();
  self->last_synced_pins = pinned;
  ++self->layout_version;
  self->resolved_pages =
      resolve_app_grid_pages (self->layout, self->all_apps, pinned);

  AppGridItem reopen_item;
  bool found_reopen = false;
  if (reopen_folder && !folder_id.empty ()) {
    for (const auto &pg : self->resolved_pages) {
      for (const AppGridItem &it : pg) {
        if (it.kind == AppGridItemKind::Folder && it.id == folder_id) {
          reopen_item = it;
          found_reopen = true;
          break;
        }
      }
      if (found_reopen)
        break;
    }
  }

  close_folder_dialog (self, true);
  rebuild_all_pages (self, false);

  if (found_reopen)
    open_folder_dialog (self, reopen_item, false, folder_page);
}

void
rebuild_all_pages (WinomeAppGrid *self, bool preserve_drag)
{
  if (!preserve_drag)
    cancel_main_drag (self, false);
  if (self->async != nullptr) {
    uint64_t next_gen = ++self->async->icon_gen;
    self->async->shared_gen->store (next_gen, std::memory_order_release);
    self->async->pending_jobs.clear ();
    clear_icon_targets (self->async);
  }

  app_grid_close_menu (GTK_WIDGET (self));
  if (self->folder_window == nullptr && self->closing_folder_window == nullptr &&
      self->content_box != nullptr) {
    gtk_widget_set_opacity (self->content_box, 1.0);
    gtk_widget_set_can_target (self->content_box, TRUE);
  }
  if (self->page_swipe != nullptr)
    self->page_swipe->reset ();
  self->bg_swipe_pressed = false;
  self->bg_swipe_active = false;
  pager_clear (self->pages_stack);
  clear_box_children (self->indicators_box);
  self->page_dots.clear ();

  self->running_windows = app_index_enumerate_running_windows ();

  AppGridDimensions dim =
      compute_app_grid_dimensions (self->avail_w, self->avail_h);
  self->current_page_size = dim.page_size;
  int scale = std::max (gtk_widget_get_scale_factor (GTK_WIDGET (self)), 1);
  int load_px = std::clamp (dim.icon_size * std::max (scale, 2), 96, 256);
  if (self->async != nullptr)
    self->async->built_load_px = load_px;

  const bool is_search = !self->query_lower.empty ();
  std::vector<std::vector<AppGridItem>> render_pages;
  if (is_search) {
    int tp = compute_app_grid_page_count (
        static_cast<int> (self->search_items.size ()), dim.page_size);
    if (!self->search_items.empty ()) {
      render_pages.reserve (tp);
      for (int p = 0; p < tp; ++p) {
        AppGridSlice sl = compute_app_grid_slice (
            static_cast<int> (self->search_items.size ()), p, dim.page_size);
        std::vector<AppGridItem> pg (self->search_items.begin () + sl.begin,
                                     self->search_items.begin () + sl.end);
        render_pages.push_back (std::move (pg));
      }
    }
  } else {
    // View-only pagination (#55): when a compact/high-DPI/prewarm viewport has
    // fewer slots than the persistent 6x4 logical page, paginate a temporary
    // view copy so self->layout (and app-grid-layout.json) is NEVER truncated
    // in place.
    AppGridLayout view_layout = self->layout;
    if (app_grid_layout_enforce_page_size (&view_layout, dim.page_size)) {
      render_pages = resolve_app_grid_pages (
          view_layout, self->all_apps, get_config ().pinned_apps);
    } else {
      render_pages = self->resolved_pages;
    }
  }

  bool empty = render_pages.empty ();
  self->total_pages = empty ? 1 : static_cast<int> (render_pages.size ());
  self->page = std::clamp (self->page, 0, self->total_pages - 1);

  gtk_widget_set_visible (self->empty_label, empty);
  gtk_widget_set_visible (self->pages_stack, !empty);

  // Build page indicators BEFORE measuring scroll_h so the grid subtracts the
  // exact live PageIndicators height (matching GNOME BaseAppView._box).
  int measured_indicators_h = 0;
  if (self->total_pages > 1) {
    int dot_size = 10;
    if (StEngine *e = StEngine::get ()) {
      StEngine::Node ind (*e, nullptr, "", "page-indicator", "");
      StEngine::Node icon (*e, &ind, "", "page-indicator-icon", "");
      double v = 0.0;
      if (icon.lookup_length ("width", &v) && v > 0.0)
        dot_size = (int)(v + 0.5);
    }
    for (int p = 0; p < self->total_pages; ++p) {
      GtkWidget *dot_btn = gtk_button_new ();
      gtk_widget_set_name (dot_btn, "winome-page-dot");
      gtk_widget_add_css_class (dot_btn, "page-indicator");
      gtk_widget_set_focus_on_click (dot_btn, FALSE);
      GtkWidget *dot = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
      gtk_widget_add_css_class (dot, "page-indicator-icon");
      gtk_widget_set_size_request (dot, dot_size, dot_size);
      gtk_button_set_child (GTK_BUTTON (dot_btn), dot);

      auto *dctx = new PageDotCtx{self, p};
      g_object_set_data_full (
          G_OBJECT (dot_btn), "winome-dot-ctx", dctx,
          [] (gpointer ptr) { delete static_cast<PageDotCtx *> (ptr); });
      g_signal_connect (dot_btn, "clicked", G_CALLBACK (on_page_dot_clicked),
                        dctx);
      gtk_box_append (GTK_BOX (self->indicators_box), dot_btn);
      self->page_dots.push_back (dot_btn);
    }
    gtk_widget_set_visible (self->indicators_box, TRUE);
    int ind_min = 0, ind_nat = 0;
    gtk_widget_measure (self->indicators_box, GTK_ORIENTATION_VERTICAL, -1,
                        &ind_min, &ind_nat, nullptr, nullptr);
    const int ind_margins =
        gtk_widget_get_margin_top (self->indicators_box) +
        gtk_widget_get_margin_bottom (self->indicators_box);
    measured_indicators_h = std::max ({ind_min, ind_nat, 16}) + ind_margins;
  } else {
    gtk_widget_set_visible (self->indicators_box, FALSE);
  }

  if (empty) {
    gtk_label_set_text (GTK_LABEL (self->empty_label),
                        tr ("No results.", "未找到匹配的应用"));
  } else {
    int base_col_gap = 12;
    int base_row_gap = 12;
    int max_col_gap = 36;
    int max_row_gap = 36;
    int page_pad_top = 24;
    int page_pad_bottom = 24;
    int page_pad_left = 18;
    int page_pad_right = 18;
    int tile_pad_v = 24;
    if (StEngine *e = StEngine::get ()) {
      StEngine::Node grid_node (*e, nullptr, "", "icon-grid", "");
      double v = 0.0;
      if (grid_node.lookup_length ("column-spacing", &v) && v > 0.0)
        base_col_gap = (int)(v + 0.5);
      if (grid_node.lookup_length ("row-spacing", &v) && v > 0.0)
        base_row_gap = (int)(v + 0.5);
      if (grid_node.lookup_length ("max-column-spacing", &v) && v > 0.0)
        max_col_gap = (int)(v + 0.5);
      if (grid_node.lookup_length ("max-row-spacing", &v) && v > 0.0)
        max_row_gap = (int)(v + 0.5);
      if (grid_node.lookup_length ("page-padding-top", &v) && v >= 0.0)
        page_pad_top = (int)(v + 0.5);
      if (grid_node.lookup_length ("page-padding-bottom", &v) && v >= 0.0)
        page_pad_bottom = (int)(v + 0.5);
      if (grid_node.lookup_length ("page-padding-left", &v) && v >= 0.0)
        page_pad_left = (int)(v + 0.5);
      if (grid_node.lookup_length ("page-padding-right", &v) && v >= 0.0)
        page_pad_right = (int)(v + 0.5);

      StEngine::Node tile_node (*e, nullptr, "", "overview-tile", "");
      double pt = 0.0;
      if (tile_node.lookup_length ("padding", &pt) && pt > 0.0)
        tile_pad_v = (int)(pt * 2.0 + 0.5);
    }

    int prev_w = 0;
    int next_w = 0;
    if (self->prev_btn != nullptr) {
      int prev_min = 0, prev_nat = 0;
      gtk_widget_set_visible (self->prev_btn, TRUE);
      gtk_widget_measure (self->prev_btn, GTK_ORIENTATION_HORIZONTAL, -1,
                          &prev_min, &prev_nat, nullptr, nullptr);
      prev_w = std::max (prev_min, prev_nat);
    }
    if (self->next_btn != nullptr) {
      int next_min = 0, next_nat = 0;
      gtk_widget_set_visible (self->next_btn, TRUE);
      gtk_widget_measure (self->next_btn, GTK_ORIENTATION_HORIZONTAL, -1,
                          &next_min, &next_nat, nullptr, nullptr);
      next_w = std::max (next_min, next_nat);
    }
    // Match upstream BaseAppViewGridLayout._getIndicatorsWidth() on wide
    // desktop viewports (PAGE_PREVIEW_RATIO = 0.20 -> 10% per side), while
    // keeping compact side bands on portrait / narrow viewports so tiles and
    // icons use the horizontal space instead of wasting wide empty borders.
    const bool wide_landscape =
        (self->avail_w >= 1360 && self->avail_w * 5 >= self->avail_h * 8);
    const int ideal_ind_w =
        wide_landscape ? (self->avail_w / 10)
                       : std::clamp (self->avail_w / 16, 44, 72);
    const int indicators_w =
        std::max ({ideal_ind_w, prev_w, next_w, 44});
    if (self->prev_slot != nullptr)
      gtk_widget_set_size_request (self->prev_slot, indicators_w, -1);
    if (self->next_slot != nullptr)
      gtk_widget_set_size_request (self->next_slot, indicators_w, -1);

    // Match upstream BaseAppView + IconGridLayout._findBestIconSize()
    // (appDisplay.js:587-613, iconGrid.js:360-400, 572-647):
    // 1. Reserve actual PageIndicators height at the bottom so scroll viewport
    //    (body_row) receives the remaining height.
    // 2. Measure actual 1-line label height so resting tile height NEVER
    //    exceeds tile_h (eliminating resting overflow & bottom clipping).
    // 3. Step icon_size down along the ladder whenever rows * tile_h +
    //    row_spacing * (rows - 1) + page-padding-top/bottom exceeds scroll_h.
    int label_spacing = lookup_icon_label_spacing ();
    int lbl_line_h = 20;
    {
      GtkWidget *probe = gtk_label_new ("Ag");
      gtk_label_set_lines (GTK_LABEL (probe), 1);
      gtk_label_set_ellipsize (GTK_LABEL (probe), PANGO_ELLIPSIZE_END);
      int pm = 0, pn = 0;
      gtk_widget_measure (probe, GTK_ORIENTATION_VERTICAL, -1, &pm, &pn,
                          nullptr, nullptr);
      g_object_ref_sink (probe);
      g_object_unref (probe);
      lbl_line_h = std::max ({pm, pn, 18});
    }
    const int tile_chrome_h = tile_pad_v + label_spacing + lbl_line_h + 2;

    const int indicators_h = measured_indicators_h;
    const int scroll_h = std::max (self->avail_h - indicators_h, 140);
    // Keep upstream 24px page-padding-top/bottom on desktop viewports; scale
    // gently on ultra-compact / HiDPI viewports so the grid always fits.
    if (scroll_h < 360) {
      const int max_pad = std::max (scroll_h / 16, 6);
      page_pad_top = std::min (page_pad_top, max_pad);
      page_pad_bottom = std::min (page_pad_bottom, max_pad);
    }

    const int reserve_w = 2 * indicators_w + page_pad_left + page_pad_right;
    const int inner_w = std::max (self->avail_w - reserve_w, 240);
    const int inner_h =
        std::max (scroll_h - page_pad_top - page_pad_bottom, 120);

    // Step icon_size down strictly like IconGridLayout._findBestIconSize() so
    // every square tile fits comfortably inside (inner_w x inner_h) without
    // ever squeezing a tile smaller than its resting icon + label + padding.
    constexpr int kIconLadder[] = {96, 80, 72, 64, 56, 48, 40, 32, 24, 16};
    int chosen_icon = 16;
    int chosen_tile = 16 + tile_chrome_h;
    int eff_row_gap = base_row_gap;
    int eff_col_gap = base_col_gap;
    bool fitted = false;
    for (int sz : kIconLadder) {
      if (sz > dim.icon_size)
        continue;
      const int req_tile = sz + tile_chrome_h;
      const int used_w = req_tile * dim.cols + (dim.cols - 1) * base_col_gap;
      const int used_h = req_tile * dim.rows + (dim.rows - 1) * base_row_gap;
      if (used_w <= inner_w && used_h <= inner_h) {
        chosen_icon = sz;
        chosen_tile = req_tile;
        fitted = true;
        break;
      }
    }
    if (!fitted) {
      // Ultra-compact fallback: tighten gaps before shrinking tile below chrome.
      eff_row_gap = std::min (base_row_gap, 8);
      eff_col_gap = std::min (base_col_gap, 8);
      int fit_w = (inner_w - (dim.cols - 1) * eff_col_gap) / dim.cols;
      int fit_h = (inner_h - (dim.rows - 1) * eff_row_gap) / dim.rows;
      chosen_tile = std::max (std::min (fit_w, fit_h), 56);
      chosen_icon = std::clamp (chosen_tile - tile_chrome_h, 16, dim.icon_size);
    }

    int icon_size = chosen_icon;
    int tile_size = std::clamp (chosen_tile, 56, 168);
    int tile_w = tile_size;
    int tile_h = tile_size;
    if (icon_size != dim.icon_size) {
      load_px = std::clamp (icon_size * std::max (scale, 2), 96, 256);
      if (self->async != nullptr)
        self->async->built_load_px = load_px;
    }
    if (self->async != nullptr) {
      self->async->built_tile_size = tile_size;
      self->async->built_icon_size = icon_size;
    }

    // Match IconGridLayout._calculateSpacing (iconGrid.js:572-647):
    // expand spacing up to max-column-spacing (36px) / max-row-spacing (36px),
    // and center any remaining slack evenly around the page frame.
    int col_spacing =
        dim.cols > 1
            ? std::clamp ((inner_w - dim.cols * tile_w) / (dim.cols - 1),
                          eff_col_gap, std::max (eff_col_gap, max_col_gap))
            : eff_col_gap;
    int row_spacing =
        dim.rows > 1
            ? std::clamp ((inner_h - dim.rows * tile_h) / (dim.rows - 1),
                          eff_row_gap, std::max (eff_row_gap, max_row_gap))
            : eff_row_gap;
    // Never let grid_full_h + page_pad_top + page_pad_bottom exceed scroll_h
    // even on ultra-compact viewports.
    if (dim.rows > 1 &&
        dim.rows * tile_h + (dim.rows - 1) * row_spacing > inner_h) {
      row_spacing = std::max ((inner_h - dim.rows * tile_h) / (dim.rows - 1), 4);
    }
    const int grid_full_w =
        dim.cols * tile_w + std::max (0, dim.cols - 1) * col_spacing;
    const int grid_full_h =
        dim.rows * tile_h + std::max (0, dim.rows - 1) * row_spacing;
    self->last_grid_cols = dim.cols;
    self->last_grid_rows = dim.rows;
    self->last_tile_w = tile_w;
    self->last_tile_h = tile_h;
    self->last_col_spacing = col_spacing;
    self->last_row_spacing = row_spacing;
    // Actual vertical clearance below the bottom row inside body_row (strictly
    // above PageIndicators and WinomeAppGrid's GTK_OVERFLOW_HIDDEN clip edge).
    const int bottom_slack =
        std::max ((scroll_h - grid_full_h) / 2, page_pad_bottom);
    const int last_row_max_down = std::max (bottom_slack - 2, 0);
    const int last_row_max_up = std::max (grid_full_h - tile_h, 0);

    for (int p = 0; p < self->total_pages; ++p) {
      const auto &pg_items = render_pages[p];
      GtkWidget *page_frame = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
      gtk_widget_set_size_request (page_frame, grid_full_w, grid_full_h);
      gtk_widget_set_margin_top (page_frame, page_pad_top);
      gtk_widget_set_margin_bottom (page_frame, page_pad_bottom);
      gtk_widget_set_halign (page_frame, GTK_ALIGN_CENTER);
      gtk_widget_set_valign (page_frame, GTK_ALIGN_CENTER);

      GtkWidget *page_grid = gtk_grid_new ();
      gtk_widget_add_css_class (page_grid, "icon-grid");
      gtk_grid_set_column_spacing (GTK_GRID (page_grid), col_spacing);
      gtk_grid_set_row_spacing (GTK_GRID (page_grid), row_spacing);
      gtk_grid_set_column_homogeneous (GTK_GRID (page_grid), TRUE);
      gtk_grid_set_row_homogeneous (GTK_GRID (page_grid), TRUE);
      gtk_widget_set_halign (page_grid, GTK_ALIGN_START);
      gtk_widget_set_valign (page_grid, GTK_ALIGN_START);

      for (int idx = 0; idx < static_cast<int> (pg_items.size ()); ++idx) {
        int r = idx / dim.cols;
        int c = idx % dim.cols;
        const AppGridItem &item = pg_items[idx];
        GtkWidget *tile = nullptr;
        if (item.kind == AppGridItemKind::Folder) {
          bool any_running = false;
          for (const AppEntry &child : item.children) {
            if (!match_entry_running_windows (child, self->running_windows)
                     .empty ()) {
              any_running = true;
              break;
            }
          }
          tile = build_folder_tile (self, item, icon_size, load_px, p, idx,
                                    tile_w, tile_h, label_spacing, any_running);
        } else {
          bool running =
              !match_entry_running_windows (item.app, self->running_windows)
                   .empty ();
          tile = build_app_tile (self, item.app, icon_size, load_px, p, idx,
                                 tile_w, tile_h, label_spacing, running);
        }
        if (r == dim.rows - 1) {
          winome_app_tile_slot_set_overflow_limits (tile, last_row_max_down,
                                                    last_row_max_up);
        }
        gtk_grid_attach (GTK_GRID (page_grid), tile, c, r, 1, 1);
      }

      gtk_box_append (GTK_BOX (page_frame), page_grid);
      pager_add_page (self->pages_stack, page_frame);
    }

    pager_set_pos_immediate (self->pages_stack, static_cast<double> (self->page));
  }

  update_page_controls (self);
  ++self->visual_version;
  if (self->async != nullptr) {
    self->async->built_valid = true;
    self->async->built_query = self->query_lower;
    self->async->built_avail_w = self->avail_w;
    self->async->built_avail_h = self->avail_h;
    self->async->built_scale = scale;
    self->async->built_revision = app_index_revision ();
    self->async->built_layout_version = self->layout_version;
  }
  maybe_start_icon_worker (self);
}

void
winome_app_grid_dispose (GObject *object)
{
  WinomeAppGrid *self = WINOME_APP_GRID (object);
  app_grid_external_drag_cancel (GTK_WIDGET (self));
  cancel_main_drag (self);
  cancel_folder_drag (self);
  if (self->async != nullptr) {
    self->async->alive->store (false, std::memory_order_release);
    uint64_t next_gen = ++self->async->icon_gen;
    self->async->shared_gen->store (next_gen, std::memory_order_release);
    self->async->pending_jobs.clear ();
    clear_icon_targets (self->async);
  }
  if (self->main_nudge_tick_id != 0) {
    gtk_widget_remove_tick_callback (GTK_WIDGET (self),
                                     self->main_nudge_tick_id);
    self->main_nudge_tick_id = 0;
  }
  clear_folder_src_tile_weak (self, true);
  if (self->refresh_timer != 0) {
    g_source_remove (self->refresh_timer);
    self->refresh_timer = 0;
  }
  app_grid_close_menu (GTK_WIDGET (self));
  close_folder_dialog (self, true);
  finish_closing_folder_immediately (self);
  clear_menu_tile_highlight (self);
  if (self->drag_root_fixed != nullptr) {
    g_object_remove_weak_pointer (
        G_OBJECT (self->drag_root_fixed),
        reinterpret_cast<gpointer *> (&self->drag_root_fixed));
    self->drag_root_fixed = nullptr;
  }
  self->page_dots.clear ();
  G_OBJECT_CLASS (winome_app_grid_parent_class)->dispose (object);
}

void
winome_app_grid_finalize (GObject *object)
{
  WinomeAppGrid *self = WINOME_APP_GRID (object);
  using StringT = std::string;
  using AppVecT = std::vector<AppEntry>;
  using PinnedVecT = std::vector<StartMenuPinnedItem>;
  using LayoutT = AppGridLayout;
  using PagesVecT = std::vector<std::vector<AppGridItem>>;
  using GridItemVecT = std::vector<AppGridItem>;
  using RunVecT = std::vector<RunningWindow>;
  using DotVecT = std::vector<GtkWidget *>;
  using StrVecT = std::vector<std::string>;

  delete self->folder_page_swipe;
  self->folder_page_swipe = nullptr;
  delete self->page_swipe;
  self->page_swipe = nullptr;
  delete self->folder_show_pipeline;
  self->folder_show_pipeline = nullptr;
  delete self->folder_drag;
  self->folder_drag = nullptr;
  delete self->main_drag;
  self->main_drag = nullptr;
  delete self->async;
  self->async = nullptr;
  self->ext_drop_target_id.~StringT ();
  self->last_synced_pins.~StrVecT ();
  self->folder_page_dots.~DotVecT ();
  self->open_folder_id.~StringT ();
  self->page_dots.~DotVecT ();
  self->running_windows.~RunVecT ();
  self->search_items.~GridItemVecT ();
  self->resolved_pages.~PagesVecT ();
  self->layout.~LayoutT ();
  self->pinned_layout.~PinnedVecT ();
  self->all_apps.~AppVecT ();
  self->query_lower.~StringT ();
  G_OBJECT_CLASS (winome_app_grid_parent_class)->finalize (object);
}

void
winome_app_grid_init (WinomeAppGrid *self)
{
  new (&self->query_lower) std::string ();
  new (&self->all_apps) std::vector<AppEntry> ();
  new (&self->pinned_layout) std::vector<StartMenuPinnedItem> ();
  new (&self->layout) AppGridLayout ();
  new (&self->last_synced_pins) std::vector<std::string> ();
  new (&self->ext_drop_target_id) std::string ();
  new (&self->resolved_pages) std::vector<std::vector<AppGridItem>> ();
  new (&self->search_items) std::vector<AppGridItem> ();
  new (&self->running_windows) std::vector<RunningWindow> ();
  new (&self->page_dots) std::vector<GtkWidget *> ();
  new (&self->open_folder_id) std::string ();
  new (&self->folder_page_dots) std::vector<GtkWidget *> ();
  self->async = new AppGridAsyncState ();
  self->main_drag = new MainDragState ();
  self->folder_drag = new FolderDragState ();
  self->folder_show_pipeline = new ShellOverlayShowPipeline ();
  self->page_swipe = new SwipeTrackerEngine ();
  self->folder_page_swipe = new SwipeTrackerEngine ();

  self->total_pages = 1;
  self->avail_w = 1000;
  self->avail_h = 560;
  self->current_page_size = 24;
  self->layout_version = 1;
  self->last_scroll_us = 0;
  self->scroll_accum = 0.0;
  self->folder_last_scroll_us = 0;
  self->folder_scroll_accum = 0.0;
  self->transition_opacity = 1.0;
  self->visual_version = 1;

  gtk_orientable_set_orientation (GTK_ORIENTABLE (self),
                                  GTK_ORIENTATION_VERTICAL);
  gtk_box_set_spacing (GTK_BOX (self), 0);
  gtk_widget_set_halign (GTK_WIDGET (self), GTK_ALIGN_FILL);
  gtk_widget_set_valign (GTK_WIDGET (self), GTK_ALIGN_FILL);
  gtk_widget_set_overflow (GTK_WIDGET (self), GTK_OVERFLOW_VISIBLE);

  self->root_overlay = gtk_overlay_new ();
  gtk_widget_set_hexpand (self->root_overlay, TRUE);
  gtk_widget_set_vexpand (self->root_overlay, TRUE);

  // Match upstream BaseAppView._box (appDisplay.js:606-613):
  // vertical box filling the App Grid band with scrollContainer (body_row)
  // expanding to take all space above bottom-pinned PageIndicators.
  self->content_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_hexpand (self->content_box, TRUE);
  gtk_widget_set_vexpand (self->content_box, TRUE);
  gtk_widget_set_halign (self->content_box, GTK_ALIGN_FILL);
  gtk_widget_set_valign (self->content_box, GTK_ALIGN_FILL);

  int arrow_size = 24;
  if (StEngine *e = StEngine::get ()) {
    StEngine::Node arrow (*e, nullptr, "", "page-navigation-arrow", "");
    double v = 0.0;
    if (arrow.lookup_length ("width", &v) && v > 0.0)
      arrow_size = (int)(v + 0.5);
  }

  self->body_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_hexpand (self->body_row, TRUE);
  gtk_widget_set_vexpand (self->body_row, TRUE);
  gtk_widget_set_halign (self->body_row, GTK_ALIGN_FILL);
  gtk_widget_set_valign (self->body_row, GTK_ALIGN_FILL);

  self->prev_slot = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_halign (self->prev_slot, GTK_ALIGN_START);
  gtk_widget_set_valign (self->prev_slot, GTK_ALIGN_FILL);

  self->prev_btn = gtk_button_new ();
  gtk_widget_set_name (self->prev_btn, "winome-app-nav-arrow");
  gtk_widget_add_css_class (self->prev_btn, "page-navigation-arrow");
  gtk_widget_set_focus_on_click (self->prev_btn, FALSE);
  gtk_widget_set_hexpand (self->prev_btn, TRUE);
  gtk_widget_set_halign (self->prev_btn, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (self->prev_btn, GTK_ALIGN_CENTER);
  GtkWidget *prev_img =
      gtk_image_new_from_icon_name ("carousel-arrow-previous-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (prev_img), arrow_size);
  gtk_button_set_child (GTK_BUTTON (self->prev_btn), prev_img);
  g_signal_connect (self->prev_btn, "clicked", G_CALLBACK (on_prev_clicked),
                    self);
  {
    GtkEventController *pm = gtk_event_controller_motion_new ();
    g_signal_connect (
        pm, "enter",
        G_CALLBACK (+[] (GtkEventControllerMotion *, double, double,
                         gpointer ud) {
          auto *s = WINOME_APP_GRID (ud);
          if (s->page > 0)
            pager_set_peek_nudge (s->pages_stack, -0.035);
        }),
        self);
    g_signal_connect (
        pm, "leave",
        G_CALLBACK (+[] (GtkEventControllerMotion *, gpointer ud) {
          pager_set_peek_nudge (WINOME_APP_GRID (ud)->pages_stack, 0.0);
        }),
        self);
    gtk_widget_add_controller (self->prev_btn, pm);
  }
  gtk_box_append (GTK_BOX (self->prev_slot), self->prev_btn);
  gtk_box_append (GTK_BOX (self->body_row), self->prev_slot);

  self->center_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_halign (self->center_box, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (self->center_box, GTK_ALIGN_CENTER);
  gtk_widget_set_hexpand (self->center_box, TRUE);
  gtk_widget_set_vexpand (self->center_box, TRUE);

  self->pages_stack = winome_app_grid_pager_new ();
  // Match upstream GNOME Shell (clipToView = true at rest): do not leave
  // half-clipped adjacent page tiles peeking out of the right/left viewport
  // edge when settled; adjacent pages still appear smoothly during swipes.
  pager_set_edge_peek_enabled (self->pages_stack, false);
  gtk_widget_set_halign (self->pages_stack, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (self->pages_stack, GTK_ALIGN_CENTER);
  gtk_box_append (GTK_BOX (self->center_box), self->pages_stack);

  self->empty_label = gtk_label_new ("");
  gtk_widget_add_css_class (self->empty_label, "search-statustext");
  gtk_widget_set_halign (self->empty_label, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (self->empty_label, GTK_ALIGN_CENTER);
  gtk_widget_set_visible (self->empty_label, FALSE);
  gtk_box_append (GTK_BOX (self->center_box), self->empty_label);

  gtk_box_append (GTK_BOX (self->body_row), self->center_box);

  self->next_slot = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_halign (self->next_slot, GTK_ALIGN_END);
  gtk_widget_set_valign (self->next_slot, GTK_ALIGN_FILL);

  self->next_btn = gtk_button_new ();
  gtk_widget_set_name (self->next_btn, "winome-app-nav-arrow");
  gtk_widget_add_css_class (self->next_btn, "page-navigation-arrow");
  gtk_widget_set_focus_on_click (self->next_btn, FALSE);
  gtk_widget_set_hexpand (self->next_btn, TRUE);
  gtk_widget_set_halign (self->next_btn, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (self->next_btn, GTK_ALIGN_CENTER);
  GtkWidget *next_img =
      gtk_image_new_from_icon_name ("carousel-arrow-next-symbolic");
  gtk_image_set_pixel_size (GTK_IMAGE (next_img), arrow_size);
  gtk_button_set_child (GTK_BUTTON (self->next_btn), next_img);
  g_signal_connect (self->next_btn, "clicked", G_CALLBACK (on_next_clicked),
                    self);
  {
    GtkEventController *nm = gtk_event_controller_motion_new ();
    g_signal_connect (
        nm, "enter",
        G_CALLBACK (+[] (GtkEventControllerMotion *, double, double,
                         gpointer ud) {
          auto *s = WINOME_APP_GRID (ud);
          if (s->page + 1 < s->total_pages)
            pager_set_peek_nudge (s->pages_stack, 0.035);
        }),
        self);
    g_signal_connect (
        nm, "leave",
        G_CALLBACK (+[] (GtkEventControllerMotion *, gpointer ud) {
          pager_set_peek_nudge (WINOME_APP_GRID (ud)->pages_stack, 0.0);
        }),
        self);
    gtk_widget_add_controller (self->next_btn, nm);
  }
  gtk_box_append (GTK_BOX (self->next_slot), self->next_btn);
  gtk_box_append (GTK_BOX (self->body_row), self->next_slot);

  gtk_box_append (GTK_BOX (self->content_box), self->body_row);

  self->indicators_box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_add_css_class (self->indicators_box, "page-indicators");
  gtk_widget_set_halign (self->indicators_box, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (self->indicators_box, GTK_ALIGN_END);
  gtk_widget_set_vexpand (self->indicators_box, FALSE);
  gtk_widget_set_margin_bottom (self->indicators_box, 4);
  gtk_box_append (GTK_BOX (self->content_box), self->indicators_box);

  gtk_overlay_set_child (GTK_OVERLAY (self->root_overlay), self->content_box);

  // Side page-navigation-hint overlays for DnD edge paging (upstream _app-grid.scss).
  self->prev_hint = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (self->prev_hint, "page-navigation-hint");
  gtk_widget_add_css_class (self->prev_hint, "previous");
  gtk_widget_set_halign (self->prev_hint, GTK_ALIGN_START);
  gtk_widget_set_valign (self->prev_hint, GTK_ALIGN_FILL);
  gtk_widget_set_can_target (self->prev_hint, FALSE);
  gtk_overlay_add_overlay (GTK_OVERLAY (self->root_overlay), self->prev_hint);

  self->next_hint = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (self->next_hint, "page-navigation-hint");
  gtk_widget_add_css_class (self->next_hint, "next");
  gtk_widget_set_halign (self->next_hint, GTK_ALIGN_END);
  gtk_widget_set_valign (self->next_hint, GTK_ALIGN_FILL);
  gtk_widget_set_can_target (self->next_hint, FALSE);
  gtk_overlay_add_overlay (GTK_OVERLAY (self->root_overlay), self->next_hint);

  // Floating drag layer (holds ghost tile + vertical insertion bar).
  self->drag_layer = gtk_fixed_new ();
  gtk_widget_set_can_target (self->drag_layer, FALSE);
  gtk_widget_set_hexpand (self->drag_layer, TRUE);
  gtk_widget_set_vexpand (self->drag_layer, TRUE);

  self->drop_indicator = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class (self->drop_indicator, "app-grid-drop-indicator");
  gtk_widget_set_can_target (self->drop_indicator, FALSE);
  gtk_widget_set_visible (self->drop_indicator, FALSE);
  gtk_fixed_put (GTK_FIXED (self->drag_layer), self->drop_indicator, 0, 0);
  gtk_overlay_add_overlay (GTK_OVERLAY (self->root_overlay), self->drag_layer);

  // Capture-phase drag gesture on root_overlay survives page switches during drag.
  GtkGesture *drag = gtk_gesture_drag_new ();
  self->main_drag_gesture = drag;
  gtk_gesture_single_set_button (GTK_GESTURE_SINGLE (drag), GDK_BUTTON_PRIMARY);
  gtk_event_controller_set_propagation_phase (GTK_EVENT_CONTROLLER (drag),
                                              GTK_PHASE_CAPTURE);
  g_signal_connect (drag, "drag-begin", G_CALLBACK (on_main_drag_begin), self);
  g_signal_connect (drag, "drag-update", G_CALLBACK (on_main_drag_update),
                    self);
  g_signal_connect (drag, "drag-end", G_CALLBACK (on_main_drag_end), self);
  g_signal_connect (drag, "cancel", G_CALLBACK (on_main_drag_cancel), self);
  gtk_widget_add_controller (self->root_overlay, GTK_EVENT_CONTROLLER (drag));

  gtk_box_append (GTK_BOX (self), self->root_overlay);

  GtkEventController *scroll = gtk_event_controller_scroll_new (
      GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
  g_signal_connect (scroll, "scroll", G_CALLBACK (on_grid_scroll), self);
  gtk_widget_add_controller (GTK_WIDGET (self), scroll);

  g_signal_connect (self, "realize", G_CALLBACK (on_grid_realize), nullptr);
}

static void
winome_app_grid_measure (GtkWidget *widget, GtkOrientation orientation,
                         int for_size, int *minimum, int *natural,
                         int *minimum_baseline, int *natural_baseline)
{
  GTK_WIDGET_CLASS (winome_app_grid_parent_class)
      ->measure (widget, orientation, for_size, minimum, natural,
                 minimum_baseline, natural_baseline);
  if (minimum != nullptr && natural != nullptr && *natural < *minimum)
    *natural = *minimum;
  if (minimum_baseline != nullptr && natural_baseline != nullptr &&
      *minimum_baseline >= 0 && *natural_baseline < *minimum_baseline) {
    *natural_baseline = *minimum_baseline;
  }
}

void
winome_app_grid_class_init (WinomeAppGridClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  object_class->dispose = winome_app_grid_dispose;
  object_class->finalize = winome_app_grid_finalize;
  GTK_WIDGET_CLASS (klass)->measure = winome_app_grid_measure;
}

}  // namespace

int
compute_app_grid_page_count (int total_items, int page_size)
{
  if (page_size <= 0 || total_items <= 0)
    return 1;
  return (total_items + page_size - 1) / page_size;
}

AppGridSlice
compute_app_grid_slice (int total_items, int page, int page_size)
{
  AppGridSlice s;
  int effective_size = std::max (page_size, 1);
  s.total_pages = compute_app_grid_page_count (total_items, effective_size);
  if (total_items <= 0) {
    s.page = 0;
    s.begin = 0;
    s.end = 0;
    return s;
  }
  s.page = std::clamp (page, 0, s.total_pages - 1);
  s.begin = s.page * effective_size;
  s.end = std::min (total_items, s.begin + effective_size);
  return s;
}

AppGridDimensions
compute_app_grid_dimensions (int avail_w, int avail_h)
{
  AppGridDimensions d;
  // Match upstream GNOME Shell AppDisplay (PAGE_PREVIEW_RATIO = 0.20 -> 10%
  // per side) on wide desktop viewports, and tighten side indicator bands on
  // portrait / narrow viewports so icons can scale up to full 96px instead of
  // leaving oversized empty left/right borders.
  const bool wide_landscape =
      (avail_w >= 1360 && avail_w * 5 >= avail_h * 8);
  const int ind_w =
      wide_landscape ? std::max (avail_w / 10, 56)
                     : std::clamp (avail_w / 16, 44, 72);
  const int side_reserve = 2 * ind_w + 36;
  const int inner_w = std::max (avail_w - side_reserve, 240);
  const int inner_h = std::max (avail_h - 68, 160);

  struct GridMode {
    int cols;
    int rows;
  };
  constexpr GridMode kDefaultModes[] = {
      {8, 3},
      {6, 4},
      {4, 6},
      {3, 8},
  };

  constexpr int kMinGap = 12;
  constexpr int kTileChromeH = 52;
  constexpr int kCandidates[] = {96, 80, 72, 64, 56, 48, 40, 32, 24, 16};
  auto best_icon_for = [&] (int cols, int rows) -> int {
    const int max_cell_w = (inner_w - (cols - 1) * kMinGap) / cols;
    const int max_cell_h = (inner_h - (rows - 1) * kMinGap) / rows;
    const int max_tile = std::min (max_cell_w, max_cell_h);
    for (int sz : kCandidates) {
      if (sz + kTileChromeH <= max_tile)
        return sz;
    }
    return 16;
  };

  const double size_ratio =
      static_cast<double> (inner_w) / static_cast<double> (inner_h);
  double closest_diff = 1e9;
  GridMode best = {8, 3};
  for (const auto &m : kDefaultModes) {
    const double mode_ratio =
        static_cast<double> (m.cols) / static_cast<double> (m.rows);
    const double diff = std::fabs (size_ratio - mode_ratio);
    if (diff < closest_diff) {
      closest_diff = diff;
      best = m;
    }
  }

  d.cols = best.cols;
  d.rows = best.rows;
  d.icon_size = best_icon_for (d.cols, d.rows);

  // If another 24-item GNOME mode yields strictly larger icons on this aspect
  // (e.g. 6x4 over 4x6 on a square-ish band), prefer the larger icons.
  if (d.icon_size < 96) {
    for (const auto &m : kDefaultModes) {
      const int sz = best_icon_for (m.cols, m.rows);
      if (sz > d.icon_size) {
        d.cols = m.cols;
        d.rows = m.rows;
        d.icon_size = sz;
      }
    }
  }

  // On narrow / portrait viewports where 24/page still forces icons below 96px
  // (e.g. 3:4 high-DPI portrait after subtracting workspace thumbnails & dash),
  // step to 20/page (5x4 or 4x5) when it unlocks a larger icon tier so icons
  // fill the width cleanly at full GNOME size instead of leaving wide borders.
  if (!wide_landscape && d.icon_size < 96) {
    const GridMode mid_mode = (inner_w >= inner_h) ? GridMode{5, 4}
                                                   : GridMode{4, 5};
    const int sz = best_icon_for (mid_mode.cols, mid_mode.rows);
    if (sz > d.icon_size) {
      d.cols = mid_mode.cols;
      d.rows = mid_mode.rows;
      d.icon_size = sz;
    }
  }

  // On ultra-compact viewports where icons would still drop below 48px,
  // gracefully step down further so icons remain legible and tappable.
  if (d.icon_size < 48) {
    constexpr GridMode kLandFallbacks[] = {{6, 3}, {5, 3}, {4, 3}};
    constexpr GridMode kPortFallbacks[] = {{4, 5}, {4, 4}, {3, 4}};
    const GridMode *fbs =
        (avail_w < avail_h) ? kPortFallbacks : kLandFallbacks;
    for (int i = 0; i < 3; ++i) {
      const int sz = best_icon_for (fbs[i].cols, fbs[i].rows);
      if (sz > d.icon_size) {
        d.cols = fbs[i].cols;
        d.rows = fbs[i].rows;
        d.icon_size = sz;
        if (sz >= 48)
          break;
      }
    }
  }

  d.page_size = d.cols * d.rows;
  return d;
}

GtkWidget *
app_grid_new (void (*on_launch_done) (void *),
              void (*on_pins_changed) (void *), void *user_data)
{
  WinomeAppGrid *self =
      static_cast<WinomeAppGrid *> (g_object_new (winome_app_grid_get_type (),
                                                  nullptr));
  self->on_launch_done = on_launch_done;
  self->on_pins_changed = on_pins_changed;
  self->user_data = user_data;
  return GTK_WIDGET (self);
}

void
app_grid_set_query (GtkWidget *grid, const std::string &query_lower)
{
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  uint64_t rev = app_index_revision ();
  if (self->query_lower == query_lower && self->index_loaded &&
      self->async != nullptr && self->async->built_valid &&
      self->async->built_revision == rev &&
      self->async->built_layout_version == self->layout_version) {
    return;
  }
  self->query_lower = query_lower;
  self->page = 0;
  AppGridDimensions dim =
      compute_app_grid_dimensions (self->avail_w, self->avail_h);
  if (!self->index_loaded ||
      (self->async != nullptr && self->async->built_revision != rev)) {
    self->all_apps = app_index_get_all ();
    self->pinned_layout = app_index_get_pinned_layout ();
    self->index_loaded = true;
    sync_layout_with_index (self, dim.page_size);
  }
  close_folder_dialog (self, true);
  if (!self->query_lower.empty ()) {
    self->search_items = build_app_grid_items (
        self->all_apps, self->pinned_layout, self->query_lower);
  } else {
    self->search_items.clear ();
  }
  rebuild_all_pages (self);
}

void
app_grid_rebuild (GtkWidget *grid, int avail_w, int avail_h,
                  bool refresh_running)
{
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  int eff_w = std::max (avail_w, 320);
  int eff_h = std::max (avail_h, 180);
  int scale = std::max (gtk_widget_get_scale_factor (grid), 1);
  uint64_t rev = app_index_revision ();
  const std::vector<std::string> cur_pins = get_config ().pinned_apps;
  const uint64_t disk_gen = app_grid_layout_saved_generation ();
  const bool pins_or_disk_stale =
      !self->layout_loaded || self->seen_disk_gen != disk_gen ||
      self->last_synced_pins != cur_pins;

  if (self->async != nullptr && self->async->built_valid &&
      self->index_loaded && !pins_or_disk_stale &&
      self->async->built_query == self->query_lower &&
      std::abs (self->async->built_avail_w - eff_w) <= 12 &&
      std::abs (self->async->built_avail_h - eff_h) <= 12 &&
      self->async->built_scale == scale &&
      self->async->built_revision == rev &&
      self->async->built_layout_version == self->layout_version) {
    AppGridDimensions prev_dim = compute_app_grid_dimensions (
        self->async->built_avail_w, self->async->built_avail_h);
    AppGridDimensions next_dim = compute_app_grid_dimensions (eff_w, eff_h);
    if (prev_dim.cols == next_dim.cols && prev_dim.rows == next_dim.rows &&
        prev_dim.icon_size == next_dim.icon_size) {
      if (refresh_running)
        update_running_dots_in_place (self);
      maybe_start_icon_worker (self);
      return;
    }
  }

  self->avail_w = eff_w;
  self->avail_h = eff_h;
  AppGridDimensions dim =
      compute_app_grid_dimensions (self->avail_w, self->avail_h);
  if (!self->index_loaded ||
      (self->async != nullptr && self->async->built_revision != rev)) {
    self->all_apps = app_index_get_all ();
    self->pinned_layout = app_index_get_pinned_layout ();
    self->index_loaded = true;
    sync_layout_with_index (self, dim.page_size);
  } else if (pins_or_disk_stale) {
    sync_layout_with_index (self, dim.page_size);
  }
  close_folder_dialog (self, true);
  if (!self->query_lower.empty ()) {
    self->search_items = build_app_grid_items (
        self->all_apps, self->pinned_layout, self->query_lower);
  } else {
    self->search_items.clear ();
  }
  rebuild_all_pages (self);
}

void
app_grid_next_page (GtkWidget *grid)
{
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->page + 1 < self->total_pages)
    switch_to_page (self, self->page + 1);
}

void
app_grid_prev_page (GtkWidget *grid)
{
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->page > 0)
    switch_to_page (self, self->page - 1);
}

void
app_grid_first_page (GtkWidget *grid)
{
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  switch_to_page (self, 0);
}

void
app_grid_last_page (GtkWidget *grid)
{
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  switch_to_page (self, std::max (self->total_pages - 1, 0));
}

void
app_grid_reset_page (GtkWidget *grid)
{
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->page_swipe != nullptr)
    self->page_swipe->reset ();
  if (self->page != 0 ||
      (self->pages_stack != nullptr &&
       std::fabs (pager_get_pos (self->pages_stack)) > 0.002)) {
    self->page = 0;
    if (self->pages_stack != nullptr)
      pager_set_pos_immediate (self->pages_stack, 0.0);
    update_page_controls (self);
  }
}

void
app_grid_refresh_running (GtkWidget *grid)
{
  if (grid == nullptr)
    return;
  update_running_dots_in_place (WINOME_APP_GRID (grid));
}

void
app_grid_prewarm (GtkWidget *grid, int avail_w, int avail_h)
{
  if (grid == nullptr)
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->async != nullptr)
    self->async->prewarm_active = true;
  app_grid_rebuild (grid, avail_w, avail_h);
}

void
app_grid_set_transition_opacity (GtkWidget *grid, bool frozen, double opacity)
{
  if (grid == nullptr)
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  const double clamped = std::clamp (opacity, 0.0, 1.0);
  const bool was_frozen = self->transition_frozen;
  self->transition_frozen = frozen;
  self->transition_opacity = clamped;
  gtk_widget_set_opacity (grid, clamped);

  if (was_frozen && !frozen && self->frozen_dirty_icons) {
    self->frozen_dirty_icons = false;
    if (self->async != nullptr && !self->async->deferred_apply_ids.empty ()) {
      AppGridAsyncState *st = self->async;
      std::vector<std::string> ids = std::move (st->deferred_apply_ids);
      st->deferred_apply_ids.clear ();
      for (const std::string &id : ids) {
        if (GdkTexture *tex = app_icon_cache_lookup (id, st->built_load_px)) {
          apply_texture_to_targets (st, id, tex);
          ++self->visual_version;
          g_object_unref (tex);
        }
      }
    }
    gtk_widget_queue_draw (grid);
  }
}

uint64_t
app_grid_visual_version (GtkWidget *grid)
{
  if (grid == nullptr)
    return 0;
  return WINOME_APP_GRID (grid)->visual_version;
}

int
app_grid_current_page (GtkWidget *grid)
{
  if (grid == nullptr)
    return 0;
  return WINOME_APP_GRID (grid)->page;
}

bool
app_grid_launch_first (GtkWidget *grid)
{
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  const AppGridItem *first = nullptr;
  if (!self->query_lower.empty ()) {
    if (!self->search_items.empty ())
      first = &self->search_items[0];
  } else if (!self->resolved_pages.empty () && !self->resolved_pages[0].empty ()) {
    first = &self->resolved_pages[0][0];
  }
  if (first == nullptr)
    return false;
  if (first->kind == AppGridItemKind::Folder) {
    open_folder_dialog (self, *first, false, 0);
    return true;
  }
  HMONITOR mon = monitor_manager_monitor_for_widget (grid);
  if (activate_or_launch_entry (first->app, false, mon)) {
    if (self->on_launch_done != nullptr)
      self->on_launch_done (self->user_data);
    return true;
  }
  return false;
}

void
app_grid_close_menu (GtkWidget *grid)
{
  if (grid == nullptr)
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->active_menu != nullptr) {
    GtkWidget *pop = self->active_menu;
    self->active_menu = nullptr;
    clear_menu_tile_highlight (self);
    safe_popdown_context_popover (pop);
  }
}

bool
app_grid_has_open_menu (GtkWidget *grid)
{
  if (grid == nullptr)
    return false;
  return WINOME_APP_GRID (grid)->active_menu != nullptr;
}

void
app_grid_set_menu_closed_cb (GtkWidget *grid, void (*on_menu_closed) (void *),
                             void *user_data)
{
  if (grid == nullptr)
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  self->on_menu_closed = on_menu_closed;
  self->menu_closed_data = user_data;
}

bool
app_grid_close_open_folder (GtkWidget *grid, bool immediate)
{
  if (grid == nullptr)
    return false;
  return close_folder_dialog (WINOME_APP_GRID (grid), immediate);
}

bool
app_grid_is_ready_for_snapshot (GtkWidget *grid)
{
  if (grid == nullptr)
    return false;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->folder_window != nullptr || self->closing_folder_window != nullptr ||
      self->folder_fade_source != 0 || self->active_menu != nullptr) {
    return false;
  }
  if (self->main_drag != nullptr && self->main_drag->active)
    return false;
  if (gtk_widget_get_opacity (grid) < 0.995)
    return false;
  if (self->content_box != nullptr &&
      gtk_widget_get_opacity (self->content_box) < 0.995) {
    return false;
  }
  if (self->folder_src_tile != nullptr &&
      GTK_IS_WIDGET (self->folder_src_tile) &&
      gtk_widget_get_opacity (self->folder_src_tile) < 0.995) {
    return false;
  }
  if (self->async != nullptr) {
    for (const PendingIconJob &job : self->async->pending_jobs) {
      if (job.page == 0)
        return false;
    }
  }
  return true;
}

void
app_grid_set_folder_toggled_cb (GtkWidget *grid,
                                void (*on_folder_toggled) (bool, void *),
                                void *user_data)
{
  if (grid == nullptr)
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  self->on_folder_toggled = on_folder_toggled;
  self->folder_toggled_data = user_data;
}

void
app_grid_set_dash_drop_cb (GtkWidget *grid, AppGridDashDropCb cb,
                           void *user_data)
{
  if (grid == nullptr)
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  self->on_dash_drop = cb;
  self->dash_drop_data = user_data;
}

void
app_grid_set_drag_overlay_root (GtkWidget *grid, GtkWidget *root_fixed)
{
  if (grid == nullptr)
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->drag_root_fixed == root_fixed)
    return;
  if (self->drag_root_fixed != nullptr) {
    g_object_remove_weak_pointer (
        G_OBJECT (self->drag_root_fixed),
        reinterpret_cast<gpointer *> (&self->drag_root_fixed));
    self->drag_root_fixed = nullptr;
  }
  if (root_fixed != nullptr && GTK_IS_FIXED (root_fixed)) {
    self->drag_root_fixed = root_fixed;
    g_object_add_weak_pointer (
        G_OBJECT (root_fixed),
        reinterpret_cast<gpointer *> (&self->drag_root_fixed));
  }
}

void
app_grid_sync_pins (GtkWidget *grid)
{
  if (grid == nullptr)
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (!self->index_loaded)
    return;
  const std::vector<std::string> cur_pins = get_config ().pinned_apps;
  const uint64_t disk_gen = app_grid_layout_saved_generation ();
  if (self->layout_loaded && self->seen_disk_gen == disk_gen &&
      self->last_synced_pins == cur_pins) {
    return;
  }

  const bool had_folder = (self->folder_window != nullptr);
  const std::string open_fid = self->open_folder_id;
  const int open_fpage = self->folder_page;
  sync_layout_with_index (self, self->current_page_size);
  ++self->layout_version;

  AppGridItem reopen_item;
  bool found_reopen = false;
  if (had_folder && !open_fid.empty ()) {
    for (const auto &pg : self->resolved_pages) {
      for (const AppGridItem &it : pg) {
        if (it.kind == AppGridItemKind::Folder && it.id == open_fid) {
          reopen_item = it;
          found_reopen = true;
          break;
        }
      }
      if (found_reopen)
        break;
    }
  }
  close_folder_dialog (self, true);
  rebuild_all_pages (self);
  if (found_reopen)
    open_folder_dialog (self, reopen_item, false, open_fpage);
}

namespace {

void
clear_ext_drop_tile (WinomeAppGrid *self)
{
  if (self == nullptr || self->ext_drop_tile == nullptr)
    return;
  GtkWidget *tile = self->ext_drop_tile;
  g_object_remove_weak_pointer (
      G_OBJECT (tile), reinterpret_cast<gpointer *> (&self->ext_drop_tile));
  self->ext_drop_tile = nullptr;
  if (GTK_IS_WIDGET (tile))
    gtk_widget_remove_css_class (tile, "drop-target");
}

void
set_ext_drop_tile (WinomeAppGrid *self, GtkWidget *tile)
{
  if (self == nullptr)
    return;
  if (self->ext_drop_tile == tile)
    return;
  clear_ext_drop_tile (self);
  if (tile != nullptr && GTK_IS_WIDGET (tile)) {
    self->ext_drop_tile = tile;
    gtk_widget_add_css_class (tile, "drop-target");
    g_object_add_weak_pointer (
        G_OBJECT (tile), reinterpret_cast<gpointer *> (&self->ext_drop_tile));
  }
}

void
clear_ext_preview_tile (WinomeAppGrid *self)
{
  if (self == nullptr)
    return;
  if (self->ext_preview_timer != 0) {
    g_source_remove (self->ext_preview_timer);
    self->ext_preview_timer = 0;
  }
  if (self->ext_preview_tile != nullptr) {
    GtkWidget *tile = self->ext_preview_tile;
    g_object_remove_weak_pointer (
        G_OBJECT (tile),
        reinterpret_cast<gpointer *> (&self->ext_preview_tile));
    self->ext_preview_tile = nullptr;
    if (self->ext_preview_active && GTK_IS_WIDGET (tile))
      apply_tile_folder_preview (self, tile, false);
  }
  self->ext_preview_active = false;
}

gboolean
on_ext_preview_timeout (gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self == nullptr)
    return G_SOURCE_REMOVE;
  self->ext_preview_timer = 0;
  if (!self->ext_drop_active || self->ext_preview_tile == nullptr ||
      !GTK_IS_WIDGET (self->ext_preview_tile)) {
    return G_SOURCE_REMOVE;
  }
  self->ext_preview_active = true;
  apply_tile_folder_preview (self, self->ext_preview_tile, true);
  return G_SOURCE_REMOVE;
}

void
arm_ext_preview_tile (WinomeAppGrid *self, GtkWidget *tile)
{
  if (self == nullptr)
    return;
  if (self->ext_preview_tile == tile)
    return;
  clear_ext_preview_tile (self);
  if (tile != nullptr && GTK_IS_WIDGET (tile)) {
    self->ext_preview_tile = tile;
    self->ext_preview_active = false;
    g_object_add_weak_pointer (
        G_OBJECT (tile),
        reinterpret_cast<gpointer *> (&self->ext_preview_tile));
    self->ext_preview_timer = g_timeout_add (
        kFolderPreviewDelayMs, on_ext_preview_timeout, self);
  }
}

std::string
resolve_indexed_entry_id_for_pin (WinomeAppGrid *self,
                                  const std::string &app_id)
{
  if (self == nullptr || app_id.empty ())
    return {};
  for (const AppEntry &e : self->all_apps) {
    if (app_entry_matches_pin_id (e, app_id))
      return e.id;
  }
  AppEntry found;
  if (app_index_find_by_id (app_id, &found) && !found.id.empty ())
    return found.id;
  return {};
}

gboolean
on_ext_drag_edge_dwell (gpointer user_data)
{
  auto *self = WINOME_APP_GRID (user_data);
  if (self == nullptr || !self->ext_drop_active || self->ext_hover_edge == 0) {
    if (self != nullptr)
      self->ext_edge_flip_timer = 0;
    return G_SOURCE_REMOVE;
  }
  clear_ext_drop_tile (self);
  clear_ext_preview_tile (self);
  bool flipped = false;
  if (self->ext_hover_edge < 0 && self->page > 0) {
    switch_to_page (self, self->page - 1);
    flipped = true;
  } else if (self->ext_hover_edge > 0 && self->page + 1 < self->total_pages) {
    switch_to_page (self, self->page + 1);
    flipped = true;
  }
  const bool can_continue =
      flipped && ((self->ext_hover_edge < 0 && self->page > 0) ||
                  (self->ext_hover_edge > 0 &&
                   self->page + 1 < self->total_pages));
  set_edge_hints_dnd (self, true, can_continue ? self->ext_hover_edge : 0);
  if (can_continue)
    return G_SOURCE_CONTINUE;
  self->ext_edge_flip_timer = 0;
  return G_SOURCE_REMOVE;
}

}  // namespace

void
app_grid_external_drag_cancel (GtkWidget *grid)
{
  if (grid == nullptr)
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->ext_edge_flip_timer != 0) {
    g_source_remove (self->ext_edge_flip_timer);
    self->ext_edge_flip_timer = 0;
  }
  if (self->ext_drop_active || self->ext_hover_edge != 0) {
    self->ext_hover_edge = 0;
    set_edge_hints_dnd (self, false, 0);
  }
  clear_ext_drop_tile (self);
  clear_ext_preview_tile (self);
  reset_grid_drag_nudge (self, get_active_main_page_grid (self), false, false);
  if (self->ext_drop_active && self->drop_indicator != nullptr)
    gtk_widget_set_visible (self->drop_indicator, FALSE);
  self->ext_drop_active = false;
  self->ext_drop_action = GridDropAction::None;
  self->ext_drop_page = -1;
  self->ext_drop_index = -1;
  self->ext_drop_target_id.clear ();
}

bool
app_grid_external_drag_motion (GtkWidget *grid, const std::string &app_id,
                               GtkWidget *coord_widget, double coord_x,
                               double coord_y)
{
  if (grid == nullptr || coord_widget == nullptr || app_id.empty ())
    return false;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (!self->index_loaded || self->root_overlay == nullptr ||
      !gtk_widget_get_visible (grid) || !self->query_lower.empty ()) {
    app_grid_external_drag_cancel (grid);
    return false;
  }
  // Only pinned Dash favorites can be dropped back into the App Grid
  // (unpinned running apps already live in the App Grid).
  if (!is_app_id_pinned (get_config ().pinned_apps, app_id)) {
    app_grid_external_drag_cancel (grid);
    return false;
  }
  const std::string entry_id = resolve_indexed_entry_id_for_pin (self, app_id);
  if (entry_id.empty ()) {
    app_grid_external_drag_cancel (grid);
    return false;
  }

  graphene_point_t src_pt =
      GRAPHENE_POINT_INIT ((float)coord_x, (float)coord_y);
  graphene_point_t dst_pt = GRAPHENE_POINT_INIT (0.f, 0.f);
  if (!gtk_widget_compute_point (coord_widget, self->root_overlay, &src_pt,
                                 &dst_pt)) {
    app_grid_external_drag_cancel (grid);
    return false;
  }
  const int ow = gtk_widget_get_width (self->root_overlay);
  const int oh = gtk_widget_get_height (self->root_overlay);
  if (ow <= 0 || oh <= 0 || dst_pt.x < 0.0 || dst_pt.x > ow ||
      dst_pt.y < 0.0 || dst_pt.y > oh) {
    app_grid_external_drag_cancel (grid);
    return false;
  }

  self->ext_drop_active = true;
  self->ext_drop_action = GridDropAction::None;
  self->ext_drop_page = self->page;
  self->ext_drop_index = -1;
  self->ext_drop_target_id.clear ();

  // Edge-dwell page flipping while dragging a Dash favorite across App Grid.
  int edge = 0;
  if (dst_pt.x < kEdgeHintWidthPx && self->page > 0)
    edge = -1;
  else if (dst_pt.x > ow - kEdgeHintWidthPx &&
           self->page + 1 < self->total_pages)
    edge = 1;
  if (edge != self->ext_hover_edge) {
    self->ext_hover_edge = edge;
    set_edge_hints_dnd (self, true, edge);
    if (self->ext_edge_flip_timer != 0) {
      g_source_remove (self->ext_edge_flip_timer);
      self->ext_edge_flip_timer = 0;
    }
    if (edge != 0) {
      self->ext_edge_flip_timer =
          g_timeout_add (kEdgeDwellFlipMs, on_ext_drag_edge_dwell, self);
    }
  } else {
    set_edge_hints_dnd (self, true, edge);
  }

  GtkWidget *page_grid = get_active_main_page_grid (self);
  int count_on_page = 0;
  GtkWidget *want_folder_drop = nullptr;
  GtkWidget *want_app_preview = nullptr;
  const double half_h = self->last_col_spacing * 0.5 + 2.0;
  const double half_v = self->last_row_spacing * 0.5 + 2.0;
  if (page_grid != nullptr) {
    for (GtkWidget *cell = gtk_widget_get_first_child (page_grid);
         cell != nullptr; cell = gtk_widget_get_next_sibling (cell)) {
      ++count_on_page;
      double tx = 0, ty = 0, tw = 0, th = 0;
      if (!widget_bounds_in_ancestor (cell, self->root_overlay, &tx, &ty, &tw,
                                      &th)) {
        continue;
      }
      if (dst_pt.x < tx - half_h || dst_pt.x > tx + tw + half_h ||
          dst_pt.y < ty - half_v || dst_pt.y > ty + th + half_v) {
        continue;
      }

      GtkWidget *tile = unwrap_tile_btn (cell);
      bool target_is_folder = false;
      std::string tid;
      int tslot = -1;
      if (auto *tctx = static_cast<TileActionCtx *> (
              g_object_get_data (G_OBJECT (tile), "winome-tile-action"))) {
        target_is_folder = false;
        tid = tctx->entry.id;
        tslot = tctx->slot_idx;
      } else if (auto *fctx = static_cast<FolderTileCtx *> (g_object_get_data (
                     G_OBJECT (tile), "winome-folder-action"))) {
        target_is_folder = true;
        tid = fctx->item.id;
        tslot = fctx->slot_idx;
      } else {
        continue;
      }

      AppGridDragZone zone = classify_tile_drag_zone_with_leeway (
          dst_pt.x - tx, tw, kDividerLeewayPx, false);
      if (zone == AppGridDragZone::OnIcon) {
        self->ext_drop_action = target_is_folder ? GridDropAction::AddToFolder
                                                 : GridDropAction::CreateFolder;
        self->ext_drop_target_id = tid;
        if (target_is_folder)
          want_folder_drop = tile;
        else
          want_app_preview = tile;
      } else {
        self->ext_drop_action = GridDropAction::MoveSlot;
        self->ext_drop_page = self->page;
        self->ext_drop_index =
            (zone == AppGridDragZone::InsertBefore) ? tslot : (tslot + 1);
      }
      break;
    }
  }

  if (self->ext_drop_action == GridDropAction::None) {
    self->ext_drop_action = GridDropAction::MoveSlot;
    self->ext_drop_page = self->page;
    self->ext_drop_index = count_on_page;
  }

  if (want_folder_drop != nullptr) {
    clear_ext_preview_tile (self);
    set_ext_drop_tile (self, want_folder_drop);
  } else if (want_app_preview != nullptr) {
    clear_ext_drop_tile (self);
    arm_ext_preview_tile (self, want_app_preview);
  } else {
    clear_ext_drop_tile (self);
    clear_ext_preview_tile (self);
  }

  update_grid_drag_nudge (
      self, page_grid, false, -1,
      (self->ext_drop_action == GridDropAction::MoveSlot)
          ? self->ext_drop_index
          : -1,
      false);
  return true;
}

bool
app_grid_external_drag_drop (GtkWidget *grid, const std::string &app_id,
                             GtkWidget *coord_widget, double coord_x,
                             double coord_y)
{
  if (!app_grid_external_drag_motion (grid, app_id, coord_widget, coord_x,
                                      coord_y)) {
    return false;
  }
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  const std::string entry_id = resolve_indexed_entry_id_for_pin (self, app_id);
  const GridDropAction action = self->ext_drop_action;
  const int dst_page = self->ext_drop_page;
  const int dst_idx = self->ext_drop_index;
  const std::string target_id = self->ext_drop_target_id;
  app_grid_external_drag_cancel (grid);

  if (entry_id.empty ())
    return false;

  // Atomically unpin all aliases from Dash favorites and place directly at
  // the dropped App Grid slot/folder, cascading across full pages at the
  // rendered page_size (matching GNOME IconGridLayout._relocateSurplusItems).
  set_app_id_pinned (entry_id, false);
  set_app_id_pinned (app_id, false);

  const int ps = std::max (self->current_page_size, 1);
  app_grid_layout_enforce_page_size (&self->layout, ps);
  bool changed = false;
  switch (action) {
    case GridDropAction::MoveSlot:
      changed = app_grid_layout_insert_external_app (
          &self->layout, entry_id, dst_page, dst_idx, ps);
      break;
    case GridDropAction::AddToFolder:
      changed = app_grid_layout_insert_external_into_folder (
          &self->layout, entry_id, target_id);
      break;
    case GridDropAction::CreateFolder:
      changed = app_grid_layout_insert_external_create_folder (
          &self->layout, entry_id, target_id,
          resolve_default_folder_name (self, entry_id, target_id));
      break;
    case GridDropAction::None:
      break;
  }
  if (!changed) {
    reconcile_app_grid_layout (&self->layout, self->all_apps, ps,
                               get_config ().pinned_apps);
  }
  commit_layout_and_rebuild (self, false);
  if (self->on_pins_changed != nullptr)
    self->on_pins_changed (self->user_data);
  return true;
}

void
app_grid_set_host_bounds (GtkWidget *grid, int mon_x_px, int mon_y_px,
                          int mon_w_px, int mon_h_px, int panel_h_px,
                          int dash_top_px)
{
  if (grid == nullptr)
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  self->host_mon_x = mon_x_px;
  self->host_mon_y = mon_y_px;
  self->host_mon_w = mon_w_px;
  self->host_mon_h = mon_h_px;
  self->host_panel_h = panel_h_px;
  self->host_dash_top = dash_top_px;
}

void *
app_grid_get_folder_hwnd (GtkWidget *grid)
{
  if (grid == nullptr)
    return nullptr;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  return (self->folder_hwnd != nullptr) ? self->folder_hwnd
                                        : self->closing_folder_hwnd;
}

bool
app_grid_folder_step_page (GtkWidget *grid, int delta)
{
  if (grid == nullptr || delta == 0)
    return false;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->folder_window == nullptr || self->folder_editing_name)
    return false;
  if (self->folder_total_pages > 1)
    folder_switch_to_page (self, self->folder_page + delta);
  return true;
}

namespace {

GtkWidget *
find_folder_tile_by_index (WinomeAppGrid *self, int target_idx, int *out_count)
{
  if (out_count != nullptr)
    *out_count = 0;
  if (self == nullptr || self->folder_pages_stack == nullptr)
    return nullptr;
  int idx = 0;
  GtkWidget *found = nullptr;
  for (int p = 0; p < self->folder_total_pages; ++p) {
    GtkWidget *page_frame = pager_get_page (self->folder_pages_stack, p);
    if (page_frame == nullptr)
      continue;
    GtkWidget *grid = gtk_widget_get_first_child (page_frame);
    if (grid == nullptr)
      continue;
    for (GtkWidget *cell = gtk_widget_get_first_child (grid); cell != nullptr;
         cell = gtk_widget_get_next_sibling (cell)) {
      GtkWidget *tile = unwrap_tile_btn (cell);
      if (tile == nullptr)
        continue;
      if (idx == target_idx)
        found = tile;
      ++idx;
    }
  }
  if (out_count != nullptr)
    *out_count = idx;
  return found;
}

void
apply_folder_kb_focus_visual (WinomeAppGrid *self, int new_idx)
{
  if (self == nullptr || self->folder_pages_stack == nullptr)
    return;
  int idx = 0;
  for (int p = 0; p < self->folder_total_pages; ++p) {
    GtkWidget *page_frame = pager_get_page (self->folder_pages_stack, p);
    if (page_frame == nullptr)
      continue;
    GtkWidget *grid = gtk_widget_get_first_child (page_frame);
    if (grid == nullptr)
      continue;
    for (GtkWidget *cell = gtk_widget_get_first_child (grid); cell != nullptr;
         cell = gtk_widget_get_next_sibling (cell)) {
      GtkWidget *tile = unwrap_tile_btn (cell);
      if (tile == nullptr)
        continue;
      const GtkStateFlags fflags = static_cast<GtkStateFlags> (
          GTK_STATE_FLAG_FOCUSED | GTK_STATE_FLAG_FOCUS_VISIBLE);
      if (idx == new_idx) {
        gtk_widget_set_state_flags (tile, fflags, FALSE);
      } else {
        gtk_widget_unset_state_flags (tile, fflags);
        collapse_tile_label (tile);
      }
      ++idx;
    }
  }
  self->folder_kb_focus_idx = new_idx;
}

std::vector<GtkWidget *>
collect_main_page_tiles (WinomeAppGrid *self, int page_idx)
{
  std::vector<GtkWidget *> out;
  if (self == nullptr || self->pages_stack == nullptr)
    return out;
  GtkWidget *page_frame = pager_get_page (self->pages_stack, page_idx);
  if (page_frame == nullptr)
    return out;
  GtkWidget *grid = gtk_widget_get_first_child (page_frame);
  if (grid == nullptr || !GTK_IS_GRID (grid))
    return out;
  const int cols = std::max (self->last_grid_cols, 1);
  const int rows = std::max (self->last_grid_rows, 1);
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < cols; ++c) {
      GtkWidget *cell = gtk_grid_get_child_at (GTK_GRID (grid), c, r);
      if (cell == nullptr)
        continue;
      GtkWidget *tile = unwrap_tile_btn (cell);
      if (tile != nullptr && gtk_widget_get_visible (tile))
        out.push_back (tile);
    }
  }
  return out;
}

}  // namespace

bool
app_grid_navigate_key (GtkWidget *grid, guint keyval, GdkModifierType state)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return false;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);

  // 1. Open App Folder dialog (WS_EX_NOACTIVATE): full 2D 3x3 arrow nav +
  //    cross-page auto-flip + Enter / Ctrl+Enter / Menu / Shift+F10.
  if (self->folder_window != nullptr) {
    if (self->folder_editing_name)
      return false;
    int total = 0;
    find_folder_tile_by_index (self, -1, &total);
    if (total <= 0)
      return false;

    const bool is_menu =
        keyval == GDK_KEY_Menu ||
        (keyval == GDK_KEY_F10 && (state & GDK_SHIFT_MASK) != 0);
    if (is_menu && self->folder_kb_focus_idx >= 0 &&
        self->folder_kb_focus_idx < total) {
      GtkWidget *tile =
          find_folder_tile_by_index (self, self->folder_kb_focus_idx, nullptr);
      if (tile != nullptr) {
        if (auto *ctx = static_cast<TileActionCtx *> (
                g_object_get_data (G_OBJECT (tile), "winome-tile-action"))) {
          show_tile_context_menu (tile, ctx->self, ctx->entry,
                                  ctx->in_folder_id);
          return true;
        }
      }
      return true;
    }

    if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter ||
        keyval == GDK_KEY_space) {
      int target_idx = self->folder_kb_focus_idx;
      if (target_idx < 0 || target_idx >= total)
        target_idx = std::clamp (self->folder_page * kFolderPageSize, 0,
                                 total - 1);
      GtkWidget *tile = find_folder_tile_by_index (self, target_idx, nullptr);
      if (tile != nullptr) {
        if (auto *ctx = static_cast<TileActionCtx *> (
                g_object_get_data (G_OBJECT (tile), "winome-tile-action"))) {
          HMONITOR mon = monitor_manager_monitor_for_widget (grid);
          const bool force_new = (state & GDK_CONTROL_MASK) != 0;
          if (activate_or_launch_entry (ctx->entry, force_new, mon)) {
            close_folder_dialog (self, true);
            if (self->on_launch_done != nullptr)
              self->on_launch_done (self->user_data);
          }
          return true;
        }
      }
      return true;
    }

    const bool is_arrow =
        keyval == GDK_KEY_Left || keyval == GDK_KEY_Right ||
        keyval == GDK_KEY_Up || keyval == GDK_KEY_Down ||
        keyval == GDK_KEY_Home || keyval == GDK_KEY_End;
    if (!is_arrow)
      return false;

    const int page_begin = self->folder_page * kFolderPageSize;
    const int page_end = std::min (total, page_begin + kFolderPageSize);
    int cur = self->folder_kb_focus_idx;
    if (cur < 0 || cur >= total) {
      cur = (keyval == GDK_KEY_Left || keyval == GDK_KEY_Up ||
             keyval == GDK_KEY_End)
                ? (page_end - 1)
                : page_begin;
    } else {
      const int p = cur / kFolderPageSize;
      const int local = cur % kFolderPageSize;
      const int r = local / kFolderCols;
      const int c = local % kFolderCols;
      if (keyval == GDK_KEY_Home) {
        cur = page_begin;
      } else if (keyval == GDK_KEY_End) {
        cur = page_end - 1;
      } else if (keyval == GDK_KEY_Left) {
        if (c > 0) {
          cur -= 1;
        } else if (p > 0) {
          const int prev_begin = (p - 1) * kFolderPageSize;
          cur = std::min (prev_begin + r * kFolderCols + (kFolderCols - 1),
                          total - 1);
        }
      } else if (keyval == GDK_KEY_Right) {
        if (c + 1 < kFolderCols && cur + 1 < page_end) {
          cur += 1;
        } else if (p + 1 < self->folder_total_pages) {
          const int next_begin = (p + 1) * kFolderPageSize;
          const int next_end = std::min (total, next_begin + kFolderPageSize);
          cur = std::min (next_begin + r * kFolderCols, next_end - 1);
        }
      } else if (keyval == GDK_KEY_Up) {
        if (r > 0)
          cur -= kFolderCols;
      } else if (keyval == GDK_KEY_Down) {
        if (r + 1 < kFolderRows) {
          int cand = cur + kFolderCols;
          if (cand < page_end)
            cur = cand;
          else if (page_begin + (r + 1) * kFolderCols < page_end)
            cur = page_end - 1;
        }
      }
    }
    const int target_page = cur / kFolderPageSize;
    if (target_page != self->folder_page)
      folder_switch_to_page (self, target_page);
    apply_folder_kb_focus_visual (self, cur);
    return true;
  }

  // 2. Main App Grid: direct arrow entry from Overview + 2D grid navigation +
  //    automatic cross-page flipping at left/right edges.
  const bool is_arrow =
      keyval == GDK_KEY_Left || keyval == GDK_KEY_Right ||
      keyval == GDK_KEY_Up || keyval == GDK_KEY_Down;
  if (!is_arrow)
    return false;

  std::vector<GtkWidget *> tiles = collect_main_page_tiles (self, self->page);
  if (tiles.empty ())
    return false;

  GtkRoot *root = gtk_widget_get_root (grid);
  GtkWidget *cur_focus =
      (root != nullptr && GTK_IS_WINDOW (root))
          ? gtk_window_get_focus (GTK_WINDOW (root))
          : nullptr;
  int cur_idx = -1;
  for (int i = 0; i < static_cast<int> (tiles.size ()); ++i) {
    if (tiles[i] == cur_focus ||
        (cur_focus != nullptr && gtk_widget_is_ancestor (cur_focus, tiles[i]))) {
      cur_idx = i;
      break;
    }
  }

  const int cols = std::max (self->last_grid_cols, 1);
  if (cur_idx < 0) {
    // Enter grid directly via arrow keys (GNOME Shell iconGrid direct nav).
    GtkWidget *target =
        (keyval == GDK_KEY_Left || keyval == GDK_KEY_Up) ? tiles.back ()
                                                         : tiles.front ();
    gtk_widget_grab_focus (target);
    return true;
  }

  const int r = cur_idx / cols;
  const int c = cur_idx % cols;
  const int n = static_cast<int> (tiles.size ());
  if (keyval == GDK_KEY_Left) {
    if (c > 0) {
      gtk_widget_grab_focus (tiles[cur_idx - 1]);
      return true;
    }
    if (self->page > 0) {
      const int target_page = self->page - 1;
      switch_to_page (self, target_page);
      std::vector<GtkWidget *> prev_tiles =
          collect_main_page_tiles (self, target_page);
      if (!prev_tiles.empty ()) {
        int want = std::min (r * cols + (cols - 1),
                             static_cast<int> (prev_tiles.size ()) - 1);
        gtk_widget_grab_focus (prev_tiles[want]);
      }
      return true;
    }
    return true;
  }
  if (keyval == GDK_KEY_Right) {
    if (c + 1 < cols && cur_idx + 1 < n) {
      gtk_widget_grab_focus (tiles[cur_idx + 1]);
      return true;
    }
    if (self->page + 1 < self->total_pages) {
      const int target_page = self->page + 1;
      switch_to_page (self, target_page);
      std::vector<GtkWidget *> next_tiles =
          collect_main_page_tiles (self, target_page);
      if (!next_tiles.empty ()) {
        int want = std::min (r * cols,
                             static_cast<int> (next_tiles.size ()) - 1);
        gtk_widget_grab_focus (next_tiles[want]);
      }
      return true;
    }
    return true;
  }
  if (keyval == GDK_KEY_Up) {
    if (r > 0) {
      gtk_widget_grab_focus (tiles[cur_idx - cols]);
      return true;
    }
    return false;  // Let Overview return focus to the search bar.
  }
  if (keyval == GDK_KEY_Down) {
    const int row_start = (r + 1) * cols;
    if (row_start < n) {
      int want = std::min (cur_idx + cols, n - 1);
      gtk_widget_grab_focus (tiles[want]);
      return true;
    }
    return true;
  }
  return false;
}

void
app_grid_cancel_drag (GtkWidget *grid)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return;
  cancel_main_drag (WINOME_APP_GRID (grid), true);
}

void
app_grid_set_overview_animating_probe (bool (*probe) ())
{
  g_overview_animating_probe.store (probe, std::memory_order_release);
}

static void
clear_widget_tree_transient_states (GtkWidget *w)
{
  if (w == nullptr || !GTK_IS_WIDGET (w))
    return;
  const GtkStateFlags kTransient = static_cast<GtkStateFlags> (
      GTK_STATE_FLAG_PRELIGHT | GTK_STATE_FLAG_ACTIVE |
      GTK_STATE_FLAG_FOCUSED | GTK_STATE_FLAG_FOCUS_VISIBLE |
      GTK_STATE_FLAG_FOCUS_WITHIN);
  gtk_widget_unset_state_flags (w, kTransient);
  for (GtkWidget *c = gtk_widget_get_first_child (w); c != nullptr;
       c = gtk_widget_get_next_sibling (c)) {
    clear_widget_tree_transient_states (c);
  }
}

void
app_grid_clear_transient_tile_states (GtkWidget *grid)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return;
  if (GtkRoot *root = gtk_widget_get_root (grid)) {
    if (GTK_IS_WINDOW (root)) {
      GtkWidget *cur = gtk_window_get_focus (GTK_WINDOW (root));
      if (cur != nullptr &&
          (cur == grid || gtk_widget_is_ancestor (cur, grid))) {
        gtk_window_set_focus (GTK_WINDOW (root), nullptr);
      }
      gtk_window_set_focus_visible (GTK_WINDOW (root), FALSE);
    }
  }
  clear_widget_tree_transient_states (grid);
}

bool
app_grid_trigger_long_press_menu_at (GtkWidget *grid,
                                     GtkWidget *coord_widget,
                                     double coord_x, double coord_y)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid) || coord_widget == nullptr)
    return false;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->main_drag == nullptr || !self->query_lower.empty () ||
      self->folder_window != nullptr || self->root_overlay == nullptr) {
    return false;
  }
  // If GTK's GtkGestureDrag is already actively dragging, bail out.
  if (self->main_drag->active)
    return false;
  // If GTK's own drag gesture already opened the long-press menu on this hold,
  // refresh click-suppression and acknowledge so Overview keeps tracking drag
  // handoff and finger-lift suppression seamlessly.
  if (self->main_drag->lp.menu_opened && self->active_menu != nullptr) {
    app_grid_refresh_long_press_suppress_us (grid);
    return true;
  }
  if (self->main_drag->pressed && self->main_drag->lp.has_pending_timer ()) {
    self->main_drag->lp.cancel_timer ();
    on_main_drag_long_press_timeout (self);
    return self->main_drag->lp.menu_opened && self->active_menu != nullptr;
  }

  graphene_point_t src = GRAPHENE_POINT_INIT (static_cast<float> (coord_x),
                                              static_cast<float> (coord_y));
  graphene_point_t dst = GRAPHENE_POINT_INIT (0.f, 0.f);
  if (!gtk_widget_compute_point (coord_widget, self->root_overlay, &src, &dst))
    return false;

  GtkWidget *page_grid = get_active_main_page_grid (self);
  if (page_grid == nullptr)
    return false;
  for (GtkWidget *cell = gtk_widget_get_first_child (page_grid);
       cell != nullptr; cell = gtk_widget_get_next_sibling (cell)) {
    double tx = 0, ty = 0, tw = 0, th = 0;
    if (!widget_bounds_in_ancestor (cell, self->root_overlay, &tx, &ty, &tw,
                                    &th)) {
      continue;
    }
    if (dst.x >= tx && dst.x <= tx + tw && dst.y >= ty && dst.y <= ty + th) {
      GtkWidget *tile = unwrap_tile_btn (cell);
      if (tile == nullptr || !GTK_IS_WIDGET (tile))
        return false;
      winome::mark_widget_long_press_suppress (G_OBJECT (tile),
                                               g_get_monotonic_time ());
      if (auto *tctx = static_cast<TileActionCtx *> (
              g_object_get_data (G_OBJECT (tile), "winome-tile-action"))) {
        show_tile_context_menu (tile, self, tctx->entry, std::string{});
        return true;
      }
      if (auto *fctx = static_cast<FolderTileCtx *> (
              g_object_get_data (G_OBJECT (tile), "winome-folder-action"))) {
        show_folder_context_menu (tile, self, fctx->item);
        return true;
      }
      return false;
    }
  }
  return false;
}

bool
app_grid_is_drag_pressed_or_active (GtkWidget *grid)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return false;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  return self->main_drag != nullptr &&
         (self->main_drag->pressed || self->main_drag->active);
}

bool
app_grid_is_drag_active (GtkWidget *grid)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return false;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  return self->main_drag != nullptr && self->main_drag->active;
}

bool
app_grid_touch_drag_begin (GtkWidget *grid, GtkWidget *coord_widget,
                           double start_x, double start_y,
                           double cur_x, double cur_y)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid) || coord_widget == nullptr)
    return false;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->main_drag == nullptr || !self->query_lower.empty () ||
      self->folder_window != nullptr || self->root_overlay == nullptr) {
    return false;
  }
  graphene_point_t s_in = GRAPHENE_POINT_INIT (static_cast<float> (start_x),
                                               static_cast<float> (start_y));
  graphene_point_t c_in = GRAPHENE_POINT_INIT (static_cast<float> (cur_x),
                                               static_cast<float> (cur_y));
  graphene_point_t s_out{}, c_out{};
  if (!gtk_widget_compute_point (coord_widget, self->root_overlay, &s_in,
                                 &s_out) ||
      !gtk_widget_compute_point (coord_widget, self->root_overlay, &c_in,
                                 &c_out)) {
    return false;
  }
  GtkWidget *page_grid = get_active_main_page_grid (self);
  if (page_grid == nullptr)
    return false;
  cancel_main_drag (self, false);
  for (GtkWidget *cell = gtk_widget_get_first_child (page_grid);
       cell != nullptr; cell = gtk_widget_get_next_sibling (cell)) {
    double tx = 0, ty = 0, tw = 0, th = 0;
    if (!widget_bounds_in_ancestor (cell, self->root_overlay, &tx, &ty, &tw,
                                    &th)) {
      continue;
    }
    if (s_out.x >= tx && s_out.x <= tx + tw && s_out.y >= ty &&
        s_out.y <= ty + th) {
      GtkWidget *tile = unwrap_tile_btn (cell);
      MainDragState *d = self->main_drag;
      if (auto *tctx = static_cast<TileActionCtx *> (
              g_object_get_data (G_OBJECT (tile), "winome-tile-action"))) {
        d->is_folder = false;
        d->item_id = tctx->entry.id;
        d->src_page = tctx->page_idx;
        d->src_index = tctx->slot_idx;
        d->cur_page = tctx->page_idx;
        d->cur_index = tctx->slot_idx;
        d->item = AppGridItem{};
        d->item.kind = AppGridItemKind::App;
        d->item.id = tctx->entry.id;
        d->item.title = tctx->entry.name;
        d->item.app = tctx->entry;
      } else if (auto *fctx = static_cast<FolderTileCtx *> (g_object_get_data (
                     G_OBJECT (tile), "winome-folder-action"))) {
        d->is_folder = true;
        d->item_id = fctx->item.id;
        d->src_page = fctx->page_idx;
        d->src_index = fctx->slot_idx;
        d->cur_page = fctx->page_idx;
        d->cur_index = fctx->slot_idx;
        d->item = fctx->item;
      } else {
        return false;
      }
      d->pressed = true;
      d->active = false;
      d->is_touch = false;
      d->lp.begin_synthetic_drag (self->active_menu != nullptr);
      d->layout_mutated = false;
      d->start_x = s_out.x;
      d->start_y = s_out.y;
      d->grab_off_x = s_out.x - tx;
      d->grab_off_y = s_out.y - ty;
      d->cur_x = s_out.x;
      d->cur_y = s_out.y;
      d->src_tile = tile;
      g_object_add_weak_pointer (
          G_OBJECT (tile), reinterpret_cast<gpointer *> (&d->src_tile));
      on_main_drag_update (nullptr, c_out.x - s_out.x, c_out.y - s_out.y, self);
      if (!d->active) {
        cancel_main_drag (self, false);
        return false;
      }
      return true;
    }
  }
  return false;
}

void
app_grid_touch_drag_update (GtkWidget *grid, GtkWidget *coord_widget,
                            double cur_x, double cur_y)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid) || coord_widget == nullptr)
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->main_drag == nullptr || !self->main_drag->active ||
      self->root_overlay == nullptr) {
    return;
  }
  graphene_point_t c_in = GRAPHENE_POINT_INIT (static_cast<float> (cur_x),
                                               static_cast<float> (cur_y));
  graphene_point_t c_out{};
  if (!gtk_widget_compute_point (coord_widget, self->root_overlay, &c_in,
                                 &c_out)) {
    return;
  }
  on_main_drag_update (nullptr, c_out.x - self->main_drag->start_x,
                       c_out.y - self->main_drag->start_y, self);
}

void
app_grid_touch_drag_end (GtkWidget *grid, GtkWidget *coord_widget,
                         double cur_x, double cur_y, bool cancel)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->main_drag == nullptr ||
      (!self->main_drag->active && !self->main_drag->pressed)) {
    return;
  }
  if (cancel || coord_widget == nullptr || self->root_overlay == nullptr) {
    cancel_main_drag (self, true);
    return;
  }
  graphene_point_t c_in = GRAPHENE_POINT_INIT (static_cast<float> (cur_x),
                                               static_cast<float> (cur_y));
  graphene_point_t c_out{};
  if (!gtk_widget_compute_point (coord_widget, self->root_overlay, &c_in,
                                 &c_out)) {
    cancel_main_drag (self, true);
    return;
  }
  on_main_drag_end (nullptr, c_out.x - self->main_drag->start_x,
                    c_out.y - self->main_drag->start_y, self);
}

void
app_grid_reset_stalled_drag_gesture (GtkWidget *grid)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->main_drag != nullptr && self->main_drag->active)
    return;
  cancel_main_drag (self, false);
  if (self->main_drag_gesture != nullptr) {
    gtk_event_controller_reset (GTK_EVENT_CONTROLLER (self->main_drag_gesture));
  }
}

void
app_grid_refresh_long_press_suppress_us (GtkWidget *grid)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->menu_tile != nullptr && GTK_IS_WIDGET (self->menu_tile)) {
    winome::mark_widget_long_press_suppress (G_OBJECT (self->menu_tile),
                                             g_get_monotonic_time ());
  }
}

bool
app_grid_swipe_begin (GtkWidget *grid, bool is_touchpad,
                      double distance_units, double time_ms)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return false;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  // Route 1:1 horizontal swipes to an open multi-page App Folder when active!
  if (self->folder_window != nullptr) {
    if (self->folder_page_swipe == nullptr ||
        self->folder_pages_stack == nullptr || self->folder_total_pages <= 1 ||
        self->folder_editing_name ||
        (self->folder_drag != nullptr && self->folder_drag->active)) {
      return false;
    }
    app_grid_close_menu (grid);
    std::vector<double> snaps;
    snaps.reserve (static_cast<size_t> (self->folder_total_pages));
    for (int i = 0; i < self->folder_total_pages; ++i)
      snaps.push_back (static_cast<double> (i));
    const double cur_pos = pager_get_pos (self->folder_pages_stack);
    const double dist =
        (distance_units > 1e-4)
            ? distance_units
            : (is_touchpad ? swipe_const::kTouchpadBaseWidth
                           : std::max (static_cast<double> (self->folder_dlg_size) * 0.65,
                                       180.0));
    self->folder_page_swipe_is_touchpad = is_touchpad;
    if (!self->folder_page_swipe->confirm_swipe (
            dist, std::move (snaps), cur_pos,
            static_cast<double> (self->folder_page), false, time_ms)) {
      return false;
    }
    pager_set_swipe_target (self->folder_pages_stack, cur_pos);
    return true;
  }
  if (self->page_swipe == nullptr || self->pages_stack == nullptr ||
      self->total_pages <= 1 ||
      (self->main_drag != nullptr && self->main_drag->active)) {
    return false;
  }
  app_grid_close_menu (grid);
  std::vector<double> snaps;
  snaps.reserve (static_cast<size_t> (self->total_pages));
  for (int i = 0; i < self->total_pages; ++i)
    snaps.push_back (static_cast<double> (i));
  const double cur_pos = pager_get_pos (self->pages_stack);
  const double dist =
      (distance_units > 1e-4)
          ? distance_units
          : (is_touchpad ? swipe_const::kTouchpadBaseWidth
                         : std::max (static_cast<double> (self->avail_w) * 0.65,
                                     240.0));
  self->page_swipe_is_touchpad = is_touchpad;
  if (!self->page_swipe->confirm_swipe (
          dist, std::move (snaps), cur_pos, static_cast<double> (self->page),
          false, time_ms)) {
    return false;
  }
  pager_set_swipe_target (self->pages_stack, cur_pos);
  return true;
}

void
app_grid_swipe_update (GtkWidget *grid, double delta_units, double time_ms)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->folder_page_swipe != nullptr &&
      self->folder_page_swipe->active () &&
      self->folder_pages_stack != nullptr) {
    const double vscale = self->folder_page_swipe_is_touchpad
                              ? swipe_const::kTouchpadVelocityScaleX
                              : 1.0;
    self->folder_page_swipe->update (time_ms, delta_units, vscale);
    pager_set_swipe_target (self->folder_pages_stack,
                            self->folder_page_swipe->visual_progress (0.20));
    return;
  }
  if (self->page_swipe == nullptr || !self->page_swipe->active () ||
      self->pages_stack == nullptr) {
    return;
  }
  const double vscale =
      self->page_swipe_is_touchpad ? swipe_const::kTouchpadVelocityScaleX : 1.0;
  self->page_swipe->update (time_ms, delta_units, vscale);
  pager_set_swipe_target (self->pages_stack,
                          self->page_swipe->visual_progress (0.20));
}

void
app_grid_swipe_end (GtkWidget *grid, double time_ms, bool cancelled)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  if (self->folder_page_swipe != nullptr &&
      self->folder_page_swipe->active () &&
      self->folder_pages_stack != nullptr) {
    const double vel_dist =
        self->folder_page_swipe_is_touchpad
            ? (self->folder_page_swipe->distance () *
               swipe_const::kTouchpadVelocityScaleX)
            : self->folder_page_swipe->distance ();
    const SwipeEndResult res = self->folder_page_swipe->end (
        time_ms, self->folder_page_swipe_is_touchpad, cancelled, vel_dist);
    if (!res.valid)
      return;
    const int target =
        std::clamp (static_cast<int> (std::lround (res.end_progress)), 0,
                    std::max (self->folder_total_pages - 1, 0));
    app_grid_close_menu (GTK_WIDGET (self));
    self->folder_page = target;
    pager_animate_to_spring (self->folder_pages_stack, target,
                             res.velocity_per_sec);
    folder_update_page_controls (self);
    return;
  }
  if (self->page_swipe == nullptr || !self->page_swipe->active () ||
      self->pages_stack == nullptr) {
    return;
  }
  const double vel_dist =
      self->page_swipe_is_touchpad
          ? (self->page_swipe->distance () * swipe_const::kTouchpadVelocityScaleX)
          : self->page_swipe->distance ();
  const SwipeEndResult res =
      self->page_swipe->end (time_ms, self->page_swipe_is_touchpad, cancelled,
                             vel_dist);
  if (!res.valid)
    return;
  const int target = std::clamp (static_cast<int> (std::lround (res.end_progress)),
                                 0, std::max (self->total_pages - 1, 0));
  app_grid_close_menu (GTK_WIDGET (self));
  self->page = target;
  pager_animate_to_spring (self->pages_stack, target, res.velocity_per_sec);
  update_page_controls (self);
}

bool
app_grid_is_swiping (GtkWidget *grid)
{
  if (grid == nullptr || !GTK_IS_WIDGET (grid))
    return false;
  WinomeAppGrid *self = WINOME_APP_GRID (grid);
  return (self->page_swipe != nullptr && self->page_swipe->active ()) ||
         (self->folder_page_swipe != nullptr &&
          self->folder_page_swipe->active ());
}

}  // namespace winome
