// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shared declarative GNOME / Adwaita plugin UI schema JSON parser/serializer
// and canonical extension slot registry helpers (P5-3 & P5-4).

#include "plugin-ui-schema.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace winome {

namespace {

constexpr int kMaxWidgetDepth = 6;
constexpr size_t kMaxWidgetsPerList = 64;
constexpr size_t kMaxOptionsPerWidget = 64;

void skip_ws(const std::string& s, size_t* pos) {
  while (*pos < s.size() &&
         std::isspace(static_cast<unsigned char>(s[*pos]))) {
    ++(*pos);
  }
}

bool hex4_to_u16(const std::string& s, size_t pos, uint16_t* out) {
  if (pos + 4 > s.size())
    return false;
  uint16_t val = 0;
  for (size_t i = 0; i < 4; ++i) {
    const char c = s[pos + i];
    uint16_t d = 0;
    if (c >= '0' && c <= '9') d = static_cast<uint16_t>(c - '0');
    else if (c >= 'a' && c <= 'f') d = static_cast<uint16_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') d = static_cast<uint16_t>(c - 'A' + 10);
    else return false;
    val = static_cast<uint16_t>((val << 4) | d);
  }
  *out = val;
  return true;
}

void append_utf8_cp(uint32_t cp, std::string* out) {
  if (cp <= 0x7F) {
    out->push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out->push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out->push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out->push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

bool parse_json_string(const std::string& s, size_t* pos, std::string* out) {
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '"')
    return false;
  ++(*pos);
  std::string res;
  while (*pos < s.size()) {
    const char ch = s[(*pos)++];
    if (ch == '"') {
      *out = std::move(res);
      return true;
    }
    if (ch == '\\') {
      if (*pos >= s.size())
        return false;
      const char esc = s[(*pos)++];
      switch (esc) {
        case '"': res.push_back('"'); break;
        case '\\': res.push_back('\\'); break;
        case '/': res.push_back('/'); break;
        case 'b': res.push_back('\b'); break;
        case 'f': res.push_back('\f'); break;
        case 'n': res.push_back('\n'); break;
        case 'r': res.push_back('\r'); break;
        case 't': res.push_back('\t'); break;
        case 'u': {
          uint16_t w1 = 0;
          if (!hex4_to_u16(s, *pos, &w1))
            return false;
          *pos += 4;
          uint32_t cp = w1;
          if (w1 >= 0xD800 && w1 <= 0xDBFF &&
              *pos + 6 <= s.size() && s[*pos] == '\\' && s[*pos + 1] == 'u') {
            uint16_t w2 = 0;
            if (hex4_to_u16(s, *pos + 2, &w2) && w2 >= 0xDC00 && w2 <= 0xDFFF) {
              *pos += 6;
              cp = 0x10000 + (((static_cast<uint32_t>(w1 - 0xD800)) << 10) |
                              static_cast<uint32_t>(w2 - 0xDC00));
            }
          }
          append_utf8_cp(cp, &res);
          break;
        }
        default: res.push_back(esc); break;
      }
    } else {
      res.push_back(ch);
    }
  }
  return false;
}

bool parse_json_bool(const std::string& s, size_t* pos, bool* out) {
  skip_ws(s, pos);
  if (s.compare(*pos, 4, "true") == 0) {
    *pos += 4;
    *out = true;
    return true;
  }
  if (s.compare(*pos, 5, "false") == 0) {
    *pos += 5;
    *out = false;
    return true;
  }
  return false;
}

bool parse_json_double(const std::string& s, size_t* pos, double* out) {
  skip_ws(s, pos);
  if (*pos >= s.size())
    return false;
  const char* begin = s.c_str() + *pos;
  char* end = nullptr;
  const double v = std::strtod(begin, &end);
  if (end == begin || !std::isfinite(v))
    return false;
  *pos = static_cast<size_t>(end - s.c_str());
  *out = v;
  return true;
}

bool parse_json_int(const std::string& s, size_t* pos, int* out) {
  double v = 0.0;
  if (!parse_json_double(s, pos, &v))
    return false;
  *out = static_cast<int>(std::llround(v));
  return true;
}

bool skip_json_value(const std::string& s, size_t* pos) {
  skip_ws(s, pos);
  if (*pos >= s.size())
    return false;
  const char c = s[*pos];
  if (c == '"') {
    std::string dummy;
    return parse_json_string(s, pos, &dummy);
  }
  if (c == '{' || c == '[') {
    const char open = c;
    const char close = (c == '{') ? '}' : ']';
    int depth = 1;
    ++(*pos);
    while (*pos < s.size() && depth > 0) {
      if (s[*pos] == '"') {
        std::string dummy;
        if (!parse_json_string(s, pos, &dummy))
          return false;
        continue;
      }
      if (s[*pos] == open)
        ++depth;
      else if (s[*pos] == close)
        --depth;
      ++(*pos);
    }
    return depth == 0;
  }
  while (*pos < s.size() && s[*pos] != ',' && s[*pos] != '}' &&
         s[*pos] != ']' && !std::isspace(static_cast<unsigned char>(s[*pos]))) {
    ++(*pos);
  }
  return true;
}

bool parse_json_string_array(const std::string& s,
                             size_t* pos,
                             std::vector<std::string>* out) {
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '[')
    return false;
  ++(*pos);
  out->clear();
  while (*pos < s.size()) {
    skip_ws(s, pos);
    if (*pos >= s.size())
      return false;
    if (s[*pos] == ']') {
      ++(*pos);
      return true;
    }
    if (s[*pos] == ',') {
      ++(*pos);
      continue;
    }
    std::string val;
    if (!parse_json_string(s, pos, &val))
      return false;
    if (out->size() < kMaxOptionsPerWidget)
      out->push_back(std::move(val));
  }
  return false;
}

bool parse_widget_object(const std::string& s,
                         size_t* pos,
                         int depth,
                         PluginWidgetSpec* out,
                         std::string* out_err);

bool parse_widget_array(const std::string& s,
                        size_t* pos,
                        int depth,
                        std::vector<PluginWidgetSpec>* out,
                        std::string* out_err) {
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '[') {
    if (out_err) *out_err = "expected '[' for widget array";
    return false;
  }
  ++(*pos);
  out->clear();
  while (*pos < s.size()) {
    skip_ws(s, pos);
    if (*pos >= s.size()) {
      if (out_err) *out_err = "unterminated widget array";
      return false;
    }
    if (s[*pos] == ']') {
      ++(*pos);
      return true;
    }
    if (s[*pos] == ',') {
      ++(*pos);
      continue;
    }
    PluginWidgetSpec w;
    if (!parse_widget_object(s, pos, depth, &w, out_err))
      return false;
    if (out->size() < kMaxWidgetsPerList)
      out->push_back(std::move(w));
  }
  if (out_err) *out_err = "unterminated widget array";
  return false;
}

