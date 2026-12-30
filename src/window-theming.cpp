// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-injection opt-in DWM frame attribute helper for external app windows.

#include "window-theming.h"

#include "config.h"
#include "perf-metrics.h"

#include <dwmapi.h>
#include <glib.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cwchar>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace winome {
namespace {

constexpr DWORD kDwmUseImmersiveDarkModePre20H1 = 19;
constexpr DWORD kDwmUseImmersiveDarkMode = 20;
constexpr DWORD kDwmWindowCornerPreference = 33;
constexpr DWORD kDwmBorderColor = 34;
constexpr DWORD kDwmCornerDefault = 0;
constexpr DWORD kDwmCornerRound = 2;
constexpr COLORREF kDwmColorDefault = 0xFFFFFFFFu;

constexpr uint8_t kFlagDark = 1u << 0;
constexpr uint8_t kFlagCorners = 1u << 1;
constexpr uint8_t kFlagBorder = 1u << 2;

struct EnumApplyParams {
  bool dark = false;
  bool reset_dark = false;
  bool corners = false;
  bool reset_corners = false;
  bool border = false;
  bool reset_border = false;
  COLORREF border_color = kDwmColorDefault;
  uint64_t sync_gen = 0;
};

struct ThemingState {
  std::mutex mu;
  std::atomic<uint64_t> sync_gen{0};
  std::atomic<bool> shutting_down{false};
  HWINEVENTHOOK show_hook = nullptr;
  HWINEVENTHOOK fg_hook = nullptr;
  bool dark_enabled = false;
  bool corners_enabled = false;
  bool border_enabled = false;
  COLORREF border_color = kDwmColorDefault;
  bool prev_dark_enabled = false;
  bool prev_corners_enabled = false;
  bool prev_border_enabled = false;
  COLORREF prev_border_color = kDwmColorDefault;
  std::unordered_map<HWND, uint8_t> applied_flags;
  std::vector<HWND> deferred_hwnds;
  guint deferred_timer_id = 0;
};

ThemingState g_theming;

bool query_system_apps_light_theme() {
  DWORD val = 0;
  DWORD sz = sizeof(val);
  if (RegGetValueW(HKEY_CURRENT_USER,
                   L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                   L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr,
                   &val, &sz) == ERROR_SUCCESS) {
    return val != 0;
  }
  return false;
}

bool query_windows_accent_colorref(COLORREF* out_color) {
  if (out_color == nullptr)
    return false;
  DWORD abgr = 0;
  DWORD sz = sizeof(abgr);
  if (RegGetValueW(HKEY_CURRENT_USER,
                   L"Software\\Microsoft\\Windows\\DWM",
                   L"AccentColor", RRF_RT_REG_DWORD, nullptr,
                   &abgr, &sz) == ERROR_SUCCESS && abgr != 0) {
    // DWM AccentColor registry DWORD is 0xAABBGGRR; COLORREF is 0x00BBGGRR.
    *out_color = static_cast<COLORREF>(abgr & 0x00FFFFFFu);
    return true;
  }
  DWORD argb = 0;
  BOOL opaque = FALSE;
  if (SUCCEEDED(DwmGetColorizationColor(&argb, &opaque))) {
    const BYTE r = static_cast<BYTE>((argb >> 16) & 0xFFu);
    const BYTE g = static_cast<BYTE>((argb >> 8) & 0xFFu);
    const BYTE b = static_cast<BYTE>(argb & 0xFFu);
    *out_color = RGB(r, g, b);
    return true;
  }
  return false;
}

HRESULT set_dwm_immersive_dark_mode(HWND hwnd, BOOL val) {
  HRESULT hr = DwmSetWindowAttribute(hwnd, kDwmUseImmersiveDarkMode,
                                     &val, sizeof(val));
  if (FAILED(hr)) {
    // Windows 10 1903/1909 (pre-20H1) used attribute 19 before Microsoft
    // stabilized DWMWA_USE_IMMERSIVE_DARK_MODE at 20.
    hr = DwmSetWindowAttribute(hwnd, kDwmUseImmersiveDarkModePre20H1,
                               &val, sizeof(val));
  }
  return hr;
}

bool starts_with_insensitive(const wchar_t* s, const wchar_t* prefix) {
  if (s == nullptr || prefix == nullptr)
    return false;
  const size_t n = std::wcslen(prefix);
  return _wcsnicmp(s, prefix, n) == 0;
}

bool equals_insensitive(const wchar_t* a, const wchar_t* b) {
  if (a == nullptr || b == nullptr)
    return false;
  return _wcsicmp(a, b) == 0;
}

void apply_dwm_to_hwnd(HWND hwnd, bool set_dark, bool reset_dark,
                       bool set_corners, bool reset_corners,
                       bool set_border, bool reset_border,
                       COLORREF border_color) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;

