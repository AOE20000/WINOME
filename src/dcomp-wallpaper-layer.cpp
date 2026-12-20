// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Native DirectComposition GPU wallpaper card compositor for WINOME Overview.
// Dynamically loads d3d11.dll and dcomp.dll (zero new static imports, Plan 2B
// compliant) and gracefully falls back to Cairo if DComp is unavailable.

#include "dcomp-wallpaper-layer.h"
#include "host-utils.h"
#include "overview-layout.h"

#include <d3d11.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dxgi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace winome {
namespace {

constexpr wchar_t kDCompLayerClassName[] = L"WinomeOverviewDCompLayer";
constexpr size_t kMaxCachedWallpaperSurfaces = 10;
constexpr size_t kMaxCachedSolidSurfaces = 24;

using D3D11CreateDeviceFn = HRESULT(WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL*, UINT, UINT,
    ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

using DCompositionCreateDeviceFn = HRESULT(WINAPI*)(
    IDXGIDevice*, REFIID, void**);

// Explicit COM IIDs (avoid extra static uuid/dxguid dependencies).
static const IID kIidIDXGIDevice = {
    0x54ec77fa, 0x1377, 0x44e6,
    {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
static const IID kIidID3D11Texture2D = {
    0x6f15aaf2, 0xd208, 0x4e89,
    {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
static const IID kIidIDCompositionDevice = {
    0xc37ea93a, 0xe7aa, 0x450d,
    {0xb1, 0x6f, 0x97, 0x46, 0xcb, 0x04, 0x07, 0xf3}};

template <typename T>
void safe_release(T*& p) {
  if (p != nullptr) {
    p->Release();
    p = nullptr;
  }
}

struct CachedGpuSurface {
  IDCompositionSurface* surface = nullptr;
  int width = 0;
  int height = 0;
  uint64_t last_used = 0;
};

struct DCompSharedDevice {
  HMODULE d3d11_mod = nullptr;
  HMODULE dcomp_mod = nullptr;
  D3D11CreateDeviceFn create_d3d11 = nullptr;
  DCompositionCreateDeviceFn create_dcomp = nullptr;

  ID3D11Device* d3d_dev = nullptr;
  ID3D11DeviceContext* d3d_ctx = nullptr;
  IDXGIDevice* dxgi_dev = nullptr;
  IDCompositionDevice* dcomp_dev = nullptr;

  std::unordered_map<uint64_t, CachedGpuSurface> wallpaper_cache;
  std::unordered_map<uint32_t, IDCompositionSurface*> solid_cache;
  std::unordered_map<uint64_t, IDCompositionSurface*> corner_mask_cache;
  uint64_t use_seq = 0;
  bool probed = false;
  bool disabled_by_env = false;
  bool class_registered = false;

  void clear_caches() {
    for (auto& kv : wallpaper_cache)
      safe_release(kv.second.surface);
    wallpaper_cache.clear();
    for (auto& kv : solid_cache)
      safe_release(kv.second);
    solid_cache.clear();
    for (auto& kv : corner_mask_cache)
      safe_release(kv.second);
    corner_mask_cache.clear();
  }

  void shutdown() {
    clear_caches();
    safe_release(dcomp_dev);
    safe_release(dxgi_dev);
    safe_release(d3d_ctx);
    safe_release(d3d_dev);
    probed = false;
  }

  bool ensure_ready() {
    if (dcomp_dev != nullptr) {
      BOOL valid = FALSE;
      if (SUCCEEDED(dcomp_dev->CheckDeviceState(&valid)) && valid)
        return true;
      // GPU driver reset / TDR: rebuild cleanly on next attempt.
      shutdown();
    }
    if (probed)
      return false;
    probed = true;

    const char* dis = std::getenv("WINOME_DISABLE_DCOMP_WALLPAPER");
    if (dis != nullptr && std::strcmp(dis, "1") == 0) {
      disabled_by_env = true;
      return false;
    }

    if (d3d11_mod == nullptr)
      d3d11_mod = LoadLibraryW(L"d3d11.dll");
    if (dcomp_mod == nullptr)
      dcomp_mod = LoadLibraryW(L"dcomp.dll");
    if (d3d11_mod == nullptr || dcomp_mod == nullptr)
      return false;

    create_d3d11 = reinterpret_cast<D3D11CreateDeviceFn>(
        reinterpret_cast<void*>(GetProcAddress(d3d11_mod, "D3D11CreateDevice")));
    create_dcomp = reinterpret_cast<DCompositionCreateDeviceFn>(
        reinterpret_cast<void*>(
            GetProcAddress(dcomp_mod, "DCompositionCreateDevice")));
    if (create_d3d11 == nullptr || create_dcomp == nullptr)
      return false;

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = create_d3d11(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                              levels, static_cast<UINT>(std::size(levels)),
                              D3D11_SDK_VERSION, &d3d_dev, nullptr, &d3d_ctx);
    if (FAILED(hr) || d3d_dev == nullptr || d3d_ctx == nullptr) {
      shutdown();
      return false;
    }
    hr = d3d_dev->QueryInterface(kIidIDXGIDevice,
                                 reinterpret_cast<void**>(&dxgi_dev));
    if (FAILED(hr) || dxgi_dev == nullptr) {
      shutdown();
      return false;
    }
    hr = create_dcomp(dxgi_dev, kIidIDCompositionDevice,
                      reinterpret_cast<void**>(&dcomp_dev));
    if (FAILED(hr) || dcomp_dev == nullptr) {
      shutdown();
      return false;
    }
    return true;
  }

  bool upload_bgrx_to_surface(IDCompositionSurface* surf,
                              const uint8_t* pixels,
                              int w,
                              int h,
                              int stride) {
    if (surf == nullptr || pixels == nullptr || w <= 0 || h <= 0 ||
        stride < w * 4 || d3d_ctx == nullptr) {
      return false;
    }
    ID3D11Texture2D* tex = nullptr;
    POINT offset{};
    HRESULT hr = surf->BeginDraw(nullptr, kIidID3D11Texture2D,
                                 reinterpret_cast<void**>(&tex), &offset);
    if (FAILED(hr) || tex == nullptr)
      return false;
    D3D11_BOX box{};
    box.left = static_cast<UINT>(offset.x);
    box.top = static_cast<UINT>(offset.y);
    box.front = 0;
    box.right = static_cast<UINT>(offset.x + w);
    box.bottom = static_cast<UINT>(offset.y + h);
    box.back = 1;
    d3d_ctx->UpdateSubresource(tex, 0, &box, pixels,
                               static_cast<UINT>(stride), 0);
    tex->Release();
    hr = surf->EndDraw();
    return SUCCEEDED(hr);
  }

  IDCompositionSurface* get_or_create_solid(uint32_t bgra) {
    auto it = solid_cache.find(bgra);
    if (it != solid_cache.end() && it->second != nullptr)
      return it->second;
    if (dcomp_dev == nullptr)
      return nullptr;
    if (solid_cache.size() >= kMaxCachedSolidSurfaces) {
      auto victim = solid_cache.begin();
      safe_release(victim->second);
      solid_cache.erase(victim);
    }
    const bool opaque = ((bgra >> 24) & 0xFFu) == 0xFFu;
    IDCompositionSurface* surf = nullptr;
    HRESULT hr = dcomp_dev->CreateSurface(
        1, 1, DXGI_FORMAT_B8G8R8A8_UNORM,
        opaque ? DXGI_ALPHA_MODE_IGNORE : DXGI_ALPHA_MODE_PREMULTIPLIED,
        &surf);
    if (FAILED(hr) || surf == nullptr)
      return nullptr;
    const uint8_t px[4] = {
        static_cast<uint8_t>((bgra >> 0) & 0xFFu),   // B
        static_cast<uint8_t>((bgra >> 8) & 0xFFu),   // G
        static_cast<uint8_t>((bgra >> 16) & 0xFFu),  // R
        static_cast<uint8_t>((bgra >> 24) & 0xFFu),  // A
    };
    if (!upload_bgrx_to_surface(surf, px, 1, 1, 4)) {
      surf->Release();
      return nullptr;
    }
    solid_cache[bgra] = surf;
    return surf;
  }

  // Returns a cached 64x64 premultiplied-alpha GPU surface representing one
  // antialiased rounded-corner cutout mask (corner: 0=TL, 1=TR, 2=BL, 3=BR)
  // filled with @backdrop_rgb outside the quarter-circle and alpha=0 inside.
  IDCompositionSurface* get_or_create_corner_mask(int corner,
                                                  uint32_t backdrop_rgb) {
    if (dcomp_dev == nullptr || corner < 0 || corner > 3)
      return nullptr;
    const uint64_t key =
        (static_cast<uint64_t>(corner) << 32) | (backdrop_rgb & 0xFFFFFFu);
    auto it = corner_mask_cache.find(key);
    if (it != corner_mask_cache.end() && it->second != nullptr)
      return it->second;

    constexpr int kMaskSz = 64;
    cairo_surface_t* cs =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, kMaskSz, kMaskSz);
    if (cs == nullptr || cairo_surface_status(cs) != CAIRO_STATUS_SUCCESS) {
      if (cs != nullptr)
        cairo_surface_destroy(cs);
      return nullptr;
    }
    cairo_t* cr = cairo_create(cs);
    const double r = static_cast<double>((backdrop_rgb >> 16) & 0xFFu) / 255.0;
    const double g = static_cast<double>((backdrop_rgb >> 8) & 0xFFu) / 255.0;
    const double b = static_cast<double>(backdrop_rgb & 0xFFu) / 255.0;
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, r, g, b, 1.0);
    cairo_paint(cr);

    cairo_set_antialias(cr, CAIRO_ANTIALIAS_BEST);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    const double cx = (corner == 0 || corner == 2) ? static_cast<double>(kMaskSz) : 0.0;
    const double cy = (corner == 0 || corner == 1) ? static_cast<double>(kMaskSz) : 0.0;
    cairo_arc(cr, cx, cy, static_cast<double>(kMaskSz), 0.0, 2.0 * M_PI);
    cairo_fill(cr);
    cairo_destroy(cr);
    cairo_surface_flush(cs);

    IDCompositionSurface* surf = nullptr;
    HRESULT hr = dcomp_dev->CreateSurface(
        kMaskSz, kMaskSz, DXGI_FORMAT_B8G8R8A8_UNORM,
        DXGI_ALPHA_MODE_PREMULTIPLIED, &surf);
    bool ok = false;
    if (SUCCEEDED(hr) && surf != nullptr) {
      ok = upload_bgrx_to_surface(surf, cairo_image_surface_get_data(cs),
                                  kMaskSz, kMaskSz,
                                  cairo_image_surface_get_stride(cs));
      if (!ok) {
        surf->Release();
        surf = nullptr;
      }
    }
    cairo_surface_destroy(cs);
    if (surf != nullptr)
      corner_mask_cache[key] = surf;
    return surf;
  }

  IDCompositionSurface* get_or_upload_cairo(uint64_t key,
                                            cairo_surface_t* cs,
                                            bool repeat_tile,
                                            int tile_w,
                                            int tile_h,
                                            int* out_w,
                                            int* out_h) {
    if (cs == nullptr || dcomp_dev == nullptr)
      return nullptr;
    const int sw = cairo_image_surface_get_width(cs);
    const int sh = cairo_image_surface_get_height(cs);
    if (sw <= 0 || sh <= 0)
      return nullptr;

    const int dst_w = repeat_tile ? std::max(tile_w, sw) : sw;
    const int dst_h = repeat_tile ? std::max(tile_h, sh) : sh;
    uint64_t cache_key = key;
    if (cache_key == 0)
      cache_key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs));
    if (repeat_tile) {
      cache_key ^= 0x54494C4500000000ULL ^
                   (static_cast<uint64_t>(dst_w) << 16) ^
                   static_cast<uint64_t>(dst_h);
    }

    auto it = wallpaper_cache.find(cache_key);
    if (it != wallpaper_cache.end() && it->second.surface != nullptr &&
        it->second.width == dst_w && it->second.height == dst_h) {
      it->second.last_used = ++use_seq;
      if (out_w) *out_w = dst_w;
      if (out_h) *out_h = dst_h;
      return it->second.surface;
    }

    // Prune oldest surface if cache is full.
    while (wallpaper_cache.size() >= kMaxCachedWallpaperSurfaces) {
      auto oldest = wallpaper_cache.begin();
      for (auto cur = wallpaper_cache.begin(); cur != wallpaper_cache.end(); ++cur) {
        if (cur->second.last_used < oldest->second.last_used)
          oldest = cur;
      }
      safe_release(oldest->second.surface);
      wallpaper_cache.erase(oldest);
    }

    IDCompositionSurface* surf = nullptr;
    HRESULT hr = dcomp_dev->CreateSurface(
        static_cast<UINT>(dst_w), static_cast<UINT>(dst_h),
        DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_IGNORE, &surf);
    if (FAILED(hr) || surf == nullptr)
      return nullptr;

    bool uploaded = false;
    if (!repeat_tile) {
      cairo_surface_flush(cs);
      const uint8_t* data = cairo_image_surface_get_data(cs);
      const int stride = cairo_image_surface_get_stride(cs);
      uploaded = upload_bgrx_to_surface(surf, data, sw, sh, stride);
    } else {
      cairo_surface_t* tiled =
          cairo_image_surface_create(CAIRO_FORMAT_RGB24, dst_w, dst_h);
      if (tiled != nullptr &&
          cairo_surface_status(tiled) == CAIRO_STATUS_SUCCESS) {
        cairo_t* cr = cairo_create(tiled);
        cairo_set_source_surface(cr, cs, 0.0, 0.0);
        cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_REPEAT);
        cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
        cairo_paint(cr);
        cairo_destroy(cr);
        cairo_surface_flush(tiled);
        uploaded = upload_bgrx_to_surface(
            surf, cairo_image_surface_get_data(tiled), dst_w, dst_h,
            cairo_image_surface_get_stride(tiled));
      }
      if (tiled != nullptr)
        cairo_surface_destroy(tiled);
    }

    if (!uploaded) {
      surf->Release();
      return nullptr;
    }

    CachedGpuSurface entry{};
    entry.surface = surf;
    entry.width = dst_w;
    entry.height = dst_h;
    entry.last_used = ++use_seq;
    wallpaper_cache[cache_key] = entry;
    if (out_w) *out_w = dst_w;
    if (out_h) *out_h = dst_h;
    return surf;
  }
};

DCompSharedDevice& shared_device() {
  static DCompSharedDevice dev;
  return dev;
}

LRESULT CALLBACK dcomp_layer_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_NCHITTEST)
    return HTTRANSPARENT;
  if (msg == WM_MOUSEACTIVATE)
    return MA_NOACTIVATE;
  if (msg == WM_ERASEBKGND)
    return 1;
  return DefWindowProcW(hwnd, msg, wp, lp);
}

