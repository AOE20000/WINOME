// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Windows Precision Touchpad Raw Input three-finger gesture recognizer
// (HID_USAGE_PAGE_DIGITIZER 0x0D / HID_USAGE_DIGITIZER_TOUCH_PAD 0x05).
// Pure state machine inspired by WinRust (MIT) touchpad.rs/gesture.rs so
// three-finger swipes continue working smoothly even while Explorer's taskbar
// is hidden, without intercepting or blocking Windows' own HID reports.

#pragma once

#include "swipe-tracker.h"

#include <windows.h>

#include <cmath>
#include <cstdint>
#include <vector>

namespace winome {

struct TouchpadContact {
  float x = 0.0f;  // normalized 0..1 across pad width
  float y = 0.0f;  // normalized 0..1 across pad height
};

enum class TouchpadAction {
  None = 0,
  SwipeUp,     // open Overview / shift to App Grid
  SwipeDown,   // close Overview / Show Desktop (when allowed)
  SwipeLeft,   // next workspace (natural direction)
  SwipeRight,  // previous workspace (natural direction)
};

// Which desktop gestures Windows' PrecisionTouchPad setting permits.
// HKCU\Software\Microsoft\Windows\CurrentVersion\PrecisionTouchPad\ThreeFingerSlideEnabled:
//   missing or 1 => "Switch apps and show desktop" (default)
//   2            => "Switch desktops and show desktop"
//   0 / 3 / other => disabled or custom
struct TouchpadGestureAllow {
  bool desktop_down = true;
  bool workspace_lr = false;
  bool overview_up = true;

  static TouchpadGestureAllow from_slide_setting(bool has_value,
                                                 uint32_t value) {
    TouchpadGestureAllow a{};
    if (!has_value || value == 1u) {
      a.desktop_down = true;
      a.workspace_lr = false;
      a.overview_up = true;
    } else if (value == 2u) {
      a.desktop_down = true;
      a.workspace_lr = true;
      a.overview_up = true;
    } else {
      a.desktop_down = false;
      a.workspace_lr = false;
      a.overview_up = false;
    }
    return a;
  }
};

enum class TouchpadSwipePhase : uint8_t {
  None = 0,
  Begin,
  Update,
  End,
  Cancel,
};

struct TouchpadSwipeEvent {
  TouchpadSwipePhase phase = TouchpadSwipePhase::None;
  SwipeOrientation orientation = SwipeOrientation::None;
  double delta = 0.0;       // incremental normalized delta along locked axis
  double total_delta = 0.0; // cumulative normalized delta from gesture start
  double time_ms = 0.0;
};

// Pure host-testable 3-finger Precision Touchpad swipe state machine.
// Supports both legacy discrete feed_frame() and 1:1 continuous
// feed_continuous_frame() streaming for SwipeTracker (#59).
class TouchpadGestureTracker {
 public:
  static constexpr float kVerticalThreshold = 0.12f;
  static constexpr float kHorizontalThreshold = 0.14f;

  void reset() {
    state_ = State::Idle;
    anchor_x_ = 0.0f;
    anchor_y_ = 0.0f;
    cont_state_ = ContState::Idle;
    cont_last_x_ = 0.0f;
    cont_last_y_ = 0.0f;
    cont_start_x_ = 0.0f;
    cont_start_y_ = 0.0f;
    cont_axis_.reset();
    cont_pending_up_ = false;
  }

