// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors

#include "worker-shm.h"

#include "worker-protocol.h"

#include <sddl.h>

#include <atomic>
#include <cstring>

namespace winome {
namespace {

constexpr uint32_t kShmMagic = 0x574D5348u;  // 'WMSH'
constexpr uint32_t kShmVersion = 1u;
constexpr uint32_t kMaxSlotCapacity = 64u * 1024u * 1024u;  // 64 MB per slot

struct alignas(64) ShmSlotMeta {
  uint32_t width;
  uint32_t height;
  uint32_t stride;
  uint32_t format;
  uint32_t data_bytes;
  uint32_t flags;
  uint64_t frame_seq;
};

struct alignas(64) ShmHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t slot_capacity;
  uint32_t reserved;
  std::atomic<uint32_t> active_slot;
  uint32_t pad0;
  std::atomic<uint64_t> seq;
  ShmSlotMeta slots[2];
};

static_assert(sizeof(ShmHeader) % 64 == 0, "ShmHeader must be 64-byte aligned");

uint8_t* slot_data_ptr(void* base, uint32_t slot_capacity, uint32_t slot_idx) {
  return static_cast<uint8_t*>(base) + sizeof(ShmHeader) +
         static_cast<size_t>(slot_idx) * static_cast<size_t>(slot_capacity);
}

const uint8_t* slot_data_ptr_const(const void* base,
                                   uint32_t slot_capacity,
                                   uint32_t slot_idx) {
  return static_cast<const uint8_t*>(base) + sizeof(ShmHeader) +
         static_cast<size_t>(slot_idx) * static_cast<size_t>(slot_capacity);
}

}  // namespace

WorkerShmDoubleBuffer::~WorkerShmDoubleBuffer() {
  close();
}

bool WorkerShmDoubleBuffer::create(const std::wstring& name,
                                   uint32_t slot_capacity) {
  close();
  if (name.empty() || slot_capacity == 0 || slot_capacity > kMaxSlotCapacity)
    return false;

  const uint64_t total =
      static_cast<uint64_t>(sizeof(ShmHeader)) +
      static_cast<uint64_t>(slot_capacity) * 2ull;
  if (total > 0x7FFFFFFFull)
    return false;

  auto create_mapping_with_sddl = [&](const std::wstring& sddl) -> HANDLE {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
      sa.lpSecurityDescriptor = sd;
    }
    HANDLE mapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE, sd ? &sa : nullptr, PAGE_READWRITE,
        static_cast<DWORD>(total >> 32), static_cast<DWORD>(total & 0xFFFFFFFFu),
        name.c_str());
    const DWORD err = (mapping == nullptr) ? GetLastError() : 0;
    if (sd != nullptr)
      LocalFree(sd);
    if (mapping == nullptr)
      SetLastError(err);
    return mapping;
  };

  HANDLE h = create_mapping_with_sddl(worker_build_user_sddl());
  if (h == nullptr && GetLastError() == ERROR_PRIVILEGE_NOT_HELD) {
    h = create_mapping_with_sddl(worker_build_user_dacl_sddl());
  }

  if (h == nullptr)
    return false;

  void* view = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0,
                             static_cast<SIZE_T>(total));
  if (view == nullptr) {
    CloseHandle(h);
    return false;
  }

  std::memset(view, 0, sizeof(ShmHeader));
  auto* hdr = static_cast<ShmHeader*>(view);
  hdr->magic = kShmMagic;
  hdr->version = kShmVersion;
  hdr->slot_capacity = slot_capacity;
  hdr->active_slot.store(0u, std::memory_order_relaxed);
  hdr->seq.store(0ull, std::memory_order_release);

  mapping_ = h;
  view_ = view;
  mapped_bytes_ = static_cast<size_t>(total);
  slot_capacity_ = slot_capacity;
  writable_ = true;
  name_ = name;
  return true;
}

bool WorkerShmDoubleBuffer::open_read_only(const std::wstring& name) {
  close();
  if (name.empty())
    return false;

  HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
  if (h == nullptr)
    return false;

  // Map header first to read slot_capacity safely.
  void* hdr_view = MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(ShmHeader));
  if (hdr_view == nullptr) {
    CloseHandle(h);
    return false;
  }
  const auto* hdr = static_cast<const ShmHeader*>(hdr_view);
  const uint32_t magic = hdr->magic;
  const uint32_t ver = hdr->version;
  const uint32_t cap = hdr->slot_capacity;
  UnmapViewOfFile(hdr_view);

  if (magic != kShmMagic || ver != kShmVersion || cap == 0 ||
      cap > kMaxSlotCapacity) {
    CloseHandle(h);
    return false;
  }

  const size_t total =
      sizeof(ShmHeader) + static_cast<size_t>(cap) * 2u;
  void* view = MapViewOfFile(h, FILE_MAP_READ, 0, 0, total);
  if (view == nullptr) {
    CloseHandle(h);
    return false;
  }

  mapping_ = h;
  view_ = view;
  mapped_bytes_ = total;
  slot_capacity_ = cap;
  writable_ = false;
  name_ = name;
  return true;
}

