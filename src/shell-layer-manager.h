// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Centralized Z-order arbiter (ShellLayerManager) and unified flicker-free
// overlay reveal pipeline (ShellOverlayShowPipeline) for WINOME shell HWNDs.
//
// Implements Item 62 Stage 2 (docs/review-backlog-audit.md §4.3.2):
//   - Canonical L1..L6c ShellLayerBand hierarchy with per-monitor grouping for
//     L4 (panel mirror + panel host) and L6 (overview DComp + live + main).
//   - Zero-churn minimal-op diffing + single atomic BeginDeferWindowPos /
//     DeferWindowPos / EndDeferWindowPos commit (with sequential fallback).
//   - Reusable 4-stage ShellOverlayShowPipeline: DWM cloak -> lock geometry &
//     band order -> wait for first painted frame -> foreground pre-activation
//     and uncloak reveal.

#pragma once

#include <gtk/gtk.h>
#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace winome {

// Canonical shell Z-order bands (smaller numeric value = higher in Z-order).
// Mirrors docs/review-backlog-audit.md §4.1.
enum class ShellLayerBand : uint8_t {
  L1_EmergencyModal = 10,          // drag ghost, end-session, run-dialog, modals
  L2_TransientFeedback = 20,       // OSD (sub=0), notification banner (sub=10)
  L3_InteractivePopover = 30,      // PanelPopover, ov_popup, Dash/AppGrid menus
  L4a_PanelMirror = 40,            // PanelMirrorHost::mirror_hwnd
  L4b_PanelHost = 41,              // primary & secondary shell panel HWNDs
  L5_OverviewChrome = 50,          // folder_hwnd, chrome, icon, caption, badges
  L6a_OverviewDComp = 60,          // DCompWallpaperLayer::hwnd()
  L6b_OverviewLiveWallpaper = 61,  // DCompWallpaperLayer::live_hwnd()
  L6c_OverviewMain = 62,           // OverviewView::m_hwnd
};

// Standardized sub_order tie-breakers within shared bands (smaller = higher).
namespace shell_layer_sub {
inline constexpr int kL1DragGhost = 0;
inline constexpr int kL1EndSessionPrimary = 10;
inline constexpr int kL1EndSessionBackdrop = 20;
inline constexpr int kL1ModalDialog = 30;

inline constexpr int kL2Osd = 0;
inline constexpr int kL2NotificationBanner = 10;

inline constexpr int kL3Popover = 0;
inline constexpr int kL3FadeOverlay = 10;

inline constexpr int kL5FolderDialog = 0;
inline constexpr int kL5Chrome = 10;
inline constexpr int kL5Icon = 20;
inline constexpr int kL5Caption = 30;
inline constexpr int kL5DashLabel = 40;
inline constexpr int kL5ThumbBadges = 50;
}  // namespace shell_layer_sub

struct ShellLayerEntry {
  HWND hwnd = nullptr;
  ShellLayerBand band = ShellLayerBand::L6c_OverviewMain;
  HMONITOR monitor = nullptr;
  int sub_order = 0;            // smaller = higher within same band
  uint64_t activation_seq = 0;  // larger = higher within same band/sub_order
  uint64_t register_seq = 0;    // deterministic fallback tie-breaker
  bool visible = true;          // used in pure sorting/tests
};

struct ShellLayerCurrentState {
  HWND hwnd = nullptr;
  bool is_topmost = false;
  HWND actual_prev = nullptr;  // GetWindow(hwnd, GW_HWNDPREV)
};

struct ShellLayerDeferOp {
  HWND hwnd = nullptr;
  HWND insert_after = nullptr;
  bool needs_topmost_prepromote = false;
};

struct ShellLayerCommitOptions {
  // Optional external popup menu HWND (e.g. Explorer/tray #32768 menu) that
  // should stay directly above L4+ shell layers when no L1..L3 shell layer is
  // currently visible.
  HWND foreign_popup_above_panel = nullptr;
  // Force re-anchoring chain[0] to HWND_TOPMOST even if the internal relative
  // order among shell windows is intact (e.g. an unauthorized third-party
  // topmost window jumped above the shell).
  bool force_reassert_top = false;
};

