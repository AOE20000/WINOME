// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shared minimal RFC 8259 JSON string escaping helpers (header-only).

#pragma once

#include <cstdio>
#include <string>

namespace winome {

// Appends the JSON-escaped body of @s (WITHOUT surrounding quotes) to @out.
inline void append_json_escaped_raw(const std::string& s, std::string* out) {
  if (out == nullptr)
    return;
  out->reserve(out->size() + s.size());
  for (unsigned char c : s) {
    switch (c) {
      case '"':
        *out += "\\\"";
        break;
      case '\\':
        *out += "\\\\";
        break;
      case '\b':
        *out += "\\b";
        break;
      case '\f':
        *out += "\\f";
        break;
      case '\n':
        *out += "\\n";
        break;
      case '\r':
        *out += "\\r";
        break;
      case '\t':
        *out += "\\t";
        break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
          *out += buf;
        } else {
          out->push_back(static_cast<char>(c));
        }
        break;
    }
  }
}

// Appends a double-quoted JSON string literal for @s to @out.
inline void append_json_quoted(const std::string& s, std::string* out) {
  if (out == nullptr)
    return;
  out->push_back('"');
  append_json_escaped_raw(s, out);
  out->push_back('"');
}

// Returns the JSON-escaped contents of @s WITHOUT surrounding quotes.
inline std::string json_escape_raw(const std::string& s) {
  std::string out;
  append_json_escaped_raw(s, &out);
  return out;
}

// Returns a double-quoted JSON string literal for @s.
inline std::string json_quote(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 2);
  append_json_quoted(s, &out);
  return out;
}

}  // namespace winome
