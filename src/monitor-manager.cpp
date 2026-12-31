// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Multi-monitor enumeration, OS event watcher, and secondary panel host.

#include "monitor-manager.h"

#include "config.h"
#include "fullscreen-watcher.h"
#include "host-utils.h"
#include "native-taskbar.h"
#include "perf-metrics.h"
#include "shell-layer-manager.h"
#include "ui-scale.h"

#include <dwmapi.h>
#include <gdk/win32/gdkwin32.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

namespace winome {
namespace {

constexpr const wchar_t* kWatcherClass = L"WINOME_MonitorWatcher";
#ifndef WTS_SESSION_LOCK
constexpr WPARAM kWtsSessionLock = 0x7;
#else
constexpr WPARAM kWtsSessionLock = WTS_SESSION_LOCK;
#endif
#ifndef WTS_SESSION_UNLOCK
constexpr WPARAM kWtsSessionUnlock = 0x8;
#else
constexpr WPARAM kWtsSessionUnlock = WTS_SESSION_UNLOCK;
#endif
#ifndef NOTIFY_FOR_THIS_SESSION
constexpr DWORD kNotifyForThisSession = 0;
#else
constexpr DWORD kNotifyForThisSession = NOTIFY_FOR_THIS_SESSION;
#endif

struct SecondaryPanelSlot {
  HMONITOR hmonitor = nullptr;
  GtkWidget* window = nullptr;
  HWND hwnd = nullptr;
  RECT rect{};
  WorkareaAssertGuard workarea_guard{};
};

// GUID_CONSOLE_DISPLAY_STATE {6FE69556-704A-47A0-8F24-C28D936FDA47}
constexpr GUID kGuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};

struct MonitorManagerState {
  HWND primary_panel = nullptr;
  HWND watcher_hwnd = nullptr;
  MonitorRuntimeCallbacks cbs{};
  std::vector<SecondaryPanelSlot> secondary_panels;
  bool wts_registered = false;
  HMODULE wts_dll = nullptr;
  BOOL(WINAPI* wts_unreg)(HWND) = nullptr;
  HPOWERNOTIFY display_power_notify = nullptr;
  DWORD last_display_power_state = 1;  // 0=off, 1=on, 2=dimmed
  guint display_debounce_id = 0;
  guint settle_timer_id = 0;
  int settle_step = 0;
  std::vector<MonitorDescriptor> last_settled_monitors;
  bool last_settled_tablet_mode = false;
  guint workarea_idle_id = 0;
  guint wallpaper_debounce_id = 0;
  guint theme_idle_id = 0;
  std::atomic<bool> reg_watch_alive{false};
  HANDLE reg_watch_stop_event = nullptr;
  std::thread reg_watch_thread;
  guint os_primary_recover_id1 = 0;
  guint os_primary_recover_id2 = 0;
  std::wstring shell_primary_device;
  bool initialized = false;
  guint launch_watch_timer_id = 0;
  HMONITOR launch_target_mon = nullptr;
  RECT launch_target_work{};
  gint64 launch_start_ms = 0;
  gint64 launch_deadline_ms = 0;
  DWORD launch_preferred_pid = 0;
  HWND launch_initial_fg = nullptr;
  bool launch_allow_existing_fg = false;
  std::unordered_set<HWND> launch_baseline;
};

MonitorManagerState g_mm;

using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);

void query_monitor_dpi(HMONITOR hmon, UINT* out_x, UINT* out_y) {
  static bool probed = false;
  static GetDpiForMonitorFn get_dpi_fn = nullptr;
  if (!probed) {
    probed = true;
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (shcore != nullptr) {
      get_dpi_fn = reinterpret_cast<GetDpiForMonitorFn>(
          reinterpret_cast<void*>(GetProcAddress(shcore, "GetDpiForMonitor")));
    }
  }
  UINT dx = 96;
  UINT dy = 96;
  if (get_dpi_fn != nullptr && get_dpi_fn(hmon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy) == S_OK) {
    *out_x = dx;
    *out_y = dy;
  } else {
    *out_x = 96;
    *out_y = 96;
  }
}

double query_monitor_refresh_hz(const wchar_t* device_name) {
  if (device_name == nullptr || device_name[0] == L'\0')
    return 60.0;

  // Prefer exact rational refresh rate (e.g. 59.94, 119.98, 143.98, 239.96 Hz)
  // from Windows CCD DisplayConfig when available.
  UINT32 path_count = 0;
  UINT32 mode_count = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count,
                                  &mode_count) == ERROR_SUCCESS &&
      path_count > 0) {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(),
                           &mode_count, modes.data(), nullptr) == ERROR_SUCCESS) {
      for (UINT32 i = 0; i < path_count; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name{};
        src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src_name.header.size = sizeof(src_name);
        src_name.header.adapterId = paths[i].sourceInfo.adapterId;
        src_name.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src_name.header) == ERROR_SUCCESS &&
            _wcsicmp(src_name.viewGdiDeviceName, device_name) == 0) {
          const auto& rr = paths[i].targetInfo.refreshRate;
          if (rr.Denominator > 0 && rr.Numerator > 0) {
            const double hz =
                static_cast<double>(rr.Numerator) / static_cast<double>(rr.Denominator);
            if (std::isfinite(hz) && hz >= 24.0 && hz <= 1000.0)
              return hz;
          }
        }
      }
    }
  }

  // Fallback to GDI DEVMODE integer frequency.
  DEVMODEW dm{};
  dm.dmSize = sizeof(dm);
  if (EnumDisplaySettingsExW(device_name, ENUM_CURRENT_SETTINGS, &dm, 0) &&
      (dm.dmFields & DM_DISPLAYFREQUENCY) != 0 &&
      dm.dmDisplayFrequency >= 24 && dm.dmDisplayFrequency <= 1000) {
    return static_cast<double>(dm.dmDisplayFrequency);
  }
  return 60.0;
}

BOOL CALLBACK enum_monitors_proc(HMONITOR hmon,
                                 HDC G_GNUC_UNUSED hdc,
                                 LPRECT G_GNUC_UNUSED lprc,
                                 LPARAM lp) {
  auto* list = reinterpret_cast<std::vector<MonitorDescriptor>*>(lp);
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(hmon, &mi))
    return TRUE;

  MonitorDescriptor d;
  d.hmonitor = hmon;
  d.monitor_rect = mi.rcMonitor;
  d.work_rect = mi.rcWork;
  d.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
  d.device_name = mi.szDevice;
  d.refresh_hz = query_monitor_refresh_hz(mi.szDevice);
  query_monitor_dpi(hmon, &d.dpi_x, &d.dpi_y);
  list->push_back(std::move(d));
  return TRUE;
}

int resolved_panel_height() {
  if (g_mm.cbs.panel_height != nullptr)
    return std::max(24, g_mm.cbs.panel_height());
  return 32;
}

int resolved_physical_panel_height(HMONITOR mon, const RECT& mon_rect) {
  const int logical_h = resolved_panel_height();
  const MonitorUiScale s = ui_scale_for_monitor(mon);
  const int scaled = compute_fractional_panel_height_px(logical_h, s);
  return clamp_panel_height_for_monitor(mon_rect, scaled, 32);
}

bool is_monitor_panel_hidden(HMONITOR mon) {
  return mon != nullptr &&
         g_mm.cbs.is_panel_hidden_for_monitor != nullptr &&
         g_mm.cbs.is_panel_hidden_for_monitor(mon);
}

bool is_monitor_bg_fullscreen(HMONITOR mon) {
  return mon != nullptr &&
         g_mm.cbs.has_background_fullscreen_for_monitor != nullptr &&
         g_mm.cbs.has_background_fullscreen_for_monitor(mon);
}

void on_secondary_window_destroyed(GtkWidget* widget,
                                   gpointer G_GNUC_UNUSED user_data) {
  for (auto& slot : g_mm.secondary_panels) {
    if (slot.window == widget) {
      HWND hwnd = slot.hwnd;
      slot.window = nullptr;
      slot.hwnd = nullptr;
      if (hwnd != nullptr && g_mm.cbs.unregister_panel != nullptr)
        g_mm.cbs.unregister_panel(hwnd);
      break;
    }
  }
}

void restore_secondary_monitor_workarea(const RECT& mon_rect,
                                        bool broadcast_change = false) {
  if (mon_rect.right <= mon_rect.left || mon_rect.bottom <= mon_rect.top)
    return;
  RECT restore = mon_rect;
  // Pass fWinIni = 0 during runtime (display change / OS primary migration):
  // SPIF_SENDCHANGE broadcasts WM_SETTINGCHANGE synchronously on the GTK main
  // thread to every top-level window, stalling for ~10-11s when Explorer is
  // mid-display-change and triggering Shell_TrayWnd workarea ping-pong.
  // Only broadcast SPIF_SENDCHANGE when restoring the desktop on shell exit.
  SystemParametersInfoW(SPI_SETWORKAREA, 0, &restore,
                        broadcast_change ? SPIF_SENDCHANGE : 0);
}

bool has_visible_secondary_taskbar_on_monitor(HMONITOR hmon) {
  if (hmon == nullptr)
    return false;
  HWND sec = nullptr;
  while ((sec = FindWindowExW(nullptr, sec, L"Shell_SecondaryTrayWnd",
                              nullptr)) != nullptr) {
    if (GetWindowTextLengthW(sec) == 0 && IsWindowVisible(sec) != FALSE &&
        MonitorFromWindow(sec, MONITOR_DEFAULTTONULL) == hmon) {
      return true;
    }
  }
  return false;
}