  constexpr uint8_t kFlagSkipped = 0x80u;
  const uint8_t want_mask =
      (set_dark ? kFlagDark : 0u) |
      (set_corners ? kFlagCorners : 0u) |
      (set_border ? kFlagBorder : 0u);
  const bool any_reset = reset_dark || reset_corners || reset_border;

  // Fast path: skip own-process HWNDs before locking or querying Win32 styles,
  // and skip HWNDs already applied with the exact mask (or permanently skipped
  // tool/shell/non-caption windows).
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == GetCurrentProcessId())
    return;

  if (!any_reset) {
    std::lock_guard<std::mutex> lock(g_theming.mu);
    auto it = g_theming.applied_flags.find(hwnd);
    if (it != g_theming.applied_flags.end() &&
        (it->second == want_mask || it->second == kFlagSkipped)) {
      return;
    }
  }

  const bool visible = IsWindowVisible(hwnd) != FALSE;
  if (!visible)
    return;
  const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  const LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  wchar_t cls[128] = {};
  GetClassNameW(hwnd, cls, 128);

  if (!should_apply_dwm_theming_to_hwnd_info(cls, style, ex_style, visible, false)) {
    if (!any_reset) {
      std::lock_guard<std::mutex> lock(g_theming.mu);
      g_theming.applied_flags[hwnd] = kFlagSkipped;
      if (g_theming.applied_flags.size() > 512) {
        for (auto it = g_theming.applied_flags.begin();
             it != g_theming.applied_flags.end();) {
          if (!IsWindow(it->first))
            it = g_theming.applied_flags.erase(it);
          else
            ++it;
        }
      }
    }
    return;
  }

  uint8_t next_mask = 0;
  bool touched = false;
  if (set_dark || reset_dark) {
    BOOL val = set_dark ? TRUE : FALSE;
    if (SUCCEEDED(set_dwm_immersive_dark_mode(hwnd, val))) {
      touched = true;
      if (set_dark)
        next_mask |= kFlagDark;
    }
  }
  if (set_corners || reset_corners) {
    DWORD pref = set_corners ? kDwmCornerRound : kDwmCornerDefault;
    if (SUCCEEDED(DwmSetWindowAttribute(hwnd, kDwmWindowCornerPreference,
                                        &pref, sizeof(pref)))) {
      touched = true;
      if (set_corners)
        next_mask |= kFlagCorners;
    }
  }
  if (set_border || reset_border) {
    COLORREF col = set_border ? border_color : kDwmColorDefault;
    if (SUCCEEDED(DwmSetWindowAttribute(hwnd, kDwmBorderColor,
                                        &col, sizeof(col)))) {
      touched = true;
      if (set_border)
        next_mask |= kFlagBorder;
    }
  }

  if (touched) {
    std::lock_guard<std::mutex> lock(g_theming.mu);
    if (next_mask != 0) {
      g_theming.applied_flags[hwnd] = next_mask;
      if (g_theming.applied_flags.size() > 256) {
        for (auto it = g_theming.applied_flags.begin();
             it != g_theming.applied_flags.end();) {
          if (!IsWindow(it->first))
            it = g_theming.applied_flags.erase(it);
          else
            ++it;
        }
      }
    } else {
      g_theming.applied_flags.erase(hwnd);
    }
  }
}