  TouchpadAction feed_frame(const std::vector<TouchpadContact>& pts,
                            const TouchpadGestureAllow& allow,
                            bool overview_open) {
    const size_t n = pts.size();
    if (n == 0) {
      state_ = State::Idle;
      return TouchpadAction::None;
    }
    // Four or more fingers belong to Windows (4-finger desktop/app switches).
    if (n > 3) {
      state_ = State::Done;
      return TouchpadAction::None;
    }

    if (state_ == State::Idle && n == 3) {
      compute_centroid(pts, &anchor_x_, &anchor_y_);
      state_ = State::Armed;
      return TouchpadAction::None;
    }

    if (state_ == State::Armed && n == 3) {
      float cx = 0.0f;
      float cy = 0.0f;
      compute_centroid(pts, &cx, &cy);
      const float dx = cx - anchor_x_;
      const float dy = cy - anchor_y_;
      const float adx = std::fabs(dx);
      const float ady = std::fabs(dy);

      if (ady >= kVerticalThreshold && ady > adx) {
        state_ = State::Done;
        if (dy < 0.0f) {
          if (overview_open || allow.overview_up)
            return TouchpadAction::SwipeUp;
        } else {
          if (overview_open || allow.desktop_down)
            return TouchpadAction::SwipeDown;
        }
        return TouchpadAction::None;
      }

      if (adx >= kHorizontalThreshold && adx > ady) {
        state_ = State::Done;
        if (overview_open || allow.workspace_lr)
          return (dx < 0.0f) ? TouchpadAction::SwipeLeft
                             : TouchpadAction::SwipeRight;
        return TouchpadAction::None;
      }
    }

    // Transient 1- or 2-finger contact blips mid-swipe preserve current state.
    return TouchpadAction::None;
  }

  // 1:1 continuous 3-finger Precision Touchpad stream for SwipeTracker (#59).
  // Emits Begin -> Update* -> End (or Cancel if 4+ fingers join mid-swipe).
  // Natural direction convention matches GNOME SwipeTracker:
  //   - Vertical:   delta = -dy  (swipe UP   => positive delta, opens Overview/AppGrid)
  //   - Horizontal: delta = -dx  (swipe LEFT => positive delta, next workspace)
  // When Overview is closed, downward vertical swipes return None here so the
  // discrete Show Desktop fallback can still handle them cleanly.
  TouchpadSwipeEvent feed_continuous_frame(
      const std::vector<TouchpadContact>& pts,
      double time_ms,
      const TouchpadGestureAllow& allow,
      bool overview_open) {
    TouchpadSwipeEvent ev{};
    ev.time_ms = time_ms;
    const size_t n = pts.size();

    if (n == 0) {
      if (cont_state_ == ContState::Tracking) {
        ev.phase = TouchpadSwipePhase::End;
        ev.orientation = cont_axis_.locked();
        ev.total_delta =
            (ev.orientation == SwipeOrientation::Horizontal)
                ? static_cast<double>(cont_start_x_ - cont_last_x_)
                : static_cast<double>(cont_start_y_ - cont_last_y_);
      }
      cont_state_ = ContState::Idle;
      cont_axis_.reset();
      cont_pending_up_ = false;
      return ev;
    }

    // Four or more fingers belong to Windows native gestures: cancel cleanly.
    if (n > 3) {
      if (cont_state_ == ContState::Tracking) {
        ev.phase = TouchpadSwipePhase::Cancel;
        ev.orientation = cont_axis_.locked();
      }
      cont_state_ = ContState::Ignored;
      cont_axis_.reset();
      return ev;
    }

    if (cont_state_ == ContState::Ignored)
      return ev;

    if (cont_state_ == ContState::Idle) {
      if (n == 3) {
        compute_centroid(pts, &cont_start_x_, &cont_start_y_);
        cont_last_x_ = cont_start_x_;
        cont_last_y_ = cont_start_y_;
        cont_axis_.reset();
        cont_state_ = ContState::Pending;
      }
      return ev;
    }

    // Transient 1- or 2-finger drops mid-swipe pause without ending until all
    // fingers lift.
    if (n < 3)
      return ev;

    float cx = 0.0f;
    float cy = 0.0f;
    compute_centroid(pts, &cx, &cy);
    const double dx = static_cast<double>(cx - cont_last_x_);
    const double dy = static_cast<double>(cy - cont_last_y_);
    cont_last_x_ = cx;
    cont_last_y_ = cy;

    if (cont_state_ == ContState::Pending) {
      const SwipeOrientation locked =
          cont_axis_.feed(dx, dy, swipe_const::kTouchpadDragThreshold);
      if (locked == SwipeOrientation::None)
        return ev;

      const double cum_x = cont_axis_.cumulative_x();
      const double cum_y = cont_axis_.cumulative_y();
      bool allowed = false;
      if (locked == SwipeOrientation::Vertical) {
        // Opening Overview continuously on swipe-up, or scrubbing when open.
        // Swipe-down from closed desktop is left to discrete Show Desktop.
        if (overview_open)
          allowed = true;
        else if (cum_y < 0.0 && allow.overview_up)
          allowed = true;
      } else if (locked == SwipeOrientation::Horizontal) {
        // Horizontal 1:1 workspace scrubbing while Overview is open.
        if (overview_open)
          allowed = true;
      }

      if (!allowed) {
        cont_state_ = ContState::Ignored;
        return ev;
      }

      cont_state_ = ContState::Tracking;
      ev.phase = TouchpadSwipePhase::Begin;
      ev.orientation = locked;
      ev.delta = (locked == SwipeOrientation::Horizontal) ? -cum_x : -cum_y;
      ev.total_delta = ev.delta;
      return ev;
    }

    if (cont_state_ == ContState::Tracking) {
      const SwipeOrientation locked = cont_axis_.locked();
      ev.phase = TouchpadSwipePhase::Update;
      ev.orientation = locked;
      ev.delta = (locked == SwipeOrientation::Horizontal) ? -dx : -dy;
      ev.total_delta =
          (locked == SwipeOrientation::Horizontal)
              ? static_cast<double>(cont_start_x_ - cx)
              : static_cast<double>(cont_start_y_ - cy);
      return ev;
    }

    return ev;
  }

