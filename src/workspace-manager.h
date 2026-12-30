// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Multi-monitor workspace manager supporting 3 modes:
//   1. "independent"  (WINOME built-in per-monitor workspace engine: keeps
//                     Windows native Desktop 0 as the always-active Live Stage
//                     and parks inactive per-monitor workspaces on native
//                     Desktop 1 via single-pass batch MoveViewToDesktop so
//                     Monitor 1 switching 1A -> 1B never touches Monitor 2).
//   2. "primary_only" (GNOME Shell default: workspaces live on the primary
//                     monitor; secondary-monitor user windows are auto-pinned
//                     across virtual desktops and unpinned on return/exit).
//   3. "span"         (Windows / GNOME span-displays: all monitors switch
//                     native virtual desktops together).

#pragma once

#include "virtual-desktop.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace winome {
namespace ws {

enum class MultiMonitorWorkspaceMode {
  Independent,
  PrimaryOnly,
  Span,
};

enum class WorkspaceBackend {
  NativeCom,
  PureWinomeSoftware,
};

inline const char* workspace_backend_to_string(WorkspaceBackend b) {
  return (b == WorkspaceBackend::PureWinomeSoftware) ? "pure_winome_software"
                                                     : "native_com";
}

inline MultiMonitorWorkspaceMode parse_workspace_mode(const std::string& s) {
  if (s == "primary_only")
    return MultiMonitorWorkspaceMode::PrimaryOnly;
  if (s == "span")
    return MultiMonitorWorkspaceMode::Span;
  return MultiMonitorWorkspaceMode::Independent;
}

inline const char* workspace_mode_to_string(MultiMonitorWorkspaceMode m) {
  switch (m) {
    case MultiMonitorWorkspaceMode::PrimaryOnly: return "primary_only";
    case MultiMonitorWorkspaceMode::Span:        return "span";
    case MultiMonitorWorkspaceMode::Independent:
    default:                                     return "independent";
  }
}

// --- Pure unit-testable core model for Independent per-monitor workspaces ---

struct LiveWindowSnapshot {
  uintptr_t hwnd = 0;
  uintptr_t monitor = 0;
  bool on_parking_desktop = false;  // true if currently cloaked/on Desktop 1
  bool is_foreground = false;       // true if currently the OS foreground window
};

struct BatchMoveIntent {
  uintptr_t hwnd = 0;
  int native_desktop = 0;  // 0 = Live Stage, 1 = Parking Desktop
};

// Collapse an existing queued batch and a newly enqueued batch into one
// latest-destination-wins list per HWND so rapid back-and-forth touchscreen
// workspace switches never accumulate unbounded Explorer COM move queues.
inline std::vector<BatchMoveIntent> coalesce_batch_move_intents(
    const std::vector<BatchMoveIntent>& existing,
    const std::vector<BatchMoveIntent>& incoming) {
  std::unordered_set<uintptr_t> incoming_hwnds;
  incoming_hwnds.reserve(incoming.size());
  for (const auto& op : incoming) {
    if (op.hwnd != 0)
      incoming_hwnds.insert(op.hwnd);
  }
  std::vector<BatchMoveIntent> out;
  out.reserve(existing.size() + incoming.size());
  for (const auto& op : existing) {
    if (op.hwnd != 0 && incoming_hwnds.find(op.hwnd) == incoming_hwnds.end())
      out.push_back(op);
  }
  // Deduplicate within incoming itself (keeping last entry per HWND to
  // preserve incoming's back-to-front Z-order for promoted windows).
  std::unordered_set<uintptr_t> seen_rev;
  seen_rev.reserve(incoming.size());
  std::vector<BatchMoveIntent> dedup_in;
  dedup_in.reserve(incoming.size());
  for (size_t i = incoming.size(); i > 0; --i) {
    const auto& op = incoming[i - 1];
    if (op.hwnd == 0)
      continue;
    if (seen_rev.insert(op.hwnd).second)
      dedup_in.push_back(op);
  }
  for (size_t i = dedup_in.size(); i > 0; --i)
    out.push_back(dedup_in[i - 1]);
  return out;
}

struct MonitorWorkspaceState {
  int count = 2;
  int active = 0;
};

struct WindowPlacement {
  uintptr_t monitor = 0;
  int workspace = 0;
};

class IndependentWorkspaceModel {
 public:
  static constexpr int kLiveDesktop = 0;
  static constexpr int kParkingDesktop = 1;
  // Grace period after issuing a native MoveViewToDesktop batch so transient
  // pre-cloak DWMWA_CLOAKED == 0 reads never steal parked windows into the
  // newly active workspace during rapid back-and-forth switches.
  static constexpr uint64_t kMoveGraceMs = 800;

