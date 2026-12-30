// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// OverviewView DWM preview slot management, workspace thumbnail mini-previews,
// ControlsManager geometry computation, widget placement, and full
// place_overview_locked layout extracted from overview.cpp (Item #65 Stage 5).

#include "overview-internal.h"

namespace winome {
namespace ov_detail {

void OverviewView::create_previews (bool at_start_rects, LONG x_offset, bool reorder_existing, bool use_current_rects)
{
HWND host = slot_thumb_host_hwnd ();
if (host == nullptr)
  return;

// DWM composites thumbnails registered on the same destination HWND in
// registration order (earlier = bottom, later = top). Register in reverse
// desktop Z-order (backmost window first, frontmost window z_order == 0
// last) so the active foreground window always renders on top of background
// windows during the open/close transitions — and always AFTER m_mini_slots
// so workspace thumbnail previews never float above real workspace windows.
// Register inactive workspaces' windows first and active workspace windows
// last (each group back-to-front by desktop z_order) so neighboring
// workspaces never fly on top of active workspace windows during APP_GRID
// or close transitions.
const int ws_count = std::max (static_cast<int> (m_desktops.size ()), 1);
const int active_ws = std::clamp (m_desktop_active, 0, ws_count - 1);
std::vector<size_t> order (m_slots.size ());
for (size_t i = 0; i < m_slots.size (); ++i)
  order[i] = i;
std::stable_sort (order.begin (), order.end (),
                  [this, active_ws] (size_t a, size_t b) {
                    const bool a_act = (m_slots[a].desktop_index == active_ws);
                    const bool b_act = (m_slots[b].desktop_index == active_ws);
                    if (a_act != b_act)
                      return !a_act && b_act;
                    return m_slots[a].z_order > m_slots[b].z_order;
                  });

for (size_t idx : order) {
  SlotEntry &e = m_slots[idx];
  const bool was_reused = (e.thumb != nullptr);
  if (reorder_existing && e.thumb != nullptr) {
    DwmUnregisterThumbnail (e.thumb);
    e.thumb = nullptr;
  }
  if (e.thumb == nullptr) {
    HTHUMBNAIL thumb = nullptr;
    if (SUCCEEDED (DwmRegisterThumbnail (host, e.target, &thumb)) &&
        thumb != nullptr) {
      e.thumb = thumb;
      init_slot_thumb_source (e);
    }
  } else {
    // Always refresh DWM source size & extended frame bounds on rebuild even
    // for reused thumbnails so maximize/restore/resize/borderless changes on
    // a live non-linked monitor never stretch or crop the preview.
    init_slot_thumb_source (e);
  }
  if (e.thumb != nullptr) {
    m_top_registered_thumb = e.thumb;
    e.thumb_applied = false;
    if ((was_reused || use_current_rects) && x_offset == 0) {
      apply_thumb_rect (e, e.current, e.current_opacity, true);
    } else if (m_search_mode) {
      apply_thumb_rect (e, translate_rect_x (e.rect, x_offset), 0, true);
    } else if (at_start_rects) {
      apply_thumb_rect (e, e.start, e.minimized ? 0 : 255, true);
    } else {
      apply_thumb_rect (e, translate_rect_x (e.rect, x_offset),
                        e.current_opacity, true);
    }
  } else {
    e.thumb_applied = false;
  }
}
}

void OverviewView::destroy_remote_mini_previews (void)
{
for (RemoteMiniSlot &rm : m_remote_mini_slots) {
  if (rm.thumb != nullptr)
    DwmUnregisterThumbnail (rm.thumb);
}
m_remote_mini_slots.clear ();
if (g_thumb_badges_owner_view == this)
  thumb_badges_hide ();
}

void OverviewView::sync_remote_mini_previews (void)
{
if (m_thumbs == nullptr || m_window == nullptr)
  return;
const bool has_targets = overview_thumbs_has_remote_targets (m_thumbs);
if (!has_targets) {
  if (!m_remote_mini_slots.empty () || g_thumb_badges_owner_view == this)
    destroy_remote_mini_previews ();
  return;
}
const double expand = overview_thumbs_get_remote_expand (m_thumbs);
// Keep floating "2·1" badge overlay synchronized above remote DWM thumbnails (#50).
thumb_badges_update_for_view (this, expand);
if (m_remote_mini_slots.empty ())
  return;
const int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
const BYTE base_op = m_mini_target_opacity > 0 ? m_mini_target_opacity : 255;
const BYTE eff_op = static_cast<BYTE> (std::clamp<int> (
    static_cast<int> (std::lround (static_cast<double> (base_op) * expand)),
    0, 255));
const double pad = 2.0 * scale;

for (RemoteMiniSlot &rm : m_remote_mini_slots) {
  if (rm.thumb == nullptr)
    continue;
  GdkRectangle rpill{};
  const bool have_pill =
      (eff_op > 0 && expand > 0.05 &&
       overview_thumbs_get_remote_rect (m_thumbs, rm.remote_index, &rpill) &&
       rpill.width >= 6 && rpill.height >= 6);
  if (!have_pill) {
    if (!rm.props_applied || rm.last_visible) {
      DWM_THUMBNAIL_PROPERTIES props = {};
      props.dwFlags =
          DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
      props.fVisible = FALSE;
      props.opacity = 0;
      props.fSourceClientAreaOnly = FALSE;
      DwmUpdateThumbnailProperties (rm.thumb, &props);
      rm.last_visible = false;
      rm.last_opacity = 0;
      rm.props_applied = true;
    }
    continue;
  }
  const double inset = rm.full_pill_bleed ? 0.0 : pad;
  const double ox =
      static_cast<double> (m_thumbs_rect.left) + rpill.x * scale + inset;
  const double oy =
      static_cast<double> (m_thumbs_rect.top) + rpill.y * scale + inset;
  const double pw = std::max (rpill.width * scale - 2.0 * inset, 1.0);
  const double ph = std::max (rpill.height * scale - 2.0 * inset, 1.0);
  RECT dest{};
  dest.left = static_cast<LONG> (std::lround (ox + rm.norm_left * pw));
  dest.top = static_cast<LONG> (std::lround (oy + rm.norm_top * ph));
  dest.right = static_cast<LONG> (std::lround (ox + rm.norm_right * pw));
  dest.bottom = static_cast<LONG> (std::lround (oy + rm.norm_bottom * ph));
  if (dest.right - dest.left < 1 || dest.bottom - dest.top < 1)
    continue;
  if (rm.props_applied && rm.last_visible && rm.last_opacity == eff_op &&
      EqualRect (&rm.last_dest, &dest)) {
    continue;
  }
  DWM_THUMBNAIL_PROPERTIES props = {};
  props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_RECTDESTINATION |
                  DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
  if (rm.has_base_src) {
    props.dwFlags |= DWM_TNP_RECTSOURCE;
    props.rcSource = rm.base_src_rect;
  }
  props.fVisible = TRUE;
  props.opacity = eff_op;
  props.rcDestination = dest;
  props.fSourceClientAreaOnly = FALSE;
  DwmUpdateThumbnailProperties (rm.thumb, &props);
  rm.last_visible = true;
  rm.last_opacity = eff_op;
  rm.last_dest = dest;
  rm.props_applied = true;
}
}

void OverviewView::create_remote_mini_previews (const std::vector<RemoteMonitorThumbTarget> &targets)
{
destroy_remote_mini_previews ();
if (m_hwnd == nullptr || targets.empty ())
  return;

const std::string live_mode =
    sanitize_live_wallpaper_mode (winome::get_config ().live_wallpaper_mode);
const bool allow_live_dwm = (live_mode == "live");

struct CachedMonWins {
  HMONITOR mon = nullptr;
  RECT mon_rect{};
  int panel_h = 0;
  HWND live_hwnd = nullptr;
  RECT live_host_rc{};
  std::vector<OvWindowInfo> wins;
  std::vector<int> win_ws;
  int active_ws = 0;
};
std::vector<CachedMonWins> cache;
for (const auto &rt : targets) {
  if (rt.is_activate_original || rt.monitor == nullptr)
    continue;
  bool seen = false;
  for (const auto &c : cache) {
    if (c.mon == rt.monitor) {
      seen = true;
      break;
    }
  }
  if (seen)
    continue;
  MONITORINFO rmi{};
  rmi.cbSize = sizeof (rmi);
  if (!GetMonitorInfoW (rt.monitor, &rmi))
    continue;
  CachedMonWins cm{};
  cm.mon = rt.monitor;
  cm.mon_rect = rmi.rcMonitor;
  cm.panel_h = m_panel_height;
  for (const auto &up : g_views) {
    if (up && up->m_monitor == rt.monitor && up->m_panel_height > 0) {
      cm.panel_h = up->m_panel_height;
      break;
    }
  }
  if (allow_live_dwm) {
    LiveWallpaperTarget lt = live_wallpaper_detect_target (cm.mon_rect);
    if (lt.active && lt.capture_hwnd != nullptr && IsWindow (lt.capture_hwnd)) {
      cm.live_hwnd = lt.capture_hwnd;
      cm.live_host_rc = lt.host_rect;
      GetWindowRect (lt.capture_hwnd, &cm.live_host_rc);
    }
  }
  cm.active_ws = std::max (0, ws::active_for_monitor (rt.monitor));
  std::vector<OvWindowInfo> raw_all;
  EnumContext ctx{rt.monitor, rmi.rcMonitor, &raw_all, false, true,
                  winome::get_config ().overview_window_blacklist};
  EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));
  cm.wins.reserve (raw_all.size ());
  cm.win_ws.reserve (raw_all.size ());
  for (const OvWindowInfo &w : raw_all) {
    int wd = ws::window_workspace (w.hwnd, rt.monitor);
    if (window_cloaked_flags (w.hwnd) != 0 && wd < 0)
      continue;
    cm.wins.push_back (w);
    cm.win_ws.push_back (wd);
  }
  cache.push_back (std::move (cm));
}

for (size_t ri = 0; ri < targets.size (); ++ri) {
  const auto &rt = targets[ri];
  if (rt.is_activate_original || rt.monitor == nullptr)
    continue;
  const CachedMonWins *cm = nullptr;
  for (const auto &c : cache) {
    if (c.mon == rt.monitor) {
      cm = &c;
      break;
    }
  }
  if (cm == nullptr)
    continue;
  const LONG mw = std::max<LONG> (cm->mon_rect.right - cm->mon_rect.left, 1);
  const LONG mh = std::max<LONG> (cm->mon_rect.bottom - cm->mon_rect.top, 1);
  const RECT porthole = {0, cm->panel_h, mw, mh};
  const double pw = std::max<double> (porthole.right - porthole.left, 1.0);
  const double ph = std::max<double> (porthole.bottom - porthole.top, 1.0);

  // Register remote monitor's live wallpaper DWM thumbnail FIRST (edge-to-edge)
  // so Monitor 2's live wallpaper renders inside unlinked remote workspace
  // pills underneath that monitor's mini app windows.
  if (cm->live_hwnd != nullptr && IsWindow (cm->live_hwnd)) {
    HTHUMBNAIL wp_thumb = nullptr;
    if (SUCCEEDED (DwmRegisterThumbnail (m_hwnd, cm->live_hwnd, &wp_thumb)) &&
        wp_thumb != nullptr) {
      SIZE src_sz{};
      if (SUCCEEDED (DwmQueryThumbnailSourceSize (wp_thumb, &src_sz)) &&
          src_sz.cx > 0 && src_sz.cy > 0) {
        RemoteMiniSlot wp_rm{};
        wp_rm.thumb = wp_thumb;
        wp_rm.remote_index = static_cast<int> (ri);
        wp_rm.norm_left = 0.0;
        wp_rm.norm_top = 0.0;
        wp_rm.norm_right = 1.0;
        wp_rm.norm_bottom = 1.0;
        wp_rm.full_pill_bleed = true;
        wp_rm.base_src_rect = winome::compute_dwm_live_wallpaper_source_rect (
            cm->live_host_rc, cm->mon_rect, src_sz.cx, src_sz.cy,
            cm->panel_h);
        wp_rm.has_base_src = true;
        m_remote_mini_slots.push_back (wp_rm);
      } else {
        DwmUnregisterThumbnail (wp_thumb);
      }
    }
  }

  for (size_t i = cm->wins.size (); i-- > 0;) {
    const int wd = cm->win_ws[i];
    if (wd != rt.workspace_index &&
        !(wd < 0 && rt.workspace_index == cm->active_ws)) {
      continue;
    }
    if (IsIconic (cm->wins[i].hwnd))
      continue;
    const RECT r = cm->wins[i].rect;
    RECT c{};
    c.left = std::max (r.left, porthole.left);
    c.top = std::max (r.top, porthole.top);
    c.right = std::min (r.right, porthole.right);
    c.bottom = std::min (r.bottom, porthole.bottom);
    if (c.right <= c.left || c.bottom <= c.top)
      continue;
    HTHUMBNAIL thumb = nullptr;
    if (SUCCEEDED (DwmRegisterThumbnail (m_hwnd, cm->wins[i].hwnd, &thumb)) &&
        thumb != nullptr) {
      RemoteMiniSlot rm{};
      rm.thumb = thumb;
      rm.remote_index = static_cast<int> (ri);
      rm.norm_left = static_cast<double> (c.left - porthole.left) / pw;
      rm.norm_top = static_cast<double> (c.top - porthole.top) / ph;
      rm.norm_right = static_cast<double> (c.right - porthole.left) / pw;
      rm.norm_bottom = static_cast<double> (c.bottom - porthole.top) / ph;
      m_remote_mini_slots.push_back (rm);
    }
  }
}
sync_remote_mini_previews ();
}

