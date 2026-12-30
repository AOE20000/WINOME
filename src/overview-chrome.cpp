// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shared Overview hover-chrome close button toplevel and L5 DirectComposition
// overlay host (icon, caption, dash label, remote workspace badges) extracted
// from overview.cpp (Item #65 Stage 4).

#include "overview-internal.h"

namespace winome {
namespace ov_detail {

GtkWidget *g_chrome_window = nullptr;
GtkWidget *g_chrome_button = nullptr;
HWND g_chrome_hwnd = nullptr;
HWND g_chrome_target = nullptr;
RECT g_chrome_want = {0, 0, 0, 0};

DCompOverviewChromeHost g_l5_chrome;
static HWND g_icon_target = nullptr;
static int g_icon_cached_size = 0;

static int g_border_cached_w = 0;
static int g_border_cached_h = 0;
static int g_border_cached_scale = 0;
static bool g_border_cached_focused = false;

std::string g_caption_text;
static std::string g_caption_cached_text;
static int g_caption_cached_scale = 0;
static int g_caption_cached_max_w = 0;
static int g_caption_w_px = 0;
static int g_caption_h_px = 0;

OverviewView *g_dash_label_owner_view = nullptr;
static std::string g_dash_label_cached_text;
static int g_dash_label_cached_scale = 0;
static int g_dash_label_cached_max_w = 0;
static int g_dash_label_w_px = 0;
static int g_dash_label_h_px = 0;

OverviewView *g_thumb_badges_owner_view = nullptr;
static std::vector<RemoteBadgeOverlayItem> g_thumb_badges_items;
static int g_thumb_badges_scale = 0;
static RECT g_thumb_badges_last_rect{};
static double g_thumb_badges_opacity = 1.0;


static constexpr const wchar_t *kChromeOrigProcProp =
    L"WinomeChromeOrigWndProc";

bool
is_overview_chrome_or_panel_hwnd (HWND h)
{
  return h != nullptr &&
         (h == g_chrome_hwnd || h == l5_chrome_hwnd () ||
          is_any_panel_hwnd (h));
}

static constexpr const wchar_t *kChromeHooksProp =
    L"WinomeChromeHooksPtr";

struct ChromeSurfaceHooks {
  GtkWidget **window;
  HWND *hwnd;
  guint layout_idle;
  guint reenable_idle;
  guint reenable_fallback_timer;
  bool pending_reenable;
  GdkFrameClock *frame_clock;
  gulong after_paint_id;
  void (*apply_want) (void);
  const RECT *want_rect = nullptr;
  bool pending_uncloak = false;
};

static LRESULT CALLBACK
chrome_subclass_wndproc (HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  WNDPROC orig = reinterpret_cast<WNDPROC> (
      GetPropW (hwnd, kChromeOrigProcProp));
  if (msg == WM_MOUSEACTIVATE)
    return MA_NOACTIVATE;
  if (msg == WM_NCACTIVATE && wParam != FALSE)
    return FALSE;
  if (msg == WM_STYLECHANGING && wParam == static_cast<WPARAM> (GWL_EXSTYLE) &&
      lParam != 0) {
    auto *ss = reinterpret_cast<STYLESTRUCT *> (lParam);
    ss->styleNew = (ss->styleNew | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW) &
                   ~WS_EX_APPWINDOW;
  }
  if (msg == WM_WINDOWPOSCHANGING && lParam != 0) {
    auto *wp = reinterpret_cast<WINDOWPOS *> (lParam);
    wp->flags |= SWP_NOACTIVATE | SWP_NOOWNERZORDER;
    auto *hooks = reinterpret_cast<ChromeSurfaceHooks *> (
        GetPropW (hwnd, kChromeHooksProp));
    if (hooks != nullptr && hooks->want_rect != nullptr &&
        (wp->flags & SWP_HIDEWINDOW) == 0) {
      const RECT want = *hooks->want_rect;
      const int want_w = want.right - want.left;
      const int want_h = want.bottom - want.top;
      if (want_w > 0 && want_h > 0) {
        wp->x = want.left;
        wp->y = want.top;
        wp->cx = want_w;
        wp->cy = want_h;
        wp->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
      }
    }
  }
  if ((msg == WM_ACTIVATE && LOWORD (wParam) != WA_INACTIVE) ||
      msg == WM_SETFOCUS) {
    OverviewView *ov = active_chrome_or_focused_view ();
    if (ov != nullptr && view_can_auto_focus_search (ov)) {
      HWND ov_hwnd = view_hwnd (ov);
      if (ov_hwnd != nullptr && IsWindow (ov_hwnd)) {
        if (GetForegroundWindow () != ov_hwnd) {
          if (debug_get_flags ().zorder_trace) {
            g_print ("[ov-focus] blocked chrome activation hwnd=%p msg=0x%x\n",
                     static_cast<void *> (hwnd), msg);
          }
          SetForegroundWindow (ov_hwnd);
        } else if (GetFocus () != ov_hwnd) {
          SetFocus (ov_hwnd);
        }
        return 0;
      }
    }
  }
  if (msg == WM_NCDESTROY) {
    RemovePropW (hwnd, kChromeOrigProcProp);
    RemovePropW (hwnd, kChromeHooksProp);
    if (orig != nullptr &&
        GetWindowLongPtrW (hwnd, GWLP_WNDPROC) ==
            reinterpret_cast<LONG_PTR> (chrome_subclass_wndproc)) {
      SetWindowLongPtrW (hwnd, GWLP_WNDPROC,
                         reinterpret_cast<LONG_PTR> (orig));
    }
  }
  return orig != nullptr ? CallWindowProcW (orig, hwnd, msg, wParam, lParam)
                         : DefWindowProcW (hwnd, msg, wParam, lParam);
}

static void
ensure_chrome_subclass (HWND hwnd, ChromeSurfaceHooks *hooks)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  if (hooks != nullptr)
    SetPropW (hwnd, kChromeHooksProp, reinterpret_cast<HANDLE> (hooks));
  if (GetPropW (hwnd, kChromeOrigProcProp) != nullptr)
    return;
  WNDPROC cur = reinterpret_cast<WNDPROC> (
      GetWindowLongPtrW (hwnd, GWLP_WNDPROC));
  if (cur != nullptr && cur != chrome_subclass_wndproc) {
    SetPropW (hwnd, kChromeOrigProcProp, reinterpret_cast<HANDLE> (cur));
    SetWindowLongPtrW (hwnd, GWLP_WNDPROC,
                       reinterpret_cast<LONG_PTR> (chrome_subclass_wndproc));
  }
}

static void
chrome_apply_base_ex_styles (HWND hwnd)
{
  LONG_PTR ex = GetWindowLongPtrW (hwnd, GWL_EXSTYLE);
  LONG_PTR want = (ex | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW) &
                  ~WS_EX_APPWINDOW;
  if (want != ex)
    SetWindowLongPtrW (hwnd, GWL_EXSTYLE, want);
}

void
ensure_hwnd_topmost (HWND hwnd)
{
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  if ((GetWindowLongPtrW (hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
    SetWindowPos (hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                  SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                      SWP_NOOWNERZORDER);
  }
}

void
chrome_bind_owner (HWND hwnd)
{
  // Keep chrome popups unowned (GWLP_HWNDPARENT == 0): restack_locked()
  // explicitly manages the topmost z-order chain (popover > panel > chrome >
  // overview), and Win32 owner-child z-order coupling would otherwise drag
  // g_overview_hwnd above g_panel_hwnd whenever GDK or SetForegroundWindow
  // touches any window in the group without SWP_NOOWNERZORDER.
  if (hwnd == nullptr || !IsWindow (hwnd))
    return;
  if (GetWindowLongPtrW (hwnd, GWLP_HWNDPARENT) != 0)
    SetWindowLongPtrW (hwnd, GWLP_HWNDPARENT, 0);
}

void
chrome_detach_owners (void)
{
  HWND chrome_hwnds[] = {active_folder_hwnd (), g_chrome_hwnd, l5_chrome_hwnd ()};
  for (HWND ch : chrome_hwnds) {
    if (ch != nullptr && IsWindow (ch) &&
        GetWindowLongPtrW (ch, GWLP_HWNDPARENT) != 0) {
      SetWindowLongPtrW (ch, GWLP_HWNDPARENT, 0);
    }
  }
}

static void
chrome_window_apply_want (GtkWidget *win, HWND hwnd, const RECT &want,
                          HWND insert_after)
{
  if (win == nullptr || !gtk_widget_get_visible (win) ||
      hwnd == nullptr || !IsWindow (hwnd))
    return;

  chrome_apply_base_ex_styles (hwnd);
  chrome_bind_owner (hwnd);
  ensure_hwnd_topmost (hwnd);

  int want_w = want.right - want.left;
  int want_h = want.bottom - want.top;
  if (want_w <= 0 || want_h <= 0)
    return;

  HWND after = (insert_after != nullptr && IsWindow (insert_after))
                   ? insert_after
                   : HWND_TOPMOST;
  RECT cur{};
  bool same_rect = GetWindowRect (hwnd, &cur) &&
                   cur.left == want.left && cur.top == want.top &&
                   cur.right == want.right && cur.bottom == want.bottom;
  bool vis = IsWindowVisible (hwnd) != FALSE;
  HWND prev = GetWindow (hwnd, GW_HWNDPREV);
  bool same_z = (after == HWND_TOPMOST) ? (prev == nullptr) : (prev == after);
  if (!same_rect || !vis || !same_z) {
    UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER |
                 (vis ? 0 : SWP_SHOWWINDOW) |
                 (same_rect ? (SWP_NOMOVE | SWP_NOSIZE) : 0);
    SetWindowPos (hwnd, after, want.left, want.top, want_w, want_h, flags);
  }
}

static void
chrome_finish_reenable (ChromeSurfaceHooks *hooks)
{
  if (hooks->reenable_idle != 0) {
    g_source_remove (hooks->reenable_idle);
    hooks->reenable_idle = 0;
  }
  if (hooks->reenable_fallback_timer != 0) {
    g_source_remove (hooks->reenable_fallback_timer);
    hooks->reenable_fallback_timer = 0;
  }
  hooks->pending_reenable = false;
  if (hooks->pending_uncloak && hooks->hwnd != nullptr &&
      *hooks->hwnd != nullptr && IsWindow (*hooks->hwnd) &&
      hooks->window != nullptr && *hooks->window != nullptr &&
      gtk_widget_get_visible (*hooks->window)) {
    set_hwnd_cloaked (*hooks->hwnd, false);
    hooks->pending_uncloak = false;
  }
  if (hooks->hwnd != nullptr && *hooks->hwnd != nullptr &&
      IsWindow (*hooks->hwnd) && !IsWindowEnabled (*hooks->hwnd)) {
    EnableWindow (*hooks->hwnd, TRUE);
  }
}

static gboolean
chrome_reenable_idle_cb (gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  hooks->reenable_idle = 0;
  chrome_finish_reenable (hooks);
  return G_SOURCE_REMOVE;
}

static gboolean
chrome_reenable_fallback_cb (gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  hooks->reenable_fallback_timer = 0;
  chrome_finish_reenable (hooks);
  return G_SOURCE_REMOVE;
}

static void
chrome_schedule_reenable (ChromeSurfaceHooks *hooks)
{
  if (hooks->pending_reenable && hooks->reenable_idle == 0) {
    // Schedule strictly below GDK_PRIORITY_REDRAW (120) so GDK4 finishes
    // its frame-clock paint/ShowWindow pass before WS_DISABLED is cleared.
    hooks->reenable_idle = g_idle_add_full (
        G_PRIORITY_DEFAULT_IDLE, chrome_reenable_idle_cb, hooks, nullptr);
  }
}

static void
chrome_disconnect_after_paint (ChromeSurfaceHooks *hooks)
{
  if (hooks->frame_clock != nullptr && hooks->after_paint_id != 0)
    g_signal_handler_disconnect (hooks->frame_clock, hooks->after_paint_id);
  hooks->frame_clock = nullptr;
  hooks->after_paint_id = 0;
}

static void
on_chrome_after_paint (GdkFrameClock *clock G_GNUC_UNUSED, gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  if (hooks->window != nullptr && *hooks->window != nullptr &&
      gtk_widget_get_visible (*hooks->window)) {
    if (hooks->apply_want != nullptr)
      hooks->apply_want ();
    if (hooks->pending_uncloak && hooks->hwnd != nullptr &&
        *hooks->hwnd != nullptr && IsWindow (*hooks->hwnd)) {
      set_hwnd_cloaked (*hooks->hwnd, false);
      hooks->pending_uncloak = false;
    }
  }
  if (hooks->pending_reenable)
    chrome_schedule_reenable (hooks);
}

static void
chrome_ensure_after_paint_hook (ChromeSurfaceHooks *hooks)
{
  if (hooks == nullptr || hooks->window == nullptr || *hooks->window == nullptr)
    return;
  GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (*hooks->window));
  GdkFrameClock *clock =
      surf != nullptr ? gdk_surface_get_frame_clock (surf) : nullptr;
  if (clock == nullptr)
    return;
  if (hooks->frame_clock == clock && hooks->after_paint_id != 0)
    return;
  chrome_disconnect_after_paint (hooks);
  hooks->frame_clock = clock;
  hooks->after_paint_id = g_signal_connect (
      clock, "after-paint", G_CALLBACK (on_chrome_after_paint), hooks);
}

static gboolean
chrome_surface_idle_cb (gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  hooks->layout_idle = 0;
  if (*hooks->window != nullptr && gtk_widget_get_visible (*hooks->window) &&
      !hooks->pending_uncloak) {
    hooks->apply_want ();
    restack_locked ();
  }
  return G_SOURCE_REMOVE;
}

static void
chrome_schedule_apply (ChromeSurfaceHooks *hooks)
{
  if (hooks->layout_idle != 0)
    return;
  hooks->layout_idle = g_idle_add_full (
      G_PRIORITY_HIGH_IDLE, chrome_surface_idle_cb, hooks, nullptr);
}

static void
chrome_cancel_apply (ChromeSurfaceHooks *hooks)
{
  if (hooks->layout_idle != 0) {
    g_source_remove (hooks->layout_idle);
    hooks->layout_idle = 0;
  }
  chrome_finish_reenable (hooks);
}

static void
on_chrome_surface_layout (GdkSurface *surface G_GNUC_UNUSED,
                          int width G_GNUC_UNUSED,
                          int height G_GNUC_UNUSED,
                          gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  if (*hooks->window != nullptr && gtk_widget_get_visible (*hooks->window))
    chrome_schedule_apply (hooks);
}

static void
chrome_present_window (ChromeSurfaceHooks *hooks)
{
  if (hooks == nullptr || hooks->window == nullptr || *hooks->window == nullptr)
    return;
  GtkWidget *win = *hooks->window;
  if (!gtk_widget_get_realized (win))
    gtk_widget_realize (win);
  if (!gtk_widget_get_visible (win)) {
    // GDK4's Win32 backend defers ShowWindow(SW_SHOWNORMAL) to its frame-clock
    // paint tick (GDK_PRIORITY_REDRAW = 120), which ignores WS_EX_NOACTIVATE
    // and initially places the HWND using GDK's stale cached coordinates.
    // Cloak across the first paint while keeping WS_DISABLED and pinning
    // want_rect in WM_WINDOWPOSCHANGING, then apply_want + uncloak in
    // after-paint so the close/icon/caption never flashes at a stale location.
    if (hooks->reenable_idle != 0) {
      g_source_remove (hooks->reenable_idle);
      hooks->reenable_idle = 0;
    }
    if (hooks->reenable_fallback_timer != 0) {
      g_source_remove (hooks->reenable_fallback_timer);
      hooks->reenable_fallback_timer = 0;
    }
    if (GdkSurface *surf = gtk_native_get_surface (GTK_NATIVE (win))) {
      HWND hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surf));
      if (hooks->hwnd != nullptr)
        *hooks->hwnd = hwnd;
      if (hwnd != nullptr && IsWindow (hwnd)) {
        chrome_apply_base_ex_styles (hwnd);
        chrome_bind_owner (hwnd);
        ensure_hwnd_topmost (hwnd);
        set_hwnd_cloaked (hwnd, true);
        hooks->pending_uncloak = true;
        if (hooks->want_rect != nullptr) {
          const RECT &wr = *hooks->want_rect;
          if (wr.right > wr.left && wr.bottom > wr.top) {
            SetWindowPos (hwnd, HWND_TOPMOST, wr.left, wr.top,
                          wr.right - wr.left, wr.bottom - wr.top,
                          SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOZORDER);
          }
        }
        if (IsWindowEnabled (hwnd) != FALSE)
          EnableWindow (hwnd, FALSE);
      }
    }
    hooks->pending_reenable = true;
    hooks->reenable_fallback_timer =
        g_timeout_add (160, chrome_reenable_fallback_cb, hooks);
    gtk_widget_set_visible (win, TRUE);
    gtk_widget_queue_draw (win);
    chrome_ensure_after_paint_hook (hooks);
    return;
  }
  if (hooks->pending_uncloak)
    return;
  if (hooks->apply_want != nullptr)
    hooks->apply_want ();
}

