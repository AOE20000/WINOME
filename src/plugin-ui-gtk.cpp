// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// GTK4 declarative GNOME Shell plugin UI renderer (P5-3).

#include "plugin-ui-gtk.h"
#include "i18n.h"
#include "shell-touch-compat.h"
#include "winome-i18n.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <unordered_map>
#include <utility>

namespace winome {
namespace {

struct WidgetEventCtx {
  std::string plugin_id;
  std::string slot;
  std::string widget_id;
  PluginUiEventCallback cb;
  std::vector<std::string> option_ids;
  std::vector<std::string> options;
};

void destroy_ctx(gpointer p, GClosure*) {
  delete static_cast<WidgetEventCtx*>(p);
}

std::string json_quote(const std::string& s) {
  std::string out;
  plugin_ui_append_json_escaped(s, &out);
  return out;
}

std::string resolve_plugin_text(const std::string& raw) {
  if (raw.find("{{") == std::string::npos)
    return raw;
  (void)current_locale();
  return i18n::resolve_text_tokens(raw);
}

PluginWidgetSpec localize_widget_display(const PluginWidgetSpec& in) {
  PluginWidgetSpec out = in;
  out.title = resolve_plugin_text(in.title);
  out.subtitle = resolve_plugin_text(in.subtitle);
  out.text = resolve_plugin_text(in.text);
  out.tooltip = resolve_plugin_text(in.tooltip);
  out.placeholder = resolve_plugin_text(in.placeholder);
  out.badge_text = resolve_plugin_text(in.badge_text);
  for (auto& opt : out.options)
    opt = resolve_plugin_text(opt);
  return out;
}

void apply_extra_css_classes(GtkWidget* w, const std::string& css_class) {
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
          cls == "numeric" || cls == "circular") {
        gtk_widget_add_css_class(w, cls.c_str());
      }
    }
    i = j;
  }
}

void on_button_clicked(GtkButton*, gpointer ud) {
  auto* ctx = static_cast<WidgetEventCtx*>(ud);
  if (ctx && ctx->cb)
    ctx->cb(ctx->plugin_id, ctx->slot, ctx->widget_id, "click", "null");
}

void on_widget_secondary_click(GtkGestureClick* gesture,
                               int /*n_press*/,
                               double /*x*/,
                               double /*y*/,
                               gpointer ud) {
  auto* ctx = static_cast<WidgetEventCtx*>(ud);
  if (!ctx || !ctx->cb)
    return;
  const guint button =
      gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture));
  if (button == GDK_BUTTON_MIDDLE) {
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    ctx->cb(ctx->plugin_id, ctx->slot, ctx->widget_id, "middle_click", "null");
  } else if (button == GDK_BUTTON_SECONDARY) {
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    ctx->cb(ctx->plugin_id, ctx->slot, ctx->widget_id, "right_click", "null");
  }
}

void attach_plugin_secondary_clicks(GtkWidget* widget,
                                    const std::string& plugin_id,
                                    const std::string& slot,
                                    const std::string& widget_id,
                                    const PluginUiEventCallback& on_event) {
  if (widget == nullptr || widget_id.empty() || !on_event)
    return;
  GtkGesture* click = gtk_gesture_click_new();
  gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
  auto* ctx = new WidgetEventCtx{plugin_id, slot, widget_id, on_event, {}, {}};
  g_signal_connect_data(click, "released",
                        G_CALLBACK(on_widget_secondary_click), ctx, destroy_ctx,
                        static_cast<GConnectFlags>(0));
  gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(click));
}

void on_switch_state_changed(GObject* obj, GParamSpec*, gpointer ud) {
  auto* ctx = static_cast<WidgetEventCtx*>(ud);
  if (!ctx || !ctx->cb)
    return;
  const bool active = gtk_switch_get_active(GTK_SWITCH(obj)) != FALSE;
  ctx->cb(ctx->plugin_id, ctx->slot, ctx->widget_id, "toggle",
          active ? "true" : "false");
}

