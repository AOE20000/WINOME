// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Self-hosted Shell_TrayWnd system tray receiver (zero DLL injection, zero UIA
// polling of Explorer's taskbar). Protocol design adapted from MIT-licensed
// WinRust (plugins/topbar/src/tray.rs & tray_icon.rs).

#pragma once

#include "systray.h"

#include <windows.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace winome {

// Minimum WM_COPYDATA (dwData=1) payload length for Shell_NotifyIcon.
// Legacy V1 NOTIFYICONDATAW is 152 bytes (+8 byte header = 160); V2/V3 is 944;
// V4 (with guidItem + hBalloonIcon) is 964. Accept all versions >= 160 and
// bounds-check each optional V2/V3/V4 field individually.
constexpr size_t kTrayCopyDataMinSize = 160;
constexpr size_t kTrayIconRectQueryMinSize = 40;
constexpr size_t kTrayAppBarMinSizeWow64 = 0x34;
constexpr size_t kTrayAppBarMinSizeX64 = 0x40;

// NIM_* opcodes carried in WM_COPYDATA (dwData=1) at offset 4.
constexpr uint32_t kTrayNimAdd = 0;
constexpr uint32_t kTrayNimModify = 1;
constexpr uint32_t kTrayNimDelete = 2;
constexpr uint32_t kTrayNimSetVersion = 4;

// NIF_* flags carried at offset 20.
constexpr uint32_t kTrayNifMessage = 0x01;
constexpr uint32_t kTrayNifIcon = 0x02;
constexpr uint32_t kTrayNifTip = 0x04;
constexpr uint32_t kTrayNifState = 0x08;
constexpr uint32_t kTrayNifGuid = 0x20;

// Action for an incoming NIF_ICON update (WinRust tray_icon.rs, #622).
// Apps such as WeChat/WeCom blink their tray icon by alternating a real HICON
// with hIcon == 0; the empty frame clears the icon instead of being ignored.
enum class TrayIconFrameAction : uint8_t {
  Keep = 0,
  Clear = 1,
  Show = 2,
};

inline TrayIconFrameAction classify_tray_icon_frame(bool had_icon,
                                                    bool raw_is_null,
                                                    bool copy_ok) {
  if (raw_is_null)
    return had_icon ? TrayIconFrameAction::Clear : TrayIconFrameAction::Keep;
  return copy_ok ? TrayIconFrameAction::Show : TrayIconFrameAction::Keep;
}

// Duration to keep a tray icon's color attention highlight steady after a
// blank/transparent blink frame (WeChat/WeCom/QQ alternate every ~400-1000ms).
constexpr uint64_t kTrayAttentionHoldMs = 3200;

// Returns true when an RGBA8888 tray icon bitmap is completely transparent
// (some apps such as QQ blink by alternating a transparent icon rather than
// passing hIcon == 0).
inline bool is_tray_rgba_fully_transparent(const std::vector<uint8_t>& rgba) {
  if (rgba.size() < 4 || (rgba.size() % 4) != 0)
    return false;
  for (size_t i = 3; i < rgba.size(); i += 4) {
    if (rgba[i] != 0)
      return false;
  }
  return true;
}

inline bool is_tray_attention_active(uint64_t attention_until_ms,
                                     uint64_t now_ms) {
  return attention_until_ms != 0 && now_ms < attention_until_ms;
}

// Returns true for Explorer's built-in volume, network, and power GUIDs
// ({7820AE73/74/75-23E3-4229-82C1-E41CB67D5B9C}), which WINOME draws itself in
// Quick Settings; keeps Safely Remove Hardware, Printer Queue, Microphone, etc.
inline bool is_explorer_builtin_tray_guid(const std::array<uint8_t, 16>& guid) {
  static constexpr uint8_t kTail[15] = {
      0xAE, 0x20, 0x78, 0xE3, 0x23, 0x29, 0x42, 0x82,
      0xC1, 0xE4, 0x1C, 0xB6, 0x7D, 0x5B, 0x9C,
  };
  if (guid[0] < 0x73 || guid[0] > 0x75)
    return false;
  return std::memcmp(guid.data() + 1, kTail, sizeof(kTail)) == 0;
}

inline bool is_zero_guid(const std::array<uint8_t, 16>& guid) {
  for (uint8_t b : guid) {
    if (b != 0)
      return false;
  }
  return true;
}