static void
on_chrome_window_realize (GtkWidget *widget, gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  GdkSurface *surface = gtk_native_get_surface (GTK_NATIVE (widget));
  if (surface == nullptr)
    return;
  HWND hwnd = static_cast<HWND> (gdk_win32_surface_get_handle (surface));
  *hooks->hwnd = hwnd;
  chrome_apply_base_ex_styles (hwnd);
  harden_shell_overlay_hwnd (hwnd);
  ensure_chrome_subclass (hwnd, hooks);
  chrome_bind_owner (hwnd);
  ensure_hwnd_topmost (hwnd);
  winome::vd::pin_window_async (hwnd);
  g_signal_connect (surface, "layout", G_CALLBACK (on_chrome_surface_layout),
                    hooks);
}

static void
on_chrome_window_map (GtkWidget *widget G_GNUC_UNUSED, gpointer user_data)
{
  auto *hooks = static_cast<ChromeSurfaceHooks *> (user_data);
  chrome_ensure_after_paint_hook (hooks);
  chrome_schedule_apply (hooks);
}

static GtkWidget *
make_chrome_toplevel (ChromeSurfaceHooks *hooks)
{
  GtkWidget *win = gtk_window_new ();
  gtk_window_set_title (GTK_WINDOW (win), "WINOME Overview Chrome");
  gtk_window_set_decorated (GTK_WINDOW (win), FALSE);
  gtk_window_set_resizable (GTK_WINDOW (win), FALSE);
  gtk_window_set_hide_on_close (GTK_WINDOW (win), TRUE);
  gtk_widget_set_focusable (win, FALSE);
  gtk_widget_add_css_class (win, "winome-overview-chrome");
  install_bundled_fonts (win);
  g_signal_connect (win, "realize", G_CALLBACK (on_chrome_window_realize),
                    hooks);
  g_signal_connect (win, "map", G_CALLBACK (on_chrome_window_map), hooks);
  g_signal_connect (
      win, "close-request",
      G_CALLBACK (+[] (GtkWindow *w, gpointer ud G_GNUC_UNUSED) -> gboolean {
        gtk_widget_set_visible (GTK_WIDGET (w), FALSE);
        return TRUE;
      }),
      nullptr);
  return win;
}