bool parse_widget_object(const std::string& s,
                         size_t* pos,
                         int depth,
                         PluginWidgetSpec* out,
                         std::string* out_err) {
  if (depth > kMaxWidgetDepth) {
    if (out_err) *out_err = "widget nesting depth exceeded";
    return false;
  }
  *out = PluginWidgetSpec{};
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '{') {
    if (out_err) *out_err = "expected '{' for widget object";
    return false;
  }
  ++(*pos);
  while (*pos < s.size()) {
    skip_ws(s, pos);
    if (*pos >= s.size())
      break;
    if (s[*pos] == '}') {
      ++(*pos);
      if (out->type == PluginWidgetType::Unknown) {
        if (out_err) *out_err = "unknown or missing widget type";
        return false;
      }
      return true;
    }
    if (s[*pos] == ',') {
      ++(*pos);
      continue;
    }
    std::string key;
    if (!parse_json_string(s, pos, &key)) {
      if (out_err) *out_err = "expected widget key";
      return false;
    }
    skip_ws(s, pos);
    if (*pos >= s.size() || s[*pos] != ':') {
      if (out_err) *out_err = "expected ':' after widget key";
      return false;
    }
    ++(*pos);

    if (key == "id") {
      if (!parse_json_string(s, pos, &out->id)) return false;
    } else if (key == "type") {
      std::string t;
      if (!parse_json_string(s, pos, &t)) return false;
      out->type = parse_plugin_widget_type(t);
    } else if (key == "title") {
      if (!parse_json_string(s, pos, &out->title)) return false;
    } else if (key == "subtitle" || key == "description") {
      if (!parse_json_string(s, pos, &out->subtitle)) return false;
    } else if (key == "icon") {
      if (!parse_json_string(s, pos, &out->icon)) return false;
    } else if (key == "text" || key == "label") {
      if (!parse_json_string(s, pos, &out->text)) return false;
    } else if (key == "tooltip") {
      if (!parse_json_string(s, pos, &out->tooltip)) return false;
    } else if (key == "placeholder") {
      if (!parse_json_string(s, pos, &out->placeholder)) return false;
    } else if (key == "badge_text" || key == "badge") {
      if (!parse_json_string(s, pos, &out->badge_text)) return false;
    } else if (key == "css_class" || key == "style") {
      if (!parse_json_string(s, pos, &out->css_class)) return false;
    } else if (key == "value_bool" || key == "active" || key == "expanded") {
      if (!parse_json_bool(s, pos, &out->value_bool)) return false;
    } else if (key == "value_num" || key == "value") {
      skip_ws(s, pos);
      if (*pos < s.size() && s[*pos] == '"') {
        if (!parse_json_string(s, pos, &out->value_str)) return false;
      } else if (*pos < s.size() && (s[*pos] == 't' || s[*pos] == 'f')) {
        if (!parse_json_bool(s, pos, &out->value_bool)) return false;
      } else {
        if (!parse_json_double(s, pos, &out->value_num)) return false;
      }
    } else if (key == "min_val" || key == "min") {
      if (!parse_json_double(s, pos, &out->min_val)) return false;
    } else if (key == "max_val" || key == "max") {
      if (!parse_json_double(s, pos, &out->max_val)) return false;
    } else if (key == "step") {
      if (!parse_json_double(s, pos, &out->step)) return false;
    } else if (key == "value_str") {
      if (!parse_json_string(s, pos, &out->value_str)) return false;
    } else if (key == "options" || key == "items") {
      if (!parse_json_string_array(s, pos, &out->options)) return false;
    } else if (key == "option_ids") {
      if (!parse_json_string_array(s, pos, &out->option_ids)) return false;
    } else if (key == "selected_index" || key == "selected") {
      if (!parse_json_int(s, pos, &out->selected_index)) return false;
    } else if (key == "enabled" || key == "sensitive") {
      if (!parse_json_bool(s, pos, &out->enabled)) return false;
    } else if (key == "activatable") {
      if (!parse_json_bool(s, pos, &out->activatable)) return false;
    } else if (key == "children" || key == "widgets") {
      if (!parse_widget_array(s, pos, depth + 1, &out->children, out_err))
        return false;
    } else {
      if (!skip_json_value(s, pos))
        return false;
    }
  }
  if (out_err) *out_err = "unterminated widget object";
  return false;
}

