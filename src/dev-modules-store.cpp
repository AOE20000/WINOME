// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-GTK unified disk store & JSON codec for WINOME DEV control modules under
// %LOCALAPPDATA%\WINOME\plugins\.
//   - Standalone module folder: plugins/<module_id>/module.json (or manifest.json with kind="winome.dev-module")
//   - Plugin-bundled modules:   plugins/<plugin_id>/modules/*.json, dev-modules/*.json,
//                               or declared in manifest.json "dev_modules" array.
// Linked by winome.exe, winome-settings.exe, and winome-tests.exe.

#include "dev-modules.h"

#include "host-utils.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace winome {
namespace {

namespace fs = std::filesystem;

void append_json_escaped_dm(const std::string& s, std::string* out) {
  out->push_back('"');
  for (unsigned char ch : s) {
    switch (ch) {
      case '"':  *out += "\\\""; break;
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

void skip_ws_dm(const std::string& s, size_t* pos) {
  while (*pos < s.size() &&
         std::isspace(static_cast<unsigned char>(s[*pos]))) {
    ++(*pos);
  }
}

bool hex4_dm(const std::string& s, size_t pos, uint16_t* out) {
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

void append_utf8_cp_dm(uint32_t cp, std::string* out) {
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

bool parse_json_str_dm(const std::string& s, size_t* pos, std::string* out) {
  skip_ws_dm(s, pos);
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
          if (!hex4_dm(s, *pos, &w1)) return false;
          *pos += 4;
          uint32_t cp = w1;
          if (w1 >= 0xD800 && w1 <= 0xDBFF &&
              *pos + 6 <= s.size() && s[*pos] == '\\' && s[*pos + 1] == 'u') {
            uint16_t w2 = 0;
            if (hex4_dm(s, *pos + 2, &w2) && w2 >= 0xDC00 && w2 <= 0xDFFF) {
              *pos += 6;
              cp = 0x10000 + (((static_cast<uint32_t>(w1 - 0xD800)) << 10) |
                              static_cast<uint32_t>(w2 - 0xDC00));
            }
          }
          append_utf8_cp_dm(cp, &res);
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

bool parse_json_bool_dm(const std::string& s, size_t* pos, bool* out) {
  skip_ws_dm(s, pos);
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

bool skip_json_val_dm(const std::string& s, size_t* pos) {
  skip_ws_dm(s, pos);
  if (*pos >= s.size())
    return false;
  const char c = s[*pos];
  if (c == '"') {
    std::string dummy;
    return parse_json_str_dm(s, pos, &dummy);
  }
  if (c == '{' || c == '[') {
    const char open = c;
    const char close = (c == '{') ? '}' : ']';
    int depth = 1;
    ++(*pos);
    while (*pos < s.size() && depth > 0) {
      if (s[*pos] == '"') {
        std::string dummy;
        if (!parse_json_str_dm(s, pos, &dummy)) return false;
        continue;
      }
      if (s[*pos] == open) ++depth;
      else if (s[*pos] == close) --depth;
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

bool parse_json_str_array_dm(const std::string& s,
                             size_t* pos,
                             std::vector<std::string>* out) {
  skip_ws_dm(s, pos);
  if (*pos >= s.size() || s[*pos] != '[')
    return false;
  ++(*pos);
  out->clear();
  while (*pos < s.size()) {
    skip_ws_dm(s, pos);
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
    if (!parse_json_str_dm(s, pos, &val))
      return false;
    if (out->size() < 256)
      out->push_back(std::move(val));
  }
  return false;
}

std::wstring utf8_to_wide_dm(const std::string& s) {
  if (s.empty())
    return {};
  const int n = MultiByteToWideChar(
      CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0)
    return {};
  std::wstring out(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                      out.data(), n);
  return out;
}

std::string wide_to_utf8_dm(const std::wstring& w) {
  if (w.empty())
    return {};
  const int n = WideCharToMultiByte(
      CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr,
      nullptr);
  if (n <= 0)
    return {};
  std::string out(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                      out.data(), n, nullptr, nullptr);
  return out;
}

std::string read_file_dm(const std::wstring& path) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE)
    return {};
  LARGE_INTEGER sz{};
  std::string out;
  if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 524288) {
    out.resize(static_cast<size_t>(sz.QuadPart));
    DWORD got = 0;
    if (ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr))
      out.resize(got);
    else
      out.clear();
  }
  CloseHandle(f);
  return out;
}

bool is_safe_relative_subpath(const std::string& rel) {
  if (rel.empty() || rel.size() > 200)
    return false;
  if (rel[0] == '/' || rel[0] == '\\' || rel.find(':') != std::string::npos ||
      rel.find("..") != std::string::npos || rel.find('\0') != std::string::npos) {
    return false;
  }
  return true;
}

struct ManifestHeaderInfo {
  std::string kind;
  std::string id;
  std::string exec;
  std::vector<std::string> dev_modules;
};

bool probe_manifest_header(const std::string& raw, ManifestHeaderInfo* out) {
  *out = ManifestHeaderInfo{};
  size_t pos = 0;
  if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
      static_cast<unsigned char>(raw[1]) == 0xBB &&
      static_cast<unsigned char>(raw[2]) == 0xBF) {
    pos = 3;
  }
  skip_ws_dm(raw, &pos);
  if (pos >= raw.size() || raw[pos] != '{')
    return false;
  ++pos;
  while (pos < raw.size()) {
    skip_ws_dm(raw, &pos);
    if (pos >= raw.size() || raw[pos] == '}')
      return true;
    if (raw[pos] == ',') {
      ++pos;
      continue;
    }
    std::string key;
    if (!parse_json_str_dm(raw, &pos, &key))
      return false;
    skip_ws_dm(raw, &pos);
    if (pos >= raw.size() || raw[pos] != ':')
      return false;
    ++pos;
    if (key == "kind") {
      if (!parse_json_str_dm(raw, &pos, &out->kind)) return false;
    } else if (key == "id") {
      if (!parse_json_str_dm(raw, &pos, &out->id)) return false;
    } else if (key == "exec") {
      if (!parse_json_str_dm(raw, &pos, &out->exec)) return false;
    } else if (key == "dev_modules") {
      if (!parse_json_str_array_dm(raw, &pos, &out->dev_modules)) return false;
    } else {
      if (!skip_json_val_dm(raw, &pos)) return false;
    }
  }
  return true;
}

void push_unique_module(std::vector<DevModuleSpec>* list, DevModuleSpec mod) {
  for (const auto& ex : *list) {
    if (ex.id == mod.id)
      return;
  }
  list->push_back(std::move(mod));
}

void scan_module_json_files_in_dir(const std::wstring& dir,
                                   const std::string& forced_owner,
                                   bool bundled_in_plugin,
                                   std::vector<DevModuleSpec>* out,
                                   std::vector<std::string>* out_errors) {
  WIN32_FIND_DATAW fd{};
  HANDLE hFind = FindFirstFileW((dir + L"\\*.json").c_str(), &fd);
  if (hFind == INVALID_HANDLE_VALUE)
    return;
  do {
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
      continue;
    const std::wstring full = dir + L"\\" + fd.cFileName;
    const std::string raw = read_file_dm(full);
    if (raw.empty())
      continue;
    DevModuleSpec mod;
    std::string err;
    if (!parse_dev_module_json(raw, &mod, &err)) {
      if (out_errors)
        out_errors->push_back(wide_to_utf8_dm(full) + ": " + err);
      continue;
    }
    mod.owner_plugin = forced_owner;
    mod.bundled_in_plugin = bundled_in_plugin;
    mod.source_path_utf8 = wide_to_utf8_dm(full);
    push_unique_module(out, std::move(mod));
  } while (FindNextFileW(hFind, &fd));
  FindClose(hFind);
}

bool is_path_strictly_inside(const fs::path& root, const fs::path& target) {
  std::error_code ec;
  const std::wstring rw = fs::weakly_canonical(root, ec).wstring();
  const std::wstring tw = fs::weakly_canonical(target, ec).wstring();
  if (rw.empty() || tw.size() <= rw.size())
    return false;
  if (tw.compare(0, rw.size(), rw) != 0)
    return false;
  return tw[rw.size()] == L'\\' || tw[rw.size()] == L'/';
}

}  // namespace

bool is_safe_dev_module_id(const std::string& id) {
  if (id.empty() || id.size() > 64)
    return false;
  if (id == "." || id == ".." || id.find("..") != std::string::npos)
    return false;
  for (unsigned char c : id) {
    if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-'))
      return false;
  }
  return true;
}

bool is_valid_dev_module_trigger(const std::string& trigger) {
  return trigger == "manual" || trigger == "startup" ||
         trigger == "overview_open" || trigger == "wallpaper_changed" ||
         trigger == "desktop_changed" || trigger == "theme_changed" ||
         trigger == "fullscreen_changed" || trigger == "session_unlock" ||
         trigger == "power_changed";
}

std::wstring dev_modules_directory() {
  // Unified extensions root: %LOCALAPPDATA%\WINOME\plugins (honors test overrides).
  wchar_t ov[MAX_PATH] = {};
  DWORD n = GetEnvironmentVariableW(L"WINOME_DEV_MODULES_DIR", ov, MAX_PATH);
  if (n > 0 && n < MAX_PATH)
    return std::wstring(ov, n);
  n = GetEnvironmentVariableW(L"WINOME_PLUGINS_DIR", ov, MAX_PATH);
  if (n > 0 && n < MAX_PATH)
    return std::wstring(ov, n);
  const std::wstring base = app_data_dir();
  if (base.empty())
    return {};
  return base + L"\\plugins";
}

std::string serialize_dev_module_json(const DevModuleSpec& mod, bool pretty) {
  const char* nl = pretty ? "\n" : "";
  const char* ind = pretty ? "  " : "";
  const char* sp = pretty ? " " : "";
  std::string out = "{";
  out += nl;
  out += ind; out += "\"kind\":"; out += sp;
  out += "\"winome.dev-module\","; out += nl;
  out += ind; out += "\"id\":"; out += sp;
  append_json_escaped_dm(mod.id, &out); out += ","; out += nl;
  out += ind; out += "\"name\":"; out += sp;
  append_json_escaped_dm(mod.name.empty() ? mod.id : mod.name, &out); out += ","; out += nl;
  out += ind; out += "\"description\":"; out += sp;
  append_json_escaped_dm(mod.description, &out); out += ","; out += nl;
  out += ind; out += "\"owner_plugin\":"; out += sp;
  append_json_escaped_dm(mod.owner_plugin, &out); out += ","; out += nl;
  out += ind; out += "\"trigger\":"; out += sp;
  append_json_escaped_dm(
      is_valid_dev_module_trigger(mod.trigger) ? mod.trigger : "manual", &out);
  out += ","; out += nl;
  out += ind; out += "\"enabled\":"; out += sp;
  out += (mod.enabled ? "true" : "false"); out += ","; out += nl;

  auto append_arr = [&](const char* key, const std::vector<std::string>& arr, bool comma) {
    out += ind; out += "\""; out += key; out += "\":"; out += sp; out += "[";
    for (size_t i = 0; i < arr.size(); ++i) {
      if (i > 0) out += ",";
      if (pretty) { out += "\n    "; }
      append_json_escaped_dm(arr[i], &out);
    }
    if (pretty && !arr.empty()) { out += "\n"; out += ind; }
    out += "]";
    if (comma) out += ",";
    out += nl;
  };

  append_arr("commands", mod.commands, true);
  append_arr("cleanup_commands", mod.cleanup_commands, false);
  out += "}";
  if (pretty) out += "\n";
  return out;
}

bool parse_dev_module_json(const std::string& json,
                           DevModuleSpec* out,
                           std::string* out_err) {
  if (out == nullptr)
    return false;
  *out = DevModuleSpec{};
  size_t pos = 0;
  if (json.size() >= 3 &&
      static_cast<unsigned char>(json[0]) == 0xEF &&
      static_cast<unsigned char>(json[1]) == 0xBB &&
      static_cast<unsigned char>(json[2]) == 0xBF) {
    pos = 3;
  }
  skip_ws_dm(json, &pos);
  if (pos >= json.size() || json[pos] != '{') {
    if (out_err) *out_err = "dev module root must be JSON object";
    return false;
  }
  ++pos;
  std::string kind;
  while (pos < json.size()) {
    skip_ws_dm(json, &pos);
    if (pos >= json.size()) {
      if (out_err) *out_err = "unterminated dev module JSON";
      return false;
    }
    if (json[pos] == '}') {
      ++pos;
      break;
    }
    if (json[pos] == ',') {
      ++pos;
      continue;
    }
    std::string key;
    if (!parse_json_str_dm(json, &pos, &key)) {
      if (out_err) *out_err = "invalid key in dev module JSON";
      return false;
    }
    skip_ws_dm(json, &pos);
    if (pos >= json.size() || json[pos] != ':') {
      if (out_err) *out_err = "expected ':' after key";
      return false;
    }
    ++pos;

    if (key == "kind") {
      if (!parse_json_str_dm(json, &pos, &kind)) return false;
    } else if (key == "id") {
      if (!parse_json_str_dm(json, &pos, &out->id)) return false;
    } else if (key == "name") {
      if (!parse_json_str_dm(json, &pos, &out->name)) return false;
    } else if (key == "description") {
      if (!parse_json_str_dm(json, &pos, &out->description)) return false;
    } else if (key == "owner_plugin") {
      if (!parse_json_str_dm(json, &pos, &out->owner_plugin)) return false;
    } else if (key == "trigger") {
      if (!parse_json_str_dm(json, &pos, &out->trigger)) return false;
    } else if (key == "enabled") {
      if (!parse_json_bool_dm(json, &pos, &out->enabled)) return false;
    } else if (key == "commands") {
      skip_ws_dm(json, &pos);
      if (pos < json.size() && json[pos] == '"') {
        std::string script;
        if (!parse_json_str_dm(json, &pos, &script)) return false;
        size_t s = 0;
        while (s < script.size()) {
          size_t e = script.find('\n', s);
          if (e == std::string::npos) e = script.size();
          std::string line = script.substr(s, e - s);
          while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
          if (!line.empty() && line[0] != '#')
            out->commands.push_back(std::move(line));
          s = (e < script.size()) ? (e + 1) : script.size();
        }
      } else if (!parse_json_str_array_dm(json, &pos, &out->commands)) {
        return false;
      }
    } else if (key == "cleanup_commands") {
      skip_ws_dm(json, &pos);
      if (pos < json.size() && json[pos] == '"') {
        std::string script;
        if (!parse_json_str_dm(json, &pos, &script)) return false;
        size_t s = 0;
        while (s < script.size()) {
          size_t e = script.find('\n', s);
          if (e == std::string::npos) e = script.size();
          std::string line = script.substr(s, e - s);
          while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
          if (!line.empty() && line[0] != '#')
            out->cleanup_commands.push_back(std::move(line));
          s = (e < script.size()) ? (e + 1) : script.size();
        }
      } else if (!parse_json_str_array_dm(json, &pos, &out->cleanup_commands)) {
        return false;
      }
    } else {
      if (!skip_json_val_dm(json, &pos)) return false;
    }
  }

  if (!kind.empty() && kind != "winome.dev-module") {
    if (out_err) *out_err = "unexpected kind for dev module: " + kind;
    return false;
  }
  if (!is_safe_dev_module_id(out->id)) {
    if (out_err) *out_err = "missing or invalid dev module id";
    return false;
  }
  if (!out->owner_plugin.empty() && !is_safe_dev_module_id(out->owner_plugin)) {
    if (out_err) *out_err = "invalid owner_plugin id";
    return false;
  }
  if (out->trigger.empty())
    out->trigger = "manual";
  if (!is_valid_dev_module_trigger(out->trigger)) {
    if (out_err) *out_err = "invalid trigger: " + out->trigger;
    return false;
  }
  if (out->name.empty())
    out->name = out->id;
  return true;
}

std::vector<DevModuleSpec> dev_modules_scan_disk(
    const std::wstring& root_dir,
    std::vector<std::string>* out_errors) {
  std::vector<DevModuleSpec> out;
  const std::wstring dir = root_dir.empty() ? dev_modules_directory() : root_dir;
  if (dir.empty())
    return out;
  CreateDirectoryW(dir.c_str(), nullptr);

  // 1. Scan every subfolder under the unified plugins/ directory:
  //    - Standalone DEV module folders: <dir>/<id>/module.json OR <dir>/<id>/manifest.json (kind="winome.dev-module")
  //    - Plugin folders: <dir>/<plugin_id>/manifest.json (kind="winome.plugin" or has "exec")
  //        * declared "dev_modules": [...] relative paths
  //        * <dir>/<plugin_id>/modules/*.json
  //        * <dir>/<plugin_id>/dev-modules/*.json
  //        * <dir>/<plugin_id>/module.json (single bundled module)
  WIN32_FIND_DATAW fd{};
  HANDLE hFind = FindFirstFileW((dir + L"\\*").c_str(), &fd);
  if (hFind != INVALID_HANDLE_VALUE) {
    do {
      if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        continue;
      const std::wstring entry = fd.cFileName;
      if (entry == L"." || entry == L".." || (!entry.empty() && entry[0] == L'.'))
        continue;
      const std::wstring folder = dir + L"\\" + entry;
      const std::wstring manifest_path = folder + L"\\manifest.json";
      const std::wstring module_path = folder + L"\\module.json";

      const bool has_manifest =
          GetFileAttributesW(manifest_path.c_str()) != INVALID_FILE_ATTRIBUTES;
      const bool has_module =
          GetFileAttributesW(module_path.c_str()) != INVALID_FILE_ATTRIBUTES;

      bool is_plugin_folder = false;
      ManifestHeaderInfo mhdr;
      if (has_manifest) {
        const std::string mraw = read_file_dm(manifest_path);
        if (probe_manifest_header(mraw, &mhdr)) {
          if (mhdr.kind == "winome.dev-module") {
            // Standalone DEV module folder using unified manifest.json!
            DevModuleSpec mod;
            std::string err;
            if (parse_dev_module_json(mraw, &mod, &err)) {
              mod.owner_plugin.clear();
              mod.bundled_in_plugin = false;
              mod.source_path_utf8 = wide_to_utf8_dm(manifest_path);
              push_unique_module(&out, std::move(mod));
            } else if (out_errors) {
              out_errors->push_back(wide_to_utf8_dm(manifest_path) + ": " + err);
            }
            continue;
          }
          if (!mhdr.exec.empty() || mhdr.kind == "winome.plugin") {
            is_plugin_folder = true;
          }
        }
      }

      if (is_plugin_folder && is_safe_dev_module_id(mhdr.id)) {
        // Scan explicit manifest "dev_modules" declarations.
        for (const auto& rel : mhdr.dev_modules) {
          if (!is_safe_relative_subpath(rel)) {
            if (out_errors)
              out_errors->push_back(mhdr.id + ": unsafe dev_modules path " + rel);
            continue;
          }
          std::wstring rel_w = utf8_to_wide_dm(rel);
          for (wchar_t& wc : rel_w) {
            if (wc == L'/') wc = L'\\';
          }
          const std::wstring full = folder + L"\\" + rel_w;
          const std::string raw = read_file_dm(full);
          if (raw.empty())
            continue;
          DevModuleSpec mod;
          std::string err;
          if (parse_dev_module_json(raw, &mod, &err)) {
            mod.owner_plugin = mhdr.id;
            mod.bundled_in_plugin = true;
            mod.source_path_utf8 = wide_to_utf8_dm(full);
            push_unique_module(&out, std::move(mod));
          } else if (out_errors) {
            out_errors->push_back(wide_to_utf8_dm(full) + ": " + err);
          }
        }

        // Scan convention subdirectories inside the plugin folder.
        scan_module_json_files_in_dir(
            folder + L"\\modules", mhdr.id, true, &out, out_errors);
        scan_module_json_files_in_dir(
            folder + L"\\dev-modules", mhdr.id, true, &out, out_errors);

        if (has_module) {
          const std::string raw = read_file_dm(module_path);
          DevModuleSpec mod;
          std::string err;
          if (!raw.empty() && parse_dev_module_json(raw, &mod, &err)) {
            mod.owner_plugin = mhdr.id;
            mod.bundled_in_plugin = true;
            mod.source_path_utf8 = wide_to_utf8_dm(module_path);
            push_unique_module(&out, std::move(mod));
          }
        }
      } else if (has_module) {
        // Standalone DEV module folder: plugins/<id>/module.json!
        const std::string raw = read_file_dm(module_path);
        DevModuleSpec mod;
        std::string err;
        if (!raw.empty() && parse_dev_module_json(raw, &mod, &err)) {
          mod.owner_plugin.clear();
          mod.bundled_in_plugin = false;
          mod.source_path_utf8 = wide_to_utf8_dm(module_path);
          push_unique_module(&out, std::move(mod));
        } else if (out_errors && !raw.empty()) {
          out_errors->push_back(wide_to_utf8_dm(module_path) + ": " + err);
        }
      }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
  }

  // 2. Also tolerate legacy flat *.json directly in root_dir (or legacy dev-modules/ folder).
  scan_module_json_files_in_dir(dir, "", false, &out, out_errors);

  std::sort(out.begin(), out.end(),
            [](const DevModuleSpec& a, const DevModuleSpec& b) {
              return a.id < b.id;
            });
  return out;
}

bool dev_module_save_to_disk(const DevModuleSpec& mod,
                             std::string* out_err,
                             const std::wstring& root_dir) {
  if (!is_safe_dev_module_id(mod.id)) {
    if (out_err) *out_err = "invalid dev module id";
    return false;
  }
  if (!mod.owner_plugin.empty() && !is_safe_dev_module_id(mod.owner_plugin)) {
    if (out_err) *out_err = "invalid owner_plugin id";
    return false;
  }
  const std::wstring dir = root_dir.empty() ? dev_modules_directory() : root_dir;
  if (dir.empty()) {
    if (out_err) *out_err = "dev modules directory unavailable";
    return false;
  }
  CreateDirectoryW(dir.c_str(), nullptr);

  std::wstring target;
  if (!mod.source_path_utf8.empty()) {
    const std::wstring cand = utf8_to_wide_dm(mod.source_path_utf8);
    if (is_path_strictly_inside(fs::path(dir), fs::path(cand)))
      target = cand;
  }
  if (target.empty()) {
    if (mod.owner_plugin.empty()) {
      // Standalone DEV module gets its own dedicated folder: plugins/<id>/module.json
      const std::wstring mod_folder = dir + L"\\" + utf8_to_wide_dm(mod.id);
      CreateDirectoryW(mod_folder.c_str(), nullptr);
      target = mod_folder + L"\\module.json";
    } else {
      // Plugin-bound module lives strictly inside its owner plugin's folder!
      const std::wstring p_folder = dir + L"\\" + utf8_to_wide_dm(mod.owner_plugin);
      const std::wstring m_folder = p_folder + L"\\modules";
      CreateDirectoryW(p_folder.c_str(), nullptr);
      CreateDirectoryW(m_folder.c_str(), nullptr);
      target = m_folder + L"\\" + utf8_to_wide_dm(mod.id) + L".json";
    }
  }

  const std::wstring tmp = target + L".tmp";
  const std::string payload = serialize_dev_module_json(mod, true);
  HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) {
    if (out_err) *out_err = "failed creating dev module file";
    return false;
  }
  DWORD wr = 0;
  const BOOL ok = WriteFile(f, payload.data(),
                            static_cast<DWORD>(payload.size()), &wr, nullptr);
  CloseHandle(f);
  if (!ok || wr != payload.size()) {
    DeleteFileW(tmp.c_str());
    if (out_err) *out_err = "failed writing dev module file";
    return false;
  }
  if (!MoveFileExW(tmp.c_str(), target.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(tmp.c_str());
    if (out_err) *out_err = "failed committing dev module file";
    return false;
  }
  return true;
}

bool dev_module_delete_from_disk(const std::string& module_id,
                                 std::string* out_err,
                                 const std::wstring& root_dir,
                                 const std::string& source_path_utf8,
                                 bool standalone_folder) {
  if (!is_safe_dev_module_id(module_id)) {
    if (out_err) *out_err = "invalid dev module id";
    return false;
  }
  const std::wstring dir = root_dir.empty() ? dev_modules_directory() : root_dir;
  const fs::path root_p(dir);

  if (!source_path_utf8.empty()) {
    const fs::path src_p = fs::path(utf8_to_wide_dm(source_path_utf8));
    if (is_path_strictly_inside(root_p, src_p)) {
      std::error_code ec;
      if (standalone_folder) {
        const fs::path parent = src_p.parent_path();
        if (parent != root_p && is_path_strictly_inside(root_p, parent)) {
          fs::remove_all(parent, ec);
          return !ec;
        }
      }
      fs::remove(src_p, ec);
      return !ec;
    }
  }

  // Fallback by convention paths inside unified plugins/ root.
  const fs::path standalone_dir = root_p / utf8_to_wide_dm(module_id);
  std::error_code ec;
  if (standalone_folder && fs::is_directory(standalone_dir, ec) &&
      (fs::exists(standalone_dir / L"module.json", ec) ||
       fs::exists(standalone_dir / L"manifest.json", ec))) {
    fs::remove_all(standalone_dir, ec);
    return !ec;
  }
  const std::wstring flat = dir + L"\\" + utf8_to_wide_dm(module_id) + L".json";
  if (GetFileAttributesW(flat.c_str()) != INVALID_FILE_ATTRIBUTES) {
    DeleteFileW(flat.c_str());
  }
  return true;
}

}  // namespace winome