  void ensure_monitor(uintptr_t mon) {
    if (mon == 0)
      return;
    if (monitors_.find(mon) == monitors_.end())
      monitors_[mon] = MonitorWorkspaceState{2, 0};
  }

  MonitorWorkspaceState state_for(uintptr_t mon) const {
    auto it = monitors_.find(mon);
    if (it != monitors_.end())
      return it->second;
    return MonitorWorkspaceState{2, 0};
  }

  // Reconcile tracked window table with live enumerated top-level windows:
  //   - Removes closed HWNDs.
  //   - Newly seen windows on Live Stage join their monitor's active workspace.
  //   - Visible (unparked) windows dragged to a different monitor automatically
  //     adopt the destination monitor's active workspace.
  //   - Parked windows stay assigned to their recorded (monitor, workspace).
  void reconcile(const std::vector<LiveWindowSnapshot>& live_windows,
                 uint64_t now_ms = 0) {
    std::unordered_set<uintptr_t> alive;
    alive.reserve(live_windows.size());
    for (const auto& w : live_windows) {
      if (w.hwnd == 0 || w.monitor == 0)
        continue;
      alive.insert(w.hwnd);
      ensure_monitor(w.monitor);
      const MonitorWorkspaceState& ms = monitors_[w.monitor];
      auto it = windows_.find(w.hwnd);
      if (it == windows_.end()) {
        // Brand-new window: visible windows belong to this monitor's active ws;
        // if an untracked window was already on parking desktop, keep it on
        // the nearest inactive workspace (1 if active==0 else 0).
        int ws = w.on_parking_desktop ? (ms.active == 0 ? 1 : 0) : ms.active;
        if (ws >= ms.count)
          monitors_[w.monitor].count = ws + 1;
        windows_[w.hwnd] = WindowPlacement{w.monitor, ws};
      } else {
        auto git = move_grace_until_ms_.find(w.hwnd);
        const bool in_move_grace =
            (now_ms > 0 && git != move_grace_until_ms_.end() &&
             now_ms < git->second);
        if (!w.on_parking_desktop && it->second.monitor != w.monitor &&
            !in_move_grace) {
          // User dragged this live window onto another monitor.
          it->second.monitor = w.monitor;
          it->second.workspace = ms.active;
        } else if (!w.on_parking_desktop && it->second.workspace != ms.active &&
                   sticky_.find(w.hwnd) == sticky_.end() && !in_move_grace) {
          // In live runtime (now_ms > 0), only pull a parked window onto the
          // active workspace if it actually became the foreground window (e.g.
          // user clicked its tray icon or notification). Never reassign based
          // on a transient background DWMWA_CLOAKED == 0 sample during rapid
          // workspace switching.
          if (now_ms == 0 || w.is_foreground)
            it->second.workspace = ms.active;
        }
      }
    }

    for (auto it = windows_.begin(); it != windows_.end();) {
      if (alive.find(it->first) == alive.end()) {
        sticky_.erase(it->first);
        move_grace_until_ms_.erase(it->first);
        it = windows_.erase(it);
      } else {
        ++it;
      }
    }
  }

  bool is_in_move_grace(uintptr_t hwnd, uint64_t now_ms) const {
    if (hwnd == 0 || now_ms == 0)
      return false;
    auto it = move_grace_until_ms_.find(hwnd);
    return it != move_grace_until_ms_.end() && now_ms < it->second;
  }

