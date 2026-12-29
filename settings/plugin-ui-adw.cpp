// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Native libadwaita 1.10 declarative renderer for WINOME plugin UI widgets
// (P5-3 / P5-4 / P5-5). Clean-room GPL-2.0-only implementation.

#include "plugin-ui-adw.h"
#include "shell-touch-compat.h"
#include "winome-i18n.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace winome::settings {

namespace {

struct AdwEventCtx {
  std::string plugin_id;
  std::string slot;
  std::string widget_id;
  AdwPluginEventCallback cb;
  std::vector<std::string> options;
  std::vector<std::string> option_ids;
};

void destroy_adw_ctx(gpointer p, GClosure*) {
  delete static_cast<AdwEventCtx*>(p);
}

std::string json_quote(const std::string& s) {
  std::string out;
  plugin_ui_append_json_escaped(s, &out);
  return out;
}

std::string resolve_adw_text(const std::string& raw) {
  if (raw.find("{{") == std::string::npos)
    return raw;
  return winome::i18n::resolve_text_tokens(raw);
}

PluginWidgetSpec localize_adw_widget_display(const PluginWidgetSpec& in) {
  PluginWidgetSpec out = in;
  out.title = resolve_adw_text(in.title);
  out.subtitle = resolve_adw_text(in.subtitle);
  out.text = resolve_adw_text(in.text);
  out.tooltip = resolve_adw_text(in.tooltip);
  out.placeholder = resolve_adw_text(in.placeholder);
  out.badge_text = resolve_adw_text(in.badge_text);
  for (auto& opt : out.options)
    opt = resolve_adw_text(opt);
  return out;
}

void apply_safe_css(GtkWidget* w, const std::string& css_class) {
  if (w == nullptr || css_class.empty())
    return;
  size_t i = 0;
  while (i < css_class.size()) {
    while (i < css_class.size() && css_class[i] == ' ')
      ++i;
    size_t j = i;
    while (j < css_class.size() && css_class[j] != ' ')
      ++j;
    if (j > i) {
      const std::string cls = css_class.substr(i, j - i);
      if (cls == "suggested-action" || cls == "destructive-action" ||
          cls == "pill" || cls == "flat" || cls == "accent" ||
          cls == "success" || cls == "warning" || cls == "error" ||
          cls == "dim-label" || cls == "heading" || cls == "caption" ||
          cls == "numeric" || cls == "circular" || cls == "property") {
        gtk_widget_add_css_class(w, cls.c_str());
      }
    }
    i = j;
  }
}

void add_optional_icon_prefix(AdwActionRow* row, const std::string& icon) {
  if (icon.empty())
    return;
  GtkWidget* img = gtk_image_new_from_icon_name(icon.c_str());
  gtk_image_set_pixel_size(GTK_IMAGE(img), 16);
  adw_action_row_add_prefix(row, img);
}

void add_optional_badge_suffix(AdwActionRow* row,
                               const std::string& badge_text,
                               const std::string& css_class) {
  if (badge_text.empty())
    return;
  GtkWidget* badge = gtk_label_new(badge_text.c_str());
  gtk_widget_add_css_class(badge, "caption");
  gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
  apply_safe_css(badge, css_class);
  adw_action_row_add_suffix(row, badge);
}

struct MenuItemAdwCtx {
  std::string plugin_id;
  std::string slot;
  std::string widget_id;
  int index = 0;
  std::string value;
  AdwPluginEventCallback cb;
  GtkWidget* popover = nullptr;
};

}  // namespace