inline uint32_t read_u32_le(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t read_u64_le(const uint8_t* p) {
  return static_cast<uint64_t>(read_u32_le(p)) |
         (static_cast<uint64_t>(read_u32_le(p + 4)) << 32);
}

// Sign-extend a 32-bit Win32 handle transmitted inside Shell_NotifyIcon's
// platform-neutral NOTIFYICONDATA wire format to a native pointer-sized integer.
inline uintptr_t sign_extend_win32_handle(uint32_t raw32) {
  return static_cast<uintptr_t>(static_cast<intptr_t>(static_cast<int32_t>(raw32)));
}

struct ParsedTrayCopyData {
  uint32_t op = 0;
  uintptr_t hwnd = 0;
  uint32_t uid = 0;
  uint32_t flags = 0;
  uint32_t callback_msg = 0;
  uintptr_t raw_hicon = 0;
  uint32_t state = 0;
  uint32_t state_mask = 0;
  uint32_t version = 0;
  std::array<uint8_t, 16> guid{};
  bool has_guid = false;
  std::wstring tip_wide;
};

// Parse Shell_NotifyIcon WM_COPYDATA (dwData=1) payload with per-field bounds
// checks so V1/V2/V3/V4 NOTIFYICONDATA structures are all accepted cleanly.
inline bool parse_tray_copydata(const uint8_t* data,
                                size_t len,
                                ParsedTrayCopyData* out) {
  if (data == nullptr || out == nullptr || len < kTrayCopyDataMinSize)
    return false;
  ParsedTrayCopyData p{};
  p.op = read_u32_le(data + 4);
  p.hwnd = sign_extend_win32_handle(read_u32_le(data + 12));
  p.uid = read_u32_le(data + 16);
  p.flags = read_u32_le(data + 20);
  p.callback_msg = read_u32_le(data + 24);
  p.raw_hicon = sign_extend_win32_handle(read_u32_le(data + 28));
  if (len >= 296) {
    p.state = read_u32_le(data + 288);
    p.state_mask = read_u32_le(data + 292);
  }
  if (len >= 812)
    p.version = read_u32_le(data + 808);
  if (len >= 960 && (p.flags & kTrayNifGuid) != 0) {
    std::memcpy(p.guid.data(), data + 944, 16);
    p.has_guid = !is_zero_guid(p.guid);
  }
  if ((p.flags & kTrayNifTip) != 0) {
    const size_t tip_end = (len < 288) ? len : 288;
    p.tip_wide.reserve(128);
    for (size_t off = 32; off + 2 <= tip_end; off += 2) {
      const wchar_t ch = static_cast<wchar_t>(
          static_cast<uint16_t>(data[off]) |
          (static_cast<uint16_t>(data[off + 1]) << 8));
      if (ch == L'\0')
        break;
      p.tip_wide.push_back(ch);
    }
  }
  *out = std::move(p);
  return true;
}

struct ParsedIconRectQuery {
  uint32_t op = 0;  // 1 = left/top, 2 = width/height
  uintptr_t hwnd = 0;
  uint32_t uid = 0;
  std::array<uint8_t, 16> guid{};
  bool has_guid = false;
};

// Parse Shell_NotifyIconGetRect WM_COPYDATA (dwData=3) payload.
inline bool parse_icon_rect_query(const uint8_t* data,
                                  size_t len,
                                  ParsedIconRectQuery* out) {
  if (data == nullptr || out == nullptr || len < kTrayIconRectQueryMinSize)
    return false;
  ParsedIconRectQuery q{};
  q.op = read_u32_le(data + 4);
  q.hwnd = sign_extend_win32_handle(read_u32_le(data + 16));
  q.uid = read_u32_le(data + 20);
  std::memcpy(q.guid.data(), data + 24, 16);
  q.has_guid = !is_zero_guid(q.guid);
  *out = q;
  return true;
}

inline bool pack_icon_rect_lresult(uint32_t op,
                                   const RECT& rc,
                                   LRESULT* out_res) {
  if (out_res == nullptr)
    return false;
  int32_t a = 0;
  int32_t b = 0;
  if (op == 1) {
    a = rc.left;
    b = rc.top;
  } else if (op == 2) {
    a = rc.right - rc.left;
    b = rc.bottom - rc.top;
  } else {
    return false;
  }
  const uint32_t packed =
      (static_cast<uint32_t>(a) & 0xFFFFu) | (static_cast<uint32_t>(b) << 16);
  *out_res = static_cast<LRESULT>(static_cast<int32_t>(packed));
  return true;
}

struct ParsedAppBarRequest {
  uint32_t dw_message = 0;
  uintptr_t shared_handle = 0;
  uint32_t pid = 0;
};

// Parse SHAppBarMessage WM_COPYDATA (dwData=0) payload (x64 & WoW64 layouts).
inline bool parse_appbar_copydata(const uint8_t* data,
                                  size_t len,
                                  ParsedAppBarRequest* out) {
  if (data == nullptr || out == nullptr || len < kTrayAppBarMinSizeWow64)
    return false;
  ParsedAppBarRequest r{};
  r.dw_message = read_u32_le(data + 0x28);
  if (len >= kTrayAppBarMinSizeX64) {
    r.shared_handle = static_cast<uintptr_t>(read_u64_le(data + 0x30));
    r.pid = read_u32_le(data + 0x38);
  } else {
    r.shared_handle = static_cast<uintptr_t>(read_u32_le(data + 0x2C));
    r.pid = read_u32_le(data + 0x30);
  }
  *out = r;
  return true;
}

// Build Explorer-equivalent click callback messages for both v0..v3 and v4
// NOTIFYICONDATA icons (including NIN_SELECT / WM_CONTEXTMENU / double-click).
inline std::vector<TrayNotifyParams> build_tray_host_click_messages(
    uint32_t callback_msg,
    uint32_t u_id,
    uint32_t version,
    bool right_click,
    bool double_click,
    int screen_x,
    int screen_y) {
  std::vector<TrayNotifyParams> out;
  if (callback_msg == 0)
    return out;
  auto push_ev = [&](uint32_t ev) {
    TrayNotifyParams p{};
    p.msg = callback_msg;
    if (version >= 4) {
      p.wparam = static_cast<uintptr_t>(
          (static_cast<uint32_t>(screen_x) & 0xFFFFu) |
          ((static_cast<uint32_t>(screen_y) & 0xFFFFu) << 16));
      p.lparam = static_cast<intptr_t>(
          (ev & 0xFFFFu) | ((u_id & 0xFFFFu) << 16));
    } else {
      p.wparam = static_cast<uintptr_t>(u_id);
      p.lparam = static_cast<intptr_t>(ev);
    }
    out.push_back(p);
  };
  constexpr uint32_t kNinSelect = 0x0400;
  if (!right_click) {
    push_ev(WM_LBUTTONDOWN);
    push_ev(WM_LBUTTONUP);
    if (version >= 3)
      push_ev(kNinSelect);
    if (double_click)
      push_ev(WM_LBUTTONDBLCLK);
  } else {
    push_ev(WM_RBUTTONDOWN);
    push_ev(WM_RBUTTONUP);
    if (version >= 3)
      push_ev(WM_CONTEXTMENU);
  }
  return out;
}

// Pure ITaskbarList DeleteTab (2) / AddTab (1) tracker for TaskbandHWND.
struct TrayTaskbandSkipSet {
  std::vector<uintptr_t> skipped_hwnds;

  template <typename AliveFn>
  bool apply(WPARAM code, uintptr_t hwnd, AliveFn&& is_alive) {
    for (size_t i = 0; i < skipped_hwnds.size();) {
      if (!is_alive(skipped_hwnds[i]))
        skipped_hwnds.erase(skipped_hwnds.begin() + static_cast<ptrdiff_t>(i));
      else
        ++i;
    }
    size_t idx = skipped_hwnds.size();
    for (size_t i = 0; i < skipped_hwnds.size(); ++i) {
      if (skipped_hwnds[i] == hwnd) {
        idx = i;
        break;
      }
    }
    const bool had = (idx < skipped_hwnds.size());
    if (code == 2 /* HSHELL_WINDOWDESTROYED / DeleteTab */) {
      if (!had && is_alive(hwnd)) {
        skipped_hwnds.push_back(hwnd);
        return true;
      }
      return false;
    }
    if (code == 1 /* HSHELL_WINDOWCREATED / AddTab */) {
      if (had) {
        skipped_hwnds.erase(skipped_hwnds.begin() + static_cast<ptrdiff_t>(idx));
        return true;
      }
      return false;
    }
    return false;
  }

  bool contains(uintptr_t hwnd) const {
    for (uintptr_t h : skipped_hwnds) {
      if (h == hwnd)
        return true;
    }
    return false;
  }
};

// Deterministic 63-bit tray entry ID from GUID or (hwnd, uID).
// Bit 63 is always cleared so tray-host IDs never collide with
// kExplorerFallbackTrayIdBit.
inline uint64_t compute_tray_host_item_id(bool has_guid,
                                          const std::array<uint8_t, 16>& guid,
                                          uintptr_t hwnd,
                                          uint32_t uid) {
  uint64_t h = 14695981039346656037ULL;
  auto mix = [&](const uint8_t* bytes, size_t n) {
    for (size_t i = 0; i < n; ++i) {
      h ^= static_cast<uint64_t>(bytes[i]);
      h *= 1099511628211ULL;
    }
  };
  if (has_guid) {
    const uint8_t tag = 0x47;  // 'G'
    mix(&tag, 1);
    mix(guid.data(), guid.size());
  } else {
    const uint8_t tag = 0x48;  // 'H'
    mix(&tag, 1);
    const uint64_t hv = static_cast<uint64_t>(hwnd);
    mix(reinterpret_cast<const uint8_t*>(&hv), sizeof(hv));
    mix(reinterpret_cast<const uint8_t*>(&uid), sizeof(uid));
  }
  return normalize_tray_raw_id(h);
}

// --- Runtime API (dedicated Win32 Shell_TrayWnd host thread) -----------------

// Start the self-hosted Shell_TrayWnd thread and announce TaskbarCreated.
void tray_host_init();

// Destroy our Shell_TrayWnd host, join background threads, and broadcast
// TaskbarCreated if @broadcast_handback is true (return icons to Explorer).
void tray_host_shutdown(bool broadcast_handback = true);

// True while the self-hosted Shell_TrayWnd receiver is active.
bool tray_host_is_active();

// Handle of our own Shell_TrayWnd (or nullptr if not created / paused during
// Explorer restart). Callers looking up Explorer's taskbar must skip this HWND.
HWND tray_host_hwnd();

// True if @hwnd was hidden from taskbar buttons via ITaskbarList::DeleteTab.
bool tray_host_is_window_skipped(HWND hwnd);

// Register WINOME's primary top panel HWND so our hidden Shell_TrayWnd &
// TrayNotifyWnd child mirror its screen rectangle for accurate menu anchoring.
void tray_host_set_panel_hwnd(HWND primary_panel_hwnd);

// Pure helper (#63): decide whether tray_host_activate_item() should overwrite
// st->anchor_rect with a fallback box around (screen_x, screen_y). Preserves an
// exact widget anchor rect already set on the clicked monitor when it contains
// the click point, while handling top/left edges where one coordinate is 0.
inline bool should_update_tray_anchor_rect(bool has_existing,
                                           const RECT& existing,
                                           int screen_x,
                                           int screen_y) {
  if (screen_x == 0 && screen_y == 0)
    return false;
  if (has_existing && existing.right > existing.left &&
      existing.bottom > existing.top &&
      screen_x >= existing.left && screen_x <= existing.right &&
      screen_y >= existing.top && screen_y <= existing.bottom) {
    return false;
  }
  return true;
}

// Update the preferred screen rectangle returned to Shell_NotifyIconGetRect
// (e.g. the clicked tray icon tile or top-bar tray anchor).
void tray_host_set_anchor_rect(const RECT& screen_rect);

// Resolve the owner PID for a self-hosted tray icon ID (0 if unknown).
DWORD tray_host_item_pid(uint64_t id);

// Returns true when a TaskbarCreated broadcast arrived shortly after our own
// TrayHost::announce(), so main.cpp does not mistake it for an Explorer crash.
bool tray_host_is_recent_self_announce();

// Broadcast TaskbarCreated once (used by shutdown and --watchdog recovery).
void tray_host_broadcast_taskbar_created();

// Systray data / interaction surface backed directly by TrayHost (0ms, no UIA).
std::vector<TrayIconEntry> tray_host_get_items();
// Grant foreground rights and focus the target tray callback HWND before our
// popover hides, so closing the popover never hands focus back to an underlying
// app and cancels the incoming TrackPopupMenu.
bool tray_host_prepare_foreground(uint64_t id);
bool tray_host_activate_item(uint64_t id,
                             bool right_click,
                             int screen_x,
                             int screen_y);
void tray_host_refresh_async(bool force);
void tray_host_add_listener(SystrayChangedCallback cb, void* user_data);
void tray_host_remove_listener(SystrayChangedCallback cb, void* user_data);
std::string tray_host_debug_inspect_json();

// Read Win11 HKCU\Control Panel\NotifyIconSettings\*\IsPromoted == 1 exe names.
std::vector<std::string> tray_host_read_windows_promoted_exes();

// Register a callback notified when Explorer's Shell_TrayWnd exits (online=false)
// or comes back online (online=true), used for non-invasive offline UI notice (#20).
using TrayHostExplorerStatusCb = void (*)(bool online);
void tray_host_set_explorer_status_cb(TrayHostExplorerStatusCb cb);

}  // namespace winome