  void mark_sticky(uintptr_t hwnd) {
    if (hwnd != 0)
      sticky_.insert(hwnd);
  }

  bool is_sticky(uintptr_t hwnd) const {
    return sticky_.find(hwnd) != sticky_.end();
  }

  std::unordered_set<uintptr_t> tracked_hwnds_snapshot() const {
    std::unordered_set<uintptr_t> out;
    out.reserve(windows_.size());
    for (const auto& kv : windows_)
      out.insert(kv.first);
    return out;
  }

  int window_workspace(uintptr_t hwnd, uintptr_t fallback_mon = 0) const {
    auto it = windows_.find(hwnd);
    if (it != windows_.end())
      return it->second.workspace;
    if (fallback_mon != 0)
      return state_for(fallback_mon).active;
    return 0;
  }

  bool find_window(uintptr_t hwnd, WindowPlacement* out) const {
    auto it = windows_.find(hwnd);
    if (it == windows_.end())
      return false;
    if (out != nullptr)
      *out = it->second;
    return true;
  }

  // Switch ONLY @mon from its current workspace to @target_ws.
  // Returns a deterministic two-phase batch of native desktop moves (only
  // touching windows owned by @mon):
  //   Phase 1: park all outgoing (@old_ws) windows onto kParkingDesktop first.
  //   Phase 2: bring incoming (@target_ws) windows onto kLiveDesktop in
  //            back-to-front Z-order (largest z_order_rank first, smallest
  //            last, with @promote_hwnd very last) so Explorer uncloaking
  //            preserves window stacking instead of scrambling hash order.
  std::vector<BatchMoveIntent> switch_monitor(
      uintptr_t mon,
      int target_ws,
      uint64_t now_ms = 0,
      const std::unordered_map<uintptr_t, int>* z_order_ranks = nullptr,
      uintptr_t promote_hwnd = 0) {
    std::vector<BatchMoveIntent> park_moves;
    std::vector<BatchMoveIntent> live_moves;
    if (mon == 0)
      return park_moves;
    ensure_monitor(mon);
    MonitorWorkspaceState& ms = monitors_[mon];
    target_ws = std::clamp(target_ws, 0, std::max(ms.count - 1, 0));
    if (target_ws == ms.active)
      return park_moves;

    const int old_ws = ms.active;
    ms.active = target_ws;

    for (const auto& kv : windows_) {
      if (kv.second.monitor != mon)
        continue;
      if (sticky_.find(kv.first) != sticky_.end())
        continue;
      if (kv.second.workspace == old_ws) {
        park_moves.push_back(BatchMoveIntent{kv.first, kParkingDesktop});
        if (now_ms > 0)
          move_grace_until_ms_[kv.first] = now_ms + kMoveGraceMs;
      } else if (kv.second.workspace == target_ws) {
        live_moves.push_back(BatchMoveIntent{kv.first, kLiveDesktop});
        if (now_ms > 0)
          move_grace_until_ms_[kv.first] = now_ms + kMoveGraceMs;
      }
    }

    auto rank_of = [&](uintptr_t h) -> int {
      if (z_order_ranks != nullptr) {
        auto it = z_order_ranks->find(h);
        if (it != z_order_ranks->end())
          return it->second;
      }
      return 0x3fffffff;
    };
    std::sort(live_moves.begin(), live_moves.end(),
              [&](const BatchMoveIntent& a, const BatchMoveIntent& b) {
                if (promote_hwnd != 0) {
                  if (a.hwnd == promote_hwnd)
                    return false;
                  if (b.hwnd == promote_hwnd)
                    return true;
                }
                const int ra = rank_of(a.hwnd);
                const int rb = rank_of(b.hwnd);
                if (ra != rb)
                  return ra > rb;  // backmost (larger rank) first, frontmost last
                return a.hwnd < b.hwnd;
              });

    park_moves.reserve(park_moves.size() + live_moves.size());
    for (const auto& m : live_moves)
      park_moves.push_back(m);
    return park_moves;
  }