void on_toggle_button_toggled(GtkToggleButton* btn, gpointer ud) {
  auto* ctx = static_cast<WidgetEventCtx*>(ud);
  if (!ctx || !ctx->cb)
    return;
  const bool active = gtk_toggle_button_get_active(btn) != FALSE;
  ctx->cb(ctx->plugin_id, ctx->slot, ctx->widget_id, "toggle",
          active ? "true" : "false");
}

void on_scale_value_changed(GtkRange* range, gpointer ud) {
  auto* ctx = static_cast<WidgetEventCtx*>(ud);
  if (!ctx || !ctx->cb)
    return;
  const double v = gtk_range_get_value(range);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.6g", v);
  ctx->cb(ctx->plugin_id, ctx->slot, ctx->widget_id, "change", buf);
}

void on_dropdown_selected(GObject* obj, GParamSpec*, gpointer ud) {
  auto* ctx = static_cast<WidgetEventCtx*>(ud);
  if (!ctx || !ctx->cb)
    return;
  const guint idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(obj));
  if (idx == GTK_INVALID_LIST_POSITION)
    return;
  std::string label;
  if (idx < ctx->option_ids.size())
    label = ctx->option_ids[idx];
  else if (idx < ctx->options.size())
    label = ctx->options[idx];
  const std::string val = "{\"index\":" + std::to_string(idx) +
                          ",\"value\":" + json_quote(label) + "}";
  ctx->cb(ctx->plugin_id, ctx->slot, ctx->widget_id, "select", val);
}

void on_entry_activate(GtkEntry* entry, gpointer ud) {
  auto* ctx = static_cast<WidgetEventCtx*>(ud);
  if (!ctx || !ctx->cb)
    return;
  const char* txt = gtk_editable_get_text(GTK_EDITABLE(entry));
  ctx->cb(ctx->plugin_id, ctx->slot, ctx->widget_id, "submit",
          json_quote(txt ? txt : ""));
}

struct MenuItemCtx {
  std::string plugin_id;
  std::string slot;
  std::string widget_id;
  int index = 0;
  std::string value;
  PluginUiEventCallback cb;
  GtkWidget* popover = nullptr;
};

void on_menu_item_clicked(GtkButton*, gpointer ud) {
  auto* ctx = static_cast<MenuItemCtx*>(ud);
  if (!ctx)
    return;
  if (ctx->popover != nullptr)
    gtk_popover_popdown(GTK_POPOVER(ctx->popover));
  if (ctx->cb) {
    const std::string val = "{\"index\":" + std::to_string(ctx->index) +
                            ",\"value\":" + json_quote(ctx->value) + "}";
    ctx->cb(ctx->plugin_id, ctx->slot, ctx->widget_id, "menu_select", val);
  }
}

GtkWidget* make_row_chrome(const PluginWidgetSpec& spec,
                           GtkWidget* suffix_widget) {
  GtkWidget* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_widget_add_css_class(row, "plugin-ui-row");
  gtk_widget_set_hexpand(row, TRUE);
  gtk_widget_set_margin_top(row, 4);
  gtk_widget_set_margin_bottom(row, 4);
  gtk_widget_set_margin_start(row, 6);
  gtk_widget_set_margin_end(row, 6);

  if (!spec.icon.empty()) {
    GtkWidget* img = gtk_image_new_from_icon_name(spec.icon.c_str());
    gtk_image_set_pixel_size(GTK_IMAGE(img), 16);
    gtk_widget_set_valign(img, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(row), img);
  }

  GtkWidget* text_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
  gtk_widget_set_hexpand(text_box, TRUE);
  gtk_widget_set_valign(text_box, GTK_ALIGN_CENTER);

  const std::string& main_title = !spec.title.empty() ? spec.title : spec.text;
  if (!main_title.empty()) {
    GtkWidget* lbl = gtk_label_new(main_title.c_str());
    gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
    gtk_box_append(GTK_BOX(text_box), lbl);
  }
  if (!spec.subtitle.empty()) {
    GtkWidget* sub = gtk_label_new(spec.subtitle.c_str());
    gtk_label_set_xalign(GTK_LABEL(sub), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(sub), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(sub, "dim-label");
    gtk_widget_add_css_class(sub, "caption");
    gtk_box_append(GTK_BOX(text_box), sub);
  }
  gtk_box_append(GTK_BOX(row), text_box);

  if (!spec.badge_text.empty()) {
    GtkWidget* badge = gtk_label_new(spec.badge_text.c_str());
    gtk_widget_add_css_class(badge, "plugin-ui-badge");
    gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(row), badge);
  }

  if (suffix_widget != nullptr) {
    gtk_widget_set_valign(suffix_widget, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(row), suffix_widget);
  }
  return row;
}

}  // namespace

