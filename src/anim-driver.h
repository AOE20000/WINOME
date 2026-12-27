// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Unified animation policy, velocity-preserving critically-damped spring
// driver, VBlank swipe visual smoother, and App Grid touch gesture classifier.
//
// Design rule: NEVER force cross-window/cross-monitor animations onto a single
// global timer (each GtkWindow stays aligned to its own monitor's
// GdkFrameClock). Instead, share one policy & physics core across Overview,
// Workspace Switch, Remote Monitor Peek, App Grid, Top Panel, and Popovers so:
//   - "Disable Animations" (animations_enabled == false) snaps cleanly to 0ms.
//   - "Animation Speed" (animation_speed_percent) scales every duration & spring.
//   - Rapidly interrupted touch swipes inherit exact C1 position & velocity.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "swipe-tracker.h"

namespace winome {

struct AnimPolicy {
  bool enabled = true;
  double speed_scale = 1.0;  // 0.25 .. 4.0 (2.0 = twice as fast / half duration)

  static AnimPolicy make(bool enabled_flag, int speed_percent) {
    AnimPolicy p;
    p.enabled = enabled_flag;
    const int clamped_pct = std::clamp(speed_percent, 25, 400);
    p.speed_scale = static_cast<double>(clamped_pct) / 100.0;
    return p;
  }

  uint32_t scale_duration_ms(uint32_t base_ms) const {
    if (!enabled || base_ms == 0u)
      return 0u;
    const double s = std::clamp(speed_scale, 0.25, 4.0);
    return std::max<uint32_t>(
        1u, static_cast<uint32_t>(std::lround(static_cast<double>(base_ms) / s)));
  }

  int scale_duration_ms_signed(int base_ms) const {
    if (base_ms <= 0 || !enabled)
      return 0;
    return static_cast<int>(scale_duration_ms(static_cast<uint32_t>(base_ms)));
  }

  double scale_spring_omega(double base_omega = swipe_const::kSpringOmegaDefault) const {
    const double s = std::clamp(speed_scale, 0.25, 4.0);
    return std::clamp(base_omega * s, 4.0, 80.0);
  }

  double scale_spring_max_time_sec(
      double base_sec = swipe_const::kSpringMaxTimeSec) const {
    if (!enabled)
      return 0.0;
    const double s = std::clamp(speed_scale, 0.25, 4.0);
    return std::max(0.05, base_sec / s);
  }
};

// Velocity-preserving critically-damped spring driver that supports seamless
// C1 retargeting mid-flight (zero brake-and-restart stutter on rapid back-to-back
// touch swipes, workspace switches, or App Grid page flips) and honors
// AnimPolicy (instant snap when animations are disabled, scaled omega for speed).
class RetargetableSpring {
 public:
  void reset(double value = 0.0) {
    spring_.reset();
    value_ = value;
    target_ = value;
    velocity_ = 0.0;
    start_us_ = 0;
    max_time_sec_ = swipe_const::kSpringMaxTimeSec;
    clamp_bounds_ = false;
    clamp_lo_ = 0.0;
    clamp_hi_ = 1.0;
    base_omega_ = swipe_const::kSpringOmegaDefault;
  }

  bool active() const { return spring_.active(); }
  double target() const { return target_; }
  double last_value() const { return value_; }
  double last_velocity() const { return velocity_; }

  // Start (or restart) from explicit position @x0 and velocity @v0_per_sec.
  // Passing @start_us == 0 defers anchoring to the first VBlank frame tick
  // (with an 8ms half-frame lead so Frame 0 moves smoothly).
  bool start(double x0,
             double target,
             double v0_per_sec,
             int64_t start_us,
             const AnimPolicy& policy,
             double base_omega = swipe_const::kSpringOmegaDefault,
             bool clamp_to_range = false,
             double clamp_lo = 0.0,
             double clamp_hi = 1.0) {
    base_omega_ = base_omega;
    clamp_bounds_ = clamp_to_range;
    clamp_lo_ = clamp_lo;
    clamp_hi_ = clamp_hi;
    target_ = clamp_to_range ? std::clamp(target, clamp_lo, clamp_hi) : target;

    if (!policy.enabled ||
        (std::fabs(x0 - target_) < 0.0015 && std::fabs(v0_per_sec) < 0.05)) {
      spring_.reset();
      value_ = target_;
      velocity_ = 0.0;
      start_us_ = 0;
      return false;
    }

    value_ = x0;
    velocity_ = v0_per_sec;
    start_us_ = start_us;
    max_time_sec_ = policy.scale_spring_max_time_sec();
    spring_.start(x0, target_, v0_per_sec, policy.scale_spring_omega(base_omega),
                  clamp_to_range, clamp_lo, clamp_hi);
    return true;
  }

  // Retarget mid-flight while inheriting exact instantaneous position & velocity
  // at @now_us.
  bool retarget(double new_target,
                int64_t now_us,
                const AnimPolicy& policy,
                double extra_vel_per_sec = 0.0) {
    const double cur_x = sample_value_at(now_us);
    const double cur_v = sample_velocity_at(now_us);
    return start(cur_x, new_target, cur_v + extra_vel_per_sec, now_us, policy,
                 base_omega_, clamp_bounds_, clamp_lo_, clamp_hi_);
  }

  double sample_value_at(int64_t now_us) const {
    if (!spring_.active())
      return value_;
    if (start_us_ <= 0)
      return value_;
    const double t_sec = std::max(0.0, static_cast<double>(now_us - start_us_) / 1000000.0);
    return spring_.sample(t_sec);
  }