static void
attach_chrome_hover_motion (GtkWidget *widget);
static gboolean
on_chrome_scroll_cb (GtkEventControllerScroll *ctrl, double dx, double dy,
                     gpointer user_data);

static void
attach_chrome_hover_motion (GtkWidget *widget)
{
  GtkEventController *motion = gtk_event_controller_motion_new ();
  g_signal_connect (motion, "enter",
                    G_CALLBACK (+[] (GtkEventControllerMotion *m G_GNUC_UNUSED,
                                     double x G_GNUC_UNUSED,
                                     double y G_GNUC_UNUSED,
                                     gpointer d G_GNUC_UNUSED) {
                      chrome_keep_hover_alive ();
                    }),
                    nullptr);
  g_signal_connect (motion, "motion",
                    G_CALLBACK (+[] (GtkEventControllerMotion *m G_GNUC_UNUSED,
                                     double x G_GNUC_UNUSED,
                                     double y G_GNUC_UNUSED,
                                     gpointer d G_GNUC_UNUSED) {
                      chrome_keep_hover_alive ();
                    }),
                    nullptr);
  g_signal_connect (motion, "leave",
                    G_CALLBACK (+[] (GtkEventControllerMotion *m G_GNUC_UNUSED,
                                     gpointer d G_GNUC_UNUSED) {
                      chrome_schedule_hover_idle_hide ();
                    }),
                    nullptr);
  gtk_widget_add_controller (widget, motion);

  GtkEventController *scroll = gtk_event_controller_scroll_new (
      GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
  g_signal_connect (scroll, "scroll", G_CALLBACK (on_chrome_scroll_cb), nullptr);
  gtk_widget_add_controller (widget, scroll);
}

bool
cursor_over_chrome_window (void)
{
  POINT pt;
  if (!GetCursorPos (&pt))
    return false;
  if (is_visible_hwnd (g_chrome_hwnd)) {
    RECT r{};
    if (GetWindowRect (g_chrome_hwnd, &r) && PtInRect (&r, pt) != FALSE)
      return true;
  }
  const RECT icon_rc =
      g_l5_chrome.slot_screen_rect (DCompOverviewChromeHost::Slot::Icon);
  if (icon_rc.right > icon_rc.left && PtInRect (&icon_rc, pt) != FALSE)
    return true;
  const RECT cap_rc =
      g_l5_chrome.slot_screen_rect (DCompOverviewChromeHost::Slot::Caption);
  if (cap_rc.right > cap_rc.left && PtInRect (&cap_rc, pt) != FALSE)
    return true;
  return false;
}


// Synchronize Windows virtual desktops with GNOME Shell's dynamic workspace
// rules (windowManager.js WorkspaceTracker._checkWorkspaces):
// - Minimum 2 workspaces at all times (1 workspace -> 2 workspaces on startup).
// - Always 1 trailing empty workspace at the end (if last workspace has a
//   window, append a new empty workspace).
// - Any empty intermediate or extra trailing workspace is removed.

// --- Shared hover-chrome windows (bound dynamically to g_chrome_owner_view) --

void
chrome_apply_want (void)
{
  HWND panel = view_panel_hwnd (g_chrome_owner_view);
  chrome_window_apply_want (g_chrome_window, g_chrome_hwnd, g_chrome_want,
                            panel != nullptr ? panel : HWND_TOPMOST);
}

ChromeSurfaceHooks g_chrome_hooks{&g_chrome_window, &g_chrome_hwnd, 0, 0, 0, false,
                                  nullptr, 0, chrome_apply_want, &g_chrome_want};

void
chrome_hide (void)
{
  chrome_cancel_apply (&g_chrome_hooks);
  g_chrome_target = nullptr;
  if (g_chrome_window != nullptr && gtk_widget_get_visible (g_chrome_window))
    gtk_widget_set_visible (g_chrome_window, FALSE);
}

static void
on_chrome_clicked (GtkButton *btn G_GNUC_UNUSED,
                   gpointer user_data G_GNUC_UNUSED)
{
  HWND target = g_chrome_target;
  OverviewView *owner = g_chrome_owner_view;
  if (owner != nullptr && target != nullptr && IsWindow (target) &&
      owner->m_last_stubborn_close_hwnd == target &&
      (g_get_monotonic_time () - owner->m_last_stubborn_close_us) <=
          8LL * 1000LL * 1000LL) {
    HWND popup = GetLastActivePopup (target);
    const bool modal_blocked =
        !IsWindowEnabled (target) ||
        (popup != nullptr && popup != target && IsWindow (popup) &&
         IsWindowVisible (popup));
    owner->m_last_stubborn_close_hwnd = nullptr;
    owner->m_last_stubborn_close_us = 0;
    if (modal_blocked) {
      g_print ("[ov] close target=%p clicked again while modal-blocked -> focusing\n",
               static_cast<void *> (target));
      owner->set_hover (-1, true);
      overview_set_pending_activate_hwnd (
          (popup != nullptr && popup != target) ? popup : target);
      owner->dismiss ("ov-close-stubborn-focus");
      return;
    }
  }
  if (target != nullptr && IsWindow (target)) {
    const BOOL posted = PostMessageW (target, WM_CLOSE, 0, 0);
    const DWORD gle = posted ? 0 : GetLastError ();
    g_print ("[ov] close requested for slot window hwnd=%p posted=%d gle=%lu\n",
             static_cast<void *> (target), posted ? 1 : 0,
             static_cast<unsigned long> (gle));
    if (!posted)
      PostMessageW (target, WM_SYSCOMMAND, SC_CLOSE, 0);
  }
  if (owner != nullptr) {
    owner->set_hover (-1, true);
    owner->schedule_delayed_rebuild (250, target);
  } else {
    overlay_hide_all ();
  }
}

void
chrome_init (void)
{
  dcomp_chrome_register_global_host (&g_l5_chrome);
  g_chrome_window = make_chrome_toplevel (&g_chrome_hooks);

  constexpr int kCloseShadowPad = 4;
  constexpr int kCloseShadowPadBottom = 6;
  const char *close_icon_name = "window-close-symbolic";
  GdkDisplay *display = gdk_display_get_default ();
  if (display != nullptr) {
    GtkIconTheme *theme = gtk_icon_theme_get_for_display (display);
    if (theme != nullptr &&
        gtk_icon_theme_has_icon (theme, "preview-close-symbolic")) {
      close_icon_name = "preview-close-symbolic";
    }
  }

  g_chrome_button = gtk_button_new ();
  gtk_widget_add_css_class (g_chrome_button, "window-close");
  gtk_widget_set_focus_on_click (g_chrome_button, FALSE);
  gtk_widget_set_halign (g_chrome_button, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (g_chrome_button, GTK_ALIGN_CENTER);
  gtk_widget_set_margin_start (g_chrome_button, kCloseShadowPad);
  gtk_widget_set_margin_end (g_chrome_button, kCloseShadowPad);
  gtk_widget_set_margin_top (g_chrome_button, kCloseShadowPad);
  gtk_widget_set_margin_bottom (g_chrome_button, kCloseShadowPadBottom);

  GtkWidget *icon = gtk_image_new_from_icon_name (close_icon_name);
  gtk_image_set_pixel_size (GTK_IMAGE (icon), close_icon_size ());
  gtk_widget_set_halign (icon, GTK_ALIGN_CENTER);
  gtk_widget_set_valign (icon, GTK_ALIGN_CENTER);
  gtk_button_set_child (GTK_BUTTON (g_chrome_button), icon);

  GtkWidget *wrap = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_box_append (GTK_BOX (wrap), g_chrome_button);
  gtk_window_set_child (GTK_WINDOW (g_chrome_window), wrap);

  g_signal_connect (g_chrome_button, "clicked",
                    G_CALLBACK (on_chrome_clicked), nullptr);

  attach_chrome_hover_motion (g_chrome_button);
}

void
chrome_show_at (OverviewView *v, const RECT &preview_rect)
{
  if (g_chrome_window == nullptr || g_chrome_button == nullptr ||
      v == nullptr || v->m_window == nullptr)
    return;

  GtkWidget *wrap = gtk_window_get_child (GTK_WINDOW (g_chrome_window));
  GtkRequisition wrap_nat{}, btn_nat{};
  gtk_widget_get_preferred_size (wrap, nullptr, &wrap_nat);
  gtk_widget_get_preferred_size (g_chrome_button, nullptr, &btn_nat);
  int fallback = close_button_size ();
  int want_def_w = std::max (wrap_nat.width, fallback);
  int want_def_h = std::max (wrap_nat.height, fallback);
  int cur_def_w = 0, cur_def_h = 0;
  gtk_window_get_default_size (GTK_WINDOW (g_chrome_window), &cur_def_w,
                               &cur_def_h);
  if (cur_def_w != want_def_w || cur_def_h != want_def_h)
    gtk_window_set_default_size (GTK_WINDOW (g_chrome_window), want_def_w,
                                 want_def_h);

  int scale = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
  HMONITOR monitor = v->resolve_monitor ();
  MONITORINFO mi {};
  mi.cbSize = sizeof (mi);
  GetMonitorInfoW (monitor, &mi);

  int w = want_def_w * scale;
  int h = want_def_h * scale;
  int pad = gtk_widget_get_margin_start (g_chrome_button);
  int btn_cx = (pad + std::max (btn_nat.width, fallback) / 2) * scale;
  int btn_cy = (pad + std::max (btn_nat.height, fallback) / 2) * scale;
  g_chrome_want.left = mi.rcMonitor.left + preview_rect.right - btn_cx;
  g_chrome_want.top =
      mi.rcMonitor.top + v->m_panel_height + preview_rect.top - btn_cy;
  g_chrome_want.right = g_chrome_want.left + w;
  g_chrome_want.bottom = g_chrome_want.top + h;

  gtk_widget_set_opacity (g_chrome_button, v->m_overlay_opacity);
  chrome_present_window (&g_chrome_hooks);
}


void
window_border_hide (void)
{
  g_l5_chrome.hide_slot (DCompOverviewChromeHost::Slot::WindowBorder);
}

void
window_border_show_at (OverviewView *v, const RECT &preview_rect, bool focused)
{
  if (v == nullptr || v->m_window == nullptr) {
    window_border_hide ();
    return;
  }
  const int inner_w = static_cast<int> (preview_rect.right - preview_rect.left);
  const int inner_h = static_cast<int> (preview_rect.bottom - preview_rect.top);
  if (inner_w <= 8 || inner_h <= 8) {
    window_border_hide ();
    return;
  }

  const int scale = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
  const int pad = 6 * scale;
  HMONITOR monitor = v->resolve_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  if (!GetMonitorInfoW (monitor, &mi))
    return;

  // Reuse the GPU border surface across the small ~2% hover-zoom transition
  // (hardware-scaled by DirectComposition) and regenerate only when switching
  // slots, focus state, or DPI scale.
  const bool need_render =
      g_border_cached_scale != scale ||
      g_border_cached_focused != focused ||
      std::abs (g_border_cached_w - inner_w) > 24 ||
      std::abs (g_border_cached_h - inner_h) > 24;
  if (need_render) {
    cairo_surface_t *surf =
        render_window_border_surface (inner_w, inner_h, pad, scale, focused);
    if (surf == nullptr) {
      window_border_hide ();
      return;
    }
    g_l5_chrome.set_slot_surface (DCompOverviewChromeHost::Slot::WindowBorder,
                                  surf);
    cairo_surface_destroy (surf);
    g_border_cached_w = inner_w;
    g_border_cached_h = inner_h;
    g_border_cached_scale = scale;
    g_border_cached_focused = focused;
  }

  const int left = mi.rcMonitor.left + preview_rect.left - pad;
  const int top_px =
      mi.rcMonitor.top + v->m_panel_height + preview_rect.top - pad;
  const int total_w = inner_w + 2 * pad;
  const int total_h = inner_h + 2 * pad;
  g_l5_chrome.show_slot (DCompOverviewChromeHost::Slot::WindowBorder, left,
                         top_px, total_w, total_h,
                         static_cast<float> (v->m_overlay_opacity));
}

void
icon_hide (void)
{
  g_icon_target = nullptr;
  g_l5_chrome.hide_slot (DCompOverviewChromeHost::Slot::Icon);
}

void
icon_show_at (OverviewView *v, const RECT &preview_rect, HWND target)
{
  if (target == nullptr || v == nullptr || v->m_window == nullptr)
    return;

  const int scale = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
  HMONITOR monitor = v->resolve_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  GetMonitorInfoW (monitor, &mi);

  const int size = kWindowIconSize * scale;
  const int pad = kIconShadowPad * scale;
  const double cx = (preview_rect.left + preview_rect.right) / 2.0;
  const double top = preview_rect.bottom - kIconOverlap * size;

  const int left = mi.rcMonitor.left + static_cast<int> (cx - size / 2.0) - pad;
  const int top_px =
      mi.rcMonitor.top + v->m_panel_height + static_cast<int> (top) - pad;
  const int total = size + 2 * pad;

  if (g_icon_target != target || g_icon_cached_size != size) {
    GdkTexture *texture = winome_window_app_icon (target, size);
    if (texture != nullptr) {
      cairo_surface_t *surf =
          render_icon_chrome_surface (texture, size, pad, scale);
      g_object_unref (texture);
      if (surf != nullptr) {
        g_l5_chrome.set_slot_surface (DCompOverviewChromeHost::Slot::Icon, surf);
        cairo_surface_destroy (surf);
      }
    }
    g_icon_target = target;
    g_icon_cached_size = size;
  }

  g_l5_chrome.show_slot (DCompOverviewChromeHost::Slot::Icon, left, top_px,
                         total, total,
                         static_cast<float> (v->m_overlay_opacity));
}

void
caption_hide (void)
{
  g_l5_chrome.hide_slot (DCompOverviewChromeHost::Slot::Caption);
}

void
caption_show_at (OverviewView *v, const RECT &preview_rect)
{
  if (v == nullptr || v->m_window == nullptr || g_caption_text.empty ()) {
    caption_hide ();
    return;
  }

  const int scale = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
  HMONITOR monitor = v->resolve_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  GetMonitorInfoW (monitor, &mi);

  const int mon_w_logical =
      std::max (static_cast<int> (mi.rcMonitor.right - mi.rcMonitor.left) / scale,
                120);
  const int preview_w_logical =
      std::max (static_cast<int> (preview_rect.right - preview_rect.left) / scale,
                120);
  const int raw_max_cap_w =
      std::min (mon_w_logical - 24, std::max (preview_w_logical + 96, 280));
  const int max_cap_w =
      std::min (mon_w_logical - 24, ((raw_max_cap_w + 15) / 16) * 16);

  if (g_caption_w_px <= 0 || g_caption_h_px <= 0 ||
      g_caption_cached_scale != scale || g_caption_cached_max_w != max_cap_w ||
      g_caption_cached_text != g_caption_text) {
    int w_px = 0, h_px = 0;
    cairo_surface_t *surf = render_pill_chrome_surface (
        "window-caption", g_caption_text, max_cap_w, scale, &w_px, &h_px);
    if (surf == nullptr) {
      caption_hide ();
      return;
    }
    g_l5_chrome.set_slot_surface (DCompOverviewChromeHost::Slot::Caption, surf);
    cairo_surface_destroy (surf);
    g_caption_cached_text = g_caption_text;
    g_caption_cached_scale = scale;
    g_caption_cached_max_w = max_cap_w;
    g_caption_w_px = w_px;
    g_caption_h_px = h_px;
  }

  const int w = g_caption_w_px;
  const int h = g_caption_h_px;
  const double cx = (preview_rect.left + preview_rect.right) / 2.0;
  const double top = preview_rect.bottom +
                     (kWindowIconSize * (1.0 - kIconOverlap) +
                      kIconTitleSpacing) *
                         scale;

  LONG left = mi.rcMonitor.left + static_cast<LONG> (std::lround (cx - w / 2.0));
  LONG top_px =
      mi.rcMonitor.top + v->m_panel_height + static_cast<LONG> (std::lround (top));
  const LONG min_left = mi.rcMonitor.left + 8 * scale;
  const LONG max_left = std::max (min_left, mi.rcMonitor.right - 8 * scale - w);
  left = std::clamp (left, min_left, max_left);
  const LONG min_top = mi.rcMonitor.top + v->m_panel_height;
  const LONG max_top = std::max (min_top, mi.rcMonitor.bottom - 8 * scale - h);
  top_px = std::min (top_px, max_top);

  g_l5_chrome.show_slot (DCompOverviewChromeHost::Slot::Caption, left, top_px,
                         w, h, static_cast<float> (v->m_overlay_opacity));
}

void
dash_label_hide (void)
{
  g_dash_label_owner_view = nullptr;
  g_l5_chrome.hide_slot (DCompOverviewChromeHost::Slot::DashLabel);
}

void
dash_label_show_for_view (OverviewView *v, const char *text, double root_cx,
                          double root_tile_top)
{
  if (v == nullptr || v->m_window == nullptr || !v->is_open () ||
      text == nullptr || text[0] == '\0') {
    dash_label_hide ();
    return;
  }

  g_dash_label_owner_view = v;
  const int scale = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
  HMONITOR monitor = v->resolve_monitor ();
  MONITORINFO mi{};
  mi.cbSize = sizeof (mi);
  if (!GetMonitorInfoW (monitor, &mi))
    return;

  const int mon_w_logical =
      std::max (static_cast<int> (mi.rcMonitor.right - mi.rcMonitor.left) / scale,
                160);
  const int max_w_log = std::max (mon_w_logical - 16, 48);
  const std::string label_str (text);
  if (g_dash_label_w_px <= 0 || g_dash_label_h_px <= 0 ||
      g_dash_label_cached_scale != scale ||
      g_dash_label_cached_max_w != max_w_log ||
      g_dash_label_cached_text != label_str) {
    int w_px = 0, h_px = 0;
    cairo_surface_t *surf = render_pill_chrome_surface (
        "dash-label", label_str, max_w_log, scale, &w_px, &h_px);
    if (surf == nullptr) {
      dash_label_hide ();
      return;
    }
    g_l5_chrome.set_slot_surface (DCompOverviewChromeHost::Slot::DashLabel, surf);
    cairo_surface_destroy (surf);
    g_dash_label_cached_text = label_str;
    g_dash_label_cached_scale = scale;
    g_dash_label_cached_max_w = max_w_log;
    g_dash_label_w_px = w_px;
    g_dash_label_h_px = h_px;
  }

  const int w_px = g_dash_label_w_px;
  const int h_px = g_dash_label_h_px;
  const int want_def_h = std::max (h_px / scale, 16);
  const int kLabelOffsetLogical = 10;
  const double cx_px = root_cx * scale;
  const double top_px_rel =
      (root_tile_top - want_def_h - kLabelOffsetLogical) * scale;

  LONG left =
      mi.rcMonitor.left + static_cast<LONG> (std::lround (cx_px - w_px / 2.0));
  const LONG min_left = mi.rcMonitor.left + 8 * scale;
  const LONG max_left =
      std::max (min_left, mi.rcMonitor.right - 8 * scale - w_px);
  left = std::clamp (left, min_left, max_left);

  LONG top_px = mi.rcMonitor.top + v->m_panel_height +
                static_cast<LONG> (std::lround (top_px_rel));
  const LONG min_top = mi.rcMonitor.top + v->m_panel_height + 4 * scale;
  top_px = std::max (top_px, min_top);

  g_l5_chrome.show_slot (DCompOverviewChromeHost::Slot::DashLabel, left, top_px,
                         w_px, h_px, 1.0f);
  restack_locked ();
}

void
thumb_badges_hide (void)
{
  g_thumb_badges_items.clear ();
  g_thumb_badges_owner_view = nullptr;
  g_thumb_badges_scale = 0;
  g_thumb_badges_last_rect = RECT{};
  g_l5_chrome.hide_slot (DCompOverviewChromeHost::Slot::ThumbBadges);
}

void
thumb_badges_update_for_view (OverviewView *v, double expand)
{
  if (v == nullptr || v->m_thumbs == nullptr || v->m_window == nullptr ||
      expand <= 0.05) {
    thumb_badges_hide ();
    return;
  }
  const int rcount = overview_thumbs_get_remote_count (v->m_thumbs);
  if (rcount <= 0) {
    thumb_badges_hide ();
    return;
  }
  int min_x = INT_MAX, min_y = INT_MAX, max_x = INT_MIN, max_y = INT_MIN;
  struct RawBadge {
    int rx, ry;
    std::string label;
  };
  std::vector<RawBadge> raw;
  raw.reserve (static_cast<size_t> (rcount));
  for (int i = 0; i < rcount; ++i) {
    bool is_act = false;
    std::string lbl = overview_thumbs_get_remote_badge (v->m_thumbs, i, &is_act);
    if (is_act || lbl.empty ())
      continue;
    GdkRectangle rpill{};
    if (!overview_thumbs_get_remote_rect (v->m_thumbs, i, &rpill) ||
        rpill.width <= 22 || rpill.height <= 12) {
      continue;
    }
    min_x = std::min (min_x, rpill.x);
    min_y = std::min (min_y, rpill.y);
    max_x = std::max (max_x, rpill.x + rpill.width);
    max_y = std::max (max_y, rpill.y + rpill.height);
    raw.push_back (RawBadge{rpill.x, rpill.y, std::move (lbl)});
  }
  if (raw.empty () || max_x <= min_x || max_y <= min_y) {
    thumb_badges_hide ();
    return;
  }

  const int scale = std::max (gtk_widget_get_scale_factor (v->m_window), 1);
  const int box_w_log = max_x - min_x;
  const int box_h_log = max_y - min_y;
  const double next_opacity = std::clamp (expand, 0.0, 1.0);
  const LONG left = v->m_mon_rect.left + v->m_thumbs_rect.left + min_x * scale;
  const LONG top = v->m_mon_rect.top + v->m_panel_height +
                   v->m_thumbs_rect.top + min_y * scale;
  const RECT next_want{left, top, left + box_w_log * scale,
                       top + box_h_log * scale};

  bool items_same =
      (raw.size () == g_thumb_badges_items.size () && g_thumb_badges_scale == scale);
  if (items_same) {
    for (size_t i = 0; i < raw.size (); ++i) {
      const double nx = static_cast<double> (raw[i].rx - min_x) + 6.0;
      const double ny = static_cast<double> (raw[i].ry - min_y) + 4.0;
      if (std::fabs (g_thumb_badges_items[i].x - nx) > 0.25 ||
          std::fabs (g_thumb_badges_items[i].y - ny) > 0.25 ||
          g_thumb_badges_items[i].label != raw[i].label) {
        items_same = false;
        break;
      }
    }
  }
  const bool rect_same =
      (EqualRect (&g_thumb_badges_last_rect, &next_want) != FALSE);
  const bool op_same =
      (std::fabs (g_thumb_badges_opacity - next_opacity) <= 0.004);
  if (g_thumb_badges_owner_view == v && items_same && rect_same && op_same &&
      g_l5_chrome.is_slot_visible (DCompOverviewChromeHost::Slot::ThumbBadges)) {
    return;
  }

  g_thumb_badges_owner_view = v;
  g_thumb_badges_opacity = next_opacity;
  g_thumb_badges_last_rect = next_want;
  if (!items_same ||
      !g_l5_chrome.is_slot_visible (DCompOverviewChromeHost::Slot::ThumbBadges)) {
    g_thumb_badges_items.clear ();
    g_thumb_badges_items.reserve (raw.size ());
    for (const auto &rb : raw) {
      g_thumb_badges_items.push_back (RemoteBadgeOverlayItem{
          static_cast<double> (rb.rx - min_x) + 6.0,
          static_cast<double> (rb.ry - min_y) + 4.0, rb.label});
    }
    g_thumb_badges_scale = scale;
    cairo_surface_t *surf = render_thumb_badges_surface (
        g_thumb_badges_items, box_w_log, box_h_log, scale);
    if (surf != nullptr) {
      g_l5_chrome.set_slot_surface (DCompOverviewChromeHost::Slot::ThumbBadges,
                                    surf);
      cairo_surface_destroy (surf);
    }
  }

  g_l5_chrome.show_slot (DCompOverviewChromeHost::Slot::ThumbBadges, left, top,
                         box_w_log * scale, box_h_log * scale,
                         static_cast<float> (next_opacity));
}

void
overlay_hide_all (void)
{
  chrome_hide ();
  window_border_hide ();
  icon_hide ();
  caption_hide ();
  dash_label_hide ();
  thumb_badges_hide ();
  drag_ghost_hide ();
}

void
chrome_keep_hover_alive (void)
{
  if (g_chrome_owner_view != nullptr)
    g_chrome_owner_view->keep_hover_alive_from_chrome ();
}

void
chrome_schedule_hover_idle_hide (void)
{
  if (g_chrome_owner_view != nullptr)
    g_chrome_owner_view->schedule_hover_idle_hide ();
}

static gboolean
on_chrome_scroll_cb (GtkEventControllerScroll *ctrl, double dx, double dy,
                     gpointer user_data G_GNUC_UNUSED)
{
  OverviewView *owner = active_chrome_or_focused_view ();
  if (owner != nullptr)
    return owner->on_overview_scroll (ctrl, dx, dy, nullptr);
  return GDK_EVENT_PROPAGATE;
}



void
chrome_shutdown (void)
{
  dcomp_drag_icon_ghost_hide ();
  dcomp_chrome_register_global_host (nullptr);
  chrome_detach_owners ();
  chrome_cancel_apply (&g_chrome_hooks);
  chrome_disconnect_after_paint (&g_chrome_hooks);
  g_l5_chrome.destroy ();
  g_chrome_target = nullptr;
  g_icon_target = nullptr;
  g_icon_cached_size = 0;
  g_border_cached_w = 0;
  g_border_cached_h = 0;
  g_border_cached_scale = 0;
  g_border_cached_focused = false;
  g_chrome_button = nullptr;
  g_caption_text.clear ();
  g_caption_cached_text.clear ();
  g_caption_w_px = 0;
  g_caption_h_px = 0;
  g_dash_label_cached_text.clear ();
  g_dash_label_owner_view = nullptr;
  g_dash_label_w_px = 0;
  g_dash_label_h_px = 0;
  g_thumb_badges_owner_view = nullptr;
  g_thumb_badges_items.clear ();
  g_thumb_badges_scale = 0;
  g_chrome_hwnd = nullptr;
  GtkWidget *chrome_win = g_chrome_window;
  g_chrome_window = nullptr;
  if (chrome_win != nullptr)
    gtk_window_destroy (GTK_WINDOW (chrome_win));
}

}  // namespace ov_detail
}  // namespace winome