void append_double_compact(double v, std::string* out) {
  if (!std::isfinite(v)) {
    *out += "0";
    return;
  }
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.6g", v);
  *out += buf;
}

void serialize_widget_into(const PluginWidgetSpec& w, std::string* out) {
  out->push_back('{');
  *out += "\"id\":";
  plugin_ui_append_json_escaped(w.id, out);
  *out += ",\"type\":";
  plugin_ui_append_json_escaped(plugin_widget_type_name(w.type), out);
  if (!w.title.empty()) {
    *out += ",\"title\":";
    plugin_ui_append_json_escaped(w.title, out);
  }
  if (!w.subtitle.empty()) {
    *out += ",\"subtitle\":";
    plugin_ui_append_json_escaped(w.subtitle, out);
  }
  if (!w.icon.empty()) {
    *out += ",\"icon\":";
    plugin_ui_append_json_escaped(w.icon, out);
  }
  if (!w.text.empty()) {
    *out += ",\"text\":";
    plugin_ui_append_json_escaped(w.text, out);
  }
  if (!w.tooltip.empty()) {
    *out += ",\"tooltip\":";
    plugin_ui_append_json_escaped(w.tooltip, out);
  }
  if (!w.placeholder.empty()) {
    *out += ",\"placeholder\":";
    plugin_ui_append_json_escaped(w.placeholder, out);
  }
  if (!w.badge_text.empty()) {
    *out += ",\"badge_text\":";
    plugin_ui_append_json_escaped(w.badge_text, out);
  }
  if (!w.css_class.empty()) {
    *out += ",\"css_class\":";
    plugin_ui_append_json_escaped(w.css_class, out);
  }
  if (w.value_bool)
    *out += ",\"value_bool\":true";
  if (w.type == PluginWidgetType::SliderRow ||
      w.type == PluginWidgetType::ProgressBar ||
      w.type == PluginWidgetType::LevelBar || w.value_num != 0.0) {
    *out += ",\"value_num\":";
    append_double_compact(w.value_num, out);
    *out += ",\"min_val\":";
    append_double_compact(w.min_val, out);
    *out += ",\"max_val\":";
    append_double_compact(w.max_val, out);
    *out += ",\"step\":";
    append_double_compact(w.step, out);
  }
  if (!w.value_str.empty()) {
    *out += ",\"value_str\":";
    plugin_ui_append_json_escaped(w.value_str, out);
  }
  if (!w.options.empty()) {
    *out += ",\"options\":[";
    for (size_t i = 0; i < w.options.size(); ++i) {
      if (i > 0) out->push_back(',');
      plugin_ui_append_json_escaped(w.options[i], out);
    }
    out->push_back(']');
  }
  if (!w.option_ids.empty()) {
    *out += ",\"option_ids\":[";
    for (size_t i = 0; i < w.option_ids.size(); ++i) {
      if (i > 0) out->push_back(',');
      plugin_ui_append_json_escaped(w.option_ids[i], out);
    }
    out->push_back(']');
  }
  if (w.selected_index != 0)
    *out += ",\"selected_index\":" + std::to_string(w.selected_index);
  if (!w.enabled)
    *out += ",\"enabled\":false";
  if (w.activatable)
    *out += ",\"activatable\":true";
  if (!w.children.empty()) {
    *out += ",\"children\":[";
    for (size_t i = 0; i < w.children.size(); ++i) {
      if (i > 0) out->push_back(',');
      serialize_widget_into(w.children[i], out);
    }
    out->push_back(']');
  }
  out->push_back('}');
}