// Pure helper: maps each ShellLayerBand to its canonical string name.
const char* shell_layer_band_name(ShellLayerBand band);

// Pure helper: maps each ShellLayerBand to its major tier (1..6).
// Tiers 4 (L4a/L4b) and 6 (L6a/L6b/L6c) group entries per monitor so each
// monitor's mirror remains directly GW_HWNDPREV of its panel and each
// monitor's DComp/live wallpaper layers remain directly above its OverviewView.
uint8_t shell_layer_major_tier(ShellLayerBand band);

// Contract audit structures for `winome-ctl dev op zorder.snapshot` (#62 Stage 3).
struct ShellLayerAuditWindow {
  HWND hwnd = nullptr;
  ShellLayerBand band = ShellLayerBand::L6c_OverviewMain;
  HMONITOR monitor = nullptr;
  int sub_order = 0;
  uint64_t activation_seq = 0;
  bool is_topmost = false;
  int desktop_z_index = -1;  // 0 = topmost desktop window; -1 = absent
  std::string class_name;
  std::string title;
};

struct ShellLayerContractViolation {
  std::string code;
  HWND hwnd = nullptr;
  HWND other_hwnd = nullptr;
  std::string detail;
};

struct ShellLayerAuditReport {
  bool contract_ok = true;
  std::vector<ShellLayerAuditWindow> windows;
  std::vector<ShellLayerContractViolation> violations;
};

// Pure contract verifier validating ShellLayerBand ordering, WS_EX_TOPMOST
// presence, per-monitor L4/L6 ordering, and intra-band sub_order invariants.
ShellLayerAuditReport audit_shell_layer_contract(
    const std::vector<ShellLayerAuditWindow>& observed);

// Capture a live desktop Z-order snapshot of all visible registered shell
// windows and verify it against the canonical ShellLayerBand contract.
ShellLayerAuditReport shell_layer_manager_capture_audit();

// Pure Z-order arbiter: filters out null/invisible entries and returns the
// exact top-to-bottom desired stacking chain.
std::vector<ShellLayerEntry> compute_shell_layer_zorder(
    const std::vector<ShellLayerEntry>& entries);

// Pure minimal-churn diff: compares @desired against @current_states and
// returns the minimal contiguous suffix of DeferWindowPos operations needed to
// restore canonical Z-order, or an EMPTY vector when Z-order is already exact.
std::vector<ShellLayerDeferOp> compute_shell_layer_defer_ops(
    const std::vector<ShellLayerEntry>& desired,
    const std::vector<ShellLayerCurrentState>& current_states,
    HWND foreign_popup_above_panel = nullptr,
    bool force_reassert_top = false);

// Singleton Win32 Z-order manager for all WINOME shell HWNDs.
class ShellLayerManager {
 public:
  static ShellLayerManager& instance();

  void register_window(HWND hwnd,
                       ShellLayerBand band,
                       HMONITOR monitor = nullptr,
                       int sub_order = 0,
                       bool bump_activation = false);

  void unregister_window(HWND hwnd);
  void touch_activation(HWND hwnd);
  void set_window_monitor(HWND hwnd, HMONITOR monitor);

  bool is_registered(HWND hwnd) const;
  bool is_committing() const { return committing_; }

  // Update optional geometry/visibility via SWP_NOZORDER, register/update the
  // window in its canonical band, and atomically commit the full band order.
  bool place_and_commit(HWND hwnd,
                        ShellLayerBand band,
                        HMONITOR monitor,
                        const RECT* rect,
                        bool show_window,
                        bool activate = false,
                        int sub_order = 0,
                        bool bump_activation = false,
                        bool force_reassert_top = false);

  // Atomically commit all visible registered shell HWNDs into canonical
  // L1..L6c Z-order via a single BeginDeferWindowPos / DeferWindowPos /
  // EndDeferWindowPos batch (falling back to sequential SetWindowPos if Win32
  // rejects the batch). Zero Win32 calls when already in exact order.
  bool commit_band_order(const ShellLayerCommitOptions& opts = {});

