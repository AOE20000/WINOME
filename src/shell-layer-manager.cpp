// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "shell-layer-manager.h"

#include "easing.h"
#include "gtk-win32-utils.h"
#include "host-utils.h"
#include "virtual-desktop.h"

#include <dwmapi.h>
#include <gdk/win32/gdkwin32.h>

#include <algorithm>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

namespace winome {
namespace {

struct ScopeBoolGuard {
  bool& flag;
  explicit ScopeBoolGuard(bool& f) : flag(f) { flag = true; }
  ~ScopeBoolGuard() { flag = false; }
};

HWND resolve_widget_hwnd(GtkWidget* window) {
  return winome::gtk_widget_win32_hwnd(window);
}

bool is_monitor_grouped_tier(uint8_t tier) {
  return tier == 4 || tier == 6;
}

}  // namespace

const char* shell_layer_band_name(ShellLayerBand band) {
  switch (band) {
    case ShellLayerBand::L1_EmergencyModal:
      return "L1_EmergencyModal";
    case ShellLayerBand::L2_TransientFeedback:
      return "L2_TransientFeedback";
    case ShellLayerBand::L3_InteractivePopover:
      return "L3_InteractivePopover";
    case ShellLayerBand::L4a_PanelMirror:
      return "L4a_PanelMirror";
    case ShellLayerBand::L4b_PanelHost:
      return "L4b_PanelHost";
    case ShellLayerBand::L5_OverviewChrome:
      return "L5_OverviewChrome";
    case ShellLayerBand::L6a_OverviewDComp:
      return "L6a_OverviewDComp";
    case ShellLayerBand::L6b_OverviewLiveWallpaper:
      return "L6b_OverviewLiveWallpaper";
    case ShellLayerBand::L6c_OverviewMain:
      return "L6c_OverviewMain";
  }
  return "Unknown";
}

uint8_t shell_layer_major_tier(ShellLayerBand band) {
  switch (band) {
    case ShellLayerBand::L1_EmergencyModal:
      return 1;
    case ShellLayerBand::L2_TransientFeedback:
      return 2;
    case ShellLayerBand::L3_InteractivePopover:
      return 3;
    case ShellLayerBand::L4a_PanelMirror:
    case ShellLayerBand::L4b_PanelHost:
      return 4;
    case ShellLayerBand::L5_OverviewChrome:
      return 5;
    case ShellLayerBand::L6a_OverviewDComp:
    case ShellLayerBand::L6b_OverviewLiveWallpaper:
    case ShellLayerBand::L6c_OverviewMain:
      return 6;
  }
  return 6;
}

std::vector<ShellLayerEntry> compute_shell_layer_zorder(
    const std::vector<ShellLayerEntry>& entries) {
  std::vector<ShellLayerEntry> out;
  out.reserve(entries.size());
  std::unordered_set<uintptr_t> seen;
  seen.reserve(entries.size());

  for (const auto& e : entries) {
    if (e.hwnd == nullptr || !e.visible)
      continue;
    const uintptr_t key = reinterpret_cast<uintptr_t>(e.hwnd);
    if (!seen.insert(key).second)
      continue;
    out.push_back(e);
  }
  if (out.size() <= 1)
    return out;

  // For monitor-grouped tiers (L4 panel mirror/host and L6 overview
  // DComp/live/main), compute each (tier, monitor) bucket's peak
  // activation_seq so the most recently focused monitor's stack sits above
  // other monitors while keeping every monitor's mirror directly above its
  // panel and its DComp/live wallpaper directly above its OverviewView.
  std::unordered_map<uint64_t, uint64_t> bucket_max_seq;
  auto make_bucket_key = [](uint8_t tier, HMONITOR mon) -> uint64_t {
    const uint64_t m = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mon));
    return (m << 4) ^ static_cast<uint64_t>(tier);
  };
  for (const auto& e : out) {
    const uint8_t tier = shell_layer_major_tier(e.band);
    if (!is_monitor_grouped_tier(tier))
      continue;
    const uint64_t bk = make_bucket_key(tier, e.monitor);
    auto it = bucket_max_seq.find(bk);
    if (it == bucket_max_seq.end() || e.activation_seq > it->second)
      bucket_max_seq[bk] = e.activation_seq;
  }

  std::stable_sort(
      out.begin(), out.end(),
      [&](const ShellLayerEntry& a, const ShellLayerEntry& b) {
        const uint8_t ta = shell_layer_major_tier(a.band);
        const uint8_t tb = shell_layer_major_tier(b.band);
        if (ta != tb)
          return ta < tb;

        if (is_monitor_grouped_tier(ta) && a.monitor != b.monitor) {
          const uint64_t sa = bucket_max_seq[make_bucket_key(ta, a.monitor)];
          const uint64_t sb = bucket_max_seq[make_bucket_key(tb, b.monitor)];
          if (sa != sb)
            return sa > sb;
          return reinterpret_cast<uintptr_t>(a.monitor) <
                 reinterpret_cast<uintptr_t>(b.monitor);
        }

        if (a.band != b.band)
          return static_cast<uint8_t>(a.band) < static_cast<uint8_t>(b.band);
        if (a.sub_order != b.sub_order)
          return a.sub_order < b.sub_order;
        if (a.activation_seq != b.activation_seq)
          return a.activation_seq > b.activation_seq;
        return a.register_seq < b.register_seq;
      });

  return out;
}

