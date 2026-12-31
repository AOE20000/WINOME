// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Windows data sources for the GNOME-style system status indicators.

#include "system-status.h"
#include "perf-metrics.h"
#include "wifi-networks.h"
#include "host-utils.h"
#include "winrt-bridge.h"

#include <windows.h>
#include <winioctl.h>
#include <wininet.h>
#include <bluetoothapis.h>
#include <shellapi.h>
#include <powrprof.h>
#include <wbemidl.h>
#include <oleauto.h>

#include <mmdeviceapi.h>
#include <devicetopology.h>
#include <endpointvolume.h>
#include <audiopolicy.h>
#include <ks.h>
#include <propidl.h>
#ifdef WINOME_NO_GLIB
#include "glib-compat.h"
#else
#include <glib.h>
#endif

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdio.h>
#include <thread>
#include <vector>

namespace winome {

// IMMDeviceEnumerator is COM-initialized lazily.
static IMMDeviceEnumerator* get_device_enumerator() {
  static IMMDeviceEnumerator* enumerator = nullptr;
  if (enumerator == nullptr) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                         CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                         reinterpret_cast<void**>(&enumerator)) != S_OK) {
      return nullptr;
    }
  }
  return enumerator;
}

static IAudioEndpointVolume* get_endpoint_volume() {
  IMMDeviceEnumerator* enumerator = get_device_enumerator();
  if (enumerator == nullptr)
    return nullptr;

  IMMDevice* device = nullptr;
  if (enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device) != S_OK)
    return nullptr;

  IAudioEndpointVolume* volume = nullptr;
  device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                   reinterpret_cast<void**>(&volume));
  device->Release();
  return volume;
}

bool get_battery_status(BatteryStatus* out) {
  if (out == nullptr)
    return false;

  SYSTEM_POWER_STATUS sps;
  if (!GetSystemPowerStatus(&sps))
    return false;

  if (sps.BatteryFlag == 128 /* no system battery */) {
    out->present = false;
    out->charging = false;
    out->percentage = 0;
    return false;
  }

  out->present = true;
  out->charging = (sps.ACLineStatus == 1);
  if (sps.BatteryLifePercent == 255) {
    out->percentage = 100;
  } else {
    out->percentage = sps.BatteryLifePercent;
  }
  return true;
}

namespace {
IAudioEndpointVolume* acquire_bound_endpoint_volume();
}  // namespace

bool get_volume(double* out) {
  IAudioEndpointVolume* volume = acquire_bound_endpoint_volume();
  if (volume == nullptr)
    return false;

  float level = 0.0f;
  HRESULT hr = volume->GetMasterVolumeLevelScalar(&level);
  volume->Release();
  if (hr != S_OK || out == nullptr)
    return false;

  *out = level;
  return true;
}

bool set_volume(double fraction) {
  IAudioEndpointVolume* volume = acquire_bound_endpoint_volume();
  if (volume == nullptr)
    return false;

  HRESULT hr = volume->SetMasterVolumeLevelScalar(
      static_cast<float>(fraction), nullptr);
  volume->Release();
  return hr == S_OK;
}

bool get_mute(bool* out) {
  IAudioEndpointVolume* volume = acquire_bound_endpoint_volume();
  if (volume == nullptr)
    return false;

  BOOL muted = FALSE;
  HRESULT hr = volume->GetMute(&muted);
  volume->Release();
  if (hr != S_OK || out == nullptr)
    return false;

  *out = (muted != FALSE);
  return true;
}

bool toggle_mute() {
  IAudioEndpointVolume* volume = acquire_bound_endpoint_volume();
  if (volume == nullptr)
    return false;

  BOOL muted = FALSE;
  volume->GetMute(&muted);
  HRESULT hr = volume->SetMute(!muted, nullptr);
  volume->Release();
  return hr == S_OK;
}

namespace {

// PKEY_Device_FriendlyName: {a45c254e-df1c-4efd-8020-67d146a850e0}, pid 14.
const PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd,
     {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}},
    14};

// PKEY_Device_InstanceId: {78c34fc8-104a-4aca-9ea4-524d52996e57}, pid 256.
const PROPERTYKEY kPkeyDeviceInstanceId = {
    {0x78c34fc8, 0x104a, 0x4aca,
     {0x9e, 0xa4, 0x52, 0x4d, 0x52, 0x99, 0x6e, 0x57}},
    256};

// Windows Audio PolicyConfig COM CLSID/IIDs (Win7/8/10/11).
const CLSID kClsidPolicyConfigClient = {
    0x870af99c, 0x171d, 0x4f9e,
    {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
const IID kIidPolicyConfig = {
    0xf8679f50, 0x850a, 0x41cf,
    {0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8}};

const CLSID kClsidPolicyConfigVistaClient = {
    0x294935ce, 0xf637, 0x4e7c,
    {0xa4, 0x1b, 0xab, 0x25, 0x54, 0x60, 0xb8, 0x62}};
const IID kIidPolicyConfigVista = {
    0x568b9108, 0x44bf, 0x40b4,
    {0x90, 0x06, 0x86, 0xaf, 0xe5, 0xb5, 0xa6, 0x20}};

// KSPROPSETID_BtAudio: {7fa06c40-b8f6-4c7e-8556-e8c33a12e54d}
// KSPROPERTY_BTAUDIO enum: 0 = KSPROPERTY_ONESHOT_RECONNECT,
//                          1 = KSPROPERTY_ONESHOT_DISCONNECT.
const GUID kKsPropSetIdBtAudio = {
    0x7fa06c40, 0xb8f6, 0x4c7e,
    {0x85, 0x56, 0xe8, 0xc3, 0x3a, 0x12, 0xe5, 0x4d}};
constexpr ULONG kKsPropBtAudioOneshotReconnect = 0;
constexpr ULONG kKsPropBtAudioOneshotDisconnect = 1;

// IOCTL_BTH_DISCONNECT_DEVICE = CTL_CODE(0x41, 0x03, METHOD_BUFFERED, FILE_ANY_ACCESS).
constexpr DWORD kIoctlBthDisconnectDevice = 0x0041000C;

void wide_to_utf8_local(const wchar_t* src, char* dst, int dst_size) {
  if (dst == nullptr || dst_size <= 0)
    return;
  dst[0] = '\0';
  if (src == nullptr || src[0] == L'\0')
    return;
  int n = WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, dst_size,
                              nullptr, nullptr);
  if (n <= 0)
    dst[0] = '\0';
}

std::wstring utf8_to_wide_local(const char* src) {
  if (src == nullptr || src[0] == '\0')
    return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, src, -1, nullptr, 0);
  if (n <= 1)
    return {};
  std::wstring out(static_cast<size_t>(n - 1), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, src, -1, out.data(), n);
  return out;
}

bool contains_ascii_icase(const wchar_t* haystack, const wchar_t* needle) {
  if (haystack == nullptr || needle == nullptr || needle[0] == L'\0')
    return false;
  const size_t nlen = std::wcslen(needle);
  for (const wchar_t* p = haystack; *p != L'\0'; ++p) {
    size_t i = 0;
    while (i < nlen && p[i] != L'\0') {
      wchar_t a = p[i];
      wchar_t b = needle[i];
      if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a + 32);
      if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b + 32);
      if (a != b)
        break;
      ++i;
    }
    if (i == nlen)
      return true;
  }
  return false;
}

}  // namespace

int get_audio_output_devices(AudioOutputDevice* out, int max_count) {
  if (out == nullptr || max_count <= 0)
    return 0;

  const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const bool need_uninit = (hr_co == S_OK || hr_co == S_FALSE);

  IMMDeviceEnumerator* enumerator = nullptr;
  int count = 0;
  if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                 CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                 reinterpret_cast<void**>(&enumerator))) &&
      enumerator != nullptr) {
    LPWSTR default_id = nullptr;
    IMMDevice* def_dev = nullptr;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole,
                                                      &def_dev)) &&
        def_dev != nullptr) {
      def_dev->GetId(&default_id);
      def_dev->Release();
    }

    IMMDeviceCollection* coll = nullptr;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE,
                                                 &coll)) &&
        coll != nullptr) {
      UINT total = 0;
      if (SUCCEEDED(coll->GetCount(&total))) {
        for (UINT i = 0; i < total && count < max_count; ++i) {
          IMMDevice* dev = nullptr;
          if (FAILED(coll->Item(i, &dev)) || dev == nullptr)
            continue;

          LPWSTR id_w = nullptr;
          if (SUCCEEDED(dev->GetId(&id_w)) && id_w != nullptr) {
            AudioOutputDevice& dst = out[count];
            std::memset(&dst, 0, sizeof(dst));
            wide_to_utf8_local(id_w, dst.id, static_cast<int>(sizeof(dst.id)));
            dst.is_default =
                (default_id != nullptr && _wcsicmp(default_id, id_w) == 0);

            IPropertyStore* store = nullptr;
            if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) &&
                store != nullptr) {
              PROPVARIANT pv;
              PropVariantInit(&pv);
              if (SUCCEEDED(store->GetValue(kPkeyDeviceFriendlyName, &pv)) &&
                  pv.vt == VT_LPWSTR && pv.pwszVal != nullptr) {
                wide_to_utf8_local(pv.pwszVal, dst.name,
                                   static_cast<int>(sizeof(dst.name)));
              }
              PropVariantClear(&pv);
              store->Release();
            }

            if (dst.name[0] == '\0')
              std::snprintf(dst.name, sizeof(dst.name), "%s", dst.id);
            if (dst.id[0] != '\0')
              ++count;
            CoTaskMemFree(id_w);
          }
          dev->Release();
        }
      }
      coll->Release();
    }

    if (default_id != nullptr)
      CoTaskMemFree(default_id);
    enumerator->Release();
  }

  if (need_uninit)
    CoUninitialize();

  sort_audio_output_devices(out, count);
  return count;
}

bool set_default_audio_output_device(const char* device_id) {
  if (device_id == nullptr || device_id[0] == '\0')
    return false;
  const std::wstring id_w = utf8_to_wide_local(device_id);
  if (id_w.empty())
    return false;

  const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const bool need_uninit = (hr_co == S_OK || hr_co == S_FALSE);

  // Use raw vtable dispatch (GCC LTO safe: avoids pure-virtual devirtualization).
  using FnSetDefaultEndpoint = HRESULT(STDMETHODCALLTYPE*)(void*, LPCWSTR, ERole);
  using FnRelease = ULONG(STDMETHODCALLTYPE*)(void*);

  auto invoke_policy = [&](const CLSID& clsid, const IID& iid,
                           size_t slot) -> bool {
    void* obj = nullptr;
    if (FAILED(CoCreateInstance(clsid, nullptr, CLSCTX_ALL, iid, &obj)) ||
        obj == nullptr) {
      return false;
    }
    void** vtbl = *reinterpret_cast<void***>(obj);
    auto set_default = reinterpret_cast<FnSetDefaultEndpoint>(vtbl[slot]);
    auto release = reinterpret_cast<FnRelease>(vtbl[2]);
    const HRESULT hr0 = set_default(obj, id_w.c_str(), eConsole);
    const HRESULT hr1 = set_default(obj, id_w.c_str(), eMultimedia);
    const HRESULT hr2 = set_default(obj, id_w.c_str(), eCommunications);
    release(obj);
    return SUCCEEDED(hr0) || SUCCEEDED(hr1) || SUCCEEDED(hr2);
  };

  // IPolicyConfig::SetDefaultEndpoint is vtable slot 13; IPolicyConfigVista is slot 12.
  bool ok = invoke_policy(kClsidPolicyConfigClient, kIidPolicyConfig, 13);
  if (!ok) {
    ok = invoke_policy(kClsidPolicyConfigVistaClient,
                       kIidPolicyConfigVista, 12);
  }

  if (need_uninit)
    CoUninitialize();
  return ok;
}

