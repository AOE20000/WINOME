// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Hardware-accelerated DirectComposition wallpaper card layer for Activities
// Overview. Uploads native-resolution wallpaper surfaces to GPU VRAM once and
// animates workspace card geometry, crop/scale transforms, rounded corners,
// and opacity purely via IDCompositionDevice::Commit() (<0.1ms/frame) so GTK4
// never performs 20+ MB/frame CPU Cairo full-redraws during multi-monitor
// Overview transitions.

#pragma once

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#ifndef WINOME_NO_GLIB
#include <cairo.h>
#include <gdk/gdk.h>
#else
struct _cairo_surface;
using cairo_surface_t = _cairo_surface;
struct _GdkTexture;
using GdkTexture = _GdkTexture;
#endif

namespace winome {

struct DCompTransform2D {
  float sx = 1.0f;
  float sy = 1.0f;
  float tx = 0.0f;
  float ty = 0.0f;
};

// Pure helper computing the 2D affine scale+translate mapping a texture of size
// (tex_w, tex_h) onto monitor-local physical pixels (draw_x, draw_y, draw_w, draw_h).
inline DCompTransform2D compute_dcomp_wallpaper_transform(float draw_x,
                                                          float draw_y,
                                                          float draw_w,
                                                          float draw_h,
                                                          int tex_w,
                                                          int tex_h) {
  DCompTransform2D out{};
  if (tex_w > 0 && tex_h > 0 && draw_w > 0.0f && draw_h > 0.0f) {
    out.sx = draw_w / static_cast<float>(tex_w);
    out.sy = draw_h / static_cast<float>(tex_h);
    out.tx = draw_x;
    out.ty = draw_y;
  }
  return out;
}

// Clamp rounded-corner radius to a valid non-negative value <= half card extent.
inline float clamp_dcomp_corner_radius(float radius_px,
                                       float card_w,
                                       float card_h) {
  if (radius_px <= 0.5f || card_w <= 0.0f || card_h <= 0.0f)
    return 0.0f;
  return std::min({radius_px, card_w * 0.5f, card_h * 0.5f});
}

// Pure helper computing the workarea-cropped source rectangle inside a
// top-level WorkerW/Progman live wallpaper host window for a specific monitor.
// Aligns the live wallpaper pixel-for-pixel below the top panel at t=0.
inline RECT compute_dwm_live_wallpaper_source_rect(const RECT& host_rect,
                                                   const RECT& monitor_rect,
                                                   int src_w,
                                                   int src_h,
                                                   int panel_height_px) {
  RECT out{0, 0, 0, 0};
  if (src_w <= 0 || src_h <= 0)
    return out;
  const int host_w = static_cast<int>(host_rect.right - host_rect.left);
  const int host_h = static_cast<int>(host_rect.bottom - host_rect.top);
  int l = 0, t = 0, r = src_w, b = src_h;
  if (host_w > 0 && host_h > 0) {
    const double sx = static_cast<double>(src_w) / static_cast<double>(host_w);
    const double sy = static_cast<double>(src_h) / static_cast<double>(host_h);
    l = std::clamp(
        static_cast<int>(std::lround((monitor_rect.left - host_rect.left) * sx)),
        0, src_w - 1);
    t = std::clamp(
        static_cast<int>(std::lround((monitor_rect.top - host_rect.top) * sy)),
        0, src_h - 1);
    r = std::clamp(
        static_cast<int>(std::lround((monitor_rect.right - host_rect.left) * sx)),
        l + 1, src_w);
    b = std::clamp(
        static_cast<int>(std::lround((monitor_rect.bottom - host_rect.top) * sy)),
        t + 1, src_h);
  }
  const int mon_h = static_cast<int>(monitor_rect.bottom - monitor_rect.top);
  if (panel_height_px > 0 && mon_h > 0 && b > t + 1) {
    const double src_mon_h = static_cast<double>(b - t);
    const int inset = static_cast<int>(
        std::lround(src_mon_h * (static_cast<double>(panel_height_px) /
                                 static_cast<double>(mon_h))));
    if (inset > 0)
      t = std::min(b - 1, t + inset);
  }
  out.left = l;
  out.top = t;
  out.right = r;
  out.bottom = b;
  return out;
}

// Given a DWM thumbnail whose full unclipped source region is @base_src (e.g.
// one monitor's workarea inside a multi-monitor WorkerW) and whose unclipped
// destination rect is @full_dest, remap any occlusion-clipped @clipped_dest
// into the matching proportional sub-rectangle of @base_src.
inline RECT remap_dwm_sub_source_rect(const RECT& base_src,
                                      const RECT& full_dest,
                                      const RECT& clipped_dest) {
  const LONG fw = full_dest.right - full_dest.left;
  const LONG fh = full_dest.bottom - full_dest.top;
  const LONG sw = base_src.right - base_src.left;
  const LONG sh = base_src.bottom - base_src.top;
  if (fw <= 0 || fh <= 0 || sw <= 0 || sh <= 0)
    return base_src;
  const double sx = static_cast<double>(sw) / static_cast<double>(fw);
  const double sy = static_cast<double>(sh) / static_cast<double>(fh);
  RECT out{};
  out.left = std::clamp(
      base_src.left +
          static_cast<LONG>(std::lround((clipped_dest.left - full_dest.left) * sx)),
      base_src.left, base_src.right - 1);
  out.top = std::clamp(
      base_src.top +
          static_cast<LONG>(std::lround((clipped_dest.top - full_dest.top) * sy)),
      base_src.top, base_src.bottom - 1);
  out.right = std::clamp(
      base_src.left +
          static_cast<LONG>(std::lround((clipped_dest.right - full_dest.left) * sx)),
      out.left + 1, base_src.right);
  out.bottom = std::clamp(
      base_src.top +
          static_cast<LONG>(std::lround((clipped_dest.bottom - full_dest.top) * sy)),
      out.top + 1, base_src.bottom);
  return out;
}

struct DCompCardDesc {
  // Card clip bounds in monitor-local physical pixels (0,0 = monitor top-left).
  float left = 0.0f;
  float top = 0.0f;
  float right = 0.0f;
  float bottom = 0.0f;
  float radius_px = 0.0f;
  float shadow_alpha = 0.0f;  // 0..1 continuous outer shadow opacity (Item 23/47)