bool ensure_layer_window_class() {
  auto& sd = shared_device();
  if (sd.class_registered)
    return true;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = dcomp_layer_wndproc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = kDCompLayerClassName;
  if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    return false;
  sd.class_registered = true;
  return true;
}

struct CardVisualSlot {
  IDCompositionVisual* clip_visual = nullptr;
  IDCompositionRectangleClip* clip = nullptr;
  IDCompositionVisual* bg_visual = nullptr;
  IDCompositionVisual* img_visual = nullptr;
  IDCompositionVisual* corner_visuals[4] = {};
  IDCompositionVisual* border_visuals[4] = {};
  bool attached = false;
  bool bg_attached = false;
  bool img_attached = false;
  bool corners_attached = false;
  bool border_attached = false;
  IDCompositionSurface* last_bg_surf = nullptr;
  IUnknown* last_img_surf = nullptr;
  uint32_t last_corner_rgb = 0xFFFFFFFFu;

  // Native DWM live-wallpaper thumbnail bound to live_hwnd (WorkerW/Progman).
  HTHUMBNAIL live_thumb = nullptr;
  HWND live_thumb_source = nullptr;
  SIZE live_thumb_src_size{};
  bool live_thumb_visible = false;
  RECT live_thumb_last_dest{};
  RECT live_thumb_last_src{};
  BYTE live_thumb_last_opacity = 0;

