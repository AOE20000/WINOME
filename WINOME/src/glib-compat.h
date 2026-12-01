// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-GLib compatibility shim used ONLY inside winome-worker.exe
// (-DWINOME_NO_GLIB) so backend modules compile without linking libglib-2.0.

#pragma once

#include <atomic>
#include <chrono>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

typedef int gboolean;
typedef char gchar;
typedef unsigned int guint;
typedef uint8_t guint8;
typedef int64_t gint64;
typedef int gint;
typedef size_t gsize;
typedef intptr_t gssize;
typedef void* gpointer;
typedef const void* gconstpointer;
typedef gboolean (*GSourceFunc)(gpointer user_data);
typedef void (*GDestroyNotify)(gpointer data);

#ifndef G_PRIORITY_LOW
#define G_PRIORITY_LOW 300
#endif

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#ifndef G_SOURCE_REMOVE
#define G_SOURCE_REMOVE FALSE
#endif
#ifndef G_SOURCE_CONTINUE
#define G_SOURCE_CONTINUE TRUE
#endif
#ifndef G_GNUC_UNUSED
#if defined(__GNUC__) || defined(__clang__)
#define G_GNUC_UNUSED __attribute__((unused))
#else
#define G_GNUC_UNUSED
#endif
#endif

inline void* g_malloc(gsize n) {
  return std::malloc(n > 0 ? n : 1);
}

inline void* g_try_malloc_n(gsize n_blocks, gsize n_block_bytes) {
  if (n_blocks == 0 || n_block_bytes == 0)
    return nullptr;
  if (n_blocks > static_cast<gsize>(-1) / n_block_bytes)
    return nullptr;
  return std::malloc(n_blocks * n_block_bytes);
}

inline void g_free(gpointer p) {
  std::free(p);
}

struct GBytes {
  void* data = nullptr;
  gsize size = 0;
  std::atomic<int> ref_count{1};
};

inline GBytes* g_bytes_new_take(gpointer data, gsize size) {
  auto* b = new GBytes();
  b->data = data;
  b->size = size;
  return b;
}

inline GBytes* g_bytes_new(gconstpointer data, gsize size) {
  void* copy = nullptr;
  if (size > 0 && data != nullptr) {
    copy = std::malloc(size);
    if (copy == nullptr)
      return nullptr;
    std::memcpy(copy, data, size);
  }
  return g_bytes_new_take(copy, copy ? size : 0);
}

inline void g_bytes_unref(GBytes* bytes) {
  if (bytes == nullptr)
    return;
  if (bytes->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    std::free(bytes->data);
    delete bytes;
  }
}

inline gconstpointer g_bytes_get_data(GBytes* bytes, gsize* size) {
  if (bytes == nullptr) {
    if (size != nullptr) *size = 0;
    return nullptr;
  }
  if (size != nullptr)
    *size = bytes->size;
  return bytes->data;
}

inline gchar* g_utf8_strdown(const gchar* str, gssize len) {
  if (str == nullptr) {
    auto* empty = static_cast<gchar*>(std::malloc(1));
    if (empty != nullptr) empty[0] = '\0';
    return empty;
  }
  const size_t n = (len < 0) ? std::strlen(str) : static_cast<size_t>(len);
  auto* out = static_cast<gchar*>(std::malloc(n + 1));
  if (out == nullptr)
    return nullptr;
  for (size_t i = 0; i < n; ++i) {
    unsigned char ch = static_cast<unsigned char>(str[i]);
    out[i] = (ch < 0x80) ? static_cast<char>(std::tolower(ch))
                         : static_cast<char>(ch);
  }
  out[n] = '\0';
  return out;
}

inline gchar* g_strdup(const gchar* s) {
  if (s == nullptr)
    return nullptr;
  const size_t n = std::strlen(s) + 1;
  auto* out = static_cast<gchar*>(std::malloc(n));
  if (out != nullptr)
    std::memcpy(out, s, n);
  return out;
}

inline gsize g_strlcpy(gchar* dst, const gchar* src, gsize dst_size) {
  if (src == nullptr)
    src = "";
  const size_t src_len = std::strlen(src);
  if (dst != nullptr && dst_size > 0) {
    const size_t copy_len = (src_len >= dst_size) ? (dst_size - 1) : src_len;
    if (copy_len > 0)
      std::memcpy(dst, src, copy_len);
    dst[copy_len] = '\0';
  }
  return src_len;
}

inline gint64 g_get_monotonic_time(void) {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Asynchronous non-reentrant callback & timer dispatch backed by worker-shims.cpp.
namespace winome {
guint worker_deferred_post(GSourceFunc fn, gpointer data);
guint worker_deferred_timeout_add(guint interval_ms, GSourceFunc fn, gpointer data);
gboolean worker_deferred_source_remove(guint id);
}  // namespace winome

inline guint g_idle_add(GSourceFunc fn, gpointer data) {
  return winome::worker_deferred_post(fn, data);
}

inline guint g_idle_add_full(gint /*priority*/,
                             GSourceFunc fn,
                             gpointer data,
                             GDestroyNotify /*notify*/) {
  return winome::worker_deferred_post(fn, data);
}

inline guint g_timeout_add(guint interval_ms, GSourceFunc fn, gpointer data) {
  return winome::worker_deferred_timeout_add(interval_ms, fn, data);
}

inline gboolean g_source_remove(guint id) {
  return winome::worker_deferred_source_remove(id);
}

inline void g_main_context_invoke(gpointer /*ctx*/,
                                  GSourceFunc fn,
                                  gpointer data) {
  winome::worker_deferred_post(fn, data);
}

template <typename... Args>
inline void g_print(const char* /*fmt*/, Args&&... /*args*/) {}