void OverviewView::destroy_mini_previews (void)
{
destroy_remote_mini_previews ();
for (MiniSlot &m : m_mini_slots)
  if (m.thumb != nullptr)
    DwmUnregisterThumbnail (m.thumb);
m_mini_slots.clear ();
if (is_dcomp_wallpaper_active ())
  m_dcomp_layer->clear_thumb_corner_masks (!m_defer_dcomp_commit);
m_mini_target_opacity = 0;
}

void OverviewView::build_mini_occluder_boxes (std::vector<RECT> *out)
{
out->clear ();
if (!m_ws_cur_boxes.empty ())
  *out = m_ws_cur_boxes;
else if (m_bg_cur.right > m_bg_cur.left && m_bg_cur.bottom > m_bg_cur.top)
  out->push_back (m_bg_cur);
}

void OverviewView::flush_pending_dwm_frame (void)
{
if (!m_dwm_frame_pending)
  return;
const gint64 dwm_t0 = g_get_monotonic_time ();
m_dwm_frame_pending = false;
for (SlotEntry &s : m_slots) {
  if (s.has_pending_dwm) {
    s.has_pending_dwm = false;
    apply_thumb_rect (s, s.pending_rect, s.pending_opacity);
  }
}
for (SlotEntry &ls : m_peek_leaving) {
  if (ls.has_pending_dwm) {
    ls.has_pending_dwm = false;
    apply_thumb_rect (ls, ls.pending_rect, ls.pending_opacity);
  }
}
if (m_dwm_pending_has_mini) {
  m_dwm_pending_has_mini = false;
  set_mini_opacity (m_dwm_pending_mini_opacity);
}
const gint64 dwm_dt = g_get_monotonic_time () - dwm_t0;
if (dwm_dt > m_anim_dwm_flush_max_us)
  m_anim_dwm_flush_max_us = dwm_dt;
}

void OverviewView::clear_pending_dwm_frame (void)
{
m_dwm_frame_pending = false;
m_dwm_pending_has_mini = false;
for (SlotEntry &s : m_slots)
  s.has_pending_dwm = false;
for (SlotEntry &ls : m_peek_leaving)
  ls.has_pending_dwm = false;
}

void OverviewView::on_overview_after_paint (GdkFrameClock *clock G_GNUC_UNUSED, gpointer user_data G_GNUC_UNUSED)
{
if (!m_gl_backing_sanitized) {
  m_gl_backing_sanitized = true;
  winome::sanitize_gdk_gl_backing_windows ();
}
const gint64 ap_now_us = g_get_monotonic_time ();
if (m_anim.started && m_anim.source != 0 && m_anim_paint_start_us > 0) {
  const gint64 paint_dt = ap_now_us - m_anim_paint_start_us;
  if (paint_dt >= 0 && paint_dt < 250000 && paint_dt > m_anim_paint_max_us)
    m_anim_paint_max_us = paint_dt;
  m_anim_paint_start_us = 0;
}
if (m_open_perf_pending && m_open_perf_tick0_exit_us != 0 &&
    m_open_perf_paint0_us == 0) {
  m_open_perf_paint0_us = ap_now_us;
}
flush_pending_dwm_frame ();
if (m_clear_dcomp_app_grid_on_after_paint ||
    m_clear_dcomp_thumbs_on_after_paint) {
  const bool clear_ag = m_clear_dcomp_app_grid_on_after_paint;
  const bool clear_th = m_clear_dcomp_thumbs_on_after_paint;
  m_clear_dcomp_app_grid_on_after_paint = false;
  m_clear_dcomp_thumbs_on_after_paint = false;
  if (m_dcomp_layer) {
    if (clear_ag)
      m_dcomp_layer->clear_app_grid_overlay (!clear_th);
    if (clear_th)
      m_dcomp_layer->clear_thumbs_overlay (true);
  }
  if (clear_ag && m_target_state == ControlsState::APP_GRID &&
      m_app_grid_clip != nullptr) {
    app_grid_clip_schedule_page0_capture (m_app_grid_clip);
  }
}
if (m_uncloak_on_after_paint && m_window != nullptr &&
    gtk_widget_get_visible (m_window) &&
    m_target_state != ControlsState::HIDDEN &&
    (m_anim.started || m_anim.source == 0)) {
  m_overview_painted_for_open = true;
  try_complete_open_uncloak (false);
}
}

void OverviewView::disconnect_after_paint_hook (void)
{
if (m_overview_clock != nullptr) {
  if (m_overview_paint_id != 0)
    g_signal_handler_disconnect (m_overview_clock, m_overview_paint_id);
  if (m_overview_after_paint_id != 0)
    g_signal_handler_disconnect (m_overview_clock, m_overview_after_paint_id);
}
m_overview_clock = nullptr;
m_overview_paint_id = 0;
m_overview_after_paint_id = 0;
}

void OverviewView::ensure_after_paint_hook (GdkFrameClock *clock)
{
if (clock == nullptr)
  return;
if (m_overview_clock == clock && m_overview_after_paint_id != 0)
  return;
disconnect_after_paint_hook ();
m_overview_clock = clock;
m_overview_paint_id = g_signal_connect (
    clock, "paint", G_CALLBACK (on_overview_paint_cb), this);
m_overview_after_paint_id = g_signal_connect (
    clock, "after-paint", G_CALLBACK (on_overview_after_paint_cb), this);
}

void OverviewView::sync_mini_previews_visibility (BYTE opacity)
{
if (m_mini_slots.empty ()) {
  if (is_dcomp_wallpaper_active ())
    m_dcomp_layer->clear_thumb_corner_masks (!m_defer_dcomp_commit);
  return;
}

std::vector<RECT> occluders;
build_mini_occluder_boxes (&occluders);

const int dpi_scale =
    m_window != nullptr ? std::max (gtk_widget_get_scale_factor (m_window), 1)
                        : 1;
const double pivot_x =
    (static_cast<double> (m_thumbs_rect.left) + m_thumbs_rect.right) * 0.5;
const double pivot_y =
    (static_cast<double> (m_thumbs_rect.top) + m_thumbs_rect.bottom) * 0.5;
const double cur_scale = std::clamp (m_thumbs_cur_scale, 0.05, 2.0);
const double cur_ty_px = m_thumbs_cur_ty * dpi_scale;
const BYTE effective_opacity = opacity;
const double pill_radius_px =
    overview_thumbs_get_radius (m_thumbs) * dpi_scale * cur_scale;
const double inner_ind_radius_px =
    overview_thumbs_get_indicator_inner_radius (m_thumbs) * dpi_scale *
    cur_scale;
const int drop_tgt = overview_thumbs_get_drop_target (m_thumbs);
uint32_t active_accent_rgb = 0x3584E4u;
uint32_t drop_accent_rgb = 0x7AB8FAu;
{
  GdkRGBA acc{};
  if (winome_shell_active_accent_rgba (&acc)) {
    auto to_u8 = [] (float c) -> uint32_t {
      return static_cast<uint32_t> (
          std::clamp<int> (static_cast<int> (std::lround (c * 255.0f)), 0, 255));
    };
    active_accent_rgb =
        (to_u8 (acc.red) << 16) | (to_u8 (acc.green) << 8) | to_u8 (acc.blue);
    drop_accent_rgb =
        (to_u8 (acc.red * 0.75f + 0.25f) << 16) |
        (to_u8 (acc.green * 0.75f + 0.25f) << 8) |
        to_u8 (acc.blue * 0.75f + 0.25f);
  }
}
const bool indicator_settled =
    (m_last_thumbs_indicator_pos < 0.0 ||
     std::abs (m_last_thumbs_indicator_pos -
               static_cast<double> (m_desktop_active)) < 0.15);
std::vector<winome::DCompCornerMaskRect> thumb_corner_masks;

for (MiniSlot &m : m_mini_slots) {
  if (m.thumb == nullptr)
    continue;
  if (effective_opacity == 0) {
    if (!m.props_applied || m.last_visible) {
      DWM_THUMBNAIL_PROPERTIES props = {};
      props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_OPACITY |
                      DWM_TNP_SOURCECLIENTAREAONLY;
      props.fVisible = FALSE;
      props.opacity = 0;
      props.fSourceClientAreaOnly = FALSE;
      DwmUpdateThumbnailProperties (m.thumb, &props);
      m.last_visible = false;
      m.last_opacity = 0;
      m.props_applied = true;
    }
    continue;
  }

  if (!m.has_src_size) {
    SIZE sz{};
    if (SUCCEEDED (DwmQueryThumbnailSourceSize (m.thumb, &sz)) &&
        sz.cx > 0 && sz.cy > 0) {
      m.src_size = sz;
      m.has_src_size = true;
    }
  }

  const RECT transformed = transform_rect_around_pivot (
      m.rect, pivot_x, pivot_y, cur_scale, cur_ty_px);
  MiniThumbClipResult clip =
      compute_mini_thumb_clip (transformed, m.src_size, occluders);
  if (!clip.visible) {
    if (!m.props_applied || m.last_visible) {
      DWM_THUMBNAIL_PROPERTIES props = {};
      props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_OPACITY |
                      DWM_TNP_SOURCECLIENTAREAONLY;
      props.fVisible = FALSE;
      props.opacity = 0;
      props.fSourceClientAreaOnly = FALSE;
      DwmUpdateThumbnailProperties (m.thumb, &props);
      m.last_visible = false;
      m.last_opacity = 0;
      m.props_applied = true;
    }
    continue;
  }

  if (m.is_live_wp_pill && !m_dcomp_thumbs_active) {
    const bool is_active_pill =
        (indicator_settled && m.desktop_index >= 0 &&
         m.desktop_index == m_desktop_active);
    const bool is_drop_pill =
        (!is_active_pill && m.desktop_index >= 0 &&
         m.desktop_index == drop_tgt);
    const auto style = winome::resolve_thumb_pill_corner_mask (
        is_active_pill || is_drop_pill,
        is_active_pill ? active_accent_rgb : drop_accent_rgb, 0x222226u,
        pill_radius_px, inner_ind_radius_px, effective_opacity);
    winome::DCompCornerMaskRect cm{};
    cm.left = static_cast<float> (transformed.left);
    cm.top = static_cast<float> (transformed.top);
    cm.right = static_cast<float> (transformed.right);
    cm.bottom = static_cast<float> (transformed.bottom);
    cm.radius_px = static_cast<float> (style.radius_px);
    cm.backdrop_rgb = style.rgb;
    thumb_corner_masks.push_back (cm);
  }

  const bool uncropped = EqualRect (&clip.dest_rect, &transformed);
  bool set_src = false;
  if (m.has_base_src) {
    clip.src_rect = uncropped
                        ? m.base_src_rect
                        : winome::remap_dwm_sub_source_rect (
                              m.base_src_rect, transformed, clip.dest_rect);
    set_src = true;
  } else {
    if (uncropped && m.last_has_src && m.has_src_size) {
      clip.src_rect = RECT{0, 0, m.src_size.cx, m.src_size.cy};
    }
    set_src = m.has_src_size && (!uncropped || m.last_has_src);
  }
  if (m.props_applied && m.last_visible &&
      m.last_opacity == effective_opacity && m.last_has_src == set_src &&
      EqualRect (&m.last_dest, &clip.dest_rect) &&
      (!set_src || EqualRect (&m.last_src, &clip.src_rect))) {
    continue;
  }

  DWM_THUMBNAIL_PROPERTIES props = {};
  props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_RECTDESTINATION |
                  DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
  if (set_src)
    props.dwFlags |= DWM_TNP_RECTSOURCE;
  props.fVisible = TRUE;
  props.opacity = effective_opacity;
  props.rcDestination = clip.dest_rect;
  props.rcSource = clip.src_rect;
  props.fSourceClientAreaOnly = FALSE;
  DwmUpdateThumbnailProperties (m.thumb, &props);

  m.last_visible = true;
  m.last_opacity = effective_opacity;
  m.last_dest = clip.dest_rect;
  m.last_src = clip.src_rect;
  m.last_has_src = set_src;
  m.props_applied = true;
}

if (is_dcomp_wallpaper_active ()) {
  if (!thumb_corner_masks.empty ())
    m_dcomp_layer->update_thumb_corner_masks (thumb_corner_masks,
                                              !m_defer_dcomp_commit);
  else
    m_dcomp_layer->clear_thumb_corner_masks (!m_defer_dcomp_commit);
}
}

void OverviewView::set_mini_opacity (BYTE opacity)
{
m_mini_target_opacity = opacity;
sync_mini_previews_visibility (opacity);
}

void OverviewView::create_mini_previews (HMONITOR monitor, const RECT &monitor_rect, int thumbs_x, int thumbs_y, BYTE initial_opacity, const std::vector<OvWindowInfo> *pre_all, const std::vector<int> *pre_desktops)
{
destroy_mini_previews ();
if (m_hwnd == nullptr || m_desktops.empty () ||
    overview_thumbs_get_height (m_thumbs) <= 0)
  return;

std::vector<OvWindowInfo> local_all;
std::vector<int> local_desktops;
const std::vector<OvWindowInfo> *all_ptr = pre_all;
const std::vector<int> *desk_ptr = pre_desktops;
if (all_ptr == nullptr || desk_ptr == nullptr ||
    all_ptr->size () != desk_ptr->size ()) {
  std::vector<OvWindowInfo> raw_all;
  EnumContext ctx{monitor, monitor_rect, &raw_all, false, true,
                  winome::get_config ().overview_window_blacklist};
  EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));
  local_all.reserve (raw_all.size ());
  local_desktops.reserve (raw_all.size ());
  for (const OvWindowInfo &w : raw_all) {
    int wd = ws::window_workspace (w.hwnd, monitor);
    if (window_cloaked_flags (w.hwnd) != 0 && wd < 0)
      continue;
    local_all.push_back (w);
    local_desktops.push_back (wd);
  }
  all_ptr = &local_all;
  desk_ptr = &local_desktops;
}
const std::vector<OvWindowInfo> &all = *all_ptr;
const std::vector<int> &window_desktop = *desk_ptr;

