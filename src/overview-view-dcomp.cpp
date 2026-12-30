// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// OverviewView monitor/wallpaper resolution, DComp GPU wallpaper & overlay
// synchronization, hover scale/opacity animation, and WinomeWorkspaceBg
// rendering extracted from overview.cpp (Item #65 Stage 5).

#include "overview-internal.h"

namespace winome {
namespace ov_detail {

HMONITOR OverviewView::resolve_monitor () const
{
  if (is_valid_monitor (m_monitor))
    return m_monitor;
  HMONITOR active = monitor_manager_active_monitor ();
  if (is_valid_monitor (active))
    return active;
  if (g_panel_hwnd != nullptr && IsWindow (g_panel_hwnd))
    return MonitorFromWindow (g_panel_hwnd, MONITOR_DEFAULTTOPRIMARY);
  return MonitorFromPoint (POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
}

HWND OverviewView::panel_hwnd_for_view () const
{
  HMONITOR mon = resolve_monitor ();
  if (HWND managed = monitor_manager_panel_for_monitor (mon))
    return managed;
  if (g_panel_hwnd != nullptr && IsWindow (g_panel_hwnd) &&
      MonitorFromWindow (g_panel_hwnd, MONITOR_DEFAULTTONEAREST) == mon) {
    return g_panel_hwnd;
  }
  return nullptr;
}

int OverviewView::resolve_panel_inset () const
{
  HWND ph = panel_hwnd_for_view ();
  if (ph == nullptr || !IsWindow (ph))
    return 0;
  RECT pr{};
  if (IsWindowVisible (ph) && GetWindowRect (ph, &pr) && pr.bottom > pr.top)
    return pr.bottom - pr.top;
  return std::max (winome_shell_panel_height (), 0);
}

bool OverviewView::is_open () const
{
  return m_window != nullptr && gtk_widget_get_visible (m_window) &&
         m_target_state != ControlsState::HIDDEN;
}

bool OverviewView::is_visible_or_animating () const
{
  return m_opening_in_progress || m_start_anim_on_uncloak ||
         m_pending_finish_hide ||
         (m_window != nullptr && gtk_widget_get_visible (m_window)) ||
         m_anim.source != 0;
}

bool OverviewView::requires_panel_visible () const
{
  return winome::overview_view_requires_panel_visible (
      is_open (), m_opening_in_progress);
}

bool OverviewView::is_busy_for_live_refresh () const
{
  return !m_placed || m_opening_in_progress || m_pending_reveal ||
         m_uncloak_on_after_paint || m_cloaked_for_open ||
         m_anim.source != 0 || m_switch_source != 0 ||
         m_swipe_v_active || m_swipe_h_active || m_swipe_peek_active ||
         m_peek_snap_source != 0 || m_search_fade_source != 0 ||
         m_drag_active || m_drag_slot >= 0 ||
         m_drag_snapback_source != 0 || m_drag_tick_source != 0;
}

HWND OverviewView::dcomp_hwnd () const
{
  return (!m_dcomp_failed && m_dcomp_layer && m_dcomp_layer->is_active ())
             ? m_dcomp_layer->hwnd ()
             : nullptr;
}

HWND OverviewView::live_wp_hwnd () const
{
  return (!m_dcomp_failed && m_dcomp_layer && m_dcomp_layer->is_active ())
             ? m_dcomp_layer->live_hwnd ()
             : nullptr;
}

HWND OverviewView::lowest_dcomp_overlay_hwnd () const
{
  HWND lh = live_wp_hwnd ();
  if (is_visible_hwnd (lh) &&
      (GetWindowLongPtrW (lh, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
    return lh;
  }
  HWND dh = dcomp_hwnd ();
  if (is_visible_hwnd (dh) &&
      (GetWindowLongPtrW (dh, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
    return dh;
  }
  return nullptr;
}

bool OverviewView::is_dcomp_wallpaper_active () const
{
  return dcomp_hwnd () != nullptr;
}

HWND OverviewView::slot_thumb_host_hwnd () const
{
  HWND dh = dcomp_hwnd ();
  return (dh != nullptr) ? dh : m_hwnd;
}

bool OverviewView::is_dcomp_prewarmed () const
{
  return m_dcomp_failed || (m_dcomp_layer && m_dcomp_layer->is_active ());
}

void OverviewView::prewarm_dcomp_layer ()
{
  if (is_dcomp_prewarmed ())
    return;
  HMONITOR monitor = resolve_monitor ();
  if (monitor == nullptr)
    return;
  m_monitor = monitor;
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  if (!GetMonitorInfoW (monitor, &mi))
    return;
  const int panel_height = resolve_panel_inset ();
  const RECT ov_rc = compute_overview_hwnd_rect (mi.rcMonitor, panel_height);
  if (ov_rc.right <= ov_rc.left || ov_rc.bottom <= ov_rc.top)
    return;
  ensure_dcomp_layer_for_rect (ov_rc);
}

void OverviewView::ensure_dcomp_layer_for_rect (const RECT &ov_rc)
{
  if (m_dcomp_failed)
    return;
  const bool was_active = (m_dcomp_layer && m_dcomp_layer->is_active ());
  if (!m_dcomp_layer)
    m_dcomp_layer = std::make_unique<winome::DCompWallpaperLayer> ();
  if (!m_dcomp_layer->ensure_created (ov_rc)) {
    g_print ("[ov-dcomp] GPU wallpaper layer unavailable mon=%p; falling back to Cairo\n",
             static_cast<void *> (m_monitor));
    m_dcomp_failed = true;
    m_dcomp_layer.reset ();
  } else {
    if (m_cloaked_for_open) {
      if (HWND dh = dcomp_hwnd ())
        set_hwnd_cloaked (dh, true);
      if (HWND lh = live_wp_hwnd ())
        set_hwnd_cloaked (lh, true);
    }
    if (!was_active) {
      g_print ("[ov-dcomp] GPU wallpaper layer active mon=%p hwnd=%p\n",
               static_cast<void *> (m_monitor),
               static_cast<void *> (m_dcomp_layer->hwnd ()));
    }
  }
}

void OverviewView::set_ws_bg_opacity (double op)
{
  const double clamped = std::clamp (op, 0.0, 1.0);
  if (is_dcomp_wallpaper_active ()) {
    m_dcomp_layer->set_opacity (static_cast<float> (clamped));
  } else if (m_ws_bg != nullptr) {
    gtk_widget_set_opacity (m_ws_bg, clamped);
  }
}

HWND OverviewView::dcomp_insert_after_anchor () const
{
  HWND panel = panel_hwnd_for_view ();
  HWND after =
      (panel != nullptr && IsWindow (panel) && IsWindowVisible (panel) &&
       (GetWindowLongPtrW (panel, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0)
          ? panel
          : HWND_TOPMOST;
  HWND chrome_layers[] = {active_folder_hwnd (), g_chrome_hwnd,
                          l5_chrome_hwnd ()};
  for (HWND h : chrome_layers) {
    if (is_visible_hwnd (h) &&
        (GetWindowLongPtrW (h, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) {
      after = h;
    }
  }
  return after;
}

void OverviewView::set_ws_bg_visible (bool vis)
{
  if (is_dcomp_wallpaper_active ()) {
    HWND anchor = vis ? dcomp_insert_after_anchor () : nullptr;
    m_dcomp_layer->set_visible (vis, anchor);
    if (m_ws_bg != nullptr)
      gtk_widget_set_visible (m_ws_bg, FALSE);
    if (vis && is_visible_hwnd (m_hwnd)) {
      HWND low = lowest_dcomp_overlay_hwnd ();
      if (low != nullptr && GetWindow (m_hwnd, GW_HWNDPREV) != low)
        restack_locked ();
    }
  } else if (m_ws_bg != nullptr) {
    gtk_widget_set_visible (m_ws_bg, vis ? TRUE : FALSE);
  }
}

bool OverviewView::sync_dcomp_wallpaper_cards ()
{
  if (!is_dcomp_wallpaper_active ())
    return false;

  const int scale =
      m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                          : 1;
  const RECT single_fallback[1] = {m_bg_cur};
  const RECT *boxes =
      !m_ws_cur_boxes.empty () ? m_ws_cur_boxes.data () : single_fallback;
  const int box_count =
      !m_ws_cur_boxes.empty () ? static_cast<int> (m_ws_cur_boxes.size ()) : 1;
  const RECT virtual_rc = {
      GetSystemMetrics (SM_XVIRTUALSCREEN),
      GetSystemMetrics (SM_YVIRTUALSCREEN),
      GetSystemMetrics (SM_XVIRTUALSCREEN) + GetSystemMetrics (SM_CXVIRTUALSCREEN),
      GetSystemMetrics (SM_YVIRTUALSCREEN) + GetSystemMetrics (SM_CYVIRTUALSCREEN),
  };
  const double wa_h_px =
      std::max<double> (m_bg_full.bottom - m_bg_full.top, 1.0);
  const double panel_ratio =
      (m_panel_height > 0)
          ? (static_cast<double> (m_panel_height) / wa_h_px)
          : 0.0;

  const bool peeking_remote = is_remote_peek_active ();
  const winome::LiveWallpaperTarget &active_live_dwm =
      peeking_remote ? m_peek_live_dwm_target : m_live_dwm_target;
  const bool use_live_dwm_view =
      active_live_dwm.active && active_live_dwm.capture_hwnd != nullptr &&
      IsWindow (active_live_dwm.capture_hwnd);
  RECT live_dwm_host_rc = active_live_dwm.host_rect;
  if (use_live_dwm_view)
    GetWindowRect (active_live_dwm.capture_hwnd, &live_dwm_host_rc);

  const bool use_out_live_dwm =
      m_peek_out_live_dwm_target.active &&
      m_peek_out_live_dwm_target.capture_hwnd != nullptr &&
      IsWindow (m_peek_out_live_dwm_target.capture_hwnd);
  RECT out_live_dwm_host_rc = m_peek_out_live_dwm_target.host_rect;
  if (use_out_live_dwm)
    GetWindowRect (m_peek_out_live_dwm_target.capture_hwnd,
                   &out_live_dwm_host_rc);

  std::vector<winome::DCompCardDesc> cards;
  cards.reserve (static_cast<size_t> (box_count) + m_ws_peek_out_cur.size ());

  auto append_card_for = [&] (const RECT &b, int d,
                              const WorkspaceWallpaperSlot *override_slot,
                              bool is_outgoing) {
    if (b.right <= m_bg_full.left || b.left >= m_bg_full.right ||
        b.bottom <= m_bg_full.top || b.top >= m_bg_full.bottom) {
      // Emit a zero-size placeholder so subsequent workspace cards keep
      // stable DComp/DWM slot indices across horizontal scrolls & switches
      // (eliminating live-wallpaper thumbnail slot swaps and flicker).
      cards.push_back (winome::DCompCardDesc{});
      return;
    }
    const float rx = static_cast<float> (b.left - m_bg_full.left);
    const float ry = static_cast<float> (b.top - m_bg_full.top);
    const float rw = static_cast<float> (b.right - b.left);
    const float rh = static_cast<float> (b.bottom - b.top);
    if (rw <= 0.5f || rh <= 0.5f) {
      cards.push_back (winome::DCompCardDesc{});
      return;
    }

    winome::DCompCardDesc card{};
    card.left = rx;
    card.top = ry;
    card.right = rx + rw;
    card.bottom = ry + rh;
    card.radius_px =
        (m_bg_radius > 0.5) ? static_cast<float> (m_bg_radius * scale) : 0.0f;
    if (m_bg_radius > 0.5) {
      const double denom = std::max (m_radius_picker, 1.0);
      card.shadow_alpha = static_cast<float> (
          std::clamp (m_bg_radius / denom, 0.0, 1.0));
    } else {
      card.shadow_alpha = 0.0f;
    }
    card.backdrop_rgb = 0x222226u;
    // Upstream GNOME never draws a drag-highlight border around the main
    // workspace cards; drop target feedback lives on the workspace thumbnails
    // strip (WinomeThumbs / m_thumbs).
    card.highlight_border = false;

    const bool card_live_dwm =
        is_outgoing ? use_out_live_dwm : use_live_dwm_view;
    if (card_live_dwm) {
      if (is_outgoing) {
        card.live_dwm_hwnd = m_peek_out_live_dwm_target.capture_hwnd;
        card.live_dwm_host_rect = out_live_dwm_host_rc;
        card.live_dwm_monitor_rect = m_peek_out_mon_rect;
        card.live_dwm_panel_height =
            (m_peek_out_panel_height > 0) ? m_peek_out_panel_height
                                          : m_panel_height;
      } else {
        card.live_dwm_hwnd = active_live_dwm.capture_hwnd;
        card.live_dwm_host_rect = live_dwm_host_rc;
        card.live_dwm_monitor_rect =
            peeking_remote ? m_content_mon_rect : m_mon_rect;
        card.live_dwm_panel_height =
            (peeking_remote && m_peek_panel_height > 0) ? m_peek_panel_height
                                                        : m_panel_height;
      }
    }

    const bool use_live_gpu =
        !is_outgoing && !peeking_remote && !card_live_dwm &&
        g_using_live_wallpaper && g_live_wallpaper_owner == this &&
        g_live_wallpaper_gpu_active && g_live_wallpaper_gpu_w > 0 &&
        g_live_wallpaper_gpu_h > 0 && m_dcomp_layer &&
        m_dcomp_layer->has_live_gpu_surface ();
    const bool use_live_shm =
        !is_outgoing && !peeking_remote && !card_live_dwm && !use_live_gpu &&
        g_using_live_wallpaper && g_live_wallpaper_owner == this &&
        !g_live_wallpaper_bgrx.empty () && g_live_wallpaper_bgrx_w > 0 &&
        g_live_wallpaper_bgrx_h > 0;
    const bool use_live = (use_live_gpu || use_live_shm);
    const WorkspaceWallpaperSlot *ws_slot =
        is_outgoing
            ? override_slot
            : (override_slot != nullptr
                   ? override_slot
                   : (!use_live ? slot_for_desktop_index (d) : nullptr));
    const RECT &wp_mon_rect =
        is_outgoing
            ? m_peek_out_mon_rect
            : (peeking_remote && m_content_mon_rect.right > m_content_mon_rect.left
                   ? m_content_mon_rect
                   : m_mon_rect);
    const double wp_mon_w =
        std::max<double> (wp_mon_rect.right - wp_mon_rect.left, 1.0);
    const double wp_mon_h =
        std::max<double> (wp_mon_rect.bottom - wp_mon_rect.top, 1.0);
    uint32_t bg_rgb = 0;
    if (ws_slot != nullptr) {
      bg_rgb = ws_slot->resolved.color_rgb;
    } else {
      DWORD c = GetSysColor (COLOR_DESKTOP);
      bg_rgb = (static_cast<uint32_t> (GetRValue (c)) << 16) |
               (static_cast<uint32_t> (GetGValue (c)) << 8) |
               static_cast<uint32_t> (GetBValue (c));
      if (bg_rgb == 0)
        bg_rgb = 0x222226u;
    }
    card.bg_rgb = bg_rgb;

    const auto &fb_resolved = overview_fallback_wallpaper_resolved ();
    const auto &fb_asset = overview_fallback_wallpaper_asset ();
    const WallpaperFit wp_fit =
        use_live
            ? WallpaperFit::Fill
            : (ws_slot != nullptr ? ws_slot->resolved.fit
                                  : fb_resolved.fit);

    if (use_live_gpu) {
      WallpaperDrawRect wr = compute_workarea_wallpaper_draw_rect_for_fit (
          rx, ry, rw, rh, static_cast<double> (g_live_wallpaper_gpu_w),
          static_cast<double> (g_live_wallpaper_gpu_h), panel_ratio, wp_fit,
          wp_mon_w, wp_mon_h, &wp_mon_rect, &virtual_rc);
      card.is_live = true;
      card.use_live_gpu_surface = true;
      card.live_seq = g_live_wallpaper_gpu_seq;
      card.draw_x = static_cast<float> (wr.x);
      card.draw_y = static_cast<float> (wr.y);
      card.draw_w = static_cast<float> (wr.w);
      card.draw_h = static_cast<float> (wr.h);
      card.needs_bg_fill = wr.needs_bg_fill;
      card.repeat_tile = wr.repeat_tile;
    } else if (use_live_shm) {
      WallpaperDrawRect wr = compute_workarea_wallpaper_draw_rect_for_fit (
          rx, ry, rw, rh, static_cast<double> (g_live_wallpaper_bgrx_w),
          static_cast<double> (g_live_wallpaper_bgrx_h), panel_ratio, wp_fit,
          wp_mon_w, wp_mon_h, &wp_mon_rect, &virtual_rc);
      card.is_live = true;
      card.live_seq = g_live_wallpaper_seq;
      card.live_bgrx = g_live_wallpaper_bgrx.data ();
      card.live_w = g_live_wallpaper_bgrx_w;
      card.live_h = g_live_wallpaper_bgrx_h;
      card.live_stride = g_live_wallpaper_bgrx_stride;
      card.draw_x = static_cast<float> (wr.x);
      card.draw_y = static_cast<float> (wr.y);
      card.draw_w = static_cast<float> (wr.w);
      card.draw_h = static_cast<float> (wr.h);
      card.needs_bg_fill = wr.needs_bg_fill;
      card.repeat_tile = wr.repeat_tile;
    } else {
      const std::shared_ptr<WallpaperAsset> *asset_ptr = nullptr;
      if (ws_slot != nullptr &&
          ws_slot->resolved.kind == winome::WallpaperKind::Image &&
          ws_slot->asset) {
        asset_ptr = &ws_slot->asset;
      } else if (ws_slot == nullptr &&
                 fb_resolved.kind != winome::WallpaperKind::SolidColor &&
                 fb_asset) {
        asset_ptr = &fb_asset;
      }
      if (asset_ptr != nullptr && (*asset_ptr)->full_cairo != nullptr) {
        cairo_surface_t *cs = (*asset_ptr)->full_cairo;
        const double tw =
            static_cast<double> (cairo_image_surface_get_width (cs));
        const double th =
            static_cast<double> (cairo_image_surface_get_height (cs));
        const double src_w =
            ((*asset_ptr)->source_w > 0)
                ? static_cast<double> ((*asset_ptr)->source_w)
                : tw;
        const double src_h =
            ((*asset_ptr)->source_h > 0)
                ? static_cast<double> ((*asset_ptr)->source_h)
                : th;
        if (tw > 0.0 && th > 0.0) {
          WallpaperDrawRect wr = compute_workarea_wallpaper_draw_rect_for_fit (
              rx, ry, rw, rh, tw, th, panel_ratio, wp_fit,
              wp_mon_w, wp_mon_h, &wp_mon_rect, &virtual_rc, src_w, src_h);
          card.surface_key = (*asset_ptr)->gpu_surface_id;
          card.cairo_surface = cs;
          card.source_w = (*asset_ptr)->source_w;
          card.source_h = (*asset_ptr)->source_h;
          card.draw_x = static_cast<float> (wr.x);
          card.draw_y = static_cast<float> (wr.y);
          card.draw_w = static_cast<float> (wr.w);
          card.draw_h = static_cast<float> (wr.h);
          card.needs_bg_fill = wr.needs_bg_fill;
          card.repeat_tile = wr.repeat_tile;
        }
      }
    }
    cards.push_back (card);
  };

  // Keep workspace cards in stable slot order (0..box_count-1) BEFORE any
  // transient remote-peek outgoing cards so workspace switching, horizontal
  // swiping, and remote-peek transitions NEVER permute live_thumb slot indices.
  for (int d = 0; d < box_count; ++d)
    append_card_for (boxes[d], d, nullptr, false);

  if (!m_ws_peek_out_cur.empty ()) {
    for (size_t oi = 0; oi < m_ws_peek_out_cur.size (); ++oi) {
      const GUID out_guid =
          (oi < m_peek_out_desktop_guids.size ())
              ? m_peek_out_desktop_guids[oi]
              : GUID{};
      const WorkspaceWallpaperSlot *out_slot =
          (m_peek_out_monitor != nullptr)
              ? lookup_workspace_wallpaper_slot (out_guid, m_peek_out_monitor,
                                                 m_peek_out_mon_rect)
              : nullptr;
      append_card_for (m_ws_peek_out_cur[oi], static_cast<int> (oi), out_slot,
                       true);
    }
  }

  const bool updated = m_dcomp_layer->update_cards (cards, !m_defer_dcomp_commit);
  if (updated && !m_cloaked_for_open && is_visible_hwnd (m_hwnd)) {
    HWND lh = live_wp_hwnd ();
    if (is_visible_hwnd (lh) && GetWindow (m_hwnd, GW_HWNDPREV) != lh) {
      SetWindowPos (m_hwnd, lh, 0, 0, 0, 0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                        SWP_NOOWNERZORDER);
    }
  }
  if (!updated) {
    // GPU device lost: seamlessly re-host thumbnails onto m_hwnd and fall
    // back to GTK4 Cairo rendering without flashing a black screen.
    m_dcomp_failed = true;
    m_dcomp_app_grid_active = false;
    m_clear_dcomp_app_grid_on_after_paint = false;
    m_dcomp_thumbs_active = false;
    m_clear_dcomp_thumbs_on_after_paint = false;
    destroy_previews ();
    m_dcomp_layer->destroy ();
    m_dcomp_layer.reset ();
    create_previews (false, 0, true);
    if (m_ws_bg != nullptr) {
      gtk_widget_set_visible (m_ws_bg, m_search_mode ? FALSE : TRUE);
      gtk_widget_queue_draw (m_ws_bg);
    }
    return false;
  }
  return true;
}

void OverviewView::cancel_thumbs_gpu_prewarm ()
{
  if (m_thumbs_prewarm_source != 0) {
    g_source_remove (m_thumbs_prewarm_source);
    m_thumbs_prewarm_source = 0;
  }
}

gboolean OverviewView::thumbs_gpu_prewarm_cb (gpointer user_data)
{
  auto *self = static_cast<OverviewView *> (user_data);
  self->m_thumbs_prewarm_source = 0;
  if (self->m_window == nullptr || self->m_thumbs == nullptr ||
      !gtk_widget_get_visible (self->m_window) ||
      !gtk_widget_get_visible (self->m_thumbs) ||
      self->m_target_state != ControlsState::WINDOW_PICKER ||
      !self->m_thumbs_has_pills || !self->is_dcomp_wallpaper_active ()) {
    return G_SOURCE_REMOVE;
  }
  if (any_view_animating ()) {
    self->m_thumbs_prewarm_source = g_timeout_add_full (
        G_PRIORITY_LOW, 80, thumbs_gpu_prewarm_cb, self, nullptr);
    return G_SOURCE_REMOVE;
  }
  if (self->capture_thumbs_gpu_snapshot () && self->m_dcomp_layer &&
      self->m_thumbs_gpu_cairo != nullptr && self->m_thumbs_gpu_ver != 0) {
    self->m_dcomp_layer->preupload_thumbs_overlay (
        self->m_thumbs_gpu_cairo, self->m_thumbs_gpu_ver);
  }
  return G_SOURCE_REMOVE;
}

void OverviewView::schedule_thumbs_gpu_prewarm ()
{
  if (!is_dcomp_wallpaper_active () || !m_thumbs_has_pills ||
      m_thumbs == nullptr || has_valid_thumbs_gpu_snapshot ()) {
    return;
  }
  if (m_thumbs_prewarm_source != 0)
    return;
  m_thumbs_prewarm_source = g_idle_add_full (
      G_PRIORITY_LOW, thumbs_gpu_prewarm_cb, this, nullptr);
}

void OverviewView::preupload_dcomp_app_grid_if_ready ()
{
  if (!is_dcomp_wallpaper_active () || m_app_grid_clip == nullptr)
    return;
  uint64_t ag_ver = 0;
  cairo_surface_t *ag_cs =
      app_grid_clip_get_cached_page0_cairo (m_app_grid_clip, &ag_ver);
  if (ag_cs != nullptr && ag_ver != 0)
    m_dcomp_layer->preupload_app_grid_overlay (ag_cs, ag_ver);
}

void OverviewView::invalidate_thumbs_gpu_snapshot ()
{
  cancel_thumbs_gpu_prewarm ();
  g_clear_pointer (&m_thumbs_gpu_cairo, cairo_surface_destroy);
  m_thumbs_gpu_w = 0;
  m_thumbs_gpu_h = 0;
  m_thumbs_gpu_scale = 0;
}

void OverviewView::clear_dcomp_transition_overlays (bool commit)
{
  m_dcomp_app_grid_active = false;
  m_clear_dcomp_app_grid_on_after_paint = false;
  m_dcomp_thumbs_active = false;
  m_clear_dcomp_thumbs_on_after_paint = false;
  if (m_dcomp_layer) {
    m_dcomp_layer->clear_app_grid_overlay (false);
    m_dcomp_layer->clear_thumbs_overlay (commit);
  }
}

bool OverviewView::capture_thumbs_gpu_snapshot ()
{
  if (m_thumbs == nullptr || m_root == nullptr || m_window == nullptr ||
      !gtk_widget_get_visible (m_thumbs)) {
    return false;
  }
  const int w = gtk_widget_get_width (m_thumbs);
  const int h = gtk_widget_get_height (m_thumbs);
  if (w <= 0 || h <= 0)
    return false;
  const int scale = std::clamp (gtk_widget_get_scale_factor (m_window), 1, 2);
  if (m_thumbs_gpu_cairo != nullptr && m_thumbs_gpu_w == w &&
      m_thumbs_gpu_h == h && m_thumbs_gpu_scale == scale &&
      m_thumbs_gpu_ver != 0) {
    return true;
  }
  GtkNative *native = gtk_widget_get_native (m_thumbs);
  GskRenderer *renderer =
      native != nullptr ? gtk_native_get_renderer (native) : nullptr;
  if (renderer == nullptr)
    return false;
  graphene_point_t origin{};
  const graphene_point_t zero = GRAPHENE_POINT_INIT (0.0f, 0.0f);
  if (!gtk_widget_compute_point (m_thumbs, m_root, &zero, &origin))
    return false;

  GtkSnapshot *cap = gtk_snapshot_new ();
  if (scale > 1)
    gtk_snapshot_scale (cap, (float)scale, (float)scale);
  graphene_point_t neg = GRAPHENE_POINT_INIT (-origin.x, -origin.y);
  gtk_snapshot_translate (cap, &neg);
  gtk_widget_snapshot_child (m_root, m_thumbs, cap);
  GskRenderNode *node = gtk_snapshot_free_to_node (cap);
  if (node == nullptr)
    return false;
  graphene_rect_t bounds = GRAPHENE_RECT_INIT (
      0.0f, 0.0f, (float)(w * scale), (float)(h * scale));
  GdkTexture *tex = gsk_renderer_render_texture (renderer, node, &bounds);
  gsk_render_node_unref (node);
  if (tex == nullptr)
    return false;

  const int tw = gdk_texture_get_width (tex);
  const int th = gdk_texture_get_height (tex);
  cairo_surface_t *surf =
      (tw > 0 && th > 0)
          ? cairo_image_surface_create (CAIRO_FORMAT_ARGB32, tw, th)
          : nullptr;
  if (surf == nullptr ||
      cairo_surface_status (surf) != CAIRO_STATUS_SUCCESS) {
    if (surf != nullptr)
      cairo_surface_destroy (surf);
    g_object_unref (tex);
    return false;
  }
  const int stride = cairo_image_surface_get_stride (surf);
  unsigned char *dst = cairo_image_surface_get_data (surf);
  gdk_texture_download (tex, dst, static_cast<gsize> (stride));
  cairo_surface_mark_dirty (surf);
  g_object_unref (tex);

  g_clear_pointer (&m_thumbs_gpu_cairo, cairo_surface_destroy);
  m_thumbs_gpu_cairo = surf;
  static uint64_t s_thumbs_upload_gen = 0;
  m_thumbs_gpu_ver = ++s_thumbs_upload_gen;
  m_thumbs_gpu_w = w;
  m_thumbs_gpu_h = h;
  m_thumbs_gpu_scale = scale;
  return true;
}

bool OverviewView::has_valid_thumbs_gpu_snapshot () const
{
  if (m_thumbs_gpu_cairo == nullptr || m_thumbs_gpu_ver == 0 ||
      m_window == nullptr) {
    return false;
  }
  const int rect_w = m_thumbs_rect.right - m_thumbs_rect.left;
  const int rect_h = m_thumbs_rect.bottom - m_thumbs_rect.top;
  if (rect_w <= 0 || rect_h <= 0)
    return false;
  const int scale = std::clamp (gtk_widget_get_scale_factor (m_window), 1, 2);
  if (m_thumbs_gpu_scale != scale)
    return false;
  const int expected_w = m_thumbs_gpu_w * scale;
  const int expected_h = m_thumbs_gpu_h * scale;
  return std::abs (rect_w - expected_w) <= 2 &&
         std::abs (rect_h - expected_h) <= 2;
}

bool OverviewView::sync_dcomp_app_grid_overlay (bool commit)
{
  if (!is_dcomp_wallpaper_active () || m_app_grid_clip == nullptr)
    return false;
  uint64_t ag_ver = 0;
  cairo_surface_t *ag_cs =
      app_grid_clip_get_cached_page0_cairo (m_app_grid_clip, &ag_ver);
  if (ag_cs == nullptr)
    return false;
  const float fscale = static_cast<float> (
      m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                          : 1);
  return m_dcomp_layer->set_app_grid_overlay (
      ag_cs, ag_ver,
      static_cast<float> (m_grid_x) * fscale,
      static_cast<float> (m_grid_y) * fscale,
      static_cast<float> (m_grid_w) * fscale,
      static_cast<float> (m_grid_h) * fscale,
      static_cast<float> (m_grid_cur_slide_y) * fscale,
      static_cast<float> (std::clamp (m_grid_cur_opacity, 0.0, 1.0)),
      commit);
}

bool OverviewView::sync_dcomp_thumbs_overlay (bool commit)
{
  if (!is_dcomp_wallpaper_active () || !has_valid_thumbs_gpu_snapshot ())
    return false;
  const float fscale = static_cast<float> (
      m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                          : 1);
  return m_dcomp_layer->set_thumbs_overlay (
      m_thumbs_gpu_cairo, m_thumbs_gpu_ver,
      static_cast<float> (m_thumbs_rect.left),
      static_cast<float> (m_thumbs_rect.top),
      static_cast<float> (m_thumbs_rect.right - m_thumbs_rect.left),
      static_cast<float> (m_thumbs_rect.bottom - m_thumbs_rect.top),
      static_cast<float> (m_thumbs_cur_scale),
      static_cast<float> (m_thumbs_cur_ty) * fscale,
      static_cast<float> (std::clamp (m_thumbs_cur_opacity, 0.0, 1.0)),
      commit);
}

void OverviewView::redraw_ws_bg ()
{
  if (is_dcomp_wallpaper_active ()) {
    sync_dcomp_wallpaper_cards ();
  } else if (m_ws_bg != nullptr) {
    gtk_widget_queue_draw (m_ws_bg);
  }
}

void OverviewView::uncloak_if_needed ()
{
  if (m_cloaked_for_open) {
    m_cloaked_for_open = false;
    winome::sanitize_gdk_gl_backing_windows ();
    HWND dh = dcomp_hwnd ();
    HWND lh = live_wp_hwnd ();
    HWND low = lowest_dcomp_overlay_hwnd ();
    // Ensure dcomp_hwnd -> live_wp_hwnd -> m_hwnd Z-order BEFORE uncloaking
    // and uncloak overlay layers FIRST so m_hwnd's dark backdrop never flashes.
    if (low != nullptr && is_visible_hwnd (m_hwnd) &&
        (GetWindow (m_hwnd, GW_HWNDPREV) != low ||
         (is_visible_hwnd (lh) && is_visible_hwnd (dh) &&
          GetWindow (lh, GW_HWNDPREV) != dh))) {
      restack_locked ();
    }
    if (dh != nullptr)
      set_hwnd_cloaked (dh, false);
    if (lh != nullptr)
      set_hwnd_cloaked (lh, false);
    set_hwnd_cloaked (m_hwnd, false);
    winome::sanitize_gdk_gl_backing_windows ();
  }
}

void OverviewView::cancel_uncloak_fallback ()
{
  if (m_uncloak_fallback_timer != 0) {
    g_source_remove (m_uncloak_fallback_timer);
    m_uncloak_fallback_timer = 0;
  }
}

void OverviewView::cancel_vd_cloak_guard ()
{
  if (m_vd_cloak_guard_timer != 0) {
    g_source_remove (m_vd_cloak_guard_timer);
    m_vd_cloak_guard_timer = 0;
  }
}

void OverviewView::ensure_overview_visible_on_active_desktop (int reported_active_index)
{
  if (m_hwnd == nullptr || !IsWindow (m_hwnd) || m_window == nullptr ||
      !gtk_widget_get_visible (m_window) ||
      m_target_state == ControlsState::HIDDEN) {
    return;
  }
  DWORD cloaked = 0;
  DwmGetWindowAttribute (m_hwnd, DWMWA_CLOAKED, &cloaked, sizeof (cloaked));
  const bool shell_cloaked =
      should_rescue_overview_vd_cloak (cloaked, true, true);
  HWND chrome_layers[] = {dcomp_hwnd (), live_wp_hwnd (), g_chrome_hwnd,
                          l5_chrome_hwnd (), active_folder_hwnd ()};
  // In Independent mode all monitors remain on native Desktop 0, so avoid
  // spamming redundant vd::pin_window_async() COM RPCs on every switch
  // unless Explorer actually shell-cloaked the window.
  if (ws::effective_mode () != ws::MultiMonitorWorkspaceMode::Independent ||
      shell_cloaked) {
    winome::vd::pin_window_async (m_hwnd);
    for (HWND ch : chrome_layers) {
      if (is_visible_hwnd (ch))
        winome::vd::pin_window_async (ch);
    }
  }

  if (shell_cloaked) {
    const auto snap = winome::vd::cached_snapshot ();
    int target_vd = resolve_native_desktop_for_overview_rescue (
        ws::effective_mode (), reported_active_index,
        snap.valid ? snap.active_index : -1);
    if (target_vd < 0)
      target_vd = winome::vd::current_index ();
    if (target_vd >= 0) {
      winome::vd::move_window_to_desktop (m_hwnd, target_vd);
      winome::vd::pin_window_async (m_hwnd);
      for (HWND ch : chrome_layers) {
        if (is_visible_hwnd (ch)) {
          DWORD ch_cloak = 0;
          DwmGetWindowAttribute (ch, DWMWA_CLOAKED, &ch_cloak,
                                 sizeof (ch_cloak));
          if ((ch_cloak & 0x2u /* DWM_CLOAKED_SHELL */) != 0) {
            winome::vd::move_window_to_desktop (ch, target_vd);
            winome::vd::pin_window_async (ch);
          }
        }
      }
      if (!m_cloaked_for_open) {
        HWND dh = dcomp_hwnd ();
        HWND lh = live_wp_hwnd ();
        HWND ov_after = HWND_TOPMOST;
        if (is_visible_hwnd (dh)) {
          SetWindowPos (dh, dcomp_insert_after_anchor (), 0, 0, 0, 0,
                        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                            SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
          ov_after = dh;
        }
        if (is_visible_hwnd (lh)) {
          SetWindowPos (lh, ov_after, 0, 0, 0, 0,
                        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                            SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
          ov_after = lh;
        }
        SetWindowPos (m_hwnd, ov_after, 0, 0, 0, 0,
                      SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                          SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
        restack_locked ();
      }
      g_print ("[ov] rescued shell-cloaked overview mon=%p hwnd=%p -> vd=%d\n",
               static_cast<void *> (m_monitor),
               static_cast<void *> (m_hwnd), target_vd);
    }
  }
}

void OverviewView::schedule_vd_cloak_guard (guint delay_ms)
{
  cancel_vd_cloak_guard ();
  m_vd_cloak_guard_timer =
      g_timeout_add (delay_ms, vd_cloak_guard_static_cb, this);
}

void OverviewView::cancel_finish_hide_backstop ()
{
  if (m_finish_hide_backstop_timer != 0) {
    g_source_remove (m_finish_hide_backstop_timer);
    m_finish_hide_backstop_timer = 0;
  }
}

bool OverviewView::has_closing_sibling_animating (const OverviewView *exclude)
{
  for (const auto &up : g_views) {
    const OverviewView *v = up.get ();
    if (v == nullptr || v == exclude)
      continue;
    if (v->m_anim.source != 0 && v->m_anim.to_state == ControlsState::HIDDEN)
      return true;
  }
  return false;
}

void OverviewView::finish_hide_coordinated ()
{
  std::vector<OverviewView *> batch;
  batch.push_back (this);
  for (const auto &up : g_views) {
    OverviewView *v = up.get ();
    if (v != nullptr && v != this && v->m_pending_finish_hide)
      batch.push_back (v);
  }
  // Hide the focused view FIRST so SetForegroundWindow() transfers focus
  // while its WS_EX_TOPMOST Overview still covers the desktop (zero flash).
  std::stable_sort (
      batch.begin (), batch.end (),
      [] (OverviewView *a, OverviewView *b) {
        const bool a_fg =
            (a->m_hwnd != nullptr && GetForegroundWindow () == a->m_hwnd) ||
            a == g_focused_view;
        const bool b_fg =
            (b->m_hwnd != nullptr && GetForegroundWindow () == b->m_hwnd) ||
            b == g_focused_view;
        return a_fg && !b_fg;
      });
  for (OverviewView *v : batch)
    v->m_pending_finish_hide = false;
  for (OverviewView *v : batch)
    v->finish_hide ();
}

void OverviewView::complete_open_uncloak (bool skip_restack, bool skip_fs_eval)
{
  m_uncloak_on_after_paint = false;
  m_overview_painted_for_open = false;
  cancel_uncloak_fallback ();
  if (m_window == nullptr || !gtk_widget_get_visible (m_window) ||
      m_target_state == ControlsState::HIDDEN) {
    m_start_anim_on_uncloak = false;
    m_swipe_v_uncloak_spring = false;
    return;
  }
  HMONITOR mon = resolve_monitor ();
  if (!skip_fs_eval && winome::panel_hidden_for_monitor (mon))
    winome::evaluate_fullscreen_state ();

  // If an opening swipe is still live or just lifted before Frame 0 paint,
  // snap GPU wallpaper + DWM thumbnails to the exact handoff progress BEFORE
  // uncloaking so the first visible pixel has zero jump or black flash.
  if (m_swipe_v_active && m_swipe_v_engine.active ()) {
    m_swipe_v_smoother.snap (m_swipe_v_engine.progress ());
    apply_vertical_overview_progress (m_swipe_v_smoother.value ());
  } else if (m_swipe_v_uncloak_spring) {
    apply_vertical_overview_progress (m_swipe_v_uncloak_start_p);
  }

  uncloak_if_needed ();
  schedule_vd_cloak_guard (100);
  if (m_start_anim_on_uncloak) {
    m_start_anim_on_uncloak = false;
    const ControlsState open_target = m_pending_open_state;
    const bool use_swipe_spring = m_swipe_v_uncloak_spring;
    const double spring_start_p = m_swipe_v_uncloak_start_p;
    const double spring_vel = m_swipe_v_uncloak_vel;
    const guint spring_dur = m_swipe_v_uncloak_dur;
    m_swipe_v_uncloak_spring = false;
    // Restore HIDDEN as prev_target so start_state_transition() selects the
    // opening easing curve (ease_out_sine) and anchors open-perf timing cleanly
    // AFTER cloaked paint0 has completed (zero Frame 0 -> Frame 1 collision).
    m_target_state = ControlsState::HIDDEN;
    start_state_transition (open_target, use_swipe_spring ? spring_dur : kOpenMs,
                            skip_restack);
    if (use_swipe_spring) {
      const AnimPolicy policy = current_overview_anim_policy ();
      const double target_p =
          (open_target == ControlsState::APP_GRID) ? 2.0 : 1.0;
      if (policy.enabled && m_anim.source != 0 &&
          std::fabs (target_p - spring_start_p) >= 0.008) {
        m_anim.use_spring = true;
        m_anim.spring_from_p = spring_start_p;
        m_anim.spring_to_p = target_p;
        m_anim.spring_cur_p = spring_start_p;
        m_anim_spring_max_t = policy.scale_spring_max_time_sec ();
        m_anim.spring.start (spring_start_p, target_p, spring_vel,
                             policy.scale_spring_omega (), true, 0.0, 2.0);
      }
    }
    apply_pending_open_ws_delta_if_any ();
  }
  // Focus was already acquired before Frame 0 in start_deferred_open_animation();
  // only re-acquire + restack here as a fallback if Windows refused foreground
  // while cloaked, keeping Frame 0 after-paint strictly <1ms.
  if (m_want_focus_on_open &&
      winome_shell_panel_top_popover_hwnd_for_monitor (mon) == nullptr &&
      GetForegroundWindow () != m_hwnd) {
    focus_overview_window (false);
    if (!skip_restack)
      restack_locked ();
  }
  if (m_want_focus_on_open && can_auto_focus_overview_search ()) {
    if (GetForegroundWindow () == m_hwnd)
      ensure_search_entry_focus ();
    else
      schedule_focus_verify ();
  }
}

void OverviewView::try_complete_open_uncloak (bool fallback_timed_out)
{
  if (m_window == nullptr || !gtk_widget_get_visible (m_window) ||
      m_target_state == ControlsState::HIDDEN) {
    return;
  }
  HMONITOR mon = resolve_monitor ();
  const bool panel_pending =
      winome_shell_panel_has_pending_unhide_paint (mon);
  if (winome::should_complete_overview_uncloak (
          m_uncloak_on_after_paint, m_overview_painted_for_open,
          panel_pending, fallback_timed_out)) {
    complete_open_uncloak (false, false);
  }
}

void OverviewView::arm_uncloak_after_paint ()
{
  m_uncloak_on_after_paint = true;
  m_overview_painted_for_open = false;
  if (m_window != nullptr) {
    if (GdkSurface *s = gtk_native_get_surface (GTK_NATIVE (m_window)))
      ensure_after_paint_hook (gdk_surface_get_frame_clock (s));
    gtk_widget_queue_draw (m_window);
  }
  if (m_ws_bg != nullptr)
    gtk_widget_queue_draw (m_ws_bg);
  cancel_uncloak_fallback ();
  // Keep the safety fallback generous (350ms) so slow cold opens (~130ms
  // setup + paint0) never prematurely uncloak m_hwnd before Frame 0 swaps
  // and flash an unpainted translucent white surface. Normal opens still
  // uncloak immediately on Frame 0 after-paint (~15-25ms).
  m_uncloak_fallback_timer =
      g_timeout_add (350, uncloak_fallback_static_cb, this);
}

GUID OverviewView::desktop_guid_for_index (int d) const
{
  if (d >= 0 && d < static_cast<int> (m_desktops.size ()))
    return m_desktops[static_cast<size_t> (d)].id;
  return GUID{};
}

RECT OverviewView::resolve_monitor_rect () const
{
  if (m_mon_rect.right > m_mon_rect.left &&
      m_mon_rect.bottom > m_mon_rect.top) {
    return m_mon_rect;
  }
  HMONITOR mon = resolve_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  if (mon != nullptr && GetMonitorInfoW (mon, &mi))
    return mi.rcMonitor;
  return RECT{0, 0, std::max (m_monitor_w, 1), std::max (m_monitor_h, 1)};
}

const WorkspaceWallpaperSlot *OverviewView::slot_for_desktop_index (int d) const
{
  if (is_remote_peek_active ()) {
    const RECT rc =
        (m_content_mon_rect.right > m_content_mon_rect.left)
            ? m_content_mon_rect
            : resolve_monitor_rect ();
    return lookup_workspace_wallpaper_slot (
        desktop_guid_for_index (d), m_peek_monitor, rc);
  }
  return lookup_workspace_wallpaper_slot (
      desktop_guid_for_index (d), m_monitor, resolve_monitor_rect ());
}

GdkTexture *OverviewView::own_wallpaper_thumb_texture (int workspace_index) const
{
  if (g_using_live_wallpaper && g_live_wallpaper_owner == this &&
      !is_remote_peek_active ()) {
    if (g_live_wallpaper_thumb != nullptr)
      return g_live_wallpaper_thumb;
    if (g_live_wallpaper != nullptr)
      return g_live_wallpaper;
  }
  const HMONITOR mon = resolve_monitor ();
  const RECT rc = resolve_monitor_rect ();
  GUID own_guid{};
  const auto own_desktops = ws::desktops_for_monitor (mon);
  const int idx = (workspace_index >= 0)
                      ? workspace_index
                      : std::max (0, ws::active_for_monitor (mon));
  if (idx >= 0 && idx < static_cast<int> (own_desktops.size ()))
    own_guid = own_desktops[static_cast<size_t> (idx)].id;
  if (const auto *slot = lookup_workspace_wallpaper_slot (own_guid, mon, rc)) {
    if (slot->resolved.kind == winome::WallpaperKind::SolidColor)
      return nullptr;
    if (slot->asset) {
      return slot->asset->thumb_tex != nullptr ? slot->asset->thumb_tex
                                               : slot->asset->full_tex;
    }
  }
  const auto &fb_asset = overview_fallback_wallpaper_asset ();
  if (fb_asset) {
    return fb_asset->thumb_tex != nullptr
               ? fb_asset->thumb_tex
               : fb_asset->full_tex;
  }
  return nullptr;
}

GdkTexture *OverviewView::active_wallpaper_thumb_texture () const
{
  if (g_using_live_wallpaper && g_live_wallpaper_owner == this) {
    if (g_live_wallpaper_thumb != nullptr)
      return g_live_wallpaper_thumb;
    if (g_live_wallpaper != nullptr)
      return g_live_wallpaper;
  }
  if (const auto *slot = slot_for_desktop_index (m_desktop_active)) {
    if (slot->resolved.kind == winome::WallpaperKind::SolidColor)
      return nullptr;
    if (slot->asset) {
      return slot->asset->thumb_tex != nullptr ? slot->asset->thumb_tex
                                               : slot->asset->full_tex;
    }
  }
  const auto &fb_asset = overview_fallback_wallpaper_asset ();
  if (fb_asset) {
    return fb_asset->thumb_tex != nullptr
               ? fb_asset->thumb_tex
               : fb_asset->full_tex;
  }
  return nullptr;
}

void OverviewView::sync_thumbs_wallpapers ()
{
  invalidate_thumbs_gpu_snapshot ();
  if (m_thumbs == nullptr)
    return;
  if (g_using_live_wallpaper && g_live_wallpaper_owner == this) {
    overview_thumbs_set_wallpaper (m_thumbs, active_wallpaper_thumb_texture ());
    return;
  }
  if (m_desktops.empty ()) {
    overview_thumbs_set_wallpaper (m_thumbs, active_wallpaper_thumb_texture ());
    return;
  }
  const DWORD sys_bgr = GetSysColor (COLOR_DESKTOP);
  const uint32_t fallback_rgb =
      (static_cast<uint32_t> (GetRValue (sys_bgr)) << 16) |
      (static_cast<uint32_t> (GetGValue (sys_bgr)) << 8) |
      static_cast<uint32_t> (GetBValue (sys_bgr));
  std::vector<GdkTexture *> textures;
  std::vector<uint32_t> colors;
  textures.reserve (m_desktops.size ());
  colors.reserve (m_desktops.size ());
  GdkTexture *active_thumb_fallback = active_wallpaper_thumb_texture ();
  bool any_slot = false;
  for (size_t i = 0; i < m_desktops.size (); ++i) {
    const auto *slot = slot_for_desktop_index (static_cast<int> (i));
    if (slot != nullptr) {
      any_slot = true;
      colors.push_back (slot->resolved.color_rgb);
      if (slot->resolved.kind == winome::WallpaperKind::Image && slot->asset) {
        textures.push_back (slot->asset->thumb_tex != nullptr
                                ? slot->asset->thumb_tex
                                : slot->asset->full_tex);
      } else {
        textures.push_back (nullptr);
      }
    } else {
      textures.push_back (active_thumb_fallback);
      colors.push_back (fallback_rgb);
    }
  }
  if (!any_slot) {
    overview_thumbs_set_wallpaper (m_thumbs, active_wallpaper_thumb_texture ());
    return;
  }
  overview_thumbs_set_per_desktop_wallpapers (m_thumbs, textures, colors);
}

void OverviewView::ensure_view_wallpapers_loaded (const RECT &mon_rect)
{
  m_mon_rect = mon_rect;
  const HMONITOR target_mon =
      is_remote_peek_active () ? m_peek_monitor : m_monitor;
  const RECT target_rc =
      (is_remote_peek_active () &&
       m_content_mon_rect.right > m_content_mon_rect.left)
          ? m_content_mon_rect
          : mon_rect;
  const auto *active_slot = slot_for_desktop_index (m_desktop_active);
  if (active_slot == nullptr) {
    if (!is_remote_peek_active () && has_warm_wallpaper_cache ()) {
      // Warm fallback wallpaper is already decoded in RAM (e.g. startup
      // prewarm ran before ws::init() populated real VD GUIDs). Paint the
      // warm fallback immediately and reconcile per-desktop slots off-thread
      // after the 250ms open animation settles, avoiding a 130-200ms UI stall.
      schedule_open_wallpaper_validate_async (380);
      return;
    }
    load_wallpapers_sync_for_monitor (target_mon, target_rc, m_desktops,
                                      m_desktop_active);
    return;
  }
  // If a newly created virtual desktop does not yet have its own exact slot
  // cached, kick off an off-thread refresh immediately while the same-monitor
  // fallback slot renders cleanly on Frame 0.
  bool any_missing_exact = false;
  for (size_t i = 0; i < m_desktops.size (); ++i) {
    if (!has_exact_workspace_wallpaper_slot (m_desktops[i].id, target_mon,
                                             target_rc)) {
      any_missing_exact = true;
      break;
    }
  }
  if (any_missing_exact) {
    start_workspace_wallpapers_refresh_async (false, true);
    return;
  }
  // Defer and throttle background Slideshow / Spotlight validation so
  // opening Overview never spawns a worker thread + Explorer COM RPC right
  // in the middle of the 250ms open animation. Explicit WM_SETTINGCHANGE
  // wallpaper updates still trigger overview_validate_wallpaper_async().
  const gint64 now_us = g_get_monotonic_time ();
  const gint64 last_val_us = overview_wallpaper_last_validated_us ();
  if (last_val_us == 0 ||
      (now_us - last_val_us) >= 15LL * 1000LL * 1000LL) {
    schedule_open_wallpaper_validate_async (420);
  }
}

void OverviewView::dismiss (const char *reason)
{
  if (winome::get_config ().multi_monitor_overview_linked)
    close_overview (reason);
  else
    close_overview_for_monitor (reason, resolve_monitor ());
}

gboolean OverviewView::uncloak_fallback_static_cb (gpointer ud)
{
  auto *self = static_cast<OverviewView *> (ud);
  self->m_uncloak_fallback_timer = 0;
  if (!self->m_placed)
    return G_SOURCE_REMOVE;
  self->try_complete_open_uncloak (true);
  return G_SOURCE_REMOVE;
}

gboolean OverviewView::finish_hide_backstop_static_cb (gpointer ud)
{
  auto *self = static_cast<OverviewView *> (ud);
  self->m_finish_hide_backstop_timer = 0;
  if (self->m_pending_finish_hide) {
    self->m_pending_finish_hide = false;
    self->finish_hide ();
  }
  return G_SOURCE_REMOVE;
}

gboolean OverviewView::vd_cloak_guard_static_cb (gpointer ud)
{
  auto *self = static_cast<OverviewView *> (ud);
  self->m_vd_cloak_guard_timer = 0;
  self->ensure_overview_visible_on_active_desktop (-1);
  return G_SOURCE_REMOVE;
}

gboolean OverviewView::ws_commit_static_cb (gpointer ud)
{
  auto *self = static_cast<OverviewView *> (ud);
  self->m_ws_commit_timer = 0;
  self->flush_pending_ws_commit (false, nullptr);
  return G_SOURCE_REMOVE;
}

gboolean OverviewView::post_switch_prune_static_cb (gpointer ud)
{
  auto *self = static_cast<OverviewView *> (ud);
  self->m_post_switch_prune_timer = 0;
  self->run_post_switch_dynamic_prune ();
  return G_SOURCE_REMOVE;
}

gboolean OverviewView::hover_anim_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud)
{
  return static_cast<OverviewView *> (ud)->hover_anim_tick (w, c, nullptr);
}

gboolean OverviewView::hover_idle_hide_static_cb (gpointer ud)
{
  return static_cast<OverviewView *> (ud)->hover_idle_hide_cb (nullptr);
}

void OverviewView::on_overview_paint_cb (GdkFrameClock *c G_GNUC_UNUSED, gpointer ud)
{
  auto *v = static_cast<OverviewView *> (ud);
  if (v != nullptr && v->m_anim.started && v->m_anim.source != 0) {
    v->m_anim_paint_start_us = g_get_monotonic_time ();
    ++v->m_anim_gtk_paint_count;
  }
}

void OverviewView::on_overview_after_paint_cb (GdkFrameClock *c, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_overview_after_paint (c, nullptr);
}

gboolean OverviewView::settle_hover_static_cb (gpointer ud)
{
  return static_cast<OverviewView *> (ud)->settle_hover_cb (nullptr);
}

gboolean OverviewView::overview_place_idle_cb (gpointer ud)
{
  return static_cast<OverviewView *> (ud)->overview_place_idle (nullptr);
}

gboolean OverviewView::overview_place_opening_idle_cb (gpointer ud)
{
  return static_cast<OverviewView *> (ud)->overview_place_opening_idle (nullptr);
}

gboolean OverviewView::anim_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud)
{
  return static_cast<OverviewView *> (ud)->anim_tick (w, c, nullptr);
}

gboolean OverviewView::switch_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud)
{
  return static_cast<OverviewView *> (ud)->switch_tick (w, c, nullptr);
}

gboolean OverviewView::peek_snap_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud)
{
  return static_cast<OverviewView *> (ud)->peek_snap_tick (w, c);
}

gboolean OverviewView::swipe_render_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud)
{
  return static_cast<OverviewView *> (ud)->swipe_render_tick (w, c);
}

gboolean OverviewView::delayed_rebuild_static_cb (gpointer ud)
{
  return static_cast<OverviewView *> (ud)->delayed_rebuild_cb (nullptr);
}

gboolean OverviewView::drag_scale_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud)
{
  return static_cast<OverviewView *> (ud)->drag_scale_tick (w, c, nullptr);
}

gboolean OverviewView::drag_snapback_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud)
{
  return static_cast<OverviewView *> (ud)->drag_snapback_tick (w, c, nullptr);
}

gboolean OverviewView::drag_ws_shrink_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud)
{
  return static_cast<OverviewView *> (ud)->drag_ws_shrink_tick (w, c);
}

void OverviewView::on_thumbs_size_changed_cb (void *ud)
{
  static_cast<OverviewView *> (ud)->recenter_thumbs_and_shift_minis ();
}

gboolean OverviewView::focus_verify_static_cb (gpointer ud)
{
  return static_cast<OverviewView *> (ud)->focus_verify_cb (nullptr);
}

void OverviewView::on_overview_surface_layout_cb (GdkSurface *s, int w, int h, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_overview_surface_layout (s, w, h, nullptr);
}

gboolean OverviewView::search_fade_tick_cb (GtkWidget *w, GdkFrameClock *c, gpointer ud)
{
  return static_cast<OverviewView *> (ud)->search_fade_tick (w, c, nullptr);
}

void OverviewView::on_realize_cb (GtkWidget *w, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_realize (w, nullptr);
}

void OverviewView::on_overview_map_cb (GtkWidget *w, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_overview_map (w, nullptr);
}

void OverviewView::on_root_motion_cb (GtkEventControllerMotion *m, double x, double y, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_root_motion (m, x, y, nullptr);
}

void OverviewView::on_root_motion_leave_cb (GtkEventControllerMotion *m, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_root_motion_leave (m, nullptr);
}

void OverviewView::on_drag_begin_cb (GtkGestureDrag *d, double x, double y, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_drag_begin (d, x, y, nullptr);
}

void OverviewView::on_drag_update_cb (GtkGestureDrag *d, double dx, double dy, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_drag_update (d, dx, dy, nullptr);
}

void OverviewView::on_drag_end_cb (GtkGestureDrag *d, double dx, double dy, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_drag_end (d, dx, dy, nullptr);
}

void OverviewView::on_drag_cancel_cb (GtkGesture *g, GdkEventSequence *seq, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_drag_cancel (g, seq);
}

void OverviewView::on_click_released_cb (GtkGestureClick *g, int n, double x, double y, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_click_released (g, n, x, y, nullptr);
}

gboolean OverviewView::on_overview_key_pressed_cb (GtkEventControllerKey *c, guint kv, guint kc, GdkModifierType st, gpointer ud)
{
  return static_cast<OverviewView *> (ud)->on_overview_key_pressed (c, kv, kc, st, nullptr);
}

gboolean OverviewView::on_overview_scroll_cb (GtkEventControllerScroll *c, double dx, double dy, gpointer ud)
{
  return static_cast<OverviewView *> (ud)->on_overview_scroll (c, dx, dy, nullptr);
}

void OverviewView::on_thumb_clicked_cb (int idx, void *ud)
{
  static_cast<OverviewView *> (ud)->on_thumb_clicked (idx, nullptr);
}

void OverviewView::on_thumb_add_desktop_cb (void *ud)
{
  static_cast<OverviewView *> (ud)->on_thumb_add_desktop (nullptr);
}

void OverviewView::on_thumb_remove_desktop_cb (int idx, void *ud)
{
  static_cast<OverviewView *> (ud)->on_thumb_remove_desktop (idx, nullptr);
}

void OverviewView::on_dash_show_apps_clicked_cb (void *ud)
{
  static_cast<OverviewView *> (ud)->on_dash_show_apps_clicked (nullptr);
}

void OverviewView::on_dash_changed_cb (void *ud)
{
  static_cast<OverviewView *> (ud)->on_dash_changed (nullptr);
}

void OverviewView::on_app_grid_launch_done_cb (void *ud)
{
  static_cast<OverviewView *> (ud)->on_app_grid_launch_done (nullptr);
}

void OverviewView::on_app_grid_pins_changed_cb (void *ud)
{
  static_cast<OverviewView *> (ud)->on_app_grid_pins_changed (nullptr);
}

void OverviewView::on_app_grid_folder_toggled_cb (bool open, void *ud)
{
  static_cast<OverviewView *> (ud)->on_app_grid_folder_toggled (open, nullptr);
}

void OverviewView::on_search_changed_cb (GtkEditable *ed, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_search_changed (ed, nullptr);
}

void OverviewView::on_search_icon_press_cb (GtkEntry *e, GtkEntryIconPosition pos, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_search_icon_press (e, pos, nullptr);
}

void OverviewView::on_search_activate_cb (GtkEntry *e, gpointer ud)
{
  static_cast<OverviewView *> (ud)->on_search_activate (e, nullptr);
}

void OverviewView::on_search_view_close_cb (const char *reason, bool discard_focus, void *ud)
{
  static_cast<OverviewView *> (ud)->on_search_view_close_overview (reason, discard_focus, nullptr);
}

void OverviewView::on_search_view_activate_cb (HWND hwnd, int desktop_index, void *ud)
{
  static_cast<OverviewView *> (ud)->on_search_view_activate_window (hwnd, desktop_index, nullptr);
}

std::vector<SearchWindowCandidate> OverviewView::on_search_view_get_windows_cb (void *ud)
{
  return static_cast<OverviewView *> (ud)->on_search_view_get_open_windows (nullptr);
}

void OverviewView::on_search_view_open_settings_cb (const char *page, void *ud)
{
  static_cast<OverviewView *> (ud)->on_search_view_open_settings (page, nullptr);
}

RECT OverviewView::slot_display_rect (int index)
{
if (index < 0 || index >= (int)m_slots.size ())
  return RECT{0, 0, 0, 0};
const SlotEntry &slot = m_slots[index];
if (slot.current_scale != 1.0)
  return scale_rect_around_center (slot.rect, slot.current_scale);
return slot.rect;
}

RECT OverviewView::hover_display_rect (void)
{
int index = m_hover_index >= 0 ? m_hover_index : m_last_hovered_slot;
return slot_display_rect (index);
}

int OverviewView::slot_at_cursor (void)
{
if (m_hwnd == nullptr || m_drag_slot >= 0 || m_drag_active ||
    m_drag_snapback_source != 0)
  return -1;
POINT pt;
if (!GetCursorPos (&pt) || !ScreenToClient (m_hwnd, &pt))
  return -1;
const int active_ws = std::max (m_desktop_active, 0);
for (int i = 0; i < (int)m_slots.size (); ++i) {
  if (m_slots[i].desktop_index != active_ws)
    continue;
  const RECT r = slot_display_rect (i);
  if (pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom)
    return i;
}
return -1;
}

void OverviewView::activate_slot_and_close (int index, const char *reason)
{
HWND target =
    (index >= 0 && index < (int)m_slots.size ()) ? m_slots[index].target : nullptr;
int target_ws =
    (index >= 0 && index < (int)m_slots.size ()) ? m_slots[index].desktop_index : -1;
overview_activate_window_and_close (target, target_ws, reason);
}

void OverviewView::sync_active_workspace_for_activate_close (int target_ws)
{
const int ws_count = std::max (static_cast<int> (m_desktops.size ()), 1);
if (target_ws < 0 || target_ws >= ws_count || target_ws == m_desktop_active)
  return;
const int scale =
    m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                        : 1;
m_desktop_active = target_ws;
m_ws_full_boxes.resize (static_cast<size_t> (ws_count));
for (int d = 0; d < ws_count; ++d) {
  m_ws_full_boxes[static_cast<size_t> (d)] =
      full_box_for_desktop (d, target_ws, m_bg_full, m_bg_picker,
                            m_monitor_w, scale);
}
for (SlotEntry &s : m_slots) {
  int d = std::clamp (s.desktop_index, 0, ws_count - 1);
  const RECT &ws_full_d = m_ws_full_boxes[static_cast<size_t> (d)];
  s.minimized = (d == target_ws) && s.minimized_any;
  if (s.minimized) {
    s.start = compute_minimized_corner_rect (ws_full_d);
  } else {
    s.start = (d == target_ws)
                  ? s.canonical_start
                  : remap_rect_between_boxes (s.canonical_start, m_bg_full,
                                              ws_full_d);
  }
}
}

void OverviewView::prepare_slot_for_activate_close (HWND target)
{
if (target == nullptr || !IsWindow (target))
  return;
const bool was_iconic = (IsIconic (target) != FALSE);
for (SlotEntry &s : m_slots) {
  if (s.target != target)
    continue;
  if (was_iconic) {
    s.minimized = false;
    s.minimized_any = false;
    s.start = s.canonical_start;
    if (m_app_grid_mode || m_search_mode || s.current_opacity == 0) {
      s.current = compute_minimized_corner_rect (m_bg_full);
      s.current_opacity = 0;
    }
  }
  break;
}
// Re-establish back-to-front DWM thumbnail stacking for the active workspace
// (above all inactive workspaces) with @target promoted to the very top.
reorder_active_workspace_thumbs (target);
m_thumbs_zorder_dirty = false;
}

void OverviewView::keep_hover_alive_from_chrome (void)
{
if (m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005) {
  set_hover (-1, true);
  return;
}
cancel_hover_idle ();
if (m_hover_index < 0 && m_last_hovered_slot >= 0 &&
    m_last_hovered_slot < (int)m_slots.size ()) {
  set_hover (m_last_hovered_slot);
} else if (m_hover_index >= 0 && m_overlay_to < 1.0) {
  overlay_fade_start (1.0);
  hover_layout_chrome ();
}
}

void OverviewView::hover_layout_chrome (void)
{
int index = m_hover_index >= 0 ? m_hover_index : m_last_hovered_slot;
if (m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005 ||
    index < 0 || index >= (int)m_slots.size () ||
    !IsWindow (m_slots[index].target) ||
    (m_overlay_opacity <= 0.001 && m_overlay_to <= 0.01)) {
  if (g_chrome_owner_view == this) {
    overlay_hide_all ();
    g_chrome_owner_view = nullptr;
  }
  return;
}
if (g_chrome_window != nullptr && !gtk_widget_get_realized (g_chrome_window))
  gtk_widget_realize (g_chrome_window);

const SlotEntry &slot = m_slots[index];
RECT disp = hover_display_rect ();
const bool chrome_changed =
    (g_chrome_target != slot.target || g_chrome_owner_view != this ||
     !is_visible_hwnd (g_chrome_hwnd));
g_chrome_target = slot.target;
chrome_show_at (this, disp);
window_border_show_at (this, disp, m_kb_focus_slot == index);
icon_show_at (this, disp, slot.target);
caption_show_at (this, disp);
// Skip expensive EnumDisplayMonitors + 48-HWND Z-order scans on pure
// hover-scale animation frames when chrome is already visible for this slot.
if (chrome_changed)
  restack_locked ();
}

gboolean OverviewView::hover_anim_tick (GtkWidget *widget, GdkFrameClock *clock, gpointer user_data)
{
(void)widget;
(void)user_data;
if (m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005 ||
    m_anim.source != 0 || m_switch_source != 0 || is_any_swipe_active () ||
    m_target_state == ControlsState::HIDDEN) {
  m_scale_anims.clear ();
  m_hover_index = -1;
  m_last_hovered_slot = -1;
  m_overlay_opacity = 0.0;
  m_overlay_from = 0.0;
  m_overlay_to = 0.0;
  if (g_chrome_owner_view == this) {
    overlay_hide_all ();
    g_chrome_owner_view = nullptr;
  }
  m_scale_anim_source = 0;
  return G_SOURCE_REMOVE;
}
gint64 now = gdk_frame_clock_get_frame_time (clock);

bool active = false;
for (ScaleAnim &anim : m_scale_anims) {
  double t = (now - anim.start_us) / 1000.0 / (double)kWindowScaleMs;
  if (t < 0.0)
    t = 0.0;   // frame timestamp can predate the anim start
  if (t > 1.0)
    t = 1.0;
  double e = ease_out_quad (t);
  double s = anim.from + (anim.to - anim.from) * e;
  double final_s = (t < 1.0) ? s : anim.to;
  if (anim.index >= 0 && anim.index < (int)m_slots.size () &&
      anim.index != m_drag_slot && anim.index != m_drag_snapback_slot) {
    SlotEntry &slot = m_slots[anim.index];
    slot.current_scale = final_s;
    apply_thumb_rect (slot, scale_rect_around_center (slot.rect, final_s),
                      255);
  }
  if (t < 1.0)
    active = true;
}
m_scale_anims.erase (
    std::remove_if (m_scale_anims.begin (), m_scale_anims.end (),
                    [now] (const ScaleAnim &a) {
                      return (now - a.start_us) / 1000.0 >=
                             (double)kWindowScaleMs;
                    }),
    m_scale_anims.end ());

// Unified overlay fade across close button, app icon, and caption pill.
if (m_overlay_opacity != m_overlay_to) {
  double t = m_overlay_anim_ms > 0
                 ? (now - m_overlay_anim_start) / 1000.0 /
                       (double)m_overlay_anim_ms
                 : 1.0;
  if (t < 0.0)
    t = 0.0;
  if (t > 1.0)
    t = 1.0;
  double e = ease_out_quad (t);
  m_overlay_opacity =
      m_overlay_from + (m_overlay_to - m_overlay_from) * e;
  if (t >= 1.0) {
    m_overlay_opacity = m_overlay_to;
    if (m_overlay_to <= 0.01)
      if (g_chrome_owner_view == this) {
    overlay_hide_all ();
    g_chrome_owner_view = nullptr;
  }
  } else {
    active = true;
  }
}

hover_layout_chrome ();

if (!active && m_scale_anims.empty () &&
    m_overlay_opacity == m_overlay_to) {
  if (m_hover_index < 0)
    m_last_hovered_slot = -1;
  m_scale_anim_source = 0;
  return G_SOURCE_REMOVE;
}
return G_SOURCE_CONTINUE;
}

void OverviewView::hover_anim_ensure (void)
{
if (m_scale_anim_source == 0)
  m_scale_anim_source = gtk_widget_add_tick_callback (
      m_window, hover_anim_tick_cb, this, nullptr);
}

void OverviewView::hover_scale_start (int index, double to)
{
if (index < 0 || index >= (int)m_slots.size ())
  return;
double from = m_slots[index].current_scale;
for (ScaleAnim &a : m_scale_anims) {
  if (a.index == index) {
    a.from = from;
    a.to = to;
    a.start_us = g_get_monotonic_time ();
    hover_anim_ensure ();
    return;
  }
}
if (std::fabs (from - to) < 1e-6)
  return;
m_scale_anims.push_back (
    ScaleAnim{index, from, to, g_get_monotonic_time ()});
hover_anim_ensure ();
}

void OverviewView::overlay_fade_start (double to)
{
if (to > 0.5 && m_overlay_opacity <= 0.01)
  m_overlay_opacity = 0.02;
m_overlay_from = m_overlay_opacity;
m_overlay_to = to;
m_overlay_anim_start = g_get_monotonic_time ();
m_overlay_anim_ms = kOverlayFadeMs;
hover_anim_ensure ();
}

gboolean OverviewView::hover_idle_hide_cb (gpointer user_data)
{
(void)user_data;

if (m_drag_slot >= 0 || m_drag_active || m_drag_snapback_source != 0 ||
    m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005) {
  m_hover_idle_source = 0;
  if (m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005)
    if (g_chrome_owner_view == this) {
    overlay_hide_all ();
    g_chrome_owner_view = nullptr;
  }
  return G_SOURCE_REMOVE;
}

if (cursor_over_chrome_window ())
  return G_SOURCE_CONTINUE;

// Pointer back on the preview (it may have travelled over a chrome
// window, which swallows the overview's motion events).
if (m_hover_index >= 0 && m_hover_index < (int)m_slots.size () &&
    m_hwnd != nullptr) {
  RECT r = slot_display_rect (m_hover_index);
  POINT pt;
  if (GetCursorPos (&pt) && ScreenToClient (m_hwnd, &pt) &&
      pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom) {
    m_hover_idle_source = 0;
    return G_SOURCE_REMOVE;
  }
}

m_hover_idle_source = 0;
int index = m_hover_index;
m_last_hovered_slot = index;
m_hover_index = -1;
overlay_fade_start (0.0);
hover_scale_start (index, 1.0);
return G_SOURCE_REMOVE;
}

void OverviewView::schedule_hover_idle_hide (void)
{
if (m_hover_idle_source != 0)
  return;
m_hover_idle_source =
    g_timeout_add (kOverlayIdleHideMs, hover_idle_hide_static_cb, this);
}

void OverviewView::cancel_hover_idle (void)
{
if (m_hover_idle_source != 0) {
  g_source_remove (m_hover_idle_source);
  m_hover_idle_source = 0;
}
}

void OverviewView::set_hover (int index, bool immediate, bool snap_thumb_rects)
{
if (immediate) {
  cancel_hover_idle ();
  m_scale_anims.clear ();
  if (m_scale_anim_source != 0 && m_window != nullptr) {
    gtk_widget_remove_tick_callback (m_window, m_scale_anim_source);
    m_scale_anim_source = 0;
  }
  // Snap any scaled preview back to its slot rect unless a state transition
  // is about to smoothly interpolate from the live zoomed s.current rect
  // (preventing a backward shrink-then-expand oscillation on window click).
  for (int i = 0; i < (int)m_slots.size (); ++i) {
    SlotEntry &s = m_slots[i];
    if (!snap_thumb_rects || i == m_drag_slot || i == m_drag_snapback_slot) {
      s.current_scale = 1.0;
      continue;
    }
    if (s.current_scale != 1.0) {
      BYTE op = (m_search_mode || m_search_fade_cur > 0.005)
                    ? 0
                    : (m_app_grid_mode ? s.grid_opacity : 255);
      apply_thumb_rect (s, s.rect, op);
      s.current_scale = 1.0;
    }
  }
  m_last_hovered_slot = -1;
  m_hover_index = -1;
  m_kb_focus_slot = -1;
  m_overlay_opacity = 0.0;
  m_overlay_from = 0.0;
  m_overlay_to = 0.0;
  if (g_chrome_owner_view == this) {
    overlay_hide_all ();
    g_chrome_owner_view = nullptr;
  }
  return;
}

if (m_drag_slot >= 0 || m_drag_active || m_drag_snapback_source != 0 ||
    m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005 ||
    m_anim.source != 0 || m_switch_source != 0 || is_any_swipe_active () ||
    m_search_fade_source != 0 || m_target_state == ControlsState::HIDDEN)
  return;
cancel_settle_hover ();

if (index == m_hover_index) {
  if (index >= 0) {
    cancel_hover_idle ();
    bool missing_chrome =
        (g_chrome_window != nullptr &&
         !gtk_widget_get_visible (g_chrome_window)) ||
        !g_l5_chrome.is_slot_visible (DCompOverviewChromeHost::Slot::Icon) ||
        !g_l5_chrome.is_slot_visible (DCompOverviewChromeHost::Slot::Caption);
    if (missing_chrome || m_overlay_to < 1.0) {
      overlay_fade_start (1.0);
      hover_layout_chrome ();
    }
  }
  return;
}

// windowPreview.js: overlayEnabled = active && stateAdjustment === 1 —
// the hover chrome is disabled until open/transition/workspace-switch
// animations settle on WINDOW_PICKER (and never active during search).
if (m_anim.source != 0 || m_switch_source != 0 || is_any_swipe_active () ||
    m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005 ||
    m_target_state != ControlsState::WINDOW_PICKER)
  return;

int previous = m_hover_index;
cancel_hover_idle ();

if (index < 0 || index >= (int)m_slots.size ()) {
  // GNOME keeps the overlay for 750ms after the pointer left the preview.
  if (previous >= 0)
    schedule_hover_idle_hide ();
  return;
}

const SlotEntry &slot = m_slots[index];
if (!IsWindow (slot.target) ||
    slot.desktop_index != std::max (m_desktop_active, 0)) {
  if (previous >= 0)
    schedule_hover_idle_hide ();
  return;
}

if (g_chrome_owner_view != nullptr && g_chrome_owner_view != this)
  g_chrome_owner_view->set_hover (-1, true);
g_chrome_owner_view = this;
m_hover_index = index;
m_last_hovered_slot = index;

// Caption pill below the preview.
std::string cap_title = hwnd_title_utf8 (slot.target);
if (cap_title.empty ())
  cap_title = hwnd_process_name_utf8 (slot.target);
g_caption_text = std::move (cap_title);
overlay_fade_start (1.0);

// Scale up the preview (WINDOW_SCALE_TIME EASE_OUT_QUAD); the previous
// one shrinks back at the same time.
int scale = gtk_widget_get_scale_factor (m_window);
hover_scale_start (index, slot_hover_target_scale (slot.rect, scale));
if (previous >= 0 && previous != index)
  hover_scale_start (previous, 1.0);

hover_layout_chrome ();
}

bool OverviewView::point_hits_l5_hover_chrome (int px, int py) const
{
  if (g_chrome_owner_view != this)
    return false;
  const POINT spt{m_mon_rect.left + px, m_mon_rect.top + m_panel_height + py};
  const RECT icon_rc =
      g_l5_chrome.slot_screen_rect (DCompOverviewChromeHost::Slot::Icon);
  if (icon_rc.right > icon_rc.left && PtInRect (&icon_rc, spt) != FALSE)
    return true;
  const RECT cap_rc =
      g_l5_chrome.slot_screen_rect (DCompOverviewChromeHost::Slot::Caption);
  if (cap_rc.right > cap_rc.left && PtInRect (&cap_rc, spt) != FALSE)
    return true;
  return false;
}

void OverviewView::on_root_motion (GtkEventControllerMotion *motion, double x, double y, gpointer user_data)
{
  (void)motion;
  (void)user_data;
  if (m_window == nullptr)
    return;
  if (m_drag_slot >= 0 || m_drag_active || m_drag_snapback_source != 0 ||
      m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005 ||
      m_anim.source != 0 || m_switch_source != 0 ||
      m_search_fade_source != 0 || m_target_state == ControlsState::HIDDEN)
    return;
  cancel_settle_hover ();
  if (m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005) {
    set_hover (-1, true);
    return;
  }

  int scale = gtk_widget_get_scale_factor (m_window);
  int px = (int)(x * scale);
  int py = (int)(y * scale);
  const int active_ws = std::max (m_desktop_active, 0);

  for (int i = 0; i < (int)m_slots.size (); ++i) {
    if (m_slots[i].desktop_index != active_ws)
      continue;
    const RECT r = slot_display_rect (i);
    if (px >= r.left && px < r.right && py >= r.top && py < r.bottom) {
      if (m_kb_focus_slot >= 0) {
        m_kb_focus_slot = -1;
        hover_layout_chrome ();
      }
      set_hover (i);
      return;
    }
  }
  const int keep_idx = m_hover_index >= 0 ? m_hover_index : m_last_hovered_slot;
  if (keep_idx >= 0 && keep_idx < static_cast<int> (m_slots.size ()) &&
      m_slots[static_cast<size_t> (keep_idx)].desktop_index == active_ws &&
      point_hits_l5_hover_chrome (px, py)) {
    set_hover (keep_idx);
    return;
  }
  set_hover (-1);
}

void OverviewView::on_root_motion_leave (GtkEventControllerMotion *motion, gpointer user_data)
{
(void)motion;
(void)user_data;
if (m_drag_slot >= 0 || m_drag_active || m_drag_snapback_source != 0 ||
    m_app_grid_mode || m_search_mode || m_search_fade_cur > 0.005 ||
    m_anim.source != 0 || m_switch_source != 0 || is_any_swipe_active () ||
    m_search_fade_source != 0 || m_target_state == ControlsState::HIDDEN)
  return;
cancel_settle_hover ();
// Keep the hover alive while the pointer is over the chrome windows (they
// took the input; we would otherwise see a spurious leave).
if (cursor_over_chrome_window ())
  return;
set_hover (-1);
}

void OverviewView::clear_peek_leaving (void)
{
for (SlotEntry &ls : m_peek_leaving) {
  if (ls.thumb != nullptr)
    DwmUnregisterThumbnail (ls.thumb);
}
m_peek_leaving.clear ();
m_ws_peek_out_from.clear ();
m_ws_peek_out_to.clear ();
m_ws_peek_out_cur.clear ();
m_peek_out_monitor = nullptr;
m_peek_out_live_dwm_target = {};
m_peek_out_panel_height = 0;
m_peek_out_desktop_guids.clear ();
}

void OverviewView::destroy_previews (void)
{
clear_pending_dwm_frame ();
clear_peek_leaving ();
for (SlotEntry &e : m_slots)
  if (e.thumb != nullptr)
    DwmUnregisterThumbnail (e.thumb);
m_slots.clear ();
m_top_registered_thumb = nullptr;
m_scale_anims.clear ();
m_hover_index = -1;
m_last_hovered_slot = -1;
reset_drag_state (false);
}

void OverviewView::init_slot_thumb_source (SlotEntry &e)
{
e.has_source_rect = false;
e.base_source_rect = RECT{};
if (e.thumb == nullptr || e.target == nullptr || !IsWindow (e.target))
  return;
SIZE src_size{};
if (FAILED (DwmQueryThumbnailSourceSize (e.thumb, &src_size)) ||
    src_size.cx <= 0 || src_size.cy <= 0) {
  return;
}
if (IsIconic (e.target)) {
  e.base_source_rect = RECT{0, 0, src_size.cx, src_size.cy};
  e.has_source_rect = true;
  return;
}
RECT win_rect{};
RECT ext_rect{};
const bool got_win = (GetWindowRect (e.target, &win_rect) != FALSE);
const bool got_ext = SUCCEEDED (DwmGetWindowAttribute (
    e.target, DWMWA_EXTENDED_FRAME_BOUNDS, &ext_rect, sizeof (ext_rect)));
if (got_win && got_ext) {
  e.has_source_rect = winome::compute_dwm_thumbnail_source_rect (
      win_rect, ext_rect, src_size, &e.base_source_rect);
  if (debug_get_flags ().zorder_trace) {
    g_print ("[ov-thumb] hwnd=%p win=(%ld,%ld,%ld,%ld) ext=(%ld,%ld,%ld,%ld) "
             "src_sz=(%ldx%ld) rcSrc=(%ld,%ld,%ld,%ld)\n",
             static_cast<void *> (e.target),
             win_rect.left, win_rect.top, win_rect.right, win_rect.bottom,
             ext_rect.left, ext_rect.top, ext_rect.right, ext_rect.bottom,
             src_size.cx, src_size.cy,
             e.base_source_rect.left, e.base_source_rect.top,
             e.base_source_rect.right, e.base_source_rect.bottom);
  }
} else {
  e.base_source_rect = RECT{0, 0, src_size.cx, src_size.cy};
  e.has_source_rect = true;
}
}

void OverviewView::apply_thumb_rect (SlotEntry &e, const RECT &rect, BYTE opacity, bool force)
{
if (e.thumb == nullptr)
  return;
const int ov_h = std::max (m_monitor_h - m_panel_height, 1);
RECT eff_dest = rect;
RECT eff_src{};
bool use_src = false;
bool on_screen = true;
if (e.has_source_rect && m_monitor_w > 0) {
  on_screen = winome::clip_dwm_thumbnail_to_viewport (
      rect, e.base_source_rect, m_monitor_w, ov_h, &eff_dest, &eff_src);
  use_src = on_screen;
} else {
  on_screen =
      (m_monitor_w <= 0 ||
       (rect.right > 0 && rect.left < m_monitor_w && rect.bottom > 0 &&
        rect.top < ov_h));
}
const bool now_visible = (on_screen && opacity > 0);
if (!force && e.thumb_applied) {
  if (!now_visible && !e.last_visible) {
    // Skip redundant synchronous DWM ALPC calls while a slot remains
    // completely off-screen (e.g. inactive workspaces) or opacity 0.
    e.current = rect;
    e.current_opacity = opacity;
    return;
  }
  if (EqualRect (&e.last_dest, &eff_dest) && e.current_opacity == opacity &&
      e.last_visible == now_visible && e.last_has_src == use_src &&
      (!use_src || EqualRect (&e.last_src, &eff_src))) {
    e.current = rect;
    return;
  }
}
DWM_THUMBNAIL_PROPERTIES props = {};
props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_RECTDESTINATION |
                DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
props.fVisible = now_visible ? TRUE : FALSE;
props.opacity = opacity;
props.rcDestination = eff_dest;
if (use_src &&
    (force || !e.thumb_applied || !e.last_has_src ||
     !EqualRect (&e.last_src, &eff_src))) {
  props.dwFlags |= DWM_TNP_RECTSOURCE;
  props.rcSource = eff_src;
}
props.fSourceClientAreaOnly = FALSE;
DwmUpdateThumbnailProperties (e.thumb, &props);
e.current = rect;
e.current_opacity = opacity;
e.last_dest = eff_dest;
if (use_src)
  e.last_src = eff_src;
e.last_has_src = use_src;
e.last_visible = now_visible;
e.thumb_applied = true;
}

void OverviewView::promote_slot_thumb_to_top (SlotEntry &e, bool force)
{
HWND host = slot_thumb_host_hwnd ();
if (host == nullptr || e.target == nullptr || e.thumb == nullptr)
  return;
if (!force && e.thumb == m_top_registered_thumb)
  return;
// Register and position the new topmost thumbnail BEFORE unregistering the
// old one so DWM never drops the window preview for a frame mid-click.
HTHUMBNAIL old_thumb = e.thumb;
HTHUMBNAIL new_thumb = nullptr;
if (SUCCEEDED (DwmRegisterThumbnail (host, e.target, &new_thumb)) &&
    new_thumb != nullptr) {
  e.thumb = new_thumb;
  e.thumb_applied = false;
  m_top_registered_thumb = new_thumb;
  m_thumbs_zorder_dirty = true;
  if (!e.has_source_rect)
    init_slot_thumb_source (e);
  apply_thumb_rect (e, e.current, e.current_opacity, true);
  DwmUnregisterThumbnail (old_thumb);
}
}

void OverviewView::reorder_active_workspace_thumbs (HWND promote_top_hwnd)
{
if (m_hwnd == nullptr || m_slots.empty ())
  return;
const int ws_count = std::max (static_cast<int> (m_desktops.size ()), 1);
const int active_ws = std::clamp (m_desktop_active, 0, ws_count - 1);
std::vector<size_t> order;
order.reserve (m_slots.size ());
for (size_t i = 0; i < m_slots.size (); ++i) {
  if (m_slots[i].thumb != nullptr &&
      (m_slots[i].desktop_index == active_ws ||
       (promote_top_hwnd != nullptr && m_slots[i].target == promote_top_hwnd))) {
    order.push_back (i);
  }
}
if (order.empty ())
  return;
std::stable_sort (order.begin (), order.end (),
                  [this, promote_top_hwnd] (size_t a, size_t b) {
                    if (promote_top_hwnd != nullptr) {
                      if (m_slots[a].target == promote_top_hwnd)
                        return false;
                      if (m_slots[b].target == promote_top_hwnd)
                        return true;
                    }
                    return m_slots[a].z_order > m_slots[b].z_order;
                  });
const bool force_rebind = (order.size () > 1);
for (size_t idx : order)
  promote_slot_thumb_to_top (m_slots[idx], force_rebind);
m_thumbs_zorder_dirty = false;
}


void
winome_workspace_bg_snapshot_impl (WinomeWorkspaceBg *self,
                                   GtkWidget *widget,
                                   GtkSnapshot *snapshot)
{
  OverviewView *v = self != nullptr ? self->owner : nullptr;
  if (v == nullptr)
    return;
  // When the native DirectComposition GPU wallpaper layer is active, it owns
  // all workspace wallpaper cards on GPU with zero GTK4 Cairo full-redraws.
  if (v->is_dcomp_wallpaper_active ())
    return;
  int w = gtk_widget_get_width (widget);
  int h = gtk_widget_get_height (widget);
  if (w <= 0 || h <= 0)
    return;

  int scale = std::max (gtk_widget_get_scale_factor (widget), 1);
  const bool settled =
      (v->m_anim.source == 0 && v->m_switch_source == 0 &&
       !v->is_any_swipe_active ());
  v->m_ws_bg_settled_shadow_drawn = settled;

  const RECT single_fallback[1] = {v->m_bg_cur};
  const RECT *boxes =
      !v->m_ws_cur_boxes.empty () ? v->m_ws_cur_boxes.data () : single_fallback;
  const int box_count =
      !v->m_ws_cur_boxes.empty () ? static_cast<int> (v->m_ws_cur_boxes.size ()) : 1;
  const int active_ws =
      (box_count > 1) ? std::clamp (v->m_desktop_active, 0, box_count - 1) : 0;
  const bool animating =
      v->m_anim.source != 0 || v->m_switch_source != 0 ||
      v->m_drag_tick_source != 0 || v->m_drag_snapback_source != 0 ||
      v->m_scale_anim_source != 0;
  const RECT virtual_rc = {
      GetSystemMetrics (SM_XVIRTUALSCREEN),
      GetSystemMetrics (SM_YVIRTUALSCREEN),
      GetSystemMetrics (SM_XVIRTUALSCREEN) + GetSystemMetrics (SM_CXVIRTUALSCREEN),
      GetSystemMetrics (SM_YVIRTUALSCREEN) + GetSystemMetrics (SM_CYVIRTUALSCREEN),
  };

  auto draw_ws_box = [&] (int d) {
    const RECT &b = boxes[d];
    if (b.right <= v->m_bg_full.left || b.left >= v->m_bg_full.right ||
        b.bottom <= v->m_bg_full.top || b.top >= v->m_bg_full.bottom) {
      return;
    }
    float rx = static_cast<float> (b.left - v->m_bg_full.left) / scale;
    float ry = static_cast<float> (b.top - v->m_bg_full.top) / scale;
    float rw = static_cast<float> (b.right - b.left) / scale;
    float rh = static_cast<float> (b.bottom - b.top) / scale;
    if (rw <= 0.0f || rh <= 0.0f)
      return;

    graphene_rect_t rect;
    graphene_rect_init (&rect, rx, ry, rw, rh);
    const bool use_rounded = (v->m_bg_radius > 0.5);
    GskRoundedRect clip;
    if (use_rounded)
      gsk_rounded_rect_init_from_rect (&clip, &rect, (float)v->m_bg_radius);

    // Continuous workspace card shadow (Items 23 & 47): smoothly interpolate
    // shadow depth with corner-radius progress and match GNOME's darker shadow
    // contrast on the #222226 overview backdrop.
    if (use_rounded) {
      const double denom = std::max (v->m_radius_picker, 1.0);
      const float frac = static_cast<float> (
          std::clamp (v->m_bg_radius / denom, 0.0, 1.0));
      const GdkRGBA shadow_rgba = {0.0f, 0.0f, 0.0f, 0.45f * frac};
      gtk_snapshot_append_outset_shadow (snapshot, &clip, &shadow_rgba,
                                         0.0f, 6.0f * frac, 4.0f * frac,
                                         20.0f * frac);
    }

    bool painted_tex = false;
    const bool use_live =
        g_using_live_wallpaper && g_live_wallpaper_owner == v &&
        g_live_wallpaper != nullptr;
    const WorkspaceWallpaperSlot *ws_slot =
        !use_live ? v->slot_for_desktop_index (d) : nullptr;
    const std::shared_ptr<WallpaperAsset> *ws_asset_ptr = nullptr;
    cairo_surface_t *ws_cairo = nullptr;
    if (!use_live && ws_slot != nullptr &&
        ws_slot->resolved.kind == winome::WallpaperKind::Image &&
        ws_slot->asset) {
      ws_asset_ptr = &ws_slot->asset;
      ws_cairo = ws_slot->asset->full_cairo;
    }
    GdkTexture *wp_tex = nullptr;
    const auto &fb_resolved = overview_fallback_wallpaper_resolved ();
    const auto &fb_asset = overview_fallback_wallpaper_asset ();
    if (use_live) {
      wp_tex = g_live_wallpaper;
    } else if (ws_slot != nullptr) {
      if (ws_slot->resolved.kind == winome::WallpaperKind::Image &&
          ws_slot->asset) {
        wp_tex = ws_slot->asset->full_tex;
      }
    } else if (fb_resolved.kind != winome::WallpaperKind::SolidColor &&
               fb_asset) {
      ws_asset_ptr = &fb_asset;
      ws_cairo = fb_asset->full_cairo;
      wp_tex = fb_asset->full_tex;
    }
    const double wp_src_w =
        (ws_asset_ptr != nullptr && (*ws_asset_ptr)->source_w > 0)
            ? static_cast<double> ((*ws_asset_ptr)->source_w)
            : 0.0;
    const double wp_src_h =
        (ws_asset_ptr != nullptr && (*ws_asset_ptr)->source_h > 0)
            ? static_cast<double> ((*ws_asset_ptr)->source_h)
            : 0.0;

    const WallpaperFit wp_fit =
        use_live
            ? WallpaperFit::Fill
            : (ws_slot != nullptr ? ws_slot->resolved.fit
                                  : fb_resolved.fit);
    auto resolve_desktop_rgba = [&] () -> GdkRGBA {
      uint32_t rgb = 0;
      if (ws_slot != nullptr) {
        rgb = ws_slot->resolved.color_rgb;
      } else {
        DWORD c = GetSysColor (COLOR_DESKTOP);
        rgb = (static_cast<uint32_t> (GetRValue (c)) << 16) |
              (static_cast<uint32_t> (GetGValue (c)) << 8) |
              static_cast<uint32_t> (GetBValue (c));
        if (rgb == 0)
          rgb = 0x222226u;
      }
      return GdkRGBA{((rgb >> 16) & 0xff) / 255.0f,
                     ((rgb >> 8) & 0xff) / 255.0f,
                     (rgb & 0xff) / 255.0f, 1.0f};
    };

    // Fast path for pre-decoded Cairo wallpaper surfaces (avoid wrapping the
    // entire 2-3M pixel card in a GskRoundedClipNode, which forces GskCairoRenderer
    // to rasterize a full-screen antialiased clip mask and disables Pixman's
    // CAIRO_OPERATOR_SOURCE SIMD blitter). Instead, paint the 3 disjoint
    // axis-aligned interior rectangles (~99.9% of pixels) with OPERATOR_SOURCE
    // and fill the 4 tiny r x r corner arcs individually (~2,300 pixels total).
    if (ws_cairo != nullptr) {
      const double tw = static_cast<double> (
          cairo_image_surface_get_width (ws_cairo));
      const double th = static_cast<double> (
          cairo_image_surface_get_height (ws_cairo));
      if (tw > 0.0 && th > 0.0) {
        const double wa_h_px =
            std::max<double> (v->m_bg_full.bottom - v->m_bg_full.top, 1.0);
        const double panel_ratio =
            (v->m_panel_height > 0)
                ? (static_cast<double> (v->m_panel_height) / wa_h_px)
                : 0.0;
        WallpaperDrawRect wr = compute_workarea_wallpaper_draw_rect_for_fit (
            rx, ry, rw, rh, tw, th, panel_ratio, wp_fit,
            static_cast<double> (v->m_monitor_w),
            static_cast<double> (v->m_monitor_h), &v->m_mon_rect, &virtual_rc,
            wp_src_w, wp_src_h);
        if (wr.w > 0.0 && wr.h > 0.0) {
          if (!wr.needs_bg_fill) {
            cairo_t *cr = gtk_snapshot_append_cairo (snapshot, &rect);
            cairo_set_source_surface (cr, ws_cairo, 0.0, 0.0);
            cairo_pattern_t *pat = cairo_get_source (cr);
            cairo_matrix_t mat;
            cairo_matrix_init_scale (&mat, tw / wr.w, th / wr.h);
            cairo_matrix_translate (&mat, -wr.x, -wr.y);
            cairo_pattern_set_matrix (pat, &mat);
            cairo_pattern_set_filter (
                pat, animating ? CAIRO_FILTER_FAST : CAIRO_FILTER_BILINEAR);
            if (wr.repeat_tile)
              cairo_pattern_set_extend (pat, CAIRO_EXTEND_REPEAT);
            else
              cairo_pattern_set_extend (pat, CAIRO_EXTEND_PAD);

            const double r =
                use_rounded
                    ? std::min ({static_cast<double> (v->m_bg_radius),
                                 static_cast<double> (rw) * 0.5,
                                 static_cast<double> (rh) * 0.5})
                    : 0.0;
            if (r <= 0.5) {
              cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
              cairo_set_antialias (cr, CAIRO_ANTIALIAS_NONE);
              cairo_rectangle (cr, rx, ry, rw, rh);
              cairo_fill (cr);
            } else {
              const double ri = std::min ({std::ceil (r),
                                           static_cast<double> (rw) * 0.5,
                                           static_cast<double> (rh) * 0.5});
              cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
              cairo_set_antialias (cr, CAIRO_ANTIALIAS_NONE);
              if (rh > 2.0 * ri)
                cairo_rectangle (cr, rx, ry + ri, rw, rh - 2.0 * ri);
              if (rw > 2.0 * ri) {
                cairo_rectangle (cr, rx + ri, ry, rw - 2.0 * ri, ri);
                cairo_rectangle (cr, rx + ri, ry + rh - ri, rw - 2.0 * ri, ri);
              }
              cairo_fill (cr);

              // Fill each corner independently so Cairo's mask extents remain
              // bounded to r x r instead of expanding across the entire screen.
              constexpr double kPi = 3.14159265358979323846;
              cairo_set_operator (cr, CAIRO_OPERATOR_OVER);
              cairo_set_antialias (
                  cr, animating ? CAIRO_ANTIALIAS_FAST : CAIRO_ANTIALIAS_DEFAULT);

              // Top-left
              cairo_move_to (cr, rx + ri, ry + ri);
              cairo_line_to (cr, rx, ry + ri);
              cairo_arc (cr, rx + r, ry + r, r, kPi, 1.5 * kPi);
              cairo_line_to (cr, rx + ri, ry);
              cairo_close_path (cr);
              cairo_fill (cr);

              // Top-right
              cairo_move_to (cr, rx + rw - ri, ry + ri);
              cairo_line_to (cr, rx + rw - ri, ry);
              cairo_arc (cr, rx + rw - r, ry + r, r, 1.5 * kPi, 2.0 * kPi);
              cairo_line_to (cr, rx + rw, ry + ri);
              cairo_close_path (cr);
              cairo_fill (cr);

              // Bottom-right
              cairo_move_to (cr, rx + rw - ri, ry + rh - ri);
              cairo_line_to (cr, rx + rw, ry + rh - ri);
              cairo_arc (cr, rx + rw - r, ry + rh - r, r, 0.0, 0.5 * kPi);
              cairo_line_to (cr, rx + rw - ri, ry + rh);
              cairo_close_path (cr);
              cairo_fill (cr);

              // Bottom-left
              cairo_move_to (cr, rx + ri, ry + rh - ri);
              cairo_line_to (cr, rx + ri, ry + rh);
              cairo_arc (cr, rx + r, ry + rh - r, r, 0.5 * kPi, kPi);
              cairo_line_to (cr, rx, ry + rh - ri);
              cairo_close_path (cr);
              cairo_fill (cr);
            }
            cairo_destroy (cr);
            painted_tex = true;
          } else {
            if (use_rounded)
              gtk_snapshot_push_rounded_clip (snapshot, &clip);
            else
              gtk_snapshot_push_clip (snapshot, &rect);
            GdkRGBA bg = resolve_desktop_rgba ();
            gtk_snapshot_append_color (snapshot, &bg, &rect);
            cairo_t *cr = gtk_snapshot_append_cairo (snapshot, &rect);
            if (animating)
              cairo_set_antialias (cr, CAIRO_ANTIALIAS_FAST);
            cairo_translate (cr, wr.x, wr.y);
            cairo_scale (cr, wr.w / tw, wr.h / th);
            cairo_set_source_surface (cr, ws_cairo, 0.0, 0.0);
            cairo_pattern_t *pat = cairo_get_source (cr);
            cairo_pattern_set_filter (
                pat, animating ? CAIRO_FILTER_FAST : CAIRO_FILTER_BILINEAR);
            if (wr.repeat_tile) {
              cairo_pattern_set_extend (pat, CAIRO_EXTEND_REPEAT);
              cairo_paint (cr);
            } else {
              cairo_pattern_set_extend (pat, CAIRO_EXTEND_PAD);
              cairo_rectangle (cr, 0.0, 0.0, tw, th);
              cairo_fill (cr);
            }
            cairo_destroy (cr);
            gtk_snapshot_pop (snapshot);
            painted_tex = true;
          }
        }
      }
    }
    if (!painted_tex) {
      if (use_rounded)
        gtk_snapshot_push_rounded_clip (snapshot, &clip);
      else
        gtk_snapshot_push_clip (snapshot, &rect);
      if (wp_tex != nullptr) {
        double tw = gdk_texture_get_width (wp_tex);
        double th = gdk_texture_get_height (wp_tex);
        if (tw > 0 && th > 0) {
          const double wa_h_px =
              std::max<double> (v->m_bg_full.bottom - v->m_bg_full.top, 1.0);
          const double panel_ratio =
              (v->m_panel_height > 0)
                  ? (static_cast<double> (v->m_panel_height) / wa_h_px)
                  : 0.0;
          WallpaperDrawRect wr = compute_workarea_wallpaper_draw_rect_for_fit (
              rx, ry, rw, rh, tw, th, panel_ratio, wp_fit,
              static_cast<double> (v->m_monitor_w),
              static_cast<double> (v->m_monitor_h), &v->m_mon_rect, &virtual_rc,
              wp_src_w, wp_src_h);
          if (wr.needs_bg_fill) {
            GdkRGBA bg = resolve_desktop_rgba ();
            gtk_snapshot_append_color (snapshot, &bg, &rect);
          }
          graphene_rect_t tex_rect;
          graphene_rect_init (&tex_rect, static_cast<float> (wr.x),
                              static_cast<float> (wr.y),
                              static_cast<float> (wr.w),
                              static_cast<float> (wr.h));
          const GskScalingFilter tex_filter =
              animating ? GSK_SCALING_FILTER_NEAREST : GSK_SCALING_FILTER_LINEAR;
          if (wr.repeat_tile) {
            gtk_snapshot_push_repeat (snapshot, &rect, &tex_rect);
            gtk_snapshot_append_scaled_texture (snapshot, wp_tex, tex_filter,
                                                &tex_rect);
            gtk_snapshot_pop (snapshot);
          } else {
            gtk_snapshot_append_scaled_texture (snapshot, wp_tex, tex_filter,
                                                &tex_rect);
          }
          painted_tex = true;
        }
      }
      if (!painted_tex) {
        GdkRGBA desktop_color = resolve_desktop_rgba ();
        gtk_snapshot_append_color (snapshot, &desktop_color, &rect);
      }
      gtk_snapshot_pop (snapshot);
    }
  };

  for (int d = 0; d < box_count; ++d) {
    if (d != active_ws)
      draw_ws_box (d);
  }
  if (active_ws >= 0 && active_ws < box_count)
    draw_ws_box (active_ws);
}



}  // namespace ov_detail
}  // namespace winome
