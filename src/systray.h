// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Safe Windows System Tray integration (classic ToolbarWindow32 + Win11 UIA).

#pragma once

#ifndef WINOME_NO_GLIB
#include <gtk/gtk.h>
#else
#include "glib-compat.h"
#endif

#include <cctype>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace winome {

enum class TraySurface : uint8_t {
  Unknown = 0,
  ClassicToolbar = 1,
  ShellTray = 2,
  XamlOverflow = 3,
  ClassicOverflow = 4,
};

struct TrayIconEntry {
  uint64_t id = 0;
  std::string title;
  std::string app_hint;
  bool is_uia = false;
  TraySurface surface = TraySurface::Unknown;
  std::vector<int> uia_runtime_id;
  uintptr_t target_hwnd = 0;
  uint32_t callback_msg = 0;
  uint32_t u_id = 0;
  uint32_t version = 0;
  int icon_width = 0;
  int icon_height = 0;
  std::vector<uint8_t> rgba_pixels;
  bool blink_blank = false;
  bool attention = false;
};

using SystrayChangedCallback = void (*)(void* user_data);

// Lifecycle and async discovery on a dedicated MTA worker thread.
void systray_init();
void systray_shutdown();
void systray_refresh_async(bool force = false);

// Return a snapshot of discovered third-party system tray icons.
std::vector<TrayIconEntry> systray_get_items();

// Forward a primary or secondary click safely to the tray item.
void systray_activate_item(uint64_t id,
                           bool right_click,
                           int screen_x,
                           int screen_y);

// Ask Explorer to toggle its native notification overflow popup.
void systray_toggle_native_overflow();

// Subscribe/unsubscribe to snapshot changes (invoked on GTK main loop).
void systray_add_listener(SystrayChangedCallback cb, void* user_data);
void systray_remove_listener(SystrayChangedCallback cb, void* user_data);

#ifndef WINOME_NO_GLIB
// Create a GdkTexture from an entry's RGBA buffer, or nullptr if absent.
GdkTexture* systray_create_texture(const TrayIconEntry& entry);
#endif

// Diagnostic snapshot of live Windows tray surfaces, child HWNDs, and UIA items.
std::string systray_debug_inspect_json();

// Pure filtering & icon-mapping helpers exposed for unit testing.
struct TrayNotifyParams {
  uint32_t msg = 0;
  uintptr_t wparam = 0;
  intptr_t lparam = 0;
};

std::vector<TrayNotifyParams> build_tray_click_messages(uint32_t callback_msg,
                                                        uint32_t u_id,
                                                        uint32_t version,
                                                        bool right_click,
                                                        int screen_x,
                                                        int screen_y);
bool is_uia_tray_candidate(const std::string& name,
                           const std::string& auto_id,
                           bool in_overflow_window);
bool is_system_builtin_tray_item(const std::string& title,
                                 const std::string& app_hint);
const char* tray_fallback_icon_name(const std::string& title,
                                    const std::string& app_hint);

// High-bit namespace tag distinguishing Explorer-worker fallback tray IDs from
// self-hosted Shell_TrayWnd (tray-host) IDs so systray_activate_item() routes
// each click to the exact backend that owns that icon.
inline constexpr uint64_t kExplorerFallbackTrayIdBit = (1ULL << 63);
inline constexpr uint64_t kTrayIdMask = ~kExplorerFallbackTrayIdBit;

// Normalize a raw 64-bit hash into the 63-bit ID namespace (bit 63 always 0,
// non-zero) so it never collides with kExplorerFallbackTrayIdBit.
inline uint64_t normalize_tray_raw_id(uint64_t raw) {
  raw &= kTrayIdMask;
  return (raw == 0) ? 1ULL : raw;
}

inline std::string normalize_tray_merge_token(const std::string& raw) {
  size_t end = raw.size();
  const size_t nl = raw.find_first_of("\r\n");
  if (nl != std::string::npos && nl < end)
    end = nl;
  const size_t dash = raw.find(" - ");
  if (dash != std::string::npos && dash >= 2 && dash < end)
    end = dash;
  const size_t emdash = raw.find(" \xE2\x80\x94 ");
  if (emdash != std::string::npos && emdash >= 2 && emdash < end)
    end = emdash;
  size_t b = 0;
  while (b < end && std::isspace(static_cast<unsigned char>(raw[b])))
    ++b;
  while (end > b && std::isspace(static_cast<unsigned char>(raw[end - 1])))
    --end;
  std::string out;
  out.reserve(end - b);
  for (size_t i = b; i < end; ++i) {
    out.push_back(static_cast<char>(
        std::tolower(static_cast<unsigned char>(raw[i]))));
  }
  if (out.size() > 4 && out.compare(out.size() - 4, 4, ".exe") == 0)
    out.resize(out.size() - 4);
  return out;
}