int scale = gtk_widget_get_scale_factor (m_window);
int panel = (is_remote_peek_active () && m_peek_panel_height > 0)
                ? m_peek_panel_height
                : m_panel_height;
const winome::LiveWallpaperTarget &eff_live =
    is_remote_peek_active () ? m_peek_live_dwm_target : m_live_dwm_target;
const bool use_live_dwm_pills =
    eff_live.active && eff_live.capture_hwnd != nullptr &&
    IsWindow (eff_live.capture_hwnd);
overview_thumbs_set_live_dwm_active (m_thumbs, use_live_dwm_pills);
RECT live_host_rc = eff_live.host_rect;
if (use_live_dwm_pills)
  GetWindowRect (eff_live.capture_hwnd, &live_host_rc);

for (int d = 0; d < (int)m_desktops.size (); ++d) {
  GdkRectangle pill;
  if (!overview_thumbs_get_rect (m_thumbs, d, &pill))
    continue;

  // Exact edge-to-edge pill bounds in overview client physical pixels
  // (used for the live wallpaper background so there is zero inset gap).
  const double pill_left = (double)thumbs_x * scale + pill.x * scale;
  const double pill_top = (double)thumbs_y * scale + pill.y * scale;
  const double full_pill_w = std::max ((double)pill.width * scale, 1.0);
  const double full_pill_h = std::max ((double)pill.height * scale, 1.0);

  const double pad = 2.0 * scale;
  // App window previews inset slightly inside the pill so maximized windows
  // sit cleanly inside the wallpaper pill without touching the outer border.
  double ox = pill_left + pad;
  double oy = pill_top + pad;
  double pill_w = std::max (full_pill_w - 2.0 * pad, 1.0);
  double pill_h = std::max (full_pill_h - 2.0 * pad, 1.0);
  const LONG mon_w = std::max<LONG> (monitor_rect.right - monitor_rect.left, 1);
  const LONG mon_h = std::max<LONG> (monitor_rect.bottom - monitor_rect.top, 1);
  RECT porthole = {0, panel, mon_w, mon_h};
  double pw = std::max ((double)(porthole.right - porthole.left), 1.0);
  double ph = std::max ((double)(porthole.bottom - porthole.top), 1.0);
  // Strict uniform scaling (sx == sy) inside the pill so window previews
  // never stretch non-uniformly across heterogeneous monitor aspect ratios.
  double s_uni = std::min (pill_w / pw, pill_h / ph);
  double sx = s_uni;
  double sy = s_uni;
  ox = pill_left + (full_pill_w - pw * s_uni) * 0.5;
  oy = pill_top + (full_pill_h - ph * s_uni) * 0.5;

  // Register the pill's real-time live wallpaper DWM thumbnail FIRST at the
  // exact full pill rect (zero inset margin) so all mini app-window previews
  // for desktop @d render strictly on top of it.
  if (use_live_dwm_pills) {
    MiniSlot wp_m;
    wp_m.rect.left = (LONG)std::lround (pill_left);
    wp_m.rect.top = (LONG)std::lround (pill_top);
    wp_m.rect.right = (LONG)std::lround (pill_left + full_pill_w);
    wp_m.rect.bottom = (LONG)std::lround (pill_top + full_pill_h);
    if (wp_m.rect.right > wp_m.rect.left &&
        wp_m.rect.bottom > wp_m.rect.top) {
      HTHUMBNAIL wp_thumb = nullptr;
      if (SUCCEEDED (DwmRegisterThumbnail (
              m_hwnd, eff_live.capture_hwnd, &wp_thumb)) &&
          wp_thumb != nullptr) {
        SIZE src_sz{};
        if (SUCCEEDED (DwmQueryThumbnailSourceSize (wp_thumb, &src_sz)) &&
            src_sz.cx > 0 && src_sz.cy > 0) {
          wp_m.thumb = wp_thumb;
          wp_m.src_size = src_sz;
          wp_m.has_src_size = true;
          wp_m.base_src_rect = winome::compute_dwm_live_wallpaper_source_rect (
              live_host_rc, monitor_rect, src_sz.cx, src_sz.cy, panel);
          wp_m.has_base_src = true;
          wp_m.is_live_wp_pill = true;
          wp_m.desktop_index = d;
          m_mini_slots.push_back (wp_m);
        } else {
          DwmUnregisterThumbnail (wp_thumb);
        }
      }
    }
  }

  // Register back-to-front so frontmost windows render on top inside pills.
  for (size_t i = all.size (); i-- > 0;) {
    if (window_desktop[i] != d &&
        !(window_desktop[i] < 0 && d == m_desktop_active))
      continue;
    // GNOME WorkspaceThumbnail._isMyWindow: minimized windows are not showing
    // on their workspace and must not render as un-minimized rectangles.
    if (IsIconic (all[i].hwnd))
      continue;

    // Clip the window rect to the porthole (the workarea) before scaling.
    RECT r = all[i].rect;
    RECT c;
    c.left = std::max (r.left, porthole.left);
    c.top = std::max (r.top, porthole.top);
    c.right = std::min (r.right, porthole.right);
    c.bottom = std::min (r.bottom, porthole.bottom);
    if (c.right - c.left <= 0 || c.bottom - c.top <= 0)
      continue;

    MiniSlot m;
    m.thumb = nullptr;
    m.rect.left = (LONG)std::lround (ox + (c.left - porthole.left) * sx);
    m.rect.top = (LONG)std::lround (oy + (c.top - porthole.top) * sy);
    m.rect.right = (LONG)std::lround (ox + (c.right - porthole.left) * sx);
    m.rect.bottom = (LONG)std::lround (oy + (c.bottom - porthole.top) * sy);
    if (m.rect.right - m.rect.left < 1 || m.rect.bottom - m.rect.top < 1)
      continue;

    HTHUMBNAIL thumb = nullptr;
    if (SUCCEEDED (DwmRegisterThumbnail (m_hwnd, all[i].hwnd,
                                         &thumb)) &&
        thumb != nullptr) {
      m.thumb = thumb;
      SIZE src_sz{};
      if (SUCCEEDED (DwmQueryThumbnailSourceSize (thumb, &src_sz)) &&
          src_sz.cx > 0 && src_sz.cy > 0) {
        m.src_size = src_sz;
        m.has_src_size = true;
      }
      m_mini_slots.push_back (m);
    }
  }
}

set_mini_opacity (m_search_mode ? 0 : initial_opacity);
}

bool OverviewView::is_remote_peek_active () const
{
return m_peek_monitor != nullptr && m_peek_monitor != resolve_monitor ();
}

int OverviewView::monitor_display_number (HMONITOR mon) const
{
const auto monitors = enumerate_monitors ();
int idx = 0;
for (const auto &mi : monitors) {
  ++idx;
  if (mi.hmonitor == mon)
    return idx;
}
return 1;
}

void OverviewView::update_search_placeholder ()
{
if (m_search == nullptr || !GTK_IS_ENTRY (m_search))
  return;
if (m_drag_active && enumerate_monitors ().size () > 1) {
  gtk_entry_set_placeholder_text (
      GTK_ENTRY (m_search),
      winome::tr ("Flick window to move to another display",
                  "甩动窗口移动到其他显示器"));
  return;
}
if (is_remote_peek_active ()) {
  const int num = monitor_display_number (m_peek_monitor);
  char buf[128];
  if (winome::is_zh ()) {
    std::snprintf (buf, sizeof (buf), "预览显示器 %d · 点击窗口移至当前屏幕",
                   num);
  } else {
    std::snprintf (buf, sizeof (buf),
                   "Previewing Display %d · Click window to pull here", num);
  }
  gtk_entry_set_placeholder_text (GTK_ENTRY (m_search), buf);
  return;
}
gtk_entry_set_placeholder_text (
    GTK_ENTRY (m_search), winome::tr ("Type to search", "输入以搜索"));
}

void OverviewView::exit_remote_monitor_peek (bool rebuild)
{
if (m_peek_monitor == nullptr)
  return;
const HMONITOR prev_mon = m_peek_monitor;
const HMONITOR self_mon = resolve_monitor ();
if (rebuild && prev_mon != nullptr && self_mon != nullptr) {
  MONITORINFO pmi{};
  MONITORINFO smi{};
  pmi.cbSize = sizeof (pmi);
  smi.cbSize = sizeof (smi);
  if (GetMonitorInfoW (prev_mon, &pmi) && GetMonitorInfoW (self_mon, &smi)) {
    m_pending_peek_slide_dir =
        winome::resolve_monitor_peek_slide_dir (pmi.rcMonitor, smi.rcMonitor);
    m_peek_out_monitor = prev_mon;
    m_peek_out_mon_rect = pmi.rcMonitor;
    m_peek_out_live_dwm_target = m_peek_live_dwm_target;
    m_peek_out_panel_height =
        (m_peek_panel_height > 0) ? m_peek_panel_height : m_panel_height;
    m_peek_out_desktop_guids.clear ();
    m_peek_out_desktop_guids.reserve (m_desktops.size ());
    for (const auto &dt : m_desktops)
      m_peek_out_desktop_guids.push_back (dt.id);
  }
}
m_peek_monitor = nullptr;
m_peek_ws_index = 0;
update_search_placeholder ();
if (rebuild)
  rebuild_now ();
}

bool OverviewView::step_remote_monitor_peek (int step)
{
if (step == 0 || m_app_grid_mode || m_search_mode || m_folder_dialog_open ||
    m_drag_active || m_target_state == ControlsState::HIDDEN) {
  return false;
}
const auto monitors = enumerate_monitors ();
if (monitors.size () <= 1)
  return false;
const HMONITOR self_mon = resolve_monitor ();
const HMONITOR cur_mon =
    is_remote_peek_active () ? m_peek_monitor : self_mon;
std::vector<FlickMonitorCandidate> cands;
cands.reserve (monitors.size ());
for (const auto &mi : monitors) {
  if (mi.hmonitor != nullptr)
    cands.push_back (FlickMonitorCandidate{mi.hmonitor, mi.monitor_rect});
}
const HMONITOR next_mon =
    winome::resolve_clamped_monitor_peek_target (cands, cur_mon, step);
if (next_mon == nullptr || next_mon == cur_mon)
  return false;
if (next_mon == self_mon) {
  exit_remote_monitor_peek (true);
  return true;
}
MONITORINFO pmi{};
MONITORINFO nmi{};
pmi.cbSize = sizeof (pmi);
nmi.cbSize = sizeof (nmi);
if (cur_mon != nullptr && GetMonitorInfoW (cur_mon, &pmi) &&
    GetMonitorInfoW (next_mon, &nmi)) {
  m_pending_peek_slide_dir =
      winome::resolve_monitor_peek_slide_dir (pmi.rcMonitor, nmi.rcMonitor);
  m_peek_out_monitor = cur_mon;
  m_peek_out_mon_rect = pmi.rcMonitor;
  m_peek_out_live_dwm_target =
      is_remote_peek_active () ? m_peek_live_dwm_target : m_live_dwm_target;
  m_peek_out_panel_height =
      (is_remote_peek_active () && m_peek_panel_height > 0)
          ? m_peek_panel_height
          : m_panel_height;
  m_peek_out_desktop_guids.clear ();
  m_peek_out_desktop_guids.reserve (m_desktops.size ());
  for (const auto &dt : m_desktops)
    m_peek_out_desktop_guids.push_back (dt.id);
}
m_peek_monitor = next_mon;
m_peek_ws_index = std::max (0, ws::active_for_monitor (m_peek_monitor));
update_search_placeholder ();
rebuild_now ();
return true;
}

