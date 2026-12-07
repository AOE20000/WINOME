// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Common interface implemented by every out-of-process worker domain
// (echo, system, explorer, media) inside winome-worker.exe.

#pragma once

#include "worker-protocol.h"

#include <string>

namespace winome {

class IWorkerDomainHandler {
 public:
  virtual ~IWorkerDomainHandler() = default;

  // Called once after the persistent pipe connects.
  virtual void start(WorkerPipeChannel* /*pipe*/) {}

  // Called before process shutdown to join background threads cleanly.
  virtual void stop() {}

  virtual bool handle_op(const std::string& op,
                         const std::string& params_json,
                         WorkerPipeChannel* pipe,
                         std::string* out_data_json,
                         std::string* out_err) = 0;
};

}  // namespace winome
