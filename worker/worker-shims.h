// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Deferred callback/timer/WinEvent message-loop dispatcher, capability-event
// forwarding, and NativeTaskbar proxy shims for winome-worker.exe.

#pragma once

#include "worker-protocol.h"

#include <functional>

namespace winome {

void worker_deferred_start();
void worker_deferred_stop();

// Executes @fn synchronously on the deferred message-pumping thread (used so
// SetWinEventHook(WINEVENT_OUTOFCONTEXT) installs & uninstalls on a thread that
// actively pumps Win32 messages).
void worker_deferred_run_sync(std::function<void()> fn);

// Sets the active worker pipe used to forward capability & taskbar-op events
// to the shell. Pass nullptr before pipe close.
void worker_perf_set_pipe(WorkerPipeChannel* pipe);

}  // namespace winome
