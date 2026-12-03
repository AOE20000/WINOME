// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Independent persistent GNOME-style App Grid layout store
// (%LOCALAPPDATA%\WINOME\app-grid-layout.json).
// Never mutates or writes back to Windows Start Menu directories or start2.bin.

#pragma once

#include "app-index.h"

#include <string>
#include <vector>

namespace winome {

struct AppGridFolder {
  std::string id;
  std::string name;
  std::vector<std::string> apps;
};

struct AppGridSlot {
  bool is_folder = false;
  std::string id;
};

struct AppGridLayout {
  int version = 1;
  std::vector<AppGridFolder> folders;
  std::vector<std::vector<AppGridSlot>> pages;
};

enum class AppGridDragZone {
  None = 0,
  InsertBefore,
  OnIcon,
  InsertAfter,
};

// Path to the independent persistent layout JSON (%LOCALAPPDATA%\WINOME\app-grid-layout.json,
// or %WINOME_CONFIG_DIR%\app-grid-layout.json when overridden for tests).
std::wstring app_grid_layout_file_path ();

// Pure serialization / parsing (unit-tested).
std::string serialize_app_grid_layout (const AppGridLayout &layout);
bool parse_app_grid_layout (const std::string &json, AppGridLayout *out);

// Disk persistence (atomic write via temp file + MoveFileExW).
bool load_app_grid_layout (AppGridLayout *out);
bool save_app_grid_layout (const AppGridLayout &layout);

// Seed an initial layout once from Windows Start Menu discovery (read-only).
AppGridLayout seed_app_grid_layout (
    const std::vector<AppEntry> &all_apps,
    const std::vector<StartMenuPinnedItem> &pinned_layout,
    int page_size);

// Reconcile a saved layout against the live installed app index:
// drops uninstalled apps, removes empty folders, appends newly installed apps
// to the last available page without disturbing existing user arrangement.
// Returns true if the layout changed.
bool reconcile_app_grid_layout (AppGridLayout *layout,
                                const std::vector<AppEntry> &all_apps,
                                int page_size);

// Resolve pages of AppGridSlot references into concrete AppGridItems for UI rendering.
std::vector<std::vector<AppGridItem>> resolve_app_grid_pages (
    const AppGridLayout &layout, const std::vector<AppEntry> &all_apps);

// Find folder definition by ID (returns nullptr if missing).
AppGridFolder *app_grid_layout_find_folder (AppGridLayout *layout,
                                            const std::string &folder_id);
const AppGridFolder *app_grid_layout_find_folder (const AppGridLayout &layout,
                                                  const std::string &folder_id);

// Find where a standalone slot lives on pages. Returns true if found.
bool app_grid_layout_find_slot (const AppGridLayout &layout,
                                bool is_folder,
                                const std::string &id,
                                int *out_page,
                                int *out_index);

// Pure layout mutation operations (return true if layout changed).
bool app_grid_layout_move_slot (AppGridLayout *layout,
                                int from_page,
                                int from_idx,
                                int to_page,
                                int to_idx,
                                int page_size);

bool app_grid_layout_create_folder (AppGridLayout *layout,
                                    const std::string &drag_app_id,
                                    const std::string &target_app_id,
                                    const std::string &default_name,
                                    std::string *out_folder_id = nullptr);

bool app_grid_layout_add_to_folder (AppGridLayout *layout,
                                    const std::string &app_id,
                                    const std::string &folder_id);

bool app_grid_layout_remove_from_folder (AppGridLayout *layout,
                                         const std::string &folder_id,
                                         const std::string &app_id,
                                         int target_page,
                                         int target_idx,
                                         int page_size);

bool app_grid_layout_reorder_in_folder (AppGridLayout *layout,
                                        const std::string &folder_id,
                                        int from_idx,
                                        int to_idx);

bool app_grid_layout_rename_folder (AppGridLayout *layout,
                                    const std::string &folder_id,
                                    const std::string &new_name);

bool app_grid_layout_ungroup_folder (AppGridLayout *layout,
                                     const std::string &folder_id,
                                     int page_size);

// Match GNOME IconGridLayout._updatePages / _relocateSurplusItems:
// cascade any page exceeding page_size onto subsequent pages so no rendered
// page can ever grow extra rows beyond rows_per_page.
bool app_grid_layout_enforce_page_size (AppGridLayout *layout, int page_size);

// Classify drag cursor x-position within a tile (matching GNOME iconGrid.js SIDE_AREA_FRACTION = 0.25).
AppGridDragZone classify_tile_drag_zone (double local_x,
                                         double tile_w,
                                         bool dragging_folder);

}  // namespace winome
