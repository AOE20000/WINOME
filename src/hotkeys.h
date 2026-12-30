// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Canonical WINOME global keyboard shortcut definitions, GTK4 accelerator
// parser/formatter, lock-free atomic packing for WH_KEYBOARD_LL, and conflict
// detection shared between winome.exe, winome-settings.exe, and unit tests.

#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace winome {

constexpr uint8_t kShortcutModCtrl = 1u << 0;
constexpr uint8_t kShortcutModAlt = 1u << 1;
constexpr uint8_t kShortcutModShift = 1u << 2;
constexpr uint8_t kShortcutModSuper = 1u << 3;

enum class ShortcutAction : size_t {
  OverviewToggle = 0,
  OverviewAlt,
  RunDialog,
  StartMenu,
  WinXMenu,
  WorkspacePrev,
  WorkspaceNext,
  WorkspacePrevAlt,
  WorkspaceNextAlt,
  MoveWindowWsPrev,
  MoveWindowWsNext,
  WorkspaceNew,
  WorkspaceClose,
  PanicExit,
  Count
};

struct ShortcutActionDef {
  ShortcutAction action;
  const char* id;
  const char* category;  // "system" or "navigation"
  const char* title_en;
  const char* title_zh;
  const char* default_accel;
  bool protected_builtin;  // true = displayed for reference, cannot be unbound
};