bool OverviewView::compute_geometry (HMONITOR monitor, const RECT &monitor_rect, int panel_height, PlacedGeometry *out, const std::unordered_map<HWND, int> *pre_window_desktops)
{
int scale = gtk_widget_get_scale_factor (m_window);
int mw = monitor_rect.right - monitor_rect.left;
int mh = monitor_rect.bottom - monitor_rect.top;
int wa_h = mh - panel_height;
if (wa_h <= 0 || scale <= 0)
  return false;

int spacing = (int)(wa_h * kVerticalSpacingRatio + 0.5);
int thumb_adjust = (int)(spacing * kThumbnailsAdjustTop + 0.5);
int thumb_adjust_bottom = (int)(spacing * kThumbnailsAdjustBottom + 0.5);

// Search entry: must be visible (and realized alongside m_window) before
// measuring; an unmapped/hidden GtkEntry reports preferred height 0 on the
// very first overview open, pushing ws_box_picker upward across the bar.
if (m_search != nullptr && !gtk_widget_get_visible (m_search))
  gtk_widget_set_visible (m_search, TRUE);
if (m_search_scale_bin != nullptr) {
  winome_ui_scale_bin_sync_for_monitor (m_search_scale_bin, monitor);
  if (!gtk_widget_get_visible (m_search_scale_bin))
    gtk_widget_set_visible (m_search_scale_bin, TRUE);
}
if (m_search != nullptr && gtk_widget_get_realized (m_window) &&
    !gtk_widget_get_realized (m_search)) {
  gtk_widget_realize (m_search);
}
int target_search_w = 0;
StEngine *engine = StEngine::get ();
if (engine != nullptr) {
  StEngine::Node node (*engine, nullptr, "", "search-entry", "");
  double v = 0;
  if (node.lookup_length ("width", &v) && v > 0)
    target_search_w = (int)(v + 0.5);
}
if (target_search_w <= 0)
  target_search_w = 352;
const double search_resid =
    m_search_scale_bin != nullptr
        ? winome_ui_scale_bin_get_scale (m_search_scale_bin)
        : 1.0;
const int scaled_target_search_w =
    std::max (1, static_cast<int> (std::ceil (target_search_w * search_resid)));
// Apply the desired minimum width BEFORE measuring so GTK4's actual natural
// width (which includes CSS `min-width: 24em` + horizontal padding/border)
// is used for horizontal centering; otherwise GtkFixed allocates a wider
// widget than `search_w` and shifts the entry right of center.
int search_min_w = 0, search_nat_w = 0;
int search_min_h = 0, search_nat_h = 0;
GtkWidget *search_box =
    m_search_scale_bin != nullptr ? m_search_scale_bin : m_search;
if (m_search != nullptr) {
  gtk_widget_set_size_request (m_search, target_search_w, -1);
  gtk_widget_measure (search_box, GTK_ORIENTATION_HORIZONTAL, -1,
                      &search_min_w, &search_nat_w, nullptr, nullptr);
  const int measure_w =
      std::max ({scaled_target_search_w, search_min_w, search_nat_w});
  gtk_widget_measure (search_box, GTK_ORIENTATION_VERTICAL, measure_w,
                      &search_min_h, &search_nat_h, nullptr, nullptr);
}
static int s_last_valid_search_h = 0;
if (search_nat_h > 0)
  s_last_valid_search_h = search_nat_h;
int search_w = std::max ({scaled_target_search_w, search_min_w, search_nat_w});
int search_h = search_nat_h > 0
                   ? search_nat_h
                   : (s_last_valid_search_h > 0 ? s_last_valid_search_h : 56);
m_placed_scale = scale;
m_placed_search_h = search_h;
int search_total = search_h * scale;

// Unified per-monitor role: Search & App Grid always enabled; Dash and
// multi-workspace controls follow workspace mode and dynamic Shell Primary
// (Independent & Span -> all monitors; PrimaryOnly -> Shell Primary only).
const OverviewMonitorRole role = resolve_monitor_overview_role (
    ws::effective_mode (), monitor_manager_is_shell_primary (monitor));

// Workspace thumbnails (ThumbnailsBox, aligned with upstream GNOME Shell
// workspaceThumbnail.js: dynamic workspaces hide until >2, fixed until >1,
// and always reveal while actively dragging a window).
const bool peeking_remote = is_remote_peek_active ();
int content_mw = mw;
int content_wa_h = wa_h;
int content_panel = panel_height;
if (peeking_remote && m_content_mon_rect.right > m_content_mon_rect.left &&
    m_content_mon_rect.bottom > m_content_mon_rect.top) {
  content_mw = static_cast<int> (m_content_mon_rect.right - m_content_mon_rect.left);
  for (const auto &up : g_views) {
    if (up && up->m_monitor == m_peek_monitor && up->m_panel_height > 0) {
      content_panel = up->m_panel_height;
      break;
    }
  }
  content_wa_h = std::max (
      static_cast<int> (m_content_mon_rect.bottom - m_content_mon_rect.top) -
          content_panel,
      1);
}
bool can_manage =
    !peeking_remote && role.multi_workspace && ws::can_manage_workspaces ();
const bool dynamic_ws =
    !peeking_remote &&
    (ws::effective_mode () == ws::MultiMonitorWorkspaceMode::Independent ||
     ws::effective_mode () == ws::MultiMonitorWorkspaceMode::PrimaryOnly);
int thumbs_h = 0;  // physical
m_thumbs_has_pills = should_show_overview_workspace_thumbs (
    peeking_remote ? true : role.multi_workspace, m_desktops.size (),
    dynamic_ws, m_drag_active);
if (m_thumbs_has_pills) {
  int box_h = (int)(wa_h * kMaxThumbnailScale) / scale;  // logical
  const double panel_ratio =
      (content_panel > 0 && content_wa_h > 0)
          ? (static_cast<double> (content_panel) /
             static_cast<double> (content_wa_h))
          : 0.0;
  GdkTexture *thumb_wp = active_wallpaper_thumb_texture ();
  if (peeking_remote) {
    for (const auto &up : g_views) {
      if (up && up->m_monitor == m_peek_monitor) {
        if (GdkTexture *peek_own =
                up->own_wallpaper_thumb_texture (m_peek_ws_index)) {
          thumb_wp = peek_own;
        }
        break;
      }
    }
  }
  overview_thumbs_repopulate (
      m_thumbs, (int)m_desktops.size (), m_desktop_active, box_h,
      (double)mw / scale, (double)content_mw, (double)content_wa_h,
      thumb_wp,
      can_manage, m_drag_active, panel_ratio);
  sync_thumbs_wallpapers ();
  thumbs_h = overview_thumbs_get_height (m_thumbs) * scale;
} else {
  invalidate_thumbs_gpu_snapshot ();
  overview_thumbs_repopulate (m_thumbs, 0, -1, 0, 0, 0, 0, nullptr, false,
                              false);
}
m_thumbs_has_pills = thumbs_h > 0;

m_show_dash = role.show_dash;
int dash_w = 0;
int dash_h = 0;
if (m_show_dash && m_dash != nullptr) {
  const double dash_resid =
      m_dash_scale_bin != nullptr
          ? winome_ui_scale_bin_sync_for_monitor (m_dash_scale_bin, monitor)
          : 1.0;
  int dash_max = (int)(wa_h * kDashMaxHeightRatio + 0.5);
  const int dash_max_css = std::max (
      1, static_cast<int> (std::lround (dash_max / (scale * dash_resid))));
  overview_dash_repopulate (m_dash, monitor, dash_max_css,
                            m_desktop_active, pre_window_desktops);
  dash_w = static_cast<int> (
               std::lround (overview_dash_get_width (m_dash) * dash_resid)) *
           scale;
  dash_h = std::min (
      static_cast<int> (
          std::lround (overview_dash_get_height (m_dash) * dash_resid)) *
          scale,
      dash_max);
}

// Picker container box (ControlsManagerLayout WINDOW_PICKER): match upstream
// overviewControls.js _computeWorkspacesBoxForState — thumb_adjust_bottom is
// multiplied by expandFraction (0 when thumbnails are hidden, 1 when shown).
// Add a subtle top breathing gap above searchEntry matching real GNOME (#46).
const int search_top_log = std::max (4, (spacing / 4) / scale);
const int search_top_px = search_top_log * scale;
int avail_bottom = wa_h - dash_h - spacing;
RECT box;
box.left = 0;
box.top = search_top_px + search_total + thumb_adjust + thumbs_h +
          (thumbs_h > 0 ? thumb_adjust_bottom : 0);
box.right = mw;
box.bottom = avail_bottom;

double wa_aspect =
    (content_wa_h > 0)
        ? ((double)content_mw / (double)content_wa_h)
        : ((double)mw / (double)wa_h);

// WINDOW_PICKER workspace box: match real GNOME's balanced breathing room
// (~74-76% of workarea height when thumbnails are hidden so 4:3 / tall
// displays never balloon to 85%+ and always preserve side margins & peek, #46).
const int raw_avail_picker_h = std::max ((int)(box.bottom - box.top), 72);
const int max_gnome_picker_h =
    (thumbs_h == 0)
        ? std::max (72, static_cast<int> (std::lround (wa_h * 0.76)))
        : raw_avail_picker_h;
const int avail_picker_h = std::min (raw_avail_picker_h, max_gnome_picker_h);
const int picker_side_margin = std::max (spacing, 36 * scale);
const int max_picker_w =
    peeking_remote ? std::max (72, mw - 2 * picker_side_margin) : mw;
const winome::FittedAspectSize picker_sz =
    winome::fit_aspect_size_in_bounds (wa_aspect, max_picker_w,
                                       avail_picker_h, 72);
const int picker_ws_w = picker_sz.width;
const int picker_ws_h = picker_sz.height;
int picker_ws_x = (mw - picker_ws_w) / 2;
int picker_ws_y = box.top + (raw_avail_picker_h - picker_ws_h) / 2;
RECT ws_box_picker = {picker_ws_x, picker_ws_y, picker_ws_x + picker_ws_w,
                      picker_ws_y + picker_ws_h};

// APP_GRID 15% workspace bar & AppGrid vertical band.
// Match upstream overviewControls.js _computeWorkspacesBoxForState(APP_GRID):
// workspaceBox.set_origin(0, startY + searchHeight + spacing).
int grid_ws_top = search_top_px + search_total + spacing;
const int min_app_grid_h =
    std::min (200 * scale, std::max (avail_bottom - grid_ws_top - spacing - 72, 0));
int max_ws_h = std::max (72, avail_bottom - grid_ws_top - spacing - min_app_grid_h);
int max_grid_h =
    std::clamp ((int)(wa_h * kSmallWorkspaceRatio + 0.5), 72, max_ws_h);
const int max_grid_w =
    peeking_remote ? std::max (72, mw - 2 * picker_side_margin) : mw;
const winome::FittedAspectSize grid_sz =
    winome::fit_aspect_size_in_bounds (wa_aspect, max_grid_w, max_grid_h, 72);
const int grid_ws_w = grid_sz.width;
const int grid_ws_h = grid_sz.height;
int grid_ws_x = (mw - grid_ws_w) / 2;
RECT ws_box_grid = {grid_ws_x, grid_ws_top, grid_ws_x + grid_ws_w,
                    grid_ws_top + grid_ws_h};
const int app_grid_top = ws_box_grid.bottom + spacing;
const int app_grid_bottom =
    std::max (app_grid_top + 180 * scale, avail_bottom - spacing / 2);
RECT app_grid_box = {0, app_grid_top, mw, std::min (app_grid_bottom, avail_bottom)};

out->ws_box_picker = ws_box_picker;
out->ws_box_grid = ws_box_grid;
out->app_grid_box = app_grid_box;
out->search_w = search_w;
out->search_h = search_h;
out->search_x = (mw / scale - search_w) / 2;
out->search_y = search_top_log;
const double sv_resid =
    m_search_view_scale_bin != nullptr
        ? winome_ui_scale_bin_sync_for_monitor (m_search_view_scale_bin,
                                                monitor)
        : 1.0;
int sv_top = search_top_px + search_total + spacing;
const int sv_margin = static_cast<int> (std::lround (48.0 * sv_resid));
const int sv_min_w = std::min (
    mw / scale, static_cast<int> (std::lround (400.0 * sv_resid)));
const int sv_max_w = static_cast<int> (std::lround (1044.0 * sv_resid));
int sv_w = std::clamp (mw / scale - sv_margin, sv_min_w,
                       std::max (sv_min_w, sv_max_w));
int sv_h = std::max ((avail_bottom - sv_top) / scale, 220);
out->search_view_w = sv_w;
out->search_view_h = sv_h;
out->search_view_x = (mw / scale - sv_w) / 2;
out->search_view_y = sv_top / scale;
out->dash_x = (mw - dash_w) / 2 / scale;
out->dash_y = (wa_h - dash_h) / scale;
out->thumbs_h = thumbs_h;
out->thumbs_x =
    thumbs_h > 0 ? (mw / scale - overview_thumbs_get_width (m_thumbs)) / 2
                 : 0;
out->thumbs_y = (search_top_px + search_total + thumb_adjust) / scale;

m_monitor_w = mw;
m_monitor_h = mh;
m_dash_top = wa_h - dash_h;

m_bg_full = RECT{0, 0, mw, wa_h};
m_bg_picker = ws_box_picker;
m_bg_grid = ws_box_grid;
m_bg_final = m_app_grid_mode ? ws_box_grid : ws_box_picker;

const int ws_count = std::max (static_cast<int> (m_desktops.size ()), 1);
const int active_ws = std::clamp (m_desktop_active, 0, ws_count - 1);
m_ws_full_boxes.resize (static_cast<size_t> (ws_count));
m_ws_picker_boxes.resize (static_cast<size_t> (ws_count));
m_ws_grid_boxes.resize (static_cast<size_t> (ws_count));
for (int d = 0; d < ws_count; ++d) {
  m_ws_full_boxes[static_cast<size_t> (d)] =
      full_box_for_desktop (d, active_ws, m_bg_full, ws_box_picker, mw,
                            scale);
  m_ws_picker_boxes[static_cast<size_t> (d)] =
      picker_box_for_desktop (d, static_cast<double> (active_ws),
                              ws_box_picker, mw, scale);
  m_ws_grid_boxes[static_cast<size_t> (d)] =
      grid_box_for_desktop (d, ws_count, static_cast<double> (active_ws),
                            ws_box_grid, mw, scale);
}

// .workspace-background border-radius (proportionally scaled in APP_GRID).
double base_radius = kWorkspaceRadiusFallback;
if (engine != nullptr) {
  StEngine::Node node (*engine, nullptr, "", "workspace-background", "");
  double v = 0;
  if (node.lookup_length ("border-radius", &v) && v > 0)
    base_radius = v;
}
out->radius_picker = base_radius;
double ratio = wa_h > 0
                   ? (double)(ws_box_grid.bottom - ws_box_grid.top) /
                         (double)wa_h
                   : kSmallWorkspaceRatio;
out->radius_grid = std::clamp (base_radius * ratio, 4.5, 6.0);
m_radius_picker = out->radius_picker;
m_radius_grid = out->radius_grid;
m_bg_radius_target = m_app_grid_mode ? m_radius_grid : m_radius_picker;
m_ws_box = m_app_grid_mode ? ws_box_grid : ws_box_picker;
return true;
}

