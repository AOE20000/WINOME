// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-GTK lock-free double-buffered Named Shared Memory channel for
// zero-Base64 transfer of systray RGBA icons, decoded app icons, and 30fps
// WGC live-wallpaper frames between winome-worker.exe and winome.exe.

#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace winome {

enum class WorkerPixelFormat : uint32_t {
  Rgba8 = 0,
  Bgra8 = 1,
  Bgrx8 = 2,
  Bgra8Premul = 3,
  RawBlob = 4,
};

struct WorkerShmFrame {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t stride = 0;
  WorkerPixelFormat format = WorkerPixelFormat::Rgba8;
  uint32_t flags = 0;
  uint64_t seq = 0;
  std::vector<uint8_t> bytes;
};

class WorkerShmDoubleBuffer {
 public:
  WorkerShmDoubleBuffer() = default;
  ~WorkerShmDoubleBuffer();

  WorkerShmDoubleBuffer(const WorkerShmDoubleBuffer&) = delete;
  WorkerShmDoubleBuffer& operator=(const WorkerShmDoubleBuffer&) = delete;

  // Writer side: creates a new named file mapping sized for 2 slots of
  // @slot_capacity bytes each.
  bool create(const std::wstring& name, uint32_t slot_capacity);

  // Reader side: opens an existing named file mapping (read-only).
  bool open_read_only(const std::wstring& name);

  bool is_open() const { return view_ != nullptr; }
  uint32_t slot_capacity() const { return slot_capacity_; }
  const std::wstring& name() const { return name_; }

  // Writer side: writes into the inactive slot and atomically flips active_slot.
  bool write(uint32_t width,
             uint32_t height,
             uint32_t stride,
             WorkerPixelFormat format,
             const void* data,
             uint32_t data_bytes,
             uint32_t flags = 0,
             uint64_t* out_seq = nullptr);

  // Reader side: reads the latest committed frame tear-free.
  // If @last_seen_seq != nullptr and the current sequence equals *last_seen_seq,
  // returns false with *out_unchanged = true (no copy performed).
  bool read(WorkerShmFrame* out_frame,
            uint64_t* last_seen_seq = nullptr,
            bool* out_unchanged = nullptr) const;

  uint64_t current_seq() const;

  void close();

 private:
  HANDLE mapping_ = nullptr;
  void* view_ = nullptr;
  size_t mapped_bytes_ = 0;
  uint32_t slot_capacity_ = 0;
  bool writable_ = false;
  std::wstring name_;
};

}  // namespace winome