void apply_secondary_monitor_workarea(SecondaryPanelSlot* slot,
                                      HMONITOR hmon,
                                      const RECT& mon_rect,
                                      int panel_h,
                                      int* out_retry_delay_ms = nullptr) {
  auto record_retry = [&](int delay_ms) {
    if (out_retry_delay_ms == nullptr || delay_ms <= 0)
      return;
    if (*out_retry_delay_ms <= 0 || delay_ms < *out_retry_delay_ms)
      *out_retry_delay_ms = delay_ms;
  };
  if (hmon == nullptr || panel_h <= 0 ||
      mon_rect.right <= mon_rect.left || mon_rect.bottom <= mon_rect.top) {
    return;
  }
  if (is_monitor_panel_hidden(hmon))
    return;
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(hmon, &mi) || (mi.dwFlags & MONITORINFOF_PRIMARY) != 0)
    return;
  const RECT mrc = mi.rcMonitor;
  const int phys_h = resolved_physical_panel_height(hmon, mrc);
  if (phys_h <= 0)
    return;
  const bool preserve_external_edges =
      (slot != nullptr
           ? slot->workarea_guard.should_preserve_external_edges(
                 NativeTaskbar::is_cloak_fallback_active())
           : NativeTaskbar::is_cloak_fallback_active()) ||
      has_visible_secondary_taskbar_on_monitor(hmon);
  RECT want = compute_desired_secondary_workarea_rect(
      mrc, mi.rcWork, phys_h, preserve_external_edges);
  const int64_t now_ms = g_get_monotonic_time() / 1000;
  // O(1) fast path: when workarea already matches, never enumerate desktop
  // windows for DWM background-fullscreen checks. Still run the rate-limited
  // window refit pass (matching primary monitor's SkipUnchanged behavior) so
  // snapped, restored, or newly uncloaked windows on secondary monitors never
  // stay trapped under the top bar.
  if (WorkareaAssertGuard::rects_equal(mi.rcWork, want)) {
    if (slot != nullptr) {
      slot->workarea_guard.evaluate(now_ms, want, mi.rcWork, true, false, false,
                                    false);
    }
    if (g_mm.cbs.refit_windows_for_monitor != nullptr)
      g_mm.cbs.refit_windows_for_monitor(hmon, nullptr);
    return;
  }
  if (NativeTaskbar::is_rehide_contending()) {
    record_retry(static_cast<int>(TaskbarRehideTracker::kWorkareaSettleCooldownMs));
    return;
  }
  const bool bg_fs = is_monitor_bg_fullscreen(hmon);
  if (bg_fs)
    return;
  if (slot != nullptr) {
    const WorkareaAssertAction act = slot->workarea_guard.evaluate(
        now_ms, want, mi.rcWork, true, false, false, bg_fs);
    if (act != WorkareaAssertAction::Apply) {
      if (act == WorkareaAssertAction::DeferBackoff ||
          act == WorkareaAssertAction::DeferCooldown) {
        const int defer_ms = slot->workarea_guard.remaining_defer_ms(now_ms);
        g_print("[workarea-sec] defer: %s %dms current=(%ld,%ld,%ld,%ld) want=(%ld,%ld,%ld,%ld)\n",
                act == WorkareaAssertAction::DeferBackoff ? "backoff" : "cooldown",
                defer_ms, mi.rcWork.left, mi.rcWork.top, mi.rcWork.right,
                mi.rcWork.bottom, want.left, want.top, want.right, want.bottom);
        record_retry(defer_ms);
      }
      return;
    }
  }
  const RECT old_work = mi.rcWork;
  if (SystemParametersInfoW(SPI_SETWORKAREA, 0, &want, 0)) {
    g_print("[workarea-sec] applied (%ld,%ld,%ld,%ld) prev=(%ld,%ld,%ld,%ld) h=%d\n",
            want.left, want.top, want.right, want.bottom,
            old_work.left, old_work.top, old_work.right, old_work.bottom,
            phys_h);
    if (g_mm.cbs.refit_windows_for_monitor != nullptr)
      g_mm.cbs.refit_windows_for_monitor(hmon, &old_work);
  }
}

void destroy_secondary_slot(SecondaryPanelSlot* slot,
                            bool broadcast_change = false) {
  if (slot == nullptr)
    return;
  HWND hwnd = slot->hwnd;
  GtkWidget* win = slot->window;
  const RECT old_rect = slot->rect;
  slot->window = nullptr;
  slot->hwnd = nullptr;
  if (hwnd != nullptr) {
    ShellLayerManager::instance().unregister_window(hwnd);
    if (g_mm.cbs.unregister_panel != nullptr)
      g_mm.cbs.unregister_panel(hwnd);
  }
  if (win != nullptr)
    gtk_window_destroy(GTK_WINDOW(win));
  restore_secondary_monitor_workarea(old_rect, broadcast_change);
}

void destroy_all_secondary_panels(bool broadcast_change = false) {
  for (auto& slot : g_mm.secondary_panels)
    destroy_secondary_slot(&slot, broadcast_change);
  g_mm.secondary_panels.clear();
}

void position_panel_hwnd(HWND hwnd, const RECT& mon_rect, int height,
                         bool top_band, bool show_window = true) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  const int w = mon_rect.right - mon_rect.left;
  if (w <= 0 || height <= 0)
    return;

  if (top_band) {
    const RECT panel_rc{mon_rect.left, mon_rect.top, mon_rect.left + w,
                        mon_rect.top + height};
    HMONITOR mon = MonitorFromRect(&mon_rect, MONITOR_DEFAULTTONEAREST);
    ShellLayerManager::instance().place_and_commit(
        hwnd, ShellLayerBand::L4b_PanelHost, mon, &panel_rc, show_window,
        /*activate=*/false);
  } else {
    ShellLayerManager::instance().unregister_window(hwnd);
    const UINT flags = SWP_NOACTIVATE | (show_window ? SWP_SHOWWINDOW : 0u);
    SetWindowPos(hwnd, HWND_NOTOPMOST, mon_rect.left, mon_rect.top, w, height,
                 flags);
  }

  LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  LONG_PTR want = (ex & ~WS_EX_APPWINDOW) | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
  if (want != ex)
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, want);
}

void on_secondary_realize(GtkWidget* widget, gpointer user_data) {
  auto* target_rect = static_cast<RECT*>(user_data);
  GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(widget));
  if (surface == nullptr)
    return;
  HWND hwnd = static_cast<HWND>(gdk_win32_surface_get_handle(surface));
  if (hwnd == nullptr)
    return;

  SecondaryPanelSlot* matched_slot = nullptr;
  HMONITOR slot_mon = nullptr;
  for (auto& slot : g_mm.secondary_panels) {
    if (slot.window == widget) {
      slot.hwnd = hwnd;
      slot_mon = slot.hmonitor;
      matched_slot = &slot;
      break;
    }
  }
  if (slot_mon == nullptr)
    slot_mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);

  if (GtkWidget* sbin = static_cast<GtkWidget*>(
          g_object_get_data(G_OBJECT(widget), "panel-scale-bin"))) {
    winome_ui_scale_bin_sync_for_monitor(sbin, slot_mon);
  }
  const int panel_h = resolved_physical_panel_height(slot_mon, *target_rect);
  position_panel_hwnd(hwnd, *target_rect, panel_h, true,
                      !is_monitor_panel_hidden(slot_mon));
  apply_secondary_monitor_workarea(matched_slot, slot_mon, *target_rect, panel_h);
  if (g_mm.cbs.pin_window != nullptr)
    g_mm.cbs.pin_window(hwnd);
  if (g_mm.cbs.register_panel != nullptr)
    g_mm.cbs.register_panel(hwnd);
}

gboolean idle_handle_wallpaper_change(gpointer G_GNUC_UNUSED data) {
  g_mm.wallpaper_debounce_id = 0;
  if (!g_mm.initialized)
    return G_SOURCE_REMOVE;
  if (perf_is_shell_animating()) {
    g_mm.wallpaper_debounce_id =
        g_timeout_add(120, idle_handle_wallpaper_change, nullptr);
    return G_SOURCE_REMOVE;
  }
  if (g_mm.cbs.on_wallpaper_changed != nullptr)
    g_mm.cbs.on_wallpaper_changed();
  return G_SOURCE_REMOVE;
}

void schedule_coalesced_wallpaper_change(guint delay_ms = 0) {
  if (!g_mm.initialized)
    return;
  if (g_mm.wallpaper_debounce_id != 0)
    g_source_remove(g_mm.wallpaper_debounce_id);
  if (delay_ms > 0) {
    g_mm.wallpaper_debounce_id =
        g_timeout_add(delay_ms, idle_handle_wallpaper_change, nullptr);
  } else {
    g_mm.wallpaper_debounce_id =
        g_idle_add(idle_handle_wallpaper_change, nullptr);
  }
}

gboolean idle_reg_watch_notify(gpointer G_GNUC_UNUSED data) {
  schedule_coalesced_wallpaper_change(120);
  return G_SOURCE_REMOVE;
}

gboolean idle_handle_theme_change(gpointer G_GNUC_UNUSED data);

gboolean idle_reg_theme_notify(gpointer G_GNUC_UNUSED data) {
  if (!g_mm.initialized)
    return G_SOURCE_REMOVE;
  if (g_mm.theme_idle_id != 0)
    g_source_remove(g_mm.theme_idle_id);
  g_mm.theme_idle_id = g_timeout_add(120, idle_handle_theme_change, nullptr);
  return G_SOURCE_REMOVE;
}