inline constexpr ShortcutActionDef kShortcutActionDefs[] = {
    {ShortcutAction::OverviewToggle, "overview_toggle", "system",
     "Show Activities Overview", "\xE6\x89\x93\xE5\xBC\x80/\xE5\x85\xB3\xE9\x97\xAD\xE6\xB4\xBB\xE5\x8A\xA8\xE6\xA6\x82\xE8\xA7\x88",
     "Super", false},
    {ShortcutAction::OverviewAlt, "overview_alt", "system",
     "Show Activities Overview (Alternate)", "\xE6\xB4\xBB\xE5\x8A\xA8\xE6\xA6\x82\xE8\xA7\x88\xEF\xBC\x88\xE5\xA4\x87\xE7\x94\xA8\xE5\xBF\xAB\xE6\x8D\xB7\xE9\x94\xAE\xEF\xBC\x89",
     "<Alt>F1", false},
    {ShortcutAction::RunDialog, "run_dialog", "system",
     "Show the Run Command Prompt", "\xE6\x89\x93\xE5\xBC\x80\xE8\xBF\x90\xE8\xA1\x8C\xE5\x91\xBD\xE4\xBB\xA4\xE5\xBC\xB9\xE7\xAA\x97",
     "<Alt>F2", false},
    {ShortcutAction::StartMenu, "start_menu", "system",
     "Open Windows Start Menu", "\xE6\x89\x93\xE5\xBC\x80 Windows \xE5\xBC\x80\xE5\xA7\x8B\xE8\x8F\x9C\xE5\x8D\x95",
     "<Super>Tab", false},
    {ShortcutAction::WinXMenu, "win_x_menu", "system",
     "Open Power User Menu (when enabled)", "\xE6\x89\x93\xE5\xBC\x80\xE7\xB3\xBB\xE7\xBB\x9F\xE5\xB7\xA5\xE5\x85\xB7\xE5\xBF\xAB\xE6\x8D\xB7\xE8\x8F\x9C\xE5\x8D\x95\xEF\xBC\x88\xE9\x9C\x80\xE5\xBC\x80\xE5\x90\xAF\xEF\xBC\x89",
     "<Super>x", false},
    {ShortcutAction::WorkspacePrev, "workspace_prev", "navigation",
     "Move to Workspace on the Left", "\xE5\x88\x87\xE6\x8D\xA2\xE5\x88\xB0\xE5\xB7\xA6\xE4\xBE\xA7\xE5\xB7\xA5\xE4\xBD\x9C\xE5\x8C\xBA",
     "<Super>Page_Up", false},
    {ShortcutAction::WorkspaceNext, "workspace_next", "navigation",
     "Move to Workspace on the Right", "\xE5\x88\x87\xE6\x8D\xA2\xE5\x88\xB0\xE5\x8F\xB3\xE4\xBE\xA7\xE5\xB7\xA5\xE4\xBD\x9C\xE5\x8C\xBA",
     "<Super>Page_Down", false},
    {ShortcutAction::WorkspacePrevAlt, "workspace_prev_alt", "navigation",
     "Move to Workspace on the Left (Alternate)", "\xE5\x88\x87\xE6\x8D\xA2\xE5\x88\xB0\xE5\xB7\xA6\xE4\xBE\xA7\xE5\xB7\xA5\xE4\xBD\x9C\xE5\x8C\xBA\xEF\xBC\x88\xE5\xA4\x87\xE7\x94\xA8\xEF\xBC\x89",
     "<Alt><Super>Left", false},
    {ShortcutAction::WorkspaceNextAlt, "workspace_next_alt", "navigation",
     "Move to Workspace on the Right (Alternate)", "\xE5\x88\x87\xE6\x8D\xA2\xE5\x88\xB0\xE5\x8F\xB3\xE4\xBE\xA7\xE5\xB7\xA5\xE4\xBD\x9C\xE5\x8C\xBA\xEF\xBC\x88\xE5\xA4\x87\xE7\x94\xA8\xEF\xBC\x89",
     "<Alt><Super>Right", false},
    {ShortcutAction::MoveWindowWsPrev, "move_window_ws_prev", "navigation",
     "Move Window One Workspace to the Left", "\xE5\xB0\x86\xE5\xBD\x93\xE5\x89\x8D\xE7\xAA\x97\xE5\x8F\xA3\xE7\xA7\xBB\xE8\x87\xB3\xE5\xB7\xA6\xE4\xBE\xA7\xE5\xB7\xA5\xE4\xBD\x9C\xE5\x8C\xBA",
     "<Shift><Super>Page_Up", false},
    {ShortcutAction::MoveWindowWsNext, "move_window_ws_next", "navigation",
     "Move Window One Workspace to the Right", "\xE5\xB0\x86\xE5\xBD\x93\xE5\x89\x8D\xE7\xAA\x97\xE5\x8F\xA3\xE7\xA7\xBB\xE8\x87\xB3\xE5\x8F\xB3\xE4\xBE\xA7\xE5\xB7\xA5\xE4\xBD\x9C\xE5\x8C\xBA",
     "<Shift><Super>Page_Down", false},
    {ShortcutAction::WorkspaceNew, "workspace_new", "navigation",
     "Create New Workspace", "\xE6\x96\xB0\xE5\xBB\xBA\xE5\xB7\xA5\xE4\xBD\x9C\xE5\x8C\xBA",
     "<Control><Super>d", false},
    {ShortcutAction::WorkspaceClose, "workspace_close", "navigation",
     "Close Current Workspace", "\xE5\x85\xB3\xE9\x97\xAD\xE5\xBD\x93\xE5\x89\x8D\xE5\xB7\xA5\xE4\xBD\x9C\xE5\x8C\xBA",
     "<Control><Super>F4", false},
    {ShortcutAction::PanicExit, "panic_exit", "system",
     "Emergency Panic Exit (Restore Taskbar)", "\xE7\xB4\xA7\xE6\x80\xA5\xE6\x81\xA2\xE5\xA4\x8D\xE9\x80\x80\xE5\x87\xBA\xEF\xBC\x88\xE6\x81\xA2\xE5\xA4\x8D\xE5\x8E\x9F\xE7\x94\x9F\xE4\xBB\xBB\xE5\x8A\xA1\xE6\xA0\x8F\xEF\xBC\x89",
     "<Control><Alt><Super>k", true},
};

static_assert(sizeof(kShortcutActionDefs) / sizeof(kShortcutActionDefs[0]) ==
              static_cast<size_t>(ShortcutAction::Count));

struct ShortcutBinding {
  uint8_t mods = 0;      // bitmask of kShortcutMod*
  uint16_t vk = 0;       // Win32 VK_* (0 if bare Super or disabled)
  bool disabled = false;