bool OverviewView::apply_ws_boxes (const std::vector<RECT> &boxes, bool sync_mini)
{
const bool settled =
    (m_anim.source == 0 && m_switch_source == 0 && !is_any_swipe_active ());
const int active_ws =
    !boxes.empty ()
        ? std::clamp (m_desktop_active, 0, static_cast<int> (boxes.size ()) - 1)
        : 0;
const RECT active_rect =
    !boxes.empty () ? boxes[static_cast<size_t> (active_ws)] : m_bg_cur;
bool same = (boxes.size () == m_ws_cur_boxes.size ()) &&
            EqualRect (&m_bg_cur, &active_rect) &&
            m_ws_bg_last_radius == m_bg_radius &&
            m_ws_bg_settled_shadow_drawn == settled;
if (same) {
  for (size_t i = 0; i < boxes.size (); ++i) {
    if (!EqualRect (&boxes[i], &m_ws_cur_boxes[i])) {
      same = false;
      break;
    }
  }
}
if (same)
  return false;
m_ws_cur_boxes = boxes;
m_bg_cur = active_rect;
m_ws_bg_last_radius = m_bg_radius;
if (sync_mini)
  sync_mini_previews_visibility (m_mini_target_opacity);
if (is_dcomp_wallpaper_active ()) {
  sync_dcomp_wallpaper_cards ();
  return false;
}
if (m_ws_bg != nullptr) {
  gtk_widget_queue_draw (m_ws_bg);
  return true;
}
return false;
}

bool OverviewView::apply_bg_rect (const RECT &rect, bool sync_mini)
{
const bool settled =
    (m_anim.source == 0 && m_switch_source == 0 && !is_any_swipe_active ());
if (m_ws_cur_boxes.size () <= 1 && EqualRect (&m_bg_cur, &rect) &&
    m_ws_bg_last_radius == m_bg_radius &&
    m_ws_bg_settled_shadow_drawn == settled) {
  return false;
}
m_bg_cur = rect;
if (m_ws_cur_boxes.size () <= 1) {
  m_ws_cur_boxes.assign (1, rect);
} else {
  const int active_ws = std::clamp (
      m_desktop_active, 0, static_cast<int> (m_ws_cur_boxes.size ()) - 1);
  m_ws_cur_boxes[static_cast<size_t> (active_ws)] = rect;
}
m_ws_bg_last_radius = m_bg_radius;
if (sync_mini)
  sync_mini_previews_visibility (m_mini_target_opacity);
if (is_dcomp_wallpaper_active ()) {
  sync_dcomp_wallpaper_cards ();
  return false;
}
if (m_ws_bg != nullptr) {
  gtk_widget_queue_draw (m_ws_bg);
  return true;
}
return false;
}

void OverviewView::cancel_settle_hover (void)
{
if (m_settle_hover_timer != 0) {
  g_source_remove (m_settle_hover_timer);
  m_settle_hover_timer = 0;
}
}

gboolean OverviewView::settle_hover_cb (gpointer user_data G_GNUC_UNUSED)
{
m_settle_hover_timer = 0;
if (m_window == nullptr || !gtk_widget_get_visible (m_window) || !m_placed ||
    m_anim.source != 0 || m_switch_source != 0 || m_search_fade_source != 0 ||
    m_app_grid_mode || m_search_mode ||
    m_target_state != ControlsState::WINDOW_PICKER) {
  return G_SOURCE_REMOVE;
}
set_hover (slot_at_cursor ());
request_live_window_reconcile_soon (40);
recheck_overview_search_focus_on_settle ("settle-hover");
return G_SOURCE_REMOVE;
}

void OverviewView::schedule_settle_hover (guint delay_ms)
{
cancel_settle_hover ();
m_settle_hover_timer = g_timeout_add_full (
    G_PRIORITY_LOW, delay_ms, settle_hover_static_cb, this, nullptr);
}

void OverviewView::ensure_app_grid_synced (bool refresh_running)
{
if (m_app_grid == nullptr || m_grid_w <= 0 || m_grid_h <= 0)
  return;
const double ag_s = app_grid_clip_get_ui_scale (m_app_grid_clip);
const int child_w =
    std::max (1, static_cast<int> (std::lround (m_grid_w / ag_s)));
const int child_h =
    std::max (1, static_cast<int> (std::lround (m_grid_h / ag_s)));
app_grid_clip_set_bounds (m_app_grid_clip, m_grid_w, m_grid_h);
gtk_widget_set_size_request (m_app_grid, child_w, child_h);
app_grid_rebuild (m_app_grid, child_w, child_h, refresh_running);
if (!m_search_query.empty ())
  app_grid_set_query (m_app_grid, "");
}

void OverviewView::sync_app_grid_visible (bool visible)
{
if (m_app_grid_clip != nullptr)
  gtk_widget_set_visible (m_app_grid_clip, visible ? TRUE : FALSE);
if (m_app_grid != nullptr)
  gtk_widget_set_visible (m_app_grid, visible ? TRUE : FALSE);
}

void OverviewView::position_widgets (const PlacedGeometry &geo, bool opening, LONG switch_off_x)
{
(void)switch_off_x;
GtkWidget *search_host =
    m_search_scale_bin != nullptr ? m_search_scale_bin : m_search;
gtk_widget_set_size_request (search_host, geo.search_w, geo.search_h);
gtk_fixed_move (GTK_FIXED (m_root), search_host, geo.search_x, geo.search_y);

// Keep m_ws_bg fixed to the full workarea allocation and paint/clip m_bg_cur
// directly inside winome_workspace_bg_snapshot so 250ms animations do zero
// GtkFixed re-layout or size_request churn.
int scale = std::max (gtk_widget_get_scale_factor (m_window), 1);
if (m_ws_bg != nullptr) {
  const int full_w = std::max (
      static_cast<int> (m_bg_full.right - m_bg_full.left) / scale, 1);
  const int full_h = std::max (
      static_cast<int> (m_bg_full.bottom - m_bg_full.top) / scale, 1);
  gtk_widget_set_size_request (m_ws_bg, full_w, full_h);
  gtk_fixed_move (GTK_FIXED (m_root), m_ws_bg,
                  static_cast<int> (m_bg_full.left) / scale,
                  static_cast<int> (m_bg_full.top) / scale);
}

// The background starts at the full work area (radius 0) when opening —
// the open animation shrinks it into the target box. For relayouts, let
// place_overview_locked apply the final boxes AFTER deciding whether to
// animate from prev_ws_cur_boxes so DComp never flashes the settled state
// before replaying a relayout transition.
if (opening) {
  m_bg_radius = 0.0;
  apply_ws_boxes (m_ws_full_boxes);
}

GtkWidget *dash_host =
    m_dash_scale_bin != nullptr ? m_dash_scale_bin : m_dash;
if (dash_host != nullptr && m_show_dash)
  gtk_fixed_move (GTK_FIXED (m_root), dash_host, geo.dash_x, geo.dash_y);

// Thumbnails row (invisible for a single desktop, settled APP_GRID, or search).
gtk_fixed_move (GTK_FIXED (m_root), m_thumbs, geo.thumbs_x, geo.thumbs_y);
bool show_thumbs = !m_search_mode &&
                   (opening ? (geo.thumbs_h > 0)
                            : (!m_app_grid_mode && geo.thumbs_h > 0));
gtk_widget_set_visible (m_thumbs, show_thumbs);

GtkWidget *search_view_host =
    m_search_view_scale_bin != nullptr ? m_search_view_scale_bin
                                       : m_search_view;
if (search_view_host != nullptr) {
  gtk_widget_set_size_request (search_view_host, geo.search_view_w,
                               geo.search_view_h);
  gtk_fixed_move (GTK_FIXED (m_root), search_view_host,
                  geo.search_view_x, geo.search_view_y);
  const gboolean show_sv =
      (m_search_mode || m_search_fade_cur > 0.005) ? TRUE : FALSE;
  gtk_widget_set_visible (search_view_host, show_sv);
  if (m_search_view != nullptr && m_search_view != search_view_host)
    gtk_widget_set_visible (m_search_view, show_sv);
}

m_search_rect.left = geo.search_x * scale;
m_search_rect.top = geo.search_y * scale;
m_search_rect.right = (geo.search_x + geo.search_w) * scale;
m_search_rect.bottom = (geo.search_y + geo.search_h) * scale;

if (geo.thumbs_h > 0) {
  int thumbs_w = overview_thumbs_get_width (m_thumbs);
  m_thumbs_rect.left = geo.thumbs_x * scale;
  m_thumbs_rect.top = geo.thumbs_y * scale;
  m_thumbs_rect.right = (geo.thumbs_x + thumbs_w) * scale;
  m_thumbs_rect.bottom = (geo.thumbs_y * scale) + geo.thumbs_h;
} else {
  m_thumbs_rect = {0, 0, 0, 0};
}

gtk_widget_set_visible (m_search, TRUE);
set_ws_bg_visible (!m_search_mode);
if (m_dash_scale_bin != nullptr)
  gtk_widget_set_visible (m_dash_scale_bin, m_show_dash ? TRUE : FALSE);
if (m_dash != nullptr)
  gtk_widget_set_visible (m_dash, m_show_dash ? TRUE : FALSE);
if (!opening)
  sync_app_grid_visible (m_app_grid_mode && !m_search_mode);
}

void OverviewView::apply_ex_styles (HWND hwnd)
{
// Allow m_hwnd to activate/take keyboard focus so overview-wide
// shortcuts (Ctrl+F, Ctrl+Shift+N, PageUp/Down, Home/End, type-to-search,
// Esc) reach on_overview_key_pressed while staying a topmost tool window
// excluded from Alt+Tab and the taskbar.
LONG_PTR ex = GetWindowLongPtrW (hwnd, GWL_EXSTYLE);
LONG_PTR want = (ex | WS_EX_TOOLWINDOW) & ~(WS_EX_NOACTIVATE | WS_EX_APPWINDOW);
UINT swp_flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
if (want != ex) {
  SetWindowLongPtrW (hwnd, GWL_EXSTYLE, want);
  swp_flags |= SWP_FRAMECHANGED;
}
LONG_PTR st = GetWindowLongPtrW (hwnd, GWL_STYLE);
LONG_PTR want_st =
    st & ~static_cast<LONG_PTR> (WS_CAPTION | WS_THICKFRAME | WS_BORDER |
                                 WS_MAXIMIZEBOX | WS_MINIMIZEBOX);
if (want_st != st) {
  SetWindowLongPtrW (hwnd, GWL_STYLE, want_st);
  swp_flags |= SWP_FRAMECHANGED;
}
DWORD corner_pref = 1;  // DWMWCP_DONOTROUND
DwmSetWindowAttribute (hwnd, 33, &corner_pref, sizeof (corner_pref));
COLORREF border_none = 0xFFFFFFFEu;  // DWMWA_COLOR_NONE
DwmSetWindowAttribute (hwnd, 34, &border_none, sizeof (border_none));
ensure_hwnd_topmost (hwnd);
harden_shell_overlay_hwnd (hwnd);
ensure_overview_subclass (hwnd, this);
sync_raw_hid_touch_registration ();

HWND after = dcomp_insert_after_anchor ();
if (HWND low = lowest_dcomp_overlay_hwnd ())
  after = low;
HWND prev = GetWindow (hwnd, GW_HWNDPREV);
const bool need_z =
    (after == HWND_TOPMOST) ? (prev != nullptr) : (prev != after);
if ((swp_flags & SWP_FRAMECHANGED) != 0 || need_z)
  SetWindowPos (hwnd, after, 0, 0, 0, 0, swp_flags);
}

void OverviewView::place_overview_locked (bool opening, int switch_dir, const SharedOpenSnapshot *shared_snap, bool defer_reveal, bool suppress_relayout_anim)
{
if (m_window == nullptr || !gtk_widget_get_visible (m_window))
  return;
if (m_in_place_overview)
  return;
struct PlaceGuard {
  bool &flag;
  explicit PlaceGuard (bool &f) : flag (f) { flag = true; }
  ~PlaceGuard () { flag = false; }
} place_guard (m_in_place_overview);

// A plain relayout (window closed etc.) ends any in-flight workspace
// switch instantly: the rebuilt slots are the new truth.
if (m_switch_source != 0)
  switch_finish (false);
set_hover (-1, true, false);
reset_drag_state (false);
close_window_slot_context_menu ();
if (g_live_wallpaper_owner == this &&
    winome::should_pause_live_wallpaper_for_animation (
        is_dcomp_wallpaper_active (), g_live_wallpaper_gpu_active)) {
  live_wallpaper_set_paused (true);
}

HMONITOR monitor = resolve_monitor ();
m_monitor = monitor;
MONITORINFO mi {};
mi.cbSize = sizeof (mi);
if (!GetMonitorInfoW (monitor, &mi))
  return;

GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (m_window));
if (surface == nullptr)
  return;
m_hwnd =
    static_cast<HWND> (gdk_win32_surface_get_handle (surface));
apply_ex_styles (m_hwnd);
winome::disable_win32_touch_press_and_hold (m_hwnd);

// Bind owner for the realized interactive close button chrome window.
chrome_bind_owner (g_chrome_hwnd);