GtkWidget* build_plugin_widget_gtk(const PluginWidgetSpec& raw_spec,
                                   const std::string& plugin_id,
                                   const std::string& slot,
                                   PluginUiSurface surface,
                                   PluginUiEventCallback on_event) {
  const PluginWidgetSpec spec = localize_widget_display(raw_spec);
  GtkWidget* out = nullptr;
  const bool compact = (surface == PluginUiSurface::PanelCompact);

  switch (spec.type) {
    case PluginWidgetType::Button:
    case PluginWidgetType::IconButton: {
      GtkWidget* btn = gtk_button_new();
      if (compact)
        gtk_widget_add_css_class(btn, "panel-button");
      else
        gtk_widget_add_css_class(btn, "plugin-ui-button");
      GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
      gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
      if (!spec.icon.empty()) {
        GtkWidget* img = gtk_image_new_from_icon_name(spec.icon.c_str());
        gtk_image_set_pixel_size(GTK_IMAGE(img), 16);
        gtk_box_append(GTK_BOX(box), img);
      }
      const std::string label = !spec.text.empty() ? spec.text : spec.title;
      if (spec.type != PluginWidgetType::IconButton && !label.empty()) {
        GtkWidget* lbl = gtk_label_new(label.c_str());
        gtk_box_append(GTK_BOX(box), lbl);
      }
      gtk_button_set_child(GTK_BUTTON(btn), box);
      auto* ctx = new WidgetEventCtx{plugin_id, slot, spec.id, on_event, {}, {}};
      g_signal_connect_data(btn, "clicked", G_CALLBACK(on_button_clicked),
                            ctx, destroy_ctx, static_cast<GConnectFlags>(0));
      out = btn;
      break;
    }

    case PluginWidgetType::MenuButton: {
      GtkWidget* mbtn = gtk_menu_button_new();
      if (compact)
        gtk_widget_add_css_class(mbtn, "panel-button");
      GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
      if (!spec.icon.empty()) {
        GtkWidget* img = gtk_image_new_from_icon_name(spec.icon.c_str());
        gtk_image_set_pixel_size(GTK_IMAGE(img), 16);
        gtk_box_append(GTK_BOX(box), img);
      }
      const std::string label = !spec.text.empty() ? spec.text : spec.title;
      if (!label.empty()) {
        GtkWidget* lbl = gtk_label_new(label.c_str());
        gtk_box_append(GTK_BOX(box), lbl);
      }
      gtk_menu_button_set_child(GTK_MENU_BUTTON(mbtn), box);

      GtkWidget* pop = gtk_popover_new();
      GtkWidget* list_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
      gtk_widget_set_margin_top(list_box, 4);
      gtk_widget_set_margin_bottom(list_box, 4);
      gtk_widget_set_margin_start(list_box, 4);
      gtk_widget_set_margin_end(list_box, 4);
      for (size_t i = 0; i < spec.options.size(); ++i) {
        GtkWidget* item = gtk_button_new_with_label(spec.options[i].c_str());
        gtk_widget_add_css_class(item, "flat");
        gtk_widget_set_halign(item, GTK_ALIGN_FILL);
        const std::string val =
            (i < raw_spec.option_ids.size())
                ? raw_spec.option_ids[i]
                : (i < raw_spec.options.size() ? raw_spec.options[i]
                                               : spec.options[i]);
        auto* mctx = new MenuItemCtx{
            plugin_id, slot, spec.id, static_cast<int>(i), val, on_event, pop};
        g_signal_connect_data(
            item, "clicked", G_CALLBACK(on_menu_item_clicked), mctx,
            [](gpointer p, GClosure*) { delete static_cast<MenuItemCtx*>(p); },
            static_cast<GConnectFlags>(0));
        gtk_box_append(GTK_BOX(list_box), item);
      }
      gtk_popover_set_child(GTK_POPOVER(pop), list_box);
      gtk_menu_button_set_popover(GTK_MENU_BUTTON(mbtn), pop);
      out = mbtn;
      break;
    }

    case PluginWidgetType::SwitchRow: {
      if (compact) {
        GtkWidget* tbtn = gtk_toggle_button_new();
        gtk_widget_add_css_class(tbtn, "panel-button");
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(tbtn),
                                     spec.value_bool ? TRUE : FALSE);
        GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        if (!spec.icon.empty()) {
          GtkWidget* img = gtk_image_new_from_icon_name(spec.icon.c_str());
          gtk_image_set_pixel_size(GTK_IMAGE(img), 16);
          gtk_box_append(GTK_BOX(box), img);
        }
        const std::string lbl_txt = !spec.title.empty() ? spec.title : spec.text;
        if (!lbl_txt.empty())
          gtk_box_append(GTK_BOX(box), gtk_label_new(lbl_txt.c_str()));
        gtk_button_set_child(GTK_BUTTON(tbtn), box);
        auto* ctx = new WidgetEventCtx{plugin_id, slot, spec.id, on_event, {}, {}};
        g_signal_connect_data(tbtn, "toggled",
                              G_CALLBACK(on_toggle_button_toggled), ctx,
                              destroy_ctx, static_cast<GConnectFlags>(0));
        out = tbtn;
      } else {
        GtkWidget* sw = gtk_switch_new();
        gtk_switch_set_active(GTK_SWITCH(sw), spec.value_bool ? TRUE : FALSE);
        auto* ctx = new WidgetEventCtx{plugin_id, slot, spec.id, on_event, {}, {}};
        g_signal_connect_data(sw, "notify::active",
                              G_CALLBACK(on_switch_state_changed), ctx,
                              destroy_ctx, static_cast<GConnectFlags>(0));
        out = make_row_chrome(spec, sw);
      }
      break;
    }

    case PluginWidgetType::SliderRow: {
      const double lo = spec.min_val;
      const double hi = (spec.max_val > spec.min_val) ? spec.max_val : (lo + 100.0);
      const double st = (spec.step > 0.0) ? spec.step : 1.0;
      GtkWidget* scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL,
                                                  lo, hi, st);
      winome::attach_touch_scale_compat(scale);
      gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
      gtk_range_set_value(GTK_RANGE(scale), std::clamp(spec.value_num, lo, hi));
      gtk_widget_set_hexpand(scale, TRUE);
      gtk_widget_set_size_request(scale, compact ? 96 : 160, -1);
      auto* ctx = new WidgetEventCtx{plugin_id, slot, spec.id, on_event, {}, {}};
      g_signal_connect_data(scale, "value-changed",
                            G_CALLBACK(on_scale_value_changed), ctx,
                            destroy_ctx, static_cast<GConnectFlags>(0));
      if (compact) {
        out = scale;
      } else {
        GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        gtk_widget_set_hexpand(vbox, TRUE);
        gtk_box_append(GTK_BOX(vbox), make_row_chrome(spec, nullptr));
        gtk_box_append(GTK_BOX(vbox), scale);
        out = vbox;
      }
      break;
    }

    case PluginWidgetType::ComboRow: {
      std::vector<const char*> c_opts;
      c_opts.reserve(spec.options.size() + 1);
      for (const auto& o : spec.options)
        c_opts.push_back(o.c_str());
      c_opts.push_back(nullptr);
      GtkWidget* dd = gtk_drop_down_new_from_strings(c_opts.data());
      if (!spec.options.empty()) {
        const guint idx = static_cast<guint>(std::clamp(
            spec.selected_index, 0, static_cast<int>(spec.options.size()) - 1));
        gtk_drop_down_set_selected(GTK_DROP_DOWN(dd), idx);
      }
      auto* ctx = new WidgetEventCtx{
          plugin_id, slot, spec.id, on_event, raw_spec.option_ids,
          raw_spec.options};
      g_signal_connect_data(dd, "notify::selected",
                            G_CALLBACK(on_dropdown_selected), ctx, destroy_ctx,
                            static_cast<GConnectFlags>(0));
      out = compact ? dd : make_row_chrome(spec, dd);
      break;
    }

    case PluginWidgetType::EntryRow: {
      GtkWidget* entry = gtk_entry_new();
      if (!spec.value_str.empty())
        gtk_editable_set_text(GTK_EDITABLE(entry), spec.value_str.c_str());
      if (!spec.placeholder.empty())
        gtk_entry_set_placeholder_text(GTK_ENTRY(entry), spec.placeholder.c_str());
      gtk_widget_set_hexpand(entry, TRUE);
      auto* ctx = new WidgetEventCtx{plugin_id, slot, spec.id, on_event, {}, {}};
      g_signal_connect_data(entry, "activate", G_CALLBACK(on_entry_activate),
                            ctx, destroy_ctx, static_cast<GConnectFlags>(0));
      out = compact ? entry : make_row_chrome(spec, entry);
      break;
    }

    case PluginWidgetType::ProgressBar: {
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
      gtk_widget_set_hexpand(pb, TRUE);
      if (compact || spec.title.empty()) {
        out = pb;
      } else {
        GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        gtk_box_append(GTK_BOX(vbox), make_row_chrome(spec, nullptr));
        gtk_box_append(GTK_BOX(vbox), pb);
        out = vbox;
      }
      break;
    }

    case PluginWidgetType::LevelBar: {
      const double lo = spec.min_val;
      const double hi = (spec.max_val > spec.min_val) ? spec.max_val : 100.0;
      GtkWidget* lb = gtk_level_bar_new_for_interval(lo, hi);
      gtk_level_bar_set_value(GTK_LEVEL_BAR(lb),
                              std::clamp(spec.value_num, lo, hi));
      gtk_widget_set_hexpand(lb, TRUE);
      if (compact || spec.title.empty()) {
        out = lb;
      } else {
        GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        gtk_box_append(GTK_BOX(vbox), make_row_chrome(spec, nullptr));
        gtk_box_append(GTK_BOX(vbox), lb);
        out = vbox;
      }
      break;
    }

    case PluginWidgetType::Badge: {
      const std::string txt = !spec.text.empty() ? spec.text : spec.badge_text;
      GtkWidget* lbl = gtk_label_new(txt.c_str());
      gtk_widget_add_css_class(lbl, "plugin-ui-badge");
      out = lbl;
      break;
    }

    case PluginWidgetType::Label: {
      const std::string txt = !spec.text.empty() ? spec.text : spec.title;
      GtkWidget* lbl = gtk_label_new(txt.c_str());
      gtk_label_set_xalign(GTK_LABEL(lbl), compact ? 0.5f : 0.0f);
      if (!compact)
        gtk_label_set_wrap(GTK_LABEL(lbl), TRUE);
      out = lbl;
      break;
    }

    case PluginWidgetType::Separator: {
      out = gtk_separator_new(compact ? GTK_ORIENTATION_VERTICAL
                                      : GTK_ORIENTATION_HORIZONTAL);
      break;
    }

    case PluginWidgetType::ExpanderRow: {
      const std::string title = !spec.title.empty() ? spec.title : spec.text;
      GtkWidget* exp = gtk_expander_new(title.c_str());
      gtk_expander_set_expanded(GTK_EXPANDER(exp), spec.value_bool ? TRUE : FALSE);
      GtkWidget* child_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
      gtk_widget_set_margin_start(child_box, 12);
      for (const auto& ch : spec.children) {
        GtkWidget* cw =
            build_plugin_widget_gtk(ch, plugin_id, slot, surface, on_event);
        if (cw != nullptr)
          gtk_box_append(GTK_BOX(child_box), cw);
      }
      gtk_expander_set_child(GTK_EXPANDER(exp), child_box);
      out = exp;
      break;
    }

    case PluginWidgetType::PreferencesGroup:
    case PluginWidgetType::StatusCard: {
      GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
      gtk_widget_add_css_class(box, spec.type == PluginWidgetType::StatusCard
                                        ? "plugin-ui-status-card"
                                        : "plugin-ui-group");
      gtk_widget_set_hexpand(box, TRUE);
      if (!spec.title.empty() || !spec.subtitle.empty() || !spec.icon.empty())
        gtk_box_append(GTK_BOX(box), make_row_chrome(spec, nullptr));
      for (const auto& ch : spec.children) {
        GtkWidget* cw =
            build_plugin_widget_gtk(ch, plugin_id, slot, surface, on_event);
        if (cw != nullptr)
          gtk_box_append(GTK_BOX(box), cw);
      }
      out = box;
      break;
    }

    case PluginWidgetType::ActionRow:
    default: {
      if (spec.activatable || !spec.id.empty()) {
        GtkWidget* btn = gtk_button_new();
        gtk_widget_add_css_class(btn, compact ? "panel-button" : "flat");
        gtk_button_set_child(GTK_BUTTON(btn), make_row_chrome(spec, nullptr));
        auto* ctx = new WidgetEventCtx{plugin_id, slot, spec.id, on_event, {}, {}};
        g_signal_connect_data(btn, "clicked", G_CALLBACK(on_button_clicked),
                              ctx, destroy_ctx, static_cast<GConnectFlags>(0));
        out = btn;
      } else {
        out = make_row_chrome(spec, nullptr);
      }
      break;
    }
  }

  if (out != nullptr) {
    if (!spec.tooltip.empty())
      gtk_widget_set_tooltip_text(out, spec.tooltip.c_str());
    gtk_widget_set_sensitive(out, spec.enabled ? TRUE : FALSE);
    apply_extra_css_classes(out, spec.css_class);
    if (!spec.id.empty() && on_event &&
        spec.type != PluginWidgetType::Separator) {
      attach_plugin_secondary_clicks(out, plugin_id, slot, spec.id, on_event);
    }
  }
  return out;
}