GtkWidget* build_plugin_row_adw(const PluginWidgetSpec& raw_spec,
                                const std::string& plugin_id,
                                const std::string& slot,
                                AdwPluginEventCallback on_event) {
  const PluginWidgetSpec spec = localize_adw_widget_display(raw_spec);
  GtkWidget* out = nullptr;

  switch (spec.type) {
    case PluginWidgetType::SwitchRow: {
      GtkWidget* row = adw_switch_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(row),
          (!spec.title.empty() ? spec.title : spec.text).c_str());
      if (!spec.subtitle.empty())
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), spec.subtitle.c_str());
      add_optional_icon_prefix(ADW_ACTION_ROW(row), spec.icon);
      adw_switch_row_set_active(ADW_SWITCH_ROW(row),
                                spec.value_bool ? TRUE : FALSE);
      auto* ctx = new AdwEventCtx{plugin_id, slot, spec.id, on_event, {}, {}};
      g_signal_connect_data(
          row, "notify::active",
          G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer ud) {
            auto* c = static_cast<AdwEventCtx*>(ud);
            if (!c || !c->cb)
              return;
            const bool active =
                adw_switch_row_get_active(ADW_SWITCH_ROW(obj)) != FALSE;
            c->cb(c->plugin_id, c->slot, c->widget_id, "toggle",
                  active ? "true" : "false");
          }),
          ctx, destroy_adw_ctx, static_cast<GConnectFlags>(0));
      out = row;
      break;
    }

    case PluginWidgetType::ComboRow: {
      GtkWidget* row = adw_combo_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(row),
          (!spec.title.empty() ? spec.title : spec.text).c_str());
      if (!spec.subtitle.empty())
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), spec.subtitle.c_str());
      add_optional_icon_prefix(ADW_ACTION_ROW(row), spec.icon);

      GtkStringList* model = gtk_string_list_new(nullptr);
      for (const auto& opt : spec.options)
        gtk_string_list_append(model, opt.c_str());
      adw_combo_row_set_model(ADW_COMBO_ROW(row), G_LIST_MODEL(model));
      g_object_unref(model);
      if (!spec.options.empty()) {
        const guint idx = static_cast<guint>(std::clamp(
            spec.selected_index, 0, static_cast<int>(spec.options.size()) - 1));
        adw_combo_row_set_selected(ADW_COMBO_ROW(row), idx);
      }

      auto* ctx = new AdwEventCtx{
          plugin_id, slot, spec.id, on_event, raw_spec.options,
          raw_spec.option_ids};
      g_signal_connect_data(
          row, "notify::selected",
          G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer ud) {
            auto* c = static_cast<AdwEventCtx*>(ud);
            if (!c || !c->cb)
              return;
            const guint idx = adw_combo_row_get_selected(ADW_COMBO_ROW(obj));
            if (idx == GTK_INVALID_LIST_POSITION)
              return;
            std::string val;
            if (idx < c->option_ids.size())
              val = c->option_ids[idx];
            else if (idx < c->options.size())
              val = c->options[idx];
            const std::string payload = "{\"index\":" + std::to_string(idx) +
                                        ",\"value\":" + json_quote(val) + "}";
            c->cb(c->plugin_id, c->slot, c->widget_id, "select", payload);
          }),
          ctx, destroy_adw_ctx, static_cast<GConnectFlags>(0));
      out = row;
      break;
    }

    case PluginWidgetType::EntryRow: {
      GtkWidget* row = adw_entry_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(row),
          (!spec.title.empty() ? spec.title : spec.placeholder).c_str());
      if (!spec.value_str.empty())
        gtk_editable_set_text(GTK_EDITABLE(row), spec.value_str.c_str());
      adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(row), TRUE);
      auto* ctx = new AdwEventCtx{plugin_id, slot, spec.id, on_event, {}, {}};
      g_signal_connect_data(
          row, "apply",
          G_CALLBACK(+[](AdwEntryRow* r, gpointer ud) {
            auto* c = static_cast<AdwEventCtx*>(ud);
            if (!c || !c->cb)
              return;
            const char* txt = gtk_editable_get_text(GTK_EDITABLE(r));
            c->cb(c->plugin_id, c->slot, c->widget_id, "submit",
                  json_quote(txt ? txt : ""));
          }),
          ctx, destroy_adw_ctx, static_cast<GConnectFlags>(0));
      out = row;
      break;
    }

    case PluginWidgetType::ExpanderRow: {
      GtkWidget* row = adw_expander_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(row),
          (!spec.title.empty() ? spec.title : spec.text).c_str());
      if (!spec.subtitle.empty()) {
        adw_expander_row_set_subtitle(ADW_EXPANDER_ROW(row),
                                      spec.subtitle.c_str());
      }
      if (!spec.icon.empty()) {
        GtkWidget* img = gtk_image_new_from_icon_name(spec.icon.c_str());
        gtk_image_set_pixel_size(GTK_IMAGE(img), 16);
        adw_expander_row_add_prefix(ADW_EXPANDER_ROW(row), img);
      }
      adw_expander_row_set_expanded(ADW_EXPANDER_ROW(row),
                                    spec.value_bool ? TRUE : FALSE);
      for (const auto& ch : spec.children) {
        GtkWidget* child_row =
            build_plugin_row_adw(ch, plugin_id, slot, on_event);
        if (child_row != nullptr)
          adw_expander_row_add_row(ADW_EXPANDER_ROW(row), child_row);
      }
      out = row;
      break;
    }

    case PluginWidgetType::SliderRow: {
      GtkWidget* row = adw_action_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(row),
          (!spec.title.empty() ? spec.title : spec.text).c_str());
      if (!spec.subtitle.empty())
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), spec.subtitle.c_str());
      add_optional_icon_prefix(ADW_ACTION_ROW(row), spec.icon);

      const double lo = spec.min_val;
      const double hi = (spec.max_val > spec.min_val) ? spec.max_val : (lo + 100.0);
      const double st = (spec.step > 0.0) ? spec.step : 1.0;
      GtkWidget* scale =
          gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, lo, hi, st);
      winome::attach_touch_scale_compat(scale);
      gtk_scale_set_draw_value(GTK_SCALE(scale), TRUE);
      gtk_scale_set_value_pos(GTK_SCALE(scale), GTK_POS_RIGHT);
      gtk_range_set_value(GTK_RANGE(scale), std::clamp(spec.value_num, lo, hi));
      gtk_widget_set_size_request(scale, 180, -1);
      gtk_widget_set_valign(scale, GTK_ALIGN_CENTER);

      auto* ctx = new AdwEventCtx{plugin_id, slot, spec.id, on_event, {}, {}};
      g_signal_connect_data(
          scale, "value-changed",
          G_CALLBACK(+[](GtkRange* r, gpointer ud) {
            auto* c = static_cast<AdwEventCtx*>(ud);
            if (!c || !c->cb)
              return;
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.6g", gtk_range_get_value(r));
            c->cb(c->plugin_id, c->slot, c->widget_id, "change", buf);
          }),
          ctx, destroy_adw_ctx, static_cast<GConnectFlags>(0));
      adw_action_row_add_suffix(ADW_ACTION_ROW(row), scale);
      out = row;
      break;
    }

    case PluginWidgetType::ProgressBar: {
      GtkWidget* row = adw_action_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(row),
          (!spec.title.empty() ? spec.title : spec.text).c_str());
      if (!spec.subtitle.empty())
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), spec.subtitle.c_str());
      add_optional_icon_prefix(ADW_ACTION_ROW(row), spec.icon);

      GtkWidget* pb = gtk_progress_bar_new();
      const double frac = std::clamp(
          (spec.max_val > spec.min_val && spec.value_num > 1.0)
              ? (spec.value_num - spec.min_val) / (spec.max_val - spec.min_val)
              : spec.value_num,
          0.0, 1.0);
      gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(pb), frac);
      if (!spec.text.empty()) {
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(pb), spec.text.c_str());
        gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(pb), TRUE);
      }
      gtk_widget_set_size_request(pb, 160, -1);
      gtk_widget_set_valign(pb, GTK_ALIGN_CENTER);
      adw_action_row_add_suffix(ADW_ACTION_ROW(row), pb);
      out = row;
      break;
    }

    case PluginWidgetType::LevelBar: {
      GtkWidget* row = adw_action_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(row),
          (!spec.title.empty() ? spec.title : spec.text).c_str());
      if (!spec.subtitle.empty())
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), spec.subtitle.c_str());
      add_optional_icon_prefix(ADW_ACTION_ROW(row), spec.icon);

      const double lo = spec.min_val;
      const double hi = (spec.max_val > spec.min_val) ? spec.max_val : 100.0;
      GtkWidget* lb = gtk_level_bar_new_for_interval(lo, hi);
      gtk_level_bar_set_value(GTK_LEVEL_BAR(lb),
                              std::clamp(spec.value_num, lo, hi));
      gtk_widget_set_size_request(lb, 140, -1);
      gtk_widget_set_valign(lb, GTK_ALIGN_CENTER);
      adw_action_row_add_suffix(ADW_ACTION_ROW(row), lb);
      out = row;
      break;
    }

    case PluginWidgetType::Button:
    case PluginWidgetType::IconButton: {
      GtkWidget* row = adw_action_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(row),
          (!spec.title.empty() ? spec.title : spec.text).c_str());
      if (!spec.subtitle.empty())
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), spec.subtitle.c_str());
      add_optional_icon_prefix(ADW_ACTION_ROW(row), spec.icon);

      GtkWidget* btn =
          (spec.type == PluginWidgetType::IconButton && !spec.icon.empty())
              ? gtk_button_new_from_icon_name(spec.icon.c_str())
              : gtk_button_new_with_label(
                    (!spec.text.empty() ? spec.text : spec.title).c_str());
      gtk_widget_set_valign(btn, GTK_ALIGN_CENTER);
      apply_safe_css(btn, spec.css_class);
      auto* ctx = new AdwEventCtx{plugin_id, slot, spec.id, on_event, {}, {}};
      g_signal_connect_data(
          btn, "clicked",
          G_CALLBACK(+[](GtkButton*, gpointer ud) {
            auto* c = static_cast<AdwEventCtx*>(ud);
            if (c && c->cb)
              c->cb(c->plugin_id, c->slot, c->widget_id, "click", "null");
          }),
          ctx, destroy_adw_ctx, static_cast<GConnectFlags>(0));
      adw_action_row_add_suffix(ADW_ACTION_ROW(row), btn);
      adw_action_row_set_activatable_widget(ADW_ACTION_ROW(row), btn);
      out = row;
      break;
    }

    case PluginWidgetType::MenuButton: {
      GtkWidget* row = adw_action_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
      adw_preferences_row_set_title(
          ADW_PREFERENCES_ROW(row),
          (!spec.title.empty() ? spec.title : spec.text).c_str());
      if (!spec.subtitle.empty())
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), spec.subtitle.c_str());
      add_optional_icon_prefix(ADW_ACTION_ROW(row), spec.icon);

      GtkWidget* mbtn = gtk_menu_button_new();
      gtk_widget_set_valign(mbtn, GTK_ALIGN_CENTER);
      if (!spec.text.empty())
        gtk_menu_button_set_label(GTK_MENU_BUTTON(mbtn), spec.text.c_str());
      else
        gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(mbtn),
                                      spec.icon.empty() ? "open-menu-symbolic"
                                                        : spec.icon.c_str());

      GtkWidget* pop = gtk_popover_new();
      GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
      gtk_widget_set_margin_top(box, 4);
      gtk_widget_set_margin_bottom(box, 4);
      gtk_widget_set_margin_start(box, 4);
      gtk_widget_set_margin_end(box, 4);
      for (size_t i = 0; i < spec.options.size(); ++i) {
        GtkWidget* b = gtk_button_new_with_label(spec.options[i].c_str());
        gtk_widget_add_css_class(b, "flat");
        const std::string val =
            (i < raw_spec.option_ids.size())
                ? raw_spec.option_ids[i]
                : (i < raw_spec.options.size() ? raw_spec.options[i]
                                               : spec.options[i]);
        auto* mctx = new MenuItemAdwCtx{
            plugin_id, slot, spec.id, static_cast<int>(i), val, on_event, pop};
        g_signal_connect_data(
            b, "clicked",
            G_CALLBACK(+[](GtkButton*, gpointer ud) {
              auto* m = static_cast<MenuItemAdwCtx*>(ud);
              if (!m)
                return;
              if (m->popover != nullptr)
                gtk_popover_popdown(GTK_POPOVER(m->popover));
              if (m->cb) {
                const std::string payload =
                    "{\"index\":" + std::to_string(m->index) +
                    ",\"value\":" + json_quote(m->value) + "}";
                m->cb(m->plugin_id, m->slot, m->widget_id, "menu_select",
                      payload);
              }
            }),
            mctx,
            [](gpointer p, GClosure*) { delete static_cast<MenuItemAdwCtx*>(p); },
            static_cast<GConnectFlags>(0));
        gtk_box_append(GTK_BOX(box), b);
      }
      gtk_popover_set_child(GTK_POPOVER(pop), box);
      gtk_menu_button_set_popover(GTK_MENU_BUTTON(mbtn), pop);
      adw_action_row_add_suffix(ADW_ACTION_ROW(row), mbtn);
      out = row;
      break;
    }

    case PluginWidgetType::Separator: {
      out = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
      break;
    }

    case PluginWidgetType::Badge:
    case PluginWidgetType::Label:
    case PluginWidgetType::StatusCard:
    case PluginWidgetType::ActionRow:
    default: {
      GtkWidget* row = adw_action_row_new();
      adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
      const std::string title =
          !spec.title.empty() ? spec.title
                              : (!spec.text.empty() ? spec.text : spec.badge_text);
      adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title.c_str());
      if (!spec.subtitle.empty())
        adw_action_row_set_subtitle(ADW_ACTION_ROW(row), spec.subtitle.c_str());
      add_optional_icon_prefix(ADW_ACTION_ROW(row), spec.icon);
      add_optional_badge_suffix(ADW_ACTION_ROW(row), spec.badge_text,
                                spec.css_class);
      if (spec.activatable) {
        gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);
        adw_action_row_add_suffix(
            ADW_ACTION_ROW(row),
            gtk_image_new_from_icon_name("go-next-symbolic"));
        auto* ctx = new AdwEventCtx{plugin_id, slot, spec.id, on_event, {}, {}};
        g_signal_connect_data(
            row, "activated",
            G_CALLBACK(+[](AdwActionRow*, gpointer ud) {
              auto* c = static_cast<AdwEventCtx*>(ud);
              if (c && c->cb)
                c->cb(c->plugin_id, c->slot, c->widget_id, "click", "null");
            }),
            ctx, destroy_adw_ctx, static_cast<GConnectFlags>(0));
      }
      out = row;
      break;
    }
  }

  if (out != nullptr) {
    if (!spec.tooltip.empty())
      gtk_widget_set_tooltip_text(out, spec.tooltip.c_str());
    gtk_widget_set_sensitive(out, spec.enabled ? TRUE : FALSE);
    if (spec.type != PluginWidgetType::Button &&
        spec.type != PluginWidgetType::IconButton) {
      apply_safe_css(out, spec.css_class);
    }
  }
  return out;
}