HWND dcomp_after = dcomp_insert_after_anchor ();
int w = mi.rcMonitor.right - mi.rcMonitor.left;
int h = mi.rcMonitor.bottom - mi.rcMonitor.top;
int panel_height = resolve_panel_inset ();
RECT ov_rc = compute_overview_hwnd_rect (mi.rcMonitor, panel_height);
m_want_hwnd_rect = ov_rc;
int ov_h = ov_rc.bottom - ov_rc.top;
ensure_dcomp_layer_for_rect (ov_rc);
HWND place_after_ov = dcomp_after;
if (HWND dh = dcomp_hwnd ()) {
  if (m_cloaked_for_open) {
    set_hwnd_cloaked (dh, true);
    if (HWND lh = live_wp_hwnd ())
      set_hwnd_cloaked (lh, true);
  }
  m_dcomp_layer->set_visible (!m_search_mode,
                              !m_search_mode ? dcomp_after : nullptr);
  if (!m_search_mode) {
    RECT cur_dh{};
    const bool dh_rect_ok =
        GetWindowRect (dh, &cur_dh) && EqualRect (&cur_dh, &ov_rc);
    const bool dh_z_ok =
        (dcomp_after == HWND_TOPMOST)
            ? (GetWindow (dh, GW_HWNDPREV) == nullptr)
            : (GetWindow (dh, GW_HWNDPREV) == dcomp_after);
    if (!dh_rect_ok || !dh_z_ok) {
      SetWindowPos (dh, dcomp_after, ov_rc.left, ov_rc.top, w, ov_h,
                    SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    place_after_ov = dh;
    if (HWND lh = live_wp_hwnd (); is_visible_hwnd (lh)) {
      RECT cur_lh{};
      if (!GetWindowRect (lh, &cur_lh) || !EqualRect (&cur_lh, &ov_rc) ||
          GetWindow (lh, GW_HWNDPREV) != dh) {
        SetWindowPos (lh, dh, ov_rc.left, ov_rc.top, w, ov_h,
                      SWP_NOACTIVATE | SWP_NOOWNERZORDER);
      }
      place_after_ov = lh;
    }
  }
}
{
  RECT cur_ov{};
  const bool ov_vis = (IsWindowVisible (m_hwnd) != FALSE);
  const bool ov_rect_ok =
      GetWindowRect (m_hwnd, &cur_ov) && EqualRect (&cur_ov, &ov_rc);
  const bool ov_z_ok =
      (place_after_ov == HWND_TOPMOST)
          ? (GetWindow (m_hwnd, GW_HWNDPREV) == nullptr)
          : (GetWindow (m_hwnd, GW_HWNDPREV) == place_after_ov);
  if (!ov_vis || !ov_rect_ok || !ov_z_ok) {
    SetWindowPos (m_hwnd, place_after_ov, ov_rc.left, ov_rc.top, w, ov_h,
                  SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
  }
}

m_panel_height = panel_height;
m_monitor_w = w;
m_monitor_h = h;
m_mon_rect = mi.rcMonitor;

// Hybrid third-party live wallpaper engine support.
// Primary path (per-monitor, multi-monitor simultaneous, zero-CPU, 60/120Hz):
// when DCompWallpaperLayer is active and live_mode == "live", composite the
// engine's WorkerW/Progman directly via DwmRegisterThumbnail on live_wp_hwnd
// underneath dcomp_hwnd (bypassing Win11 WGC E_ACCESSDENIED & PrintWindow
// GPU stalls). Falls back to winome-worker WGC only when DComp is inactive.
const std::string live_mode =
    sanitize_live_wallpaper_mode (winome::get_config ().live_wallpaper_mode);
if (live_mode != "off") {
  LiveWallpaperTarget target = live_wallpaper_detect_target (mi.rcMonitor);
  if (target.active && is_dcomp_wallpaper_active () && live_mode == "live") {
    const bool changed =
        (!m_live_dwm_target.active ||
         m_live_dwm_target.capture_hwnd != target.capture_hwnd);
    m_live_dwm_target = target;
    if (changed || !m_live_dwm_logged) {
      m_live_dwm_logged = true;
      g_print ("[ov-dcomp] native DWM live wallpaper active mon=%p src=%p engine=%ls\n",
               static_cast<void *> (m_monitor),
               static_cast<void *> (target.capture_hwnd),
               target.process_name.c_str ());
    }
    if (g_live_wallpaper_owner == this) {
      g_using_live_wallpaper = false;
      g_live_wallpaper_owner = nullptr;
      g_live_wallpaper_gpu_active = false;
      g_live_wallpaper_gpu_w = 0;
      g_live_wallpaper_gpu_h = 0;
      g_live_wallpaper_gpu_seq = 0;
      if (m_dcomp_layer)
        m_dcomp_layer->clear_live_gpu_surface ();
      live_wallpaper_stop ();
      g_clear_object (&g_live_wallpaper);
      g_clear_object (&g_live_wallpaper_thumb);
    }
  } else {
    if (m_thumbs != nullptr)
  overview_thumbs_set_live_dwm_active (m_thumbs, false);
m_live_dwm_target = {};
    m_live_dwm_logged = false;
    if (m_dcomp_layer)
      m_dcomp_layer->clear_live_dwm_wallpaper ();
    if (target.active &&
        (g_live_wallpaper_owner == nullptr || g_live_wallpaper_owner == this)) {
      g_using_live_wallpaper = true;
      g_live_wallpaper_owner = this;
      const bool pause_for_anim =
          (opening || m_anim.source != 0 || m_switch_source != 0) &&
          winome::should_pause_live_wallpaper_for_animation (
              is_dcomp_wallpaper_active (), g_live_wallpaper_gpu_active);
      live_wallpaper_set_paused (pause_for_anim);
      const bool want_live = (live_mode == "live");
      const bool prefer_gpu = (want_live && is_dcomp_wallpaper_active ());
      live_wallpaper_start (target, mi.rcMonitor, want_live,
                            on_live_wallpaper_frame, nullptr, prefer_gpu,
                            prefer_gpu ? on_live_wallpaper_gpu_handle : nullptr);
    } else if (g_live_wallpaper_owner == this) {
      g_using_live_wallpaper = false;
      g_live_wallpaper_owner = nullptr;
      g_live_wallpaper_gpu_active = false;
      g_live_wallpaper_gpu_w = 0;
      g_live_wallpaper_gpu_h = 0;
      g_live_wallpaper_gpu_seq = 0;
      if (m_dcomp_layer)
        m_dcomp_layer->clear_live_gpu_surface ();
      live_wallpaper_stop ();
      g_clear_object (&g_live_wallpaper);
      g_clear_object (&g_live_wallpaper_thumb);
    }
  }
} else {
  if (m_thumbs != nullptr)
  overview_thumbs_set_live_dwm_active (m_thumbs, false);
m_live_dwm_target = {};
  m_live_dwm_logged = false;
  if (m_dcomp_layer)
    m_dcomp_layer->clear_live_dwm_wallpaper ();
  if (g_live_wallpaper_owner == this) {
    g_using_live_wallpaper = false;
    g_live_wallpaper_owner = nullptr;
    g_live_wallpaper_gpu_active = false;
    g_live_wallpaper_gpu_w = 0;
    g_live_wallpaper_gpu_h = 0;
    g_live_wallpaper_gpu_seq = 0;
    if (m_dcomp_layer)
      m_dcomp_layer->clear_live_gpu_surface ();
    live_wallpaper_stop ();
    g_clear_object (&g_live_wallpaper);
    g_clear_object (&g_live_wallpaper_thumb);
  }
}

// Synchronize dynamic workspaces (GNOME WorkspaceTracker._checkWorkspaces)
// and enumerate all desktops' eligible windows in a single batched pass.
// When temporarily peeking another monitor (Scheme 1), enumerate that
// monitor read-only without mutating its dynamic workspaces or active index.
if (opening) {
  m_peek_monitor = nullptr;
  m_peek_ws_index = 0;
}
HMONITOR content_mon = monitor;
RECT content_mon_rect = mi.rcMonitor;
int content_panel_h = panel_height;
std::vector<OvWindowInfo> all_windows;
std::vector<int> window_desktop;
std::vector<vd::DesktopInfo> synced_desktops;
int synced_active = -1;
std::unordered_map<HWND, int> local_hwnd_map;

if (is_remote_peek_active ()) {
  MONITORINFO rmi{};
  rmi.cbSize = sizeof (rmi);
  if (GetMonitorInfoW (m_peek_monitor, &rmi)) {
    content_mon = m_peek_monitor;
    content_mon_rect = rmi.rcMonitor;
    for (const auto &up : g_views) {
      if (up && up->m_monitor == m_peek_monitor && up->m_panel_height > 0) {
        content_panel_h = up->m_panel_height;
        break;
      }
    }
    synced_desktops = ws::desktops_for_monitor (m_peek_monitor);
    const int rcount = std::max (1, ws::count_for_monitor (m_peek_monitor));
    if (static_cast<int> (synced_desktops.size ()) < rcount) {
      synced_desktops.clear ();
      for (int i = 0; i < rcount; ++i)
        synced_desktops.push_back (vd::DesktopInfo{i, GUID{}});
    }
    m_peek_ws_index =
        std::clamp (m_peek_ws_index, 0,
                    std::max (static_cast<int> (synced_desktops.size ()) - 1, 0));
    synced_active = m_peek_ws_index;
    std::vector<OvWindowInfo> raw_all;
    EnumContext ctx{m_peek_monitor, rmi.rcMonitor, &raw_all, false, true,
                    winome::get_config ().overview_window_blacklist};
    EnumWindows (collect_windows, reinterpret_cast<LPARAM> (&ctx));
    all_windows.reserve (raw_all.size ());
    window_desktop.reserve (raw_all.size ());
    for (const OvWindowInfo &win : raw_all) {
      int wd = ws::window_workspace (win.hwnd, m_peek_monitor);
      if (window_cloaked_flags (win.hwnd) != 0 && wd < 0)
        continue;
      all_windows.push_back (win);
      window_desktop.push_back (wd);
    }
  } else {
    m_peek_monitor = nullptr;
    m_peek_ws_index = 0;
  }
}
m_content_mon_rect = content_mon_rect;
if (is_remote_peek_active ()) {
  m_peek_panel_height = content_panel_h;
  const std::string live_mode =
      sanitize_live_wallpaper_mode (winome::get_config ().live_wallpaper_mode);
  if (live_mode == "live")
    m_peek_live_dwm_target = live_wallpaper_detect_target (content_mon_rect);
  else
    m_peek_live_dwm_target = {};
} else {
  m_peek_panel_height = 0;
  m_peek_live_dwm_target = {};
}

if (!is_remote_peek_active ()) {
  sync_dynamic_workspaces (monitor, mi.rcMonitor, &all_windows,
                           &window_desktop, &synced_desktops, &synced_active,
                           &local_hwnd_map, shared_snap);
}

const int prev_desktop_active = m_desktop_active;
m_desktops = std::move (synced_desktops);
m_desktop_active =
    m_desktops.empty ()
        ? -1
        : (synced_active >= 0 ? synced_active
                              : ws::active_for_monitor (content_mon));
if (m_desktops.empty () || m_desktop_active < 0) {
  // Graceful single-desktop fallback when explorer worker / VD COM is
  // restarting or tripped so overview thumbnails and clicks keep working.
  m_desktops = {vd::DesktopInfo{0, GUID{}}};
  m_desktop_active = 0;
}
m_pending_desktop_sync = false;
m_pending_desktop_target = -1;
m_thumbs_zorder_dirty = false;
m_last_internal_switch_us = 0;
m_last_internal_switch_from = -1;
m_last_internal_switch_to = -1;
if (m_drag_active || m_drag_slot >= 0 || m_drag_thumbs_revealed ||
    m_drag_ws_shrink_source != 0)
  reset_drag_state (false);
g_print ("[ov] desktops=%zu active=%d%s\n", m_desktops.size (),
         m_desktop_active, is_remote_peek_active () ? " (remote-peek)" : "");
ensure_view_wallpapers_loaded (mi.rcMonitor);
if (!is_remote_peek_active ()) {
  winome_shell_panel_set_workspace_scroll_for_monitor (
      panel_scroll_target_monitor (),
      std::max (static_cast<int> (m_desktops.size ()), 1),
      static_cast<double> (std::max (m_desktop_active, 0)));
}
update_search_placeholder ();

const std::vector<RECT> prev_ws_cur_boxes = m_ws_cur_boxes;

// Geometry (ControlsManagerLayout + WorkspacesView workspace box).
PlacedGeometry geo;
const std::unordered_map<HWND, int> *dash_map =
    !local_hwnd_map.empty () ? &local_hwnd_map : nullptr;
if (!compute_geometry (monitor, mi.rcMonitor, panel_height, &geo, dash_map))
  return;
if (opening) {
  m_target_state = ControlsState::HIDDEN;
  m_app_grid_mode = false;
}
const RECT &active_bg = m_app_grid_mode ? m_bg_grid : m_bg_picker;
const LONG switch_off_x =
    (!opening && switch_dir != 0)
        ? static_cast<LONG> (switch_dir * (active_bg.right - active_bg.left))
        : 0;
position_widgets (geo, opening, switch_off_x);

// The dark backdrop applies only once the workspace background actually
// covers the work area: before that, a bare #overviewGroup would flash
// full-screen dark in the pre-placement frames.
gtk_widget_set_name (m_root, "overviewGroup");

int scale = gtk_widget_get_scale_factor (m_window);
const double ag_resid =
    ui_scale_for_monitor (monitor, scale).residual_scale;
if (m_app_grid_clip != nullptr)
  app_grid_clip_set_ui_scale (m_app_grid_clip, ag_resid);
const int grid_side_pad = static_cast<int> (std::lround (32.0 * ag_resid));
const int grid_max_w = static_cast<int> (std::lround (1820.0 * ag_resid));
const int grid_min_w = std::min (
    w / scale, static_cast<int> (std::lround (320.0 * ag_resid)));
m_grid_w = std::max (std::min (w / scale - grid_side_pad, grid_max_w),
                     grid_min_w);
m_grid_h = std::max (
    (int)(geo.app_grid_box.bottom - geo.app_grid_box.top) / scale, 180);
m_grid_x = (w / scale - m_grid_w) / 2;
m_grid_y = (int)geo.app_grid_box.top / scale;
if (m_app_grid != nullptr) {
  app_grid_set_host_bounds (m_app_grid, mi.rcMonitor.left, mi.rcMonitor.top,
                            w, h, panel_height, panel_height + m_dash_top);
  if (m_app_grid_clip != nullptr) {
    gtk_fixed_move (GTK_FIXED (m_root), m_app_grid_clip, m_grid_x, m_grid_y);
    app_grid_clip_set_bounds (m_app_grid_clip, m_grid_w, m_grid_h);
  } else {
    gtk_fixed_move (GTK_FIXED (m_root), m_app_grid, m_grid_x, m_grid_y);
  }
  const bool need_grid_now =
      m_app_grid_mode ||
      m_pending_show_state == ControlsState::APP_GRID ||
      !m_search_query.empty ();
  if (need_grid_now)
    ensure_app_grid_synced ();
}

RECT workarea = {0, content_panel_h,
                 std::max<LONG> (content_mon_rect.right - content_mon_rect.left, 1),
                 std::max<LONG> (content_mon_rect.bottom - content_mon_rect.top, 1)};
double chrome_oversize =
    std::max ({close_button_size () / 2.0,
               kWindowIconSize * (1.0 - kIconOverlap)}) +
    kWindowActiveSizeInc;
double spacing = (window_picker_spacing () + chrome_oversize) * scale;

// Preserve existing live DWM thumbnail handles across in-place relayouts
// (e.g. after dropping a window onto another workspace or closing a window)
// so remaining windows animate smoothly without a DWM re-register flash.
struct SavedThumb {
  HWND target = nullptr;
  HTHUMBNAIL thumb = nullptr;
  RECT current{};
  BYTE opacity = 255;
  bool has_source_rect = false;
  RECT base_source_rect{};
};
const int peek_slide_dir = (!opening && switch_dir == 0)
                               ? m_pending_peek_slide_dir
                               : 0;
m_pending_peek_slide_dir = 0;

std::vector<SavedThumb> saved_thumbs;
std::vector<HTHUMBNAIL> deferred_unreg_thumbs;
if (!opening && switch_dir == 0) {
  saved_thumbs.reserve (m_slots.size () +
                        (peek_slide_dir == 0 ? m_peek_leaving.size () : 0));
  for (SlotEntry &old_s : m_slots) {
    if (old_s.thumb != nullptr && old_s.target != nullptr) {
      saved_thumbs.push_back (SavedThumb{old_s.target, old_s.thumb,
                                         old_s.current,
                                         old_s.current_opacity,
                                         old_s.has_source_rect,
                                         old_s.base_source_rect});
      old_s.thumb = nullptr;
    }
  }
  // Preserve outgoing peek thumbnails across rebuilds so interrupting or
  // cancelling a workspace peek never leaves dcomp_hwnd/live_hwnd bare
  // without window thumbnails before create_previews() finishes.
  for (SlotEntry &old_ls : m_peek_leaving) {
    if (old_ls.thumb != nullptr) {
      if (peek_slide_dir == 0 && old_ls.target != nullptr) {
        saved_thumbs.push_back (SavedThumb{old_ls.target, old_ls.thumb,
                                           old_ls.current,
                                           old_ls.current_opacity,
                                           old_ls.has_source_rect,
                                           old_ls.base_source_rect});
      } else {
        deferred_unreg_thumbs.push_back (old_ls.thumb);
      }
      old_ls.thumb = nullptr;
    }
  }
}

const HMONITOR pending_peek_out_mon = m_peek_out_monitor;
const RECT pending_peek_out_rect = m_peek_out_mon_rect;
const winome::LiveWallpaperTarget pending_peek_out_live =
    m_peek_out_live_dwm_target;
const int pending_peek_out_panel_h = m_peek_out_panel_height;
const std::vector<GUID> pending_peek_out_guids = m_peek_out_desktop_guids;

set_hover (-1, true);
destroy_previews ();
if (m_anim.source != 0) {
  gtk_widget_remove_tick_callback (m_window, m_anim.source);
  m_anim.source = 0;
}
m_anim.started = false;
m_anim.use_spring = false;
m_anim.spring.reset ();
m_anim_last_step_us = 0;

if (peek_slide_dir != 0) {
  m_peek_out_monitor = pending_peek_out_mon;
  m_peek_out_mon_rect = pending_peek_out_rect;
  m_peek_out_live_dwm_target = pending_peek_out_live;
  m_peek_out_panel_height = pending_peek_out_panel_h;
  m_peek_out_desktop_guids = pending_peek_out_guids;
}
const LONG peek_slide_dist = static_cast<LONG> (
    std::max<LONG> (m_bg_full.bottom - m_bg_full.top, 400));
auto translate_rect_y = [] (RECT r, LONG dy) -> RECT {
  OffsetRect (&r, 0, dy);
  return r;
};

const int ws_count = std::max (static_cast<int> (m_desktops.size ()), 1);
const int active_ws = std::clamp (m_desktop_active, 0, ws_count - 1);
bool need_relayout_anim = (peek_slide_dir != 0);

for (int d = 0; d < ws_count; ++d) {
  std::vector<OvWindowInfo> desk_windows;
  for (size_t i = 0; i < all_windows.size (); ++i) {
    int wd = (i < window_desktop.size ()) ? window_desktop[i] : -1;
    if (m_desktops.empty () || wd == d || (wd < 0 && d == active_ws))
      desk_windows.push_back (all_windows[i]);
  }
  if (desk_windows.empty ())
    continue;

  const RECT &ws_picker_d = m_ws_picker_boxes[static_cast<size_t> (d)];
  const RECT &ws_grid_d = m_ws_grid_boxes[static_cast<size_t> (d)];
  const RECT &ws_full_d = m_ws_full_boxes[static_cast<size_t> (d)];

  // Inset the picker layout box inside geo.ws_box_picker (matching upstream
  // WorkspaceLayout._adjustSpacingAndPadding) so window previews never touch
  // the 30px-rounded outer border of .workspace-background.
  RECT picker_layout_box = geo.ws_box_picker;
  const int pad_x = 20 * scale;
  const int pad_top = 18 * scale;
  const int pad_bot = 26 * scale;
  if (picker_layout_box.right - picker_layout_box.left > 2 * pad_x + 64 &&
      picker_layout_box.bottom - picker_layout_box.top >
          pad_top + pad_bot + 64) {
    picker_layout_box.left += pad_x;
    picker_layout_box.right -= pad_x;
    picker_layout_box.top += pad_top;
    picker_layout_box.bottom -= pad_bot;
  }

  std::vector<OvSlot> picker_slots;
  overview_compute_slots (desk_windows, content_mon_rect, workarea,
                          picker_layout_box, spacing, spacing, &picker_slots);

  RECT inset_base_grid = geo.ws_box_grid;
  const int gpad = 2 * scale;
  if (inset_base_grid.right - inset_base_grid.left > 2 * gpad + 8 &&
      inset_base_grid.bottom - inset_base_grid.top > 2 * gpad + 8) {
    inset_base_grid.left += gpad;
    inset_base_grid.top += gpad;
    inset_base_grid.right -= gpad;
    inset_base_grid.bottom -= gpad;
  }

  for (const OvSlot &s : picker_slots) {
    SlotEntry e{};
    e.target = s.window.hwnd;
    e.thumb = nullptr;
    e.desktop_index = d;
    RECT client_start = {s.window.rect.left, s.window.rect.top - panel_height,
                         s.window.rect.right,
                         s.window.rect.bottom - panel_height};
    e.canonical_start = client_start;
    e.start = (d == active_ws)
                  ? client_start
                  : remap_rect_between_boxes (client_start, m_bg_full,
                                              ws_full_d);
    e.z_order = static_cast<int> (all_windows.size ());
    for (size_t wi = 0; wi < all_windows.size (); ++wi) {
      if (all_windows[wi].hwnd == e.target) {
        e.z_order = static_cast<int> (wi);
        break;
      }
    }
    e.minimized_any = (IsIconic (s.window.hwnd) != FALSE);
    e.minimized = (d == active_ws) && e.minimized_any;
    e.grid_opacity = e.minimized_any ? 0 : 255;
    int sw = (int)((s.window.rect.right - s.window.rect.left) * s.scale);
    int sh = (int)((s.window.rect.bottom - s.window.rect.top) * s.scale);
    e.canonical_picker_rect.left = (int)s.x;
    e.canonical_picker_rect.top = (int)s.y;
    e.canonical_picker_rect.right = e.canonical_picker_rect.left + sw;
    e.canonical_picker_rect.bottom = e.canonical_picker_rect.top + sh;
    if (e.canonical_picker_rect.right <= e.canonical_picker_rect.left ||
        e.canonical_picker_rect.bottom <= e.canonical_picker_rect.top)
      continue;

    e.picker_rect =
        (d == active_ws)
            ? e.canonical_picker_rect
            : remap_rect_between_boxes (e.canonical_picker_rect,
                                        geo.ws_box_picker, ws_picker_d);

    // Upstream workspacesView.js _getWorkspaceModeForOverviewState:
    // ControlsState.APP_GRID uses workspaceMode = 0 (true desktop window
    // layout scaled into each miniature workspace card, with minimized
    // windows hidden).
    RECT clipped_win;
    clipped_win.left =
        std::clamp (s.window.rect.left, workarea.left, workarea.right);
    clipped_win.top =
        std::clamp (s.window.rect.top, workarea.top, workarea.bottom);
    clipped_win.right =
        std::clamp (s.window.rect.right, clipped_win.left, workarea.right);
    clipped_win.bottom =
        std::clamp (s.window.rect.bottom, clipped_win.top, workarea.bottom);
    if (clipped_win.right > clipped_win.left &&
        clipped_win.bottom > clipped_win.top) {
      e.canonical_grid_rect =
          remap_rect_between_boxes (clipped_win, workarea, inset_base_grid);
    } else {
      e.canonical_grid_rect = remap_rect_between_boxes (
          e.canonical_picker_rect, geo.ws_box_picker, inset_base_grid);
      e.grid_opacity = 0;
    }
    e.grid_rect = remap_rect_between_boxes (e.canonical_grid_rect,
                                            geo.ws_box_grid, ws_grid_d);

    if (e.minimized) {
      e.start = compute_minimized_corner_rect (ws_full_d);
    }
    e.rect = m_app_grid_mode ? e.grid_rect : e.picker_rect;
    e.anim_from = opening ? e.start : e.rect;
    e.anim_to = e.rect;
    e.current = opening ? e.start : e.rect;
    BYTE settled_op = m_app_grid_mode ? e.grid_opacity : 255;
    if (m_app_grid_mode && m_folder_dialog_open && settled_op > 0)
      settled_op = 76;
    e.current_opacity = opening ? (e.minimized ? 0 : 255)
                                : (m_search_mode ? 0 : settled_op);

    if (peek_slide_dir == 0) {
      for (SavedThumb &st : saved_thumbs) {
        if (st.thumb != nullptr && st.target == e.target) {
          e.thumb = st.thumb;
          st.thumb = nullptr;
          if (suppress_relayout_anim) {
            e.anim_from = e.rect;
            e.current = e.rect;
            e.anim_from_opacity = m_search_mode ? 0 : settled_op;
            e.current_opacity = m_search_mode ? 0 : settled_op;
          } else {
            e.anim_from = st.current;
            e.current = st.current;
            e.anim_from_opacity = st.opacity;
            e.current_opacity = st.opacity;
            if (!EqualRect (&st.current, &e.rect))
              need_relayout_anim = true;
          }
          break;
        }
      }
      if (!opening && switch_dir == 0 && !suppress_relayout_anim &&
          m_placed && e.thumb == nullptr && !m_app_grid_mode &&
          !m_search_mode) {
        e.anim_from = e.rect;
        e.current = e.rect;
        e.anim_from_opacity = 0;
        e.current_opacity = 0;
        need_relayout_anim = true;
      }
    } else {
      // Incoming monitor's windows enter from above (+1) or below (-1)
      // in lockstep with the incoming workspace cards.
      const LONG in_dy = -peek_slide_dir * peek_slide_dist;
      e.anim_from = translate_rect_y (e.rect, in_dy);
      e.current = e.anim_from;
      e.anim_from_opacity = 255;
      e.current_opacity = 255;
    }

    m_slots.push_back (e);
  }
}

if (peek_slide_dir != 0) {
  // Move the outgoing monitor's live window thumbnails into m_peek_leaving
  // so they slide cleanly off-screen alongside the outgoing workspace cards.
  const LONG out_dy = peek_slide_dir * peek_slide_dist;
  for (SavedThumb &st : saved_thumbs) {
    if (st.thumb != nullptr) {
      SlotEntry ls{};
      ls.target = st.target;
      ls.thumb = st.thumb;
      st.thumb = nullptr;
      ls.has_source_rect = st.has_source_rect;
      ls.base_source_rect = st.base_source_rect;
      if (!ls.has_source_rect)
        init_slot_thumb_source (ls);
      ls.anim_from = st.current;
      ls.current = st.current;
      ls.anim_to = translate_rect_y (st.current, out_dy);
      ls.anim_from_opacity = st.opacity;
      ls.current_opacity = st.opacity;
      ls.anim_to_opacity = 0;
      m_peek_leaving.push_back (ls);
    }
  }
  m_ws_peek_out_from = prev_ws_cur_boxes;
  m_ws_peek_out_to.resize (prev_ws_cur_boxes.size ());
  for (size_t oi = 0; oi < prev_ws_cur_boxes.size (); ++oi)
    m_ws_peek_out_to[oi] = translate_rect_y (prev_ws_cur_boxes[oi], out_dy);
  m_ws_peek_out_cur = m_ws_peek_out_from;
} else {
  for (SavedThumb &st : saved_thumbs) {
    if (st.thumb != nullptr) {
      deferred_unreg_thumbs.push_back (st.thumb);
      st.thumb = nullptr;
    }
  }
}

// When opening cloaked, defer uncloak + focus + restack until AFTER all DWM
// thumbnails are registered at exact t=0 desktop rects so DWM never
// composites a bare wallpaper frame above real desktop windows.
if (!opening || !m_cloaked_for_open) {
  if (opening && m_want_focus_on_open && !defer_reveal &&
      winome_shell_panel_top_popover_hwnd_for_monitor (monitor) == nullptr)
    focus_overview_window (false);
  if (!defer_reveal)
    restack_locked ();
}

m_ws_hist1_boxes.clear ();
m_ws_hist2_boxes.clear ();

const bool opening_to_grid =
    opening && m_pending_show_state == ControlsState::APP_GRID;
m_thumbs_cur_scale = (opening_to_grid || (!opening && m_app_grid_mode)) ? 0.5 : 1.0;
m_thumbs_cur_ty = (opening_to_grid || (!opening && m_app_grid_mode))
                      ? (overview_thumbs_get_height (m_thumbs) * 0.5)
                      : 0.0;
if (m_thumbs != nullptr)
  overview_thumbs_set_transform (m_thumbs, m_thumbs_cur_scale, m_thumbs_cur_ty);

// Register mini window previews inside the workspace thumbnail pills FIRST
// so they always sit underneath real workspace window clones in DWM's
// composition order. When opening to WINDOW_PICKER, mini previews start at
// opacity 255 (clipped behind m_ws_full_boxes at t=0) and unveil smoothly
// with zero flash as the active workspace shrinks — matching GNOME Shell's
// overviewControls.js _getThumbnailsBoxParams().
const bool had_reused_slots = std::any_of (
    m_slots.begin (), m_slots.end (),
    [] (const SlotEntry &e) { return e.thumb != nullptr; });
create_mini_previews (content_mon, content_mon_rect, geo.thumbs_x, geo.thumbs_y,
                      (opening_to_grid ||
                       (!opening && (m_app_grid_mode || m_search_mode)))
                          ? 0
                          : 255,
                      &all_windows, &window_desktop);

// Register workspace window clones AFTER mini previews (in back-to-front
// desktop Z-order): start at real desktop rects when opening, slide-in
// start offset when switching desktops, or current/settled rects otherwise.
// Re-registering existing slots is only needed when m_slots and m_mini_slots
// share the same destination HWND (non-DComp fallback on m_hwnd).
create_previews (opening, switch_off_x,
                 had_reused_slots && !m_mini_slots.empty () &&
                     slot_thumb_host_hwnd () == m_hwnd,
                 peek_slide_dir != 0);
for (HTHUMBNAIL old_t : deferred_unreg_thumbs)
  DwmUnregisterThumbnail (old_t);
deferred_unreg_thumbs.clear ();

m_placed = true;
g_print ("[ov] placed %dx%d slots=%zu ws=%ldx%ld grid=%dx%d@(%d,%d) dash=%d\n",
         w, h, m_slots.size (), (long)(m_ws_box.right - m_ws_box.left),
         (long)(m_ws_box.bottom - m_ws_box.top), m_grid_w, m_grid_h, m_grid_x,
         m_grid_y, overview_dash_get_width (m_dash));

if (opening) {
  ControlsState desired = m_pending_show_state;
  m_bg_cur = m_bg_full;
  m_ws_cur_boxes = m_ws_full_boxes;
  m_bg_radius = 0.0;
  const bool start_thumbs_ready =
      m_thumbs_has_pills && desired != ControlsState::APP_GRID;
  m_thumbs_cur_opacity = start_thumbs_ready ? 1.0 : 0.0;
  m_thumbs_cur_scale = start_thumbs_ready ? 1.0 : 0.5;
  m_thumbs_cur_ty = start_thumbs_ready
                        ? 0.0
                        : (overview_thumbs_get_height (m_thumbs) * 0.5);
  m_grid_cur_opacity = 0.0;
  m_grid_cur_slide_y = kGridSlideOffsetPx;
  if (m_thumbs != nullptr) {
    overview_thumbs_set_transform (m_thumbs, m_thumbs_cur_scale,
                                   m_thumbs_cur_ty);
    gtk_widget_set_opacity (m_thumbs, m_thumbs_cur_opacity);
    // When DCompWallpaperLayer is active, dcomp_hwnd() sits opaquely above
    // m_hwnd at fullscreen t=0, so pre-show m_thumbs during cloaked paint0
    // to let DWM uncover it on GPU with zero mid-open GTK Cairo redraws.
    const bool pre_show_thumbs =
        is_dcomp_wallpaper_active () && start_thumbs_ready;
    gtk_widget_set_visible (m_thumbs, pre_show_thumbs ? TRUE : FALSE);
  }
  if (m_app_grid != nullptr) {
    app_grid_set_transition_opacity (m_app_grid, true, 1.0);
    app_grid_clip_set_transition (m_app_grid_clip,
                                  desired == ControlsState::APP_GRID, 0.0,
                                  kGridSlideOffsetPx, true);
    sync_app_grid_visible (desired == ControlsState::APP_GRID);
  }
  if (defer_reveal) {
    m_pending_reveal = true;
  } else {
    m_pending_reveal = false;
    if (m_want_focus_on_open &&
        winome_shell_panel_top_popover_hwnd_for_monitor (monitor) == nullptr) {
      focus_overview_window (false);
    }
    if (m_swipe_v_opening_scrub) {
      m_opening_in_progress = false;
      m_target_state = ControlsState::WINDOW_PICKER;
      m_app_grid_mode = false;
      if (m_swipe_v_pending_end) {
        const ControlsState end_st = m_swipe_v_pending_end_state;
        const guint end_dur = m_swipe_v_pending_end_dur;
        m_swipe_v_opening_scrub = false;
        m_swipe_v_pending_end = false;
        if (m_cloaked_for_open && end_st != ControlsState::HIDDEN) {
          // Defer starting the settle animation until Frame 0 is painted and
          // uncloaked so fast 3-finger swipes never run invisibly while
          // cloaked and jump straight to the final frame.
          m_pending_open_state = end_st;
          m_start_anim_on_uncloak = true;
        } else {
          start_state_transition (end_st, end_dur);
        }
      } else {
        apply_vertical_overview_progress (m_swipe_v_engine.progress ());
        if (!m_cloaked_for_open && m_root != nullptr)
          gtk_widget_queue_draw (m_root);
      }
    } else {
      start_state_transition (desired, kOpenMs);
    }
    apply_pending_open_ws_delta_if_any ();
    ensure_overview_visible_on_active_desktop (m_desktop_active);
    if (m_cloaked_for_open) {
      arm_uncloak_after_paint ();
    } else {
      if (m_want_focus_on_open && can_auto_focus_overview_search ()) {
        if (GetForegroundWindow () == m_hwnd)
          ensure_search_entry_focus ();
        else
          schedule_focus_verify ();
      }
    }
  }
} else {
  m_ws_box = m_app_grid_mode ? m_bg_grid : m_bg_picker;
  m_bg_radius_target = m_app_grid_mode ? m_radius_grid : m_radius_picker;
  m_bg_radius = m_bg_radius_target;
  const bool show_thumbs =
      !m_app_grid_mode && !m_search_mode && m_thumbs_has_pills;
  m_thumbs_cur_opacity = show_thumbs ? 1.0 : 0.0;
  m_thumbs_cur_scale = m_app_grid_mode ? 0.5 : 1.0;
  m_thumbs_cur_ty =
      m_app_grid_mode ? (overview_thumbs_get_height (m_thumbs) * 0.5) : 0.0;
  if (m_thumbs != nullptr) {
    overview_thumbs_set_transform (m_thumbs, m_thumbs_cur_scale,
                                   m_thumbs_cur_ty);
    gtk_widget_set_visible (m_thumbs, show_thumbs);
    gtk_widget_set_opacity (m_thumbs, m_thumbs_cur_opacity);
  }
  set_mini_opacity ((m_app_grid_mode || m_search_mode) ? 0 : 255);
  if (m_app_grid != nullptr) {
    app_grid_set_transition_opacity (m_app_grid, false, 1.0);
    app_grid_clip_set_transition (m_app_grid_clip, false,
                                  m_app_grid_mode ? 1.0 : 0.0,
                                  m_app_grid_mode ? 0.0 : kGridSlideOffsetPx,
                                  true);
    sync_app_grid_visible (m_app_grid_mode);
  }
  m_grid_cur_opacity = m_app_grid_mode ? 1.0 : 0.0;
  m_grid_cur_slide_y = m_app_grid_mode ? 0.0 : kGridSlideOffsetPx;

  if (switch_dir == 0 && need_relayout_anim && !m_search_mode &&
      !suppress_relayout_anim) {
    const std::vector<RECT> &tgt_boxes =
        m_app_grid_mode ? m_ws_grid_boxes : m_ws_picker_boxes;
    if (peek_slide_dir != 0) {
      const LONG in_dy = -peek_slide_dir * peek_slide_dist;
      m_ws_cur_boxes.resize (tgt_boxes.size ());
      for (size_t di = 0; di < tgt_boxes.size (); ++di)
        m_ws_cur_boxes[di] = translate_rect_y (tgt_boxes[di], in_dy);
      if (m_swipe_peek_building) {
        m_peek_in_from_boxes = m_ws_cur_boxes;
        m_peek_in_to_boxes = tgt_boxes;
      }
    } else if (!prev_ws_cur_boxes.empty ()) {
      m_ws_cur_boxes = winome::align_workspace_boxes_for_relayout (
          prev_ws_cur_boxes, tgt_boxes, prev_desktop_active,
          m_desktop_active);
    }
    for (SlotEntry &s : m_slots)
      apply_thumb_rect (s, s.current, s.current_opacity, true);
    if (!m_swipe_peek_building) {
      start_state_transition (m_target_state,
                              peek_slide_dir != 0 ? kSwitchMs : kRelayoutMs);
    }
  } else {
    const std::vector<RECT> &target_boxes =
        m_app_grid_mode ? m_ws_grid_boxes : m_ws_picker_boxes;
    if (switch_off_x == 0) {
      apply_ws_boxes (target_boxes);
    } else {
      std::vector<RECT> shifted = target_boxes;
      for (RECT &r : shifted)
        r = translate_rect_x (r, switch_off_x);
      apply_ws_boxes (shifted);
    }
    for (SlotEntry &s : m_slots) {
      s.rect = m_app_grid_mode ? s.grid_rect : s.picker_rect;
      BYTE op = m_search_mode ? 0 : (m_app_grid_mode ? s.grid_opacity : 255);
      if (m_app_grid_mode && m_folder_dialog_open && op > 0)
        op = 76;
      apply_thumb_rect (s, translate_rect_x (s.rect, switch_off_x), op);
    }
    if (!m_app_grid_mode && !m_search_mode && switch_dir == 0)
      set_hover (slot_at_cursor ());
  }
}
const bool can_reuse_local_global =
    (shared_snap == nullptr && !is_remote_peek_active () &&
     enumerate_monitors ().size () <= 1);
const std::vector<OvWindowInfo> *known_win_ptr =
    can_reuse_local_global ? &all_windows : nullptr;
const RECT *known_rect_off =
    can_reuse_local_global ? &mi.rcMonitor : nullptr;
if (opening) {
  sync_live_window_watch (true, shared_snap, known_win_ptr, known_rect_off);
} else {
  sync_live_window_stamps_after_rebuild (shared_snap, known_win_ptr,
                                         known_rect_off);
}
if (debug_get_flags ().zorder_trace)
  dump_zorder (this, "placed");
}

void OverviewView::cancel_pending_place_idles (void)
{
if (m_place_opening_source != 0) {
  g_source_remove (m_place_opening_source);
  m_place_opening_source = 0;
}
if (m_place_idle_source != 0) {
  g_source_remove (m_place_idle_source);
  m_place_idle_source = 0;
}
}

bool OverviewView::is_open_animating () const
{
return m_pending_reveal || m_opening_in_progress ||
       (m_anim.source != 0 && m_anim.from_state == ControlsState::HIDDEN &&
        m_target_state != ControlsState::HIDDEN);
}

gboolean OverviewView::overview_place_idle (gpointer user_data)
{
(void)user_data;
m_place_idle_source = 0;
if (m_window == nullptr || !gtk_widget_get_visible (m_window) || !m_placed ||
    m_target_state == ControlsState::HIDDEN || !overview_active ()) {
  return G_SOURCE_REMOVE;
}
if (is_open_animating ()) {
  m_pending_post_anim_rebuild = true;
  return G_SOURCE_REMOVE;
}
if (winome::should_defer_overview_rebuild_for_drag (m_drag_active, m_drag_slot)) {
  m_pending_post_drag_rebuild = true;
  return G_SOURCE_REMOVE;
}
place_overview_locked (false);
return G_SOURCE_REMOVE;
}

gboolean OverviewView::overview_place_opening_idle (gpointer user_data)
{
(void)user_data;
m_place_opening_source = 0;
if (m_window == nullptr || !gtk_widget_get_visible (m_window) ||
    !overview_active ()) {
  return G_SOURCE_REMOVE;
}
if (!m_placed)
  place_overview_locked (true);
else
  restack_locked ();
return G_SOURCE_REMOVE;
}



}  // namespace ov_detail
}  // namespace winome