void wallpaper_registry_watcher_main() {
  constexpr int kNumKeys = 6;
  constexpr const wchar_t* kKeys[kNumKeys] = {
      L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\VirtualDesktops",
      L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers",
      L"Control Panel\\Desktop",
      L"Control Panel\\Colors",
      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
      L"Software\\Microsoft\\Windows\\DWM",
  };
  constexpr BOOL kSubtree[kNumKeys] = {TRUE, FALSE, FALSE, FALSE, FALSE, FALSE};
  constexpr bool kIsThemeKey[kNumKeys] = {false, false, false, false, true, true};

  HKEY hkeys[kNumKeys] = {};
  HANDLE events[kNumKeys + 1] = {};
  events[0] = g_mm.reg_watch_stop_event;
  std::vector<HANDLE> wait_handles;
  int key_idx_for_wait[kNumKeys + 2] = {};
  for (int i = 0; i < kNumKeys + 2; ++i)
    key_idx_for_wait[i] = -1;

  wait_handles.push_back(g_mm.reg_watch_stop_event);
  for (int i = 0; i < kNumKeys; ++i) {
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kKeys[i], 0, KEY_NOTIFY, &hkeys[i]) ==
        ERROR_SUCCESS) {
      events[i + 1] = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      if (events[i + 1] != nullptr) {
        if (RegNotifyChangeKeyValue(
                hkeys[i], kSubtree[i],
                REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
                events[i + 1], TRUE) == ERROR_SUCCESS) {
          key_idx_for_wait[wait_handles.size()] = i;
          wait_handles.push_back(events[i + 1]);
        }
      }
    }
  }

  // Also watch %APPDATA%\Microsoft\Windows\Themes (where Windows Slideshow and
  // Spotlight rewrite TranscodedWallpaper without always updating registry keys).
  HANDLE themes_dir_notify = INVALID_HANDLE_VALUE;
  DWORD themes_wait_idx = 0;
  std::wstring themes_dir;
  wchar_t appdata[MAX_PATH] = {};
  const DWORD appdata_len =
      GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
  if (appdata_len > 0 && appdata_len < MAX_PATH - 32) {
    themes_dir = std::wstring(appdata) + L"\\Microsoft\\Windows\\Themes";
    themes_dir_notify = FindFirstChangeNotificationW(
        themes_dir.c_str(), TRUE,
        FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE |
            FILE_NOTIFY_CHANGE_FILE_NAME);
    if (themes_dir_notify != INVALID_HANDLE_VALUE) {
      themes_wait_idx = static_cast<DWORD>(wait_handles.size());
      wait_handles.push_back(themes_dir_notify);
    }
  }

  if (wait_handles.size() > 1) {
    while (g_mm.reg_watch_alive.load(std::memory_order_acquire)) {
      DWORD wr = WaitForMultipleObjects(
          static_cast<DWORD>(wait_handles.size()), wait_handles.data(), FALSE,
          INFINITE);
      if (wr == WAIT_OBJECT_0 || wr == WAIT_FAILED ||
          !g_mm.reg_watch_alive.load(std::memory_order_acquire)) {
        break;
      }
      const DWORD idx = wr - WAIT_OBJECT_0;
      if (themes_dir_notify != INVALID_HANDLE_VALUE && idx == themes_wait_idx) {
        if (!FindNextChangeNotification(themes_dir_notify)) {
          FindCloseChangeNotification(themes_dir_notify);
          themes_dir_notify = INVALID_HANDLE_VALUE;
          // Attempt to reopen the Themes directory watch once; if it fails
          // (e.g. Explorer restart / suspend), drop only the directory watch
          // handle instead of killing the entire registry watcher thread.
          if (!themes_dir.empty()) {
            themes_dir_notify = FindFirstChangeNotificationW(
                themes_dir.c_str(), TRUE,
                FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE |
                    FILE_NOTIFY_CHANGE_FILE_NAME);
          }
          if (themes_dir_notify != INVALID_HANDLE_VALUE) {
            wait_handles[themes_wait_idx] = themes_dir_notify;
          } else {
            wait_handles.erase(wait_handles.begin() + themes_wait_idx);
            themes_wait_idx = 0;
          }
        }
        g_idle_add(idle_reg_watch_notify, nullptr);
      } else if (idx >= 1 && idx < wait_handles.size()) {
        const int ki = key_idx_for_wait[idx];
        if (ki >= 0 && ki < kNumKeys && events[ki + 1] != nullptr) {
          ResetEvent(events[ki + 1]);
          RegNotifyChangeKeyValue(
              hkeys[ki], kSubtree[ki],
              REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
              events[ki + 1], TRUE);
        }
        if (ki >= 0 && ki < kNumKeys && kIsThemeKey[ki])
          g_idle_add(idle_reg_theme_notify, nullptr);
        else
          g_idle_add(idle_reg_watch_notify, nullptr);
      }
    }
  }

  if (themes_dir_notify != INVALID_HANDLE_VALUE)
    FindCloseChangeNotification(themes_dir_notify);

  for (int i = 0; i < kNumKeys; ++i) {
    if (events[i + 1] != nullptr)
      CloseHandle(events[i + 1]);
    if (hkeys[i] != nullptr)
      RegCloseKey(hkeys[i]);
  }
}

gboolean idle_handle_theme_change(gpointer G_GNUC_UNUSED data) {
  g_mm.theme_idle_id = 0;
  if (!g_mm.initialized)
    return G_SOURCE_REMOVE;
  if (perf_is_shell_animating()) {
    g_mm.theme_idle_id = g_timeout_add(120, idle_handle_theme_change, nullptr);
    return G_SOURCE_REMOVE;
  }
  if (g_mm.cbs.on_theme_changed != nullptr)
    g_mm.cbs.on_theme_changed();
  return G_SOURCE_REMOVE;
}

gboolean idle_handle_workarea_change(gpointer G_GNUC_UNUSED data) {
  g_mm.workarea_idle_id = 0;
  if (g_mm.cbs.on_workarea_changed != nullptr)
    g_mm.cbs.on_workarea_changed();
  return G_SOURCE_REMOVE;
}

gboolean idle_handle_session_lock(gpointer data) {
  bool locked = reinterpret_cast<gintptr>(data) != 0;
  if (g_mm.cbs.on_session_lock_changed != nullptr)
    g_mm.cbs.on_session_lock_changed(locked);
  if (!locked)
    monitor_manager_sync();
  return G_SOURCE_REMOVE;
}

std::mutex g_mon_cache_mu;
std::vector<MonitorDescriptor> g_mon_cache;
gint64 g_mon_cache_ts_us = 0;
std::atomic<uint64_t> g_topology_gen{1};
std::atomic<int64_t> g_last_topology_change_us{0};

void invalidate_monitor_cache() {
  std::lock_guard<std::mutex> lock(g_mon_cache_mu);
  g_mon_cache_ts_us = 0;
}

