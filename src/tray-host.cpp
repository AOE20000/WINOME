// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Self-hosted Shell_TrayWnd system tray receiver on a dedicated Win32 message
// thread. Eliminates UIA probing of Explorer's hidden taskbar, delivers 0ms
// native tray clicks/menus with accurate Shell_NotifyIconGetRect anchoring,
// and supports WeChat/WeCom blinking icons (hIcon=0 off-frames).

#include "tray-host.h"

#include "native-taskbar.h"

#include <glib.h>
#include <shellapi.h>
#include <shlwapi.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace winome {
namespace {

constexpr const wchar_t* kShellTrayClass = L"Shell_TrayWnd";
constexpr const wchar_t* kTrayNotifyClass = L"TrayNotifyWnd";
constexpr UINT kMsgExplorerGone = WM_APP + 10;
constexpr UINT kMsgAnnounceMissing = WM_APP + 11;
constexpr UINT kMsgSyncPanelRect = WM_APP + 12;
constexpr UINT kMsgReleaseAndQuit = WM_APP + 13;

constexpr UINT_PTR kTimerSync = 1;
constexpr UINT_PTR kTimerHostBack = 2;
constexpr UINT_PTR kTimerPrune = 3;
constexpr UINT_PTR kTimerRecatch = 4;

#ifndef MSGFLT_ALLOW
#define MSGFLT_ALLOW 1
#endif

struct HostedIcon {
  uint64_t id = 0;
  HWND hwnd = nullptr;
  uint32_t uid = 0;
  uint32_t cb_msg = 0;
  uint32_t version = 0;
  DWORD pid = 0;
  std::array<uint8_t, 16> guid{};
  bool has_guid = false;
  bool hidden = false;
  bool has_icon = false;
  bool blink_blank = false;
  bool attention_active = false;
  uint64_t attention_until_ms = 0;
  HICON hicon = nullptr;
  int icon_w = 0;
  int icon_h = 0;
  std::vector<uint8_t> rgba_pixels;
  std::string tip_utf8;
  std::string exe_base;
};

struct TrayListener {
  SystrayChangedCallback cb = nullptr;
  void* user_data = nullptr;
};

struct TrayHostState {
  std::mutex data_mu;
  std::vector<HostedIcon> icons;
  std::vector<TrayListener> listeners;
  TrayTaskbandSkipSet skip_set;
  RECT anchor_rect{};
  bool has_anchor_rect = false;
  HWND primary_panel_hwnd = nullptr;

  // Double-click state for tray_host_activate_item.
  HWND last_click_hwnd = nullptr;
  uint32_t last_click_uid = 0;
  DWORD last_click_tick = 0;

  // Worker-thread window handles & Explorer lifecycle tracking.
  std::atomic<HWND> host_hwnd{nullptr};
  std::atomic<HWND> ctrl_hwnd{nullptr};
  HWND notify_hwnd = nullptr;
  UINT msg_shellhook = 0;
  UINT msg_taskbar_created = 0;
  DWORD watched_explorer_pid = 0;
  uint64_t host_wait_due_ms = 0;
  bool host_wait_was_ready = false;
  RECT last_synced_host_rect{};
  RECT last_synced_notify_rect{};

  std::atomic<bool> stopping{false};
  std::atomic<bool> active{false};
  std::atomic<bool> idle_notify_queued{false};
  std::atomic<bool> attention_timer_queued{false};
  std::atomic<uint64_t> last_self_announce_ms{0};

  HANDLE ready_event = nullptr;
  HANDLE done_event = nullptr;
  HANDLE watch_stop_event = nullptr;
  std::mutex watch_mu;
  std::thread watch_thread;