  bool is_continuous_tracking() const {
    return cont_state_ == ContState::Tracking;
  }

 private:
  enum class State {
    Idle = 0,
    Armed,
    Done,
  };

  enum class ContState {
    Idle = 0,
    Pending,
    Tracking,
    Ignored,
  };

  static void compute_centroid(const std::vector<TouchpadContact>& pts,
                               float* out_x,
                               float* out_y) {
    float sx = 0.0f;
    float sy = 0.0f;
    for (const auto& p : pts) {
      sx += p.x;
      sy += p.y;
    }
    const float inv = 1.0f / static_cast<float>(pts.size());
    *out_x = sx * inv;
    *out_y = sy * inv;
  }

  State state_ = State::Idle;
  float anchor_x_ = 0.0f;
  float anchor_y_ = 0.0f;

  ContState cont_state_ = ContState::Idle;
  float cont_last_x_ = 0.0f;
  float cont_last_y_ = 0.0f;
  float cont_start_x_ = 0.0f;
  float cont_start_y_ = 0.0f;
  SwipeAxisLock cont_axis_;
  bool cont_pending_up_ = false;
};

struct TouchpadGestureCallbacks {
  bool (*is_overview_open)() = nullptr;
  void (*on_action)(TouchpadAction action) = nullptr;
  // Optional 1:1 continuous SwipeTracker hooks (#59). When on_swipe_begin
  // returns true, Update/End/Cancel stream continuously and discrete on_action
  // is suppressed for that gesture.
  bool (*on_swipe_begin)(SwipeOrientation orientation,
                         double initial_delta,
                         double time_ms) = nullptr;
  void (*on_swipe_update)(SwipeOrientation orientation,
                          double delta,
                          double time_ms) = nullptr;
  void (*on_swipe_end)(SwipeOrientation orientation,
                       double time_ms,
                       bool cancelled) = nullptr;
};

// Register/unregister RIDEV_INPUTSINK Precision Touchpad listener on @hwnd.
void touchpad_gestures_attach(HWND target_hwnd,
                              const TouchpadGestureCallbacks& cbs);
void touchpad_gestures_set_enabled(bool enabled);
void touchpad_gestures_detach();

// Handle WM_INPUT on @target_hwnd; returns true if the report was a touchpad
// HID frame processed by this module.
bool touchpad_gestures_handle_wm_input(LPARAM lParam);

}  // namespace winome