bool get_network_connected(bool* out) {
  // Prefer the WLAN association when a wireless interface exists: it answers
  // "is this machine on Wi-Fi", which is what the indicator means. Fall back
  // to any-connection for desktops with an Ethernet-only link.
  WinomeWifiStatus wifi;
  if (winome_wifi_get_status(&wifi) && wifi.enabled) {
    if (out != nullptr)
      *out = wifi.connected;
    return true;
  }

  DWORD flags = 0;
  BOOL connected = InternetGetConnectedState(&flags, 0);
  if (out != nullptr)
    *out = (connected != FALSE);
  return connected != FALSE;
}

bool get_network_name(char* out, int out_size) {
  if (out != nullptr && out_size > 0)
    out[0] = '\0';

  WinomeWifiStatus wifi;
  if (winome_wifi_get_status(&wifi) && wifi.connected) {
    if (wifi.ssid[0] == '\0')
      return false;   // associated with a hidden network: no name to show
    if (out != nullptr && out_size > 0)
      snprintf(out, out_size, "%s", wifi.ssid);
    return true;
  }

  // Not on Wi-Fi. Fall back to the generic label when some other link is up,
  // so the menu still says something useful on Ethernet.
  bool connected = false;
  if (!get_network_connected(&connected) || !connected)
    return false;
  if (out != nullptr && out_size > 0)
    snprintf(out, out_size, "%s", "Connected");
  return true;
}

bool get_wifi_enabled(bool* out) {
  WinomeWifiStatus wifi;
  if (!winome_wifi_get_status(&wifi)) {
    // No wireless interface at all (desktop, or wlanapi.dll absent). Report
    // "enabled" so the toggle keeps its GNOME default-on appearance rather
    // than claiming the radio is off on a machine that has none.
    if (out != nullptr)
      *out = true;
    return true;
  }
  if (out != nullptr)
    *out = wifi.enabled;
  return true;
}

static double s_cached_brightness = 0.5;

namespace {

// Windows LCD device IOCTLs (FILE_DEVICE_VIDEO, functions 0x126..0x128).
constexpr DWORD kIoctlQuerySupportedBrightness = 0x230498;
constexpr DWORD kIoctlQueryDisplayBrightness   = 0x23049C;
constexpr DWORD kIoctlSetDisplayBrightness     = 0x2304A0;

struct DisplayBrightness {
  BYTE ucDisplayPolicy;
  BYTE ucACBrightness;
  BYTE ucDCBrightness;
};

struct WinomePhysicalMonitor {
  HANDLE hPhysicalMonitor;
  WCHAR  szPhysicalMonitorDescription[128];
};

using FnGetNumPhysMons = BOOL (WINAPI *)(HMONITOR, LPDWORD);
using FnGetPhysMons    = BOOL (WINAPI *)(HMONITOR, DWORD, WinomePhysicalMonitor *);
using FnDestroyPhysMon = BOOL (WINAPI *)(DWORD, WinomePhysicalMonitor *);
using FnGetMonBright   = BOOL (WINAPI *)(HANDLE, LPDWORD, LPDWORD, LPDWORD);
using FnSetMonBright   = BOOL (WINAPI *)(HANDLE, DWORD);

struct Dxva2Api {
  bool             loaded = false;
  FnGetNumPhysMons get_count = nullptr;
  FnGetPhysMons    get_mons = nullptr;
  FnDestroyPhysMon destroy_mons = nullptr;
  FnGetMonBright   get_bright = nullptr;
  FnSetMonBright   set_bright = nullptr;
};

template <typename Fn>
Fn load_fn(HMODULE mod, const char *name) {
  return reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(mod, name)));
}

const Dxva2Api &dxva2_api() {
  static Dxva2Api api = []() {
    Dxva2Api a;
    HMODULE mod = LoadLibraryW(L"dxva2.dll");
    if (mod == nullptr)
      return a;
    a.get_count = load_fn<FnGetNumPhysMons>(mod, "GetNumberOfPhysicalMonitorsFromHMONITOR");
    a.get_mons = load_fn<FnGetPhysMons>(mod, "GetPhysicalMonitorsFromHMONITOR");
    a.destroy_mons = load_fn<FnDestroyPhysMon>(mod, "DestroyPhysicalMonitors");
    a.get_bright = load_fn<FnGetMonBright>(mod, "GetMonitorBrightness");
    a.set_bright = load_fn<FnSetMonBright>(mod, "SetMonitorBrightness");
    a.loaded = a.get_count && a.get_mons && a.destroy_mons &&
               a.get_bright && a.set_bright;
    return a;
  }();
  return api;
}

