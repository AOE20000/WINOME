// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Windows Precision Touchpad Raw Input three-finger gesture recognizer
// (HID_USAGE_PAGE_DIGITIZER 0x0D / HID_USAGE_DIGITIZER_TOUCH_PAD 0x05).
// Pure state machine inspired by WinRust (MIT) touchpad.rs/gesture.rs so
// three-finger swipes continue working smoothly even while Explorer's taskbar
// is hidden, without intercepting or blocking Windows' own HID reports.

#pragma once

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

// Pure host-testable 3-finger Precision Touchpad swipe state machine.
class TouchpadGestureTracker {
 public:
  static constexpr float kVerticalThreshold = 0.12f;
  static constexpr float kHorizontalThreshold = 0.14f;

  void reset() {
    state_ = State::Idle;
    anchor_x_ = 0.0f;
    anchor_y_ = 0.0f;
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

 private:
  enum class State {
    Idle = 0,
    Armed,
    Done,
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
};

struct TouchpadGestureCallbacks {
  bool (*is_overview_open)() = nullptr;
  void (*on_action)(TouchpadAction action) = nullptr;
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
