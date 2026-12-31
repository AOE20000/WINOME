// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "run-dialog.h"

#include "config.h"
#include "debug-runtime.h"
#include "fonts.h"
#include "host-utils.h"
#include "i18n.h"
#include "monitor-manager.h"
#include "native-taskbar.h"
#include "plugin-host.h"
#include "plugin-ui-gtk.h"
#include "shell-ipc.h"
#include "shell-layer-manager.h"
#include "ui-scale.h"
#include "virtual-desktop.h"
#include "win32-string.h"

#include <dwmapi.h>
#include <gdk/win32/gdkwin32.h>
#include <gtk/gtk.h>
#include <objbase.h>
#include <shellapi.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace winome {
namespace {

constexpr DWORD kDwmNcRenderingPolicy = 2;      // DWMWA_NCRENDERING_POLICY
constexpr DWORD kDwmNcrpDisabled = 1;           // DWMNCRP_DISABLED
constexpr DWORD kDwmWindowCornerPref = 33;      // DWMWA_WINDOW_CORNER_PREFERENCE
constexpr DWORD kDwmCornerDoNotRound = 1;       // DWMWCP_DONOTROUND
constexpr DWORD kDwmBorderColor = 34;           // DWMWA_BORDER_COLOR
constexpr DWORD kDwmColorNone = 0xFFFFFFFEu;    // suppress DWM 1px rectangular border
constexpr size_t kMaxHistoryItems = 32;

// Isolated out-of-process Alt+F2 host window class & control messages.
constexpr const wchar_t* kRunDialogHostClass = L"WINOME_RunDialog_Host";
constexpr const wchar_t* kRunDialogHelperMutex = L"Local\\WINOME_RunDialog_Helper";
constexpr const wchar_t* kMainControlWindowClass = L"WINOME_ControlWindow";
constexpr UINT kMainCmdQuit = WM_APP + 103;
constexpr UINT kMsgRunHelperToggle = WM_APP + 201;
constexpr UINT kMsgRunHelperOpen = WM_APP + 202;
constexpr UINT kMsgRunHelperClose = WM_APP + 203;
constexpr UINT kMsgRunHelperExit = WM_APP + 204;

struct RunDialogState {
  RunDialogCallbacks cbs{};
  bool standalone_mode = false;
  GMainLoop* standalone_loop = nullptr;
  HWND standalone_host_hwnd = nullptr;
  DWORD parent_shell_pid = 0;
  bool parent_safe_mode = false;
  void (*emergency_restore_cb)() = nullptr;
  std::atomic<bool> standalone_terminating{false};
  std::atomic<bool> standalone_rescue_active{false};
  std::atomic<int64_t> last_helper_spawn_us{0};
  GtkWidget* window = nullptr;
  GtkWidget* entry = nullptr;
  GtkWidget* desc_label = nullptr;
  GtkWidget* plugin_providers_box = nullptr;
  HWND hwnd = nullptr;
  HMONITOR target_monitor = nullptr;
  ShellOverlayShowPipeline show_pipeline;
  guint vd_guard_id = 0;
  guint focus_loss_timer_id = 0;
  gint64 opened_us = 0;
  int last_dlg_w = 0;
  int last_dlg_h = 0;
  bool vd_listener_added = false;
  std::vector<std::string> history;
  int history_cursor = -1;
  std::string draft_before_history;
  bool history_loaded = false;
  bool navigating_history = false;
  bool css_loaded = false;
  uint64_t launch_gen = 0;
};

RunDialogState g_run;

constexpr const wchar_t* kRunDlgOrigProcProp = L"WINOME_RunDlgOrigProc";

bool is_ime_or_touch_keyboard_hwnd(HWND h) {
  if (h == nullptr || !IsWindow(h))
    return false;
  wchar_t cls[128] = {};
  if (GetClassNameW(h, cls, 128) > 0) {
    if (wcscmp(cls, L"IME") == 0 ||
        wcscmp(cls, L"MSCTFIME UI") == 0 ||
        wcscmp(cls, L"CiceroUIWndFrame") == 0 ||
        wcsstr(cls, L"CandidateWindow") != nullptr ||
        wcsstr(cls, L"IPTip_Main_Window") != nullptr) {
      return true;
    }
  }
  DWORD pid = 0;
  GetWindowThreadProcessId(h, &pid);
  if (pid != 0) {
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hp != nullptr) {
      wchar_t wpath[MAX_PATH] = {};
      DWORD sz = MAX_PATH;
      bool match = false;
      if (QueryFullProcessImageNameW(hp, 0, wpath, &sz) && sz > 0) {
        const wchar_t* base = wcsrchr(wpath, L'\\');
        const wchar_t* name = base != nullptr ? base + 1 : wpath;
        if (_wcsicmp(name, L"TextInputHost.exe") == 0 ||
            _wcsicmp(name, L"TabTip.exe") == 0) {
          match = true;
        }
      }
      CloseHandle(hp);
      if (match)
        return true;
    }
  }
  return false;
}

void cancel_run_focus_loss_timer() {
  if (g_run.focus_loss_timer_id != 0) {
    g_source_remove(g_run.focus_loss_timer_id);
    g_run.focus_loss_timer_id = 0;
  }
}

gboolean on_run_focus_loss_timeout(gpointer ud G_GNUC_UNUSED) {
  g_run.focus_loss_timer_id = 0;
  if (g_run.window == nullptr || !gtk_widget_get_visible(g_run.window))
    return G_SOURCE_REMOVE;
  // Honor short startup grace period so initial Alt+F2 focus handoff settles.
  if (g_get_monotonic_time() - g_run.opened_us < 180000)
    return G_SOURCE_REMOVE;
  HWND fg = GetForegroundWindow();
  if (fg == g_run.hwnd || is_ime_or_touch_keyboard_hwnd(fg))
    return G_SOURCE_REMOVE;
  if (gtk_window_is_active(GTK_WINDOW(g_run.window)))
    return G_SOURCE_REMOVE;
  run_dialog_close();
  return G_SOURCE_REMOVE;
}

void schedule_run_focus_loss_close(HWND new_fg_hint) {
  if (g_run.window == nullptr || !gtk_widget_get_visible(g_run.window))
    return;
  if (g_get_monotonic_time() - g_run.opened_us < 180000)
    return;
  if (new_fg_hint == g_run.hwnd || is_ime_or_touch_keyboard_hwnd(new_fg_hint))
    return;
  if (g_run.focus_loss_timer_id == 0) {
    g_run.focus_loss_timer_id =
        g_timeout_add(35, on_run_focus_loss_timeout, nullptr);
  }
}

void on_run_notify_is_active(GObject* obj, GParamSpec* ps G_GNUC_UNUSED,
                             gpointer ud G_GNUC_UNUSED) {
  if (g_run.window == nullptr || GTK_WIDGET(obj) != g_run.window)
    return;
  if (gtk_window_is_active(GTK_WINDOW(g_run.window))) {
    cancel_run_focus_loss_timer();
  } else {
    schedule_run_focus_loss_close(GetForegroundWindow());
  }
}

LRESULT CALLBACK run_dialog_subclass_wndproc(HWND hwnd, UINT msg,
                                             WPARAM wParam, LPARAM lParam) {
  if (winome::should_filter_synthetic_unlock_key(msg, wParam))
    return 0;
  if (msg == WM_ACTIVATE) {
    if (LOWORD(wParam) == WA_INACTIVE) {
      schedule_run_focus_loss_close(reinterpret_cast<HWND>(lParam));
    } else {
      cancel_run_focus_loss_timer();
    }
  }
  if (msg == WM_STYLECHANGING && wParam == static_cast<WPARAM>(GWL_EXSTYLE) &&
      lParam != 0) {
    auto* ss = reinterpret_cast<STYLESTRUCT*>(lParam);
    ss->styleNew = (static_cast<LONG_PTR>(ss->styleNew) | WS_EX_TOOLWINDOW) &
                   ~WS_EX_APPWINDOW;
  }

  if (msg == WM_WINDOWPOSCHANGING && lParam != 0 &&
      g_run.target_monitor != nullptr) {
    auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
    if ((wp->flags & SWP_HIDEWINDOW) == 0) {
      MONITORINFO mi{};
      mi.cbSize = sizeof(mi);
      if (GetMonitorInfoW(g_run.target_monitor, &mi)) {
        RECT cur{};
        const bool has_cur = GetWindowRect(hwnd, &cur) != FALSE;
        const int eff_w = (wp->flags & SWP_NOSIZE) == 0
                              ? wp->cx
                              : (has_cur ? (cur.right - cur.left) : 0);
        const int eff_h = (wp->flags & SWP_NOSIZE) == 0
                              ? wp->cy
                              : (has_cur ? (cur.bottom - cur.top) : 0);
        if (eff_w > 32 && eff_h > 32) {
          const RECT want =
              compute_run_dialog_centered_rect(mi.rcMonitor, eff_w, eff_h);
          wp->x = want.left;
          wp->y = want.top;
          wp->flags &= ~SWP_NOMOVE;
        }
      }
    }
  }

  WNDPROC orig =
      reinterpret_cast<WNDPROC>(GetPropW(hwnd, kRunDlgOrigProcProp));
  if (msg == WM_NCDESTROY) {
    RemovePropW(hwnd, kRunDlgOrigProcProp);
    if (orig != nullptr) {
      if (GetWindowLongPtrW(hwnd, GWLP_WNDPROC) ==
          reinterpret_cast<LONG_PTR>(run_dialog_subclass_wndproc)) {
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(orig));
      }
      return CallWindowProcW(orig, hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
  }
  return orig != nullptr ? CallWindowProcW(orig, hwnd, msg, wParam, lParam)
                         : DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ensure_run_dialog_subclass(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  if (GetPropW(hwnd, kRunDlgOrigProcProp) != nullptr)
    return;
  WNDPROC cur =
      reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd, GWLP_WNDPROC));
  if (cur != nullptr && cur != run_dialog_subclass_wndproc) {
    SetPropW(hwnd, kRunDlgOrigProcProp, reinterpret_cast<HANDLE>(cur));
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                      reinterpret_cast<LONG_PTR>(run_dialog_subclass_wndproc));
  }
}

void unsubclass_run_dialog_hwnd(HWND hwnd) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  WNDPROC orig =
      reinterpret_cast<WNDPROC>(GetPropW(hwnd, kRunDlgOrigProcProp));
  WNDPROC cur =
      reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd, GWLP_WNDPROC));
  if (orig != nullptr && cur == run_dialog_subclass_wndproc)
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
  RemovePropW(hwnd, kRunDlgOrigProcProp);
}

