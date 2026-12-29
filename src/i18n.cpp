// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
// Centralized language resolution backed by config + Windows UI locale, plus
// lightweight reactive GTK widget bindings for live language hot-refresh.

#include "i18n.h"
#include "config.h"
#include "winome-i18n.h"

#include <gtk/gtk.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <vector>

namespace winome {
namespace {

std::atomic<uint64_t> g_synced_cfg_gen{0};

void sync_locale_fast() {
  const uint64_t gen = config_generation();
  if (g_synced_cfg_gen.load(std::memory_order_acquire) != gen) {
    const WinomeConfig& cfg = get_config();
    i18n::set_active_locale(cfg.language);
    g_synced_cfg_gen.store(config_generation(), std::memory_order_release);
  }
}

enum class BindKind {
  Label,
  Tooltip,
  ButtonLabel,
  EntryPlaceholder,
};

struct WidgetBinding {
  GtkWidget* widget = nullptr;
  BindKind kind = BindKind::Label;
  std::string en;
  std::string zh;
};

std::vector<WidgetBinding>& bindings() {
  static std::vector<WidgetBinding> b;
  return b;
}

void apply_binding(const WidgetBinding& b) {
  if (b.widget == nullptr)
    return;
  const char* txt = tr(b.en.c_str(), b.zh.c_str());
  switch (b.kind) {
    case BindKind::Label:
      if (GTK_IS_LABEL(b.widget))
        gtk_label_set_text(GTK_LABEL(b.widget), txt);
      break;
    case BindKind::Tooltip:
      if (GTK_IS_WIDGET(b.widget))
        gtk_widget_set_tooltip_text(b.widget, txt);
      break;
    case BindKind::ButtonLabel:
      if (GTK_IS_BUTTON(b.widget))
        gtk_button_set_label(GTK_BUTTON(b.widget), txt);
      break;
    case BindKind::EntryPlaceholder:
      if (GTK_IS_ENTRY(b.widget))
        gtk_entry_set_placeholder_text(GTK_ENTRY(b.widget), txt);
      break;
  }
}

void on_bound_widget_finalized(gpointer /*data*/, GObject* where_obj_was) {
  auto* w = reinterpret_cast<GtkWidget*>(where_obj_was);
  auto& vec = bindings();
  vec.erase(std::remove_if(vec.begin(), vec.end(),
                           [w](const WidgetBinding& item) {
                             return item.widget == w;
                           }),
            vec.end());
}

void register_binding(GtkWidget* widget,
                      BindKind kind,
                      const char* en,
                      const char* zh) {
  if (widget == nullptr || en == nullptr)
    return;
  const std::string en_s(en);
  const std::string zh_s(zh != nullptr ? zh : "");
  auto& vec = bindings();
  bool has_weak = false;
  for (auto& item : vec) {
    if (item.widget == widget) {
      has_weak = true;
      if (item.kind == kind) {
        item.en = en_s;
        item.zh = zh_s;
        apply_binding(item);
        return;
      }
    }
  }
  WidgetBinding nb{widget, kind, en_s, zh_s};
  apply_binding(nb);
  vec.push_back(std::move(nb));
  if (!has_weak) {
    g_object_weak_ref(G_OBJECT(widget), on_bound_widget_finalized, nullptr);
  }
}

}  // namespace

const char* current_locale() {
  sync_locale_fast();
  return i18n::active_locale().c_str();
}

const char* current_language() {
  sync_locale_fast();
  return i18n::is_chinese_locale() ? "zh" : "en";
}

bool is_zh() {
  sync_locale_fast();
  return i18n::is_chinese_locale();
}

const char* tr(const char* en, const char* zh) {
  sync_locale_fast();
  return i18n::translate(en, zh);
}

size_t i18n_reload_external_locales() {
  const size_t n = i18n::reload_external_locales();
  g_synced_cfg_gen.store(0, std::memory_order_release);
  sync_locale_fast();
  i18n_refresh_bound_widgets();
  return n;
}

uint64_t i18n_catalog_generation() {
  return i18n::catalog_generation();
}

void i18n_bind_label(GtkWidget* label, const char* en, const char* zh) {
  register_binding(label, BindKind::Label, en, zh);
}

void i18n_bind_tooltip(GtkWidget* widget, const char* en, const char* zh) {
  register_binding(widget, BindKind::Tooltip, en, zh);
}

void i18n_bind_button_label(GtkWidget* button, const char* en, const char* zh) {
  register_binding(button, BindKind::ButtonLabel, en, zh);
}

void i18n_bind_entry_placeholder(GtkWidget* entry,
                                 const char* en,
                                 const char* zh) {
  register_binding(entry, BindKind::EntryPlaceholder, en, zh);
}

void i18n_refresh_bound_widgets() {
  sync_locale_fast();
  // Snapshot indices/copies isn't needed since apply_binding only updates text
  // and does not destroy widgets; still copy pointers defensively.
  auto snapshot = bindings();
  for (const auto& item : snapshot)
    apply_binding(item);
}

}  // namespace winome