std::vector<ShellLayerDeferOp> compute_shell_layer_defer_ops(
    const std::vector<ShellLayerEntry>& desired,
    const std::vector<ShellLayerCurrentState>& current_states,
    HWND foreign_popup_above_panel,
    bool force_reassert_top) {
  std::vector<ShellLayerDeferOp> ops;
  if (desired.empty())
    return ops;

  std::unordered_map<uintptr_t, ShellLayerCurrentState> state_map;
  state_map.reserve(current_states.size());
  for (const auto& s : current_states) {
    if (s.hwnd != nullptr)
      state_map[reinterpret_cast<uintptr_t>(s.hwnd)] = s;
  }

  std::unordered_set<uintptr_t> desired_set;
  desired_set.reserve(desired.size());
  for (const auto& e : desired)
    desired_set.insert(reinterpret_cast<uintptr_t>(e.hwnd));

  const bool honor_foreign =
      foreign_popup_above_panel != nullptr &&
      shell_layer_major_tier(desired[0].band) >= 4;
  const HWND top_anchor = honor_foreign ? foreign_popup_above_panel : HWND_TOPMOST;

  bool prefix_intact = !force_reassert_top;
  ops.reserve(desired.size());

  for (size_t i = 0; i < desired.size(); ++i) {
    const HWND h = desired[i].hwnd;
    const HWND want_after = (i == 0) ? top_anchor : desired[i - 1].hwnd;

    ShellLayerCurrentState st{};
    const auto it = state_map.find(reinterpret_cast<uintptr_t>(h));
    if (it != state_map.end())
      st = it->second;

    if (prefix_intact) {
      bool intact = st.is_topmost;
      if (intact) {
        if (i == 0) {
          if (honor_foreign) {
            intact = (st.actual_prev == top_anchor);
          } else {
            // Topmost anchor is satisfied as long as no OTHER registered shell
            // window sits above desired[0] (L0 system overlays like IME /
            // Touch Keyboard are allowed above desired[0]).
            intact = (st.actual_prev == nullptr ||
                      desired_set.count(
                          reinterpret_cast<uintptr_t>(st.actual_prev)) == 0);
          }
        } else {
          intact = (st.actual_prev == want_after);
        }
      }
      if (intact)
        continue;
      prefix_intact = false;
    }

    ShellLayerDeferOp op{};
    op.hwnd = h;
    op.insert_after = want_after;
    op.needs_topmost_prepromote = (!st.is_topmost && want_after != HWND_TOPMOST);
    ops.push_back(op);
  }

  return ops;
}

// ---------------------------------------------------------------------------
// ShellLayerManager implementation
// ---------------------------------------------------------------------------

ShellLayerManager& ShellLayerManager::instance() {
  static ShellLayerManager mgr;
  return mgr;
}

void ShellLayerManager::prune_dead_locked() {
  entries_.erase(
      std::remove_if(entries_.begin(), entries_.end(),
                     [](const ShellLayerEntry& e) {
                       return e.hwnd == nullptr || !IsWindow(e.hwnd);
                     }),
      entries_.end());
}

void ShellLayerManager::register_window(HWND hwnd,
                                        ShellLayerBand band,
                                        HMONITOR monitor,
                                        int sub_order,
                                        bool bump_activation) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return;
  if (monitor == nullptr)
    monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);

  for (auto& e : entries_) {
    if (e.hwnd == hwnd) {
      e.band = band;
      if (monitor != nullptr)
        e.monitor = monitor;
      e.sub_order = sub_order;
      if (bump_activation)
        e.activation_seq = next_activation_seq_++;
      return;
    }
  }

  ShellLayerEntry e{};
  e.hwnd = hwnd;
  e.band = band;
  e.monitor = monitor;
  e.sub_order = sub_order;
  e.activation_seq = bump_activation ? next_activation_seq_++ : 0;
  e.register_seq = next_register_seq_++;
  e.visible = true;
  entries_.push_back(e);
}