  ~TrayHostState() {
    for (auto& ic : icons) {
      if (ic.hicon != nullptr) {
        DestroyIcon(ic.hicon);
        ic.hicon = nullptr;
      }
    }
    if (ready_event != nullptr) {
      CloseHandle(ready_event);
      ready_event = nullptr;
    }
    if (done_event != nullptr) {
      CloseHandle(done_event);
      done_event = nullptr;
    }
    if (watch_stop_event != nullptr) {
      CloseHandle(watch_stop_event);
      watch_stop_event = nullptr;
    }
  }
};

std::mutex g_host_mu;
std::shared_ptr<TrayHostState> g_host_state;
std::thread g_host_thread;
HWND g_pending_panel_hwnd = nullptr;

uint64_t mono_ms_u64() {
  return static_cast<uint64_t>(GetTickCount64());
}

std::string wide_to_utf8_local(const std::wstring& w) {
  if (w.empty())
    return {};
  const int need = WideCharToMultiByte(
      CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr,
      nullptr);
  if (need <= 0)
    return {};
  std::string out(static_cast<size_t>(need), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                      out.data(), need, nullptr, nullptr);
  return out;
}

std::string lower_ascii_local(std::string s) {
  for (char& c : s)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string query_exe_basename_lower(DWORD pid) {
  if (pid == 0)
    return {};
  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (proc == nullptr)
    return {};
  wchar_t path[MAX_PATH * 2] = {};
  DWORD len = MAX_PATH * 2;
  std::wstring full;
  if (QueryFullProcessImageNameW(proc, 0, path, &len) != 0 && len > 0)
    full.assign(path, len);
  CloseHandle(proc);
  if (full.empty())
    return {};
  const size_t sep = full.find_last_of(L"\\/");
  const std::wstring base =
      (sep != std::wstring::npos) ? full.substr(sep + 1) : full;
  return lower_ascii_local(wide_to_utf8_local(base));
}

std::string strip_exe_suffix(const std::string& exe) {
  if (exe.size() > 4 &&
      _stricmp(exe.c_str() + exe.size() - 4, ".exe") == 0) {
    return exe.substr(0, exe.size() - 4);
  }
  return exe;
}

DWORD window_pid_local(HWND hwnd) {
  if (hwnd == nullptr)
    return 0;
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  return pid;
}

// Find Explorer's real Shell_TrayWnd (always skipping our own host HWND and PID).
HWND find_explorer_shell_tray(HWND own_host) {
  const DWORD self_pid = GetCurrentProcessId();
  HWND cur = nullptr;
  while ((cur = FindWindowExW(nullptr, cur, kShellTrayClass, nullptr)) !=
         nullptr) {
    if (cur == own_host)
      continue;
    DWORD pid = 0;
    GetWindowThreadProcessId(cur, &pid);
    if (pid != 0 && pid != self_pid)
      return cur;
  }
  return nullptr;
}

// Convert HICON into straight RGBA8888 pixel buffer.
bool extract_hicon_rgba(HICON hicon,
                        int* out_w,
                        int* out_h,
                        std::vector<uint8_t>* out_rgba) {
  if (hicon == nullptr || out_w == nullptr || out_h == nullptr ||
      out_rgba == nullptr) {
    return false;
  }
  ICONINFO ii{};
  if (!GetIconInfo(hicon, &ii))
    return false;

  int w = 0;
  int h = 0;
  BITMAP bm{};
  if (ii.hbmColor != nullptr &&
      GetObjectW(ii.hbmColor, sizeof(bm), &bm) == sizeof(bm)) {
    w = bm.bmWidth;
    h = std::abs(bm.bmHeight);
  } else if (ii.hbmMask != nullptr &&
             GetObjectW(ii.hbmMask, sizeof(bm), &bm) == sizeof(bm)) {
    w = bm.bmWidth;
    h = std::abs(bm.bmHeight) / 2;
  }
  if (w <= 0 || h <= 0 || w > 256 || h > 256) {
    if (ii.hbmColor != nullptr)
      DeleteObject(ii.hbmColor);
    if (ii.hbmMask != nullptr)
      DeleteObject(ii.hbmMask);
    return false;
  }

  const size_t pixel_count = static_cast<size_t>(w) * static_cast<size_t>(h);
  std::vector<uint8_t> bgra(pixel_count * 4u, 0);
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h;  // top-down
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;

  HDC screen_dc = GetDC(nullptr);
  bool ok = false;
  if (screen_dc != nullptr) {
    if (ii.hbmColor != nullptr) {
      ok = GetDIBits(screen_dc, ii.hbmColor, 0, static_cast<UINT>(h),
                     bgra.data(), &bi, DIB_RGB_COLORS) != 0;
    }
    bool any_alpha = false;
    if (ok) {
      for (size_t i = 0; i < pixel_count; ++i) {
        if (bgra[i * 4u + 3u] != 0) {
          any_alpha = true;
          break;
        }
      }
      if (!any_alpha && ii.hbmMask != nullptr) {
        std::vector<uint8_t> mask(pixel_count * 4u, 0);
        if (GetDIBits(screen_dc, ii.hbmMask, 0, static_cast<UINT>(h),
                      mask.data(), &bi, DIB_RGB_COLORS) != 0) {
          for (size_t i = 0; i < pixel_count; ++i) {
            bgra[i * 4u + 3u] = (mask[i * 4u] == 0) ? 255u : 0u;
          }
        }
      }
    } else {
      // Fallback: draw icon onto a 32bpp DIBSection.
      HDC mem_dc = CreateCompatibleDC(screen_dc);
      void* bits = nullptr;
      HBITMAP dib = CreateDIBSection(screen_dc, &bi, DIB_RGB_COLORS, &bits,
                                     nullptr, 0);
      if (mem_dc != nullptr && dib != nullptr && bits != nullptr) {
        HGDIOBJ old = SelectObject(mem_dc, dib);
        std::memset(bits, 0, pixel_count * 4u);
        DrawIconEx(mem_dc, 0, 0, hicon, w, h, 0, nullptr, DI_NORMAL);
        std::memcpy(bgra.data(), bits, pixel_count * 4u);
        SelectObject(mem_dc, old);
        ok = true;
      }
      if (dib != nullptr)
        DeleteObject(dib);
      if (mem_dc != nullptr)
        DeleteDC(mem_dc);
    }
    ReleaseDC(nullptr, screen_dc);
  }

  if (ii.hbmColor != nullptr)
    DeleteObject(ii.hbmColor);
  if (ii.hbmMask != nullptr)
    DeleteObject(ii.hbmMask);

  if (!ok)
    return false;

  std::vector<uint8_t> rgba(pixel_count * 4u);
  for (size_t i = 0; i < pixel_count; ++i) {
    rgba[i * 4u + 0u] = bgra[i * 4u + 2u];
    rgba[i * 4u + 1u] = bgra[i * 4u + 1u];
    rgba[i * 4u + 2u] = bgra[i * 4u + 0u];
    rgba[i * 4u + 3u] = bgra[i * 4u + 3u];
  }
  *out_w = w;
  *out_h = h;
  *out_rgba = std::move(rgba);
  return true;
}

gboolean idle_notify_listeners_cb(gpointer user_data) {
  auto* holder = static_cast<std::shared_ptr<TrayHostState>*>(user_data);
  std::shared_ptr<TrayHostState> st = *holder;
  delete holder;
  if (st == nullptr)
    return G_SOURCE_REMOVE;
  st->idle_notify_queued.store(false, std::memory_order_release);
  if (st->stopping.load(std::memory_order_acquire))
    return G_SOURCE_REMOVE;
  std::vector<TrayListener> copy;
  {
    std::lock_guard<std::mutex> lk(st->data_mu);
    copy = st->listeners;
  }
  for (const auto& l : copy) {
    if (l.cb != nullptr)
      l.cb(l.user_data);
  }
  return G_SOURCE_REMOVE;
}

void queue_tray_listeners(const std::shared_ptr<TrayHostState>& st) {
  if (st == nullptr || st->stopping.load(std::memory_order_acquire))
    return;
  bool expected = false;
  if (st->idle_notify_queued.compare_exchange_strong(
          expected, true, std::memory_order_acq_rel)) {
    auto* holder = new std::shared_ptr<TrayHostState>(st);
    g_idle_add(idle_notify_listeners_cb, holder);
  }
}

gboolean attention_expiry_timer_cb(gpointer user_data) {
  auto* holder = static_cast<std::shared_ptr<TrayHostState>*>(user_data);
  if (holder == nullptr)
    return G_SOURCE_REMOVE;
  std::shared_ptr<TrayHostState> st = *holder;
  if (st == nullptr || st->stopping.load(std::memory_order_acquire)) {
    if (st != nullptr)
      st->attention_timer_queued.store(false, std::memory_order_release);
    delete holder;
    return G_SOURCE_REMOVE;
  }
  const uint64_t now_ms = GetTickCount64();
  bool any_still_active = false;
  bool any_expired = false;
  {
    std::lock_guard<std::mutex> lk(st->data_mu);
    for (auto& ic : st->icons) {
      if (!ic.attention_active)
        continue;
      if (is_tray_attention_active(ic.attention_until_ms, now_ms)) {
        any_still_active = true;
      } else {
        ic.attention_active = false;
        ic.attention_until_ms = 0;
        ic.blink_blank = false;
        any_expired = true;
      }
    }
  }
  if (any_expired)
    queue_tray_listeners(st);
  if (any_still_active)
    return G_SOURCE_CONTINUE;
  st->attention_timer_queued.store(false, std::memory_order_release);
  delete holder;
  return G_SOURCE_REMOVE;
}

void queue_attention_expiry_check(const std::shared_ptr<TrayHostState>& st) {
  if (st == nullptr || st->stopping.load(std::memory_order_acquire))
    return;
  bool expected = false;
  if (st->attention_timer_queued.compare_exchange_strong(
          expected, true, std::memory_order_acq_rel)) {
    auto* holder = new std::shared_ptr<TrayHostState>(st);
    g_timeout_add(1000, attention_expiry_timer_cb, holder);
  }
}

void stop_explorer_watcher(const std::shared_ptr<TrayHostState>& st) {
  if (st == nullptr)
    return;
  std::thread th;
  {
    std::lock_guard<std::mutex> lk(st->watch_mu);
    if (st->watch_stop_event != nullptr)
      SetEvent(st->watch_stop_event);
    th = std::move(st->watch_thread);
  }
  if (th.joinable())
    th.join();
  {
    std::lock_guard<std::mutex> lk(st->watch_mu);
    if (st->watch_stop_event != nullptr)
      ResetEvent(st->watch_stop_event);
  }
  st->watched_explorer_pid = 0;
}

std::atomic<TrayHostExplorerStatusCb> g_explorer_status_cb{nullptr};

void notify_explorer_status_cb(bool online) {
  auto cb = g_explorer_status_cb.load(std::memory_order_acquire);
  if (cb != nullptr)
    cb(online);
}

void start_explorer_watcher(const std::shared_ptr<TrayHostState>& st,
                            HWND explorer_tray) {
  if (st == nullptr || explorer_tray == nullptr ||
      st->stopping.load(std::memory_order_acquire)) {
    return;
  }
  const DWORD pid = window_pid_local(explorer_tray);
  if (pid == 0 || pid == GetCurrentProcessId() ||
      pid == st->watched_explorer_pid) {
    return;
  }
  HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (proc == nullptr)
    return;

  stop_explorer_watcher(st);
  st->watched_explorer_pid = pid;

  std::lock_guard<std::mutex> lk(st->watch_mu);
  st->watch_thread = std::thread([st, proc]() {
    HANDLE handles[2] = {st->watch_stop_event, proc};
    const DWORD count = (st->watch_stop_event != nullptr) ? 2u : 1u;
    const DWORD wr = WaitForMultipleObjects(
        count, (count == 2u) ? handles : &proc, FALSE, INFINITE);
    CloseHandle(proc);
    const bool explorer_exited =
        (count == 2u) ? (wr == WAIT_OBJECT_0 + 1) : (wr == WAIT_OBJECT_0);
    if (explorer_exited && !st->stopping.load(std::memory_order_acquire)) {
      notify_explorer_status_cb(false);
      HWND ctrl = st->ctrl_hwnd.load(std::memory_order_acquire);
      if (ctrl != nullptr)
        PostMessageW(ctrl, kMsgExplorerGone, 0, 0);
    }
  });
}

struct AskMissingCtx {
  const std::vector<std::pair<HWND, DWORD>>* registered;
  UINT msg;
};

BOOL CALLBACK ask_missing_enum_proc(HWND hwnd, LPARAM lp) {
  const auto* ctx = reinterpret_cast<const AskMissingCtx*>(lp);
  if (ctx == nullptr || ctx->registered == nullptr)
    return TRUE;
  const DWORD pid = window_pid_local(hwnd);
  if (pid == 0 || pid == GetCurrentProcessId())
    return TRUE;
  for (const auto& pair : *ctx->registered) {
    if (pair.first == hwnd && pair.second == pid)
      return TRUE;
  }
  PostMessageW(hwnd, ctx->msg, 0, 0);
  return TRUE;
}

void post_taskbar_created_to_message_windows(
    const std::vector<std::pair<HWND, DWORD>>& known,
    bool allow_all,
    UINT msg) {
  if (msg == 0)
    return;
  const DWORD self_pid = GetCurrentProcessId();
  HWND cur = nullptr;
  int guard = 0;
  while (guard++ < 4096 &&
         (cur = FindWindowExW(HWND_MESSAGE, cur, nullptr, nullptr)) != nullptr) {
    const DWORD pid = window_pid_local(cur);
    if (pid == 0 || pid == self_pid)
      continue;
    if (!allow_all) {
      bool registered = false;
      for (const auto& pair : known) {
        if (pair.first == cur && pair.second == pid) {
          registered = true;
          break;
        }
      }
      if (registered)
        continue;
    }
    PostMessageW(cur, msg, 0, 0);
  }
}

void announce_taskbar_created(const std::shared_ptr<TrayHostState>& st,
                              bool allow_broadcast) {
  if (st == nullptr || st->msg_taskbar_created == 0)
    return;
  std::vector<std::pair<HWND, DWORD>> known;
  {
    std::lock_guard<std::mutex> lk(st->data_mu);
    known.reserve(st->icons.size());
    for (const auto& ic : st->icons)
      known.emplace_back(ic.hwnd, ic.pid);
  }
  st->last_self_announce_ms.store(mono_ms_u64(), std::memory_order_release);
  if (allow_broadcast || known.empty() ||
      st->host_hwnd.load(std::memory_order_acquire) == nullptr) {
    PostMessageW(HWND_BROADCAST, st->msg_taskbar_created, 0, 0);
    // HWND_BROADCAST and EnumWindows both skip HWND_MESSAGE windows; wake
    // message-only tray callback windows explicitly (Electron/Qt/Go/Rust apps).
    post_taskbar_created_to_message_windows(known, true,
                                            st->msg_taskbar_created);
  } else {
    AskMissingCtx ctx{&known, st->msg_taskbar_created};
    EnumWindows(ask_missing_enum_proc, reinterpret_cast<LPARAM>(&ctx));
    post_taskbar_created_to_message_windows(known, false,
                                            st->msg_taskbar_created);
  }
}

void sync_host_geometry(const std::shared_ptr<TrayHostState>& st) {
  if (st == nullptr)
    return;
  HWND host = st->host_hwnd.load(std::memory_order_acquire);
  if (host == nullptr || !IsWindow(host))
    return;

  HWND panel = nullptr;
  {
    std::lock_guard<std::mutex> lk(st->data_mu);
    panel = st->primary_panel_hwnd;
  }

  RECT pr{};
  bool have_panel = (panel != nullptr && IsWindow(panel) &&
                     GetWindowRect(panel, &pr) != FALSE &&
                     pr.right > pr.left && pr.bottom > pr.top);
  if (!have_panel) {
    HMONITOR pmon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (pmon != nullptr && GetMonitorInfoW(pmon, &mi) != FALSE) {
      pr = RECT{mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right,
                mi.rcMonitor.top + 32};
      have_panel = true;
    }
  }

  HWND explorer_tray = find_explorer_shell_tray(host);
  if (explorer_tray != nullptr)
    start_explorer_watcher(st, explorer_tray);

  // Check if host is still ahead of Explorer's Shell_TrayWnd in Z-order.
  bool host_ahead_of_explorer = true;
  if (explorer_tray != nullptr) {
    HWND top = FindWindowExW(nullptr, nullptr, kShellTrayClass, nullptr);
    host_ahead_of_explorer = (top == host);
  }

  const bool rect_changed =
      have_panel &&
      (pr.left != st->last_synced_host_rect.left ||
       pr.top != st->last_synced_host_rect.top ||
       pr.right != st->last_synced_host_rect.right ||
       pr.bottom != st->last_synced_host_rect.bottom);

  if (rect_changed || !host_ahead_of_explorer) {
    if (have_panel) {
      SetWindowPos(host, HWND_TOPMOST, pr.left, pr.top, pr.right - pr.left,
                   pr.bottom - pr.top, SWP_NOACTIVATE);
      st->last_synced_host_rect = pr;
    } else {
      SetWindowPos(host, HWND_TOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (!host_ahead_of_explorer) {
      // Explorer briefly jumped ahead of our Shell_TrayWnd and may have
      // absorbed NIM_ADD calls; wake any unregistered tray windows now.
      announce_taskbar_created(st, false);
    }
  }

  if (st->notify_hwnd == nullptr || !IsWindow(st->notify_hwnd)) {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSW nc{};
    nc.lpfnWndProc = DefWindowProcW;
    nc.hInstance = inst;
    nc.lpszClassName = kTrayNotifyClass;
    RegisterClassW(&nc);
    st->notify_hwnd = CreateWindowExW(0, kTrayNotifyClass, nullptr, WS_CHILD, 0,
                                      0, 0, 0, host, nullptr, inst, nullptr);
  }
  if (st->notify_hwnd != nullptr && have_panel) {
    const int pw = pr.right - pr.left;
    const int ph = pr.bottom - pr.top;
    const int nw = std::min(pw, 320);
    const RECT nr{pw - nw, 0, pw, ph};
    if (nr.left != st->last_synced_notify_rect.left ||
        nr.top != st->last_synced_notify_rect.top ||
        nr.right != st->last_synced_notify_rect.right ||
        nr.bottom != st->last_synced_notify_rect.bottom) {
      SetWindowPos(st->notify_hwnd, nullptr, nr.left, nr.top,
                   nr.right - nr.left, nr.bottom - nr.top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
      st->last_synced_notify_rect = nr;
    }
  }
}

bool owns_guid_icon(const HostedIcon& ic, HWND msg_hwnd) {
  if (msg_hwnd == nullptr || ic.hwnd == nullptr || !IsWindow(ic.hwnd))
    return true;
  const DWORD pid = window_pid_local(msg_hwnd);
  if (pid == 0)
    return false;
  return ic.pid == pid || window_pid_local(ic.hwnd) == 0;
}

bool handle_tray_copydata(const std::shared_ptr<TrayHostState>& st,
                          const uint8_t* data,
                          size_t len) {
  ParsedTrayCopyData parsed{};
  if (!parse_tray_copydata(data, len, &parsed))
    return false;

  HWND msg_hwnd = reinterpret_cast<HWND>(parsed.hwnd);
  if (parsed.op == kTrayNimAdd && msg_hwnd == nullptr)
    return false;

  // Prepare icon outside lock when NIF_ICON is present.
  HICON copied_icon = nullptr;
  bool raw_icon_null = (parsed.raw_hicon == 0);
  int new_w = 0;
  int new_h = 0;
  std::vector<uint8_t> new_rgba;
  if ((parsed.flags & kTrayNifIcon) != 0 && !raw_icon_null) {
    HICON raw = reinterpret_cast<HICON>(parsed.raw_hicon);
    copied_icon = CopyIcon(raw);
    if (copied_icon != nullptr) {
      if (!extract_hicon_rgba(copied_icon, &new_w, &new_h, &new_rgba)) {
        DestroyIcon(copied_icon);
        copied_icon = nullptr;
      }
    }
  }

  const DWORD msg_pid = (msg_hwnd != nullptr) ? window_pid_local(msg_hwnd) : 0;
  std::string exe_base;
  if (parsed.op == kTrayNimAdd || parsed.op == kTrayNimModify) {
    exe_base = query_exe_basename_lower(msg_pid);
    if ((exe_base == "explorer.exe" && parsed.has_guid &&
         is_explorer_builtin_tray_guid(parsed.guid)) ||
        msg_pid == GetCurrentProcessId()) {
      if (copied_icon != nullptr)
        DestroyIcon(copied_icon);
      return false;
    }
  }

  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(st->data_mu);
    size_t idx = st->icons.size();
    if (parsed.has_guid) {
      for (size_t i = 0; i < st->icons.size(); ++i) {
        const auto& ic = st->icons[i];
        if (ic.has_guid && ic.guid == parsed.guid) {
          idx = i;
          break;
        }
      }
    }
    // Fallback to (hwnd, uid) matching so apps that send NIF_GUID on NIM_ADD
    // and omit NIF_GUID on subsequent NIM_MODIFY (or vice versa) still match.
    if (idx == st->icons.size() && msg_hwnd != nullptr) {
      for (size_t i = 0; i < st->icons.size(); ++i) {
        const auto& ic = st->icons[i];
        if (ic.hwnd == msg_hwnd && ic.uid == parsed.uid) {
          idx = i;
          break;
        }
      }
    }

    if (parsed.has_guid && idx < st->icons.size() &&
        !owns_guid_icon(st->icons[idx], msg_hwnd)) {
      if (copied_icon != nullptr)
        DestroyIcon(copied_icon);
      return false;
    }

    if (parsed.op == kTrayNimDelete) {
      if (idx < st->icons.size()) {
        if (st->icons[idx].hicon != nullptr)
          DestroyIcon(st->icons[idx].hicon);
        st->icons.erase(st->icons.begin() + static_cast<ptrdiff_t>(idx));
        changed = true;
      }
    } else if (parsed.op == kTrayNimSetVersion) {
      if (idx < st->icons.size())
        st->icons[idx].version = parsed.version;
    } else if (parsed.op == kTrayNimAdd || parsed.op == kTrayNimModify) {
      if (idx == st->icons.size()) {
        // Auto-adopt pre-existing tray apps that ignore TaskbarCreated and
        // only send NIM_MODIFY (provided they have a live callback HWND).
        if (parsed.op == kTrayNimModify &&
            (msg_hwnd == nullptr || !IsWindow(msg_hwnd) ||
             (parsed.flags & (kTrayNifIcon | kTrayNifTip | kTrayNifMessage)) ==
                 0)) {
          if (copied_icon != nullptr)
            DestroyIcon(copied_icon);
          return false;
        }
        // Collapse duplicate (pid, uid, guid) when an app recreates its window
        // on TaskbarCreated (e.g. Intel Graphics Software, WinRust #799).
        for (size_t j = 0; j < st->icons.size(); ++j) {
          const auto& ic = st->icons[j];
          if (msg_pid != 0 && ic.uid == parsed.uid &&
              ic.has_guid == parsed.has_guid && ic.guid == parsed.guid &&
              window_pid_local(ic.hwnd) == msg_pid) {
            idx = j;
            st->icons[j].hwnd = msg_hwnd;
            break;
          }
        }
        if (idx == st->icons.size()) {
          HostedIcon fresh{};
          fresh.hwnd = msg_hwnd;
          fresh.uid = parsed.uid;
          fresh.pid = msg_pid;
          fresh.guid = parsed.guid;
          fresh.has_guid = parsed.has_guid;
          fresh.exe_base = exe_base;
          fresh.id = compute_tray_host_item_id(parsed.has_guid, parsed.guid,
                                               parsed.hwnd, parsed.uid);
          st->icons.push_back(std::move(fresh));
          idx = st->icons.size() - 1;
          changed = true;
        }
      }

      HostedIcon& ic = st->icons[idx];
      if (msg_hwnd != nullptr) {
        ic.hwnd = msg_hwnd;
        ic.uid = parsed.uid;
        if (msg_pid != 0)
          ic.pid = msg_pid;
      }
      if (ic.exe_base.empty() && !exe_base.empty())
        ic.exe_base = exe_base;
      if (!ic.has_guid && parsed.has_guid) {
        ic.guid = parsed.guid;
        ic.has_guid = true;
      }
      if ((parsed.flags & kTrayNifMessage) != 0)
        ic.cb_msg = parsed.callback_msg;

      bool need_expiry_timer = false;
      if ((parsed.flags & kTrayNifIcon) != 0) {
        const uint64_t now_ms = GetTickCount64();
        const TrayIconFrameAction act = classify_tray_icon_frame(
            ic.has_icon, raw_icon_null, copied_icon != nullptr);
        const bool is_blank_frame =
            (act == TrayIconFrameAction::Clear) ||
            (act == TrayIconFrameAction::Show && ic.has_icon &&
             is_tray_rgba_fully_transparent(new_rgba));
        if (is_blank_frame) {
          // Preserve the last valid icon pixels so blinking apps (WeChat /
          // WeCom / QQ) never flash invisible; instead highlight them by color
          // while unread notifications keep blinking.
          ic.blink_blank = true;
          ic.attention_until_ms = now_ms + kTrayAttentionHoldMs;
          if (!ic.attention_active) {
            ic.attention_active = true;
            changed = true;
          }
          need_expiry_timer = true;
        } else if (act == TrayIconFrameAction::Show) {
          const bool pixels_changed = !ic.has_icon || ic.icon_w != new_w ||
                                      ic.icon_h != new_h ||
                                      ic.rgba_pixels != new_rgba;
          if (ic.hicon != nullptr)
            DestroyIcon(ic.hicon);
          ic.hicon = copied_icon;
          copied_icon = nullptr;
          ic.has_icon = true;
          ic.icon_w = new_w;
          ic.icon_h = new_h;
          ic.rgba_pixels = std::move(new_rgba);
          if (!is_tray_attention_active(ic.attention_until_ms, now_ms)) {
            if (ic.attention_active || ic.blink_blank) {
              ic.attention_active = false;
              ic.attention_until_ms = 0;
              ic.blink_blank = false;
              changed = true;
            }
          }
          if (pixels_changed)
            changed = true;
        }
      }
      if (need_expiry_timer)
        queue_attention_expiry_check(st);

      if ((parsed.flags & kTrayNifTip) != 0) {
        const std::string tip = wide_to_utf8_local(parsed.tip_wide);
        if (ic.tip_utf8 != tip) {
          ic.tip_utf8 = tip;
          changed = true;
        }
      }

      if ((parsed.flags & kTrayNifState) != 0 && (parsed.state_mask & 1u) != 0) {
        const bool is_hidden = (parsed.state & 1u) != 0;  // NIS_HIDDEN
        if (ic.hidden != is_hidden) {
          ic.hidden = is_hidden;
          changed = true;
        }
      }
    }
  }

  if (copied_icon != nullptr)
    DestroyIcon(copied_icon);

  if (changed)
    queue_tray_listeners(st);
  return changed;
}

bool handle_icon_rect_query(const std::shared_ptr<TrayHostState>& st,
                            const uint8_t* data,
                            size_t len,
                            LRESULT* out_res) {
  ParsedIconRectQuery q{};
  if (!parse_icon_rect_query(data, len, &q))
    return false;

  RECT rc{};
  bool found = false;
  {
    std::lock_guard<std::mutex> lk(st->data_mu);
    for (const auto& ic : st->icons) {
      if (ic.hidden)
        continue;
      const bool match = q.has_guid
                             ? (ic.has_guid && ic.guid == q.guid)
                             : (reinterpret_cast<uintptr_t>(ic.hwnd) == q.hwnd &&
                                ic.uid == q.uid);
      if (match) {
        found = true;
        break;
      }
    }
    if (found) {
      if (st->has_anchor_rect && st->anchor_rect.right > st->anchor_rect.left &&
          st->anchor_rect.bottom > st->anchor_rect.top) {
        rc = st->anchor_rect;
      } else if (st->primary_panel_hwnd != nullptr &&
                 GetWindowRect(st->primary_panel_hwnd, &rc) != FALSE) {
        rc.left = std::max(rc.left, rc.right - 220);
        rc.right = rc.left + 24;
      } else {
        POINT pt{};
        GetCursorPos(&pt);
        rc = RECT{pt.x - 12, pt.y - 12, pt.x + 12, pt.y + 12};
      }
    }
  }
  if (!found)
    return false;
  return pack_icon_rect_lresult(q.op, rc, out_res);
}

// Answer ABM_GETTASKBARPOS when Explorer is absent/restarting (WinRust #471).
LRESULT answer_appbar_without_explorer(const std::shared_ptr<TrayHostState>& st,
                                       const uint8_t* data,
                                       size_t len) {
  ParsedAppBarRequest req{};
  if (!parse_appbar_copydata(data, len, &req))
    return 0;
  if (req.dw_message != ABM_GETTASKBARPOS || req.shared_handle == 0 ||
      req.pid == 0) {
    return 0;
  }

  using ShLockSharedFn = void*(WINAPI*)(HANDLE, DWORD);
  using ShUnlockSharedFn = BOOL(WINAPI*)(void*);
  static bool probed = false;
  static ShLockSharedFn lock_fn = nullptr;
  static ShUnlockSharedFn unlock_fn = nullptr;
  if (!probed) {
    probed = true;
    HMODULE shlwapi = GetModuleHandleW(L"shlwapi.dll");
    if (shlwapi == nullptr)
      shlwapi = LoadLibraryW(L"shlwapi.dll");
    if (shlwapi != nullptr) {
      lock_fn = reinterpret_cast<ShLockSharedFn>(
          reinterpret_cast<void*>(GetProcAddress(shlwapi, "SHLockShared")));
      unlock_fn = reinterpret_cast<ShUnlockSharedFn>(
          reinterpret_cast<void*>(GetProcAddress(shlwapi, "SHUnlockShared")));
    }
  }
  if (lock_fn == nullptr || unlock_fn == nullptr)
    return 0;

  void* ptr = lock_fn(reinterpret_cast<HANDLE>(req.shared_handle), req.pid);
  if (ptr == nullptr)
    return 0;

  RECT rc{0, 0, 1920, 32};
  {
    std::lock_guard<std::mutex> lk(st->data_mu);
    if (st->primary_panel_hwnd != nullptr &&
        IsWindow(st->primary_panel_hwnd)) {
      GetWindowRect(st->primary_panel_hwnd, &rc);
    } else {
      HMONITOR pmon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
      MONITORINFO mi{};
      mi.cbSize = sizeof(mi);
      if (pmon != nullptr && GetMonitorInfoW(pmon, &mi) != FALSE) {
        rc = RECT{mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right,
                  mi.rcMonitor.top + 32};
      }
    }
  }
  auto* base = static_cast<uint8_t*>(ptr);
  const uint32_t edge = ABE_TOP;
  std::memcpy(base + 0x0C, &edge, sizeof(edge));
  const int32_t vals[4] = {rc.left, rc.top, rc.right, rc.bottom};
  std::memcpy(base + 0x10, vals, sizeof(vals));
  unlock_fn(ptr);
  return 1;
}

void prune_dead_icons(const std::shared_ptr<TrayHostState>& st) {
  if (st == nullptr)
    return;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(st->data_mu);
    for (size_t i = 0; i < st->icons.size();) {
      const auto& ic = st->icons[i];
      bool dead = false;
      if (ic.hwnd != nullptr && !IsWindow(ic.hwnd)) {
        dead = !ic.has_guid || (ic.pid == 0);
        if (!dead && ic.pid != 0) {
          HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, ic.pid);
          if (p == nullptr) {
            dead = true;
          } else {
            DWORD code = 0;
            dead = (GetExitCodeProcess(p, &code) != FALSE && code != STILL_ACTIVE);
            CloseHandle(p);
          }
        }
      }
      if (dead) {
        if (ic.hicon != nullptr)
          DestroyIcon(ic.hicon);
        st->icons.erase(st->icons.begin() + static_cast<ptrdiff_t>(i));
        changed = true;
      } else {
        ++i;
      }
    }
  }
  if (changed)
    queue_tray_listeners(st);
}

LRESULT CALLBACK tray_host_wndproc(HWND hwnd,
                                   UINT msg,
                                   WPARAM wParam,
                                   LPARAM lParam) {
  auto* st_ptr = reinterpret_cast<std::shared_ptr<TrayHostState>*>(
      GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE && lParam != 0) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    return DefWindowProcW(hwnd, msg, wParam, lParam);
  }
  if (st_ptr == nullptr || *st_ptr == nullptr)
    return DefWindowProcW(hwnd, msg, wParam, lParam);

  const std::shared_ptr<TrayHostState>& st = *st_ptr;

  if (msg != 0 && msg == st->msg_shellhook) {
    std::lock_guard<std::mutex> lk(st->data_mu);
    st->skip_set.apply(wParam, static_cast<uintptr_t>(lParam),
                       [](uintptr_t h) {
                         return IsWindow(reinterpret_cast<HWND>(h)) != FALSE;
                       });
    return 0;
  }

  if (msg == WM_COPYDATA && lParam != 0) {
    const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
    if (cds->dwData == 1 && cds->cbData >= kTrayCopyDataMinSize &&
        cds->lpData != nullptr) {
      handle_tray_copydata(st, static_cast<const uint8_t*>(cds->lpData),
                           cds->cbData);
      return 1;
    }
    if (cds->dwData == 3 && cds->cbData >= kTrayIconRectQueryMinSize &&
        cds->lpData != nullptr) {
      LRESULT res = 0;
      if (handle_icon_rect_query(st, static_cast<const uint8_t*>(cds->lpData),
                                 cds->cbData, &res)) {
        return res;
      }
    }
    // Forward SHAppBarMessage (dwData=0) and unrecognized queries to Explorer's
    // real Shell_TrayWnd with a bounded 350ms timeout so a momentarily busy
    // Explorer during wallpaper/theme transitions never stalls TrayHost or
    // freezes tray / AppBar callers for 2 seconds.
    HWND explorer_tray = find_explorer_shell_tray(hwnd);
    if (explorer_tray != nullptr) {
      DWORD_PTR fwd_res = 0;
      SendMessageTimeoutW(explorer_tray, msg, wParam, lParam, SMTO_ABORTIFHUNG,
                          350, &fwd_res);
      return static_cast<LRESULT>(fwd_res);
    }
    if (cds->dwData == 0 && cds->cbData >= kTrayAppBarMinSizeWow64 &&
        cds->lpData != nullptr) {
      return answer_appbar_without_explorer(
          st, static_cast<const uint8_t*>(cds->lpData), cds->cbData);
    }
    return 0;
  }

  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void create_tray_host_window(const std::shared_ptr<TrayHostState>& st,
                             std::shared_ptr<TrayHostState>* self_holder) {
  if (st == nullptr || st->host_hwnd.load(std::memory_order_acquire) != nullptr)
    return;

  HINSTANCE inst = GetModuleHandleW(nullptr);
  WNDCLASSW wc{};
  wc.lpfnWndProc = tray_host_wndproc;
  wc.hInstance = inst;
  wc.lpszClassName = kShellTrayClass;
  RegisterClassW(&wc);

  HWND host = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, kShellTrayClass,
      nullptr, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, self_holder);
  if (host == nullptr)
    return;

  // Allow Medium-IL apps to deliver tray messages even when winome.exe runs
  // elevated (UIPI bypass for WM_COPYDATA and SHELLHOOK).
  ChangeWindowMessageFilterEx(host, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
  if (st->msg_shellhook != 0)
    ChangeWindowMessageFilterEx(host, st->msg_shellhook, MSGFLT_ALLOW, nullptr);

  // ITaskbarList::HrInit reads TaskbandHWND from the first Shell_TrayWnd.
  SetPropW(host, L"TaskbandHWND", host);

  st->host_hwnd.store(host, std::memory_order_release);
  st->last_synced_host_rect = RECT{};
  st->last_synced_notify_rect = RECT{};
  sync_host_geometry(st);
  g_print("[tray-host] created Shell_TrayWnd host=%p\n",
          static_cast<void*>(host));
}

void destroy_tray_host_window(const std::shared_ptr<TrayHostState>& st) {
  if (st == nullptr)
    return;
  HWND host = st->host_hwnd.exchange(nullptr, std::memory_order_acq_rel);
  st->notify_hwnd = nullptr;
  st->last_synced_host_rect = RECT{};
  st->last_synced_notify_rect = RECT{};
  if (host != nullptr && IsWindow(host)) {
    RemovePropW(host, L"TaskbandHWND");
    DestroyWindow(host);
  }
}

LRESULT CALLBACK tray_ctrl_wndproc(HWND hwnd,
                                   UINT msg,
                                   WPARAM wParam,
                                   LPARAM lParam) {
  auto* st_ptr = reinterpret_cast<std::shared_ptr<TrayHostState>*>(
      GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE && lParam != 0) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    return DefWindowProcW(hwnd, msg, wParam, lParam);
  }
  if (st_ptr == nullptr || *st_ptr == nullptr)
    return DefWindowProcW(hwnd, msg, wParam, lParam);

  const std::shared_ptr<TrayHostState>& st = *st_ptr;

  if (msg == kMsgExplorerGone) {
    if (!st->stopping.load(std::memory_order_acquire)) {
      g_print("[tray-host] explorer.exe exited; releasing Shell_TrayWnd until new Explorer is ready\n");
      stop_explorer_watcher(st);
      destroy_tray_host_window(st);
      st->host_wait_due_ms = mono_ms_u64() + 15000u;
      st->host_wait_was_ready = false;
      SetTimer(hwnd, kTimerHostBack, 500, nullptr);
    }
    return 0;
  }

  if (msg == kMsgAnnounceMissing) {
    announce_taskbar_created(st, wParam != 0);
    return 0;
  }

  if (msg == kMsgSyncPanelRect) {
    sync_host_geometry(st);
    return 0;
  }

  if (msg == kMsgReleaseAndQuit) {
    KillTimer(hwnd, kTimerSync);
    KillTimer(hwnd, kTimerHostBack);
    KillTimer(hwnd, kTimerPrune);
    KillTimer(hwnd, kTimerRecatch);
    stop_explorer_watcher(st);
    destroy_tray_host_window(st);
    DestroyWindow(hwnd);
    return 0;
  }

  if (msg == WM_TIMER) {
    if (wParam == kTimerSync) {
      sync_host_geometry(st);
      return 0;
    }
    if (wParam == kTimerPrune) {
      prune_dead_icons(st);
      return 0;
    }
    if (wParam == kTimerRecatch) {
      KillTimer(hwnd, kTimerRecatch);
      sync_host_geometry(st);
      announce_taskbar_created(st, false);
      return 0;
    }
    if (wParam == kTimerHostBack) {
      if (st->stopping.load(std::memory_order_acquire)) {
        KillTimer(hwnd, kTimerHostBack);
        return 0;
      }
      const bool ready = (find_explorer_shell_tray(nullptr) != nullptr);
      const bool was = st->host_wait_was_ready;
      st->host_wait_was_ready = ready;
      if ((ready && was) || mono_ms_u64() >= st->host_wait_due_ms) {
        KillTimer(hwnd, kTimerHostBack);
        if (ready)
          notify_explorer_status_cb(true);
        create_tray_host_window(st, st_ptr);
        announce_taskbar_created(st, true);
      }
      return 0;
    }
  }

  if (msg == WM_DESTROY) {
    st->ctrl_hwnd.store(nullptr, std::memory_order_release);
    PostQuitMessage(0);
    return 0;
  }

  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void tray_host_thread_main(std::shared_ptr<TrayHostState> st) {
  st->msg_shellhook = RegisterWindowMessageW(L"SHELLHOOK");
  st->msg_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");

  HINSTANCE inst = GetModuleHandleW(nullptr);
  constexpr const wchar_t* kCtrlClass = L"WINOME_TrayHostCtrl";
  WNDCLASSEXW cwc{};
  cwc.cbSize = sizeof(cwc);
  cwc.lpfnWndProc = tray_ctrl_wndproc;
  cwc.hInstance = inst;
  cwc.lpszClassName = kCtrlClass;
  RegisterClassExW(&cwc);

  auto* self_holder = new std::shared_ptr<TrayHostState>(st);
  HWND ctrl = CreateWindowExW(WS_EX_TOOLWINDOW, kCtrlClass, L"WINOME Tray Ctrl",
                              WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst,
                              self_holder);
  if (ctrl == nullptr) {
    delete self_holder;
    if (st->ready_event != nullptr)
      SetEvent(st->ready_event);
    if (st->done_event != nullptr)
      SetEvent(st->done_event);
    return;
  }

  st->ctrl_hwnd.store(ctrl, std::memory_order_release);
  create_tray_host_window(st, self_holder);
  st->active.store(st->host_hwnd.load(std::memory_order_acquire) != nullptr,
                   std::memory_order_release);
  if (st->ready_event != nullptr)
    SetEvent(st->ready_event);

  if (st->active.load(std::memory_order_acquire)) {
    announce_taskbar_created(st, true);
    SetTimer(ctrl, kTimerSync, 1000, nullptr);
    SetTimer(ctrl, kTimerPrune, 2000, nullptr);
    // One-shot follow-up to catch slow-starting or HWND_MESSAGE tray apps
    // once our Shell_TrayWnd Z-order is firmly ahead of Explorer.
    SetTimer(ctrl, kTimerRecatch, 1800, nullptr);
  }

  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  stop_explorer_watcher(st);
  destroy_tray_host_window(st);
  st->active.store(false, std::memory_order_release);
  delete self_holder;
  if (st->done_event != nullptr)
    SetEvent(st->done_event);
}

std::string json_escape_local(const std::string& s) {
  std::string out = "\"";
  for (unsigned char c : s) {
    if (c == '\\')
      out += "\\\\";
    else if (c == '"')
      out += "\\\"";
    else if (c == '\n')
      out += "\\n";
    else if (c == '\r')
      out += "\\r";
    else if (c == '\t')
      out += "\\t";
    else if (c < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\u%04x", c);
      out += buf;
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  out.push_back('"');
  return out;
}

}  // namespace

void tray_host_init() {
  std::lock_guard<std::mutex> lk(g_host_mu);
  if (g_host_state != nullptr &&
      !g_host_state->stopping.load(std::memory_order_acquire)) {
    return;
  }
  auto st = std::make_shared<TrayHostState>();
  st->primary_panel_hwnd = g_pending_panel_hwnd;
  st->ready_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  st->done_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  st->watch_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  g_host_state = st;
  g_host_thread = std::thread(tray_host_thread_main, st);
  if (st->ready_event != nullptr)
    WaitForSingleObject(st->ready_event, 1500);
}

void tray_host_shutdown(bool broadcast_handback) {
  std::shared_ptr<TrayHostState> st;
  std::thread th;
  {
    std::lock_guard<std::mutex> lk(g_host_mu);
    st = std::move(g_host_state);
    th = std::move(g_host_thread);
  }
  if (st == nullptr) {
    if (th.joinable())
      th.join();
    return;
  }
  st->stopping.store(true, std::memory_order_release);
  st->active.store(false, std::memory_order_release);
  if (st->watch_stop_event != nullptr)
    SetEvent(st->watch_stop_event);
  HWND ctrl = st->ctrl_hwnd.load(std::memory_order_acquire);
  if (ctrl != nullptr)
    PostMessageW(ctrl, kMsgReleaseAndQuit, 0, 0);

  bool finished = true;
  if (st->done_event != nullptr)
    finished = (WaitForSingleObject(st->done_event, 1500) == WAIT_OBJECT_0);
  if (th.joinable()) {
    if (finished)
      th.join();
    else
      th.detach();
  }
  if (broadcast_handback)
    tray_host_broadcast_taskbar_created();
}

bool tray_host_is_active() {
  std::lock_guard<std::mutex> lk(g_host_mu);
  return g_host_state != nullptr &&
         g_host_state->active.load(std::memory_order_acquire);
}

HWND tray_host_hwnd() {
  std::lock_guard<std::mutex> lk(g_host_mu);
  if (g_host_state == nullptr)
    return nullptr;
  return g_host_state->host_hwnd.load(std::memory_order_acquire);
}

bool tray_host_is_window_skipped(HWND hwnd) {
  if (hwnd == nullptr)
    return false;
  std::shared_ptr<TrayHostState> st;
  {
    std::lock_guard<std::mutex> lk(g_host_mu);
    st = g_host_state;
  }
  if (st == nullptr)
    return false;
  std::lock_guard<std::mutex> lk(st->data_mu);
  return st->skip_set.contains(reinterpret_cast<uintptr_t>(hwnd));
}

void tray_host_set_panel_hwnd(HWND primary_panel_hwnd) {
  std::shared_ptr<TrayHostState> st;
  {
    std::lock_guard<std::mutex> lk(g_host_mu);
    g_pending_panel_hwnd = primary_panel_hwnd;
    st = g_host_state;
  }
  if (st == nullptr)
    return;
  {
    std::lock_guard<std::mutex> lk(st->data_mu);
    st->primary_panel_hwnd = primary_panel_hwnd;
  }
  HWND ctrl = st->ctrl_hwnd.load(std::memory_order_acquire);
  if (ctrl != nullptr)
    PostMessageW(ctrl, kMsgSyncPanelRect, 0, 0);
}

void tray_host_set_anchor_rect(const RECT& screen_rect) {
  std::shared_ptr<TrayHostState> st;
  {
    std::lock_guard<std::mutex> lk(g_host_mu);
    st = g_host_state;
  }
  if (st == nullptr)
    return;
  std::lock_guard<std::mutex> lk(st->data_mu);
  st->anchor_rect = screen_rect;
  st->has_anchor_rect =
      (screen_rect.right > screen_rect.left && screen_rect.bottom > screen_rect.top);
}

bool tray_host_is_recent_self_announce() {
  std::shared_ptr<TrayHostState> st;
  {
    std::lock_guard<std::mutex> lk(g_host_mu);
    st = g_host_state;
  }
  if (st == nullptr)
    return false;
  const uint64_t ts = st->last_self_announce_ms.load(std::memory_order_acquire);
  if (ts == 0)
    return false;
  const uint64_t now = mono_ms_u64();
  return now >= ts && (now - ts) < 1200u;
}

void tray_host_broadcast_taskbar_created() {
  const UINT msg = RegisterWindowMessageW(L"TaskbarCreated");
  if (msg == 0)
    return;

  // Notify every third-party top-level AND HWND_MESSAGE tray window so apps
  // migrate their icons back to Explorer cleanly, while skipping our own PID
  // and Explorer's Shell_TrayWnd PID (avoiding poking Win11 Taskbar.dll /
  // DesktopWindowXamlSource with a synthetic self-TaskbarCreated broadcast).
  const DWORD self_pid = GetCurrentProcessId();
  DWORD explorer_pid = 0;
  if (HWND exp = find_explorer_shell_tray(nullptr))
    GetWindowThreadProcessId(exp, &explorer_pid);

  struct HandbackCtx {
    UINT msg;
    DWORD self_pid;
    DWORD explorer_pid;
  } ctx{msg, self_pid, explorer_pid};

  EnumWindows(
      [](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<HandbackCtx*>(lp);
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0 || pid == c->self_pid ||
            (c->explorer_pid != 0 && pid == c->explorer_pid)) {
          return TRUE;
        }
        PostMessageW(hwnd, c->msg, 0, 0);
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&ctx));

  HWND cur = nullptr;
  while ((cur = FindWindowExW(HWND_MESSAGE, cur, nullptr, nullptr)) != nullptr) {
    DWORD pid = 0;
    GetWindowThreadProcessId(cur, &pid);
    if (pid == 0 || pid == self_pid ||
        (explorer_pid != 0 && pid == explorer_pid)) {
      continue;
    }
    PostMessageW(cur, msg, 0, 0);
  }
}

std::vector<TrayIconEntry> tray_host_get_items() {
  std::shared_ptr<TrayHostState> st;
  {
    std::lock_guard<std::mutex> lk(g_host_mu);
    st = g_host_state;
  }
  std::vector<TrayIconEntry> out;
  if (st == nullptr)
    return out;
  std::lock_guard<std::mutex> lk(st->data_mu);
  const uint64_t now_ms = GetTickCount64();
  out.reserve(st->icons.size());
  for (const auto& ic : st->icons) {
    if (ic.hidden)
      continue;
    TrayIconEntry e{};
    e.id = ic.id;
    e.app_hint = strip_exe_suffix(ic.exe_base);
    e.title = !ic.tip_utf8.empty() ? ic.tip_utf8 : e.app_hint;
    if (e.title.empty())
      e.title = "Tray App";
    e.is_uia = false;
    e.surface = TraySurface::ShellTray;
    e.target_hwnd = reinterpret_cast<uintptr_t>(ic.hwnd);
    e.callback_msg = ic.cb_msg;
    e.u_id = ic.uid;
    e.version = ic.version;
    e.icon_width = ic.icon_w;
    e.icon_height = ic.icon_h;
    e.rgba_pixels = ic.rgba_pixels;
    e.blink_blank = ic.blink_blank;
    e.attention = ic.attention_active &&
                  is_tray_attention_active(ic.attention_until_ms, now_ms);
    out.push_back(std::move(e));
  }
  return out;
}

DWORD tray_host_item_pid(uint64_t id) {
  std::shared_ptr<TrayHostState> st;
  {
    std::lock_guard<std::mutex> lk(g_host_mu);
    st = g_host_state;
  }
  if (st == nullptr || (id & kExplorerFallbackTrayIdBit) != 0)
    return 0;

  HWND target = nullptr;
  {
    std::lock_guard<std::mutex> lk(st->data_mu);
    for (const auto& ic : st->icons) {
      if (ic.id == id) {
        target = ic.hwnd;
        break;
      }
    }
  }
  if (target == nullptr || !IsWindow(target))
    return 0;
  return window_pid_local(target);
}

bool tray_host_prepare_foreground(uint64_t id) {
  std::shared_ptr<TrayHostState> st;
  {
    std::lock_guard<std::mutex> lk(g_host_mu);
    st = g_host_state;
  }
  if (st == nullptr || (id & kExplorerFallbackTrayIdBit) != 0)
    return false;

  HWND target = nullptr;
  {
    std::lock_guard<std::mutex> lk(st->data_mu);
    for (const auto& ic : st->icons) {
      if (ic.id == id) {
        target = ic.hwnd;
        break;
      }
    }
  }
  if (target == nullptr || !IsWindow(target))
    return false;

  const DWORD pid = window_pid_local(target);
  if (pid != 0)
    AllowSetForegroundWindow(pid);
  else
    AllowSetForegroundWindow(ASFW_ANY);
  return SetForegroundWindow(target) != FALSE;
}

bool tray_host_activate_item(uint64_t id,
                             bool right_click,
                             int screen_x,
                             int screen_y) {
  std::shared_ptr<TrayHostState> st;
  {
    std::lock_guard<std::mutex> lk(g_host_mu);
    st = g_host_state;
  }
  if (st == nullptr)
    return false;

  HWND target = nullptr;
  uint32_t uid = 0;
  uint32_t cb_msg = 0;
  uint32_t ver = 0;
  std::string exe_base;
  bool is_double = false;
  bool cleared_attention = false;
  {
    std::lock_guard<std::mutex> lk(st->data_mu);
    for (auto& ic : st->icons) {
      if (ic.id == id) {
        target = ic.hwnd;
        uid = ic.uid;
        cb_msg = ic.cb_msg;
        ver = ic.version;
        exe_base = ic.exe_base;
        if (ic.attention_active || ic.blink_blank) {
          ic.attention_active = false;
          ic.attention_until_ms = 0;
          ic.blink_blank = false;
          cleared_attention = true;
        }
        break;
      }
    }
    if (target != nullptr &&
        should_update_tray_anchor_rect(st->has_anchor_rect, st->anchor_rect,
                                       screen_x, screen_y)) {
      st->anchor_rect =
          RECT{screen_x - 12, screen_y - 12, screen_x + 12, screen_y + 12};
      st->has_anchor_rect = true;
    }
    if (!right_click && target != nullptr) {
      const DWORD now = GetTickCount();
      if (st->last_click_hwnd == target && st->last_click_uid == uid &&
          (now - st->last_click_tick) <= GetDoubleClickTime()) {
        is_double = true;
        st->last_click_hwnd = nullptr;
        st->last_click_uid = 0;
        st->last_click_tick = 0;
      } else {
        st->last_click_hwnd = target;
        st->last_click_uid = uid;
        st->last_click_tick = now;
      }
    } else {
      st->last_click_hwnd = nullptr;
      st->last_click_uid = 0;
      st->last_click_tick = 0;
    }
  }
  if (cleared_attention)
    queue_tray_listeners(st);

  if (target == nullptr || cb_msg == 0 || !IsWindow(target)) {
    g_print("[tray-host] activate skipped id=%llu right=%d target=%p cb=%u exe=%s\n",
            static_cast<unsigned long long>(id), right_click ? 1 : 0,
            static_cast<void*>(target), cb_msg, exe_base.c_str());
    return false;
  }

  const DWORD pid = window_pid_local(target);
  if (pid != 0)
    AllowSetForegroundWindow(pid);
  else
    AllowSetForegroundWindow(ASFW_ANY);
  // Mirror Explorer / classic systray: bring the icon's owner HWND to the
  // foreground before posting click/context-menu messages so TrackPopupMenu
  // stays open and responds to outside clicks reliably.
  SetForegroundWindow(target);

  POINT pt{screen_x, screen_y};
  if (pt.x == 0 && pt.y == 0)
    GetCursorPos(&pt);

  const auto msgs = build_tray_host_click_messages(
      cb_msg, uid, ver, right_click, is_double, pt.x, pt.y);
  bool any_posted = false;
  DWORD last_err = 0;
  for (const auto& m : msgs) {
    if (PostMessageW(target, m.msg, static_cast<WPARAM>(m.wparam),
                     static_cast<LPARAM>(m.lparam)) != FALSE) {
      any_posted = true;
    } else {
      last_err = GetLastError();
    }
  }
  if (!any_posted) {
    g_print("[tray-host] activate post failed id=%llu right=%d target=%p cb=%u ver=%u exe=%s err=%lu\n",
            static_cast<unsigned long long>(id), right_click ? 1 : 0,
            static_cast<void*>(target), cb_msg, ver, exe_base.c_str(),
            static_cast<unsigned long>(last_err));
  }
  return any_posted;
}

void tray_host_refresh_async(bool force) {
  std::shared_ptr<TrayHostState> st;
  {
    std::lock_guard<std::mutex> lk(g_host_mu);
    st = g_host_state;
  }
  if (st == nullptr || st->stopping.load(std::memory_order_acquire))
    return;
  HWND ctrl = st->ctrl_hwnd.load(std::memory_order_acquire);
  if (ctrl != nullptr) {
    // Only ask missing windows (wParam=0) unless no icons are registered yet,
    // avoiding duplicate icon creation on Intel Graphics Software (#552/#799).
    bool empty = false;
    {
      std::lock_guard<std::mutex> lk(st->data_mu);
      empty = st->icons.empty();
    }
    if (force || empty)
      PostMessageW(ctrl, kMsgAnnounceMissing, empty ? 1 : 0, 0);
  }
}

void tray_host_add_listener(SystrayChangedCallback cb, void* user_data) {
  if (cb == nullptr)
    return;
  std::shared_ptr<TrayHostState> st;
  {
    std::lock_guard<std::mutex> lk(g_host_mu);
    st = g_host_state;
  }
  if (st == nullptr)
    return;
  std::lock_guard<std::mutex> lk(st->data_mu);
  for (const auto& l : st->listeners) {
    if (l.cb == cb && l.user_data == user_data)
      return;
  }
  st->listeners.push_back(TrayListener{cb, user_data});
}

void tray_host_remove_listener(SystrayChangedCallback cb, void* user_data) {
  std::shared_ptr<TrayHostState> st;
  {
    std::lock_guard<std::mutex> lk(g_host_mu);
    st = g_host_state;
  }
  if (st == nullptr)
    return;
  std::lock_guard<std::mutex> lk(st->data_mu);
  st->listeners.erase(
      std::remove_if(st->listeners.begin(), st->listeners.end(),
                     [&](const TrayListener& l) {
                       return l.cb == cb && l.user_data == user_data;
                     }),
      st->listeners.end());
}

std::string tray_host_debug_inspect_json() {
  std::shared_ptr<TrayHostState> st;
  {
    std::lock_guard<std::mutex> lk(g_host_mu);
    st = g_host_state;
  }
  if (st == nullptr)
    return "{\"mode\":\"tray_host\",\"active\":false}";
  HWND host = st->host_hwnd.load(std::memory_order_acquire);
  HWND exp = find_explorer_shell_tray(host);
  std::string out = "{\"mode\":\"tray_host\",\"active\":";
  out += st->active.load(std::memory_order_acquire) ? "true" : "false";
  char hbuf[64];
  std::snprintf(hbuf, sizeof(hbuf), ",\"host_hwnd\":\"0x%llx\",\"explorer_hwnd\":\"0x%llx\"",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(host)),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(exp)));
  out += hbuf;
  out += ",\"items\":[";
  std::lock_guard<std::mutex> lk(st->data_mu);
  bool first = true;
  for (const auto& ic : st->icons) {
    if (!first)
      out.push_back(',');
    first = false;
    char ibuf[160];
    std::snprintf(
        ibuf, sizeof(ibuf),
        "{\"id\":%llu,\"uid\":%u,\"ver\":%u,\"cb\":%u,\"hidden\":%s,\"blank\":%s,\"has_guid\":%s,\"exe\":",
        static_cast<unsigned long long>(ic.id), ic.uid, ic.version, ic.cb_msg,
        ic.hidden ? "true" : "false", ic.blink_blank ? "true" : "false",
        ic.has_guid ? "true" : "false");
    out += ibuf;
    out += json_escape_local(ic.exe_base);
    out += ",\"tip\":";
    out += json_escape_local(ic.tip_utf8);
    out.push_back('}');
  }
  out += "]}";
  return out;
}

