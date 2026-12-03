// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Independent persistent GNOME-style App Grid layout store.

#include "app-grid-layout.h"
#include "host-utils.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

namespace winome {
namespace {

void
append_escaped_json_string (const std::string &s, std::string *out)
{
  out->push_back ('"');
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
          snprintf (buf, sizeof (buf), "\\u%04x", ch);
          *out += buf;
        } else {
          out->push_back (static_cast<char> (ch));
        }
        break;
    }
  }
  out->push_back ('"');
}

void
skip_ws (const std::string &s, size_t *pos)
{
  while (*pos < s.size () &&
         std::isspace (static_cast<unsigned char> (s[*pos]))) {
    ++(*pos);
  }
}

bool
consume_char (const std::string &s, size_t *pos, char expected)
{
  skip_ws (s, pos);
  if (*pos >= s.size () || s[*pos] != expected)
    return false;
  ++(*pos);
  return true;
}

bool
parse_json_string (const std::string &s, size_t *pos, std::string *out)
{
  skip_ws (s, pos);
  if (*pos >= s.size () || s[*pos] != '"')
    return false;
  ++(*pos);
  std::string result;
  while (*pos < s.size ()) {
    char ch = s[(*pos)++];
    if (ch == '"') {
      *out = std::move (result);
      return true;
    }
    if (ch == '\\') {
      if (*pos >= s.size ())
        return false;
      char esc = s[(*pos)++];
      switch (esc) {
        case '"':  result.push_back ('"'); break;
        case '\\': result.push_back ('\\'); break;
        case '/':  result.push_back ('/'); break;
        case 'b':  result.push_back ('\b'); break;
        case 'f':  result.push_back ('\f'); break;
        case 'n':  result.push_back ('\n'); break;
        case 'r':  result.push_back ('\r'); break;
        case 't':  result.push_back ('\t'); break;
        case 'u': {
          if (*pos + 4 > s.size ())
            return false;
          unsigned int code = 0;
          for (int i = 0; i < 4; ++i) {
            char hx = s[(*pos)++];
            code <<= 4;
            if (hx >= '0' && hx <= '9')
              code |= static_cast<unsigned int> (hx - '0');
            else if (hx >= 'a' && hx <= 'f')
              code |= static_cast<unsigned int> (hx - 'a' + 10);
            else if (hx >= 'A' && hx <= 'F')
              code |= static_cast<unsigned int> (hx - 'A' + 10);
            else
              return false;
          }
          if (code < 0x80) {
            result.push_back (static_cast<char> (code));
          } else if (code < 0x800) {
            result.push_back (static_cast<char> (0xC0 | (code >> 6)));
            result.push_back (static_cast<char> (0x80 | (code & 0x3F)));
          } else {
            result.push_back (static_cast<char> (0xE0 | (code >> 12)));
            result.push_back (static_cast<char> (0x80 | ((code >> 6) & 0x3F)));
            result.push_back (static_cast<char> (0x80 | (code & 0x3F)));
          }
          break;
        }
        default:
          return false;
      }
    } else {
      result.push_back (ch);
    }
  }
  return false;
}

bool
parse_json_int (const std::string &s, size_t *pos, int *out)
{
  skip_ws (s, pos);
  if (*pos >= s.size ())
    return false;
  size_t start = *pos;
  if (s[*pos] == '-')
    ++(*pos);
  if (*pos >= s.size () || !std::isdigit (static_cast<unsigned char> (s[*pos])))
    return false;
  while (*pos < s.size () && std::isdigit (static_cast<unsigned char> (s[*pos])))
    ++(*pos);
  try {
    *out = std::stoi (s.substr (start, *pos - start));
  } catch (...) {
    return false;
  }
  return true;
}

bool skip_json_value (const std::string &s, size_t *pos);

bool
skip_json_array (const std::string &s, size_t *pos)
{
  if (!consume_char (s, pos, '['))
    return false;
  skip_ws (s, pos);
  if (*pos < s.size () && s[*pos] == ']') {
    ++(*pos);
    return true;
  }
  while (*pos < s.size ()) {
    if (!skip_json_value (s, pos))
      return false;
    skip_ws (s, pos);
    if (*pos < s.size () && s[*pos] == ',') {
      ++(*pos);
      continue;
    }
    if (*pos < s.size () && s[*pos] == ']') {
      ++(*pos);
      return true;
    }
    return false;
  }
  return false;
}

bool
skip_json_object (const std::string &s, size_t *pos)
{
  if (!consume_char (s, pos, '{'))
    return false;
  skip_ws (s, pos);
  if (*pos < s.size () && s[*pos] == '}') {
    ++(*pos);
    return true;
  }
  while (*pos < s.size ()) {
    std::string key;
    if (!parse_json_string (s, pos, &key))
      return false;
    if (!consume_char (s, pos, ':'))
      return false;
    if (!skip_json_value (s, pos))
      return false;
    skip_ws (s, pos);
    if (*pos < s.size () && s[*pos] == ',') {
      ++(*pos);
      continue;
    }
    if (*pos < s.size () && s[*pos] == '}') {
      ++(*pos);
      return true;
    }
    return false;
  }
  return false;
}