  // Wallpaper image draw rect in monitor-local physical pixels.
  float draw_x = 0.0f;
  float draw_y = 0.0f;
  float draw_w = 0.0f;
  float draw_h = 0.0f;
  bool needs_bg_fill = false;
  bool repeat_tile = false;
  bool highlight_border = false;
  uint32_t bg_rgb = 0x222226u;
  uint32_t backdrop_rgb = 0x222226u;  // Overview backdrop color for corner masks

  // Static native-resolution pre-decoded Cairo RGB24 wallpaper surface.
  uint64_t surface_key = 0;
  cairo_surface_t* cairo_surface = nullptr;
  int source_w = 0;  // Original unscaled pixel dimensions for Tile/Center
  int source_h = 0;

  // Native DWM live-wallpaper source (e.g. WorkerW hosting Wallpaper Engine /
  // Lively / Sucrose). Rendered directly at 60/120Hz via DwmRegisterThumbnail
  // on live_hwnd() underneath dcomp_hwnd() with GPU antialiased corner masks.
  HWND live_dwm_hwnd = nullptr;
  RECT live_dwm_host_rect{};
  RECT live_dwm_monitor_rect{};
  int live_dwm_panel_height = 0;

  // Optional live wallpaper BGRX frame (Stage A GPU upload without GTK redraw).
  bool is_live = false;
  bool use_live_gpu_surface = false;  // Stage B: zero-copy cross-process DComp surface
  uint64_t live_seq = 0;
  const uint8_t* live_bgrx = nullptr;
  int live_w = 0;
  int live_h = 0;
  int live_stride = 0;
};

// Pure Z-order clamp helper for Overview's GTK HWND when a visible topmost
// DirectComposition wallpaper/thumbnail overlay HWND sits directly above it.
// Returns the required hwndInsertAfter (never allowing m_hwnd above own_dcomp).
inline HWND resolve_overview_dcomp_insert_after(HWND requested_after,
                                                HWND own_dcomp,
                                                bool own_dcomp_visible_topmost,
                                                bool* out_override) {
  if (out_override)
    *out_override = false;
  if (own_dcomp_visible_topmost && own_dcomp != nullptr) {
    if (requested_after != own_dcomp) {
      if (out_override)
        *out_override = true;
      return own_dcomp;
    }
  }
  return requested_after;
}

struct DCompCornerMaskRect {
  float left = 0.0f;
  float top = 0.0f;
  float right = 0.0f;
  float bottom = 0.0f;
  float radius_px = 0.0f;
  uint32_t backdrop_rgb = 0x222226u;
};

// Pure helper (unit-tested): determines whether a workspace card's 9-slice
// drop shadow must composite ABOVE clip_visual (required for native DWM live
// wallpaper cards where opaque corner spandrel masks live inside clip_visual
// so the shadow wraps smoothly across the spandrels without a right-angle
// notch) vs BELOW clip_visual (static hardware-clipped rounded cards).
inline bool dcomp_card_shadow_above_clip(bool using_live_dwm) {
  return using_live_dwm;
}

class DCompWallpaperLayer {
 public:
  DCompWallpaperLayer();
  ~DCompWallpaperLayer();

