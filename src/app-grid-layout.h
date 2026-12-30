// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 WINOME contributors
//
// Independent persistent GNOME-style App Grid layout store
// (%LOCALAPPDATA%\WINOME\app-grid-layout.json).
// Never mutates or writes back to Windows Start Menu directories or start2.bin.

#pragma once

#include "app-index.h"

#include <windows.h>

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

// Remembered home position of an app that moved from App Grid to Dash
// favorites, so unpinning reliably restores it to its original page/slot or
// folder instead of losing user organization.
struct AppGridParkedHome {
  std::string id;
  int page = 0;
  int index = 0;
  std::string folder_id;
};

struct AppGridLayout {
  int version = 1;
  std::vector<AppGridFolder> folders;
  std::vector<std::vector<AppGridSlot>> pages;
  std::vector<AppGridParkedHome> parked;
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
uint64_t app_grid_layout_saved_generation ();

// Seed an initial layout once from Windows Start Menu discovery (read-only),
// excluding any app already owned by @pinned_apps (Dash favorites).
AppGridLayout seed_app_grid_layout (
    const std::vector<AppEntry> &all_apps,
    const std::vector<StartMenuPinnedItem> &pinned_layout,
    int page_size,
    const std::vector<std::string> &pinned_apps = {});

// Reconcile a saved layout against the live installed app index and Dash
// favorites (@pinned_apps):
// - Enforces strict single-owner partition (DashFavorites ∩ AppGrid == ∅):
//   apps present in @pinned_apps are parked with their home page/slot/folder
//   and removed from pages/folders (dissolving 1-item folders cleanly).
// - Apps removed from @pinned_apps are restored from @parked back to their
//   remembered folder or (page, slot) position.
// - Drops uninstalled apps, removes empty folders, appends newly installed
//   unpinned apps to the last available page without disturbing user layout.
// Returns true if the layout changed.
bool reconcile_app_grid_layout (
    AppGridLayout *layout,
    const std::vector<AppEntry> &all_apps,
    int page_size,
    const std::vector<std::string> &pinned_apps = {});

// Resolve pages of AppGridSlot references into concrete AppGridItems for UI
// rendering. Also enforces defense-in-depth exclusion of @pinned_apps.
std::vector<std::vector<AppGridItem>> resolve_app_grid_pages (
    const AppGridLayout &layout,
    const std::vector<AppEntry> &all_apps,
    const std::vector<std::string> &pinned_apps = {});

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

// Insert an app returning from Dash directly onto a specific App Grid page/slot
// or folder (clears any parked home entry and removes accidental duplicates).
bool app_grid_layout_insert_external_app (AppGridLayout *layout,
                                          const std::string &app_id,
                                          int target_page,
                                          int target_idx,
                                          int page_size);
bool app_grid_layout_insert_external_into_folder (AppGridLayout *layout,
                                                  const std::string &app_id,
                                                  const std::string &folder_id);
bool app_grid_layout_insert_external_create_folder (
    AppGridLayout *layout,
    const std::string &app_id,
    const std::string &target_app_id,
    const std::string &default_name,
    std::string *out_folder_id = nullptr);

// Match GNOME IconGridLayout._updatePages / _relocateSurplusItems:
// cascade any page exceeding page_size onto subsequent pages so no rendered
// page can ever grow extra rows beyond rows_per_page.
bool app_grid_layout_enforce_page_size (AppGridLayout *layout, int page_size);

// Classify drag cursor x-position within a tile (matching GNOME iconGrid.js SIDE_AREA_FRACTION = 0.25).
AppGridDragZone classify_tile_drag_zone (double local_x,
                                         double tile_w,
                                         bool dragging_folder);

// Upstream GNOME iconGrid.js getDropTarget() leeway classifier
// (LEFT_DIVIDER_LEEWAY = 20px, RIGHT_DIVIDER_LEEWAY = 20px, clamped to 25% of
// tile width; dragging a folder splits 50/50 since folders cannot nest).
AppGridDragZone classify_tile_drag_zone_with_leeway (double local_x,
                                                     double tile_w,
                                                     double leeway_px,
                                                     bool dragging_folder);

// Per-frame interpolation for GNOME AppFolderDialog._zoomAndFadeIn /
// _zoomAndFadeOut (200ms EASE_OUT_EXPO from source folder icon bounding box).
struct AppFolderZoomFrame {
  double scale = 1.0;           // Card scale around center (min_scale..1.0)
  double opacity = 1.0;         // Card opacity (0..1)
  double bg_opacity = 0.25;     // Background App Grid dim opacity (1.0 <-> 0.25)
  double src_opacity = 0.0;     // Source folder icon opacity (first/second half)
  int win_left = 0;             // Legacy physical HWND left (for reference/tests)
  int win_top = 0;              // Legacy physical HWND top
  double in_window_dx_px = 0.0; // Safe in-window GPU X offset (zero SetWindowPos)
  double in_window_dy_px = 0.0; // Safe in-window GPU Y offset (zero SetWindowPos)
};

AppFolderZoomFrame compute_app_folder_zoom_frame (
    double progress_01,
    bool opening,
    bool has_source_bounds,
    double source_cx_px,
    double source_cy_px,
    double source_size_px,
    const RECT &dialog_want_px,
    bool clamp_to_dialog = true);

// Computes the visual target slot index for an existing tile at @slot_idx
// while a drag insertion hovers at @insert_idx (matching GNOME IconGrid
// _animateMove sibling nudge). Returns @slot_idx when no shift is needed.
int compute_app_grid_drag_nudge_slot (int slot_idx,
                                      int src_idx,
                                      int insert_idx,
                                      bool same_page);

// Pure GNOME-style category/metadata folder name derivation (unit-tested).
// Returns a canonical English category key (e.g. "Internet", "Development",
// "Office", "Media", "Games", "Graphics", "Utilities", "Communication",
// "System") or empty string if unrecognized.
std::string suggest_app_folder_category_key (const AppEntry &entry);

// Suggest a default name when grouping two apps into a new folder:
// 1. Shared non-generic Start Menu subfolder name (`entry.folder_name`),
// 2. Shared canonical category key,
// 3. @fallback_name (e.g. "Unnamed Folder").
std::string suggest_app_folder_name (const AppEntry &a,
                                     const AppEntry &b,
                                     const std::string &fallback_name = "Unnamed Folder");

}  // namespace winome