bool WorkerShmDoubleBuffer::write(uint32_t width,
                                  uint32_t height,
                                  uint32_t stride,
                                  WorkerPixelFormat format,
                                  const void* data,
                                  uint32_t data_bytes,
                                  uint32_t flags,
                                  uint64_t* out_seq) {
  if (!writable_ || view_ == nullptr)
    return false;
  if (data_bytes > slot_capacity_)
    return false;
  if (data_bytes > 0 && data == nullptr)
    return false;

  auto* hdr = static_cast<ShmHeader*>(view_);
  const uint32_t cur_slot = hdr->active_slot.load(std::memory_order_relaxed) & 1u;
  const uint32_t next_slot = cur_slot ^ 1u;
  const uint64_t next_seq = hdr->seq.load(std::memory_order_relaxed) + 1ull;

  uint8_t* dst = slot_data_ptr(view_, slot_capacity_, next_slot);
  if (data_bytes > 0)
    std::memcpy(dst, data, data_bytes);

  ShmSlotMeta& meta = hdr->slots[next_slot];
  meta.width = width;
  meta.height = height;
  meta.stride = stride;
  meta.format = static_cast<uint32_t>(format);
  meta.data_bytes = data_bytes;
  meta.flags = flags;
  meta.frame_seq = next_seq;

  // Publish slot index and sequence number with release semantics.
  hdr->active_slot.store(next_slot, std::memory_order_release);
  hdr->seq.store(next_seq, std::memory_order_release);
  if (out_seq != nullptr)
    *out_seq = next_seq;
  return true;
}

uint64_t WorkerShmDoubleBuffer::current_seq() const {
  if (view_ == nullptr)
    return 0;
  const auto* hdr = static_cast<const ShmHeader*>(view_);
  return hdr->seq.load(std::memory_order_acquire);
}

bool WorkerShmDoubleBuffer::read(WorkerShmFrame* out_frame,
                                 uint64_t* last_seen_seq,
                                 bool* out_unchanged) const {
  if (out_unchanged != nullptr)
    *out_unchanged = false;
  if (view_ == nullptr || out_frame == nullptr)
    return false;

  const auto* hdr = static_cast<const ShmHeader*>(view_);
  for (int attempt = 0; attempt < 4; ++attempt) {
    const uint64_t seq1 = hdr->seq.load(std::memory_order_acquire);
    if (seq1 == 0) {
      if (out_unchanged != nullptr)
        *out_unchanged = true;
      return false;
    }
    if (last_seen_seq != nullptr && seq1 == *last_seen_seq) {
      if (out_unchanged != nullptr)
        *out_unchanged = true;
      return false;
    }

    const uint32_t slot = hdr->active_slot.load(std::memory_order_acquire) & 1u;
    const ShmSlotMeta meta = hdr->slots[slot];
    if (meta.data_bytes > slot_capacity_)
      return false;

    out_frame->width = meta.width;
    out_frame->height = meta.height;
    out_frame->stride = meta.stride;
    out_frame->format = static_cast<WorkerPixelFormat>(meta.format);
    out_frame->flags = meta.flags;
    out_frame->seq = meta.frame_seq;
    out_frame->bytes.resize(meta.data_bytes);
    if (meta.data_bytes > 0) {
      const uint8_t* src = slot_data_ptr_const(view_, slot_capacity_, slot);
      std::memcpy(out_frame->bytes.data(), src, meta.data_bytes);
    }

    std::atomic_thread_fence(std::memory_order_acquire);
    const uint64_t seq2 = hdr->seq.load(std::memory_order_acquire);
    if (seq2 == seq1 && meta.frame_seq == seq1) {
      if (last_seen_seq != nullptr)
        *last_seen_seq = seq1;
      return true;
    }
  }
  return false;
}

void WorkerShmDoubleBuffer::close() {
  if (view_ != nullptr) {
    UnmapViewOfFile(view_);
    view_ = nullptr;
  }
  if (mapping_ != nullptr) {
    CloseHandle(mapping_);
    mapping_ = nullptr;
  }
  mapped_bytes_ = 0;
  slot_capacity_ = 0;
  writable_ = false;
  name_.clear();
}

}  // namespace winome
