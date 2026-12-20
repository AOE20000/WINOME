// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Dedicated background Win32 AppBar worker thread (ABM_NEW/ABM_QUERYPOS/
// ABM_SETPOS/ABM_REMOVE). Keeps all SHAppBarMessage calls off the GTK4 UI
// thread so Explorer wallpaper/shell locks never freeze WINOME (pitfalls #16).

#include "appbar-worker.h"
#include "native-taskbar.h"

#include <glib.h>
#include <shellapi.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

namespace winome {
namespace {

constexpr const wchar_t* kAppBarHostClass = L"WINOME_AppBarHost";
constexpr UINT kMsgAppBarCallback = WM_APP + 1;
constexpr UINT kMsgAppBarSync = WM_APP + 2;

struct AppBarWorkerState {
  AppBarWorkerCallbacks cbs{};
  std::mutex mu;
  RECT desired_mon{};
  int desired_strip = 0;
  bool has_desired = false;
  bool force_reregister = false;
  AppBarDedupState dedup{};

  std::atomic<HWND> hwnd{nullptr};
  std::atomic<bool> stopping{false};
  std::atomic<bool> pos_changed_queued{false};
  HANDLE ready_event = nullptr;
  HANDLE done_event = nullptr;

  ~AppBarWorkerState() {
    if (ready_event != nullptr) {
      CloseHandle(ready_event);
      ready_event = nullptr;
    }
    if (done_event != nullptr) {
      CloseHandle(done_event);
      done_event = nullptr;
    }
  }
};

std::mutex g_worker_mu;
std::shared_ptr<AppBarWorkerState> g_state;
std::thread g_worker_thread;

gboolean idle_dispatch_pos_changed(gpointer user_data) {
  auto* holder = static_cast<std::shared_ptr<AppBarWorkerState>*>(user_data);
  std::shared_ptr<AppBarWorkerState> st = *holder;
  delete holder;
  if (st != nullptr) {
    st->pos_changed_queued.store(false, std::memory_order_release);
    if (!st->stopping.load(std::memory_order_acquire) &&
        st->cbs.on_pos_changed != nullptr) {
      st->cbs.on_pos_changed();
    }
  }
  return G_SOURCE_REMOVE;
}

void perform_appbar_sync_on_worker(const std::shared_ptr<AppBarWorkerState>& st,
                                   HWND hwnd) {
  if (st == nullptr || hwnd == nullptr ||
      st->stopping.load(std::memory_order_acquire)) {
    return;
  }

  RECT mon{};
  int strip = 0;
  bool force_rereg = false;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    if (!st->has_desired)
      return;
    mon = st->desired_mon;
    strip = st->desired_strip;
    force_rereg = st->force_reregister;
    st->force_reregister = false;
  }

  if (mon.right <= mon.left || mon.bottom <= mon.top || strip <= 0)
    return;

  if (force_rereg) {
    if (st->dedup.registered) {
      APPBARDATA rem{};
      rem.cbSize = sizeof(rem);
      rem.hWnd = hwnd;
      SHAppBarMessage(ABM_REMOVE, &rem);
    }
    st->dedup.reset_for_explorer_restart();
  }

  if (!st->dedup.registered) {
    APPBARDATA reg{};
    reg.cbSize = sizeof(reg);
    reg.hWnd = hwnd;
    reg.uCallbackMessage = kMsgAppBarCallback;
    if (SHAppBarMessage(ABM_NEW, &reg) != FALSE) {
      st->dedup.registered = true;
    } else {
      // Explorer may be restarting or absent (rs-shell / no Explorer).
      // Workarea fallback in fullscreen-watcher still reserves SPI_SETWORKAREA.
      return;
    }
  }

  if (st->stopping.load(std::memory_order_acquire))
    return;

  APPBARDATA abd{};
  abd.cbSize = sizeof(abd);
  abd.hWnd = hwnd;
  abd.uEdge = ABE_TOP;
  abd.rc = RECT{mon.left, mon.top, mon.right, mon.top + strip};
  SHAppBarMessage(ABM_QUERYPOS, &abd);

  const RECT sanitized = compute_appbar_top_band(mon, abd.rc, strip);
  if (sanitized.right <= sanitized.left || sanitized.bottom <= sanitized.top)
    return;

  abd.rc = sanitized;
  if (st->dedup.should_send_setpos(ABE_TOP, abd.rc)) {
    SHAppBarMessage(ABM_SETPOS, &abd);
    g_print("[appbar] ABM_SETPOS top=(%ld,%ld,%ld,%ld) strip=%d\n",
            abd.rc.left, abd.rc.top, abd.rc.right, abd.rc.bottom, strip);
    // Explorer may briefly flash Shell_TrayWnd / Shell_SecondaryTrayWnd in
    // response to ABM_SETPOS; immediately suppress it off the UI thread.
    NativeTaskbar::request_rehide_async(nullptr, true, false);
  }
}

void remove_appbar_on_worker(const std::shared_ptr<AppBarWorkerState>& st,
                             HWND hwnd) {
  if (st == nullptr || hwnd == nullptr || !st->dedup.registered)
    return;
  APPBARDATA rem{};
  rem.cbSize = sizeof(rem);
  rem.hWnd = hwnd;
  SHAppBarMessage(ABM_REMOVE, &rem);
  st->dedup.reset_for_explorer_restart();
}

LRESULT CALLBACK appbar_host_wndproc(HWND hwnd,
                                     UINT msg,
                                     WPARAM wParam,
                                     LPARAM lParam) {
  auto* st_ptr =
      reinterpret_cast<std::shared_ptr<AppBarWorkerState>*>(
          GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCCREATE && lParam != 0) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    return DefWindowProcW(hwnd, msg, wParam, lParam);
  }

