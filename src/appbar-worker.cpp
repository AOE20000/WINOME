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

constexpr const wchar_t* kAppBarCtrlClass = L"WINOME_AppBarCtrl";
constexpr const wchar_t* kAppBarHostClass = L"WINOME_AppBarHost";
constexpr UINT kMsgAppBarCallback = WM_APP + 1;
constexpr UINT kMsgAppBarSync = WM_APP + 2;

struct AppBarHostSlot {
  HWND hwnd = nullptr;
  LONG origin_x = 0;
  LONG origin_y = 0;
  bool has_origin = false;
  AppBarDedupState dedup{};
};

struct AppBarWorkerState {
  AppBarWorkerCallbacks cbs{};
  std::mutex mu;
  std::vector<AppBarBandTarget> desired_targets;
  bool has_desired = false;
  bool force_reregister = false;

  // Accessed exclusively on the AppBar worker thread.
  std::vector<AppBarHostSlot> slots;
  std::shared_ptr<AppBarWorkerState>* thread_self_holder = nullptr;

  std::atomic<HWND> ctrl_hwnd{nullptr};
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

void remove_slot_registration(AppBarHostSlot& slot) {
  if (slot.hwnd == nullptr || !slot.dedup.registered)
    return;
  APPBARDATA rem{};
  rem.cbSize = sizeof(rem);
  rem.hWnd = slot.hwnd;
  SHAppBarMessage(ABM_REMOVE, &rem);
  slot.dedup.reset_for_explorer_restart();
}

void destroy_appbar_slot(AppBarHostSlot& slot) {
  remove_slot_registration(slot);
  if (slot.hwnd != nullptr) {
    HWND h = slot.hwnd;
    slot.hwnd = nullptr;
    if (IsWindow(h))
      DestroyWindow(h);
  }
  slot.has_origin = false;
}

void destroy_all_appbar_slots(const std::shared_ptr<AppBarWorkerState>& st) {
  if (st == nullptr)
    return;
  for (auto& slot : st->slots)
    destroy_appbar_slot(slot);
  st->slots.clear();
}

HWND create_appbar_host_window(const std::shared_ptr<AppBarWorkerState>& st,
                               LONG x,
                               LONG y) {
  if (st == nullptr || st->thread_self_holder == nullptr)
    return nullptr;
  HINSTANCE inst = GetModuleHandleW(nullptr);
  // Zero-size hidden top-level WS_POPUP positioned at the target monitor's
  // origin so MonitorFromWindow() and per-monitor DPI context match the target
  // display, and Explorer delivers ABN_POSCHANGED reliably.
  return CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kAppBarHostClass,
      L"WINOME AppBar Host", WS_POPUP, static_cast<int>(x), static_cast<int>(y),
      0, 0, nullptr, nullptr, inst, st->thread_self_holder);
}

