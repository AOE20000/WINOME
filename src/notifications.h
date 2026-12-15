// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Live Windows & shell notification manager + GNOME-style top toast banner +
// cached SMTC media state.

#pragma once

#include "winrt-bridge.h"

#include <cstdint>
#include <string>
#include <vector>

namespace winome {

struct ShellNotification {
  uint64_t key = 0;
  uint32_t winrt_id = 0;
  bool from_winrt = false;
  int64_t timestamp_unix = 0;
  std::string app_name;
  std::string app_id;
  std::string title;
  std::string body;
  std::string launch_args;
  std::string activation_type;
  std::string url;
  std::string image_logo_path;
  std::string image_hero_path;
  std::string input_id;
  std::string input_placeholder;
  std::vector<WinomeNotificationAction> actions;
};

using NotificationsChangedCallback = void (*)(void* user_data);

// Start/stop background polling of SMTC media and Windows UserNotificationListener.
void notifications_init();
void notifications_shutdown();

// Push an internal shell notification (added to history and displayed as a
// floating banner unless Do Not Disturb is active).
void notify_shell(const std::string& title,
                  const std::string& body,
                  const std::string& app_name = "WINOME");

// Retrieve snapshots without blocking the GTK main thread.
std::vector<ShellNotification> notifications_get_all();
WinomeMediaInfo notifications_get_media();
uint64_t notifications_generation();

// Trigger activation (open protocol/URL, deep-link launch, or focus/launch
// source app), dismissal, clearing, or SMTC playback commands asynchronously.
void notifications_activate(uint64_t key, int action_index = -1);
void notifications_activate_with_input(uint64_t key,
                                       int action_index,
                                       const std::string& input_id,
                                       const std::string& input_value);
void notifications_dismiss(uint64_t key);
void notifications_dismiss_group(const std::string& group_key);
void notifications_clear_all();
void notifications_media_action(WinomeMediaAction action);

// Notify listeners immediately when Do Not Disturb changes (and hide any active
// floating banner when DND is enabled).
void notifications_notify_dnd_changed();

// Request an immediate asynchronous pull from the cached WinRT/worker snapshot
// so SMTC media and notification updates propagate without waiting for the
// periodic poll timer.
void notifications_request_sync_async();

// Subscribe to asynchronous updates when notifications or media state change.
void notifications_add_listener(NotificationsChangedCallback cb, void* user_data);
void notifications_remove_listener(NotificationsChangedCallback cb, void* user_data);

// Pure helper formatting notification age ("Now", "5m", "2h") for UI & tests.
std::string format_notification_age(int64_t timestamp_unix,
                                    int64_t now_unix,
                                    bool zh);

// Zero-injection unread badge helpers (#17):
// 1. Parse leading "(3) ..." / "[12] ..." / "(99+) ..." counters from a window
//    title (rejects 4-digit years and non-leading parentheses; caps at 999).
int extract_title_unread_count(const std::string& title);

// 2. Count active notifications matching an app's canonical ID or display name.
int notifications_unread_count_for_app(const std::string& app_id,
                                       const std::string& app_name);

}  // namespace winome