  if (st_ptr == nullptr || *st_ptr == nullptr)
    return DefWindowProcW(hwnd, msg, wParam, lParam);

  const std::shared_ptr<AppBarWorkerState>& st = *st_ptr;

  if (msg == kMsgAppBarSync) {
    perform_appbar_sync_on_worker(st, hwnd);
    return 0;
  }

  if (msg == kMsgAppBarCallback) {
    if (wParam == ABN_POSCHANGED &&
        !st->stopping.load(std::memory_order_acquire) &&
        st->cbs.on_pos_changed != nullptr) {
      bool expected = false;
      if (st->pos_changed_queued.compare_exchange_strong(
              expected, true, std::memory_order_acq_rel)) {
        auto* holder = new std::shared_ptr<AppBarWorkerState>(st);
        g_idle_add(idle_dispatch_pos_changed, holder);
      }
    }
    return 0;
  }

  if (msg == WM_CLOSE) {
    remove_appbar_on_worker(st, hwnd);
    DestroyWindow(hwnd);
    return 0;
  }

  if (msg == WM_DESTROY) {
    remove_appbar_on_worker(st, hwnd);
    st->hwnd.store(nullptr, std::memory_order_release);
    PostQuitMessage(0);
    return 0;
  }

  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void appbar_worker_thread_main(std::shared_ptr<AppBarWorkerState> st) {
  HINSTANCE inst = GetModuleHandleW(nullptr);
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = appbar_host_wndproc;
  wc.hInstance = inst;
  wc.lpszClassName = kAppBarHostClass;
  RegisterClassExW(&wc);

  // Use a zero-size hidden top-level WS_POPUP (not HWND_MESSAGE) so Explorer
  // delivers ABN_POSCHANGED callbacks reliably.
  auto* self_holder = new std::shared_ptr<AppBarWorkerState>(st);
  HWND hwnd = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kAppBarHostClass,
      L"WINOME AppBar Host", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst,
      self_holder);
  if (hwnd == nullptr) {
    delete self_holder;
    if (st->ready_event != nullptr)
      SetEvent(st->ready_event);
    if (st->done_event != nullptr)
      SetEvent(st->done_event);
    return;
  }

  st->hwnd.store(hwnd, std::memory_order_release);
  if (st->ready_event != nullptr)
    SetEvent(st->ready_event);

  // If a placement request arrived before window creation finished, run it now.
  bool pending = false;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    pending = st->has_desired;
  }
  if (pending && !st->stopping.load(std::memory_order_acquire))
    PostMessageW(hwnd, kMsgAppBarSync, 0, 0);

  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  delete self_holder;
  st->hwnd.store(nullptr, std::memory_order_release);
  if (st->done_event != nullptr)
    SetEvent(st->done_event);
}

}  // namespace

void appbar_worker_start(const AppBarWorkerCallbacks& cbs) {
  std::lock_guard<std::mutex> lock(g_worker_mu);
  if (g_state != nullptr && !g_state->stopping.load(std::memory_order_acquire))
    return;

  auto st = std::make_shared<AppBarWorkerState>();
  st->cbs = cbs;
  st->ready_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  st->done_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  g_state = st;

  g_worker_thread = std::thread(appbar_worker_thread_main, st);
  if (st->ready_event != nullptr)
    WaitForSingleObject(st->ready_event, 1500);
}

void appbar_worker_sync_top_bar_async(const RECT& monitor_rect,
                                      int strip_height) {
  std::shared_ptr<AppBarWorkerState> st;
  {
    std::lock_guard<std::mutex> lock(g_worker_mu);
    st = g_state;
  }
  if (st == nullptr || st->stopping.load(std::memory_order_acquire))
    return;

  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->desired_mon = monitor_rect;
    st->desired_strip = strip_height;
    st->has_desired = true;
  }
  HWND hwnd = st->hwnd.load(std::memory_order_acquire);
  if (hwnd != nullptr)
    PostMessageW(hwnd, kMsgAppBarSync, 0, 0);
}

void appbar_worker_on_explorer_restarted_async(const RECT& monitor_rect,
                                               int strip_height) {
  std::shared_ptr<AppBarWorkerState> st;
  {
    std::lock_guard<std::mutex> lock(g_worker_mu);
    st = g_state;
  }
  if (st == nullptr || st->stopping.load(std::memory_order_acquire))
    return;

  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->desired_mon = monitor_rect;
    st->desired_strip = strip_height;
    st->has_desired = true;
    st->force_reregister = true;
  }
  HWND hwnd = st->hwnd.load(std::memory_order_acquire);
  if (hwnd != nullptr)
    PostMessageW(hwnd, kMsgAppBarSync, 0, 0);
}

void appbar_worker_stop() {
  std::shared_ptr<AppBarWorkerState> st;
  std::thread th;
  {
    std::lock_guard<std::mutex> lock(g_worker_mu);
    st = std::move(g_state);
    th = std::move(g_worker_thread);
  }
  if (st == nullptr) {
    if (th.joinable())
      th.join();
    return;
  }

  st->stopping.store(true, std::memory_order_release);
  HWND hwnd = st->hwnd.load(std::memory_order_acquire);
  if (hwnd != nullptr)
    PostMessageW(hwnd, WM_CLOSE, 0, 0);

  bool finished = true;
  if (st->done_event != nullptr) {
    finished = (WaitForSingleObject(st->done_event, 600) == WAIT_OBJECT_0);
  }

  if (th.joinable()) {
    if (finished) {
      th.join();
    } else {
      // Explorer hung during ABM_REMOVE: detach safely (worker owns its own
      // shared_ptr<AppBarWorkerState>, zero static references per pitfalls #81).
      th.detach();
    }
  }
}

}  // namespace winome