BOOL CALLBACK enum_apply_proc(HWND hwnd, LPARAM lparam) {
  const auto* p = reinterpret_cast<const EnumApplyParams*>(lparam);
  if (p == nullptr ||
      (!p->dark && !p->reset_dark &&
       !p->corners && !p->reset_corners &&
       !p->border && !p->reset_border)) {
    return TRUE;
  }
  if (g_theming.shutting_down.load(std::memory_order_acquire) ||
      (p->sync_gen != 0 &&
       g_theming.sync_gen.load(std::memory_order_acquire) != p->sync_gen)) {
    return FALSE;
  }
  apply_dwm_to_hwnd(hwnd, p->dark, p->reset_dark, p->corners, p->reset_corners,
                    p->border, p->reset_border, p->border_color);
  return TRUE;
}

gboolean flush_deferred_theming_cb(gpointer G_GNUC_UNUSED data) {
  if (perf_is_shell_animating())
    return G_SOURCE_CONTINUE;
  std::vector<HWND> batch;
  bool dark = false;
  bool corners = false;
  bool border = false;
  COLORREF border_color = kDwmColorDefault;
  {
    std::lock_guard<std::mutex> lock(g_theming.mu);
    g_theming.deferred_timer_id = 0;
    batch.swap(g_theming.deferred_hwnds);
    dark = g_theming.dark_enabled;
    corners = g_theming.corners_enabled;
    border = g_theming.border_enabled;
    border_color = g_theming.border_color;
  }
  if (dark || corners || border) {
    for (HWND h : batch)
      apply_dwm_to_hwnd(h, dark, false, corners, false, border, false,
                        border_color);
  }
  return G_SOURCE_REMOVE;
}

void CALLBACK on_theming_win_event(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
                                   LONG id_object, LONG id_child,
                                   DWORD thread, DWORD ms) {
  (void)hook;
  (void)event;
  (void)thread;
  (void)ms;
  if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF || hwnd == nullptr)
    return;
  bool dark = false;
  bool corners = false;
  bool border = false;
  COLORREF border_color = kDwmColorDefault;
  if (perf_is_shell_animating()) {
    std::lock_guard<std::mutex> lock(g_theming.mu);
    if (!g_theming.dark_enabled && !g_theming.corners_enabled &&
        !g_theming.border_enabled) {
      return;
    }
    if (std::find(g_theming.deferred_hwnds.begin(),
                  g_theming.deferred_hwnds.end(),
                  hwnd) == g_theming.deferred_hwnds.end() &&
        g_theming.deferred_hwnds.size() < 32) {
      g_theming.deferred_hwnds.push_back(hwnd);
    }
    if (g_theming.deferred_timer_id == 0) {
      g_theming.deferred_timer_id =
          g_timeout_add(60, flush_deferred_theming_cb, nullptr);
    }
    return;
  }
  {
    std::lock_guard<std::mutex> lock(g_theming.mu);
    dark = g_theming.dark_enabled;
    corners = g_theming.corners_enabled;
    border = g_theming.border_enabled;
    border_color = g_theming.border_color;
  }
  if (!dark && !corners && !border)
    return;
  const gint64 t0 = g_get_monotonic_time();
  apply_dwm_to_hwnd(hwnd, dark, false, corners, false, border, false,
                    border_color);
  perf_note_main_thread_stall(
      "win-theming",
      static_cast<double>(g_get_monotonic_time() - t0) / 1000.0);
}

void ensure_hooks_for_state() {
  bool need_hooks = false;
  HWINEVENTHOOK to_unhook_show = nullptr;
  HWINEVENTHOOK to_unhook_fg = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_theming.mu);
    need_hooks = g_theming.dark_enabled || g_theming.corners_enabled ||
                 g_theming.border_enabled;
    if (!need_hooks) {
      to_unhook_show = g_theming.show_hook;
      to_unhook_fg = g_theming.fg_hook;
      g_theming.show_hook = nullptr;
      g_theming.fg_hook = nullptr;
    } else {
      if (g_theming.show_hook == nullptr) {
        g_theming.show_hook = SetWinEventHook(
            EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr,
            on_theming_win_event, 0, 0,
            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
      }
      if (g_theming.fg_hook == nullptr) {
        g_theming.fg_hook = SetWinEventHook(
            EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
            on_theming_win_event, 0, 0,
            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
      }
    }
  }
  if (to_unhook_show != nullptr)
    UnhookWinEvent(to_unhook_show);
  if (to_unhook_fg != nullptr)
    UnhookWinEvent(to_unhook_fg);
}