bool get_lcd_brightness(double *out) {
  HANDLE lcd = CreateFileW(L"\\\\.\\LCD", GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
  if (lcd == INVALID_HANDLE_VALUE)
    return false;

  DisplayBrightness db {};
  DWORD returned = 0;
  BOOL ok = DeviceIoControl(lcd, kIoctlQueryDisplayBrightness, nullptr, 0,
                            &db, sizeof(db), &returned, nullptr);
  CloseHandle(lcd);
  if (!ok)
    return false;

  BYTE level = db.ucACBrightness;
  if (db.ucDisplayPolicy == 0x02) {
    level = db.ucDCBrightness;
  } else if (db.ucDisplayPolicy != 0x01) {
    SYSTEM_POWER_STATUS sps {};
    if (GetSystemPowerStatus(&sps) && sps.ACLineStatus == 0)
      level = db.ucDCBrightness;
  }

  *out = std::clamp(static_cast<double>(level) / 100.0, 0.0, 1.0);
  return true;
}

bool set_lcd_brightness(double fraction) {
  HANDLE lcd = CreateFileW(L"\\\\.\\LCD", GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
  if (lcd == INVALID_HANDLE_VALUE)
    return false;

  int raw_pct = static_cast<int>(std::clamp(fraction, 0.0, 1.0) * 100.0 + 0.5);
  BYTE target = static_cast<BYTE>(std::clamp(raw_pct, 0, 100));

  BYTE supported[256] {};
  DWORD returned = 0;
  if (DeviceIoControl(lcd, kIoctlQuerySupportedBrightness, nullptr, 0,
                      supported, sizeof(supported), &returned, nullptr) &&
      returned > 0) {
    BYTE best = supported[0];
    int best_dist = std::abs(static_cast<int>(best) - static_cast<int>(target));
    for (DWORD i = 1; i < returned; ++i) {
      int dist = std::abs(static_cast<int>(supported[i]) - static_cast<int>(target));
      if (dist < best_dist) {
        best = supported[i];
        best_dist = dist;
      }
    }
    target = best;
  }

  DisplayBrightness db {};
  db.ucDisplayPolicy = 0x03; // apply to both AC and DC
  db.ucACBrightness = target;
  db.ucDCBrightness = target;
  BOOL ok = DeviceIoControl(lcd, kIoctlSetDisplayBrightness, &db, sizeof(db),
                            nullptr, 0, &returned, nullptr);
  CloseHandle(lcd);
  return ok != FALSE;
}

// --- WMI hardware backlight (root\wmi WmiMonitorBrightness) -----------------
// Modern WDDM hybrid-GPU laptops often do not expose \\.\LCD IOCTLs, while
// root\wmi WmiMonitorBrightness / WmiMonitorBrightnessMethods and
// WmiMonitorBrightnessEvent work natively across Intel/AMD/NVIDIA panels.

constexpr CLSID kClsidWbemLocator = {
    0x4590f811, 0x1d3a, 0x11d0,
    {0x89, 0x1f, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24}};
constexpr IID kIidIWbemLocator = {
    0xdc12a687, 0x737f, 0x11cf,
    {0x88, 0x4d, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24}};

struct ScopedBstr {
  BSTR bstr = nullptr;
  explicit ScopedBstr(const wchar_t* s)
      : bstr(s != nullptr ? SysAllocString(s) : nullptr) {}
  ~ScopedBstr() {
    if (bstr != nullptr)
      SysFreeString(bstr);
  }
  ScopedBstr(const ScopedBstr&) = delete;
  ScopedBstr& operator=(const ScopedBstr&) = delete;
};

bool variant_to_int(const VARIANT& v, int* out) {
  if (out == nullptr)
    return false;
  switch (v.vt) {
    case VT_UI1: *out = static_cast<int>(v.bVal); return true;
    case VT_I1:  *out = static_cast<int>(v.cVal); return true;
    case VT_I2:  *out = static_cast<int>(v.iVal); return true;
    case VT_UI2: *out = static_cast<int>(v.uiVal); return true;
    case VT_I4:  *out = static_cast<int>(v.lVal); return true;
    case VT_UI4: *out = static_cast<int>(v.ulVal); return true;
    case VT_INT: *out = static_cast<int>(v.intVal); return true;
    case VT_UINT:*out = static_cast<int>(v.uintVal); return true;
    default: return false;
  }
}

bool connect_root_wmi(IWbemServices** out_svc, bool* out_com_inited) {
  if (out_svc == nullptr)
    return false;
  *out_svc = nullptr;
  if (out_com_inited != nullptr)
    *out_com_inited = false;

  HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (SUCCEEDED(hr_com) && out_com_inited != nullptr) {
    *out_com_inited = true;
  } else if (hr_com != RPC_E_CHANGED_MODE) {
    return false;
  }

  IWbemLocator* loc = nullptr;
  HRESULT hr = CoCreateInstance(kClsidWbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                                kIidIWbemLocator, reinterpret_cast<void**>(&loc));
  if (FAILED(hr) || loc == nullptr) {
    if (out_com_inited != nullptr && *out_com_inited) {
      CoUninitialize();
      *out_com_inited = false;
    }
    return false;
  }

  ScopedBstr ns(L"ROOT\\WMI");
  IWbemServices* svc = nullptr;
  hr = loc->ConnectServer(ns.bstr, nullptr, nullptr, nullptr, 0, nullptr,
                          nullptr, &svc);
  loc->Release();
  if (FAILED(hr) || svc == nullptr) {
    if (out_com_inited != nullptr && *out_com_inited) {
      CoUninitialize();
      *out_com_inited = false;
    }
    return false;
  }

  CoSetProxyBlanket(svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                    RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE,
                    nullptr, EOAC_NONE);
  *out_svc = svc;
  return true;
}

struct WmiBrightnessCache {
  std::mutex mu;
  bool probed = false;
  bool supported = false;
  double cached_value = 0.5;
  int64_t last_probe_us = 0;
  int64_t last_fail_us = 0;
  std::vector<BYTE> levels;
};

WmiBrightnessCache g_wmi_cache;

struct WmiBrightnessWatcher {
  std::mutex mu;
  std::thread thread;
  std::atomic<bool> stop{false};
  bool running = false;
};

WmiBrightnessWatcher g_wmi_watcher;

BYTE snap_wmi_brightness_level(BYTE target, const std::vector<BYTE>& levels) {
  if (levels.empty())
    return target;
  BYTE best = levels[0];
  int best_dist = std::abs(static_cast<int>(best) - static_cast<int>(target));
  for (size_t i = 1; i < levels.size(); ++i) {
    int dist = std::abs(static_cast<int>(levels[i]) - static_cast<int>(target));
    if (dist < best_dist) {
      best = levels[i];
      best_dist = dist;
    }
  }
  return best;
}

void notify_brightness_updated_async();

void wmi_brightness_event_loop() {
  IWbemServices* svc = nullptr;
  bool com_inited = false;
  if (!connect_root_wmi(&svc, &com_inited))
    return;

  ScopedBstr wql(L"WQL");
  ScopedBstr query(L"SELECT * FROM WmiMonitorBrightnessEvent");
  IEnumWbemClassObject* enumerator = nullptr;
  HRESULT hr = svc->ExecNotificationQuery(
      wql.bstr, query.bstr,
      WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr,
      &enumerator);
  if (SUCCEEDED(hr) && enumerator != nullptr) {
    while (!g_wmi_watcher.stop.load(std::memory_order_acquire)) {
      IWbemClassObject* evt = nullptr;
      ULONG returned = 0;
      HRESULT next_hr = enumerator->Next(250, 1, &evt, &returned);
      if (g_wmi_watcher.stop.load(std::memory_order_acquire)) {
        if (evt != nullptr)
          evt->Release();
        break;
      }
      if (SUCCEEDED(next_hr) && returned == 1 && evt != nullptr) {
        VARIANT v_bright;
        VariantInit(&v_bright);
        int pct = -1;
        if (SUCCEEDED(evt->Get(L"Brightness", 0, &v_bright, nullptr, nullptr)) &&
            variant_to_int(v_bright, &pct) && pct >= 0 && pct <= 100) {
          const double frac = std::clamp(static_cast<double>(pct) / 100.0, 0.0, 1.0);
          {
            std::lock_guard<std::mutex> lk(g_wmi_cache.mu);
            g_wmi_cache.probed = true;
            g_wmi_cache.supported = true;
            g_wmi_cache.cached_value = frac;
            g_wmi_cache.last_probe_us = g_get_monotonic_time();
          }
          s_cached_brightness = frac;
          notify_brightness_updated_async();
        }
        VariantClear(&v_bright);
        evt->Release();
      } else if (FAILED(next_hr) && next_hr != static_cast<HRESULT>(WBEM_S_TIMEDOUT)) {
        // WMI service hiccup; back off briefly before exiting watcher loop.
        break;
      }
    }
    enumerator->Release();
  }

  svc->Release();
  if (com_inited)
    CoUninitialize();
}

void ensure_wmi_brightness_watcher_started() {
  std::lock_guard<std::mutex> lk(g_wmi_watcher.mu);
  if (g_wmi_watcher.running)
    return;
  g_wmi_watcher.stop.store(false, std::memory_order_release);
  g_wmi_watcher.running = true;
  g_wmi_watcher.thread = std::thread(wmi_brightness_event_loop);
}

void stop_wmi_brightness_watcher() {
  std::thread to_join;
  {
    std::lock_guard<std::mutex> lk(g_wmi_watcher.mu);
    if (!g_wmi_watcher.running)
      return;
    g_wmi_watcher.stop.store(true, std::memory_order_release);
    g_wmi_watcher.running = false;
    to_join = std::move(g_wmi_watcher.thread);
  }
  if (to_join.joinable())
    to_join.join();
}

bool get_wmi_brightness(double* out) {
  {
    std::lock_guard<std::mutex> lk(g_wmi_cache.mu);
    const int64_t now_us = g_get_monotonic_time();
    if (g_wmi_cache.probed && !g_wmi_cache.supported &&
        (now_us - g_wmi_cache.last_fail_us) < 300LL * 1000 * 1000) {
      return false;
    }
  }

  IWbemServices* svc = nullptr;
  bool com_inited = false;
  if (!connect_root_wmi(&svc, &com_inited)) {
    std::lock_guard<std::mutex> lk(g_wmi_cache.mu);
    const int64_t now_us = g_get_monotonic_time();
    g_wmi_cache.probed = true;
    g_wmi_cache.supported = false;
    g_wmi_cache.last_probe_us = now_us;
    g_wmi_cache.last_fail_us = now_us;
    return false;
  }

  ScopedBstr wql(L"WQL");
  ScopedBstr query(L"SELECT CurrentBrightness, Active, Level FROM WmiMonitorBrightness");
  IEnumWbemClassObject* enumerator = nullptr;
  HRESULT hr = svc->ExecQuery(
      wql.bstr, query.bstr,
      WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr,
      &enumerator);

  bool found = false;
  double value = 0.5;
  std::vector<BYTE> levels;

  if (SUCCEEDED(hr) && enumerator != nullptr) {
    while (true) {
      IWbemClassObject* obj = nullptr;
      ULONG returned = 0;
      if (FAILED(enumerator->Next(2000, 1, &obj, &returned)) ||
          returned == 0 || obj == nullptr) {
        break;
      }

      bool is_active = true;
      VARIANT v_active;
      VariantInit(&v_active);
      if (SUCCEEDED(obj->Get(L"Active", 0, &v_active, nullptr, nullptr)) &&
          v_active.vt == VT_BOOL) {
        is_active = (v_active.boolVal != VARIANT_FALSE);
      }
      VariantClear(&v_active);

      VARIANT v_cur;
      VariantInit(&v_cur);
      int pct = -1;
      const bool got_cur =
          SUCCEEDED(obj->Get(L"CurrentBrightness", 0, &v_cur, nullptr, nullptr)) &&
          variant_to_int(v_cur, &pct) && pct >= 0 && pct <= 100;
      VariantClear(&v_cur);

      if (got_cur && (is_active || !found)) {
        value = std::clamp(static_cast<double>(pct) / 100.0, 0.0, 1.0);
        found = true;

        levels.clear();
        VARIANT v_lvl;
        VariantInit(&v_lvl);
        if (SUCCEEDED(obj->Get(L"Level", 0, &v_lvl, nullptr, nullptr)) &&
            (v_lvl.vt == (VT_ARRAY | VT_UI1)) && v_lvl.parray != nullptr) {
          LONG lb = 0, ub = -1;
          if (SUCCEEDED(SafeArrayGetLBound(v_lvl.parray, 1, &lb)) &&
              SUCCEEDED(SafeArrayGetUBound(v_lvl.parray, 1, &ub)) &&
              ub >= lb) {
            const BYTE* raw = nullptr;
            if (SUCCEEDED(SafeArrayAccessData(v_lvl.parray,
                                              reinterpret_cast<void**>(
                                                  const_cast<BYTE**>(&raw)))) &&
                raw != nullptr) {
              levels.assign(raw, raw + (ub - lb + 1));
              SafeArrayUnaccessData(v_lvl.parray);
            }
          }
        }
        VariantClear(&v_lvl);

        if (is_active) {
          obj->Release();
          break;
        }
      }
      obj->Release();
    }
    enumerator->Release();
  }

  svc->Release();
  if (com_inited)
    CoUninitialize();

  {
    std::lock_guard<std::mutex> lk(g_wmi_cache.mu);
    const int64_t now_us = g_get_monotonic_time();
    g_wmi_cache.probed = true;
    g_wmi_cache.supported = found;
    g_wmi_cache.last_probe_us = now_us;
    if (found) {
      g_wmi_cache.cached_value = value;
      g_wmi_cache.levels = std::move(levels);
    } else {
      g_wmi_cache.last_fail_us = now_us;
    }
  }

  if (found) {
    ensure_wmi_brightness_watcher_started();
    if (out != nullptr)
      *out = value;
  }
  return found;
}

bool set_wmi_brightness(double fraction) {
  std::vector<BYTE> levels;
  {
    std::lock_guard<std::mutex> lk(g_wmi_cache.mu);
    if (g_wmi_cache.probed && !g_wmi_cache.supported &&
        (g_get_monotonic_time() - g_wmi_cache.last_fail_us) <
            300LL * 1000 * 1000) {
      return false;
    }
    levels = g_wmi_cache.levels;
  }

  IWbemServices* svc = nullptr;
  bool com_inited = false;
  if (!connect_root_wmi(&svc, &com_inited))
    return false;

  const double clamped = std::clamp(fraction, 0.0, 1.0);
  BYTE target = static_cast<BYTE>(
      std::clamp(static_cast<int>(clamped * 100.0 + 0.5), 0, 100));
  target = snap_wmi_brightness_level(target, levels);

  bool ok = false;
  ScopedBstr cls_name(L"WmiMonitorBrightnessMethods");
  ScopedBstr method_name(L"WmiSetBrightness");
  IWbemClassObject* cls_obj = nullptr;
  if (SUCCEEDED(svc->GetObject(cls_name.bstr, 0, nullptr, &cls_obj, nullptr)) &&
      cls_obj != nullptr) {
    IWbemClassObject* in_def = nullptr;
    if (SUCCEEDED(cls_obj->GetMethod(method_name.bstr, 0, &in_def, nullptr)) &&
        in_def != nullptr) {
      IWbemClassObject* in_params = nullptr;
      if (SUCCEEDED(in_def->SpawnInstance(0, &in_params)) &&
          in_params != nullptr) {
        VARIANT v_timeout;
        VariantInit(&v_timeout);
        v_timeout.vt = VT_I4;
        v_timeout.lVal = 0;
        in_params->Put(L"Timeout", 0, &v_timeout, 0);
        VariantClear(&v_timeout);

        VARIANT v_bright;
        VariantInit(&v_bright);
        v_bright.vt = VT_UI1;
        v_bright.bVal = target;
        in_params->Put(L"Brightness", 0, &v_bright, 0);
        VariantClear(&v_bright);

        ScopedBstr wql(L"WQL");
        ScopedBstr query(L"SELECT __RELPATH, Active FROM WmiMonitorBrightnessMethods");
        IEnumWbemClassObject* enumerator = nullptr;
        if (SUCCEEDED(svc->ExecQuery(
                wql.bstr, query.bstr,
                WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr,
                &enumerator)) &&
            enumerator != nullptr) {
          while (true) {
            IWbemClassObject* inst = nullptr;
            ULONG returned = 0;
            if (FAILED(enumerator->Next(2000, 1, &inst, &returned)) ||
                returned == 0 || inst == nullptr) {
              break;
            }
            bool is_active = true;
            VARIANT v_act;
            VariantInit(&v_act);
            if (SUCCEEDED(inst->Get(L"Active", 0, &v_act, nullptr, nullptr)) &&
                v_act.vt == VT_BOOL) {
              is_active = (v_act.boolVal != VARIANT_FALSE);
            }
            VariantClear(&v_act);

            if (is_active) {
              VARIANT v_path;
              VariantInit(&v_path);
              if (SUCCEEDED(inst->Get(L"__RELPATH", 0, &v_path, nullptr, nullptr)) &&
                  v_path.vt == VT_BSTR && v_path.bstrVal != nullptr) {
                IWbemClassObject* out_params = nullptr;
                if (SUCCEEDED(svc->ExecMethod(v_path.bstrVal, method_name.bstr,
                                              0, nullptr, in_params, &out_params,
                                              nullptr))) {
                  ok = true;
                }
                if (out_params != nullptr)
                  out_params->Release();
              }
              VariantClear(&v_path);
            }
            inst->Release();
          }
          enumerator->Release();
        }
        in_params->Release();
      }
      in_def->Release();
    }
    cls_obj->Release();
  }

  svc->Release();
  if (com_inited)
    CoUninitialize();

  if (ok) {
    std::lock_guard<std::mutex> lk(g_wmi_cache.mu);
    g_wmi_cache.probed = true;
    g_wmi_cache.supported = true;
    g_wmi_cache.cached_value = static_cast<double>(target) / 100.0;
    g_wmi_cache.last_probe_us = g_get_monotonic_time();
  }
  return ok;
}

struct Dxva2Cache {
  std::mutex mu;
  HMONITOR mon = nullptr;
  bool probed = false;
  bool supported = false;
  bool probe_in_flight = false;
  double cached_value = 0.5;
  DWORD min_b = 0;
  DWORD max_b = 0;
  int64_t last_probe_us = 0;
  int64_t last_fail_us = 0;
};

Dxva2Cache g_dxva2_cache;
std::atomic<BrightnessProbeUpdatedCb> g_brightness_probe_cb{nullptr};

void update_dxva2_probe_result(HMONITOR mon,
                               bool supported,
                               DWORD min_b,
                               DWORD max_b,
                               double val) {
  std::lock_guard<std::mutex> lock(g_dxva2_cache.mu);
  const int64_t now_us = g_get_monotonic_time();
  g_dxva2_cache.mon = mon;
  g_dxva2_cache.probed = true;
  g_dxva2_cache.supported = supported;
  g_dxva2_cache.probe_in_flight = false;
  g_dxva2_cache.last_probe_us = now_us;
  if (supported) {
    g_dxva2_cache.min_b = min_b;
    g_dxva2_cache.max_b = max_b;
    g_dxva2_cache.cached_value = val;
  } else {
    g_dxva2_cache.last_fail_us = now_us;
  }
}

bool get_dxva2_brightness(double *out) {
  const Dxva2Api &api = dxva2_api();
  if (!api.loaded)
    return false;

  HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  if (mon == nullptr)
    return false;

  // Avoid repeatedly stalling the UI thread on DDC/CI I2C timeouts for desktop
  // displays that do not support DDC/CI (re-probe after 300s or display change).
  {
    std::lock_guard<std::mutex> lock(g_dxva2_cache.mu);
    const int64_t now_us = g_get_monotonic_time();
    if (g_dxva2_cache.probed && g_dxva2_cache.mon == mon &&
        !g_dxva2_cache.supported &&
        (now_us - g_dxva2_cache.last_fail_us) < 300LL * 1000 * 1000) {
      return false;
    }
  }

  DWORD count = 0;
  if (!api.get_count(mon, &count) || count == 0) {
    update_dxva2_probe_result(mon, false, 0, 0, 0.5);
    return false;
  }

  std::vector<WinomePhysicalMonitor> mons(count);
  if (!api.get_mons(mon, count, mons.data())) {
    update_dxva2_probe_result(mon, false, 0, 0, 0.5);
    return false;
  }

  bool result = false;
  double probed_val = 0.5;
  DWORD got_min = 0, got_max = 0;
  for (DWORD i = 0; i < count; ++i) {
    DWORD min_b = 0, cur_b = 0, max_b = 0;
    if (api.get_bright(mons[i].hPhysicalMonitor, &min_b, &cur_b, &max_b) &&
        max_b > min_b) {
      probed_val = std::clamp(
          static_cast<double>(cur_b - min_b) / static_cast<double>(max_b - min_b),
          0.0, 1.0);
      *out = probed_val;
      got_min = min_b;
      got_max = max_b;
      result = true;
      break;
    }
  }

  api.destroy_mons(count, mons.data());
  update_dxva2_probe_result(mon, result, got_min, got_max, probed_val);
  return result;
}

bool set_dxva2_brightness(double fraction) {
  const Dxva2Api &api = dxva2_api();
  if (!api.loaded)
    return false;

  HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  if (mon == nullptr)
    return false;

  bool have_bounds = false;
  DWORD cached_min = 0, cached_max = 0;
  {
    std::lock_guard<std::mutex> lock(g_dxva2_cache.mu);
    if (g_dxva2_cache.probed && g_dxva2_cache.mon == mon) {
      if (!g_dxva2_cache.supported &&
          (g_get_monotonic_time() - g_dxva2_cache.last_fail_us) <
              300LL * 1000 * 1000) {
        return false;
      }
      if (g_dxva2_cache.supported && g_dxva2_cache.max_b > g_dxva2_cache.min_b) {
        have_bounds = true;
        cached_min = g_dxva2_cache.min_b;
        cached_max = g_dxva2_cache.max_b;
      }
    }
  }

  DWORD count = 0;
  if (!api.get_count(mon, &count) || count == 0)
    return false;

  std::vector<WinomePhysicalMonitor> mons(count);
  if (!api.get_mons(mon, count, mons.data()))
    return false;

  double clamped = std::clamp(fraction, 0.0, 1.0);
  bool result = false;
  for (DWORD i = 0; i < count; ++i) {
    DWORD min_b = cached_min, cur_b = 0, max_b = cached_max;
    bool bounds_ok = have_bounds;
    if (!bounds_ok) {
      bounds_ok = api.get_bright(mons[i].hPhysicalMonitor, &min_b, &cur_b,
                                 &max_b) &&
                  max_b > min_b;
    }
    if (bounds_ok) {
      DWORD val = min_b + static_cast<DWORD>(clamped * (max_b - min_b) + 0.5);
      if (api.set_bright(mons[i].hPhysicalMonitor, val))
        result = true;
    }
  }

  api.destroy_mons(count, mons.data());
  if (result) {
    std::lock_guard<std::mutex> lock(g_dxva2_cache.mu);
    g_dxva2_cache.cached_value = clamped;
  }
  return result;
}

constexpr wchar_t kPersonalizeKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";
constexpr wchar_t kWinomeKey[] = L"Software\\WINOME";
constexpr wchar_t kNightLightKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\CloudStore\\Store\\"
    L"DefaultAccount\\Current\\default$windows.data.bluelightreduction."
    L"bluelightreductionstate\\windows.data.bluelightreduction."
    L"bluelightreductionstate";
constexpr wchar_t kRadioMgmtKey[] =
    L"SYSTEM\\CurrentControlSet\\Control\\RadioManagement";
constexpr wchar_t kRadioStateSubkey[] =
    L"SYSTEM\\CurrentControlSet\\Control\\RadioManagement\\SystemRadioState";

using FnBtFindFirstRadio  = HBLUETOOTH_RADIO_FIND (WINAPI *)(const BLUETOOTH_FIND_RADIO_PARAMS *, HANDLE *);
using FnBtFindNextRadio   = WINBOOL (WINAPI *)(HBLUETOOTH_RADIO_FIND, HANDLE *);
using FnBtFindRadioClose  = WINBOOL (WINAPI *)(HBLUETOOTH_RADIO_FIND);
using FnBtFindFirstDevice = HBLUETOOTH_DEVICE_FIND (WINAPI *)(const BLUETOOTH_DEVICE_SEARCH_PARAMS *, BLUETOOTH_DEVICE_INFO *);
using FnBtFindNextDevice  = WINBOOL (WINAPI *)(HBLUETOOTH_DEVICE_FIND, BLUETOOTH_DEVICE_INFO *);
using FnBtFindDeviceClose = WINBOOL (WINAPI *)(HBLUETOOTH_DEVICE_FIND);
using FnBtEnableDiscovery = WINBOOL (WINAPI *)(HANDLE, WINBOOL);
using FnBtEnableIncoming  = WINBOOL (WINAPI *)(HANDLE, WINBOOL);
using FnBtGetDeviceInfo   = DWORD (WINAPI *)(HANDLE, BLUETOOTH_DEVICE_INFO *);
using FnBtEnumServices    = DWORD (WINAPI *)(HANDLE, BLUETOOTH_DEVICE_INFO *, DWORD *, GUID *);
using FnBtSetServiceState = DWORD (WINAPI *)(HANDLE, const BLUETOOTH_DEVICE_INFO *, const GUID *, DWORD);

struct BthApi {
  bool                loaded = false;
  FnBtFindFirstRadio  find_first_radio = nullptr;
  FnBtFindNextRadio   find_next_radio = nullptr;
  FnBtFindRadioClose  find_radio_close = nullptr;
  FnBtFindFirstDevice find_first_dev = nullptr;
  FnBtFindNextDevice  find_next_dev = nullptr;
  FnBtFindDeviceClose find_dev_close = nullptr;
  FnBtEnableDiscovery enable_discovery = nullptr;
  FnBtEnableIncoming  enable_incoming = nullptr;
  FnBtGetDeviceInfo   get_device_info = nullptr;
  FnBtEnumServices    enum_services = nullptr;
  FnBtSetServiceState set_service_state = nullptr;
};

const BthApi &bth_api() {
  static BthApi api = []() {
    BthApi a;
    HMODULE mod = LoadLibraryW(L"BluetoothApis.dll");
    if (mod == nullptr)
      mod = LoadLibraryW(L"bthprops.cpl");
    if (mod == nullptr)
      return a;

    a.find_first_radio  = load_fn<FnBtFindFirstRadio>(mod, "BluetoothFindFirstRadio");
    a.find_next_radio   = load_fn<FnBtFindNextRadio>(mod, "BluetoothFindNextRadio");
    a.find_radio_close  = load_fn<FnBtFindRadioClose>(mod, "BluetoothFindRadioClose");
    a.find_first_dev    = load_fn<FnBtFindFirstDevice>(mod, "BluetoothFindFirstDevice");
    a.find_next_dev     = load_fn<FnBtFindNextDevice>(mod, "BluetoothFindNextDevice");
    a.find_dev_close    = load_fn<FnBtFindDeviceClose>(mod, "BluetoothFindDeviceClose");
    a.enable_discovery  = load_fn<FnBtEnableDiscovery>(mod, "BluetoothEnableDiscovery");
    a.enable_incoming   = load_fn<FnBtEnableIncoming>(mod, "BluetoothEnableIncomingConnections");
    a.get_device_info   = load_fn<FnBtGetDeviceInfo>(mod, "BluetoothGetDeviceInfo");
    a.enum_services     = load_fn<FnBtEnumServices>(mod, "BluetoothEnumerateInstalledServices");
    a.set_service_state = load_fn<FnBtSetServiceState>(mod, "BluetoothSetServiceState");
    a.loaded = a.find_first_radio && a.find_radio_close &&
               a.find_first_dev && a.find_next_dev && a.find_dev_close &&
               a.enable_discovery && a.enable_incoming;
    return a;
  }();
  return api;
}

bool read_dword_value(HKEY root, const wchar_t *subkey, const wchar_t *value_name, DWORD *out) {
  DWORD val = 0;
  DWORD size = sizeof(val);
  if (RegGetValueW(root, subkey, value_name, RRF_RT_REG_DWORD, nullptr,
                   &val, &size) != ERROR_SUCCESS)
    return false;
  *out = val;
  return true;
}

bool write_dword_value(HKEY root, const wchar_t *subkey, const wchar_t *value_name, DWORD val) {
  HKEY key = nullptr;
  if (RegCreateKeyExW(root, subkey, 0, nullptr, 0, KEY_SET_VALUE, nullptr,
                      &key, nullptr) != ERROR_SUCCESS)
    return false;
  LSTATUS st = RegSetValueExW(key, value_name, 0, REG_DWORD,
                              reinterpret_cast<const BYTE *>(&val), sizeof(val));
  RegCloseKey(key);
  return st == ERROR_SUCCESS;
}

bool reg_key_exists(HKEY root, const wchar_t *subkey) {
  HKEY key = nullptr;
  if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &key) == ERROR_SUCCESS) {
    RegCloseKey(key);
    return true;
  }
  return false;
}

