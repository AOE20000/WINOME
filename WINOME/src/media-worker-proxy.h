// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shell-side out-of-process proxy for the "media" worker domain
// (winome-worker.exe --domain media): Start Menu indexing, start2.bin AES
// decryption, third-party Shell icon decoding (via SHM), and D3D11/WGC
// 30fps live wallpaper capture (via double-buffered SHM).

#pragma once

namespace winome {

void media_worker_init();
void media_worker_shutdown();

}  // namespace winome