bool parse_slot_object(const std::string& s,
                       size_t* pos,
                       PluginUiSlotSpec* out,
                       std::string* out_err) {
  *out = PluginUiSlotSpec{};
  skip_ws(s, pos);
  if (*pos >= s.size() || s[*pos] != '{') {
    if (out_err) *out_err = "expected '{' for slot object";
    return false;
  }
  ++(*pos);
  while (*pos < s.size()) {
    skip_ws(s, pos);
    if (*pos >= s.size())
      break;
    if (s[*pos] == '}') {
      ++(*pos);
      if (out->key.empty() && !out->plugin_id.empty() && !out->slot.empty()) {
        out->key = make_plugin_ui_slot_key(out->plugin_id, out->slot, out->item_id);
      }
      return !out->slot.empty();
    }
    if (s[*pos] == ',') {
      ++(*pos);
      continue;
    }
    std::string key;
    if (!parse_json_string(s, pos, &key))
      return false;
    skip_ws(s, pos);
    if (*pos >= s.size() || s[*pos] != ':')
      return false;
    ++(*pos);

    if (key == "key") {
      if (!parse_json_string(s, pos, &out->key)) return false;
    } else if (key == "plugin_id") {
      if (!parse_json_string(s, pos, &out->plugin_id)) return false;
    } else if (key == "slot") {
      if (!parse_json_string(s, pos, &out->slot)) return false;
    } else if (key == "item_id" || key == "id") {
      if (!parse_json_string(s, pos, &out->item_id)) return false;
    } else if (key == "order") {
      if (!parse_json_int(s, pos, &out->order)) return false;
    } else if (key == "title") {
      if (!parse_json_string(s, pos, &out->title)) return false;
    } else if (key == "icon") {
      if (!parse_json_string(s, pos, &out->icon)) return false;
    } else if (key == "widgets") {
      if (!parse_widget_array(s, pos, 0, &out->widgets, out_err)) return false;
    } else if (key == "widget") {
      PluginWidgetSpec single;
      if (!parse_widget_object(s, pos, 0, &single, out_err)) return false;
      out->widgets.push_back(std::move(single));
    } else {
      if (!skip_json_value(s, pos)) return false;
    }
  }
  if (out_err) *out_err = "unterminated slot object";
  return false;
}