void wide_to_utf8(const wchar_t *src, char *dst, int dst_size) {
  if (dst == nullptr || dst_size <= 0)
    return;
  dst[0] = '\0';
  if (src == nullptr || src[0] == L'\0')
    return;
  WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, dst_size, nullptr, nullptr);
}

bool s_brightness_ever_available = false;

void update_brightness_capability(bool ok, const char* fail_detail) {
  if (ok) {
    s_brightness_ever_available = true;
    capability_set(SubsystemId::Brightness, CapabilityState::Active);
    return;
  }
  if (!s_brightness_ever_available) {
    capability_set(SubsystemId::Brightness, CapabilityState::Active,
                   "No controllable display brightness hardware (desktop/no DDC/CI)");
  } else {
    capability_set(SubsystemId::Brightness, CapabilityState::Degraded,
                   fail_detail != nullptr ? fail_detail : "Display brightness failure");
  }
}

void notify_brightness_updated_async() {
  if (g_brightness_probe_cb.load(std::memory_order_acquire) != nullptr) {
    g_main_context_invoke(
        nullptr,
        +[](gpointer) -> gboolean {
          if (auto cb = g_brightness_probe_cb.load(std::memory_order_acquire))
            cb();
          return G_SOURCE_REMOVE;
        },
        nullptr);
  }
}

} // namespace

bool has_brightness_control() {
  double value = 0.0;
  const bool ok = get_lcd_brightness(&value) ||
                  get_wmi_brightness(&value) ||
                  get_dxva2_brightness(&value);
  update_brightness_capability(ok, "Display brightness unavailable");
  return ok;
}

bool get_brightness(double* out) {
  double value = s_cached_brightness;
  if (get_lcd_brightness(&value) ||
      get_wmi_brightness(&value) ||
      get_dxva2_brightness(&value)) {
    s_cached_brightness = value;
    update_brightness_capability(true, nullptr);
    if (out != nullptr)
      *out = value;
    return true;
  }
  update_brightness_capability(false, "Display brightness read failed");
  return false;
}

struct BrightnessWorkerState {
  std::mutex mu;
  std::condition_variable cv;
  std::thread worker;
  bool running = false;
  bool stop = false;
  bool has_pending = false;
  bool has_probe = false;
  double pending_value = 0.5;
};

