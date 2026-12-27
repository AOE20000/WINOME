// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// 1:1 continuous SwipeTracker physics & state machine ported from GNOME Shell
// (upstream/gnome-shell/js/ui/swipeTracker.js) for Windows Raw HID touchscreen
// and Precision Touchpad gestures (#59).
//
// Drives smooth 1:1 follow-finger progress across:
//   - Vertical Overview transitions: HIDDEN (0.0) <-> WINDOW_PICKER (1.0) <-> APP_GRID (2.0)
//   - Horizontal Workspace strip:    0.0 .. (ws_count - 1)
//   - Horizontal App Grid pager:     0.0 .. (total_pages - 1)

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace winome {

enum class SwipeOrientation : uint8_t {
  None = 0,
  Horizontal = 1,
  Vertical = 2,
};

// Tuned GNOME Shell SwipeTracker + critically-damped spring constants (#59).
namespace swipe_const {
inline constexpr double kEventHistoryThresholdMs = 80.0;
inline constexpr double kReversalResetThresholdPx = 12.0;
inline constexpr double kMinAnimationDurationMs = 80.0;
inline constexpr double kMaxAnimationDurationMs = 240.0;
inline constexpr double kVelocityThresholdTouch = 0.3;
inline constexpr double kVelocityThresholdTouchpad = 0.6;
inline constexpr double kAppGridEntryVelocityTouch = 0.85;
inline constexpr double kAppGridEntryVelocityTouchpad = 1.05;
inline constexpr double kAppGridEntryMinProgress = 1.22;
inline constexpr double kAppGridEntrySlowProgress = 1.58;
inline constexpr double kDecelerationTouch = 0.998;
inline constexpr double kDecelerationTouchpad = 0.997;
inline constexpr double kVelocityCurveThreshold = 2.0;
inline constexpr double kDecelerationParabolaMultiplier = 0.35;
inline constexpr double kDragThresholdTouchPx = 16.0;
inline constexpr double kDurationMultiplier = 1.6;
inline constexpr double kAnimationBaseVelocity = 0.0045;
inline constexpr double kEpsilon = 0.005;
inline constexpr double kSpringOmegaDefault = 26.0;  // rad/s (~150-240ms crisp settle)
inline constexpr double kSpringMaxVelocityPerSec = 14.0;
inline constexpr double kSpringMaxTimeSec = 0.45;

// Normalized Precision Touchpad gesture distances (in 0..1 pad coordinates).
// A 42% horizontal swipe or 36% vertical swipe across the pad covers 1.0 unit
// of progress (matching GNOME's 400px / 300px base distances).
inline constexpr double kTouchpadDragThreshold = 0.025;
inline constexpr double kTouchpadBaseWidth = 0.42;
inline constexpr double kTouchpadBaseHeight = 0.36;
// Scale factor translating normalized touchpad coords (0..1) into GNOME's
// reference pixel velocity units (~400px width / ~300px height).
inline constexpr double kTouchpadVelocityScaleX = 950.0;
inline constexpr double kTouchpadVelocityScaleY = 830.0;
}  // namespace swipe_const

// Sliding 80ms velocity estimator with direction-reversal truncation so
// mid-gesture aborts reflect the user's immediate reverse motion cleanly.
class SwipeEventHistory {
 public:
  void reset() {
    samples_.clear();
    last_dir_ = 0;
    rev_accum_ = 0.0;
  }

  void trim(double time_ms) {
    const double cutoff = time_ms - swipe_const::kEventHistoryThresholdMs;
    while (!samples_.empty() && samples_.front().time_ms < cutoff)
      samples_.pop_front();
  }

  void append(double time_ms, double delta) {
    trim(time_ms);
    // Ignore sub-pixel digitizer floor jitter when tracking reversal pivots so
    // capacitive sensor noise never cancels genuine flick momentum.
    if (std::fabs(delta) >= 0.35) {
      const int dir = (delta > 0.0) ? 1 : -1;
      if (last_dir_ != 0 && dir != last_dir_) {
        rev_accum_ += std::fabs(delta);
        if (rev_accum_ >= swipe_const::kReversalResetThresholdPx) {
          // Clear stale opposite-direction history before the reversal pivot
          // so pulling back to cancel responds immediately without fighting
          // old forward velocity.
          const double pivot_t =
              samples_.empty() ? time_ms : samples_.back().time_ms;
          samples_.clear();
          samples_.push_back(Sample{pivot_t, 0.0});
          last_dir_ = dir;
          rev_accum_ = 0.0;
        }
      } else {
        last_dir_ = dir;
        rev_accum_ = 0.0;
      }
    }
    samples_.push_back(Sample{time_ms, delta});
  }

  // Returns velocity in units/ms (matching upstream EventHistory.calculateVelocity).
  double calculate_velocity() const {
    if (samples_.size() < 2)
      return 0.0;
    const double first_t = samples_.front().time_ms;
    const double last_t = samples_.back().time_ms;
    const double period = last_t - first_t;
    if (period <= 0.5)
      return 0.0;
    double total_delta = 0.0;
    for (size_t i = 1; i < samples_.size(); ++i)
      total_delta += samples_[i].delta;
    return total_delta / period;
  }

  size_t size() const { return samples_.size(); }

 private:
  struct Sample {
    double time_ms = 0.0;
    double delta = 0.0;
  };
  std::deque<Sample> samples_;
  int last_dir_ = 0;
  double rev_accum_ = 0.0;
};

// Analytic closed-form critically-damped spring (zeta = 1.0):
//   x(t) = target + (A + B * t) * exp(-omega * t)
//   A = x0 - target, B = v0 + omega * A
// Guarantees exact C1 continuity with finger position x0 and release velocity v0
// (zero velocity kink on release or mid-gesture abort) with crisp settling.
class CriticallyDampedSpring {
 public:
  void reset() {
    active_ = false;
    target_ = 0.0;
    a_ = 0.0;
    b_ = 0.0;
    omega_ = swipe_const::kSpringOmegaDefault;
    clamp_bounds_ = false;
    clamp_lo_ = 0.0;
    clamp_hi_ = 1.0;
  }

  void start(double x0,
             double target,
             double v0_per_sec,
             double omega = swipe_const::kSpringOmegaDefault,
             bool clamp_to_range = false,
             double clamp_lo = 0.0,
             double clamp_hi = 1.0) {
    omega_ = std::max(omega, 4.0);
    target_ = target;
    const double clamped_v = std::clamp(v0_per_sec,
                                        -swipe_const::kSpringMaxVelocityPerSec,
                                        swipe_const::kSpringMaxVelocityPerSec);
    a_ = x0 - target;
    // Prevent excessive inward velocity from overshooting past @target when
    // clamping is active, while keeping exact C1 velocity for all normal flicks
    // and direction reversals.
    double eff_v = clamped_v;
    const double to_target = target - x0;
    if (clamp_to_range && to_target * eff_v > 0.0) {
      const double max_no_overshoot = omega_ * std::fabs(to_target);
      if (std::fabs(eff_v) > max_no_overshoot && max_no_overshoot > 0.25) {
        eff_v = (eff_v > 0.0 ? 1.0 : -1.0) * max_no_overshoot;
      }
    }
    b_ = eff_v + omega_ * a_;
    clamp_bounds_ = clamp_to_range;
    clamp_lo_ = clamp_lo;
    clamp_hi_ = clamp_hi;
    active_ = true;
  }

  bool active() const { return active_; }
  double target() const { return target_; }

  double sample(double t_sec) const {
    if (!active_)
      return target_;
    const double t = std::max(t_sec, 0.0);
    const double e = std::exp(-omega_ * t);
    double x = target_ + (a_ + b_ * t) * e;
    if (clamp_bounds_)
      x = std::clamp(x, clamp_lo_, clamp_hi_);
    return x;
  }

  double velocity(double t_sec) const {
    if (!active_)
      return 0.0;
    const double t = std::max(t_sec, 0.0);
    const double e = std::exp(-omega_ * t);
    return (b_ - omega_ * (a_ + b_ * t)) * e;
  }

  bool is_settled(double t_sec) const {
    if (!active_)
      return true;
    if (t_sec >= swipe_const::kSpringMaxTimeSec)
      return true;
    const double x = sample(t_sec);
    const double v = velocity(t_sec);
    return (std::fabs(x - target_) < 0.0025 && std::fabs(v) < 0.06);
  }

 private:
  bool active_ = false;
  double target_ = 0.0;
  double a_ = 0.0;
  double b_ = 0.0;
  double omega_ = swipe_const::kSpringOmegaDefault;
  bool clamp_bounds_ = false;
  double clamp_lo_ = 0.0;
  double clamp_hi_ = 1.0;
};

struct SwipeEndResult {
  double end_progress = 0.0;
  uint32_t duration_ms = 250;
  double velocity = 0.0;
  double velocity_per_sec = 0.0;  // normalized progress-units / second
  bool valid = false;
};

// Gentle iOS/GNOME-style rubberband damping for visual edge overscroll.
// Keeps progress inside [lo, hi] logically while returning a damped visual
// position when the finger pulls past the first/last snap point.
inline double apply_swipe_rubberband(double raw_pos,
                                     double lo,
                                     double hi,
                                     double max_overshoot = 0.22) {
  if (hi < lo)
    return lo;
  if (raw_pos >= lo && raw_pos <= hi)
    return raw_pos;
  const double limit = std::max(max_overshoot, 0.01);
  if (raw_pos < lo) {
    const double over = lo - raw_pos;
    const double damped = (over * limit) / (over + limit);
    return lo - damped;
  }
  const double over = raw_pos - hi;
  const double damped = (over * limit) / (over + limit);
  return hi + damped;
}

// Axis lock helper: accumulates (dx, dy) from gesture anchor until Euclidean
// distance crosses @threshold, then locks cleanly to Horizontal or Vertical.
class SwipeAxisLock {
 public:
  void reset() {
    locked_ = SwipeOrientation::None;
    cum_x_ = 0.0;
    cum_y_ = 0.0;
  }

  SwipeOrientation feed(double dx, double dy, double threshold) {
    if (locked_ != SwipeOrientation::None)
      return locked_;
    cum_x_ += dx;
    cum_y_ += dy;
    const double dist = std::hypot(cum_x_, cum_y_);
    if (dist >= std::max(threshold, 1e-4)) {
      locked_ = (std::fabs(cum_x_) >= std::fabs(cum_y_))
                    ? SwipeOrientation::Horizontal
                    : SwipeOrientation::Vertical;
    }
    return locked_;
  }

  SwipeOrientation locked() const { return locked_; }
  double cumulative_x() const { return cum_x_; }
  double cumulative_y() const { return cum_y_; }

 private:
  SwipeOrientation locked_ = SwipeOrientation::None;
  double cum_x_ = 0.0;
  double cum_y_ = 0.0;
};

// Pure GNOME Shell SwipeTracker state & snap-projection engine.
class SwipeTrackerEngine {
 public:
  void reset() {
    active_ = false;
    cancelled_ = false;
    allow_long_swipes_ = false;
    asymmetric_app_grid_guard_ = false;
    distance_ = 1.0;
    initial_progress_ = 0.0;
    progress_ = 0.0;
    raw_progress_ = 0.0;
    cancel_progress_ = 0.0;
    snap_points_.clear();
    history_.reset();
  }

  bool active() const { return active_; }
  double progress() const { return progress_; }
  double raw_progress() const { return raw_progress_; }
  double initial_progress() const { return initial_progress_; }
  double cancel_progress() const { return cancel_progress_; }
  double distance() const { return distance_; }

  bool confirm_swipe(double distance,
                     std::vector<double> snap_points,
                     double current_progress,
                     double cancel_progress,
                     bool allow_long_swipes = false,
                     double start_time_ms = 0.0,
                     bool asymmetric_app_grid_guard = false) {
    if (distance <= 1e-4 || snap_points.empty())
      return false;
    std::sort(snap_points.begin(), snap_points.end());
    distance_ = distance;
    snap_points_ = std::move(snap_points);
    initial_progress_ = current_progress;
    progress_ = std::clamp(current_progress, snap_points_.front(),
                           snap_points_.back());
    raw_progress_ = progress_;
    cancel_progress_ = cancel_progress;
    allow_long_swipes_ = allow_long_swipes;
    asymmetric_app_grid_guard_ = asymmetric_app_grid_guard;
    cancelled_ = false;
    active_ = true;
    history_.reset();
    if (start_time_ms > 0.0)
      history_.append(start_time_ms, 0.0);
    return true;
  }

  // Feed incremental gesture motion @delta (in the same units as @distance,
  // where positive @delta increases progress) at timestamp @time_ms.
  // Optional @velocity_scale converts @delta into reference pixel units for
  // velocity thresholding (1.0 for touchscreen pixels, ~850-950 for 0..1 pad).
  double update(double time_ms,
                double delta,
                double velocity_scale = 1.0) {
    if (!active_)
      return progress_;
    history_.append(time_ms, delta * velocity_scale);
    const double step = delta / distance_;
    raw_progress_ += step;
    double lo = 0.0;
    double hi = 0.0;
    get_bounds(initial_progress_, &lo, &hi);
    // Keep raw_progress_ within a modest rubberband cushion so reversing
    // direction near an edge responds immediately without dead travel.
    raw_progress_ = std::clamp(raw_progress_, lo - 0.65, hi + 0.65);
    progress_ = std::clamp(raw_progress_, lo, hi);
    return progress_;
  }

  // Visual progress with subtle rubberband bounce when pulling past ends.
  double visual_progress(double max_overshoot = 0.18) const {
    if (!active_ || snap_points_.empty())
      return progress_;
    double lo = 0.0;
    double hi = 0.0;
    get_bounds(initial_progress_, &lo, &hi);
    return apply_swipe_rubberband(raw_progress_, lo, hi, max_overshoot);
  }

  // End or cancel the swipe, returning target snap point and cubic duration.
  // @velocity_distance is the distance in the same reference pixel units used
  // by @velocity_scale (equals @distance when velocity_scale == 1.0).
  SwipeEndResult end(double time_ms,
                     bool is_touchpad,
                     bool cancelled = false,
                     double velocity_distance = 0.0) {
    SwipeEndResult res{};
    if (!active_ || snap_points_.empty())
      return res;

    cancelled_ = cancelled;
    history_.trim(time_ms);
    double velocity = cancelled ? 0.0 : history_.calculate_velocity();
    const double eff_dist =
        (velocity_distance > 1e-4) ? velocity_distance : distance_;
    const double end_progress =
        compute_end_progress(velocity, is_touchpad);

    const double raw_norm_vel_per_sec = (velocity / eff_dist) * 1000.0;
    double norm_vel = velocity / eff_dist;
    if ((end_progress - progress_) * norm_vel <= 0.0 ||
        std::fabs(norm_vel) < swipe_const::kAnimationBaseVelocity) {
      norm_vel = swipe_const::kAnimationBaseVelocity;
    }

    const double n_points =
        std::max(1.0, std::ceil(std::fabs(progress_ - end_progress)));
    const double max_dur =
        swipe_const::kMaxAnimationDurationMs * std::log2(1.0 + n_points);
    double dur =
        std::fabs((progress_ - end_progress) / norm_vel) *
        swipe_const::kDurationMultiplier;
    if (dur > 0.0) {
      dur = std::clamp(dur, swipe_const::kMinAnimationDurationMs, max_dur);
    } else if (std::fabs(raw_progress_ - end_progress) > swipe_const::kEpsilon) {
      dur = swipe_const::kMinAnimationDurationMs;
    }

    res.end_progress = end_progress;
    res.duration_ms = static_cast<uint32_t>(std::lround(dur));
    res.velocity = velocity;
    res.velocity_per_sec = cancelled ? 0.0 : raw_norm_vel_per_sec;
    res.valid = true;
    reset();
    return res;
  }

  void get_bounds(double pos, double* out_lo, double* out_hi) const {
    if (snap_points_.empty()) {
      *out_lo = 0.0;
      *out_hi = 0.0;
      return;
    }
    if (allow_long_swipes_) {
      *out_lo = snap_points_.front();
      *out_hi = snap_points_.back();
      return;
    }
    const size_t closest = find_closest_point(pos);
    size_t prev = 0;
    size_t next = 0;
    if (std::fabs(snap_points_[closest] - pos) < swipe_const::kEpsilon) {
      prev = next = closest;
    } else {
      prev = find_previous_point(pos);
      next = find_next_point(pos);
    }
    const size_t lo_idx = (prev > 0) ? (prev - 1) : 0;
    const size_t hi_idx = std::min(next + 1, snap_points_.size() - 1);
    *out_lo = snap_points_[lo_idx];
    *out_hi = snap_points_[hi_idx];
  }

 private:
  size_t find_closest_point(double pos) const {
    size_t best = 0;
    double best_d = std::fabs(snap_points_[0] - pos);
    for (size_t i = 1; i < snap_points_.size(); ++i) {
      const double d = std::fabs(snap_points_[i] - pos);
      if (d < best_d) {
        best_d = d;
        best = i;
      }
    }
    return best;
  }

  size_t find_next_point(double pos) const {
    for (size_t i = 0; i < snap_points_.size(); ++i) {
      if (snap_points_[i] >= pos)
        return i;
    }
    return snap_points_.size() - 1;
  }

  size_t find_previous_point(double pos) const {
    for (size_t i = snap_points_.size(); i-- > 0;) {
      if (snap_points_[i] <= pos)
        return i;
    }
    return 0;
  }

  size_t find_point_for_projection(double pos, double velocity) const {
    const size_t initial = find_closest_point(initial_progress_);
    const size_t prev = find_previous_point(pos);
    const size_t next = find_next_point(pos);
    if ((velocity > 0.0 ? prev : next) == initial)
      return velocity > 0.0 ? next : prev;
    return find_closest_point(pos);
  }

  double compute_end_progress(double velocity, bool is_touchpad) const {
    if (cancelled_)
      return cancel_progress_;

    // Asymmetric anti-misfire barrier for WINDOW_PICKER (1.0) -> APP_GRID (2.0):
    // Entering App Grid requires an intentional gesture (either dragging past
    // 58%, or a deliberate upward flick >= 0.85/1.05 with >= 22% displacement).
    // Dismissing downward (1.0 -> 0.0) or snapping back stays light & instant.
    if (asymmetric_app_grid_guard_ &&
        std::fabs(initial_progress_ - 1.0) < 0.08 &&
        progress_ > 1.0) {
      const double min_flick_v = is_touchpad
                                     ? swipe_const::kAppGridEntryVelocityTouchpad
                                     : swipe_const::kAppGridEntryVelocityTouch;
      if (velocity < -swipe_const::kVelocityThresholdTouch)
        return 1.0;
      if (progress_ >= swipe_const::kAppGridEntrySlowProgress)
        return 2.0;
      if (velocity >= min_flick_v &&
          progress_ >= swipe_const::kAppGridEntryMinProgress) {
        return 2.0;
      }
      return 1.0;
    }

    const double threshold = is_touchpad
                                 ? swipe_const::kVelocityThresholdTouchpad
                                 : swipe_const::kVelocityThresholdTouch;
    if (std::fabs(velocity) < threshold)
      return snap_points_[find_closest_point(progress_)];

    const double decel = is_touchpad ? swipe_const::kDecelerationTouchpad
                                     : swipe_const::kDecelerationTouch;
    const double slope = decel / (1.0 - decel) / 1000.0;
    const double abs_v = std::fabs(velocity);
    double proj = 0.0;
    if (abs_v > swipe_const::kVelocityCurveThreshold) {
      const double c =
          slope / 2.0 / swipe_const::kDecelerationParabolaMultiplier;
      const double x = abs_v - swipe_const::kVelocityCurveThreshold + c;
      proj = slope * swipe_const::kVelocityCurveThreshold +
             swipe_const::kDecelerationParabolaMultiplier * x * x -
             swipe_const::kDecelerationParabolaMultiplier * c * c;
    } else {
      proj = abs_v * slope;
    }

    const double sign = (velocity > 0.0) ? 1.0 : -1.0;
    double lo = 0.0;
    double hi = 0.0;
    get_bounds(initial_progress_, &lo, &hi);
    // Project in normalized progress units (matching GNOME's velocity/distance).
    const double pos = std::clamp(proj * sign + progress_, lo, hi);
    const size_t idx = find_point_for_projection(pos, velocity);
    return snap_points_[idx];
  }

  bool active_ = false;
  bool cancelled_ = false;
  bool allow_long_swipes_ = false;
  bool asymmetric_app_grid_guard_ = false;
  double distance_ = 1.0;
  double initial_progress_ = 0.0;
  double progress_ = 0.0;
  double raw_progress_ = 0.0;
  double cancel_progress_ = 0.0;
  std::vector<double> snap_points_;
  SwipeEventHistory history_;
};

}  // namespace winome