bool is_safe_panel_suffix(const std::string& suffix) {
  if (suffix.empty() || suffix.size() > 48)
    return false;
  for (unsigned char c : suffix) {
    if (!(std::isalnum(c) || c == '-' || c == '_'))
      return false;
  }
  return true;
}

}  // namespace

const char* plugin_widget_type_name(PluginWidgetType type) {
  switch (type) {
    case PluginWidgetType::ActionRow: return "action_row";
    case PluginWidgetType::SwitchRow: return "switch_row";
    case PluginWidgetType::ComboRow: return "combo_row";
    case PluginWidgetType::SliderRow: return "slider_row";
    case PluginWidgetType::EntryRow: return "entry_row";
    case PluginWidgetType::ExpanderRow: return "expander_row";
    case PluginWidgetType::PreferencesGroup: return "preferences_group";
    case PluginWidgetType::Button: return "button";
    case PluginWidgetType::IconButton: return "icon_button";
    case PluginWidgetType::MenuButton: return "menu_button";
    case PluginWidgetType::ProgressBar: return "progress_bar";
    case PluginWidgetType::LevelBar: return "level_bar";
    case PluginWidgetType::Badge: return "badge";
    case PluginWidgetType::StatusCard: return "status_card";
    case PluginWidgetType::Label: return "label";
    case PluginWidgetType::Separator: return "separator";
    default: return "unknown";
  }
}

PluginWidgetType parse_plugin_widget_type(const std::string& name) {
  if (name == "action_row" || name == "row") return PluginWidgetType::ActionRow;
  if (name == "switch_row" || name == "toggle" || name == "switch")
    return PluginWidgetType::SwitchRow;
  if (name == "combo_row" || name == "combo" || name == "dropdown")
    return PluginWidgetType::ComboRow;
  if (name == "slider_row" || name == "slider")
    return PluginWidgetType::SliderRow;
  if (name == "entry_row" || name == "entry" || name == "input")
    return PluginWidgetType::EntryRow;
  if (name == "expander_row" || name == "expander")
    return PluginWidgetType::ExpanderRow;
  if (name == "preferences_group" || name == "group" || name == "section")
    return PluginWidgetType::PreferencesGroup;
  if (name == "button") return PluginWidgetType::Button;
  if (name == "icon_button") return PluginWidgetType::IconButton;
  if (name == "menu_button" || name == "menu")
    return PluginWidgetType::MenuButton;
  if (name == "progress_bar" || name == "progress")
    return PluginWidgetType::ProgressBar;
  if (name == "level_bar" || name == "level")
    return PluginWidgetType::LevelBar;
  if (name == "badge" || name == "pill") return PluginWidgetType::Badge;
  if (name == "status_card" || name == "card")
    return PluginWidgetType::StatusCard;
  if (name == "label" || name == "text") return PluginWidgetType::Label;
  if (name == "separator" || name == "divider")
    return PluginWidgetType::Separator;
  return PluginWidgetType::Unknown;
}