void hide_disconnected_secondary_panels_now(
    const std::vector<MonitorDescriptor>& live) {
  std::vector<HMONITOR> live_h;
  live_h.reserve(live.size());
  for (const auto& m : live)
    live_h.push_back(m.hmonitor);
  HMONITOR os_pri = live.empty() ? nullptr : live.front().hmonitor;
  for (auto& slot : g_mm.secondary_panels) {
    bool still_secondary = false;
    if (slot.hmonitor != nullptr && slot.hmonitor != os_pri) {
      for (size_t i = 1; i < live.size(); ++i) {
        if (live[i].hmonitor == slot.hmonitor) {
          still_secondary = true;
          break;
        }
      }
    }
    if (!still_secondary && slot.hwnd != nullptr && IsWindow(slot.hwnd)) {
      BOOL cloak = TRUE;
      DwmSetWindowAttribute(slot.hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
      ShowWindow(slot.hwnd, SW_HIDE);
    }
  }
  if (g_mm.cbs.on_topology_pre_hide_disconnected != nullptr)
    g_mm.cbs.on_topology_pre_hide_disconnected(live_h);
}

gboolean topology_settle_tick_cb(gpointer G_GNUC_UNUSED data) {
  g_mm.settle_timer_id = 0;
  if (!g_mm.initialized)
    return G_SOURCE_REMOVE;

  invalidate_monitor_cache();
  const bool tablet_changed = ui_scale_refresh_tablet_mode();
  const bool cur_tablet = ui_scale_is_tablet_mode();
  const std::vector<MonitorDescriptor> cur_mons = enumerate_monitors();
  const bool converged = monitor_topology_converged(
      g_mm.last_settled_monitors, cur_mons, g_mm.last_settled_tablet_mode,
      cur_tablet);
  const bool bins_changed = ui_scale_sync_all_live_bins();

  if (!converged || tablet_changed || bins_changed) {
    g_topology_gen.fetch_add(1, std::memory_order_acq_rel);
    g_mm.last_settled_monitors = cur_mons;
    g_mm.last_settled_tablet_mode = cur_tablet;
    monitor_manager_sync();
    if (!converged && g_mm.cbs.on_wallpaper_changed != nullptr)
      g_mm.cbs.on_wallpaper_changed();
    if (g_mm.settle_step < 3) {
      ++g_mm.settle_step;
      g_mm.settle_timer_id = g_timeout_add(400, topology_settle_tick_cb, nullptr);
      return G_SOURCE_REMOVE;
    }
  } else if (g_mm.settle_step < 2) {
    ++g_mm.settle_step;
    g_mm.settle_timer_id = g_timeout_add(450, topology_settle_tick_cb, nullptr);
    return G_SOURCE_REMOVE;
  }

  if (!cur_mons.empty()) {
    const auto& pri = cur_mons.front();
    g_print("[mon] topology converged (mons=%zu primary=%ldx%ld@%uDPI tablet=%d)\n",
            cur_mons.size(), pri.monitor_rect.right - pri.monitor_rect.left,
            pri.monitor_rect.bottom - pri.monitor_rect.top, pri.dpi_y,
            cur_tablet ? 1 : 0);
  }
  g_mm.settle_step = 0;
  return G_SOURCE_REMOVE;
}

gboolean debounce_display_change(gpointer G_GNUC_UNUSED data) {
  g_mm.display_debounce_id = 0;
  if (!g_mm.initialized)
    return G_SOURCE_REMOVE;
  invalidate_monitor_cache();
  ui_scale_refresh_tablet_mode();
  monitor_manager_sync();
  g_mm.last_settled_monitors = enumerate_monitors();
  g_mm.last_settled_tablet_mode = ui_scale_is_tablet_mode();
  if (g_mm.cbs.on_wallpaper_changed != nullptr)
    g_mm.cbs.on_wallpaper_changed();
  if (g_mm.settle_timer_id != 0) {
    g_source_remove(g_mm.settle_timer_id);
    g_mm.settle_timer_id = 0;
  }
  g_mm.settle_step = 1;
  g_mm.settle_timer_id = g_timeout_add(320, topology_settle_tick_cb, nullptr);
  return G_SOURCE_REMOVE;
}

void trigger_topology_transition() {
  if (!g_mm.initialized)
    return;
  g_topology_gen.fetch_add(1, std::memory_order_acq_rel);
  g_last_topology_change_us.store(g_get_monotonic_time(),
                                  std::memory_order_release);
  invalidate_monitor_cache();
  ui_scale_refresh_tablet_mode();
  const std::vector<MonitorDescriptor> live = enumerate_monitors();
  hide_disconnected_secondary_panels_now(live);
  if (g_mm.settle_timer_id != 0) {
    g_source_remove(g_mm.settle_timer_id);
    g_mm.settle_timer_id = 0;
  }
  g_mm.settle_step = 0;
  if (g_mm.display_debounce_id != 0)
    g_source_remove(g_mm.display_debounce_id);
  g_mm.display_debounce_id =
      g_timeout_add(120, debounce_display_change, nullptr);
}

LRESULT CALLBACK watcher_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
      trigger_topology_transition();
      return 0;

    case WM_SETTINGCHANGE: {
      const wchar_t* area = reinterpret_cast<const wchar_t*>(lParam);
      const bool is_wallpaper =
          (wParam == SPI_SETDESKWALLPAPER) ||
          (wParam == SPI_SETDESKPATTERN) ||
          (area != nullptr &&
           (_wcsicmp(area, L"Control Panel\\Desktop") == 0 ||
            _wcsicmp(area,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers") == 0 ||
            _wcsicmp(area, L"VirtualDesktops") == 0));
      if (is_wallpaper) {
        schedule_coalesced_wallpaper_change();
      } else if (wParam == SPI_SETWORKAREA) {
        invalidate_monitor_cache();
        // Coalesce bursts of Explorer SPI_SETWORKAREA resets (toasts, hourly
        // tray wakes, post-wake resets) until Explorer settles instead of
        // immediately ping-ponging DWM MPO surfaces on every message.
        if (g_mm.workarea_idle_id != 0)
          g_source_remove(g_mm.workarea_idle_id);
        const int raw_delay = (g_mm.cbs.workarea_coalesce_delay_ms != nullptr)
                                  ? g_mm.cbs.workarea_coalesce_delay_ms()
                                  : 900;
        const guint delay_ms = static_cast<guint>(std::max(100, raw_delay));
        g_mm.workarea_idle_id =
            g_timeout_add(delay_ms, idle_handle_workarea_change, nullptr);
      } else if (wParam == 0x009Fu /* SPI_SETLOGICALDPIOVERRIDE */) {
        monitor_manager_notify_dpi_changed();
      } else if (area != nullptr &&
                 (_wcsicmp(area, L"ConvertibleSlateMode") == 0 ||
                  _wcsicmp(area, L"UserInteractionMode") == 0)) {
        if (ui_scale_refresh_tablet_mode()) {
          trigger_topology_transition();
        }
      } else if (area != nullptr &&
                 (_wcsicmp(area, L"ImmersiveColorSet") == 0 ||
                  _wcsicmp(area, L"WindowsThemeElement") == 0 ||
                  _wcsicmp(area, L"Environment") == 0)) {
        // Coalesce bursty ImmersiveColorSet / WindowsThemeElement broadcasts
        // during wallpaper changes with the same 180ms timer as registry
        // notifications so theme sync never runs 4-6x back-to-back on the UI thread.
        if (g_mm.theme_idle_id != 0)
          g_source_remove(g_mm.theme_idle_id);
        g_mm.theme_idle_id =
            g_timeout_add(180, idle_handle_theme_change, nullptr);
      }
      return 0;
    }

    case WM_POWERBROADCAST:
      if (wParam == PBT_APMRESUMESUSPEND || wParam == PBT_APMRESUMEAUTOMATIC) {
        if (g_mm.cbs.on_power_resume_or_unlock != nullptr)
          g_mm.cbs.on_power_resume_or_unlock();
      } else if (wParam == PBT_POWERSETTINGCHANGE && lParam != 0) {
        const auto* ps = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
        if (IsEqualGUID(ps->PowerSetting, kGuidConsoleDisplayState) &&
            ps->DataLength >= sizeof(DWORD)) {
          DWORD state = 1;
          std::memcpy(&state, ps->Data, sizeof(DWORD));
          if (state == 1 && g_mm.last_display_power_state != 1 &&
              g_mm.cbs.on_power_resume_or_unlock != nullptr) {
            g_mm.cbs.on_power_resume_or_unlock();
          }
          g_mm.last_display_power_state = state;
        }
      }
      return TRUE;

    case WM_WTSSESSION_CHANGE:
      if (wParam == kWtsSessionLock) {
        g_idle_add(idle_handle_session_lock, reinterpret_cast<gpointer>(static_cast<gintptr>(1)));
      } else if (wParam == kWtsSessionUnlock) {
        if (g_mm.cbs.on_power_resume_or_unlock != nullptr)
          g_mm.cbs.on_power_resume_or_unlock();
        g_idle_add(idle_handle_session_lock, reinterpret_cast<gpointer>(static_cast<gintptr>(0)));
      }
      return 0;

    default:
      return DefWindowProcW(hwnd, msg, wParam, lParam);
  }
}

void on_monitor_config_changed(void* data G_GNUC_UNUSED) {
  const WinomeConfig& cfg = get_config();
  static bool initialized = false;
  static bool last_panels = false;
  static std::string last_ws_mode;
  static bool last_sync_primary = false;
  if (initialized &&
      cfg.multi_monitor_panels == last_panels &&
      cfg.multi_monitor_workspace_mode == last_ws_mode &&
      cfg.sync_windows_primary_display == last_sync_primary) {
    return;
  }
  initialized = true;
  last_panels = cfg.multi_monitor_panels;
  last_ws_mode = cfg.multi_monitor_workspace_mode;
  last_sync_primary = cfg.sync_windows_primary_display;
  monitor_manager_sync();
}

}  // namespace

std::vector<MonitorDescriptor> enumerate_monitors() {
  const gint64 now = g_get_monotonic_time();
  {
    std::lock_guard<std::mutex> lock(g_mon_cache_mu);
    if (g_mon_cache_ts_us > 0 && (now - g_mon_cache_ts_us) < 2000000 &&
        !g_mon_cache.empty()) {
      return g_mon_cache;
    }
  }
  std::vector<MonitorDescriptor> monitors;
  EnumDisplayMonitors(nullptr, nullptr, enum_monitors_proc,
                      reinterpret_cast<LPARAM>(&monitors));
  std::stable_sort(monitors.begin(), monitors.end(),
                   [](const MonitorDescriptor& a, const MonitorDescriptor& b) {
                     return a.is_primary && !b.is_primary;
                   });
  {
    std::lock_guard<std::mutex> lock(g_mon_cache_mu);
    g_mon_cache = monitors;
    g_mon_cache_ts_us = now;
  }
  return monitors;
}

RECT compute_panel_work_area(const RECT& monitor_rect, int panel_height) {
  RECT work = monitor_rect;
  if (panel_height > 0 && monitor_rect.bottom > monitor_rect.top) {
    LONG clamped = std::min<LONG>(panel_height, monitor_rect.bottom - monitor_rect.top);
    work.top += clamped;
  }
  return work;
}

bool same_monitor_topology(const std::vector<MonitorDescriptor>& a,
                           const std::vector<MonitorDescriptor>& b) {
  if (a.size() != b.size())
    return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].is_primary != b[i].is_primary ||
        a[i].dpi_x != b[i].dpi_x || a[i].dpi_y != b[i].dpi_y ||
        std::fabs(a[i].refresh_hz - b[i].refresh_hz) > 0.25 ||
        std::memcmp(&a[i].monitor_rect, &b[i].monitor_rect, sizeof(RECT)) != 0) {
      return false;
    }
  }
  return true;
}

uint64_t monitor_manager_topology_generation() {
  return g_topology_gen.load(std::memory_order_acquire);
}