BrightnessWorkerState g_bright_worker;

void brightness_worker_loop() {
  for (;;) {
    bool do_probe = false;
    bool do_write = false;
    double target = 0.5;
    {
      std::unique_lock<std::mutex> lock(g_bright_worker.mu);
      g_bright_worker.cv.wait(lock, [] {
        return g_bright_worker.stop || g_bright_worker.has_pending ||
               g_bright_worker.has_probe;
      });
      if (g_bright_worker.stop)
        break;
      do_probe = g_bright_worker.has_probe;
      g_bright_worker.has_probe = false;
      do_write = g_bright_worker.has_pending;
      target = g_bright_worker.pending_value;
      g_bright_worker.has_pending = false;
    }
    if (do_probe) {
      bool prev_supported = false;
      {
        std::lock_guard<std::mutex> lock(g_wmi_cache.mu);
        prev_supported = g_wmi_cache.probed && g_wmi_cache.supported;
      }
      if (!prev_supported) {
        std::lock_guard<std::mutex> lock(g_dxva2_cache.mu);
        prev_supported = g_dxva2_cache.probed && g_dxva2_cache.supported;
      }
      double probed_val = 0.5;
      bool ok = get_wmi_brightness(&probed_val);
      if (!ok)
        ok = get_dxva2_brightness(&probed_val);
      {
        std::lock_guard<std::mutex> lock(g_dxva2_cache.mu);
        g_dxva2_cache.probe_in_flight = false;
      }
      if (ok)
        s_cached_brightness = probed_val;
      update_brightness_capability(ok, "Display brightness unavailable");
      if (ok || prev_supported != ok)
        notify_brightness_updated_async();
    }
    if (do_write)
      set_brightness(target);
  }
}

void set_brightness_probe_updated_cb(BrightnessProbeUpdatedCb cb) {
  g_brightness_probe_cb.store(cb, std::memory_order_release);
}

bool get_brightness_nonblocking(double* out) {
  double value = 0.5;
  if (get_lcd_brightness(&value)) {
    s_cached_brightness = value;
    update_brightness_capability(true, nullptr);
    ensure_wmi_brightness_watcher_started();
    if (out != nullptr)
      *out = value;
    return true;
  }

  // Fast path: WMI hardware backlight (internal laptop panels). Once probed
  // and supported, WmiMonitorBrightnessEvent keeps cached_value up to date.
  {
    std::lock_guard<std::mutex> lk(g_wmi_cache.mu);
    if (g_wmi_cache.probed && g_wmi_cache.supported) {
      if (out != nullptr)
        *out = g_wmi_cache.cached_value;
      return true;
    }
  }

  HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  bool need_probe = false;
  bool have_cached = false;
  double cached_val = 0.5;
  if (mon != nullptr) {
    bool wmi_unprobed = false;
    {
      std::lock_guard<std::mutex> lk(g_wmi_cache.mu);
      const int64_t now_us = g_get_monotonic_time();
      wmi_unprobed = !g_wmi_cache.probed ||
                     (!g_wmi_cache.supported &&
                      (now_us - g_wmi_cache.last_fail_us) >=
                          300LL * 1000 * 1000);
    }
    std::lock_guard<std::mutex> lock(g_dxva2_cache.mu);
    const bool same_mon = (g_dxva2_cache.mon == mon);
    const int64_t age_us =
        (g_dxva2_cache.last_probe_us > 0)
            ? (g_get_monotonic_time() - g_dxva2_cache.last_probe_us)
            : INT64_MAX;
    need_probe = (!g_dxva2_cache.probe_in_flight && wmi_unprobed) ||
                 dxva2_cache_needs_probe(
                     g_dxva2_cache.probed, g_dxva2_cache.supported, same_mon,
                     age_us, g_dxva2_cache.probe_in_flight);
    if (need_probe)
      g_dxva2_cache.probe_in_flight = true;
    have_cached = g_dxva2_cache.probed && same_mon && g_dxva2_cache.supported;
    cached_val = g_dxva2_cache.cached_value;
  } else {
    update_brightness_capability(false, "Display brightness unavailable");
  }

  if (need_probe) {
    {
      std::lock_guard<std::mutex> lock(g_bright_worker.mu);
      g_bright_worker.has_probe = true;
      if (!g_bright_worker.running) {
        g_bright_worker.stop = false;
        g_bright_worker.running = true;
        g_bright_worker.worker = std::thread(brightness_worker_loop);
      }
    }
    g_bright_worker.cv.notify_one();
  }

  if (have_cached) {
    if (out != nullptr)
      *out = cached_val;
    return true;
  }
  return false;
}

void stop_brightness_worker() {
  stop_wmi_brightness_watcher();
  std::thread to_join;
  {
    std::lock_guard<std::mutex> lock(g_bright_worker.mu);
    if (!g_bright_worker.running)
      return;
    g_bright_worker.stop = true;
    g_bright_worker.has_pending = false;
    g_bright_worker.has_probe = false;
    g_bright_worker.running = false;
    to_join = std::move(g_bright_worker.worker);
  }
  g_bright_worker.cv.notify_all();
  if (to_join.joinable())
    to_join.join();
}

void set_brightness_async(double fraction) {
  const double clamped = std::clamp(fraction, 0.0, 1.0);
  s_cached_brightness = clamped;
  {
    std::lock_guard<std::mutex> lk(g_wmi_cache.mu);
    if (g_wmi_cache.probed && g_wmi_cache.supported)
      g_wmi_cache.cached_value = clamped;
  }
  {
    std::lock_guard<std::mutex> lock(g_bright_worker.mu);
    g_bright_worker.pending_value = clamped;
    g_bright_worker.has_pending = true;
    if (!g_bright_worker.running) {
      g_bright_worker.stop = false;
      g_bright_worker.running = true;
      g_bright_worker.worker = std::thread(brightness_worker_loop);
    }
  }
  g_bright_worker.cv.notify_one();
}

void invalidate_brightness_cache() {
  {
    std::lock_guard<std::mutex> lk(g_wmi_cache.mu);
    g_wmi_cache.probed = false;
    g_wmi_cache.supported = false;
    g_wmi_cache.last_probe_us = 0;
    g_wmi_cache.last_fail_us = 0;
  }
  std::lock_guard<std::mutex> lock(g_dxva2_cache.mu);
  g_dxva2_cache.probed = false;
  g_dxva2_cache.supported = false;
  g_dxva2_cache.mon = nullptr;
  g_dxva2_cache.last_probe_us = 0;
  g_dxva2_cache.last_fail_us = 0;
}

bool set_brightness(double fraction) {
  double clamped = std::clamp(fraction, 0.0, 1.0);
  s_cached_brightness = clamped;
  bool ok = set_lcd_brightness(clamped) ||
            set_wmi_brightness(clamped) ||
            set_dxva2_brightness(clamped);
  update_brightness_capability(ok, "Display brightness write failed");
  return ok;
}

bool get_theme_modes(bool* apps_dark, bool* system_dark) {
  DWORD apps_val = 1;
  DWORD apps_size = sizeof(apps_val);
  const bool have_apps =
      RegGetValueW(HKEY_CURRENT_USER, kPersonalizeKey, L"AppsUseLightTheme",
                   RRF_RT_REG_DWORD, nullptr, &apps_val,
                   &apps_size) == ERROR_SUCCESS;

  DWORD sys_val = apps_val;
  DWORD sys_size = sizeof(sys_val);
  const bool have_sys =
      RegGetValueW(HKEY_CURRENT_USER, kPersonalizeKey, L"SystemUsesLightTheme",
                   RRF_RT_REG_DWORD, nullptr, &sys_val,
                   &sys_size) == ERROR_SUCCESS;

  if (!have_apps && !have_sys)
    return false;
  if (apps_dark != nullptr)
    *apps_dark = have_apps ? (apps_val == 0) : (sys_val == 0);
  if (system_dark != nullptr)
    *system_dark = have_sys ? (sys_val == 0) : (apps_val == 0);
  return true;
}

bool set_single_personalize_theme_flag(const wchar_t* value_name, bool dark) {
  const DWORD desired = dark ? 0u : 1u;
  DWORD current = desired;
  DWORD size = sizeof(current);
  if (RegGetValueW(HKEY_CURRENT_USER, kPersonalizeKey, value_name,
                   RRF_RT_REG_DWORD, nullptr, &current,
                   &size) == ERROR_SUCCESS &&
      current == desired) {
    return true;
  }

  HKEY key = nullptr;
  LSTATUS status = RegCreateKeyExW(HKEY_CURRENT_USER, kPersonalizeKey, 0,
                                   nullptr, 0, KEY_SET_VALUE, nullptr, &key,
                                   nullptr);
  if (status != ERROR_SUCCESS)
    return false;

  const bool ok = RegSetValueExW(
      key, value_name, 0, REG_DWORD,
      reinterpret_cast<const BYTE*>(&desired), sizeof(desired)) == ERROR_SUCCESS;
  RegCloseKey(key);

  if (ok) {
    SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                       reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));
  }
  return ok;
}

bool set_app_dark_mode(bool dark) {
  return set_single_personalize_theme_flag(L"AppsUseLightTheme", dark);
}

bool set_system_dark_mode(bool dark) {
  return set_single_personalize_theme_flag(L"SystemUsesLightTheme", dark);
}

bool get_dark_mode(bool* out) {
  if (out == nullptr)
    return false;
  bool apps_dark = false;
  bool sys_dark = false;
  if (!get_theme_modes(&apps_dark, &sys_dark))
    return false;
  *out = apps_dark;
  return true;
}

bool set_dark_mode(bool dark) {
  bool cur_apps = !dark;
  bool cur_sys = !dark;
  if (get_theme_modes(&cur_apps, &cur_sys) &&
      cur_apps == dark && cur_sys == dark) {
    return true;
  }

  HKEY key = nullptr;
  LSTATUS status = RegCreateKeyExW(HKEY_CURRENT_USER, kPersonalizeKey, 0,
                                   nullptr, 0, KEY_SET_VALUE, nullptr, &key,
                                   nullptr);
  if (status != ERROR_SUCCESS)
    return false;

  DWORD val = dark ? 0 : 1;
  bool ok_apps = RegSetValueExW(
      key, L"AppsUseLightTheme", 0, REG_DWORD,
      reinterpret_cast<const BYTE *>(&val), sizeof(val)) == ERROR_SUCCESS;
  bool ok_sys = RegSetValueExW(
      key, L"SystemUsesLightTheme", 0, REG_DWORD,
      reinterpret_cast<const BYTE *>(&val), sizeof(val)) == ERROR_SUCCESS;
  RegCloseKey(key);

  if (ok_apps || ok_sys) {
    SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                       reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));
    return true;
  }
  return false;
}

namespace {

bool reg_key_exists_hklm(const wchar_t* subkey) {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkey, 0,
                    KEY_READ | KEY_WOW64_64KEY, &key) == ERROR_SUCCESS) {
    RegCloseKey(key);
    return true;
  }
  return false;
}

bool is_fast_startup_enabled() {
  DWORD val = 1;
  DWORD sz = sizeof(val);
  if (RegGetValueW(
          HKEY_LOCAL_MACHINE,
          L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Power",
          L"HiberbootEnabled", RRF_RT_REG_DWORD, nullptr, &val,
          &sz) == ERROR_SUCCESS) {
    return val != 0;
  }
  return false;
}

bool is_arso_enabled() {
  DWORD disabled = 0;
  DWORD sz = sizeof(disabled);
  if (RegGetValueW(
          HKEY_LOCAL_MACHINE,
          L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System",
          L"DisableAutomaticRestartSignOn", RRF_RT_REG_DWORD, nullptr,
          &disabled, &sz) == ERROR_SUCCESS &&
      disabled != 0) {
    return false;
  }
  return true;
}

