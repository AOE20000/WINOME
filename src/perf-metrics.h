// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Startup phase profiling, animation frame-time tracking, process resource
// telemetry, and cross-version subsystem ABI capability / circuit-breaker
// health tracking.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace winome {

// --- Startup & runtime performance telemetry ---------------------------------

struct StartupTimings {
  double pre_gtk_ms = 0.0;
  double gtk_init_ms = 0.0;
  double fontmap_ms = 0.0;
  double panel_ms = 0.0;
  double overview_init_ms = 0.0;
  double ipc_ms = 0.0;
  double recovery_ms = 0.0;
  double theming_ms = 0.0;
  double plugins_ms = 0.0;
  double gtk_activate_ms = 0.0;
  double idle_wait_ms = 0.0;
  double total_startup_ms = 0.0;
  int fonts_loaded_files = 0;
  int fonts_family_count = 0;
};

struct ProcessTelemetry {
  uint64_t working_set_bytes = 0;
  uint64_t private_bytes = 0;
  uint32_t gdi_objects = 0;
  uint32_t user_objects = 0;
};

// Marks overall process startup t0 and records individual phase durations.
void perf_mark_process_start();
void perf_record_phase_ms(const char* phase, double elapsed_ms);
void perf_record_fonts_stats(int loaded_files, int family_count, double ms);
void perf_finish_startup();
StartupTimings perf_get_startup_timings();

// Collects current process RSS / private commit and Win32 GDI/USER handles.
ProcessTelemetry perf_sample_process_telemetry();

// Adaptive frame budget calibrated to a monitor's active refresh rate.
struct FrameBudgetSpec {
  double refresh_hz = 60.0;
  int64_t frame_budget_us = 16667;    // nominal 1e6 / refresh_hz
  int64_t drop_threshold_us = 20000;  // missed-VSync threshold (1.20x + jitter floor)
  int64_t idle_gap_us = 250000;       // pauses >= idle_gap_us ignored
};

inline double sanitize_refresh_rate_hz(double refresh_hz) {
  if (!std::isfinite(refresh_hz) || refresh_hz < 24.0 || refresh_hz > 1000.0)
    return 60.0;
  return refresh_hz;
}

inline double resolve_effective_refresh_hz(double monitor_hz,
                                           double frame_clock_hz) {
  if (std::isfinite(monitor_hz) && monitor_hz >= 24.0 && monitor_hz <= 1000.0)
    return monitor_hz;
  if (std::isfinite(frame_clock_hz) && frame_clock_hz >= 24.0 &&
      frame_clock_hz <= 1000.0) {
    return frame_clock_hz;
  }
  return 60.0;
}

inline FrameBudgetSpec compute_frame_budget_for_refresh_hz(double refresh_hz) {
  FrameBudgetSpec spec;
  spec.refresh_hz = sanitize_refresh_rate_hz(refresh_hz);
  spec.frame_budget_us =
      static_cast<int64_t>(std::llround(1000000.0 / spec.refresh_hz));
  const int64_t scaled = static_cast<int64_t>(
      std::llround(static_cast<double>(spec.frame_budget_us) * 1.20));
  // Preserve >= 1ms DWM scheduling jitter headroom on 240Hz/360Hz displays while
  // staying well below 2x frame period so single missed VSyncs still register.
  const int64_t jitter_floor = std::min<int64_t>(
      spec.frame_budget_us + 1000,
      static_cast<int64_t>(
          std::llround(static_cast<double>(spec.frame_budget_us) * 1.45)));
  spec.drop_threshold_us = std::max<int64_t>(scaled, jitter_floor);
  spec.idle_gap_us = 250000;
  return spec;
}

// Lightweight tick-callback frame-time aggregator (no heap allocation per frame).
class FrameTimeTracker {
 public:
  struct Stats {
    uint64_t frames = 0;
    uint64_t dropped_frames = 0;  // interval > drop_threshold_us
    double avg_frame_ms = 0.0;
    double max_frame_ms = 0.0;
    double p95_frame_ms = 0.0;
    double target_refresh_hz = 60.0;
    double frame_budget_ms = 16.67;
    double drop_threshold_ms = 20.0;
  };

  explicit FrameTimeTracker(int64_t drop_threshold_us = 20000);
  static FrameTimeTracker for_refresh_rate_hz(double refresh_hz);

  void set_refresh_rate_hz(double refresh_hz);
  double target_refresh_hz() const { return target_refresh_hz_; }
  int64_t frame_budget_us() const { return frame_budget_us_; }
  int64_t drop_threshold_us() const { return drop_threshold_us_; }

  void reset();
  // Pass frame clock timestamp in microseconds. Ignores huge pauses >= 250ms
  // so idle gaps between separate animations do not skew frame statistics.
  void record_frame_time_us(int64_t frame_time_us);
  Stats snapshot() const;

 private:
  static constexpr int kRingSize = 128;
  double target_refresh_hz_ = 60.0;
  int64_t frame_budget_us_ = 16667;
  int64_t drop_threshold_us_ = 20000;
  int64_t idle_gap_us_ = 250000;
  int64_t prev_frame_us_ = 0;
  uint64_t frames_ = 0;
  uint64_t dropped_ = 0;
  double sum_us_ = 0.0;
  double max_us_ = 0.0;
  double ring_us_[kRingSize]{};
  int ring_pos_ = 0;
  int ring_count_ = 0;
};

void perf_record_overview_frame_stats(const FrameTimeTracker::Stats& stats);
FrameTimeTracker::Stats perf_get_overview_frame_stats();

// Lock-free global indicator set while any Overview / App Grid / swipe
// animation is active on the GTK main thread, allowing low-level modules
// (including those linked into unit tests) to defer non-urgent periodic work
// without depending on overview.h.
void perf_set_shell_animating(bool animating);
bool perf_is_shell_animating();

// Lightweight diagnostic hook: records and logs main-thread callbacks whose
// synchronous duration exceeds 8ms (rate-limited to avoid log storms).
void perf_note_main_thread_stall(const char* source, double elapsed_ms);

// --- Subsystem ABI probe & circuit-breaker registry --------------------------

enum class SubsystemId {
  VirtualDesktop = 0,
  SysTray,
  WinRtBluetooth,
  WinRtSmtc,
  WinRtNotifications,
  Brightness,
  Wlan,
  Fonts,
  IpcServer,
  Count
};

enum class CapabilityState {
  Unknown = 0,
  Active,
  Degraded,  // Clean fallback due to OS capability / policy / unsupported build
  Tripped,   // Disabled cleanly after runtime timeout / repeated error / probe failure
};

struct CapabilityStatus {
  SubsystemId id = SubsystemId::VirtualDesktop;
  const char* name = "";
  CapabilityState state = CapabilityState::Unknown;
  uint32_t failure_count = 0;
  std::string detail;
};

const char* capability_name(SubsystemId id);
const char* capability_state_label(CapabilityState state);

void capability_set(SubsystemId id,
                    CapabilityState state,
                    const std::string& detail = {});
// Increments failure count; transitions cleanly to Tripped once threshold hit.
void capability_record_failure(SubsystemId id,
                               const std::string& detail,
                               uint32_t trip_threshold = 3);
CapabilityStatus capability_get(SubsystemId id);
std::vector<CapabilityStatus> capability_snapshot_all();
void capability_log_summary();

}  // namespace winome