  // Move a single window to @target_ws on @mon (auto-growing workspace count
  // if @target_ws == ms.count). Returns the native move (0 or 1) if needed.
  std::vector<BatchMoveIntent> move_window(uintptr_t hwnd,
                                           uintptr_t mon,
                                           int target_ws,
                                           uint64_t now_ms = 0) {
    std::vector<BatchMoveIntent> moves;
    if (hwnd == 0 || mon == 0 || target_ws < 0)
      return moves;
    uintptr_t prev_mon = 0;
    auto prev_it = windows_.find(hwnd);
    if (prev_it != windows_.end())
      prev_mon = prev_it->second.monitor;
    ensure_monitor(mon);
    MonitorWorkspaceState& ms = monitors_[mon];
    if (target_ws >= ms.count)
      ms.count = target_ws + 1;
    windows_[hwnd] = WindowPlacement{mon, target_ws};
    if (sticky_.find(hwnd) == sticky_.end()) {
      moves.push_back(BatchMoveIntent{
          hwnd, target_ws == ms.active ? kLiveDesktop : kParkingDesktop});
      if (now_ms > 0)
        move_grace_until_ms_[hwnd] = now_ms + kMoveGraceMs;
    }
    sync_dynamic(mon);
    if (prev_mon != 0 && prev_mon != mon)
      sync_dynamic(prev_mon);
    return moves;
  }

  // Create a new workspace at the end of @mon and return its index.
  int create_workspace(uintptr_t mon) {
    ensure_monitor(mon);
    MonitorWorkspaceState& ms = monitors_[mon];
    const int idx = ms.count;
    ++ms.count;
    return idx;
  }

  // Insert a new empty workspace at @insert_index on @mon (shifting windows
  // and active index >= insert_index up by 1). Returns the inserted index.
  int insert_workspace(uintptr_t mon, int insert_index) {
    ensure_monitor(mon);
    MonitorWorkspaceState& ms = monitors_[mon];
    const int idx = std::clamp(insert_index, 0, ms.count);
    ++ms.count;
    if (ms.active >= idx)
      ++ms.active;
    for (auto& kv : windows_) {
      if (kv.second.monitor == mon && kv.second.workspace >= idx)
        ++kv.second.workspace;
    }
    return idx;
  }

  // Remove workspace @index on @mon, shifting its windows to an adjacent
  // fallback workspace and decrementing higher indices.
  std::vector<BatchMoveIntent> remove_workspace(uintptr_t mon, int index) {
    std::vector<BatchMoveIntent> moves;
    ensure_monitor(mon);
    MonitorWorkspaceState& ms = monitors_[mon];
    if (ms.count <= 1 || index < 0 || index >= ms.count)
      return moves;

    const int fallback = (index > 0) ? (index - 1) : 0;
    const bool was_active = (ms.active == index);
    if (ms.active > index)
      --ms.active;
    else if (was_active)
      ms.active = fallback;
    --ms.count;

    for (auto& kv : windows_) {
      if (kv.second.monitor != mon)
        continue;
      if (kv.second.workspace == index) {
        kv.second.workspace = fallback;
        if (sticky_.find(kv.first) == sticky_.end() &&
            fallback == ms.active) {
          moves.push_back(BatchMoveIntent{kv.first, kLiveDesktop});
        }
      } else if (kv.second.workspace > index) {
        --kv.second.workspace;
      }
    }
    return moves;
  }