void keep_run_dialog_visible_on_active_vd(int reported_active_index,
                                          bool restore_focus) {
  if (g_run.window == nullptr || !gtk_widget_get_visible(g_run.window))
    return;
  GdkSurface* surf = gtk_native_get_surface(GTK_NATIVE(g_run.window));
  HWND hwnd = surf != nullptr
                  ? static_cast<HWND>(gdk_win32_surface_get_handle(surf))
                  : g_run.hwnd;
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;

  LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  LONG_PTR want = (ex | WS_EX_TOOLWINDOW | WS_EX_TOPMOST) & ~WS_EX_APPWINDOW;
  if (want != ex)
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, want);

  if (!g_run.standalone_mode) {
    vd::pin_window_async(hwnd);

    DWORD cloaked = 0;
    DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if ((cloaked & 0x2u /* DWM_CLOAKED_SHELL */) != 0) {
      int target_vd = reported_active_index;
      if (target_vd < 0) {
        const auto snap = vd::cached_snapshot();
        target_vd = snap.valid ? snap.active_index : vd::current_index();
      }
      if (target_vd >= 0) {
        vd::move_window_to_desktop(hwnd, target_vd);
        vd::pin_window_async(hwnd);
      }
    }
  }

  ShellLayerManager::instance().place_and_commit(
      hwnd, ShellLayerBand::L1_EmergencyModal, g_run.target_monitor, nullptr,
      /*show_window=*/true, /*activate=*/false,
      shell_layer_sub::kL1ModalDialog, /*bump_activation=*/true);
  if (restore_focus) {
    winome::acquire_shell_foreground(hwnd);
    gtk_window_present(GTK_WINDOW(g_run.window));
    if (g_run.entry != nullptr)
      gtk_widget_grab_focus(g_run.entry);
  }
}

gboolean on_run_dialog_vd_guard_timeout(gpointer user_data G_GNUC_UNUSED) {
  g_run.vd_guard_id = 0;
  keep_run_dialog_visible_on_active_vd(-1, true);
  return G_SOURCE_REMOVE;
}

void on_run_dialog_vd_changed(int count G_GNUC_UNUSED,
                              int active_index,
                              void* user_data G_GNUC_UNUSED) {
  keep_run_dialog_visible_on_active_vd(active_index, true);
  if (g_run.vd_guard_id != 0) {
    g_source_remove(g_run.vd_guard_id);
    g_run.vd_guard_id = 0;
  }
  if (g_run.window != nullptr) {
    g_run.vd_guard_id =
        g_timeout_add(90, on_run_dialog_vd_guard_timeout, nullptr);
  }
}

std::string trim_copy(const std::string& s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])))
    ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
    --e;
  return s.substr(b, e - b);
}

std::string format_win32_error_utf8(DWORD err) {
  if (err == 0)
    return "Failed to launch command";
  wchar_t* msg_buf = nullptr;
  const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER |
                      FORMAT_MESSAGE_FROM_SYSTEM |
                      FORMAT_MESSAGE_IGNORE_INSERTS;
  const DWORD n = FormatMessageW(flags, nullptr, err, 0,
                                 reinterpret_cast<LPWSTR>(&msg_buf), 0, nullptr);
  std::string out;
  if (n > 0 && msg_buf != nullptr) {
    out = wide_to_utf8(std::wstring(msg_buf, n));
    LocalFree(msg_buf);
  }
  while (!out.empty() && (out.back() == '\r' || out.back() == '\n' ||
                          out.back() == ' ')) {
    out.pop_back();
  }
  if (out.empty()) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "Win32 error %lu",
                  static_cast<unsigned long>(err));
    return buf;
  }
  return out;
}

void ensure_run_css() {
  if (g_run.css_loaded)
    return;
  g_run.css_loaded = true;
  static const char* kCss = R"(
#winomeRunDialogWindow {
  background-color: transparent;
  background-image: none;
  box-shadow: none;
  color: #ffffff;
  font: 11pt "Cantarell";
}
.run-dialog-error-text {
  color: #ff7b72;
}
)";
  GtkCssProvider* p = gtk_css_provider_new();
  gtk_css_provider_load_from_string(p, kCss);
  if (GdkDisplay* disp = gdk_display_get_default()) {
    gtk_style_context_add_provider_for_display(
        disp, GTK_STYLE_PROVIDER(p),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
  }
  g_object_unref(p);
}

std::wstring history_file_path() {
  std::wstring dir = app_data_dir();
  if (dir.empty())
    return {};
  return dir + L"\\run-history.txt";
}

void load_history_once() {
  if (g_run.history_loaded)
    return;
  g_run.history_loaded = true;
  const std::wstring path = history_file_path();
  if (path.empty())
    return;
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE)
    return;
  LARGE_INTEGER sz{};
  if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 131072) {
    std::string raw(static_cast<size_t>(sz.QuadPart), '\0');
    DWORD got = 0;
    if (ReadFile(f, raw.data(), static_cast<DWORD>(sz.QuadPart), &got, nullptr)) {
      raw.resize(got);
      size_t pos = 0;
      while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        std::string line =
            (nl == std::string::npos) ? raw.substr(pos)
                                      : raw.substr(pos, nl - pos);
        line = trim_copy(line);
        if (!line.empty())
          g_run.history = run_history_add_item(std::move(g_run.history), line, kMaxHistoryItems);
        if (nl == std::string::npos)
          break;
        pos = nl + 1;
      }
    }
  }
  CloseHandle(f);
}

void save_history() {
  const std::wstring path = history_file_path();
  if (path.empty())
    return;
  std::string payload;
  for (const auto& item : g_run.history) {
    payload += item;
    payload.push_back('\n');
  }
  HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE)
    return;
  DWORD w = 0;
  WriteFile(f, payload.data(), static_cast<DWORD>(payload.size()), &w, nullptr);
  CloseHandle(f);
}

std::string default_hint_text() {
  return tr("Press ESC to close", "按 ESC 键关闭");
}

void set_description_status(const std::string& text, bool is_error) {
  if (g_run.desc_label == nullptr)
    return;
  gtk_label_set_text(GTK_LABEL(g_run.desc_label), text.c_str());
  if (is_error)
    gtk_widget_add_css_class(g_run.desc_label, "run-dialog-error-text");
  else
    gtk_widget_remove_css_class(g_run.desc_label, "run-dialog-error-text");
}

struct PathExecCache {
  std::mutex mu;
  std::vector<std::string> execs;
  int64_t updated_us = 0;
  std::atomic<bool> scanning{false};
};

PathExecCache g_path_cache;

void refresh_path_exec_cache_async() {
  const int64_t now_us = g_get_monotonic_time();
  {
    std::lock_guard<std::mutex> lk(g_path_cache.mu);
    if (g_path_cache.updated_us != 0 &&
        (now_us - g_path_cache.updated_us) < 60LL * 1000 * 1000) {
      return;
    }
  }
  bool expected = false;
  if (!g_path_cache.scanning.compare_exchange_strong(
          expected, true, std::memory_order_acq_rel)) {
    return;
  }
  std::thread([] {
    std::vector<std::string> found;
    found.reserve(256);
    wchar_t path_buf[32768] = {};
    const DWORD plen = GetEnvironmentVariableW(L"PATH", path_buf, 32768);
    if (plen > 0 && plen < 32768) {
      std::wstring path_env(path_buf, plen);
      size_t start = 0;
      int scanned_dirs = 0;
      while (start < path_env.size() && scanned_dirs < 32) {
        size_t semi = path_env.find(L';', start);
        std::wstring dir = (semi == std::string::npos)
                               ? path_env.substr(start)
                               : path_env.substr(start, semi - start);
        if (!dir.empty()) {
          ++scanned_dirs;
          if (dir.back() != L'\\' && dir.back() != L'/')
            dir.push_back(L'\\');
          std::wstring pattern = dir + L"*";
          WIN32_FIND_DATAW fd{};
          HANDLE hfind = FindFirstFileW(pattern.c_str(), &fd);
          if (hfind != INVALID_HANDLE_VALUE) {
            do {
              if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
                continue;
              const std::wstring name(fd.cFileName);
              const size_t dot = name.rfind(L'.');
              if (dot != std::wstring::npos) {
                std::wstring ext = name.substr(dot);
                for (wchar_t& ch : ext)
                  ch = static_cast<wchar_t>(std::towlower(ch));
                if (ext == L".exe" || ext == L".cmd" || ext == L".bat" ||
                    ext == L".com") {
                  found.push_back(wide_to_utf8(name));
                }
              }
            } while (FindNextFileW(hfind, &fd) && found.size() < 4096);
            FindClose(hfind);
          }
        }
        if (semi == std::string::npos)
          break;
        start = semi + 1;
      }
    }
    {
      std::lock_guard<std::mutex> lk(g_path_cache.mu);
      g_path_cache.execs = std::move(found);
      g_path_cache.updated_us = g_get_monotonic_time();
    }
    g_path_cache.scanning.store(false, std::memory_order_release);
  }).detach();
}

std::vector<std::string> collect_completion_candidates(const std::string& prefix) {
  std::vector<std::string> cands;
  static const char* const kCoreInternals[] = {
      "r", "restart", "rt", "reload", "quit", "debugexit", "settings"};
  for (const char* cmd : kCoreInternals) {
    if (std::string(cmd).compare(0, prefix.size(), prefix) == 0)
      cands.emplace_back(cmd);
  }
  if (get_config().developer_mode) {
    static const char* const kDevInternals[] = {"lg"};
    for (const char* cmd : kDevInternals) {
      if (std::string(cmd).compare(0, prefix.size(), prefix) == 0)
        cands.emplace_back(cmd);
    }
  }
  for (const auto& h : g_run.history) {
    if (h.compare(0, prefix.size(), prefix) == 0)
      cands.push_back(h);
  }
  refresh_path_exec_cache_async();
  std::lock_guard<std::mutex> lk(g_path_cache.mu);
  std::string lprefix = prefix;
  for (char& c : lprefix)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  for (const auto& name : g_path_cache.execs) {
    if (name.size() >= lprefix.size()) {
      bool match = true;
      for (size_t i = 0; i < lprefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(name[i])) != lprefix[i]) {
          match = false;
          break;
        }
      }
      if (match) {
        cands.push_back(name);
        if (cands.size() >= 200)
          break;
      }
    }
  }
  return cands;
}

HMONITOR active_monitor_for_run_dialog() {
  if (!g_run.standalone_mode) {
    HMONITOR m = monitor_manager_active_monitor();
    if (m != nullptr)
      return m;
  }
  POINT pt{};
  if (GetCursorPos(&pt)) {
    if (HMONITOR m = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST))
      return m;
  }
  return MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
}