std::vector<std::string> tray_host_read_windows_promoted_exes() {
  std::vector<std::string> out;
  HKEY root = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER,
                    L"Control Panel\\NotifyIconSettings", 0, KEY_READ,
                    &root) != ERROR_SUCCESS) {
    return out;
  }
  wchar_t subname[256];
  for (DWORD idx = 0;; ++idx) {
    DWORD sublen = 256;
    if (RegEnumKeyExW(root, idx, subname, &sublen, nullptr, nullptr, nullptr,
                      nullptr) != ERROR_SUCCESS) {
      break;
    }
    HKEY sub = nullptr;
    if (RegOpenKeyExW(root, subname, 0, KEY_READ, &sub) != ERROR_SUCCESS)
      continue;
    DWORD promoted = 0;
    DWORD prom_sz = sizeof(promoted);
    DWORD type = 0;
    if (RegQueryValueExW(sub, L"IsPromoted", nullptr, &type,
                         reinterpret_cast<LPBYTE>(&promoted),
                         &prom_sz) == ERROR_SUCCESS &&
        type == REG_DWORD && promoted == 1) {
      wchar_t path[MAX_PATH * 2] = {};
      DWORD path_sz = sizeof(path);
      if (RegQueryValueExW(sub, L"ExecutablePath", nullptr, &type,
                           reinterpret_cast<LPBYTE>(path),
                           &path_sz) == ERROR_SUCCESS &&
          (type == REG_SZ || type == REG_EXPAND_SZ)) {
        std::wstring full(path);
        const size_t sep = full.find_last_of(L"\\/");
        const std::wstring base =
            (sep != std::wstring::npos) ? full.substr(sep + 1) : full;
        std::string exe = lower_ascii_local(wide_to_utf8_local(base));
        if (!exe.empty() &&
            std::find(out.begin(), out.end(), exe) == out.end()) {
          out.push_back(std::move(exe));
        }
      }
    }
    RegCloseKey(sub);
  }
  RegCloseKey(root);
  return out;
}

void tray_host_set_explorer_status_cb(TrayHostExplorerStatusCb cb) {
  g_explorer_status_cb.store(cb, std::memory_order_release);
}

}  // namespace winome