  // GNOME dynamic workspaces per monitor:
  //   - Always keep at least 2 workspaces (and always 1 trailing empty ws).
  //   - Never prune the currently active workspace while the user is on it.
  //   - Prune intermediate empty workspaces (except active) and extra trailing
  //     empty workspaces (except active).
  bool sync_dynamic(uintptr_t mon) {
    if (mon == 0)
      return false;
    ensure_monitor(mon);
    MonitorWorkspaceState& ms = monitors_[mon];
    if (ms.count < 1)
      ms.count = 1;

    std::vector<int> counts(static_cast<size_t>(ms.count), 0);
    for (const auto& kv : windows_) {
      if (sticky_.find(kv.first) != sticky_.end())
        continue;
      if (kv.second.monitor == mon && kv.second.workspace >= 0 &&
          kv.second.workspace < ms.count) {
        ++counts[static_cast<size_t>(kv.second.workspace)];
      }
    }

    bool changed = false;
    // Remove intermediate empty workspaces (highest index first) except active.
    for (int i = ms.count - 2; i >= 0; --i) {
      if (ms.count <= 2)
        break;
      if (i != ms.active && counts[static_cast<size_t>(i)] == 0) {
        // Shift windows above i down by 1.
        for (auto& kv : windows_) {
          if (kv.second.monitor == mon && kv.second.workspace > i)
            --kv.second.workspace;
        }
        if (ms.active > i)
          --ms.active;
        counts.erase(counts.begin() + i);
        --ms.count;
        changed = true;
      }
    }

    // Remove extra trailing empty workspaces beyond a single trailing empty ws,
    // never removing the active workspace.
    while (ms.count > 2 &&
           counts[static_cast<size_t>(ms.count - 1)] == 0 &&
           counts[static_cast<size_t>(ms.count - 2)] == 0 &&
           ms.active != ms.count - 1) {
      counts.pop_back();
      --ms.count;
      changed = true;
    }

    // Ensure at least one trailing empty workspace (or 2 total).
    if (ms.count < 2 || counts.back() > 0) {
      ++ms.count;
      changed = true;
    }

    if (ms.active >= ms.count)
      ms.active = ms.count - 1;
    return changed;
  }

  // Produce batch moves returning ALL parked windows across ALL monitors to
  // Live Stage (Desktop 0), used when shutting down or leaving Independent mode.
  std::vector<BatchMoveIntent> build_restore_all_to_live_moves() const {
    std::vector<BatchMoveIntent> moves;
    for (const auto& kv : windows_) {
      if (sticky_.find(kv.first) != sticky_.end())
        continue;
      auto mit = monitors_.find(kv.second.monitor);
      const int active = (mit != monitors_.end()) ? mit->second.active : 0;
      if (kv.second.workspace != active)
        moves.push_back(BatchMoveIntent{kv.first, kLiveDesktop});
    }
    return moves;
  }

  void clear() {
    monitors_.clear();
    windows_.clear();
    sticky_.clear();
    move_grace_until_ms_.clear();
  }

