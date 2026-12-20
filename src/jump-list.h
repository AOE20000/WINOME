// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Zero-injection Windows Jump List parser (#5 / #1990): reads
// AutomaticDestinations (.automaticDestinations-ms OLE Structured Storage)
// and CustomDestinations (.customDestinations-ms embedded LNK streams) from
// %APPDATA%\Microsoft\Windows\Recent\ without injecting into explorer.exe.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace winome {

struct JumpListEntry {
  std::string title;        // UTF-8 display label
  std::wstring target_path; // Resolved file/executable path
  std::wstring arguments;   // Optional launch arguments (tasks)
  bool is_task = false;
};

// Normalize common Windows Known Folder prefixes to their GUID form used by
// Explorer when computing Jump List AppID hashes.
std::wstring jump_list_normalize_known_folder_path(const std::wstring& path);

// Compute the documented Windows 64-bit Jump List AppID hash (16 lowercase hex
// digits) from a normalized KnownFolder path or AUMID.
std::string jump_list_compute_app_id_hash(const std::wstring& app_id);

// Resolve Windows indirect resource strings such as "@shell32.dll,-12345" via
// SHLoadIndirectString. Non-indirect strings are returned verbatim; failed
// indirect strings return empty rather than leaking raw "@dll,-id" tokens.
std::wstring jump_list_resolve_indirect_string(const std::wstring& raw);

// Choose the best display title for a Jump List shell link from
// PKEY_Title -> GetDescription -> PIDL normal display name -> file stem.
std::string jump_list_select_display_title(const std::wstring& prop_title,
                                           const std::wstring& description,
                                           const std::wstring& pidl_display,
                                           const std::wstring& target_path);

// Query up to @max_items recent items / tasks for an app given its AUMID and/or
// executable path. Uses read-only OLE storage access with a short TTL cache.
std::vector<JumpListEntry> jump_list_query_for_app(const std::string& app_id,
                                                   const std::wstring& exe_path,
                                                   size_t max_items = 6);

// Launch a Jump List entry via ShellExecuteExW.
bool jump_list_launch_entry(const JumpListEntry& entry);

}  // namespace winome