// Merge self-hosted Shell_TrayWnd icons (authoritative, 0ms native activation)
// with Explorer-worker fallback icons (catches elevated / pre-existing /
// TaskbarCreated-ignoring driver tray icons such as B&O Play Audio Control),
// deduplicating by HWND, app_hint, and compact title.
// If a tray-host entry was auto-adopted from NIM_MODIFY without NIF_MESSAGE
// (callback_msg == 0, e.g. Windows Security Health), route clicks through the
// matching Explorer fallback entry while retaining tray-host's crisp icon pixels.
inline std::vector<TrayIconEntry> merge_tray_host_and_explorer_items(
    const std::vector<TrayIconEntry>& host_items,
    const std::vector<TrayIconEntry>& explorer_items) {
  std::vector<TrayIconEntry> merged;
  merged.reserve(host_items.size() + explorer_items.size());

  std::unordered_set<uintptr_t> seen_hwnds;
  std::unordered_set<std::string> seen_tokens;
  auto record = [&](const TrayIconEntry& e) {
    if (e.target_hwnd != 0)
      seen_hwnds.insert(e.target_hwnd);
    const std::string ht = normalize_tray_merge_token(e.app_hint);
    if (!ht.empty())
      seen_tokens.insert(ht);
    const std::string tt = normalize_tray_merge_token(e.title);
    if (!tt.empty())
      seen_tokens.insert(tt);
  };

  auto matches_entry = [](const TrayIconEntry& a, const TrayIconEntry& b) {
    if (a.target_hwnd != 0 && b.target_hwnd != 0 &&
        a.target_hwnd == b.target_hwnd) {
      return true;
    }
    const std::string a_ht = normalize_tray_merge_token(a.app_hint);
    const std::string a_tt = normalize_tray_merge_token(a.title);
    const std::string b_ht = normalize_tray_merge_token(b.app_hint);
    const std::string b_tt = normalize_tray_merge_token(b.title);
    if (!a_ht.empty() && (a_ht == b_ht || a_ht == b_tt))
      return true;
    if (!a_tt.empty() && (a_tt == b_ht || a_tt == b_tt))
      return true;
    return false;
  };

  for (const auto& h : host_items) {
    if (h.callback_msg == 0) {
      const TrayIconEntry* matched_ex = nullptr;
      for (const auto& ex : explorer_items) {
        if (matches_entry(h, ex)) {
          matched_ex = &ex;
          break;
        }
      }
      if (matched_ex != nullptr) {
        TrayIconEntry hybrid = *matched_ex;
        hybrid.id = normalize_tray_raw_id(matched_ex->id) |
                    kExplorerFallbackTrayIdBit;
        if (!h.rgba_pixels.empty() && hybrid.rgba_pixels.empty()) {
          hybrid.icon_width = h.icon_width;
          hybrid.icon_height = h.icon_height;
          hybrid.rgba_pixels = h.rgba_pixels;
        }
        if (!h.title.empty())
          hybrid.title = h.title;
        if (hybrid.app_hint.empty() && !h.app_hint.empty())
          hybrid.app_hint = h.app_hint;
        hybrid.blink_blank = h.blink_blank;
        hybrid.attention = h.attention;
        record(h);
        record(hybrid);
        merged.push_back(std::move(hybrid));
        continue;
      }
    }
    TrayIconEntry host_copy = h;
    host_copy.id = normalize_tray_raw_id(host_copy.id);
    merged.push_back(std::move(host_copy));
    record(h);
  }
  for (const auto& ex : explorer_items) {
    if (ex.target_hwnd != 0 && seen_hwnds.count(ex.target_hwnd) > 0)
      continue;
    const std::string ht = normalize_tray_merge_token(ex.app_hint);
    const std::string tt = normalize_tray_merge_token(ex.title);
    if (!ht.empty() && seen_tokens.count(ht) > 0)
      continue;
    if (!tt.empty() && seen_tokens.count(tt) > 0)
      continue;
    TrayIconEntry tagged = ex;
    tagged.id = normalize_tray_raw_id(ex.id) | kExplorerFallbackTrayIdBit;
    record(tagged);
    merged.push_back(std::move(tagged));
  }
  return merged;
}

}  // namespace winome