bool prepare_run_dialog_rect(GtkWidget* dlg,
                             HWND hwnd,
                             int dlg_w,
                             int dlg_h,
                             RECT* out_rect) {
  if (dlg == nullptr || hwnd == nullptr || !IsWindow(hwnd))
    return false;

  if (g_run.target_monitor == nullptr)
    g_run.target_monitor = active_monitor_for_run_dialog();
  g_run.last_dlg_w = dlg_w;
  g_run.last_dlg_h = dlg_h;
  g_run.hwnd = hwnd;
  ensure_run_dialog_subclass(hwnd);
  harden_shell_overlay_hwnd(hwnd, false);

  DwmSetWindowAttribute(hwnd, kDwmNcRenderingPolicy, &kDwmNcrpDisabled,
                        sizeof(kDwmNcrpDisabled));
  DwmSetWindowAttribute(hwnd, kDwmWindowCornerPref, &kDwmCornerDoNotRound,
                        sizeof(kDwmCornerDoNotRound));
  DwmSetWindowAttribute(hwnd, kDwmBorderColor, &kDwmColorNone,
                        sizeof(kDwmColorNone));

  LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  SetWindowLongPtrW(hwnd, GWL_EXSTYLE,
                    (ex | WS_EX_TOOLWINDOW | WS_EX_TOPMOST) & ~WS_EX_APPWINDOW);

  RECT mon_rect = monitor_manager_active_workarea();
  if (g_run.target_monitor != nullptr) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(g_run.target_monitor, &mi))
      mon_rect = mi.rcMonitor;
  }

  RECT wr{};
  GetWindowRect(hwnd, &wr);
  const int scale = std::max(1, gtk_widget_get_scale_factor(dlg));
  const int w = (wr.right - wr.left) > 32 ? (wr.right - wr.left) : dlg_w * scale;
  const int h = (wr.bottom - wr.top) > 32 ? (wr.bottom - wr.top) : dlg_h * scale;
  const RECT want = compute_run_dialog_centered_rect(mon_rect, w, h);
  if (out_rect != nullptr)
    *out_rect = RECT{want.left, want.top, want.left + w, want.top + h};
  return true;
}

void on_entry_changed(GtkEditable* ed G_GNUC_UNUSED, gpointer ud G_GNUC_UNUSED) {
  if (!g_run.navigating_history)
    g_run.history_cursor = -1;
  if (g_run.entry != nullptr) {
    const std::string cur = gtk_editable_get_text(GTK_EDITABLE(g_run.entry));
    std::string calc_res;
    if (evaluate_run_calculator(cur, &calc_res)) {
      set_description_status(
          std::string("= ") + calc_res +
              tr("   (Enter to copy)", "   (按回车复制结果)"),
          false);
      return;
    }
  }
  set_description_status(default_hint_text(), false);
}

void copy_text_to_clipboard_run(const std::string& utf8) {
  const std::wstring w = utf8_to_wide(utf8);
  if (w.empty() || !OpenClipboard(nullptr))
    return;
  EmptyClipboard();
  const size_t bytes = (w.size() + 1) * sizeof(wchar_t);
  HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (hmem != nullptr) {
    void* dst = GlobalLock(hmem);
    if (dst != nullptr) {
      memcpy(dst, w.c_str(), bytes);
      GlobalUnlock(hmem);
      if (SetClipboardData(CF_UNICODETEXT, hmem) == nullptr)
        GlobalFree(hmem);
    } else {
      GlobalFree(hmem);
    }
  }
  CloseClipboard();
}

}  // namespace

bool execute_run_command_with_monitor(const std::string& raw_cmd,
                                      bool in_terminal,
                                      bool run_as_admin,
                                      const RunDialogCallbacks& cbs,
                                      HMONITOR target_mon,
                                      std::string* out_err);

namespace {

struct RunForegroundWatch {
  std::unordered_set<HWND> baseline;
  uint64_t deadline_ms = 0;
  guint timer_id = 0;
};

RunForegroundWatch g_fg_watch;

BOOL CALLBACK collect_visible_top_windows_proc(HWND hwnd, LPARAM lp) {
  auto* out = reinterpret_cast<std::vector<HWND>*>(lp);
  if (hwnd == nullptr || !IsWindowVisible(hwnd))
    return TRUE;
  const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  if ((ex & WS_EX_TOOLWINDOW) != 0)
    return TRUE;
  if (GetWindow(hwnd, GW_OWNER) != nullptr && (ex & WS_EX_APPWINDOW) == 0)
    return TRUE;
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0 || pid == GetCurrentProcessId())
    return TRUE;
  RECT rc{};
  if (!GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 40 ||
      (rc.bottom - rc.top) < 30) {
    return TRUE;
  }
  out->push_back(hwnd);
  return TRUE;
}

void cancel_run_foreground_watch() {
  if (g_fg_watch.timer_id != 0) {
    g_source_remove(g_fg_watch.timer_id);
    g_fg_watch.timer_id = 0;
  }
  g_fg_watch.baseline.clear();
  g_fg_watch.deadline_ms = 0;
}

gboolean run_foreground_watch_tick(gpointer ud G_GNUC_UNUSED) {
  if (GetTickCount64() >= g_fg_watch.deadline_ms) {
    g_fg_watch.timer_id = 0;
    g_fg_watch.baseline.clear();
    return G_SOURCE_REMOVE;
  }
  std::vector<HWND> now_wins;
  EnumWindows(collect_visible_top_windows_proc,
              reinterpret_cast<LPARAM>(&now_wins));
  for (HWND h : now_wins) {
    if (g_fg_watch.baseline.find(h) != g_fg_watch.baseline.end())
      continue;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != 0)
      AllowSetForegroundWindow(pid);
    AllowSetForegroundWindow(ASFW_ANY);
    if (IsIconic(h))
      ShowWindow(h, SW_RESTORE);
    BringWindowToTop(h);
    SetForegroundWindow(h);
    g_fg_watch.timer_id = 0;
    g_fg_watch.baseline.clear();
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

void arm_run_foreground_watch(std::unordered_set<HWND> baseline) {
  cancel_run_foreground_watch();
  g_fg_watch.baseline = std::move(baseline);
  g_fg_watch.deadline_ms = GetTickCount64() + 1800;
  g_fg_watch.timer_id = g_timeout_add(40, run_foreground_watch_tick, nullptr);
}

void submit_run_command(const std::string& raw,
                        bool in_terminal,
                        bool run_as_admin = false) {
  const std::string trimmed = trim_copy(raw);
  if (trimmed.empty()) {
    run_dialog_close();
    return;
  }

  // Live calculator result: Enter copies straight to clipboard.
  if (!in_terminal && !run_as_admin) {
    std::string calc_res;
    if (evaluate_run_calculator(trimmed, &calc_res)) {
      copy_text_to_clipboard_run(calc_res);
      run_dialog_close();
      return;
    }
  }

  load_history_once();
  g_run.history = run_history_add_item(std::move(g_run.history), trimmed, kMaxHistoryItems);
  save_history();

  // Internal commands (lg/rt/r/debugexit) always invoke GTK UI callbacks and
  // must run on the GTK main thread regardless of Ctrl+Enter (in_terminal).
  if (classify_run_internal_command(trimmed, get_config().developer_mode) !=
      RunInternalAction::None) {
    std::string err;
    if (execute_run_command_with_monitor(trimmed, false, false, g_run.cbs, nullptr, &err))
      run_dialog_close();
    else
      set_description_status(err.empty() ? "Command failed" : err, true);
    return;
  }

  // Resolve target monitor & arm launch watcher on the GTK main thread before
  // spawning the worker thread (GTK/GDK and monitor-manager are main-thread only).
  HMONITOR target_mon = g_run.target_monitor;
  if (!g_run.standalone_mode) {
    if (HMONITOR wm = monitor_manager_monitor_for_widget(g_run.window))
      target_mon = wm;
    watch_launched_window_for_monitor(target_mon);
  }
  if (target_mon == nullptr)
    target_mon = active_monitor_for_run_dialog();
  AllowSetForegroundWindow(ASFW_ANY);

  std::unordered_set<HWND> fg_baseline;
  {
    std::vector<HWND> cur_wins;
    EnumWindows(collect_visible_top_windows_proc,
                reinterpret_cast<LPARAM>(&cur_wins));
    fg_baseline.insert(cur_wins.begin(), cur_wins.end());
  }

  const uint64_t gen = ++g_run.launch_gen;
  if (g_run.entry != nullptr)
    gtk_widget_set_sensitive(g_run.entry, FALSE);
  set_description_status(
      run_as_admin
          ? tr("Launching as Administrator...", "正在以管理员身份运行...")
          : tr("Launching command...", "正在执行命令..."),
      false);

  const RunDialogCallbacks cbs_copy = g_run.cbs;
  std::thread([trimmed, in_terminal, run_as_admin, cbs_copy, target_mon, gen,
               fg_baseline = std::move(fg_baseline)]() mutable {
    HRESULT hr = CoInitializeEx(
        nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    std::string err;
    const bool ok = execute_run_command_with_monitor(
        trimmed, in_terminal, run_as_admin, cbs_copy, target_mon, &err);
    if (SUCCEEDED(hr))
      CoUninitialize();
    struct Result {
      uint64_t gen;
      bool ok;
      std::string err;
      std::unordered_set<HWND> baseline;
    };
    auto* res = new Result{gen, ok, std::move(err), std::move(fg_baseline)};
    g_idle_add(
        +[](gpointer p) -> gboolean {
          std::unique_ptr<Result> r(static_cast<Result*>(p));
          if (g_run.window == nullptr || r->gen != g_run.launch_gen)
            return G_SOURCE_REMOVE;
          if (g_run.entry != nullptr)
            gtk_widget_set_sensitive(g_run.entry, TRUE);
          if (r->ok) {
            AllowSetForegroundWindow(ASFW_ANY);
            arm_run_foreground_watch(std::move(r->baseline));
            run_dialog_close();
          } else {
            set_description_status(
                r->err.empty() ? "Command failed" : r->err, true);
            if (g_run.entry != nullptr) {
              gtk_widget_grab_focus(g_run.entry);
              gtk_editable_select_region(GTK_EDITABLE(g_run.entry), 0, -1);
            }
          }
          return G_SOURCE_REMOVE;
        },
        res);
  }).detach();
}

void on_entry_activate(GtkEntry* entry, gpointer ud G_GNUC_UNUSED) {
  submit_run_command(gtk_editable_get_text(GTK_EDITABLE(entry)), false);
}

gboolean on_run_key_pressed(GtkEventControllerKey* ctrl G_GNUC_UNUSED,
                            guint keyval,
                            guint keycode G_GNUC_UNUSED,
                            GdkModifierType state,
                            gpointer ud G_GNUC_UNUSED) {
  if (keyval == GDK_KEY_Escape) {
    ++g_run.launch_gen;
    run_dialog_close();
    return TRUE;
  }
  if (g_run.entry == nullptr)
    return FALSE;

  if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter ||
      keyval == GDK_KEY_ISO_Enter) {
    const bool ctrl = (state & GDK_CONTROL_MASK) != 0;
    const bool shift = (state & GDK_SHIFT_MASK) != 0;
    if (ctrl && shift) {
      // Ctrl+Shift+Enter: Run as Administrator (lpVerb = "runas").
      submit_run_command(gtk_editable_get_text(GTK_EDITABLE(g_run.entry)),
                         false, true);
      return TRUE;
    }
    if (ctrl) {
      submit_run_command(gtk_editable_get_text(GTK_EDITABLE(g_run.entry)),
                         true, false);
      return TRUE;
    }
    return FALSE;
  }

  if (keyval == GDK_KEY_Tab) {
    const std::string cur = gtk_editable_get_text(GTK_EDITABLE(g_run.entry));
    if (!cur.empty()) {
      // Filesystem path completion when input contains path separators or ~ / %ENV%.
      if (cur.find('\\') != std::string::npos ||
          cur.find('/') != std::string::npos ||
          cur[0] == '~' || cur[0] == '%') {
        const std::string completed = run_complete_filesystem_path(cur);
        if (!completed.empty() && completed != cur) {
          gtk_editable_set_text(GTK_EDITABLE(g_run.entry), completed.c_str());
          gtk_editable_set_position(GTK_EDITABLE(g_run.entry), -1);
          return TRUE;
        }
      }
      if (cur.find(' ') == std::string::npos) {
        load_history_once();
        const auto cands = collect_completion_candidates(cur);
        const std::string suffix = run_complete_prefix(cur, cands);
        if (!suffix.empty()) {
          const std::string next = cur + suffix;
          gtk_editable_set_text(GTK_EDITABLE(g_run.entry), next.c_str());
          gtk_editable_set_position(GTK_EDITABLE(g_run.entry), -1);
        }
      }
    }
    return TRUE;
  }

  if (keyval == GDK_KEY_Up || keyval == GDK_KEY_Down) {
    load_history_once();
    if (g_run.history.empty())
      return TRUE;
    const int n = static_cast<int>(g_run.history.size());
    if (g_run.history_cursor < 0)
      g_run.draft_before_history = gtk_editable_get_text(GTK_EDITABLE(g_run.entry));

    if (keyval == GDK_KEY_Up) {
      if (g_run.history_cursor < 0)
        g_run.history_cursor = n - 1;
      else if (g_run.history_cursor > 0)
        --g_run.history_cursor;
    } else {
      if (g_run.history_cursor >= 0 && g_run.history_cursor + 1 < n) {
        ++g_run.history_cursor;
      } else {
        g_run.history_cursor = -1;
      }
    }

    g_run.navigating_history = true;
    if (g_run.history_cursor >= 0) {
      gtk_editable_set_text(GTK_EDITABLE(g_run.entry),
                            g_run.history[g_run.history_cursor].c_str());
    } else {
      gtk_editable_set_text(GTK_EDITABLE(g_run.entry),
                            g_run.draft_before_history.c_str());
    }
    gtk_editable_set_position(GTK_EDITABLE(g_run.entry), -1);
    g_run.navigating_history = false;
    return TRUE;
  }

  return FALSE;
}

void on_run_destroy(GtkWidget* w G_GNUC_UNUSED, gpointer ud G_GNUC_UNUSED) {
  if (g_run.vd_listener_added) {
    vd::remove_change_listener(on_run_dialog_vd_changed, nullptr);
    g_run.vd_listener_added = false;
  }
  if (g_run.vd_guard_id != 0) {
    g_source_remove(g_run.vd_guard_id);
    g_run.vd_guard_id = 0;
  }
  g_run.show_pipeline.cancel(true);
  cancel_run_focus_loss_timer();
  g_run.opened_us = 0;
  if (g_run.hwnd != nullptr) {
    unsubclass_run_dialog_hwnd(g_run.hwnd);
    g_run.hwnd = nullptr;
  }
  g_run.target_monitor = nullptr;
  g_run.last_dlg_w = 0;
  g_run.last_dlg_h = 0;
  g_run.window = nullptr;
  g_run.entry = nullptr;
  g_run.desc_label = nullptr;
  g_run.plugin_providers_box = nullptr;
  g_run.history_cursor = -1;
}

gboolean idle_toggle_run_dialog(gpointer ud G_GNUC_UNUSED) {
  run_dialog_toggle();
  return G_SOURCE_REMOVE;
}

}  // namespace