void on_theming_config_changed(void* user_data) {
  (void)user_data;
  window_theming_sync_all();
}

}  // namespace

bool should_apply_dwm_theming_to_hwnd_info(const wchar_t* class_name,
                                           LONG_PTR style,
                                           LONG_PTR ex_style,
                                           bool visible,
                                           bool is_own_process) {
  if (!visible || is_own_process || class_name == nullptr ||
      class_name[0] == L'\0') {
    return false;
  }
  if ((style & WS_CHILD) != 0)
    return false;
  if ((ex_style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) != 0)
    return false;
  if ((style & WS_CAPTION) != WS_CAPTION && (style & WS_THICKFRAME) == 0)
    return false;

  // Never alter shell desktop containers, menus, tooltips, or WINOME chrome.
  if (equals_insensitive(class_name, L"#32768") ||
      equals_insensitive(class_name, L"#32769") ||
      equals_insensitive(class_name, L"Progman") ||
      equals_insensitive(class_name, L"WorkerW") ||
      equals_insensitive(class_name, L"Shell_TrayWnd") ||
      equals_insensitive(class_name, L"Shell_SecondaryTrayWnd") ||
      equals_insensitive(class_name, L"tooltips_class32") ||
      equals_insensitive(class_name, L"NotifyIconOverflowWindow") ||
      equals_insensitive(class_name, L"TopLevelWindowForOverflowXamlIsland") ||
      equals_insensitive(class_name, L"Windows.UI.Core.CoreWindow") ||
      equals_insensitive(class_name, L"EdgeUiInputTopWndClass") ||
      starts_with_insensitive(class_name, L"WINOME_") ||
      starts_with_insensitive(class_name, L"gdkSurface")) {
    return false;
  }
  return true;
}

bool resolve_window_theming_dark_mode(bool unify_dark_titlebars,
                                      const std::string& shell_theme_mode,
                                      bool system_apps_light) {
  if (!unify_dark_titlebars)
    return false;
  if (shell_theme_mode == "light")
    return false;
  if (shell_theme_mode == "auto")
    return !system_apps_light;
  return true;
}

