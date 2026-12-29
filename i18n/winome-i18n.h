// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-GTK shared internationalization & external JSON locale catalog library
// (`libwinome-i18n`), shared across winome.exe, winome-settings.exe, and
// future standalone Stage 3/4 processes.

#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace winome::i18n {

struct LocaleInfo {
  std::string code;          // Canonical code: "en", "zh-CN", "fr", "pt-BR", ...
  std::string native_name;   // Self-name: "English", "简体中文", "Français", ...
  std::string english_name;  // English name: "English", "Simplified Chinese", "French", ...
  bool builtin = false;
  bool has_external = false;
};

// Normalize any BCP-47 / legacy config language tag into a canonical catalog
// code ("en", "zh-CN", "zh-TW", "ja", "ko", or any valid custom tag such as
// "fr", "de", "pt-BR"). Invalid tags fall back to "en".
std::string normalize_locale_tag(const std::string& raw);

// True if @raw is "auto" or any syntactically valid BCP-47 locale tag.
bool is_supported_config_language(const std::string& raw);

// Detect Windows user UI locale via GetUserDefaultLocaleName (BCP-47),
// matching built-in locales or any loaded external locale catalog.
std::string detect_system_locale();

// Set active locale from config.language ("auto" or explicit tag).
// Loads external locale overrides from <exe_dir>\locales and
// %LOCALAPPDATA%\WINOME\locales on first call.
void set_active_locale(const std::string& config_lang);

// Re-scan built-in blobs + external locale directories on disk so newly added
// or edited `<locale>.json` files take effect immediately without restart.
// Returns the number of external JSON files successfully loaded.
size_t reload_external_locales();

// Monotonically increasing generation bumped on every external reload or
// catalog merge (used by UI surfaces to detect hot-reloaded translations).
uint64_t catalog_generation();

// Returns the active canonical locale ("en", "zh-CN", "zh-TW", "ja", "ko", ...).
const std::string& active_locale();

// True when active_locale() is Simplified or Traditional Chinese.
bool is_chinese_locale();

// Translate @en using the active locale's JSON catalog (external override >
// built-in catalog), transparently falling back to @zh_cn_fallback for Chinese
// locales or @en otherwise. Returned pointer remains valid for the process.
const char* translate(const char* en, const char* zh_cn_fallback = nullptr);

// Parse and merge a flat JSON string-to-string catalog (with optional `_meta`
// display metadata) into @locale.
bool load_catalog_json_string(const std::string& locale,
                              const std::string& json_text);

// Load any `<locale>.json` override files from @dir_path.
size_t load_external_locales_dir(const std::wstring& dir_path);

// Returns %LOCALAPPDATA%\WINOME\locales (or test override directory),
// optionally creating the directory if it does not yet exist.
std::wstring user_locales_dir(bool create_if_missing = false);

// Format a Windows SYSTEMTIME date using GetDateFormatEx for the active locale.
std::string format_localized_date(const SYSTEMTIME& st, bool include_weekday);

// List all built-in + loaded external locale codes.
std::vector<std::string> available_locales();

// List rich metadata for all built-in + loaded external locales (native name,
// English name, builtin/external flags) suitable for GNOME-style language UI.
std::vector<LocaleInfo> list_available_locales();

// Resolve the human-readable native display name for a locale code (e.g.
// "zh-CN" -> "简体中文", "fr" -> "Français").
std::string locale_display_name(const std::string& locale_code);

// Resolve shared-glossary tokens inside extension / declarative UI text:
//   - `{{Settings}}` or `{{设置}}` -> looks up the built-in common UI glossary
//     + active locale catalog (and external hot-override JSONs) in all
//     supported languages.
//   - `{{Corner Radius|圆角半径}}` -> looks up "Corner Radius" in the active
//     catalog/glossary, falling back to "圆角半径" in Chinese or "Corner Radius"
//     otherwise.
//   - `\{{` escapes a literal `{{`.
// Fast-path: strings without "{{" return unchanged.
std::string resolve_text_tokens(const std::string& raw);

// Return the built-in shared desktop/extension UI glossary (English, zh-CN).
std::vector<std::pair<std::string, std::string>> builtin_glossary();

}  // namespace winome::i18n