bool split_run_command(const std::string& raw, RunCommandParts* out) {
  if (out == nullptr)
    return false;
  out->executable.clear();
  out->arguments.clear();

  const std::string trimmed = trim_copy(raw);
  if (trimmed.empty())
    return false;

  if (trimmed[0] == '"') {
    const size_t close = trimmed.find('"', 1);
    if (close == std::string::npos) {
      out->executable = trimmed.substr(1);
      return !out->executable.empty();
    }
    out->executable = trimmed.substr(1, close - 1);
    if (close + 1 < trimmed.size())
      out->arguments = trim_copy(trimmed.substr(close + 1));
    return !out->executable.empty();
  }

  const size_t sp = trimmed.find_first_of(" \t");
  if (sp == std::string::npos) {
    out->executable = trimmed;
    return true;
  }
  out->executable = trimmed.substr(0, sp);
  out->arguments = trim_copy(trimmed.substr(sp + 1));
  return true;
}

RunInternalAction classify_run_internal_command(const std::string& trimmed,
                                                 bool developer_mode) {
  // Core shell control & recovery commands are always available in Alt+F2
  // (including GNOME-standard `r` / `rt` / `debugexit` aliases) without
  // requiring Developer Mode so users can always restart/reload/quit cleanly.
  if (trimmed == "quit" || trimmed == "debugexit")
    return RunInternalAction::DebugExit;
  if (trimmed == "restart" || trimmed == "r")
    return RunInternalAction::RestartShell;
  if (trimmed == "reload" || trimmed == "rt")
    return RunInternalAction::ReloadTheme;
  if (trimmed == "settings")
    return RunInternalAction::OpenSettings;

  if (!developer_mode)
    return RunInternalAction::None;
  if (trimmed == "lg")
    return RunInternalAction::OpenLookingGlass;
  return RunInternalAction::None;
}

std::vector<std::string> run_history_add_item(std::vector<std::string> history,
                                              const std::string& cmd,
                                              size_t max_items) {
  const std::string trimmed = trim_copy(cmd);
  if (trimmed.empty())
    return history;

  history.erase(std::remove(history.begin(), history.end(), trimmed),
                history.end());
  history.push_back(trimmed);
  if (max_items > 0 && history.size() > max_items) {
    history.erase(history.begin(),
                  history.begin() +
                      static_cast<ptrdiff_t>(history.size() - max_items));
  }
  return history;
}

std::string run_complete_prefix(const std::string& prefix,
                                const std::vector<std::string>& candidates) {
  if (candidates.empty())
    return {};
  std::string common;
  bool any = false;
  for (const auto& c : candidates) {
    if (c.size() <= prefix.size())
      continue;
    bool match = true;
    for (size_t i = 0; i < prefix.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(c[i])) !=
          std::tolower(static_cast<unsigned char>(prefix[i]))) {
        match = false;
        break;
      }
    }
    if (!match)
      continue;
    if (!any) {
      common = c;
      any = true;
    } else {
      size_t k = prefix.size();
      while (k < common.size() && k < c.size() &&
             std::tolower(static_cast<unsigned char>(common[k])) ==
                 std::tolower(static_cast<unsigned char>(c[k]))) {
        ++k;
      }
      common.resize(k);
    }
  }
  if (!any || common.size() <= prefix.size())
    return {};
  return common.substr(prefix.size());
}

bool evaluate_run_calculator(const std::string& raw, std::string* out_result) {
  if (out_result != nullptr)
    out_result->clear();
  std::string s = trim_copy(raw);
  if (s.empty())
    return false;
  bool explicit_eq = false;
  if (s[0] == '=') {
    explicit_eq = true;
    s = trim_copy(s.substr(1));
  }
  if (s.empty())
    return false;

  bool has_digit = false;
  bool has_op = false;
  for (unsigned char c : s) {
    if (std::isdigit(c)) {
      has_digit = true;
    } else if (c == '+' || c == '-' || c == '*' || c == '/' || c == '%' ||
               c == '^') {
      has_op = true;
    } else if (c == '.' || c == '(' || c == ')' || std::isspace(c)) {
      continue;
    } else {
      return false;  // reject letters/paths/commands immediately
    }
  }
  if (!has_digit || (!explicit_eq && !has_op))
    return false;

  struct Parser {
    const std::string& src;
    size_t pos = 0;
    bool err = false;

    void skip_ws() {
      while (pos < src.size() && std::isspace(static_cast<unsigned char>(src[pos])))
        ++pos;
    }
    double parse_expr() {
      double lhs = parse_term();
      while (!err) {
        skip_ws();
        if (pos < src.size() && (src[pos] == '+' || src[pos] == '-')) {
          char op = src[pos++];
          double rhs = parse_term();
          lhs = (op == '+') ? (lhs + rhs) : (lhs - rhs);
        } else {
          break;
        }
      }
      return lhs;
    }
    double parse_term() {
      double lhs = parse_power();
      while (!err) {
        skip_ws();
        if (pos < src.size() &&
            (src[pos] == '*' || src[pos] == '/' || src[pos] == '%')) {
          char op = src[pos++];
          double rhs = parse_power();
          if (op == '*') {
            lhs *= rhs;
          } else if (op == '/') {
            if (std::fabs(rhs) < 1e-15) { err = true; return 0.0; }
            lhs /= rhs;
          } else {
            if (std::fabs(rhs) < 1e-15) { err = true; return 0.0; }
            lhs = std::fmod(lhs, rhs);
          }
        } else {
          break;
        }
      }
      return lhs;
    }
    double parse_power() {
      double base = parse_unary();
      skip_ws();
      if (!err && pos < src.size() && src[pos] == '^') {
        ++pos;
        double exp = parse_power();
        base = std::pow(base, exp);
      }
      return base;
    }
    double parse_unary() {
      skip_ws();
      if (pos < src.size() && src[pos] == '+') {
        ++pos;
        return parse_unary();
      }
      if (pos < src.size() && src[pos] == '-') {
        ++pos;
        return -parse_unary();
      }
      return parse_primary();
    }
    double parse_primary() {
      skip_ws();
      if (pos < src.size() && src[pos] == '(') {
        ++pos;
        double v = parse_expr();
        skip_ws();
        if (pos >= src.size() || src[pos] != ')') {
          err = true;
          return 0.0;
        }
        ++pos;
        return v;
      }
      size_t start = pos;
      bool saw_dot = false;
      while (pos < src.size() &&
             (std::isdigit(static_cast<unsigned char>(src[pos])) ||
              (!saw_dot && src[pos] == '.'))) {
        if (src[pos] == '.')
          saw_dot = true;
        ++pos;
      }
      if (pos == start) {
        err = true;
        return 0.0;
      }
      return std::strtod(src.substr(start, pos - start).c_str(), nullptr);
    }
  };

  Parser p{s, 0, false};
  const double val = p.parse_expr();
  p.skip_ws();
  if (p.err || p.pos != s.size() || !std::isfinite(val))
    return false;

  char buf[64];
  const double nearest = std::round(val);
  if (std::fabs(val - nearest) < 1e-9 && std::fabs(nearest) < 1e15) {
    std::snprintf(buf, sizeof(buf), "%.0f", nearest);
  } else {
    std::snprintf(buf, sizeof(buf), "%.10g", val);
  }
  if (out_result != nullptr)
    *out_result = buf;
  return true;
}

