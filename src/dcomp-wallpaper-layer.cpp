// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Native DirectComposition GPU wallpaper card compositor for WINOME Overview.
// Dynamically loads d3d11.dll and dcomp.dll (zero new static imports, Plan 2B
// compliant) and gracefully falls back to Cairo if DComp is unavailable.

#include "dcomp-wallpaper-layer.h"
#include "host-utils.h"
#include "shell-layer-manager.h"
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
  IDCompositionSurface* shadow_pieces[8] = {};
  bool shadow_pieces_ready = false;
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
    for (int i = 0; i < 8; ++i)
      safe_release(shadow_pieces[i]);
    shadow_pieces_ready = false;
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

  // Generates 8 reusable premultiplied-alpha GPU surfaces (4 corners + 4 outer
  // edges) forming a seamless 9-slice soft Gaussian drop shadow around rounded
  // workspace cards (Items 23 & 47). Canonical texture layout (128x128):
  //   kOut = 28 (outer shadow bleed), kIn = 20 (corner radius), kMid = 32
  //   0=TL(48x48), 1=TR(48x48), 2=BL(48x48), 3=BR(48x48),
  //   4=T(32x28),  5=B(32x28),  6=L(28x32),  7=R(28x32).
  bool ensure_shadow_pieces() {
    if (shadow_pieces_ready)
      return true;
    if (dcomp_dev == nullptr)
      return false;

    constexpr int kSize = 128;
    constexpr float kIn = 20.0f;
    constexpr float kHalf = 36.0f;  // (128 - 2*28) / 2

    auto rounded_rect_sdf = [](float px, float py, float cx, float cy,
                               float hx, float hy, float rad) -> float {
      const float dx = std::abs(px - cx) - (hx - rad);
      const float dy = std::abs(py - cy) - (hy - rad);
      const float ox = std::max(dx, 0.0f);
      const float oy = std::max(dy, 0.0f);
      return std::sqrt(ox * ox + oy * oy) + std::min(std::max(dx, dy), 0.0f) - rad;
    };

    // 1. Rasterize slightly downward-shifted shadow emitter (+3px Y offset).
    std::vector<float> src(kSize * kSize, 0.0f);
    for (int y = 0; y < kSize; ++y) {
      for (int x = 0; x < kSize; ++x) {
        const float d = rounded_rect_sdf(x + 0.5f, y + 0.5f, 64.0f, 67.0f,
                                         kHalf, kHalf, kIn);
        src[y * kSize + x] = std::clamp(0.5f - d, 0.0f, 1.0f);
      }
    }

    // 2. Separable 1D Gaussian blur (sigma = 7.5, radius = 22).
    constexpr int kKR = 22;
    constexpr float kSigma = 7.5f;
    float kernel[2 * kKR + 1];
    float ksum = 0.0f;
    for (int i = -kKR; i <= kKR; ++i) {
      const float v = std::exp(-(i * i) / (2.0f * kSigma * kSigma));
      kernel[i + kKR] = v;
      ksum += v;
    }
    for (float& v : kernel)
      v /= ksum;

    std::vector<float> tmp(kSize * kSize, 0.0f);
    for (int y = 0; y < kSize; ++y) {
      for (int x = 0; x < kSize; ++x) {
        float acc = 0.0f;
        for (int k = -kKR; k <= kKR; ++k) {
          const int sx = std::clamp(x + k, 0, kSize - 1);
          acc += src[y * kSize + sx] * kernel[k + kKR];
        }
        tmp[y * kSize + x] = acc;
      }
    }
    std::vector<float> blur(kSize * kSize, 0.0f);
    for (int y = 0; y < kSize; ++y) {
      for (int x = 0; x < kSize; ++x) {
        float acc = 0.0f;
        for (int k = -kKR; k <= kKR; ++k) {
          const int sy = std::clamp(y + k, 0, kSize - 1);
          acc += tmp[sy * kSize + x] * kernel[k + kKR];
        }
        // Clear strictly inside the unshifted card rounded rect at exact
        // boundary (kHalf, kIn) with a 1px AA ramp so live DWM cards (which
        // composite shadow_root ABOVE corner spandrel masks) get zero wallpaper
        // darkening and a seamless shadow across all 4 rounded corners.
        const float inner_d = rounded_rect_sdf(
            x + 0.5f, y + 0.5f, 64.0f, 64.0f, kHalf, kHalf, kIn);
        const float outside_mask = std::clamp(inner_d + 0.5f, 0.0f, 1.0f);
        // Taper alpha cleanly to 0 at the 2px outer border to avoid hard edges.
        const float edge_dist = static_cast<float>(
            std::min({x, y, kSize - 1 - x, kSize - 1 - y}));
        const float border_fade = std::clamp(edge_dist / 3.0f, 0.0f, 1.0f);
        blur[y * kSize + x] =
            std::clamp(acc * 0.56f * outside_mask * border_fade, 0.0f, 1.0f);
      }
    }

    struct PieceRect { int x, y, w, h; };
    const PieceRect rects[8] = {
        {0, 0, 48, 48},       // 0: TL
        {80, 0, 48, 48},      // 1: TR
        {0, 80, 48, 48},      // 2: BL
        {80, 80, 48, 48},     // 3: BR
        {48, 0, 32, 28},      // 4: T
        {48, 100, 32, 28},    // 5: B
        {0, 48, 28, 32},      // 6: L
        {100, 48, 28, 32},    // 7: R
    };

    for (int i = 0; i < 8; ++i) {
      const auto& pr = rects[i];
      IDCompositionSurface* surf = nullptr;
      HRESULT hr = dcomp_dev->CreateSurface(
          static_cast<UINT>(pr.w), static_cast<UINT>(pr.h),
          DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &surf);
      if (FAILED(hr) || surf == nullptr) {
        for (int j = 0; j < 8; ++j)
          safe_release(shadow_pieces[j]);
        return false;
      }
      std::vector<uint8_t> px(static_cast<size_t>(pr.w * pr.h * 4), 0u);
      for (int y = 0; y < pr.h; ++y) {
        for (int x = 0; x < pr.w; ++x) {
          const float a = blur[(pr.y + y) * kSize + (pr.x + x)];
          const uint8_t alpha = static_cast<uint8_t>(
              std::clamp<int>(static_cast<int>(std::lround(a * 255.0f)), 0, 255));
          // Premultiplied black: B=0, G=0, R=0, A=alpha.
          px[(y * pr.w + x) * 4 + 3] = alpha;
        }
      }
      if (!upload_bgrx_to_surface(surf, px.data(), pr.w, pr.h, pr.w * 4)) {
        surf->Release();
        for (int j = 0; j < 8; ++j)
          safe_release(shadow_pieces[j]);
        return false;
      }
      shadow_pieces[i] = surf;
    }
    shadow_pieces_ready = true;
    return true;
  }

  IDCompositionSurface* get_or_upload_cairo(uint64_t key,
                                            cairo_surface_t* cs,
                                            bool repeat_tile,
                                            int tile_w,
                                            int tile_h,
                                            int source_w,
                                            int source_h,
                                            int* out_w,
                                            int* out_h) {
    if (cs == nullptr || dcomp_dev == nullptr)
      return nullptr;
    const int sw = cairo_image_surface_get_width(cs);
    const int sh = cairo_image_surface_get_height(cs);
    if (sw <= 0 || sh <= 0)
      return nullptr;

    const int eff_src_w = (source_w > 0) ? source_w : sw;
    const int eff_src_h = (source_h > 0) ? source_h : sh;
    const int dst_w = repeat_tile ? std::max(tile_w, sw) : sw;
    const int dst_h = repeat_tile ? std::max(tile_h, sh) : sh;
    uint64_t cache_key = key;
    if (cache_key == 0)
      cache_key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cs));
    if (repeat_tile) {
      cache_key ^= 0x54494C4500000000ULL ^
                   (static_cast<uint64_t>(dst_w) << 16) ^
                   static_cast<uint64_t>(dst_h) ^
                   (static_cast<uint64_t>(eff_src_w) << 40) ^
                   (static_cast<uint64_t>(eff_src_h) << 24);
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
        cairo_pattern_t* pat = cairo_get_source(cr);
        if (eff_src_w != sw || eff_src_h != sh) {
          cairo_matrix_t mat;
          cairo_matrix_init_scale(
              &mat, static_cast<double>(sw) / static_cast<double>(eff_src_w),
              static_cast<double>(sh) / static_cast<double>(eff_src_h));
          cairo_pattern_set_matrix(pat, &mat);
          cairo_pattern_set_filter(pat, CAIRO_FILTER_BILINEAR);
        }
        cairo_pattern_set_extend(pat, CAIRO_EXTEND_REPEAT);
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
  IDCompositionVisual* shadow_root = nullptr;
  IDCompositionEffectGroup* shadow_effect = nullptr;
  IDCompositionVisual* shadow_visuals[8] = {};
  IDCompositionVisual* clip_visual = nullptr;
  IDCompositionRectangleClip* clip = nullptr;
  IDCompositionVisual* bg_visual = nullptr;
  IDCompositionVisual* img_visual = nullptr;
  IDCompositionVisual* corner_visuals[4] = {};
  IDCompositionVisual* border_visuals[4] = {};
  bool attached = false;
  bool shadow_attached = false;
  bool shadow_above_clip = false;
  bool shadow_effect_attached = false;
  bool shadow_pieces_bound = false;
  bool shadow_piece_attached[8] = {};
  bool bg_attached = false;
  bool img_attached = false;
  bool corners_attached = false;
  bool border_attached = false;
  IDCompositionSurface* last_bg_surf = nullptr;
  IUnknown* last_img_surf = nullptr;
  uint32_t last_corner_rgb = 0xFFFFFFFFu;
  float last_shadow_alpha = -1.0f;
  float last_shadow_l = -1.0f;
  float last_shadow_t = -1.0f;
  float last_shadow_r = -1.0f;
  float last_shadow_b = -1.0f;
  float last_shadow_rad = -1.0f;
  float last_clip_l = -1.0f;
  float last_clip_t = -1.0f;
  float last_clip_r = -1.0f;
  float last_clip_b = -1.0f;
  float last_clip_rad = -1.0f;
  float last_bg_l = -1.0f;
  float last_bg_t = -1.0f;
  float last_bg_w = -1.0f;
  float last_bg_h = -1.0f;
  float last_img_sx = -1.0f;
  float last_img_sy = -1.0f;
  float last_img_tx = -1.0f;
  float last_img_ty = -1.0f;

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
    if (FAILED(dev->CreateVisual(&shadow_root)) ||
        FAILED(dev->CreateEffectGroup(&shadow_effect)) ||
        FAILED(dev->CreateVisual(&clip_visual)) ||
        FAILED(dev->CreateRectangleClip(&clip)) ||
        FAILED(dev->CreateVisual(&bg_visual)) ||
        FAILED(dev->CreateVisual(&img_visual))) {
      destroy();
      return false;
    }
    // All 8 9-slice shadow pieces are geometrically disjoint (zero overlap).
    // Set DCOMPOSITION_OPACITY_MODE_MULTIPLY on shadow_root so DWM multiplies
    // opacity directly into each leaf sprite in the hardware shader instead of
    // allocating a full-card-size offscreen intermediate render target (~5-8MB
    // per card) on every animation frame!
    IDCompositionVisual2* shadow_root2 = nullptr;
    if (SUCCEEDED(shadow_root->QueryInterface(
            __uuidof(IDCompositionVisual2),
            reinterpret_cast<void**>(&shadow_root2))) &&
        shadow_root2 != nullptr) {
      shadow_root2->SetOpacityMode(DCOMPOSITION_OPACITY_MODE_MULTIPLY);
      shadow_root2->Release();
    }
    for (int i = 0; i < 8; ++i) {
      if (FAILED(dev->CreateVisual(&shadow_visuals[i]))) {
        destroy();
        return false;
      }
      shadow_visuals[i]->SetBitmapInterpolationMode(
          DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
      // Shadow surfaces already fade smoothly to alpha=0 along outer edges;
      // HARD border mode avoids redundant per-edge AA shaders & tile seams.
      shadow_visuals[i]->SetBorderMode(DCOMPOSITION_BORDER_MODE_HARD);
      shadow_piece_attached[i] = false;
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
    for (int i = 0; i < 8; ++i)
      safe_release(shadow_visuals[i]);
    safe_release(shadow_effect);
    safe_release(shadow_root);
    for (int i = 0; i < 4; ++i) {
      safe_release(corner_visuals[i]);
      safe_release(border_visuals[i]);
    }
    safe_release(img_visual);
    safe_release(bg_visual);
    safe_release(clip);
    safe_release(clip_visual);
    attached = false;
    shadow_attached = false;
    shadow_above_clip = false;
    shadow_effect_attached = false;
    shadow_pieces_bound = false;
    for (int i = 0; i < 8; ++i)
      shadow_piece_attached[i] = false;
    bg_attached = false;
    img_attached = false;
    corners_attached = false;
    border_attached = false;
    last_bg_surf = nullptr;
    last_img_surf = nullptr;
    last_corner_rgb = 0xFFFFFFFFu;
    last_shadow_alpha = -1.0f;
    last_shadow_l = -1.0f;
    last_shadow_t = -1.0f;
    last_shadow_r = -1.0f;
    last_shadow_b = -1.0f;
    last_shadow_rad = -1.0f;
    last_clip_l = -1.0f;
    last_clip_t = -1.0f;
    last_clip_r = -1.0f;
    last_clip_b = -1.0f;
    last_clip_rad = -1.0f;
    last_bg_l = -1.0f;
    last_bg_t = -1.0f;
    last_bg_w = -1.0f;
    last_bg_h = -1.0f;
    last_img_sx = -1.0f;
    last_img_sy = -1.0f;
    last_img_tx = -1.0f;
    last_img_ty = -1.0f;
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
  // Permanent bottom-to-top Z-order containers under root_visual (#62 Stage 3):
  //   ag_layer (App Grid) < th_layer (Workspace Thumbnails) < cards_layer
  //   (Workspace Cards + Shadows) < chrome_layer (reserved top anchor).
  // Guarantees visual ordering can never invert regardless of attach order.
  IDCompositionVisual* ag_layer = nullptr;
  IDCompositionVisual* th_layer = nullptr;
  IDCompositionVisual* cards_layer = nullptr;
  IDCompositionVisual* chrome_layer = nullptr;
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

  // Hardware-accelerated App Grid & Thumbs transition overlays (placed behind
  // workspace cards in root_visual so expanding workspace cards naturally
  // occlude them on GPU with zero full-screen GTK4 Cairo CPU repaints).
  IDCompositionVisual* ag_clip_visual = nullptr;
  IDCompositionRectangleClip* ag_clip = nullptr;
  IDCompositionVisual* ag_img_visual = nullptr;
  IDCompositionEffectGroup* ag_effect = nullptr;
  IDCompositionSurface* ag_surface = nullptr;
  int ag_surf_w = 0;
  int ag_surf_h = 0;
  uint64_t ag_surf_ver = 0;
  bool ag_attached = false;
  bool ag_effect_attached = false;
  float ag_last_alpha = -1.0f;

  IDCompositionVisual* th_visual = nullptr;
  IDCompositionEffectGroup* th_effect = nullptr;
  IDCompositionSurface* th_surface = nullptr;
  int th_surf_w = 0;
  int th_surf_h = 0;
  uint64_t th_surf_ver = 0;
  bool th_attached = false;
  bool th_effect_attached = false;
  float th_last_alpha = -1.0f;

  struct ThumbCornerMaskSlot {
    IDCompositionVisual* corners[4] = {};
    bool attached = false;
    uint32_t last_rgb = 0xFFFFFFFFu;
    float l = -1.0f;
    float t = -1.0f;
    float r = -1.0f;
    float b = -1.0f;
    float rad = -1.0f;

    bool init(IDCompositionDevice* dev) {
      if (dev == nullptr)
        return false;
      for (int c = 0; c < 4; ++c) {
        if (FAILED(dev->CreateVisual(&corners[c]))) {
          destroy();
          return false;
        }
        corners[c]->SetBitmapInterpolationMode(
            DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
        corners[c]->SetBorderMode(DCOMPOSITION_BORDER_MODE_HARD);
      }
      return true;
    }

    void destroy() {
      for (int c = 0; c < 4; ++c)
        safe_release(corners[c]);
      attached = false;
      last_rgb = 0xFFFFFFFFu;
      l = t = r = b = rad = -1.0f;
    }
  };
  std::vector<ThumbCornerMaskSlot> thumb_corner_slots;

  void release_dcomp_objects() {
    for (auto& s : slots)
      s.destroy();
    slots.clear();
    for (auto& ts : thumb_corner_slots)
      ts.destroy();
    thumb_corner_slots.clear();
    safe_release(ag_surface);
    safe_release(ag_effect);
    safe_release(ag_img_visual);
    safe_release(ag_clip);
    safe_release(ag_clip_visual);
    ag_surf_w = 0;
    ag_surf_h = 0;
    ag_surf_ver = 0;
    ag_attached = false;
    ag_effect_attached = false;
    ag_last_alpha = -1.0f;
    safe_release(th_surface);
    safe_release(th_effect);
    safe_release(th_visual);
    th_surf_w = 0;
    th_surf_h = 0;
    th_surf_ver = 0;
    th_attached = false;
    th_effect_attached = false;
    th_last_alpha = -1.0f;
    safe_release(live_gpu_surface);
    live_gpu_w = 0;
    live_gpu_h = 0;
    live_gpu_seq = 0;
    safe_release(live_surface);
    live_w = 0;
    live_h = 0;
    live_seq = 0;
    safe_release(chrome_layer);
    safe_release(cards_layer);
    safe_release(th_layer);
    safe_release(ag_layer);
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

  void sync_live_hwnd_cloak_to_parent() {
    if (live_hwnd == nullptr || hwnd == nullptr)
      return;
    DWORD parent_cloaked = 0;
    DWORD live_cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &parent_cloaked,
                                        sizeof(parent_cloaked))) &&
        SUCCEEDED(DwmGetWindowAttribute(live_hwnd, DWMWA_CLOAKED, &live_cloaked,
                                        sizeof(live_cloaked)))) {
      const bool parent_app_cloaked = (parent_cloaked & 0x1u) != 0;
      const bool live_app_cloaked = (live_cloaked & 0x1u) != 0;
      if (parent_app_cloaked != live_app_cloaked) {
        BOOL c = parent_app_cloaked ? TRUE : FALSE;
        DwmSetWindowAttribute(live_hwnd, DWMWA_CLOAK, &c, sizeof(c));
      }
    }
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
      FAILED(sd.dcomp_dev->CreateEffectGroup(&impl_->root_effect)) ||
      FAILED(sd.dcomp_dev->CreateVisual(&impl_->ag_layer)) ||
      FAILED(sd.dcomp_dev->CreateVisual(&impl_->th_layer)) ||
      FAILED(sd.dcomp_dev->CreateVisual(&impl_->cards_layer)) ||
      FAILED(sd.dcomp_dev->CreateVisual(&impl_->chrome_layer))) {
    impl_->destroy_all();
    return false;
  }
  // DirectComposition AddVisual(v, insertAbove, ref):
  //   ref == nullptr, insertAbove == TRUE  -> bottommost (below all siblings)
  //   ref == nullptr, insertAbove == FALSE -> topmost (above all siblings)
  //   ref != nullptr, insertAbove == TRUE  -> directly ABOVE ref
  //   ref != nullptr, insertAbove == FALSE -> directly BELOW ref
  impl_->root_visual->AddVisual(impl_->ag_layer, TRUE, nullptr);
  impl_->root_visual->AddVisual(impl_->th_layer, TRUE, impl_->ag_layer);
  impl_->root_visual->AddVisual(impl_->cards_layer, TRUE, impl_->th_layer);
  impl_->root_visual->AddVisual(impl_->chrome_layer, TRUE, impl_->cards_layer);
  impl_->root_effect->SetOpacity(impl_->opacity);
  if (impl_->opacity < 0.999f) {
    impl_->root_visual->SetEffect(impl_->root_effect);
    impl_->effect_attached = true;
  } else {
    impl_->effect_attached = false;
  }
  // Pre-warm the 128x128 9-slice Gaussian shadow surfaces once at layer
  // creation so the first interactive Overview open never pays blur cost.
  sd.ensure_shadow_pieces();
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
          impl_->sync_live_hwnd_cloak_to_parent();
          SetWindowPos(impl_->live_hwnd, impl_->hwnd, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                           SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
        } else {
          ShowWindow(impl_->live_hwnd, SW_HIDE);
        }
      } else if (want_live_vis) {
        impl_->sync_live_hwnd_cloak_to_parent();
        if (GetWindow(impl_->live_hwnd, GW_HWNDPREV) != impl_->hwnd) {
          SetWindowPos(impl_->live_hwnd, impl_->hwnd, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                           SWP_NOOWNERZORDER);
        }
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
      impl_->sync_live_hwnd_cloak_to_parent();
      SetWindowPos(impl_->live_hwnd, impl_->hwnd, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                       SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    }
  } else {
    // Hide live_hwnd BEFORE (or atomically with) hwnd (dcomp_hwnd): dcomp_hwnd
    // hosts all app window DWM thumbnails while live_hwnd sits directly below
    // it as a WS_EX_TOPMOST fullscreen live wallpaper. Hiding dcomp_hwnd first
    // would expose live_hwnd's fullscreen wallpaper on top of all desktop
    // windows for 1 frame whenever a DWM VBlank lands between the two calls.
    constexpr UINT kHideFlags = SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE |
                                SWP_NOZORDER | SWP_NOACTIVATE |
                                SWP_NOOWNERZORDER;
    const bool hide_live =
        (impl_->live_hwnd != nullptr && IsWindowVisible(impl_->live_hwnd));
    const bool hide_main = (IsWindowVisible(impl_->hwnd) != FALSE);
    if (hide_live && hide_main) {
      HDWP hdwp = BeginDeferWindowPos(2);
      if (hdwp != nullptr)
        hdwp = DeferWindowPos(hdwp, impl_->live_hwnd, nullptr, 0, 0, 0, 0,
                              kHideFlags);
      if (hdwp != nullptr)
        hdwp = DeferWindowPos(hdwp, impl_->hwnd, nullptr, 0, 0, 0, 0,
                              kHideFlags);
      if (hdwp == nullptr || !EndDeferWindowPos(hdwp)) {
        ShowWindow(impl_->live_hwnd, SW_HIDE);
        ShowWindow(impl_->hwnd, SW_HIDE);
      }
    } else {
      if (impl_->live_hwnd != nullptr)
        ShowWindow(impl_->live_hwnd, SW_HIDE);
      ShowWindow(impl_->hwnd, SW_HIDE);
    }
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

bool DCompWallpaperLayer::update_cards(const std::vector<DCompCardDesc>& cards,
                                       bool commit) {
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
    if (slot.shadow_attached) {
      impl_->cards_layer->RemoveVisual(slot.shadow_root);
      slot.shadow_attached = false;
    }
    if (slot.attached) {
      impl_->cards_layer->RemoveVisual(slot.clip_visual);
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
      if (slot.shadow_attached) {
        impl_->cards_layer->RemoveVisual(slot.shadow_root);
        slot.shadow_attached = false;
      }
      if (slot.attached) {
        impl_->cards_layer->RemoveVisual(slot.clip_visual);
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
      // FALSE + nullptr inserts at the TOP of cards_layer (above all earlier
      // workspace cards, and strictly above th_layer & ag_layer).
      impl_->cards_layer->AddVisual(slot.clip_visual, FALSE, nullptr);
      slot.attached = true;
    }

    // Check native DWM live-wallpaper path (e.g. WorkerW hosting Wallpaper Engine).
    bool using_live_dwm = false;
    float live_dl = card.left;
    float live_dt = card.top;
    float live_dr = card.right;
    float live_db = card.bottom;
    if (card.live_dwm_hwnd != nullptr && IsWindow(card.live_dwm_hwnd) &&
        impl_->ensure_live_hwnd()) {
      auto register_live_thumb = [&]() {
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
      };
      if (slot.live_thumb == nullptr ||
          slot.live_thumb_source != card.live_dwm_hwnd) {
        register_live_thumb();
      } else {
        // Refresh source size if the host window resized (e.g. display rotation)
        // or the engine recreated its swapchain/surface.
        const LONG hw = card.live_dwm_host_rect.right - card.live_dwm_host_rect.left;
        const LONG hh = card.live_dwm_host_rect.bottom - card.live_dwm_host_rect.top;
        if ((hw > 0 && std::abs(hw - slot.live_thumb_src_size.cx) > 2) ||
            (hh > 0 && std::abs(hh - slot.live_thumb_src_size.cy) > 2)) {
          SIZE sz{};
          if (SUCCEEDED(DwmQueryThumbnailSourceSize(slot.live_thumb, &sz)) &&
              sz.cx > 0 && sz.cy > 0) {
            slot.live_thumb_src_size = sz;
          } else {
            register_live_thumb();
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
        bool thumb_ok = true;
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
          HRESULT hr_upd = DwmUpdateThumbnailProperties(slot.live_thumb, &p);
          if (FAILED(hr_upd)) {
            // Live engine HWND recreated or lost thumbnail: retry once; if it
            // still fails, fall back cleanly to static wallpaper instead of
            // detaching bg/img visuals and showing a black screen.
            register_live_thumb();
            if (slot.live_thumb != nullptr) {
              hr_upd = DwmUpdateThumbnailProperties(slot.live_thumb, &p);
            }
          }
          if (SUCCEEDED(hr_upd) && slot.live_thumb != nullptr) {
            slot.live_thumb_visible = want_vis;
            slot.live_thumb_last_dest = eff_dest;
            slot.live_thumb_last_src = eff_src;
            slot.live_thumb_last_opacity = live_op;
          } else {
            slot.unregister_live_thumb();
            thumb_ok = false;
          }
        }
        if (thumb_ok) {
          using_live_dwm = true;
          any_live_dwm = true;
        }
      }
      if (using_live_dwm) {
        const RECT dst_rc{
            static_cast<LONG>(std::lround(card.left)),
            static_cast<LONG>(std::lround(card.top)),
            static_cast<LONG>(std::lround(card.right)),
            static_cast<LONG>(std::lround(card.bottom)),
        };

        // Keep clip_visual aligned to the exact integer card rect so antialiased
        // corner masks & optional highlight borders align seamlessly with DWM.
        const float dl = static_cast<float>(dst_rc.left);
        const float dt = static_cast<float>(dst_rc.top);
        const float dr = static_cast<float>(dst_rc.right);
        const float db = static_cast<float>(dst_rc.bottom);
        live_dl = dl;
        live_dt = dt;
        live_dr = dr;
        live_db = db;
        const float dcw = std::max(dr - dl, 0.0f);
        const float dch = std::max(db - dt, 0.0f);
        if (std::abs(slot.last_clip_l - dl) > 0.05f ||
            std::abs(slot.last_clip_t - dt) > 0.05f ||
            std::abs(slot.last_clip_r - dr) > 0.05f ||
            std::abs(slot.last_clip_b - db) > 0.05f ||
            std::abs(slot.last_clip_rad) > 0.05f) {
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
          slot.last_clip_l = dl;
          slot.last_clip_t = dt;
          slot.last_clip_r = dr;
          slot.last_clip_b = db;
          slot.last_clip_rad = 0.0f;
        }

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
              slot.clip_visual->AddVisual(slot.corner_visuals[c], FALSE, nullptr);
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

      // Hardware rounded-rectangle clip in physical monitor pixels (dirty-cached).
      const float r = clamp_dcomp_corner_radius(card.radius_px, cw, ch);
      if (std::abs(slot.last_clip_l - card.left) > 0.05f ||
          std::abs(slot.last_clip_t - card.top) > 0.05f ||
          std::abs(slot.last_clip_r - card.right) > 0.05f ||
          std::abs(slot.last_clip_b - card.bottom) > 0.05f ||
          std::abs(slot.last_clip_rad - r) > 0.05f) {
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
        slot.last_clip_l = card.left;
        slot.last_clip_t = card.top;
        slot.last_clip_r = card.right;
        slot.last_clip_b = card.bottom;
        slot.last_clip_rad = r;
      }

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
                                          card.source_w, card.source_h,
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
          if (std::abs(slot.last_bg_l - card.left) > 0.05f ||
              std::abs(slot.last_bg_t - card.top) > 0.05f ||
              std::abs(slot.last_bg_w - cw) > 0.05f ||
              std::abs(slot.last_bg_h - ch) > 0.05f) {
            D2D_MATRIX_3X2_F bg_mat = {cw, 0.0f, 0.0f, ch, card.left, card.top};
            slot.bg_visual->SetTransform(bg_mat);
            slot.last_bg_l = card.left;
            slot.last_bg_t = card.top;
            slot.last_bg_w = cw;
            slot.last_bg_h = ch;
          }
          if (!slot.bg_attached) {
            slot.clip_visual->AddVisual(
                slot.bg_visual, slot.img_attached ? FALSE : TRUE,
                slot.img_attached ? slot.img_visual : nullptr);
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
        if (std::abs(slot.last_img_sx - tf.sx) > 1e-5f ||
            std::abs(slot.last_img_sy - tf.sy) > 1e-5f ||
            std::abs(slot.last_img_tx - tf.tx) > 0.05f ||
            std::abs(slot.last_img_ty - tf.ty) > 0.05f) {
          D2D_MATRIX_3X2_F mat = {tf.sx, 0.0f, 0.0f, tf.sy, tf.tx, tf.ty};
          slot.img_visual->SetTransform(mat);
          slot.last_img_sx = tf.sx;
          slot.last_img_sy = tf.sy;
          slot.last_img_tx = tf.tx;
          slot.last_img_ty = tf.ty;
        }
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

    // 9-slice premultiplied-alpha GPU outer shadow (Items 23 & 47).
    // For native DWM live wallpaper cards, composite shadow_root ABOVE
    // clip_visual so the shadow wraps smoothly across the opaque #222226
    // corner spandrel masks (preventing a flat right-angle notch at all 4
    // corners). For static hardware-clipped cards, keep shadow_root BELOW
    // clip_visual.
    {
      const float sl = using_live_dwm ? live_dl : card.left;
      const float st = using_live_dwm ? live_dt : card.top;
      const float sr = using_live_dwm ? live_dr : card.right;
      const float sb = using_live_dwm ? live_db : card.bottom;
      const float scw = std::max(sr - sl, 0.0f);
      const float sch = std::max(sb - st, 0.0f);
      const float shadow_r = clamp_dcomp_corner_radius(card.radius_px, scw, sch);
      const float clamped_sa = std::clamp(card.shadow_alpha, 0.0f, 1.0f);
      const bool card_covers_viewport =
          (sl <= 0.5f && st <= 0.5f &&
           sr >= static_cast<float>(mon_w) - 0.5f &&
           sb >= static_cast<float>(mon_h) - 0.5f);
      if (!card_covers_viewport && clamped_sa > 0.01f && shadow_r > 0.5f &&
          sd.ensure_shadow_pieces()) {
        if (!slot.shadow_pieces_bound) {
          for (int p = 0; p < 8; ++p)
            slot.shadow_visuals[p]->SetContent(sd.shadow_pieces[p]);
          slot.shadow_pieces_bound = true;
        }
        if (clamped_sa >= 0.996f) {
          if (slot.shadow_effect_attached) {
            slot.shadow_root->SetEffect(nullptr);
            slot.shadow_effect_attached = false;
          }
          slot.last_shadow_alpha = 1.0f;
        } else {
          if (std::abs(slot.last_shadow_alpha - clamped_sa) > 0.004f) {
            slot.shadow_effect->SetOpacity(clamped_sa);
            slot.last_shadow_alpha = clamped_sa;
          }
          if (!slot.shadow_effect_attached) {
            slot.shadow_root->SetEffect(slot.shadow_effect);
            slot.shadow_effect_attached = true;
          }
        }
        const bool geom_changed =
            std::abs(slot.last_shadow_l - sl) > 0.05f ||
            std::abs(slot.last_shadow_t - st) > 0.05f ||
            std::abs(slot.last_shadow_r - sr) > 0.05f ||
            std::abs(slot.last_shadow_b - sb) > 0.05f ||
            std::abs(slot.last_shadow_rad - shadow_r) > 0.05f;
        if (geom_changed) {
          const float s = shadow_r / 20.0f;
          const float out = 28.0f * s;
          const float corner_sz = 48.0f * s;
          const float mid_w = std::max(0.0f, scw - 2.0f * shadow_r);
          const float mid_h = std::max(0.0f, sch - 2.0f * shadow_r);
          const float sx_edge = mid_w / 32.0f;
          const float sy_edge = mid_h / 32.0f;
          const float vw = static_cast<float>(mon_w);
          const float vh = static_cast<float>(mon_h);
          struct PieceBox {
            D2D_MATRIX_3X2_F mat;
            float l, t, r, b;
          };
          const PieceBox pieces[8] = {
              {{s, 0.0f, 0.0f, s, sl - out, st - out},
               sl - out, st - out,
               sl - out + corner_sz, st - out + corner_sz},
              {{s, 0.0f, 0.0f, s, sr - shadow_r, st - out},
               sr - shadow_r, st - out,
               sr - shadow_r + corner_sz, st - out + corner_sz},
              {{s, 0.0f, 0.0f, s, sl - out, sb - shadow_r},
               sl - out, sb - shadow_r,
               sl - out + corner_sz, sb - shadow_r + corner_sz},
              {{s, 0.0f, 0.0f, s, sr - shadow_r, sb - shadow_r},
               sr - shadow_r, sb - shadow_r,
               sr - shadow_r + corner_sz, sb - shadow_r + corner_sz},
              {{sx_edge, 0.0f, 0.0f, s, sl + shadow_r, st - out},
               sl + shadow_r, st - out,
               sl + shadow_r + mid_w, st},
              {{sx_edge, 0.0f, 0.0f, s, sl + shadow_r, sb},
               sl + shadow_r, sb,
               sl + shadow_r + mid_w, sb + out},
              {{s, 0.0f, 0.0f, sy_edge, sl - out, st + shadow_r},
               sl - out, st + shadow_r,
               sl, st + shadow_r + mid_h},
              {{s, 0.0f, 0.0f, sy_edge, sr, st + shadow_r},
               sr, st + shadow_r,
               sr + out, st + shadow_r + mid_h},
          };
          for (int p = 0; p < 8; ++p) {
            const auto& pb = pieces[p];
            const bool vis =
                (pb.r > 0.0f && pb.l < vw && pb.b > 0.0f && pb.t < vh &&
                 pb.r > pb.l + 0.1f && pb.b > pb.t + 0.1f);
            if (vis) {
              slot.shadow_visuals[p]->SetTransform(pb.mat);
              if (!slot.shadow_piece_attached[p]) {
                slot.shadow_root->AddVisual(slot.shadow_visuals[p], FALSE, nullptr);
                slot.shadow_piece_attached[p] = true;
              }
            } else if (slot.shadow_piece_attached[p]) {
              slot.shadow_root->RemoveVisual(slot.shadow_visuals[p]);
              slot.shadow_piece_attached[p] = false;
            }
          }
          slot.last_shadow_l = sl;
          slot.last_shadow_t = st;
          slot.last_shadow_r = sr;
          slot.last_shadow_b = sb;
          slot.last_shadow_rad = shadow_r;
        }
        const bool want_above = dcomp_card_shadow_above_clip(using_live_dwm);
        if (slot.shadow_attached && slot.shadow_above_clip != want_above) {
          impl_->cards_layer->RemoveVisual(slot.shadow_root);
          slot.shadow_attached = false;
        }
        if (!slot.shadow_attached) {
          impl_->cards_layer->AddVisual(
              slot.shadow_root, want_above ? TRUE : FALSE, slot.clip_visual);
          slot.shadow_attached = true;
          slot.shadow_above_clip = want_above;
        }
      } else if (slot.shadow_attached) {
        impl_->cards_layer->RemoveVisual(slot.shadow_root);
        slot.shadow_attached = false;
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
            slot.clip_visual->AddVisual(slot.border_visuals[e], FALSE, nullptr);
        }
        slot.border_attached = true;
      }
    } else if (slot.border_attached) {
      for (int e = 0; e < 4; ++e)
        slot.clip_visual->RemoveVisual(slot.border_visuals[e]);
      slot.border_attached = false;
    }
  }

  // Keep live_hwnd continuously visible while Overview is visible and any slot
  // still holds a registered live-wallpaper DWM thumbnail so transient
  // off-screen frames during rapid touch workspace switching or peeking never
  // thrash SW_HIDE -> SW_SHOWWINDOW (which causes a 1-frame DWM rebind black
  // flash).
  bool any_live_thumb_registered = any_live_dwm;
  if (!any_live_thumb_registered) {
    for (const auto& s : impl_->slots) {
      if (s.live_thumb != nullptr) {
        any_live_thumb_registered = true;
        break;
      }
    }
  }
  impl_->live_dwm_active = any_live_thumb_registered;
  if (impl_->live_hwnd != nullptr) {
    const bool want_live_vis = (impl_->visible && any_live_thumb_registered);
    const bool cur_live_vis = (IsWindowVisible(impl_->live_hwnd) != FALSE);
    if (want_live_vis != cur_live_vis) {
      if (want_live_vis) {
        impl_->sync_live_hwnd_cloak_to_parent();
        SetWindowPos(impl_->live_hwnd, impl_->hwnd, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                         SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
      } else {
        ShowWindow(impl_->live_hwnd, SW_HIDE);
      }
    } else if (want_live_vis) {
      impl_->sync_live_hwnd_cloak_to_parent();
      if (GetWindow(impl_->live_hwnd, GW_HWNDPREV) != impl_->hwnd) {
        SetWindowPos(impl_->live_hwnd, impl_->hwnd, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE |
                         SWP_NOOWNERZORDER);
      }
    }
  }

  if (commit) {
    HRESULT hr = sd.dcomp_dev->Commit();
    if (FAILED(hr)) {
      impl_->release_dcomp_objects();
      return false;
    }
  }
  return true;
}

bool DCompWallpaperLayer::preupload_app_grid_overlay(
    cairo_surface_t* cairo_surface,
    uint64_t surface_version) {
  if (impl_ == nullptr || impl_->hwnd == nullptr ||
      impl_->ag_layer == nullptr || cairo_surface == nullptr) {
    return false;
  }
  auto& sd = shared_device();
  if (!sd.ensure_ready() || sd.dcomp_dev == nullptr)
    return false;

  const int sw = cairo_image_surface_get_width(cairo_surface);
  const int sh = cairo_image_surface_get_height(cairo_surface);
  const int stride = cairo_image_surface_get_stride(cairo_surface);
  const uint8_t* data = cairo_image_surface_get_data(cairo_surface);
  if (sw <= 0 || sh <= 0 || stride <= 0 || data == nullptr)
    return false;

  if (impl_->ag_clip_visual == nullptr) {
    if (FAILED(sd.dcomp_dev->CreateVisual(&impl_->ag_clip_visual)) ||
        FAILED(sd.dcomp_dev->CreateRectangleClip(&impl_->ag_clip)) ||
        FAILED(sd.dcomp_dev->CreateVisual(&impl_->ag_img_visual)) ||
        FAILED(sd.dcomp_dev->CreateEffectGroup(&impl_->ag_effect))) {
      safe_release(impl_->ag_effect);
      safe_release(impl_->ag_img_visual);
      safe_release(impl_->ag_clip);
      safe_release(impl_->ag_clip_visual);
      return false;
    }
    impl_->ag_clip_visual->SetClip(impl_->ag_clip);
    impl_->ag_img_visual->SetBitmapInterpolationMode(
        DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
    IDCompositionVisual2* v2 = nullptr;
    if (SUCCEEDED(impl_->ag_img_visual->QueryInterface(
            __uuidof(IDCompositionVisual2),
            reinterpret_cast<void**>(&v2))) &&
        v2 != nullptr) {
      v2->SetOpacityMode(DCOMPOSITION_OPACITY_MODE_MULTIPLY);
      v2->Release();
    }
    impl_->ag_clip_visual->AddVisual(impl_->ag_img_visual, FALSE, nullptr);
  }

  if (impl_->ag_surface == nullptr || impl_->ag_surf_w != sw ||
      impl_->ag_surf_h != sh) {
    safe_release(impl_->ag_surface);
    impl_->ag_surf_w = 0;
    impl_->ag_surf_h = 0;
    impl_->ag_surf_ver = 0;
    HRESULT hr = sd.dcomp_dev->CreateSurface(
        static_cast<UINT>(sw), static_cast<UINT>(sh),
        DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED,
        &impl_->ag_surface);
    if (FAILED(hr) || impl_->ag_surface == nullptr)
      return false;
    impl_->ag_surf_w = sw;
    impl_->ag_surf_h = sh;
    impl_->ag_img_visual->SetContent(impl_->ag_surface);
  }

  if (impl_->ag_surf_ver != surface_version || surface_version == 0) {
    cairo_surface_flush(cairo_surface);
    if (!sd.upload_bgrx_to_surface(impl_->ag_surface, data, sw, sh, stride))
      return false;
    impl_->ag_surf_ver = surface_version;
  }
  return true;
}

bool DCompWallpaperLayer::preupload_thumbs_overlay(
    cairo_surface_t* cairo_surface,
    uint64_t surface_version) {
  if (impl_ == nullptr || impl_->hwnd == nullptr ||
      impl_->th_layer == nullptr || cairo_surface == nullptr) {
    return false;
  }
  auto& sd = shared_device();
  if (!sd.ensure_ready() || sd.dcomp_dev == nullptr)
    return false;

  const int sw = cairo_image_surface_get_width(cairo_surface);
  const int sh = cairo_image_surface_get_height(cairo_surface);
  const int stride = cairo_image_surface_get_stride(cairo_surface);
  const uint8_t* data = cairo_image_surface_get_data(cairo_surface);
  if (sw <= 0 || sh <= 0 || stride <= 0 || data == nullptr)
    return false;

  if (impl_->th_visual == nullptr) {
    if (FAILED(sd.dcomp_dev->CreateVisual(&impl_->th_visual)) ||
        FAILED(sd.dcomp_dev->CreateEffectGroup(&impl_->th_effect))) {
      safe_release(impl_->th_effect);
      safe_release(impl_->th_visual);
      return false;
    }
    impl_->th_visual->SetBitmapInterpolationMode(
        DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
    IDCompositionVisual2* v2 = nullptr;
    if (SUCCEEDED(impl_->th_visual->QueryInterface(
            __uuidof(IDCompositionVisual2),
            reinterpret_cast<void**>(&v2))) &&
        v2 != nullptr) {
      v2->SetOpacityMode(DCOMPOSITION_OPACITY_MODE_MULTIPLY);
      v2->Release();
    }
  }

  if (impl_->th_surface == nullptr || impl_->th_surf_w != sw ||
      impl_->th_surf_h != sh) {
    safe_release(impl_->th_surface);
    impl_->th_surf_w = 0;
    impl_->th_surf_h = 0;
    impl_->th_surf_ver = 0;
    HRESULT hr = sd.dcomp_dev->CreateSurface(
        static_cast<UINT>(sw), static_cast<UINT>(sh),
        DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED,
        &impl_->th_surface);
    if (FAILED(hr) || impl_->th_surface == nullptr)
      return false;
    impl_->th_surf_w = sw;
    impl_->th_surf_h = sh;
    impl_->th_visual->SetContent(impl_->th_surface);
  }

  if (impl_->th_surf_ver != surface_version || surface_version == 0) {
    cairo_surface_flush(cairo_surface);
    if (!sd.upload_bgrx_to_surface(impl_->th_surface, data, sw, sh, stride))
      return false;
    impl_->th_surf_ver = surface_version;
  }
  return true;
}

bool DCompWallpaperLayer::set_app_grid_overlay(cairo_surface_t* cairo_surface,
                                               uint64_t surface_version,
                                               float clip_x,
                                               float clip_y,
                                               float clip_w,
                                               float clip_h,
                                               float slide_y_px,
                                               float opacity,
                                               bool commit) {
  if (impl_ == nullptr || impl_->hwnd == nullptr ||
      impl_->ag_layer == nullptr) {
    return false;
  }
  const float alpha = std::clamp(opacity, 0.0f, 1.0f);
  if (cairo_surface == nullptr || clip_w <= 0.5f || clip_h <= 0.5f ||
      alpha <= 0.004f) {
    clear_app_grid_overlay(commit);
    return true;
  }
  if (!preupload_app_grid_overlay(cairo_surface, surface_version))
    return false;
  auto& sd = shared_device();
  if (sd.dcomp_dev == nullptr)
    return false;

  const int sw = impl_->ag_surf_w;
  const int sh = impl_->ag_surf_h;
  if (sw <= 0 || sh <= 0)
    return false;

  impl_->ag_clip->SetLeft(clip_x);
  impl_->ag_clip->SetTop(clip_y);
  impl_->ag_clip->SetRight(clip_x + clip_w);
  impl_->ag_clip->SetBottom(clip_y + clip_h);

  const float sx = clip_w / static_cast<float>(sw);
  const float sy = clip_h / static_cast<float>(sh);
  const D2D_MATRIX_3X2_F mat = {sx, 0.0f, 0.0f, sy, clip_x,
                                clip_y + slide_y_px};
  impl_->ag_img_visual->SetTransform(mat);

  if (alpha >= 0.996f) {
    if (impl_->ag_effect_attached) {
      impl_->ag_img_visual->SetEffect(nullptr);
      impl_->ag_effect_attached = false;
    }
    impl_->ag_last_alpha = 1.0f;
  } else {
    if (std::abs(impl_->ag_last_alpha - alpha) > 0.002f) {
      impl_->ag_effect->SetOpacity(alpha);
      impl_->ag_last_alpha = alpha;
    }
    if (!impl_->ag_effect_attached) {
      impl_->ag_img_visual->SetEffect(impl_->ag_effect);
      impl_->ag_effect_attached = true;
    }
  }

  if (!impl_->ag_attached) {
    // Attach inside dedicated bottommost ag_layer (architecturally guaranteed
    // strictly below th_layer and cards_layer).
    impl_->ag_layer->AddVisual(impl_->ag_clip_visual, FALSE, nullptr);
    impl_->ag_attached = true;
  }

  if (commit)
    return SUCCEEDED(sd.dcomp_dev->Commit());
  return true;
}

void DCompWallpaperLayer::clear_app_grid_overlay(bool commit) {
  if (impl_ == nullptr || !impl_->ag_attached || impl_->ag_layer == nullptr)
    return;
  impl_->ag_layer->RemoveVisual(impl_->ag_clip_visual);
  impl_->ag_attached = false;
  if (commit) {
    auto& sd = shared_device();
    if (sd.dcomp_dev != nullptr)
      sd.dcomp_dev->Commit();
  }
}

bool DCompWallpaperLayer::set_thumbs_overlay(cairo_surface_t* cairo_surface,
                                             uint64_t surface_version,
                                             float dst_x,
                                             float dst_y,
                                             float dst_w,
                                             float dst_h,
                                             float scale,
                                             float translate_y_px,
                                             float opacity,
                                             bool commit) {
  if (impl_ == nullptr || impl_->hwnd == nullptr ||
      impl_->th_layer == nullptr) {
    return false;
  }
  const float alpha = std::clamp(opacity, 0.0f, 1.0f);
  if (cairo_surface == nullptr || dst_w <= 0.5f || dst_h <= 0.5f ||
      alpha <= 0.004f) {
    clear_thumbs_overlay(commit);
    return true;
  }
  if (!preupload_thumbs_overlay(cairo_surface, surface_version))
    return false;
  auto& sd = shared_device();
  if (sd.dcomp_dev == nullptr)
    return false;

  const int sw = impl_->th_surf_w;
  const int sh = impl_->th_surf_h;
  if (sw <= 0 || sh <= 0)
    return false;

  const float clamped_s = std::clamp(scale, 0.05f, 2.0f);
  const float cx = dst_x + dst_w * 0.5f;
  const float cy = dst_y + dst_h * 0.5f;
  const float sx = (dst_w / static_cast<float>(sw)) * clamped_s;
  const float sy = (dst_h / static_cast<float>(sh)) * clamped_s;
  const float tx = cx - (dst_w * clamped_s) * 0.5f;
  const float ty = cy - (dst_h * clamped_s) * 0.5f + translate_y_px;
  const D2D_MATRIX_3X2_F mat = {sx, 0.0f, 0.0f, sy, tx, ty};
  impl_->th_visual->SetTransform(mat);

  if (alpha >= 0.996f) {
    if (impl_->th_effect_attached) {
      impl_->th_visual->SetEffect(nullptr);
      impl_->th_effect_attached = false;
    }
    impl_->th_last_alpha = 1.0f;
  } else {
    if (std::abs(impl_->th_last_alpha - alpha) > 0.002f) {
      impl_->th_effect->SetOpacity(alpha);
      impl_->th_last_alpha = alpha;
    }
    if (!impl_->th_effect_attached) {
      impl_->th_visual->SetEffect(impl_->th_effect);
      impl_->th_effect_attached = true;
    }
  }

  if (!impl_->th_attached) {
    // Attach inside dedicated middle th_layer (architecturally guaranteed
    // strictly ABOVE ag_layer and strictly BELOW cards_layer).
    impl_->th_layer->AddVisual(impl_->th_visual, FALSE, nullptr);
    impl_->th_attached = true;
  }

  if (commit)
    return SUCCEEDED(sd.dcomp_dev->Commit());
  return true;
}

void DCompWallpaperLayer::clear_thumbs_overlay(bool commit) {
  if (impl_ == nullptr || !impl_->th_attached || impl_->th_layer == nullptr)
    return;
  impl_->th_layer->RemoveVisual(impl_->th_visual);
  impl_->th_attached = false;
  if (commit) {
    auto& sd = shared_device();
    if (sd.dcomp_dev != nullptr)
      sd.dcomp_dev->Commit();
  }
}

bool DCompWallpaperLayer::update_thumb_corner_masks(
    const std::vector<DCompCornerMaskRect>& rects,
    bool commit) {
  if (impl_ == nullptr || impl_->hwnd == nullptr ||
      impl_->th_layer == nullptr) {
    return false;
  }
  if (rects.empty()) {
    clear_thumb_corner_masks(commit);
    return true;
  }
  auto& sd = shared_device();
  if (!sd.ensure_ready() || sd.dcomp_dev == nullptr)
    return false;

  while (impl_->thumb_corner_slots.size() < rects.size()) {
    Impl::ThumbCornerMaskSlot slot;
    if (!slot.init(sd.dcomp_dev))
      return false;
    impl_->thumb_corner_slots.push_back(slot);
  }

  for (size_t i = rects.size(); i < impl_->thumb_corner_slots.size(); ++i) {
    auto& slot = impl_->thumb_corner_slots[i];
    if (slot.attached) {
      for (int c = 0; c < 4; ++c)
        impl_->th_layer->RemoveVisual(slot.corners[c]);
      slot.attached = false;
    }
  }

  bool dirty = false;
  for (size_t i = 0; i < rects.size(); ++i) {
    const auto& rc = rects[i];
    auto& slot = impl_->thumb_corner_slots[i];
    const float w = rc.right - rc.left;
    const float h = rc.bottom - rc.top;
    const float r = clamp_dcomp_corner_radius(rc.radius_px, w, h);
    if (w <= 1.0f || h <= 1.0f || r <= 0.5f) {
      if (slot.attached) {
        for (int c = 0; c < 4; ++c)
          impl_->th_layer->RemoveVisual(slot.corners[c]);
        slot.attached = false;
        dirty = true;
      }
      continue;
    }
    const bool need_update =
        !slot.attached || slot.last_rgb != rc.backdrop_rgb ||
        std::abs(slot.l - rc.left) > 0.05f ||
        std::abs(slot.t - rc.top) > 0.05f ||
        std::abs(slot.r - rc.right) > 0.05f ||
        std::abs(slot.b - rc.bottom) > 0.05f ||
        std::abs(slot.rad - r) > 0.05f;
    if (!need_update)
      continue;

    const float sc = r / 64.0f;
    const D2D_MATRIX_3X2_F cmats[4] = {
        {sc, 0.0f, 0.0f, sc, rc.left, rc.top},          // TL
        {sc, 0.0f, 0.0f, sc, rc.right - r, rc.top},     // TR
        {sc, 0.0f, 0.0f, sc, rc.left, rc.bottom - r},   // BL
        {sc, 0.0f, 0.0f, sc, rc.right - r, rc.bottom - r},  // BR
    };
    bool all_ok = true;
    for (int c = 0; c < 4; ++c) {
      if (slot.last_rgb != rc.backdrop_rgb) {
        IDCompositionSurface* ms =
            sd.get_or_create_corner_mask(c, rc.backdrop_rgb);
        if (ms != nullptr)
          slot.corners[c]->SetContent(ms);
        else
          all_ok = false;
      }
      slot.corners[c]->SetTransform(cmats[c]);
      if (!slot.attached && all_ok)
        impl_->th_layer->AddVisual(slot.corners[c], FALSE, nullptr);
    }
    if (all_ok) {
      slot.last_rgb = rc.backdrop_rgb;
      slot.l = rc.left;
      slot.t = rc.top;
      slot.r = rc.right;
      slot.b = rc.bottom;
      slot.rad = r;
      slot.attached = true;
      dirty = true;
    }
  }

  if (commit && dirty)
    return SUCCEEDED(sd.dcomp_dev->Commit());
  return true;
}

void DCompWallpaperLayer::clear_thumb_corner_masks(bool commit) {
  if (impl_ == nullptr || impl_->th_layer == nullptr)
    return;
  bool any = false;
  for (auto& slot : impl_->thumb_corner_slots) {
    if (slot.attached) {
      for (int c = 0; c < 4; ++c)
        impl_->th_layer->RemoveVisual(slot.corners[c]);
      slot.attached = false;
      any = true;
    }
  }
  if (commit && any) {
    auto& sd = shared_device();
    if (sd.dcomp_dev != nullptr)
      sd.dcomp_dev->Commit();
  }
}

bool dcomp_wallpaper_commit_all() {
  auto& sd = shared_device();
  if (sd.dcomp_dev == nullptr)
    return true;
  return SUCCEEDED(sd.dcomp_dev->Commit());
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

bool DCompWallpaperLayer::has_all_anchor_layers() const {
  return impl_ != nullptr && impl_->root_visual != nullptr &&
         impl_->ag_layer != nullptr && impl_->th_layer != nullptr &&
         impl_->cards_layer != nullptr && impl_->chrome_layer != nullptr;
}

void DCompWallpaperLayer::clear_live_dwm_wallpaper() {
  if (impl_ != nullptr)
    impl_->clear_live_dwm_thumbs();
}

struct DCompFadeOverlay::Impl {
  HWND hwnd = nullptr;
  IDCompositionTarget* target = nullptr;
  IDCompositionVisual* root_visual = nullptr;
  IDCompositionEffectGroup* effect = nullptr;
  IDCompositionSurface* surface = nullptr;
  int surf_w = 0;
  int surf_h = 0;
  float last_alpha = -1.0f;
  bool effect_attached = false;
  bool visible = false;

  void release_dcomp() {
    safe_release(surface);
    safe_release(effect);
    safe_release(root_visual);
    safe_release(target);
    surf_w = 0;
    surf_h = 0;
    last_alpha = -1.0f;
    effect_attached = false;
  }

  void destroy_all() {
    release_dcomp();
    if (hwnd != nullptr) {
      DestroyWindow(hwnd);
      hwnd = nullptr;
    }
    visible = false;
  }
};

DCompFadeOverlay::DCompFadeOverlay() : impl_(new Impl()) {}

DCompFadeOverlay::~DCompFadeOverlay() {
  if (impl_ != nullptr) {
    impl_->destroy_all();
    delete impl_;
    impl_ = nullptr;
  }
}

bool DCompFadeOverlay::show_surface(cairo_surface_t* cairo_surface,
                                    const RECT& screen_rect,
                                    float opacity,
                                    HWND insert_after) {
  if (impl_ == nullptr || cairo_surface == nullptr)
    return false;
  const int w = std::max<int>(screen_rect.right - screen_rect.left, 1);
  const int h = std::max<int>(screen_rect.bottom - screen_rect.top, 1);
  const int sw = cairo_image_surface_get_width(cairo_surface);
  const int sh = cairo_image_surface_get_height(cairo_surface);
  const int stride = cairo_image_surface_get_stride(cairo_surface);
  const uint8_t* data = cairo_image_surface_get_data(cairo_surface);
  if (sw <= 0 || sh <= 0 || stride <= 0 || data == nullptr)
    return false;

  auto& sd = shared_device();
  if (!sd.ensure_ready() || sd.dcomp_dev == nullptr ||
      !ensure_layer_window_class()) {
    return false;
  }

  if (impl_->hwnd == nullptr) {
    impl_->hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW |
            WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
        kDCompLayerClassName, L"", WS_POPUP, screen_rect.left, screen_rect.top,
        w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (impl_->hwnd == nullptr)
      return false;
  }

  if (impl_->target == nullptr || impl_->root_visual == nullptr ||
      impl_->effect == nullptr) {
    impl_->release_dcomp();
    if (FAILED(sd.dcomp_dev->CreateTargetForHwnd(impl_->hwnd, TRUE,
                                                 &impl_->target)) ||
        FAILED(sd.dcomp_dev->CreateVisual(&impl_->root_visual)) ||
        FAILED(sd.dcomp_dev->CreateEffectGroup(&impl_->effect))) {
      impl_->release_dcomp();
      return false;
    }
    impl_->root_visual->SetBitmapInterpolationMode(
        DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
    IDCompositionVisual2* v2 = nullptr;
    if (SUCCEEDED(impl_->root_visual->QueryInterface(
            __uuidof(IDCompositionVisual2),
            reinterpret_cast<void**>(&v2))) &&
        v2 != nullptr) {
      v2->SetOpacityMode(DCOMPOSITION_OPACITY_MODE_MULTIPLY);
      v2->Release();
    }
    impl_->target->SetRoot(impl_->root_visual);
  }

  if (impl_->surface == nullptr || impl_->surf_w != sw || impl_->surf_h != sh) {
    safe_release(impl_->surface);
    impl_->surf_w = 0;
    impl_->surf_h = 0;
    HRESULT hr = sd.dcomp_dev->CreateSurface(
        static_cast<UINT>(sw), static_cast<UINT>(sh),
        DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED,
        &impl_->surface);
    if (FAILED(hr) || impl_->surface == nullptr)
      return false;
    impl_->surf_w = sw;
    impl_->surf_h = sh;
    impl_->root_visual->SetContent(impl_->surface);
  }

  cairo_surface_flush(cairo_surface);
  if (!sd.upload_bgrx_to_surface(impl_->surface, data, sw, sh, stride))
    return false;

  const float sx = static_cast<float>(w) / static_cast<float>(sw);
  const float sy = static_cast<float>(h) / static_cast<float>(sh);
  const D2D_MATRIX_3X2_F mat = {sx, 0.0f, 0.0f, sy, 0.0f, 0.0f};
  impl_->root_visual->SetTransform(mat);

  const float alpha = std::clamp(opacity, 0.0f, 1.0f);
  if (alpha >= 0.996f) {
    if (impl_->effect_attached) {
      impl_->root_visual->SetEffect(nullptr);
      impl_->effect_attached = false;
    }
    impl_->last_alpha = 1.0f;
  } else {
    impl_->effect->SetOpacity(alpha);
    impl_->last_alpha = alpha;
    if (!impl_->effect_attached) {
      impl_->root_visual->SetEffect(impl_->effect);
      impl_->effect_attached = true;
    }
  }

  if (FAILED(sd.dcomp_dev->Commit())) {
    impl_->release_dcomp();
    return false;
  }

  if (insert_after == nullptr || insert_after == HWND_TOPMOST) {
    ShellLayerManager::instance().place_and_commit(
        impl_->hwnd, ShellLayerBand::L3_InteractivePopover, nullptr,
        &screen_rect, /*show_window=*/true, /*activate=*/false,
        shell_layer_sub::kL3FadeOverlay, /*bump_activation=*/false);
  } else {
    SetWindowPos(impl_->hwnd, insert_after, screen_rect.left, screen_rect.top,
                 w, h, SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
  }
  impl_->visible = true;
  return true;
}

bool DCompFadeOverlay::set_opacity(float opacity) {
  if (impl_ == nullptr || !impl_->visible || impl_->root_visual == nullptr ||
      impl_->effect == nullptr) {
    return false;
  }
  const float alpha = std::clamp(opacity, 0.0f, 1.0f);
  if (std::abs(impl_->last_alpha - alpha) <= 0.002f)
    return true;
  impl_->effect->SetOpacity(alpha);
  impl_->last_alpha = alpha;
  if (!impl_->effect_attached) {
    impl_->root_visual->SetEffect(impl_->effect);
    impl_->effect_attached = true;
  }
  auto& sd = shared_device();
  if (sd.dcomp_dev == nullptr)
    return false;
  return SUCCEEDED(sd.dcomp_dev->Commit());
}

void DCompFadeOverlay::hide() {
  if (impl_ == nullptr || !impl_->visible)
    return;
  if (impl_->hwnd != nullptr) {
    ShellLayerManager::instance().unregister_window(impl_->hwnd);
    if (IsWindow(impl_->hwnd))
      ShowWindow(impl_->hwnd, SW_HIDE);
  }
  impl_->visible = false;
}

void DCompFadeOverlay::destroy() {
  if (impl_ != nullptr) {
    if (impl_->hwnd != nullptr)
      ShellLayerManager::instance().unregister_window(impl_->hwnd);
    impl_->destroy_all();
  }
}

bool DCompFadeOverlay::is_visible() const {
  return impl_ != nullptr && impl_->visible;
}

// ---------------------------------------------------------------------------
// DCompOverviewChromeHost (#62 Stage 3: unified L5 lightweight GPU chrome host)
// ---------------------------------------------------------------------------

struct DCompOverviewChromeHost::Impl {
  static constexpr size_t kSlotCount =
      static_cast<size_t>(DCompOverviewChromeHost::Slot::Count);

  struct SlotState {
    IDCompositionVisual* visual = nullptr;
    IDCompositionEffectGroup* effect = nullptr;
    IDCompositionSurface* surface = nullptr;
    int surf_w = 0;
    int surf_h = 0;
    RECT screen_rect{};
    float last_alpha = -1.0f;
    bool visible = false;
    bool attached = false;
    bool effect_attached = false;

    void release_dcomp() {
      safe_release(surface);
      safe_release(effect);
      safe_release(visual);
      surf_w = 0;
      surf_h = 0;
      last_alpha = -1.0f;
      visible = false;
      attached = false;
      effect_attached = false;
      screen_rect = RECT{};
    }
  };

  HWND hwnd = nullptr;
  RECT bounds{};
  bool hwnd_visible = false;
  bool promoted_to_l1 = false;
  IDCompositionTarget* target = nullptr;
  IDCompositionVisual* root_visual = nullptr;
  SlotState slots[kSlotCount]{};

  bool ensure_host() {
    auto& sd = shared_device();
    if (!sd.ensure_ready() || sd.dcomp_dev == nullptr ||
        !ensure_layer_window_class()) {
      return false;
    }
    if (hwnd == nullptr || !IsWindow(hwnd)) {
      hwnd = CreateWindowExW(
          WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_TOOLWINDOW |
              WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
          kDCompLayerClassName, L"WINOME L5 Chrome Overlay", WS_POPUP,
          0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
      if (hwnd == nullptr)
        return false;
      BOOL no_peek = TRUE;
      DwmSetWindowAttribute(hwnd, DWMWA_EXCLUDED_FROM_PEEK, &no_peek,
                            sizeof(no_peek));
    }
    if (target == nullptr || root_visual == nullptr) {
      release_dcomp();
      if (FAILED(sd.dcomp_dev->CreateTargetForHwnd(hwnd, TRUE, &target)) ||
          FAILED(sd.dcomp_dev->CreateVisual(&root_visual))) {
        release_dcomp();
        return false;
      }
      for (size_t i = 0; i < kSlotCount; ++i) {
        if (FAILED(sd.dcomp_dev->CreateVisual(&slots[i].visual)) ||
            FAILED(sd.dcomp_dev->CreateEffectGroup(&slots[i].effect))) {
          release_dcomp();
          return false;
        }
        slots[i].visual->SetBitmapInterpolationMode(
            DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
        IDCompositionVisual2* v2 = nullptr;
        if (SUCCEEDED(slots[i].visual->QueryInterface(
                __uuidof(IDCompositionVisual2),
                reinterpret_cast<void**>(&v2))) &&
            v2 != nullptr) {
          v2->SetOpacityMode(DCOMPOSITION_OPACITY_MODE_MULTIPLY);
          v2->Release();
        }
      }
      target->SetRoot(root_visual);
    }
    return true;
  }

  void sync_layout_and_commit(bool allow_layer_commit) {
    if (target == nullptr || root_visual == nullptr || hwnd == nullptr ||
        !IsWindow(hwnd)) {
      return;
    }
    auto& sd = shared_device();
    if (sd.dcomp_dev == nullptr)
      return;

    bool any_vis = false;
    RECT u{};
    for (size_t i = 0; i < kSlotCount; ++i) {
      if (!slots[i].visible || slots[i].surface == nullptr ||
          slots[i].screen_rect.right <= slots[i].screen_rect.left ||
          slots[i].screen_rect.bottom <= slots[i].screen_rect.top) {
        continue;
      }
      if (!any_vis) {
        u = slots[i].screen_rect;
        any_vis = true;
      } else {
        u.left = std::min(u.left, slots[i].screen_rect.left);
        u.top = std::min(u.top, slots[i].screen_rect.top);
        u.right = std::max(u.right, slots[i].screen_rect.right);
        u.bottom = std::max(u.bottom, slots[i].screen_rect.bottom);
      }
    }

    if (!any_vis) {
      for (size_t i = 0; i < kSlotCount; ++i) {
        if (slots[i].attached && slots[i].visual != nullptr) {
          root_visual->RemoveVisual(slots[i].visual);
          slots[i].attached = false;
        }
      }
      sd.dcomp_dev->Commit();
      if (hwnd_visible) {
        ShowWindow(hwnd, SW_HIDE);
        hwnd_visible = false;
      }
      return;
    }

    // Re-attach visible visuals in strict bottom-to-top slot order:
    // ThumbBadges (0) < DashLabel (1) < Caption (2) < Icon (3).
    IDCompositionVisual* prev_vis = nullptr;
    for (size_t i = 0; i < kSlotCount; ++i) {
      auto& s = slots[i];
      const bool want = s.visible && s.surface != nullptr &&
                        s.screen_rect.right > s.screen_rect.left &&
                        s.screen_rect.bottom > s.screen_rect.top;
      if (!want) {
        if (s.attached && s.visual != nullptr) {
          root_visual->RemoveVisual(s.visual);
          s.attached = false;
        }
        continue;
      }
      if (!s.attached) {
        if (prev_vis == nullptr)
          root_visual->AddVisual(s.visual, TRUE, nullptr);
        else
          root_visual->AddVisual(s.visual, TRUE, prev_vis);
        s.attached = true;
      }
      const float ox = static_cast<float>(s.screen_rect.left - u.left);
      const float oy = static_cast<float>(s.screen_rect.top - u.top);
      const float sx = (s.surf_w > 0)
                           ? static_cast<float>(s.screen_rect.right - s.screen_rect.left) /
                                 static_cast<float>(s.surf_w)
                           : 1.0f;
      const float sy = (s.surf_h > 0)
                           ? static_cast<float>(s.screen_rect.bottom - s.screen_rect.top) /
                                 static_cast<float>(s.surf_h)
                           : 1.0f;
      const D2D_MATRIX_3X2_F mat = {sx, 0.0f, 0.0f, sy, ox, oy};
      s.visual->SetTransform(mat);
      prev_vis = s.visual;
    }

    sd.dcomp_dev->Commit();

    const bool want_l1 =
        slots[static_cast<size_t>(DCompOverviewChromeHost::Slot::DragIcon)].visible;
    const bool bounds_changed = !EqualRect(&bounds, &u);
    const bool need_show = !hwnd_visible || !IsWindowVisible(hwnd);
    const bool band_changed = (want_l1 != promoted_to_l1);
    bounds = u;
    if ((allow_layer_commit && need_show) || band_changed) {
      HMONITOR mon = MonitorFromRect(&u, MONITOR_DEFAULTTONEAREST);
      ShellLayerManager::instance().place_and_commit(
          hwnd,
          want_l1 ? ShellLayerBand::L1_EmergencyModal
                  : ShellLayerBand::L5_OverviewChrome,
          mon, &u, /*show_window=*/true, /*activate=*/false,
          want_l1 ? shell_layer_sub::kL1DragGhost : shell_layer_sub::kL5Icon,
          /*bump_activation=*/want_l1);
      hwnd_visible = true;
      promoted_to_l1 = want_l1;
    } else if (bounds_changed || need_show) {
      UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
      if (need_show)
        flags |= SWP_SHOWWINDOW;
      SetWindowPos(hwnd, nullptr, u.left, u.top, u.right - u.left,
                   u.bottom - u.top, flags);
      hwnd_visible = true;
    }
  }

  void release_dcomp() {
    for (size_t i = 0; i < kSlotCount; ++i)
      slots[i].release_dcomp();
    safe_release(root_visual);
    safe_release(target);
  }

  void destroy_all() {
    release_dcomp();
    if (hwnd != nullptr) {
      ShellLayerManager::instance().unregister_window(hwnd);
      if (IsWindow(hwnd))
        DestroyWindow(hwnd);
      hwnd = nullptr;
    }
    hwnd_visible = false;
    promoted_to_l1 = false;
    bounds = RECT{};
  }
};

DCompOverviewChromeHost::DCompOverviewChromeHost() : impl_(new Impl()) {}

DCompOverviewChromeHost::~DCompOverviewChromeHost() {
  if (impl_ != nullptr) {
    impl_->destroy_all();
    delete impl_;
    impl_ = nullptr;
  }
}

bool DCompOverviewChromeHost::set_slot_surface(Slot slot,
                                               cairo_surface_t* cairo_surface) {
  if (impl_ == nullptr || cairo_surface == nullptr)
    return false;
  const size_t idx = static_cast<size_t>(slot);
  if (idx >= Impl::kSlotCount)
    return false;
  const int sw = cairo_image_surface_get_width(cairo_surface);
  const int sh = cairo_image_surface_get_height(cairo_surface);
  const int stride = cairo_image_surface_get_stride(cairo_surface);
  const uint8_t* data = cairo_image_surface_get_data(cairo_surface);
  if (sw <= 0 || sh <= 0 || stride <= 0 || data == nullptr)
    return false;
  if (!impl_->ensure_host())
    return false;

  auto& sd = shared_device();
  auto& s = impl_->slots[idx];
  if (s.surface == nullptr || s.surf_w != sw || s.surf_h != sh) {
    safe_release(s.surface);
    s.surf_w = 0;
    s.surf_h = 0;
    HRESULT hr = sd.dcomp_dev->CreateSurface(
        static_cast<UINT>(sw), static_cast<UINT>(sh),
        DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &s.surface);
    if (FAILED(hr) || s.surface == nullptr)
      return false;
    s.surf_w = sw;
    s.surf_h = sh;
    s.visual->SetContent(s.surface);
  }
  cairo_surface_flush(cairo_surface);
  return sd.upload_bgrx_to_surface(s.surface, data, sw, sh, stride);
}

bool DCompOverviewChromeHost::show_slot(Slot slot,
                                        int screen_x,
                                        int screen_y,
                                        int phys_w,
                                        int phys_h,
                                        float opacity) {
  if (impl_ == nullptr || phys_w <= 0 || phys_h <= 0)
    return false;
  const size_t idx = static_cast<size_t>(slot);
  if (idx >= Impl::kSlotCount || !impl_->ensure_host())
    return false;
  auto& s = impl_->slots[idx];
  if (s.surface == nullptr)
    return false;

  const RECT next_rc{screen_x, screen_y, screen_x + phys_w, screen_y + phys_h};
  const float alpha = std::clamp(opacity, 0.0f, 1.0f);
  const bool was_vis = s.visible;
  const bool rect_same = was_vis && (EqualRect(&s.screen_rect, &next_rc) != FALSE);
  const bool alpha_same = was_vis && (std::fabs(s.last_alpha - alpha) <= 0.002f);
  if (rect_same && alpha_same && impl_->hwnd_visible)
    return true;

  s.screen_rect = next_rc;
  s.visible = true;
  if (alpha >= 0.996f) {
    if (s.effect_attached) {
      s.visual->SetEffect(nullptr);
      s.effect_attached = false;
    }
    s.last_alpha = 1.0f;
  } else {
    s.effect->SetOpacity(alpha);
    s.last_alpha = alpha;
    if (!s.effect_attached) {
      s.visual->SetEffect(s.effect);
      s.effect_attached = true;
    }
  }
  impl_->sync_layout_and_commit(/*allow_layer_commit=*/!was_vis);
  return true;
}

void DCompOverviewChromeHost::hide_slot(Slot slot) {
  if (impl_ == nullptr)
    return;
  const size_t idx = static_cast<size_t>(slot);
  if (idx >= Impl::kSlotCount || !impl_->slots[idx].visible)
    return;
  impl_->slots[idx].visible = false;
  impl_->slots[idx].screen_rect = RECT{};
  impl_->sync_layout_and_commit(/*allow_layer_commit=*/false);
}

void DCompOverviewChromeHost::hide_all() {
  if (impl_ == nullptr)
    return;
  bool any = false;
  for (size_t i = 0; i < Impl::kSlotCount; ++i) {
    if (impl_->slots[i].visible) {
      impl_->slots[i].visible = false;
      impl_->slots[i].screen_rect = RECT{};
      any = true;
    }
  }
  if (any || impl_->hwnd_visible)
    impl_->sync_layout_and_commit(/*allow_layer_commit=*/false);
}

bool DCompOverviewChromeHost::is_slot_visible(Slot slot) const {
  if (impl_ == nullptr)
    return false;
  const size_t idx = static_cast<size_t>(slot);
  return idx < Impl::kSlotCount && impl_->slots[idx].visible;
}

bool DCompOverviewChromeHost::any_visible() const {
  if (impl_ == nullptr)
    return false;
  for (size_t i = 0; i < Impl::kSlotCount; ++i) {
    if (impl_->slots[i].visible)
      return true;
  }
  return false;
}

RECT DCompOverviewChromeHost::slot_screen_rect(Slot slot) const {
  if (impl_ == nullptr)
    return RECT{};
  const size_t idx = static_cast<size_t>(slot);
  if (idx >= Impl::kSlotCount || !impl_->slots[idx].visible)
    return RECT{};
  return impl_->slots[idx].screen_rect;
}

HWND DCompOverviewChromeHost::hwnd() const {
  return impl_ != nullptr ? impl_->hwnd : nullptr;
}

void DCompOverviewChromeHost::destroy() {
  if (impl_ != nullptr)
    impl_->destroy_all();
}

namespace {
DCompOverviewChromeHost* g_global_chrome_host = nullptr;
int g_drag_icon_surf_w = 0;
int g_drag_icon_surf_h = 0;
}  // namespace

void dcomp_chrome_register_global_host(DCompOverviewChromeHost* host) {
  g_global_chrome_host = host;
  if (host == nullptr) {
    g_drag_icon_surf_w = 0;
    g_drag_icon_surf_h = 0;
  }
}

bool dcomp_drag_icon_ghost_is_available() {
  return g_global_chrome_host != nullptr;
}

bool dcomp_drag_icon_ghost_set_surface(cairo_surface_t* cairo_surface) {
  if (g_global_chrome_host == nullptr || cairo_surface == nullptr)
    return false;
#ifndef WINOME_NO_GLIB
  const int sw = cairo_image_surface_get_width(cairo_surface);
  const int sh = cairo_image_surface_get_height(cairo_surface);
  if (sw <= 0 || sh <= 0)
    return false;
  if (!g_global_chrome_host->set_slot_surface(
          DCompOverviewChromeHost::Slot::DragIcon, cairo_surface)) {
    return false;
  }
  g_drag_icon_surf_w = sw;
  g_drag_icon_surf_h = sh;
  return true;
#else
  (void)cairo_surface;
  return false;
#endif
}

bool dcomp_drag_icon_ghost_set_texture(GdkTexture* texture,
                                       int icon_px,
                                       int scale) {
#ifndef WINOME_NO_GLIB
  if (g_global_chrome_host == nullptr || texture == nullptr || icon_px <= 0)
    return false;
  const int tw = gdk_texture_get_width(texture);
  const int th = gdk_texture_get_height(texture);
  if (tw <= 0 || th <= 0)
    return false;
  const int sc = std::max(scale, 1);
  const int pad = 6 * sc;
  const int total = icon_px + 2 * pad;

  cairo_surface_t* src =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tw, th);
  if (src == nullptr || cairo_surface_status(src) != CAIRO_STATUS_SUCCESS) {
    if (src != nullptr)
      cairo_surface_destroy(src);
    return false;
  }
  gdk_texture_download(texture, cairo_image_surface_get_data(src),
                       static_cast<gsize>(cairo_image_surface_get_stride(src)));
  cairo_surface_mark_dirty(src);

  cairo_surface_t* dst =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, total, total);
  if (dst == nullptr || cairo_surface_status(dst) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(src);
    if (dst != nullptr)
      cairo_surface_destroy(dst);
    return false;
  }

  cairo_t* cr = cairo_create(dst);
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
  cairo_paint(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

  const double sx = static_cast<double>(icon_px) / static_cast<double>(tw);
  const double sy = static_cast<double>(icon_px) / static_cast<double>(th);
  const double fit = std::min(sx, sy);
  const double dw = tw * fit;
  const double dh = th * fit;
  const double ox = pad + (icon_px - dw) * 0.5;
  const double oy = pad + (icon_px - dh) * 0.5;

  // Soft GNOME-style lift drop shadow under the dragged icon.
  const double dy_off = 2.0 * sc;
  const double spread = 1.5 * sc;
  const struct {
    double dx, dy, alpha;
  } passes[] = {
      {-spread, dy_off, 0.09},
      {spread, dy_off, 0.09},
      {0.0, dy_off + spread, 0.14},
      {0.0, dy_off, 0.22},
  };
  for (const auto& sp : passes) {
    cairo_save(cr);
    cairo_translate(cr, ox + sp.dx, oy + sp.dy);
    cairo_scale(cr, fit, fit);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, sp.alpha);
    cairo_mask_surface(cr, src, 0.0, 0.0);
    cairo_restore(cr);
  }

  cairo_save(cr);
  cairo_translate(cr, ox, oy);
  cairo_scale(cr, fit, fit);
  cairo_set_source_surface(cr, src, 0.0, 0.0);
  cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
  cairo_paint(cr);
  cairo_restore(cr);

  cairo_destroy(cr);
  cairo_surface_destroy(src);

  const bool ok = dcomp_drag_icon_ghost_set_surface(dst);
  cairo_surface_destroy(dst);
  return ok;
#else
  (void)texture;
  (void)icon_px;
  (void)scale;
  return false;
#endif
}

bool dcomp_drag_icon_ghost_show(int screen_cx,
                                int screen_cy,
                                int phys_w,
                                int phys_h,
                                float opacity) {
  if (g_global_chrome_host == nullptr)
    return false;
  const int w = (phys_w > 0) ? phys_w : g_drag_icon_surf_w;
  const int h = (phys_h > 0) ? phys_h : g_drag_icon_surf_h;
  if (w <= 0 || h <= 0)
    return false;
  return g_global_chrome_host->show_slot(
      DCompOverviewChromeHost::Slot::DragIcon,
      screen_cx - w / 2, screen_cy - h / 2, w, h, opacity);
}

void dcomp_drag_icon_ghost_hide() {
  if (g_global_chrome_host != nullptr) {
    g_global_chrome_host->hide_slot(DCompOverviewChromeHost::Slot::DragIcon);
  }
}

void dcomp_wallpaper_clear_surface_cache() {
  shared_device().clear_caches();
}

void dcomp_wallpaper_shutdown() {
  shared_device().shutdown();
}

}  // namespace winome