  // Diagnostic snapshot of currently registered visible entries in top-to-bottom
  // canonical order.
  std::vector<ShellLayerEntry> snapshot_entries() const;

  void clear();

 private:
  ShellLayerManager() = default;

  void prune_dead_locked();

  std::vector<ShellLayerEntry> entries_;
  uint64_t next_activation_seq_ = 1;
  uint64_t next_register_seq_ = 1;
  bool committing_ = false;
};

// ---------------------------------------------------------------------------
// ShellOverlayShowPipeline: pure state machine + GTK4/Win32 reveal helper
// ---------------------------------------------------------------------------

enum class ShellOverlayShowPhase : uint8_t {
  Idle = 0,
  CloakedPrepaint = 1,
  Revealed = 2,
};

// Pure unit-testable state machine for two-stage cloaked overlay reveal.
struct ShellOverlayShowState {
  ShellOverlayShowPhase phase = ShellOverlayShowPhase::Idle;
  bool frame_painted = false;
  bool geometry_committed = false;
  bool cloaked = false;
  uint64_t generation = 0;

  uint64_t begin_show();
  bool on_frame_painted(uint64_t gen);
  bool on_geometry_committed(uint64_t gen);
  bool on_fallback_timeout(uint64_t gen);
  bool complete_reveal(uint64_t gen);
  // Resets to Idle and bumps generation. Returns true iff the window was
  // cloaked and the caller must clear DWMWA_CLOAK.
  bool cancel();
};

struct ShellOverlayShowConfig {
  ShellLayerBand band = ShellLayerBand::L1_EmergencyModal;
  int sub_order = 0;
  HMONITOR monitor = nullptr;
  bool activate_foreground = false;
  bool pin_virtual_desktop = false;
  bool disable_dwm_transitions = true;
  int fallback_timeout_ms = 150;
  // Optional opacity fade-in widget & duration on reveal (0 = skip fade).
  GtkWidget* fade_widget = nullptr;
  int fade_duration_ms = 0;
  // Optional geometry callback invoked before map (hidden) and after map
  // (post-allocation). Return true to apply *out_rect.
  std::function<bool(HWND, RECT*)> compute_rect;
  // Optional callback invoked immediately after uncloak reveal.
  std::function<void(HWND)> on_revealed;
};

// Reusable GTK4 + Win32 overlay reveal pipeline shared by run-dialog,
// end-session-dialog, app-grid folder dialog, and notification banners.
class ShellOverlayShowPipeline {
 public:
  ShellOverlayShowPipeline() = default;
  ~ShellOverlayShowPipeline();

  ShellOverlayShowPipeline(const ShellOverlayShowPipeline&) = delete;
  ShellOverlayShowPipeline& operator=(const ShellOverlayShowPipeline&) = delete;

  void begin_show(GtkWidget* window, const ShellOverlayShowConfig& cfg);
  void cancel(bool unregister_layer = false);

  bool is_cloaked() const { return state_.cloaked; }
  ShellOverlayShowPhase phase() const { return state_.phase; }
  HWND hwnd() const { return hwnd_; }

 private:
  static void on_window_map(GtkWidget* w, gpointer ud);
  static void on_window_destroy(GtkWidget* w, gpointer ud);
  static void on_frame_after_paint(GdkFrameClock* clock, gpointer ud);
  static gboolean on_commit_idle(gpointer ud);
  static gboolean on_fallback_timeout(gpointer ud);

  void detach_sources_and_signals();
  void attach_after_paint_if_possible();
  void set_hwnd_cloaked(bool cloak);
  void apply_geometry_and_commit(bool show_window);
  void finish_reveal(uint64_t gen);

  GtkWidget* window_ = nullptr;
  HWND hwnd_ = nullptr;
  ShellOverlayShowConfig cfg_{};
  ShellOverlayShowState state_{};

  GdkFrameClock* frame_clock_ = nullptr;
  gulong after_paint_id_ = 0;
  gulong map_handler_id_ = 0;
  gulong destroy_handler_id_ = 0;
  guint commit_idle_id_ = 0;
  guint fallback_timer_id_ = 0;
};

}  // namespace winome