 private:
  std::unordered_map<uintptr_t, MonitorWorkspaceState> monitors_;
  std::unordered_map<uintptr_t, WindowPlacement> windows_;
  std::unordered_set<uintptr_t> sticky_;
  std::unordered_map<uintptr_t, uint64_t> move_grace_until_ms_;
};

// --- Runtime WorkspaceManager API -------------------------------------------

// Callback invoked on the GTK main thread whenever workspace count or active
// index changes. @monitor == nullptr indicates a global (Span-mode) change;
// non-null @monitor indicates only that display's workspaces changed.
using WorkspaceChangedCallback = void (*)(HMONITOR monitor,
                                          int count,
                                          int active_index,
                                          void* user_data);

void init();
void shutdown();

// Refresh monitor topology & reconcile auto-pin / independent state.
void on_monitors_changed();

// Effective active mode:
// - When Windows native VD COM is unavailable or tripped (P5-2), ALWAYS promote
//   to Independent mode backed by WINOME's pure Win32 software virtual desktop
//   engine instead of disabling virtual desktops.
// - Independent works on BOTH single- and multi-monitor setups so workspace
//   switching never invokes Windows 11's SwitchDesktop.
// - On single-monitor setups, when Windows Desktop Slideshow (BackgroundType=2)
//   is configured, Span/PrimaryOnly automatically promote to Independent so
//   Explorer never reverts Slideshow to a stale static wallpaper.
inline MultiMonitorWorkspaceMode resolve_effective_workspace_mode(
    MultiMonitorWorkspaceMode configured,
    int monitor_count,
    bool vd_available,
    bool windows_slideshow_configured) {
  if (!vd_available)
    return MultiMonitorWorkspaceMode::Independent;
  if (configured == MultiMonitorWorkspaceMode::Independent)
    return MultiMonitorWorkspaceMode::Independent;
  if (monitor_count <= 1) {
    return windows_slideshow_configured
               ? MultiMonitorWorkspaceMode::Independent
               : MultiMonitorWorkspaceMode::Span;
  }
  return configured;
}

inline WorkspaceBackend resolve_effective_workspace_backend(
    bool vd_available,
    bool parking_desktop_ready) {
  return (vd_available && parking_desktop_ready)
             ? WorkspaceBackend::NativeCom
             : WorkspaceBackend::PureWinomeSoftware;
}

// Pure crash-recovery helpers for software-hidden workspace windows
// (persists hex HWND + decimal PID pairs so recovery never unhides a recycled
// HWND belonging to a different process).
inline std::string serialize_software_hidden_recovery(
    const std::vector<std::pair<uintptr_t, uint32_t>>& entries) {
  std::string out;
  char buf[64];
  for (const auto& kv : entries) {
    if (kv.first == 0 || kv.second == 0)
      continue;
    std::snprintf(buf, sizeof(buf), "%llx %u\n",
                  static_cast<unsigned long long>(kv.first),
                  static_cast<unsigned>(kv.second));
    out += buf;
  }
  return out;
}

inline std::vector<std::pair<uintptr_t, uint32_t>>
parse_software_hidden_recovery(const std::string& raw) {
  std::vector<std::pair<uintptr_t, uint32_t>> out;
  size_t pos = 0;
  while (pos < raw.size()) {
    size_t nl = raw.find('\n', pos);
    const size_t end = (nl == std::string::npos) ? raw.size() : nl;
    const std::string line = raw.substr(pos, end - pos);
    unsigned long long h = 0;
    unsigned pid = 0;
    if (std::sscanf(line.c_str(), "%llx %u", &h, &pid) == 2 &&
        h != 0 && pid != 0) {
      out.emplace_back(static_cast<uintptr_t>(h), static_cast<uint32_t>(pid));
    }
    if (nl == std::string::npos)
      break;
    pos = nl + 1;
  }
  return out;
}

MultiMonitorWorkspaceMode effective_mode();
WorkspaceBackend active_backend();
bool is_independent_active();
bool is_pure_winome_fallback_active();
bool is_software_hidden(HWND hwnd);
void on_vd_availability_changed();

// Re-evaluates workspace mode after Windows wallpaper/slideshow settings change
// (e.g., enabling Slideshow on a single-monitor setup promotes to Independent).
void on_wallpaper_mode_changed();

// True when Independent mode currently holds any windows parked on Desktop 1.
bool has_parked_windows();

// Crash/startup recovery helper: moves any stranded user windows from native
// Desktop 1 (kParkingDesktop) back to Desktop 0 and switches to Desktop 0.
void rescue_parked_windows_on_recovery();

// Query workspaces for a specific monitor (nullptr -> active monitor).
int count_for_monitor(HMONITOR mon);
int active_for_monitor(HMONITOR mon);
std::vector<vd::DesktopInfo> desktops_for_monitor(HMONITOR mon);

// Switch workspace for @mon (nullptr -> active monitor). When @promote_hwnd is
// non-null, Independent mode brings it last (topmost) onto the live desktop.
bool switch_to(HMONITOR mon, int target_index, HWND promote_hwnd = nullptr);

// Non-blocking variant for UI-driven Overview switches: returns immediately on
// the GTK main thread and coalesces Span/PrimaryOnly native VD switches onto
// the background worker (latest target wins).
bool switch_to_async(HMONITOR mon, int target_index);

// Create or remove a workspace on @mon.
bool create_workspace(HMONITOR mon);
int insert_workspace(HMONITOR mon, int insert_index);
bool remove_workspace(HMONITOR mon, int index);

// Pure helper: whether Quick Settings should show the secondary-monitor
// workspace-mode toggle (only when more than one monitor is connected).
inline bool should_show_quick_settings_ws_mode_toggle(size_t monitor_count) {
  return monitor_count > 1;
}

// Pure helper: cycle through the three multi-monitor workspace modes when
// clicking the Quick Settings pill button directly.
inline std::string next_multi_monitor_workspace_mode(
    const std::string& current) {
  if (current == "independent")
    return "primary_only";
  if (current == "primary_only")
    return "span";
  return "independent";
}

// Pure helper: compute destination window RECT when transferring a window
// across monitors (unit-tested in winome-tests). Preserves size (clamped to
// @dst_work); uses @drop_pt when dropped directly on a non-overview desktop,
// or maps proportionally from @src_mon onto @dst_work when dropped into an
// open Overview.
inline RECT compute_cross_monitor_window_rect(const RECT& src_win,
                                              const RECT& src_mon,
                                              const RECT& dst_work,
                                              POINT drop_pt,
                                              bool use_drop_point) {
  const int dst_w = std::max<int>(dst_work.right - dst_work.left, 100);
  const int dst_h = std::max<int>(dst_work.bottom - dst_work.top, 100);
  const int orig_w = std::max<int>(src_win.right - src_win.left, 160);
  const int orig_h = std::max<int>(src_win.bottom - src_win.top, 120);
  const int w = std::min(orig_w, dst_w);
  const int h = std::min(orig_h, dst_h);

  int x = dst_work.left + (dst_w - w) / 2;
  int y = dst_work.top + (dst_h - h) / 2;
  if (use_drop_point) {
    x = drop_pt.x - w / 2;
    y = drop_pt.y - 24;
  } else {
    const int src_w = std::max<int>(src_mon.right - src_mon.left, 1);
    const int src_h = std::max<int>(src_mon.bottom - src_mon.top, 1);
    const double rx =
        static_cast<double>(src_win.left - src_mon.left) / static_cast<double>(src_w);
    const double ry =
        static_cast<double>(src_win.top - src_mon.top) / static_cast<double>(src_h);
    x = dst_work.left + static_cast<int>(std::lround(rx * dst_w));
    y = dst_work.top + static_cast<int>(std::lround(ry * dst_h));
  }

  x = std::clamp(x, static_cast<int>(dst_work.left),
                 std::max<int>(dst_work.left, dst_work.right - w));
  y = std::clamp(y, static_cast<int>(dst_work.top),
                 std::max<int>(dst_work.top, dst_work.bottom - h));
  return RECT{x, y, x + w, y + h};
}

// Query or move a specific window's workspace.
int window_workspace(HWND hwnd, HMONITOR mon_hint = nullptr);
bool window_belongs_to_monitor(HWND hwnd, HMONITOR mon);
HMONITOR window_model_monitor(HWND hwnd);
bool is_window_in_move_grace(HWND hwnd);
bool window_on_active_workspace(HWND hwnd, HMONITOR mon_hint = nullptr);
bool move_window_to_workspace(HWND hwnd, HMONITOR mon, int target_index);

// Defer dynamic empty-workspace pruning during active Overview workspace-switch
// animations so leaving an empty workspace slides cleanly before removal (Item 33).
void set_defer_dynamic_prune(bool defer);
bool is_defer_dynamic_prune();

// Transfer @hwnd onto (@dst_mon, @dst_ws), repositioning it across displays
// cleanly (handling normal, maximized, and minimized windows) and updating
// workspace assignment across all 3 multi-monitor modes.
bool transfer_window_to_monitor_workspace(HWND hwnd,
                                          HMONITOR dst_mon,
                                          int dst_ws,
                                          POINT drop_pt,
                                          bool use_drop_point);

// Synchronize dynamic workspaces for @mon (returns true if count changed).
bool sync_dynamic_workspaces(HMONITOR mon);

// Reconcile live windows ONCE and synchronize dynamic workspaces across all
// connected monitors (avoids N redundant EnumWindows passes on linked open).
bool sync_dynamic_workspaces_all();

// True if create/remove/move workspace operations are supported right now.
bool can_manage_workspaces();

// Subscribe/unsubscribe to workspace change notifications (main thread).
void add_change_listener(WorkspaceChangedCallback cb, void* user_data);
void remove_change_listener(WorkspaceChangedCallback cb, void* user_data);

}  // namespace ws
}  // namespace winome