bool is_valid_plugin_slot(const std::string& slot) {
  static const char* kExactSlots[] = {
      "topbar.left",
      "topbar.center",
      "topbar.right",
      "quick_settings.header",
      "quick_settings.toggles",
      "quick_settings.sliders",
      "quick_settings.footer",
      "calendar.sidebar",
      "calendar.events",
      "calendar.notifications_header",
      "overview.search",
      "overview.window_menu",
      "dash.context_menu",
      "app_grid.context_menu",
      "tray.popover_header",
      "tray.popover_footer",
      "winx.menu",
      "run.providers",
      "background_apps.actions",
      "settings.panel",
      "settings.prefs",
  };
  for (const char* s : kExactSlots) {
    if (slot == s)
      return true;
  }
  const std::string settings_prefix = "settings.group:";
  if (slot.size() > settings_prefix.size() &&
      slot.compare(0, settings_prefix.size(), settings_prefix) == 0) {
    return is_safe_panel_suffix(slot.substr(settings_prefix.size()));
  }
  const std::string qs_menu_prefix = "quick_settings.menu:";
  if (slot.size() > qs_menu_prefix.size() &&
      slot.compare(0, qs_menu_prefix.size(), qs_menu_prefix) == 0) {
    return is_safe_panel_suffix(slot.substr(qs_menu_prefix.size()));
  }
  return false;
}

std::string required_capability_for_slot(const std::string& slot) {
  if (slot.rfind("topbar.", 0) == 0) return "topbar";
  if (slot.rfind("quick_settings.", 0) == 0) return "quicksettings";
  if (slot.rfind("calendar.", 0) == 0) return "calendar";
  if (slot == "overview.search") return "search";
  if (slot == "dash.context_menu" || slot == "app_grid.context_menu" ||
      slot == "overview.window_menu" || slot == "winx.menu") {
    return "context_menu";
  }
  if (slot.rfind("tray.", 0) == 0) return "tray";
  if (slot == "background_apps.actions") return "quicksettings";
  if (slot == "run.providers") return "search";
  if (slot.rfind("settings.", 0) == 0) return "settings";
  return "ui.slots";
}

std::string make_plugin_ui_slot_key(const std::string& plugin_id,
                                    const std::string& slot,
                                    const std::string& item_id) {
  if (item_id.empty())
    return plugin_id + ":" + slot;
  return plugin_id + ":" + slot + ":" + item_id;
}