int64_t monitor_manager_last_topology_change_us() {
  return g_last_topology_change_us.load(std::memory_order_acquire);
}

void monitor_manager_notify_dpi_changed() {
  if (!g_mm.initialized)
    return;
  g_idle_add(
      +[](gpointer G_GNUC_UNUSED) -> gboolean {
        if (!g_mm.initialized)
          return G_SOURCE_REMOVE;
        invalidate_monitor_cache();
        const bool tablet_changed = ui_scale_refresh_tablet_mode();
        const bool cur_tablet = ui_scale_is_tablet_mode();
        const std::vector<MonitorDescriptor> cur_mons = enumerate_monitors();
        const bool topology_same =
            !g_mm.last_settled_monitors.empty() &&
            monitor_topology_converged(g_mm.last_settled_monitors, cur_mons,
                                       g_mm.last_settled_tablet_mode,
                                       cur_tablet);
        if (!topology_same || tablet_changed) {
          trigger_topology_transition();
        } else {
          // A single window crossing monitors (e.g. initial placement of a
          // secondary Overview or panel) fires WM_DPICHANGED without any
          // global display DPI change; sync scale bins without triggering a
          // 3-pass global topology rebuild.
          ui_scale_sync_all_live_bins();
        }
        return G_SOURCE_REMOVE;
      },
      nullptr);
}

double monitor_manager_refresh_rate_hz(HMONITOR mon) {
  const auto monitors = enumerate_monitors();
  if (mon != nullptr) {
    for (const auto& m : monitors) {
      if (m.hmonitor == mon && std::isfinite(m.refresh_hz) &&
          m.refresh_hz >= 24.0 && m.refresh_hz <= 1000.0) {
        return m.refresh_hz;
      }
    }
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi))
      return query_monitor_refresh_hz(mi.szDevice);
  }
  if (!monitors.empty() && std::isfinite(monitors.front().refresh_hz) &&
      monitors.front().refresh_hz >= 24.0 && monitors.front().refresh_hz <= 1000.0) {
    return monitors.front().refresh_hz;
  }
  return 60.0;
}

HMONITOR monitor_manager_os_primary_monitor() {
  const auto monitors = enumerate_monitors();
  if (!monitors.empty())
    return monitors.front().hmonitor;
  if (g_mm.primary_panel != nullptr && IsWindow(g_mm.primary_panel)) {
    HMONITOR mon = MonitorFromWindow(g_mm.primary_panel, MONITOR_DEFAULTTOPRIMARY);
    if (mon != nullptr)
      return mon;
  }
  return MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
}

HMONITOR monitor_manager_primary_monitor() {
  if (!g_mm.shell_primary_device.empty()) {
    const auto monitors = enumerate_monitors();
    for (const auto& m : monitors) {
      if (!m.device_name.empty() &&
          _wcsicmp(m.device_name.c_str(), g_mm.shell_primary_device.c_str()) == 0) {
        return m.hmonitor;
      }
    }
    g_mm.shell_primary_device.clear();
  }
  return monitor_manager_os_primary_monitor();
}

bool monitor_manager_is_shell_primary(HMONITOR mon) {
  return mon != nullptr && mon == monitor_manager_primary_monitor();
}

namespace {

bool sync_windows_os_primary_display(const std::wstring& target_device) {
  if (target_device.empty())
    return false;

  std::vector<DisplayPositionSpec> specs;
  std::vector<DEVMODEW> modes;
  DISPLAY_DEVICEW dd{};
  dd.cb = sizeof(dd);
  for (DWORD idx = 0; EnumDisplayDevicesW(nullptr, idx, &dd, 0); ++idx) {
    const DWORD flags = dd.StateFlags;
    if ((flags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0 &&
        (flags & DISPLAY_DEVICE_MIRRORING_DRIVER) == 0) {
      DEVMODEW dm{};
      dm.dmSize = sizeof(dm);
      if (EnumDisplaySettingsExW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm, 0)) {
        DisplayPositionSpec sp{};
        sp.device_name = dd.DeviceName;
        sp.x = dm.dmPosition.x;
        sp.y = dm.dmPosition.y;
        sp.width = static_cast<LONG>(dm.dmPelsWidth);
        sp.height = static_cast<LONG>(dm.dmPelsHeight);
        sp.is_primary = (flags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
        specs.push_back(std::move(sp));
        modes.push_back(dm);
      }
    }
    dd = {};
    dd.cb = sizeof(dd);
  }

  if (specs.size() <= 1 ||
      !compute_os_primary_display_positions(&specs, target_device)) {
    return false;
  }

  for (size_t i = 0; i < specs.size(); ++i) {
    DEVMODEW dm = modes[i];
    dm.dmFields = DM_POSITION;
    dm.dmPosition.x = specs[i].x;
    dm.dmPosition.y = specs[i].y;
    DWORD cds_flags = CDS_UPDATEREGISTRY | CDS_NORESET;
    if (specs[i].is_primary)
      cds_flags |= CDS_SET_PRIMARY;
    LONG r = ChangeDisplaySettingsExW(specs[i].device_name.c_str(), &dm,
                                      nullptr, cds_flags, nullptr);
    if (r != DISP_CHANGE_SUCCESSFUL) {
      g_print("[mon] OS primary stage failed dev=%ls err=%ld\n",
              specs[i].device_name.c_str(), r);
      return false;
    }
  }

  LONG commit = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
  g_print("[mon] OS primary commit dev=%ls result=%ld\n",
          target_device.c_str(), commit);
  return commit == DISP_CHANGE_SUCCESSFUL;
}

gboolean os_primary_recover_cb1(gpointer G_GNUC_UNUSED data) {
  g_mm.os_primary_recover_id1 = 0;
  monitor_manager_sync();
  if (g_mm.cbs.on_os_primary_settle != nullptr)
    g_mm.cbs.on_os_primary_settle();
  else if (g_mm.cbs.on_os_primary_display_changed != nullptr)
    g_mm.cbs.on_os_primary_display_changed();
  return G_SOURCE_REMOVE;
}

gboolean os_primary_recover_cb2(gpointer G_GNUC_UNUSED data) {
  g_mm.os_primary_recover_id2 = 0;
  monitor_manager_sync();
  if (g_mm.cbs.on_os_primary_settle != nullptr)
    g_mm.cbs.on_os_primary_settle();
  else if (g_mm.cbs.on_os_primary_display_changed != nullptr)
    g_mm.cbs.on_os_primary_display_changed();
  return G_SOURCE_REMOVE;
}

void cancel_os_primary_recover_timers() {
  if (g_mm.os_primary_recover_id1 != 0) {
    g_source_remove(g_mm.os_primary_recover_id1);
    g_mm.os_primary_recover_id1 = 0;
  }
  if (g_mm.os_primary_recover_id2 != 0) {
    g_source_remove(g_mm.os_primary_recover_id2);
    g_mm.os_primary_recover_id2 = 0;
  }
}

void monitor_manager_sync_impl(bool emit_display_changed);

}  // namespace

bool monitor_manager_set_shell_primary_monitor(HMONITOR mon,
                                               bool allow_os_sync) {
  if (mon == nullptr)
    return false;
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(mon, &mi) || mi.szDevice[0] == L'\0')
    return false;

  const std::wstring target_dev = mi.szDevice;
  const bool already_os_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
  const bool want_os_sync =
      allow_os_sync && get_config().sync_windows_primary_display &&
      !already_os_primary;

  g_mm.shell_primary_device = target_dev;
  g_print("[mon] shell primary -> %ls (mon=%p already_os_primary=%d sync_os=%d)\n",
          target_dev.c_str(), static_cast<void*>(mon),
          already_os_primary ? 1 : 0, want_os_sync ? 1 : 0);

  bool did_os_primary_sync = false;
  if (want_os_sync && sync_windows_os_primary_display(target_dev)) {
    did_os_primary_sync = true;
    g_topology_gen.fetch_add(1, std::memory_order_acq_rel);
    mon = monitor_manager_primary_monitor();
    // Suppress on_display_changed inside sync here because
    // on_os_primary_display_changed() immediately below runs the full
    // display/workspace/overview/plugin notification pass once.
    monitor_manager_sync_impl(/*emit_display_changed=*/false);
    if (g_mm.cbs.on_os_primary_display_changed != nullptr)
      g_mm.cbs.on_os_primary_display_changed();
    else if (g_mm.cbs.on_display_changed != nullptr) {
      MONITORINFO pmi{};
      pmi.cbSize = sizeof(pmi);
      if (mon != nullptr && GetMonitorInfoW(mon, &pmi))
        g_mm.cbs.on_display_changed(pmi.rcMonitor);
    }
    cancel_os_primary_recover_timers();
    if (gtk_is_initialized()) {
      g_mm.os_primary_recover_id1 =
          g_timeout_add(350, os_primary_recover_cb1, nullptr);
      g_mm.os_primary_recover_id2 =
          g_timeout_add(950, os_primary_recover_cb2, nullptr);
    }
  }

  if (!did_os_primary_sync && g_mm.cbs.on_shell_primary_changed != nullptr)
    g_mm.cbs.on_shell_primary_changed(mon);
  return true;
}

HMONITOR monitor_manager_active_monitor() {
  POINT pt{};
  if (GetCursorPos(&pt)) {
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONULL);
    if (mon != nullptr)
      return mon;
  }
  HWND fg = GetForegroundWindow();
  if (fg != nullptr && IsWindow(fg)) {
    HMONITOR mon = MonitorFromWindow(fg, MONITOR_DEFAULTTONULL);
    if (mon != nullptr)
      return mon;
  }
  return monitor_manager_primary_monitor();
}