  bool is_bare_super() const {
    return !disabled && mods == kShortcutModSuper && vk == 0;
  }
  bool is_valid_combo() const {
    return !disabled && vk != 0;
  }
  bool is_active() const {
    return !disabled && (is_bare_super() || vk != 0);
  }
  bool operator==(const ShortcutBinding& o) const {
    return disabled == o.disabled && mods == o.mods && vk == o.vk;
  }
  bool operator!=(const ShortcutBinding& o) const { return !(*this == o); }
};

inline uint64_t pack_shortcut_binding(const ShortcutBinding& b) {
  return static_cast<uint64_t>(b.mods) |
         (static_cast<uint64_t>(b.vk) << 8) |
         (static_cast<uint64_t>(b.disabled ? 1u : 0u) << 24);
}

inline ShortcutBinding unpack_shortcut_binding(uint64_t packed) {
  ShortcutBinding b{};
  b.mods = static_cast<uint8_t>(packed & 0xFFu);
  b.vk = static_cast<uint16_t>((packed >> 8) & 0xFFFFu);
  b.disabled = ((packed >> 24) & 0x1u) != 0;
  return b;
}

inline const ShortcutActionDef* find_shortcut_def(const std::string& id) {
  for (const auto& d : kShortcutActionDefs) {
    if (id == d.id)
      return &d;
  }
  return nullptr;
}

inline const ShortcutActionDef& shortcut_def(ShortcutAction action) {
  return kShortcutActionDefs[static_cast<size_t>(action)];
}

inline std::string shortcut_to_lower(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s)
    out.push_back(static_cast<char>(std::tolower(c)));
  return out;
}

inline uint16_t accel_key_name_to_win32_vk(const std::string& raw_name) {
  const std::string low = shortcut_to_lower(raw_name);
  if (low.empty())
    return 0;
  if (low.size() == 1) {
    const unsigned char c = static_cast<unsigned char>(low[0]);
    if (c >= 'a' && c <= 'z')
      return static_cast<uint16_t>('A' + (c - 'a'));
    if (c >= '0' && c <= '9')
      return static_cast<uint16_t>(c);
  }
  if (low[0] == 'f' && low.size() >= 2 && low.size() <= 3) {
    int n = 0;
    bool all_digits = true;
    for (size_t i = 1; i < low.size(); ++i) {
      if (low[i] < '0' || low[i] > '9') {
        all_digits = false;
        break;
      }
      n = n * 10 + (low[i] - '0');
    }
    if (all_digits && n >= 1 && n <= 24)
      return static_cast<uint16_t>(0x70 + (n - 1));  // VK_F1..VK_F24
  }
  if (low == "tab" || low == "iso_left_tab") return 0x09;       // VK_TAB
  if (low == "return" || low == "enter") return 0x0D;           // VK_RETURN
  if (low == "space") return 0x20;                              // VK_SPACE
  if (low == "page_up" || low == "prior" || low == "pageup") return 0x21;
  if (low == "page_down" || low == "next" || low == "pagedown") return 0x22;
  if (low == "end") return 0x23;
  if (low == "home") return 0x24;
  if (low == "left") return 0x25;
  if (low == "up") return 0x26;
  if (low == "right") return 0x27;
  if (low == "down") return 0x28;
  if (low == "insert") return 0x2D;
  if (low == "delete") return 0x2E;
  if (low == "grave" || low == "asciitilde") return 0xC0;       // VK_OEM_3
  if (low == "minus") return 0xBD;                              // VK_OEM_MINUS
  if (low == "equal" || low == "plus") return 0xBB;             // VK_OEM_PLUS
  if (low == "bracketleft") return 0xDB;                        // VK_OEM_4
  if (low == "bracketright") return 0xDD;                       // VK_OEM_6
  if (low == "backslash") return 0xDC;                          // VK_OEM_5
  if (low == "semicolon") return 0xBA;                          // VK_OEM_1
  if (low == "apostrophe") return 0xDE;                         // VK_OEM_7
  if (low == "comma") return 0xBC;                              // VK_OEM_COMMA
  if (low == "period") return 0xBE;                             // VK_OEM_PERIOD
  if (low == "slash") return 0xBF;                              // VK_OEM_2
  return 0;
}

