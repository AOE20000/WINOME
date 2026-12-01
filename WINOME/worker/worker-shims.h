// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Deferred callback dispatcher & capability-event forwarding shims for
// winome-worker.exe (zero-GLib runtime).

#pragma once

#include "worker-protocol.h"

namespace winome {

void worker_deferred_start();
void worker_deferred_stop();

// Sets the active worker pipe used to forward capability_set / failure events
// to the shell's perf-metrics registry. Pass nullptr before pipe close.
void worker_perf_set_pipe(WorkerPipeChannel* pipe);

}  // namespace winome