RECT monitor_manager_active_workarea() {
  HMONITOR mon = monitor_manager_active_monitor();
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (mon != nullptr && GetMonitorInfoW(mon, &mi))
    return mi.rcWork;
  RECT wa{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
  return wa;
}

HWND monitor_manager_panel_for_monitor(HMONITOR mon) {
  if (mon == nullptr)
    return nullptr;
  if (g_mm.primary_panel != nullptr && IsWindow(g_mm.primary_panel) &&
      MonitorFromWindow(g_mm.primary_panel, MONITOR_DEFAULTTONEAREST) == mon) {
    return g_mm.primary_panel;
  }
  for (const auto& slot : g_mm.secondary_panels) {
    if (slot.hwnd == nullptr || !IsWindow(slot.hwnd))
      continue;
    if (slot.hmonitor == mon ||
        MonitorFromWindow(slot.hwnd, MONITOR_DEFAULTTONEAREST) == mon) {
      return slot.hwnd;
    }
  }
  return nullptr;
}

bool monitor_manager_is_panel_hwnd(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  if (hwnd == g_mm.primary_panel)
    return true;
  for (const auto& slot : g_mm.secondary_panels) {
    if (slot.hwnd == hwnd)
      return true;
  }
  return false;
}

void monitor_manager_sync() {
  monitor_manager_sync_impl(/*emit_display_changed=*/true);
}

namespace {

void monitor_manager_sync_impl(bool emit_display_changed) {
  if (!g_mm.initialized)
    return;

  invalidate_monitor_cache();
  std::vector<MonitorDescriptor> monitors = enumerate_monitors();
  if (monitors.empty())
    return;

  const int panel_h = resolved_panel_height();
  const MonitorDescriptor& primary = monitors.front();

  // Collect desired secondary monitors and tear down vanished (or promoted)
  // secondary panels FIRST so Windows-relocated secondary bars (carrying the
  // unplugged monitor's DPI/scale) are gone BEFORE primary panel/scale sync.
  std::vector<MonitorDescriptor> secondaries;
  for (size_t i = 1; i < monitors.size(); ++i)
    secondaries.push_back(monitors[i]);

  if (!get_config().multi_monitor_panels ||
      g_mm.cbs.create_secondary_panel == nullptr) {
    destroy_all_secondary_panels(/*broadcast_change=*/false);
    secondaries.clear();
  } else {
    for (size_t i = 0; i < g_mm.secondary_panels.size();) {
      bool still_present = false;
      if (g_mm.secondary_panels[i].window != nullptr &&
          g_mm.secondary_panels[i].hmonitor != primary.hmonitor) {
        for (const auto& m : secondaries) {
          if (m.hmonitor == g_mm.secondary_panels[i].hmonitor) {
            still_present = true;
            break;
          }
        }
      }
      if (!still_present) {
        destroy_secondary_slot(&g_mm.secondary_panels[i]);
        g_mm.secondary_panels.erase(g_mm.secondary_panels.begin() +
                                    static_cast<ptrdiff_t>(i));
      } else {
        ++i;
      }
    }
  }

  // Synchronize existing scale bins BEFORE resizing HWNDs so shrinking a
  // panel (e.g. 150% -> 100% DPI) updates GTK minimum height first.
  ui_scale_sync_all_live_bins();

  // Re-position primary panel and primary monitor work area.
  const int primary_phys_h =
      resolved_physical_panel_height(primary.hmonitor, primary.monitor_rect);
  if (g_mm.primary_panel != nullptr && IsWindow(g_mm.primary_panel)) {
    position_panel_hwnd(g_mm.primary_panel, primary.monitor_rect, primary_phys_h,
                        true, !is_monitor_panel_hidden(primary.hmonitor));
    if (g_mm.cbs.on_workarea_changed != nullptr) {
      g_mm.cbs.on_workarea_changed();
    } else {
      RECT work = compute_panel_work_area(primary.monitor_rect, primary_phys_h);
      SystemParametersInfoW(SPI_SETWORKAREA, 0, &work, 0);
    }
  }

  // Update existing secondary panels and create missing ones.
  for (const auto& mon : secondaries) {
    bool found = false;
    const bool mon_hidden = is_monitor_panel_hidden(mon.hmonitor);
    const int sec_phys_h =
        resolved_physical_panel_height(mon.hmonitor, mon.monitor_rect);
    for (auto& slot : g_mm.secondary_panels) {
      if (slot.hmonitor == mon.hmonitor) {
        slot.rect = mon.monitor_rect;
        if (slot.hwnd != nullptr)
          position_panel_hwnd(slot.hwnd, mon.monitor_rect, sec_phys_h, true,
                              !mon_hidden);
        found = true;
        break;
      }
    }
    if (!found) {
      GtkWidget* win = g_mm.cbs.create_secondary_panel();
      if (win != nullptr) {
        SecondaryPanelSlot slot;
        slot.hmonitor = mon.hmonitor;
        slot.window = win;
        slot.rect = mon.monitor_rect;
        g_mm.secondary_panels.push_back(slot);

        g_signal_connect(win, "destroy",
                         G_CALLBACK(on_secondary_window_destroyed), nullptr);
        RECT* rect_copy = g_new(RECT, 1);
        *rect_copy = mon.monitor_rect;
        g_signal_connect_data(
            win, "realize", G_CALLBACK(on_secondary_realize),
            rect_copy, [](gpointer p, GClosure* c G_GNUC_UNUSED) { g_free(p); },
            GConnectFlags(0));
        gtk_window_set_default_size(
            GTK_WINDOW(win),
            mon.monitor_rect.right - mon.monitor_rect.left, panel_h);
        gtk_widget_set_visible(win, TRUE);
        GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(win));
        if (surf != nullptr) {
          HWND sec_hwnd = static_cast<HWND>(gdk_win32_surface_get_handle(surf));
          if (sec_hwnd != nullptr) {
            position_panel_hwnd(sec_hwnd, mon.monitor_rect, sec_phys_h, true,
                                !mon_hidden);
            apply_secondary_monitor_workarea(&g_mm.secondary_panels.back(),
                                             mon.hmonitor, mon.monitor_rect,
                                             sec_phys_h);
          }
        }
      }
    }
  }
  monitor_manager_apply_secondary_workareas();
  if (g_mm.cbs.on_workarea_changed != nullptr)
    g_mm.cbs.on_workarea_changed();
  // Synchronize all live WinomeUiScaleBins after every panel sits on its
  // settled monitor, seed baseline topology if needed, then emit on_display_changed.
  if (g_mm.last_settled_monitors.empty()) {
    g_mm.last_settled_monitors = monitors;
    g_mm.last_settled_tablet_mode = ui_scale_is_tablet_mode();
  }
  ui_scale_sync_all_live_bins();
  if (emit_display_changed && g_mm.cbs.on_display_changed != nullptr)
    g_mm.cbs.on_display_changed(primary.monitor_rect);
}

}  // namespace

void monitor_manager_apply_secondary_workareas(int* out_retry_delay_ms) {
  if (out_retry_delay_ms != nullptr)
    *out_retry_delay_ms = 0;
  if (!g_mm.initialized || !get_config().multi_monitor_panels)
    return;
  const int panel_h = resolved_panel_height();
  for (auto& slot : g_mm.secondary_panels) {
    if (slot.hmonitor != nullptr && slot.hwnd != nullptr && IsWindow(slot.hwnd)) {
      apply_secondary_monitor_workarea(&slot, slot.hmonitor, slot.rect, panel_h,
                                       out_retry_delay_ms);
    }
  }
}

std::vector<AppBarBandTarget> monitor_manager_secondary_appbar_targets() {
  std::vector<AppBarBandTarget> out;
  if (!g_mm.initialized || !get_config().multi_monitor_panels)
    return out;
  out.reserve(g_mm.secondary_panels.size());
  for (const auto& slot : g_mm.secondary_panels) {
    if (slot.hmonitor == nullptr || slot.window == nullptr)
      continue;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(slot.hmonitor, &mi) ||
        (mi.dwFlags & MONITORINFOF_PRIMARY) != 0) {
      continue;
    }
    const int phys_h =
        resolved_physical_panel_height(slot.hmonitor, mi.rcMonitor);
    if (phys_h <= 0)
      continue;
    out.push_back(AppBarBandTarget{mi.rcMonitor, phys_h});
  }
  return out;
}

void monitor_manager_reset_secondary_workarea_guards() {
  for (auto& slot : g_mm.secondary_panels)
    slot.workarea_guard.note_topology_or_shell_reset();
}

bool monitor_manager_any_secondary_workarea_drifted() {
  if (!g_mm.initialized || !get_config().multi_monitor_panels)
    return false;
  const int64_t now_ms = g_get_monotonic_time() / 1000;
  for (const auto& slot : g_mm.secondary_panels) {
    if (slot.hmonitor == nullptr || slot.hwnd == nullptr || !IsWindow(slot.hwnd))
      continue;
    if (is_monitor_panel_hidden(slot.hmonitor))
      continue;
    if (now_ms < slot.workarea_guard.backoff_until_ms)
      continue;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(slot.hmonitor, &mi) ||
        (mi.dwFlags & MONITORINFOF_PRIMARY) != 0) {
      continue;
    }
    const int phys_h = resolved_physical_panel_height(slot.hmonitor, mi.rcMonitor);
    if (phys_h <= 0)
      continue;
    const bool preserve_external_edges =
        slot.workarea_guard.should_preserve_external_edges(
            NativeTaskbar::is_cloak_fallback_active()) ||
        has_visible_secondary_taskbar_on_monitor(slot.hmonitor);
    const RECT want = compute_desired_secondary_workarea_rect(
        mi.rcMonitor, mi.rcWork, phys_h, preserve_external_edges);
    // O(1) equality check FIRST: never scan DWM windows when unchanged.
    if (WorkareaAssertGuard::rects_equal(mi.rcWork, want))
      continue;
    if (is_monitor_bg_fullscreen(slot.hmonitor))
      continue;
    return true;
  }
  return false;
}