void plugin_ui_append_json_escaped(const std::string& s, std::string* out) {
  out->push_back('"');
  for (unsigned char ch : s) {
    switch (ch) {
      case '"': *out += "\\\""; break;
      case '\\': *out += "\\\\"; break;
      case '\b': *out += "\\b"; break;
      case '\f': *out += "\\f"; break;
      case '\n': *out += "\\n"; break;
      case '\r': *out += "\\r"; break;
      case '\t': *out += "\\t"; break;
      default:
        if (ch < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
          *out += buf;
        } else {
          out->push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  out->push_back('"');
}

std::string serialize_plugin_widget_json(const PluginWidgetSpec& w) {
  std::string out;
  serialize_widget_into(w, &out);
  return out;
}

bool parse_plugin_widget_json(const std::string& json,
                              PluginWidgetSpec* out,
                              std::string* out_err) {
  if (out == nullptr)
    return false;
  size_t pos = 0;
  return parse_widget_object(json, &pos, 0, out, out_err);
}

std::string serialize_plugin_ui_slot_json(const PluginUiSlotSpec& spec) {
  std::string out = "{\"key\":";
  plugin_ui_append_json_escaped(spec.key, &out);
  out += ",\"plugin_id\":";
  plugin_ui_append_json_escaped(spec.plugin_id, &out);
  out += ",\"slot\":";
  plugin_ui_append_json_escaped(spec.slot, &out);
  out += ",\"item_id\":";
  plugin_ui_append_json_escaped(spec.item_id, &out);
  out += ",\"order\":" + std::to_string(spec.order);
  if (!spec.title.empty()) {
    out += ",\"title\":";
    plugin_ui_append_json_escaped(spec.title, &out);
  }
  if (!spec.icon.empty()) {
    out += ",\"icon\":";
    plugin_ui_append_json_escaped(spec.icon, &out);
  }
  out += ",\"widgets\":[";
  for (size_t i = 0; i < spec.widgets.size(); ++i) {
    if (i > 0) out.push_back(',');
    serialize_widget_into(spec.widgets[i], &out);
  }
  out += "]}";
  return out;
}

bool parse_plugin_ui_slot_json(const std::string& json,
                               PluginUiSlotSpec* out,
                               std::string* out_err) {
  if (out == nullptr)
    return false;
  size_t pos = 0;
  return parse_slot_object(json, &pos, out, out_err);
}

std::string serialize_plugin_ui_slots_list_json(
    const std::vector<PluginUiSlotSpec>& slots) {
  std::string out = "{\"slots\":[";
  for (size_t i = 0; i < slots.size(); ++i) {
    if (i > 0) out.push_back(',');
    out += serialize_plugin_ui_slot_json(slots[i]);
  }
  out += "]}";
  return out;
}

bool parse_plugin_ui_slots_list_json(const std::string& json,
                                     std::vector<PluginUiSlotSpec>* out,
                                     std::string* out_err) {
  if (out == nullptr)
    return false;
  out->clear();
  size_t pos = 0;
  skip_ws(json, &pos);
  if (pos >= json.size() || json[pos] != '{') {
    if (out_err) *out_err = "expected '{' for slots list";
    return false;
  }
  ++pos;
  while (pos < json.size()) {
    skip_ws(json, &pos);
    if (pos >= json.size())
      break;
    if (json[pos] == '}')
      return true;
    if (json[pos] == ',') {
      ++pos;
      continue;
    }
    std::string key;
    if (!parse_json_string(json, &pos, &key))
      return false;
    skip_ws(json, &pos);
    if (pos >= json.size() || json[pos] != ':')
      return false;
    ++pos;
    if (key == "slots") {
      skip_ws(json, &pos);
      if (pos >= json.size() || json[pos] != '[')
        return false;
      ++pos;
      while (pos < json.size()) {
        skip_ws(json, &pos);
        if (pos >= json.size())
          return false;
        if (json[pos] == ']') {
          ++pos;
          break;
        }
        if (json[pos] == ',') {
          ++pos;
          continue;
        }
        PluginUiSlotSpec spec;
        if (!parse_slot_object(json, &pos, &spec, out_err))
          return false;
        out->push_back(std::move(spec));
      }
    } else {
      if (!skip_json_value(json, &pos))
        return false;
    }
  }
  return true;
}

bool parse_plugin_dialog_json(const std::string& json,
                              PluginDialogSpec* out,
                              std::string* out_err) {
  if (out == nullptr)
    return false;
  *out = PluginDialogSpec{};
  size_t pos = 0;
  skip_ws(json, &pos);
  if (pos >= json.size() || json[pos] != '{') {
    if (out_err) *out_err = "expected '{' for dialog";
    return false;
  }
  ++pos;
  while (pos < json.size()) {
    skip_ws(json, &pos);
    if (pos >= json.size())
      break;
    if (json[pos] == '}')
      return !out->title.empty() || !out->body.empty() || !out->widgets.empty();
    if (json[pos] == ',') {
      ++pos;
      continue;
    }
    std::string key;
    if (!parse_json_string(json, &pos, &key))
      return false;
    skip_ws(json, &pos);
    if (pos >= json.size() || json[pos] != ':')
      return false;
    ++pos;
    if (key == "dialog_id" || key == "id") {
      if (!parse_json_string(json, &pos, &out->dialog_id)) return false;
    } else if (key == "title") {
      if (!parse_json_string(json, &pos, &out->title)) return false;
    } else if (key == "body" || key == "message") {
      if (!parse_json_string(json, &pos, &out->body)) return false;
    } else if (key == "confirm_label" || key == "confirm") {
      if (!parse_json_string(json, &pos, &out->confirm_label)) return false;
    } else if (key == "cancel_label" || key == "cancel") {
      if (!parse_json_string(json, &pos, &out->cancel_label)) return false;
    } else if (key == "destructive") {
      if (!parse_json_bool(json, &pos, &out->destructive)) return false;
    } else if (key == "widgets") {
      if (!parse_widget_array(json, &pos, 0, &out->widgets, out_err))
        return false;
    } else {
      if (!skip_json_value(json, &pos)) return false;
    }
  }
  return false;
}

}  // namespace winome