  DCompWallpaperLayer(const DCompWallpaperLayer&) = delete;
  DCompWallpaperLayer& operator=(const DCompWallpaperLayer&) = delete;

  // Create (or resize) the click-through DirectComposition overlay HWND for
  // @mon_rect. Returns false if DirectComposition/D3D11 is unavailable so the
  // caller seamlessly falls back to GTK4 Cairo rendering.
  bool ensure_created(const RECT& mon_rect);
  void destroy();

  void set_bounds(const RECT& mon_rect);
  void set_visible(bool visible, HWND insert_after = nullptr);
  void set_opacity(float opacity);

  // Stage B: Bind a duplicated cross-process DirectComposition surface handle
  // (backed by winome-worker's flip-model DXGI composition swapchain). Takes
  // ownership of @local_surface_handle and closes it immediately after
  // IDCompositionDevice::CreateSurfaceFromHandle() acquires DComp's reference.
  bool set_live_gpu_surface(HANDLE local_surface_handle,
                            int width,
                            int height,
                            uint64_t seq);
  void clear_live_gpu_surface();
  bool has_live_gpu_surface() const;

  // Update all workspace wallpaper cards and optionally commit atomically on GPU.
  // Pass @commit=false when updating multiple monitors in lockstep and follow
  // with a single dcomp_wallpaper_commit_all() call per VBlank.
  // Returns false if the GPU device was lost (caller should fall back to Cairo).
  bool update_cards(const std::vector<DCompCardDesc>& cards,
                    bool commit = true);

  // Pre-upload cached App Grid / Thumbs surfaces to DirectComposition at idle
  // (without attaching their visuals) so double Win-key -> App Grid never pays
  // a multi-megabyte GPU upload mid-animation.
  bool preupload_app_grid_overlay(cairo_surface_t* cairo_surface,
                                  uint64_t surface_version);
  bool preupload_thumbs_overlay(cairo_surface_t* cairo_surface,
                                uint64_t surface_version);

  // Hardware-accelerated App Grid transition quad (slides & fades a cached
  // premultiplied ARGB32 Cairo surface behind the workspace cards on GPU so
  // WINDOW_PICKER <-> APP_GRID and APP_GRID -> HIDDEN avoid 10-14ms/frame
  // full-screen GTK4 Cairo full-redraw rasterizations).
  bool set_app_grid_overlay(cairo_surface_t* cairo_surface,
                            uint64_t surface_version,
                            float clip_x,
                            float clip_y,
                            float clip_w,
                            float clip_h,
                            float slide_y_px,
                            float opacity,
                            bool commit = true);
  void clear_app_grid_overlay(bool commit = true);

  // Hardware-accelerated workspace-thumbnails transition quad (scales, slides,
  // and fades a cached premultiplied ARGB32 Cairo snapshot of WinomeThumbs on
  // GPU during WINDOW_PICKER <-> APP_GRID with zero GTK4 full-screen redraws).
  bool set_thumbs_overlay(cairo_surface_t* cairo_surface,
                          uint64_t surface_version,
                          float dst_x,
                          float dst_y,
                          float dst_w,
                          float dst_h,
                          float scale,
                          float translate_y_px,
                          float opacity,
                          bool commit = true);
  void clear_thumbs_overlay(bool commit = true);

  // GPU antialiased rounded-corner masks in th_layer (strictly above m_hwnd's
  // live DWM workspace-thumbnail pills and strictly below cards_layer) so
  // native DWM live-wallpaper workspace thumbnails keep crisp rounded corners.
  bool update_thumb_corner_masks(const std::vector<DCompCornerMaskRect>& rects,
                                 bool commit = true);
  void clear_thumb_corner_masks(bool commit = true);

  HWND hwnd() const;
  // Companion live-wallpaper DWM thumbnail host HWND (sits directly below
  // hwnd() and directly above Overview's GTK m_hwnd when active).
  HWND live_hwnd() const;
  bool is_active() const;
  bool has_live_dwm_wallpaper() const;
  // True when all 4 permanent root_visual anchor containers (app_grid_layer <
  // thumbs_layer < cards_layer < chrome_layer) are initialized (#62 Stage 3).
  bool has_all_anchor_layers() const;
  // Release any registered live-wallpaper DWM thumbnails and hide live_hwnd().
  void clear_live_dwm_wallpaper();