UINT monitor_manager_dpi_for_monitor(HMONITOR mon) {
  UINT dx = 96;
  UINT dy = 96;
  if (mon != nullptr)
    query_monitor_dpi(mon, &dx, &dy);
  return dy;
}

int monitor_manager_panel_physical_height(HMONITOR mon, int logical_h) {
  return compute_fractional_panel_height_px(logical_h, ui_scale_for_monitor(mon));
}

DisplayRotation monitor_manager_get_display_rotation(HMONITOR mon) {
  if (mon == nullptr)
    mon = monitor_manager_active_monitor();
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  if (mon == nullptr || !GetMonitorInfoW(mon, &mi))
    return DisplayRotation::Deg0;
  DEVMODEW dm{};
  dm.dmSize = sizeof(dm);
  if (!EnumDisplaySettingsExW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm, 0))
    return DisplayRotation::Deg0;
  switch (dm.dmDisplayOrientation) {
    case DMDO_90:
      return DisplayRotation::Deg90;
    case DMDO_180:
      return DisplayRotation::Deg180;
    case DMDO_270:
      return DisplayRotation::Deg270;
    default:
      return DisplayRotation::Deg0;
  }
}

bool monitor_manager_set_display_rotation(HMONITOR mon,
                                          DisplayRotation target_rot) {
  if (mon == nullptr)
    mon = monitor_manager_active_monitor();
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  if (mon == nullptr || !GetMonitorInfoW(mon, &mi))
    return false;

  DEVMODEW dm{};
  dm.dmSize = sizeof(dm);
  if (!EnumDisplaySettingsExW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm, 0))
    return false;

  DisplayRotation cur_rot = DisplayRotation::Deg0;
  if (dm.dmDisplayOrientation == DMDO_90)
    cur_rot = DisplayRotation::Deg90;
  else if (dm.dmDisplayOrientation == DMDO_180)
    cur_rot = DisplayRotation::Deg180;
  else if (dm.dmDisplayOrientation == DMDO_270)
    cur_rot = DisplayRotation::Deg270;

  if (cur_rot == target_rot)
    return true;

  DWORD next_w = dm.dmPelsWidth;
  DWORD next_h = dm.dmPelsHeight;
  compute_rotated_display_mode(dm.dmPelsWidth, dm.dmPelsHeight, cur_rot,
                               target_rot, &next_w, &next_h);
  dm.dmPelsWidth = next_w;
  dm.dmPelsHeight = next_h;
  dm.dmDisplayOrientation = static_cast<DWORD>(target_rot);
  dm.dmFields = DM_DISPLAYORIENTATION | DM_PELSWIDTH | DM_PELSHEIGHT;

  if (ChangeDisplaySettingsExW(mi.szDevice, &dm, nullptr, CDS_TEST, nullptr) !=
      DISP_CHANGE_SUCCESSFUL) {
    g_print("[mon] rotation CDS_TEST failed dev=%ls target=%u\n", mi.szDevice,
            static_cast<unsigned>(target_rot));
    return false;
  }
  const LONG res = ChangeDisplaySettingsExW(
      mi.szDevice, &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
  if (res != DISP_CHANGE_SUCCESSFUL) {
    g_print("[mon] rotation failed dev=%ls target=%u rc=%ld\n", mi.szDevice,
            static_cast<unsigned>(target_rot), res);
    return false;
  }
  g_print("[mon] rotated dev=%ls %u -> %u (%lux%lu)\n", mi.szDevice,
          static_cast<unsigned>(cur_rot), static_cast<unsigned>(target_rot),
          static_cast<unsigned long>(next_w),
          static_cast<unsigned long>(next_h));
  invalidate_monitor_cache();
  if (g_mm.display_debounce_id != 0)
    g_source_remove(g_mm.display_debounce_id);
  g_mm.display_debounce_id = g_timeout_add(120, debounce_display_change, nullptr);
  return true;
}

bool monitor_manager_rotate_display_clockwise(HMONITOR mon) {
  const DisplayRotation cur = monitor_manager_get_display_rotation(mon);
  return monitor_manager_set_display_rotation(
      mon, next_display_rotation_clockwise(cur));
}

std::vector<RECT> monitor_manager_secondary_workarea_rects() {
  std::vector<RECT> out;
  out.reserve(g_mm.secondary_panels.size());
  for (const auto& slot : g_mm.secondary_panels) {
    if (slot.rect.right > slot.rect.left && slot.rect.bottom > slot.rect.top)
      out.push_back(slot.rect);
  }
  return out;
}

namespace {

void cancel_launch_watch() {
  if (g_mm.launch_watch_timer_id != 0) {
    g_source_remove(g_mm.launch_watch_timer_id);
    g_mm.launch_watch_timer_id = 0;
  }
  g_mm.launch_target_mon = nullptr;
  g_mm.launch_target_work = RECT{};
  g_mm.launch_start_ms = 0;
  g_mm.launch_deadline_ms = 0;
  g_mm.launch_preferred_pid = 0;
  g_mm.launch_initial_fg = nullptr;
  g_mm.launch_allow_existing_fg = false;
  g_mm.launch_baseline.clear();
}

bool is_manageable_launched_window(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd) || !IsWindowVisible(hwnd) ||
      IsIconic(hwnd)) {
    return false;
  }
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0 || pid == GetCurrentProcessId())
    return false;
  const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
  const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  if ((style & WS_CHILD) != 0 ||
      (ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) != 0) {
    return false;
  }
  if (GetWindow(hwnd, GW_OWNER) != nullptr && (ex & WS_EX_APPWINDOW) == 0)
    return false;

  wchar_t cls[128] = {};
  if (GetClassNameW(hwnd, cls, 128) > 0) {
    if (std::wcscmp(cls, L"#32768") == 0 ||
        std::wcscmp(cls, L"Shell_TrayWnd") == 0 ||
        std::wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
        std::wcscmp(cls, L"Progman") == 0 ||
        std::wcscmp(cls, L"WorkerW") == 0 ||
        is_system_zorder_overlay_class(cls)) {
      return false;
    }
  }

  DWORD cloaked = 0;
  DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
  if (cloaked != 0)
    return false;
  if (is_overview_default_blacklisted_hwnd(hwnd, true))
    return false;

  RECT rc{};
  if (IsZoomed(hwnd)) {
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(hwnd, &wp))
      return false;
    rc = wp.rcNormalPosition;
  } else if (!GetWindowRect(hwnd, &rc)) {
    return false;
  }
  return (rc.right - rc.left) >= 120 && (rc.bottom - rc.top) >= 80;
}

struct CollectLaunchCtx {
  std::vector<LaunchWatchCandidate>* list = nullptr;
  const std::unordered_set<HWND>* baseline = nullptr;
  HWND fg = nullptr;
};

BOOL CALLBACK collect_launch_windows_proc(HWND hwnd, LPARAM lp) {
  auto* ctx = reinterpret_cast<CollectLaunchCtx*>(lp);
  if (ctx == nullptr || ctx->list == nullptr)
    return TRUE;
  if (!is_manageable_launched_window(hwnd))
    return TRUE;
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  LaunchWatchCandidate c{};
  c.hwnd = hwnd;
  c.pid = pid;
  c.in_baseline =
      (ctx->baseline != nullptr && ctx->baseline->find(hwnd) != ctx->baseline->end());
  c.is_foreground = (hwnd == ctx->fg);
  ctx->list->push_back(c);
  return TRUE;
}

