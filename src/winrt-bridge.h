// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Pure C++17 raw COM/WinRT bridge via combase.dll (Radios, SMTC media, Toasts).

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace winome {

struct WinomeMediaInfo {
  bool active = false;
  bool playing = false;
  std::string title;
  std::string artist;
  std::string album;
  std::string app_id;
};

enum class WinomeMediaAction {
  PlayPause,
  Next,
  Previous,
};

struct WinomeNotificationAction {
  std::string label;
  std::string arguments;
  std::string activation_type;  // "foreground" | "protocol" | "background"
};

struct WinomeNotificationInput {
  std::string id;
  std::string value;
};

struct WinomeSystemNotification {
  uint32_t id = 0;
  int64_t timestamp_unix = 0;
  std::string app_name;
  std::string app_id;           // AUMID or NotificationHandler.PrimaryId
  std::string title;
  std::string body;
  std::string launch_args;      // <toast launch="...">
  std::string activation_type;  // <toast activationType="...">
  std::string url;              // direct protocol URI or first HTTP(S) link
  std::string image_logo_path;  // resolved local path for appLogoOverride
  std::string image_hero_path;  // resolved local path for hero / inline image
  std::string input_id;         // <input id="..." type="text"/>
  std::string input_placeholder;
  std::vector<WinomeNotificationAction> actions;
};

// Query/set the system Bluetooth radio via Windows.Devices.Radios.Radio.
bool winrt_get_bluetooth_radio(bool* present, bool* enabled);
bool winrt_set_bluetooth_radio(bool enabled);

// Query/control active global media playback via SMTC.
bool winrt_get_media_info(WinomeMediaInfo* out);
bool winrt_media_control(WinomeMediaAction action);

// Query/dismiss Windows toast notifications via UserNotificationListener,
// falling back automatically to a read-only snapshot of Windows'
// wpndatabase.db when running as an unpackaged Win32 app without MSIX identity.
bool winrt_get_notifications(std::vector<WinomeSystemNotification>* out,
                             bool* access_allowed = nullptr);
bool winrt_remove_notification(uint32_t id);
bool winrt_clear_notifications();

// Activate a notification's protocol URI, CustomActivator COM callback (with
// optional inline reply inputs), deep-link launch payload, or source app.
bool winrt_activate_notification(
    const std::string& app_id,
    const std::string& app_name,
    const std::string& launch_args,
    const std::string& activation_type,
    const std::string& fallback_url,
    const std::vector<WinomeNotificationInput>& user_inputs = {});

// Pure helpers for Windows WPN toast XML parsing, URI extraction, image path
// sanitization, ms-resource: resolution, and handler ID formatting.
bool parse_wpn_toast_xml(const std::string& xml,
                         std::string* out_title,
                         std::string* out_body);
bool parse_wpn_toast_xml_full(const std::string& xml,
                              WinomeSystemNotification* out);
std::string resolve_toast_image_src(const std::string& src,
                                    const std::string& package_install_path = "");
std::string resolve_ms_resource_label(const std::string& raw,
                                      const std::string& package_full_name = "");
bool is_safe_protocol_uri(const std::string& value,
                          const std::string& activation_type);
std::string extract_notification_url(const std::string& launch_args,
                                     const std::string& activation_type,
                                     const std::string& title,
                                     const std::string& body);
std::string friendly_app_name_from_wpn_id(const std::string& primary_id);

// Invokes a zero-argument COM property getter vtable slot
// (`HRESULT STDMETHODCALLTYPE fn(void*, void**)`), probing via a second call
// while `owner` stays alive to detect and compensate for getters (such as
// Windows 11 wpnapps.dll!NotificationVisual::get_Bindings) that return an
// internal COM pointer without calling AddRef().
long winrt_acquire_com_getter_safe(void* owner,
                                   size_t vtable_slot,
                                   void** out,
                                   bool* out_compensated_addref = nullptr);

// Tear down the background WinRT MTA worker thread on application exit.
void winrt_shutdown();

}  // namespace winome
