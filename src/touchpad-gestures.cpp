// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Windows Precision Touchpad Raw Input listener (HID_USAGE_PAGE_DIGITIZER 0x0D,
// HID_USAGE_DIGITIZER_TOUCH_PAD 0x05). Uses official <hidpi.h> structures and
// dynamically loads hid.dll so no extra link-time DLL dependency is added.

#include "touchpad-gestures.h"

#include <glib.h>
#include <hidusage.h>
#include <hidpi.h>

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace winome {
namespace {

constexpr USAGE kUsagePageDigitizer = 0x000Du;
constexpr USAGE kUsageTouchPad = 0x0005u;
constexpr USAGE kUsageTipSwitch = 0x0042u;
constexpr USAGE kUsageContactCount = 0x0054u;
constexpr USAGE kUsagePageGeneric = 0x0001u;
constexpr USAGE kUsageX = 0x0030u;
constexpr USAGE kUsageY = 0x0031u;

struct HidApi {
  using GetCapsFn = NTSTATUS(NTAPI*)(PHIDP_PREPARSED_DATA, PHIDP_CAPS);
  using GetValueCapsFn = NTSTATUS(NTAPI*)(HIDP_REPORT_TYPE,
                                          PHIDP_VALUE_CAPS,
                                          PUSHORT,
                                          PHIDP_PREPARSED_DATA);
  using GetUsageValueFn = NTSTATUS(NTAPI*)(HIDP_REPORT_TYPE,
                                           USAGE,
                                           USHORT,
                                           USAGE,
                                           PULONG,
                                           PHIDP_PREPARSED_DATA,
                                           PCHAR,
                                           ULONG);
  using GetUsagesFn = NTSTATUS(NTAPI*)(HIDP_REPORT_TYPE,
                                       USAGE,
                                       USHORT,
                                       PUSAGE,
                                       PULONG,
                                       PHIDP_PREPARSED_DATA,
                                       PCHAR,
                                       ULONG);

  bool inited = false;
  bool ok = false;
  HMODULE mod = nullptr;
  GetCapsFn get_caps = nullptr;
  GetValueCapsFn get_value_caps = nullptr;
  GetUsageValueFn get_usage_value = nullptr;
  GetUsagesFn get_usages = nullptr;

  bool ensure() {
    if (inited)
      return ok;
    inited = true;
    mod = LoadLibraryW(L"hid.dll");
    if (mod == nullptr)
      return false;
    get_caps = reinterpret_cast<GetCapsFn>(
        reinterpret_cast<void*>(GetProcAddress(mod, "HidP_GetCaps")));
    get_value_caps = reinterpret_cast<GetValueCapsFn>(
        reinterpret_cast<void*>(GetProcAddress(mod, "HidP_GetValueCaps")));
    get_usage_value = reinterpret_cast<GetUsageValueFn>(
        reinterpret_cast<void*>(GetProcAddress(mod, "HidP_GetUsageValue")));
    get_usages = reinterpret_cast<GetUsagesFn>(
        reinterpret_cast<void*>(GetProcAddress(mod, "HidP_GetUsages")));
    ok = (get_caps != nullptr && get_value_caps != nullptr &&
          get_usage_value != nullptr && get_usages != nullptr);
    return ok;
  }
};

struct FingerDesc {
  USHORT link = 0;
  LONG x_min = 0;
  LONG x_max = 0;
  LONG y_min = 0;
  LONG y_max = 0;
  bool has_x = false;
  bool has_y = false;
};

struct PadDevice {
  bool valid = false;
  std::vector<BYTE> preparsed;
  bool has_contact_count = false;
  USHORT contact_count_link = 0;
  std::vector<FingerDesc> fingers;
  size_t expected = 0;
  size_t seen = 0;
  std::vector<TouchpadContact> pending;
  TouchpadGestureTracker tracker;
  bool cont_confirmed = false;
  SwipeOrientation cont_orientation = SwipeOrientation::None;
};

HidApi g_hid;
HWND g_target_hwnd = nullptr;
bool g_registered = false;
bool g_enabled = true;
TouchpadGestureCallbacks g_cbs{};
std::unordered_map<HANDLE, PadDevice> g_pads;

TouchpadGestureAllow read_windows_touchpad_allow() {
  DWORD val = 0;
  DWORD sz = sizeof(val);
  DWORD type = 0;
  const LSTATUS st = RegGetValueW(
      HKEY_CURRENT_USER,
      L"Software\\Microsoft\\Windows\\CurrentVersion\\PrecisionTouchPad",
      L"ThreeFingerSlideEnabled", RRF_RT_REG_DWORD, &type, &val, &sz);
  return TouchpadGestureAllow::from_slide_setting(st == ERROR_SUCCESS, val);
}

void sync_registration() {
  if (g_target_hwnd == nullptr || !IsWindow(g_target_hwnd)) {
    g_registered = false;
    return;
  }
  if (g_enabled && !g_registered) {
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = kUsagePageDigitizer;
    rid.usUsage = kUsageTouchPad;
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = g_target_hwnd;
    if (RegisterRawInputDevices(&rid, 1, sizeof(rid)) != FALSE) {
      g_registered = true;
      g_print("[touchpad] raw-input PTP listener registered hwnd=%p\n",
              static_cast<void*>(g_target_hwnd));
    } else {
      g_print("[touchpad] RegisterRawInputDevices(PTP) failed gle=%lu\n",
              GetLastError());
    }
  } else if (!g_enabled && g_registered) {
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = kUsagePageDigitizer;
    rid.usUsage = kUsageTouchPad;
    rid.dwFlags = RIDEV_REMOVE;
    rid.hwndTarget = nullptr;
    RegisterRawInputDevices(&rid, 1, sizeof(rid));
    g_registered = false;
    for (auto& kv : g_pads) {
      kv.second.tracker.reset();
      kv.second.cont_confirmed = false;
      kv.second.cont_orientation = SwipeOrientation::None;
      kv.second.pending.clear();
      kv.second.expected = 0;
      kv.second.seen = 0;
    }
  }
}

PadDevice* get_or_init_pad(HANDLE hdev) {
  auto it = g_pads.find(hdev);
  if (it != g_pads.end())
    return it->second.valid ? &it->second : nullptr;

  PadDevice& pad = g_pads[hdev];
  pad.valid = false;
  if (!g_hid.ensure())
    return nullptr;

  RID_DEVICE_INFO info{};
  info.cbSize = sizeof(info);
  UINT info_sz = sizeof(info);
  if (GetRawInputDeviceInfoW(hdev, RIDI_DEVICEINFO, &info, &info_sz) ==
          static_cast<UINT>(-1) ||
      info.dwType != RIM_TYPEHID ||
      info.hid.usUsagePage != kUsagePageDigitizer ||
      info.hid.usUsage != kUsageTouchPad) {
    return nullptr;
  }

  UINT pp_sz = 0;
  if (GetRawInputDeviceInfoW(hdev, RIDI_PREPARSEDDATA, nullptr, &pp_sz) != 0 ||
      pp_sz == 0 || pp_sz > 262144u) {
    return nullptr;
  }
  pad.preparsed.resize(pp_sz);
  if (GetRawInputDeviceInfoW(hdev, RIDI_PREPARSEDDATA, pad.preparsed.data(),
                             &pp_sz) == static_cast<UINT>(-1)) {
    return nullptr;
  }

  auto* pp = reinterpret_cast<PHIDP_PREPARSED_DATA>(pad.preparsed.data());
  HIDP_CAPS caps{};
  if (g_hid.get_caps(pp, &caps) != HIDP_STATUS_SUCCESS ||
      caps.NumberInputValueCaps == 0) {
    return nullptr;
  }

  USHORT len = caps.NumberInputValueCaps;
  std::vector<HIDP_VALUE_CAPS> vcaps(len);
  if (g_hid.get_value_caps(HidP_Input, vcaps.data(), &len, pp) !=
      HIDP_STATUS_SUCCESS) {
    return nullptr;
  }

  std::unordered_map<USHORT, FingerDesc> f_map;
  for (USHORT i = 0; i < len; ++i) {
    const auto& vc = vcaps[i];
    if (vc.IsRange)
      continue;
    const USAGE u = vc.NotRange.Usage;
    if (vc.UsagePage == kUsagePageDigitizer && u == kUsageContactCount) {
      pad.has_contact_count = true;
      pad.contact_count_link = vc.LinkCollection;
      continue;
    }
    if (vc.LinkCollection == 0)
      continue;
    LONG lmin = vc.LogicalMin;
    LONG lmax = vc.LogicalMax;
    if (lmax <= lmin) {
      lmin = 0;
      lmax = (vc.BitSize > 0 && vc.BitSize < 31)
                 ? ((1L << vc.BitSize) - 1L)
                 : 32767L;
    }
    if (vc.UsagePage == kUsagePageGeneric && u == kUsageX) {
      auto& f = f_map[vc.LinkCollection];
      f.link = vc.LinkCollection;
      f.x_min = lmin;
      f.x_max = lmax;
      f.has_x = true;
    } else if (vc.UsagePage == kUsagePageGeneric && u == kUsageY) {
      auto& f = f_map[vc.LinkCollection];
      f.link = vc.LinkCollection;
      f.y_min = lmin;
      f.y_max = lmax;
      f.has_y = true;
    }
  }

  for (const auto& kv : f_map) {
    if (kv.second.has_x && kv.second.has_y && kv.second.x_max > kv.second.x_min &&
        kv.second.y_max > kv.second.y_min) {
      pad.fingers.push_back(kv.second);
    }
  }
  std::sort(pad.fingers.begin(), pad.fingers.end(),
            [](const FingerDesc& a, const FingerDesc& b) {
              return a.link < b.link;
            });
  if (pad.fingers.empty())
    return nullptr;

  pad.valid = true;
  g_print("[touchpad] PTP device ready slots=%zu contact_cnt=%d(link=%u)\n",
          pad.fingers.size(), pad.has_contact_count ? 1 : 0,
          static_cast<unsigned>(pad.contact_count_link));
  return &pad;
}

}  // namespace

void touchpad_gestures_attach(HWND target_hwnd,
                              const TouchpadGestureCallbacks& cbs) {
  g_target_hwnd = target_hwnd;
  g_cbs = cbs;
  sync_registration();
}

void touchpad_gestures_set_enabled(bool enabled) {
  g_enabled = enabled;
  sync_registration();
}

void touchpad_gestures_detach() {
  g_enabled = false;
  sync_registration();
  g_target_hwnd = nullptr;
  g_cbs = TouchpadGestureCallbacks{};
  g_pads.clear();
}

bool touchpad_gestures_handle_wm_input(LPARAM lParam) {
  if (!g_enabled || !g_registered)
    return false;
  UINT sz = 0;
  if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, nullptr,
                      &sz, sizeof(RAWINPUTHEADER)) != 0 ||
      sz < sizeof(RAWINPUTHEADER) + 8u || sz > 65536u) {
    return false;
  }
  std::vector<BYTE> buf(sz);
  if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT,
                      buf.data(), &sz, sizeof(RAWINPUTHEADER)) ==
      static_cast<UINT>(-1)) {
    return false;
  }
  const auto* hdr = reinterpret_cast<const RAWINPUTHEADER*>(buf.data());
  if (hdr->dwType != RIM_TYPEHID)
    return false;

  PadDevice* pad = get_or_init_pad(hdr->hDevice);
  if (pad == nullptr)
    return false;

  const auto* hid = reinterpret_cast<const RAWHID*>(
      buf.data() + sizeof(RAWINPUTHEADER));
  const size_t report_sz = hid->dwSizeHid;
  const size_t report_cnt = hid->dwCount;
  const size_t data_off = sizeof(RAWINPUTHEADER) + 8u;
  if (report_sz == 0 || report_cnt == 0 ||
      data_off + report_sz * report_cnt > sz) {
    return true;
  }

  auto* pp = reinterpret_cast<PHIDP_PREPARSED_DATA>(pad->preparsed.data());
  const TouchpadGestureAllow allow = read_windows_touchpad_allow();
  const bool ov_open =
      (g_cbs.is_overview_open != nullptr) && g_cbs.is_overview_open();

  auto dispatch_frame = [&](const std::vector<TouchpadContact>& pts) {
    const double now_ms = static_cast<double>(g_get_monotonic_time()) / 1000.0;
    const bool has_cont_cbs = (g_cbs.on_swipe_begin != nullptr &&
                               g_cbs.on_swipe_update != nullptr &&
                               g_cbs.on_swipe_end != nullptr);
    if (has_cont_cbs) {
      const TouchpadSwipeEvent ev =
          pad->tracker.feed_continuous_frame(pts, now_ms, allow, ov_open);
      switch (ev.phase) {
        case TouchpadSwipePhase::Begin:
          pad->cont_confirmed =
              g_cbs.on_swipe_begin(ev.orientation, ev.delta, ev.time_ms);
          pad->cont_orientation = ev.orientation;
          if (pad->cont_confirmed)
            return;
          break;
        case TouchpadSwipePhase::Update:
          if (pad->cont_confirmed) {
            g_cbs.on_swipe_update(ev.orientation, ev.delta, ev.time_ms);
            return;
          }
          break;
        case TouchpadSwipePhase::End:
        case TouchpadSwipePhase::Cancel: {
          const bool was_confirmed = pad->cont_confirmed;
          const SwipeOrientation ori = pad->cont_orientation;
          pad->cont_confirmed = false;
          pad->cont_orientation = SwipeOrientation::None;
          if (was_confirmed) {
            g_cbs.on_swipe_end(ori, ev.time_ms,
                               ev.phase == TouchpadSwipePhase::Cancel);
            // Reset discrete tracker so lift does not fire a duplicate action.
            pad->tracker.reset();
            return;
          }
          break;
        }
        case TouchpadSwipePhase::None:
          break;
      }
      if (pad->cont_confirmed)
        return;
    }

    const TouchpadAction act = pad->tracker.feed_frame(pts, allow, ov_open);
    if (act != TouchpadAction::None && g_cbs.on_action != nullptr) {
      g_print("[touchpad] gesture act=%d ov_open=%d\n",
              static_cast<int>(act), ov_open ? 1 : 0);
      g_cbs.on_action(act);
    }
  };

  for (size_t r = 0; r < report_cnt; ++r) {
    char* report = reinterpret_cast<char*>(buf.data() + data_off + r * report_sz);
    ULONG cc = 0;
    const bool has_cc =
        pad->has_contact_count &&
        (g_hid.get_usage_value(HidP_Input, kUsagePageDigitizer,
                               pad->contact_count_link, kUsageContactCount, &cc,
                               pp, report, static_cast<ULONG>(report_sz)) ==
         HIDP_STATUS_SUCCESS);

    if (has_cc) {
      if (pad->seen > 0) {
        dispatch_frame(pad->pending);
        pad->pending.clear();
        pad->seen = 0;
      }
      if (cc == 0) {
        // Explicit zero-contact lift report: reset tracker back to Idle.
        pad->expected = 0;
        pad->pending.clear();
        dispatch_frame(pad->pending);
        continue;
      }
      pad->expected = static_cast<size_t>(cc);
    }

    size_t read_in_report = 0;
    for (const auto& f : pad->fingers) {
      if (pad->expected > 0 && pad->seen >= pad->expected)
        break;
      ULONG x = 0;
      ULONG y = 0;
      if (g_hid.get_usage_value(HidP_Input, kUsagePageGeneric, f.link, kUsageX,
                                &x, pp, report,
                                static_cast<ULONG>(report_sz)) !=
              HIDP_STATUS_SUCCESS ||
          g_hid.get_usage_value(HidP_Input, kUsagePageGeneric, f.link, kUsageY,
                                &y, pp, report,
                                static_cast<ULONG>(report_sz)) !=
              HIDP_STATUS_SUCCESS) {
        continue;
      }
      USAGE usages[8] = {};
      ULONG ulen = 8;
      bool tip = false;
      if (g_hid.get_usages(HidP_Input, kUsagePageDigitizer, f.link, usages,
                           &ulen, pp, report, static_cast<ULONG>(report_sz)) ==
          HIDP_STATUS_SUCCESS) {
        for (ULONG u = 0; u < ulen; ++u) {
          if (usages[u] == kUsageTipSwitch) {
            tip = true;
            break;
          }
        }
      }
      ++pad->seen;
      ++read_in_report;
      if (tip) {
        TouchpadContact c;
        const float dx = static_cast<float>(f.x_max - f.x_min);
        const float dy = static_cast<float>(f.y_max - f.y_min);
        c.x = std::clamp(
            static_cast<float>(static_cast<LONG>(x) - f.x_min) / dx, 0.0f,
            1.0f);
        c.y = std::clamp(
            static_cast<float>(static_cast<LONG>(y) - f.y_min) / dy, 0.0f,
            1.0f);
        pad->pending.push_back(c);
      }
    }

    if ((pad->expected > 0 && pad->seen >= pad->expected) ||
        (!pad->has_contact_count && read_in_report > 0)) {
      dispatch_frame(pad->pending);
      pad->pending.clear();
      pad->seen = 0;
      pad->expected = 0;
    }
  }
  return true;
}

}  // namespace winome
