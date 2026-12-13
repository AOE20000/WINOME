// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-GTK persistent full-duplex Overlapped Named Pipe framing protocol and
// lightweight JSON helpers shared between winome.exe and winome-worker.exe.

#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace winome {

inline constexpr uint32_t kMaxWorkerFrameBytes = 4u * 1024u * 1024u;

// --- Framing & naming helpers (pure, unit-tested) ----------------------------

bool worker_frame_encode(const std::string& payload, std::string* out_wire);

// Decodes one frame from [data, data + len).
// Returns bytes consumed (> 0) on success, 0 when more bytes are needed.
// Sets *out_error = true if the frame header is malformed/oversized.
size_t worker_frame_decode_next(const char* data,
                                size_t len,
                                std::string* out_payload,
                                bool* out_error);

std::wstring worker_pipe_name(DWORD parent_pid,
                              const std::string& domain,
                              uint64_t generation);

std::wstring worker_shm_name(DWORD parent_pid,
                             const std::string& domain,
                             const std::string& slot,
                             uint64_t generation);

// Well-known per-user shared service pipe and single-owner mutex names for
// cross-process reuse by independent apps (winome-ctl, Stage 3/4 processes).
// Pass a non-empty @ns in unit tests to isolate from any live desktop session.
std::wstring worker_service_pipe_name(const std::string& domain,
                                      const std::string& ns = {});

std::wstring worker_service_mutex_name(const std::string& domain,
                                       const std::string& ns = {});

// Builds a per-user SID + Medium-IL SDDL matching WINOME's shell IPC policy.
std::wstring worker_build_user_sddl();

// Builds the matching per-user DACL-only SDDL (without the SACL mandatory
// label) as a fallback when creating a kernel object with an explicit SACL
// fails with ERROR_PRIVILEGE_NOT_HELD (e.g. non-relabelable token).
std::wstring worker_build_user_dacl_sddl();

// --- Minimal zero-dependency JSON helpers ------------------------------------

std::string worker_json_escape(const std::string& s);

bool worker_json_get_string(const std::string& json,
                            const char* key,
                            std::string* out);
bool worker_json_get_int64(const std::string& json,
                           const char* key,
                           int64_t* out);
bool worker_json_get_uint64(const std::string& json,
                            const char* key,
                            uint64_t* out);
bool worker_json_get_double(const std::string& json,
                            const char* key,
                            double* out);
bool worker_json_get_bool(const std::string& json,
                          const char* key,
                          bool* out);
// Extracts raw JSON value token (object {...}, array [...], string, number, etc.).
bool worker_json_get_raw(const std::string& json,
                         const char* key,
                         std::string* out);
// Splits a JSON array "[a, b, c]" into raw element strings.
bool worker_json_split_array(const std::string& array_json,
                             std::vector<std::string>* out_items);

// --- Persistent full-duplex Overlapped Named Pipe ----------------------------

class WorkerPipeChannel {
 public:
  WorkerPipeChannel() = default;
  ~WorkerPipeChannel();

  WorkerPipeChannel(const WorkerPipeChannel&) = delete;
  WorkerPipeChannel& operator=(const WorkerPipeChannel&) = delete;

  // Server side: create single-instance duplex overlapped pipe and accept once.
  bool create_server(const std::wstring& pipe_name);
  // Server side: create one instance of a multi-client shared service pipe
  // (omits FILE_FLAG_FIRST_PIPE_INSTANCE so concurrent clients can connect).
  bool create_server_multi(const std::wstring& pipe_name,
                           DWORD max_instances = PIPE_UNLIMITED_INSTANCES);
  bool accept_client(DWORD timeout_ms, HANDLE cancel_event = nullptr);

  // Client side: connect to an existing server pipe (retries until timeout_ms).
  bool connect_client(const std::wstring& pipe_name,
                      DWORD timeout_ms = 5000,
                      HANDLE cancel_event = nullptr);

  // Optional hook invoked whenever an async event frame ("type":"event") is
  // written to this channel, enabling zero-churn fan-out to shared-service
  // subscribers. When @virtual_sink is true (standalone --serve mode without a
  // primary host pipe), is_open() stays true and write_frame() succeeds via cb.
  void set_event_broadcast_cb(std::function<void(const std::string&)> cb,
                              bool virtual_sink = false);

  bool is_open() const;

  // Thread-safe against concurrent read_frame() from one reader thread and
  // write_frame() from one or more writer threads (writes are serialized).
  // Returns true if a frame was read; sets *out_timed_out = true on timeout
  // (when pipe is still healthy).
  bool read_frame(std::string* out_payload,
                  DWORD timeout_ms,
                  HANDLE cancel_event = nullptr,
                  bool* out_timed_out = nullptr);

  bool write_frame(const std::string& payload,
                   DWORD timeout_ms = 2000,
                   HANDLE cancel_event = nullptr);

  // Immediately aborts any in-flight I/O and closes the pipe handle.
  void close();

 private:
  bool read_exact(void* dst,
                  size_t bytes,
                  DWORD timeout_ms,
                  HANDLE cancel_event,
                  bool* out_timed_out);
  bool write_exact(const void* src,
                   size_t bytes,
                   DWORD timeout_ms,
                   HANDLE cancel_event);

  mutable std::mutex state_mu_;
  std::mutex write_mu_;
  HANDLE pipe_ = INVALID_HANDLE_VALUE;
  HANDLE read_event_ = nullptr;
  HANDLE write_event_ = nullptr;
  bool is_server_ = false;
  bool virtual_sink_ = false;
  std::function<void(const std::string&)> event_broadcast_cb_;
};

}  // namespace winome
