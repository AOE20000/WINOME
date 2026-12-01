// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Out-of-process "explorer" worker domain isolating undocumented Explorer
// VirtualDesktop COM vtable access and Win11 UIA/Toolbar32 System Tray
// scanning (with zero-Base64 Shared Memory RGBA icon transfer).

#pragma once

#include "domain-handler.h"

#include <windows.h>

#include <cstdint>
#include <memory>

namespace winome {

std::unique_ptr<IWorkerDomainHandler> create_explorer_domain_handler(
    DWORD parent_pid,
    uint64_t generation);

}  // namespace winome
