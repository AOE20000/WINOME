// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Centralized internationalization helpers respecting WINOME config overrides.

#pragma once

namespace winome {

// Return active UI language code ("zh" or "en") for legacy callers, honoring
// config.json override or falling back to Windows user UI language.
const char* current_language();

// Return canonical BCP-47 locale ("en", "zh-CN", "zh-TW", "ja", "ko").
const char* current_locale();

// True when active locale is Simplified or Traditional Chinese.
bool is_zh();

// Translate @en using libwinome-i18n JSON catalogs (external override >
// built-in catalog), transparently falling back to @zh or @en.
const char* tr(const char* en, const char* zh);

}  // namespace winome