void ShellLayerManager::unregister_window(HWND hwnd) {
  if (hwnd == nullptr)
    return;
  entries_.erase(
      std::remove_if(entries_.begin(), entries_.end(),
                     [hwnd](const ShellLayerEntry& e) { return e.hwnd == hwnd; }),
      entries_.end());
}

void ShellLayerManager::touch_activation(HWND hwnd) {
  if (hwnd == nullptr)
    return;
  for (auto& e : entries_) {
    if (e.hwnd == hwnd) {
      e.activation_seq = next_activation_seq_++;
      return;
    }
  }
}

void ShellLayerManager::set_window_monitor(HWND hwnd, HMONITOR monitor) {
  if (hwnd == nullptr)
    return;
  for (auto& e : entries_) {
    if (e.hwnd == hwnd) {
      e.monitor = monitor;
      return;
    }
  }
}

bool ShellLayerManager::is_registered(HWND hwnd) const {
  if (hwnd == nullptr)
    return false;
  for (const auto& e : entries_) {
    if (e.hwnd == hwnd)
      return true;
  }
  return false;
}

bool ShellLayerManager::place_and_commit(HWND hwnd,
                                         ShellLayerBand band,
                                         HMONITOR monitor,
                                         const RECT* rect,
                                         bool show_window,
                                         bool activate,
                                         int sub_order,
                                         bool bump_activation,
                                         bool force_reassert_top) {
  if (hwnd == nullptr || !IsWindow(hwnd))
    return false;

  if (monitor == nullptr && rect != nullptr &&
      rect->right > rect->left && rect->bottom > rect->top) {
    monitor = MonitorFromRect(rect, MONITOR_DEFAULTTONEAREST);
  }
  register_window(hwnd, band, monitor, sub_order, bump_activation);

  const bool is_vis = IsWindowVisible(hwnd) != FALSE;
  if (rect != nullptr && rect->right > rect->left && rect->bottom > rect->top) {
    RECT cur{};
    const bool has_cur = GetWindowRect(hwnd, &cur) != FALSE;
    const bool geom_changed = !has_cur || !EqualRect(&cur, rect);
    if (geom_changed || (show_window && !is_vis)) {
      UINT flags = SWP_NOZORDER | SWP_NOOWNERZORDER;
      if (!activate)
        flags |= SWP_NOACTIVATE;
      if (show_window)
        flags |= SWP_SHOWWINDOW;
      SetWindowPos(hwnd, nullptr, rect->left, rect->top,
                   rect->right - rect->left, rect->bottom - rect->top, flags);
    }
  } else if (show_window && !is_vis) {
    UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER |
                 SWP_SHOWWINDOW;
    if (!activate)
      flags |= SWP_NOACTIVATE;
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, flags);
  }

  ShellLayerCommitOptions opts{};
  opts.force_reassert_top = force_reassert_top;
  return commit_band_order(opts);
}