inline std::string win32_vk_to_accel_key_name(uint16_t vk) {
  if (vk >= 'A' && vk <= 'Z')
    return std::string(1, static_cast<char>('a' + (vk - 'A')));
  if (vk >= '0' && vk <= '9')
    return std::string(1, static_cast<char>(vk));
  if (vk >= 0x70 && vk <= 0x87)
    return "F" + std::to_string(static_cast<int>(vk - 0x70 + 1));
  switch (vk) {
    case 0x09: return "Tab";
    case 0x0D: return "Return";
    case 0x20: return "space";
    case 0x21: return "Page_Up";
    case 0x22: return "Page_Down";
    case 0x23: return "End";
    case 0x24: return "Home";
    case 0x25: return "Left";
    case 0x26: return "Up";
    case 0x27: return "Right";
    case 0x28: return "Down";
    case 0x2D: return "Insert";
    case 0x2E: return "Delete";
    case 0xC0: return "grave";
    case 0xBD: return "minus";
    case 0xBB: return "equal";
    case 0xDB: return "bracketleft";
    case 0xDD: return "bracketright";
    case 0xDC: return "backslash";
    case 0xBA: return "semicolon";
    case 0xDE: return "apostrophe";
    case 0xBC: return "comma";
    case 0xBE: return "period";
    case 0xBF: return "slash";
    default: return {};
  }
}

inline uint16_t gdk_keyval_to_win32_vk(unsigned keyval) {
  if (keyval >= 'a' && keyval <= 'z')
    return static_cast<uint16_t>('A' + (keyval - 'a'));
  if (keyval >= 'A' && keyval <= 'Z')
    return static_cast<uint16_t>(keyval);
  if (keyval >= '0' && keyval <= '9')
    return static_cast<uint16_t>(keyval);
  if (keyval >= 0xFFBEu /* GDK_KEY_F1 */ && keyval <= 0xFFD5u /* GDK_KEY_F24 */)
    return static_cast<uint16_t>(0x70u + (keyval - 0xFFBEu));
  switch (keyval) {
    case 0xFF09u:  // GDK_KEY_Tab
    case 0xFE20u:  // GDK_KEY_ISO_Left_Tab
      return 0x09;
    case 0xFF0Du: return 0x0D;  // GDK_KEY_Return
    case 0x0020u: return 0x20;  // GDK_KEY_space
    case 0xFF55u: return 0x21;  // GDK_KEY_Page_Up
    case 0xFF56u: return 0x22;  // GDK_KEY_Page_Down
    case 0xFF57u: return 0x23;  // GDK_KEY_End
    case 0xFF50u: return 0x24;  // GDK_KEY_Home
    case 0xFF51u: return 0x25;  // GDK_KEY_Left
    case 0xFF52u: return 0x26;  // GDK_KEY_Up
    case 0xFF53u: return 0x27;  // GDK_KEY_Right
    case 0xFF54u: return 0x28;  // GDK_KEY_Down
    case 0xFF63u: return 0x2D;  // GDK_KEY_Insert
    case 0xFFFFu: return 0x2E;  // GDK_KEY_Delete
    case '`': case '~': return 0xC0;
    case '-': case '_': return 0xBD;
    case '=': case '+': return 0xBB;
    case '[': case '{': return 0xDB;
    case ']': case '}': return 0xDD;
    case '\\': case '|': return 0xDC;
    case ';': case ':': return 0xBA;
    case '\'': case '"': return 0xDE;
    case ',': case '<': return 0xBC;
    case '.': case '>': return 0xBE;
    case '/': case '?': return 0xBF;
    default: return 0;
  }
}