void execute_shutdown_or_restart(bool is_restart,
                                 bool install_updates,
                                 bool force) {
  enable_privilege(L"SeShutdownPrivilege");

  const bool hybrid = !is_restart && is_fast_startup_enabled();
  const bool arso = is_arso_enabled();
  const DWORD flags = build_initiate_shutdown_flags(
      is_restart, hybrid, arso, install_updates, force);
  const DWORD reason = SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER |
                       SHTDN_REASON_FLAG_PLANNED;

  using InitiateShutdownWFn = DWORD(WINAPI*)(LPWSTR, LPWSTR, DWORD, DWORD, DWORD);
  HMODULE advapi = GetModuleHandleW(L"advapi32.dll");
  if (advapi == nullptr)
    advapi = LoadLibraryW(L"advapi32.dll");
  if (advapi != nullptr) {
    auto fn = reinterpret_cast<InitiateShutdownWFn>(
        reinterpret_cast<void*>(GetProcAddress(advapi, "InitiateShutdownW")));
    if (fn != nullptr) {
      const DWORD rc = fn(nullptr, nullptr, 0, flags, reason);
      if (rc == ERROR_SUCCESS)
        return;
    }
  }

  // Fallback when InitiateShutdownW is unavailable or fails.
  constexpr UINT kEwxRestartApps = 0x00000040u;
  constexpr UINT kEwxHybridShutdown = 0x00400000u;
  UINT ewx = is_restart ? EWX_REBOOT : EWX_POWEROFF;
  if (arso)
    ewx |= kEwxRestartApps;
  if (hybrid)
    ewx |= kEwxHybridShutdown;
  if (force)
    ewx |= EWX_FORCE;
  ExitWindowsEx(ewx, reason);
}

}  // namespace

bool has_pending_windows_updates() {
  return reg_key_exists_hklm(
             L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\WindowsUpdate\\"
             L"Auto Update\\RebootRequired") ||
         reg_key_exists_hklm(
             L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\"
             L"Component Based Servicing\\RebootPending");
}

bool is_hibernate_allowed() {
  return IsPwrHibernateAllowed() != FALSE;
}

void lock_screen() {
  LockWorkStation();
}

void log_out() {
  ExitWindowsEx(EWX_LOGOFF, SHTDN_REASON_MAJOR_OTHER);
}

void suspend_system() {
  // SetSuspendState requires SeShutdownPrivilege.
  enable_privilege(L"SeShutdownPrivilege");
  SetSuspendState(FALSE, FALSE, FALSE);
}

void hibernate_system() {
  enable_privilege(L"SeShutdownPrivilege");
  SetSuspendState(TRUE, FALSE, FALSE);
}

void shutdown_system_ex(bool install_updates, bool force) {
  execute_shutdown_or_restart(false, install_updates, force);
}

void shutdown_system() {
  shutdown_system_ex(false, false);
}

void restart_system_ex(bool install_updates, bool force) {
  execute_shutdown_or_restart(true, install_updates, force);
}

void restart_system() {
  restart_system_ex(false, false);
}

const char* get_system_language() {
  LANGID lang = GetUserDefaultUILanguage();
  WORD primary = PRIMARYLANGID(lang);

  // Simplified/Traditional Chinese -> zh; everything else -> en for now.
  if (primary == LANG_CHINESE)
    return "zh";
  return "en";
}

bool get_bluetooth_status(bool* present, bool* enabled,
                          char* connected_name, int name_size) {
  if (present != nullptr)
    *present = false;
  if (enabled != nullptr)
    *enabled = false;
  if (connected_name != nullptr && name_size > 0)
    connected_name[0] = '\0';

  const BthApi &api = bth_api();
  if (!api.loaded)
    return false;

  // For lightweight top-bar status polls (connected_name == nullptr), serve a
  // cached radio status and refresh BluetoothFindFirstRadio() asynchronously on
  // a worker thread so PnP/BT driver IOCTLs (5-30ms+) never stall the GTK UI
  // thread during Overview animations.
  if (connected_name == nullptr) {
    struct RadioStatusCache {
      std::mutex mu;
      bool valid = false;
      bool present = false;
      bool enabled = false;
      ULONGLONG updated_ms = 0;
      std::atomic<bool> in_flight{false};
    };
    static auto* s_radio_cache = new RadioStatusCache();
    const ULONGLONG now_ms = GetTickCount64();
    bool has_cached = false;
    bool c_pres = false;
    bool c_en = false;
    bool stale = true;
    {
      std::lock_guard<std::mutex> lk(s_radio_cache->mu);
      has_cached = s_radio_cache->valid;
      c_pres = s_radio_cache->present;
      c_en = s_radio_cache->enabled;
      stale = (!has_cached || (now_ms - s_radio_cache->updated_ms) >= 8000);
    }
    if (stale && !s_radio_cache->in_flight.exchange(true, std::memory_order_acq_rel)) {
      std::thread([]() {
        bool p = false;
        bool e = false;
        char dummy[2] = {};
        const bool ok = get_bluetooth_status(&p, &e, dummy, 1);
        {
          std::lock_guard<std::mutex> lk(s_radio_cache->mu);
          s_radio_cache->valid = ok;
          s_radio_cache->present = p;
          s_radio_cache->enabled = e;
          s_radio_cache->updated_ms = GetTickCount64();
        }
        s_radio_cache->in_flight.store(false, std::memory_order_release);
      }).detach();
    }
    if (has_cached) {
      if (present != nullptr)
        *present = c_pres;
      if (enabled != nullptr)
        *enabled = c_en;
      return true;
    }
    return false;
  }

  BLUETOOTH_FIND_RADIO_PARAMS rfp{};
  rfp.dwSize = sizeof(rfp);
  HANDLE radio = nullptr;
  HBLUETOOTH_RADIO_FIND rfind = api.find_first_radio(&rfp, &radio);
  if (rfind != nullptr) {
    if (present != nullptr)
      *present = true;
    if (enabled != nullptr)
      *enabled = true;

    if (connected_name != nullptr && name_size > 1 && radio != nullptr) {
      BLUETOOTH_DEVICE_SEARCH_PARAMS sp{};
      sp.dwSize = sizeof(sp);
      sp.fReturnAuthenticated = TRUE;
      sp.fReturnRemembered = TRUE;
      sp.fReturnConnected = TRUE;
      sp.fReturnUnknown = FALSE;
      sp.fIssueInquiry = FALSE;
      sp.cTimeoutMultiplier = 0;
      sp.hRadio = radio;

      BLUETOOTH_DEVICE_INFO dev{};
      dev.dwSize = sizeof(dev);
      HBLUETOOTH_DEVICE_FIND dfind = api.find_first_dev(&sp, &dev);
      if (dfind != nullptr) {
        do {
          if (dev.fConnected != 0 && dev.szName[0] != L'\0') {
            wide_to_utf8(dev.szName, connected_name, name_size);
            break;
          }
          dev.dwSize = sizeof(dev);
        } while (api.find_next_dev(dfind, &dev));
        api.find_dev_close(dfind);
      }
    }

    if (radio != nullptr)
      CloseHandle(radio);
    api.find_radio_close(rfind);
    return true;
  }

  // No powered radio handle: never block the UI thread for up to 3s on
  // WinRT Radio::GetRadiosAsync. Serve the cached WinRT probe result and
  // refresh it asynchronously when stale.
  struct WinRtBtCache {
    std::mutex mu;
    bool has_result = false;
    bool present = false;
    bool enabled = false;
    int64_t updated_us = 0;
    std::atomic<bool> in_flight{false};
  };
  static auto* s_bt_cache_ptr = new std::shared_ptr<WinRtBtCache>(
      std::make_shared<WinRtBtCache>());
  auto cache = *s_bt_cache_ptr;

  bool cached_valid = false;
  bool cached_present = false;
  bool cached_enabled = false;
  bool need_refresh = false;
  const int64_t now_us = g_get_monotonic_time();
  {
    std::lock_guard<std::mutex> lock(cache->mu);
    cached_valid = cache->has_result;
    cached_present = cache->present;
    cached_enabled = cache->enabled;
    if (!cache->has_result ||
        (now_us - cache->updated_us) >= 10LL * 1000 * 1000) {
      need_refresh = true;
    }
  }
  if (need_refresh) {
    bool expected = false;
    if (cache->in_flight.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel)) {
      std::thread([cache] {
        bool wp = false, we = false;
        const bool ok = winrt_get_bluetooth_radio(&wp, &we);
        {
          std::lock_guard<std::mutex> lock(cache->mu);
          if (ok) {
            cache->has_result = true;
            cache->present = wp;
            cache->enabled = we;
          }
          cache->updated_us = g_get_monotonic_time();
        }
        cache->in_flight.store(false, std::memory_order_release);
      }).detach();
    }
  }
  if (cached_valid && cached_present) {
    if (present != nullptr)
      *present = true;
    if (enabled != nullptr)
      *enabled = cached_enabled;
    return true;
  }

  // Fallback: check if Bluetooth hardware/devices exist in registry.
  if (reg_key_exists(HKEY_LOCAL_MACHINE,
                     L"SYSTEM\\CurrentControlSet\\Services\\BTHPORT\\Parameters\\Devices") ||
      reg_key_exists(HKEY_LOCAL_MACHINE,
                     L"SYSTEM\\CurrentControlSet\\Services\\BTHPORT\\Parameters\\Radio Support")) {
    if (present != nullptr)
      *present = true;
    if (enabled != nullptr)
      *enabled = false;
    return true;
  }

  return false;
}

bool set_bluetooth_enabled(bool enabled) {
  if (winrt_set_bluetooth_radio(enabled))
    return true;

  const BthApi &api = bth_api();
  if (!api.loaded)
    return false;

  BLUETOOTH_FIND_RADIO_PARAMS rfp{};
  rfp.dwSize = sizeof(rfp);
  HANDLE radio = nullptr;
  HBLUETOOTH_RADIO_FIND rfind = api.find_first_radio(&rfp, &radio);
  if (rfind != nullptr) {
    if (radio != nullptr) {
      api.enable_incoming(radio, enabled ? TRUE : FALSE);
      api.enable_discovery(radio, enabled ? TRUE : FALSE);
      CloseHandle(radio);
    }
    api.find_radio_close(rfind);
    if (!enabled) {
      ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr,
                    SW_SHOWNORMAL);
    }
    return true;
  }

  if (enabled) {
    ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr,
                  SW_SHOWNORMAL);
    return true;
  }
  return false;
}

void sort_bluetooth_devices(BluetoothDevice* devs, int count) {
  if (devs == nullptr || count <= 1)
    return;
  std::sort(devs, devs + count,
            [](const BluetoothDevice& a, const BluetoothDevice& b) {
              if (a.connected != b.connected)
                return a.connected;
              if (a.paired != b.paired)
                return a.paired;
              return _stricmp(a.name, b.name) < 0;
            });
}