void rebuild_plugin_slot_box_gtk(GtkWidget* container,
                                 const std::string& slot_name,
                                 const std::vector<PluginUiSlotSpec>& slots,
                                 PluginUiSurface surface,
                                 PluginUiEventCallback on_event) {
  if (container == nullptr || !GTK_IS_BOX(container))
    return;

  while (GtkWidget* child = gtk_widget_get_first_child(container))
    gtk_box_remove(GTK_BOX(container), child);

  std::vector<const PluginUiSlotSpec*> matched;
  for (const auto& s : slots) {
    if (s.slot == slot_name && !s.widgets.empty())
      matched.push_back(&s);
  }
  std::sort(matched.begin(), matched.end(),
            [](const PluginUiSlotSpec* a, const PluginUiSlotSpec* b) {
              if (a->order != b->order)
                return a->order < b->order;
              return a->key < b->key;
            });

  int appended = 0;
  for (const auto* s : matched) {
    for (const auto& w : s->widgets) {
      GtkWidget* widget =
          build_plugin_widget_gtk(w, s->plugin_id, s->slot, surface, on_event);
      if (widget != nullptr) {
        gtk_box_append(GTK_BOX(container), widget);
        ++appended;
      }
    }
  }
  gtk_widget_set_visible(container, appended > 0 ? TRUE : FALSE);
}