inline bool parse_shortcut_accel(const std::string& raw, ShortcutBinding* out) {
  if (out == nullptr)
    return false;
  *out = ShortcutBinding{};
  std::string s = raw;
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
    s.erase(s.begin());
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
    s.pop_back();
  if (s.empty())
    return false;

  const std::string low = shortcut_to_lower(s);
  if (low == "disabled" || low == "none" || low == "off") {
    out->disabled = true;
    return true;
  }
  if (low == "super" || low == "super_l" || low == "super_r" ||
      low == "win" || low == "<super>") {
    out->mods = kShortcutModSuper;
    out->vk = 0;
    return true;
  }

  uint8_t mods = 0;
  size_t pos = 0;
  while (pos < s.size() && s[pos] == '<') {
    const size_t close = s.find('>', pos + 1);
    if (close == std::string::npos)
      return false;
    const std::string m = shortcut_to_lower(s.substr(pos + 1, close - pos - 1));
    if (m == "control" || m == "ctrl" || m == "primary")
      mods |= kShortcutModCtrl;
    else if (m == "alt" || m == "mod1")
      mods |= kShortcutModAlt;
    else if (m == "shift")
      mods |= kShortcutModShift;
    else if (m == "super" || m == "win" || m == "mod4" || m == "meta")
      mods |= kShortcutModSuper;
    else
      return false;
    pos = close + 1;
  }

  const std::string key_part = s.substr(pos);
  const uint16_t vk = accel_key_name_to_win32_vk(key_part);
  if (vk == 0)
    return false;
  // Require at least one modifier for global combos (except bare Super above)
  // so single letters/arrows can never hijack normal typing.
  if (mods == 0)
    return false;
  out->mods = mods;
  out->vk = vk;
  out->disabled = false;
  return true;
}

inline std::string format_shortcut_accel(const ShortcutBinding& b) {
  if (b.disabled)
    return "disabled";
  if (b.is_bare_super())
    return "Super";
  if (b.vk == 0)
    return "disabled";
  const std::string key_name = win32_vk_to_accel_key_name(b.vk);
  if (key_name.empty())
    return "disabled";
  std::string out;
  if (b.mods & kShortcutModCtrl) out += "<Control>";
  if (b.mods & kShortcutModAlt) out += "<Alt>";
  if (b.mods & kShortcutModShift) out += "<Shift>";
  if (b.mods & kShortcutModSuper) out += "<Super>";
  out += key_name;
  return out;
}

// Convert a canonical shortcut string to an accelerator string accepted by
// GtkShortcutLabel (bare "Super" becomes "Super_L", "disabled" becomes "").
inline std::string shortcut_to_gtk_accel(const ShortcutBinding& b) {
  if (b.disabled)
    return {};
  if (b.is_bare_super())
    return "Super_L";
  return format_shortcut_accel(b);
}

inline std::vector<std::string> shortcut_keycap_tokens(const ShortcutBinding& b) {
  std::vector<std::string> caps;
  if (b.disabled)
    return caps;
  if (b.is_bare_super()) {
    caps.push_back("Super");
    return caps;
  }
  if (b.mods & kShortcutModCtrl) caps.push_back("Ctrl");
  if (b.mods & kShortcutModAlt) caps.push_back("Alt");
  if (b.mods & kShortcutModShift) caps.push_back("Shift");
  if (b.mods & kShortcutModSuper) caps.push_back("Super");
  std::string key = win32_vk_to_accel_key_name(b.vk);
  if (key.size() == 1) {
    key[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(key[0])));
  } else if (key == "Page_Up") {
    key = "Page Up";
  } else if (key == "Page_Down") {
    key = "Page Down";
  } else if (key == "space") {
    key = "Space";
  } else if (key == "Return") {
    key = "Enter";
  } else if (key == "grave") {
    key = "`";
  }
  if (!key.empty())
    caps.push_back(std::move(key));
  return caps;
}

inline std::vector<std::string> sanitize_custom_shortcuts(
    const std::vector<std::string>& raw_entries) {
  std::vector<std::string> out;
  for (const auto& def : kShortcutActionDefs) {
    if (def.protected_builtin)
      continue;
    std::string chosen;
    for (const auto& entry : raw_entries) {
      const size_t eq = entry.find('=');
      if (eq == std::string::npos)
        continue;
      if (entry.substr(0, eq) != def.id)
        continue;
      ShortcutBinding b{};
      if (parse_shortcut_accel(entry.substr(eq + 1), &b)) {
        // Only bare Super is allowed for overview_toggle; other actions need a
        // real key + modifier or "disabled".
        if (b.is_bare_super() && def.action != ShortcutAction::OverviewToggle)
          continue;
        chosen = format_shortcut_accel(b);
      }
    }
    if (!chosen.empty() && chosen != def.default_accel)
      out.push_back(std::string(def.id) + "=" + chosen);
  }
  return out;
}