int get_bluetooth_devices_ex(BluetoothDevice* out, int max_count,
                             bool issue_inquiry) {
  if (out == nullptr || max_count <= 0)
    return 0;

  const BthApi &api = bth_api();
  if (!api.loaded)
    return 0;

  BLUETOOTH_FIND_RADIO_PARAMS rfp{};
  rfp.dwSize = sizeof(rfp);
  HANDLE radio = nullptr;
  HBLUETOOTH_RADIO_FIND rfind = api.find_first_radio(&rfp, &radio);
  if (rfind == nullptr)
    return 0;

  int count = 0;
  if (radio != nullptr) {
    BLUETOOTH_DEVICE_SEARCH_PARAMS sp{};
    sp.dwSize = sizeof(sp);
    sp.fReturnAuthenticated = TRUE;
    // Do NOT return unauthenticated "remembered" inquiry cache entries as paired
    // devices; bonded devices always report fAuthenticated (or fConnected).
    sp.fReturnRemembered = FALSE;
    sp.fReturnConnected = TRUE;
    sp.fReturnUnknown = issue_inquiry ? TRUE : FALSE;
    sp.fIssueInquiry = issue_inquiry ? TRUE : FALSE;
    sp.cTimeoutMultiplier = issue_inquiry ? 2 : 0;
    sp.hRadio = radio;

    BLUETOOTH_DEVICE_INFO dev{};
    dev.dwSize = sizeof(dev);
    HBLUETOOTH_DEVICE_FIND dfind = api.find_first_dev(&sp, &dev);
    if (dfind != nullptr) {
      do {
        if (dev.szName[0] != L'\0') {
          const uint64_t addr = static_cast<uint64_t>(dev.Address.ullLong);
          const bool is_connected = (dev.fConnected != 0);
          const bool is_paired = is_bluetooth_device_paired(
              dev.fAuthenticated != 0, dev.fRemembered != 0, is_connected);
          int existing = -1;
          if (addr != 0) {
            for (int i = 0; i < count; ++i) {
              if (out[i].address == addr) {
                existing = i;
                break;
              }
            }
          }
          if (existing >= 0) {
            // Merge flags so an unpaired inquiry hit can never downgrade a paired
            // or connected entry for the same MAC address.
            out[existing].connected = out[existing].connected || is_connected;
            out[existing].paired = out[existing].paired || is_paired;
          } else if (count < max_count) {
            BluetoothDevice &dst = out[count];
            wide_to_utf8(dev.szName, dst.name, static_cast<int>(sizeof(dst.name)));
            dst.address = addr;
            dst.connected = is_connected;
            dst.paired = is_paired;
            ++count;
          }
        }
        dev.dwSize = sizeof(dev);
      } while (api.find_next_dev(dfind, &dev));
      api.find_dev_close(dfind);
    }
    CloseHandle(radio);
  }
  api.find_radio_close(rfind);
  sort_bluetooth_devices(out, count);
  return count;
}

int get_bluetooth_devices(BluetoothDevice* out, int max_count) {
  return get_bluetooth_devices_ex(out, max_count, false);
}

namespace {

// mingw-w64's devicetopology.h spells IPart::GetTopologyObject as GetTopologyObjects;
// dispatch via overload resolution so both Windows SDK and mingw-w64 compile cleanly.
template <typename PartT>
auto get_part_topology_object(PartT* part, IDeviceTopology** out, int)
    -> decltype(part->GetTopologyObject(out)) {
  return part->GetTopologyObject(out);
}

template <typename PartT>
auto get_part_topology_object(PartT* part, IDeviceTopology** out, long)
    -> decltype(part->GetTopologyObjects(out)) {
  return part->GetTopologyObjects(out);
}

// Sends KSPROPSETID_BtAudio (KSPROPERTY_ONESHOT_RECONNECT / DISCONNECT) to
// every Core Audio Bluetooth endpoint whose PnP instance ID or topology filter
// ID contains the 12-hex MAC address @mac_hex_w. Returns true if at least one
// Bluetooth audio filter accepted the request.
bool trigger_bt_audio_oneshot(const wchar_t* mac_hex_w, bool connect) {
  if (mac_hex_w == nullptr || mac_hex_w[0] == L'\0')
    return false;

  const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const bool need_uninit = (hr_co == S_OK || hr_co == S_FALSE);

  bool triggered = false;
  IMMDeviceEnumerator* enumerator = nullptr;
  if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                 CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                 reinterpret_cast<void**>(&enumerator))) &&
      enumerator != nullptr) {
    IMMDeviceCollection* coll = nullptr;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(
            eAll, DEVICE_STATE_ACTIVE | DEVICE_STATE_UNPLUGGED, &coll)) &&
        coll != nullptr) {
      UINT total = 0;
      if (SUCCEEDED(coll->GetCount(&total))) {
        for (UINT i = 0; i < total; ++i) {
          IMMDevice* ep = nullptr;
          if (FAILED(coll->Item(i, &ep)) || ep == nullptr)
            continue;

          bool mac_matched = false;
          IPropertyStore* store = nullptr;
          if (SUCCEEDED(ep->OpenPropertyStore(STGM_READ, &store)) &&
              store != nullptr) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(store->GetValue(kPkeyDeviceInstanceId, &pv)) &&
                pv.vt == VT_LPWSTR && pv.pwszVal != nullptr) {
              mac_matched = contains_ascii_icase(pv.pwszVal, mac_hex_w);
            }
            PropVariantClear(&pv);
            store->Release();
          }

          IDeviceTopology* topo = nullptr;
          if (SUCCEEDED(ep->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL,
                                     nullptr, reinterpret_cast<void**>(&topo))) &&
              topo != nullptr) {
            IConnector* conn = nullptr;
            if (SUCCEEDED(topo->GetConnector(0, &conn)) && conn != nullptr) {
              IConnector* peer = nullptr;
              if (SUCCEEDED(conn->GetConnectedTo(&peer)) && peer != nullptr) {
                IPart* part = nullptr;
                if (SUCCEEDED(peer->QueryInterface(
                        __uuidof(IPart), reinterpret_cast<void**>(&part))) &&
                    part != nullptr) {
                  IDeviceTopology* hw_topo = nullptr;
                  if (SUCCEEDED(get_part_topology_object(part, &hw_topo, 0)) &&
                      hw_topo != nullptr) {
                    LPWSTR hw_id = nullptr;
                    if (SUCCEEDED(hw_topo->GetDeviceId(&hw_id)) &&
                        hw_id != nullptr) {
                      if (!mac_matched)
                        mac_matched = contains_ascii_icase(hw_id, mac_hex_w);
                      if (mac_matched) {
                        IMMDevice* hw_dev = nullptr;
                        if (SUCCEEDED(enumerator->GetDevice(hw_id, &hw_dev)) &&
                            hw_dev != nullptr) {
                          IKsControl* ks = nullptr;
                          if (SUCCEEDED(hw_dev->Activate(
                                  __uuidof(IKsControl), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(&ks))) &&
                              ks != nullptr) {
                            KSPROPERTY prop{};
                            prop.Set = kKsPropSetIdBtAudio;
                            prop.Id = connect ? kKsPropBtAudioOneshotReconnect
                                              : kKsPropBtAudioOneshotDisconnect;
                            prop.Flags = KSPROPERTY_TYPE_GET;
                            ULONG returned = 0;
                            if (SUCCEEDED(ks->KsProperty(&prop, sizeof(prop),
                                                         nullptr, 0,
                                                         &returned))) {
                              triggered = true;
                            }
                            ks->Release();
                          }
                          hw_dev->Release();
                        }
                      }
                      CoTaskMemFree(hw_id);
                    }
                    hw_topo->Release();
                  }
                  part->Release();
                }
                peer->Release();
              }
              conn->Release();
            }
            topo->Release();
          }
          ep->Release();
        }
      }
      coll->Release();
    }
    enumerator->Release();
  }

  if (need_uninit)
    CoUninitialize();
  return triggered;
}

}  // namespace

bool set_bluetooth_device_connected(uint64_t address, bool connect) {
  if (address == 0)
    return false;

  char mac_hex[16] = {};
  format_bluetooth_address(address, mac_hex, static_cast<int>(sizeof(mac_hex)),
                           /*with_colons=*/false);
  const std::wstring mac_hex_w = utf8_to_wide_local(mac_hex);

  // 1. Native Bluetooth Audio driver path (A2DP / HFP headsets & speakers).
  //    Identical to Windows 11's Quick Settings Connect/Disconnect action.
  const bool audio_ok = trigger_bt_audio_oneshot(mac_hex_w.c_str(), connect);

  const BthApi& api = bth_api();
  if (!api.loaded)
    return audio_ok;

  BLUETOOTH_FIND_RADIO_PARAMS rfp{};
  rfp.dwSize = sizeof(rfp);
  HANDLE radio = nullptr;
  HBLUETOOTH_RADIO_FIND rfind = api.find_first_radio(&rfp, &radio);
  if (rfind == nullptr)
    return audio_ok;

  bool radio_ok = false;
  do {
    if (radio != nullptr) {
      if (!connect) {
        // Drop the Classic Bluetooth baseband ACL link directly via IOCTL.
        ULONGLONG bth_addr = static_cast<ULONGLONG>(address);
        DWORD bytes = 0;
        if (DeviceIoControl(radio, kIoctlBthDisconnectDevice, &bth_addr,
                            sizeof(bth_addr), nullptr, 0, &bytes, nullptr)) {
          radio_ok = true;
        }
      } else if (!audio_ok && api.set_service_state != nullptr) {
        // Non-audio Classic BT fallback: re-enable installed service bindings
        // (e.g. HID / SPP / HFP / A2DP) to wake/bind the paired device.
        BLUETOOTH_DEVICE_INFO info{};
        info.dwSize = sizeof(info);
        info.Address.ullLong = static_cast<ULONGLONG>(address);
        if (api.get_device_info != nullptr)
          (void)api.get_device_info(radio, &info);

        std::vector<GUID> services;
        if (api.enum_services != nullptr) {
          DWORD svc_count = 0;
          DWORD rc = api.enum_services(radio, &info, &svc_count, nullptr);
          if ((rc == ERROR_MORE_DATA || rc == ERROR_SUCCESS) &&
              svc_count > 0 && svc_count <= 32) {
            services.resize(svc_count);
            if (api.enum_services(radio, &info, &svc_count, services.data()) ==
                ERROR_SUCCESS) {
              services.resize(svc_count);
            } else {
              services.clear();
            }
          }
        }
        if (services.empty()) {
          // Standard fallback profiles: AudioSink, Handsfree, HID.
          services.push_back({0x0000110B, 0x0000, 0x1000,
                              {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}});
          services.push_back({0x0000111E, 0x0000, 0x1000,
                              {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}});
          services.push_back({0x00001124, 0x0000, 0x1000,
                              {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}});
        }
        for (const GUID& g : services) {
          if (api.set_service_state(radio, &info, &g,
                                    BLUETOOTH_SERVICE_ENABLE) == ERROR_SUCCESS) {
            radio_ok = true;
          }
        }
      }
      CloseHandle(radio);
      radio = nullptr;
    }
  } while (api.find_next_radio != nullptr &&
           api.find_next_radio(rfind, &radio));
  api.find_radio_close(rfind);

  return audio_ok || radio_ok;
}

bool get_night_light(bool* out) {
  if (out == nullptr)
    return false;

  BYTE buf[128]{};
  DWORD size = sizeof(buf);
  if (RegGetValueW(HKEY_CURRENT_USER, kNightLightKey, L"Data",
                   RRF_RT_REG_BINARY, nullptr, buf, &size) == ERROR_SUCCESS &&
      size >= 19 && (buf[18] == 0x15 || buf[18] == 0x13)) {
    *out = (buf[18] == 0x15);
    return true;
  }

  DWORD val = 0;
  if (read_dword_value(HKEY_CURRENT_USER, kWinomeKey, L"NightLight", &val)) {
    *out = (val != 0);
    return true;
  }

  *out = false;
  return true;
}