std::string run_complete_filesystem_path(const std::string& prefix) {
  if (prefix.empty())
    return {};
  std::wstring wpref = utf8_to_wide(prefix);
  if (wpref.empty())
    return {};
  // Expand leading ~ or %ENV% variables.
  if (wpref[0] == L'~' && (wpref.size() == 1 || wpref[1] == L'\\' || wpref[1] == L'/')) {
    wchar_t home[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
      wpref = std::wstring(home, n) + wpref.substr(1);
  } else if (wpref.find(L'%') != std::wstring::npos) {
    wchar_t expanded[1024] = {};
    DWORD n = ExpandEnvironmentStringsW(wpref.c_str(), expanded, 1024);
    if (n > 0 && n < 1024)
      wpref = expanded;
  }
  std::replace(wpref.begin(), wpref.end(), L'/', L'\\');

  const size_t slash = wpref.find_last_of(L'\\');
  if (slash == std::wstring::npos)
    return {};
  const std::wstring dir = wpref.substr(0, slash + 1);
  const std::wstring leaf = wpref.substr(slash + 1);
  const std::wstring pattern = dir + leaf + L"*";

  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE)
    return {};

  std::vector<std::string> matches;
  do {
    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
      continue;
    std::wstring full = dir + fd.cFileName;
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
      full.push_back(L'\\');
    const int need = WideCharToMultiByte(CP_UTF8, 0, full.c_str(),
                                         static_cast<int>(full.size()), nullptr,
                                         0, nullptr, nullptr);
    if (need > 0) {
      std::string u(static_cast<size_t>(need), '\0');
      WideCharToMultiByte(CP_UTF8, 0, full.c_str(),
                          static_cast<int>(full.size()), &u[0], need, nullptr,
                          nullptr);
      matches.push_back(std::move(u));
    }
    if (matches.size() >= 100)
      break;
  } while (FindNextFileW(h, &fd));
  FindClose(h);

  if (matches.empty())
    return {};
  if (matches.size() == 1)
    return matches[0];

  const int base_need = WideCharToMultiByte(CP_UTF8, 0, wpref.c_str(),
                                            static_cast<int>(wpref.size()),
                                            nullptr, 0, nullptr, nullptr);
  std::string base_utf8;
  if (base_need > 0) {
    base_utf8.resize(static_cast<size_t>(base_need));
    WideCharToMultiByte(CP_UTF8, 0, wpref.c_str(),
                        static_cast<int>(wpref.size()), &base_utf8[0],
                        base_need, nullptr, nullptr);
  }
  const std::string suffix = run_complete_prefix(base_utf8, matches);
  return suffix.empty() ? base_utf8 : (base_utf8 + suffix);
}

namespace {

struct ResolvedRunTarget {
  bool found = false;
  bool is_uri = false;
  bool is_direct_exe = false;
  std::wstring target;
};

bool has_exe_extension_ci(const std::wstring& path) {
  if (path.size() < 4)
    return false;
  const std::wstring ext = path.substr(path.size() - 4);
  return _wcsicmp(ext.c_str(), L".exe") == 0;
}

std::wstring expand_run_path_tokens(const std::wstring& raw) {
  if (raw.empty())
    return {};
  std::wstring s = raw;
  if (s[0] == L'~' && (s.size() == 1 || s[1] == L'\\' || s[1] == L'/')) {
    wchar_t home[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
      s = std::wstring(home, n) + s.substr(1);
  }
  if (s.find(L'%') != std::wstring::npos) {
    wchar_t expanded[1024] = {};
    const DWORD n = ExpandEnvironmentStringsW(s.c_str(), expanded, 1024);
    if (n > 0 && n < 1024)
      s.assign(expanded, n - 1);
  }
  return s;
}

bool is_registered_uri_scheme(const std::wstring& s) {
  const size_t colon = s.find(L':');
  if (colon == std::wstring::npos || colon < 2 || colon > 32)
    return false;
  if (!iswalpha(s[0]))
    return false;
  for (size_t i = 1; i < colon; ++i) {
    const wchar_t c = s[i];
    if (!iswalnum(c) && c != L'+' && c != L'-' && c != L'.')
      return false;
  }
  const std::wstring scheme = s.substr(0, colon);
  if (_wcsicmp(scheme.c_str(), L"http") == 0 ||
      _wcsicmp(scheme.c_str(), L"https") == 0 ||
      _wcsicmp(scheme.c_str(), L"ms-settings") == 0 ||
      _wcsicmp(scheme.c_str(), L"shell") == 0 ||
      _wcsicmp(scheme.c_str(), L"mailto") == 0 ||
      _wcsicmp(scheme.c_str(), L"file") == 0) {
    return true;
  }
  HKEY hk = nullptr;
  bool ok = false;
  if (RegOpenKeyExW(HKEY_CLASSES_ROOT, scheme.c_str(), 0, KEY_READ, &hk) ==
      ERROR_SUCCESS) {
    DWORD type = 0;
    DWORD cb = 0;
    if (RegQueryValueExW(hk, L"URL Protocol", nullptr, &type, nullptr, &cb) ==
        ERROR_SUCCESS) {
      ok = true;
    }
    RegCloseKey(hk);
  }
  return ok;
}

bool query_app_paths_registry(const std::wstring& exe_name,
                              std::wstring* out_path) {
  if (exe_name.empty() || exe_name.find_first_of(L"\\/:") != std::wstring::npos)
    return false;
  std::wstring key_names[2] = {exe_name, exe_name + L".exe"};
  const int count = has_exe_extension_ci(exe_name) ? 1 : 2;
  const HKEY roots[2] = {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
  for (int i = 0; i < count; ++i) {
    const std::wstring subkey =
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\" +
        key_names[i];
    for (HKEY root : roots) {
      wchar_t buf[1024] = {};
      DWORD cb = sizeof(buf);
      DWORD type = 0;
      if (RegGetValueW(root, subkey.c_str(), nullptr,
                       RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, &type, buf,
                       &cb) == ERROR_SUCCESS &&
          buf[0] != L'\0') {
        std::wstring p = expand_run_path_tokens(buf);
        if (p.size() >= 2 && p.front() == L'"' && p.back() == L'"')
          p = p.substr(1, p.size() - 2);
        if (!p.empty() &&
            GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
          if (out_path != nullptr)
            *out_path = std::move(p);
          return true;
        }
      }
    }
  }
  return false;
}

// Silently resolves a user-typed Run target before invoking Explorer's
// IShellDispatch2::ShellExecute (which lacks SEE_MASK_FLAG_NO_UI and would
// otherwise pop up a native "Windows cannot find '...'" modal dialog).
ResolvedRunTarget resolve_run_target_silently(const std::wstring& raw_target) {
  ResolvedRunTarget res{};
  const std::wstring expanded = expand_run_path_tokens(raw_target);
  if (expanded.empty())
    return res;

  if (is_registered_uri_scheme(expanded)) {
    res.found = true;
    res.is_uri = true;
    res.target = expanded;
    return res;
  }

  const DWORD attrs = GetFileAttributesW(expanded.c_str());
  if (attrs != INVALID_FILE_ATTRIBUTES) {
    res.found = true;
    res.is_direct_exe =
        ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) && has_exe_extension_ci(expanded);
    res.target = expanded;
    return res;
  }

  // SearchPathW checks WinOME's full PATH (including user/MSYS2 tools) and
  // System32 without ever displaying a Windows error dialog.
  static constexpr const wchar_t* kExts[] = {
      nullptr, L".exe", L".com", L".bat", L".cmd", L".msc", L".cpl"};
  wchar_t found_buf[1024] = {};
  for (const wchar_t* ext : kExts) {
    const DWORD n = SearchPathW(nullptr, expanded.c_str(), ext, 1024,
                                found_buf, nullptr);
    if (n > 0 && n < 1024) {
      res.found = true;
      res.target.assign(found_buf, n);
      res.is_direct_exe = has_exe_extension_ci(res.target);
      return res;
    }
  }

  std::wstring app_path;
  if (query_app_paths_registry(expanded, &app_path)) {
    res.found = true;
    res.target = std::move(app_path);
    res.is_direct_exe = has_exe_extension_ci(res.target);
    return res;
  }

  return res;
}

}  // namespace

bool execute_run_command_with_monitor(const std::string& raw_cmd,
                                      bool in_terminal,
                                      bool run_as_admin,
                                      const RunDialogCallbacks& cbs,
                                      HMONITOR target_mon,
                                      std::string* out_err) {
  if (out_err != nullptr)
    out_err->clear();

  const std::string trimmed = trim_copy(raw_cmd);
  if (trimmed.empty())
    return false;

  const bool dev_mode = get_config().developer_mode;
  const auto action = classify_run_internal_command(trimmed, dev_mode);
  if (action == RunInternalAction::None && !dev_mode &&
      classify_run_internal_command(trimmed, true) != RunInternalAction::None) {
    if (out_err != nullptr) {
      *out_err = tr("Enable Developer Mode in Settings to run this command",
                    "请先在设置中开启开发者模式以运行该指令");
    }
    return false;
  }
  switch (action) {
    case RunInternalAction::OpenLookingGlass:
      if (cbs.open_looking_glass && cbs.open_looking_glass())
        return true;
      if (out_err != nullptr)
        *out_err = "Looking Glass is unavailable";
      return false;
    case RunInternalAction::ReloadTheme:
      if (cbs.reload_theme && cbs.reload_theme())
        return true;
      if (out_err != nullptr)
        *out_err = "Theme reload failed";
      return false;
    case RunInternalAction::RestartShell:
      if (cbs.restart_shell) {
        cbs.restart_shell();
        return true;
      }
      if (out_err != nullptr)
        *out_err = "Shell restart unavailable";
      return false;
    case RunInternalAction::DebugExit:
      if (cbs.quit_shell) {
        cbs.quit_shell();
        return true;
      }
      if (out_err != nullptr)
        *out_err = "Debug exit unavailable";
      return false;
    case RunInternalAction::OpenSettings:
      if (cbs.open_settings) {
        cbs.open_settings();
        return true;
      }
      if (out_err != nullptr)
        *out_err = "Settings unavailable";
      return false;
    case RunInternalAction::None:
      break;
  }

  debug_append_log("run", std::string("[run] exec: ") + trimmed);

  // Plugin run.providers prefix dispatch (e.g. plugin registers app_filter="calc:"
  // under slot "run.providers" to handle matching Alt+F2 commands).
  {
    const auto providers =
        plugin_host_get_context_actions("run.providers", trimmed, trimmed);
    std::string lower_cmd = trimmed;
    for (char& c : lower_cmd)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const auto& act : providers) {
      if (act.app_filter.empty())
        continue;
      std::string pref = act.app_filter;
      for (char& c : pref)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (lower_cmd.rfind(pref, 0) == 0) {
        plugin_host_emit_context_action(act.plugin_id, "run.providers",
                                        act.action_id, trimmed, trimmed);
        return true;
      }
    }
  }

