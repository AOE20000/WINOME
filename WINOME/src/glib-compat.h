// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-GLib compatibility shim used ONLY inside winome-worker.exe
// (-DWINOME_NO_GLIB) so backend modules compile without linking libglib-2.0.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

typedef int gboolean;
typedef char gchar;
typedef unsigned int guint;
typedef uint8_t guint8;
typedef int64_t gint64;
typedef size_t gsize;
typedef void* gpointer;
typedef gboolean (*GSourceFunc)(gpointer user_data);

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

inline void g_free(gpointer p) {
  std::free(p);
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