bool
skip_json_value (const std::string &s, size_t *pos)
{
  skip_ws (s, pos);
  if (*pos >= s.size ())
    return false;
  char ch = s[*pos];
  if (ch == '"') {
    std::string dummy;
    return parse_json_string (s, pos, &dummy);
  }
  if (ch == '{')
    return skip_json_object (s, pos);
  if (ch == '[')
    return skip_json_array (s, pos);
  if (s.compare (*pos, 4, "true") == 0) {
    *pos += 4;
    return true;
  }
  if (s.compare (*pos, 5, "false") == 0) {
    *pos += 5;
    return true;
  }
  if (s.compare (*pos, 4, "null") == 0) {
    *pos += 4;
    return true;
  }
  if (ch == '-' || std::isdigit (static_cast<unsigned char> (ch))) {
    if (s[*pos] == '-')
      ++(*pos);
    while (*pos < s.size () &&
           (std::isdigit (static_cast<unsigned char> (s[*pos])) ||
            s[*pos] == '.' || s[*pos] == 'e' || s[*pos] == 'E' ||
            s[*pos] == '+' || s[*pos] == '-')) {
      ++(*pos);
    }
    return true;
  }
  return false;
}

std::string
trim_utf8 (const std::string &s)
{
  size_t b = 0;
  while (b < s.size () && std::isspace (static_cast<unsigned char> (s[b])))
    ++b;
  size_t e = s.size ();
  while (e > b && std::isspace (static_cast<unsigned char> (s[e - 1])))
    --e;
  return s.substr (b, e - b);
}

std::string
allocate_folder_id (const AppGridLayout &layout)
{
  std::unordered_set<std::string> used;
  used.reserve (layout.folders.size () + 4);
  for (const AppGridFolder &f : layout.folders)
    used.insert (f.id);
  for (int i = 1; i < 100000; ++i) {
    std::string cand = "folder-" + std::to_string (i);
    if (used.find (cand) == used.end ())
      return cand;
  }
  return "folder-x";
}

void
prune_empty_pages (AppGridLayout *layout)
{
  if (layout == nullptr)
    return;
  layout->pages.erase (
      std::remove_if (layout->pages.begin (), layout->pages.end (),
                      [] (const std::vector<AppGridSlot> &pg) {
                        return pg.empty ();
                      }),
      layout->pages.end ());
  if (layout->pages.empty ())
    layout->pages.emplace_back ();
}

void
cascade_page_overflow (AppGridLayout *layout, int start_page, int page_size)
{
  if (layout == nullptr || page_size <= 0)
    return;
  int p = std::max (start_page, 0);
  while (p < static_cast<int> (layout->pages.size ())) {
    if (static_cast<int> (layout->pages[p].size ()) <= page_size) {
      ++p;
      continue;
    }
    if (p + 1 >= static_cast<int> (layout->pages.size ()))
      layout->pages.emplace_back ();
    auto &pg = layout->pages[p];
    auto &next_pg = layout->pages[p + 1];
    std::vector<AppGridSlot> overflow (pg.begin () + page_size, pg.end ());
    pg.erase (pg.begin () + page_size, pg.end ());
    next_pg.insert (next_pg.begin (), overflow.begin (), overflow.end ());
    ++p;
  }
}

void
erase_folder_definition (AppGridLayout *layout, const std::string &folder_id)
{
  layout->folders.erase (
      std::remove_if (layout->folders.begin (), layout->folders.end (),
                      [&folder_id] (const AppGridFolder &f) {
                        return f.id == folder_id;
                      }),
      layout->folders.end ());
}

void
dissolve_folder_if_small (AppGridLayout *layout, const std::string &folder_id)
{
  AppGridFolder *f = app_grid_layout_find_folder (layout, folder_id);
  if (f == nullptr)
    return;
  if (f->apps.size () > 1)
    return;
  std::string sole_app = f->apps.size () == 1 ? f->apps[0] : std::string ();
  int fpage = -1, fidx = -1;
  if (app_grid_layout_find_slot (*layout, true, folder_id, &fpage, &fidx)) {
    if (!sole_app.empty ()) {
      layout->pages[fpage][fidx] = AppGridSlot{false, sole_app};
    } else {
      layout->pages[fpage].erase (layout->pages[fpage].begin () + fidx);
    }
  }
  erase_folder_definition (layout, folder_id);
}

}  // namespace