  const bool want_deelevate = should_deelevate_launch(
      is_process_elevated(), run_as_admin, get_config().deelevate_launched_apps);

  if (in_terminal) {
    const std::wstring wargs = L"/k " + utf8_to_wide(trimmed);
    if (want_deelevate) {
      const ResolvedRunTarget cmd_res = resolve_run_target_silently(L"cmd.exe");
      if (cmd_res.found && cmd_res.is_direct_exe) {
        if (create_process_deelevated(cmd_res.target, wargs, L"", SW_SHOWNORMAL))
          return true;
        // Do NOT silently fall back to an elevated High-IL cmd.exe when
        // de-elevation was requested; report the error inline instead.
        if (out_err != nullptr) {
          *out_err = std::string(tr("Failed to launch terminal at standard privilege: ",
                                    "无法以标准权限启动终端：")) +
                     format_win32_error_utf8(GetLastError());
        }
        return false;
      }
    }
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    if (target_mon != nullptr) {
      sei.fMask |= SEE_MASK_HMONITOR;
      sei.hMonitor = target_mon;
    }
    sei.lpVerb = run_as_admin ? L"runas" : L"open";
    sei.lpFile = L"cmd.exe";
    sei.lpParameters = wargs.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&sei))
      return true;
    if (out_err != nullptr)
      *out_err = format_win32_error_utf8(GetLastError());
    return false;
  }

  RunCommandParts parts;
  if (!split_run_command(trimmed, &parts))
    return false;

  const std::wstring wfile = utf8_to_wide(parts.executable);
  const std::wstring wargs = utf8_to_wide(parts.arguments);

  if (want_deelevate) {
    // Check unquoted full path with spaces first so Explorer never receives a
    // truncated prefix like "C:\Program".
    ResolvedRunTarget resolved{};
    std::wstring effective_args = wargs;
    if (!parts.arguments.empty()) {
      const std::wstring wfull = expand_run_path_tokens(utf8_to_wide(trimmed));
      const DWORD full_attrs = GetFileAttributesW(wfull.c_str());
      if (full_attrs != INVALID_FILE_ATTRIBUTES) {
        resolved.found = true;
        resolved.target = wfull;
        resolved.is_direct_exe = ((full_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) &&
                                 has_exe_extension_ci(wfull);
        effective_args.clear();
      }
    }
    if (!resolved.found)
      resolved = resolve_run_target_silently(wfile);

    if (resolved.found) {
      if (resolved.is_direct_exe) {
        if (create_process_deelevated(resolved.target, effective_args, L"",
                                      SW_SHOWNORMAL)) {
          return true;
        }
        const DWORD de_err = GetLastError();
        // Only fall through to ShellExecuteExW if the target binary's own
        // manifest explicitly requires elevation (ERROR_ELEVATION_REQUIRED).
        // Never silently inherit winome.exe's High-IL token for normal apps.
        if (de_err != ERROR_ELEVATION_REQUIRED) {
          if (out_err != nullptr) {
            *out_err = std::string(tr("Failed to launch at standard privilege: ",
                                      "无法以标准权限启动程序：")) +
                       format_win32_error_utf8(de_err);
          }
          return false;
        }
      } else if (shell_execute_deelevated(resolved.target, effective_args, L"",
                                          SW_SHOWNORMAL)) {
        return true;
      }
    }
  }

  SHELLEXECUTEINFOW sei{};
  sei.cbSize = sizeof(sei);
  sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
  if (target_mon != nullptr) {
    sei.fMask |= SEE_MASK_HMONITOR;
    sei.hMonitor = target_mon;
  }
  sei.lpVerb = run_as_admin ? L"runas" : L"open";
  sei.lpFile = wfile.c_str();
  sei.lpParameters = wargs.empty() ? nullptr : wargs.c_str();
  sei.nShow = SW_SHOWNORMAL;
  if (ShellExecuteExW(&sei))
    return true;

  const DWORD err = GetLastError();
  // Fall back to full-line path check (handles unquoted path with spaces).
  if (!parts.arguments.empty()) {
    const std::wstring wfull = expand_run_path_tokens(utf8_to_wide(trimmed));
    if (GetFileAttributesW(wfull.c_str()) != INVALID_FILE_ATTRIBUTES) {
      SHELLEXECUTEINFOW sei2{};
      sei2.cbSize = sizeof(sei2);
      sei2.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
      if (target_mon != nullptr) {
        sei2.fMask |= SEE_MASK_HMONITOR;
        sei2.hMonitor = target_mon;
      }
      sei2.lpVerb = run_as_admin ? L"runas" : L"open";
      sei2.lpFile = wfull.c_str();
      sei2.nShow = SW_SHOWNORMAL;
      if (ShellExecuteExW(&sei2))
        return true;
    }
  }

  if (out_err != nullptr) {
    const std::string sys_err = format_win32_error_utf8(err);
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
      *out_err = std::string(tr("Cannot find '", "找不到 '")) +
                 parts.executable + tr("': ", "'：") + sys_err;
    } else {
      *out_err = sys_err;
    }
  }
  return false;
}

bool execute_run_command_string_ex(const std::string& raw_cmd,
                                   bool in_terminal,
                                   bool run_as_admin,
                                   const RunDialogCallbacks& cbs,
                                   std::string* out_err) {
  HMONITOR target_mon = monitor_manager_monitor_for_widget(g_run.window);
  watch_launched_window_for_monitor(target_mon);
  return execute_run_command_with_monitor(raw_cmd, in_terminal, run_as_admin,
                                          cbs, target_mon, out_err);
}

bool execute_run_command_string(const std::string& raw_cmd,
                                bool in_terminal,
                                const RunDialogCallbacks& cbs,
                                std::string* out_err) {
  return execute_run_command_string_ex(raw_cmd, in_terminal, false, cbs,
                                       out_err);
}

void run_dialog_init(const RunDialogCallbacks& cbs) {
  g_run.cbs = cbs;
}

void refresh_run_plugin_providers_box() {
  if (g_run.plugin_providers_box == nullptr)
    return;
  const auto slots = plugin_host_snapshot_ui_slots("run.providers");
  rebuild_plugin_slot_box_gtk(
      g_run.plugin_providers_box, "run.providers", slots,
      PluginUiSurface::PopoverCard,
      [](const std::string& pid, const std::string& sl,
         const std::string& wid, const std::string& ev,
         const std::string& val) {
        plugin_host_emit_ui_event(pid, sl, wid, ev, val);
      });
}

void run_dialog_open_local() {
  if (g_run.cbs.close_popovers != nullptr)
    g_run.cbs.close_popovers();

  if (g_run.window != nullptr) {
    cancel_run_focus_loss_timer();
    g_run.target_monitor = active_monitor_for_run_dialog();
    g_run.opened_us = g_get_monotonic_time();
    if (!g_run.standalone_mode)
      refresh_run_plugin_providers_box();
    gtk_window_present(GTK_WINDOW(g_run.window));
    keep_run_dialog_visible_on_active_vd(-1, true);
    if (g_run.entry != nullptr) {
      gtk_editable_set_text(GTK_EDITABLE(g_run.entry), "");
      gtk_widget_grab_focus(g_run.entry);
    }
    set_description_status(default_hint_text(), false);
    return;
  }

  ensure_run_css();
  load_history_once();
  g_run.history_cursor = -1;

  GtkWidget* dlg = gtk_window_new();
  g_run.window = dlg;
  gtk_widget_set_name(dlg, "winomeRunDialogWindow");
  gtk_window_set_title(GTK_WINDOW(dlg), tr("Run a Command", "运行命令"));
  gtk_window_set_decorated(GTK_WINDOW(dlg), FALSE);
  gtk_window_set_resizable(GTK_WINDOW(dlg), FALSE);
  install_bundled_fonts(dlg);

  // Leave generous transparent margin (especially 56px bottom) so .modal-dialog's
  // `box-shadow: 0 12px 32px rgba(0,0,0,0.45)` never clips at the window edge (#54).
  GtkWidget* wrap = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_margin_top(wrap, 28);
  gtk_widget_set_margin_bottom(wrap, 56);
  gtk_widget_set_margin_start(wrap, 40);
  gtk_widget_set_margin_end(wrap, 40);

  GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class(box, "modal-dialog");
  gtk_widget_add_css_class(box, "run-dialog");

  GtkWidget* content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_add_css_class(content, "modal-dialog-content-box");

  GtkWidget* msg_content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
  gtk_widget_add_css_class(msg_content, "message-dialog-content");

  GtkWidget* title_lbl =
      gtk_label_new(tr("Run a Command", "运行命令"));
  gtk_widget_add_css_class(title_lbl, "message-dialog-title");
  gtk_widget_set_halign(title_lbl, GTK_ALIGN_CENTER);
  gtk_label_set_justify(GTK_LABEL(title_lbl), GTK_JUSTIFY_CENTER);
  gtk_label_set_xalign(GTK_LABEL(title_lbl), 0.5f);
  gtk_box_append(GTK_BOX(msg_content), title_lbl);

  GtkWidget* entry = gtk_entry_new();
  g_run.entry = entry;
  gtk_widget_add_css_class(entry, "run-dialog-entry");
  gtk_widget_set_hexpand(entry, TRUE);
  g_signal_connect(entry, "changed", G_CALLBACK(on_entry_changed), nullptr);
  g_signal_connect(entry, "activate", G_CALLBACK(on_entry_activate), nullptr);
  gtk_box_append(GTK_BOX(msg_content), entry);

  GtkWidget* desc = gtk_label_new(default_hint_text().c_str());
  g_run.desc_label = desc;
  gtk_widget_add_css_class(desc, "run-dialog-description");
  gtk_label_set_xalign(GTK_LABEL(desc), 0.0f);
  gtk_label_set_wrap(GTK_LABEL(desc), TRUE);
  gtk_label_set_wrap_mode(GTK_LABEL(desc), PANGO_WRAP_WORD_CHAR);
  gtk_box_append(GTK_BOX(msg_content), desc);

  GtkWidget* prov_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  g_run.plugin_providers_box = prov_box;
  gtk_widget_set_visible(prov_box, FALSE);
  gtk_box_append(GTK_BOX(msg_content), prov_box);
  if (!g_run.standalone_mode)
    refresh_run_plugin_providers_box();

  gtk_box_append(GTK_BOX(content), msg_content);
  gtk_box_append(GTK_BOX(box), content);
  gtk_box_append(GTK_BOX(wrap), box);

  GtkEventController* key_ctrl = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(key_ctrl, GTK_PHASE_CAPTURE);
  g_signal_connect(key_ctrl, "key-pressed",
                   G_CALLBACK(on_run_key_pressed), nullptr);
  gtk_widget_add_controller(dlg, key_ctrl);
  g_signal_connect(dlg, "destroy", G_CALLBACK(on_run_destroy), nullptr);
  g_signal_connect(dlg, "notify::is-active",
                   G_CALLBACK(on_run_notify_is_active), nullptr);
  g_run.opened_us = g_get_monotonic_time();

  g_run.target_monitor = active_monitor_for_run_dialog();
  GtkWidget* scale_bin = winome_ui_scale_bin_new(wrap);
  gtk_window_set_child(GTK_WINDOW(dlg), scale_bin);
  winome_ui_scale_bin_sync_for_monitor(scale_bin, g_run.target_monitor);

  int min_w = 0, nat_w = 420;
  int min_h = 0, nat_h = 160;
  gtk_widget_measure(scale_bin, GTK_ORIENTATION_HORIZONTAL, -1,
                     &min_w, &nat_w, nullptr, nullptr);
  const int dlg_w = std::max(nat_w, min_w);
  gtk_widget_measure(scale_bin, GTK_ORIENTATION_VERTICAL, dlg_w,
                     &min_h, &nat_h, nullptr, nullptr);
  const int dlg_h = std::max(nat_h, min_h);
  gtk_window_set_default_size(GTK_WINDOW(dlg), dlg_w, dlg_h);

  if (!g_run.standalone_mode && !g_run.vd_listener_added) {
    vd::add_change_listener(on_run_dialog_vd_changed, nullptr);
    g_run.vd_listener_added = true;
  }

  ShellOverlayShowConfig show_cfg{};
  show_cfg.band = ShellLayerBand::L1_EmergencyModal;
  show_cfg.sub_order = shell_layer_sub::kL1ModalDialog;
  show_cfg.monitor = g_run.target_monitor;
  show_cfg.activate_foreground = true;
  show_cfg.pin_virtual_desktop = !g_run.standalone_mode;
  show_cfg.compute_rect = [dlg, dlg_w, dlg_h](HWND hwnd, RECT* out_rc) {
    return prepare_run_dialog_rect(dlg, hwnd, dlg_w, dlg_h, out_rc);
  };
  show_cfg.on_revealed = [](HWND /*hwnd*/) {
    if (g_run.window != nullptr && gtk_widget_get_visible(g_run.window)) {
      gtk_window_present(GTK_WINDOW(g_run.window));
      if (g_run.entry != nullptr)
        gtk_widget_grab_focus(g_run.entry);
    }
  };
  g_run.show_pipeline.begin_show(dlg, show_cfg);
}