void show_plugin_dialog_gtk(const PluginDialogSpec& raw_spec,
                            PluginUiEventCallback on_event) {
  PluginDialogSpec spec = raw_spec;
  spec.title = resolve_plugin_text(raw_spec.title);
  spec.body = resolve_plugin_text(raw_spec.body);
  spec.confirm_label = resolve_plugin_text(raw_spec.confirm_label);
  spec.cancel_label = resolve_plugin_text(raw_spec.cancel_label);

  GtkWidget* win = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(win),
                       spec.title.empty() ? "WINOME Extension"
                                          : spec.title.c_str());
  gtk_window_set_default_size(GTK_WINDOW(win), 400, -1);
  gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
  gtk_widget_add_css_class(win, "plugin-ui-dialog");

  GtkWidget* root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_top(root, 20);
  gtk_widget_set_margin_bottom(root, 18);
  gtk_widget_set_margin_start(root, 22);
  gtk_widget_set_margin_end(root, 22);

  if (!spec.title.empty()) {
    GtkWidget* heading = gtk_label_new(spec.title.c_str());
    gtk_label_set_xalign(GTK_LABEL(heading), 0.0f);
    gtk_widget_add_css_class(heading, "title-3");
    gtk_box_append(GTK_BOX(root), heading);
  }
  if (!spec.body.empty()) {
    GtkWidget* body = gtk_label_new(spec.body.c_str());
    gtk_label_set_xalign(GTK_LABEL(body), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(body), TRUE);
    gtk_box_append(GTK_BOX(root), body);
  }

  for (const auto& w : spec.widgets) {
    GtkWidget* child = build_plugin_widget_gtk(
        w, spec.plugin_id, "dialog:" + spec.dialog_id,
        PluginUiSurface::DialogForm, on_event);
    if (child != nullptr)
      gtk_box_append(GTK_BOX(root), child);
  }

  GtkWidget* actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(actions, GTK_ALIGN_END);
  gtk_widget_set_margin_top(actions, 6);

  struct DialogBtnCtx {
    GtkWidget* win;
    std::string plugin_id;
    std::string dialog_id;
    std::string response;
    PluginUiEventCallback cb;
  };
  auto wire_btn = [&](const std::string& label, const std::string& resp,
                      const char* css) {
    GtkWidget* b = gtk_button_new_with_label(label.c_str());
    if (css != nullptr)
      gtk_widget_add_css_class(b, css);
    auto* dctx =
        new DialogBtnCtx{win, spec.plugin_id, spec.dialog_id, resp, on_event};
    g_signal_connect_data(
        b, "clicked",
        G_CALLBACK(+[](GtkButton*, gpointer ud) {
          auto* d = static_cast<DialogBtnCtx*>(ud);
          if (d && d->cb) {
            d->cb(d->plugin_id, "dialog", d->dialog_id, "dialog_response",
                  json_quote(d->response));
          }
          if (d && d->win)
            gtk_window_close(GTK_WINDOW(d->win));
        }),
        dctx,
        [](gpointer p, GClosure*) { delete static_cast<DialogBtnCtx*>(p); },
        static_cast<GConnectFlags>(0));
    gtk_box_append(GTK_BOX(actions), b);
  };

  if (!spec.cancel_label.empty())
    wire_btn(spec.cancel_label, "cancel", nullptr);
  const std::string confirm =
      spec.confirm_label.empty() ? "OK" : spec.confirm_label;
  wire_btn(confirm, "confirm",
           spec.destructive ? "destructive-action" : "suggested-action");

  gtk_box_append(GTK_BOX(root), actions);
  gtk_window_set_child(GTK_WINDOW(win), root);
  gtk_window_present(GTK_WINDOW(win));
}

}  // namespace winome