std::wstring
app_grid_layout_file_path ()
{
  wchar_t override_dir[MAX_PATH] = {};
  DWORD len =
      GetEnvironmentVariableW (L"WINOME_CONFIG_DIR", override_dir, MAX_PATH);
  if (len > 0 && len < MAX_PATH) {
    CreateDirectoryW (override_dir, nullptr);
    return std::wstring (override_dir) + L"\\app-grid-layout.json";
  }
  std::wstring dir = app_data_dir ();
  if (dir.empty ())
    return {};
  return dir + L"\\app-grid-layout.json";
}

std::string
serialize_app_grid_layout (const AppGridLayout &layout)
{
  std::string out;
  out.reserve (4096);
  out += "{\n  \"version\": ";
  out += std::to_string (layout.version > 0 ? layout.version : 1);
  out += ",\n  \"folders\": [";
  for (size_t i = 0; i < layout.folders.size (); ++i) {
    const AppGridFolder &f = layout.folders[i];
    out += (i == 0) ? "\n" : ",\n";
    out += "    {\n      \"id\": ";
    append_escaped_json_string (f.id, &out);
    out += ",\n      \"name\": ";
    append_escaped_json_string (f.name, &out);
    out += ",\n      \"apps\": [";
    for (size_t j = 0; j < f.apps.size (); ++j) {
      if (j > 0)
        out += ", ";
      append_escaped_json_string (f.apps[j], &out);
    }
    out += "]\n    }";
  }
  if (!layout.folders.empty ())
    out += "\n  ";
  out += "],\n  \"pages\": [";
  for (size_t p = 0; p < layout.pages.size (); ++p) {
    const auto &pg = layout.pages[p];
    out += (p == 0) ? "\n    [" : ",\n    [";
    for (size_t i = 0; i < pg.size (); ++i) {
      const AppGridSlot &slot = pg[i];
      out += (i == 0) ? "\n      " : ",\n      ";
      out += "{\"type\": ";
      append_escaped_json_string (slot.is_folder ? "folder" : "app", &out);
      out += ", \"id\": ";
      append_escaped_json_string (slot.id, &out);
      out += "}";
    }
    if (!pg.empty ())
      out += "\n    ";
    out += "]";
  }
  if (!layout.pages.empty ())
    out += "\n  ";
  out += "]\n}\n";
  return out;
}