void run_dialog_close_local() {
  if (g_run.window != nullptr)
    gtk_window_destroy(GTK_WINDOW(g_run.window));
}

void run_dialog_toggle_local() {
  if (g_run.window != nullptr)
    run_dialog_close_local();
  else
    run_dialog_open_local();
}

bool spawn_run_dialog_helper_process(bool open_immediately) {
  const int64_t now_us = g_get_monotonic_time();
  const int64_t prev_us =
      g_run.last_helper_spawn_us.load(std::memory_order_acquire);
  if (prev_us > 0 && (now_us - prev_us) < 250000LL)
    return true;
  g_run.last_helper_spawn_us.store(now_us, std::memory_order_release);

  wchar_t exe_buf[MAX_PATH * 2] = {};
  const DWORD n = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH * 2);
  if (n == 0 || n >= MAX_PATH * 2)
    return false;

  std::wstring cmd = L"\"";
  cmd.append(exe_buf, n);
  cmd += L"\" ";
  cmd += build_run_dialog_helper_args(GetCurrentProcessId(), open_immediately,
                                      is_safe_mode());
  std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
  cmd_mut.push_back(L'\0');

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  const DWORD base_flags =
      DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW;
  BOOL ok = CreateProcessW(exe_buf, cmd_mut.data(), nullptr, nullptr, FALSE,
                           base_flags | CREATE_BREAKAWAY_FROM_JOB, nullptr,
                           nullptr, &si, &pi);
  if (!ok) {
    ok = CreateProcessW(exe_buf, cmd_mut.data(), nullptr, nullptr, FALSE,
                        base_flags, nullptr, nullptr, &si, &pi);
  }
  if (!ok)
    return false;
  AllowSetForegroundWindow(pi.dwProcessId);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}

bool post_to_run_dialog_helper(UINT msg, bool spawn_if_missing) {
  HWND host = FindWindowW(kRunDialogHostClass, nullptr);
  if (host != nullptr && IsWindow(host)) {
    DWORD pid = 0;
    GetWindowThreadProcessId(host, &pid);
    if (pid != 0)
      AllowSetForegroundWindow(pid);
    return PostMessageW(host, msg, 0, 0) != FALSE;
  }
  if (!spawn_if_missing)
    return false;
  return spawn_run_dialog_helper_process(true);
}

void run_dialog_open() {
  if (g_run.standalone_mode) {
    run_dialog_open_local();
    return;
  }
  if (!post_to_run_dialog_helper(kMsgRunHelperOpen, true))
    run_dialog_open_local();
}

void run_dialog_close() {
  if (g_run.standalone_mode) {
    run_dialog_close_local();
    return;
  }
  post_to_run_dialog_helper(kMsgRunHelperClose, false);
  run_dialog_close_local();
}

void run_dialog_toggle() {
  if (g_run.standalone_mode) {
    run_dialog_toggle_local();
    return;
  }
  if (!post_to_run_dialog_helper(kMsgRunHelperToggle, true))
    run_dialog_toggle_local();
}

void run_dialog_toggle_async() {
  if (g_run.standalone_mode) {
    g_main_context_invoke(nullptr, idle_toggle_run_dialog, nullptr);
    return;
  }
  // Dispatch directly from the independent hotkey thread to the isolated
  // `--run-dialog` helper process WITHOUT touching winome.exe's main GTK4
  // thread, so Alt+F2 stays responsive even if the main shell UI is stalled.
  if (!post_to_run_dialog_helper(kMsgRunHelperToggle, true))
    g_main_context_invoke(nullptr, idle_toggle_run_dialog, nullptr);
}

void run_dialog_shutdown_helper() {
  post_to_run_dialog_helper(kMsgRunHelperExit, false);
}

namespace {

bool query_run_dialog_light_theme() {
  const auto& cfg = get_config();
  if (cfg.shell_theme_mode == "light")
    return true;
  if (cfg.shell_theme_mode != "auto")
    return false;
  DWORD val = 0;
  DWORD sz = sizeof(val);
  if (RegGetValueW(
          HKEY_CURRENT_USER,
          L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
          L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &val,
          &sz) == ERROR_SUCCESS) {
    return val != 0;
  }
  return false;
}

void standalone_load_shell_theme_css() {
  GdkDisplay* disp = gdk_display_get_default();
  if (disp == nullptr)
    return;
  static GtkCssProvider* s_theme_prov = nullptr;
  if (s_theme_prov == nullptr) {
    s_theme_prov = gtk_css_provider_new();
    gtk_style_context_add_provider_for_display(
        disp, GTK_STYLE_PROVIDER(s_theme_prov),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  }
  gtk_css_provider_load_from_resource(s_theme_prov,
                                      "/org/winome/theme/gnome-shell-gtk4.css");
  static GtkCssProvider* s_light_prov = nullptr;
  if (s_light_prov == nullptr) {
    s_light_prov = gtk_css_provider_new();
    gtk_style_context_add_provider_for_display(
        disp, GTK_STYLE_PROVIDER(s_light_prov),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 2);
  }
  if (query_run_dialog_light_theme()) {
    static const char* kLightCss = R"(
window#winomeRunDialogWindow {
  color: #1e1e22;
}
.modal-dialog {
  background-color: #fafafa;
  color: #1e1e22;
  border: 1px solid rgba(0, 0, 0, 0.14);
  box-shadow: 0 12px 32px 0 rgba(0, 0, 0, 0.24);
}
.modal-dialog label {
  color: #111114;
}
.modal-dialog.run-dialog entry.run-dialog-entry {
  background-color: rgba(0, 0, 0, 0.08);
  color: #111114;
  caret-color: #111114;
}
.modal-dialog.run-dialog entry.run-dialog-entry:hover {
  background-color: rgba(0, 0, 0, 0.11);
  color: #111114;
}
.modal-dialog.run-dialog entry.run-dialog-entry:focus,
.modal-dialog.run-dialog entry.run-dialog-entry:focus-within {
  background-color: #ffffff;
  color: #111114;
  box-shadow: inset 0 0 0 2px @winome_focus_ring;
}
.modal-dialog.run-dialog .run-dialog-description {
  color: rgba(30, 30, 34, 0.72);
}
.modal-dialog.run-dialog .run-dialog-description.run-dialog-error-text {
  color: #c01c28;
}
)";
    gtk_css_provider_load_from_string(s_light_prov, kLightCss);
  } else {
    gtk_css_provider_load_from_string(s_light_prov, "");
  }
}

bool standalone_spawn_fresh_shell(DWORD wait_pid, bool safe_mode) {
  wchar_t exe_buf[MAX_PATH * 2] = {};
  const DWORD n = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH * 2);
  if (n == 0 || n >= MAX_PATH * 2)
    return false;
  std::wstring exe_dir(exe_buf, n);
  const size_t sep = exe_dir.find_last_of(L"\\/");
  if (sep != std::wstring::npos)
    exe_dir.resize(sep);
  else
    exe_dir.clear();

  std::wstring cmd = L"\"";
  cmd.append(exe_buf, n);
  cmd += L"\"";
  if (wait_pid != 0) {
    cmd += L" --after-pid ";
    cmd += std::to_wstring(wait_pid);
  }
  if (safe_mode)
    cmd += L" --safe-mode";
  std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
  cmd_mut.push_back(L'\0');

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  const DWORD base_flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
  const wchar_t* cwd = exe_dir.empty() ? nullptr : exe_dir.c_str();
  BOOL ok = CreateProcessW(exe_buf, cmd_mut.data(), nullptr, nullptr, FALSE,
                           base_flags | CREATE_BREAKAWAY_FROM_JOB, nullptr,
                           cwd, &si, &pi);
  if (!ok) {
    ok = CreateProcessW(exe_buf, cmd_mut.data(), nullptr, nullptr, FALSE,
                        base_flags, nullptr, cwd, &si, &pi);
  }
  if (ok) {
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
  }
  return false;
}

