// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-GTK shared internationalization & external JSON locale catalog library
// (`libwinome-i18n`), shared across winome.exe, winome-settings.exe, and
// future standalone Stage 3/4 processes.

#pragma once

#include <windows.h>

#include <string>
#include <vector>

namespace winome::i18n {

// Normalize any BCP-47 / legacy config language tag into a canonical catalog
// code ("en", "zh-CN", "zh-TW", "ja", "ko"). Unknown tags fall back to "en".
std::string normalize_locale_tag(const std::string& raw);

// True if @raw is a built-in supported config.json language value
// ("auto", "en", "zh", "zh-CN", "zh-TW", "ja", "ko").
bool is_supported_config_language(const std::string& raw);

// Detect Windows user UI locale via GetUserDefaultLocaleName (BCP-47),
// distinguishing Traditional Chinese (zh-TW/zh-HK/zh-MO/zh-Hant) from
// Simplified Chinese (zh-CN/zh-SG) as well as Japanese (ja) and Korean (ko).
std::string detect_system_locale();

// Set active locale from config.language ("auto" or explicit tag).
// Loads external locale overrides from <exe_dir>\locales and
// %LOCALAPPDATA%\WINOME\locales on first call.
void set_active_locale(const std::string& config_lang);

// Returns the active canonical locale ("en", "zh-CN", "zh-TW", "ja", "ko").
const std::string& active_locale();

// True when active_locale() is Simplified or Traditional Chinese.
bool is_chinese_locale();

// Translate @en using the active locale's JSON catalog (external override >
// built-in catalog), transparently falling back to @zh_cn_fallback for Chinese
// locales or @en otherwise. Returned pointer remains valid for the process.
const char* translate(const char* en, const char* zh_cn_fallback = nullptr);

// Parse and merge a flat JSON string-to-string catalog into @locale.
// Exposed for deterministic unit testing and external hot-override loading.
bool load_catalog_json_string(const std::string& locale,
                              const std::string& json_text);

// Load any `<locale>.json` override files from @dir_path.
size_t load_external_locales_dir(const std::wstring& dir_path);

// Format a Windows SYSTEMTIME date using GetDateFormatEx for the active locale.
std::string format_localized_date(const SYSTEMTIME& st, bool include_weekday);

// List all built-in + loaded locale codes.
std::vector<std::string> available_locales();

}  // namespace winome::i18n