void window_theming_sync_all(bool force_reapply) {
  const WinomeConfig& cfg = get_config();
  const bool allow_theming = !is_safe_mode();
  const bool system_apps_light =
      (cfg.shell_theme_mode == "auto") ? query_system_apps_light_theme() : false;
  const bool want_dark =
      allow_theming &&
      resolve_window_theming_dark_mode(cfg.unify_dark_titlebars,
                                       cfg.shell_theme_mode,
                                       system_apps_light);
  const bool want_corners = allow_theming && cfg.unify_rounded_corners;
  COLORREF accent_border = kDwmColorDefault;
  const bool want_border =
      allow_theming && cfg.follow_windows_accent &&
      (cfg.unify_dark_titlebars || cfg.unify_rounded_corners) &&
      query_windows_accent_colorref(&accent_border);

  bool reset_dark = false;
  bool reset_corners = false;
  bool reset_border = false;
  bool state_changed = false;
  bool has_applied_cache = false;
  {
    std::lock_guard<std::mutex> lock(g_theming.mu);
    g_theming.prev_dark_enabled = g_theming.dark_enabled;
    g_theming.prev_corners_enabled = g_theming.corners_enabled;
    g_theming.prev_border_enabled = g_theming.border_enabled;
    g_theming.prev_border_color = g_theming.border_color;
    g_theming.dark_enabled = want_dark;
    g_theming.corners_enabled = want_corners;
    g_theming.border_enabled = want_border;
    g_theming.border_color = want_border ? accent_border : kDwmColorDefault;
    reset_dark = !g_theming.dark_enabled && g_theming.prev_dark_enabled;
    reset_corners = !g_theming.corners_enabled && g_theming.prev_corners_enabled;
    reset_border = !g_theming.border_enabled && g_theming.prev_border_enabled;
    const bool border_color_changed =
        want_border && g_theming.prev_border_enabled &&
        (g_theming.border_color != g_theming.prev_border_color);
    state_changed =
        (g_theming.dark_enabled != g_theming.prev_dark_enabled) ||
        (g_theming.corners_enabled != g_theming.prev_corners_enabled) ||
        (g_theming.border_enabled != g_theming.prev_border_enabled) ||
        border_color_changed;
    if ((force_reapply || state_changed) &&
        (want_dark || want_corners || want_border)) {
      g_theming.applied_flags.clear();
    }
    has_applied_cache = !g_theming.applied_flags.empty();
  }

  ensure_hooks_for_state();

  if (!force_reapply && !state_changed && !reset_dark && !reset_corners &&
      !reset_border && has_applied_cache) {
    return;
  }

  const uint64_t gen =
      g_theming.sync_gen.fetch_add(1, std::memory_order_acq_rel) + 1;

  if (want_dark || want_corners || want_border) {
    EnumApplyParams params{want_dark, reset_dark, want_corners, reset_corners,
                           want_border, reset_border, accent_border, gen};
    // Run cross-process EnumWindows + DwmSetWindowAttribute off the GTK main
    // thread so slideshow accent-color updates never stutter Overview or panel UI.
    std::thread([params]() mutable {
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
      if (g_theming.shutting_down.load(std::memory_order_acquire) ||
          g_theming.sync_gen.load(std::memory_order_acquire) != params.sync_gen) {
        return;
      }
      EnumWindows(enum_apply_proc, reinterpret_cast<LPARAM>(&params));
    }).detach();
  } else if (reset_dark || reset_corners || reset_border) {
    std::unordered_map<HWND, uint8_t> snapshot;
    {
      std::lock_guard<std::mutex> lock(g_theming.mu);
      snapshot.swap(g_theming.applied_flags);
    }
    if (!snapshot.empty()) {
      std::thread([snapshot = std::move(snapshot), reset_dark, reset_corners,
                   reset_border, gen]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (const auto& kv : snapshot) {
          if (g_theming.shutting_down.load(std::memory_order_acquire) ||
              g_theming.sync_gen.load(std::memory_order_acquire) != gen) {
            break;
          }
          apply_dwm_to_hwnd(kv.first, false, reset_dark, false, reset_corners,
                            false, reset_border, kDwmColorDefault);
        }
      }).detach();
    }
  }
}

void window_theming_init() {
  g_theming.shutting_down.store(false, std::memory_order_release);
  add_config_listener(on_theming_config_changed, nullptr);
  window_theming_sync_all();
}

void window_theming_shutdown() {
  g_theming.shutting_down.store(true, std::memory_order_release);
  g_theming.sync_gen.fetch_add(1, std::memory_order_acq_rel);
  remove_config_listener(on_theming_config_changed, nullptr);
  HWINEVENTHOOK to_unhook_show = nullptr;
  HWINEVENTHOOK to_unhook_fg = nullptr;
  bool reset_dark = false;
  bool reset_corners = false;
  bool reset_border = false;
  guint cancel_timer = 0;
  std::unordered_map<HWND, uint8_t> snapshot;
  {
    std::lock_guard<std::mutex> lock(g_theming.mu);
    to_unhook_show = g_theming.show_hook;
    to_unhook_fg = g_theming.fg_hook;
    g_theming.show_hook = nullptr;
    g_theming.fg_hook = nullptr;
    cancel_timer = g_theming.deferred_timer_id;
    g_theming.deferred_timer_id = 0;
    g_theming.deferred_hwnds.clear();
    reset_dark = g_theming.dark_enabled;
    reset_corners = g_theming.corners_enabled;
    reset_border = g_theming.border_enabled;
    g_theming.dark_enabled = false;
    g_theming.corners_enabled = false;
    g_theming.border_enabled = false;
    g_theming.border_color = kDwmColorDefault;
    snapshot.swap(g_theming.applied_flags);
  }
  if (cancel_timer != 0)
    g_source_remove(cancel_timer);
  if (to_unhook_show != nullptr)
    UnhookWinEvent(to_unhook_show);
  if (to_unhook_fg != nullptr)
    UnhookWinEvent(to_unhook_fg);
  if (reset_dark || reset_corners || reset_border) {
    for (const auto& kv : snapshot) {
      apply_dwm_to_hwnd(kv.first, false, reset_dark, false, reset_corners,
                        false, reset_border, kDwmColorDefault);
    }
  }
}

}  // namespace winome