gboolean launch_monitor_watch_tick(gpointer G_GNUC_UNUSED data) {
  const gint64 now_ms = g_get_monotonic_time() / 1000;
  if (g_mm.launch_target_mon == nullptr || now_ms >= g_mm.launch_deadline_ms) {
    g_mm.launch_watch_timer_id = 0;
    cancel_launch_watch();
    return G_SOURCE_REMOVE;
  }
  // Never run synchronous EnumWindows / DwmGetWindowAttribute / SetWindowPos
  // scans on the GTK main thread while Overview is mid-animation (#68).
  if (perf_is_shell_animating())
    return G_SOURCE_CONTINUE;

  const gint64 tick_t0 = g_get_monotonic_time();
  HWND fg = GetForegroundWindow();
  std::vector<LaunchWatchCandidate> current;
  CollectLaunchCtx ctx{&current, &g_mm.launch_baseline, fg};
  EnumWindows(collect_launch_windows_proc, reinterpret_cast<LPARAM>(&ctx));
  perf_note_main_thread_stall(
      "launch-mon-watch",
      static_cast<double>(g_get_monotonic_time() - tick_t0) / 1000.0);

  bool allow_unknown_pid_existing = false;
  if (g_mm.launch_allow_existing_fg && g_mm.launch_preferred_pid == 0 &&
      (now_ms - g_mm.launch_start_ms) <= 650) {
    POINT pt{};
    if (GetCursorPos(&pt) &&
        MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST) == g_mm.launch_target_mon) {
      allow_unknown_pid_existing = true;
    }
  }

  HWND cand = pick_launched_window_candidate(
      current, g_mm.launch_initial_fg, g_mm.launch_preferred_pid,
      g_mm.launch_allow_existing_fg, allow_unknown_pid_existing);
  if (cand == nullptr)
    return G_SOURCE_CONTINUE;

  const HMONITOR cur_mon = MonitorFromWindow(cand, MONITOR_DEFAULTTONEAREST);
  if (cur_mon == g_mm.launch_target_mon) {
    g_mm.launch_watch_timer_id = 0;
    cancel_launch_watch();
    return G_SOURCE_REMOVE;
  }

  const bool was_max = IsZoomed(cand) != FALSE;
  RECT src_rc{};
  if (was_max) {
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (GetWindowPlacement(cand, &wp))
      src_rc = wp.rcNormalPosition;
  } else {
    GetWindowRect(cand, &src_rc);
  }

  const RECT dst = compute_launched_window_rect(src_rc, g_mm.launch_target_work);
  const int dst_w = dst.right - dst.left;
  const int dst_h = dst.bottom - dst.top;
  if (was_max)
    ShowWindow(cand, SW_RESTORE);
  SetWindowPos(cand, nullptr, dst.left, dst.top, dst_w, dst_h,
               SWP_NOZORDER | SWP_NOACTIVATE);
  if (was_max)
    ShowWindow(cand, SW_MAXIMIZE);
  // Never steal Win32 foreground if our own shell UI (Overview / popover /
  // run dialog) currently holds focus.
  DWORD fg_pid = 0;
  if (fg != nullptr)
    GetWindowThreadProcessId(fg, &fg_pid);
  if (fg_pid != GetCurrentProcessId()) {
    AllowSetForegroundWindow(ASFW_ANY);
    SetForegroundWindow(cand);
  }
  g_print("[mon] relocated window %p (pid=%lu) -> mon=%p (%ld,%ld %dx%d)\n",
          static_cast<void*>(cand),
          static_cast<unsigned long>(g_mm.launch_preferred_pid),
          static_cast<void*>(g_mm.launch_target_mon),
          dst.left, dst.top, dst_w, dst_h);

  g_mm.launch_watch_timer_id = 0;
  cancel_launch_watch();
  return G_SOURCE_REMOVE;
}

}  // namespace

HMONITOR monitor_manager_monitor_for_widget(GtkWidget* widget) {
  if (widget != nullptr && gtk_is_initialized()) {
    GtkNative* native = gtk_widget_get_native(widget);
    GdkSurface* surf =
        native != nullptr ? gtk_native_get_surface(native) : nullptr;
    HWND hwnd = surf != nullptr
                    ? static_cast<HWND>(gdk_win32_surface_get_handle(surf))
                    : nullptr;
    if (hwnd != nullptr && IsWindow(hwnd)) {
      HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
      if (mon != nullptr)
        return mon;
    }
  }
  return monitor_manager_active_monitor();
}

void watch_window_activation_for_monitor(HMONITOR target_monitor,
                                         DWORD preferred_pid,
                                         bool allow_existing_foreground,
                                         int timeout_ms) {
  if (target_monitor == nullptr || !gtk_is_initialized())
    return;
  if (enumerate_monitors().size() <= 1)
    return;
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(target_monitor, &mi))
    return;

  cancel_launch_watch();
  std::vector<LaunchWatchCandidate> existing;
  CollectLaunchCtx ctx{&existing, nullptr, nullptr};
  EnumWindows(collect_launch_windows_proc, reinterpret_cast<LPARAM>(&ctx));
  for (const auto& c : existing)
    g_mm.launch_baseline.insert(c.hwnd);

  const gint64 now_ms = g_get_monotonic_time() / 1000;
  g_mm.launch_target_mon = target_monitor;
  g_mm.launch_target_work = mi.rcWork;
  g_mm.launch_start_ms = now_ms;
  g_mm.launch_deadline_ms = now_ms + std::max(timeout_ms, 500);
  g_mm.launch_preferred_pid = preferred_pid;
  g_mm.launch_initial_fg = GetForegroundWindow();
  g_mm.launch_allow_existing_fg = allow_existing_foreground;
  g_mm.launch_watch_timer_id =
      g_timeout_add(80, launch_monitor_watch_tick, nullptr);
}

void watch_launched_window_for_monitor(HMONITOR target_monitor) {
  watch_window_activation_for_monitor(target_monitor, 0, false, 5000);
}

void monitor_manager_init(HWND primary_panel_hwnd,
                          const MonitorRuntimeCallbacks& callbacks) {
  if (g_mm.initialized)
    return;

  g_mm.primary_panel = primary_panel_hwnd;
  g_mm.cbs = callbacks;
  g_mm.initialized = true;

  HINSTANCE inst = GetModuleHandleW(nullptr);
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = watcher_wnd_proc;
  wc.hInstance = inst;
  wc.lpszClassName = kWatcherClass;
  RegisterClassExW(&wc);

  // Use a zero-size hidden top-level popup window (not HWND_MESSAGE) so OS
  // broadcast messages (WM_DISPLAYCHANGE / WM_SETTINGCHANGE / WTS) arrive.
  g_mm.watcher_hwnd = CreateWindowExW(
      WS_EX_TOOLWINDOW, kWatcherClass, L"WINOME Monitor Watcher",
      WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);

  if (g_mm.watcher_hwnd != nullptr) {
    g_mm.wts_dll = LoadLibraryW(L"wtsapi32.dll");
    if (g_mm.wts_dll != nullptr) {
      using WtsRegFn = BOOL(WINAPI*)(HWND, DWORD);
      auto reg_fn = reinterpret_cast<WtsRegFn>(
          reinterpret_cast<void*>(
              GetProcAddress(g_mm.wts_dll, "WTSRegisterSessionNotification")));
      g_mm.wts_unreg = reinterpret_cast<BOOL(WINAPI*)(HWND)>(
          reinterpret_cast<void*>(
              GetProcAddress(g_mm.wts_dll, "WTSUnRegisterSessionNotification")));
      if (reg_fn != nullptr && reg_fn(g_mm.watcher_hwnd, kNotifyForThisSession))
        g_mm.wts_registered = true;
    }
    g_mm.display_power_notify = RegisterPowerSettingNotification(
        g_mm.watcher_hwnd, &kGuidConsoleDisplayState,
        DEVICE_NOTIFY_WINDOW_HANDLE);
  }

  add_config_listener(on_monitor_config_changed, nullptr);
  g_mm.reg_watch_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (g_mm.reg_watch_stop_event != nullptr) {
    g_mm.reg_watch_alive.store(true, std::memory_order_release);
    g_mm.reg_watch_thread = std::thread(wallpaper_registry_watcher_main);
  }
  monitor_manager_sync();
}

void monitor_manager_shutdown() {
  if (!g_mm.initialized)
    return;
  g_mm.initialized = false;

  g_mm.reg_watch_alive.store(false, std::memory_order_release);
  if (g_mm.reg_watch_stop_event != nullptr)
    SetEvent(g_mm.reg_watch_stop_event);
  if (g_mm.reg_watch_thread.joinable())
    g_mm.reg_watch_thread.join();
  if (g_mm.reg_watch_stop_event != nullptr) {
    CloseHandle(g_mm.reg_watch_stop_event);
    g_mm.reg_watch_stop_event = nullptr;
  }

  remove_config_listener(on_monitor_config_changed, nullptr);
  if (g_mm.wallpaper_debounce_id != 0) {
    g_source_remove(g_mm.wallpaper_debounce_id);
    g_mm.wallpaper_debounce_id = 0;
  }
  if (g_mm.theme_idle_id != 0) {
    g_source_remove(g_mm.theme_idle_id);
    g_mm.theme_idle_id = 0;
  }
  if (g_mm.display_debounce_id != 0) {
    g_source_remove(g_mm.display_debounce_id);
    g_mm.display_debounce_id = 0;
  }
  if (g_mm.settle_timer_id != 0) {
    g_source_remove(g_mm.settle_timer_id);
    g_mm.settle_timer_id = 0;
  }
  g_mm.settle_step = 0;
  g_mm.last_settled_monitors.clear();
  if (g_mm.workarea_idle_id != 0) {
    g_source_remove(g_mm.workarea_idle_id);
    g_mm.workarea_idle_id = 0;
  }
  cancel_os_primary_recover_timers();
  g_mm.shell_primary_device.clear();
  cancel_launch_watch();

  destroy_all_secondary_panels(/*broadcast_change=*/true);

  if (g_mm.watcher_hwnd != nullptr) {
    if (g_mm.display_power_notify != nullptr) {
      UnregisterPowerSettingNotification(g_mm.display_power_notify);
      g_mm.display_power_notify = nullptr;
    }
    if (g_mm.wts_registered && g_mm.wts_unreg != nullptr)
      g_mm.wts_unreg(g_mm.watcher_hwnd);
    DestroyWindow(g_mm.watcher_hwnd);
    g_mm.watcher_hwnd = nullptr;
  }
  g_mm.wts_registered = false;
  g_mm.wts_unreg = nullptr;
  if (g_mm.wts_dll != nullptr) {
    FreeLibrary(g_mm.wts_dll);
    g_mm.wts_dll = nullptr;
  }
  g_mm.primary_panel = nullptr;
}

}  // namespace winome
