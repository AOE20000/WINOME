// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Centralized language resolution backed by config + Windows UI locale.

#include "i18n.h"
#include "config.h"
#include "winome-i18n.h"

#include <cstring>

namespace winome {

const char* current_locale() {
  const WinomeConfig& cfg = get_config();
  i18n::set_active_locale(cfg.language);
  return i18n::active_locale().c_str();
}

const char* current_language() {
  (void)current_locale();
  return i18n::is_chinese_locale() ? "zh" : "en";
}

bool is_zh() {
  (void)current_locale();
  return i18n::is_chinese_locale();
}

const char* tr(const char* en, const char* zh) {
  (void)current_locale();
  return i18n::translate(en, zh);
}

}  // namespace winome