bool set_night_light(bool enabled) {
  bool saved = write_dword_value(HKEY_CURRENT_USER, kWinomeKey, L"NightLight",
                                 enabled ? 1 : 0);

  BYTE buf[128]{};
  DWORD size = sizeof(buf);
  if (RegGetValueW(HKEY_CURRENT_USER, kNightLightKey, L"Data",
                   RRF_RT_REG_BINARY, nullptr, buf, &size) == ERROR_SUCCESS &&
      size >= 25 && size <= 100 && (buf[18] == 0x15 || buf[18] == 0x13)) {
    bool currently_on = (buf[18] == 0x15);
    if (currently_on != enabled) {
      for (int i = 10; i <= 14; ++i) {
        if (++buf[i] != 0)
          break;
      }

      if (enabled) {
        buf[18] = 0x15;
        std::memmove(&buf[25], &buf[23], size - 23);
        buf[23] = 0x10;
        buf[24] = 0x00;
        size += 2;
      } else if (size >= 27) {
        buf[18] = 0x13;
        std::memmove(&buf[23], &buf[25], size - 25);
        size -= 2;
      }

      HKEY key = nullptr;
      if (RegCreateKeyExW(HKEY_CURRENT_USER, kNightLightKey, 0, nullptr, 0,
                          KEY_SET_VALUE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(key, L"Data", 0, REG_BINARY, buf, size);
        RegCloseKey(key);
        saved = true;
      }
    }
  }

  return saved;
}

bool get_do_not_disturb(bool* out) {
  if (out == nullptr)
    return false;

  DWORD val = 0;
  if (read_dword_value(HKEY_CURRENT_USER, kWinomeKey, L"DoNotDisturb", &val)) {
    *out = (val != 0);
    return true;
  }

  QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
  if (SUCCEEDED(SHQueryUserNotificationState(&quns))) {
    *out = (quns == QUNS_BUSY || quns == QUNS_PRESENTATION_MODE ||
            quns == QUNS_QUIET_TIME);
    return true;
  }

  *out = false;
  return true;
}

bool set_do_not_disturb(bool enabled) {
  return write_dword_value(HKEY_CURRENT_USER, kWinomeKey, L"DoNotDisturb",
                           enabled ? 1 : 0);
}

bool get_airplane_mode(bool* out) {
  if (out == nullptr)
    return false;

  DWORD val = 0;
  if (read_dword_value(HKEY_LOCAL_MACHINE, kRadioStateSubkey, nullptr, &val) ||
      read_dword_value(HKEY_LOCAL_MACHINE, kRadioMgmtKey, L"SystemRadioState", &val)) {
    *out = (val != 0);
    return true;
  }

  if (read_dword_value(HKEY_CURRENT_USER, kWinomeKey, L"AirplaneMode", &val)) {
    *out = (val != 0);
    return true;
  }

  *out = false;
  return true;
}

bool set_airplane_mode(bool enabled) {
  DWORD val = enabled ? 1 : 0;
  bool ok = write_dword_value(HKEY_CURRENT_USER, kWinomeKey, L"AirplaneMode", val);
  winome_wifi_set_enabled(enabled ? FALSE : TRUE);
  if (write_dword_value(HKEY_LOCAL_MACHINE, kRadioStateSubkey, nullptr, val) ||
      write_dword_value(HKEY_LOCAL_MACHINE, kRadioMgmtKey, L"SystemRadioState", val)) {
    ok = true;
  }
  return ok;
}

bool has_keyboard_backlight() {
  return false;
}

namespace {

struct VolumeListenerEntry {
  VolumeChangedCallback cb;
  void* user_data;
};

struct VolumeMonitorState {
  std::mutex mu;
  std::vector<VolumeListenerEntry> listeners;
  std::atomic<bool> notify_queued{false};
  std::atomic<bool> rebind_queued{false};
  std::atomic<bool> last_change_from_endpoint{false};
  std::atomic<bool> last_change_from_device{false};
  bool started = false;
  IMMDeviceEnumerator* enumerator = nullptr;
  IAudioEndpointVolume* bound_volume = nullptr;
  IAudioEndpointVolumeCallback* volume_cb = nullptr;
  IMMNotificationClient* device_cb = nullptr;
};

VolumeMonitorState g_vol_mon;

IAudioEndpointVolume* acquire_bound_endpoint_volume() {
  {
    std::lock_guard<std::mutex> lock(g_vol_mon.mu);
    if (g_vol_mon.started && g_vol_mon.bound_volume != nullptr) {
      g_vol_mon.bound_volume->AddRef();
      return g_vol_mon.bound_volume;
    }
  }
  return get_endpoint_volume();
}

gboolean idle_dispatch_volume_changed(gpointer G_GNUC_UNUSED data) {
  g_vol_mon.notify_queued.store(false, std::memory_order_release);
  std::vector<VolumeListenerEntry> copy;
  {
    std::lock_guard<std::mutex> lock(g_vol_mon.mu);
    copy = g_vol_mon.listeners;
  }
  for (const auto& entry : copy) {
    if (entry.cb != nullptr)
      entry.cb(entry.user_data);
  }
  return G_SOURCE_REMOVE;
}

void queue_volume_changed_notification() {
  bool expected = false;
  if (g_vol_mon.notify_queued.compare_exchange_strong(
          expected, true, std::memory_order_acq_rel)) {
    g_idle_add(idle_dispatch_volume_changed, nullptr);
  }
}

void rebind_default_endpoint_locked();

gboolean idle_rebind_default_endpoint(gpointer G_GNUC_UNUSED data) {
  g_vol_mon.rebind_queued.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(g_vol_mon.mu);
    if (g_vol_mon.started)
      rebind_default_endpoint_locked();
  }
  g_vol_mon.last_change_from_device.store(true, std::memory_order_release);
  queue_volume_changed_notification();
  return G_SOURCE_REMOVE;
}

void queue_rebind_default_endpoint() {
  bool expected = false;
  if (g_vol_mon.rebind_queued.compare_exchange_strong(
          expected, true, std::memory_order_acq_rel)) {
    g_idle_add(idle_rebind_default_endpoint, nullptr);
  }
}

class EndpointVolumeCallbackImpl final : public IAudioEndpointVolumeCallback {
 public:
  ULONG STDMETHODCALLTYPE AddRef() override {
    return ++ref_count_;
  }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = --ref_count_;
    if (n == 0)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr)
      return E_POINTER;
    if (riid == __uuidof(IUnknown) ||
        riid == __uuidof(IAudioEndpointVolumeCallback)) {
      *ppv = static_cast<IAudioEndpointVolumeCallback*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE OnNotify(
      AUDIO_VOLUME_NOTIFICATION_DATA* pNotify G_GNUC_UNUSED) override {
    g_vol_mon.last_change_from_endpoint.store(true, std::memory_order_release);
    queue_volume_changed_notification();
    return S_OK;
  }

 private:
  std::atomic<ULONG> ref_count_{1};
};

class DeviceNotificationClientImpl final : public IMMNotificationClient {
 public:
  ULONG STDMETHODCALLTYPE AddRef() override {
    return ++ref_count_;
  }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = --ref_count_;
    if (n == 0)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (ppv == nullptr)
      return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
      *ppv = static_cast<IMMNotificationClient*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(
      LPCWSTR pwstrDeviceId G_GNUC_UNUSED,
      DWORD dwNewState G_GNUC_UNUSED) override {
    g_vol_mon.last_change_from_device.store(true, std::memory_order_release);
    queue_rebind_default_endpoint();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceAdded(
      LPCWSTR pwstrDeviceId G_GNUC_UNUSED) override {
    g_vol_mon.last_change_from_device.store(true, std::memory_order_release);
    queue_volume_changed_notification();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceRemoved(
      LPCWSTR pwstrDeviceId G_GNUC_UNUSED) override {
    g_vol_mon.last_change_from_device.store(true, std::memory_order_release);
    queue_volume_changed_notification();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(
      EDataFlow flow,
      ERole role,
      LPCWSTR pwstrDeviceId G_GNUC_UNUSED) override {
    if (flow == eRender && role == eConsole) {
      g_vol_mon.last_change_from_device.store(true, std::memory_order_release);
      queue_rebind_default_endpoint();
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(
      LPCWSTR pwstrDeviceId G_GNUC_UNUSED,
      const PROPERTYKEY key G_GNUC_UNUSED) override {
    return S_OK;
  }

 private:
  std::atomic<ULONG> ref_count_{1};
};

void unbind_volume_locked() {
  if (g_vol_mon.bound_volume != nullptr) {
    if (g_vol_mon.volume_cb != nullptr)
      g_vol_mon.bound_volume->UnregisterControlChangeNotify(g_vol_mon.volume_cb);
    g_vol_mon.bound_volume->Release();
    g_vol_mon.bound_volume = nullptr;
  }
}

void rebind_default_endpoint_locked() {
  unbind_volume_locked();
  if (g_vol_mon.enumerator == nullptr || g_vol_mon.volume_cb == nullptr)
    return;

  IMMDevice* dev = nullptr;
  if (g_vol_mon.enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &dev) != S_OK ||
      dev == nullptr) {
    return;
  }
  IAudioEndpointVolume* vol = nullptr;
  if (dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                    reinterpret_cast<void**>(&vol)) == S_OK &&
      vol != nullptr) {
    if (vol->RegisterControlChangeNotify(g_vol_mon.volume_cb) == S_OK) {
      g_vol_mon.bound_volume = vol;
    } else {
      vol->Release();
    }
  }
  dev->Release();
}

}  // namespace

void start_volume_monitor() {
  std::lock_guard<std::mutex> lock(g_vol_mon.mu);
  if (g_vol_mon.started)
    return;
  g_vol_mon.last_change_from_endpoint.store(false, std::memory_order_release);
  g_vol_mon.last_change_from_device.store(false, std::memory_order_release);
  IMMDeviceEnumerator* enumerator = get_device_enumerator();
  if (enumerator == nullptr)
    return;

  g_vol_mon.started = true;
  g_vol_mon.enumerator = enumerator;
  g_vol_mon.enumerator->AddRef();
  g_vol_mon.volume_cb = new EndpointVolumeCallbackImpl();
  g_vol_mon.device_cb = new DeviceNotificationClientImpl();
  g_vol_mon.enumerator->RegisterEndpointNotificationCallback(g_vol_mon.device_cb);
  rebind_default_endpoint_locked();
}

void stop_volume_monitor() {
  stop_brightness_worker();
  std::lock_guard<std::mutex> lock(g_vol_mon.mu);
  g_vol_mon.listeners.clear();
  if (!g_vol_mon.started)
    return;
  g_vol_mon.started = false;
  unbind_volume_locked();
  if (g_vol_mon.enumerator != nullptr) {
    if (g_vol_mon.device_cb != nullptr) {
      g_vol_mon.enumerator->UnregisterEndpointNotificationCallback(
          g_vol_mon.device_cb);
    }
    g_vol_mon.enumerator->Release();
    g_vol_mon.enumerator = nullptr;
  }
  if (g_vol_mon.volume_cb != nullptr) {
    g_vol_mon.volume_cb->Release();
    g_vol_mon.volume_cb = nullptr;
  }
  if (g_vol_mon.device_cb != nullptr) {
    g_vol_mon.device_cb->Release();
    g_vol_mon.device_cb = nullptr;
  }
}

void add_volume_listener(VolumeChangedCallback cb, void* user_data) {
  if (cb == nullptr)
    return;
  std::lock_guard<std::mutex> lock(g_vol_mon.mu);
  g_vol_mon.listeners.push_back({cb, user_data});
}

void remove_volume_listener(VolumeChangedCallback cb, void* user_data) {
  std::lock_guard<std::mutex> lock(g_vol_mon.mu);
  g_vol_mon.listeners.erase(
      std::remove_if(g_vol_mon.listeners.begin(), g_vol_mon.listeners.end(),
                     [&](const VolumeListenerEntry& e) {
                       return e.cb == cb && e.user_data == user_data;
                     }),
      g_vol_mon.listeners.end());
}

bool consume_volume_endpoint_notify_flag() {
  return g_vol_mon.last_change_from_endpoint.exchange(false,
                                                      std::memory_order_acq_rel);
}

bool consume_audio_device_change_flag() {
  return g_vol_mon.last_change_from_device.exchange(false,
                                                    std::memory_order_acq_rel);
}

bool trigger_windows_time_resync_async() {
  static std::atomic<ULONGLONG> s_last_ms{0};
  const ULONGLONG now = GetTickCount64();
  ULONGLONG prev = s_last_ms.load(std::memory_order_acquire);
  if (prev != 0 && now >= prev && (now - prev) < 60000ULL)
    return false;
  if (!s_last_ms.compare_exchange_strong(prev, now, std::memory_order_acq_rel))
    return false;

  wchar_t sys_dir[MAX_PATH] = {};
  const UINT n = GetSystemDirectoryW(sys_dir, MAX_PATH);
  std::wstring exe = (n > 0 && n < MAX_PATH)
                         ? (std::wstring(sys_dir, n) + L"\\w32tm.exe")
                         : L"w32tm.exe";
  std::wstring cmd = L"\"" + exe + L"\" /resync /nowait";
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE,
                      CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr,
                      &si, &pi)) {
    return false;
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}

}  // namespace winome