bool
parse_app_grid_layout (const std::string &json, AppGridLayout *out)
{
  if (out == nullptr)
    return false;
  size_t pos = 0;
  if (!consume_char (json, &pos, '{'))
    return false;

  AppGridLayout parsed;
  bool saw_pages = false;
  skip_ws (json, &pos);
  if (pos < json.size () && json[pos] == '}') {
    *out = std::move (parsed);
    return false;
  }

  while (pos < json.size ()) {
    std::string key;
    if (!parse_json_string (json, &pos, &key))
      return false;
    if (!consume_char (json, &pos, ':'))
      return false;

    if (key == "version") {
      if (!parse_json_int (json, &pos, &parsed.version))
        return false;
    } else if (key == "folders") {
      if (!consume_char (json, &pos, '['))
        return false;
      skip_ws (json, &pos);
      if (pos < json.size () && json[pos] == ']') {
        ++pos;
      } else {
        while (pos < json.size ()) {
          if (!consume_char (json, &pos, '{'))
            return false;
          AppGridFolder f;
          skip_ws (json, &pos);
          if (pos < json.size () && json[pos] == '}') {
            ++pos;
          } else {
            while (pos < json.size ()) {
              std::string fkey;
              if (!parse_json_string (json, &pos, &fkey))
                return false;
              if (!consume_char (json, &pos, ':'))
                return false;
              if (fkey == "id") {
                if (!parse_json_string (json, &pos, &f.id))
                  return false;
              } else if (fkey == "name") {
                if (!parse_json_string (json, &pos, &f.name))
                  return false;
              } else if (fkey == "apps") {
                if (!consume_char (json, &pos, '['))
                  return false;
                skip_ws (json, &pos);
                if (pos < json.size () && json[pos] == ']') {
                  ++pos;
                } else {
                  while (pos < json.size ()) {
                    std::string aid;
                    if (!parse_json_string (json, &pos, &aid))
                      return false;
                    if (!aid.empty ())
                      f.apps.push_back (std::move (aid));
                    skip_ws (json, &pos);
                    if (pos < json.size () && json[pos] == ',') {
                      ++pos;
                      continue;
                    }
                    if (pos < json.size () && json[pos] == ']') {
                      ++pos;
                      break;
                    }
                    return false;
                  }
                }
              } else {
                if (!skip_json_value (json, &pos))
                  return false;
              }
              skip_ws (json, &pos);
              if (pos < json.size () && json[pos] == ',') {
                ++pos;
                continue;
              }
              if (pos < json.size () && json[pos] == '}') {
                ++pos;
                break;
              }
              return false;
            }
          }
          if (!f.id.empty ())
            parsed.folders.push_back (std::move (f));
          skip_ws (json, &pos);
          if (pos < json.size () && json[pos] == ',') {
            ++pos;
            continue;
          }
          if (pos < json.size () && json[pos] == ']') {
            ++pos;
            break;
          }
          return false;
        }
      }
    } else if (key == "pages") {
      saw_pages = true;
      if (!consume_char (json, &pos, '['))
        return false;
      skip_ws (json, &pos);
      if (pos < json.size () && json[pos] == ']') {
        ++pos;
      } else {
        while (pos < json.size ()) {
          if (!consume_char (json, &pos, '['))
            return false;
          std::vector<AppGridSlot> page;
          skip_ws (json, &pos);
          if (pos < json.size () && json[pos] == ']') {
            ++pos;
          } else {
            while (pos < json.size ()) {
              if (!consume_char (json, &pos, '{'))
                return false;
              AppGridSlot slot;
              skip_ws (json, &pos);
              if (pos < json.size () && json[pos] == '}') {
                ++pos;
              } else {
                while (pos < json.size ()) {
                  std::string skey;
                  if (!parse_json_string (json, &pos, &skey))
                    return false;
                  if (!consume_char (json, &pos, ':'))
                    return false;
                  if (skey == "type") {
                    std::string t;
                    if (!parse_json_string (json, &pos, &t))
                      return false;
                    slot.is_folder = (t == "folder");
                  } else if (skey == "id") {
                    if (!parse_json_string (json, &pos, &slot.id))
                      return false;
                  } else {
                    if (!skip_json_value (json, &pos))
                      return false;
                  }
                  skip_ws (json, &pos);
                  if (pos < json.size () && json[pos] == ',') {
                    ++pos;
                    continue;
                  }
                  if (pos < json.size () && json[pos] == '}') {
                    ++pos;
                    break;
                  }
                  return false;
                }
              }
              if (!slot.id.empty ())
                page.push_back (std::move (slot));
              skip_ws (json, &pos);
              if (pos < json.size () && json[pos] == ',') {
                ++pos;
                continue;
              }
              if (pos < json.size () && json[pos] == ']') {
                ++pos;
                break;
              }
              return false;
            }
          }
          parsed.pages.push_back (std::move (page));
          skip_ws (json, &pos);
          if (pos < json.size () && json[pos] == ',') {
            ++pos;
            continue;
          }
          if (pos < json.size () && json[pos] == ']') {
            ++pos;
            break;
          }
          return false;
        }
      }
    } else {
      if (!skip_json_value (json, &pos))
        return false;
    }

    skip_ws (json, &pos);
    if (pos < json.size () && json[pos] == ',') {
      ++pos;
      continue;
    }
    if (pos < json.size () && json[pos] == '}') {
      ++pos;
      break;
    }
    return false;
  }

  if (!saw_pages)
    return false;
  if (parsed.pages.empty ())
    parsed.pages.emplace_back ();
  *out = std::move (parsed);
  return true;
}

bool
load_app_grid_layout (AppGridLayout *out)
{
  if (out == nullptr)
    return false;
  std::wstring path = app_grid_layout_file_path ();
  if (path.empty ())
    return false;

  HANDLE h = CreateFileW (path.c_str (), GENERIC_READ,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE)
    return false;

  LARGE_INTEGER sz{};
  std::string content;
  bool ok = false;
  if (GetFileSizeEx (h, &sz) && sz.QuadPart > 0 &&
      sz.QuadPart < 16 * 1024 * 1024) {
    content.resize (static_cast<size_t> (sz.QuadPart));
    DWORD read_bytes = 0;
    if (ReadFile (h, content.data (), static_cast<DWORD> (content.size ()),
                  &read_bytes, nullptr)) {
      content.resize (read_bytes);
      ok = parse_app_grid_layout (content, out);
    }
  }
  CloseHandle (h);
  return ok;
}