 private:
  struct Impl;
  Impl* impl_ = nullptr;
};

// Canonical bottom-to-top permanent anchor layer hierarchy inside
// DCompWallpaperLayer::root_visual (#62 Stage 3).
enum class DCompRootLayerAnchor : uint8_t {
  AppGrid = 0,
  Thumbs = 1,
  Cards = 2,
  Chrome = 3,
};

inline std::vector<DCompRootLayerAnchor> dcomp_root_layer_anchor_order() {
  return {
      DCompRootLayerAnchor::AppGrid,
      DCompRootLayerAnchor::Thumbs,
      DCompRootLayerAnchor::Cards,
      DCompRootLayerAnchor::Chrome,
  };
}

// Single lightweight click-through DirectComposition L5 overlay host replacing
// 4 separate top-level GTK4 GtkWindows (icon, caption, dash label, remote
// workspace badges) with 1 zero-swapchain HWND and 4 independent GPU child
// visuals (#62 Stage 3).
class DCompOverviewChromeHost {
 public:
  enum class Slot : uint8_t {
    WindowBorder = 0,
    ThumbBadges = 1,
    DashLabel = 2,
    Caption = 3,
    Icon = 4,
    DragIcon = 5,
    Count = 6,
  };

  DCompOverviewChromeHost();
  ~DCompOverviewChromeHost();
  DCompOverviewChromeHost(const DCompOverviewChromeHost&) = delete;
  DCompOverviewChromeHost& operator=(const DCompOverviewChromeHost&) = delete;

  // Upload a premultiplied Cairo ARGB32 surface into @slot. Only call when
  // visual content changes; subsequent moves/fades are pure GPU operations.
  bool set_slot_surface(Slot slot, cairo_surface_t* cairo_surface);

  // Position and set GPU opacity for @slot at global screen coordinates.
  // Automatically shows/bounds the single L5 HWND and registers it in
  // ShellLayerManager (L5_OverviewChrome).
  bool show_slot(Slot slot,
                 int screen_x,
                 int screen_y,
                 int phys_w,
                 int phys_h,
                 float opacity);

  void hide_slot(Slot slot);
  void hide_all();
  bool is_slot_visible(Slot slot) const;
  bool any_visible() const;
  RECT slot_screen_rect(Slot slot) const;
  HWND hwnd() const;
  void destroy();

 private:
  struct Impl;
  Impl* impl_ = nullptr;
};

// Lightweight hardware-accelerated DirectComposition fade-out surface for
// transient popovers (e.g. Calendar / Quick Settings / Tray menus) so their
// 150ms fade-out animates purely on GPU (~0.02ms/frame) instead of re-rasterizing
// an 800x600 GTK4 Cairo widget tree on CPU concurrently with Overview animations.
class DCompFadeOverlay {
 public:
  DCompFadeOverlay();
  ~DCompFadeOverlay();
  DCompFadeOverlay(const DCompFadeOverlay&) = delete;
  DCompFadeOverlay& operator=(const DCompFadeOverlay&) = delete;

  bool show_surface(cairo_surface_t* cairo_surface,
                    const RECT& screen_rect,
                    float opacity,
                    HWND insert_after = HWND_TOPMOST);
  bool set_opacity(float opacity);
  void hide();
  void destroy();
  bool is_visible() const;

 private:
  struct Impl;
  Impl* impl_ = nullptr;
};

// Global L1/L5 GPU icon drag-ghost helpers backed by DCompOverviewChromeHost
// (Item #67 Scheme 1): renders dragged App Grid / Dash / Search icons strictly
// above L6a (workspace cards & main DWM thumbnails), L6b (live wallpaper),
// L6c (top thumbs & mini DWM thumbnails), and L5 (folder dialogs) across all
// monitors with zero extra HWNDs.
void dcomp_chrome_register_global_host(DCompOverviewChromeHost* host);
bool dcomp_drag_icon_ghost_set_surface(cairo_surface_t* cairo_surface);
bool dcomp_drag_icon_ghost_set_texture(GdkTexture* texture,
                                       int icon_px,
                                       int scale);
bool dcomp_drag_icon_ghost_show(int screen_cx,
                                int screen_cy,
                                int phys_w,
                                int phys_h,
                                float opacity = 1.0f);
void dcomp_drag_icon_ghost_hide();
bool dcomp_drag_icon_ghost_is_available();

// Commit pending DirectComposition visual updates across all monitors in one
// atomic GPU call (used after batched update_cards(..., /*commit=*/false)).
bool dcomp_wallpaper_commit_all();

// Clear cached GPU wallpaper surfaces (e.g. when wallpapers reload or shrink).
void dcomp_wallpaper_clear_surface_cache();

// Release the shared DirectComposition / D3D11 device on shell shutdown.
void dcomp_wallpaper_shutdown();

}  // namespace winome