void perform_appbar_sync_on_worker(const std::shared_ptr<AppBarWorkerState>& st) {
  if (st == nullptr || st->stopping.load(std::memory_order_acquire))
    return;

  std::vector<AppBarBandTarget> targets;
  bool force_rereg = false;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    if (!st->has_desired)
      return;
    targets = st->desired_targets;
    force_rereg = st->force_reregister;
    st->force_reregister = false;
  }

  targets = normalize_appbar_band_targets(targets);

  if (force_rereg) {
    for (auto& slot : st->slots)
      remove_slot_registration(slot);
  }

  while (st->slots.size() > targets.size()) {
    destroy_appbar_slot(st->slots.back());
    st->slots.pop_back();
  }

  bool any_setpos_sent = false;
  for (size_t i = 0; i < targets.size(); ++i) {
    if (st->stopping.load(std::memory_order_acquire))
      return;

    const RECT& mon = targets[i].monitor_rect;
    const int strip = targets[i].strip_height;
    if (i >= st->slots.size())
      st->slots.emplace_back();

    AppBarHostSlot& slot = st->slots[i];
    if (slot.hwnd == nullptr || !IsWindow(slot.hwnd)) {
      slot.dedup.reset_for_explorer_restart();
      slot.hwnd = create_appbar_host_window(st, mon.left, mon.top);
      slot.origin_x = mon.left;
      slot.origin_y = mon.top;
      slot.has_origin = (slot.hwnd != nullptr);
    } else if (!slot.has_origin || slot.origin_x != mon.left ||
               slot.origin_y != mon.top) {
      SetWindowPos(slot.hwnd, nullptr, static_cast<int>(mon.left),
                   static_cast<int>(mon.top), 0, 0,
                   SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
      slot.origin_x = mon.left;
      slot.origin_y = mon.top;
      slot.has_origin = true;
    }
    if (slot.hwnd == nullptr)
      continue;

    if (!slot.dedup.registered) {
      APPBARDATA reg{};
      reg.cbSize = sizeof(reg);
      reg.hWnd = slot.hwnd;
      reg.uCallbackMessage = kMsgAppBarCallback;
      if (SHAppBarMessage(ABM_NEW, &reg) != FALSE) {
        slot.dedup.registered = true;
      } else {
        // Explorer may be restarting or absent (rs-shell / no Explorer).
        // SPI_SETWORKAREA fallback still reserves monitor workareas.
        continue;
      }
    }

    if (st->stopping.load(std::memory_order_acquire))
      return;

    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd = slot.hwnd;
    abd.uEdge = ABE_TOP;
    abd.rc = RECT{mon.left, mon.top, mon.right, mon.top + strip};
    SHAppBarMessage(ABM_QUERYPOS, &abd);

    const RECT sanitized = compute_appbar_top_band(mon, abd.rc, strip);
    if (sanitized.right <= sanitized.left || sanitized.bottom <= sanitized.top)
      continue;

    abd.rc = sanitized;
    if (slot.dedup.should_send_setpos(ABE_TOP, abd.rc)) {
      SHAppBarMessage(ABM_SETPOS, &abd);
      g_print("[appbar] ABM_SETPOS slot=%zu top=(%ld,%ld,%ld,%ld) strip=%d\n",
              i, abd.rc.left, abd.rc.top, abd.rc.right, abd.rc.bottom, strip);
      any_setpos_sent = true;
    }
  }

  if (any_setpos_sent) {
    // Explorer may briefly flash Shell_TrayWnd / Shell_SecondaryTrayWnd in
    // response to ABM_SETPOS; immediately suppress it off the UI thread.
    NativeTaskbar::request_rehide_async(nullptr, true, false);
  }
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

  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK appbar_ctrl_wndproc(HWND hwnd,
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
    perform_appbar_sync_on_worker(st);
    return 0;
  }

  if (msg == WM_CLOSE) {
    destroy_all_appbar_slots(st);
    DestroyWindow(hwnd);
    return 0;
  }

  if (msg == WM_DESTROY) {
    destroy_all_appbar_slots(st);
    st->ctrl_hwnd.store(nullptr, std::memory_order_release);
    PostQuitMessage(0);
    return 0;
  }

  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void appbar_worker_thread_main(std::shared_ptr<AppBarWorkerState> st) {
  HINSTANCE inst = GetModuleHandleW(nullptr);
  WNDCLASSEXW ctrl_wc{};
  ctrl_wc.cbSize = sizeof(ctrl_wc);
  ctrl_wc.lpfnWndProc = appbar_ctrl_wndproc;
  ctrl_wc.hInstance = inst;
  ctrl_wc.lpszClassName = kAppBarCtrlClass;
  RegisterClassExW(&ctrl_wc);

  WNDCLASSEXW host_wc{};
  host_wc.cbSize = sizeof(host_wc);
  host_wc.lpfnWndProc = appbar_host_wndproc;
  host_wc.hInstance = inst;
  host_wc.lpszClassName = kAppBarHostClass;
  RegisterClassExW(&host_wc);

  auto* self_holder = new std::shared_ptr<AppBarWorkerState>(st);
  st->thread_self_holder = self_holder;
  HWND ctrl_hwnd = CreateWindowExW(
      WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kAppBarCtrlClass,
      L"WINOME AppBar Ctrl", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst,
      self_holder);
  if (ctrl_hwnd == nullptr) {
    st->thread_self_holder = nullptr;
    delete self_holder;
    if (st->ready_event != nullptr)
      SetEvent(st->ready_event);
    if (st->done_event != nullptr)
      SetEvent(st->done_event);
    return;
  }

  st->ctrl_hwnd.store(ctrl_hwnd, std::memory_order_release);
  if (st->ready_event != nullptr)
    SetEvent(st->ready_event);

  // If a placement request arrived before window creation finished, run it now.
  bool pending = false;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    pending = st->has_desired;
  }
  if (pending && !st->stopping.load(std::memory_order_acquire))
    PostMessageW(ctrl_hwnd, kMsgAppBarSync, 0, 0);

  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  destroy_all_appbar_slots(st);
  st->thread_self_holder = nullptr;
  delete self_holder;
  st->ctrl_hwnd.store(nullptr, std::memory_order_release);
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

void appbar_worker_sync_top_bars_async(
    const std::vector<AppBarBandTarget>& targets) {
  std::shared_ptr<AppBarWorkerState> st;
  {
    std::lock_guard<std::mutex> lock(g_worker_mu);
    st = g_state;
  }
  if (st == nullptr || st->stopping.load(std::memory_order_acquire))
    return;

  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->desired_targets = targets;
    st->has_desired = true;
  }
  HWND hwnd = st->ctrl_hwnd.load(std::memory_order_acquire);
  if (hwnd != nullptr)
    PostMessageW(hwnd, kMsgAppBarSync, 0, 0);
}

void appbar_worker_sync_top_bar_async(const RECT& monitor_rect,
                                      int strip_height) {
  appbar_worker_sync_top_bars_async({AppBarBandTarget{monitor_rect, strip_height}});
}

void appbar_worker_on_explorer_restarted_async(
    const std::vector<AppBarBandTarget>& targets) {
  std::shared_ptr<AppBarWorkerState> st;
  {
    std::lock_guard<std::mutex> lock(g_worker_mu);
    st = g_state;
  }
  if (st == nullptr || st->stopping.load(std::memory_order_acquire))
    return;

  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->desired_targets = targets;
    st->has_desired = true;
    st->force_reregister = true;
  }
  HWND hwnd = st->ctrl_hwnd.load(std::memory_order_acquire);
  if (hwnd != nullptr)
    PostMessageW(hwnd, kMsgAppBarSync, 0, 0);
}

void appbar_worker_on_explorer_restarted_async(const RECT& monitor_rect,
                                               int strip_height) {
  appbar_worker_on_explorer_restarted_async(
      {AppBarBandTarget{monitor_rect, strip_height}});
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
  HWND hwnd = st->ctrl_hwnd.load(std::memory_order_acquire);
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