inline ShortcutBinding resolve_effective_shortcut(
    ShortcutAction action,
    const std::vector<std::string>& custom_shortcuts) {
  const auto& def = shortcut_def(action);
  ShortcutBinding b{};
  if (!def.protected_builtin) {
    for (const auto& entry : custom_shortcuts) {
      const size_t eq = entry.find('=');
      if (eq == std::string::npos)
        continue;
      if (entry.substr(0, eq) == def.id) {
        ShortcutBinding parsed{};
        if (parse_shortcut_accel(entry.substr(eq + 1), &parsed)) {
          if (!parsed.is_bare_super() || action == ShortcutAction::OverviewToggle)
            return parsed;
        }
      }
    }
  }
  (void)parse_shortcut_accel(def.default_accel, &b);
  return b;
}

inline bool is_shortcut_modified(
    ShortcutAction action,
    const std::vector<std::string>& custom_shortcuts) {
  const auto& def = shortcut_def(action);
  if (def.protected_builtin)
    return false;
  ShortcutBinding def_b{};
  (void)parse_shortcut_accel(def.default_accel, &def_b);
  return resolve_effective_shortcut(action, custom_shortcuts) != def_b;
}

inline void set_custom_shortcut_override(
    std::vector<std::string>* custom_shortcuts,
    ShortcutAction action,
    const ShortcutBinding& binding) {
  if (custom_shortcuts == nullptr)
    return;
  const auto& def = shortcut_def(action);
  if (def.protected_builtin)
    return;
  const std::string prefix = std::string(def.id) + "=";
  custom_shortcuts->erase(
      std::remove_if(custom_shortcuts->begin(), custom_shortcuts->end(),
                     [&](const std::string& e) {
                       return e.rfind(prefix, 0) == 0;
                     }),
      custom_shortcuts->end());
  ShortcutBinding def_b{};
  (void)parse_shortcut_accel(def.default_accel, &def_b);
  if (binding != def_b) {
    custom_shortcuts->push_back(prefix + format_shortcut_accel(binding));
  }
  *custom_shortcuts = sanitize_custom_shortcuts(*custom_shortcuts);
}

// Returns nullptr if no other active shortcut uses @candidate, or the
// conflicting ShortcutActionDef*.
inline const ShortcutActionDef* find_shortcut_conflict(
    const std::vector<std::string>& custom_shortcuts,
    const ShortcutBinding& candidate,
    ShortcutAction exclude_action) {
  if (candidate.disabled || !candidate.is_active())
    return nullptr;
  for (const auto& def : kShortcutActionDefs) {
    if (def.action == exclude_action)
      continue;
    const ShortcutBinding cur =
        resolve_effective_shortcut(def.action, custom_shortcuts);
    if (cur.is_active() && cur == candidate)
      return &def;
  }
  return nullptr;
}

inline std::string encode_custom_shortcuts_kv(
    const std::vector<std::string>& custom_shortcuts) {
  const auto clean = sanitize_custom_shortcuts(custom_shortcuts);
  std::string out;
  for (size_t i = 0; i < clean.size(); ++i) {
    if (i > 0)
      out.push_back(';');
    out += clean[i];
  }
  return out;
}

inline std::vector<std::string> decode_custom_shortcuts_kv(
    const std::string& encoded) {
  std::vector<std::string> raw;
  size_t pos = 0;
  while (pos < encoded.size()) {
    size_t sep = encoded.find(';', pos);
    if (sep == std::string::npos)
      sep = encoded.size();
    if (sep > pos)
      raw.push_back(encoded.substr(pos, sep - pos));
    pos = sep + 1;
  }
  return sanitize_custom_shortcuts(raw);
}

}  // namespace winome