void standalone_stop_shell_with_rescue(DWORD shell_pid, bool relaunch_after) {
  g_run.standalone_terminating.store(true, std::memory_order_release);
  g_run.standalone_rescue_active.store(true, std::memory_order_release);
  const bool safe_mode = g_run.parent_safe_mode;
  auto restore_cb = g_run.emergency_restore_cb;

  // Hide the Run Dialog window immediately; keep the standalone helper process
  // alive until the rescue thread finishes stopping the old shell AND spawning
  // the replacement winome.exe (parent on_shutdown() posts kMsgRunHelperExit,
  // which must NOT terminate this helper mid-restart).
  g_idle_add(
      +[](gpointer) -> gboolean {
        run_dialog_close_local();
        return G_SOURCE_REMOVE;
      },
      nullptr);

  std::thread([shell_pid, relaunch_after, safe_mode, restore_cb] {
    // 1. Try graceful quit via control HWND and Named Pipe IPC (short timeout
    //    so a deadlocked main shell never stalls recovery).
    if (HWND ctrl = FindWindowW(kMainControlWindowClass, nullptr))
      PostMessageW(ctrl, kMainCmdQuit, 0, 0);
    std::string resp;
    ipc_query_running_shell("{\"cmd\":\"quit\"}", &resp, 600);

    // 2. Wait up to 6.0s for clean shutdown (multi-monitor TrayHost + AppBar +
    //    taskbar restore can take ~2-4s); if still alive, the main shell is
    //    frozen — force-restore taskbar/workarea (clearing recovery.dat) and
    //    terminate cleanly.
    bool still_alive = false;
    if (shell_pid != 0 && shell_pid != GetCurrentProcessId()) {
      HANDLE hp = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, shell_pid);
      if (hp != nullptr) {
        DWORD wrc = WaitForSingleObject(hp, 6000);
        if (wrc != WAIT_OBJECT_0) {
          if (restore_cb != nullptr)
            restore_cb();
          else
            NativeTaskbar::restore_emergency_no_join();
          TerminateProcess(hp, 0);
          wrc = WaitForSingleObject(hp, 1000);
          still_alive = (wrc != WAIT_OBJECT_0);
        }
        CloseHandle(hp);
      }
    }

    if (relaunch_after) {
      // Brief settle so the old shell's --watchdog observes the clean exit
      // before the replacement winome.exe creates a fresh recovery.dat.
      if (!still_alive)
        Sleep(150);
      standalone_spawn_fresh_shell(still_alive ? shell_pid : 0, safe_mode);
    } else if (restore_cb != nullptr) {
      // Ensure desktop workarea & taskbar are restored even if shell was gone.
      if (FindWindowW(kMainControlWindowClass, nullptr) == nullptr)
        restore_cb();
    }

    g_run.standalone_rescue_active.store(false, std::memory_order_release);
    g_idle_add(
        +[](gpointer) -> gboolean {
          if (g_run.standalone_loop != nullptr &&
              g_main_loop_is_running(g_run.standalone_loop)) {
            g_main_loop_quit(g_run.standalone_loop);
          }
          return G_SOURCE_REMOVE;
        },
        nullptr);
  }).detach();
}

void standalone_open_settings_direct() {
  std::thread([] {
    std::string resp;
    if (ipc_query_running_shell("{\"cmd\":\"settings.open\"}", &resp, 500) &&
        resp.find("\"ok\":true") != std::string::npos) {
      return;
    }
    wchar_t exe_buf[MAX_PATH * 2] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH * 2);
    if (n == 0 || n >= MAX_PATH * 2)
      return;
    std::wstring dir(exe_buf, n);
    const size_t sep = dir.find_last_of(L"\\/");
    if (sep == std::wstring::npos)
      return;
    const std::wstring settings_exe = dir.substr(0, sep + 1) + L"winome-settings.exe";
    if (GetFileAttributesW(settings_exe.c_str()) == INVALID_FILE_ATTRIBUTES)
      return;
    std::wstring cmd = L"\"" + settings_exe + L"\"";
    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(settings_exe.c_str(), cmd_mut.data(), nullptr, nullptr,
                       FALSE, CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &si,
                       &pi)) {
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
    }
  }).detach();
}

LRESULT CALLBACK standalone_host_wndproc(HWND hwnd, UINT msg,
                                         WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case kMsgRunHelperToggle:
      g_idle_add(
          +[](gpointer) -> gboolean {
            run_dialog_toggle_local();
            return G_SOURCE_REMOVE;
          },
          nullptr);
      return 0;
    case kMsgRunHelperOpen:
      g_idle_add(
          +[](gpointer) -> gboolean {
            run_dialog_open_local();
            return G_SOURCE_REMOVE;
          },
          nullptr);
      return 0;
    case kMsgRunHelperClose:
      g_idle_add(
          +[](gpointer) -> gboolean {
            run_dialog_close_local();
            return G_SOURCE_REMOVE;
          },
          nullptr);
      return 0;
    case kMsgRunHelperExit:
      // If this helper is currently executing an Alt+F2 `r`/`restart` or
      // `debugexit` rescue sequence, do NOT terminate early when parent
      // winome.exe runs on_shutdown()->run_dialog_shutdown_helper() or the
      // detached rescue thread will be killed before spawning the new shell.
      if (g_run.standalone_rescue_active.load(std::memory_order_acquire)) {
        g_idle_add(
            +[](gpointer) -> gboolean {
              run_dialog_close_local();
              return G_SOURCE_REMOVE;
            },
            nullptr);
        return 0;
      }
      g_run.standalone_terminating.store(true, std::memory_order_release);
      g_idle_add(
          +[](gpointer) -> gboolean {
            run_dialog_close_local();
            if (g_run.standalone_loop != nullptr &&
                g_main_loop_is_running(g_run.standalone_loop)) {
              g_main_loop_quit(g_run.standalone_loop);
            }
            return G_SOURCE_REMOVE;
          },
          nullptr);
      return 0;
    default:
      return DefWindowProcW(hwnd, msg, wParam, lParam);
  }
}

}  // namespace

int run_standalone_run_dialog_main(DWORD shell_pid,
                                   bool open_immediately,
                                   bool safe_mode,
                                   void (*emergency_restore_cb)()) {
  set_process_dpi_aware();
  set_safe_mode(safe_mode);

  // Single-instance guard so rapid double Alt+F2 presses during cold start
  // forward to the first helper instead of opening two Run Dialogs.
  HANDLE single_mtx = CreateMutexW(nullptr, FALSE, kRunDialogHelperMutex);
  if (single_mtx != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
    if (open_immediately) {
      for (int i = 0; i < 40; ++i) {
        if (HWND host = FindWindowW(kRunDialogHostClass, nullptr)) {
          DWORD pid = 0;
          GetWindowThreadProcessId(host, &pid);
          if (pid != 0)
            AllowSetForegroundWindow(pid);
          PostMessageW(host, kMsgRunHelperOpen, 0, 0);
          break;
        }
        Sleep(20);
      }
    }
    CloseHandle(single_mtx);
    return 0;
  }

  if (g_getenv("DBUS_SESSION_BUS_ADDRESS") == nullptr)
    g_setenv("DBUS_SESSION_BUS_ADDRESS", "disabled:", FALSE);
  if (g_getenv("GTK_USE_PORTAL") == nullptr)
    g_setenv("GTK_USE_PORTAL", "0", FALSE);
  if (g_getenv("GTK_A11Y") == nullptr)
    g_setenv("GTK_A11Y", "none", FALSE);
#if GTK_CHECK_VERSION(4, 18, 0)
  gtk_disable_portals();
#endif
  (void)get_config();
  gtk_init();
  apply_font_profile_from_config();
  standalone_load_shell_theme_css();
  ensure_run_css();

  g_run.standalone_mode = true;
  g_run.parent_shell_pid = shell_pid;
  g_run.parent_safe_mode = safe_mode;
  g_run.emergency_restore_cb = emergency_restore_cb;
  g_run.standalone_terminating.store(false, std::memory_order_release);
  g_run.standalone_rescue_active.store(false, std::memory_order_release);

  RunDialogCallbacks cbs{};
  cbs.open_looking_glass = +[]() -> bool {
    std::thread([] {
      std::string resp;
      ipc_query_running_shell("{\"cmd\":\"looking_glass.open\"}", &resp, 800);
    }).detach();
    return true;
  };
  cbs.reload_theme = +[]() -> bool {
    standalone_load_shell_theme_css();
    std::thread([] {
      std::string resp;
      ipc_query_running_shell("{\"cmd\":\"theme.reload\"}", &resp, 800);
    }).detach();
    return true;
  };
  cbs.restart_shell = +[]() {
    standalone_stop_shell_with_rescue(g_run.parent_shell_pid, true);
  };
  cbs.quit_shell = +[]() {
    standalone_stop_shell_with_rescue(g_run.parent_shell_pid, false);
  };
  cbs.open_settings = standalone_open_settings_direct;
  g_run.cbs = cbs;

  HINSTANCE inst = GetModuleHandleW(nullptr);
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = standalone_host_wndproc;
  wc.hInstance = inst;
  wc.lpszClassName = kRunDialogHostClass;
  RegisterClassExW(&wc);
  g_run.standalone_host_hwnd = CreateWindowExW(
      0, kRunDialogHostClass, L"WINOME Run Dialog Host", WS_POPUP, 0, 0, 0, 0,
      nullptr, nullptr, inst, nullptr);

  g_run.standalone_loop = g_main_loop_new(nullptr, FALSE);

  // Auto-exit helper if parent winome.exe exits normally (unless we are
  // actively performing a restart rescue ourselves).
  std::thread parent_watch;
  if (shell_pid != 0 && shell_pid != GetCurrentProcessId()) {
    HANDLE parent_h = OpenProcess(SYNCHRONIZE, FALSE, shell_pid);
    if (parent_h != nullptr) {
      parent_watch = std::thread([parent_h] {
        WaitForSingleObject(parent_h, INFINITE);
        CloseHandle(parent_h);
        if (!g_run.standalone_terminating.load(std::memory_order_acquire)) {
          g_idle_add(
              +[](gpointer) -> gboolean {
                run_dialog_close_local();
                if (g_run.standalone_loop != nullptr &&
                    g_main_loop_is_running(g_run.standalone_loop)) {
                  g_main_loop_quit(g_run.standalone_loop);
                }
                return G_SOURCE_REMOVE;
              },
              nullptr);
        }
      });
      parent_watch.detach();
    }
  }

  if (open_immediately) {
    g_idle_add(
        +[](gpointer) -> gboolean {
          run_dialog_open_local();
          return G_SOURCE_REMOVE;
        },
        nullptr);
  }

  g_main_loop_run(g_run.standalone_loop);

  run_dialog_close_local();
  if (g_run.standalone_host_hwnd != nullptr) {
    DestroyWindow(g_run.standalone_host_hwnd);
    g_run.standalone_host_hwnd = nullptr;
  }
  UnregisterClassW(kRunDialogHostClass, inst);
  g_main_loop_unref(g_run.standalone_loop);
  g_run.standalone_loop = nullptr;
  g_run.standalone_mode = false;
  if (single_mtx != nullptr)
    CloseHandle(single_mtx);
  return 0;
}

}  // namespace winome