bool
save_app_grid_layout (const AppGridLayout &layout)
{
  std::wstring path = app_grid_layout_file_path ();
  if (path.empty ())
    return false;

  std::string json = serialize_app_grid_layout (layout);
  std::wstring tmp = path + L".tmp";

  HANDLE h = CreateFileW (tmp.c_str (), GENERIC_WRITE, 0, nullptr,
                          CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE)
    return false;

  DWORD written = 0;
  BOOL write_ok = WriteFile (h, json.data (), static_cast<DWORD> (json.size ()),
                             &written, nullptr);
  if (write_ok)
    FlushFileBuffers (h);
  CloseHandle (h);

  if (!write_ok || written != json.size ()) {
    DeleteFileW (tmp.c_str ());
    return false;
  }

  if (!MoveFileExW (tmp.c_str (), path.c_str (),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW (tmp.c_str ());
    return false;
  }
  return true;
}

AppGridLayout
seed_app_grid_layout (const std::vector<AppEntry> &all_apps,
                      const std::vector<StartMenuPinnedItem> &pinned_layout,
                      int page_size)
{
  AppGridLayout layout;
  layout.version = 1;
  int eff_page_size = std::max (page_size, 1);

  std::vector<AppGridItem> initial =
      build_app_grid_items (all_apps, pinned_layout, "");
  std::vector<AppGridSlot> current_page;
  current_page.reserve (eff_page_size);

  int folder_seq = 1;
  for (const AppGridItem &item : initial) {
    AppGridSlot slot;
    if (item.kind == AppGridItemKind::Folder && !item.children.empty ()) {
      AppGridFolder f;
      f.id = "folder-" + std::to_string (folder_seq++);
      f.name = item.title.empty () ? "Folder" : item.title;
      f.apps.reserve (item.children.size ());
      for (const AppEntry &child : item.children) {
        if (!child.id.empty ())
          f.apps.push_back (child.id);
      }
      if (f.apps.empty ())
        continue;
      slot.is_folder = true;
      slot.id = f.id;
      layout.folders.push_back (std::move (f));
    } else {
      if (item.app.id.empty ())
        continue;
      slot.is_folder = false;
      slot.id = item.app.id;
    }

    if (static_cast<int> (current_page.size ()) >= eff_page_size) {
      layout.pages.push_back (std::move (current_page));
      current_page.clear ();
      current_page.reserve (eff_page_size);
    }
    current_page.push_back (std::move (slot));
  }

  if (!current_page.empty () || layout.pages.empty ())
    layout.pages.push_back (std::move (current_page));
  return layout;
}

bool
reconcile_app_grid_layout (AppGridLayout *layout,
                           const std::vector<AppEntry> &all_apps,
                           int page_size)
{
  if (layout == nullptr)
    return false;
  const int eff_page_size = std::max (page_size, 1);
  bool changed = false;

  std::unordered_set<std::string> valid_apps;
  valid_apps.reserve (all_apps.size () * 2 + 8);
  for (const AppEntry &e : all_apps) {
    if (!e.id.empty ())
      valid_apps.insert (e.id);
  }

  // 1. Clean folder definitions: deduplicate IDs, drop uninstalled/duplicate apps,
  //    drop empty folders.
  std::unordered_set<std::string> seen_apps;
  std::unordered_set<std::string> valid_folders;
  std::vector<AppGridFolder> cleaned_folders;
  cleaned_folders.reserve (layout->folders.size ());
  for (const AppGridFolder &f : layout->folders) {
    if (f.id.empty () || valid_folders.count (f.id)) {
      changed = true;
      continue;
    }
    AppGridFolder nf;
    nf.id = f.id;
    nf.name = trim_utf8 (f.name);
    if (nf.name.empty ()) {
      nf.name = "Folder";
      changed = true;
    }
    for (const std::string &aid : f.apps) {
      if (valid_apps.count (aid) && seen_apps.insert (aid).second) {
        nf.apps.push_back (aid);
      } else {
        changed = true;
      }
    }
    if (nf.apps.empty ()) {
      changed = true;
      continue;
    }
    valid_folders.insert (nf.id);
    cleaned_folders.push_back (std::move (nf));
  }
  if (cleaned_folders.size () != layout->folders.size ())
    changed = true;
  layout->folders = std::move (cleaned_folders);

  // 2. Clean pages: keep only valid non-duplicate apps and valid folders.
  std::unordered_set<std::string> placed_folders;
  std::vector<std::vector<AppGridSlot>> cleaned_pages;
  cleaned_pages.reserve (layout->pages.size () + 1);
  for (const auto &pg : layout->pages) {
    std::vector<AppGridSlot> npg;
    npg.reserve (pg.size ());
    for (const AppGridSlot &slot : pg) {
      if (slot.is_folder) {
        if (valid_folders.count (slot.id) &&
            placed_folders.insert (slot.id).second) {
          npg.push_back (slot);
        } else {
          changed = true;
        }
      } else {
        if (valid_apps.count (slot.id) && seen_apps.insert (slot.id).second) {
          npg.push_back (slot);
        } else {
          changed = true;
        }
      }
    }
    if (!npg.empty ())
      cleaned_pages.push_back (std::move (npg));
    else if (!pg.empty ())
      changed = true;
  }
  if (cleaned_pages.size () != layout->pages.size () &&
      !(layout->pages.size () == 1 && layout->pages[0].empty () &&
        cleaned_pages.empty ())) {
    changed = true;
  }
  layout->pages = std::move (cleaned_pages);

  // Any valid folder that wasn't referenced on a page gets appended.
  for (const AppGridFolder &f : layout->folders) {
    if (!placed_folders.count (f.id)) {
      if (layout->pages.empty () ||
          static_cast<int> (layout->pages.back ().size ()) >= eff_page_size) {
        layout->pages.emplace_back ();
      }
      layout->pages.back ().push_back (AppGridSlot{true, f.id});
      placed_folders.insert (f.id);
      changed = true;
    }
  }

  // 3. Append newly installed apps (sorted by name) without disturbing user pages.
  std::vector<const AppEntry *> new_apps;
  for (const AppEntry &e : all_apps) {
    if (!e.id.empty () && !seen_apps.count (e.id))
      new_apps.push_back (&e);
  }
  if (!new_apps.empty ()) {
    std::sort (new_apps.begin (), new_apps.end (),
               [] (const AppEntry *a, const AppEntry *b) {
                 if (a->name_lower != b->name_lower)
                   return a->name_lower < b->name_lower;
                 return a->id < b->id;
               });
    for (const AppEntry *e : new_apps) {
      if (layout->pages.empty () ||
          static_cast<int> (layout->pages.back ().size ()) >= eff_page_size) {
        layout->pages.emplace_back ();
      }
      layout->pages.back ().push_back (AppGridSlot{false, e->id});
      seen_apps.insert (e->id);
    }
    changed = true;
  }

  if (layout->pages.empty ())
    layout->pages.emplace_back ();
  return changed;
}

bool
app_grid_layout_enforce_page_size (AppGridLayout *layout, int page_size)
{
  if (layout == nullptr || page_size <= 0)
    return false;
  bool any_overflow = false;
  for (const auto &pg : layout->pages) {
    if (static_cast<int> (pg.size ()) > page_size) {
      any_overflow = true;
      break;
    }
  }
  if (!any_overflow)
    return false;
  cascade_page_overflow (layout, 0, page_size);
  return true;
}

std::vector<std::vector<AppGridItem>>
resolve_app_grid_pages (const AppGridLayout &layout,
                        const std::vector<AppEntry> &all_apps)
{
  std::unordered_map<std::string, const AppEntry *> by_id;
  by_id.reserve (all_apps.size () * 2 + 8);
  for (const AppEntry &e : all_apps) {
    if (!e.id.empty ())
      by_id.emplace (e.id, &e);
  }

  std::unordered_map<std::string, const AppGridFolder *> folder_by_id;
  folder_by_id.reserve (layout.folders.size () * 2 + 4);
  for (const AppGridFolder &f : layout.folders)
    folder_by_id.emplace (f.id, &f);

  std::vector<std::vector<AppGridItem>> pages;
  pages.reserve (layout.pages.size ());
  for (const auto &pg : layout.pages) {
    std::vector<AppGridItem> items;
    items.reserve (pg.size ());
    for (const AppGridSlot &slot : pg) {
      if (slot.is_folder) {
        auto fit = folder_by_id.find (slot.id);
        if (fit == folder_by_id.end ())
          continue;
        AppGridItem item;
        item.kind = AppGridItemKind::Folder;
        item.id = fit->second->id;
        item.title = fit->second->name;
        item.children.reserve (fit->second->apps.size ());
        for (const std::string &aid : fit->second->apps) {
          auto ait = by_id.find (aid);
          if (ait != by_id.end ())
            item.children.push_back (*ait->second);
        }
        if (!item.children.empty ())
          items.push_back (std::move (item));
      } else {
        auto ait = by_id.find (slot.id);
        if (ait == by_id.end ())
          continue;
        AppGridItem item;
        item.kind = AppGridItemKind::App;
        item.id = ait->second->id;
        item.title = ait->second->name;
        item.app = *ait->second;
        items.push_back (std::move (item));
      }
    }
    if (!items.empty ())
      pages.push_back (std::move (items));
  }
  return pages;
}

AppGridFolder *
app_grid_layout_find_folder (AppGridLayout *layout,
                             const std::string &folder_id)
{
  if (layout == nullptr)
    return nullptr;
  for (AppGridFolder &f : layout->folders) {
    if (f.id == folder_id)
      return &f;
  }
  return nullptr;
}

const AppGridFolder *
app_grid_layout_find_folder (const AppGridLayout &layout,
                             const std::string &folder_id)
{
  for (const AppGridFolder &f : layout.folders) {
    if (f.id == folder_id)
      return &f;
  }
  return nullptr;
}

bool
app_grid_layout_find_slot (const AppGridLayout &layout,
                           bool is_folder,
                           const std::string &id,
                           int *out_page,
                           int *out_index)
{
  for (int p = 0; p < static_cast<int> (layout.pages.size ()); ++p) {
    const auto &pg = layout.pages[p];
    for (int i = 0; i < static_cast<int> (pg.size ()); ++i) {
      if (pg[i].is_folder == is_folder && pg[i].id == id) {
        if (out_page != nullptr)
          *out_page = p;
        if (out_index != nullptr)
          *out_index = i;
        return true;
      }
    }
  }
  return false;
}

bool
app_grid_layout_move_slot (AppGridLayout *layout,
                           int from_page,
                           int from_idx,
                           int to_page,
                           int to_idx,
                           int page_size)
{
  if (layout == nullptr || from_page < 0 ||
      from_page >= static_cast<int> (layout->pages.size ())) {
    return false;
  }
  auto &src = layout->pages[from_page];
  if (from_idx < 0 || from_idx >= static_cast<int> (src.size ()))
    return false;

  if (to_page < 0)
    to_page = 0;
  if (to_page > static_cast<int> (layout->pages.size ()))
    to_page = static_cast<int> (layout->pages.size ());

  // No-op if dropping onto the same page at the same slot (or right after itself).
  if (from_page == to_page && (to_idx == from_idx || to_idx == from_idx + 1))
    return false;

  // Don't create a redundant trailing page when moving the sole item of the last page.
  if (to_page == static_cast<int> (layout->pages.size ()) &&
      from_page == static_cast<int> (layout->pages.size ()) - 1 &&
      src.size () == 1) {
    return false;
  }

  AppGridSlot moved = src[from_idx];
  src.erase (src.begin () + from_idx);

  if (from_page == to_page && to_idx > from_idx)
    --to_idx;

  if (to_page == static_cast<int> (layout->pages.size ()))
    layout->pages.emplace_back ();

  auto &dst = layout->pages[to_page];
  int clamped_idx = std::clamp (to_idx, 0, static_cast<int> (dst.size ()));
  dst.insert (dst.begin () + clamped_idx, std::move (moved));

  cascade_page_overflow (layout, to_page, std::max (page_size, 1));
  prune_empty_pages (layout);
  return true;
}

bool
app_grid_layout_create_folder (AppGridLayout *layout,
                               const std::string &drag_app_id,
                               const std::string &target_app_id,
                               const std::string &default_name,
                               std::string *out_folder_id)
{
  if (layout == nullptr || drag_app_id.empty () || target_app_id.empty () ||
      drag_app_id == target_app_id) {
    return false;
  }

  int dp = -1, di = -1;
  int tp = -1, ti = -1;
  if (!app_grid_layout_find_slot (*layout, false, drag_app_id, &dp, &di))
    return false;
  if (!app_grid_layout_find_slot (*layout, false, target_app_id, &tp, &ti))
    return false;

  std::string fid = allocate_folder_id (*layout);
  AppGridFolder folder;
  folder.id = fid;
  folder.name = trim_utf8 (default_name);
  if (folder.name.empty ())
    folder.name = "Unnamed Folder";
  folder.apps = {target_app_id, drag_app_id};

  // Replace target slot in-place with the new folder, then remove drag slot.
  layout->pages[tp][ti] = AppGridSlot{true, fid};
  layout->pages[dp].erase (layout->pages[dp].begin () + di);
  layout->folders.push_back (std::move (folder));
  prune_empty_pages (layout);

  if (out_folder_id != nullptr)
    *out_folder_id = fid;
  return true;
}

bool
app_grid_layout_add_to_folder (AppGridLayout *layout,
                               const std::string &app_id,
                               const std::string &folder_id)
{
  if (layout == nullptr || app_id.empty () || folder_id.empty ())
    return false;
  AppGridFolder *target = app_grid_layout_find_folder (layout, folder_id);
  if (target == nullptr)
    return false;
  if (std::find (target->apps.begin (), target->apps.end (), app_id) !=
      target->apps.end ()) {
    return false;
  }

  // Remove app_id from a main grid slot or from another folder.
  int p = -1, idx = -1;
  bool removed = false;
  if (app_grid_layout_find_slot (*layout, false, app_id, &p, &idx)) {
    layout->pages[p].erase (layout->pages[p].begin () + idx);
    removed = true;
  } else {
    for (AppGridFolder &other : layout->folders) {
      if (other.id == folder_id)
        continue;
      auto it = std::find (other.apps.begin (), other.apps.end (), app_id);
      if (it != other.apps.end ()) {
        std::string other_id = other.id;
        other.apps.erase (it);
        dissolve_folder_if_small (layout, other_id);
        removed = true;
        break;
      }
    }
  }
  if (!removed)
    return false;

  // Re-fetch pointer in case layout->folders changed during dissolution.
  target = app_grid_layout_find_folder (layout, folder_id);
  if (target == nullptr)
    return false;
  target->apps.push_back (app_id);
  prune_empty_pages (layout);
  return true;
}

bool
app_grid_layout_remove_from_folder (AppGridLayout *layout,
                                    const std::string &folder_id,
                                    const std::string &app_id,
                                    int target_page,
                                    int target_idx,
                                    int page_size)
{
  if (layout == nullptr || folder_id.empty () || app_id.empty ())
    return false;
  AppGridFolder *folder = app_grid_layout_find_folder (layout, folder_id);
  if (folder == nullptr)
    return false;

  auto it = std::find (folder->apps.begin (), folder->apps.end (), app_id);
  if (it == folder->apps.end ())
    return false;
  folder->apps.erase (it);

  int fpage = -1, fidx = -1;
  app_grid_layout_find_slot (*layout, true, folder_id, &fpage, &fidx);

  // If caller didn't specify a target page, insert right next to the folder.
  int ins_page = target_page;
  int ins_idx = target_idx;
  if (ins_page < 0) {
    ins_page = (fpage >= 0) ? fpage : 0;
    ins_idx = (fidx >= 0) ? (fidx + 1) : 0;
  }

  // Dissolve folder first if <= 1 app remains (GNOME Shell behavior).
  dissolve_folder_if_small (layout, folder_id);

  if (ins_page >= static_cast<int> (layout->pages.size ()))
    layout->pages.emplace_back ();
  auto &pg = layout->pages[ins_page];
  if (ins_idx < 0)
    ins_idx = static_cast<int> (pg.size ());
  int clamped = std::clamp (ins_idx, 0, static_cast<int> (pg.size ()));
  pg.insert (pg.begin () + clamped, AppGridSlot{false, app_id});

  cascade_page_overflow (layout, ins_page, std::max (page_size, 1));
  prune_empty_pages (layout);
  return true;
}

bool
app_grid_layout_reorder_in_folder (AppGridLayout *layout,
                                   const std::string &folder_id,
                                   int from_idx,
                                   int to_idx)
{
  if (layout == nullptr)
    return false;
  AppGridFolder *folder = app_grid_layout_find_folder (layout, folder_id);
  if (folder == nullptr)
    return false;
  int n = static_cast<int> (folder->apps.size ());
  if (from_idx < 0 || from_idx >= n)
    return false;
  int clamped_to = std::clamp (to_idx, 0, n);
  if (clamped_to == from_idx || clamped_to == from_idx + 1)
    return false;

  std::string moved = std::move (folder->apps[from_idx]);
  folder->apps.erase (folder->apps.begin () + from_idx);
  if (clamped_to > from_idx)
    --clamped_to;
  clamped_to = std::clamp (clamped_to, 0, static_cast<int> (folder->apps.size ()));
  folder->apps.insert (folder->apps.begin () + clamped_to, std::move (moved));
  return true;
}

bool
app_grid_layout_rename_folder (AppGridLayout *layout,
                               const std::string &folder_id,
                               const std::string &new_name)
{
  if (layout == nullptr)
    return false;
  std::string trimmed = trim_utf8 (new_name);
  if (trimmed.empty ())
    return false;
  AppGridFolder *folder = app_grid_layout_find_folder (layout, folder_id);
  if (folder == nullptr || folder->name == trimmed)
    return false;
  folder->name = std::move (trimmed);
  return true;
}

bool
app_grid_layout_ungroup_folder (AppGridLayout *layout,
                                const std::string &folder_id,
                                int page_size)
{
  if (layout == nullptr || folder_id.empty ())
    return false;
  AppGridFolder *folder = app_grid_layout_find_folder (layout, folder_id);
  if (folder == nullptr)
    return false;

  std::vector<std::string> apps = folder->apps;
  int fpage = -1, fidx = -1;
  bool found_slot =
      app_grid_layout_find_slot (*layout, true, folder_id, &fpage, &fidx);
  erase_folder_definition (layout, folder_id);

  if (found_slot) {
    auto &pg = layout->pages[fpage];
    pg.erase (pg.begin () + fidx);
    std::vector<AppGridSlot> slots;
    slots.reserve (apps.size ());
    for (const std::string &aid : apps)
      slots.push_back (AppGridSlot{false, aid});
    pg.insert (pg.begin () + fidx, slots.begin (), slots.end ());
    cascade_page_overflow (layout, fpage, std::max (page_size, 1));
  } else if (!apps.empty ()) {
    if (layout->pages.empty ())
      layout->pages.emplace_back ();
    for (const std::string &aid : apps)
      layout->pages.back ().push_back (AppGridSlot{false, aid});
    cascade_page_overflow (layout, static_cast<int> (layout->pages.size ()) - 1,
                           std::max (page_size, 1));
  }
  prune_empty_pages (layout);
  return true;
}

AppGridDragZone
classify_tile_drag_zone (double local_x, double tile_w, bool dragging_folder)
{
  if (tile_w <= 0.0)
    return AppGridDragZone::None;
  double frac = local_x / tile_w;
  if (dragging_folder)
    return (frac < 0.5) ? AppGridDragZone::InsertBefore
                        : AppGridDragZone::InsertAfter;
  if (frac < 0.25)
    return AppGridDragZone::InsertBefore;
  if (frac > 0.75)
    return AppGridDragZone::InsertAfter;
  return AppGridDragZone::OnIcon;
}

}  // namespace winome