void append_plugin_slot_to_preferences_page(AdwPreferencesPage* page,
                                            const PluginUiSlotSpec& slot_spec,
                                            AdwPluginEventCallback on_event) {
  if (page == nullptr || slot_spec.widgets.empty())
    return;

  GtkWidget* loose_group = nullptr;
  auto ensure_loose_group = [&]() {
    if (loose_group == nullptr) {
      loose_group = adw_preferences_group_new();
      if (!slot_spec.title.empty()) {
        const std::string resolved_title = resolve_adw_text(slot_spec.title);
        adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(loose_group),
                                        resolved_title.c_str());
      }
      adw_preferences_page_add(page, ADW_PREFERENCES_GROUP(loose_group));
    }
    return loose_group;
  };

  for (const auto& w : slot_spec.widgets) {
    if (w.type == PluginWidgetType::PreferencesGroup) {
      GtkWidget* grp = adw_preferences_group_new();
      if (!w.title.empty()) {
        const std::string resolved_title = resolve_adw_text(w.title);
        adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(grp),
                                        resolved_title.c_str());
      }
      if (!w.subtitle.empty()) {
        const std::string resolved_sub = resolve_adw_text(w.subtitle);
        adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(grp),
                                              resolved_sub.c_str());
      }
      for (const auto& ch : w.children) {
        GtkWidget* row =
            build_plugin_row_adw(ch, slot_spec.plugin_id, slot_spec.slot,
                                 on_event);
        if (row != nullptr)
          adw_preferences_group_add(ADW_PREFERENCES_GROUP(grp), row);
      }
      adw_preferences_page_add(page, ADW_PREFERENCES_GROUP(grp));
    } else {
      GtkWidget* grp = ensure_loose_group();
      GtkWidget* row = build_plugin_row_adw(
          w, slot_spec.plugin_id, slot_spec.slot, on_event);
      if (row != nullptr)
        adw_preferences_group_add(ADW_PREFERENCES_GROUP(grp), row);
    }
  }
}

int append_plugin_groups_for_panel(AdwPreferencesPage* page,
                                   const std::string& panel_id,
                                   const std::vector<PluginUiSlotSpec>& all_slots,
                                   AdwPluginEventCallback on_event) {
  if (page == nullptr || panel_id.empty())
    return 0;
  const std::string target_slot = "settings.group:" + panel_id;
  std::vector<const PluginUiSlotSpec*> matched;
  for (const auto& s : all_slots) {
    if (s.slot == target_slot && !s.widgets.empty())
      matched.push_back(&s);
  }
  std::sort(matched.begin(), matched.end(),
            [](const PluginUiSlotSpec* a, const PluginUiSlotSpec* b) {
              if (a->order != b->order)
                return a->order < b->order;
              return a->key < b->key;
            });
  for (const auto* s : matched)
    append_plugin_slot_to_preferences_page(page, *s, on_event);
  return static_cast<int>(matched.size());
}

}  // namespace winome::settings
