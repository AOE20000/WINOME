// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Shared Win32 UTF-8 <-> UTF-16 string conversion helpers (header-only so
// winome, winome-worker, winome-ctl, winome-settings, and winome-tests can all
// reuse a single canonical implementation with zero linker coupling).

#pragma once

#include <windows.h>

#include <string>

namespace winome {

inline std::string wide_to_utf8(const wchar_t* ws, int len = -1) {
  if (ws == nullptr)
    return {};
  if (len == 0)
    return {};
  if (len < 0) {
    if (ws[0] == L'\0')
      return {};
    const int need =
        WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1)
      return {};
    std::string out(static_cast<size_t>(need - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), need, nullptr, nullptr);
    return out;
  }
  const int need =
      WideCharToMultiByte(CP_UTF8, 0, ws, len, nullptr, 0, nullptr, nullptr);
  if (need <= 0)
    return {};
  std::string out(static_cast<size_t>(need), '\0');
  WideCharToMultiByte(CP_UTF8, 0, ws, len, out.data(), need, nullptr, nullptr);
  return out;
}

inline std::string wide_to_utf8(const std::wstring& ws) {
  if (ws.empty())
    return {};
  return wide_to_utf8(ws.c_str(), static_cast<int>(ws.size()));
}

inline std::wstring utf8_to_wide(const char* s, int len = -1) {
  if (s == nullptr)
    return {};
  if (len == 0)
    return {};
  if (len < 0) {
    if (s[0] == '\0')
      return {};
    const int need = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (need <= 1)
      return {};
    std::wstring out(static_cast<size_t>(need - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), need);
    return out;
  }
  const int need = MultiByteToWideChar(CP_UTF8, 0, s, len, nullptr, 0);
  if (need <= 0)
    return {};
  std::wstring out(static_cast<size_t>(need), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s, len, out.data(), need);
  return out;
}

inline std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty())
    return {};
  return utf8_to_wide(s.c_str(), static_cast<int>(s.size()));
}

}  // namespace winome
