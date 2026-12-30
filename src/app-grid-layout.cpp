// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Independent persistent GNOME-style App Grid layout store.

#include "app-grid-layout.h"
#include "host-utils.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

namespace winome {
namespace {

std::atomic<uint64_t> g_layout_saved_gen{1};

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
  out += "]";
  if (!layout.parked.empty ()) {
    out += ",\n  \"parked\": [";
    for (size_t i = 0; i < layout.parked.size (); ++i) {
      const AppGridParkedHome &h = layout.parked[i];
      out += (i == 0) ? "\n    " : ",\n    ";
      out += "{\"id\": ";
      append_escaped_json_string (h.id, &out);
      out += ", \"page\": ";
      out += std::to_string (std::max (0, h.page));
      out += ", \"index\": ";
      out += std::to_string (std::max (0, h.index));
      if (!h.folder_id.empty ()) {
        out += ", \"folder_id\": ";
        append_escaped_json_string (h.folder_id, &out);
      }
      out += "}";
    }
    out += "\n  ]";
  }
  out += "\n}\n";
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
    } else if (key == "parked") {
      if (!consume_char (json, &pos, '['))
        return false;
      skip_ws (json, &pos);
      if (pos < json.size () && json[pos] == ']') {
        ++pos;
      } else {
        while (pos < json.size ()) {
          if (!consume_char (json, &pos, '{'))
            return false;
          AppGridParkedHome h;
          skip_ws (json, &pos);
          if (pos < json.size () && json[pos] == '}') {
            ++pos;
          } else {
            while (pos < json.size ()) {
              std::string hkey;
              if (!parse_json_string (json, &pos, &hkey))
                return false;
              if (!consume_char (json, &pos, ':'))
                return false;
              if (hkey == "id") {
                if (!parse_json_string (json, &pos, &h.id))
                  return false;
              } else if (hkey == "page") {
                if (!parse_json_int (json, &pos, &h.page))
                  return false;
              } else if (hkey == "index") {
                if (!parse_json_int (json, &pos, &h.index))
                  return false;
              } else if (hkey == "folder_id") {
                if (!parse_json_string (json, &pos, &h.folder_id))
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
          if (!h.id.empty ())
            parsed.parked.push_back (std::move (h));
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
  g_layout_saved_gen.fetch_add (1, std::memory_order_release);
  return true;
}

uint64_t
app_grid_layout_saved_generation ()
{
  return g_layout_saved_gen.load (std::memory_order_acquire);
}

namespace {

std::unordered_set<std::string>
collect_pinned_entry_ids (const std::vector<AppEntry> &all_apps,
                          const std::vector<std::string> &pinned_apps)
{
  std::unordered_set<std::string> out;
  if (pinned_apps.empty ())
    return out;
  std::unordered_set<std::string> norm_pins;
  norm_pins.reserve (pinned_apps.size () * 2 + 4);
  out.reserve (pinned_apps.size () * 2 + 4);
  for (const std::string &raw : pinned_apps) {
    std::string norm = normalize_app_id (raw);
    if (!norm.empty ()) {
      norm_pins.insert (norm);
      out.insert (std::move (norm));
    }
  }
  for (const AppEntry &e : all_apps) {
    if (e.id.empty ())
      continue;
    if (norm_pins.count (normalize_app_id (e.id)) > 0 ||
        (!e.aumid.empty () &&
         norm_pins.count (normalize_app_id (app_wide_to_utf8 (e.aumid))) > 0) ||
        (!e.target_exe.empty () &&
         norm_pins.count (normalize_app_id (app_wide_to_utf8 (e.target_exe))) > 0) ||
        (!e.launch_path.empty () &&
         norm_pins.count (normalize_app_id (app_wide_to_utf8 (e.launch_path))) > 0)) {
      out.insert (e.id);
    }
  }
  return out;
}

void
upsert_parked_home (std::vector<AppGridParkedHome> *parked,
                    const std::string &id, int page, int index,
                    const std::string &folder_id)
{
  if (parked == nullptr || id.empty ())
    return;
  for (AppGridParkedHome &h : *parked) {
    if (h.id == id) {
      h.page = std::max (0, page);
      h.index = std::max (0, index);
      h.folder_id = folder_id;
      return;
    }
  }
  parked->push_back (AppGridParkedHome{id, std::max (0, page),
                                       std::max (0, index), folder_id});
}

void
erase_parked_home (std::vector<AppGridParkedHome> *parked,
                   const std::string &id)
{
  if (parked == nullptr || id.empty ())
    return;
  parked->erase (std::remove_if (parked->begin (), parked->end (),
                                 [&id] (const AppGridParkedHome &h) {
                                   return h.id == id;
                                 }),
                 parked->end ());
}

void
remove_app_everywhere_in_layout (AppGridLayout *layout,
                                 const std::string &app_id)
{
  if (layout == nullptr || app_id.empty ())
    return;
  erase_parked_home (&layout->parked, app_id);
  for (auto &pg : layout->pages) {
    pg.erase (std::remove_if (pg.begin (), pg.end (),
                              [&app_id] (const AppGridSlot &s) {
                                return !s.is_folder && s.id == app_id;
                              }),
              pg.end ());
  }
  std::vector<std::string> touched_folders;
  for (AppGridFolder &f : layout->folders) {
    auto it = std::find (f.apps.begin (), f.apps.end (), app_id);
    if (it != f.apps.end ()) {
      f.apps.erase (it);
      touched_folders.push_back (f.id);
    }
  }
  for (const std::string &fid : touched_folders)
    dissolve_folder_if_small (layout, fid);
}

}  // namespace

AppGridLayout
seed_app_grid_layout (const std::vector<AppEntry> &all_apps,
                      const std::vector<StartMenuPinnedItem> &pinned_layout,
                      int page_size,
                      const std::vector<std::string> &pinned_apps)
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

  // Enforce strict partition against initial Dash favorites (parking their
  // seeded home slots so unpinning restores them cleanly).
  if (!pinned_apps.empty ())
    reconcile_app_grid_layout (&layout, all_apps, eff_page_size, pinned_apps);

  return layout;
}

bool
reconcile_app_grid_layout (AppGridLayout *layout,
                           const std::vector<AppEntry> &all_apps,
                           int page_size,
                           const std::vector<std::string> &pinned_apps)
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
  const std::unordered_set<std::string> pinned_ids =
      collect_pinned_entry_ids (all_apps, pinned_apps);

  // Snapshot existing folder page/slot coordinates before pruning so parked
  // apps inside a folder remember their page/slot even if the folder dissolves.
  std::unordered_map<std::string, std::pair<int, int>> folder_pos;
  for (int p = 0; p < static_cast<int> (layout->pages.size ()); ++p) {
    const auto &pg = layout->pages[p];
    for (int i = 0; i < static_cast<int> (pg.size ()); ++i) {
      if (pg[i].is_folder)
        folder_pos.emplace (pg[i].id, std::make_pair (p, i));
    }
  }

  // 1. Clean folder definitions: deduplicate IDs, park & remove apps owned by
  //    Dash favorites, drop uninstalled/duplicate apps, dissolve 1-item folders
  //    into standalone tiles, and drop empty folders.
  std::unordered_set<std::string> seen_apps;
  std::unordered_set<std::string> valid_folders;
  std::unordered_map<std::string, std::string> dissolved_single_app;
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
    int fpage = 0, fidx = 0;
    auto fpit = folder_pos.find (f.id);
    if (fpit != folder_pos.end ()) {
      fpage = fpit->second.first;
      fidx = fpit->second.second;
    }
    bool folder_had_pinned = false;
    for (const std::string &aid : f.apps) {
      if (!valid_apps.count (aid)) {
        changed = true;
        continue;
      }
      if (pinned_ids.count (aid)) {
        upsert_parked_home (&layout->parked, aid, fpage, fidx, f.id);
        folder_had_pinned = true;
        changed = true;
        continue;
      }
      if (seen_apps.insert (aid).second) {
        nf.apps.push_back (aid);
      } else {
        changed = true;
      }
    }
    if (nf.apps.empty ()) {
      changed = true;
      continue;
    }
    // If pinning shrunk a folder down to 1 remaining visible app, promote that
    // sole app to a standalone slot in-place (no 1-app folders).
    if (folder_had_pinned && nf.apps.size () == 1) {
      dissolved_single_app.emplace (f.id, nf.apps[0]);
      changed = true;
      continue;
    }
    valid_folders.insert (nf.id);
    cleaned_folders.push_back (std::move (nf));
  }
  if (cleaned_folders.size () != layout->folders.size ())
    changed = true;
  layout->folders = std::move (cleaned_folders);

  // 2. Clean pages: keep only valid non-duplicate unpinned apps and valid
  //    folders; park & remove any standalone app owned by Dash favorites.
  std::unordered_set<std::string> placed_folders;
  std::vector<std::vector<AppGridSlot>> cleaned_pages;
  cleaned_pages.reserve (layout->pages.size () + 1);
  for (int p = 0; p < static_cast<int> (layout->pages.size ()); ++p) {
    const auto &pg = layout->pages[p];
    std::vector<AppGridSlot> npg;
    npg.reserve (pg.size ());
    for (int i = 0; i < static_cast<int> (pg.size ()); ++i) {
      const AppGridSlot &slot = pg[i];
      if (slot.is_folder) {
        auto dit = dissolved_single_app.find (slot.id);
        if (dit != dissolved_single_app.end ()) {
          npg.push_back (AppGridSlot{false, dit->second});
          dissolved_single_app.erase (dit);
          changed = true;
        } else if (valid_folders.count (slot.id) &&
                   placed_folders.insert (slot.id).second) {
          npg.push_back (slot);
        } else {
          changed = true;
        }
      } else {
        if (!valid_apps.count (slot.id)) {
          changed = true;
          continue;
        }
        if (pinned_ids.count (slot.id)) {
          upsert_parked_home (&layout->parked, slot.id, p, i, "");
          changed = true;
          continue;
        }
        if (seen_apps.insert (slot.id).second) {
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

  // Any dissolved single-app whose folder slot was missing gets appended cleanly.
  for (const auto &kv : dissolved_single_app) {
    if (layout->pages.empty () ||
        static_cast<int> (layout->pages.back ().size ()) >= eff_page_size) {
      layout->pages.emplace_back ();
    }
    layout->pages.back ().push_back (AppGridSlot{false, kv.second});
    changed = true;
  }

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

  // 3. Clean parked homes: drop uninstalled apps and duplicates.
  {
    std::unordered_set<std::string> seen_parked;
    std::vector<AppGridParkedHome> cleaned_parked;
    cleaned_parked.reserve (layout->parked.size ());
    for (const AppGridParkedHome &h : layout->parked) {
      if (h.id.empty () || !valid_apps.count (h.id) ||
          !seen_parked.insert (h.id).second) {
        changed = true;
        continue;
      }
      // If an app is already placed in pages/folders, it no longer needs a
      // parked home entry.
      if (seen_apps.count (h.id)) {
        changed = true;
        continue;
      }
      cleaned_parked.push_back (h);
    }
    if (cleaned_parked.size () != layout->parked.size ())
      changed = true;
    layout->parked = std::move (cleaned_parked);
  }

  // 4. Restore unpinned apps from parked homes (in remembered page/index order)
  //    and append any genuinely newly installed unpinned apps.
  std::unordered_map<std::string, AppGridParkedHome> parked_by_id;
  for (const AppGridParkedHome &h : layout->parked)
    parked_by_id.emplace (h.id, h);

  std::vector<AppGridParkedHome> to_restore;
  std::vector<const AppEntry *> new_apps;
  for (const AppEntry &e : all_apps) {
    if (e.id.empty () || pinned_ids.count (e.id) || seen_apps.count (e.id))
      continue;
    auto pit = parked_by_id.find (e.id);
    if (pit != parked_by_id.end ()) {
      to_restore.push_back (pit->second);
    } else {
      new_apps.push_back (&e);
    }
  }

  if (!to_restore.empty ()) {
    std::sort (to_restore.begin (), to_restore.end (),
               [] (const AppGridParkedHome &a, const AppGridParkedHome &b) {
                 if (a.page != b.page)
                   return a.page < b.page;
                 if (a.index != b.index)
                   return a.index < b.index;
                 return a.id < b.id;
               });
    for (const AppGridParkedHome &h : to_restore) {
      erase_parked_home (&layout->parked, h.id);
      if (!seen_apps.insert (h.id).second)
        continue;
      AppGridFolder *target_folder =
          !h.folder_id.empty ()
              ? app_grid_layout_find_folder (layout, h.folder_id)
              : nullptr;
      if (target_folder != nullptr) {
        target_folder->apps.push_back (h.id);
      } else {
        if (layout->pages.empty ())
          layout->pages.emplace_back ();
        int dst_p = std::clamp (
            h.page, 0, static_cast<int> (layout->pages.size ()) - 1);
        auto &pg = layout->pages[dst_p];
        int dst_i = std::clamp (h.index, 0, static_cast<int> (pg.size ()));
        pg.insert (pg.begin () + dst_i, AppGridSlot{false, h.id});
        cascade_page_overflow (layout, dst_p, eff_page_size);
      }
    }
    changed = true;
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
                        const std::vector<AppEntry> &all_apps,
                        const std::vector<std::string> &pinned_apps)
{
  std::unordered_map<std::string, const AppEntry *> by_id;
  by_id.reserve (all_apps.size () * 2 + 8);
  for (const AppEntry &e : all_apps) {
    if (!e.id.empty ())
      by_id.emplace (e.id, &e);
  }

  const std::unordered_set<std::string> pinned_ids =
      collect_pinned_entry_ids (all_apps, pinned_apps);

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
          if (pinned_ids.count (aid))
            continue;
          auto ait = by_id.find (aid);
          if (ait != by_id.end ())
            item.children.push_back (*ait->second);
        }
        if (item.children.size () == 1) {
          AppGridItem solo;
          solo.kind = AppGridItemKind::App;
          solo.id = item.children[0].id;
          solo.title = item.children[0].name;
          solo.app = item.children[0];
          items.push_back (std::move (solo));
        } else if (!item.children.empty ()) {
          items.push_back (std::move (item));
        }
      } else {
        if (pinned_ids.count (slot.id))
          continue;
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

bool
app_grid_layout_insert_external_app (AppGridLayout *layout,
                                     const std::string &app_id,
                                     int target_page,
                                     int target_idx,
                                     int page_size)
{
  if (layout == nullptr || app_id.empty ())
    return false;
  remove_app_everywhere_in_layout (layout, app_id);
  if (layout->pages.empty ())
    layout->pages.emplace_back ();
  if (target_page < 0)
    target_page = 0;
  if (target_page >= static_cast<int> (layout->pages.size ()))
    layout->pages.emplace_back ();
  target_page = std::clamp (target_page, 0,
                            static_cast<int> (layout->pages.size ()) - 1);
  auto &pg = layout->pages[target_page];
  int idx = (target_idx < 0)
                ? static_cast<int> (pg.size ())
                : std::clamp (target_idx, 0, static_cast<int> (pg.size ()));
  pg.insert (pg.begin () + idx, AppGridSlot{false, app_id});
  cascade_page_overflow (layout, target_page, std::max (page_size, 1));
  prune_empty_pages (layout);
  return true;
}

bool
app_grid_layout_insert_external_into_folder (AppGridLayout *layout,
                                             const std::string &app_id,
                                             const std::string &folder_id)
{
  if (layout == nullptr || app_id.empty () || folder_id.empty ())
    return false;
  if (app_grid_layout_find_folder (layout, folder_id) == nullptr)
    return false;
  remove_app_everywhere_in_layout (layout, app_id);
  AppGridFolder *target = app_grid_layout_find_folder (layout, folder_id);
  if (target == nullptr)
    return false;
  if (std::find (target->apps.begin (), target->apps.end (), app_id) ==
      target->apps.end ()) {
    target->apps.push_back (app_id);
  }
  prune_empty_pages (layout);
  return true;
}

bool
app_grid_layout_insert_external_create_folder (
    AppGridLayout *layout,
    const std::string &app_id,
    const std::string &target_app_id,
    const std::string &default_name,
    std::string *out_folder_id)
{
  if (layout == nullptr || app_id.empty () || target_app_id.empty () ||
      app_id == target_app_id) {
    return false;
  }
  remove_app_everywhere_in_layout (layout, app_id);
  int tp = -1, ti = -1;
  if (!app_grid_layout_find_slot (*layout, false, target_app_id, &tp, &ti))
    return false;

  std::string fid = allocate_folder_id (*layout);
  AppGridFolder folder;
  folder.id = fid;
  folder.name = trim_utf8 (default_name);
  if (folder.name.empty ())
    folder.name = "Unnamed Folder";
  folder.apps = {target_app_id, app_id};

  layout->pages[tp][ti] = AppGridSlot{true, fid};
  layout->folders.push_back (std::move (folder));
  prune_empty_pages (layout);
  if (out_folder_id != nullptr)
    *out_folder_id = fid;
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

AppGridDragZone
classify_tile_drag_zone_with_leeway (double local_x,
                                     double tile_w,
                                     double leeway_px,
                                     bool dragging_folder)
{
  if (tile_w <= 0.0)
    return AppGridDragZone::None;
  if (dragging_folder)
    return (local_x < tile_w * 0.5) ? AppGridDragZone::InsertBefore
                                    : AppGridDragZone::InsertAfter;
  const double eff = std::clamp (leeway_px, 4.0, tile_w * 0.25);
  if (local_x < eff)
    return AppGridDragZone::InsertBefore;
  if (local_x > tile_w - eff)
    return AppGridDragZone::InsertAfter;
  return AppGridDragZone::OnIcon;
}

AppFolderZoomFrame
compute_app_folder_zoom_frame (double progress_01,
                               bool opening,
                               bool has_source_bounds,
                               double source_cx_px,
                               double source_cy_px,
                               double source_size_px,
                               const RECT &dialog_want_px,
                               bool clamp_to_dialog)
{
  AppFolderZoomFrame out{};
  const double t = std::clamp (progress_01, 0.0, 1.0);
  // Normalized EASE_OUT_EXPO matching upstream GNOME Clutter EASE_OUT_EXPO
  // (t=0 -> 0.0, t=1 -> 1.0).
  constexpr double kNorm = 1.0 / (1.0 - 0.0009765625);  // 1 / (1 - 2^-10)
  const double eased =
      (t >= 1.0) ? 1.0 : ((t <= 0.0) ? 0.0 : (1.0 - std::pow (2.0, -10.0 * t)) * kNorm);

  const double dlg_w =
      std::max<double> (dialog_want_px.right - dialog_want_px.left, 1.0);
  const double dlg_h =
      std::max<double> (dialog_want_px.bottom - dialog_want_px.top, 1.0);
  const double dlg_size = std::min (dlg_w, dlg_h);
  const double dlg_cx = static_cast<double> (dialog_want_px.left) + dlg_w * 0.5;
  const double dlg_cy = static_cast<double> (dialog_want_px.top) + dlg_h * 0.5;

  const double min_scale =
      (has_source_bounds && source_size_px > 0.0)
          ? std::clamp (source_size_px / dlg_size, 0.18, 0.68)
          : 0.72;

  if (opening) {
    out.scale = min_scale + (1.0 - min_scale) * eased;
    out.opacity = std::clamp (1.0 - (1.0 - t) * (1.0 - t), 0.0, 1.0);
    out.bg_opacity = 1.0 - 0.75 * eased;
    // Upstream appDisplay.js: source folder fades out during the first half.
    out.src_opacity = std::clamp (1.0 - t * 2.0, 0.0, 1.0);
    const double cx =
        has_source_bounds ? (source_cx_px + (dlg_cx - source_cx_px) * eased)
                          : dlg_cx;
    const double cy =
        has_source_bounds ? (source_cy_px + (dlg_cy - source_cy_px) * eased)
                          : dlg_cy;
    out.win_left = static_cast<int> (std::lround (cx - dlg_w * 0.5));
    out.win_top = static_cast<int> (std::lround (cy - dlg_h * 0.5));
    if (clamp_to_dialog) {
      const double max_dx = std::max (0.0, (1.0 - out.scale) * dlg_w * 0.44);
      const double max_dy = std::max (0.0, (1.0 - out.scale) * dlg_h * 0.44);
      out.in_window_dx_px = std::clamp (cx - dlg_cx, -max_dx, max_dx);
      out.in_window_dy_px = std::clamp (cy - dlg_cy, -max_dy, max_dy);
    } else {
      out.in_window_dx_px = cx - dlg_cx;
      out.in_window_dy_px = cy - dlg_cy;
    }
  } else {
    const double inv = 1.0 - eased;
    out.scale = min_scale + (1.0 - min_scale) * inv;
    // Ease-out fade reaching 0.0 cleanly by t=0.90 while the source folder
    // icon cross-fades back to 1.0 over t=[0.35, 0.90], so the closing dialog
    // is completely invisible before window teardown (zero end-of-close pop).
    const double fade_t = std::clamp (t / 0.90, 0.0, 1.0);
    out.opacity = std::clamp ((1.0 - fade_t) * (1.0 - fade_t), 0.0, 1.0);
    out.bg_opacity = 0.25 + 0.75 * eased;
    out.src_opacity = std::clamp ((t - 0.35) / 0.55, 0.0, 1.0);
    const double cx =
        has_source_bounds ? (dlg_cx + (source_cx_px - dlg_cx) * eased) : dlg_cx;
    const double cy =
        has_source_bounds ? (dlg_cy + (source_cy_px - dlg_cy) * eased) : dlg_cy;
    out.win_left = static_cast<int> (std::lround (cx - dlg_w * 0.5));
    out.win_top = static_cast<int> (std::lround (cy - dlg_h * 0.5));
    if (clamp_to_dialog) {
      const double max_dx = std::max (0.0, (1.0 - out.scale) * dlg_w * 0.44);
      const double max_dy = std::max (0.0, (1.0 - out.scale) * dlg_h * 0.44);
      out.in_window_dx_px = std::clamp (cx - dlg_cx, -max_dx, max_dx);
      out.in_window_dy_px = std::clamp (cy - dlg_cy, -max_dy, max_dy);
    } else {
      out.in_window_dx_px = cx - dlg_cx;
      out.in_window_dy_px = cy - dlg_cy;
    }
  }
  return out;
}

int
compute_app_grid_drag_nudge_slot (int slot_idx,
                                  int src_idx,
                                  int insert_idx,
                                  bool same_page)
{
  if (slot_idx < 0 || insert_idx < 0)
    return slot_idx;
  if (same_page) {
    if (src_idx < 0 || slot_idx == src_idx)
      return slot_idx;
    const int eff_dst = (insert_idx > src_idx) ? (insert_idx - 1) : insert_idx;
    if (eff_dst == src_idx)
      return slot_idx;
    if (eff_dst > src_idx) {
      if (slot_idx > src_idx && slot_idx <= eff_dst)
        return slot_idx - 1;
      return slot_idx;
    }
    if (slot_idx >= eff_dst && slot_idx < src_idx)
      return slot_idx + 1;
    return slot_idx;
  }
  return (slot_idx >= insert_idx) ? (slot_idx + 1) : slot_idx;
}

std::string
suggest_app_folder_category_key (const AppEntry &entry)
{
  std::string hay;
  hay.reserve (entry.name_lower.size () + entry.target_lower.size () +
               entry.folder_name.size () + entry.id.size () + 8);
  hay += entry.name_lower;
  hay.push_back (' ');
  hay += entry.target_lower;
  hay.push_back (' ');
  for (char c : entry.folder_name)
    hay.push_back (static_cast<char> (std::tolower (static_cast<unsigned char> (c))));
  hay.push_back (' ');
  hay += entry.id;

  auto has_any = [&hay] (std::initializer_list<const char *> needles) -> bool {
    for (const char *n : needles) {
      if (hay.find (n) != std::string::npos)
        return true;
    }
    return false;
  };

  if (has_any ({"chrome", "firefox", "msedge", "edge", "brave", "opera", "vivaldi",
                "safari", "browser", "浏览器", "thunderbird", "outlook", "mail"})) {
    return "Internet";
  }
  if (has_any ({"wechat", "weixin", "qq", "telegram", "discord", "slack", "teams",
                "zoom", "skype", "whatsapp", "signal", "feishu", "dingtalk", "钉钉",
                "飞书", "微信"})) {
    return "Communication";
  }
  if (has_any ({"vscode", "visual studio", "code.exe", "git", "github", "jetbrains",
                "idea", "pycharm", "clion", "webstorm", "goland", "android studio",
                "sublime", "notepad++", "cmake", "python", "node", "docker",
                "powershell", "windowsterminal", "wt.exe", "cmd.exe", "terminal",
                "msys", "wsl", "终端"})) {
    return "Development";
  }
  if (has_any ({"winword", "excel", "powerpnt", "onenote", "libreoffice", "wps",
                "word", "powerpoint", "visio", "publisher", "acrobat", "pdf",
                "notion", "obsidian", "typora", "evernote", "office"})) {
    return "Office";
  }
  if (has_any ({"steam", "epicgames", "battle.net", "ubisoft", "ea desktop",
                "origin", "gog", "xbox", "minecraft", "genshin", "riot", "game",
                "游戏"})) {
    return "Games";
  }
  if (has_any ({"photoshop", "illustrator", "premiere", "after effects", "gimp",
                "inkscape", "blender", "krita", "figma", "lightroom", "paint",
                "photos", "draw", "cad", "画图", "照片"})) {
    return "Graphics";
  }
  if (has_any ({"spotify", "vlc", "potplayer", "mpv", "foobar", "audacity",
                "obs", "music", "video", "media", "player", "netflix", "bilibili",
                "网易云", "酷狗", "音乐", "视频"})) {
    return "Media";
  }
  if (has_any ({"calc", "calculator", "notepad", "snipping", "clock", "alarm",
                "calendar", "weather", "7-zip", "7zfm", "winrar", "bandizip",
                "everything", "tools", "utility", "utilities", "accessories",
                "计算器", "记事本", "工具", "附件"})) {
    return "Utilities";
  }
  if (has_any ({"control", "settings", "taskmgr", "regedit", "devmgmt", "services",
                "diskmgmt", "eventvwr", "perfmon", "winver", "system", "admin",
                "设置", "控制面板", "系统"})) {
    return "System";
  }
  return {};
}

std::string
suggest_app_folder_name (const AppEntry &a,
                         const AppEntry &b,
                         const std::string &fallback_name)
{
  auto norm_folder = [] (const std::string &s) -> std::string {
    std::string t = trim_utf8 (s);
    std::string low;
    low.reserve (t.size ());
    for (char c : t)
      low.push_back (static_cast<char> (std::tolower (static_cast<unsigned char> (c))));
    if (low.empty () || low == "programs" || low == "startup" ||
        low == "windows" || low == "program files") {
      return {};
    }
    return low;
  };
  const std::string fa = norm_folder (a.folder_name);
  const std::string fb = norm_folder (b.folder_name);
  if (!fa.empty () && fa == fb)
    return trim_utf8 (a.folder_name);

  const std::string ca = suggest_app_folder_category_key (a);
  if (!ca.empty () && ca == suggest_app_folder_category_key (b))
    return ca;

  return fallback_name.empty () ? std::string ("Unnamed Folder") : fallback_name;
}

}  // namespace winome
