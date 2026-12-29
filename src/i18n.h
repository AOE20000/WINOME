// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Centralized internationalization helpers respecting WINOME config overrides.

#pragma once

#include <cstddef>
#include <cstdint>

typedef struct _GtkWidget GtkWidget;

namespace winome {

// Return active UI language code ("zh" or "en") for legacy callers, honoring
// config.json override or falling back to Windows user UI language.
const char* current_language();

// Return canonical BCP-47 locale ("en", "zh-CN", "zh-TW", "ja", "ko", ...).
const char* current_locale();

// True when active locale is Simplified or Traditional Chinese.
bool is_zh();

// Translate @en using libwinome-i18n JSON catalogs (external override >
// built-in catalog), transparently falling back to @zh or @en.
const char* tr(const char* en, const char* zh);

// Reload external `<locale>.json` files from disk and refresh all bound GTK
// widgets immediately. Returns number of external locale files loaded.
size_t i18n_reload_external_locales();

// Monotonically increasing generation bumped on external locale reloads.
uint64_t i18n_catalog_generation();

// Reactive GTK widget bindings: immediately apply `tr(en, zh)` and auto-update
// whenever the active language changes or external locale packs are reloaded.
// Automatically unregistered on widget destruction via g_object_weak_ref.
void i18n_bind_label(GtkWidget* label, const char* en, const char* zh);
void i18n_bind_tooltip(GtkWidget* widget, const char* en, const char* zh);
void i18n_bind_button_label(GtkWidget* button, const char* en, const char* zh);
void i18n_bind_entry_placeholder(GtkWidget* entry, const char* en, const char* zh);

// Re-apply translations to all live bound GTK widgets.
void i18n_refresh_bound_widgets();

}  // namespace winome