bool ShellLayerManager::commit_band_order(const ShellLayerCommitOptions& opts) {
  if (committing_)
    return true;
  ScopeBoolGuard guard(committing_);

  prune_dead_locked();
  if (entries_.empty())
    return true;

  std::vector<ShellLayerEntry> live_entries;
  live_entries.reserve(entries_.size());
  for (auto& e : entries_) {
    if (!IsWindowVisible(e.hwnd))
      continue;
    if (e.monitor == nullptr)
      e.monitor = MonitorFromWindow(e.hwnd, MONITOR_DEFAULTTONULL);
    ShellLayerEntry copy = e;
    copy.visible = true;
    live_entries.push_back(copy);
  }
  if (live_entries.empty())
    return true;

  const std::vector<ShellLayerEntry> desired =
      compute_shell_layer_zorder(live_entries);
  if (desired.empty())
    return true;

  HWND foreign_popup = opts.foreign_popup_above_panel;
  if (foreign_popup != nullptr &&
      (!IsWindow(foreign_popup) || !IsWindowVisible(foreign_popup))) {
    foreign_popup = nullptr;
  }

  std::vector<ShellLayerCurrentState> current_states;
  current_states.reserve(desired.size());
  for (const auto& e : desired) {
    ShellLayerCurrentState st{};
    st.hwnd = e.hwnd;
    st.is_topmost =
        (GetWindowLongPtrW(e.hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    st.actual_prev = GetWindow(e.hwnd, GW_HWNDPREV);
    current_states.push_back(st);
  }

  const std::vector<ShellLayerDeferOp> ops = compute_shell_layer_defer_ops(
      desired, current_states, foreign_popup, opts.force_reassert_top);
  if (ops.empty())
    return true;

  // Win32 DeferWindowPos does not reliably promote a non-TOPMOST window when
  // insert_after is another TOPMOST HWND rather than HWND_TOPMOST itself;
  // pre-promote any non-topmost entry first so the atomic batch succeeds.
  // Critically, temporarily DWM-cloak any uncloaked lower-band window (such as
  // L6c_OverviewMain's dark fullscreen backdrop) before promoting it to
  // HWND_TOPMOST and promote in bottom-to-top order so it can NEVER flash
  // above L6a_OverviewDComp / L6b_OverviewLiveWallpaper / L4_Panel if a DWM
  // VBlank lands between prepromote and EndDeferWindowPos.
  constexpr UINT kSwpZFlags =
      SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
  std::vector<HWND> temp_cloaked;
  for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
    const auto& op = *it;
    if (!op.needs_topmost_prepromote || !IsWindow(op.hwnd))
      continue;
    DWORD cloaked_flags = 0;
    const bool already_app_cloaked =
        SUCCEEDED(DwmGetWindowAttribute(op.hwnd, DWMWA_CLOAKED, &cloaked_flags,
                                        sizeof(cloaked_flags))) &&
        ((cloaked_flags & 0x1u /* DWM_CLOAKED_APP */) != 0);
    if (!already_app_cloaked) {
      BOOL cloak = TRUE;
      if (SUCCEEDED(DwmSetWindowAttribute(op.hwnd, DWMWA_CLOAK, &cloak,
                                          sizeof(cloak)))) {
        temp_cloaked.push_back(op.hwnd);
      }
    }
    SetWindowPos(op.hwnd, HWND_TOPMOST, 0, 0, 0, 0, kSwpZFlags);
  }

  bool batched_ok = false;
  HDWP hdwp = BeginDeferWindowPos(static_cast<int>(ops.size()));
  if (hdwp != nullptr) {
    for (const auto& op : ops) {
      if (!IsWindow(op.hwnd)) {
        hdwp = nullptr;
        break;
      }
      hdwp = DeferWindowPos(hdwp, op.hwnd, op.insert_after, 0, 0, 0, 0,
                            kSwpZFlags);
      if (hdwp == nullptr)
        break;
    }
    if (hdwp != nullptr)
      batched_ok = (EndDeferWindowPos(hdwp) != FALSE);
  }

  if (!batched_ok) {
    for (const auto& op : ops) {
      if (IsWindow(op.hwnd)) {
        SetWindowPos(op.hwnd, op.insert_after, 0, 0, 0, 0, kSwpZFlags);
      }
    }
  }

  for (HWND h : temp_cloaked) {
    if (IsWindow(h)) {
      BOOL uncloak = FALSE;
      DwmSetWindowAttribute(h, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
    }
  }

  return true;
}

std::vector<ShellLayerEntry> ShellLayerManager::snapshot_entries() const {
  std::vector<ShellLayerEntry> live;
  live.reserve(entries_.size());
  for (const auto& e : entries_) {
    if (e.hwnd == nullptr || !IsWindow(e.hwnd) || !IsWindowVisible(e.hwnd))
      continue;
    ShellLayerEntry copy = e;
    copy.visible = true;
    live.push_back(copy);
  }
  return compute_shell_layer_zorder(live);
}

void ShellLayerManager::clear() {
  entries_.clear();
  next_activation_seq_ = 1;
  next_register_seq_ = 1;
}

// ---------------------------------------------------------------------------
// ShellLayerBand Z-order contract audit (#62 Stage 3)
// ---------------------------------------------------------------------------

namespace {

std::string wide_to_utf8_layer(const wchar_t* ws) {
  if (ws == nullptr || ws[0] == L'\0')
    return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 1)
    return {};
  std::string out(static_cast<size_t>(n - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, ws, -1, &out[0], n, nullptr, nullptr);
  return out;
}

}  // namespace

ShellLayerAuditReport audit_shell_layer_contract(
    const std::vector<ShellLayerAuditWindow>& observed) {
  ShellLayerAuditReport rep{};
  rep.windows = observed;

  std::stable_sort(rep.windows.begin(), rep.windows.end(),
                   [](const ShellLayerAuditWindow& a,
                      const ShellLayerAuditWindow& b) {
                     const int za = a.desktop_z_index >= 0 ? a.desktop_z_index : INT_MAX;
                     const int zb = b.desktop_z_index >= 0 ? b.desktop_z_index : INT_MAX;
                     return za < zb;
                   });

  for (const auto& w : rep.windows) {
    if (!w.is_topmost) {
      rep.violations.push_back(ShellLayerContractViolation{
          "not_topmost", w.hwnd, nullptr,
          std::string(shell_layer_band_name(w.band)) + " missing WS_EX_TOPMOST"});
    }
    if (w.desktop_z_index < 0) {
      rep.violations.push_back(ShellLayerContractViolation{
          "missing_from_desktop_zorder", w.hwnd, nullptr,
          std::string(shell_layer_band_name(w.band)) +
              " not found in live desktop Z-order"});
    }
  }

  for (size_t i = 0; i < rep.windows.size(); ++i) {
    const auto& a = rep.windows[i];
    if (a.desktop_z_index < 0)
      continue;
    const uint8_t ta = shell_layer_major_tier(a.band);
    for (size_t j = 0; j < rep.windows.size(); ++j) {
      if (i == j)
        continue;
      const auto& b = rep.windows[j];
      if (b.desktop_z_index < 0)
        continue;
      const uint8_t tb = shell_layer_major_tier(b.band);

      if (ta < tb && a.desktop_z_index > b.desktop_z_index) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%s (z=%d) sits below %s (z=%d)",
                      shell_layer_band_name(a.band), a.desktop_z_index,
                      shell_layer_band_name(b.band), b.desktop_z_index);
        rep.violations.push_back(
            ShellLayerContractViolation{"band_inversion", a.hwnd, b.hwnd, buf});
      } else if (ta == 4 && tb == 4 && a.monitor == b.monitor &&
                 a.band == ShellLayerBand::L4a_PanelMirror &&
                 b.band == ShellLayerBand::L4b_PanelHost &&
                 a.desktop_z_index > b.desktop_z_index) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "L4a_PanelMirror (z=%d) sits below same-monitor L4b_PanelHost (z=%d)",
                      a.desktop_z_index, b.desktop_z_index);
        rep.violations.push_back(ShellLayerContractViolation{
            "panel_mirror_below_host", a.hwnd, b.hwnd, buf});
      } else if (ta == 6 && tb == 6 && a.monitor == b.monitor &&
                 static_cast<uint8_t>(a.band) < static_cast<uint8_t>(b.band) &&
                 a.desktop_z_index > b.desktop_z_index) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "%s (z=%d) sits below same-monitor %s (z=%d)",
                      shell_layer_band_name(a.band), a.desktop_z_index,
                      shell_layer_band_name(b.band), b.desktop_z_index);
        rep.violations.push_back(ShellLayerContractViolation{
            "overview_layer_inversion", a.hwnd, b.hwnd, buf});
      } else if (!is_monitor_grouped_tier(ta) && a.band == b.band &&
                 a.sub_order < b.sub_order &&
                 a.desktop_z_index > b.desktop_z_index) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "%s sub=%d (z=%d) sits below sub=%d (z=%d)",
                      shell_layer_band_name(a.band), a.sub_order,
                      a.desktop_z_index, b.sub_order, b.desktop_z_index);
        rep.violations.push_back(ShellLayerContractViolation{
            "sub_order_inversion", a.hwnd, b.hwnd, buf});
      }
    }
  }

  rep.contract_ok = rep.violations.empty();
  return rep;
}

