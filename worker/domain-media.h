// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Out-of-process "media" worker domain isolating:
//   - Start Menu .lnk/.url + FOLDERID_AppsFolder indexing & start2.bin AES
//     decryption (bcrypt.dll) + directory watcher
//   - Third-party Shell icon extraction (IShellItemImageFactory / PE icons)
//     delivered over Shared Memory
//   - D3D11 + Windows.Graphics.Capture (WGC) 30fps live wallpaper capture
//     delivered over double-buffered Shared Memory

#pragma once

#include "domain-handler.h"

#include <windows.h>

#include <cstdint>
#include <memory>

namespace winome {

std::unique_ptr<IWorkerDomainHandler> create_media_domain_handler(
    DWORD parent_pid,
    uint64_t generation);

}  // namespace winome