  void unregister_live_thumb() {
    if (live_thumb != nullptr) {
      DwmUnregisterThumbnail(live_thumb);
      live_thumb = nullptr;
    }
    live_thumb_source = nullptr;
    live_thumb_src_size = SIZE{0, 0};
    live_thumb_visible = false;
    live_thumb_last_dest = RECT{};
    live_thumb_last_src = RECT{};
    live_thumb_last_opacity = 0;
  }

  bool init(IDCompositionDevice* dev) {
    if (dev == nullptr)
      return false;
    if (FAILED(dev->CreateVisual(&clip_visual)) ||
        FAILED(dev->CreateRectangleClip(&clip)) ||
        FAILED(dev->CreateVisual(&bg_visual)) ||
        FAILED(dev->CreateVisual(&img_visual))) {
      destroy();
      return false;
    }
    clip_visual->SetBorderMode(DCOMPOSITION_BORDER_MODE_SOFT);
    clip_visual->SetClip(clip);
    img_visual->SetBitmapInterpolationMode(
        DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
    img_visual->SetBorderMode(DCOMPOSITION_BORDER_MODE_SOFT);
    bg_visual->SetBitmapInterpolationMode(
        DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    for (int i = 0; i < 4; ++i) {
      if (FAILED(dev->CreateVisual(&corner_visuals[i])) ||
          FAILED(dev->CreateVisual(&border_visuals[i]))) {
        destroy();
        return false;
      }
      corner_visuals[i]->SetBitmapInterpolationMode(
          DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
      corner_visuals[i]->SetBorderMode(DCOMPOSITION_BORDER_MODE_HARD);
      border_visuals[i]->SetBitmapInterpolationMode(
          DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    }
    return true;
  }

  void destroy() {
    unregister_live_thumb();
    for (int i = 0; i < 4; ++i) {
      safe_release(corner_visuals[i]);
      safe_release(border_visuals[i]);
    }
    safe_release(img_visual);
    safe_release(bg_visual);
    safe_release(clip);
    safe_release(clip_visual);
    attached = false;
    bg_attached = false;
    img_attached = false;
    corners_attached = false;
    border_attached = false;
    last_bg_surf = nullptr;
    last_img_surf = nullptr;
    last_corner_rgb = 0xFFFFFFFFu;
  }
};

}  // namespace

struct DCompWallpaperLayer::Impl {
  HWND hwnd = nullptr;
  HWND live_hwnd = nullptr;
  RECT bounds{};
  bool visible = false;
  bool live_dwm_active = false;
  float opacity = 1.0f;
  bool effect_attached = false;

  IDCompositionTarget* target = nullptr;
  IDCompositionVisual* root_visual = nullptr;
  IDCompositionEffectGroup* root_effect = nullptr;
  std::vector<CardVisualSlot> slots;

  // Dedicated reusable GPU surface for Stage A live wallpaper frames.
  IDCompositionSurface* live_surface = nullptr;
  int live_w = 0;
  int live_h = 0;
  uint64_t live_seq = 0;

  // Stage B: Zero-copy cross-process DirectComposition surface (backed by
  // winome-worker's DXGI composition swapchain via CreateSurfaceFromHandle).
  IUnknown* live_gpu_surface = nullptr;
  int live_gpu_w = 0;
  int live_gpu_h = 0;
  uint64_t live_gpu_seq = 0;

  void detach_live_gpu_from_slots() {
    if (live_gpu_surface == nullptr)
      return;
    for (auto& s : slots) {
      if (s.last_img_surf == live_gpu_surface) {
        if (s.img_visual != nullptr)
          s.img_visual->SetContent(nullptr);
        if (s.img_attached && s.clip_visual != nullptr && s.img_visual != nullptr) {
          s.clip_visual->RemoveVisual(s.img_visual);
          s.img_attached = false;
        }
        s.last_img_surf = nullptr;
      }
    }
  }

  void clear_live_gpu() {
    detach_live_gpu_from_slots();
    safe_release(live_gpu_surface);
    live_gpu_w = 0;
    live_gpu_h = 0;
    live_gpu_seq = 0;
  }

  void release_dcomp_objects() {
    for (auto& s : slots)
      s.destroy();
    slots.clear();
    safe_release(live_gpu_surface);
    live_gpu_w = 0;
    live_gpu_h = 0;
    live_gpu_seq = 0;
    safe_release(live_surface);
    live_w = 0;
    live_h = 0;
    live_seq = 0;
    safe_release(root_effect);
    safe_release(root_visual);
    safe_release(target);
    effect_attached = false;
  }

  bool ensure_live_hwnd() {
    if (live_hwnd != nullptr && IsWindow(live_hwnd))
      return true;
    if (!ensure_layer_window_class())
      return false;
    const int w = std::max<int>(bounds.right - bounds.left, 1);
    const int h = std::max<int>(bounds.bottom - bounds.top, 1);
    constexpr DWORD kExStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW |
                               WS_EX_NOACTIVATE | WS_EX_TRANSPARENT |
                               WS_EX_NOREDIRECTIONBITMAP;
    live_hwnd = CreateWindowExW(kExStyle, kDCompLayerClassName, L"",
                                WS_POPUP, bounds.left, bounds.top, w, h,
                                nullptr, nullptr, GetModuleHandleW(nullptr),
                                nullptr);
    if (live_hwnd != nullptr && hwnd != nullptr) {
      DWORD cloaked = 0;
      if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                          sizeof(cloaked))) &&
          cloaked != 0) {
        BOOL cloak = TRUE;
        DwmSetWindowAttribute(live_hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
      }
      if (visible) {
        SetWindowPos(live_hwnd, hwnd, bounds.left, bounds.top, w, h,
                     SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
      }
    }
    return live_hwnd != nullptr;
  }

  void clear_live_dwm_thumbs() {
    for (auto& s : slots)
      s.unregister_live_thumb();
    live_dwm_active = false;
    if (live_hwnd != nullptr && IsWindowVisible(live_hwnd))
      ShowWindow(live_hwnd, SW_HIDE);
  }

  void sync_live_dwm_opacity() {
    if (!live_dwm_active)
      return;
    const BYTE op = static_cast<BYTE>(
        std::clamp<int>(static_cast<int>(std::lround(opacity * 255.0f)), 0, 255));
    for (auto& s : slots) {
      if (s.live_thumb != nullptr && s.live_thumb_visible &&
          s.live_thumb_last_opacity != op) {
        DWM_THUMBNAIL_PROPERTIES p{};
        p.dwFlags = DWM_TNP_OPACITY | DWM_TNP_VISIBLE;
        p.fVisible = (op > 0) ? TRUE : FALSE;
        p.opacity = op;
        DwmUpdateThumbnailProperties(s.live_thumb, &p);
        s.live_thumb_last_opacity = op;
      }
    }
  }

  void destroy_all() {
    release_dcomp_objects();
    if (live_hwnd != nullptr) {
      DestroyWindow(live_hwnd);
      live_hwnd = nullptr;
    }
    if (hwnd != nullptr) {
      DestroyWindow(hwnd);
      hwnd = nullptr;
    }
    live_dwm_active = false;
    visible = false;
  }

  IDCompositionSurface* upload_live_frame(DCompSharedDevice& sd,
                                          const DCompCardDesc& card) {
    if (card.live_bgrx == nullptr || card.live_w <= 0 || card.live_h <= 0 ||
        sd.dcomp_dev == nullptr) {
      return nullptr;
    }
    if (live_surface == nullptr || live_w != card.live_w ||
        live_h != card.live_h) {
      safe_release(live_surface);
      live_w = 0;
      live_h = 0;
      live_seq = 0;
      HRESULT hr = sd.dcomp_dev->CreateSurface(
          static_cast<UINT>(card.live_w), static_cast<UINT>(card.live_h),
          DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_IGNORE, &live_surface);
      if (FAILED(hr) || live_surface == nullptr)
        return nullptr;
      live_w = card.live_w;
      live_h = card.live_h;
    }
    if (live_seq != card.live_seq) {
      if (!sd.upload_bgrx_to_surface(live_surface, card.live_bgrx, card.live_w,
                                     card.live_h, card.live_stride)) {
        return nullptr;
      }
      live_seq = card.live_seq;
    }
    return live_surface;
  }
};

DCompWallpaperLayer::DCompWallpaperLayer() : impl_(new Impl()) {}

DCompWallpaperLayer::~DCompWallpaperLayer() {
  destroy();
  delete impl_;
  impl_ = nullptr;
}

bool DCompWallpaperLayer::ensure_created(const RECT& mon_rect) {
  if (impl_ == nullptr)
    return false;
  auto& sd = shared_device();
  if (!sd.ensure_ready())
    return false;

  if (impl_->hwnd != nullptr && impl_->target != nullptr &&
      impl_->root_visual != nullptr) {
    set_bounds(mon_rect);
    return true;
  }

  if (!ensure_layer_window_class())
    return false;

  const int w = std::max<int>(mon_rect.right - mon_rect.left, 1);
  const int h = std::max<int>(mon_rect.bottom - mon_rect.top, 1);
  if (impl_->hwnd == nullptr) {
    constexpr DWORD kExStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW |
                               WS_EX_NOACTIVATE | WS_EX_TRANSPARENT |
                               WS_EX_NOREDIRECTIONBITMAP;
    impl_->hwnd = CreateWindowExW(kExStyle, kDCompLayerClassName, L"",
                                  WS_POPUP, mon_rect.left, mon_rect.top, w, h,
                                  nullptr, nullptr, GetModuleHandleW(nullptr),
                                  nullptr);
    if (impl_->hwnd == nullptr)
      return false;
  }
  impl_->bounds = mon_rect;

  if (FAILED(sd.dcomp_dev->CreateTargetForHwnd(impl_->hwnd, TRUE,
                                               &impl_->target)) ||
      FAILED(sd.dcomp_dev->CreateVisual(&impl_->root_visual)) ||
      FAILED(sd.dcomp_dev->CreateEffectGroup(&impl_->root_effect))) {
    impl_->destroy_all();
    return false;
  }
  impl_->root_effect->SetOpacity(impl_->opacity);
  if (impl_->opacity < 0.999f) {
    impl_->root_visual->SetEffect(impl_->root_effect);
    impl_->effect_attached = true;
  } else {
    impl_->effect_attached = false;
  }
  impl_->target->SetRoot(impl_->root_visual);
  sd.dcomp_dev->Commit();
  return true;
}

void DCompWallpaperLayer::destroy() {
  if (impl_ != nullptr)
    impl_->destroy_all();
}

void DCompWallpaperLayer::set_bounds(const RECT& mon_rect) {
  if (impl_ == nullptr || impl_->hwnd == nullptr)
    return;
  if (EqualRect(&impl_->bounds, &mon_rect))
    return;
  impl_->bounds = mon_rect;
  const int w = std::max<int>(mon_rect.right - mon_rect.left, 1);
  const int h = std::max<int>(mon_rect.bottom - mon_rect.top, 1);
  SetWindowPos(impl_->hwnd, nullptr, mon_rect.left, mon_rect.top, w, h,
               SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
  if (impl_->live_hwnd != nullptr) {
    SetWindowPos(impl_->live_hwnd, nullptr, mon_rect.left, mon_rect.top, w, h,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
  }
}

void DCompWallpaperLayer::set_visible(bool visible, HWND insert_after) {
  if (impl_ == nullptr || impl_->hwnd == nullptr)
    return;
  const bool cur_vis = (IsWindowVisible(impl_->hwnd) != FALSE);
  if (impl_->visible == visible && cur_vis == visible) {
    if (visible && insert_after != nullptr &&
        GetWindow(impl_->hwnd, GW_HWNDPREV) != insert_after) {
      SetWindowPos(impl_->hwnd, insert_after, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                       SWP_NOOWNERZORDER);
    }
    if (impl_->live_hwnd != nullptr) {
      const bool want_live_vis = (visible && impl_->live_dwm_active);
      const bool cur_live_vis = (IsWindowVisible(impl_->live_hwnd) != FALSE);
      if (want_live_vis != cur_live_vis) {
        if (want_live_vis) {
          SetWindowPos(impl_->live_hwnd, impl_->hwnd, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                           SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
        } else {
          ShowWindow(impl_->live_hwnd, SW_HIDE);
        }
      } else if (want_live_vis &&
                 GetWindow(impl_->live_hwnd, GW_HWNDPREV) != impl_->hwnd) {
        SetWindowPos(impl_->live_hwnd, impl_->hwnd, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                         SWP_NOOWNERZORDER);
      }
    }
    return;
  }
  impl_->visible = visible;
  if (visible) {
    if (insert_after != nullptr) {
      SetWindowPos(impl_->hwnd, insert_after, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                       SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    } else {
      ShowWindow(impl_->hwnd, SW_SHOWNA);
    }
    if (impl_->live_hwnd != nullptr && impl_->live_dwm_active) {
      SetWindowPos(impl_->live_hwnd, impl_->hwnd, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                       SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    }
  } else {
    ShowWindow(impl_->hwnd, SW_HIDE);
    if (impl_->live_hwnd != nullptr)
      ShowWindow(impl_->live_hwnd, SW_HIDE);
  }
}

void DCompWallpaperLayer::set_opacity(float opacity) {
  if (impl_ == nullptr)
    return;
  const float clamped = std::clamp(opacity, 0.0f, 1.0f);
  if (std::fabs(clamped - impl_->opacity) < 0.002f)
    return;
  impl_->opacity = clamped;
  impl_->sync_live_dwm_opacity();
  if (impl_->root_visual != nullptr && impl_->root_effect != nullptr) {
    auto& sd = shared_device();
    if (sd.dcomp_dev != nullptr) {
      if (clamped >= 0.999f) {
        if (impl_->effect_attached) {
          impl_->root_visual->SetEffect(nullptr);
          impl_->effect_attached = false;
        }
      } else {
        impl_->root_effect->SetOpacity(clamped);
        if (!impl_->effect_attached) {
          impl_->root_visual->SetEffect(impl_->root_effect);
          impl_->effect_attached = true;
        }
      }
      sd.dcomp_dev->Commit();
    }
  }
}

bool DCompWallpaperLayer::set_live_gpu_surface(HANDLE local_surface_handle,
                                               int width,
                                               int height,
                                               uint64_t seq) {
  if (local_surface_handle == nullptr ||
      local_surface_handle == INVALID_HANDLE_VALUE) {
    clear_live_gpu_surface();
    return false;
  }
  if (impl_ == nullptr || impl_->hwnd == nullptr ||
      impl_->root_visual == nullptr || width <= 0 || height <= 0) {
    CloseHandle(local_surface_handle);
    return false;
  }
  auto& sd = shared_device();
  if (!sd.ensure_ready() || sd.dcomp_dev == nullptr) {
    CloseHandle(local_surface_handle);
    return false;
  }
  IUnknown* new_surf = nullptr;
  HRESULT hr = sd.dcomp_dev->CreateSurfaceFromHandle(local_surface_handle,
                                                     &new_surf);
  // DirectComposition retains its own kernel reference once created.
  CloseHandle(local_surface_handle);
  if (FAILED(hr) || new_surf == nullptr)
    return false;

  impl_->clear_live_gpu();
  impl_->live_gpu_surface = new_surf;
  impl_->live_gpu_w = width;
  impl_->live_gpu_h = height;
  impl_->live_gpu_seq = seq;
  return true;
}

void DCompWallpaperLayer::clear_live_gpu_surface() {
  if (impl_ == nullptr || impl_->live_gpu_surface == nullptr)
    return;
  impl_->clear_live_gpu();
  auto& sd = shared_device();
  if (sd.dcomp_dev != nullptr)
    sd.dcomp_dev->Commit();
}

bool DCompWallpaperLayer::has_live_gpu_surface() const {
  return impl_ != nullptr && impl_->live_gpu_surface != nullptr &&
         impl_->live_gpu_w > 0 && impl_->live_gpu_h > 0;
}

bool DCompWallpaperLayer::update_cards(const std::vector<DCompCardDesc>& cards) {
  if (impl_ == nullptr || impl_->hwnd == nullptr ||
      impl_->root_visual == nullptr) {
    return false;
  }
  auto& sd = shared_device();
  if (!sd.ensure_ready()) {
    impl_->release_dcomp_objects();
    return false;
  }

  // Ensure visual slot pool covers card count.
  while (impl_->slots.size() < cards.size()) {
    CardVisualSlot slot;
    if (!slot.init(sd.dcomp_dev))
      return false;
    impl_->slots.push_back(slot);
  }

  // Detach unused slots beyond cards.size().
  for (size_t i = cards.size(); i < impl_->slots.size(); ++i) {
    CardVisualSlot& slot = impl_->slots[i];
    if (slot.attached) {
      impl_->root_visual->RemoveVisual(slot.clip_visual);
      slot.attached = false;
    }
    if (slot.live_thumb != nullptr && slot.live_thumb_visible) {
      DWM_THUMBNAIL_PROPERTIES p{};
      p.dwFlags = DWM_TNP_VISIBLE;
      p.fVisible = FALSE;
      DwmUpdateThumbnailProperties(slot.live_thumb, &p);
      slot.live_thumb_visible = false;
    }
  }

  const int mon_w = std::max<int>(impl_->bounds.right - impl_->bounds.left, 1);
  const int mon_h = std::max<int>(impl_->bounds.bottom - impl_->bounds.top, 1);
  const BYTE live_op = static_cast<BYTE>(std::clamp<int>(
      static_cast<int>(std::lround(impl_->opacity * 255.0f)), 0, 255));
  bool any_live_dwm = false;

  for (size_t i = 0; i < cards.size(); ++i) {
    const DCompCardDesc& card = cards[i];
    CardVisualSlot& slot = impl_->slots[i];

    const float cw = card.right - card.left;
    const float ch = card.bottom - card.top;
    if (cw <= 0.5f || ch <= 0.5f) {
      if (slot.attached) {
        impl_->root_visual->RemoveVisual(slot.clip_visual);
        slot.attached = false;
      }
      if (slot.live_thumb != nullptr && slot.live_thumb_visible) {
        DWM_THUMBNAIL_PROPERTIES p{};
        p.dwFlags = DWM_TNP_VISIBLE;
        p.fVisible = FALSE;
        DwmUpdateThumbnailProperties(slot.live_thumb, &p);
        slot.live_thumb_visible = false;
      }
      continue;
    }

    if (!slot.attached) {
      impl_->root_visual->AddVisual(slot.clip_visual, TRUE, nullptr);
      slot.attached = true;
    }

    // Check native DWM live-wallpaper path (e.g. WorkerW hosting Wallpaper Engine).
    bool using_live_dwm = false;
    if (card.live_dwm_hwnd != nullptr && IsWindow(card.live_dwm_hwnd) &&
        impl_->ensure_live_hwnd()) {
      if (slot.live_thumb == nullptr ||
          slot.live_thumb_source != card.live_dwm_hwnd) {
        slot.unregister_live_thumb();
        HTHUMBNAIL th = nullptr;
        if (SUCCEEDED(DwmRegisterThumbnail(impl_->live_hwnd, card.live_dwm_hwnd,
                                           &th)) &&
            th != nullptr) {
          SIZE sz{};
          if (SUCCEEDED(DwmQueryThumbnailSourceSize(th, &sz)) && sz.cx > 0 &&
              sz.cy > 0) {
            slot.live_thumb = th;
            slot.live_thumb_source = card.live_dwm_hwnd;
            slot.live_thumb_src_size = sz;
          } else {
            DwmUnregisterThumbnail(th);
          }
        }
      }
      if (slot.live_thumb != nullptr && slot.live_thumb_src_size.cx > 0 &&
          slot.live_thumb_src_size.cy > 0) {
        const RECT wa_src = compute_dwm_live_wallpaper_source_rect(
            card.live_dwm_host_rect, card.live_dwm_monitor_rect,
            slot.live_thumb_src_size.cx, slot.live_thumb_src_size.cy,
            card.live_dwm_panel_height);
        const RECT dst_rc{
            static_cast<LONG>(std::lround(card.left)),
            static_cast<LONG>(std::lround(card.top)),
            static_cast<LONG>(std::lround(card.right)),
            static_cast<LONG>(std::lround(card.bottom)),
        };
        RECT eff_dest{};
        RECT eff_src{};
        const bool on_screen = clip_dwm_thumbnail_to_viewport(
            dst_rc, wa_src, mon_w, mon_h, &eff_dest, &eff_src);
        const bool want_vis = (on_screen && live_op > 0);
        if (!slot.live_thumb_visible && !want_vis) {
          // Off-screen or invisible: skip redundant DWM call.
        } else if (!slot.live_thumb_visible || !want_vis ||
                   !EqualRect(&slot.live_thumb_last_dest, &eff_dest) ||
                   !EqualRect(&slot.live_thumb_last_src, &eff_src) ||
                   slot.live_thumb_last_opacity != live_op) {
          DWM_THUMBNAIL_PROPERTIES p{};
          p.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_RECTDESTINATION |
                      DWM_TNP_RECTSOURCE | DWM_TNP_OPACITY |
                      DWM_TNP_SOURCECLIENTAREAONLY;
          p.fVisible = want_vis ? TRUE : FALSE;
          p.opacity = live_op;
          p.rcDestination = eff_dest;
          p.rcSource = eff_src;
          p.fSourceClientAreaOnly = FALSE;
          DwmUpdateThumbnailProperties(slot.live_thumb, &p);
          slot.live_thumb_visible = want_vis;
          slot.live_thumb_last_dest = eff_dest;
          slot.live_thumb_last_src = eff_src;
          slot.live_thumb_last_opacity = live_op;
        }
        using_live_dwm = true;
        any_live_dwm = true;

        // Keep clip_visual aligned to the exact integer card rect so antialiased
        // corner masks & optional highlight borders align seamlessly with DWM.
        const float dl = static_cast<float>(dst_rc.left);
        const float dt = static_cast<float>(dst_rc.top);
        const float dr = static_cast<float>(dst_rc.right);
        const float db = static_cast<float>(dst_rc.bottom);
        const float dcw = std::max(dr - dl, 0.0f);
        const float dch = std::max(db - dt, 0.0f);
        slot.clip->SetLeft(dl);
        slot.clip->SetTop(dt);
        slot.clip->SetRight(dr);
        slot.clip->SetBottom(db);
        slot.clip->SetTopLeftRadiusX(0.0f);
        slot.clip->SetTopLeftRadiusY(0.0f);
        slot.clip->SetTopRightRadiusX(0.0f);
        slot.clip->SetTopRightRadiusY(0.0f);
        slot.clip->SetBottomLeftRadiusX(0.0f);
        slot.clip->SetBottomLeftRadiusY(0.0f);
        slot.clip->SetBottomRightRadiusX(0.0f);
        slot.clip->SetBottomRightRadiusY(0.0f);

        // Detach opaque bg/img visuals so live_hwnd shows through cleanly.
        if (slot.bg_attached) {
          slot.clip_visual->RemoveVisual(slot.bg_visual);
          slot.bg_attached = false;
        }
        if (slot.img_attached) {
          slot.clip_visual->RemoveVisual(slot.img_visual);
          slot.img_attached = false;
        }

        // Sub-pixel antialiased rounded corner masks on dcomp_hwnd (above
        // live_hwnd, strictly below app window DWM thumbnails).
        const float r = clamp_dcomp_corner_radius(card.radius_px, dcw, dch);
        if (r > 0.5f) {
          const float scale = r / 64.0f;
          const D2D_MATRIX_3X2_F cmats[4] = {
              {scale, 0.0f, 0.0f, scale, dl, dt},            // TL
              {scale, 0.0f, 0.0f, scale, dr - r, dt},        // TR
              {scale, 0.0f, 0.0f, scale, dl, db - r},        // BL
              {scale, 0.0f, 0.0f, scale, dr - r, db - r},    // BR
          };
          bool all_ok = true;
          for (int c = 0; c < 4; ++c) {
            if (slot.last_corner_rgb != card.backdrop_rgb) {
              IDCompositionSurface* ms =
                  sd.get_or_create_corner_mask(c, card.backdrop_rgb);
              if (ms != nullptr) {
                slot.corner_visuals[c]->SetContent(ms);
              } else {
                all_ok = false;
              }
            }
            slot.corner_visuals[c]->SetTransform(cmats[c]);
            if (!slot.corners_attached && all_ok)
              slot.clip_visual->AddVisual(slot.corner_visuals[c], TRUE, nullptr);
          }
          if (all_ok) {
            slot.last_corner_rgb = card.backdrop_rgb;
            slot.corners_attached = true;
          }
        } else if (slot.corners_attached) {
          for (int c = 0; c < 4; ++c)
            slot.clip_visual->RemoveVisual(slot.corner_visuals[c]);
          slot.corners_attached = false;
        }
      }
    }

    if (!using_live_dwm) {
      if (slot.live_thumb != nullptr && slot.live_thumb_visible) {
        DWM_THUMBNAIL_PROPERTIES p{};
        p.dwFlags = DWM_TNP_VISIBLE;
        p.fVisible = FALSE;
        DwmUpdateThumbnailProperties(slot.live_thumb, &p);
        slot.live_thumb_visible = false;
      }
      if (slot.corners_attached) {
        for (int c = 0; c < 4; ++c)
          slot.clip_visual->RemoveVisual(slot.corner_visuals[c]);
        slot.corners_attached = false;
      }

      // Hardware rounded-rectangle clip in physical monitor pixels.
      const float r = clamp_dcomp_corner_radius(card.radius_px, cw, ch);
      slot.clip->SetLeft(card.left);
      slot.clip->SetTop(card.top);
      slot.clip->SetRight(card.right);
      slot.clip->SetBottom(card.bottom);
      slot.clip->SetTopLeftRadiusX(r);
      slot.clip->SetTopLeftRadiusY(r);
      slot.clip->SetTopRightRadiusX(r);
      slot.clip->SetTopRightRadiusY(r);
      slot.clip->SetBottomLeftRadiusX(r);
      slot.clip->SetBottomLeftRadiusY(r);
      slot.clip->SetBottomRightRadiusX(r);
      slot.clip->SetBottomRightRadiusY(r);

      // Resolve wallpaper GPU surface (Stage B zero-copy DComp surface, Stage A
      // live frame, or cached native static surface).
      IUnknown* img_surf = nullptr;
      int tex_w = 0;
      int tex_h = 0;
      float draw_x = card.draw_x;
      float draw_y = card.draw_y;
      float draw_w = card.draw_w;
      float draw_h = card.draw_h;

      if (card.use_live_gpu_surface && impl_->live_gpu_surface != nullptr &&
          impl_->live_gpu_w > 0 && impl_->live_gpu_h > 0) {
        img_surf = impl_->live_gpu_surface;
        tex_w = impl_->live_gpu_w;
        tex_h = impl_->live_gpu_h;
      } else if (card.is_live && card.live_bgrx != nullptr) {
        img_surf = impl_->upload_live_frame(sd, card);
        tex_w = card.live_w;
        tex_h = card.live_h;
      } else if (card.cairo_surface != nullptr) {
        img_surf = sd.get_or_upload_cairo(card.surface_key, card.cairo_surface,
                                          card.repeat_tile, mon_w, mon_h,
                                          &tex_w, &tex_h);
        if (card.repeat_tile && img_surf != nullptr) {
          draw_x = card.left;
          draw_y = card.top;
          draw_w = cw;
          draw_h = ch;
        }
      }

      // Solid color backdrop (always shown when no image or letterboxed Fit/Center).
      const bool want_bg = (img_surf == nullptr || card.needs_bg_fill);
      if (want_bg) {
        const uint32_t bgra = 0xFF000000u | (card.bg_rgb & 0xFFFFFFu);
        IDCompositionSurface* bg_surf = sd.get_or_create_solid(bgra);
        if (bg_surf != nullptr) {
          if (slot.last_bg_surf != bg_surf) {
            slot.bg_visual->SetContent(bg_surf);
            slot.last_bg_surf = bg_surf;
          }
          D2D_MATRIX_3X2_F bg_mat = {cw, 0.0f, 0.0f, ch, card.left, card.top};
          slot.bg_visual->SetTransform(bg_mat);
          if (!slot.bg_attached) {
            slot.clip_visual->AddVisual(slot.bg_visual, FALSE,
                                        slot.img_attached ? slot.img_visual
                                                          : nullptr);
            slot.bg_attached = true;
          }
        }
      } else if (slot.bg_attached) {
        slot.clip_visual->RemoveVisual(slot.bg_visual);
        slot.bg_attached = false;
      }

      // Wallpaper image visual (GPU bilinear scale + offset).
      if (img_surf != nullptr && tex_w > 0 && tex_h > 0 &&
          draw_w > 0.0f && draw_h > 0.0f) {
        if (slot.last_img_surf != img_surf) {
          slot.img_visual->SetContent(img_surf);
          slot.last_img_surf = img_surf;
        }
        const DCompTransform2D tf = compute_dcomp_wallpaper_transform(
            draw_x, draw_y, draw_w, draw_h, tex_w, tex_h);
        D2D_MATRIX_3X2_F mat = {tf.sx, 0.0f, 0.0f, tf.sy, tf.tx, tf.ty};
        slot.img_visual->SetTransform(mat);
        if (!slot.img_attached) {
          slot.clip_visual->AddVisual(slot.img_visual, TRUE,
                                      slot.bg_attached ? slot.bg_visual : nullptr);
          slot.img_attached = true;
        }
      } else if (slot.img_attached) {
        slot.clip_visual->RemoveVisual(slot.img_visual);
        slot.img_attached = false;
      }
    }

    // Optional accent highlight border (window drag onto neighbor workspace).
    if (card.highlight_border) {
      // Premultiplied GNOME blue #3584e4 @ 95% alpha.
      constexpr uint32_t kAccentBgra = 0xF2327DD8u;
      IDCompositionSurface* bsurf = sd.get_or_create_solid(kAccentBgra);
      if (bsurf != nullptr) {
        const float bw = 3.0f;
        const D2D_MATRIX_3X2_F edges[4] = {
            {cw, 0.0f, 0.0f, bw, card.left, card.top},                   // top
            {cw, 0.0f, 0.0f, bw, card.left, card.bottom - bw},           // bottom
            {bw, 0.0f, 0.0f, ch, card.left, card.top},                   // left
            {bw, 0.0f, 0.0f, ch, card.right - bw, card.top},             // right
        };
        for (int e = 0; e < 4; ++e) {
          slot.border_visuals[e]->SetContent(bsurf);
          slot.border_visuals[e]->SetTransform(edges[e]);
          if (!slot.border_attached)
            slot.clip_visual->AddVisual(slot.border_visuals[e], TRUE, nullptr);
        }
        slot.border_attached = true;
      }
    } else if (slot.border_attached) {
      for (int e = 0; e < 4; ++e)
        slot.clip_visual->RemoveVisual(slot.border_visuals[e]);
      slot.border_attached = false;
    }
  }

  impl_->live_dwm_active = any_live_dwm;
  if (impl_->live_hwnd != nullptr) {
    const bool want_live_vis = (impl_->visible && any_live_dwm);
    const bool cur_live_vis = (IsWindowVisible(impl_->live_hwnd) != FALSE);
    if (want_live_vis != cur_live_vis) {
      if (want_live_vis) {
        SetWindowPos(impl_->live_hwnd, impl_->hwnd, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                         SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
      } else {
        ShowWindow(impl_->live_hwnd, SW_HIDE);
      }
    } else if (want_live_vis &&
               GetWindow(impl_->live_hwnd, GW_HWNDPREV) != impl_->hwnd) {
      SetWindowPos(impl_->live_hwnd, impl_->hwnd, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                       SWP_NOOWNERZORDER);
    }
  }

  HRESULT hr = sd.dcomp_dev->Commit();
  if (FAILED(hr)) {
    impl_->release_dcomp_objects();
    return false;
  }
  return true;
}

HWND DCompWallpaperLayer::hwnd() const {
  return impl_ != nullptr ? impl_->hwnd : nullptr;
}

HWND DCompWallpaperLayer::live_hwnd() const {
  return impl_ != nullptr ? impl_->live_hwnd : nullptr;
}

bool DCompWallpaperLayer::is_active() const {
  return impl_ != nullptr && impl_->hwnd != nullptr &&
         impl_->root_visual != nullptr;
}

bool DCompWallpaperLayer::has_live_dwm_wallpaper() const {
  return impl_ != nullptr && impl_->live_dwm_active &&
         impl_->live_hwnd != nullptr;
}

void DCompWallpaperLayer::clear_live_dwm_wallpaper() {
  if (impl_ != nullptr)
    impl_->clear_live_dwm_thumbs();
}

void dcomp_wallpaper_clear_surface_cache() {
  shared_device().clear_caches();
}

void dcomp_wallpaper_shutdown() {
  shared_device().shutdown();
}

}  // namespace winome