  double sample_velocity_at(int64_t now_us) const {
    if (!spring_.active() || start_us_ <= 0)
      return 0.0;
    const double t_sec = std::max(0.0, static_cast<double>(now_us - start_us_) / 1000000.0);
    return spring_.velocity(t_sec);
  }

  // Advance one VBlank tick at @now_us. Returns true while still animating,
  // false when settled (snapping *@out_value to target).
  bool tick(int64_t now_us, double* out_value, double* out_velocity = nullptr) {
    if (!spring_.active()) {
      if (out_value != nullptr)
        *out_value = target_;
      if (out_velocity != nullptr)
        *out_velocity = 0.0;
      return false;
    }
    const bool first_frame = (start_us_ <= 0);
    if (first_frame)
      start_us_ = now_us - 8000;
    const double t_sec =
        std::max(0.0, static_cast<double>(now_us - start_us_) / 1000000.0);
    const bool settled =
        !first_frame &&
        (t_sec >= max_time_sec_ || spring_.is_settled(t_sec));
    if (settled) {
      spring_.reset();
      value_ = target_;
      velocity_ = 0.0;
      if (out_value != nullptr)
        *out_value = value_;
      if (out_velocity != nullptr)
        *out_velocity = 0.0;
      return false;
    }
    value_ = spring_.sample(t_sec);
    velocity_ = spring_.velocity(t_sec);
    if (out_value != nullptr)
      *out_value = value_;
    if (out_velocity != nullptr)
      *out_velocity = velocity_;
    return true;
  }

 private:
  CriticallyDampedSpring spring_;
  double value_ = 0.0;
  double target_ = 0.0;
  double velocity_ = 0.0;
  int64_t start_us_ = 0;
  double max_time_sec_ = swipe_const::kSpringMaxTimeSec;
  double base_omega_ = swipe_const::kSpringOmegaDefault;
  bool clamp_bounds_ = false;
  double clamp_lo_ = 0.0;
  double clamp_hi_ = 1.0;
};

// Shared VBlank visual smoother for 1:1 follow-finger scrubbing across Overview,
// Workspace Switch, Remote Monitor Peek, and App Grid pagination. Decouples
// high-frequency 120Hz Raw HID touch packets from per-VBlank rendering.
class VBlankSwipeSmoother {
 public:
  void reset() {
    initialized_ = false;
    vis_ = 0.0;
  }

  bool initialized() const { return initialized_; }
  double value() const { return vis_; }

  void snap(double v) {
    initialized_ = true;
    vis_ = v;
  }

  // Returns true if visual state changed and the caller should paint/commit.
  bool step(double target,
            bool dirty,
            double* out_vis,
            double alpha = 0.72,
            double deadband = 0.0012) {
    if (!initialized_) {
      vis_ = target;
      initialized_ = true;
      if (out_vis != nullptr)
        *out_vis = vis_;
      return true;
    }
    const double diff = target - vis_;
    if (std::fabs(diff) >= deadband) {
      vis_ = (std::fabs(diff) < 0.004) ? target : (vis_ + diff * alpha);
      if (out_vis != nullptr)
        *out_vis = vis_;
      return true;
    }
    if (dirty && std::fabs(diff) > 0.0004) {
      vis_ = target;
      if (out_vis != nullptr)
        *out_vis = vis_;
      return true;
    }
    if (out_vis != nullptr)
      *out_vis = vis_;
    return false;
  }

 private:
  bool initialized_ = false;
  double vis_ = 0.0;
};

// Pure host-testable classifier for single-finger touch gestures on App Grid
// tiles: mouse preserves instant press-and-drag, whereas touchscreen allows
// effortless 1:1 horizontal page swiping right over icons and reserves icon
// drag-to-reorder / folder creation for long-press (~280ms).
enum class AppGridTouchIntent {
  Pending = 0,     // Movement still within threshold; wait for move or long-press
  TileDrag,        // Begin icon/folder drag-to-reorder
  PageSwipe,       // Release tile press and begin 1:1 horizontal page scrub
  CancelPress,     // Non-horizontal swipe before long-press; abort drag without lifting tile
};

inline AppGridTouchIntent classify_app_grid_tile_motion(bool is_touch,
                                                        bool multi_page,
                                                        bool long_press_armed,
                                                        double offset_x,
                                                        double offset_y,
                                                        double drag_threshold_px) {
  const double dist = std::hypot(offset_x, offset_y);
  if (dist < drag_threshold_px)
    return AppGridTouchIntent::Pending;

  if (!is_touch || long_press_armed)
    return AppGridTouchIntent::TileDrag;

  // Touch moved before long-press armed: horizontal motion flips pages 1:1 on
  // multi-page grids instead of lifting an app icon by accident.
  const double adx = std::fabs(offset_x);
  const double ady = std::fabs(offset_y);
  if (multi_page && adx >= ady * 1.05)
    return AppGridTouchIntent::PageSwipe;
  return AppGridTouchIntent::CancelPress;
}

// Unified long-press-to-context-menu delay (milliseconds) shared by App Grid,
// Folder Dialog, Dash, and Overview window thumbnails for both mouse and touch:
// holding still opens the context menu without cancelling the active press;
// continuing to drag past the threshold dismisses the menu and enters drag.
inline constexpr unsigned int kLongPressMenuDelayMs = 380u;

inline bool should_transition_long_press_menu_to_drag(bool menu_opened,
                                                      double dx,
                                                      double dy,
                                                      double threshold_px) {
  return menu_opened && std::hypot(dx, dy) >= threshold_px;
}

}  // namespace winome