ShellLayerAuditReport shell_layer_manager_capture_audit() {
  std::unordered_map<uintptr_t, int> z_index_map;
  HWND w = GetTopWindow(nullptr);
  for (int idx = 0; w != nullptr && idx < 512; ++idx, w = GetWindow(w, GW_HWNDNEXT)) {
    z_index_map[reinterpret_cast<uintptr_t>(w)] = idx;
  }

  const auto snap = ShellLayerManager::instance().snapshot_entries();
  std::vector<ShellLayerAuditWindow> observed;
  observed.reserve(snap.size());
  for (const auto& e : snap) {
    ShellLayerAuditWindow aw{};
    aw.hwnd = e.hwnd;
    aw.band = e.band;
    aw.monitor = e.monitor;
    aw.sub_order = e.sub_order;
    aw.activation_seq = e.activation_seq;
    aw.is_topmost =
        (GetWindowLongPtrW(e.hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    const auto it = z_index_map.find(reinterpret_cast<uintptr_t>(e.hwnd));
    aw.desktop_z_index = (it != z_index_map.end()) ? it->second : -1;
    wchar_t cls[128] = {};
    if (GetClassNameW(e.hwnd, cls, 128) > 0)
      aw.class_name = wide_to_utf8_layer(cls);
    wchar_t title[256] = {};
    if (GetWindowTextW(e.hwnd, title, 256) > 0)
      aw.title = wide_to_utf8_layer(title);
    observed.push_back(std::move(aw));
  }
  return audit_shell_layer_contract(observed);
}

// ---------------------------------------------------------------------------
// ShellOverlayShowState (pure state machine)
// ---------------------------------------------------------------------------

uint64_t ShellOverlayShowState::begin_show() {
  ++generation;
  phase = ShellOverlayShowPhase::CloakedPrepaint;
  frame_painted = false;
  geometry_committed = false;
  cloaked = true;
  return generation;
}

bool ShellOverlayShowState::on_frame_painted(uint64_t gen) {
  if (gen != generation || phase != ShellOverlayShowPhase::CloakedPrepaint)
    return false;
  frame_painted = true;
  return frame_painted && geometry_committed;
}

bool ShellOverlayShowState::on_geometry_committed(uint64_t gen) {
  if (gen != generation || phase != ShellOverlayShowPhase::CloakedPrepaint)
    return false;
  geometry_committed = true;
  return frame_painted && geometry_committed;
}

bool ShellOverlayShowState::on_fallback_timeout(uint64_t gen) {
  return gen == generation && phase == ShellOverlayShowPhase::CloakedPrepaint;
}

bool ShellOverlayShowState::complete_reveal(uint64_t gen) {
  if (gen != generation || phase != ShellOverlayShowPhase::CloakedPrepaint)
    return false;
  phase = ShellOverlayShowPhase::Revealed;
  cloaked = false;
  return true;
}

bool ShellOverlayShowState::cancel() {
  ++generation;
  const bool was_cloaked = cloaked;
  phase = ShellOverlayShowPhase::Idle;
  frame_painted = false;
  geometry_committed = false;
  cloaked = false;
  return was_cloaked;
}

// ---------------------------------------------------------------------------
// ShellOverlayShowPipeline (GTK4 + Win32 implementation)
// ---------------------------------------------------------------------------

ShellOverlayShowPipeline::~ShellOverlayShowPipeline() {
  cancel(true);
}

void ShellOverlayShowPipeline::detach_sources_and_signals() {
  if (commit_idle_id_ != 0) {
    g_source_remove(commit_idle_id_);
    commit_idle_id_ = 0;
  }
  if (fallback_timer_id_ != 0) {
    g_source_remove(fallback_timer_id_);
    fallback_timer_id_ = 0;
  }
  if (frame_clock_ != nullptr && after_paint_id_ != 0) {
    if (G_IS_OBJECT(frame_clock_) &&
        g_signal_handler_is_connected(frame_clock_, after_paint_id_)) {
      g_signal_handler_disconnect(frame_clock_, after_paint_id_);
    }
    after_paint_id_ = 0;
    frame_clock_ = nullptr;
  }
  if (window_ != nullptr && G_IS_OBJECT(window_)) {
    if (map_handler_id_ != 0 &&
        g_signal_handler_is_connected(window_, map_handler_id_)) {
      g_signal_handler_disconnect(window_, map_handler_id_);
    }
    if (destroy_handler_id_ != 0 &&
        g_signal_handler_is_connected(window_, destroy_handler_id_)) {
      g_signal_handler_disconnect(window_, destroy_handler_id_);
    }
  }
  map_handler_id_ = 0;
  destroy_handler_id_ = 0;
}

void ShellOverlayShowPipeline::set_hwnd_cloaked(bool cloak) {
  winome::set_hwnd_cloaked(hwnd_, cloak);
}

void ShellOverlayShowPipeline::attach_after_paint_if_possible() {
  if (window_ == nullptr || !GTK_IS_WIDGET(window_))
    return;
  GdkFrameClock* fc = gtk_widget_get_frame_clock(window_);
  if (fc == nullptr)
    return;
  if (frame_clock_ == fc && after_paint_id_ != 0)
    return;
  if (frame_clock_ != nullptr && after_paint_id_ != 0) {
    if (G_IS_OBJECT(frame_clock_) &&
        g_signal_handler_is_connected(frame_clock_, after_paint_id_)) {
      g_signal_handler_disconnect(frame_clock_, after_paint_id_);
    }
  }
  frame_clock_ = fc;
  after_paint_id_ = g_signal_connect(
      fc, "after-paint", G_CALLBACK(on_frame_after_paint), this);
}

void ShellOverlayShowPipeline::apply_geometry_and_commit(bool show_window) {
  if (window_ == nullptr || !GTK_IS_WIDGET(window_))
    return;
  HWND h = resolve_widget_hwnd(window_);
  if (h != nullptr)
    hwnd_ = h;
  if (hwnd_ == nullptr || !IsWindow(hwnd_))
    return;

  RECT rc{};
  const bool has_rect = cfg_.compute_rect && cfg_.compute_rect(hwnd_, &rc) &&
                        rc.right > rc.left && rc.bottom > rc.top;
  ShellLayerManager::instance().place_and_commit(
      hwnd_, cfg_.band, cfg_.monitor, has_rect ? &rc : nullptr, show_window,
      /*activate=*/false, cfg_.sub_order, /*bump_activation=*/true);
  if (cfg_.pin_virtual_desktop)
    vd::pin_window_async(hwnd_);
}

void ShellOverlayShowPipeline::finish_reveal(uint64_t gen) {
  if (!state_.complete_reveal(gen))
    return;

  if (commit_idle_id_ != 0) {
    g_source_remove(commit_idle_id_);
    commit_idle_id_ = 0;
  }
  if (fallback_timer_id_ != 0) {
    g_source_remove(fallback_timer_id_);
    fallback_timer_id_ = 0;
  }
  if (frame_clock_ != nullptr && after_paint_id_ != 0) {
    if (G_IS_OBJECT(frame_clock_) &&
        g_signal_handler_is_connected(frame_clock_, after_paint_id_)) {
      g_signal_handler_disconnect(frame_clock_, after_paint_id_);
    }
    after_paint_id_ = 0;
    frame_clock_ = nullptr;
  }

  HWND h = hwnd_;
  if (h != nullptr && IsWindow(h)) {
    if (cfg_.activate_foreground)
      acquire_shell_foreground(h);
    set_hwnd_cloaked(false);
  }

  GtkWidget* fade_w = cfg_.fade_widget;
  const int fade_ms = cfg_.fade_duration_ms;
  if (fade_w != nullptr && GTK_IS_WIDGET(fade_w) && fade_ms > 0) {
    cancel_tween(fade_w, TweenTarget::Kind::opacity);
    gtk_widget_set_opacity(fade_w, 0.0);
    tween_opacity(fade_w, 0.0, 1.0, fade_ms, Ease::ease_out_quad);
  }

  auto revealed_cb = cfg_.on_revealed;
  if (revealed_cb && h != nullptr && IsWindow(h))
    revealed_cb(h);
}

void ShellOverlayShowPipeline::on_window_map(GtkWidget* w G_GNUC_UNUSED,
                                             gpointer ud) {
  auto* self = static_cast<ShellOverlayShowPipeline*>(ud);
  if (self == nullptr || self->state_.phase != ShellOverlayShowPhase::CloakedPrepaint)
    return;
  self->attach_after_paint_if_possible();
  if (self->commit_idle_id_ == 0) {
    self->commit_idle_id_ = g_idle_add_full(
        G_PRIORITY_HIGH_IDLE, on_commit_idle, self, nullptr);
  }
}

void ShellOverlayShowPipeline::on_window_destroy(GtkWidget* w, gpointer ud) {
  auto* self = static_cast<ShellOverlayShowPipeline*>(ud);
  if (self == nullptr || self->window_ != w)
    return;
  self->window_ = nullptr;
  self->map_handler_id_ = 0;
  self->destroy_handler_id_ = 0;
  self->cancel(true);
}

void ShellOverlayShowPipeline::on_frame_after_paint(
    GdkFrameClock* clock G_GNUC_UNUSED, gpointer ud) {
  auto* self = static_cast<ShellOverlayShowPipeline*>(ud);
  if (self == nullptr || self->state_.phase != ShellOverlayShowPhase::CloakedPrepaint)
    return;
  const uint64_t gen = self->state_.generation;
  if (self->state_.on_frame_painted(gen))
    self->finish_reveal(gen);
}

gboolean ShellOverlayShowPipeline::on_commit_idle(gpointer ud) {
  auto* self = static_cast<ShellOverlayShowPipeline*>(ud);
  if (self == nullptr)
    return G_SOURCE_REMOVE;
  self->commit_idle_id_ = 0;
  if (self->state_.phase != ShellOverlayShowPhase::CloakedPrepaint ||
      self->window_ == nullptr || !gtk_widget_get_visible(self->window_)) {
    return G_SOURCE_REMOVE;
  }
  const uint64_t gen = self->state_.generation;
  self->apply_geometry_and_commit(/*show_window=*/true);
  self->attach_after_paint_if_possible();
  if (!self->state_.frame_painted && self->window_ != nullptr)
    gtk_widget_queue_draw(self->window_);
  if (self->state_.on_geometry_committed(gen))
    self->finish_reveal(gen);
  return G_SOURCE_REMOVE;
}

gboolean ShellOverlayShowPipeline::on_fallback_timeout(gpointer ud) {
  auto* self = static_cast<ShellOverlayShowPipeline*>(ud);
  if (self == nullptr)
    return G_SOURCE_REMOVE;
  self->fallback_timer_id_ = 0;
  const uint64_t gen = self->state_.generation;
  if (!self->state_.on_fallback_timeout(gen))
    return G_SOURCE_REMOVE;
  if (!self->state_.geometry_committed && self->window_ != nullptr &&
      gtk_widget_get_visible(self->window_)) {
    self->apply_geometry_and_commit(/*show_window=*/true);
  }
  self->finish_reveal(gen);
  return G_SOURCE_REMOVE;
}

void ShellOverlayShowPipeline::begin_show(GtkWidget* window,
                                          const ShellOverlayShowConfig& cfg) {
  if (window == nullptr || !GTK_IS_WIDGET(window))
    return;

  if (!gtk_widget_get_realized(window))
    gtk_widget_realize(window);

  HWND new_hwnd = resolve_widget_hwnd(window);
  const bool same_visible =
      (window_ == window) && gtk_widget_get_visible(window) &&
      new_hwnd != nullptr && IsWindowVisible(new_hwnd) && !state_.cloaked &&
      state_.phase == ShellOverlayShowPhase::Revealed;

  if (same_visible) {
    cfg_ = cfg;
    hwnd_ = new_hwnd;
    apply_geometry_and_commit(/*show_window=*/true);
    if (cfg_.activate_foreground && hwnd_ != nullptr && IsWindow(hwnd_))
      acquire_shell_foreground(hwnd_);
    if (cfg_.fade_widget != nullptr && GTK_IS_WIDGET(cfg_.fade_widget) &&
        cfg_.fade_duration_ms > 0) {
      const double cur_op = gtk_widget_get_opacity(cfg_.fade_widget);
      cancel_tween(cfg_.fade_widget, TweenTarget::Kind::opacity);
      tween_opacity(cfg_.fade_widget, cur_op, 1.0, cfg_.fade_duration_ms,
                    Ease::ease_out_quad);
    }
    auto cb = cfg_.on_revealed;
    if (cb && hwnd_ != nullptr && IsWindow(hwnd_))
      cb(hwnd_);
    return;
  }

  // Switching windows or starting a fresh cloaked show.
  const bool unregister_old = (hwnd_ != nullptr && hwnd_ != new_hwnd);
  cancel(unregister_old);

  window_ = window;
  hwnd_ = new_hwnd;
  cfg_ = cfg;

  destroy_handler_id_ =
      g_signal_connect(window_, "destroy", G_CALLBACK(on_window_destroy), this);
  map_handler_id_ =
      g_signal_connect(window_, "map", G_CALLBACK(on_window_map), this);

  state_.begin_show();

  if (hwnd_ != nullptr && IsWindow(hwnd_)) {
    if (cfg_.disable_dwm_transitions) {
      winome::set_hwnd_dwm_transitions_disabled(hwnd_, true);
    }
    set_hwnd_cloaked(true);
    // Lock initial rect while still hidden & cloaked (no SWP_SHOWWINDOW yet).
    RECT rc{};
    const bool has_rect = cfg_.compute_rect && cfg_.compute_rect(hwnd_, &rc) &&
                          rc.right > rc.left && rc.bottom > rc.top;
    ShellLayerManager::instance().register_window(
        hwnd_, cfg_.band, cfg_.monitor, cfg_.sub_order,
        /*bump_activation=*/true);
    if (has_rect) {
      SetWindowPos(hwnd_, nullptr, rc.left, rc.top, rc.right - rc.left,
                   rc.bottom - rc.top,
                   SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
  }

  if (cfg_.fade_widget != nullptr && GTK_IS_WIDGET(cfg_.fade_widget) &&
      cfg_.fade_duration_ms > 0) {
    cancel_tween(cfg_.fade_widget, TweenTarget::Kind::opacity);
    gtk_widget_set_opacity(cfg_.fade_widget, 0.0);
  }

  const guint timeout_ms =
      static_cast<guint>(std::max(cfg_.fallback_timeout_ms, 50));
  fallback_timer_id_ = g_timeout_add_full(
      G_PRIORITY_DEFAULT_IDLE, timeout_ms, on_fallback_timeout, this, nullptr);

  gtk_widget_set_visible(window_, TRUE);
  attach_after_paint_if_possible();
  gtk_widget_queue_draw(window_);

  // Schedule post-map geometry + layer commit immediately as well (covers the
  // case where GTK already mapped the widget synchronously).
  if (commit_idle_id_ == 0) {
    commit_idle_id_ = g_idle_add_full(
        G_PRIORITY_HIGH_IDLE, on_commit_idle, this, nullptr);
  }
}

void ShellOverlayShowPipeline::cancel(bool unregister_layer) {
  detach_sources_and_signals();
  const bool was_cloaked = state_.cancel();
  if (was_cloaked && hwnd_ != nullptr && IsWindow(hwnd_))
    set_hwnd_cloaked(false);
  if (unregister_layer && hwnd_ != nullptr) {
    ShellLayerManager::instance().unregister_window(hwnd_);
    hwnd_ = nullptr;
  }
  window_ = nullptr;
}

}  // namespace winome
